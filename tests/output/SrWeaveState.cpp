// stereo:sr compositor-side state (src/output/srweave/WeaveState.hpp): lens hysteresis, the
// weave/lens ordering, helper loss → 2D, respawn backoff, stall detection, pane size.

#include <output/srweave/WeaveState.hpp>

#include <gtest/gtest.h>

using namespace SrWeave;

namespace {
    // a READY helper with rings that can weave
    CWeaveState readyState(const SWeavePolicy& p = {}) {
        CWeaveState s{p};
        EXPECT_TRUE(s.shouldSpawn(0));
        s.onSpawned(0);
        s.onReady(10);
        return s;
    }

    // run frames every `stepMs` from `from` to `to` (exclusive) and return the last answer
    bool frames(CWeaveState& s, int64_t from, int64_t to, bool want, bool can = true, int64_t stepMs = 16) {
        bool weave = false;
        for (int64_t t = from; t < to; t += stepMs) {
            weave = s.beginFrame(t, want, can);
        }
        return weave;
    }
}

TEST(SrWeaveState, RisesOnlyAfterTheOnDelay) {
    auto s = readyState();
    EXPECT_FALSE(s.beginFrame(1000, true, true));
    EXPECT_TRUE(s.transitionPending());
    EXPECT_FALSE(s.beginFrame(1249, true, true));
    EXPECT_TRUE(s.beginFrame(1250, true, true));
    EXPECT_FALSE(s.transitionPending());
}

TEST(SrWeaveState, AShortBlipNeverWeaves) {
    auto s = readyState();
    EXPECT_FALSE(frames(s, 1000, 1200, true));
    EXPECT_FALSE(s.beginFrame(1200, false, true)); // gone before 250 ms: the rise is forgotten
    EXPECT_FALSE(s.transitionPending());
    EXPECT_FALSE(frames(s, 1216, 1400, true)); // and a new rise starts its own count
    EXPECT_TRUE(s.beginFrame(1216 + 250, true, true));
}

TEST(SrWeaveState, FallsOnlyAfterTheOffDelay) {
    auto s = readyState();
    EXPECT_TRUE(frames(s, 0, 400, true));
    EXPECT_TRUE(s.beginFrame(1000, false, true));
    EXPECT_TRUE(s.transitionPending());
    EXPECT_TRUE(s.beginFrame(2499, false, true));
    EXPECT_FALSE(s.beginFrame(2500, false, true));
    EXPECT_FALSE(s.transitionPending());
}

TEST(SrWeaveState, NoFlappingUnderAFastToggle) {
    // content flickering at 10 Hz (e.g. alt-tabbing through a stereo window) must not toggle the lens
    auto s = readyState();
    EXPECT_TRUE(frames(s, 0, 400, true));
    int  changes = 0;
    bool last    = true;
    for (int64_t t = 400; t < 5000; t += 16) {
        const bool WANT = (t / 50) % 2 == 0;
        const bool W    = s.beginFrame(t, WANT, true);
        changes += W != last;
        last = W;
    }
    EXPECT_EQ(changes, 0);
    EXPECT_TRUE(last);
}

TEST(SrWeaveState, HelperNotReadyMeans2DWithoutDelay) {
    CWeaveState s;
    s.onSpawned(0);
    EXPECT_FALSE(frames(s, 0, 2000, true)); // STARTING never weaves
    s.onReady(2000);
    EXPECT_FALSE(s.beginFrame(2000, true, true)); // and READY starts the on-delay fresh
    EXPECT_TRUE(s.beginFrame(2250, true, true));
}

TEST(SrWeaveState, CannotWeaveDropsImmediately) {
    auto s = readyState();
    EXPECT_TRUE(frames(s, 0, 400, true));
    EXPECT_FALSE(s.beginFrame(400, true, false)); // e.g. the mode left the panel's native mode
    EXPECT_FALSE(s.transitionPending());
}

TEST(SrWeaveState, LensFollowsThePicture) {
    auto s = readyState();
    EXPECT_TRUE(frames(s, 0, 400, true));
    // first woven frame not ready yet: 2D was presented, so no lens
    EXPECT_EQ(s.endFrame(false), LENS_CMD_NONE);
    EXPECT_FALSE(s.lensOnRequested());
    EXPECT_EQ(s.endFrame(true), LENS_CMD_ON);
    EXPECT_EQ(s.endFrame(true), LENS_CMD_NONE); // once
    EXPECT_TRUE(s.lensOnRequested());

    // falling: still weaving during the off-delay, so a stray 2D frame does not drop the lens
    EXPECT_TRUE(s.beginFrame(500, false, true));
    EXPECT_EQ(s.endFrame(false), LENS_CMD_NONE);
    EXPECT_FALSE(s.beginFrame(2000, false, true));
    // the 2D frame is on screen first, then the lens goes off
    EXPECT_EQ(s.endFrame(false), LENS_CMD_OFF);
    EXPECT_EQ(s.endFrame(false), LENS_CMD_NONE);
}

