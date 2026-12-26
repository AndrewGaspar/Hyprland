#include "Helper.hpp"
#include "Log.hpp"
#include "Realtime.hpp"
#include "Transport.hpp"

#include <drm_fourcc.h>
#include <poll.h>
#include <csignal>
#include <sys/signalfd.h>
#include <unistd.h>

#include <hyprutils/memory/Casts.hpp>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <format>

using namespace SrWeave;
using namespace SrWeave::Proto;
using Hyprutils::Memory::makeUnique;
using Hyprutils::Memory::rc;
using Hyprutils::Memory::sc;
using Hyprutils::OS::CFileDescriptor;

static constexpr int DISPLAY_POLL_MS     = 100;
static constexpr int DISPLAY_HINT_S      = 5;
static constexpr int LOCATION_GRACE_S    = 2;
static constexpr int LENS_CHECK_DELAY_MS = 2000;
static constexpr int FENCE_TIMEOUT_MS    = 2000;
static constexpr int CPU_FENCE_WAIT_MS   = 1000;
static constexpr int ACT_READ_INTERVAL_S = 1; // how often the anti-crosstalk values are read back while nothing asks for a change

CHelper::CHelper(SHelperOptions&& opts) : m_opts(std::move(opts)) {
    m_status.renderMajor = m_opts.renderNode.major;
    m_status.renderMinor = m_opts.renderNode.minor;
}

CHelper::~CHelper() {
    if (!m_vk.m_device)
        return;
    vkDeviceWaitIdle(m_vk.m_device);
    for (auto& f : m_frames) {
        if (f.cmd)
            vkFreeCommandBuffers(m_vk.m_device, m_vk.m_pool, 1, &f.cmd);
        if (f.fence)
            vkDestroyFence(m_vk.m_device, f.fence, nullptr);
        if (f.acquire)
            vkDestroySemaphore(m_vk.m_device, f.acquire, nullptr);
        if (f.release)
            vkDestroySemaphore(m_vk.m_device, f.release, nullptr);
    }
}

template <typename T>
void CHelper::send(const T& msg) {
    if (auto res = Transport::send(m_opts.socket.get(), msg, ++m_seq); !res) {
        Log::line(std::format("send failed: {}; exiting", res.error()));
        m_quit = true;
    }
}

void CHelper::fail(uint16_t reason, std::string_view why) {
    Log::line(std::format("FAILED: {}", why));
    m_status.state   = STATE_FAILED;
    m_status.reason  = reason;
    m_status.message = std::string{why.substr(0, MAX_STRING)};
    m_exitCode       = 2;
    if (!m_helloSeen)
        return; // reported (and the helper exits) when the client says HELLO
    sendStatus();
    m_quit = true;
}

