#include "Realtime.hpp"

#include <gio/gio.h>

#include <hyprutils/memory/Casts.hpp>

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <ctime>
#include <expected>
#include <format>
#include <fstream>
#include <pthread.h>
#include <sched.h>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

using namespace Realtime;
using Hyprutils::Memory::makeUnique;
using Hyprutils::Memory::sc;

// ---- the process-global, async-signal-safe part ----
//
// The SIGXCPU handler, the atfork child handler and announcing threads (the OpenXR frame thread)
// all touch only this: lock-free atomics and raw syscalls. It is file-static rather than part of
// CScheduler because a signal handler cannot reach through an owning pointer safely.

enum eSlotState : uint8_t {
    SLOT_FREE = 0,
    SLOT_CLAIMED,   // tid written, the rest being filled in
    SLOT_ANNOUNCED, // wants promotion
    SLOT_ACTIVE,    // promoted as far as it goes (nice, or nothing); not realtime
    SLOT_REALTIME,  // realtime: the SIGXCPU handler demotes these
    SLOT_DEMOTED,   // the SIGXCPU handler demoted it; the servicing thread has not seen it yet
    SLOT_GUARDED,   // in a CScopedNormalPolicy section: SCHED_OTHER by choice
};

struct SSlot {
    std::atomic<pid_t>       tid{0};
    std::atomic<uint8_t>     state{SLOT_FREE};
    std::atomic<uint32_t>    gen{0};
    std::atomic<const char*> name{nullptr};
    std::atomic<int>         prio{0};
};

static std::array<SSlot, MAX_THREADS> g_slots;
static std::atomic<int>               g_notifyFd{-1};
static std::atomic<uint32_t>          g_nextGen{1};
static std::atomic<uint64_t>          g_sigxcpu{0};
// the RLIMIT_RTTIME the handler puts back (the kernel raises the soft limit by 1 s each time it
// fires), and the one the process started with, for forked children
static std::atomic<bool>     g_limitsSet{false};
static std::atomic<uint64_t> g_softUs{LIMIT_INFINITY};
static std::atomic<uint64_t> g_hardUs{LIMIT_INFINITY};
static std::atomic<uint64_t> g_originalSoftUs{LIMIT_INFINITY};
static std::atomic<uint64_t> g_originalHardUs{LIMIT_INFINITY};

static_assert(std::atomic<pid_t>::is_always_lock_free && std::atomic<uint8_t>::is_always_lock_free && std::atomic<uint64_t>::is_always_lock_free);

static pid_t currentTid() {
    return sc<pid_t>(syscall(SYS_gettid));
}

static void poke() {
    const int FD = g_notifyFd.load(std::memory_order_acquire);
    if (FD < 0)
        return;
    const uint64_t ONE = 1;
    (void)!write(FD, &ONE, sizeof(ONE));
}

static int rawSetScheduler(pid_t tid, int policy, int prio) {
    sched_param p{};
    p.sched_priority = prio;
    return sc<int>(syscall(SYS_sched_setscheduler, tid, policy, &p));
}

static void rawSetRtTime(uint64_t soft, uint64_t hard) {
    rlimit lim{.rlim_cur = soft, .rlim_max = hard};
    (void)syscall(SYS_prlimit64, 0, RLIMIT_RTTIME, &lim, nullptr);
}

// SIGXCPU: the RLIMIT_RTTIME soft limit fired for some realtime thread of ours. It may land on any
// thread, so demote every realtime slot by tid, put the soft limit back, and wake the servicing
// thread. Raw syscalls and lock-free atomics only.
static void onSigXcpu(int /*sig*/) {
    const int SAVED = errno;
    for (auto& slot : g_slots) {
        uint8_t expect = SLOT_REALTIME;
        if (!slot.state.compare_exchange_strong(expect, SLOT_DEMOTED))
            continue;
        const pid_t TID = slot.tid.load();
        if (TID > 0)
            rawSetScheduler(TID, SCHED_OTHER | SCHED_RESET_ON_FORK, 0);
    }
    if (g_limitsSet.load())
        rawSetRtTime(g_softUs.load(), g_hardUs.load());
    g_sigxcpu.fetch_add(1);
    poke();
    errno = SAVED;
}

// A forked child (exec, Xwayland, hyprutils CProcess) starts SCHED_OTHER nice 0 by
// SCHED_RESET_ON_FORK; give it back the RTTIME limits the process started with (except a hard limit
// lowered for rtkit, which cannot be raised again), and forget the parent's tids.
static void onForkChild() {
    for (auto& slot : g_slots) {
        slot.state.store(SLOT_FREE);
        slot.tid.store(0);
    }
    g_notifyFd.store(-1);
    if (g_limitsSet.exchange(false)) {
        const auto LIM = childRtTimeLimits({.soft = g_originalSoftUs.load(), .hard = g_originalHardUs.load()}, {.soft = g_softUs.load(), .hard = g_hardUs.load()});
        rawSetRtTime(LIM.soft, LIM.hard);
    }
}