TEST(SrWeaveState, HelperLostGoes2DAndForgetsTheLens) {
    auto s = readyState();
    EXPECT_TRUE(frames(s, 0, 400, true));
    EXPECT_EQ(s.endFrame(true), LENS_CMD_ON);
    s.onWeaveSent(400);

    s.onLost(450);
    EXPECT_EQ(s.phase(), HELPER_BACKOFF);
    EXPECT_FALSE(s.weaving());
    EXPECT_FALSE(s.lensOnRequested());
    EXPECT_EQ(s.inFlight(), 0u);
    EXPECT_FALSE(s.beginFrame(460, true, true));
    EXPECT_EQ(s.endFrame(false), LENS_CMD_NONE); // nobody to send it to; the request died with it

    // the first loss respawns at once
    EXPECT_TRUE(s.shouldSpawn(450));
    s.onSpawned(450);
    EXPECT_FALSE(s.shouldSpawn(451));
    s.onReady(900);
    EXPECT_FALSE(s.beginFrame(900, true, true));
    EXPECT_TRUE(s.beginFrame(1150, true, true));
    EXPECT_EQ(s.endFrame(true), LENS_CMD_ON); // the new helper is asked again
}

TEST(SrWeaveState, RespawnBacksOff) {
    SWeavePolicy p;
    p.backoffBaseMs = 1000;
    p.backoffMaxMs  = 8000;
    CWeaveState s{p};
    EXPECT_EQ(s.backoffDelayMs(1), 0);
    EXPECT_EQ(s.backoffDelayMs(2), 1000);
    EXPECT_EQ(s.backoffDelayMs(3), 2000);
    EXPECT_EQ(s.backoffDelayMs(4), 4000);
    EXPECT_EQ(s.backoffDelayMs(5), 8000);
    EXPECT_EQ(s.backoffDelayMs(50), 8000);

    // a helper that dies at start, over and over
    int64_t now = 0;
    for (int i = 1; i <= 6; ++i) {
        ASSERT_TRUE(s.shouldSpawn(now));
        s.onSpawned(now);
        s.onLost(now + 5);
        EXPECT_EQ(s.consecutiveLosses(), i);
        EXPECT_EQ(s.nextSpawnAtMs(), now + 5 + s.backoffDelayMs(i));
        if (s.backoffDelayMs(i) > 0) {
            EXPECT_FALSE(s.shouldSpawn(s.nextSpawnAtMs() - 1));
        }
        now = s.nextSpawnAtMs();
    }
}

TEST(SrWeaveState, AStableHelperResetsTheBackoff) {
    SWeavePolicy p;
    p.stableResetMs = 60000;
    CWeaveState s{p};
    for (int i = 0; i < 3; ++i) {
        s.onSpawned(i * 100000);
        s.onLost(i * 100000 + 10);
    }
    EXPECT_EQ(s.consecutiveLosses(), 3);
    s.onSpawned(s.nextSpawnAtMs());
    s.onReady(s.nextSpawnAtMs() + 100);
    s.onLost(s.nextSpawnAtMs() + 100 + 60000);
    EXPECT_EQ(s.consecutiveLosses(), 1);
    EXPECT_TRUE(s.shouldSpawn(s.nextSpawnAtMs()));
}

TEST(SrWeaveState, StallIsTheOldestUnansweredWeave) {
    auto s = readyState();
    s.onWeaveSent(100);
    s.onWeaveSent(116);
    EXPECT_FALSE(s.stalled(1099));
    EXPECT_TRUE(s.stalled(1100));
    s.onWeaveDone();
    EXPECT_FALSE(s.stalled(1100));
    EXPECT_TRUE(s.stalled(1116));
    s.onWeaveDone();
    s.onWeaveDone(); // a stray DONE is harmless
    EXPECT_FALSE(s.stalled(99999));
}

TEST(SrWeaveState, DisabledNeverSpawnsOrWeaves) {
    auto s = readyState();
    s.disable();
    EXPECT_FALSE(s.shouldSpawn(1'000'000));
    EXPECT_FALSE(frames(s, 0, 1000, true));
    s.onSpawned(0);
    s.onLost(0);
    EXPECT_EQ(s.phase(), HELPER_DISABLED);
}

TEST(SrWeavePaneSize, DefaultsToTheRuntimeRecommendation) {
    // Odyssey 3D: native 3840x2160, recommended texture 3840x1080 for both views
    EXPECT_EQ(paneSizeFor(3840, 2160, 3840, 1080, 0.F), (SPaneSize{1920, 1080}));
    // nothing reported: half each way
    EXPECT_EQ(paneSizeFor(3840, 2160, 0, 0, 0.F), (SPaneSize{1920, 1080}));
}

