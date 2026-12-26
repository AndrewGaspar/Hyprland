#include "SrSession.hpp"
#include "Log.hpp"
#include "VulkanContext.hpp"

#include <sys/eventfd.h>
#include <unistd.h>

#include <hyprutils/memory/Casts.hpp>

#include <array>
#include <chrono>
#include <cstring>
#include <format>
#include <vector>

using namespace SrWeave;
using Hyprutils::Memory::rc;
using Hyprutils::Memory::sc;

static uint64_t monotonicNs() {
    return sc<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

static const char* srResultName(SrResult r) {
    switch (r) {
        case SR_SUCCESS: return "SUCCESS";
        case SR_DECLINED: return "DECLINED";
        case SR_ERROR_VALIDATION_FAILURE: return "VALIDATION_FAILURE";
        case SR_ERROR_RUNTIME_FAILURE: return "RUNTIME_FAILURE";
        case SR_ERROR_OUT_OF_MEMORY: return "OUT_OF_MEMORY";
        case SR_ERROR_RUNTIME_UNAVAILABLE: return "RUNTIME_UNAVAILABLE";
        case SR_ERROR_DEVICE_NOT_AVAILABLE: return "DEVICE_NOT_AVAILABLE";
        case SR_ERROR_HANDLE_INVALID: return "HANDLE_INVALID";
        case SR_ERROR_DISPLAY_NOT_FOUND: return "DISPLAY_NOT_FOUND";
        case SR_ERROR_FEATURE_NOT_SUPPORTED: return "FEATURE_NOT_SUPPORTED";
        case SR_ERROR_GRAPHICS_DEVICE_LOST: return "GRAPHICS_DEVICE_LOST";
        case SR_ERROR_FUNCTION_UNSUPPORTED: return "FUNCTION_UNSUPPORTED";
        case SR_ERROR_API_VERSION_UNSUPPORTED: return "API_VERSION_UNSUPPORTED";
        case SR_ERROR_LENS_NOT_AVAILABLE: return "LENS_NOT_AVAILABLE";
        case SR_ERROR_PLATFORM_DISCONNECTED: return "PLATFORM_DISCONNECTED";
        case SR_ERROR_ACCESS_DENIED: return "ACCESS_DENIED";
        default: return "?";
    }
}

std::string SrWeave::srResultString(SrResult r) {
    return std::format("{} ({})", srResultName(r), sc<int>(r));
}

void SR_CALL CSrSession::onLog(SrLogLevel level, const char* message, void* user) {
    const auto* SELF = sc<const CSrSession*>(user);
    if (level == SR_LOG_LEVEL_DEBUG && !SELF->m_verbose)
        return;
    const char* TAG = level == SR_LOG_LEVEL_ERROR ? "error" : level == SR_LOG_LEVEL_WARNING ? "warn" : level == SR_LOG_LEVEL_INFO ? "info" : "debug";
    Log::line(std::format("[sr {}] {}", TAG, message ? message : ""));
}

void SR_CALL CSrSession::onEvent(const SrSystemEvent* event, void* user) {
    auto* self = sc<CSrSession*>(user);
    if (!event)
        return;
    switch (event->eventType) {
        case SR_EVENT_TYPE_LENS_ON: self->m_lensState = Proto::LENS_ON; break;
        case SR_EVENT_TYPE_LENS_OFF: self->m_lensState = Proto::LENS_OFF; break;
        case SR_EVENT_TYPE_DISPLAY_NOT_CONNECTED:
        case SR_EVENT_TYPE_DEVICE_DISCONNECTED: self->m_displayLost = true; break;
        case SR_EVENT_TYPE_DISPLAY_CONNECTED:
        case SR_EVENT_TYPE_DEVICE_READY: self->m_displayLost = false; break;
        default: return;
    }
    self->m_changed    = true;
    const uint64_t ONE = 1;
    // the eventfd counter cannot overflow in practice, and a failed poke only delays the drain
    (void)write(self->m_eventFd.get(), &ONE, sizeof(ONE));
}

CSrSession::~CSrSession() {
    if (m_lens) {
        // srDestroyLens does not withdraw a request (sr_lens.h): put the lens back first
        if (m_lensRequested)
            srLensDisable(m_lens);
        srDestroyLens(m_lens);
    }
    if (m_monitor) {
        srSystemMonitorRemoveCallback(m_monitor, &CSrSession::onEvent, this);
        srDestroySystemMonitor(m_monitor);
    }
    if (m_weaver)
        srDestroyWeaver(m_weaver);
    if (m_display)
        srDestroyDisplay(m_display);
    if (m_instance)
        srDestroyInstance(m_instance);
}

std::string CSrSession::createInstance(bool verbose) {
    m_verbose = verbose;
    m_eventFd = Hyprutils::OS::CFileDescriptor{eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)};

    SrInstanceCreateInfo ici{};
    ici.applicationName = "hypxr-srweave";
    if (auto r = srCreateInstance(&ici, &m_instance); SR_FAILED(r)) {
        m_instance = nullptr;
        return std::format("srCreateInstance: {} — is the LeiaSR runtime installed and its service (leiasr.service) running?", srResultString(r));
    }
    srSetLogCallback(m_instance, &CSrSession::onLog, this);

    SrSystemMonitorCreateInfo mci{};
    if (SR_SUCCEEDED(srCreateSystemMonitor(m_instance, &mci, &m_monitor)))
        srSystemMonitorAddCallback(m_monitor, &CSrSession::onEvent, this);
    else
        m_monitor = nullptr;

    // Before the display: an uninitialised instance never reports a valid SR display (that is
    // what made Leia's own vulkan_weaving_linux print "SR display not ready after 2 s"). The
    // weaver is not a sense, so creating it later is fine.
    if (auto r = srInitialize(m_instance); SR_FAILED(r))
        return std::format("srInitialize: {}", srResultString(r));

    SrDisplayCreateInfo dci{};
    dci.window = 0;
    if (auto r = srCreateDisplay(m_instance, &dci, &m_display); SR_FAILED(r)) {
        m_display = nullptr;
        return std::format("srCreateDisplay: {}", srResultString(r));
    }
    return "";
}

