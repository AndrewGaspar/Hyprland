// hypxr-rtcheck: exercises src/helpers/realtime on this machine, in this throwaway process only
// (docs/openxr/14-realtime-scheduling.md §6).
//
//   hypxr-rtcheck [--disposable] [--mode 0|1|2] [--prio N] [--no-burst]
//
// Without --disposable it follows the compositor's rule: realtime only through RLIMIT_RTPRIO and
// without a finite hard RLIMIT_RTTIME, else nice -15; the hard limit must stay as it was, and one
// long kernel call must not kill the process. With --disposable it follows hypxr-srweave's rule,
// which also allows rtkit (no long kernel call then: that is the SIGKILL the rule accepts).
//
// 1. promotes its own main thread and prints `chrt -p` for it;
// 2. checks that a forked child and a new thread start SCHED_OTHER nice 0, and the child's
//    RLIMIT_RTTIME soft limit is not the 50 ms safety-net one;
// 3. if realtime, twice: busy-loops while realtime (stopping at 150 ms whatever happens, below the 200 ms hard
//    limit), expects the SIGXCPU demotion at ~50 ms, then the backoff re-promotion. The second
//    round proves the handler put back the soft limit the kernel had raised by 1 s;
// 4. if realtime: a CScopedNormalPolicy section, after which the RLIMIT_RTTIME budget starts afresh.
// Exit 0 when every check passed.

#include "Realtime.hpp"

#include <hyprutils/memory/Casts.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <format>
#include <sched.h>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

using Hyprutils::Memory::sc;
using Clock = std::chrono::steady_clock;

static int  g_failures = 0;

static void say(std::string_view s) {
    const double T   = std::chrono::duration<double>(Clock::now().time_since_epoch()).count();
    const auto   OUT = std::format("[rtcheck {:.3f}] {}\n", T, s);
    std::fwrite(OUT.data(), 1, OUT.size(), stderr);
}

static void check(bool ok, std::string_view what) {
    say(std::format("{} {}", ok ? "PASS" : "FAIL", what));
    if (!ok)
        ++g_failures;
}

struct SSchedSnapshot {
    int      policy = -1; // with SCHED_RESET_ON_FORK ORed in
    int      nice   = 0;
    uint64_t rtSoft = 0;
    uint64_t rtHard = 0;
};

static SSchedSnapshot snapshotSelf() {
    SSchedSnapshot s;
    s.policy = sched_getscheduler(0);
    s.nice   = getpriority(PRIO_PROCESS, 0);
    rlimit lim{};
    getrlimit(RLIMIT_RTTIME, &lim);
    s.rtSoft = lim.rlim_cur;
    s.rtHard = lim.rlim_max;
    return s;
}

static void runChrt(pid_t tid) {
    const pid_t PID = fork();
    if (PID == 0) {
        const auto ARG = std::to_string(tid);
        execlp("chrt", "chrt", "-p", ARG.c_str(), nullptr);
        _exit(127);
    }
    int status = 0;
    waitpid(PID, &status, 0);
}