TEST(SrWeavePaneSize, OverrideAndCaps) {
    EXPECT_EQ(paneSizeFor(3840, 2160, 3840, 1080, 1.F), (SPaneSize{3840, 2160}));
    EXPECT_EQ(paneSizeFor(3840, 2160, 3840, 1080, 4.F), (SPaneSize{3840, 2160})); // capped at native
    EXPECT_EQ(paneSizeFor(3840, 2160, 3840, 1080, 0.75F), (SPaneSize{2880, 1620}));
    EXPECT_EQ(paneSizeFor(3840, 2160, 99999, 99999, 0.F), (SPaneSize{3840, 2160})); // a silly recommendation is capped
    EXPECT_EQ(paneSizeFor(3840, 2160, 3840, 1080, 0.001F), (SPaneSize{64, 64}));
    EXPECT_EQ(paneSizeFor(0, 0, 3840, 1080, 0.F), (SPaneSize{}));
    const auto ODD = paneSizeFor(3841, 2161, 0, 0, 0.F);
    EXPECT_EQ(ODD.width % 2, 0);
    EXPECT_EQ(ODD.height % 2, 0);
}

TEST(SrWeaveState, SuspendDropsTheLensWithoutAFrame) {
    auto s = readyState();
    EXPECT_TRUE(frames(s, 0, 400, true));
    EXPECT_EQ(s.endFrame(true), LENS_CMD_ON);
    ASSERT_TRUE(s.lensOnRequested());

    // DPMS off: no frames, so the off delay could never run — the lens goes now
    EXPECT_TRUE(s.suspend());
    EXPECT_FALSE(s.weaving());
    EXPECT_FALSE(s.lensOnRequested());
    EXPECT_FALSE(s.suspend()); // nothing left to withdraw

    // back on: the full on delay again, no carried-over want
    EXPECT_FALSE(s.beginFrame(10000, true, true));
    EXPECT_FALSE(s.beginFrame(10249, true, true));
    EXPECT_TRUE(s.beginFrame(10250, true, true));
}

TEST(SrWeaveCapture, ModeFollowsTheConfigAndThePicture) {
    EXPECT_EQ(captureModeFor(0, true), CAPTURE_2D);
    EXPECT_EQ(captureModeFor(0, false), CAPTURE_2D);
    EXPECT_EQ(captureModeFor(1, true), CAPTURE_SBS);
    EXPECT_EQ(captureModeFor(1, false), CAPTURE_SBS); // the panes exist whether or not a weave is on screen
    EXPECT_EQ(captureModeFor(2, true), CAPTURE_WOVEN);
    EXPECT_EQ(captureModeFor(2, false), CAPTURE_2D); // no woven image yet: the screen shows pane 0, so does the capture
    EXPECT_EQ(captureModeFor(-1, true), CAPTURE_2D);
    EXPECT_EQ(captureModeFor(3, true), CAPTURE_2D);
}

TEST(SrWeaveCapture, OnlyThe2DPictureMayBeUpdatedByDamage) {
    EXPECT_FALSE(captureNeedsFullRefresh(CAPTURE_2D));
    EXPECT_TRUE(captureNeedsFullRefresh(CAPTURE_SBS));
    EXPECT_TRUE(captureNeedsFullRefresh(CAPTURE_WOVEN));
}

TEST(SrWeaveFrame, ReweaveOnlyAnUnchangedSceneWithASource) {
    EXPECT_EQ(weaveFrameKind(false, true, false, true), WEAVE_FRAME_NONE);
    EXPECT_EQ(weaveFrameKind(false, true, true, true), WEAVE_FRAME_NONE);
    EXPECT_EQ(weaveFrameKind(true, true, false, true), WEAVE_FRAME_REWEAVE);
    EXPECT_EQ(weaveFrameKind(true, true, true, true), WEAVE_FRAME_FULL);   // damage: composite
    EXPECT_EQ(weaveFrameKind(true, true, false, false), WEAVE_FRAME_FULL); // nothing packed yet
    EXPECT_EQ(weaveFrameKind(true, false, false, true), WEAVE_FRAME_FULL); // stereo_sr:reweave = false
}

TEST(SrWeaveState, StoppedWeavingIsOneFrameAndSurvivesALoss) {
    auto s = readyState();
    EXPECT_TRUE(frames(s, 0, 400, true));
    EXPECT_FALSE(s.stoppedWeaving());
    EXPECT_TRUE(s.beginFrame(1000, false, true)); // the 1500 ms off delay starts
    EXPECT_FALSE(s.stoppedWeaving());
    EXPECT_FALSE(s.beginFrame(2500, false, true));
    EXPECT_TRUE(s.stoppedWeaving());
    EXPECT_FALSE(s.beginFrame(2516, false, true));
    EXPECT_FALSE(s.stoppedWeaving());

    // a loss mid-weave: the first 2D frame after it still knows the buffers hold woven pixels
    EXPECT_TRUE(frames(s, 3000, 3400, true));
    s.onLost(3400);
    EXPECT_FALSE(s.beginFrame(3416, true, true));
    EXPECT_TRUE(s.stoppedWeaving());
    EXPECT_FALSE(s.beginFrame(3432, true, true));
    EXPECT_FALSE(s.stoppedWeaving());
}

