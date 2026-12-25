#pragma once

// Which GPU the helper may touch, decided before the first Vulkan or SR call
// (docs/openxr/13-stereo-sr.md §9). The helper must weave on the compositor's GPU and must never
// let another vendor's ICD open its device: on the development box the NVIDIA dGPU's runtime resume
// drops USB devices (the XREAL glasses).

#include <sys/types.h>

#include <expected>
#include <string>
#include <vector>

namespace SrWeave::Gpu {
    struct SRenderNode {
        std::string path   = ""; // /dev/dri/renderD129
        std::string name   = ""; // renderD129
        dev_t       rdev   = 0;
        unsigned    major  = 0;
        unsigned    minor  = 0;
        std::string driver = ""; // kernel driver, e.g. amdgpu
        std::string pci    = ""; // 0000:c2:00.0
    };

    std::expected<SRenderNode, std::string> resolveRenderNode(const std::string& path);

    // every render node on the system, in /dev/dri order
    std::vector<SRenderNode> listRenderNodes();

    // the Vulkan loader's VK_LOADER_DRIVERS_SELECT glob for a kernel driver, "" when unknown
    std::string loaderDriverGlob(const std::string& kernelDriver);

    // Restrict the Vulkan loader (and GLVND EGL, should the runtime open EGL) to this node's driver,
    // unless the user already chose. Returns a one-line description of what was set, for the log.
    std::string restrictLoaderTo(const SRenderNode& node);

    // DRM nodes and PCI functions bound to the nvidia kernel driver, for the self-test's guard
    std::vector<std::string> nvidiaDeviceNodes();
    std::vector<std::string> nvidiaPciFunctions();
}
