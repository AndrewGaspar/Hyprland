#include "WeaveState.hpp"

#include <hyprutils/memory/Casts.hpp>

#include <algorithm>
#include <cmath>

using namespace SrWeave;
using Hyprutils::Memory::sc;

const char* SrWeave::phaseName(eHelperPhase phase) {
    switch (phase) {
        case HELPER_STOPPED: return "stopped";
        case HELPER_STARTING: return "starting";
        case HELPER_READY: return "ready";
        case HELPER_BACKOFF: return "backoff";
        case HELPER_DISABLED: return "disabled";
        default: return "?";
    }
}

CWeaveState::CWeaveState(const SWeavePolicy& policy) : m_policy(policy) {
    ;
}

void CWeaveState::setPolicy(const SWeavePolicy& policy) {
    m_policy = policy;
}

const SWeavePolicy& CWeaveState::policy() const {
    return m_policy;
}

bool CWeaveState::shouldSpawn(int64_t nowMs) const {
    if (m_phase == HELPER_STOPPED)
        return true;
    return m_phase == HELPER_BACKOFF && nowMs >= m_nextSpawnAt;
}

void CWeaveState::onSpawned(int64_t nowMs) {
    if (m_phase == HELPER_DISABLED)
        return;
    m_phase      = HELPER_STARTING;
    m_readySince = nowMs;
}

void CWeaveState::onReady(int64_t nowMs) {
    if (m_phase != HELPER_STARTING)
        return;
    m_phase      = HELPER_READY;
    m_readySince = nowMs;
}

int64_t CWeaveState::backoffDelayMs(int losses) const {
    if (losses <= 1)
        return 0;
    int64_t delay = m_policy.backoffBaseMs;
    for (int i = 2; i < losses && delay < m_policy.backoffMaxMs; ++i) {
        delay *= 2;
    }
    return std::min(delay, m_policy.backoffMaxMs);
}

void CWeaveState::onLost(int64_t nowMs) {
    if (m_phase == HELPER_DISABLED)
        return;

    // a helper that ran cleanly for a while starts the count over, and a new run of failures
    // earns a new notice
    if (m_phase == HELPER_READY && nowMs - m_readySince >= m_policy.stableResetMs) {
        m_losses      = 0;
        m_noticeArmed = true;
    }
    ++m_losses;

    m_phase       = HELPER_BACKOFF;
    m_nextSpawnAt = nowMs + backoffDelayMs(m_losses);

    m_weaving    = false;
    m_lensOn     = false; // the request died with the helper; the next one starts withdrawn
    m_haveWant   = false;
    m_haveUnwant = false;
    m_sentAt.clear();
    m_lateStreak = 0;
}

bool CWeaveState::suspend() {
    const bool WASON = m_lensOn;
    m_weaving        = false;
    m_lensOn         = false;
    m_haveWant       = false;
    m_haveUnwant     = false;
    return WASON;
}

void CWeaveState::disable() {
    m_phase      = HELPER_DISABLED;
    m_weaving    = false;
    m_lensOn     = false;
    m_haveWant   = false;
    m_haveUnwant = false;
    m_sentAt.clear();
    m_lateStreak = 0;
}

eHelperPhase CWeaveState::phase() const {
    return m_phase;
}

int CWeaveState::consecutiveLosses() const {
    return m_losses;
}

int64_t CWeaveState::nextSpawnAtMs() const {
    return m_nextSpawnAt;
}

bool CWeaveState::beginFrame(int64_t nowMs, bool want3D, bool canWeave) {
    m_wasWeaving = m_lastAnswer;
    m_lastAnswer = decideWeaving(nowMs, want3D, canWeave);
    return m_lastAnswer;
}

bool CWeaveState::decideWeaving(int64_t nowMs, bool want3D, bool canWeave) {
    const bool ABLE = m_phase == HELPER_READY && canWeave;

    if (!ABLE) {
        // nothing to weave with: 2D now, no debounce, and no half-counted rise either
        m_weaving    = false;
        m_haveWant   = false;
        m_haveUnwant = false;
        return false;
    }

    if (want3D) {
        m_haveLastWant = true;
        m_lastWantAt   = nowMs;
        m_haveUnwant   = false;
        if (!m_haveWant) {
            m_haveWant  = true;
            m_wantSince = nowMs;
        }
        if (!m_weaving && nowMs - m_wantSince >= m_policy.lensOnDelayMs)
            m_weaving = true;
    } else {
        m_haveWant = false;
        if (m_weaving) {
            if (!m_haveUnwant) {
                m_haveUnwant  = true;
                m_unwantSince = nowMs;
            }
            if (nowMs - m_unwantSince >= m_policy.lensOffDelayMs) {
                m_weaving    = false;
                m_haveUnwant = false;
            }
        }
    }

    return m_weaving;
}

bool CWeaveState::stoppedWeaving() const {
    return m_wasWeaving && !m_weaving;
}