TEST(SrWeaveState, PresentWaitFallsBackAfterLateAnswers) {
    SWeavePolicy p;
    p.lateStreakLimit = 3;
    auto s            = readyState(p);
    EXPECT_EQ(s.presentWaitUs(4000), 4000);
    EXPECT_EQ(s.presentWaitUs(0), 0); // configured off: always one refresh behind

    s.onWeaveAnswered(300, 4000);
    EXPECT_EQ(s.lateStreak(), 0);
    s.onWeaveAnswered(9000, 4000);
    s.onWeaveAnswered(9000, 4000);
    EXPECT_EQ(s.presentWaitUs(4000), 4000); // two late: still waiting
    s.onWeaveAnswered(9000, 4000);
    EXPECT_EQ(s.lateStreak(), 3);
    EXPECT_EQ(s.presentWaitUs(4000), 0); // a slow helper no longer costs every frame the budget
    s.onWeaveAnswered(9000, 4000);
    EXPECT_EQ(s.lateStreak(), 3); // capped

    s.onWeaveAnswered(3999, 4000); // one answer in time: back to the same frame
    EXPECT_EQ(s.presentWaitUs(4000), 4000);

    s.onWeaveAnswered(9000, 4000);
    s.onLost(5000); // a new helper starts with a clean slate
    EXPECT_EQ(s.lateStreak(), 0);
}

// --- the self-gates (docs/openxr/13-stereo-sr.md §5.4) ------------------------------------

namespace {
    constexpr SGateSet NONE    = {};
    constexpr SGateSet ALL     = {.softwareCursor = true, .noScanout = true, .noVRR = true};
    constexpr SGateSet VRRONLY = {.softwareCursor = false, .noScanout = false, .noVRR = true};
}

TEST(SrWeaveGates, PureFunction) {
    SWeavePolicy p;                                           // off delay 1500, VRR hold 10000
    EXPECT_EQ(gatesFor(false, false, std::nullopt, p), NONE); // never wanted: a plain monitor
    EXPECT_EQ(gatesFor(true, false, std::nullopt, p), ALL);
    EXPECT_EQ(gatesFor(false, true, std::nullopt, p), ALL); // the lens-off frame is still composited
    EXPECT_EQ(gatesFor(false, false, 0, p), ALL);           // the on-delay window
    EXPECT_EQ(gatesFor(false, false, 1499, p), ALL);
    EXPECT_EQ(gatesFor(false, false, 1500, p), VRRONLY);
    EXPECT_EQ(gatesFor(false, false, 9999, p), VRRONLY);
    EXPECT_EQ(gatesFor(false, false, 10000, p), NONE);

    // a VRR hold shorter than the off delay never releases VRR before the cursor
    p.vrrHoldMs = 0;
    EXPECT_EQ(gatesFor(false, false, 1499, p), ALL);
    EXPECT_EQ(gatesFor(false, false, 1500, p), NONE);

    EXPECT_STREQ(gatesName(NONE), "none");
    EXPECT_STREQ(gatesName(ALL), "cursor+scanout+vrr");
    EXPECT_STREQ(gatesName(VRRONLY), "vrr");
}

TEST(SrWeaveGates, PlainUntilTheHelperCanWeave) {
    CWeaveState s;
    EXPECT_EQ(s.gates(0), NONE);
    s.onSpawned(0);
    EXPECT_FALSE(frames(s, 0, 2000, true)); // STARTING: stereo content visible, but nothing can weave
    EXPECT_EQ(s.gates(2000), NONE);
    s.onReady(2000);
    EXPECT_FALSE(s.beginFrame(2000, true, false)); // READY, rings not imported yet
    EXPECT_EQ(s.gates(2000), NONE);
    EXPECT_FALSE(s.nextGateChangeAtMs(2000).has_value());
}

TEST(SrWeaveGates, GatedFromTheFirstWantBeforeTheFirstWovenFrame) {
    auto s = readyState();
    EXPECT_EQ(s.gates(1000), NONE);
    EXPECT_FALSE(s.beginFrame(1000, true, true)); // the on delay starts...
    EXPECT_EQ(s.gates(1000), ALL);                // ...and the gates are already up
    for (int64_t t = 1016; t < 1250; t += 16) {
        EXPECT_FALSE(s.beginFrame(t, true, true));
        EXPECT_EQ(s.gates(t), ALL);
    }
    EXPECT_TRUE(s.beginFrame(1250, true, true)); // the first frame that weaves was gated all along
    EXPECT_EQ(s.gates(1250), ALL);
}

