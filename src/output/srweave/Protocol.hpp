#pragma once

// hypxr-srweave wire protocol, version 1, revision 3 (docs/openxr/13-stereo-sr.md §4).
//
// The compositor and the out-of-process LeiaSR weave helper (tools/hypxr-srweave) talk over an
// AF_UNIX SOCK_SEQPACKET socketpair: one message per packet, fds attached with SCM_RIGHTS. This
// file is the whole codec. It is pure (no I/O, no globals), shared verbatim by both processes,
// and depends on nothing but the STL and hyprutils' CFileDescriptor, so the helper can compile it
// without the rest of the compositor. Transport.hpp does the socket half.
//
// Payloads are serialized field by field, little-endian, with no padding: never a memcpy of a
// struct, so neither side's ABI leaks onto the wire. A payload may grow at its end within a major
// version (decoders ignore trailing bytes); one shorter than the fields a decoder knows is an error.

#include <hyprutils/os/FileDescriptor.hpp>

#include <array>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <variant>
#include <vector>

namespace SrWeave::Proto {
    using Hyprutils::OS::CFileDescriptor;

    inline constexpr uint32_t MAGIC = 0x52535848; // "HXSR" read as little-endian bytes
    // the wire major, in every header: a packet of another major is refused
    inline constexpr uint16_t VERSION = 1;
    // the feature revision within the major, negotiated once: HELLO offers a range, STATUS.protocol
    // answers the one in use. Revision 2 added WEAVE_INPUT_UNCHANGED (docs §4, §5.3), revision 3
    // SET_ACT and ACT_STATE (§5.8): neither side sends those below revision 3.
    inline constexpr uint16_t REVISION      = 3;
    inline constexpr uint16_t MIN_REVISION  = 1;
    inline constexpr size_t   HEADER_SIZE   = 16;
    inline constexpr size_t   MAX_PACKET    = 4096;
    inline constexpr size_t   MAX_FDS       = 4;
    inline constexpr size_t   MAX_PLANES    = 4;
    inline constexpr size_t   MAX_MODIFIERS = 64;
    inline constexpr size_t   MAX_STRING    = 256;
    // the largest anti-crosstalk coefficient: at half of each view in the other there is no
    // separation left to restore (a display that leaks 2.5% takes 0.025)
    inline constexpr float ACT_FACTOR_MAX = 0.5F;

    enum eMessageType : uint16_t {
        MSG_HELLO          = 1,  // C->H
        MSG_STATUS         = 2,  // H->C, on HELLO and on every state / lens / tracking change
        MSG_FORMATS        = 3,  // H->C, one per supported (role, fourcc) once READY
        MSG_IMPORT_BUFFER  = 4,  // C->H, one dmabuf fd per plane
        MSG_IMPORT_RESULT  = 5,  // H->C
        MSG_RELEASE_BUFFER = 6,  // C->H
        MSG_WEAVE          = 7,  // C->H, optional acquire sync_file
        MSG_WEAVE_DONE     = 8,  // H->C, optional release sync_file
        MSG_SET_LENS       = 9,  // C->H
        MSG_SET_PARAMS     = 10, // C->H
        MSG_SHUTDOWN       = 11, // C->H
        MSG_SET_ACT        = 12, // C->H, revision 3
        MSG_ACT_STATE      = 13, // H->C, revision 3, once READY and whenever a value changes
    };

    enum eHelperState : uint16_t {
        STATE_STARTING            = 0,
        STATE_WAITING_FOR_DISPLAY = 1,
        STATE_READY               = 2,
        STATE_FAILED              = 3,
    };

    enum eFailReason : uint16_t {
        REASON_NONE             = 0,
        REASON_VERSION_MISMATCH = 1,
        REASON_RUNTIME          = 2, // srCreateInstance / the SR service
        REASON_DISPLAY          = 3, // the SR display never became valid, or is not the expected one
        REASON_VULKAN           = 4, // no usable VkDevice on the requested render node
        REASON_WEAVER           = 5, // srCreateWeaverVulkan or external routing refused
        REASON_PROTOCOL         = 6,
    };

