#include "WeaveController.hpp"
#include "ActControl.hpp"
#include "Transport.hpp"

#include "../Monitor.hpp"
#include "../../Compositor.hpp"
#include "../../config/ConfigValue.hpp"
#include "../../config/shared/monitor/MonitorRuleManager.hpp"
#include "../../debug/log/Logger.hpp"
#include "../../event/EventBus.hpp"
#include "../../helpers/realtime/Realtime.hpp"
#include "../../helpers/time/Time.hpp"
#include "../../managers/eventLoop/EventLoopManager.hpp"
#include "../../managers/eventLoop/EventLoopTimer.hpp"
#include "../../managers/SchedulingManager.hpp"
#include "../../notification/NotificationOverlay.hpp"
#include "../../render/Renderer.hpp"
#include "../../render/Texture.hpp"

#include <aquamarine/allocator/Swapchain.hpp>
#include <aquamarine/backend/Backend.hpp>
#include <aquamarine/buffer/Buffer.hpp>

#include <drm_fourcc.h>
#include <fcntl.h>
#include <linux/sync_file.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <spawn.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <xf86drm.h>

#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <type_traits>

using namespace SrWeave;
using namespace SrWeave::Proto;
using Hyprutils::OS::CFileDescriptor;

extern char**             environ; // NOLINT(readability-redundant-declaration): POSIX, for posix_spawn

static constexpr uint32_t INPUT_FORMAT  = DRM_FORMAT_ARGB8888;
static constexpr uint32_t OUTPUT_FORMAT = DRM_FORMAT_XRGB8888;

// --- small POSIX pieces --------------------------------------------------------------------

static CFileDescriptor pidfdOpen(pid_t pid) {
    return CFileDescriptor{sc<int>(syscall(SYS_pidfd_open, pid, 0))};
}

// signals only the process this controller spawned: a pidfd cannot name a recycled PID
static void pidfdKill(const CFileDescriptor& pidfd, int sig) {
    if (pidfd.isValid())
        syscall(SYS_pidfd_send_signal, pidfd.get(), sig, nullptr, 0);
}

// SIGTERM now — a helper that can still run its loop withdraws its lens request and destroys its
// SR instance — and SIGKILL two seconds later if it is still there (wedged in a GPU wait). A
// killed helper's lens request dies with its connection to the SR service. The timer owns the
// pidfd, so this outlives the controller.
static void terminateHelper(CFileDescriptor&& pidfd) {
    if (!pidfd.isValid())
        return;
    pidfdKill(pidfd, SIGTERM);

    // the event loop drops a timer nobody else holds (nudgeTimers: strongRef <= 1) before it fires,
    // so the pending reapers live here
    static std::vector<SP<CEventLoopTimer>> reapers;
    std::erase_if(reapers, [](const auto& t) { return !t->armed(); }); // call() disarms a fired timer

    auto owned = makeShared<CFileDescriptor>(std::move(pidfd));
    reapers.emplace_back(makeShared<CEventLoopTimer>(
        std::chrono::milliseconds(2000),
        [owned](SP<CEventLoopTimer> self, void* data) {
            pidfdKill(*owned, SIGKILL);
            owned->reset();
        },
        nullptr));
    g_pEventLoopManager->addTimer(reapers.back());
}

static bool fenceSignalled(const CFileDescriptor& fence) {
    if (!fence.isValid())
        return true; // no release fence: WEAVE_DONE was sent after the helper's own CPU wait
    pollfd p{.fd = fence.get(), .events = POLLIN, .revents = 0};
    return poll(&p, 1, 0) == 1;
}

static CFileDescriptor dupFd(int fd) {
    return CFileDescriptor{fcntl(fd, F_DUPFD_CLOEXEC, 0)};
}

// one sync_file that signals when both do; `b` alone if the kernel refuses the merge (then the
// caller has lost `a`'s ordering, which only ever guards a read-after-read)
static CFileDescriptor mergeFences(CFileDescriptor&& a, CFileDescriptor&& b) {
    if (!a.isValid() || fenceSignalled(a))
        return std::move(b);
    if (!b.isValid())
        return std::move(a);
    sync_merge_data data{};
    std::strncpy(data.name, "hypxr-srweave", sizeof(data.name) - 1);
    data.fd2 = b.get();
    if (ioctl(a.get(), SYNC_IOC_MERGE, &data) < 0)
        return std::move(b);
    return CFileDescriptor{data.fence};
}

// read per use, so a live change is in the very next weave
static SSetAct configuredAct() {
    static auto PMODE    = CConfigValue<Config::INTEGER>("stereo_sr:act_mode");
    static auto PSTATIC  = CConfigValue<Config::FLOAT>("stereo_sr:act_static");
    static auto PDYNAMIC = CConfigValue<Config::FLOAT>("stereo_sr:act_dynamic");
    return actRequest(*PMODE, *PSTATIC, *PDYNAMIC);
}

static int64_t nowUs() {
    return sc<int64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

// the render node the compositor renders on; the helper weaves on exactly that GPU
static std::string compositorRenderNode() {
    const int FD = g_pCompositor->m_drmRenderNode.fd >= 0 ? g_pCompositor->m_drmRenderNode.fd : g_pCompositor->m_drm.fd;
    if (FD < 0)
        return "";
    char* name = drmGetRenderDeviceNameFromFd(FD);
    if (!name)
        return "";
    std::string out = name;
    free(name); // NOLINT(cppcoreguidelines-no-malloc): libdrm hands out malloc'd strings
    return out;
}

static std::string resolveHelperPath() {
    static auto PHELPER    = CConfigValue<Config::STRING>("stereo_sr:helper");
    auto        configured = std::string{*PHELPER};
    if (!configured.empty() && configured != STRVAL_EMPTY)
        return configured;

    std::vector<std::filesystem::path> candidates;
#ifdef HYPXR_SRWEAVE_INSTALL_PATH
    candidates.emplace_back(HYPXR_SRWEAVE_INSTALL_PATH);
#endif
    // a build tree: <build>/Hyprland next to <build>/tools/hypxr-srweave/hypxr-srweave
    std::error_code ec;
    const auto      EXE = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (!ec) {
        candidates.push_back(EXE.parent_path() / "tools" / "hypxr-srweave" / "hypxr-srweave");
        candidates.push_back(EXE.parent_path() / "hypxr-srweave");
    }
    for (const auto& C : candidates) {
        if (access(C.c_str(), X_OK) == 0)
            return C.string();
    }
    return "";
}

static int onSrSocketEvent(int fd, uint32_t mask, void* data) {
    sc<CWeaveController*>(data)->onSocketReadable();
    return 0;
}

static int onSrStderrEvent(int fd, uint32_t mask, void* data) {
    sc<CWeaveController*>(data)->onStderrReadable();
    return 0;
}

static int onSrPidfdEvent(int fd, uint32_t mask, void* data) {
    sc<CWeaveController*>(data)->onHelperExited();
    return 0;
}

// --- lifecycle -----------------------------------------------------------------------------

CWeaveController::CWeaveController(PHLMONITOR monitor) : m_monitor(monitor) {
    m_spawnTimer = makeShared<CEventLoopTimer>(
        std::nullopt,
        [this](SP<CEventLoopTimer> self, void* data) {
            if (m_state.shouldSpawn(nowMs()))
                spawn();
            else if (m_state.phase() == HELPER_BACKOFF)
                armSpawnTimer();
        },
        nullptr);
    g_pEventLoopManager->addTimer(m_spawnTimer);

    // a gate hold that runs out with no frame to notice it (2D after a weave, a cancelled rise)
    m_gateTimer = makeShared<CEventLoopTimer>(std::nullopt, [this](SP<CEventLoopTimer> self, void* data) { updateGates(); }, nullptr);
    g_pEventLoopManager->addTimer(m_gateTimer);

    // a dark output renders no frames, so the per-frame debounce cannot switch the lens off
    m_dpmsListener = monitor->m_events.dpmsChanged.listen([this] {
        const auto MON = m_monitor.lock();
        if (!MON || MON->m_dpmsStatus || !m_state.suspend())
            return;
        LOG(Log::DEBUG, "{}: lens OFF (output dark)", tag());
        send(SSetLens{.want = LENS_OFF});
        queueGateUpdate();
    });

    // VRR in 3D (§5.6): the re-weave that keeps the weave following the eyes while no content
    // frame comes. One timer, re-armed lazily: it never stacks frames
    m_pacingTimer = makeShared<CEventLoopTimer>(std::nullopt, [this](SP<CEventLoopTimer> self, void* data) { onPacingTimer(); }, nullptr);
    g_pEventLoopManager->addTimer(m_pacingTimer);

    // the vblank clock the weave's target time is predicted from; under VRR also the measured
    // commit-to-scanout time of same-frame weaves
    m_presentedListener = monitor->m_events.presented.listen([this](const Time::steady_tp& when) {
        m_lastPresentNs = sc<int64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(when.time_since_epoch()).count());
        if (m_vrrSubmitNs > 0)
            m_vrrLatencyNs = vrrUpdateLatencyNs(m_vrrLatencyNs, m_lastPresentNs - m_vrrSubmitNs, 50'000'000);
        m_vrrSubmitNs = 0;
    });

    // an idle 2D output renders no frame to notice a new stereo_sr:view_scale in
    m_configListener = Event::bus()->m_events.config.props_refreshed.listen([this](const bool) { stepPaneSwitch(); });

    LOG(Log::DEBUG, "{}: stereo:sr enabled, starting the weave helper", tag());
    spawn();
}

