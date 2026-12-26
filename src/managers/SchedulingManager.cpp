#include "SchedulingManager.hpp"

#include "../Compositor.hpp"
#include "../config/ConfigValue.hpp"
#include "../debug/log/Logger.hpp"
#include "../event/EventBus.hpp"
#include "../helpers/realtime/Realtime.hpp"
#include "eventLoop/EventLoopManager.hpp"
#include "eventLoop/EventLoopTimer.hpp"

#include <wayland-server-core.h>

#include <format>

UP<CSchedulingManager>& Scheduling::mgr() {
    static UP<CSchedulingManager> p = makeUnique<CSchedulingManager>();
    return p;
}

static void logRealtime(Realtime::eLogLevel level, std::string_view text) {
    LOG(level == Realtime::LOG_WARN ? Log::WARN : Log::DEBUG, "{}", text);
}

static int onNotifyReadable(int fd, uint32_t mask, void* data) {
    Scheduling::mgr()->service();
    return 0;
}

CSchedulingManager::~CSchedulingManager() {
    stop();
}

int CSchedulingManager::mode() const {
    static auto PMODE = CConfigValue<Config::INTEGER>("misc:realtime_scheduling");
    return Realtime::modeFromInt(*PMODE).value_or(Realtime::MODE_REALTIME);
}

void CSchedulingManager::start() {
    if (m_started)
        return;
    m_started = true;

    auto& sched = Realtime::scheduler();
    sched->setLogSink(logRealtime);

    m_source = wl_event_loop_add_fd(g_pCompositor->m_wlEventLoop, sched->notifyFd(), WL_EVENT_READABLE, ::onNotifyReadable, nullptr);
    m_timer  = makeShared<CEventLoopTimer>(std::nullopt, [](SP<CEventLoopTimer> self, void* data) { Scheduling::mgr()->service(); }, nullptr);
    g_pEventLoopManager->addTimer(m_timer);

    m_reloadListener = Event::bus()->m_events.config.reloaded.listen([this] { applyConfig(); });
    m_propsListener  = Event::bus()->m_events.config.props_refreshed.listen([this] { applyConfig(); });

    sched->setMode(sc<Realtime::eMode>(mode()));
    // the main thread renders and commits to KMS (KWin runs its main thread SCHED_RR with
    // RESET_ON_FORK too). Everything heavy at startup is done by now.
    sched->addCurrentThread("compositor main", Realtime::PRIO_COMPOSITOR_MAIN);
    service();
}

void CSchedulingManager::stop() {
    if (m_source) {
        wl_event_source_remove(m_source);
        m_source = nullptr;
    }
    if (m_timer && g_pEventLoopManager) {
        g_pEventLoopManager->removeTimer(m_timer);
        m_timer.reset();
    }
}

void CSchedulingManager::applyConfig() {
    Realtime::scheduler()->setMode(sc<Realtime::eMode>(mode()));
    service();
}

void CSchedulingManager::service() {
    if (!m_started)
        return;
    armTimer(Realtime::scheduler()->service());
}

void CSchedulingManager::armTimer(int ms) {
    if (!m_timer)
        return;
    if (ms < 0)
        m_timer->updateTimeout(std::nullopt);
    else
        m_timer->updateTimeout(std::chrono::milliseconds(ms));
}

std::string CSchedulingManager::describe() const {
    std::string out  = std::format("Scheduling (misc:realtime_scheduling = {}):\n", mode());
    const auto  BODY = Realtime::scheduler()->describe("  ");
    out += BODY.empty() ? "  no thread promoted\n" : BODY;
    return out;
}