bool CSrSession::pollDisplay(Proto::SStatus& st, bool acceptNoLocation) {
    if (!m_display)
        return false;

    SrBool32 valid = SR_FALSE;
    SrRecti  loc{};
    srDisplayIsValid(m_display, &valid);
    srDisplayGetLocation(m_display, &loc);

    std::array<char, 64> version{};
    if (SR_SUCCEEDED(srGetRuntimeVersion(m_instance, version.data(), version.size())))
        st.runtimeVersion = version.data();

    if (valid != SR_TRUE)
        return false;
    // Valid with an empty location: the runtime knows the panel (native mode from its FPC) but
    // sees no desktop monitor at that mode — every output asleep (DPMS off), or a fractional
    // scale under X11. Under external routing the compositor owns placement, so the location is
    // only a cross-check; the caller decides after a grace period.
    const bool HASLOCATION = loc.right > loc.left && loc.bottom > loc.top;
    if (!HASLOCATION && !acceptNoLocation)
        return false;

    int32_t w = 0, h = 0, tw = 0, th = 0;
    float   sx = 0.F, sy = 0.F;
    srDisplayGetPhysicalResolution(m_display, &w, &h);
    srDisplayGetRecommendedTextureSize(m_display, &tw, &th);
    if (SR_FAILED(srDisplayGetRecommendedViewScale(m_display, &sx, &sy))) {
        sx = 0.F;
        sy = 0.F;
    }
    uint64_t id = 0;
    srDisplayGetIdentifier(m_display, &id);

    st.panelWidth   = w;
    st.panelHeight  = h;
    st.locLeft      = sc<int32_t>(loc.left);
    st.locTop       = sc<int32_t>(loc.top);
    st.locRight     = sc<int32_t>(loc.right);
    st.locBottom    = sc<int32_t>(loc.bottom);
    st.recTexWidth  = tw;
    st.recTexHeight = th;
    st.viewScaleX   = sx;
    st.viewScaleY   = sy;
    st.displayId    = id;

    uint32_t n = 0;
    if (SR_SUCCEEDED(srEnumerateDisplays(m_instance, &n, nullptr)) && n > 0) {
        std::vector<SrDisplayDescriptor> descs(n);
        if (SR_SUCCEEDED(srEnumerateDisplays(m_instance, &n, descs.data()))) {
            for (uint32_t i = 0; i < n; ++i) {
                if (descs[i].displayId != id)
                    continue;
                st.productCode = std::string(descs[i].productCode, strnlen(descs[i].productCode, sizeof(descs[i].productCode)));
                st.connector   = std::string(descs[i].connector, strnlen(descs[i].connector, sizeof(descs[i].connector)));
            }
        }
    }
    return true;
}