CWeaveController::~CWeaveController() {
    try {
        if (m_spawnTimer && g_pEventLoopManager)
            g_pEventLoopManager->removeTimer(m_spawnTimer);
        if (m_gateTimer && g_pEventLoopManager)
            g_pEventLoopManager->removeTimer(m_gateTimer);
        if (m_pacingTimer && g_pEventLoopManager)
            g_pEventLoopManager->removeTimer(m_pacingTimer);

        // the helper exits on SHUTDOWN or on EOF, withdrawing its lens request on the way out;
        // the reaper only matters if it is wedged
        if (m_socket.isValid())
            send(SShutdown{});
        releaseRings(false);
        if (g_pEventLoopManager)
            terminateHelper(std::move(m_pidfd));
        teardownProcess();
    } catch (...) {
        // closing the socket still ends the helper: EOF, then PDEATHSIG at the latest
        m_socket.reset();
    }
}

int64_t CWeaveController::nowMs() const {
    return sc<int64_t>(Time::millis(Time::steadyNow()));
}

std::string CWeaveController::tag() const {
    const auto MON = m_monitor.lock();
    return std::format("stereo:sr {}", MON ? MON->m_name : "?");
}

pid_t CWeaveController::helperPid() const {
    return m_pid;
}

void CWeaveController::spawn() {
    const auto NOW = nowMs();
    if (m_state.phase() == HELPER_DISABLED)
        return;

    const auto PATH = resolveHelperPath();
    const auto NODE = compositorRenderNode();
    if (PATH.empty() || NODE.empty()) {
        if (!m_reportedSpawn)
            LOG(Log::ERR, "{}: {} — the panel stays 2D (install hypxr-srweave, or set stereo_sr:helper)", tag(),
                PATH.empty() ? "hypxr-srweave not found" : "no DRM render node for the weave helper");
        m_reportedSpawn = true;
        m_state.onSpawned(NOW);
        m_state.onLost(NOW);
        notifyIfDue(PATH.empty() ? "hypxr-srweave is not installed (build it with the LeiaSR SDK, or set stereo_sr:helper)" : "no DRM render node for the weave helper");
        armSpawnTimer();
        return;
    }

    CFileDescriptor ours, theirs;
    if (!Transport::makeSocketPair(ours, theirs)) {
        LOG(Log::ERR, "{}: socketpair failed: {}", tag(), std::strerror(errno));
        m_state.onSpawned(NOW);
        m_state.onLost(NOW);
        notifyIfDue("cannot create its socket");
        armSpawnTimer();
        return;
    }

    std::array<int, 2> errPipe = {-1, -1};
    if (pipe2(errPipe.data(), O_CLOEXEC) != 0)
        errPipe = {-1, -1};
    CFileDescriptor errRead{errPipe[0]}, errWrite{errPipe[1]};
    if (errRead.isValid())
        fcntl(errRead.get(), F_SETFL, O_NONBLOCK);

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, theirs.get(), 3); // same fd: glibc clears CLOEXEC
    if (errWrite.isValid())
        posix_spawn_file_actions_adddup2(&actions, errWrite.get(), STDERR_FILENO);

    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    sigset_t none, all;
    sigemptyset(&none);
    sigfillset(&all);
    posix_spawnattr_setsigmask(&attr, &none);
    posix_spawnattr_setsigdefault(&attr, &all);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);

    // the compositor is the only process that may let a helper drive the lens
    std::vector<std::string> args = {PATH, "--fd", "3", "--render-node", NODE, "--allow-lens"};
    // misc:realtime_scheduling governs the helper's weave thread too. Passed only when it is not the
    // helper's own default (2), so a stereo_sr:helper older than the flag still starts.
    const int CONFIGURED = Scheduling::mgr()->mode();
    const int RT         = Realtime::helperMode(sc<Realtime::eMode>(CONFIGURED), m_helperLosses);
    if (RT != CONFIGURED)
        LOG(Log::WARN, "{}: the weave helper was lost {} times: starting it without realtime scheduling (nice -15)", tag(), m_helperLosses);
    if (RT != Realtime::MODE_REALTIME) {
        args.emplace_back("--realtime");
        args.emplace_back(std::to_string(RT));
    }
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (auto& a : args) {
        argv.push_back(a.data());
    }
    argv.push_back(nullptr);

    pid_t      pid = -1;
    const auto RC  = posix_spawn(&pid, PATH.c_str(), &actions, &attr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);

    m_state.onSpawned(NOW);
    if (RC != 0) {
        LOG(Log::ERR, "{}: cannot start {}: {}", tag(), PATH, std::strerror(RC));
        m_state.onLost(NOW);
        notifyIfDue(std::format("cannot start {}: {}", PATH, std::strerror(RC)));
        armSpawnTimer();
        return;
    }

    m_pid    = pid;
    m_pidfd  = pidfdOpen(pid); // invalid only if it already exited (auto-reaped); EOF still tells us
    m_socket = std::move(ours);
    m_stderr = std::move(errRead);
    fcntl(m_socket.get(), F_SETFL, O_NONBLOCK);

    m_socketSource = wl_event_loop_add_fd(g_pCompositor->m_wlEventLoop, m_socket.get(), WL_EVENT_READABLE, ::onSrSocketEvent, this);
    if (m_stderr.isValid())
        m_stderrSource = wl_event_loop_add_fd(g_pCompositor->m_wlEventLoop, m_stderr.get(), WL_EVENT_READABLE, ::onSrStderrEvent, this);
    if (m_pidfd.isValid())
        m_pidfdSource = wl_event_loop_add_fd(g_pCompositor->m_wlEventLoop, m_pidfd.get(), WL_EVENT_READABLE, ::onSrPidfdEvent, this);

    LOG(Log::DEBUG, "{}: started {} (pid {}) on {}", tag(), PATH, m_pid, NODE);
    send(SHello{.clientName = "hyprland " + tag()});
}