static void unblockSigXcpu() {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGXCPU);
    pthread_sigmask(SIG_UNBLOCK, &set, nullptr);
}

int Realtime::announceThread(const char* name, int rtPrio) {
    const pid_t TID = currentTid();
    unblockSigXcpu();
    for (int i = 0; i < MAX_THREADS; ++i) {
        auto& slot   = g_slots[i];
        pid_t expect = 0;
        if (!slot.tid.compare_exchange_strong(expect, TID))
            continue;
        slot.state.store(SLOT_CLAIMED);
        slot.name.store(name);
        slot.prio.store(rtPrio);
        slot.gen.store(g_nextGen.fetch_add(1));
        slot.state.store(SLOT_ANNOUNCED, std::memory_order_release);
        poke();
        return i;
    }
    return -1;
}

void Realtime::withdrawThread(int slot) {
    if (slot < 0 || slot >= MAX_THREADS)
        return;
    g_slots[slot].state.store(SLOT_FREE);
    g_slots[slot].tid.store(0, std::memory_order_release);
    poke();
}

CThreadAnnouncement::CThreadAnnouncement(const char* name, int rtPrio) : m_slot(announceThread(name, rtPrio)) {
    ;
}

CThreadAnnouncement::~CThreadAnnouncement() {
    withdrawThread(m_slot);
}

// ---- rtkit over the system bus (GDBus) ----

static constexpr const char* RTKIT_NAME       = "org.freedesktop.RealtimeKit1";
static constexpr const char* RTKIT_PATH       = "/org/freedesktop/RealtimeKit1";
static constexpr int         RTKIT_TIMEOUT_MS = 2000;

class CSystemBus {
  public:
    CSystemBus() {
        GError* err = nullptr;
        m_conn      = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, &err);
        if (!m_conn)
            m_error = takeError(err);
    }
    ~CSystemBus() {
        if (m_conn)
            g_object_unref(m_conn);
    }
    CSystemBus(const CSystemBus&)                   = delete;
    CSystemBus&        operator=(const CSystemBus&) = delete;

    static std::string takeError(GError* err) {
        std::string out = err && err->message ? err->message : "unknown D-Bus error";
        if (err)
            g_error_free(err);
        return out;
    }

    // ARGS is a floating GVariant and is always consumed. Returns the reply (owned) or an error.
    std::expected<GVariant*, std::string> call(const char* iface, const char* method, GVariant* args, const GVariantType* replyType) {
        if (!m_conn) {
            g_variant_unref(g_variant_ref_sink(args));
            return std::unexpected(std::format("no system bus: {}", m_error));
        }
        GError*   err   = nullptr;
        GVariant* reply = g_dbus_connection_call_sync(m_conn, RTKIT_NAME, RTKIT_PATH, iface, method, args, replyType, G_DBUS_CALL_FLAGS_NONE, RTKIT_TIMEOUT_MS, nullptr, &err);
        if (!reply)
            return std::unexpected(takeError(err));
        return reply;
    }

  private:
    GDBusConnection* m_conn = nullptr;
    std::string      m_error;
};

static std::string rtkitCall(const char* method, GVariant* args) {
    CSystemBus bus;
    auto       reply = bus.call(RTKIT_NAME, method, args, nullptr);
    if (!reply)
        return reply.error();
    g_variant_unref(*reply);
    return "";
}

static std::optional<int64_t> rtkitProperty(CSystemBus& bus, const char* name) {
    auto reply = bus.call("org.freedesktop.DBus.Properties", "Get", g_variant_new("(ss)", RTKIT_NAME, name), G_VARIANT_TYPE("(v)"));
    if (!reply)
        return std::nullopt;
    GVariant* inner = nullptr;
    g_variant_get(*reply, "(v)", &inner);
    g_variant_unref(*reply);
    if (!inner)
        return std::nullopt;
    std::optional<int64_t> out;
    if (g_variant_is_of_type(inner, G_VARIANT_TYPE_INT32))
        out = g_variant_get_int32(inner);
    else if (g_variant_is_of_type(inner, G_VARIANT_TYPE_INT64))
        out = g_variant_get_int64(inner);
    g_variant_unref(inner);
    return out;
}

// ---- helpers ----

const char* Realtime::viaName(eVia via) {
    switch (via) {
        case VIA_DIRECT: return "direct";
        case VIA_RTKIT: return "rtkit";
        default: return "none";
    }
}

