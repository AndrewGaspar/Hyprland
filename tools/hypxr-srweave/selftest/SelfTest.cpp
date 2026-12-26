// hypxr-srweave-selftest: drives hypxr-srweave exactly as the compositor will, with no compositor
// and no window (docs/openxr/13-stereo-sr.md §10, T2). It allocates GBM dma-bufs on the
// compositor's GPU, draws a side-by-side test pattern, has the helper weave it N times into a
// panel-sized output ring, and writes input.png / woven.png / woven-zoom.png plus timings.
//
// By default the lens is never touched (the helper is started without --allow-lens) and the weave
// uses a simulated viewer, so the output does not depend on who sits in front of the camera.

#include "GpuSelect.hpp"
#include "Log.hpp"
#include "Protocol.hpp"
#include "Realtime.hpp"
#include "Transport.hpp"

#include <cairo.h>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <gbm.h>
#include <linux/dma-buf.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <hyprutils/memory/Casts.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <optional>
#include <ranges>
#include <string>
#include <thread>
#include <vector>

using namespace SrWeave;
using namespace SrWeave::Proto;
using Hyprutils::Memory::sc;

using Clock = std::chrono::steady_clock;

struct SOptions {
    std::string outDir     = "";
    std::string renderNode = "";
    std::string helper     = HYPXR_SRWEAVE_BUILD_PATH;
    uint32_t    inputW     = 0; // 0 = 2 x panel width
    uint32_t    inputH     = 0;
    int         frames     = 120;
    int         freshEvery = 0;    // 0 = only the first frame is a fresh input; every other one re-weaves it
    int         budgetUs   = 4000; // the compositor's stereo_sr:present_wait_us, for the same-frame hit rate
    bool        linear     = false;
    bool        lens       = false;
    bool        tracked    = false;
    bool        verbose    = false;
    std::string viewer     = "0,0,700,63";
    std::string tag        = "";
    int         realtime   = -1; // --realtime for the helper; -1 = the helper's default
    // --horizons-us: the prediction horizon of each weave, cycled (target = send time + horizon), as
    // the compositor's VRR pacing varies it per frame (docs/openxr/13-stereo-sr.md §5.6). Empty = one
    // refresh at 60 Hz for every weave, the fixed-refresh same-frame target.
    std::vector<int64_t> horizonsUs;
};

// --- small RAII over the C libraries ---------------------------------------------------------

struct SGbm {
    Hyprutils::OS::CFileDescriptor fd;
    gbm_device*                    dev = nullptr;
    ~SGbm() {
        if (dev)
            gbm_device_destroy(dev);
    }
};

struct SBo {
    gbm_bo*                        bo = nullptr;
    Hyprutils::OS::CFileDescriptor fd; // plane 0, for sync_file export
    uint32_t                       id = 0, w = 0, h = 0, fourcc = 0;
    uint64_t                       modifier = 0;
    ~SBo() {
        if (bo)
            gbm_bo_destroy(bo);
    }
};

struct SSurface {
    cairo_surface_t* s = nullptr;
    explicit SSurface(cairo_surface_t* surf) : s(surf) {}
    ~SSurface() {
        if (s)
            cairo_surface_destroy(s);
    }
    SSurface(const SSurface&)            = delete;
    SSurface& operator=(const SSurface&) = delete;
};

// --- helper process -------------------------------------------------------------------------

struct SChild {
    pid_t pid = -1;
    ~SChild() {
        if (pid <= 0)
            return;
        // only ever the PID this process forked
        int status = 0;
        for (int i = 0; i < 50; ++i) {
            if (waitpid(pid, &status, WNOHANG) == pid)
                return;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        Log::line(std::format("helper {} did not exit after SHUTDOWN; sending SIGTERM", pid));
        kill(pid, SIGTERM);
        waitpid(pid, &status, 0);
    }
};

static uint64_t monotonicNs() {
    return sc<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count());
}

static bool parseSize(std::string_view s, uint32_t& w, uint32_t& h) {
    const auto X = s.find('x');
    if (X == std::string_view::npos)
        return false;
    const auto W = s.substr(0, X), H = s.substr(X + 1);
    return std::from_chars(W.data(), W.data() + W.size(), w).ec == std::errc{} && std::from_chars(H.data(), H.data() + H.size(), h).ec == std::errc{};
}

static void usage() {
    Log::line("usage: hypxr-srweave-selftest [--out DIR] [--render-node PATH] [--input WxH] [--frames N] [--fresh-every N] [--budget-us US] [--linear] [--tracked] [--viewer "
              "x,y,z,ipd] [--lens] [--tag NAME] "
              "[--helper PATH] [--realtime 0|1|2] [--horizons-us US,US,...] [--verbose]");
}

// --- the pattern ----------------------------------------------------------------------------

struct SPatternGeometry {
    // pane-relative fractions; the woven output maps each view onto the whole panel
    static constexpr double BLOCK_X = 0.08, BLOCK_Y = 0.58, BLOCK_W = 0.26, BLOCK_H = 0.32;
};

