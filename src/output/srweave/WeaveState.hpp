#pragma once

// The compositor-side decisions for a `stereo:sr` monitor, as plain state over injected time
// (docs/openxr/13-stereo-sr.md §§6–7): helper lifecycle with respawn backoff, the lens hysteresis,
// the weave-before-lens / 2D-before-lens-off ordering, and stall detection. No I/O, no GL, no
// process handling — CWeaveController feeds it events and acts on its answers, and
// tests/output/SrWeaveState.cpp drives the same code with a fake clock.

#include <cstdint>
#include <deque>
#include <optional>

namespace SrWeave {
    struct SWeavePolicy {
        int64_t lensOnDelayMs  = 250;   // stereo content visible this long before the panel goes 3D
        int64_t lensOffDelayMs = 1500;  // ...and gone this long before it goes back to 2D
        int64_t backoffBaseMs  = 1000;  // the 2nd consecutive helper loss waits this, doubling after
        int64_t backoffMaxMs   = 30000; //
        int64_t stableResetMs  = 60000; // a helper READY this long forgives the earlier losses
        int64_t stallMs        = 1000;  // a WEAVE unanswered this long means the helper is wedged
        // same-frame present (§5.3 as built): this many WEAVE_DONEs in a row later than the wait
        // budget, and frames stop waiting (one refresh behind) until one arrives in time again
        int lateStreakLimit = 3;
        // VRR stays off this long after stereo content was last wanted, so a 3D film with short 2D
        // interludes does not flip adaptive sync (a commit of its own) at every lens transition
        int64_t vrrHoldMs = 10000;
        // VRR in 3D (docs/openxr/13-stereo-sr.md §5.6): VRR is configured for the monitor and
        // stereo_sr:vrr_in_3d is on. VRR then stays as the user configured it while weaving, and
        // the weave is paced by content plus a minimum rate instead of every vblank; the VRR gate
        // and its hold above apply only when this is false.
        bool    vrrIn3D           = false;
        int     notifyAfterLosses = 2;      // this many losses in a row: the respawn did not help, tell the user
        int64_t notifyIntervalMs  = 300000; // ...and never more often than this
    };

    // what one frame on a weaving output does (docs/openxr/13-stereo-sr.md §5.3)
    enum eWeaveFrame : uint8_t {
        WEAVE_FRAME_NONE = 0, // 2D: exactly a stereo:off frame
        WEAVE_FRAME_FULL,     // both panes composited, packed into a fresh input, woven
        WEAVE_FRAME_REWEAVE,  // nothing composited: the last packed input woven again for the eyes' new position
    };

    // `weaves`: CWeaveState::beginFrame's answer. `sceneChanged`: the output has damage (or a
    // forced full frame) this frame. `haveSource`: the last packed input still holds the current
    // scene and a woven frame exists to fall back on.
    eWeaveFrame weaveFrameKind(bool weaves, bool reweaveEnabled, bool sceneChanged, bool haveSource);

    // What a stereo:sr monitor gives up so that a woven frame is right (docs/openxr/13-stereo-sr.md
    // §5.4). All false is a plain monitor: hardware cursor, direct scanout, tearing and VRR as the
    // user configured them.
    struct SGateSet {
        bool softwareCursor = false; // a HW cursor plane sits on top of the weave, split between the eyes
        bool noScanout      = false; // no direct scanout, no solitary fast path (and so no tearing): the panes must be composited
        bool noVRR          = false; // the weave's eye prediction targets a fixed refresh

        bool any() const;
        bool operator==(const SGateSet&) const = default;
    };

