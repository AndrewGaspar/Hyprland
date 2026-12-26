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