    enum eCaps : uint32_t {
        CAP_EXTERNAL_ROUTING = (1 << 0),
        CAP_TARGET_TIME      = (1 << 1), // srWeaverSetTargetTime works; otherwise per-frame srWeaverSetLatency
        CAP_LATE_LATCH       = (1 << 2), // srWeaverWeaveSubmittedVulkan works
        CAP_COMPOSE          = (1 << 3),
        CAP_SYNC_FD_IMPORT   = (1 << 4), // acquire fences are waited on the GPU (else a CPU poll)
        CAP_SYNC_FD_EXPORT   = (1 << 5), // WEAVE_DONE carries a release fence (else it is sent after a CPU wait)
        CAP_SIMULATED_VIEWER = (1 << 6),
        CAP_LENS             = (1 << 7), // lens control allowed (helper started with --allow-lens)
    };

    enum eBufferRole : uint16_t {
        ROLE_INPUT  = 1, // side-by-side views, sampled by the weaver
        ROLE_OUTPUT = 2, // woven panel image, the weaver's color attachment
        ROLE_LAYER  = 3, // reserved: Leia's 2D compose layer
    };

    enum eLensState : uint16_t {
        LENS_UNKNOWN = 0,
        LENS_OFF     = 1,
        LENS_ON      = 2,
    };

    enum eTrackingState : uint16_t {
        TRACKING_UNKNOWN     = 0,
        TRACKING_TRACKING    = 1,
        TRACKING_LOST        = 2,
        TRACKING_RESTED      = 3,
        TRACKING_OUT_OF_ZONE = 4,
        TRACKING_SIMULATED   = 5,
    };

    enum eWeaveFlags : uint32_t {
        WEAVE_HAS_ACQUIRE_FENCE = (1 << 0), // derived by the encoder from SWeave::acquireFence
        WEAVE_LAYER_UNCHANGED   = (1 << 1),
        // revision 2: the input's pixels are the ones it held at its previous WEAVE (the client
        // has not written it since): a re-weave of an unchanged scene for the eyes' new position
        WEAVE_INPUT_UNCHANGED = (1 << 2),
    };

    enum eWeaveDoneFlags : uint32_t {
        DONE_HAS_RELEASE_FENCE = (1 << 0), // derived by the encoder from SWeaveDone::releaseFence
        DONE_WOVEN             = (1 << 1), // the weaver ran (vs an error / a blank fallback)
    };

    enum eStatusCode : int32_t {
        STATUS_OK             = 0,
        STATUS_UNKNOWN_BUFFER = -1,
        STATUS_BAD_BUFFER     = -2, // wrong role / format / size for the request
        STATUS_IMPORT_FAILED  = -3,
        STATUS_NOT_READY      = -4,
        STATUS_WEAVE_FAILED   = -5,
        STATUS_DEVICE_LOST    = -6,
        STATUS_FENCE_FAILED   = -7,
        STATUS_NOT_ALLOWED    = -8,
        STATUS_DUPLICATE_ID   = -9,
    };

    enum eParamsMask : uint32_t {
        PARAM_CONTRAST          = (1 << 0),
        PARAM_ACT_MODE          = (1 << 1),
        PARAM_PHASE_ADJUST      = (1 << 2),
        PARAM_SIMULATED_VIEWER  = (1 << 3),
        PARAM_SHADER_SRGB_READ  = (1 << 4),
        PARAM_SHADER_SRGB_WRITE = (1 << 5),
    };

    // SrACTMode's values
    enum eActMode : uint32_t {
        ACT_MODE_OFF     = 0,
        ACT_MODE_STATIC  = 1,
        ACT_MODE_DYNAMIC = 2,
    };

    // the anti-crosstalk values, in SSetAct::mask and SActState
    enum eActMask : uint32_t {
        ACT_MODE    = (1 << 0),
        ACT_STATIC  = (1 << 1),
        ACT_DYNAMIC = (1 << 2),
    };

    struct SVec3 {
        float x = 0.F, y = 0.F, z = 0.F;

        bool  operator==(const SVec3&) const = default;
    };

    struct SHello {
        uint16_t    protoMin   = MIN_REVISION; // the revisions the client speaks
        uint16_t    protoMax   = REVISION;
        uint32_t    flags      = 0;
        std::string clientName = "";