void CWeaveController::teardownProcess() {
    for (auto* src : {m_socketSource, m_stderrSource, m_pidfdSource}) {
        if (src)
            wl_event_source_remove(src);
    }
    m_socketSource = m_stderrSource = m_pidfdSource = nullptr;

    // closing the socket alone makes a healthy helper exit cleanly (EOF); a wedged one is killed.
    // Either way the SR service drops a dead client's lens request with its connection.
    m_socket.reset();
    m_pidfd.reset();
    m_stderr.reset();
    m_stderrPartial.clear();
    m_pid = -1;
}

void CWeaveController::lost(const std::string& reason) {
    if (m_state.phase() != HELPER_STARTING && m_state.phase() != HELPER_READY)
        return;

    LOG(Log::WARN, "{}: weave helper (pid {}) lost: {} — showing 2D", tag(), m_pid, reason);
    m_lastLoss = reason;
    ++m_helperLosses;

    m_state.onLost(nowMs());
    terminateHelper(std::move(m_pidfd));
    releaseRings(false);
    teardownProcess();
    m_status     = {};
    m_actSent    = {};
    m_actState   = std::nullopt;
    m_frameWeave = 0;
    m_sentUs.clear();

    notifyIfDue(reason);
    armSpawnTimer();
    queueGateUpdate();
    if (const auto MON = m_monitor.lock())
        g_pHyprRenderer->damageMonitor(MON);
}

void CWeaveController::armSpawnTimer() {
    if (m_state.phase() != HELPER_BACKOFF)
        return;
    const auto DELAY = std::max<int64_t>(0, m_state.nextSpawnAtMs() - nowMs());
    if (DELAY > 0)
        LOG(Log::DEBUG, "{}: respawning the weave helper in {} ms (loss #{})", tag(), DELAY, m_state.consecutiveLosses());
    m_spawnTimer->updateTimeout(std::chrono::milliseconds(DELAY));
}

void CWeaveController::onHelperExited() {
    lost("the helper process exited");
}

void CWeaveController::onStderrReadable() {
    std::array<char, 4096> buf{};
    while (true) {
        const auto N = read(m_stderr.get(), buf.data(), buf.size());
        if (N > 0) {
            m_stderrPartial.append(buf.data(), sc<size_t>(N));
            continue;
        }
        if (N == 0 || (errno != EAGAIN && errno != EINTR)) {
            if (m_stderrSource)
                wl_event_source_remove(m_stderrSource);
            m_stderrSource = nullptr;
        }
        break;
    }

    size_t nl = 0;
    while ((nl = m_stderrPartial.find('\n')) != std::string::npos) {
        const auto LINE = m_stderrPartial.substr(0, nl);
        m_stderrPartial.erase(0, nl + 1);
        const bool LOUD = LINE.contains("FAILED") || LINE.contains("STILL WANTS") || LINE.contains("[sr error]");
        LOG(LOUD ? Log::WARN : Log::DEBUG, "{}: helper: {}", tag(), LINE);
    }
    if (m_stderrPartial.size() > 16384)
        m_stderrPartial.clear();
}

template <typename T>
bool CWeaveController::send(const T& msg) {
    if (!m_socket.isValid())
        return false;
    auto r = Transport::send(m_socket.get(), msg, ++m_seq, true);
    if (r)
        return true;
    LOG(Log::ERR, "{}: {}", tag(), r.error());
    return false;
}

void CWeaveController::onSocketReadable() {
    while (m_socket.isValid()) {
        auto got = Transport::receive(m_socket.get(), true);
        if (got.status == Transport::RECV_WOULD_BLOCK)
            return;
        if (got.status == Transport::RECV_EOF) {
            lost("the helper closed its socket");
            return;
        }
        if (got.status == Transport::RECV_ERROR) {
            lost("protocol error: " + got.error);
            return;
        }
        handle(got.decoded);
    }
}

void CWeaveController::handle(SDecoded& msg) {
    std::visit(
        [&]<typename T>(T& m) {
            if constexpr (std::is_same_v<T, SStatus>)
                onStatus(m);
            else if constexpr (std::is_same_v<T, SImportResult>)
                onImportResult(m);
            else if constexpr (std::is_same_v<T, SWeaveDone>)
                onWeaveDone(m);
            else if constexpr (std::is_same_v<T, SActState>)
                onActState(m);
            // FORMATS: informational; the allocator picks modifiers and a failed import falls back to LINEAR
        },
        msg.msg);
}

void CWeaveController::onStatus(const SStatus& st) {
    const bool WASREADY = m_status.state == STATE_READY;
    m_status            = st;

    if (st.state == STATE_FAILED) {
        if (st.reason == REASON_VERSION_MISMATCH) {
            LOG(Log::ERR, "{}: the helper speaks another protocol version ({}) — stereo:sr disabled until restart", tag(), st.message);
            lost("protocol version mismatch");
            m_state.disable();
            notifyIfDue("it speaks another protocol version; stereo:sr is off until Hyprland restarts");
            return;
        }
        lost(std::format("the helper failed: {}", st.message));
        return;
    }

    if (st.state == STATE_READY && !WASREADY) {
        LOG(Log::DEBUG, "{}: helper ready: panel {}x{}, recommended texture {}x{}, caps {:#x}, runtime {}", tag(), st.panelWidth, st.panelHeight, st.recTexWidth, st.recTexHeight,
            st.caps, st.runtimeVersion);
        if (!(st.caps & CAP_LENS))
            LOG(Log::WARN, "{}: the helper has no lens control; the panel will not switch to 3D by itself", tag());
        m_state.onReady(nowMs());
        m_modeWarned = false;
        if (!m_inputChain)
            buildRings();
    } else if (st.state != STATE_READY && WASREADY) {
        // the panel went away under a running helper: 2D, rings kept for when it is back
        LOG(Log::WARN, "{}: helper reports the SR display is gone ({})", tag(), st.message);
    }
}

void CWeaveController::onActState(const SActState& st) {
    m_actState = st;
}

void CWeaveController::syncAct() {
    // an older helper keeps the runtime's own values; hyprctl monitors says so
    if (m_status.protocol < 3)
        return;
    const auto WANT = configuredAct();
    // not sent (a full socket): m_actSent stays, and the next weave tries again
    if (WANT == m_actSent || !send(WANT))
        return;
    m_actSent = WANT;
}

// --- rings ---------------------------------------------------------------------------------

SPaneSize CWeaveController::wantedPane() const {
    static auto PVIEWSCALE = CConfigValue<Config::FLOAT>("stereo_sr:view_scale");
    return paneSizeFor(m_status.panelWidth, m_status.panelHeight, m_status.recTexWidth, m_status.recTexHeight, *PVIEWSCALE);
}

