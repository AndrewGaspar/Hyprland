#pragma once

// The compositor side of realtime scheduling (docs/openxr/14-realtime-scheduling.md): promotes the
// main thread once the event loop is about to run, services Realtime::scheduler() from the loop
// (announcements from the OpenXR frame thread, SIGXCPU demotions, backoff re-promotions), and
// follows misc:realtime_scheduling.

#include "../helpers/memory/Memory.hpp"
#include "../helpers/signal/Signal.hpp"

#include <string>
#include <string_view>

class CEventLoopTimer;
struct wl_event_source;

class CSchedulingManager {
  public:
    CSchedulingManager() = default;
    ~CSchedulingManager();

    // main thread, once, right before the event loop runs
    void start();
    // before the event loop goes away
    void stop();

    // the misc:realtime_scheduling value, for hypxr-srweave's --realtime
    int mode() const;
    // for hyprctl systeminfo
    std::string describe() const;

    void        service();

  private:
    void                applyConfig();
    void                armTimer(int ms);

    bool                m_started = false;
    wl_event_source*    m_source  = nullptr;
    SP<CEventLoopTimer> m_timer;
    CHyprSignalListener m_reloadListener;
    CHyprSignalListener m_propsListener;
};

namespace Scheduling {
    UP<CSchedulingManager>& mgr();
}