        bool        operator==(const SHello&) const = default;
    };

    struct SStatus {
        uint16_t                protocol       = REVISION;       // the revision in use (negotiateRevision)
        uint16_t                state          = STATE_STARTING; // eHelperState
        uint16_t                reason         = REASON_NONE;    // eFailReason
        uint32_t                caps           = 0;              // eCaps
        int32_t                 panelWidth     = 0;              // the SR display's native resolution
        int32_t                 panelHeight    = 0;
        int32_t                 locLeft        = 0; // srDisplayGetLocation, desktop device pixels
        int32_t                 locTop         = 0;
        int32_t                 locRight       = 0;
        int32_t                 locBottom      = 0;
        int32_t                 recTexWidth    = 0; // srDisplayGetRecommendedTextureSize (both views)
        int32_t                 recTexHeight   = 0;
        float                   viewScaleX     = 0.F;
        float                   viewScaleY     = 0.F;
        uint64_t                displayId      = 0;
        std::string             productCode    = "";
        std::string             connector      = "";
        uint32_t                renderMajor    = 0; // the helper's VkDevice render node
        uint32_t                renderMinor    = 0;
        std::array<uint8_t, 16> deviceUuid     = {};
        uint16_t                lens           = LENS_UNKNOWN;     // eLensState
        uint16_t                tracking       = TRACKING_UNKNOWN; // eTrackingState
        std::string             runtimeVersion = "";
        std::string             message        = "";

        bool                    operator==(const SStatus&) const = default;
    };

    struct SFormats {
        uint16_t              role   = ROLE_INPUT; // eBufferRole
        uint32_t              fourcc = 0;
        std::vector<uint64_t> modifiers;

        bool                  operator==(const SFormats&) const = default;
    };

    struct SPlane {
        uint32_t offset = 0;
        uint32_t stride = 0;

        bool     operator==(const SPlane&) const = default;
    };

    struct SImportBuffer {
        uint32_t                     bufferId = 0; // client-chosen, nonzero
        uint16_t                     role     = ROLE_INPUT;
        uint32_t                     width    = 0;
        uint32_t                     height   = 0;
        uint32_t                     fourcc   = 0;
        uint64_t                     modifier = 0;
        std::vector<SPlane>          planes;
        std::vector<CFileDescriptor> fds; // exactly one per plane
    };

    struct SImportResult {
        uint32_t    bufferId = 0;
        int32_t     status   = STATUS_OK; // eStatusCode
        std::string message  = "";

        bool        operator==(const SImportResult&) const = default;
    };

    struct SReleaseBuffer {
        uint32_t bufferId = 0;

        bool     operator==(const SReleaseBuffer&) const = default;
    };

    struct SWeave {
        uint64_t        frameId         = 0;
        uint32_t        inputId         = 0;
        uint32_t        outputId        = 0;
        uint32_t        layerId         = 0; // 0 = none
        uint32_t        flags           = 0; // eWeaveFlags; HAS_ACQUIRE_FENCE is derived on encode
        int32_t         originX         = 0; // srWeaverSetPresentOrigin, panel-relative device pixels
        int32_t         originY         = 0;
        uint64_t        targetPresentNs = 0; // CLOCK_MONOTONIC instant to predict the eyes for (scanout start + the user's offset); 0 = none
        CFileDescriptor acquireFence;
    };

    struct SWeaveDone {
        uint64_t        frameId   = 0;
        uint32_t        outputId  = 0;
        int32_t         status    = STATUS_OK; // eStatusCode
        uint32_t        flags     = 0;         // eWeaveDoneFlags; HAS_RELEASE_FENCE is derived on encode
        uint32_t        cpuUs     = 0;         // helper CPU time from receipt to submit
        uint32_t        horizonUs = 0;         // srWeaverGetLatency after the weave
        uint16_t        tracking  = TRACKING_UNKNOWN;
        CFileDescriptor releaseFence;
    };

    struct SSetLens {
        uint16_t want = LENS_OFF; // eLensState, OFF or ON

        bool     operator==(const SSetLens&) const = default;
    };