std::string CHelper::createFrames() {
    for (auto& f : m_frames) {
        VkCommandBufferAllocateInfo cai{
            .sType              = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool        = m_vk.m_pool,
            .level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
            .commandBufferCount = 1,
        };
        if (vkAllocateCommandBuffers(m_vk.m_device, &cai, &f.cmd) != VK_SUCCESS)
            return "vkAllocateCommandBuffers failed";
        VkFenceCreateInfo fci{.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (vkCreateFence(m_vk.m_device, &fci, nullptr, &f.fence) != VK_SUCCESS)
            return "vkCreateFence failed";
        VkSemaphoreCreateInfo sci{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        if (vkCreateSemaphore(m_vk.m_device, &sci, nullptr, &f.acquire) != VK_SUCCESS)
            return "vkCreateSemaphore failed";
        VkExportSemaphoreCreateInfo exportInfo{.sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO, .handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT};
        VkSemaphoreCreateInfo       rci{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = m_vk.m_syncFdExport ? &exportInfo : nullptr};
        if (vkCreateSemaphore(m_vk.m_device, &rci, nullptr, &f.release) != VK_SUCCESS)
            return "vkCreateSemaphore(export) failed";
    }
    return "";
}

void CHelper::startup() {
    m_status.state = STATE_STARTING;

    Log::line(std::format("render node {} ({}:{}, {} driver, PCI {})", m_opts.renderNode.path, m_opts.renderNode.major, m_opts.renderNode.minor, m_opts.renderNode.driver,
                          m_opts.renderNode.pci));
    if (auto err = m_vk.init(m_opts.renderNode, m_opts.realtime != Realtime::MODE_OFF); !err.empty()) {
        fail(REASON_VULKAN, err);
        return;
    }
    m_status.deviceUuid = m_vk.m_deviceUuid;
    if (m_vk.m_syncFdImport)
        m_status.caps |= CAP_SYNC_FD_IMPORT;
    if (m_vk.m_syncFdExport)
        m_status.caps |= CAP_SYNC_FD_EXPORT;
    Log::line(std::format("Vulkan: {} ({}), sync_file import {} export {}", m_vk.m_deviceName, m_vk.m_driverName, m_vk.m_syncFdImport ? "yes" : "no",
                          m_vk.m_syncFdExport ? "yes" : "no"));
    Log::line(std::format("GPU queue priority: {}", m_vk.m_queuePriority));
    if (auto err = createFrames(); !err.empty()) {
        fail(REASON_VULKAN, err);
        return;
    }

    if (auto err = m_sr.createInstance(m_opts.verbose); !err.empty()) {
        fail(REASON_RUNTIME, err);
        return;
    }

    // Lens first, before the display wait and the weaver: a respawned helper must withdraw any 3D
    // request as early as it can, even if a later step fails (docs/openxr/13-stereo-sr.md §6.3).
    if (m_opts.allowLens) {
        if (auto err = m_sr.createLens(); !err.empty())
            Log::line(std::format("lens control unavailable: {}", err));
        else {
            m_status.caps |= CAP_LENS;
            if (auto err2 = m_sr.setLens(false); !err2.empty())
                Log::line(err2);
            m_lensCheckAt = std::chrono::steady_clock::now() + std::chrono::milliseconds(LENS_CHECK_DELAY_MS);
        }
    } else
        Log::line("lens control disabled (no --allow-lens): the lens is left exactly as it is");

    m_status.state = STATE_WAITING_FOR_DISPLAY;
    m_waitStart    = std::chrono::steady_clock::now();
    tryBecomeReady();
}

void CHelper::tryBecomeReady() {
    if (m_status.state != STATE_WAITING_FOR_DISPLAY)
        return;

    const auto WAITED = std::chrono::steady_clock::now() - m_waitStart;
    if (!m_sr.pollDisplay(m_status, WAITED > std::chrono::seconds(LOCATION_GRACE_S))) {
        if (!m_waitHinted && WAITED > std::chrono::seconds(DISPLAY_HINT_S)) {
            m_waitHinted     = true;
            const char* xdg  = std::getenv("XDG_CACHE_HOME");
            m_status.message = "the SR display is not valid yet";
            Log::line(std::format("the SR display has not become valid after {} s (still waiting). Check: the monitor is on and its USB cable is connected; leiasr.service "
                                  "is running; and, because XDG_CACHE_HOME={} is set, SR clients look for the device store in $XDG_CACHE_HOME/leiasr — it must exist "
                                  "(on this setup a symlink to /var/lib/leiasr/leiasr). The runtime's \"Can not retrieve product code\" error is this case.",
                                  DISPLAY_HINT_S, xdg ? xdg : "(unset)"));
            if (m_helloSeen)
                sendStatus();
        }
        return;
    }

    if (m_status.locRight <= m_status.locLeft)
        Log::line("the SR display is valid but has no desktop location (outputs asleep, or no monitor at the panel's native mode); weaving at its native "
                  "resolution anyway — under external routing the compositor places the output");
    Log::line(std::format("SR display ready: product {} on {}, {}x{}, desktop location ({},{})-({},{}), recommended texture {}x{}, view scale {}x{}, runtime {}",
                          m_status.productCode, m_status.connector, m_status.panelWidth, m_status.panelHeight, m_status.locLeft, m_status.locTop, m_status.locRight,
                          m_status.locBottom, m_status.recTexWidth, m_status.recTexHeight, m_status.viewScaleX, m_status.viewScaleY, m_status.runtimeVersion));

    if (!m_sr.m_weaver) {
        // a one-off CPU burst (shaders, runtime setup): not on the realtime budget
        Realtime::CScopedNormalPolicy rtGuard("weaver creation");
        if (auto err = m_sr.createWeaver(m_vk, m_status.caps); !err.empty()) {
            fail(REASON_WEAVER, err);
            return;
        }
        Log::line(std::format("weaver: external routing, present origin (0,0), target time {}, late latching {}, compose {}",
                              (m_status.caps & CAP_TARGET_TIME) ? "absolute" : "per-frame latency fallback", (m_status.caps & CAP_LATE_LATCH) ? "on" : "off",
                              (m_status.caps & CAP_COMPOSE) ? "available" : "unavailable"));

        if (m_opts.simulatedViewer) {
            if (auto err = m_sr.setSimulatedViewer(m_opts.simulatedViewer); !err.empty())
                Log::line(err);
            else {
                m_status.caps |= CAP_SIMULATED_VIEWER;
                const auto& [L, R] = *m_opts.simulatedViewer;
                Log::line(std::format("simulated viewer: left ({}, {}, {}) right ({}, {}, {}) mm", L.x, L.y, L.z, R.x, R.y, R.z));
            }
        }
    }

    m_status.state   = STATE_READY;
    m_status.reason  = REASON_NONE;
    m_status.lens    = m_sr.lensState();
    m_status.message = "";
    if (m_helloSeen) {
        sendStatus();
        sendFormats();
        reportAct();
    }
}

// The evidence for "a dead helper's 3D request died with it": this helper withdrew its own
// request at start; if the service still wants 3D two seconds later, some other instance holds a
// request — after a crash, possibly the dead helper's orphan. Logged once, and surfaced in STATUS.
void CHelper::checkLensRelease() {
    if (!m_lensCheckAt || std::chrono::steady_clock::now() < *m_lensCheckAt)
        return;
    m_lensCheckAt.reset();
    const auto WANTED = m_sr.lensWantedByService();
    if (!WANTED) {
        Log::line("lens preference check: the service did not answer (srLensIsEnabledByPreference)");
        return;
    }
    if (*WANTED && !m_sr.lensRequestedOn()) {
        m_status.message = "another SR client (or a dead helper's orphaned request) still holds the lens in 3D";
        Log::line(std::format("lens preference check: the service STILL WANTS 3D although this helper withdrew its request: {}", m_status.message));
        if (m_helloSeen)
            sendStatus();
        return;
    }
    Log::line(std::format("lens preference check: the service wants the lens {} (this helper requested {})", *WANTED ? "ON" : "OFF", m_sr.lensRequestedOn() ? "ON" : "OFF"));
}

void CHelper::sendStatus() {
    m_status.lens     = m_sr.lensState();
    m_status.tracking = m_sr.trackingState();
    send(m_status);
}

void CHelper::sendFormats() {
    if (m_formatsSent || m_status.state != STATE_READY)
        return;
    m_formatsSent = true;

    struct SAsk {
        uint16_t             role;
        uint32_t             fourcc;
        VkFormatFeatureFlags features;
        VkImageUsageFlags    usage;
    };
    const std::array ASKS = {
        SAsk{ROLE_INPUT, DRM_FORMAT_ABGR8888, VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT, VK_IMAGE_USAGE_SAMPLED_BIT},
        SAsk{ROLE_INPUT, DRM_FORMAT_ARGB8888, VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT, VK_IMAGE_USAGE_SAMPLED_BIT},
        SAsk{ROLE_OUTPUT, DRM_FORMAT_XRGB8888, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT},
        SAsk{ROLE_OUTPUT, DRM_FORMAT_ARGB8888, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT},
        SAsk{ROLE_OUTPUT, DRM_FORMAT_XBGR8888, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT},
        SAsk{ROLE_OUTPUT, DRM_FORMAT_ABGR8888, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT},
    };
    for (const auto& ASK : ASKS) {
        SFormats f{.role = ASK.role, .fourcc = ASK.fourcc};
        f.modifiers = m_vk.supportedModifiers(vkFormatForFourcc(ASK.fourcc), ASK.features, ASK.usage, 7680, 4320);
        if (m_opts.verbose)
            Log::line(std::format("formats: role {} fourcc {:#010x}: {} modifiers", ASK.role, ASK.fourcc, f.modifiers.size()));
        send(f);
    }
}

void CHelper::onHello(const SHello& msg) {
    Log::line(std::format("HELLO from '{}' (protocol {}..{})", msg.clientName, msg.protoMin, msg.protoMax));
    const auto REV = negotiateRevision(msg.protoMin, msg.protoMax);
    if (REV == 0) {
        m_helloSeen = true;
        fail(REASON_VERSION_MISMATCH, std::format("client speaks protocol {}..{}, this helper speaks {}..{}", msg.protoMin, msg.protoMax, MIN_REVISION, REVISION));
        m_quit = true;
        return;
    }
    m_helloSeen       = true;
    m_status.protocol = REV;
    sendStatus();
    if (m_status.state == STATE_FAILED) {
        m_quit = true;
        return;
    }
    sendFormats();
    reportAct();
}

void CHelper::onImport(SImportBuffer& msg) {
    SImportResult res{.bufferId = msg.bufferId};
    if (msg.bufferId == 0 || m_buffers.contains(msg.bufferId)) {
        res.status  = STATUS_DUPLICATE_ID;
        res.message = std::format("buffer id {} is zero or already in use", msg.bufferId);
    } else if (!m_vk.m_device) {
        res.status  = STATUS_NOT_READY;
        res.message = "no Vulkan device";
    } else {
        auto img = makeUnique<CDmabufImage>();
        if (auto err = img->import(m_vk, msg); !err.empty()) {
            res.status  = STATUS_IMPORT_FAILED;
            res.message = err.substr(0, MAX_STRING);
        } else
            m_buffers.emplace(msg.bufferId, std::move(img));
    }
    if (res.status != STATUS_OK || m_opts.verbose)
        Log::line(std::format("IMPORT_BUFFER {} role {} {}x{} fourcc {:#010x} modifier {:#018x} planes {}: {}", msg.bufferId, msg.role, msg.width, msg.height, msg.fourcc,
                              msg.modifier, msg.planes.size(), res.status == STATUS_OK ? "ok" : res.message));
    send(res);
}

void CHelper::onRelease(const SReleaseBuffer& msg) {
    if (!m_buffers.contains(msg.bufferId))
        return;
    // rare (ring rebuilds); waiting for the queue keeps it trivially safe
    vkQueueWaitIdle(m_vk.m_queue);
    for (auto& f : m_frames) {
        f.pending = false;
    }
    m_buffers.erase(msg.bufferId);
}

static void barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to, uint32_t srcQf, uint32_t dstQf, VkPipelineStageFlags srcStage,
                    VkAccessFlags srcAccess, VkPipelineStageFlags dstStage, VkAccessFlags dstAccess) {
    VkImageMemoryBarrier b{
        .sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask       = srcAccess,
        .dstAccessMask       = dstAccess,
        .oldLayout           = from,
        .newLayout           = to,
        .srcQueueFamilyIndex = srcQf,
        .dstQueueFamilyIndex = dstQf,
        .image               = image,
        .subresourceRange    = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .baseMipLevel = 0, .levelCount = 1, .baseArrayLayer = 0, .layerCount = 1},
    };
    vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &b);
}

