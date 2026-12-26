#include "VulkanContext.hpp"

#include <drm_fourcc.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <hyprutils/memory/Casts.hpp>
#include <hyprutils/os/FileDescriptor.hpp>

#include <algorithm>
#include <bit>
#include <format>
#include <optional>
#include <utility>

using namespace SrWeave;
using Hyprutils::Memory::rc;
using Hyprutils::Memory::sc;
using Hyprutils::OS::CFileDescriptor;

static constexpr std::array REQUIRED_DEVICE_EXTENSIONS = {
    VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,    VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
    VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME, VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME,
};

VkFormat SrWeave::vkFormatForFourcc(uint32_t fourcc) {
    switch (fourcc) {
        case DRM_FORMAT_ABGR8888:
        case DRM_FORMAT_XBGR8888: return VK_FORMAT_R8G8B8A8_UNORM;
        case DRM_FORMAT_ARGB8888:
        case DRM_FORMAT_XRGB8888: return VK_FORMAT_B8G8R8A8_UNORM;
        default: return VK_FORMAT_UNDEFINED;
    }
}

static bool hasExtension(const std::vector<VkExtensionProperties>& list, const char* name) {
    return std::ranges::any_of(list, [name](const VkExtensionProperties& p) { return std::string_view{p.extensionName} == name; });
}

CVulkanContext::~CVulkanContext() {
    if (m_device) {
        vkDeviceWaitIdle(m_device);
        for (auto& [fmt, rp] : m_renderPasses) {
            vkDestroyRenderPass(m_device, rp, nullptr);
        }
        if (m_pool)
            vkDestroyCommandPool(m_device, m_pool, nullptr);
        vkDestroyDevice(m_device, nullptr);
    }
    if (m_instance)
        vkDestroyInstance(m_instance, nullptr);
}

static const char* globalPriorityName(VkQueueGlobalPriorityKHR p) {
    switch (p) {
        case VK_QUEUE_GLOBAL_PRIORITY_LOW_KHR: return "low";
        case VK_QUEUE_GLOBAL_PRIORITY_MEDIUM_KHR: return "medium";
        case VK_QUEUE_GLOBAL_PRIORITY_HIGH_KHR: return "high";
        case VK_QUEUE_GLOBAL_PRIORITY_REALTIME_KHR: return "realtime";
        default: return "?";
    }
}

