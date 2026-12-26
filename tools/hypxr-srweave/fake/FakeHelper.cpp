// hypxr-srweave-fake: a stand-in for hypxr-srweave that speaks the same protocol without the
// LeiaSR runtime or a GPU, for exercising the compositor's stereo:sr controller (spawn, rings,
// weave bookkeeping, lens commands, loss and respawn) in a headless test compositor. Never
// installed. It imports nothing: buffers are accepted by id, WEAVE waits for the acquire fence and
// answers "woven" without touching the output (whose contents are therefore undefined) — except in
// `pattern` mode, below. WEAVE_DONE reports the horizon the real helper would give the weaver: the
// WEAVE's target minus the time it arrived.
//
// The compositor starts it with fixed arguments, so it is configured from the environment:
//   HYPXR_SRWEAVE_FAKE_PANEL  WxH the panel reports (default 1920x1080)
//   HYPXR_SRWEAVE_FAKE_MODE   ok (default) | fail-import | stall (never answers WEAVE) |
//                             version (reports a protocol mismatch) | exit-after=N (exit(3) after N weaves) |
//                             pattern (refuses non-LINEAR outputs, so the compositor falls back to
//                             LINEAR, and paints every output it accepts with FAKE_WOVEN_PATTERN:
//                             1-pixel columns alternating magenta and green, the stand-in for a woven
//                             image that a capture test must never see in a 2D capture) |
//                             slow=MS (answers every WEAVE MS ms late: a helper that misses the frame) |
//                             rev2 (a helper from before SET_ACT / ACT_STATE; a SET_ACT makes it exit) |
//                             noact (the runtime refuses the anti-crosstalk coefficients) |
//                             fail-input=W (refuses weave inputs W pixels wide) |
//                             slow-import=MS (answers every import MS ms late)
//
// It keeps the ids it was given, and exits (a loss the compositor counts) on a WEAVE that names a
// buffer it does not hold, or when it holds more than MAX_LIVE_BUFFERS: a release sent too early, or
// never.
//
// Anti-crosstalk: the real helper's CActControl over a pretend runtime whose own values are dynamic,
// 0.025 and 0.01, and which reloads its configuration (dropping any coefficient set) every 30 weaves.

#include "ActControl.hpp"
#include "Protocol.hpp"
#include "Transport.hpp"

#include <drm_fourcc.h>
#include <linux/dma-buf.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <thread>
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

// XRGB8888 (0xXXRRGGBB): even columns magenta, odd columns green
static constexpr std::array<uint32_t, 2> FAKE_WOVEN_PATTERN = {0xFFFF00FFU, 0xFF00FF00U};

// CPU-write FAKE_WOVEN_PATTERN into a LINEAR single-plane XRGB/ARGB8888 dma-buf. Once at import is
// enough: nothing but the helper ever writes an output slot.
static bool paintPattern(const SImportBuffer& m) {
    if (m.modifier != DRM_FORMAT_MOD_LINEAR || m.planes.size() != 1 || m.fds.size() != 1 || (m.fourcc != DRM_FORMAT_XRGB8888 && m.fourcc != DRM_FORMAT_ARGB8888))
        return false;

    const size_t STRIDE = m.planes[0].stride;
    const size_t LEN    = m.planes[0].offset + (STRIDE * m.height);
    if (STRIDE < m.width * 4ULL)
        return false;

    void* map = mmap(nullptr, LEN, PROT_READ | PROT_WRITE, MAP_SHARED, m.fds[0].get(), 0);
    if (map == MAP_FAILED) {
        std::println(stderr, "fake helper: mmap of output {} failed", m.bufferId);
        return false;
    }

    dma_buf_sync sync{.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE};
    ioctl(m.fds[0].get(), DMA_BUF_IOCTL_SYNC, &sync);
    auto* base = static_cast<uint8_t*>(map) + m.planes[0].offset;
    for (uint32_t y = 0; y < m.height; ++y) {
        auto* row = reinterpret_cast<uint32_t*>(base + (y * STRIDE)); // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
        for (uint32_t x = 0; x < m.width; ++x) {
            row[x] = FAKE_WOVEN_PATTERN[x % 2];
        }
    }
    sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE;
    ioctl(m.fds[0].get(), DMA_BUF_IOCTL_SYNC, &sync);
    munmap(map, LEN);
    return true;
}

// three outputs, the inputs in use, a set being imported and a replaced set not released yet
static constexpr size_t MAX_LIVE_BUFFERS = 12;

class CFakeActRuntime : public IActBackend {
  public:
    explicit CFakeActRuntime(bool factors) : m_hasFactors(factors) {
        ;
    }

    std::string getMode(uint32_t& mode) override {
        mode = m_mode;
        return "";
    }

    std::string setMode(uint32_t mode) override {
        m_mode = mode;
        return "";
    }

    std::string getFactor(eActFactor which, float& factor) override {
        if (!m_hasFactors)
            return "FEATURE_NOT_SUPPORTED";
        factor = m_factors[which];
        return "";
    }

