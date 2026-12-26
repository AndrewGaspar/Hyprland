#include <helpers/realtime/RealtimePolicy.hpp>
#include <helpers/realtime/Realtime.hpp>

#include <gtest/gtest.h>
#include <hyprutils/memory/Casts.hpp>

#include <chrono>
#include <cstdio>
#include <fstream>
#include <string>
#include <sys/mman.h>
#include <sys/resource.h>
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

// ---- the rule that keeps the compositor alive: never realtime under a finite hard RLIMIT_RTTIME ----

// this laptop, and any stock install: only rtkit could grant realtime
TEST(RealtimePolicy, essentialNeverUsesRtkit) {
    EXPECT_EQ(choosePath(PROCESS_ESSENTIAL, {.rtprio = 0}, PRIO_COMPOSITOR_MAIN), PATH_REFUSED_NO_RTPRIO);
    // not enough for this thread is the same as none
    EXPECT_EQ(choosePath(PROCESS_ESSENTIAL, {.rtprio = 10}, PRIO_XR_FRAME), PATH_REFUSED_NO_RTPRIO);
    EXPECT_TRUE(isRefusal(PATH_REFUSED_NO_RTPRIO));
}

TEST(RealtimePolicy, essentialGoesRealtimeDirectly) {
    EXPECT_EQ(choosePath(PROCESS_ESSENTIAL, {.rtprio = 10}, PRIO_COMPOSITOR_MAIN), PATH_DIRECT);
    EXPECT_EQ(choosePath(PROCESS_ESSENTIAL, {.rtprio = 20}, PRIO_XR_FRAME), PATH_DIRECT);
    EXPECT_EQ(choosePath(PROCESS_ESSENTIAL, {.rtprio = LIMIT_INFINITY}, PRIO_XR_FRAME), PATH_DIRECT);
    EXPECT_FALSE(isRefusal(PATH_DIRECT));
}