TEST(SrWeaveGates, ReleasedOnlyAfterTheLensIsWithdrawn) {
    auto s = readyState();
    EXPECT_TRUE(frames(s, 0, 400, true));
    EXPECT_EQ(s.endFrame(true), LENS_CMD_ON);

    // content gone at 400: still weaving for the off delay
    EXPECT_TRUE(frames(s, 400, 1900, false));
    EXPECT_EQ(s.gates(1899), ALL);
    EXPECT_FALSE(s.nextGateChangeAtMs(1899).has_value()); // frames drive it while weaving

    // 2D from 1900, but the lens request stands until that 2D frame is presented
    EXPECT_FALSE(s.beginFrame(1904, false, true));
    EXPECT_EQ(s.gates(1904), ALL);
    EXPECT_EQ(s.endFrame(false), LENS_CMD_OFF);
    // the last want was the frame at 384: cursor and scanout are free, VRR held
    EXPECT_EQ(s.gates(1904), VRRONLY);
    ASSERT_TRUE(s.nextGateChangeAtMs(1904).has_value());
    EXPECT_EQ(*s.nextGateChangeAtMs(1904), 384 + 10000);
    EXPECT_EQ(s.gates(384 + 10000), NONE);
    EXPECT_FALSE(s.nextGateChangeAtMs(384 + 10000).has_value());
}

TEST(SrWeaveGates, ACancelledRiseHoldsThenReleasesOnATimer) {
    auto s = readyState();
    EXPECT_FALSE(frames(s, 1000, 1100, true)); // a blip shorter than the on delay
    EXPECT_FALSE(s.beginFrame(1100, false, true));
    EXPECT_EQ(s.gates(1100), ALL);
    // no frames come in 2D: the release is a deadline, not a frame
    ASSERT_TRUE(s.nextGateChangeAtMs(1100).has_value());
    const int64_t LAST = 1096;
    EXPECT_EQ(*s.nextGateChangeAtMs(1100), LAST + 1500);
    EXPECT_EQ(s.gates(LAST + 1500), VRRONLY);
    EXPECT_EQ(*s.nextGateChangeAtMs(LAST + 1500), LAST + 10000);
}

TEST(SrWeaveGates, NoFlappingUnderAFastToggle) {
    // alt-tabbing through a stereo window at 10 Hz: the gates (cursor plane, scanout, VRR) hold
    auto s       = readyState();
    int  changes = 0;
    auto last    = s.gates(0);
    for (int64_t t = 0; t < 5000; t += 16) {
        s.beginFrame(t, (t / 50) % 2 == 0, true);
        const auto G = s.gates(t);
        changes += !(G == last);
        last = G;
    }
    EXPECT_EQ(changes, 1); // the one rise
    EXPECT_EQ(last, ALL);
}

TEST(SrWeaveGates, ALostHelperHoldsForTheOffDelayOnly) {
    auto s = readyState();
    EXPECT_TRUE(frames(s, 0, 400, true));
    EXPECT_EQ(s.endFrame(true), LENS_CMD_ON);
    s.onLost(400);
    EXPECT_EQ(s.gates(400), ALL);             // the immediate respawn usually brings it back within this
    EXPECT_FALSE(frames(s, 400, 3000, true)); // not READY: wanting does not extend the hold
    EXPECT_EQ(s.gates(3000), VRRONLY);
}

// --- the failure notice --------------------------------------------------------------------

TEST(SrWeaveNotice, NotOnAFirstRecoveredLoss) {
    auto s = readyState();
    s.onLost(1000);
    EXPECT_FALSE(s.takeFailureNotice(1000));
    s.onSpawned(1000);
    s.onReady(1500);
    EXPECT_FALSE(s.takeFailureNotice(1500));
}

TEST(SrWeaveNotice, OncePerRunOfFailuresAndRateLimited) {
    SWeavePolicy p;
    CWeaveState  s{p};
    int64_t      now     = 0;
    int          notices = 0;
    // a helper that cannot start, retried for ten minutes
    while (now < 600000) {
        if (s.shouldSpawn(now)) {
            s.onSpawned(now);
            s.onLost(now);
            notices += s.takeFailureNotice(now);
        }
        now += 100;
    }
    EXPECT_GT(s.consecutiveLosses(), 10);
    EXPECT_EQ(notices, 1); // one run of failures, one notice

    // it comes up and stays up a while: the next run may notify again, but only after the interval
    s.onSpawned(now);
    s.onReady(now);
    now += p.stableResetMs;
    s.onLost(now);
    EXPECT_FALSE(s.takeFailureNotice(now)); // one loss
    s.onSpawned(now);
    s.onLost(now + 10);
    EXPECT_TRUE(s.takeFailureNotice(now + 10)); // two in a row, and the last notice is > 5 min ago
    s.onSpawned(now + 20);
    s.onLost(now + 30);
    EXPECT_FALSE(s.takeFailureNotice(now + 30));
}

TEST(SrWeaveNotice, IntervalAppliesAcrossRuns) {
    SWeavePolicy p;
    p.stableResetMs = 1000;
    CWeaveState s{p};
    const auto  CRASHLOOP = [&](int64_t at) {
        bool any = false;
        for (int i = 0; i < 3; ++i) {
            s.onSpawned(at + i);
            s.onLost(at + i);
            any = s.takeFailureNotice(at + i) || any;
        }
        return any;
    };
    EXPECT_TRUE(CRASHLOOP(0));
    s.onSpawned(10);
    s.onReady(10);
    s.onLost(2000);                // stable: a new run
    EXPECT_FALSE(CRASHLOOP(2001)); // ...but within five minutes of the last notice
}