    std::string setFactor(eActFactor which, float factor) override {
        if (!m_hasFactors)
            return "FEATURE_NOT_SUPPORTED";
        m_factors[which] = factor;
        return "";
    }

    void reload() {
        m_factors = OWN_FACTORS;
    }

  private:
    static constexpr std::array<float, 2> OWN_FACTORS = {0.025F, 0.01F};

    bool                                  m_hasFactors = true;
    uint32_t                              m_mode       = ACT_MODE_DYNAMIC;
    std::array<float, 2>                  m_factors    = OWN_FACTORS;
};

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
    const int  FAILINPUT = MODE.starts_with("fail-input=") ? toInt(MODE.substr(11), 0) : 0;
    const int  IMPORTMS  = MODE.starts_with("slow-import=") ? toInt(MODE.substr(12), 0) : 0;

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

    CFakeActRuntime          actRuntime(MODE != "noact");
    CActControl              act;
    std::optional<SActState> actSent;
    const auto               reportAct = [&]() {
        if (status.protocol < 3 || status.state != STATE_READY)
            return;
        const auto ST = act.state(actRuntime);
        if (ST == actSent)
            return;
        actSent = ST;
        (void)Transport::send(fd, ST, ++seq);
    };

    std::map<uint32_t, uint16_t> live; // buffer id -> role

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
                        status.protocol = negotiateRevision(m.protoMin, MODE == "rev2" ? std::min<uint16_t>(m.protoMax, 2) : m.protoMax);
                    std::println(stderr, "fake helper: HELLO from {} (protocol {}..{}, using {})", m.clientName, m.protoMin, m.protoMax, status.protocol);
                    (void)Transport::send(fd, status, ++seq);
                    reportAct();
                } else if constexpr (std::is_same_v<T, SSetAct>) {
                    if (status.protocol < 3) {
                        std::println(stderr, "fake helper: [sr error] SET_ACT at revision {}, exiting", status.protocol);
                        std::_Exit(4);
                    }
                    std::println(stderr, "fake helper: SET_ACT mask {:#x} mode {} static {} dynamic {}", m.mask, m.mode, m.staticFactor, m.dynamicFactor);
                    act.request(m);
                } else if constexpr (std::is_same_v<T, SImportBuffer>) {
                    bool OK = MODE != "fail-import" && (m.role != ROLE_INPUT || FAILINPUT == 0 || static_cast<int>(m.width) != FAILINPUT);
                    if (IMPORTMS > 0)
                        std::this_thread::sleep_for(std::chrono::milliseconds(IMPORTMS));
                    if (OK && MODE == "pattern" && m.role == ROLE_OUTPUT) {
                        OK = paintPattern(m);
                        std::println(stderr, "fake helper: output {} ({}x{}, modifier {:#x}) {}", m.bufferId, m.width, m.height, m.modifier,
                                     OK ? "painted with the woven pattern" : "refused: pattern mode paints LINEAR XRGB8888 only");
                    }
                    if (OK)
                        live.emplace(m.bufferId, m.role);
                    if (live.size() > MAX_LIVE_BUFFERS) {
                        std::println(stderr, "fake helper: [sr error] {} buffers held, exiting", live.size());
                        std::_Exit(5);
                    }
                    (void)Transport::send(fd,
                                          SImportResult{
                                              .bufferId = m.bufferId,
                                              .status   = OK ? STATUS_OK : STATUS_IMPORT_FAILED,
                                              .message  = OK ? "" : "fake: refused",
                                          },
                                          ++seq);
                } else if constexpr (std::is_same_v<T, SReleaseBuffer>) {
                    live.erase(m.bufferId);
                } else if constexpr (std::is_same_v<T, SWeave>) {
                    if (const auto IN = live.find(m.inputId), OUT = live.find(m.outputId);
                        IN == live.end() || IN->second != ROLE_INPUT || OUT == live.end() || OUT->second != ROLE_OUTPUT) {
                        std::println(stderr, "fake helper: [sr error] WEAVE {} names a buffer it does not hold (input {}, output {}), exiting", m.frameId, m.inputId, m.outputId);
                        std::_Exit(5);
                    }
                    if (MODE == "stall")
                        return;
                    const auto NOWNS  = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
                    const auto TARGET = m.targetPresentNs;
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
                    if (weaves % 30 == 29)
                        actRuntime.reload();
                    act.apply(actRuntime, [](const std::string& line) { std::println(stderr, "fake helper: {}", line); });
                    SWeaveDone done;
                    done.frameId   = m.frameId;
                    done.outputId  = m.outputId;
                    done.status    = STATUS_OK;
                    done.flags     = DONE_WOVEN;
                    done.horizonUs = TARGET > NOWNS ? static_cast<uint32_t>((TARGET - NOWNS) / 1000) : 0U;
                    done.tracking  = TRACKING_SIMULATED;
                    (void)Transport::send(fd, done, ++seq);
                    reportAct();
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