int CHelper::weave(SWeave& msg, const CDmabufImage& in, const CDmabufImage& out, SWeaveDone& done) {
    SFrame& f   = m_frames[m_nextFrame];
    m_nextFrame = (m_nextFrame + 1) % m_frames.size();

    if (f.pending) {
        if (vkWaitForFences(m_vk.m_device, 1, &f.fence, VK_TRUE, sc<uint64_t>(FENCE_TIMEOUT_MS) * 1'000'000ULL) != VK_SUCCESS)
            return STATUS_DEVICE_LOST;
        f.pending = false;
    }
    vkResetFences(m_vk.m_device, 1, &f.fence);
    vkResetCommandBuffer(f.cmd, 0);

    // acquire: wait for the client's rendering on the GPU when we can, else on the CPU
    bool waitAcquire = false;
    if (msg.acquireFence.isValid()) {
        if (m_vk.m_syncFdImport) {
            VkImportSemaphoreFdInfoKHR imp{
                .sType      = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR,
                .semaphore  = f.acquire,
                .flags      = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
                .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
                .fd         = msg.acquireFence.get(),
            };
            if (m_vk.m_importSemaphoreFd(m_vk.m_device, &imp) != VK_SUCCESS)
                return STATUS_FENCE_FAILED;
            msg.acquireFence.take(); // the semaphore owns it now
            waitAcquire = true;
        } else {
            pollfd pfd{.fd = msg.acquireFence.get(), .events = POLLIN, .revents = 0};
            if (poll(&pfd, 1, CPU_FENCE_WAIT_MS) <= 0)
                return STATUS_FENCE_FAILED;
        }
    }

    VkCommandBufferBeginInfo begin{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkBeginCommandBuffer(f.cmd, &begin);

    // dma-bufs come from and go back to the foreign queue family (the compositor's GL, KMS)
    barrier(f.cmd, in.m_image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_QUEUE_FAMILY_FOREIGN_EXT, m_vk.m_queueFamily,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    barrier(f.cmd, out.m_image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_QUEUE_FAMILY_FOREIGN_EXT, m_vk.m_queueFamily,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT);

    SrWeaver w = m_sr.m_weaver;
    srWeaverSetInputTextureVulkan(w, rc<SrVkImageView>(in.m_view), sc<int32_t>(in.m_width), sc<int32_t>(in.m_height), sc<SrVkFormat>(in.m_format));
    srWeaverSetOutputFrameBufferVulkan(w, rc<SrVkFramebuffer>(out.m_framebuffer), sc<int32_t>(out.m_width), sc<int32_t>(out.m_height), sc<SrVkFormat>(out.m_format));
    srWeaverSetViewportVulkan(w, 0, 0, sc<int32_t>(out.m_width), sc<int32_t>(out.m_height));
    srWeaverSetScissorRectVulkan(w, 0, 0, sc<int32_t>(out.m_width), sc<int32_t>(out.m_height));
    if (msg.originX != m_originX || msg.originY != m_originY) {
        m_originX = msg.originX;
        m_originY = msg.originY;
        srWeaverSetPresentOrigin(w, m_originX, m_originY);
    }
    m_sr.setTarget(msg.targetPresentNs);
    m_act.apply(m_sr, [](const std::string& line) { Log::line(line); });
    srWeaverSetCommandBufferVulkan(w, f.cmd);
    const SrResult WOVEN = srWeaverWeave(w);

    barrier(f.cmd, in.m_image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, m_vk.m_queueFamily, VK_QUEUE_FAMILY_FOREIGN_EXT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0);
    barrier(f.cmd, out.m_image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, m_vk.m_queueFamily, VK_QUEUE_FAMILY_FOREIGN_EXT,
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0);
    vkEndCommandBuffer(f.cmd);

    const VkPipelineStageFlags WAITSTAGE = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo               si{
        .sType                = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount   = waitAcquire ? 1U : 0U,
        .pWaitSemaphores      = &f.acquire,
        .pWaitDstStageMask    = &WAITSTAGE,
        .commandBufferCount   = 1,
        .pCommandBuffers      = &f.cmd,
        .signalSemaphoreCount = m_vk.m_syncFdExport ? 1U : 0U,
        .pSignalSemaphores    = &f.release,
    };
    if (auto res = vkQueueSubmit(m_vk.m_queue, 1, &si, f.fence); res != VK_SUCCESS)
        return res == VK_ERROR_DEVICE_LOST ? STATUS_DEVICE_LOST : STATUS_WEAVE_FAILED;
    f.pending = true;
    srWeaverWeaveSubmittedVulkan(w, m_vk.m_queue); // FUNCTION_UNSUPPORTED on old runtimes = no late latching

    if (m_vk.m_syncFdExport) {
        VkSemaphoreGetFdInfoKHR gfi{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR, .semaphore = f.release, .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT};
        int                     fd = -1;
        if (m_vk.m_getSemaphoreFd(m_vk.m_device, &gfi, &fd) != VK_SUCCESS)
            return STATUS_FENCE_FAILED;
        done.releaseFence = CFileDescriptor{fd};
    } else {
        // no exportable fence: the reply itself is the completion signal
        if (vkWaitForFences(m_vk.m_device, 1, &f.fence, VK_TRUE, sc<uint64_t>(FENCE_TIMEOUT_MS) * 1'000'000ULL) != VK_SUCCESS)
            return STATUS_DEVICE_LOST;
        f.pending = false;
    }

    if (WOVEN == SR_ERROR_GRAPHICS_DEVICE_LOST)
        return STATUS_DEVICE_LOST;
    if (SR_FAILED(WOVEN)) {
        Log::line(std::format("srWeaverWeave: {}", srResultString(WOVEN)));
        return STATUS_WEAVE_FAILED;
    }
    done.flags |= DONE_WOVEN;
    return STATUS_OK;
}

void CHelper::onWeave(SWeave& msg) {
    const auto T0 = std::chrono::steady_clock::now();
    SWeaveDone done{.frameId = msg.frameId, .outputId = msg.outputId};

    const auto IN  = m_buffers.find(msg.inputId);
    const auto OUT = m_buffers.find(msg.outputId);
    if (m_status.state != STATE_READY)
        done.status = STATUS_NOT_READY;
    else if (IN == m_buffers.end() || OUT == m_buffers.end())
        done.status = STATUS_UNKNOWN_BUFFER;
    else if (IN->second->m_role != ROLE_INPUT || OUT->second->m_role != ROLE_OUTPUT)
        done.status = STATUS_BAD_BUFFER;
    else
        done.status = weave(msg, *IN->second, *OUT->second, done);

    // revision 2: a re-weave of the previous input for the eyes' new position. The weave itself is
    // the same; the flag is the client's statement that nothing was rendered, kept for the counts
    // and checked against the input this helper last wove
    if (msg.flags & WEAVE_INPUT_UNCHANGED) {
        ++m_reweaves;
        if (msg.inputId != m_lastInputId && m_opts.verbose)
            Log::line(std::format("WEAVE {}: input {} marked unchanged, but the last weave read input {}", msg.frameId, msg.inputId, m_lastInputId));
    }
    m_lastInputId = msg.inputId;

    done.cpuUs     = sc<uint32_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - T0).count());
    done.horizonUs = m_sr.horizonUs();
    done.tracking  = m_sr.trackingState();
    if (done.status != STATUS_OK || (m_opts.verbose && m_weaves < 3))
        Log::line(
            std::format("WEAVE {}: input {} -> output {}: status {} cpu {} us horizon {} us", msg.frameId, msg.inputId, msg.outputId, done.status, done.cpuUs, done.horizonUs));
    ++m_weaves;
    send(done);

    // after the answer: the client is waiting for that one
    if (m_actChanged || std::chrono::steady_clock::now() - m_actReadAt > std::chrono::seconds(ACT_READ_INTERVAL_S))
        reportAct();

    if (done.status == STATUS_DEVICE_LOST) {
        fail(REASON_VULKAN, "GPU device lost while weaving");
        m_quit = true;
    }
}