TEST(RealtimePolicy, essentialRefusesAFiniteHardLimit) {
    for (const uint64_t HARD : {uint64_t{0}, uint64_t{200'000}, uint64_t{10'000'000}, LIMIT_INFINITY - 1}) {
        EXPECT_EQ(choosePath(PROCESS_ESSENTIAL, {.rtprio = 99, .rttimeHard = HARD}, PRIO_COMPOSITOR_MAIN), PATH_REFUSED_HARD_LIMIT);
        EXPECT_EQ(choosePath(PROCESS_ESSENTIAL, {.rtprio = 0, .rttimeHard = HARD}, PRIO_COMPOSITOR_MAIN), PATH_REFUSED_HARD_LIMIT);
    }
    EXPECT_TRUE(isRefusal(PATH_REFUSED_HARD_LIMIT));
}

TEST(RealtimePolicy, disposableMayUseRtkit) {
    EXPECT_EQ(choosePath(PROCESS_DISPOSABLE, {.rtprio = 0}, PRIO_SR_WEAVE), PATH_RTKIT);
    EXPECT_EQ(choosePath(PROCESS_DISPOSABLE, {.rtprio = 0, .rttimeHard = 200'000}, PRIO_SR_WEAVE), PATH_RTKIT);
    EXPECT_EQ(choosePath(PROCESS_DISPOSABLE, {.rtprio = 20}, PRIO_SR_WEAVE), PATH_DIRECT);
    EXPECT_FALSE(isRefusal(PATH_RTKIT));
}

// a helper the hard limit keeps killing comes back without realtime
TEST(RealtimePolicy, helperDropsRealtimeAfterRepeatedLosses) {
    EXPECT_EQ(helperMode(MODE_REALTIME, 0), MODE_REALTIME);
    EXPECT_EQ(helperMode(MODE_REALTIME, MAX_REALTIME_HELPER_LOSSES - 1), MODE_REALTIME);
    EXPECT_EQ(helperMode(MODE_REALTIME, MAX_REALTIME_HELPER_LOSSES), MODE_NICE);
    EXPECT_EQ(helperMode(MODE_REALTIME, 1000), MODE_NICE);
    EXPECT_EQ(helperMode(MODE_NICE, 1000), MODE_NICE);
    EXPECT_EQ(helperMode(MODE_OFF, 1000), MODE_OFF);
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
    // the helper: it started unlimited; the hard limit was lowered for rtkit and cannot go back up
    const auto C = childRtTimeLimits({}, {.soft = 50'000, .hard = 200'000});
    EXPECT_EQ(C.soft, 200'000U);
    EXPECT_EQ(C.hard, 200'000U);
    // the compositor: only its soft limit is ever changed, so children get its starting limits back
    for (const auto& START : {SRtTimeLimits{}, SRtTimeLimits{.soft = 3'000'000, .hard = LIMIT_INFINITY}}) {
        EXPECT_EQ(childRtTimeLimits(START, rtTimeLimits(START, false, std::nullopt)), START);
    }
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

// ---- a real process, the way the compositor does it (unprivileged) ----
//
// Each body runs in a fresh hyprland_gtests process (threadsafe death tests re-exec), because the
// limits and the SIGXCPU handler are process-wide. Whatever this machine allows, the main thread
// must end up either not realtime or without a finite hard RLIMIT_RTTIME, and one long kernel call
// must not kill it.

static rlimit rtTimeNow() {
    rlimit lim{};
    getrlimit(RLIMIT_RTTIME, &lim);
    return lim;
}

static uint64_t memAvailableMiB() {
    std::ifstream f("/proc/meminfo");
    for (std::string key, rest; f >> key; std::getline(f, rest)) {
        uint64_t kib = 0;
        if (key == "MemAvailable:" && f >> kib)
            return kib / 1024;
    }
    return 0;
}

// one write() of 1.2 GiB of zeroes: a few hundred ms in the kernel without a return to user mode
static double longKernelCallMs() {
    const size_t N    = size_t{1200} << 20;
    void*        zero = mmap(nullptr, N, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    const int    FD   = memfd_create("hyprland-gtest-rt", MFD_CLOEXEC);
    if (zero == MAP_FAILED || FD < 0)
        return -1;
    const auto    START = Clock::now();
    const ssize_t W     = write(FD, zero, N);
    const double  MS    = std::chrono::duration<double, std::milli>(Clock::now() - START).count();
    close(FD);
    munmap(zero, N);
    return W > 0 ? MS : -1;
}

[[noreturn]] static void essentialProcessBody() {
    const rlimit BEFORE = rtTimeNow();
    const pid_t  TID    = Hyprutils::Memory::sc<pid_t>(syscall(SYS_gettid));
    CScheduler   s;
    s.setMode(MODE_REALTIME);
    s.addCurrentThread("gtest main", PRIO_COMPOSITOR_MAIN);
    const rlimit AFTER = rtTimeNow();
    std::fputs(s.describe("  ").c_str(), stderr);
    if (AFTER.rlim_max != BEFORE.rlim_max)
        _exit(2); // the hard limit was lowered: rtkit's bargain
    if (isRealtimeNow(TID) && AFTER.rlim_max != RLIM_INFINITY)
        _exit(3);
    if (!isRealtimeNow(TID) && !s.status().at(0).refused)
        _exit(4);
    const double MS = longKernelCallMs();
    std::fprintf(stderr, "one %.0f ms kernel call survived\n", MS);
    _exit(MS < 0 ? 5 : 0);
}

[[noreturn]] static void finiteHardLimitBody() {
    const rlimit LIM{.rlim_cur = 100'000, .rlim_max = 200'000};
    setrlimit(RLIMIT_RTTIME, &LIM);
    const pid_t TID = Hyprutils::Memory::sc<pid_t>(syscall(SYS_gettid));
    CScheduler  s;
    s.setMode(MODE_REALTIME);
    s.addCurrentThread("gtest main", PRIO_COMPOSITOR_MAIN);
    const rlimit AFTER = rtTimeNow();
    std::fputs(s.describe("  ").c_str(), stderr);
    if (isRealtimeNow(TID) || !s.status().at(0).refused)
        _exit(2);
    _exit(AFTER.rlim_cur == LIM.rlim_cur && AFTER.rlim_max == LIM.rlim_max ? 0 : 3);
}

TEST(RealtimeSchedulerDeathTest, essentialProcessSurvivesALongKernelCall) {
    if (rtTimeNow().rlim_max != RLIM_INFINITY)
        GTEST_SKIP() << "started with a finite hard RLIMIT_RTTIME";
    if (memAvailableMiB() < 4096)
        GTEST_SKIP() << "less than 4 GiB of memory available";
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(essentialProcessBody(), testing::ExitedWithCode(0), "kernel call survived");
}

TEST(RealtimeSchedulerDeathTest, essentialProcessRefusesAFiniteHardLimit) {
    if (rtTimeNow().rlim_max < 200'000)
        GTEST_SKIP() << "started with a hard RLIMIT_RTTIME below 200 ms";
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(finiteHardLimitBody(), testing::ExitedWithCode(0), "hard RLIMIT_RTTIME of 200 ms");
}