static void drawPane(cairo_t* cr, double x0, double w, double h, bool right) {
    cairo_save(cr);
    cairo_rectangle(cr, x0, 0, w, h);
    cairo_clip(cr);

    // background: a dim gradient in the view's colour, so a leaked view is easy to spot
    cairo_pattern_t* grad = cairo_pattern_create_linear(x0, 0, x0, h);
    cairo_pattern_add_color_stop_rgb(grad, 0, right ? 0.05 : 0.25, 0.05, right ? 0.25 : 0.05);
    cairo_pattern_add_color_stop_rgb(grad, 1, 0.02, 0.02, 0.02);
    cairo_set_source(cr, grad);
    cairo_paint(cr);
    cairo_pattern_destroy(grad);

    // grid every 1/16 of the pane
    cairo_set_source_rgb(cr, 0.35, 0.35, 0.35);
    cairo_set_line_width(cr, std::max(1.0, w / 1920.0));
    for (int i = 1; i < 16; ++i) {
        cairo_move_to(cr, x0 + w * i / 16.0, 0);
        cairo_line_to(cr, x0 + w * i / 16.0, h);
        cairo_move_to(cr, x0, h * i / 16.0);
        cairo_line_to(cr, x0 + w, h * i / 16.0);
    }
    cairo_stroke(cr);

    // the pure-primary test block: 255 red in the left view, 255 blue in the right
    using G = SPatternGeometry;
    cairo_rectangle(cr, x0 + w * G::BLOCK_X, h * G::BLOCK_Y, w * G::BLOCK_W, h * G::BLOCK_H);
    cairo_set_source_rgb(cr, right ? 0 : 1, 0, right ? 1 : 0);
    cairo_fill(cr);

    // a white square with crossed disparity (it should float in front of the panel)
    const double SQ    = h * 0.22;
    const double SHIFT = w * 0.015 * (right ? -1 : 1);
    cairo_rectangle(cr, x0 + w / 2 - SQ / 2 + SHIFT, h * 0.25, SQ, SQ);
    cairo_set_source_rgb(cr, 1, 1, 1);
    cairo_fill(cr);

    // the label
    cairo_select_font_face(cr, "sans-serif", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, h * 0.12);
    cairo_set_source_rgb(cr, 1, 1, 0.3);
    cairo_move_to(cr, x0 + w * 0.06, h * 0.18);
    cairo_show_text(cr, right ? "RIGHT eye" : "LEFT eye");
    cairo_set_font_size(cr, h * 0.035);
    cairo_move_to(cr, x0 + w * 0.06, h * 0.52);
    cairo_show_text(cr, std::format("hypxr-srweave self-test  pane {}x{}", sc<int>(w), sc<int>(h)).c_str());
    cairo_restore(cr);
}

// --- dma-buf helpers ------------------------------------------------------------------------

static Hyprutils::OS::CFileDescriptor exportSyncFile(int dmabuf, uint32_t flags) {
    dma_buf_export_sync_file req{.flags = flags, .fd = -1};
    if (ioctl(dmabuf, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &req) != 0)
        return {};
    return Hyprutils::OS::CFileDescriptor{req.fd};
}

static bool waitFence(int fd, int timeoutMs) {
    pollfd p{.fd = fd, .events = POLLIN, .revents = 0};
    return poll(&p, 1, timeoutMs) == 1;
}

static std::string allocBo(gbm_device* dev, SBo& bo, uint32_t id, uint32_t w, uint32_t h, uint32_t fourcc, const std::vector<uint64_t>& mods, uint32_t flags) {
    bo.id     = id;
    bo.w      = w;
    bo.h      = h;
    bo.fourcc = fourcc;
    if (!mods.empty())
        bo.bo = gbm_bo_create_with_modifiers2(dev, w, h, fourcc, mods.data(), mods.size(), flags);
    if (!bo.bo && (flags & GBM_BO_USE_SCANOUT) && !mods.empty())
        bo.bo = gbm_bo_create_with_modifiers2(dev, w, h, fourcc, mods.data(), mods.size(), flags & ~GBM_BO_USE_SCANOUT);
    if (!bo.bo)
        return std::format("gbm_bo_create_with_modifiers2({}x{}, {} modifiers) failed: {}", w, h, mods.size(), std::strerror(errno));
    bo.modifier = gbm_bo_get_modifier(bo.bo);
    bo.fd       = Hyprutils::OS::CFileDescriptor{gbm_bo_get_fd_for_plane(bo.bo, 0)};
    return "";
}

static SImportBuffer importRequest(const SBo& bo, uint16_t role) {
    SImportBuffer req{.bufferId = bo.id, .role = role, .width = bo.w, .height = bo.h, .fourcc = bo.fourcc, .modifier = bo.modifier};
    const int     N = gbm_bo_get_plane_count(bo.bo);
    for (int i = 0; i < N; ++i) {
        req.planes.push_back({.offset = gbm_bo_get_offset(bo.bo, i), .stride = gbm_bo_get_stride_for_plane(bo.bo, i)});
        req.fds.emplace_back(gbm_bo_get_fd_for_plane(bo.bo, i));
    }
    return req;
}

