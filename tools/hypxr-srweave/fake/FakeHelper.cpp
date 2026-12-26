// hypxr-srweave-fake: a stand-in for hypxr-srweave that speaks the same protocol without the
// LeiaSR runtime or a GPU, for exercising the compositor's stereo:sr controller (spawn, rings,
// weave bookkeeping, lens commands, loss and respawn) in a headless test compositor. Never
// installed. It imports nothing: buffers are accepted by id, WEAVE waits for the acquire fence and
// answers "woven" without touching the output (whose contents are therefore undefined).
//
// The compositor starts it with fixed arguments, so it is configured from the environment:
//   HYPXR_SRWEAVE_FAKE_PANEL  WxH the panel reports (default 1920x1080)
//   HYPXR_SRWEAVE_FAKE_MODE   ok (default) | fail-import | stall (never answers WEAVE) |
//                             version (reports a protocol mismatch) | exit-after=N (exit(3) after N weaves) |
//                             slow=MS (answers every WEAVE MS ms late: a helper that misses the frame)

#include "Protocol.hpp"
#include "Transport.hpp"

#include <poll.h>
#include <unistd.h>

#include <chrono>
#include <thread>

#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <print>
#include <string>
#include <string_view>
#include <type_traits>

using namespace SrWeave;
using namespace SrWeave::Proto;

static std::string_view envOr(const char* name, std::string_view fallback) {
    const char* v = getenv(name);
    return v && *v ? std::string_view{v} : fallback;
}

static int toInt(std::string_view s, int fallback) {
    int out = fallback;
    std::from_chars(s.data(), s.data() + s.size(), out);
    return out;
}

int main(int argc, char** argv) {
    int  fd        = 3;
    bool allowLens = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view A = argv[i];
        if (A == "--fd" && i + 1 < argc)
            fd = toInt(argv[++i], 3);
        else if (A == "--allow-lens")
            allowLens = true;
        else if (A == "--render-node" && i + 1 < argc)
            ++i;
    }

    const auto PANEL     = envOr("HYPXR_SRWEAVE_FAKE_PANEL", "1920x1080");
    const auto X         = PANEL.find('x');
    const int  W         = toInt(PANEL.substr(0, X), 1920);
    const int  H         = X == std::string_view::npos ? 1080 : toInt(PANEL.substr(X + 1), 1080);
    const auto MODE      = envOr("HYPXR_SRWEAVE_FAKE_MODE", "ok");
    const int  EXITAFTER = MODE.starts_with("exit-after=") ? toInt(MODE.substr(11), 0) : -1;
    const int  SLOWMS    = MODE.starts_with("slow=") ? toInt(MODE.substr(5), 0) : 0;

    std::println(stderr, "fake helper: pid {} panel {}x{} mode {} allow-lens {}", getpid(), W, H, MODE, allowLens);

    uint32_t seq          = 0;
    SStatus  status       = {};
    status.state          = STATE_READY;
    status.caps           = CAP_EXTERNAL_ROUTING | (allowLens ? static_cast<uint32_t>(CAP_LENS) : 0U);
    status.panelWidth     = W;
    status.panelHeight    = H;
    status.recTexWidth    = W;
    status.recTexHeight   = H / 2;
    status.lens           = LENS_OFF;
    status.tracking       = TRACKING_SIMULATED;
    status.runtimeVersion = "fake";
    if (MODE == "version") {
        status.state   = STATE_FAILED;
        status.reason  = REASON_VERSION_MISMATCH;
        status.message = "fake: version mismatch";
    }

    int      weaves = 0, reweaves = 0, badReweaves = 0;
    uint32_t lastInput = 0;
    while (true) {
        auto got = Transport::receive(fd, false);
        if (got.status == Transport::RECV_EOF) {
            std::println(stderr, "fake helper: EOF, exiting (lens off)");
            return 0;
        }
        if (got.status != Transport::RECV_OK) {
            std::println(stderr, "fake helper: receive: {}", got.error);
            return 1;
        }

        bool quit = false;
        std::visit(
            [&]<typename T>(T& m) {
                if constexpr (std::is_same_v<T, SHello>) {
                    if (status.state != STATE_FAILED)
                        status.protocol = negotiateRevision(m.protoMin, m.protoMax);
                    std::println(stderr, "fake helper: HELLO from {} (protocol {}..{}, using {})", m.clientName, m.protoMin, m.protoMax, status.protocol);
                    (void)Transport::send(fd, status, ++seq);
                } else if constexpr (std::is_same_v<T, SImportBuffer>) {
                    const bool OK = MODE != "fail-import";
                    (void)Transport::send(fd,
                                          SImportResult{
                                              .bufferId = m.bufferId,
                                              .status   = OK ? STATUS_OK : STATUS_IMPORT_FAILED,
                                              .message  = OK ? "" : "fake: refused",
                                          },
                                          ++seq);
                } else if constexpr (std::is_same_v<T, SWeave>) {
                    if (MODE == "stall")
                        return;
                    if (m.acquireFence.isValid()) {
                        pollfd p{.fd = m.acquireFence.get(), .events = POLLIN, .revents = 0};
                        poll(&p, 1, 1000);
                    }
                    if (SLOWMS > 0)
                        std::this_thread::sleep_for(std::chrono::milliseconds(SLOWMS));
                    // a re-weave must name the input the previous weave read: the compositor only
                    // re-weaves the composite it packed last
                    if (m.flags & WEAVE_INPUT_UNCHANGED) {
                        ++reweaves;
                        if (m.inputId != lastInput && ++badReweaves <= 3)
                            std::println(stderr, "fake helper: [sr error] WEAVE {} re-weaves input {}, but the last weave read input {}", m.frameId, m.inputId, lastInput);
                    }
                    lastInput = m.inputId;
                    SWeaveDone done;
                    done.frameId  = m.frameId;
                    done.outputId = m.outputId;
                    done.status   = STATUS_OK;
                    done.flags    = DONE_WOVEN;
                    done.tracking = TRACKING_SIMULATED;
                    (void)Transport::send(fd, done, ++seq);
                    if (++weaves == 1 || weaves % 600 == 0)
                        std::println(stderr, "fake helper: {} weaves, {} re-weaves", weaves, reweaves);
                    if (EXITAFTER >= 0 && weaves >= EXITAFTER) {
                        std::println(stderr, "fake helper: exiting after {} weaves (simulated crash)", weaves);
                        std::_Exit(3);
                    }
                } else if constexpr (std::is_same_v<T, SSetLens>) {
                    status.lens = allowLens ? m.want : uint16_t{LENS_OFF};
                    std::println(stderr, "fake helper: SET_LENS {} -> lens {}", lensName(m.want), lensName(status.lens));
                    (void)Transport::send(fd, status, ++seq);
                } else if constexpr (std::is_same_v<T, SShutdown>) {
                    std::println(stderr, "fake helper: SHUTDOWN after {} weaves, {} re-weaves", weaves, reweaves);
                    quit = true;
                }
            },
            got.decoded.msg);
        if (quit)
            return 0;
    }
}