std::string CVulkanContext::init(const Gpu::SRenderNode& node, bool queuePriority) {
    VkApplicationInfo app{
        .sType              = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName   = "hypxr-srweave",
        .applicationVersion = 1,
        .pEngineName        = "hypxrland",
        .engineVersion      = 1,
        .apiVersion         = VK_API_VERSION_1_3,
    };
    VkInstanceCreateInfo ici{.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    if (auto res = vkCreateInstance(&ici, nullptr, &m_instance); res != VK_SUCCESS)
        return std::format("vkCreateInstance failed ({})", sc<int>(res));

    uint32_t count = 0;
    vkEnumeratePhysicalDevices(m_instance, &count, nullptr);
    std::vector<VkPhysicalDevice> devices(count);
    vkEnumeratePhysicalDevices(m_instance, &count, devices.data());

    std::string seen;
    const char* priorityExt = nullptr; // VK_KHR_global_priority, else the EXT it was promoted from
    for (auto* pd : devices) {
        uint32_t extCount = 0;
        vkEnumerateDeviceExtensionProperties(pd, nullptr, &extCount, nullptr);
        std::vector<VkExtensionProperties> exts(extCount);
        vkEnumerateDeviceExtensionProperties(pd, nullptr, &extCount, exts.data());

        VkPhysicalDeviceDrmPropertiesEXT drm{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT};
        VkPhysicalDeviceIDProperties     ids{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES, .pNext = &drm};
        VkPhysicalDeviceDriverProperties driver{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES, .pNext = &ids, .driverID = VK_DRIVER_ID_MESA_RADV};
        VkPhysicalDeviceProperties2      props{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &driver};
        if (!hasExtension(exts, VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME))
            ids.pNext = nullptr;
        vkGetPhysicalDeviceProperties2(pd, &props);

        seen += std::format(" [{} render {}:{}]", props.properties.deviceName, drm.renderMajor, drm.renderMinor);
        if (!ids.pNext || !drm.hasRender || std::cmp_not_equal(drm.renderMajor, node.major) || std::cmp_not_equal(drm.renderMinor, node.minor))
            continue;

        for (const char* ext : REQUIRED_DEVICE_EXTENSIONS) {
            if (!hasExtension(exts, ext))
                return std::format("{} lacks {}", props.properties.deviceName, ext);
        }

        if (hasExtension(exts, VK_KHR_GLOBAL_PRIORITY_EXTENSION_NAME))
            priorityExt = VK_KHR_GLOBAL_PRIORITY_EXTENSION_NAME;
        else if (hasExtension(exts, VK_EXT_GLOBAL_PRIORITY_EXTENSION_NAME))
            priorityExt = VK_EXT_GLOBAL_PRIORITY_EXTENSION_NAME;

        m_physical   = pd;
        m_deviceName = props.properties.deviceName;
        m_driverName = driver.driverName;
        std::copy_n(ids.deviceUUID, VK_UUID_SIZE, m_deviceUuid.begin());
        break;
    }
    if (!m_physical)
        return std::format("no Vulkan device on {} ({}:{}); devices the loader offered:{}", node.path, node.major, node.minor, seen.empty() ? " none" : seen);

    uint32_t qfCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(m_physical, &qfCount, nullptr);
    std::vector<VkQueueFamilyProperties> qfs(qfCount);
    vkGetPhysicalDeviceQueueFamilyProperties(m_physical, &qfCount, qfs.data());
    bool found = false;
    for (uint32_t i = 0; i < qfCount; ++i) {
        if (!(qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT))
            continue;
        m_queueFamily = i;
        found         = true;
        break;
    }
    if (!found)
        return "no graphics queue family";

    // The weaver submits on this queue too (SrWeaverCreateInfoVulkan.graphicsQueue), so its priority
    // covers the whole weave. Ask for the highest global priority first and step down: drivers refuse
    // above medium without privilege (amdgpu: CAP_SYS_NICE or DRM master) with NOT_PERMITTED, some
    // with INITIALIZATION_FAILED. Vendor-neutral: only the Vulkan result decides.
    std::vector<const char*> extensions(REQUIRED_DEVICE_EXTENSIONS.begin(), REQUIRED_DEVICE_EXTENSIONS.end());
    if (priorityExt && queuePriority)
        extensions.push_back(priorityExt);
    std::vector<VkQueueGlobalPriorityKHR> ladder;
    if (priorityExt && queuePriority)
        ladder = {VK_QUEUE_GLOBAL_PRIORITY_REALTIME_KHR, VK_QUEUE_GLOBAL_PRIORITY_HIGH_KHR};

    std::string refused;
    auto        createDevice = [&](std::optional<VkQueueGlobalPriorityKHR> prio) -> VkResult {
        const float                              PRIORITY = 1.F;
        VkDeviceQueueGlobalPriorityCreateInfoKHR gp{.sType          = VK_STRUCTURE_TYPE_DEVICE_QUEUE_GLOBAL_PRIORITY_CREATE_INFO_KHR,
                                                    .globalPriority = prio.value_or(VK_QUEUE_GLOBAL_PRIORITY_MEDIUM_KHR)};
        VkDeviceQueueCreateInfo                  qci{
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .pNext = prio ? &gp : nullptr, .queueFamilyIndex = m_queueFamily, .queueCount = 1, .pQueuePriorities = &PRIORITY};
        VkDeviceCreateInfo dci{
            .sType                   = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
            .queueCreateInfoCount    = 1,
            .pQueueCreateInfos       = &qci,
            .enabledExtensionCount   = sc<uint32_t>(prio ? extensions.size() : REQUIRED_DEVICE_EXTENSIONS.size()),
            .ppEnabledExtensionNames = prio ? extensions.data() : REQUIRED_DEVICE_EXTENSIONS.data(),
        };
        return vkCreateDevice(m_physical, &dci, nullptr, &m_device);
    };

    VkResult res = VK_ERROR_INITIALIZATION_FAILED;
    for (const auto PRIO : ladder) {
        res = createDevice(PRIO);
        if (res == VK_SUCCESS) {
            m_queuePriority = std::format("{} (granted via {})", globalPriorityName(PRIO), priorityExt);
            break;
        }
        m_device = VK_NULL_HANDLE;
        refused += std::format("{}{}: {}", refused.empty() ? "" : ", ", globalPriorityName(PRIO),
                               res == VK_ERROR_NOT_PERMITTED_KHR ? "not permitted" : std::format("VkResult {}", sc<int>(res)));
        if (res != VK_ERROR_NOT_PERMITTED_KHR && res != VK_ERROR_INITIALIZATION_FAILED)
            break; // anything else is not about the priority: the default attempt below reports it
    }
    if (!m_device) {
        if (auto res2 = createDevice(std::nullopt); res2 != VK_SUCCESS)
            return std::format("vkCreateDevice failed ({})", sc<int>(res2));
        if (!queuePriority)
            m_queuePriority = "medium (default; not requested)";
        else if (!priorityExt)
            m_queuePriority = "medium (default; the driver has no VK_KHR/EXT_global_priority)";
        else
            m_queuePriority = std::format("medium (default; refused {})", refused);
    }
    vkGetDeviceQueue(m_device, m_queueFamily, 0, &m_queue);

    VkCommandPoolCreateInfo pci{.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = m_queueFamily};
    if (auto res = vkCreateCommandPool(m_device, &pci, nullptr, &m_pool); res != VK_SUCCESS)
        return std::format("vkCreateCommandPool failed ({})", sc<int>(res));

    m_getMemoryFdProperties = rc<PFN_vkGetMemoryFdPropertiesKHR>(vkGetDeviceProcAddr(m_device, "vkGetMemoryFdPropertiesKHR"));
    m_importSemaphoreFd     = rc<PFN_vkImportSemaphoreFdKHR>(vkGetDeviceProcAddr(m_device, "vkImportSemaphoreFdKHR"));
    m_getSemaphoreFd        = rc<PFN_vkGetSemaphoreFdKHR>(vkGetDeviceProcAddr(m_device, "vkGetSemaphoreFdKHR"));
    if (!m_getMemoryFdProperties || !m_importSemaphoreFd || !m_getSemaphoreFd)
        return "missing external memory / semaphore fd entry points";

    VkPhysicalDeviceExternalSemaphoreInfo semInfo{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO, .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT};
    VkExternalSemaphoreProperties         semProps{.sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES};
    vkGetPhysicalDeviceExternalSemaphoreProperties(m_physical, &semInfo, &semProps);
    m_syncFdImport = semProps.externalSemaphoreFeatures & VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT;
    m_syncFdExport = semProps.externalSemaphoreFeatures & VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT;
    return "";
}

std::vector<uint64_t> CVulkanContext::supportedModifiers(VkFormat format, VkFormatFeatureFlags features, VkImageUsageFlags usage, uint32_t width, uint32_t height) const {
    VkDrmFormatModifierPropertiesListEXT list{.sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT};
    VkFormatProperties2                  props{.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, .pNext = &list};
    vkGetPhysicalDeviceFormatProperties2(m_physical, format, &props);
    std::vector<VkDrmFormatModifierPropertiesEXT> mods(list.drmFormatModifierCount);
    list.pDrmFormatModifierProperties = mods.data();
    vkGetPhysicalDeviceFormatProperties2(m_physical, format, &props);

    std::vector<uint64_t> out;
    for (const auto& MOD : mods) {
        if ((MOD.drmFormatModifierTilingFeatures & features) != features)
            continue;

        VkPhysicalDeviceImageDrmFormatModifierInfoEXT modInfo{
            .sType             = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT,
            .drmFormatModifier = MOD.drmFormatModifier,
            .sharingMode       = VK_SHARING_MODE_EXCLUSIVE,
        };
        VkPhysicalDeviceExternalImageFormatInfo extInfo{
            .sType      = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,
            .pNext      = &modInfo,
            .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
        };
        VkPhysicalDeviceImageFormatInfo2 fmtInfo{
            .sType  = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
            .pNext  = &extInfo,
            .format = format,
            .type   = VK_IMAGE_TYPE_2D,
            .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
            .usage  = usage,
        };
        VkExternalImageFormatProperties extProps{.sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
        VkImageFormatProperties2        imgProps{.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, .pNext = &extProps};
        if (vkGetPhysicalDeviceImageFormatProperties2(m_physical, &fmtInfo, &imgProps) != VK_SUCCESS)
            continue;
        if (!(extProps.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT))
            continue;
        if (imgProps.imageFormatProperties.maxExtent.width < width || imgProps.imageFormatProperties.maxExtent.height < height)
            continue;
        out.push_back(MOD.drmFormatModifier);
    }

    // preference: the driver's tiled modifiers first (in its order), LINEAR last
    std::ranges::stable_partition(out, [](uint64_t m) { return m != DRM_FORMAT_MOD_LINEAR; });
    if (out.size() > Proto::MAX_MODIFIERS)
        out.resize(Proto::MAX_MODIFIERS);
    return out;
}

VkRenderPass CVulkanContext::renderPassFor(VkFormat format) {
    for (const auto& [fmt, rp] : m_renderPasses) {
        if (fmt == format)
            return rp;
    }

    // color only, one subpass, the layouts the weaver expects (sr_vk.h: the attachment is in
    // COLOR_ATTACHMENT_OPTIMAL; Leia's vulkan_weaving_linux uses exactly this pass)
    VkAttachmentDescription att{
        .format         = format,
        .samples        = VK_SAMPLE_COUNT_1_BIT,
        .loadOp         = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .storeOp        = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp  = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout  = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        .finalLayout    = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
    };
    VkAttachmentReference  ref{.attachment = 0, .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription   sub{.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1, .pColorAttachments = &ref};
    VkRenderPassCreateInfo rpci{.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 1, .pAttachments = &att, .subpassCount = 1, .pSubpasses = &sub};
    VkRenderPass           rp = VK_NULL_HANDLE;
    if (vkCreateRenderPass(m_device, &rpci, nullptr, &rp) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    m_renderPasses.emplace_back(format, rp);
    return rp;
}

CDmabufImage::~CDmabufImage() {
    if (!m_device)
        return;
    if (m_framebuffer)
        vkDestroyFramebuffer(m_device, m_framebuffer, nullptr);
    if (m_view)
        vkDestroyImageView(m_device, m_view, nullptr);
    if (m_image)
        vkDestroyImage(m_device, m_image, nullptr);
    if (m_memory)
        vkFreeMemory(m_device, m_memory, nullptr);
}

static bool sameDmabuf(int a, int b) {
    struct stat sa{}, sb{};
    if (fstat(a, &sa) != 0 || fstat(b, &sb) != 0)
        return false;
    return sa.st_ino == sb.st_ino && sa.st_dev == sb.st_dev;
}

std::string CDmabufImage::import(CVulkanContext& vk, const Proto::SImportBuffer& req) {
    m_device   = vk.m_device;
    m_format   = vkFormatForFourcc(req.fourcc);
    m_width    = req.width;
    m_height   = req.height;
    m_role     = req.role;
    m_modifier = req.modifier;

    if (m_format == VK_FORMAT_UNDEFINED)
        return std::format("unsupported fourcc {:#010x}", req.fourcc);
    if (req.role != Proto::ROLE_INPUT && req.role != Proto::ROLE_OUTPUT && req.role != Proto::ROLE_LAYER)
        return std::format("unknown role {}", req.role);
    if (req.width == 0 || req.height == 0 || req.width > 16384 || req.height > 16384)
        return std::format("bad size {}x{}", req.width, req.height);
    for (size_t i = 1; i < req.fds.size(); ++i) {
        if (!sameDmabuf(req.fds[0].get(), req.fds[i].get()))
            return "disjoint multi-plane dma-bufs are not supported";
    }

    const bool                       OUTPUT = req.role == Proto::ROLE_OUTPUT;
    const VkImageUsageFlags          USAGE  = OUTPUT ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : VK_IMAGE_USAGE_SAMPLED_BIT;

    std::vector<VkSubresourceLayout> layouts;
    for (const auto& PLANE : req.planes) {
        layouts.push_back({.offset = PLANE.offset, .size = 0, .rowPitch = PLANE.stride, .arrayPitch = 0, .depthPitch = 0});
    }
    VkImageDrmFormatModifierExplicitCreateInfoEXT modInfo{
        .sType                       = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT,
        .drmFormatModifier           = req.modifier,
        .drmFormatModifierPlaneCount = sc<uint32_t>(layouts.size()),
        .pPlaneLayouts               = layouts.data(),
    };
    VkExternalMemoryImageCreateInfo extInfo{
        .sType       = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
        .pNext       = &modInfo,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
    };
    VkImageCreateInfo ici{
        .sType         = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext         = &extInfo,
        .imageType     = VK_IMAGE_TYPE_2D,
        .format        = m_format,
        .extent        = {.width = req.width, .height = req.height, .depth = 1},
        .mipLevels     = 1,
        .arrayLayers   = 1,
        .samples       = VK_SAMPLE_COUNT_1_BIT,
        .tiling        = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
        .usage         = USAGE,
        .sharingMode   = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    if (auto res = vkCreateImage(m_device, &ici, nullptr, &m_image); res != VK_SUCCESS)
        return std::format("vkCreateImage({}x{} modifier {:#018x}) failed ({})", req.width, req.height, req.modifier, sc<int>(res));

    VkMemoryFdPropertiesKHR fdProps{.sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
    if (auto res = vk.m_getMemoryFdProperties(m_device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, req.fds[0].get(), &fdProps); res != VK_SUCCESS)
        return std::format("vkGetMemoryFdPropertiesKHR failed ({})", sc<int>(res));

    VkMemoryDedicatedRequirements  dedicatedReq{.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS};
    VkMemoryRequirements2          memReq{.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, .pNext = &dedicatedReq};
    VkImageMemoryRequirementsInfo2 reqInfo{.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2, .image = m_image};
    vkGetImageMemoryRequirements2(m_device, &reqInfo, &memReq);

    const uint32_t BITS = memReq.memoryRequirements.memoryTypeBits & fdProps.memoryTypeBits;
    if (!BITS)
        return "no memory type fits both the image and the dma-buf";
    const uint32_t TYPE = std::countr_zero(BITS);

    // the import takes ownership of the fd it is given, so give it a duplicate
    CFileDescriptor               dup = req.fds[0].duplicate();
    VkImportMemoryFdInfoKHR       importInfo{.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, .fd = dup.get()};
    VkMemoryDedicatedAllocateInfo dedicated{.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .pNext = &importInfo, .image = m_image};
    VkMemoryAllocateInfo mai{.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &dedicated, .allocationSize = memReq.memoryRequirements.size, .memoryTypeIndex = TYPE};
    if (auto res = vkAllocateMemory(m_device, &mai, nullptr, &m_memory); res != VK_SUCCESS)
        return std::format("vkAllocateMemory(import) failed ({})", sc<int>(res));
    dup.take(); // owned by m_memory now

    if (auto res = vkBindImageMemory(m_device, m_image, m_memory, 0); res != VK_SUCCESS)
        return std::format("vkBindImageMemory failed ({})", sc<int>(res));

    VkImageViewCreateInfo vci{
        .sType            = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image            = m_image,
        .viewType         = VK_IMAGE_VIEW_TYPE_2D,
        .format           = m_format,
        .subresourceRange = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .baseMipLevel = 0, .levelCount = 1, .baseArrayLayer = 0, .layerCount = 1},
    };
    if (auto res = vkCreateImageView(m_device, &vci, nullptr, &m_view); res != VK_SUCCESS)
        return std::format("vkCreateImageView failed ({})", sc<int>(res));

    if (OUTPUT) {
        VkRenderPass rp = vk.renderPassFor(m_format);
        if (!rp)
            return "vkCreateRenderPass failed";
        VkFramebufferCreateInfo fci{
            .sType           = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
            .renderPass      = rp,
            .attachmentCount = 1,
            .pAttachments    = &m_view,
            .width           = req.width,
            .height          = req.height,
            .layers          = 1,
        };
        if (auto res = vkCreateFramebuffer(m_device, &fci, nullptr, &m_framebuffer); res != VK_SUCCESS)
            return std::format("vkCreateFramebuffer failed ({})", sc<int>(res));
    }
    return "";
}