SP<Aquamarine::CSwapchain> CWeaveController::makeChain(size_t length, const Vector2D& size, uint32_t format) const {
    const auto MON = m_monitor.lock();
    if (!MON || !MON->m_output)
        return nullptr;
    const auto BACKEND = MON->m_output->getBackend();
    const auto PRIMARY = BACKEND->getPrimary();
    auto       chain   = Aquamarine::CSwapchain::create(BACKEND->preferredAllocator(), PRIMARY ? PRIMARY.lock() : BACKEND);

    // The LINEAR retry: aquamarine's GBM allocator honours `multigpu` (allocate LINEAR) only for a
    // buffer that also asks for `scanout`, and then leaves GBM_BO_USE_SCANOUT off. Without
    // `scanout` the retry would allocate the same tiled modifiers the helper just refused.
    const bool OK = chain->reconfigure(Aquamarine::SSwapchainOptions{
        .length   = length,
        .size     = size,
        .format   = format,
        .scanout  = m_forceLinear,
        .multigpu = m_forceLinear,
    });
    return OK ? chain : nullptr;
}

bool CWeaveController::importSlot(SSlot& slot, const SP<Aquamarine::CSwapchain>& chain, uint16_t role) {
    slot        = {};
    slot.buffer = chain->next(nullptr);
    if (!slot.buffer)
        return false;
    const auto    ATTRS = slot.buffer->dmabuf();
    SImportBuffer req{
        .bufferId = m_nextBufferId++,
        .role     = role,
        .width    = sc<uint32_t>(ATTRS.size.x),
        .height   = sc<uint32_t>(ATTRS.size.y),
        .fourcc   = ATTRS.format,
        .modifier = ATTRS.modifier,
    };
    for (int i = 0; i < ATTRS.planes; ++i) {
        req.planes.push_back({.offset = ATTRS.offsets[i], .stride = ATTRS.strides[i]});
        req.fds.push_back(dupFd(ATTRS.fds[i]));
    }
    slot.id    = req.bufferId;
    slot.state = SLOT_IMPORTING;
    return send(req);
}

bool CWeaveController::buildRings() {
    const auto MON = m_monitor.lock();
    if (!MON || !MON->m_output)
        return false;

    m_builtFor = wantedPane();
    m_pane     = m_paneSwitch.initialPane(m_builtFor, m_pane);
    if (m_pane.width <= 0) {
        LOG(Log::ERR, "{}: the helper reported no panel size", tag());
        m_ringsFailed = true;
        return false;
    }
    static auto PVIEWSCALE = CConfigValue<Config::FLOAT>("stereo_sr:view_scale");
    LOG(Log::DEBUG, "{}: weave input {}x{} ({}x{} per eye{}), woven output {}x{}{}", tag(), m_pane.width * 2, m_pane.height, m_pane.width, m_pane.height,
        *PVIEWSCALE > 0 ? ", stereo_sr:view_scale" : ", the runtime's recommendation", m_status.panelWidth, m_status.panelHeight, m_forceLinear ? ", LINEAR" : "");

    m_inputChain  = makeChain(m_inputs.size(), {m_pane.width * 2.0, sc<double>(m_pane.height)}, INPUT_FORMAT);
    m_outputChain = makeChain(m_outputs.size(), {sc<double>(m_status.panelWidth), sc<double>(m_status.panelHeight)}, OUTPUT_FORMAT);
    if (!m_inputChain || !m_outputChain) {
        LOG(Log::ERR, "{}: cannot allocate the weave rings", tag());
        m_ringsFailed = true;
        return false;
    }

    const bool OK = std::ranges::all_of(m_inputs, [this](SSlot& slot) { return importSlot(slot, m_inputChain, ROLE_INPUT); }) &&
        std::ranges::all_of(m_outputs, [this](SSlot& slot) { return importSlot(slot, m_outputChain, ROLE_OUTPUT); });
    if (!OK) {
        LOG(Log::ERR, "{}: cannot hand the weave rings to the helper", tag());
        m_ringsFailed = true;
        return false;
    }
    m_ringsReady  = false;
    m_ringsFailed = false;
    return true;
}

void CWeaveController::stepPaneSwitch() {
    reapRetired();
    if (m_status.state != STATE_READY || !m_socket.isValid())
        return;
    const auto WANTED = wantedPane();

    // no rings to keep showing: a size that could not be imported at the start gives way to a new one
    if (m_ringsFailed && WANTED != m_builtFor) {
        releaseRings(true);
        buildRings();
        return;
    }
    if (!m_ringsReady)
        return;

    auto step = m_paneSwitch.next(WANTED, m_pane);
    if (step == PANE_SWITCH_DISCARD) {
        retireSlots(m_nextInputs);
        m_nextInputChain.reset();
        reapRetired();
        step = m_paneSwitch.next(WANTED, m_pane);
        if (step == PANE_SWITCH_NONE && WANTED != m_pane)
            LOG(Log::WARN, "{}: the helper cannot use {}x{} per eye, staying at {}x{}", tag(), WANTED.width, WANTED.height, m_pane.width, m_pane.height);
    }

    if (step == PANE_SWITCH_ADOPT) {
        LOG(Log::DEBUG, "{}: weaving from {}x{} per eye now (was {}x{})", tag(), m_nextPane.width, m_nextPane.height, m_pane.width, m_pane.height);
        retireSlots(m_inputs);
        std::swap(m_inputs, m_nextInputs);
        m_inputChain = std::move(m_nextInputChain);
        m_nextInputChain.reset();
        m_pane = m_nextPane;
        // the new inputs hold no picture: the next weaving frame composites. The outputs are the
        // panel's size and stay, so until its weave is in the last woven frame keeps showing
        m_lastInput.reset();
        reapRetired();
        if (const auto MON = m_monitor.lock())
            g_pHyprRenderer->damageMonitor(MON);
        return;
    }
    if (step != PANE_SWITCH_START)
        return;

    LOG(Log::DEBUG, "{}: building weave inputs of {}x{} per eye (now {}x{})", tag(), WANTED.width, WANTED.height, m_pane.width, m_pane.height);
    m_nextPane       = WANTED;
    m_nextInputChain = makeChain(m_nextInputs.size(), {WANTED.width * 2.0, sc<double>(WANTED.height)}, INPUT_FORMAT);
    m_paneSwitch.started(WANTED);
    if (m_nextInputChain && std::ranges::all_of(m_nextInputs, [this](SSlot& slot) { return importSlot(slot, m_nextInputChain, ROLE_INPUT); }))
        return;
    LOG(Log::ERR, "{}: cannot build weave inputs of {}x{} per eye", tag(), WANTED.width, WANTED.height);
    m_paneSwitch.finished(false);
    stepPaneSwitch(); // drops them; the size is not tried again until another was wanted
}

void CWeaveController::retireSlots(std::array<SSlot, 3>& slots) {
    for (auto& s : slots) {
        if (s.id)
            m_retired.emplace_back(std::move(s));
        s = {};
    }
}