// one write() of 1.2 GiB of zeroes: a few hundred ms in the kernel without a return to user mode
static double longKernelCallMs() {
    const size_t N    = size_t{1200} << 20;
    void*        zero = mmap(nullptr, N, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    const int    FD   = memfd_create("hypxr-rtcheck", MFD_CLOEXEC);
    if (zero == MAP_FAILED || FD < 0)
        return -1;
    const auto    START = Clock::now();
    const ssize_t W     = write(FD, zero, N);
    const double  MS    = std::chrono::duration<double, std::milli>(Clock::now() - START).count();
    close(FD);
    munmap(zero, N);
    return W > 0 ? MS : -1;
}

static bool busyUntilDemoted(pid_t tid, double& demotedAfterMs, bool blockFirst = true) {
    // a wakeup resets the kernel's per-thread realtime timeout
    if (blockFirst)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const auto START = Clock::now();
    while (Clock::now() - START < std::chrono::milliseconds(150)) {
        if (!Realtime::isRealtimeNow(tid))
            break;
    }
    demotedAfterMs = std::chrono::duration<double, std::milli>(Clock::now() - START).count();
    return !Realtime::isRealtimeNow(tid);
}

int main(int argc, char** argv) {
    auto mode  = Realtime::MODE_REALTIME;
    auto kind  = Realtime::PROCESS_ESSENTIAL;
    int  prio  = 5;
    bool burst = true;
    for (int i = 1; i < argc; ++i) {
        const std::string_view A = argv[i];
        if (A == "--mode" && i + 1 < argc) {
            int v = 0;
            std::from_chars(argv[i + 1], argv[i + 1] + std::string_view{argv[i + 1]}.size(), v);
            mode = Realtime::modeFromInt(v).value_or(Realtime::MODE_REALTIME);
            ++i;
        } else if (A == "--prio" && i + 1 < argc) {
            std::from_chars(argv[i + 1], argv[i + 1] + std::string_view{argv[i + 1]}.size(), prio);
            prio = std::clamp(prio, 1, 20);
            ++i;
        } else if (A == "--disposable")
            kind = Realtime::PROCESS_DISPOSABLE;
        else if (A == "--no-burst")
            burst = false;
        else {
            std::fputs("usage: hypxr-rtcheck [--disposable] [--mode 0|1|2] [--prio 1..20] [--no-burst]\n", stderr);
            return 64;
        }
    }

    auto& sched = *Realtime::scheduler();
    sched.setLogSink([](Realtime::eLogLevel level, std::string_view s) { say(std::format("{}{}", level == Realtime::LOG_WARN ? "WARN " : "", s)); });
    sched.setProcessKind(kind);
    sched.setMode(mode);

    const pid_t TID    = sc<pid_t>(syscall(SYS_gettid));
    const auto  BEFORE = snapshotSelf();
    say(std::format("before: {}; RLIMIT_RTTIME {} / {}", Realtime::describeLive(TID), BEFORE.rtSoft, BEFORE.rtHard));

    rlimit rtprio{};
    getrlimit(RLIMIT_RTPRIO, &rtprio);
    const auto PATH   = Realtime::choosePath(kind, {.rtprio = rtprio.rlim_cur, .rttimeHard = BEFORE.rtHard}, prio);
    const bool WANTRT = mode == Realtime::MODE_REALTIME && !Realtime::isRefusal(PATH);
    say(std::format("{} process, RLIMIT_RTPRIO {}: expecting {}", kind == Realtime::PROCESS_ESSENTIAL ? "essential" : "disposable", rtprio.rlim_cur,
                    WANTRT ? (PATH == Realtime::PATH_DIRECT ? "realtime, direct" : "realtime via rtkit") : "no realtime"));

    const int SLOT = sched.addCurrentThread("rtcheck", prio);
    check(SLOT >= 0, "addCurrentThread");
    const auto STATUS = sched.status();
    const bool GOTRT  = !STATUS.empty() && STATUS[0].rtVia != Realtime::VIA_NONE;
    say(std::format("after: {}", Realtime::describeLive(TID)));
    runChrt(TID);

    if (kind == Realtime::PROCESS_ESSENTIAL)
        check(snapshotSelf().rtHard == BEFORE.rtHard, "the hard RLIMIT_RTTIME was not touched");
    if (!WANTRT)
        check(!GOTRT && !Realtime::isRealtimeNow(TID), "main thread not realtime");
    else
        check(GOTRT && Realtime::isRealtimeNow(TID) && (sched_getscheduler(0) & SCHED_RESET_ON_FORK), "main thread realtime with SCHED_RESET_ON_FORK");
    if (mode != Realtime::MODE_OFF)
        check(getpriority(PRIO_PROCESS, 0) <= Realtime::NICE_LEVEL || GOTRT, "nice level obtained (or realtime)");

    // a forked child
    std::array<int, 2> p = {-1, -1};
    if (pipe(p.data()) != 0)
        return 1;
    const pid_t CHILD = fork();
    if (CHILD == 0) {
        close(p[0]);
        const auto S = snapshotSelf();
        (void)!write(p[1], &S, sizeof(S));
        _exit(0);
    }
    close(p[1]);
    SSchedSnapshot child;
    (void)!read(p[0], &child, sizeof(child));
    close(p[0]);
    waitpid(CHILD, nullptr, 0);
    say(std::format("forked child: policy {:#x}, nice {}, RLIMIT_RTTIME {} / {}", child.policy, child.nice, child.rtSoft, child.rtHard));
    check(child.policy == SCHED_OTHER && child.nice == 0, "forked child is SCHED_OTHER nice 0 without reset-on-fork");
    if (kind == Realtime::PROCESS_ESSENTIAL)
        check(child.rtSoft == BEFORE.rtSoft && child.rtHard == BEFORE.rtHard, "forked child has the RLIMIT_RTTIME this process started with");
    check(child.rtSoft != Realtime::SOFT_RTTIME_US || BEFORE.rtSoft == Realtime::SOFT_RTTIME_US, "forked child does not inherit the 50 ms soft RTTIME limit");

    // a new thread
    SSchedSnapshot thread;
    std::thread([&thread] { thread = snapshotSelf(); }).join();
    say(std::format("new thread: policy {:#x}, nice {}", thread.policy, thread.nice));
    check(thread.policy == SCHED_OTHER && thread.nice == 0, "new thread is SCHED_OTHER nice 0");

    // a thread that announces itself and is promoted by tid from this (servicing) thread, the way
    // the compositor promotes its OpenXR frame thread
    if (mode == Realtime::MODE_REALTIME && GOTRT) {
        std::atomic<pid_t> otherTid{0};
        std::atomic<bool>  release{false};
        std::thread        other([&] {
            Realtime::CThreadAnnouncement announce("rtcheck announced", prio + 1);
            otherTid = sc<pid_t>(syscall(SYS_gettid));
            while (!release) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        });
        while (!otherTid) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        sched.service();
        check(Realtime::isRealtimeNow(otherTid), std::format("announced thread promoted by tid: {}", Realtime::describeLive(otherTid)));
        release = true;
        other.join();
        sched.service();
        check(sched.status().size() == 1, "the announcement was withdrawn when the thread ended");
    }

    if (burst && mode == Realtime::MODE_REALTIME && GOTRT) {
        for (int round = 1; round <= 2; ++round) {
            double     ms      = 0;
            const bool DEMOTED = busyUntilDemoted(TID, ms);
            check(DEMOTED, std::format("round {}: SIGXCPU demoted the busy realtime thread after {:.1f} ms (soft limit {} ms)", round, ms, Realtime::SOFT_RTTIME_US / 1000));
            rlimit lim{};
            getrlimit(RLIMIT_RTTIME, &lim);
            check(lim.rlim_cur == Realtime::SOFT_RTTIME_US, std::format("round {}: soft RTTIME limit put back to {} us (is {})", round, Realtime::SOFT_RTTIME_US, lim.rlim_cur));
            int wait = sched.service();
            check(wait > 0, std::format("round {}: backoff schedules a re-promotion in {} ms", round, wait));
            if (wait <= 0)
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(wait));
            sched.service();
            check(Realtime::isRealtimeNow(TID), std::format("round {}: re-promoted: {}", round, Realtime::describeLive(TID)));
        }
        check(sched.sigxcpuCount() == 2, std::format("{} SIGXCPU in two rounds, no SIGKILL (we are still here)", sched.sigxcpuCount()));
    }

    // spend most of the budget first: after the section it must start afresh, although the kernel does
    // not reset it on a change of policy
    if (burst && GOTRT) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        const auto START = Clock::now();
        while (Clock::now() - START < std::chrono::milliseconds(35)) {
            ;
        }
    }
    {
        Realtime::CScopedNormalPolicy guard("rtcheck guarded section");
        if (GOTRT)
            check(!Realtime::isRealtimeNow(TID), "CScopedNormalPolicy runs the section at SCHED_OTHER");
    }
    // the re-promotion is deferred to the next service(), as at the end of a loop iteration
    sched.service();
    if (GOTRT)
        check(Realtime::isRealtimeNow(TID), "realtime again after the guarded section and the next service()");
    if (burst && GOTRT) {
        double     ms      = 0;
        const bool DEMOTED = busyUntilDemoted(TID, ms, false);
        check(DEMOTED && ms > 40, std::format("a full budget after the guarded section: demoted after {:.1f} ms", ms));
    }

    if (burst && kind == Realtime::PROCESS_ESSENTIAL) {
        if (const int WAIT = sched.service(); GOTRT && WAIT > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(WAIT));
            sched.service();
        }
        const bool   RT = Realtime::isRealtimeNow(TID);
        const double MS = longKernelCallMs();
        check(MS >= 0, std::format("survived one {:.0f} ms kernel call {}", MS, RT ? "as a realtime thread" : "(not realtime)"));
    }

    std::fputs(sched.describe("  ").c_str(), stderr);
    say(g_failures ? std::format("{} check(s) FAILED", g_failures) : "all checks passed");
    return g_failures ? 1 : 0;
}
