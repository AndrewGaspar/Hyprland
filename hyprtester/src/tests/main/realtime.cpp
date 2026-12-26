// misc:realtime_scheduling (docs/openxr/14-realtime-scheduling.md): what `hyprctl systeminfo`
// reports must be what the kernel says, a spawned child must start SCHED_OTHER nice 0 whatever the
// compositor got, and the option must apply live. The compositor may be realtime only without a
// finite hard RLIMIT_RTTIME, must leave its own hard limit and its children's alone, and must say
// why when it is not realtime. In the container RLIMIT_RTPRIO is 0 and there is no rtkit, so this
// covers the refusal; with RLIMIT_RTPRIO granted the same checks cover the direct path.

#include "tests.hpp"
#include "../../shared.hpp"
#include "../../hyprctlCompat.hpp"
#include "../shared.hpp"

#include <charconv>
#include <chrono>
#include <format>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

struct SProcSched {
    int policy = -1;
    int nice   = 0;
};

// fields 19 (nice) and 41 (policy) of /proc/<tid>/stat, counted after the parenthesised comm
static std::optional<SProcSched> procSched(long tid) {
    std::ifstream f(std::format("/proc/{}/stat", tid));
    std::string   line;
    if (!std::getline(f, line))
        return std::nullopt;
    const auto CLOSE = line.rfind(')');
    if (CLOSE == std::string::npos)
        return std::nullopt;
    std::istringstream       rest(line.substr(CLOSE + 2));
    std::vector<std::string> fields;
    for (std::string s; rest >> s;) {
        fields.push_back(s);
    }
    // fields[0] is field 3 (state)
    if (fields.size() < 39)
        return std::nullopt;
    return SProcSched{.policy = std::stoi(fields[38]), .nice = std::stoi(fields[16])};
}

// "soft hard" of /proc/<pid>/limits' "Max realtime timeout", or empty
static std::string rtTimeLimits(long pid) {
    std::ifstream              f(std::format("/proc/{}/limits", pid));
    constexpr std::string_view KEY = "Max realtime timeout";
    for (std::string line; std::getline(f, line);) {
        if (!line.starts_with(KEY))
            continue;
        std::istringstream rest(line.substr(KEY.size()));
        std::string        soft, hard;
        rest >> soft >> hard;
        return std::format("{} {}", soft, hard);
    }
    return "";
}

static std::string policyName(int policy) {
    switch (policy) {
        case 0: return "SCHED_OTHER";
        case 1: return "SCHED_FIFO";
        case 2: return "SCHED_RR";
        case 3: return "SCHED_BATCH";
        case 5: return "SCHED_IDLE";
        default: return std::format("policy {}", policy);
    }
}

// the main thread's line of the Scheduling block: "  compositor main (tid N): <live>; ..."
static std::optional<std::pair<long, std::string>> mainThreadLine(const std::string& info) {
    const auto AT = info.find("compositor main (tid ");
    if (AT == std::string::npos)
        return std::nullopt;
    const auto  START = AT + std::string_view{"compositor main (tid "}.size();
    long        tid   = 0;
    const auto* END   = info.data() + info.size();
    if (std::from_chars(info.data() + START, END, tid).ec != std::errc{})
        return std::nullopt;
    const auto EOL = info.find('\n', AT);
    return std::pair{tid, info.substr(AT, EOL == std::string::npos ? std::string::npos : EOL - AT)};
}