    // The gate set as a pure function of the weave state. `msSinceWant`: how long ago a frame last
    // wanted 3D while the helper could weave; nullopt = never.
    //   - cursor and scanout: held while weaving, while the lens request stands (the 2D frame that
    //     withdraws it must be composited: it is the one that sends SET_LENS OFF), and for
    //     lensOffDelayMs after the last want — which covers the on-delay window (gated from the
    //     first frame that wants 3D, so the first woven frame never follows a scanout or a HW
    //     cursor), a rise that was cancelled (no flapping under a fast toggle) and a lost helper
    //     being respawned.
    //   - VRR: the same, but released only max(lensOffDelayMs, vrrHoldMs) after the last want;
    //     never engaged under policy.vrrIn3D (VRR stays as configured, §5.6).
    SGateSet    gatesFor(bool weaving, bool lensOnRequested, std::optional<int64_t> msSinceWant, const SWeavePolicy& policy);
    const char* gatesName(const SGateSet& gates); // "none", "cursor+scanout+vrr", "vrr"

    // --- frame pacing under VRR in 3D (docs/openxr/13-stereo-sr.md §5.6) ---
    // A weaving output under VRR presents each content frame as soon as it is ready and re-weaves on
    // its own only when no frame came for one interval at the minimum weave rate.

    // The minimum weave rate: stereo_sr:vrr_min_hz, raised to the panel's minimum refresh when that
    // is known (re-weaving slower than the panel refreshes on its own buys nothing) and capped at
    // the mode's refresh, the fastest the panel can scan out. Non-positive inputs are ignored; the
    // result is always > 0.
    double vrrWeaveHz(int64_t configuredHz, double modeHz, std::optional<double> panelMinHz);
    // the interval at `weaveHz`, in microseconds
    int64_t vrrWeaveIntervalUs(double weaveHz);
    // How long to wait before the next re-weave, given when the output last presented a frame (a
    // content frame or a re-weave): 0 = now. Within `toleranceUs` of the deadline counts as due, so a
    // timer that fires a hair early does not re-arm for a few microseconds.
    int64_t vrrReweaveWaitUs(int64_t nowUs, int64_t lastFrameUs, double weaveHz, int64_t toleranceUs = 250);
    // When a woven frame committed now is on the panel under VRR: scanout starts once its GPU work is
    // done, `latencyNs` after the commit (measured from earlier commits), but not before one minimum
    // frame interval (the mode's refresh period) after the last scanout started. `lastPresentNs` 0 =
    // unknown. CLOCK_MONOTONIC.
    int64_t vrrTargetPresentNs(int64_t nowNs, int64_t lastPresentNs, int64_t minFrameIntervalNs, int64_t latencyNs);
    // The instant the weave predicts the eyes for: `scanoutNs` (when the woven frame's scanout starts,
    // fixed refresh or VRR) moved by the user's stereo_sr:predict_offset_us. Never before `nowNs`: a
    // horizon of zero is the least there is, and a target of 0 means "none" in the protocol. A zero
    // offset returns `scanoutNs` as it is. CLOCK_MONOTONIC.
    int64_t predictTargetNs(int64_t scanoutNs, int64_t offsetUs, int64_t nowNs);
    // The commit-to-scanout estimate, updated with one measured sample (an exponential average, 1/8
    // weight). Samples outside [0, maxNs] are dropped (a frame that was not presented, a clock jump).
    std::optional<int64_t> vrrUpdateLatencyNs(std::optional<int64_t> estimateNs, int64_t sampleNs, int64_t maxNs);

    enum eHelperPhase : uint8_t {
        HELPER_STOPPED = 0, // never spawned
        HELPER_STARTING,    // spawned, not READY yet (may legitimately wait for the display)
        HELPER_READY,
        HELPER_BACKOFF, // lost; respawn at nextSpawnAtMs()
        HELPER_DISABLED,
    };

    enum eLensCommand : uint8_t {
        LENS_CMD_NONE = 0,
        LENS_CMD_ON,
        LENS_CMD_OFF,
    };

    const char* phaseName(eHelperPhase phase);

    class CWeaveState {
      public:
        explicit CWeaveState(const SWeavePolicy& policy = {});

        void                setPolicy(const SWeavePolicy& policy);
        const SWeavePolicy& policy() const;

