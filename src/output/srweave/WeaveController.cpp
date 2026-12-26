#include "WeaveController.hpp"
#include "Transport.hpp"

#include "../Monitor.hpp"
#include "../../Compositor.hpp"
#include "../../config/ConfigValue.hpp"
#include "../../config/shared/monitor/MonitorRuleManager.hpp"
#include "../../debug/log/Logger.hpp"
#include "../../helpers/time/Time.hpp"
#include "../../managers/eventLoop/EventLoopManager.hpp"
#include "../../managers/eventLoop/EventLoopTimer.hpp"
#include "../../notification/NotificationOverlay.hpp"
#include "../../render/Renderer.hpp"
#include "../../render/Texture.hpp"

#include <aquamarine/allocator/Swapchain.hpp>
#include <aquamarine/backend/Backend.hpp>
#include <aquamarine/buffer/Buffer.hpp>

#include <drm_fourcc.h>
#include <fcntl.h>
#include <poll.h>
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

    LOG(Log::DEBUG, "{}: stereo:sr enabled, starting the weave helper", tag());
    spawn();
}

CWeaveController::~CWeaveController() {
    try {
        if (m_spawnTimer && g_pEventLoopManager)
            g_pEventLoopManager->removeTimer(m_spawnTimer);
        if (m_gateTimer && g_pEventLoopManager)
            g_pEventLoopManager->removeTimer(m_gateTimer);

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
    std::vector<char*>       argv;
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

    m_state.onLost(nowMs());
    terminateHelper(std::move(m_pidfd));
    releaseRings(false);
    teardownProcess();
    m_status = {};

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

// --- rings ---------------------------------------------------------------------------------

bool CWeaveController::buildRings() {
    const auto MON = m_monitor.lock();
    if (!MON || !MON->m_output)
        return false;

    static auto PVIEWSCALE = CConfigValue<Config::FLOAT>("stereo_sr:view_scale");
    m_pane                 = paneSizeFor(m_status.panelWidth, m_status.panelHeight, m_status.recTexWidth, m_status.recTexHeight, *PVIEWSCALE);
    if (m_pane.width <= 0) {
        LOG(Log::ERR, "{}: the helper reported no panel size", tag());
        m_ringsFailed = true;
        return false;
    }
    LOG(Log::DEBUG, "{}: weave input {}x{} ({}x{} per eye{}), woven output {}x{}{}", tag(), m_pane.width * 2, m_pane.height, m_pane.width, m_pane.height,
        *PVIEWSCALE > 0 ? ", stereo_sr:view_scale" : ", the runtime's recommendation", m_status.panelWidth, m_status.panelHeight, m_forceLinear ? ", LINEAR" : "");

    const auto BACKEND   = MON->m_output->getBackend();
    const auto ALLOCATOR = BACKEND->preferredAllocator();
    const auto PRIMARY   = BACKEND->getPrimary();
    m_inputChain         = Aquamarine::CSwapchain::create(ALLOCATOR, PRIMARY ? PRIMARY.lock() : BACKEND);
    m_outputChain        = Aquamarine::CSwapchain::create(ALLOCATOR, PRIMARY ? PRIMARY.lock() : BACKEND);

    const bool INOK  = m_inputChain->reconfigure(Aquamarine::SSwapchainOptions{
        .length   = m_inputs.size(),
        .size     = {m_pane.width * 2.0, sc<double>(m_pane.height)},
        .format   = INPUT_FORMAT,
        .scanout  = false,
        .multigpu = m_forceLinear,
    });
    const bool OUTOK = m_outputChain->reconfigure(Aquamarine::SSwapchainOptions{
        .length   = m_outputs.size(),
        .size     = {sc<double>(m_status.panelWidth), sc<double>(m_status.panelHeight)},
        .format   = OUTPUT_FORMAT,
        .scanout  = false,
        .multigpu = m_forceLinear,
    });
    if (!INOK || !OUTOK) {
        LOG(Log::ERR, "{}: cannot allocate the weave rings", tag());
        m_ringsFailed = true;
        return false;
    }

    const auto IMPORT = [&](SSlot& slot, const SP<Aquamarine::CSwapchain>& chain, uint16_t role) {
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
    };

    bool ok = true;
    for (auto& s : m_inputs) {
        ok = ok && IMPORT(s, m_inputChain, ROLE_INPUT);
    }
    for (auto& s : m_outputs) {
        ok = ok && IMPORT(s, m_outputChain, ROLE_OUTPUT);
    }
    if (!ok) {
        LOG(Log::ERR, "{}: cannot hand the weave rings to the helper", tag());
        m_ringsFailed = true;
        return false;
    }
    m_ringsReady  = false;
    m_ringsFailed = false;
    return true;
}

void CWeaveController::releaseRings(bool tellHelper) {
    for (auto* ring : {&m_inputs, &m_outputs}) {
        for (auto& s : *ring) {
            if (tellHelper && s.state != SLOT_EMPTY && s.id)
                send(SReleaseBuffer{.bufferId = s.id});
            s = {};
        }
    }
    m_inputChain.reset();
    m_outputChain.reset();
    m_ringsReady = false;
}

void CWeaveController::onImportResult(const SImportResult& res) {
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
    SWeavePolicy policy;
    policy.lensOnDelayMs  = *PONDELAY;
    policy.lensOffDelayMs = *POFFDELAY;
    m_state.setPolicy(policy);

    if (m_state.stalled(NOW))
        lost(std::format("no WEAVE_DONE for {} ms", policy.stallMs));

    const auto MON = m_monitor.lock();
    if (MON && m_ringsReady && !m_modeWarned && !canWeave() && m_status.state == STATE_READY) {
        m_modeWarned = true;
        LOG(Log::WARN, "{}: mode {}x{} (transform {}) is not the panel's native {}x{} unrotated — staying 2D", tag(), sc<int>(MON->m_pixelSize.x), sc<int>(MON->m_pixelSize.y),
            sc<int>(MON->m_transform), m_status.panelWidth, m_status.panelHeight);
    }

    m_frameWeaves = m_state.beginFrame(NOW, want3D, canWeave());

    // a woven frame is only good for the moment it was woven for: once weaving stops, finished
    // outputs go back to the ring so the next 3D session cannot open on a stale one
    if (!m_frameWeaves) {
        for (auto& s : m_outputs) {
            if (s.state == SLOT_READY || (s.state == SLOT_DONE && fenceSignalled(s.fence))) {
                s.state = SLOT_FREE;
                s.fence.reset();
            }
        }
    }

    // before the frame is begun: a frame that weaves (or will, once the on delay runs out) must
    // already have dropped direct scanout and the hardware cursor
    updateGates();
    return m_frameWeaves;
}

std::optional<CWeaveController::SFrameSlots> CWeaveController::acquireSlots() {
    if (!m_frameWeaves || !m_socket.isValid())
        return std::nullopt;
    reapSlots();

    std::optional<size_t> in, out;
    for (size_t i = 0; i < m_inputs.size() && !in; ++i) {
        if (m_inputs[i].state == SLOT_FREE)
            in = i;
    }
    for (size_t i = 0; i < m_outputs.size() && !out; ++i) {
        if (m_outputs[i].state == SLOT_FREE)
            out = i;
    }
    if (!in || !out)
        return std::nullopt; // the helper is behind: present the last woven frame again

    return SFrameSlots{.input = m_inputs[*in].buffer, .inputFormat = INPUT_FORMAT, .inputIdx = *in, .outputIdx = *out, .paneW = m_pane.width, .paneH = m_pane.height};
}

SP<Render::ITexture> CWeaveController::presentableTexture() {
    if (!m_frameWeaves)
        return nullptr;

    // promote the newest finished output; everything older goes back to the ring
    SSlot* newest = nullptr;
    for (auto& s : m_outputs) {
        if (s.state == SLOT_DONE && fenceSignalled(s.fence) && (!newest || s.frameId > newest->frameId))
            newest = &s;
    }
    if (newest) {
        for (auto& s : m_outputs) {
            if (&s == newest)
                continue;
            if ((s.state == SLOT_READY) || (s.state == SLOT_DONE && s.frameId < newest->frameId && fenceSignalled(s.fence))) {
                s.state = SLOT_FREE;
                s.fence.reset();
            }
        }
        newest->state = SLOT_READY;
        newest->fence.reset();
    }

    for (auto& s : m_outputs) {
        if (s.state != SLOT_READY)
            continue;
        if (!s.texture)
            s.texture = g_pHyprRenderer->createTexture(s.buffer->dmabuf(), true);
        return s.texture;
    }
    return nullptr;
}

void CWeaveController::submit(const SFrameSlots& slots, CFileDescriptor&& acquire) {
    const auto MON = m_monitor.lock();
    if (!MON)
        return;

    auto& in  = m_inputs[slots.inputIdx];
    auto& out = m_outputs[slots.outputIdx];

    // C1 presents this weave one refresh from now
    const double REFRESH = MON->m_refreshRate > 0 ? MON->m_refreshRate : 60.0;
    const auto   PERIOD  = sc<uint64_t>(1e9 / REFRESH);
    const auto   NOWNS   = sc<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());

    SWeave       w{
        .frameId         = ++m_frameCounter,
        .inputId         = in.id,
        .outputId        = out.id,
        .originX         = 0,
        .originY         = 0,
        .targetPresentNs = NOWNS + (2 * PERIOD),
        .acquireFence    = std::move(acquire),
    };
    if (!send(w))
        return; // a full socket: this frame simply is not woven; the stall check catches a dead helper

    in.state    = SLOT_BUSY;
    in.frameId  = w.frameId;
    out.state   = SLOT_BUSY;
    out.frameId = w.frameId;
    m_state.onWeaveSent(nowMs());
}

void CWeaveController::onWeaveDone(SWeaveDone& done) {
    m_state.onWeaveDone();
    const bool OK = done.status == STATUS_OK && (done.flags & DONE_WOVEN);
    if (!OK)
        LOG(Log::WARN, "{}: weave {} failed (status {})", tag(), done.frameId, done.status);

    for (auto& s : m_inputs) {
        if (s.state != SLOT_BUSY || s.frameId != done.frameId)
            continue;
        s.state = SLOT_DONE;
        s.fence = done.releaseFence.isValid() ? dupFd(done.releaseFence.get()) : CFileDescriptor{};
    }
    for (auto& s : m_outputs) {
        if (s.state != SLOT_BUSY || s.frameId != done.frameId)
            continue;
        s.state = OK ? SLOT_DONE : SLOT_FREE;
        s.fence = OK && done.releaseFence.isValid() ? std::move(done.releaseFence) : CFileDescriptor{};
    }
    m_status.tracking = done.tracking;
}

void CWeaveController::framePresented(bool woven) {
    const auto CMD = m_state.endFrame(woven);
    if (CMD == LENS_CMD_NONE)
        return;
    LOG(Log::DEBUG, "{}: lens {} ({} frame on screen)", tag(), CMD == LENS_CMD_ON ? "ON" : "OFF", woven ? "a woven" : "a 2D");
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

std::string CWeaveController::describe(bool json) const {
    const char* HELPER = phaseName(m_state.phase());
    const char* REMOTE = stateName(m_status.state);
    const char* LENS   = lensName(m_status.lens);
    if (json)
        return std::format("\n    \"srHelper\": \"{}\",\n    \"srHelperPid\": {},\n    \"srHelperState\": \"{}\",\n    \"srWeaving\": {},\n    \"srLensRequested\": {},\n    "
                           "\"srLens\": \"{}\",\n    \"srTracking\": {},\n    \"srPane\": \"{}x{}\",\n    \"srPanel\": \"{}x{}\",\n    \"srLosses\": {},\n    \"srGates\": \"{}\",",
                           HELPER, m_pid, REMOTE, m_state.weaving() ? "true" : "false", m_state.lensOnRequested() ? "true" : "false", LENS, m_status.tracking, m_pane.width,
                           m_pane.height, m_status.panelWidth, m_status.panelHeight, m_state.consecutiveLosses(), gatesName(m_gates));
    return std::format("\n\tsr: helper {} (pid {}, {}), weaving {}, lens requested {} (panel reports {}), pane {}x{} of {}x{}, gates {}, losses {}{}", HELPER, m_pid, REMOTE,
                       m_state.weaving() ? "yes" : "no", m_state.lensOnRequested() ? "on" : "off", LENS, m_pane.width, m_pane.height, m_status.panelWidth, m_status.panelHeight,
                       gatesName(m_gates), m_state.consecutiveLosses(), m_lastLoss.empty() ? "" : std::format(" (last: {})", m_lastLoss));
}
