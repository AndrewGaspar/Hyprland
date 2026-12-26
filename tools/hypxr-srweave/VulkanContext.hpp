#pragma once

// The helper's Vulkan device on the compositor's GPU, and dma-buf image import
// (docs/openxr/13-stereo-sr.md §5). Plain RAII over Vulkan handles; nothing here knows about SR.

#include "GpuSelect.hpp"
#include "Protocol.hpp"

#include <vulkan/vulkan.h>

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace SrWeave {
    class CVulkanContext {
      public:
        CVulkanContext() = default;
        ~CVulkanContext();

        CVulkanContext(const CVulkanContext&)            = delete;
        CVulkanContext& operator=(const CVulkanContext&) = delete;

        // "" on success. Picks the physical device whose DRM render node is `node` and nothing else.
        // With `queuePriority`, asks for the highest global queue priority the driver grants
        // (docs/openxr/13-stereo-sr.md §15).
        std::string init(const Gpu::SRenderNode& node, bool queuePriority = true);

        // The modifiers this device can import a `fourcc` dma-buf with, for `usage`, at w x h.
        std::vector<uint64_t> supportedModifiers(VkFormat format, VkFormatFeatureFlags features, VkImageUsageFlags usage, uint32_t width, uint32_t height) const;

        // a render pass compatible with the weaver's for an output of `format` (cached)
        VkRenderPass                   renderPassFor(VkFormat format);

        VkInstance                     m_instance     = VK_NULL_HANDLE;
        VkPhysicalDevice               m_physical     = VK_NULL_HANDLE;
        VkDevice                       m_device       = VK_NULL_HANDLE;
        VkQueue                        m_queue        = VK_NULL_HANDLE;
        uint32_t                       m_queueFamily  = 0;
        VkCommandPool                  m_pool         = VK_NULL_HANDLE;
        std::array<uint8_t, 16>        m_deviceUuid   = {};
        std::string                    m_deviceName   = "";
        std::string                    m_driverName   = "";
        bool                           m_syncFdImport = false;
        bool                           m_syncFdExport = false;
        // the global priority the queue was created with, and why ("high (granted via ...)", ...)
        std::string                    m_queuePriority = "medium (default)";

        PFN_vkGetMemoryFdPropertiesKHR m_getMemoryFdProperties = nullptr;
        PFN_vkImportSemaphoreFdKHR     m_importSemaphoreFd     = nullptr;
        PFN_vkGetSemaphoreFdKHR        m_getSemaphoreFd        = nullptr;

      private:
        std::vector<std::pair<VkFormat, VkRenderPass>> m_renderPasses;
    };

    VkFormat vkFormatForFourcc(uint32_t fourcc);

    // One imported dma-buf: image, memory, view, and for outputs a framebuffer.
    class CDmabufImage {
      public:
        CDmabufImage() = default;
        ~CDmabufImage();

        CDmabufImage(const CDmabufImage&)            = delete;
        CDmabufImage& operator=(const CDmabufImage&) = delete;

        // "" on success; consumes nothing (the request's fds are duplicated for the import)
        std::string    import(CVulkanContext& vk, const Proto::SImportBuffer& req);

        VkDevice       m_device      = VK_NULL_HANDLE;
        VkImage        m_image       = VK_NULL_HANDLE;
        VkDeviceMemory m_memory      = VK_NULL_HANDLE;
        VkImageView    m_view        = VK_NULL_HANDLE;
        VkFramebuffer  m_framebuffer = VK_NULL_HANDLE;
        VkFormat       m_format      = VK_FORMAT_UNDEFINED;
        uint32_t       m_width       = 0;
        uint32_t       m_height      = 0;
        uint16_t       m_role        = 0;
        uint64_t       m_modifier    = 0;
    };
}