static const char* policyName(int policy) {
    switch (policy) {
        case SCHED_OTHER: return "SCHED_OTHER";
        case SCHED_FIFO: return "SCHED_FIFO";
        case SCHED_RR: return "SCHED_RR";
        case SCHED_BATCH: return "SCHED_BATCH";
        case SCHED_IDLE: return "SCHED_IDLE";
        case 6: return "SCHED_DEADLINE";
        case 7: return "SCHED_EXT";
        default: return "SCHED_?";
    }
}

std::string Realtime::describeLive(pid_t tid) {
    const int RAW = sched_getscheduler(tid);
    if (RAW < 0)
        return std::format("unknown ({})", std::strerror(errno));
    const bool  RESET  = RAW & SCHED_RESET_ON_FORK;
    const int   POLICY = RAW & ~SCHED_RESET_ON_FORK;
    sched_param p{};
    sched_getparam(tid, &p);
    errno            = 0;
    const int   NICE = getpriority(PRIO_PROCESS, sc<id_t>(tid));
    const bool  RT   = POLICY == SCHED_FIFO || POLICY == SCHED_RR;
    std::string out  = RT ? std::format("{} {}", policyName(POLICY), p.sched_priority) : policyName(POLICY);
    if (errno == 0)
        out += std::format(", nice {}", NICE);
    if (RESET)
        out += ", reset-on-fork";
    return out;
}

bool Realtime::isRealtimeNow(pid_t tid) {
    const int POLICY = sched_getscheduler(tid) & ~SCHED_RESET_ON_FORK;
    return POLICY == SCHED_FIFO || POLICY == SCHED_RR;
}

static bool taskInThisProcess(pid_t tid) {
    return tid > 0 && access(std::format("/proc/self/task/{}", tid).c_str(), F_OK) == 0;
}

// Blocked in the kernel right now. A thread promoted while asleep wakes up as a realtime one, which
// is what zeroes the realtime CPU time the kernel has counted for it (see settleBudget).
static bool isAsleep(pid_t tid) {
    std::ifstream f(std::format("/proc/self/task/{}/stat", tid));
    std::string   line;
    if (!std::getline(f, line))
        return false;
    const auto CLOSE = line.rfind(')'); // the comm may hold spaces and parentheses
    return CLOSE != std::string::npos && CLOSE + 2 < line.size() && (line[CLOSE + 2] == 'S' || line[CLOSE + 2] == 'D');
}

