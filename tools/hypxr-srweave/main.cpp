// hypxr-srweave: the compositor's out-of-process LeiaSR weave helper (docs/openxr/13-stereo-sr.md).
//
//   hypxr-srweave --fd N --render-node /dev/dri/renderD129 [--allow-lens] [--simulated-viewer x,y,z,ipd] [--realtime 0|1|2] [--verbose]
//
// The compositor spawns it with one end of a SOCK_SEQPACKET socketpair as fd N. Without
// --allow-lens the helper never creates a lens handle, so it cannot change the panel's 2D/3D state.

#include "GpuSelect.hpp"
#include "Helper.hpp"
#include "Log.hpp"

#include <fcntl.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <charconv>
#include <csignal>
#include <format>
#include <iostream>
#include <string_view>
#include <vector>

using namespace SrWeave;

static void usage() {
    std::cerr << "usage: hypxr-srweave --fd N --render-node PATH [--allow-lens] [--simulated-viewer x,y,z,ipd] [--realtime 0|1|2] [--verbose]\n"
                 "  --fd N              the SOCK_SEQPACKET socket inherited from the compositor\n"
                 "  --render-node PATH  the compositor's render node; the helper uses only this GPU\n"
                 "  --allow-lens        let the compositor switch the panel's lens (SET_LENS)\n"
                 "  --simulated-viewer  weave for fixed eyes instead of the tracker: head centre x,y,z and IPD, mm\n"
                 "  --realtime 0|1|2    weave thread scheduling, as misc:realtime_scheduling: off, nice -15, realtime (default 2;\n"
                 "                      1 and 2 also ask for a high-priority GPU queue)\n"
                 "  --verbose           runtime debug logs\n";
}

static std::optional<std::vector<float>> parseFloats(std::string_view s, size_t n) {
    std::vector<float> out;
    while (!s.empty()) {
        const auto COMMA     = s.find(',');
        const auto PART      = s.substr(0, COMMA);
        float      v         = 0.F;
        const auto [ptr, ec] = std::from_chars(PART.data(), PART.data() + PART.size(), v);
        if (ec != std::errc{} || ptr != PART.data() + PART.size())
            return std::nullopt;
        out.push_back(v);
        if (COMMA == std::string_view::npos)
            break;
        s.remove_prefix(COMMA + 1);
    }
    if (out.size() != n)
        return std::nullopt;
    return out;
}

int main(int argc, char** argv) {
    // die with the compositor: SIGTERM takes the clean path (lens request withdrawn, instance
    // destroyed). A compositor that is already gone leaves us re-parented: exit at once.
    prctl(PR_SET_PDEATHSIG, SIGTERM);
    if (getppid() == 1) {
        Log::line("parent already exited");
        return 1;
    }

    SHelperOptions                      opts;
    std::string                         nodePath;
    int                                 fd = -1;

    const std::vector<std::string_view> ARGS(argv + 1, argv + argc);
    for (size_t i = 0; i < ARGS.size(); ++i) {
        const auto ARG     = ARGS[i];
        const bool HASNEXT = i + 1 < ARGS.size();
        if (ARG == "--fd" && HASNEXT) {
            const auto V = ARGS[++i];
            if (std::from_chars(V.data(), V.data() + V.size(), fd).ec != std::errc{})
                fd = -1;
        } else if (ARG == "--render-node" && HASNEXT)
            nodePath = ARGS[++i];
        else if (ARG == "--allow-lens")
            opts.allowLens = true;
        else if (ARG == "--verbose")
            opts.verbose = true;
        else if (ARG == "--realtime" && HASNEXT) {
            const auto V    = ARGS[++i];
            int        mode = -1;
            std::from_chars(V.data(), V.data() + V.size(), mode);
            const auto M = Realtime::modeFromInt(mode);
            if (!M) {
                usage();
                return 64;
            }
            opts.realtime = *M;
        } else if (ARG == "--simulated-viewer" && HASNEXT) {
            const auto V = parseFloats(ARGS[++i], 4);
            if (!V) {
                usage();
                return 64;
            }
            const float X = (*V)[0], Y = (*V)[1], Z = (*V)[2], HALF = (*V)[3] / 2.F;
            opts.simulatedViewer = std::pair{Proto::SVec3{.x = X - HALF, .y = Y, .z = Z}, Proto::SVec3{.x = X + HALF, .y = Y, .z = Z}};
        } else if (ARG == "--help" || ARG == "-h") {
            usage();
            return 0;
        } else {
            usage();
            return 64;
        }
    }

    int       type = 0;
    socklen_t len  = sizeof(type);
    if (fd < 0 || getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len) != 0 || type != SOCK_SEQPACKET) {
        Log::line("--fd must name an inherited SOCK_SEQPACKET socket");
        usage();
        return 64;
    }
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    opts.socket = Hyprutils::OS::CFileDescriptor{fd};

    if (nodePath.empty()) {
        Log::line("--render-node is required: the helper never picks a GPU on its own");
        return 64;
    }
    auto node = Gpu::resolveRenderNode(nodePath);
    if (!node) {
        Log::line(std::format("--render-node {}: {}", nodePath, node.error()));
        return 64;
    }
    opts.renderNode = *node;

    // before the first Vulkan or SR call: neither may load another vendor's driver
    Log::line(Gpu::restrictLoaderTo(opts.renderNode));

    CHelper helper(std::move(opts));
    return helper.run();
}