void CWeaveController::reapRetired() {
    // BUSY: the helper has not answered the weave that reads it; DONE: the GPU may still be reading.
    // RELEASE_BUFFER follows every message that names the buffer, so its import is answered by then
    std::erase_if(m_retired, [this](SSlot& s) { return s.state != SLOT_BUSY && (s.state != SLOT_DONE || fenceSignalled(s.fence)) && send(SReleaseBuffer{.bufferId = s.id}); });
}

void CWeaveController::releaseRings(bool tellHelper) {
    for (const auto& s : m_retired) {
        if (tellHelper)
            send(SReleaseBuffer{.bufferId = s.id});
    }
    m_retired.clear();
    m_paneSwitch.cancel();
    m_nextInputChain.reset();
    for (auto* ring : {&m_inputs, &m_outputs, &m_nextInputs}) {
        for (auto& s : *ring) {
            if (tellHelper && s.state != SLOT_EMPTY && s.id)
                send(SReleaseBuffer{.bufferId = s.id});
            s = {};
        }
    }
    m_inputChain.reset();
    m_outputChain.reset();
    m_ringsReady = false;
    m_lastInput.reset();
}

void CWeaveController::onImportResult(const SImportResult& res) {
    // a size change in flight: the rings in use are untouched whatever the answer
    if (const auto S = std::ranges::find(m_nextInputs, res.bufferId, &SSlot::id); S != m_nextInputs.end() && S->state == SLOT_IMPORTING) {
        S->state = res.status == STATUS_OK ? SLOT_FREE : SLOT_EMPTY;
        if (res.status != STATUS_OK)
            LOG(Log::WARN, "{}: the helper could not import buffer {}: {}", tag(), res.bufferId, res.message);
        if (std::ranges::contains(m_nextInputs, SLOT_IMPORTING, &SSlot::state))
            return;
        m_paneSwitch.finished(!std::ranges::contains(m_nextInputs, SLOT_EMPTY, &SSlot::state));
        // taken up at the start of a frame: this can run in the middle of one (waitForWeave)
        if (const auto MON = m_monitor.lock())
            g_pHyprRenderer->damageMonitor(MON);
        return;
    }

    bool known = false, pending = false, failed = false;
    for (auto* ring : {&m_inputs, &m_outputs}) {
        for (auto& s : *ring) {
            if (s.id == res.bufferId && s.state == SLOT_IMPORTING) {
                known   = true;
                s.state = res.status == STATUS_OK ? SLOT_FREE : SLOT_EMPTY;
            }
            pending = pending || s.state == SLOT_IMPORTING;
            failed  = failed || s.state == SLOT_EMPTY;
        }
    }
    if (!known)
        return;
    if (res.status != STATUS_OK)
        LOG(Log::WARN, "{}: the helper could not import buffer {}: {}", tag(), res.bufferId, res.message);
    if (pending)
        return;

    if (!failed) {
        m_ringsReady = true;
        LOG(Log::DEBUG, "{}: weave rings imported; stereo content on this output now switches the panel to 3D", tag());
        // the weave decision is taken per frame: give an idle output one to take it in
        if (const auto MON = m_monitor.lock())
            g_pHyprRenderer->damageMonitor(MON);
        return;
    }

    releaseRings(true);
    if (!m_forceLinear) {
        LOG(Log::WARN, "{}: retrying the weave rings as LINEAR", tag());
        m_forceLinear = true;
        buildRings();
        return;
    }
    LOG(Log::ERR, "{}: the helper cannot import the weave rings — the panel stays 2D", tag());
    m_ringsFailed = true;
}

bool CWeaveController::canWeave() const {
    const auto MON = m_monitor.lock();
    if (!MON || !m_ringsReady || m_ringsFailed || m_status.state != STATE_READY)
        return false;
    // the SR output is identified by its rule and its mode, never by the helper's connector
    // (a sleeping panel reports none): weave only on the panel's native mode, unrotated
    if (sc<int>(MON->m_pixelSize.x) != m_status.panelWidth || sc<int>(MON->m_pixelSize.y) != m_status.panelHeight)
        return false;
    return MON->m_transform == WL_OUTPUT_TRANSFORM_NORMAL && !MON->isMirror();
}

void CWeaveController::reapSlots() {
    for (auto& s : m_inputs) {
        if (s.state == SLOT_DONE && fenceSignalled(s.fence)) {
            s.state = SLOT_FREE;
            s.fence.reset();
        }
    }
}

// --- the frame -----------------------------------------------------------------------------

bool CWeaveController::beginFrame(bool want3D) {
    const auto   NOW = nowMs();

    static auto  PONDELAY  = CConfigValue<Config::INTEGER>("stereo_sr:lens_on_delay_ms");
    static auto  POFFDELAY = CConfigValue<Config::INTEGER>("stereo_sr:lens_off_delay_ms");
    static auto  PVRRIN3D  = CConfigValue<Config::BOOL>("stereo_sr:vrr_in_3d");
    const auto   MON       = m_monitor.lock();
    SWeavePolicy policy;
    policy.lensOnDelayMs  = *PONDELAY;
    policy.lensOffDelayMs = *POFFDELAY;
    // VRR in 3D only where the user wants VRR on this monitor; the fallback (and a monitor with VRR
    // off) keeps VRR off while weaving and for the hold after it (§5.4)
    policy.vrrIn3D = *PVRRIN3D && MON && MON->configuredVRR() != 0;
    m_state.setPolicy(policy);

    if (m_state.stalled(NOW))
        lost(std::format("no WEAVE_DONE for {} ms", policy.stallMs));

    if (MON && m_ringsReady && !m_modeWarned && !canWeave() && m_status.state == STATE_READY) {
        m_modeWarned = true;
        LOG(Log::WARN, "{}: mode {}x{} (transform {}) is not the panel's native {}x{} unrotated — staying 2D", tag(), sc<int>(MON->m_pixelSize.x), sc<int>(MON->m_pixelSize.y),
            sc<int>(MON->m_transform), m_status.panelWidth, m_status.panelHeight);
    }

    static auto PWAIT   = CConfigValue<Config::INTEGER>("stereo_sr:present_wait_us");
    m_presentWaitBudget = std::max<int64_t>(0, *PWAIT);
    m_frameWeave        = 0;

    stepPaneSwitch();

    const bool WEAVES = m_state.beginFrame(NOW, want3D, canWeave());
    m_vrrPacing       = computeVrrPacing();
    m_lastFrameUs     = nowUs(); // the re-weave deadline under VRR runs from the start of the last frame
    m_vrrSubmitNs     = 0;       // a weave whose frame was never presented (a failed commit) measures nothing

    // a woven frame is only good for the moment it was woven for: once weaving stops, finished
    // outputs go back to the ring so the next 3D session cannot open on a stale one, and the last
    // packed input no longer holds the scene (2D frames composite one pane, and not into it)
    if (!WEAVES) {
        m_lastInput.reset();
        for (auto& s : m_outputs) {
            if (s.state == SLOT_READY || (s.state == SLOT_DONE && fenceSignalled(s.fence))) {
                s.state = SLOT_FREE;
                s.fence.reset();
            }
        }
    }

    // a frame that returns before frameKind (direct scanout, nothing to render) is a full one,
    // never a re-weave of a scene it did not look at
    m_frameKind = WEAVES ? WEAVE_FRAME_FULL : WEAVE_FRAME_NONE;

    // before the frame is begun: a frame that weaves (or will, once the on delay runs out) must
    // already have dropped direct scanout and the hardware cursor. The gates follow the weave
    // state, never the damage, so a re-weave holds them exactly as long as a full frame would.
    updateGates();
    return WEAVES;
}