TEST(SrWeaveNotice, DisabledSaysSoOnce) {
    auto s = readyState();
    s.onLost(100);
    s.disable();
    EXPECT_TRUE(s.takeFailureNotice(100));
    EXPECT_FALSE(s.takeFailureNotice(400000));
}

// --- VRR in 3D (docs/openxr/13-stereo-sr.md §5.6) ------------------------------------------

namespace {
    constexpr SGateSet CURSORSCANOUT = {.softwareCursor = true, .noScanout = true, .noVRR = false};
}

TEST(SrWeaveVrrGates, VrrIn3DNeverGatesVrr) {
    SWeavePolicy p;
    p.vrrIn3D = true;
    EXPECT_EQ(gatesFor(false, false, std::nullopt, p), NONE);
    EXPECT_EQ(gatesFor(true, false, std::nullopt, p), CURSORSCANOUT); // weaving: cursor and scanout only
    EXPECT_EQ(gatesFor(false, true, std::nullopt, p), CURSORSCANOUT);
    EXPECT_EQ(gatesFor(false, false, 0, p), CURSORSCANOUT); // the on-delay window
    EXPECT_EQ(gatesFor(false, false, 1499, p), CURSORSCANOUT);
    EXPECT_EQ(gatesFor(false, false, 1500, p), NONE); // no 10 s VRR hold
    EXPECT_STREQ(gatesName(CURSORSCANOUT), "cursor+scanout");

    // the fallback (stereo_sr:vrr_in_3d = false, or VRR off for the monitor) is today's gate set
    p.vrrIn3D = false;
    EXPECT_EQ(gatesFor(true, false, std::nullopt, p), ALL);
    EXPECT_EQ(gatesFor(false, false, 1500, p), VRRONLY);
    EXPECT_EQ(gatesFor(false, false, 10000, p), NONE);
}

TEST(SrWeaveVrrGates, ReleaseHasNoVrrDeadline) {
    SWeavePolicy p;
    p.vrrIn3D = true;
    auto s    = readyState(p);
    EXPECT_TRUE(frames(s, 0, 400, true));
    EXPECT_EQ(s.gates(399), CURSORSCANOUT);
    EXPECT_EQ(s.endFrame(true), LENS_CMD_ON);
    EXPECT_TRUE(frames(s, 400, 1900, false));
    EXPECT_FALSE(s.beginFrame(1904, false, true));
    EXPECT_EQ(s.endFrame(false), LENS_CMD_OFF);
    // the last want was at 384: past the off delay everything is released at once
    EXPECT_EQ(s.gates(1904), NONE);
    EXPECT_FALSE(s.nextGateChangeAtMs(1904).has_value());

    // a cancelled rise is released by the off-delay deadline, and nothing after it
    auto c = readyState(p);
    EXPECT_FALSE(frames(c, 1000, 1100, true));
    EXPECT_FALSE(c.beginFrame(1100, false, true));
    ASSERT_TRUE(c.nextGateChangeAtMs(1100).has_value());
    EXPECT_EQ(*c.nextGateChangeAtMs(1100), 1096 + 1500);
    EXPECT_EQ(c.gates(1096 + 1500), NONE);
    EXPECT_FALSE(c.nextGateChangeAtMs(1096 + 1500).has_value());
}

TEST(SrWeaveVrr, WeaveRateIsClampedToTheVrrRange) {
    EXPECT_DOUBLE_EQ(vrrWeaveHz(60, 165.0, std::nullopt), 60.0);
    EXPECT_DOUBLE_EQ(vrrWeaveHz(60, 60.0, std::nullopt), 60.0);
    EXPECT_DOUBLE_EQ(vrrWeaveHz(200, 165.0, std::nullopt), 165.0); // never above the mode
    EXPECT_DOUBLE_EQ(vrrWeaveHz(30, 165.0, 48.0), 48.0);           // never below the panel's minimum refresh
    EXPECT_DOUBLE_EQ(vrrWeaveHz(30, 165.0, std::nullopt), 30.0);   // range unknown: the mode alone caps it
    EXPECT_DOUBLE_EQ(vrrWeaveHz(30, 40.0, 48.0), 40.0);            // a mode below the range minimum: the mode wins
    EXPECT_DOUBLE_EQ(vrrWeaveHz(0, 0.0, std::nullopt), 60.0);      // nothing known
    EXPECT_GT(vrrWeaveHz(1, 0.5, std::nullopt), 0.0);
    EXPECT_EQ(vrrWeaveIntervalUs(60.0), 16667);
    EXPECT_EQ(vrrWeaveIntervalUs(30.0), 33333);
}