TEST_CASE(realtimeSchedulingStatus) {
    auto info = getFromSocket("/systeminfo");
    EXPECT_CONTAINS(info, "Scheduling (misc:realtime_scheduling = 2):");
    const auto MAIN = mainThreadLine(info);
    EXPECT(MAIN.has_value(), true);
    if (!MAIN)
        return;
    NLog::log("{}systeminfo: {}", Colors::YELLOW, MAIN->second);

    // what systeminfo says is the kernel's view of that thread
    const auto LIVE = procSched(MAIN->first);
    EXPECT(LIVE.has_value(), true);
    if (!LIVE)
        return;
    EXPECT_CONTAINS(MAIN->second, policyName(LIVE->policy));
    EXPECT_CONTAINS(MAIN->second, std::format("nice {}", LIVE->nice));

    // the main thread's tid is the compositor's pid; the tester runs with the limits it was started with
    const auto LIMITS = rtTimeLimits(MAIN->first);
    const auto OURS   = rtTimeLimits(getpid());
    NLog::log("{}RLIMIT_RTTIME: compositor {}, tester {}", Colors::YELLOW, LIMITS, OURS);
    EXPECT(!LIMITS.empty(), true);
    EXPECT(LIMITS.substr(LIMITS.find(' ') + 1), OURS.substr(OURS.find(' ') + 1));
    const bool REALTIME = LIVE->policy == 1 || LIVE->policy == 2;
    if (REALTIME) {
        EXPECT(LIMITS.ends_with(" unlimited"), true);
        EXPECT_CONTAINS(MAIN->second, "realtime direct");
    } else {
        EXPECT_CONTAINS(MAIN->second, "refused for safety");
        EXPECT_CONTAINS(info, "To allow realtime safely");
    }

    // an exec'd child starts ordinary: SCHED_RESET_ON_FORK on a promoted main thread, nothing to
    // inherit on an unpromoted one
    OK(getFromSocket("/dispatch hl.dsp.exec_cmd('sleep 7')"));
    long       child    = -1;
    const auto DEADLINE = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (child < 0 && std::chrono::steady_clock::now() < DEADLINE) {
        const auto OUT = Tests::execAndGet("pgrep -x sleep");
        if (std::from_chars(OUT.data(), OUT.data() + OUT.size(), child).ec != std::errc{})
            child = -1;
        if (child < 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    EXPECT(child > 0, true);
    if (child > 0) {
        const auto C = procSched(child);
        EXPECT(C.has_value(), true);
        if (C) {
            EXPECT(C->policy, 0);
            EXPECT(C->nice, 0);
        }
        EXPECT(rtTimeLimits(child), OURS);
        Tests::execAndGet(std::format("kill {}", child));
    }

    // the config reload runs inside CScopedNormalPolicy, which records its cost: the burst the
    // safety net's 50 ms soft limit is chosen against (docs/openxr/14-realtime-scheduling.md §6)
    for (int i = 0; i < 3; ++i) {
        OK(getFromSocket("/reload"));
    }
    info = getFromSocket("/systeminfo");
    EXPECT_CONTAINS(info, "SCHED_OTHER sections: last config reload");
    if (const auto AT = info.find("SCHED_OTHER sections:"); AT != std::string::npos)
        NLog::log("{}{}", Colors::YELLOW, info.substr(AT, info.find('\n', AT) - AT));
    // a reload must not have cost the main thread its policy
    const auto AFTER = procSched(MAIN->first);
    EXPECT(AFTER.has_value(), true);
    if (AFTER)
        EXPECT(AFTER->policy, LIVE->policy);

    // the option applies live: 0 puts the main thread back to SCHED_OTHER nice 0
    OK(getFromSocket("/eval hl.config({ misc = { realtime_scheduling = 0 } })"));
    info = getFromSocket("/systeminfo");
    EXPECT_CONTAINS(info, "Scheduling (misc:realtime_scheduling = 0):");
    // applied from props_refreshed, a doLater after the eval: give it a moment
    auto       off   = procSched(MAIN->first);
    const auto UNTIL = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (off && (off->policy != 0 || off->nice != 0) && std::chrono::steady_clock::now() < UNTIL) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        off = procSched(MAIN->first);
    }
    const auto OFF = off;
    EXPECT(OFF.has_value(), true);
    if (OFF) {
        EXPECT(OFF->policy, 0);
        EXPECT(OFF->nice, 0);
    }

    OK(getFromSocket("/eval hl.config({ misc = { realtime_scheduling = 2 } })"));
    EXPECT_CONTAINS(getFromSocket("/systeminfo"), "Scheduling (misc:realtime_scheduling = 2):");
}