static bool uploadSurface(SBo& bo, cairo_surface_t* surf) {
    uint32_t stride = 0;
    void*    data   = nullptr;
    void*    ptr    = gbm_bo_map(bo.bo, 0, 0, bo.w, bo.h, GBM_BO_TRANSFER_WRITE, &stride, &data);
    if (!ptr)
        return false;
    cairo_surface_flush(surf);
    const auto* SRC       = cairo_image_surface_get_data(surf);
    const int   SRCSTRIDE = cairo_image_surface_get_stride(surf);
    for (uint32_t y = 0; y < bo.h; ++y) {
        std::memcpy(sc<uint8_t*>(ptr) + sc<size_t>(y) * stride, SRC + sc<size_t>(y) * SRCSTRIDE, sc<size_t>(bo.w) * 4);
    }
    gbm_bo_unmap(bo.bo, data);
    return true;
}

static bool downloadSurface(SBo& bo, cairo_surface_t* surf) {
    uint32_t stride = 0;
    void*    data   = nullptr;
    void*    ptr    = gbm_bo_map(bo.bo, 0, 0, bo.w, bo.h, GBM_BO_TRANSFER_READ, &stride, &data);
    if (!ptr)
        return false;
    auto*     dst       = cairo_image_surface_get_data(surf);
    const int DSTSTRIDE = cairo_image_surface_get_stride(surf);
    for (uint32_t y = 0; y < bo.h; ++y) {
        std::memcpy(dst + sc<size_t>(y) * DSTSTRIDE, sc<const uint8_t*>(ptr) + sc<size_t>(y) * stride, sc<size_t>(bo.w) * 4);
    }
    gbm_bo_unmap(bo.bo, data);
    cairo_surface_mark_dirty(surf);
    return true;
}

// --- analysis -------------------------------------------------------------------------------

struct SBlockStats {
    uint64_t n = 0, redOnly = 0, blueOnly = 0, both = 0, dark = 0, other = 0;
    double   meanR = 0, meanG = 0, meanB = 0;
};

static SBlockStats analyseBlock(cairo_surface_t* surf, int x0, int y0, int w, int h) {
    SBlockStats s;
    const auto* D      = cairo_image_surface_get_data(surf);
    const int   STRIDE = cairo_image_surface_get_stride(surf);
    for (int y = y0; y < y0 + h; ++y) {
        for (int x = x0; x < x0 + w; ++x) {
            const uint8_t* p = D + sc<size_t>(y) * STRIDE + sc<size_t>(x) * 4; // B G R X in memory
            const int      B = p[0], G = p[1], R = p[2];
            ++s.n;
            s.meanR += R;
            s.meanG += G;
            s.meanB += B;
            if (R > 160 && B < 96)
                ++s.redOnly;
            else if (B > 160 && R < 96)
                ++s.blueOnly;
            else if (R >= 96 && B >= 96)
                ++s.both;
            else if (R < 96 && B < 96)
                ++s.dark;
            else
                ++s.other;
        }
    }
    if (s.n) {
        s.meanR /= s.n;
        s.meanG /= s.n;
        s.meanB /= s.n;
    }
    return s;
}

static void writeZoom(cairo_surface_t* src, const std::string& path, int cx, int cy, int w, int h, int scale) {
    SSurface zoom{cairo_image_surface_create(CAIRO_FORMAT_RGB24, w * scale, h * scale)};
    cairo_t* cr = cairo_create(zoom.s);
    cairo_scale(cr, scale, scale);
    cairo_set_source_surface(cr, src, -(cx - (w / 2.0)), -(cy - (h / 2.0)));
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_NEAREST);
    cairo_paint(cr);
    cairo_destroy(cr);
    cairo_surface_write_to_png(zoom.s, path.c_str());
}

struct SPercentiles {
    double p50 = 0, p95 = 0, max = 0;
};

static SPercentiles percentiles(std::vector<double> v) {
    if (v.empty())
        return {};
    std::ranges::sort(v);
    return {.p50 = v[v.size() / 2], .p95 = v[std::min(v.size() - 1, v.size() * 95 / 100)], .max = v.back()};
}

// --- the NVIDIA guard -----------------------------------------------------------------------

static std::vector<std::string> nvidiaTouches(pid_t pid, const std::vector<std::string>& nvNodes) {
    std::vector<std::string>    hits;
    const auto                  BASE = std::format("/proc/{}", pid);

    std::ifstream               maps(BASE + "/maps");
    std::string                 line;
    std::map<std::string, bool> seen;
    while (std::getline(maps, line)) {
        std::string lower = line;
        std::ranges::transform(lower, lower.begin(), [](unsigned char c) { return std::tolower(c); });
        if (!lower.contains("nvidia") && !lower.contains("nvoptix") && !lower.contains("libcuda"))
            continue;
        const auto SLASH = line.find('/');
        const auto LIB   = SLASH == std::string::npos ? line : line.substr(SLASH);
        if (seen.emplace(LIB, true).second)
            hits.push_back("maps: " + LIB);
    }

    std::error_code ec;
    for (const auto& ENTRY : std::filesystem::directory_iterator(BASE + "/fd", ec)) {
        std::error_code ec2;
        const auto      TARGET = std::filesystem::read_symlink(ENTRY.path(), ec2).string();
        if (ec2)
            continue;
        if (TARGET.starts_with("/dev/nvidia") || std::ranges::find(nvNodes, TARGET) != nvNodes.end())
            hits.push_back("fd: " + TARGET);
    }
    return hits;
}