TEST(SrWeaveVrr, ReweaveDeadlineFollowsTheLastFrame) {
    // the last frame (content or re-weave) at 1 s; at 60 Hz the next re-weave is due 16.667 ms later
    const int64_t LAST = 1'000'000;
    EXPECT_EQ(vrrReweaveWaitUs(LAST, LAST, 60.0), 16667);
    EXPECT_EQ(vrrReweaveWaitUs(LAST + 10'000, LAST, 60.0), 6667);
    EXPECT_EQ(vrrReweaveWaitUs(LAST + 16'500, LAST, 60.0), 0); // within the tolerance: due
    EXPECT_EQ(vrrReweaveWaitUs(LAST + 40'000, LAST, 60.0), 0); // overdue
    // a content frame at +10 ms moves the deadline: the timer that fires at +16.7 ms re-arms
    EXPECT_EQ(vrrReweaveWaitUs(LAST + 16'667, LAST + 10'000, 60.0), 10'000);
    EXPECT_EQ(vrrReweaveWaitUs(LAST, LAST, 30.0, 0), 33333);
}

TEST(SrWeaveVrr, TargetIsTheCommitPlusItsLatencyAfterTheMinimumInterval) {
    constexpr int64_t MS   = 1'000'000;
    constexpr int64_t P165 = 6'060'606; // the minimum frame interval at 165 Hz
    // idle for a while (a 60 Hz re-weave): scanout starts once the GPU is done
    EXPECT_EQ(vrrTargetPresentNs(100 * MS, 84 * MS, P165, 2 * MS), 102 * MS);
    // a content frame right after a scanout: the panel cannot start the next one sooner
    EXPECT_EQ(vrrTargetPresentNs(100 * MS, 99 * MS, P165, 2 * MS), 99 * MS + P165);
    // nothing presented yet, or no estimate yet
    EXPECT_EQ(vrrTargetPresentNs(100 * MS, 0, P165, 2 * MS), 102 * MS);
    EXPECT_EQ(vrrTargetPresentNs(100 * MS, 50 * MS, P165, 0), 100 * MS);
    EXPECT_EQ(vrrTargetPresentNs(100 * MS, 50 * MS, P165, -5), 100 * MS);
}

TEST(SrWeavePredict, OffsetMovesTheTargetAndNeverUnderflows) {
    constexpr int64_t MS  = 1'000'000;
    constexpr int64_t NOW = 100 * MS;
    // the default changes nothing, not even a target already past
    EXPECT_EQ(predictTargetNs(116 * MS, 0, NOW), 116 * MS);
    EXPECT_EQ(predictTargetNs(99 * MS, 0, NOW), 99 * MS);
    // the offset is in microseconds and signed
    EXPECT_EQ(predictTargetNs(116 * MS, 8000, NOW), 124 * MS);
    EXPECT_EQ(predictTargetNs(116 * MS, -8000, NOW), 108 * MS);
    EXPECT_EQ(predictTargetNs(116 * MS, 100'000, NOW), 216 * MS);
    // further back than now is a zero horizon, not a target in the past, below zero, or 0 ("none")
    EXPECT_EQ(predictTargetNs(116 * MS, -16'000, NOW), NOW);
    EXPECT_EQ(predictTargetNs(116 * MS, -50'000, NOW), NOW);
    EXPECT_EQ(predictTargetNs(20 * MS, -50'000, 10 * MS), 10 * MS);
}

TEST(SrWeavePredict, OffsetAppliesOnTopOfTheVrrTarget) {
    constexpr int64_t MS      = 1'000'000;
    constexpr int64_t P165    = 6'060'606;
    const int64_t     SCANOUT = vrrTargetPresentNs(100 * MS, 99 * MS, P165, 2 * MS);
    EXPECT_EQ(predictTargetNs(SCANOUT, 3000, 100 * MS), 99 * MS + P165 + 3 * MS);
    EXPECT_EQ(predictTargetNs(SCANOUT, -20'000, 100 * MS), 100 * MS);
}

TEST(SrWeaveVrr, LatencyEstimateAveragesAndDropsOutliers) {
    constexpr int64_t MAX = 50'000'000;
    auto              e   = vrrUpdateLatencyNs(std::nullopt, 2'000'000, MAX);
    ASSERT_TRUE(e.has_value());
    EXPECT_EQ(*e, 2'000'000); // the first sample is the estimate
    e = vrrUpdateLatencyNs(e, 2'800'000, MAX);
    EXPECT_EQ(*e, 2'100'000); // then 1/8 of each new sample
    EXPECT_EQ(*vrrUpdateLatencyNs(e, -1, MAX), 2'100'000);
    EXPECT_EQ(*vrrUpdateLatencyNs(e, MAX + 1, MAX), 2'100'000);
    EXPECT_FALSE(vrrUpdateLatencyNs(std::nullopt, -1, MAX).has_value());
    for (int i = 0; i < 64; ++i) {
        e = vrrUpdateLatencyNs(e, 3'000'000, MAX);
    }
    EXPECT_NEAR(static_cast<double>(*e), 3'000'000.0, 10'000.0);
}

static constexpr SPaneSize PANE_HALF = {1920, 1080};
static constexpr SPaneSize PANE_FULL = {3840, 2160};
static constexpr SPaneSize PANE_MID  = {2880, 1620};

TEST(SrWeavePaneSwitch, AnUnchangedSizeBuildsNothing) {
    CPaneSwitch sw;
    for (int i = 0; i < 5; ++i) {
        EXPECT_EQ(sw.next(PANE_HALF, PANE_HALF), PANE_SWITCH_NONE);
    }
    EXPECT_EQ(sw.next({}, PANE_HALF), PANE_SWITCH_NONE) << "no panel size known";
}

TEST(SrWeavePaneSwitch, AdoptsOnlyOnceImported) {
    CPaneSwitch sw;
    EXPECT_EQ(sw.next(PANE_FULL, PANE_HALF), PANE_SWITCH_START);
    sw.started(PANE_FULL);
    EXPECT_EQ(sw.next(PANE_FULL, PANE_HALF), PANE_SWITCH_NONE);
    sw.finished(true);
    EXPECT_EQ(sw.next(PANE_FULL, PANE_HALF), PANE_SWITCH_ADOPT);
    EXPECT_EQ(sw.next(PANE_FULL, PANE_FULL), PANE_SWITCH_NONE);
    // and back
    EXPECT_EQ(sw.next(PANE_HALF, PANE_FULL), PANE_SWITCH_START);
}

TEST(SrWeavePaneSwitch, ARunOfChangesBuildsTheFirstAndTheLast) {
    CPaneSwitch sw;
    EXPECT_EQ(sw.next(PANE_FULL, PANE_HALF), PANE_SWITCH_START);
    sw.started(PANE_FULL);
    for (int w = 1000; w < 1100; w += 2) {
        EXPECT_EQ(sw.next({w, 600}, PANE_HALF), PANE_SWITCH_NONE) << "one set in flight at most";
    }
    sw.finished(true);
    EXPECT_EQ(sw.next(PANE_MID, PANE_HALF), PANE_SWITCH_DISCARD);
    EXPECT_EQ(sw.next(PANE_MID, PANE_HALF), PANE_SWITCH_START);
    sw.started(PANE_MID);

    // back to the size in use while the other is in flight: dropped, and nothing new is built
    EXPECT_EQ(sw.next(PANE_HALF, PANE_HALF), PANE_SWITCH_NONE);
    sw.finished(true);
    EXPECT_EQ(sw.next(PANE_HALF, PANE_HALF), PANE_SWITCH_DISCARD);
    EXPECT_EQ(sw.next(PANE_HALF, PANE_HALF), PANE_SWITCH_NONE);
}

TEST(SrWeavePaneSwitch, AFailedSizeIsNotRetriedUntilAnotherWasWanted) {
    CPaneSwitch sw;
    EXPECT_EQ(sw.next(PANE_FULL, PANE_HALF), PANE_SWITCH_START);
    sw.started(PANE_FULL);
    sw.finished(false);
    EXPECT_EQ(sw.next(PANE_FULL, PANE_HALF), PANE_SWITCH_DISCARD);
    for (int i = 0; i < 5; ++i) {
        EXPECT_EQ(sw.next(PANE_FULL, PANE_HALF), PANE_SWITCH_NONE);
    }
    // a helper started now is not given the size that failed, if one worked
    EXPECT_EQ(sw.initialPane(PANE_FULL, PANE_HALF), PANE_HALF);
    EXPECT_EQ(sw.initialPane(PANE_FULL, {}), PANE_FULL);
    EXPECT_EQ(sw.initialPane(PANE_MID, PANE_HALF), PANE_MID);

    EXPECT_EQ(sw.next(PANE_HALF, PANE_HALF), PANE_SWITCH_NONE);
    EXPECT_EQ(sw.next(PANE_FULL, PANE_HALF), PANE_SWITCH_START);

    // a failure of a size nobody wants any more blames nothing
    sw.started(PANE_FULL);
    sw.finished(false);
    EXPECT_EQ(sw.next(PANE_MID, PANE_HALF), PANE_SWITCH_DISCARD);
    EXPECT_EQ(sw.next(PANE_FULL, PANE_HALF), PANE_SWITCH_START);
}

TEST(SrWeavePaneSwitch, ALostHelperTakesTheSetInFlightWithIt) {
    CPaneSwitch sw;
    EXPECT_EQ(sw.next(PANE_FULL, PANE_HALF), PANE_SWITCH_START);
    sw.started(PANE_FULL);
    sw.cancel();
    sw.finished(true); // a late answer means nothing
    EXPECT_EQ(sw.next(PANE_FULL, PANE_FULL), PANE_SWITCH_NONE);
    EXPECT_EQ(sw.next(PANE_FULL, PANE_HALF), PANE_SWITCH_START);
}