void CHelper::onSetLens(const SSetLens& msg) {
    if (auto err = m_sr.setLens(msg.want == LENS_ON); !err.empty()) {
        Log::line(std::format("SET_LENS {}: {}", lensName(msg.want), err));
        m_status.message = err.substr(0, MAX_STRING);
        sendStatus();
        return;
    }
    Log::line(std::format("lens requested {}", lensName(msg.want)));
}

void CHelper::onSetParams(const SSetParams& msg) {
    SrWeaver w = m_sr.m_weaver;
    if (!w)
        return;
    if (msg.mask & PARAM_CONTRAST)
        srWeaverSetContrast(w, msg.contrast);
    if (msg.mask & PARAM_ACT_MODE)
        srWeaverSetACTMode(w, sc<SrACTMode>(msg.actMode));
    if (msg.mask & PARAM_PHASE_ADJUST)
        srWeaverSetPhaseCenterAdjust(w, msg.phaseAdjust);
    if (msg.mask & PARAM_SIMULATED_VIEWER) {
        std::optional<std::pair<SVec3, SVec3>> eyes;
        if (msg.simulated)
            eyes = std::pair{msg.leftEye, msg.rightEye};
        if (auto err = m_sr.setSimulatedViewer(eyes); !err.empty())
            Log::line(err);
        else if (eyes)
            m_status.caps |= CAP_SIMULATED_VIEWER;
    }
}

