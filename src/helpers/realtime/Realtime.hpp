#pragma once

// Realtime CPU scheduling for HypXRland's latency-critical threads: the compositor's main thread,
// the OpenXR frame thread and hypxr-srweave's weave thread (docs/openxr/14-realtime-scheduling.md).
// Shared by the compositor and the helper, so it uses no Hyprland headers: only libc, GDBus (for
// rtkit) and hyprutils' memory types.
//
// A thread gets, in order of preference:
//   1. SCHED_FIFO directly, when RLIMIT_RTPRIO allows it (limits.conf / a realtime group);
//   2. in a PROCESS_DISPOSABLE process only: SCHED_RR from rtkit
//      (org.freedesktop.RealtimeKit1.MakeThreadRealtime);
//   3. nice -15 (RLIMIT_NICE, else rtkit MakeThreadHighPriority) — which every promoted thread
//      also holds underneath, so a demotion lands there and not at nice 0;
//   4. nothing.
// Every promoted thread carries SCHED_RESET_ON_FORK, so threads and processes it creates later
// start SCHED_OTHER at nice 0. A SIGXCPU handler (RLIMIT_RTTIME soft limit) demotes every
// realtime thread that runs away; the servicing thread re-promotes later with exponential backoff,
// and gives up after too many demotions.
//
// The handler cannot protect against the HARD limit: a single long kernel call goes past it and is
// SIGKILLed on return, without a SIGXCPU first. rtkit insists on a finite hard limit, so the
// compositor (PROCESS_ESSENTIAL, the default) never goes realtime through it, nor under a finite
// hard limit it inherited, and never lowers its own.

#include "RealtimePolicy.hpp"

#include <hyprutils/memory/UniquePtr.hpp>
#include <hyprutils/os/FileDescriptor.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <vector>

namespace Realtime {
    // priorities within rtkit's default MaxRealtimePriority (20), below PipeWire's data thread
    // (which asks rtkit for 88 and is clamped to 20): audio keeps preempting us, apps never do
    inline constexpr int PRIO_COMPOSITOR_MAIN = 10;
    inline constexpr int PRIO_SR_WEAVE        = 11;
    inline constexpr int PRIO_XR_FRAME        = 12;

    inline constexpr int MAX_THREADS = 8;

    enum eLogLevel : uint8_t {
        LOG_INFO = 0,
        LOG_WARN,
    };
    using LogSink = std::function<void(eLogLevel, std::string_view)>;

    enum eVia : uint8_t {
        VIA_NONE = 0,
        VIA_DIRECT, // our own rlimits allowed it
        VIA_RTKIT,
    };
    const char* viaName(eVia via);

    // one promoted thread, for hyprctl / logs
    struct SThreadStatus {
        std::string name;
        pid_t       tid       = 0;
        int         wantPrio  = 0;
        eVia        rtVia     = VIA_NONE;
        eVia        niceVia   = VIA_NONE;
        uint64_t    demotions = 0;
        bool        gaveUp    = false;
        bool        guarded   = false;
        std::string live; // the kernel's view now (describeLive)
        bool        refused = false; // realtime was not tried, for safety (lastError says why)
        std::string lastError;
    };

    // "SCHED_RR 10, nice -15, reset-on-fork" — read-only, for any task of this user
    std::string describeLive(pid_t tid);
    // true when the task currently runs SCHED_FIFO or SCHED_RR
    bool isRealtimeNow(pid_t tid);

    // Cross-thread entry points: atomics and raw syscalls only, no allocation, no refcounting, so the
    // OpenXR frame thread may call them (docs: xr threading rules). The thread announces itself at
    // its start; the servicing thread's next CScheduler::service() promotes it by tid.
    // NAME must be a string literal. Returns the slot, or -1 when the table is full.
    int announceThread(const char* name, int rtPrio);
    // from the announced thread itself, before it exits (its tid must not outlive it in the table)
    void withdrawThread(int slot);

    // RAII form of announce/withdraw for a thread body
    class CThreadAnnouncement {
      public:
        CThreadAnnouncement(const char* name, int rtPrio);
        ~CThreadAnnouncement();
        CThreadAnnouncement(const CThreadAnnouncement&)            = delete;
        CThreadAnnouncement& operator=(const CThreadAnnouncement&) = delete;

      private:
        int m_slot = -1;
    };

    // The process-wide scheduler: owned and serviced by one thread (the compositor's main thread,
    // the helper's only thread). Not thread-safe except where noted.
    class CScheduler {
      public:
        CScheduler();
        ~CScheduler();
        CScheduler(const CScheduler&)            = delete;
        CScheduler& operator=(const CScheduler&) = delete;