eLensCommand CWeaveState::endFrame(bool presentedWoven) {
    if (m_phase != HELPER_READY)
        return LENS_CMD_NONE;

    if (m_weaving && presentedWoven && !m_lensOn) {
        m_lensOn = true;
        return LENS_CMD_ON;
    }

    if (!m_weaving && !presentedWoven && m_lensOn) {
        m_lensOn = false;
        return LENS_CMD_OFF;
    }

    return LENS_CMD_NONE;
}

bool CWeaveState::weaving() const {
    return m_weaving;
}

bool CWeaveState::lensOnRequested() const {
    return m_lensOn;
}

bool CWeaveState::transitionPending() const {
    return (m_haveWant && !m_weaving) || (m_haveUnwant && m_weaving);
}

bool SrWeave::SGateSet::any() const {
    return softwareCursor || noScanout || noVRR;
}

SGateSet SrWeave::gatesFor(bool weaving, bool lensOnRequested, std::optional<int64_t> msSinceWant, const SWeavePolicy& policy) {
    const bool    STANDING = weaving || lensOnRequested;
    const int64_t VRRHOLD  = std::max(policy.lensOffDelayMs, policy.vrrHoldMs);
    const bool    HELD     = STANDING || (msSinceWant && *msSinceWant < policy.lensOffDelayMs);
    return {
        .softwareCursor = HELD,
        .noScanout      = HELD,
        .noVRR          = !policy.vrrIn3D && (STANDING || (msSinceWant && *msSinceWant < VRRHOLD)),
    };
}

double SrWeave::vrrWeaveHz(int64_t configuredHz, double modeHz, std::optional<double> panelMinHz) {
    double hz = configuredHz > 0 ? sc<double>(configuredHz) : 60.0;
    if (panelMinHz && *panelMinHz > 0)
        hz = std::max(hz, *panelMinHz);
    if (modeHz > 0)
        hz = std::min(hz, modeHz);
    return std::max(hz, 1.0);
}

int64_t SrWeave::vrrWeaveIntervalUs(double weaveHz) {
    return sc<int64_t>(std::llround(1e6 / std::max(weaveHz, 1.0)));
}

int64_t SrWeave::vrrReweaveWaitUs(int64_t nowUs, int64_t lastFrameUs, double weaveHz, int64_t toleranceUs) {
    const int64_t LEFT = lastFrameUs + vrrWeaveIntervalUs(weaveHz) - nowUs;
    return LEFT <= toleranceUs ? 0 : LEFT;
}

int64_t SrWeave::vrrTargetPresentNs(int64_t nowNs, int64_t lastPresentNs, int64_t minFrameIntervalNs, int64_t latencyNs) {
    const int64_t READY = nowNs + std::max<int64_t>(0, latencyNs);
    if (lastPresentNs <= 0)
        return READY;
    return std::max(READY, lastPresentNs + std::max<int64_t>(0, minFrameIntervalNs));
}

int64_t SrWeave::predictTargetNs(int64_t scanoutNs, int64_t offsetUs, int64_t nowNs) {
    if (offsetUs == 0)
        return scanoutNs;
    return std::max(scanoutNs + (offsetUs * 1000), nowNs);
}

std::optional<int64_t> SrWeave::vrrUpdateLatencyNs(std::optional<int64_t> estimateNs, int64_t sampleNs, int64_t maxNs) {
    if (sampleNs < 0 || sampleNs > maxNs)
        return estimateNs;
    if (!estimateNs)
        return sampleNs;
    return *estimateNs + ((sampleNs - *estimateNs) / 8);
}

const char* SrWeave::gatesName(const SGateSet& gates) {
    if (gates.softwareCursor && gates.noScanout && gates.noVRR)
        return "cursor+scanout+vrr";
    if (!gates.any())
        return "none";
    if (gates == SGateSet{.softwareCursor = false, .noScanout = false, .noVRR = true})
        return "vrr";
    if (gates == SGateSet{.softwareCursor = true, .noScanout = true, .noVRR = false})
        return "cursor+scanout";
    return "partial";
}

SGateSet CWeaveState::gates(int64_t nowMs) const {
    return gatesFor(m_weaving, m_lensOn, m_haveLastWant ? std::optional<int64_t>{nowMs - m_lastWantAt} : std::nullopt, m_policy);
}

std::optional<int64_t> CWeaveState::nextGateChangeAtMs(int64_t nowMs) const {
    if (m_weaving || m_lensOn || !m_haveLastWant)
        return std::nullopt;
    // under VRR in 3D nothing is held for VRR, so the off delay is the only deadline
    const int64_t VRRHOLD = m_policy.vrrIn3D ? m_policy.lensOffDelayMs : std::max(m_policy.lensOffDelayMs, m_policy.vrrHoldMs);
    for (const int64_t AT : {m_lastWantAt + m_policy.lensOffDelayMs, m_lastWantAt + VRRHOLD}) {
        if (AT > nowMs)
            return AT;
    }
    return std::nullopt;
}