static std::string runtimeStatus(const std::string& pci) {
    std::ifstream f(std::format("/sys/bus/pci/devices/{}/power/runtime_status", pci));
    std::string   s;
    std::getline(f, s);
    return s.empty() ? "?" : s;
}

// --- main -----------------------------------------------------------------------------------

struct SSession {
    int                                                            fd  = -1;
    uint32_t                                                       seq = 0;
    SStatus                                                        status;
    std::map<std::pair<uint16_t, uint32_t>, std::vector<uint64_t>> formats;
    std::map<uint32_t, SImportResult>                              imports;
    std::map<uint64_t, SWeaveDone>                                 dones;
    std::vector<std::string>                                       lensLog;
    bool                                                           eof = false;

    template <typename T>
    bool send(const T& m) {
        auto r = Transport::send(fd, m, ++seq);
        if (!r)
            Log::line(std::format("send: {}", r.error()));
        return r.has_value();
    }

    // receive whatever arrives within `timeoutMs`; false on EOF / error
    bool pump(int timeoutMs) {
        pollfd p{.fd = fd, .events = POLLIN, .revents = 0};
        if (poll(&p, 1, timeoutMs) <= 0)
            return !eof;
        while (true) {
            auto got = Transport::receive(fd, true);
            if (got.status == Transport::RECV_WOULD_BLOCK)
                return true;
            if (got.status != Transport::RECV_OK) {
                Log::line(got.status == Transport::RECV_EOF ? "helper closed the socket" : std::format("receive: {}", got.error));
                eof = true;
                return false;
            }
            std::visit(
                [&]<typename T>(T& m) {
                    if constexpr (std::is_same_v<T, SStatus>) {
                        if (m.lens != status.lens || m.state != status.state)
                            lensLog.push_back(std::format("t={:.3f} state {} lens {} tracking {}", monotonicNs() / 1e9, stateName(m.state), lensName(m.lens), m.tracking));
                        status = m;
                    } else if constexpr (std::is_same_v<T, SFormats>)
                        formats[{m.role, m.fourcc}] = m.modifiers;
                    else if constexpr (std::is_same_v<T, SImportResult>)
                        imports[m.bufferId] = m;
                    else if constexpr (std::is_same_v<T, SWeaveDone>)
                        dones.emplace(m.frameId, std::move(m));
                },
                got.decoded.msg);
        }
    }
};

