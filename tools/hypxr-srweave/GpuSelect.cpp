#include "GpuSelect.hpp"

#include <sys/stat.h>
#include <sys/sysmacros.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>

using namespace SrWeave;
namespace fs = std::filesystem;

static std::string basenameOfLink(const fs::path& link) {
    std::error_code ec;
    const auto      TARGET = fs::read_symlink(link, ec);
    if (ec)
        return "";
    return TARGET.filename().string();
}

std::expected<Gpu::SRenderNode, std::string> Gpu::resolveRenderNode(const std::string& path) {
    struct stat st{};
    if (stat(path.c_str(), &st) != 0)
        return std::unexpected(std::format("{}: {}", path, std::strerror(errno)));
    if (!S_ISCHR(st.st_mode))
        return std::unexpected(std::format("{} is not a character device", path));

    SRenderNode node;
    node.path  = path;
    node.name  = fs::path(path).filename().string();
    node.rdev  = st.st_rdev;
    node.major = ::major(st.st_rdev);
    node.minor = ::minor(st.st_rdev);

    const fs::path SYS = fs::path("/sys/dev/char") / std::format("{}:{}", node.major, node.minor);
    node.driver        = basenameOfLink(SYS / "device" / "driver");
    std::error_code ec;
    node.pci = fs::canonical(SYS / "device", ec).filename().string();
    if (node.driver.empty())
        return std::unexpected(std::format("{} has no kernel driver in sysfs (not a DRM node?)", path));
    return node;
}

std::vector<Gpu::SRenderNode> Gpu::listRenderNodes() {
    std::vector<SRenderNode> out;
    std::error_code          ec;
    for (const auto& ENTRY : fs::directory_iterator("/dev/dri", ec)) {
        const auto NAME = ENTRY.path().filename().string();
        if (!NAME.starts_with("renderD"))
            continue;
        if (auto node = resolveRenderNode(ENTRY.path().string()); node)
            out.push_back(*node);
    }
    std::ranges::sort(out, [](const SRenderNode& a, const SRenderNode& b) { return a.minor < b.minor; });
    return out;
}

std::string Gpu::loaderDriverGlob(const std::string& kernelDriver) {
    // the Vulkan loader matches VK_LOADER_DRIVERS_SELECT against the driver MANIFEST file name
    // (radeon_icd.json, intel_icd.x86_64.json, nvidia_icd.json, ...)
    if (kernelDriver == "amdgpu" || kernelDriver == "radeon")
        return "*radeon*";
    if (kernelDriver == "i915" || kernelDriver == "xe")
        return "*intel*";
    if (kernelDriver == "nouveau")
        return "*nouveau*";
    if (kernelDriver == "nvidia")
        return "*nvidia*";
    return "";
}

std::string Gpu::restrictLoaderTo(const SRenderNode& node) {
    std::string desc;

    const auto  GLOB = loaderDriverGlob(node.driver);
    if (const char* user = std::getenv("VK_LOADER_DRIVERS_SELECT"); user && *user)
        desc += std::format("VK_LOADER_DRIVERS_SELECT={} (from the environment)", user);
    else if (!GLOB.empty()) {
        setenv("VK_LOADER_DRIVERS_SELECT", GLOB.c_str(), 1);
        desc += std::format("VK_LOADER_DRIVERS_SELECT={} (for {} on {})", GLOB, node.driver, node.name);
    } else
        desc += std::format("no Vulkan driver glob for kernel driver '{}', every ICD may load", node.driver);

    if (node.driver != "nvidia") {
        // the NVIDIA Optimus implicit layer loads libGLX_nvidia when this is set
        unsetenv("__NV_PRIME_RENDER_OFFLOAD");
        unsetenv("__GLX_VENDOR_LIBRARY_NAME");
        // GLVND EGL: only Mesa, in case the runtime ever opens EGL in this process
        const char*     egl  = std::getenv("__EGL_VENDOR_LIBRARY_FILENAMES");
        const fs::path  MESA = "/usr/share/glvnd/egl_vendor.d/50_mesa.json";
        std::error_code ec;
        if ((!egl || !*egl) && fs::exists(MESA, ec)) {
            setenv("__EGL_VENDOR_LIBRARY_FILENAMES", MESA.c_str(), 1);
            desc += ", __EGL_VENDOR_LIBRARY_FILENAMES=Mesa";
        }
    }
    return desc;
}

std::vector<std::string> Gpu::nvidiaDeviceNodes() {
    std::vector<std::string> out;
    std::error_code          ec;
    for (const auto& ENTRY : fs::directory_iterator("/dev/dri", ec)) {
        const auto NAME = ENTRY.path().filename().string();
        if (!NAME.starts_with("card") && !NAME.starts_with("renderD"))
            continue;
        if (basenameOfLink(fs::path("/sys/class/drm") / NAME / "device" / "driver") == "nvidia")
            out.push_back(ENTRY.path().string());
    }
    for (const auto& ENTRY : fs::directory_iterator("/dev", ec)) {
        if (ENTRY.path().filename().string().starts_with("nvidia"))
            out.push_back(ENTRY.path().string());
    }
    return out;
}

std::vector<std::string> Gpu::nvidiaPciFunctions() {
    std::vector<std::string> out;
    std::error_code          ec;
    for (const auto& ENTRY : fs::directory_iterator("/sys/bus/pci/drivers/nvidia", ec)) {
        const auto NAME = ENTRY.path().filename().string();
        if (NAME.find(':') != std::string::npos && ENTRY.is_symlink(ec))
            out.push_back(NAME);
    }
    return out;
}
