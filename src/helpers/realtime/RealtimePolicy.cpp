#include "RealtimePolicy.hpp"

#include <algorithm>

using namespace Realtime;

std::optional<eMode> Realtime::modeFromInt(int64_t v) {
    switch (v) {
        case MODE_OFF: return MODE_OFF;
        case MODE_NICE: return MODE_NICE;
        case MODE_REALTIME: return MODE_REALTIME;
        default: return std::nullopt;
    }
}

eRealtimePath Realtime::choosePath(eProcessKind kind, const SRealtimeLimits& limits, int prio) {
    if (kind == PROCESS_ESSENTIAL && limits.rttimeHard != LIMIT_INFINITY)
        return PATH_REFUSED_HARD_LIMIT;
    if (prio > 0 && limits.rtprio >= static_cast<uint64_t>(prio)) // LIMIT_INFINITY included
        return PATH_DIRECT;
    return kind == PROCESS_ESSENTIAL ? PATH_REFUSED_NO_RTPRIO : PATH_RTKIT;
}

bool Realtime::isRefusal(eRealtimePath path) {
    return path == PATH_REFUSED_NO_RTPRIO || path == PATH_REFUSED_HARD_LIMIT;
}

eMode Realtime::helperMode(eMode configured, int losses) {
    return configured == MODE_REALTIME && losses >= MAX_REALTIME_HELPER_LOSSES ? MODE_NICE : configured;
}

SRtTimeLimits Realtime::rtTimeLimits(SRtTimeLimits current, bool viaRtkit, std::optional<uint64_t> rtkitMaxUs) {
    SRtTimeLimits out = current;
    if (viaRtkit) {
        uint64_t hard = std::min(current.hard, HARD_RTTIME_US);
        if (rtkitMaxUs && *rtkitMaxUs > 0)
            hard = std::min(hard, *rtkitMaxUs);
        out.hard = hard;
    }
    // the soft limit is what demotes us: always finite, always below the hard limit, so SIGXCPU
    // arrives well before any SIGKILL could
    out.soft = std::min(SOFT_RTTIME_US, out.hard == LIMIT_INFINITY ? SOFT_RTTIME_US : out.hard / 2);
    return out;
}

SRtTimeLimits Realtime::childRtTimeLimits(SRtTimeLimits original, SRtTimeLimits current) {
    return {.soft = std::min(original.soft, current.hard), .hard = current.hard};
}

int Realtime::clampRtPriority(int want, std::optional<int> rtkitMax) {
    int prio = std::max(want, 1);
    if (rtkitMax && *rtkitMax >= 1)
        prio = std::min(prio, *rtkitMax);
    return prio;
}

int Realtime::clampNice(int want, std::optional<int> rtkitMin) {
    int nice = std::min(want, 0);
    if (rtkitMin)
        nice = std::max(nice, std::min(*rtkitMin, 0));
    return std::max(nice, -20);
}

std::optional<CRepromoteBackoff::Clock::time_point> CRepromoteBackoff::onDemotion(Clock::time_point now) {
    ++m_total;
    while (!m_recent.empty() && now - m_recent.front() >= WINDOW) {
        m_recent.pop_front();
    }
    m_recent.push_back(now);
    if (m_gaveUp || m_recent.size() >= MAX_PER_HOUR) {
        m_gaveUp = true;
        return std::nullopt;
    }
    // 1 s, 2 s, 4 s, ... for the 1st, 2nd, 3rd demotion within the hour
    const auto SHIFT = std::min<size_t>(m_recent.size() - 1, 16);
    const auto DELAY = std::min<std::chrono::seconds>(BASE * (1LL << SHIFT), CAP);
    return now + DELAY;
}

bool CRepromoteBackoff::gaveUp() const {
    return m_gaveUp;
}

size_t CRepromoteBackoff::recentDemotions(Clock::time_point now) const {
    return std::ranges::count_if(m_recent, [now](const auto& t) { return now - t < WINDOW; });
}

uint64_t CRepromoteBackoff::totalDemotions() const {
    return m_total;
}

void CRepromoteBackoff::reset() {
    m_recent.clear();
    m_gaveUp = false;
}