std::string CSrSession::createWeaver(CVulkanContext& vk, uint32_t& caps) {
    SrWeaverRoutingCapabilities routingCaps{};
    SrRuntimeCapabilities       rtCaps{};
    rtCaps.pNext = &routingCaps;
    if (SR_FAILED(srGetRuntimeCapabilities(m_instance, &rtCaps)) || routingCaps.externalRouting != SR_TRUE)
        return "this LeiaSR runtime does not support SR_WEAVER_ROUTING_EXTERNAL (needed so the compositor, not the SDK, owns placement and the lens)";
    if (!(rtCaps.weaverBackends & SR_WEAVER_BACKEND_VULKAN_BIT))
        return "this LeiaSR runtime has no Vulkan weaver backend";

    SrWeaverRoutingInfo routing{};
    routing.mode = SR_WEAVER_ROUTING_EXTERNAL;

    SrWeaverCreateInfoVulkan wci{};
    wci.pNext          = &routing;
    wci.device         = vk.m_device;
    wci.physicalDevice = vk.m_physical;
    wci.graphicsQueue  = vk.m_queue;
    wci.commandPool    = rc<SrVkCommandPool>(vk.m_pool);
    wci.window         = 0;
    if (auto r = srCreateWeaverVulkan(m_instance, &wci, &m_weaver); SR_FAILED(r)) {
        m_weaver = nullptr;
        return std::format("srCreateWeaverVulkan: {}", srResultString(r));
    }
    caps |= Proto::CAP_EXTERNAL_ROUTING;

    // the output fills the panel from its top-left corner: origin (0,0), device pixels
    if (auto r = srWeaverSetPresentOrigin(m_weaver, 0, 0); SR_FAILED(r))
        Log::line(std::format("srWeaverSetPresentOrigin(0,0): {} — weaving without an explicit origin", srResultString(r)));

    // the absolute target time and its clock are documented Windows-only "today": probe both
    uint64_t srNow = 0;
    if (SR_SUCCEEDED(srGetTimeUs(m_instance, &srNow)) && SR_SUCCEEDED(srWeaverSetTargetTime(m_weaver, 0))) {
        m_targetTime = true;
        caps |= Proto::CAP_TARGET_TIME;
    }

    SrBool32 latch = SR_FALSE;
    if (SR_SUCCEEDED(srWeaverIsLateLatchingEnabled(m_weaver, &latch)) && latch == SR_TRUE)
        caps |= Proto::CAP_LATE_LATCH;
    if (SR_SUCCEEDED(srWeaverSetComposeOrder(m_weaver, SR_COMPOSE_ORDER_NONE)))
        caps |= Proto::CAP_COMPOSE;
    return "";
}

std::string CSrSession::createLens() {
    SrLensCreateInfo lci{};
    if (auto r = srCreateLens(m_instance, &lci, &m_lens); SR_FAILED(r)) {
        m_lens = nullptr;
        return std::format("srCreateLens: {}", srResultString(r));
    }
    // one query at start-up (~10 ms; never per frame, LeiaSR-Runtime issue #4); events after that
    SrBool32 enabled = SR_FALSE;
    if (SR_SUCCEEDED(srLensIsEnabled(m_lens, &enabled)) && m_lensState == Proto::LENS_UNKNOWN)
        m_lensState = enabled == SR_TRUE ? Proto::LENS_ON : Proto::LENS_OFF;
    return "";
}

bool CSrSession::lensRequestedOn() const {
    return m_lensRequested;
}

std::optional<bool> CSrSession::lensWantedByService() const {
    SrBool32 wanted = SR_FALSE;
    if (!m_lens || SR_FAILED(srLensIsEnabledByPreference(m_lens, &wanted)))
        return std::nullopt;
    return wanted == SR_TRUE;
}

bool CSrSession::hasLens() const {
    return m_lens != nullptr;
}

std::string CSrSession::setLens(bool on) {
    if (!m_lens)
        return "lens control is not enabled (start the helper with --allow-lens)";
    const SrResult R = on ? srLensEnable(m_lens) : srLensDisable(m_lens);
    if (SR_FAILED(R))
        return std::format("{}: {}", on ? "srLensEnable" : "srLensDisable", srResultString(R));
    m_lensRequested = on;
    return "";
}

std::string CSrSession::setSimulatedViewer(const std::optional<std::pair<Proto::SVec3, Proto::SVec3>>& eyes) {
    if (!m_weaver)
        return "no weaver";
    SrResult r = SR_SUCCESS;
    if (eyes) {
        SrSimulatedViewer v{};
        v.leftEye  = {.x = eyes->first.x, .y = eyes->first.y, .z = eyes->first.z};
        v.rightEye = {.x = eyes->second.x, .y = eyes->second.y, .z = eyes->second.z};
        r          = srWeaverSetSimulatedViewer(m_weaver, &v);
    } else
        r = srWeaverSetSimulatedViewer(m_weaver, nullptr);
    if (SR_FAILED(r))
        return std::format("srWeaverSetSimulatedViewer: {}", srResultString(r));
    m_simulated = eyes.has_value();
    return "";
}