        // --- helper lifecycle ---
        bool shouldSpawn(int64_t nowMs) const;
        void onSpawned(int64_t nowMs);
        void onReady(int64_t nowMs);
        // EOF, exit, stall, protocol error or a FAILED status: 2D at once, the helper's lens request
        // died with it, and the respawn is scheduled. The FIRST loss respawns immediately (the new
        // helper withdraws any 3D request as its first act); repeated losses back off.
        void         onLost(int64_t nowMs);
        void         disable();
        eHelperPhase phase() const;
        int          consecutiveLosses() const;
        int64_t      nextSpawnAtMs() const;
        int64_t      backoffDelayMs(int losses) const;

        // --- the frame ---
        // `want3D`: the scene predicate (stereo content visible, output on, session unlocked).
        // `canWeave`: rings imported, the mode is the panel's native mode. Returns whether THIS
        // frame packs and weaves. Rising edges wait lensOnDelayMs, falling edges lensOffDelayMs;
        // a helper that is not READY or a ring that cannot weave drops to 2D without waiting.
        bool beginFrame(int64_t nowMs, bool want3D, bool canWeave);
        // this frame does not weave, the previous one did: the scanout buffers hold woven pixels
        // the damage ring knows nothing about, so the caller repaints in full until each of them
        // has been redrawn
        bool stoppedWeaving() const;
        // after the frame went out; `presentedWoven`: the image came from the helper. The lens
        // follows the picture, never leads it: ON only once a woven frame is on screen, OFF only
        // once a 2D frame is.
        eLensCommand endFrame(bool presentedWoven);
        // the output went dark (DPMS off): no frame will come to run the off delay, so stop now.
        // Returns whether a lens request is still standing and must be withdrawn.
        bool suspend();
        bool weaving() const;
        bool lensOnRequested() const;
        // a debounce timer is running: the caller should keep frames coming until it settles
        bool transitionPending() const;

        // --- the self-gates (cursor, scanout, VRR) ---
        SGateSet gates(int64_t nowMs) const;
        // when gates(now) next changes without a frame (a hold running out); nullopt while it
        // depends on frames (weaving, a lens request standing) or nothing is held
        std::optional<int64_t> nextGateChangeAtMs(int64_t nowMs) const;

        // --- the user-visible failure notice ---
        // after onLost()/disable(): whether to show the one desktop notification for this run of
        // failures — notifyAfterLosses in a row (the immediate respawn did not help) or disabled,
        // once per run (a helper READY for stableResetMs ends a run), at most once per
        // notifyIntervalMs. A first, recovered loss never notifies.
        bool takeFailureNotice(int64_t nowMs);

        // --- weave flow control ---
        void   onWeaveSent(int64_t nowMs);
        void   onWeaveDone();
        bool   stalled(int64_t nowMs) const;
        size_t inFlight() const;

        // --- same-frame present ---
        // how long this frame may wait for its own WEAVE_DONE: `budgetUs` while the helper answers in
        // time, 0 (present the newest finished weave, one refresh behind) after lateStreakLimit late
        // answers in a row, until an answer arrives within the budget again
        int64_t presentWaitUs(int64_t budgetUs) const;
        // every WEAVE_DONE, with the time since its WEAVE was sent
        void onWeaveAnswered(int64_t rttUs, int64_t budgetUs);
        int  lateStreak() const;

      private:
        bool                decideWeaving(int64_t nowMs, bool want3D, bool canWeave);

        SWeavePolicy        m_policy;
        eHelperPhase        m_phase       = HELPER_STOPPED;
        int                 m_losses      = 0;
        int64_t             m_readySince  = 0;
        int64_t             m_nextSpawnAt = 0;

        bool                m_weaving      = false;
        bool                m_lastAnswer   = false; // beginFrame's answer, kept across a loss
        bool                m_wasWeaving   = false; // ...and the one before it
        int                 m_lateStreak   = 0;
        bool                m_lensOn       = false;
        bool                m_haveWant     = false; // m_wantSince is valid
        int64_t             m_wantSince    = 0;
        bool                m_haveUnwant   = false; // m_unwantSince is valid
        int64_t             m_unwantSince  = 0;
        bool                m_haveLastWant = false; // m_lastWantAt is valid
        int64_t             m_lastWantAt   = 0;     // the last frame that wanted 3D and could weave