eWeaveFrame CWeaveController::frameKind(bool sceneChanged) {
    static auto PREWEAVE = CConfigValue<Config::BOOL>("stereo_sr:reweave");
    m_frameKind          = weaveFrameKind(m_frameKind != WEAVE_FRAME_NONE, *PREWEAVE, sceneChanged, haveReweaveSource());
    if (m_frameKind == WEAVE_FRAME_REWEAVE)
        ++m_counters.reweaves;
    return m_frameKind;
}

bool CWeaveController::stoppedWeaving() const {
    return m_state.stoppedWeaving();
}

bool CWeaveController::frameReweaves() const {
    return m_frameKind == WEAVE_FRAME_REWEAVE;
}

bool CWeaveController::haveReweaveSource() const {
    if (!m_lastInput || !m_socket.isValid())
        return false;
    const auto STATE = m_inputs[*m_lastInput].state;
    if (STATE != SLOT_FREE && STATE != SLOT_DONE && STATE != SLOT_BUSY)
        return false;
    // and the frame needs something to show if the helper misses it: a re-weave frame has no
    // composite of its own to fall back on
    return std::ranges::any_of(m_outputs, [](const SSlot& o) { return o.state == SLOT_READY || o.state == SLOT_DONE; });
}

std::optional<CWeaveController::SFrameSlots> CWeaveController::acquireSlots() {
    if (m_frameKind == WEAVE_FRAME_NONE || !m_socket.isValid())
        return std::nullopt;
    reapSlots();

    const bool            REWEAVE = m_frameKind == WEAVE_FRAME_REWEAVE;
    std::optional<size_t> in, out;
    // a re-weave reads the last packed input, unless the helper has not answered that input's
    // previous weave yet: then it is behind, and this frame shows the newest weave it has
    if (REWEAVE && m_inputs[*m_lastInput].state == SLOT_BUSY)
        return std::nullopt;
    if (REWEAVE)
        in = m_lastInput;
    for (size_t i = 0; i < m_inputs.size() && !in; ++i) {
        if (m_inputs[i].state == SLOT_FREE)
            in = i;
    }
    for (size_t i = 0; i < m_outputs.size() && !out; ++i) {
        if (m_outputs[i].state == SLOT_FREE)
            out = i;
    }
    if (!in || !out) {
        // the helper is behind: present the last woven frame again. A scene that changed and
        // could not be packed is in no input, so there is nothing to re-weave: the next frame
        // composites again (weaveFrameKind's FULL without a source).
        if (!REWEAVE)
            m_lastInput.reset();
        return std::nullopt;
    }

    return SFrameSlots{
        .input       = m_inputs[*in].buffer,
        .inputFormat = INPUT_FORMAT,
        .inputIdx    = *in,
        .outputIdx   = *out,
        .paneW       = m_pane.width,
        .paneH       = m_pane.height,
        .reweave     = REWEAVE,
    };
}

int64_t CWeaveController::scanoutNs(bool sameFrame) const {
    const auto MON     = m_monitor.lock();
    const auto REFRESH = MON && MON->m_refreshRate > 0 ? MON->m_refreshRate : 60.0;
    const auto PERIOD  = sc<int64_t>(1e9 / REFRESH);
    const auto NOWNS   = sc<int64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    const bool RECENT  = m_lastPresentNs > 0 && NOWNS >= m_lastPresentNs && NOWNS - m_lastPresentNs < 1'000'000'000;

    // VRR (§5.6): there is no vblank grid. Scanout starts as soon as the commit's GPU work is done
    // (the measured commit-to-scanout time), but not before one refresh period of the mode after
    // the last scanout. One behind: the next frame shows it, at the latest one re-weave later.
    if (m_vrrPacing) {
        const auto AT = vrrTargetPresentNs(NOWNS, RECENT ? m_lastPresentNs : 0, PERIOD, m_vrrLatencyNs.value_or(0));
        return sameFrame ? AT : AT + (vrrWeaveIntervalUs(vrrMinHz()) * 1000);
    }

    // the next vblank on the output's own clock when it presented recently, else one refresh out
    int64_t next = NOWNS + PERIOD;
    if (RECENT)
        next = m_lastPresentNs + (((NOWNS - m_lastPresentNs) / PERIOD) + 1) * PERIOD;

    // same frame: this commit is on the panel at the next vblank; one behind: the next frame's is
    return sameFrame ? next : next + PERIOD;
}

uint64_t CWeaveController::targetPresentNs(bool sameFrame) const {
    // read per weave, so a live change moves the very next one. Only the prediction moves: pacing
    // and the measured commit-to-scanout time never see the offset
    static auto POFFSET = CConfigValue<Config::INTEGER>("stereo_sr:predict_offset_us");
    const auto  SCANOUT = scanoutNs(sameFrame);
    const auto  NOWNS   = sc<int64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    return sc<uint64_t>(predictTargetNs(SCANOUT, *POFFSET, NOWNS));
}

void CWeaveController::submit(const SFrameSlots& slots, CFileDescriptor&& acquire) {
    if (!m_monitor.lock())
        return;

    auto&      in        = m_inputs[slots.inputIdx];
    auto&      out       = m_outputs[slots.outputIdx];
    const bool SAMEFRAME = m_gpuWait && m_state.presentWaitUs(m_presentWaitBudget) > 0;

    // ahead of the WEAVE on the same ordered socket: this weave already uses it
    syncAct();

    SWeave     w{
        .frameId         = ++m_frameCounter,
        .inputId         = in.id,
        .outputId        = out.id,
        .flags           = slots.reweave && m_status.protocol >= 2 ? sc<uint32_t>(WEAVE_INPUT_UNCHANGED) : 0U,
        .originX         = 0,
        .originY         = 0,
        .targetPresentNs = targetPresentNs(SAMEFRAME),
        .acquireFence    = std::move(acquire),
    };
    if (!send(w)) {
        // a full socket: this frame simply is not woven; the stall check catches a dead helper.
        // A packed scene that never reached the helper is not a re-weave source.
        if (!slots.reweave)
            m_lastInput.reset();
        return;
    }

    // a re-weave may read an input whose previous weave is still on the GPU: keep that fence, the
    // new one is merged into it when its answer comes (onWeaveDone)
    in.state    = SLOT_BUSY;
    in.frameId  = w.frameId;
    out.state   = SLOT_BUSY;
    out.frameId = w.frameId;
    if (!slots.reweave)
        m_lastInput = slots.inputIdx;
    m_frameWeave = w.frameId;
    m_sentUs.emplace_back(w.frameId, nowUs());
    m_state.onWeaveSent(nowMs());
    // its presentation, a moment from now, measures the commit-to-scanout time under VRR
    m_vrrSubmitNs = m_vrrPacing && SAMEFRAME ? sc<int64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()) : 0;
}