void CSrSession::setTarget(uint64_t targetPresentNs) {
    if (!m_weaver || targetPresentNs == 0)
        return;
    const uint64_t NOW = monotonicNs();
    if (m_targetTime) {
        // refresh the SR-clock offset once a second: two monotonic reads bracketing one SR read
        if (NOW - m_offsetAtNs > 1'000'000'000ULL) {
            const uint64_t A    = monotonicNs();
            uint64_t       srUs = 0;
            srGetTimeUs(m_instance, &srUs);
            const uint64_t B = monotonicNs();
            m_srMinusMonoUs  = sc<int64_t>(srUs) - sc<int64_t>((A + B) / 2 / 1000);
            m_offsetAtNs     = B;
        }
        srWeaverSetTargetTime(m_weaver, sc<uint64_t>(sc<int64_t>(targetPresentNs / 1000) + m_srMinusMonoUs));
        return;
    }
    // Per weave, immediately before srWeaverWeave: the horizon is exactly this weave's target, which
    // under VRR differs from frame to frame (docs/openxr/13-stereo-sr.md §5.6). srWeaverSetLatency
    // turns the weaver's adaptive horizon (its own frame-interval estimate + one refresh) off, and
    // nothing here ever calls srWeaverSetLatencyInFrames to turn it back on, so it cannot fight the
    // compositor's prediction. A target already past predicts nothing (0).
    const uint64_t HORIZON_US = targetPresentNs > NOW ? (targetPresentNs - NOW) / 1000 : 0;
    srWeaverSetLatency(m_weaver, HORIZON_US);
}

std::string CSrSession::getMode(uint32_t& mode) {
    if (!m_weaver)
        return "no weaver";
    SrACTMode sr = SR_ACT_MODE_OFF;
    if (auto r = srWeaverGetACTMode(m_weaver, &sr); SR_FAILED(r))
        return std::format("srWeaverGetACTMode: {}", srResultString(r));
    mode = sc<uint32_t>(sr);
    return "";
}

std::string CSrSession::setMode(uint32_t mode) {
    if (!m_weaver)
        return "no weaver";
    if (auto r = srWeaverSetACTMode(m_weaver, sc<SrACTMode>(mode)); SR_FAILED(r))
        return std::format("srWeaverSetACTMode: {}", srResultString(r));
    return "";
}

std::string CSrSession::getFactor(eActFactor which, float& factor) {
    if (!m_weaver)
        return "no weaver";
    const bool STATIC = which == ACT_FACTOR_STATIC;
    if (auto r = STATIC ? srWeaverGetCrosstalkStaticFactor(m_weaver, &factor) : srWeaverGetCrosstalkDynamicFactor(m_weaver, &factor); SR_FAILED(r))
        return std::format("{}: {}", STATIC ? "srWeaverGetCrosstalkStaticFactor" : "srWeaverGetCrosstalkDynamicFactor", srResultString(r));
    return "";
}

std::string CSrSession::setFactor(eActFactor which, float factor) {
    if (!m_weaver)
        return "no weaver";
    const bool STATIC = which == ACT_FACTOR_STATIC;
    if (auto r = STATIC ? srWeaverSetCrosstalkStaticFactor(m_weaver, factor) : srWeaverSetCrosstalkDynamicFactor(m_weaver, factor); SR_FAILED(r))
        return std::format("{}: {}", STATIC ? "srWeaverSetCrosstalkStaticFactor" : "srWeaverSetCrosstalkDynamicFactor", srResultString(r));
    return "";
}

uint16_t CSrSession::trackingState() const {
    if (!m_weaver)
        return Proto::TRACKING_UNKNOWN;
    if (m_simulated)
        return Proto::TRACKING_SIMULATED;
    SrTrackingState s = SR_TRACKING_STATE_LOST;
    if (SR_FAILED(srWeaverGetTrackingState(m_weaver, &s)))
        return Proto::TRACKING_UNKNOWN;
    switch (s) {
        case SR_TRACKING_STATE_TRACKING: return Proto::TRACKING_TRACKING;
        case SR_TRACKING_STATE_LOST: return Proto::TRACKING_LOST;
        case SR_TRACKING_STATE_RESTED: return Proto::TRACKING_RESTED;
        case SR_TRACKING_STATE_OUT_OF_ZONE: return Proto::TRACKING_OUT_OF_ZONE;
        default: return Proto::TRACKING_UNKNOWN;
    }
}

uint32_t CSrSession::horizonUs() const {
    uint64_t us = 0;
    if (!m_weaver || SR_FAILED(srWeaverGetLatency(m_weaver, &us)))
        return 0;
    return sc<uint32_t>(std::min<uint64_t>(us, UINT32_MAX));
}

int CSrSession::eventFd() const {
    return m_eventFd.get();
}

bool CSrSession::drain() {
    uint64_t v = 0;
    while (read(m_eventFd.get(), &v, sizeof(v)) == sizeof(v)) {
        ;
    }
    return m_changed.exchange(false);
}

uint16_t CSrSession::lensState() const {
    return m_lensState;
}

bool CSrSession::displayLost() const {
    return m_displayLost;
}