bool CWeaveState::takeFailureNotice(int64_t nowMs) {
    // disabled is final until a restart: said once, whatever was said before
    if (m_phase == HELPER_DISABLED) {
        if (m_disabledNoticed)
            return false;
        m_disabledNoticed = true;
    } else if (!m_noticeArmed || m_losses < m_policy.notifyAfterLosses || (m_haveNoticed && nowMs - m_lastNoticeAt < m_policy.notifyIntervalMs))
        return false;

    m_noticeArmed  = false;
    m_haveNoticed  = true;
    m_lastNoticeAt = nowMs;
    return true;
}

void CWeaveState::onWeaveSent(int64_t nowMs) {
    m_sentAt.push_back(nowMs);
}

void CWeaveState::onWeaveDone() {
    if (!m_sentAt.empty())
        m_sentAt.pop_front();
}

bool CWeaveState::stalled(int64_t nowMs) const {
    return !m_sentAt.empty() && nowMs - m_sentAt.front() >= m_policy.stallMs;
}

size_t CWeaveState::inFlight() const {
    return m_sentAt.size();
}

int64_t CWeaveState::presentWaitUs(int64_t budgetUs) const {
    if (budgetUs <= 0 || m_lateStreak >= m_policy.lateStreakLimit)
        return 0;
    return budgetUs;
}

void CWeaveState::onWeaveAnswered(int64_t rttUs, int64_t budgetUs) {
    if (budgetUs > 0 && rttUs > budgetUs)
        m_lateStreak = std::min(m_lateStreak + 1, m_policy.lateStreakLimit);
    else
        m_lateStreak = 0;
}

int CWeaveState::lateStreak() const {
    return m_lateStreak;
}

eWeaveFrame SrWeave::weaveFrameKind(bool weaves, bool reweaveEnabled, bool sceneChanged, bool haveSource) {
    if (!weaves)
        return WEAVE_FRAME_NONE;
    if (reweaveEnabled && !sceneChanged && haveSource)
        return WEAVE_FRAME_REWEAVE;
    return WEAVE_FRAME_FULL;
}

static int roundEven(double v) {
    return sc<int>(std::lround(v / 2.0)) * 2;
}

SPaneSize SrWeave::paneSizeFor(int panelW, int panelH, int recTexW, int recTexH, float viewScale) {
    if (panelW <= 0 || panelH <= 0)
        return {};

    double w = 0, h = 0;
    if (viewScale > 0.F) {
        const double S = std::min(viewScale, 1.F);
        w              = panelW * S;
        h              = panelH * S;
    } else if (recTexW > 0 && recTexH > 0) {
        w = recTexW / 2.0;
        h = recTexH;
    } else {
        w = panelW / 2.0;
        h = panelH / 2.0;
    }

    // even (chroma-free formats do not care, but the helper's viewport math and every scaler do)
    const auto EVEN = [](double v, int hi) { return std::clamp(roundEven(v), std::min(64, hi), hi); };
    return {.width = EVEN(w, panelW), .height = EVEN(h, panelH)};
}

ePaneSwitchStep CPaneSwitch::next(const SPaneSize& wanted, const SPaneSize& current) {
    if (m_refused && wanted != *m_refused)
        m_refused.reset();

    switch (m_state) {
        case IMPORTING: return PANE_SWITCH_NONE;
        case FAILED:
            m_state = IDLE;
            if (wanted == m_pane)
                m_refused = m_pane;
            return PANE_SWITCH_DISCARD;
        case IMPORTED: m_state = IDLE; return wanted == m_pane ? PANE_SWITCH_ADOPT : PANE_SWITCH_DISCARD;
        default: break;
    }

    if (wanted.width <= 0 || wanted == current || wanted == m_refused)
        return PANE_SWITCH_NONE;
    return PANE_SWITCH_START;
}

void CPaneSwitch::started(const SPaneSize& pane) {
    m_pane  = pane;
    m_state = IMPORTING;
}

void CPaneSwitch::finished(bool ok) {
    if (m_state == IMPORTING)
        m_state = ok ? IMPORTED : FAILED;
}

void CPaneSwitch::cancel() {
    m_state = IDLE;
}

SPaneSize CPaneSwitch::initialPane(const SPaneSize& wanted, const SPaneSize& last) const {
    return wanted == m_refused && last.width > 0 ? last : wanted;
}

SrWeave::eCaptureMode SrWeave::captureModeFor(int64_t configured, bool presentsWoven) {
    switch (configured) {
        case CAPTURE_SBS: return CAPTURE_SBS;
        case CAPTURE_WOVEN: return presentsWoven ? CAPTURE_WOVEN : CAPTURE_2D;
        default: return CAPTURE_2D;
    }
}

bool SrWeave::captureNeedsFullRefresh(eCaptureMode mode) {
    return mode != CAPTURE_2D;
}