void CWeaveController::waitForWeave(uint64_t frameId, int64_t budgetUs) {
    // the one place the compositor waits for the helper: a bounded wait for an answer that
    // normally takes ~0.25 ms (the helper records and submits; the GPU work is waited on by the
    // GPU). Anything else that arrives meanwhile is handled as the event loop would.
    const auto DEADLINE = nowUs() + budgetUs;
    while (m_socket.isValid() && m_lastAnswered < frameId) {
        const auto LEFT = DEADLINE - nowUs();
        if (LEFT <= 0)
            break;
        pollfd     p{.fd = m_socket.get(), .events = POLLIN, .revents = 0};
        const auto TS = timespec{.tv_sec = LEFT / 1'000'000, .tv_nsec = (LEFT % 1'000'000) * 1000};
        const int  RC = ppoll(&p, 1, &TS, nullptr);
        if (RC < 0 && errno != EINTR)
            break;
        if (RC > 0)
            onSocketReadable();
    }
}

CWeaveController::SPresent CWeaveController::takePresent(bool gpuWait) {
    SPresent out;
    m_gpuWait = gpuWait;
    if (m_frameKind == WEAVE_FRAME_NONE)
        return out;

    // without a GPU-side wait the same-frame present has nothing to stand on: show only weaves the
    // GPU has finished (Phase C's one-behind path), vendor-neutral by capability
    if (gpuWait && m_frameWeave) {
        const auto BUDGET = m_state.presentWaitUs(m_presentWaitBudget);
        if (BUDGET > 0)
            waitForWeave(m_frameWeave, BUDGET);
    }

    // the newest woven output: this frame's if its answer is in, else the previous one. Its
    // release fence may still be pending; the caller's draw waits for it on the GPU.
    SSlot* newest = nullptr;
    for (auto& s : m_outputs) {
        const bool USABLE = s.state == SLOT_READY || (s.state == SLOT_DONE && (gpuWait || fenceSignalled(s.fence)));
        if (USABLE && (!newest || s.frameId > newest->frameId))
            newest = &s;
    }
    if (!newest)
        return out;

    // everything older goes back to the ring once the helper is done writing it
    for (auto& s : m_outputs) {
        if (&s == newest)
            continue;
        if (s.state == SLOT_READY || (s.state == SLOT_DONE && s.frameId < newest->frameId && fenceSignalled(s.fence))) {
            s.state = SLOT_FREE;
            s.fence.reset();
        }
    }
    if (newest->state == SLOT_DONE) {
        out.waitFence = std::move(newest->fence);
        newest->state = SLOT_READY;
    }

    if (!newest->texture)
        newest->texture = g_pHyprRenderer->createTexture(newest->buffer->dmabuf(), true);
    out.texture = newest->texture;
    out.current = m_frameWeave != 0 && newest->frameId == m_frameWeave;
    return out;
}

void CWeaveController::onWeaveDone(SWeaveDone& done) {
    m_state.onWeaveDone();
    const bool OK = done.status == STATUS_OK && (done.flags & DONE_WOVEN);
    if (!OK)
        LOG(Log::WARN, "{}: weave {} failed (status {})", tag(), done.frameId, done.status);

    // answers come in order: drop the send times up to this one, timing this one
    int64_t rtt = -1;
    while (!m_sentUs.empty() && m_sentUs.front().first <= done.frameId) {
        if (m_sentUs.front().first == done.frameId)
            rtt = nowUs() - m_sentUs.front().second;
        m_sentUs.pop_front();
    }
    if (rtt >= 0) {
        m_state.onWeaveAnswered(rtt, m_presentWaitBudget);
        m_counters.lastRttUs = sc<uint64_t>(rtt);
    }
    m_lastAnswered = std::max(m_lastAnswered, done.frameId);
    if (OK)
        m_counters.horizonUs = done.horizonUs;

    const auto INPUTDONE = [&](SSlot& s) {
        if (s.state != SLOT_BUSY || s.frameId != done.frameId)
            return;
        s.state = SLOT_DONE;
        s.fence = mergeFences(std::move(s.fence), done.releaseFence.isValid() ? dupFd(done.releaseFence.get()) : CFileDescriptor{});
    };
    std::ranges::for_each(m_inputs, INPUTDONE);
    std::ranges::for_each(m_retired, INPUTDONE);
    for (auto& s : m_outputs) {
        if (s.state != SLOT_BUSY || s.frameId != done.frameId)
            continue;
        s.state = OK ? SLOT_DONE : SLOT_FREE;
        s.fence = OK && done.releaseFence.isValid() ? std::move(done.releaseFence) : CFileDescriptor{};
    }
    m_status.tracking = done.tracking;
}

void CWeaveController::framePresented(const SPresent& presented) {
    const bool WOVEN = presented.texture != nullptr;
    if (WOVEN)
        ++m_counters.woven;
    if (presented.current)
        ++m_counters.sameFrame;

    const auto CMD = m_state.endFrame(WOVEN);
    if (CMD == LENS_CMD_NONE)
        return;
    LOG(Log::DEBUG, "{}: lens {} ({} frame on screen)", tag(), CMD == LENS_CMD_ON ? "ON" : "OFF", WOVEN ? "a woven" : "a 2D");
    send(SSetLens{.want = CMD == LENS_CMD_ON ? LENS_ON : LENS_OFF});
    // the withdrawn request may release the gates; this runs inside the render pass, so not here
    if (CMD == LENS_CMD_OFF)
        queueGateUpdate();
}

const SGateSet& CWeaveController::gates() const {
    return m_gates;
}

void CWeaveController::updateGates() {
    const auto NOW  = nowMs();
    const auto NEXT = m_state.gates(NOW);
    const auto MON  = m_monitor.lock();

    // re-armed only when the deadline moves: this runs every frame
    if (const auto AT = m_state.nextGateChangeAtMs(NOW); AT && *AT != m_gateTimerAt && m_gateTimer) {
        m_gateTimerAt = *AT;
        m_gateTimer->updateTimeout(std::chrono::milliseconds(std::max<int64_t>(1, *AT - NOW)));
    }

    if (NEXT == m_gates || !MON)
        return;

    const bool VRRCHANGED = NEXT.noVRR != m_gates.noVRR;
    LOG(Log::DEBUG, "{}: self-gates {} -> {}", tag(), gatesName(m_gates), gatesName(NEXT));
    m_gates = NEXT;

    // the lock and the candidate both read gates(): set first, then apply
    MON->updateStereoCursorLock();
    MON->recheckSolitary();
    g_pHyprRenderer->damageMonitor(MON);

    if (VRRCHANGED) {
        g_pEventLoopManager->doLater([ref = m_monitor] {
            if (const auto M = ref.lock(); M && M->m_enabled)
                Config::monitorRuleMgr()->ensureVRR(M);
        });
    }
}

void CWeaveController::queueGateUpdate() {
    g_pEventLoopManager->doLater([ref = m_monitor] {
        if (const auto M = ref.lock(); M && M->m_srWeave)
            M->m_srWeave->updateGates();
    });
}

void CWeaveController::notifyIfDue(const std::string& reason) {
    if (!m_state.takeFailureNotice(nowMs()))
        return;

    const auto MON  = m_monitor.lock();
    const auto NAME = MON ? MON->m_name : std::string{"?"};
    const auto TEXT = m_state.phase() == HELPER_DISABLED ?
        std::format("Glasses-free 3D on {}: the weave helper failed ({}). The monitor stays 2D.", NAME, reason) :
        std::format("Glasses-free 3D on {}: the weave helper keeps failing ({}). The monitor stays 2D while it retries; see the Hyprland log.", NAME, reason);
    LOG(Log::WARN, "{}: notification: {}", tag(), TEXT);
    Notification::overlay()->addNotification(TEXT, CHyprColor{}, 10000, ICON_WARNING);
}