    struct SSetParams {
        uint32_t mask        = 0; // eParamsMask: which of the fields below apply
        float    contrast    = 0.F;
        uint32_t actMode     = 0;
        float    phaseAdjust = 0.F;
        uint16_t simulated   = 0; // with PARAM_SIMULATED_VIEWER: 1 = use the eyes below, 0 = tracked viewer
        SVec3    leftEye;
        SVec3    rightEye;

        bool     operator==(const SSetParams&) const = default;
    };

    struct SShutdown {
        bool operator==(const SShutdown&) const = default;
    };

    // The whole set of anti-crosstalk overrides: a value whose mask bit is clear is the runtime's own
    // again. Coefficients are fractions (0.025 = 2.5%).
    struct SSetAct {
        uint32_t mask          = 0; // eActMask
        uint32_t mode          = 0; // eActMode
        float    staticFactor  = 0.F;
        float    dynamicFactor = 0.F;

        bool     operator==(const SSetAct&) const = default;
    };

    struct SActState {
        uint32_t known         = 0; // eActMask: the values below that the runtime reports
        uint32_t refused       = 0; // eActMask: overrides the runtime did not take
        uint32_t mode          = 0; // in effect, from the runtime's getters
        float    staticFactor  = 0.F;
        float    dynamicFactor = 0.F;
        uint32_t ownMode       = 0; // what the runtime uses without the override
        float    ownStatic     = 0.F;
        float    ownDynamic    = 0.F;

        bool     operator==(const SActState&) const = default;
    };

    // a message of a type this build does not know: skipped by the receiver, its fds closed
    struct SUnknown {
        uint16_t type = 0;

        bool     operator==(const SUnknown&) const = default;
    };

    using UMessage =
        std::variant<SHello, SStatus, SFormats, SImportBuffer, SImportResult, SReleaseBuffer, SWeave, SWeaveDone, SSetLens, SSetParams, SShutdown, SSetAct, SActState, SUnknown>;

    // An encoded packet. `fds` are BORROWED from the message that was encoded: they stay owned by
    // it and must outlive the send.
    struct SEncoded {
        std::vector<uint8_t> bytes;
        std::vector<int>     fds;
    };

    enum eDecodeError : uint8_t {
        DECODE_SHORT_HEADER = 1,
        DECODE_BAD_MAGIC,
        DECODE_BAD_VERSION,
        DECODE_SIZE_MISMATCH,
        DECODE_TRUNCATED,
        DECODE_BAD_VALUE,
        DECODE_FD_MISMATCH,
        DECODE_TOO_LARGE,
    };

    struct SDecodeError {
        eDecodeError code = DECODE_BAD_VALUE;
        std::string  what = "";
    };

    struct SDecoded {
        uint16_t type = 0;
        uint32_t seq  = 0;
        UMessage msg;
    };

    // the revision a helper speaking MIN_REVISION..REVISION uses with a client offering
    // clientMin..clientMax: the highest both speak, or 0 when the ranges do not meet
    uint16_t    negotiateRevision(uint16_t clientMin, uint16_t clientMax);

    uint16_t    messageType(const UMessage& msg);
    const char* messageName(uint16_t type);
    const char* stateName(uint16_t state);
    const char* lensName(uint16_t lens);
    const char* actModeName(uint32_t mode);

    // `act` with only what a runtime may be given: an unknown mode and a negative or non-finite
    // coefficient lose their mask bit, a coefficient is at most ACT_FACTOR_MAX, unset fields are 0
    SSetAct sanitizeAct(SSetAct act);

    // One overload per message type (explicitly instantiated in Protocol.cpp) so a message that
    // owns fds can be encoded in place, and one for the variant.
    template <typename T>
    std::expected<SEncoded, std::string> encode(const T& msg, uint32_t seq);
    std::expected<SEncoded, std::string> encodeVariant(const UMessage& msg, uint32_t seq);

    // `fds` are the descriptors that arrived with the packet; they are consumed — moved into the
    // decoded message, or closed when the message does not carry them or the packet is rejected.
    std::expected<SDecoded, SDecodeError> decode(std::span<const uint8_t> packet, std::vector<CFileDescriptor>&& fds);
}
