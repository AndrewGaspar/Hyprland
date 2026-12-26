#pragma once

// The decisions behind realtime scheduling (docs/openxr/14-realtime-scheduling.md), as pure
// functions with no syscalls so hyprland_gtests can cover them. Shared, like Realtime.hpp, by the
// compositor and hypxr-srweave: no Hyprland headers here.

#include <chrono>
#include <cstdint>
#include <deque>
#include <optional>

namespace Realtime {
    // misc:realtime_scheduling, and hypxr-srweave's --realtime
    enum eMode : uint8_t {
        MODE_OFF      = 0, // leave scheduling alone
        MODE_NICE     = 1, // nice -15 only (rtkit MakeThreadHighPriority or RLIMIT_NICE)
        MODE_REALTIME = 2, // SCHED_FIFO/RR, with the nice level as the fallback
    };

    std::optional<eMode>      modeFromInt(int64_t v);

    inline constexpr uint64_t LIMIT_INFINITY = ~0ULL; // RLIM_INFINITY on Linux

    // What a SIGKILL of this process costs. It decides whether a thread may be realtime under a
    // finite hard RLIMIT_RTTIME: the kernel checks that limit only when the thread returns to user
    // mode, the hard limit first, so one kernel call longer than it is SIGKILL with no SIGXCPU
    // before it. No handler can prevent that.
    enum eProcessKind : uint8_t {
        PROCESS_ESSENTIAL = 0, // the compositor: never realtime under a finite hard limit
        PROCESS_DISPOSABLE,    // hypxr-srweave: respawned by the compositor, may take the risk
    };

    enum eRealtimePath : uint8_t {
        PATH_DIRECT = 0,         // sched_setscheduler, allowed by RLIMIT_RTPRIO
        PATH_RTKIT,              // rtkit, which insists on a finite hard RLIMIT_RTTIME
        PATH_REFUSED_NO_RTPRIO,  // only rtkit could grant it, and the process is essential
        PATH_REFUSED_HARD_LIMIT, // the process already has a finite hard RLIMIT_RTTIME
    };

    struct SRealtimeLimits {
        uint64_t rtprio     = 0;              // RLIMIT_RTPRIO, soft
        uint64_t rttimeHard = LIMIT_INFINITY; // RLIMIT_RTTIME, hard, in µs
    };

    // How (or why not) a thread of a KIND process gets realtime priority PRIO
    eRealtimePath choosePath(eProcessKind kind, const SRealtimeLimits& limits, int prio);
    bool          isRefusal(eRealtimePath path);

    // The --realtime mode for a (re)spawned hypxr-srweave after LOSSES unexpected exits this
    // session: realtime is dropped after MAX_REALTIME_HELPER_LOSSES, so a helper the hard limit
    // keeps killing cannot loop.
    inline constexpr int MAX_REALTIME_HELPER_LOSSES = 2;
    eMode                helperMode(eMode configured, int losses);

    // The RLIMIT_RTTIME safety net. The soft limit raises SIGXCPU, which demotes the thread; the
    // hard limit is SIGKILL, so it only exists because rtkit insists on one (≤ RTTimeUSecMax), and
    // only in a PROCESS_DISPOSABLE process.
    inline constexpr uint64_t SOFT_RTTIME_US = 50'000;
    inline constexpr uint64_t HARD_RTTIME_US = 200'000;

    inline constexpr int      NICE_LEVEL = -15;

    struct SRtTimeLimits {
        uint64_t soft                                   = LIMIT_INFINITY;
        uint64_t hard                                   = LIMIT_INFINITY;
        bool     operator==(const SRtTimeLimits&) const = default;
    };

    // The RLIMIT_RTTIME to set before a thread goes realtime, from the current limits. Through
    // rtkit the hard limit must be finite and within its RTTimeUSecMax; directly (RLIMIT_RTPRIO)
    // the hard limit is left as it is, so no SIGKILL is added where none was.
    SRtTimeLimits rtTimeLimits(SRtTimeLimits current, bool viaRtkit, std::optional<uint64_t> rtkitMaxUs);

    // The limits a forked child gets: the soft limit the process started with, within the current
    // hard limit. In the compositor that one is never touched, so its children get exactly what it
    // started with; in a process that went through rtkit it can no longer be raised. Children never
    // see the 50 ms SIGXCPU meant for our threads.
    SRtTimeLimits childRtTimeLimits(SRtTimeLimits original, SRtTimeLimits current);

    // a SCHED_FIFO/RR priority within [1, rtkit's MaxRealtimePriority]
    int clampRtPriority(int want, std::optional<int> rtkitMax);
    // a nice level no lower than rtkit's MinNiceLevel (and never above 0)
    int clampNice(int want, std::optional<int> rtkitMin);

    // When to re-promote a thread the safety net demoted: exponential backoff from BASE, capped at
    // CAP, and a give-up once MAX_PER_HOUR demotions fall within an hour. Giving up is sticky until
    // reset() (a change of mode): the thread keeps its nice level.
    class CRepromoteBackoff {
      public:
        using Clock = std::chrono::steady_clock;

        static constexpr std::chrono::seconds BASE{1};
        static constexpr std::chrono::seconds CAP{120};
        static constexpr std::chrono::hours   WINDOW{1};
        static constexpr size_t               MAX_PER_HOUR = 5;

        // records a demotion at NOW; returns when to promote again, or nullopt for "gave up"
        std::optional<Clock::time_point> onDemotion(Clock::time_point now);

        bool                             gaveUp() const;
        size_t                           recentDemotions(Clock::time_point now) const;
        uint64_t                         totalDemotions() const;
        void                             reset();

      private:
        std::deque<Clock::time_point> m_recent;
        uint64_t                      m_total  = 0;
        bool                          m_gaveUp = false;
    };
}