bool CWeaveController::wantsContinuousFrames() const {
    return m_state.weaving() || m_state.transitionPending();
}

bool CWeaveController::computeVrrPacing() const {
    const auto MON = m_monitor.lock();
    if (!MON || !MON->m_output || !m_state.policy().vrrIn3D)
        return false;
    // adaptive sync as committed; an output the user created (headless, nested) has no vblank to
    // give up and counts as VRR whenever VRR is configured, as Hyprland's m_vrrActive says
    return MON->m_output->state->state().adaptiveSync || (MON->m_createdByUser && MON->m_vrrActive);
}

bool CWeaveController::vrrPacing() const {
    return m_vrrPacing;
}

double CWeaveController::vrrMinHz() const {
    static auto PMINHZ = CConfigValue<Config::INTEGER>("stereo_sr:vrr_min_hz");
    const auto  MON    = m_monitor.lock();
    // the panel's VRR range is not known here: aquamarine reports only vrr_capable, and the range
    // (EDID range limits / DisplayID adaptive-sync block, amdgpu's debugfs vrr_range) never reaches
    // the compositor. So the rate is capped at the mode's refresh and not raised to a panel minimum.
    return vrrWeaveHz(*PMINHZ, MON ? sc<double>(MON->m_refreshRate) : 0.0, std::nullopt);
}

void CWeaveController::scheduleNextFrame() {
    const auto MON = m_monitor.lock();
    if (!MON || !wantsContinuousFrames())
        return;

    // a fixed refresh: a woven picture depends on where the eyes are, so present every vblank
    if (!m_vrrPacing) {
        MON->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_RENDER_MONITOR);
        return;
    }

    // VRR: damage brings content frames at once; the timer only covers a gap longer than the
    // minimum weave interval, measured from the start of the last frame. A frame arms it only
    // when it is idle (or set later than this frame's deadline, after vrr_min_hz went up); a frame
    // that comes before it fires moves the deadline, which the timer reads when it fires
    // (onPacingTimer). One timer, so frames never stack.
    const auto WAIT = std::max<int64_t>(1, vrrReweaveWaitUs(nowUs(), m_lastFrameUs, vrrMinHz()));
    if (!m_pacingTimer->armed() || m_pacingTimer->leftUs() > sc<float>(WAIT))
        m_pacingTimer->updateTimeout(std::chrono::microseconds(WAIT));
}

void CWeaveController::onPacingTimer() {
    const auto MON = m_monitor.lock();
    if (!MON || !wantsContinuousFrames())
        return;

    m_vrrPacing = computeVrrPacing();
    if (!m_vrrPacing) {
        // VRR went away (vrr_in_3d off, a mode-2 output left fullscreen): one frame, and its tail
        // goes back to scheduling every vblank
        MON->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_RENDER_MONITOR);
        return;
    }

    const auto HZ   = vrrMinHz();
    const auto WAIT = vrrReweaveWaitUs(nowUs(), m_lastFrameUs, HZ);
    if (WAIT > 0) {
        m_pacingTimer->updateTimeout(std::chrono::microseconds(WAIT));
        return;
    }

    // nothing came for a whole interval: a frame without damage, which re-weaves (§13.7). The timer
    // is armed again as a backstop in case that frame never reaches scheduleNextFrame; when it
    // does, the next firing measures from it.
    MON->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_RENDER_MONITOR);
    m_pacingTimer->updateTimeout(std::chrono::microseconds(vrrWeaveIntervalUs(HZ)));
}

std::string CWeaveController::describe(bool json) const {
    static auto POFFSET = CConfigValue<Config::INTEGER>("stereo_sr:predict_offset_us");

    const char* HELPER = phaseName(m_state.phase());
    const char* REMOTE = stateName(m_status.state);
    const char* LENS   = lensName(m_status.lens);
    // the helper's weave thread is its main thread: read its scheduling live (docs/openxr/14-realtime-scheduling.md)
    const std::string SCHED = m_pid > 0 ? Realtime::describeLive(m_pid) : "none";
    // how frames are kept coming while weaving (§5.6): "vblank" at a fixed refresh, "vrr" under VRR in 3D
    const char*   PACING    = m_vrrPacing ? "vrr" : "vblank";
    const double  MINHZ     = vrrMinHz();
    const int64_t LATENCYUS = m_vrrLatencyNs.value_or(0) / 1000;
    const auto    ACT       = describeAct(configuredAct(), m_actState, m_status.protocol >= 3, json);
    if (json)
        return std::format(
            "\n    \"srHelper\": \"{}\",\n    \"srHelperPid\": {},\n    \"srHelperState\": \"{}\",\n    \"srWeaving\": {},\n    \"srLensRequested\": {},\n    "
            "\"srLens\": \"{}\",\n    \"srTracking\": {},\n    \"srPane\": \"{}x{}\",\n    \"srPanel\": \"{}x{}\",\n    \"srLosses\": {},\n    \"srGates\": \"{}\",\n    "
            "\"srProtocol\": {},\n    \"srFramesWoven\": {},\n    \"srSameFrame\": {},\n    \"srReweaves\": {},\n    \"srLateStreak\": {},\n    "
            "\"srRttUs\": {},\n    \"srHelperSched\": \"{}\",\n    \"srPacing\": \"{}\",\n    \"srVrrMinHz\": {:.2f},\n    \"srVrrLatencyUs\": {},\n    "
            "\"srPredictOffsetUs\": {},\n    \"srHorizonUs\": {},{}",
            HELPER, m_pid, REMOTE, m_state.weaving() ? "true" : "false", m_state.lensOnRequested() ? "true" : "false", LENS, m_status.tracking, m_pane.width, m_pane.height,
            m_status.panelWidth, m_status.panelHeight, m_state.consecutiveLosses(), gatesName(m_gates), m_status.protocol, m_counters.woven, m_counters.sameFrame,
            m_counters.reweaves, m_state.lateStreak(), m_counters.lastRttUs, SCHED, PACING, MINHZ, LATENCYUS, *POFFSET, m_counters.horizonUs, ACT);
    return std::format(
        "\n\tsr: helper {} (pid {}, {}, {}), weaving {}, lens requested {} (panel reports {}), pane {}x{} of {}x{}, gates {}, losses {}{}\n\tsr frames: woven {} "
        "(same frame {}), re-weaves {}, last answer {} us{}, pacing {}\n\tsr prediction: horizon {} us, offset {:+} us{}",
        HELPER, m_pid, REMOTE, SCHED, m_state.weaving() ? "yes" : "no", m_state.lensOnRequested() ? "on" : "off", LENS, m_pane.width, m_pane.height, m_status.panelWidth,
        m_status.panelHeight, gatesName(m_gates), m_state.consecutiveLosses(), m_lastLoss.empty() ? "" : std::format(" (last: {})", m_lastLoss), m_counters.woven,
        m_counters.sameFrame, m_counters.reweaves, m_counters.lastRttUs, m_state.lateStreak() > 0 ? std::format(", {} late in a row", m_state.lateStreak()) : "",
        m_vrrPacing ? std::format("vrr (re-weave at {:.0f} Hz or more, commit to scanout {} us)", MINHZ, LATENCYUS) : std::string{PACING}, m_counters.horizonUs, *POFFSET, ACT);
}