int main(int argc, char** argv) {
    Log::setPrefix("srweave-selftest");
    SOptions opt;
    {
        const char* home = std::getenv("HOME");
        opt.outDir       = std::format("{}/.cache/hypxrland-logs/odyssey3d/srweave-test", home ? home : ".");
    }
    const std::vector<std::string_view> ARGS(argv + 1, argv + argc);
    for (size_t i = 0; i < ARGS.size(); ++i) {
        const auto A    = ARGS[i];
        const bool NEXT = i + 1 < ARGS.size();
        if (A == "--out" && NEXT)
            opt.outDir = ARGS[++i];
        else if (A == "--render-node" && NEXT)
            opt.renderNode = ARGS[++i];
        else if (A == "--helper" && NEXT)
            opt.helper = ARGS[++i];
        else if (A == "--input" && NEXT) {
            if (!parseSize(ARGS[++i], opt.inputW, opt.inputH)) {
                usage();
                return 64;
            }
        } else if (A == "--frames" && NEXT) {
            const auto V = ARGS[++i];
            std::from_chars(V.data(), V.data() + V.size(), opt.frames);
        } else if (A == "--fresh-every" && NEXT) {
            const auto V = ARGS[++i];
            std::from_chars(V.data(), V.data() + V.size(), opt.freshEvery);
        } else if (A == "--budget-us" && NEXT) {
            const auto V = ARGS[++i];
            std::from_chars(V.data(), V.data() + V.size(), opt.budgetUs);
        } else if (A == "--viewer" && NEXT)
            opt.viewer = ARGS[++i];
        else if (A == "--tag" && NEXT)
            opt.tag = ARGS[++i];
        else if (A == "--linear")
            opt.linear = true;
        else if (A == "--lens")
            opt.lens = true;
        else if (A == "--tracked")
            opt.tracked = true;
        else if (A == "--verbose")
            opt.verbose = true;
        else if (A == "--realtime" && NEXT) {
            const auto V = ARGS[++i];
            std::from_chars(V.data(), V.data() + V.size(), opt.realtime);
        } else if (A == "--horizons-us" && NEXT) {
            for (const auto PART : std::views::split(ARGS[++i], ',')) {
                const std::string_view V{PART.begin(), PART.end()};
                int64_t                us = 0;
                if (std::from_chars(V.data(), V.data() + V.size(), us).ec != std::errc{} || us < 0) {
                    usage();
                    return 64;
                }
                opt.horizonsUs.push_back(us);
            }
        } else {
            usage();
            return 64;
        }
    }
    std::filesystem::create_directories(opt.outDir);
    const std::string SUFFIX = opt.tag.empty() ? "" : "-" + opt.tag;

    // the compositor's GPU: the requested node, else the first non-NVIDIA render node
    Gpu::SRenderNode node;
    if (!opt.renderNode.empty()) {
        auto r = Gpu::resolveRenderNode(opt.renderNode);
        if (!r) {
            Log::line(r.error());
            return 1;
        }
        node = *r;
    } else {
        for (const auto& N : Gpu::listRenderNodes()) {
            if (N.driver == "nvidia" || N.driver == "nouveau")
                continue;
            node = N;
            break;
        }
        if (node.path.empty()) {
            Log::line("no non-NVIDIA render node found; pass --render-node");
            return 1;
        }
    }
    Log::line(std::format("render node {} ({}, PCI {})", node.path, node.driver, node.pci));

    const auto  NVNODES = Gpu::nvidiaDeviceNodes();
    const auto  NVPCI   = Gpu::nvidiaPciFunctions();
    std::string nvBefore;
    for (const auto& P : NVPCI) {
        nvBefore += std::format(" {}={}", P, runtimeStatus(P));
    }

    SGbm gbm;
    gbm.fd  = Hyprutils::OS::CFileDescriptor{open(node.path.c_str(), O_RDWR | O_CLOEXEC)};
    gbm.dev = gbm.fd.isValid() ? gbm_create_device(gbm.fd.get()) : nullptr;
    if (!gbm.dev) {
        Log::line(std::format("gbm_create_device({}) failed", node.path));
        return 1;
    }

    // spawn the helper on one end of a socketpair, as the compositor will
    Hyprutils::OS::CFileDescriptor ours, theirs;
    if (!Transport::makeSocketPair(ours, theirs)) {
        Log::line("socketpair failed");
        return 1;
    }
    const std::string        HELPERLOG = std::format("{}/helper{}.log", opt.outDir, SUFFIX);
    std::vector<std::string> hargs     = {opt.helper, "--fd", "3", "--render-node", node.path};
    if (!opt.tracked) {
        hargs.emplace_back("--simulated-viewer");
        hargs.push_back(opt.viewer);
    }
    if (opt.lens)
        hargs.emplace_back("--allow-lens");
    if (opt.verbose)
        hargs.emplace_back("--verbose");
    if (opt.realtime >= 0) {
        hargs.emplace_back("--realtime");
        hargs.push_back(std::to_string(opt.realtime));
    }

    SChild child;
    child.pid = fork();
    if (child.pid < 0) {
        Log::line("fork failed");
        return 1;
    }
    if (child.pid == 0) {
        const int LOG = open(HELPERLOG.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (LOG >= 0)
            dup2(LOG, STDERR_FILENO);
        if (theirs.get() == 3)
            fcntl(3, F_SETFD, 0);
        else
            dup2(theirs.get(), 3); // dup2 clears CLOEXEC on the new descriptor
        std::vector<char*> cargv;
        for (auto& a : hargs) {
            cargv.push_back(a.data());
        }
        cargv.push_back(nullptr);
        execv(opt.helper.c_str(), cargv.data());
        _exit(127);
    }
    theirs.reset();
    Log::line(std::format("helper pid {} ({}), log {}", child.pid, opt.helper, HELPERLOG));

    SSession s;
    s.fd = ours.get();
    s.send(SHello{.clientName = "hypxr-srweave-selftest"});

    const auto READYBY = Clock::now() + std::chrono::seconds(30);
    while (s.status.state != STATE_READY && s.status.state != STATE_FAILED && Clock::now() < READYBY) {
        if (!s.pump(200))
            return 2;
    }
    if (s.status.state != STATE_READY) {
        Log::line(std::format("helper not READY ({}): {}", stateName(s.status.state), s.status.message));
        s.send(SShutdown{});
        return 2;
    }
    // FORMATS follow STATUS(READY) back to back
    for (int i = 0; i < 10 && s.formats.size() < 6; ++i) {
        s.pump(50);
    }
    Log::line(std::format("READY: {} on {} {}x{}, caps {:#x}, runtime {}", s.status.productCode, s.status.connector, s.status.panelWidth, s.status.panelHeight, s.status.caps,
                          s.status.runtimeVersion));

    const uint32_t OUTW = s.status.panelWidth, OUTH = s.status.panelHeight;
    const uint32_t INW = opt.inputW ? opt.inputW : OUTW * 2, INH = opt.inputH ? opt.inputH : OUTH;

    auto           modsFor = [&](uint16_t role, uint32_t fourcc) {
        if (opt.linear)
            return std::vector<uint64_t>{DRM_FORMAT_MOD_LINEAR};
        auto it = s.formats.find({role, fourcc});
        return it == s.formats.end() ? std::vector<uint64_t>{} : it->second;
    };

    SBo input;
    if (auto e = allocBo(gbm.dev, input, 1, INW, INH, DRM_FORMAT_ARGB8888, modsFor(ROLE_INPUT, DRM_FORMAT_ARGB8888), GBM_BO_USE_RENDERING); !e.empty()) {
        Log::line(e);
        return 1;
    }
    std::array<SBo, 3> outputs;
    for (uint32_t i = 0; i < outputs.size(); ++i) {
        if (auto e = allocBo(gbm.dev, outputs[i], 10 + i, OUTW, OUTH, DRM_FORMAT_XRGB8888, modsFor(ROLE_OUTPUT, DRM_FORMAT_XRGB8888), GBM_BO_USE_RENDERING | GBM_BO_USE_SCANOUT);
            !e.empty()) {
            Log::line(e);
            return 1;
        }
    }
    Log::line(std::format("input {}x{} ARGB8888 modifier {:#018x} ({} planes); output {}x{} XRGB8888 modifier {:#018x} ({} planes)", INW, INH, input.modifier,
                          gbm_bo_get_plane_count(input.bo), OUTW, OUTH, outputs[0].modifier, gbm_bo_get_plane_count(outputs[0].bo)));

    // the pattern, drawn on the CPU and uploaded
    {
        SSurface pat{cairo_image_surface_create(CAIRO_FORMAT_ARGB32, INW, INH)};
        cairo_t* cr = cairo_create(pat.s);
        drawPane(cr, 0, INW / 2.0, INH, false);
        drawPane(cr, INW / 2.0, INW / 2.0, INH, true);
        cairo_destroy(cr);
        cairo_surface_write_to_png(pat.s, std::format("{}/input{}.png", opt.outDir, SUFFIX).c_str());
        if (!uploadSurface(input, pat.s)) {
            Log::line("gbm_bo_map(input) failed");
            return 1;
        }
    }

    // import everything
    s.send(importRequest(input, ROLE_INPUT));
    for (auto& o : outputs) {
        s.send(importRequest(o, ROLE_OUTPUT));
    }
    const auto IMPORTBY = Clock::now() + std::chrono::seconds(5);
    while (s.imports.size() < 1 + outputs.size() && Clock::now() < IMPORTBY) {
        if (!s.pump(100))
            return 2;
    }
    for (const auto& [id, r] : s.imports) {
        if (r.status == STATUS_OK)
            continue;
        Log::line(std::format("import {} failed ({}): {}", id, r.status, r.message));
        s.send(SShutdown{});
        return 3;
    }
    if (s.imports.size() < 1 + outputs.size()) {
        Log::line("imports timed out");
        return 3;
    }

    // weave N frames at 60 Hz pacing, one in flight. Like the compositor: a frame is either a fresh
    // input (its pack's fence) or a re-weave of the unchanged input (WEAVE_INPUT_UNCHANGED, with a
    // fence for the output slot's earlier read). Only the first is fresh unless --fresh-every.
    std::vector<double> rtt, gpu, cpu, horizon;
    // per requested horizon (--horizons-us): what the weaver reported using for that weave
    std::map<int64_t, std::vector<double>> horizonByRequest;
    int                                    horizonFollowed = 0, horizonChecked = 0;
    std::vector<double> rttFresh, rttReweave, gpuFresh, gpuReweave;
    int                 inBudget = 0;
    int                 failures = 0, fenceMissing = 0, mixedTracking = 0;
    size_t              lastOut    = 0;
    bool                lensOnSent = false, lensOffSent = false;
    auto                next   = Clock::now();
    const auto          PERIOD = std::chrono::nanoseconds(16'666'667);
    for (int f = 0; f < opt.frames; ++f) {
        std::this_thread::sleep_until(next);
        next += PERIOD;

        if (opt.lens && !lensOnSent && f == opt.frames / 4) {
            s.send(SSetLens{.want = LENS_ON});
            lensOnSent = true;
        }
        if (opt.lens && !lensOffSent && f == opt.frames * 3 / 4) {
            s.send(SSetLens{.want = LENS_OFF});
            lensOffSent = true;
        }

        const size_t OI = f % outputs.size();
        const bool   FRESH = f == 0 || (opt.freshEvery > 0 && f % opt.freshEvery == 0);
        // same-frame presentation: the woven frame is on the panel at the next vblank (or, with
        // --horizons-us, as far ahead as this weave's horizon, as under VRR)
        const int64_t REQUS = opt.horizonsUs.empty() ? 16'667 : opt.horizonsUs[f % opt.horizonsUs.size()];
        SWeave        w{.frameId         = sc<uint64_t>(f + 1),
                        .inputId         = input.id,
                        .outputId        = outputs[OI].id,
                        .targetPresentNs = monotonicNs() + (opt.horizonsUs.empty() ? 16'666'667ULL : sc<uint64_t>(REQUS) * 1000ULL)};
        if (!FRESH && s.status.protocol >= 2)
            w.flags = WEAVE_INPUT_UNCHANGED;
        // the input's implicit fences: on the first frame the CPU upload's GPU blit (radeonsi maps
        // tiled buffers via a blit), later an already-signalled fence, as the compositor's would be
        w.acquireFence = exportSyncFile(input.fd.get(), DMA_BUF_SYNC_READ);
        const auto T0 = Clock::now();
        if (!s.send(w))
            return 2;
        while (!s.dones.contains(w.frameId)) {
            if (!s.pump(1000) || Clock::now() - T0 > std::chrono::seconds(3)) {
                Log::line(std::format("frame {}: no WEAVE_DONE", w.frameId));
                return 4;
            }
        }
        const auto T1   = Clock::now();
        auto       done = std::move(s.dones[w.frameId]);
        s.dones.erase(w.frameId);
        if (done.status != STATUS_OK) {
            ++failures;
            continue;
        }
        if (done.releaseFence.isValid()) {
            if (!waitFence(done.releaseFence.get(), 1000)) {
                Log::line(std::format("frame {}: release fence did not signal in 1 s", w.frameId));
                return 4;
            }
        } else
            ++fenceMissing;
        const auto   T2     = Clock::now();
        const double RTTUS  = std::chrono::duration<double, std::micro>(T1 - T0).count();
        const double DONEUS = std::chrono::duration<double, std::micro>(T2 - T0).count();
        rtt.push_back(RTTUS);
        gpu.push_back(DONEUS);
        (FRESH ? rttFresh : rttReweave).push_back(RTTUS);
        (FRESH ? gpuFresh : gpuReweave).push_back(DONEUS);
        inBudget += RTTUS <= opt.budgetUs;
        cpu.push_back(done.cpuUs);
        horizon.push_back(done.horizonUs);
        if (!opt.horizonsUs.empty()) {
            // the helper sets target - (its) now right before the weave: the request less the
            // time the WEAVE took to reach it, so a little under, never over
            horizonByRequest[REQUS].push_back(done.horizonUs);
            ++horizonChecked;
            horizonFollowed += sc<int64_t>(done.horizonUs) <= REQUS && REQUS - sc<int64_t>(done.horizonUs) <= 1000;
        }
        if (done.tracking != TRACKING_SIMULATED)
            ++mixedTracking;
        lastOut = OI;
        s.pump(0);
    }

    // the weave thread's scheduling, read live while it still weaves (docs/openxr/14-realtime-scheduling.md)
    const auto HELPERSCHED = Realtime::describeLive(child.pid);

    // the NVIDIA guard, while the helper still has everything open
    const auto  HELPERHITS = nvidiaTouches(child.pid, NVNODES);
    const auto  SELFHITS   = nvidiaTouches(getpid(), NVNODES);
    std::string nvAfter;
    for (const auto& P : NVPCI) {
        nvAfter += std::format(" {}={}", P, runtimeStatus(P));
    }

    // read back the last woven frame
    SSurface woven{cairo_image_surface_create(CAIRO_FORMAT_RGB24, OUTW, OUTH)};
    if (!downloadSurface(outputs[lastOut], woven.s)) {
        Log::line("gbm_bo_map(output) failed");
        return 1;
    }
    const auto WOVENPNG = std::format("{}/woven{}.png", opt.outDir, SUFFIX);
    cairo_surface_write_to_png(woven.s, WOVENPNG.c_str());

    using G       = SPatternGeometry;
    const int  BX = sc<int>(OUTW * (G::BLOCK_X + 0.02)), BY = sc<int>(OUTH * (G::BLOCK_Y + 0.02));
    const int  BW = sc<int>(OUTW * (G::BLOCK_W - 0.04)), BH = sc<int>(OUTH * (G::BLOCK_H - 0.04));
    const auto ST = analyseBlock(woven.s, BX, BY, BW, BH);
    writeZoom(woven.s, std::format("{}/woven-zoom{}.png", opt.outDir, SUFFIX), BX + BW / 2, BY + BH / 2, 96, 54, 12);
    const double RED_ONLY = ST.n ? 100.0 * ST.redOnly / ST.n : 0;
    const double NOT_LEFT = ST.n ? 100.0 * (ST.blueOnly + ST.both + ST.dark) / ST.n : 0;
    const bool   WOVEN_OK = ST.n && RED_ONLY < 90.0 && NOT_LEFT > 10.0 && ST.meanB > 20.0;

    s.send(SShutdown{});
    for (int i = 0; i < 10 && !s.eof; ++i) {
        s.pump(100);
    }

    // what the helper says it obtained: the GPU queue priority and its realtime line(s)
    std::string gpuPriority = "(not logged)", rtLines;
    {
        std::ifstream log(HELPERLOG);
        for (std::string line; std::getline(log, line);) {
            if (const auto AT = line.find("GPU queue priority: "); AT != std::string::npos)
                gpuPriority = line.substr(AT + 20);
            else if (line.contains("realtime: sr weave") || line.contains("DEMOTED"))
                rtLines += "  helper " + line + "\n";
        }
    }

    const auto  R = percentiles(rtt), GP = percentiles(gpu), C = percentiles(cpu), H = percentiles(horizon);
    const auto  RF = percentiles(rttFresh), RR = percentiles(rttReweave), GF = percentiles(gpuFresh), GR = percentiles(gpuReweave);
    std::string report;
    report += std::format("config: input {}x{} mod {:#018x}, output {}x{} mod {:#018x}, viewer {}, frames {}\n", INW, INH, input.modifier, OUTW, OUTH, outputs[0].modifier,
                          opt.tracked ? "tracked" : opt.viewer, opt.frames);
    report += std::format("helper: {} {} on {}, runtime {}, caps {:#x} (target_time={} late_latch={} sync_import={} sync_export={} lens={})\n", s.status.productCode,
                          s.status.connector, node.path, s.status.runtimeVersion, s.status.caps, (s.status.caps & CAP_TARGET_TIME) != 0, (s.status.caps & CAP_LATE_LATCH) != 0,
                          (s.status.caps & CAP_SYNC_FD_IMPORT) != 0, (s.status.caps & CAP_SYNC_FD_EXPORT) != 0, (s.status.caps & CAP_LENS) != 0);
    report += std::format("helper scheduling: weave thread {} (--realtime {}); GPU queue priority {}\n", HELPERSCHED,
                          opt.realtime < 0 ? std::string{"default"} : std::to_string(opt.realtime), gpuPriority);
    report += rtLines;
    report += std::format("frames ok {} failed {} without-release-fence {} non-simulated-tracking {}\n", rtt.size(), failures, fenceMissing, mixedTracking);
    report += std::format("send->WEAVE_DONE us p50 {:.0f} p95 {:.0f} max {:.0f}\n", R.p50, R.p95, R.max);
    report += std::format("send->release-fence us p50 {:.0f} p95 {:.0f} max {:.0f}\n", GP.p50, GP.p95, GP.max);
    report += std::format("helper cpu us p50 {:.0f} p95 {:.0f} max {:.0f}; weaver latency (horizon) us p50 {:.0f}\n", C.p50, C.p95, C.max, H.p50);
    report += std::format("protocol revision {}; fresh frames {}: WEAVE_DONE us p50 {:.0f} p95 {:.0f}, release p50 {:.0f} p95 {:.0f}\n", s.status.protocol, rttFresh.size(), RF.p50,
                          RF.p95, GF.p50, GF.p95);
    report += std::format("re-weaves {}: WEAVE_DONE us p50 {:.0f} p95 {:.0f} max {:.0f}, release p50 {:.0f} p95 {:.0f} max {:.0f}\n", rttReweave.size(), RR.p50, RR.p95, RR.max,
                          GR.p50, GR.p95, GR.max);
    for (const auto& [REQ, GOT] : horizonByRequest) {
        const auto P = percentiles(GOT);
        report += std::format("per-weave horizon: requested {} us -> weaver used p50 {:.0f} min {:.0f} max {:.0f} us ({} weaves)\n", REQ, P.p50, *std::ranges::min_element(GOT),
                              P.max, GOT.size());
    }
    if (horizonChecked > 0)
        report += std::format("per-weave horizon followed (within 1 ms under the request): {}/{}\n", horizonFollowed, horizonChecked);
    report += std::format("same-frame budget {} us: {}/{} answers in time ({:.1f}%)\n", opt.budgetUs, inBudget, rtt.size(),
                          rtt.empty() ? 0.0 : 100.0 * inBudget / sc<double>(rtt.size()));
    report += std::format("test block {}x{} at ({},{}): red-only {:.1f}% blue-only {:.1f}% both {:.1f}% dark {:.1f}% other {:.1f}%; mean R {:.1f} G {:.1f} B {:.1f} -> {}\n", BW,
                          BH, BX, BY, RED_ONLY, ST.n ? 100.0 * ST.blueOnly / ST.n : 0, ST.n ? 100.0 * ST.both / ST.n : 0, ST.n ? 100.0 * ST.dark / ST.n : 0,
                          ST.n ? 100.0 * ST.other / ST.n : 0, ST.meanR, ST.meanG, ST.meanB, WOVEN_OK ? "WOVEN (both views present)" : "NOT WOVEN (looks like one view)");
    report += std::format("nvidia guard: helper {} / self-test {}; dGPU runtime_status before:{} after:{}\n", HELPERHITS.empty() ? "clean" : "TOUCHED",
                          SELFHITS.empty() ? "clean" : "TOUCHED", nvBefore.empty() ? " (none)" : nvBefore, nvAfter.empty() ? " (none)" : nvAfter);
    for (const auto& HIT : HELPERHITS) {
        report += "  helper " + HIT + "\n";
    }
    for (const auto& HIT : SELFHITS) {
        report += "  self " + HIT + "\n";
    }
    for (const auto& L : s.lensLog) {
        report += "  status " + L + "\n";
    }
    report += std::format("png: {}\n", WOVENPNG);

    std::ofstream(std::format("{}/report{}.txt", opt.outDir, SUFFIX)) << report;
    std::fwrite(report.data(), 1, report.size(), stdout);

    const bool HORIZONS_OK = horizonChecked == 0 || (s.status.caps & CAP_TARGET_TIME) || horizonFollowed == horizonChecked;
    const bool OK          = failures == 0 && WOVEN_OK && HELPERHITS.empty() && !rtt.empty() && HORIZONS_OK;
    return OK ? 0 : 5;
}