// The kernel zeroes a thread's RLIMIT_RTTIME count (rt.timeout) only when it wakes up as a realtime
// thread: not when it is demoted or promoted, nor when it sleeps at SCHED_OTHER. A thread that was
// demoted after 50 ms would therefore be over the soft limit again at its first tick after a
// re-promotion. So the calling thread, just made realtime, blocks once.
static void settleBudget() {
    const timespec NAP{.tv_sec = 0, .tv_nsec = 100'000};
    clock_nanosleep(CLOCK_MONOTONIC, 0, &NAP, nullptr);
}

static SRealtimeLimits currentLimits() {
    SRealtimeLimits out;
    rlimit          lim{};
    if (getrlimit(RLIMIT_RTPRIO, &lim) == 0)
        out.rtprio = lim.rlim_cur;
    if (getrlimit(RLIMIT_RTTIME, &lim) == 0)
        out.rttimeHard = lim.rlim_max;
    return out;
}

static std::string formatUs(uint64_t us) {
    if (us == LIMIT_INFINITY)
        return "unlimited";
    return std::format("{} ms", us / 1000);
}

static double threadCpuMs() {
    timespec ts{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return sc<double>(ts.tv_sec) * 1e3 + sc<double>(ts.tv_nsec) / 1e6;
}

// ---- CScheduler ----

static constexpr std::chrono::milliseconds AWAKE_RETRY{25};
// rtkit allows a user 25 requests in 20 s, all of their programs together: a denied nice level is
// worth asking for again, for a compositor that would otherwise stay at nice 0
static constexpr std::chrono::seconds      NICE_RETRY{30};
static constexpr int                       MAX_NICE_RETRIES = 5;
static constexpr std::string_view          GRANT_HINT =
    "To allow realtime safely: no hard RLIMIT_RTTIME, and a limits.d line such as \"<user> - rtprio 20\", then reboot (docs/openxr/14-realtime-scheduling.md §4)";

CScheduler::CScheduler() : m_eventFd(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {
    g_notifyFd.store(m_eventFd.get(), std::memory_order_release);
}

CScheduler::~CScheduler() {
    g_notifyFd.store(-1, std::memory_order_release);
}

Hyprutils::Memory::CUniquePointer<CScheduler>& Realtime::scheduler() {
    static Hyprutils::Memory::CUniquePointer<CScheduler> p = makeUnique<CScheduler>();
    return p;
}

void CScheduler::setLogSink(LogSink sink) {
    m_sink = std::move(sink);
}

void CScheduler::setProcessKind(eProcessKind kind) {
    m_kind = kind;
}

void CScheduler::log(eLogLevel level, std::string_view text) const {
    if (m_sink)
        m_sink(level, text);
}

eMode CScheduler::mode() const {
    return m_mode;
}

int CScheduler::notifyFd() const {
    return m_eventFd.get();
}

uint64_t CScheduler::sigxcpuCount() const {
    return g_sigxcpu.load();
}

void CScheduler::setMode(eMode mode) {
    if (mode == m_mode)
        return;
    log(LOG_INFO, std::format("realtime: mode {} -> {}", sc<int>(m_mode), sc<int>(mode)));
    m_mode = mode;
    for (int i = 0; i < MAX_THREADS; ++i) {
        syncSlot(i);
        m_threads[i].backoff.reset();
        m_threads[i].retryAt.reset();
        m_threads[i].niceRetries = 0;
        const auto STATE = g_slots[i].state.load();
        if (STATE == SLOT_FREE || STATE == SLOT_CLAIMED || STATE == SLOT_GUARDED || STATE == SLOT_DEMOTED)
            continue; // a demoted one is service()'s, and promoted under the new mode from there
        promote(i);
    }
}

bool CScheduler::onServiceThread() const {
    const pid_t TID = m_serviceTid.load(std::memory_order_relaxed);
    return TID != 0 && TID == currentTid();
}

int CScheduler::addCurrentThread(const char* name, int rtPrio) {
    if (!m_serviceTid.load())
        m_serviceTid = currentTid();
    const int SLOT = announceThread(name, rtPrio);
    if (SLOT < 0)
        return -1;
    syncSlot(SLOT);
    promote(SLOT);
    return SLOT;
}

std::optional<int> CScheduler::slotOfCurrentThread() const {
    const pid_t TID = currentTid();
    for (int i = 0; i < MAX_THREADS; ++i) {
        if (g_slots[i].tid.load() == TID && g_slots[i].state.load() != SLOT_FREE)
            return i;
    }
    return std::nullopt;
}

// reset the bookkeeping when the slot holds a new announcement
void CScheduler::syncSlot(int slot) {
    const auto GEN = g_slots[slot].gen.load();
    if (m_threads[slot].gen == GEN)
        return;
    m_threads[slot]     = SThread{};
    m_threads[slot].gen = GEN;
}

const CScheduler::SRtkitProps& CScheduler::rtkitProps() {
    if (m_rtkit)
        return *m_rtkit;
    m_rtkit = SRtkitProps{};
    CSystemBus bus;
    if (const auto V = rtkitProperty(bus, "MaxRealtimePriority"))
        m_rtkit->maxRealtimePriority = sc<int>(*V);
    if (const auto V = rtkitProperty(bus, "MinNiceLevel"))
        m_rtkit->minNiceLevel = sc<int>(*V);
    if (const auto V = rtkitProperty(bus, "RTTimeUSecMax"); V && *V > 0)
        m_rtkit->rttimeUsecMax = sc<uint64_t>(*V);
    return *m_rtkit;
}

bool CScheduler::ensureSafetyNet(bool viaRtkit) {
    if (m_safetyNet && (m_safetyNetRtkit || !viaRtkit))
        return true;

    rlimit cur{};
    if (getrlimit(RLIMIT_RTTIME, &cur) != 0) {
        log(LOG_WARN, std::format("realtime: getrlimit(RLIMIT_RTTIME): {}", std::strerror(errno)));
        return false;
    }

    static bool handlersInstalled = false;
    if (!handlersInstalled) {
        handlersInstalled = true;
        g_originalSoftUs.store(cur.rlim_cur);
        g_originalHardUs.store(cur.rlim_max);
        struct sigaction act{};
        act.sa_handler = onSigXcpu;
        act.sa_flags   = SA_RESTART;
        sigemptyset(&act.sa_mask);
        sigaction(SIGXCPU, &act, nullptr);
        pthread_atfork(nullptr, nullptr, onForkChild);
    }

    const auto LIM = rtTimeLimits({.soft = cur.rlim_cur, .hard = cur.rlim_max}, viaRtkit, viaRtkit ? rtkitProps().rttimeUsecMax : std::nullopt);
    // publish before lowering, so a SIGXCPU in between restores the new values
    g_softUs.store(LIM.soft);
    g_hardUs.store(LIM.hard);
    g_limitsSet.store(true);
    rlimit next{.rlim_cur = LIM.soft, .rlim_max = LIM.hard};
    if (setrlimit(RLIMIT_RTTIME, &next) != 0) {
        log(LOG_WARN, std::format("realtime: setrlimit(RLIMIT_RTTIME, {} / {}): {}", formatUs(LIM.soft), formatUs(LIM.hard), std::strerror(errno)));
        g_softUs.store(cur.rlim_cur);
        g_hardUs.store(cur.rlim_max);
        return false;
    }
    m_safetyNet      = true;
    m_safetyNetRtkit = m_safetyNetRtkit || viaRtkit;
    return true;
}

std::string CScheduler::refusalText(eRealtimePath path, const SRealtimeLimits& limits, int prio) const {
    if (path == PATH_REFUSED_HARD_LIMIT)
        return std::format("refused for safety: this process has a hard RLIMIT_RTTIME of {}, so one long kernel call would get it SIGKILLed", formatUs(limits.rttimeHard));
    return std::format("refused for safety: RLIMIT_RTPRIO is {}, priority {} needs at least that; rtkit is not used because it requires a hard RLIMIT_RTTIME, where one long "
                       "kernel call gets the process SIGKILLed",
                       limits.rtprio, prio);
}

// realtime although the rules no longer allow it: something in this process (a library asking rtkit
// for itself) lowered the hard RLIMIT_RTTIME after we were promoted
bool CScheduler::mustLeaveRealtime() const {
    return m_kind == PROCESS_ESSENTIAL && currentLimits().rttimeHard != LIMIT_INFINITY;
}

void CScheduler::restoreNormal(int slot) {
    const pid_t TID = g_slots[slot].tid.load();
    if (isRealtimeNow(TID))
        rawSetScheduler(TID, SCHED_OTHER | SCHED_RESET_ON_FORK, 0);
    errno = 0;
    if (getpriority(PRIO_PROCESS, sc<id_t>(TID)) < 0 && errno == 0)
        setpriority(PRIO_PROCESS, sc<id_t>(TID), 0); // raising the nice value is always allowed
    m_threads[slot].rtVia   = VIA_NONE;
    m_threads[slot].niceVia = VIA_NONE;
}

void CScheduler::promote(int slot) {
    auto&       s    = g_slots[slot];
    auto&       t    = m_threads[slot];
    const pid_t TID  = s.tid.load();
    const char* NAME = s.name.load();
    const int   PRIO = s.prio.load();
    t.retryAt.reset();

    if (!taskInThisProcess(TID)) {
        s.state.store(SLOT_FREE);
        s.tid.store(0);
        return;
    }

    // A thread the SIGXCPU handler just demoted is service()'s (and its backoff's) first. One that
    // is realtime right now stays SLOT_REALTIME, covered by the handler, while the work below runs.
    uint8_t expect = s.state.load();
    if (expect == SLOT_DEMOTED || expect == SLOT_FREE)
        return;
    const bool RTNOW = isRealtimeNow(TID);
    if (!s.state.compare_exchange_strong(expect, RTNOW ? SLOT_REALTIME : SLOT_ACTIVE))
        return; // demoted meanwhile

    // a refusal also takes realtime away from a thread that has it (inherited from chrt, or the hard
    // limit was lowered since)
    const auto LIMITS = currentLimits();
    const auto PATH   = choosePath(m_kind, LIMITS, PRIO);
    t.refused         = m_mode == MODE_REALTIME && isRefusal(PATH);

    if ((m_mode != MODE_REALTIME || t.refused) && RTNOW) {
        expect = SLOT_REALTIME;
        if (s.state.compare_exchange_strong(expect, SLOT_ACTIVE))
            rawSetScheduler(TID, SCHED_OTHER | SCHED_RESET_ON_FORK, 0);
    }

    if (m_mode == MODE_OFF) {
        const bool HAD = t.rtVia != VIA_NONE || t.niceVia != VIA_NONE;
        restoreNormal(slot);
        if (HAD)
            log(LOG_INFO, std::format("realtime: {} (tid {}): back to {} (misc:realtime_scheduling = 0)", NAME, TID, describeLive(TID)));
        return;
    }

    // 1. reset-on-fork first, so threads and children created from here on (GDBus' own worker
    //    thread included) start SCHED_OTHER nice 0
    if (const int RAW = sched_getscheduler(TID); RAW >= 0 && !(RAW & SCHED_RESET_ON_FORK) && !isRealtimeNow(TID))
        rawSetScheduler(TID, (RAW & ~SCHED_RESET_ON_FORK) | SCHED_RESET_ON_FORK, 0);

    // 2. the nice level, which a demotion falls back to
    std::string niceErr;
    errno           = 0;
    const int NOW   = getpriority(PRIO_PROCESS, sc<id_t>(TID));
    const int WANTN = clampNice(NICE_LEVEL, std::nullopt);
    if (errno == 0 && NOW <= WANTN) {
        if (t.niceVia == VIA_NONE)
            t.niceVia = VIA_DIRECT;
    } else if (setpriority(PRIO_PROCESS, sc<id_t>(TID), WANTN) == 0)
        t.niceVia = VIA_DIRECT;
    else {
        const int NICE = clampNice(NICE_LEVEL, rtkitProps().minNiceLevel);
        niceErr        = rtkitCall("MakeThreadHighPriority", g_variant_new("(ti)", sc<guint64>(TID), sc<gint32>(NICE)));
        t.niceVia      = niceErr.empty() ? VIA_RTKIT : VIA_NONE;
    }

    // 3. realtime
    std::string rtErr;
    t.rtVia = VIA_NONE;
    if (t.refused)
        rtErr = refusalText(PATH, LIMITS, PRIO);
    else if (m_mode == MODE_REALTIME && t.backoff.gaveUp())
        rtErr = std::format("gave up after {} demotions within an hour", t.backoff.recentDemotions(CRepromoteBackoff::Clock::now()));
    else if (m_mode == MODE_REALTIME) {
        if (PATH == PATH_DIRECT && ensureSafetyNet(false)) {
            s.state.store(SLOT_REALTIME);
            if (rawSetScheduler(TID, SCHED_FIFO | SCHED_RESET_ON_FORK, PRIO) == 0) {
                t.rtVia     = VIA_DIRECT;
                t.grantPrio = PRIO;
                // through rtkit, waiting for its reply does this
                if (TID == currentTid())
                    settleBudget();
            } else
                rtErr = std::format("sched_setscheduler(SCHED_FIFO {}): {}", PRIO, std::strerror(errno));
        }
        if (t.rtVia == VIA_NONE && m_kind == PROCESS_DISPOSABLE) {
            const int RTPRIO = clampRtPriority(PRIO, rtkitProps().maxRealtimePriority);
            if (!ensureSafetyNet(true))
                rtErr = "could not set RLIMIT_RTTIME, which rtkit requires";
            else {
                s.state.store(SLOT_REALTIME);
                const auto ERR = rtkitCall("MakeThreadRealtime", g_variant_new("(tu)", sc<guint64>(TID), sc<guint32>(RTPRIO)));
                if (ERR.empty()) {
                    t.rtVia     = VIA_RTKIT;
                    t.grantPrio = RTPRIO;
                } else
                    rtErr = rtErr.empty() ? std::format("rtkit: {}", ERR) : std::format("{}; rtkit: {}", rtErr, ERR);
            }
        }
        if (t.rtVia == VIA_NONE) {
            expect = SLOT_REALTIME;
            s.state.compare_exchange_strong(expect, SLOT_ACTIVE);
        }
    }
    if (t.niceVia != VIA_NONE)
        t.niceRetries = 0;
    else if (t.rtVia == VIA_NONE && t.niceRetries < MAX_NICE_RETRIES) {
        ++t.niceRetries;
        t.retryAt       = CRepromoteBackoff::Clock::now() + NICE_RETRY;
        t.afterDemotion = false;
    }
    t.lastError = rtErr;
    if (!niceErr.empty())
        t.lastError += std::format("{}nice: {}", rtErr.empty() ? "" : "; ", niceErr);

    // one line: what this thread obtained
    std::string line = std::format("realtime: {} (tid {}): {}", NAME, TID, describeLive(TID));
    if (t.rtVia != VIA_NONE)
        line += std::format(" — realtime via {}, RLIMIT_RTTIME soft {} / hard {}", viaName(t.rtVia), formatUs(g_softUs.load()), formatUs(g_hardUs.load()));
    else if (m_mode == MODE_REALTIME)
        line += std::format(" — realtime {} ({})", t.refused ? "not taken" : "unavailable", rtErr);
    line += t.niceVia != VIA_NONE ? std::format("; nice via {}", viaName(t.niceVia)) : std::format("; nice unavailable ({})", niceErr);
    if (t.refused)
        line += std::format(". {}", GRANT_HINT);
    // logged when it changes (a re-promotion after a SCHED_OTHER section is routine and silent)
    if (line != t.reported)
        log(t.rtVia == VIA_NONE && m_mode == MODE_REALTIME ? LOG_WARN : LOG_INFO, line);
    t.reported = line;
}

void CScheduler::handleDemotion(int slot, std::string_view why) {
    auto&       t    = m_threads[slot];
    const pid_t TID  = g_slots[slot].tid.load();
    const char* NAME = g_slots[slot].name.load();
    t.rtVia          = VIA_NONE;
    const auto NOW   = CRepromoteBackoff::Clock::now();
    t.retryAt        = t.backoff.onDemotion(NOW);
    t.afterDemotion  = true;
    uint8_t expect   = SLOT_DEMOTED;
    g_slots[slot].state.compare_exchange_strong(expect, SLOT_ACTIVE);
    if (t.retryAt)
        log(LOG_WARN,
            std::format("realtime: {} (tid {}) DEMOTED to {}: {}; re-promoting in {} s ({} demotions in the last hour)", NAME, TID, describeLive(TID), why,
                        std::chrono::duration_cast<std::chrono::seconds>(*t.retryAt - NOW).count(), t.backoff.recentDemotions(NOW)));
    else
        log(LOG_WARN,
            std::format("realtime: {} (tid {}) DEMOTED to {}: {}; {} demotions within an hour, giving up on realtime for it (nice kept)", NAME, TID, describeLive(TID), why,
                        t.backoff.recentDemotions(NOW)));
}

int CScheduler::service() {
    if (!m_serviceTid.load())
        m_serviceTid = currentTid();
    if (m_eventFd.isValid()) {
        uint64_t v = 0;
        while (read(m_eventFd.get(), &v, sizeof(v)) == sizeof(v)) {
            ;
        }
    }

    const auto SIGS   = g_sigxcpu.load();
    const bool NEWSIG = SIGS != m_sigxcpuSeen;
    m_sigxcpuSeen     = SIGS;

    const auto NOW = CRepromoteBackoff::Clock::now();
    // the helper calls this once per loop iteration (every weave): look for silent demotions at most
    // once a second
    const bool WATCH = NOW - m_lastWatch >= std::chrono::seconds(1);
    if (WATCH)
        m_lastWatch = NOW;
    int  nextMs   = -1;
    auto wantNext = [&nextMs](int ms) { nextMs = nextMs < 0 ? ms : std::min(nextMs, ms); };

    for (int i = 0; i < MAX_THREADS; ++i) {
        auto&      s     = g_slots[i];
        const auto STATE = s.state.load(std::memory_order_acquire);
        if (STATE == SLOT_FREE || STATE == SLOT_CLAIMED) {
            m_threads[i].gen = 0;
            continue;
        }
        syncSlot(i);
        auto& t = m_threads[i];

        switch (STATE) {
            case SLOT_ANNOUNCED: promote(i); break;
            case SLOT_DEMOTED:
                handleDemotion(i, std::format("SIGXCPU — over {} of realtime CPU without sleeping{}", formatUs(g_softUs.load()), NEWSIG ? "" : " (signal already counted)"));
                break;
            case SLOT_REALTIME:
                if (WATCH && mustLeaveRealtime()) {
                    promote(i); // demotes, and says why
                    break;
                }
                // rtkit's watchdog (or anything else) may take it away without a signal
                if (WATCH && !isRealtimeNow(s.tid.load())) {
                    uint8_t expect = SLOT_REALTIME;
                    if (s.state.compare_exchange_strong(expect, SLOT_DEMOTED))
                        handleDemotion(i, "found no longer realtime (rtkit's starvation watchdog, or another process changed it)");
                }
                break;
            case SLOT_ACTIVE:
                if (t.retryAt && NOW >= *t.retryAt) {
                    // see settleBudget: another thread is promoted while it sleeps, so its next
                    // wakeup clears what it had used before the demotion
                    const pid_t TID = s.tid.load();
                    if (t.afterDemotion && TID != currentTid() && taskInThisProcess(TID) && !isAsleep(TID)) {
                        t.retryAt = NOW + AWAKE_RETRY;
                        break;
                    }
                    if (t.afterDemotion)
                        log(LOG_INFO, std::format("realtime: {} (tid {}): re-promoting after a demotion", s.name.load(), s.tid.load()));
                    t.afterDemotion = false;
                    promote(i);
                }
                break;
            default: break;
        }

        if (t.retryAt)
            wantNext(sc<int>(std::max<int64_t>(0, std::chrono::duration_cast<std::chrono::milliseconds>(*t.retryAt - NOW).count()) + 1));
        if (s.state.load() == SLOT_REALTIME)
            wantNext(10'000); // the watchdog check above
    }
    return nextMs;
}

bool CScheduler::beginNormalSection(int slot) {
    uint8_t expect = SLOT_REALTIME;
    if (!g_slots[slot].state.compare_exchange_strong(expect, SLOT_GUARDED))
        return false;
    rawSetScheduler(g_slots[slot].tid.load(), SCHED_OTHER | SCHED_RESET_ON_FORK, 0);
    return true;
}

void CScheduler::endNormalSection(int slot, bool demoted, std::string_view what, double cpuMs, double wallMs) {
    const SSection SECTION{.what = std::string{what}, .cpuMs = cpuMs, .wallMs = wallMs};
    m_lastSection = SECTION;
    if (!m_longestSection || cpuMs > m_longestSection->cpuMs)
        m_longestSection = SECTION;

    uint8_t expect = SLOT_GUARDED;
    if (!demoted || !g_slots[slot].state.compare_exchange_strong(expect, SLOT_ACTIVE)) {
        log(LOG_INFO, std::format("realtime: {} ran {:.1f} ms CPU ({:.1f} ms wall); {} was not realtime", what, cpuMs, wallMs, g_slots[slot].name.load()));
        return;
    }
    log(LOG_INFO, std::format("realtime: {} ran {:.1f} ms CPU ({:.1f} ms wall) at SCHED_OTHER", what, cpuMs, wallMs));
    // re-promote from the next service(), at the end of this loop iteration, not in the middle of it
    auto& t         = m_threads[slot];
    t.retryAt       = CRepromoteBackoff::Clock::now(); // the slot was realtime: no backoff was pending
    t.afterDemotion = false;
    poke();
}

std::vector<SThreadStatus> CScheduler::status() const {
    std::vector<SThreadStatus> out;
    for (int i = 0; i < MAX_THREADS; ++i) {
        const auto& s     = g_slots[i];
        const auto  STATE = s.state.load();
        if (STATE == SLOT_FREE || STATE == SLOT_CLAIMED)
            continue;
        const auto& t = m_threads[i];
        out.push_back(SThreadStatus{
            .name      = s.name.load() ? s.name.load() : "?",
            .tid       = s.tid.load(),
            .wantPrio  = s.prio.load(),
            .rtVia     = t.rtVia,
            .niceVia   = t.niceVia,
            .demotions = t.backoff.totalDemotions(),
            .gaveUp    = t.backoff.gaveUp(),
            .guarded   = STATE == SLOT_GUARDED,
            .live      = describeLive(s.tid.load()),
            .refused   = t.refused,
            .lastError = t.lastError,
        });
    }
    return out;
}

std::string CScheduler::describe(std::string_view indent) const {
    std::string out;
    bool        refused = false;
    for (const auto& T : status()) {
        refused = refused || T.refused;
        out += std::format("{}{} (tid {}): {}; realtime {}, nice {}", indent, T.name, T.tid, T.live, viaName(T.rtVia), viaName(T.niceVia));
        if (T.demotions)
            out += std::format(", {} demotions{}", T.demotions, T.gaveUp ? " (gave up on realtime)" : "");
        if (T.guarded)
            out += ", in a SCHED_OTHER section";
        if (!T.lastError.empty() && T.rtVia == VIA_NONE)
            out += std::format(" ({})", T.lastError);
        out += "\n";
    }
    if (refused)
        out += std::format("{}{}\n", indent, GRANT_HINT);
    if (g_limitsSet.load())
        out += std::format("{}RLIMIT_RTTIME soft {} / hard {}, SIGXCPU {}\n", indent, formatUs(g_softUs.load()), formatUs(g_hardUs.load()), g_sigxcpu.load());
    if (m_lastSection)
        out += std::format("{}SCHED_OTHER sections: last {} {:.1f} ms CPU ({:.1f} ms wall); longest {} {:.1f} ms CPU ({:.1f} ms wall)\n", indent, m_lastSection->what,
                           m_lastSection->cpuMs, m_lastSection->wallMs, m_longestSection->what, m_longestSection->cpuMs, m_longestSection->wallMs);
    return out;
}

// ---- CScopedNormalPolicy ----

CScopedNormalPolicy::CScopedNormalPolicy(std::string_view what) : m_what(what) {
    if (!scheduler()->onServiceThread())
        return;
    const auto SLOT = scheduler()->slotOfCurrentThread();
    if (!SLOT)
        return;
    m_slot       = *SLOT;
    m_active     = scheduler()->beginNormalSection(m_slot);
    m_cpuStartMs = threadCpuMs();
    m_wallStart  = std::chrono::steady_clock::now();
}

CScopedNormalPolicy::~CScopedNormalPolicy() {
    if (m_slot < 0)
        return;
    const double CPU  = threadCpuMs() - m_cpuStartMs;
    const double WALL = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - m_wallStart).count();
    scheduler()->endNormalSection(m_slot, m_active, m_what, CPU, WALL);
}