        bool                m_noticeArmed     = true; // this run of failures has not been notified yet
        bool                m_haveNoticed     = false;
        int64_t             m_lastNoticeAt    = 0;
        bool                m_disabledNoticed = false;

        std::deque<int64_t> m_sentAt;
    };

    // The per-eye pane the weave input is packed at (docs/openxr/13-stereo-sr.md §5.1).
    // `viewScale` > 0 overrides: that fraction of the panel per eye. Otherwise the runtime's
    // srDisplayGetRecommendedTextureSize (both views side by side, so half its width per eye), or
    // half the panel each way when the runtime reports nothing. Always within [64, panel], even.
    struct SPaneSize {
        int  width                              = 0;
        int  height                             = 0;
        bool operator==(const SPaneSize&) const = default;
    };
    SPaneSize paneSizeFor(int panelW, int panelH, int recTexW, int recTexH, float viewScale);

    enum ePaneSwitchStep : uint8_t {
        PANE_SWITCH_NONE = 0, // the size in use is the wanted one, or an import is still in flight
        PANE_SWITCH_START,    // build inputs of the wanted size next to the ones in use, call started()
        PANE_SWITCH_ADOPT,    // the new inputs are imported and still wanted: weave from them now
        PANE_SWITCH_DISCARD,  // the new inputs failed, or another size is wanted by now: drop them, ask again
    };

    // Changing the weave-input size under a running helper (docs/openxr/13-stereo-sr.md §5.9): the old
    // inputs stay in use until the new ones are imported. At most one set is in flight, so a run of
    // changes builds the first and the last size, not every one in between.
    class CPaneSwitch {
      public:
        // `wanted`: the size the configuration implies now; `current`: the size being woven
        ePaneSwitchStep next(const SPaneSize& wanted, const SPaneSize& current);
        void            started(const SPaneSize& pane);
        // every buffer of the set in flight was answered (or could not be built: ok = false)
        void finished(bool ok);
        // the helper is gone, and the set in flight with it
        void cancel();
        // the size to build from nothing (a new helper): `wanted`, unless that is the size that failed
        // and there is a `last` one that worked
        SPaneSize initialPane(const SPaneSize& wanted, const SPaneSize& last) const;

      private:
        enum eInFlight : uint8_t {
            IDLE = 0,
            IMPORTING,
            IMPORTED,
            FAILED,
        };

        eInFlight                m_state = IDLE;
        SPaneSize                m_pane;    // the size in flight
        std::optional<SPaneSize> m_refused; // it failed: not tried again until another size was wanted
    };

    // What output captures (screencopy, image-copy-capture, XDPH screen sharing) and mirrors of a
    // weaving monitor get: `stereo_sr:capture` (docs/openxr/13-stereo-sr.md §13.6). Every value
    // keeps the monitor's own size, format and transform, which is what the capture protocols
    // advertised before the panel went 3D.
    enum eCaptureMode : uint8_t {
        CAPTURE_2D = 0, // the left eye's composite: what a 2D screen would show, and what 2D frames give
        CAPTURE_SBS,    // half side-by-side: the left eye squeezed into the left half, the right eye the right half
        CAPTURE_WOVEN,  // the lenticular image exactly as scanned out
    };

    // The capture one weaving frame produces, from the configured value and whether this frame
    // presents a woven image: a frame that shows pane 0 instead (the helper has not finished one
    // yet) captures pane 0 under `woven` as well. Out-of-range values capture 2D.
    eCaptureMode captureModeFor(int64_t configured, bool presentsWoven);
    // A capture buffer holding anything but the 2D picture must be rewritten whole by the next
    // frame, whatever that frame's damage: a 2D frame after it only redraws what changed.
    bool captureNeedsFullRefresh(eCaptureMode mode);
}
