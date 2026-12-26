#include <helpers/realtime/RealtimePolicy.hpp>
#include <helpers/realtime/Realtime.hpp>

#include <gtest/gtest.h>
#include <hyprutils/memory/Casts.hpp>

#include <sys/syscall.h>
#include <unistd.h>

using namespace Realtime;
using Clock = CRepromoteBackoff::Clock;

TEST(RealtimePolicy, modeFromInt) {
    EXPECT_EQ(modeFromInt(0), MODE_OFF);
    EXPECT_EQ(modeFromInt(1), MODE_NICE);
    EXPECT_EQ(modeFromInt(2), MODE_REALTIME);
    EXPECT_EQ(modeFromInt(3), std::nullopt);
    EXPECT_EQ(modeFromInt(-1), std::nullopt);
}

// rtkit refuses a process whose hard RLIMIT_RTTIME is unlimited or above RTTimeUSecMax
TEST(RealtimePolicy, rtkitNeedsAFiniteHardLimit) {
    const auto L = rtTimeLimits({}, true, 200'000);
    EXPECT_EQ(L.hard, 200'000U);
    EXPECT_EQ(L.soft, SOFT_RTTIME_US);
    EXPECT_LT(L.soft, L.hard);
}

TEST(RealtimePolicy, rtkitMaxBelowOursWins) {
    const auto L = rtTimeLimits({}, true, 80'000);
    EXPECT_EQ(L.hard, 80'000U);
    EXPECT_EQ(L.soft, 40'000U); // half the hard limit: SIGXCPU always well before SIGKILL
}

TEST(RealtimePolicy, rtkitUnknownMaxUsesOurs) {
    EXPECT_EQ(rtTimeLimits({}, true, std::nullopt).hard, HARD_RTTIME_US);
    EXPECT_EQ(rtTimeLimits({}, true, 0).hard, HARD_RTTIME_US);
}

TEST(RealtimePolicy, existingLowerHardLimitIsKept) {
    const auto L = rtTimeLimits({.soft = 10'000, .hard = 30'000}, true, 200'000);
    EXPECT_EQ(L.hard, 30'000U);
    EXPECT_EQ(L.soft, 15'000U);
}

// with RLIMIT_RTPRIO we go realtime ourselves: no hard limit (no SIGKILL) is added
TEST(RealtimePolicy, directKeepsAnUnlimitedHardLimit) {
    const auto L = rtTimeLimits({}, false, 200'000);
    EXPECT_EQ(L.hard, LIMIT_INFINITY);
    EXPECT_EQ(L.soft, SOFT_RTTIME_US);
}

TEST(RealtimePolicy, idempotent) {
    const auto ONCE  = rtTimeLimits({}, true, 200'000);
    const auto TWICE = rtTimeLimits(ONCE, true, 200'000);
    EXPECT_EQ(ONCE, TWICE);
}

TEST(RealtimePolicy, childLimits) {
    // the process started unlimited; the hard limit was lowered for rtkit and cannot go back up
    const auto C = childRtTimeLimits({}, {.soft = 50'000, .hard = 200'000});
    EXPECT_EQ(C.soft, 200'000U);
    EXPECT_EQ(C.hard, 200'000U);
    // direct path: everything unlimited again
    EXPECT_EQ(childRtTimeLimits({}, {.soft = 50'000, .hard = LIMIT_INFINITY}), SRtTimeLimits{});
    // a start soft limit below the hard one survives
    EXPECT_EQ(childRtTimeLimits({.soft = 5'000, .hard = LIMIT_INFINITY}, {.soft = 50'000, .hard = 200'000}).soft, 5'000U);
}

TEST(RealtimePolicy, clampRtPriority) {
    EXPECT_EQ(clampRtPriority(10, 20), 10);
    EXPECT_EQ(clampRtPriority(88, 20), 20);
    EXPECT_EQ(clampRtPriority(0, 20), 1);
    EXPECT_EQ(clampRtPriority(12, std::nullopt), 12);
    EXPECT_EQ(clampRtPriority(12, 0), 12); // a nonsense maximum is ignored
}

TEST(RealtimePolicy, clampNice) {
    EXPECT_EQ(clampNice(-15, -15), -15);
    EXPECT_EQ(clampNice(-15, -10), -10);
    EXPECT_EQ(clampNice(-15, std::nullopt), -15);
    EXPECT_EQ(clampNice(5, -15), 0);
    EXPECT_EQ(clampNice(-25, std::nullopt), -20);
    EXPECT_EQ(clampNice(-15, 4), 0); // never above 0
}

TEST(RealtimePolicy, backoffDoubles) {
    CRepromoteBackoff b;
    const auto        T0 = Clock::now();
    EXPECT_EQ(b.onDemotion(T0), T0 + std::chrono::seconds(1));
    EXPECT_EQ(b.onDemotion(T0 + std::chrono::seconds(10)), T0 + std::chrono::seconds(12));
    EXPECT_EQ(b.onDemotion(T0 + std::chrono::seconds(20)), T0 + std::chrono::seconds(24));
    EXPECT_EQ(b.recentDemotions(T0 + std::chrono::seconds(20)), 3U);
    EXPECT_FALSE(b.gaveUp());
}

TEST(RealtimePolicy, backoffGivesUpAfterTooManyInAnHour) {
    CRepromoteBackoff b;
    const auto        T0 = Clock::now();
    for (size_t i = 0; i + 1 < CRepromoteBackoff::MAX_PER_HOUR; ++i) {
        EXPECT_TRUE(b.onDemotion(T0 + std::chrono::minutes(i)).has_value());
    }
    EXPECT_EQ(b.onDemotion(T0 + std::chrono::minutes(10)), std::nullopt);
    EXPECT_TRUE(b.gaveUp());
    // sticky: an hour later it still does not come back on its own
    EXPECT_EQ(b.onDemotion(T0 + std::chrono::hours(3)), std::nullopt);
    EXPECT_EQ(b.totalDemotions(), CRepromoteBackoff::MAX_PER_HOUR + 1);
    b.reset();
    EXPECT_FALSE(b.gaveUp());
    EXPECT_TRUE(b.onDemotion(T0 + std::chrono::hours(4)).has_value());
}

TEST(RealtimePolicy, backoffForgetsOldDemotions) {
    CRepromoteBackoff b;
    const auto        T0 = Clock::now();
    for (size_t i = 0; i + 1 < CRepromoteBackoff::MAX_PER_HOUR; ++i) {
        b.onDemotion(T0 + std::chrono::seconds(i));
    }
    // more than an hour after the burst: back to the 1 s start, no give-up
    const auto LATER = T0 + std::chrono::hours(2);
    EXPECT_EQ(b.onDemotion(LATER), LATER + std::chrono::seconds(1));
    EXPECT_EQ(b.recentDemotions(LATER), 1U);
}

TEST(RealtimePolicy, backoffIsCapped) {
    CRepromoteBackoff                b;
    auto                             t = Clock::now();
    std::optional<Clock::time_point> last;
    for (size_t i = 0; i + 1 < CRepromoteBackoff::MAX_PER_HOUR; ++i) {
        last = b.onDemotion(t);
        ASSERT_TRUE(last.has_value());
        EXPECT_LE(*last - t, CRepromoteBackoff::CAP);
    }
}

// The scheduler in MODE_OFF never touches the calling thread, so this is safe in any test run.
TEST(RealtimeScheduler, offLeavesTheThreadAlone) {
    CScheduler s;
    s.setMode(MODE_OFF);
    const pid_t TID    = Hyprutils::Memory::sc<pid_t>(syscall(SYS_gettid));
    const auto  BEFORE = describeLive(TID);
    const int   SLOT   = s.addCurrentThread("gtest", 1);
    ASSERT_GE(SLOT, 0);
    EXPECT_EQ(describeLive(TID), BEFORE);
    EXPECT_FALSE(isRealtimeNow(TID));
    EXPECT_EQ(s.status().size(), 1U);
    EXPECT_EQ(s.status()[0].rtVia, VIA_NONE);
    EXPECT_EQ(s.service(), -1); // nothing to retry, nothing to watch
    withdrawThread(SLOT);
    EXPECT_TRUE(s.status().empty());
}