        void        setLogSink(LogSink sink);
        // before the first thread is added; PROCESS_ESSENTIAL unless told otherwise
        void setProcessKind(eProcessKind kind);
        // applies to every known thread at once (promote, or restore SCHED_OTHER nice 0)
        void  setMode(eMode mode);
        eMode mode() const;

        // announce the calling thread and promote it now; returns its slot or -1
        int addCurrentThread(const char* name, int rtPrio);

        // readable when service() has work (a new announcement, a SIGXCPU demotion)
        int notifyFd() const;
        // does any pending work; returns the ms until it wants to run again, or -1
        int service();

        // the calling thread's slot, if announced
        std::optional<int> slotOfCurrentThread() const;
        // true on the thread that calls service() (and addCurrentThread)
        bool                       onServiceThread() const;
        std::vector<SThreadStatus> status() const;
        // multi-line, each line starting with INDENT
        std::string describe(std::string_view indent) const;
        uint64_t    sigxcpuCount() const;

        // CScopedNormalPolicy's halves (calling thread only). The end always records the section's
        // cost (describe() shows the last and the longest); it re-promotes only after a begin that
        // demoted.
        bool beginNormalSection(int slot);
        void endNormalSection(int slot, bool demoted, std::string_view what, double cpuMs, double wallMs);

      private:
        struct SRtkitProps {
            std::optional<int>      maxRealtimePriority;
            std::optional<int>      minNiceLevel;
            std::optional<uint64_t> rttimeUsecMax;
        };

        struct SThread {
            uint32_t                                            gen       = 0; // the announcement this state belongs to
            eVia                                                rtVia     = VIA_NONE;
            eVia                                                niceVia   = VIA_NONE;
            int                                                 grantPrio = 0;
            int                                                 niceRetries = 0; // since the nice level was last obtained, or the mode changed
            CRepromoteBackoff                                   backoff;
            std::optional<CRepromoteBackoff::Clock::time_point> retryAt;
            std::string                                         lastError;
            std::string                                         reported;              // the last "obtained" line, to log only changes
            bool                                                refused       = false; // the last promote() refused realtime (isRefusal)
            bool                                                afterDemotion = false; // the pending retry follows a demotion (else a SCHED_OTHER section)
        };

        void                                 log(eLogLevel level, std::string_view text) const;
        void                                 promote(int slot);
        void                                 restoreNormal(int slot);
        bool                                 ensureSafetyNet(bool viaRtkit);
        const SRtkitProps&                   rtkitProps();
        void                                 syncSlot(int slot);
        std::string                          refusalText(eRealtimePath path, const SRealtimeLimits& limits, int prio) const;
        bool                                 mustLeaveRealtime() const;
        void                                 handleDemotion(int slot, std::string_view why);

        LogSink                              m_sink;
        eMode                                m_mode = MODE_REALTIME;
        eProcessKind                         m_kind = PROCESS_ESSENTIAL;
        std::array<SThread, MAX_THREADS>     m_threads;
        std::optional<SRtkitProps>           m_rtkit;
        bool                                 m_safetyNet      = false;
        bool                                 m_safetyNetRtkit = false;
        uint64_t                             m_sigxcpuSeen    = 0;
        CRepromoteBackoff::Clock::time_point m_lastWatch;
        std::atomic<pid_t>                   m_serviceTid{0}; // the servicing thread: the only one CScopedNormalPolicy acts on

        struct SSection {
            std::string what;
            double      cpuMs  = 0;
            double      wallMs = 0;
        };
        std::optional<SSection>        m_lastSection;
        std::optional<SSection>        m_longestSection;
        Hyprutils::OS::CFileDescriptor m_eventFd;
    };

    Hyprutils::Memory::CUniquePointer<CScheduler>& scheduler();

    // Runs a known long CPU burst on the calling thread (config reload, plugin loads) at SCHED_OTHER
    // — nice level kept — instead of spending the RLIMIT_RTTIME budget, and re-promotes it after.
    // Logs and records the section's CPU and wall time (hyprctl systeminfo shows the last and the
    // longest); demotes only a realtime thread. The re-promotion is deferred to the next service()
    // (the end of the loop iteration), so a burst of sections costs one rtkit round trip. Acts only
    // on the servicing thread (never the OpenXR frame thread); a no-op elsewhere.
    class CScopedNormalPolicy {
      public:
        explicit CScopedNormalPolicy(std::string_view what);
        ~CScopedNormalPolicy();
        CScopedNormalPolicy(const CScopedNormalPolicy&)            = delete;
        CScopedNormalPolicy& operator=(const CScopedNormalPolicy&) = delete;

      private:
        std::string_view                      m_what;
        int                                   m_slot       = -1;
        bool                                  m_active     = false;
        double                                m_cpuStartMs = 0;
        std::chrono::steady_clock::time_point m_wallStart;
    };
}