void CHelper::onSetAct(const SSetAct& msg) {
    if (m_status.protocol < 3)
        return;
    m_act.request(msg); // applied right before the next weave
    m_actChanged = true;
}

void CHelper::reportAct() {
    if (m_status.protocol < 3 || m_status.state != STATE_READY || !m_sr.m_weaver)
        return;
    m_actChanged  = false;
    m_actReadAt   = std::chrono::steady_clock::now();
    const auto ST = m_act.state(m_sr);
    if (ST == m_actSent)
        return;
    m_actSent = ST;
    send(ST);
}

bool CHelper::handle(SDecoded& in) {
    std::visit(
        [&]<typename T>(T& m) {
            if constexpr (std::is_same_v<T, SHello>)
                onHello(m);
            else if constexpr (std::is_same_v<T, SImportBuffer>)
                onImport(m);
            else if constexpr (std::is_same_v<T, SReleaseBuffer>)
                onRelease(m);
            else if constexpr (std::is_same_v<T, SWeave>)
                onWeave(m);
            else if constexpr (std::is_same_v<T, SSetLens>)
                onSetLens(m);
            else if constexpr (std::is_same_v<T, SSetParams>)
                onSetParams(m);
            else if constexpr (std::is_same_v<T, SSetAct>)
                onSetAct(m);
            else if constexpr (std::is_same_v<T, SShutdown>) {
                Log::line("SHUTDOWN");
                m_quit = true;
            } else
                Log::line(std::format("ignoring {} ({})", messageName(in.type), in.type));
        },
        in.msg);
    return !m_quit;
}

int CHelper::run() {
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGHUP);
    sigprocmask(SIG_BLOCK, &mask, nullptr);
    m_signalFd = CFileDescriptor{signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK)};

    // This thread is the weave thread: realtime from here on (docs/openxr/13-stereo-sr.md §15).
    // The one-off device/runtime bring-up below runs at SCHED_OTHER rather than on that budget.
    auto& rt = Realtime::scheduler();
    rt->setLogSink([](Realtime::eLogLevel, std::string_view text) { Log::line(text); });
    // rtkit's realtime can end in SIGKILL (a hard RLIMIT_RTTIME): acceptable here, not in the
    // compositor. A killed helper is a moment of 2D, and the second one comes back at nice -15.
    rt->setProcessKind(Realtime::PROCESS_DISPOSABLE);
    rt->setMode(m_opts.realtime);
    rt->addCurrentThread("sr weave", Realtime::PRIO_SR_WEAVE);
    {
        Realtime::CScopedNormalPolicy rtGuard("helper startup");
        startup();
    }

    while (!m_quit) {
        std::array<pollfd, 3> fds = {
            pollfd{.fd = m_opts.socket.get(), .events = POLLIN, .revents = 0},
            pollfd{.fd = m_signalFd.get(), .events = POLLIN, .revents = 0},
            pollfd{.fd = m_sr.eventFd(), .events = POLLIN, .revents = 0},
        };
        int TIMEOUT = m_status.state == STATE_WAITING_FOR_DISPLAY ? DISPLAY_POLL_MS : -1;
        if (m_lensCheckAt) {
            const auto LEFT = std::chrono::duration_cast<std::chrono::milliseconds>(*m_lensCheckAt - std::chrono::steady_clock::now()).count();
            TIMEOUT         = std::max<int>(0, TIMEOUT < 0 ? sc<int>(LEFT) : std::min<int>(TIMEOUT, sc<int>(LEFT)));
        }
        // SIGXCPU demotions and their backoff re-promotions (signals interrupt poll)
        if (const int RT = rt->service(); RT >= 0)
            TIMEOUT = TIMEOUT < 0 ? RT : std::min(TIMEOUT, RT);
        const int N = poll(fds.data(), fds[2].fd >= 0 ? 3 : 2, TIMEOUT);
        if (N < 0 && errno != EINTR) {
            Log::line(std::format("poll: {}", std::strerror(errno)));
            m_exitCode = 1;
            break;
        }

        if (fds[1].revents & POLLIN) {
            signalfd_siginfo si{};
            (void)read(m_signalFd.get(), &si, sizeof(si));
            Log::line(std::format("signal {}: exiting", si.ssi_signo));
            break;
        }

        if (fds[2].fd >= 0 && (fds[2].revents & POLLIN) && m_sr.drain()) {
            if (m_sr.displayLost() && m_status.state == STATE_READY) {
                Log::line("SR display lost; weaving pauses until it is back");
                m_status.state = STATE_WAITING_FOR_DISPLAY;
                m_waitStart    = std::chrono::steady_clock::now();
                m_waitHinted   = false;
            }
            if (m_helloSeen)
                sendStatus();
        }

        tryBecomeReady();
        checkLensRelease();

        if (fds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            // drain everything queued before going back to poll
            while (!m_quit) {
                auto got = Transport::receive(m_opts.socket.get(), true);
                if (got.status == Transport::RECV_WOULD_BLOCK)
                    break;
                if (got.status == Transport::RECV_EOF) {
                    Log::line("client closed the socket: exiting");
                    m_quit = true;
                    break;
                }
                if (got.status == Transport::RECV_ERROR) {
                    Log::line(std::format("protocol error: {}; exiting", got.error));
                    m_exitCode = 3;
                    m_quit     = true;
                    break;
                }
                handle(got.decoded);
            }
        }
    }

    Log::line(std::format("exiting after {} weaves, {} of them re-weaves of an unchanged input (code {})", m_weaves, m_reweaves, m_exitCode));
    return m_exitCode;
}
