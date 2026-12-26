#include "Protocol.hpp"

#include <hyprutils/memory/Casts.hpp>

#include <algorithm>
#include <bit>
#include <cmath>
#include <format>
#include <type_traits>

using namespace SrWeave::Proto;
using Hyprutils::Memory::rc;
using Hyprutils::Memory::sc;

// Little-endian, padding-free field writer. Both processes run on the same little-endian host, but
// spelling the byte order out keeps the wire format independent of struct layout and of the host.
class CWireWriter {
  public:
    template <typename T>
        requires std::is_integral_v<T>
    void put(T value) {
        using U   = std::make_unsigned_t<T>;
        const U V = sc<U>(value);
        for (size_t i = 0; i < sizeof(T); ++i) {
            m_bytes.push_back(sc<uint8_t>((V >> (8 * i)) & 0xFF));
        }
    }

    void putF32(float value) {
        put(std::bit_cast<uint32_t>(value));
    }

    // false when the string is too long for the wire (the caller turns that into an encode error)
    bool putString(const std::string& value) {
        if (value.size() > MAX_STRING)
            return false;
        put(sc<uint16_t>(value.size()));
        m_bytes.insert(m_bytes.end(), value.begin(), value.end());
        return true;
    }

    void putBytes(std::span<const uint8_t> bytes) {
        m_bytes.insert(m_bytes.end(), bytes.begin(), bytes.end());
    }

    std::vector<uint8_t>& bytes() {
        return m_bytes;
    }

  private:
    std::vector<uint8_t> m_bytes;
};

// Bounds-checked reader over one payload. Every get* returns false past the end; reads after a
// failure keep failing, so a decoder can read all its fields and check ok() once.
class CWireReader {
  public:
    explicit CWireReader(std::span<const uint8_t> bytes) : m_bytes(bytes) {
        ;
    }

    template <typename T>
        requires std::is_integral_v<T>
    bool get(T& out) {
        if (!m_ok || m_bytes.size() - m_pos < sizeof(T)) {
            m_ok = false;
            return false;
        }
        using U = std::make_unsigned_t<T>;
        U v     = 0;
        for (size_t i = 0; i < sizeof(T); ++i) {
            v |= sc<U>(sc<U>(m_bytes[m_pos + i]) << (8 * i));
        }
        m_pos += sizeof(T);
        out = sc<T>(v);
        return true;
    }

    bool getF32(float& out) {
        uint32_t bits = 0;
        if (!get(bits))
            return false;
        out = std::bit_cast<float>(bits);
        return true;
    }

    bool getString(std::string& out) {
        uint16_t len = 0;
        if (!get(len))
            return false;
        if (len > MAX_STRING) {
            m_ok      = false;
            m_tooLong = true;
            return false;
        }
        if (m_bytes.size() - m_pos < len) {
            m_ok = false;
            return false;
        }
        out.assign(rc<const char*>(m_bytes.data() + m_pos), len);
        m_pos += len;
        return true;
    }

    bool getBytes(std::span<uint8_t> out) {
        if (!m_ok || m_bytes.size() - m_pos < out.size()) {
            m_ok = false;
            return false;
        }
        std::copy_n(m_bytes.begin() + m_pos, out.size(), out.begin());
        m_pos += out.size();
        return true;
    }

    bool ok() const {
        return m_ok;
    }

    bool tooLong() const {
        return m_tooLong;
    }

  private:
    std::span<const uint8_t> m_bytes;
    size_t                   m_pos     = 0;
    bool                     m_ok      = true;
    bool                     m_tooLong = false;
};

template <typename T>
static uint16_t typeOf(const T& m) {
    if constexpr (std::is_same_v<T, SHello>)
        return MSG_HELLO;
    else if constexpr (std::is_same_v<T, SStatus>)
        return MSG_STATUS;
    else if constexpr (std::is_same_v<T, SFormats>)
        return MSG_FORMATS;
    else if constexpr (std::is_same_v<T, SImportBuffer>)
        return MSG_IMPORT_BUFFER;
    else if constexpr (std::is_same_v<T, SImportResult>)
        return MSG_IMPORT_RESULT;
    else if constexpr (std::is_same_v<T, SReleaseBuffer>)
        return MSG_RELEASE_BUFFER;
    else if constexpr (std::is_same_v<T, SWeave>)
        return MSG_WEAVE;
    else if constexpr (std::is_same_v<T, SWeaveDone>)
        return MSG_WEAVE_DONE;
    else if constexpr (std::is_same_v<T, SSetLens>)
        return MSG_SET_LENS;
    else if constexpr (std::is_same_v<T, SSetParams>)
        return MSG_SET_PARAMS;
    else if constexpr (std::is_same_v<T, SShutdown>)
        return MSG_SHUTDOWN;
    else if constexpr (std::is_same_v<T, SSetAct>)
        return MSG_SET_ACT;
    else if constexpr (std::is_same_v<T, SActState>)
        return MSG_ACT_STATE;
    else
        return m.type;
}

uint16_t SrWeave::Proto::negotiateRevision(uint16_t clientMin, uint16_t clientMax) {
    const auto HIGH = std::min(clientMax, REVISION);
    if (HIGH < std::max(clientMin, MIN_REVISION))
        return 0;
    return HIGH;
}

uint16_t SrWeave::Proto::messageType(const UMessage& msg) {
    return std::visit([](const auto& m) { return typeOf(m); }, msg);
}

const char* SrWeave::Proto::messageName(uint16_t type) {
    switch (type) {
        case MSG_HELLO: return "HELLO";
        case MSG_STATUS: return "STATUS";
        case MSG_FORMATS: return "FORMATS";
        case MSG_IMPORT_BUFFER: return "IMPORT_BUFFER";
        case MSG_IMPORT_RESULT: return "IMPORT_RESULT";
        case MSG_RELEASE_BUFFER: return "RELEASE_BUFFER";
        case MSG_WEAVE: return "WEAVE";
        case MSG_WEAVE_DONE: return "WEAVE_DONE";
        case MSG_SET_LENS: return "SET_LENS";
        case MSG_SET_PARAMS: return "SET_PARAMS";
        case MSG_SHUTDOWN: return "SHUTDOWN";
        case MSG_SET_ACT: return "SET_ACT";
        case MSG_ACT_STATE: return "ACT_STATE";
        default: return "UNKNOWN";
    }
}

const char* SrWeave::Proto::stateName(uint16_t state) {
    switch (state) {
        case STATE_STARTING: return "starting";
        case STATE_WAITING_FOR_DISPLAY: return "waiting-for-display";
        case STATE_READY: return "ready";
        case STATE_FAILED: return "failed";
        default: return "?";
    }
}

const char* SrWeave::Proto::lensName(uint16_t lens) {
    switch (lens) {
        case LENS_OFF: return "off";
        case LENS_ON: return "on";
        default: return "unknown";
    }
}

const char* SrWeave::Proto::actModeName(uint32_t mode) {
    switch (mode) {
        case ACT_MODE_OFF: return "off";
        case ACT_MODE_STATIC: return "static";
        case ACT_MODE_DYNAMIC: return "dynamic";
        default: return "?";
    }
}

SSetAct SrWeave::Proto::sanitizeAct(SSetAct act) {
    SSetAct    out;
    const auto FACTOR = [&](eActMask bit, float in, float& to) {
        if (!(act.mask & bit) || !std::isfinite(in) || in < 0.F)
            return;
        out.mask |= bit;
        to = std::min(in, ACT_FACTOR_MAX);
    };
    if ((act.mask & ACT_MODE) && act.mode <= ACT_MODE_DYNAMIC) {
        out.mask |= ACT_MODE;
        out.mode = act.mode;
    }
    FACTOR(ACT_STATIC, act.staticFactor, out.staticFactor);
    FACTOR(ACT_DYNAMIC, act.dynamicFactor, out.dynamicFactor);
    return out;
}

static void putVec3(CWireWriter& w, const SVec3& v) {
    w.putF32(v.x);
    w.putF32(v.y);
    w.putF32(v.z);
}

static bool getVec3(CWireReader& r, SVec3& v) {
    return r.getF32(v.x) && r.getF32(v.y) && r.getF32(v.z);
}

template <typename T>
static std::string encodePayload(const T& m, CWireWriter& payload, std::vector<int>& fds) {
    std::string err;
    const auto  STR = [&](const std::string& s, const char* field) {
        if (!payload.putString(s) && err.empty())
            err = std::format("{} is longer than {} bytes", field, MAX_STRING);
    };

    if constexpr (std::is_same_v<T, SHello>) {
        payload.put(m.protoMin);
        payload.put(m.protoMax);
        payload.put(m.flags);
        STR(m.clientName, "clientName");
    } else if constexpr (std::is_same_v<T, SStatus>) {
        payload.put(m.protocol);
        payload.put(m.state);
        payload.put(m.reason);
        payload.put(m.caps);
        payload.put(m.panelWidth);
        payload.put(m.panelHeight);
        payload.put(m.locLeft);
        payload.put(m.locTop);
        payload.put(m.locRight);
        payload.put(m.locBottom);
        payload.put(m.recTexWidth);
        payload.put(m.recTexHeight);
        payload.putF32(m.viewScaleX);
        payload.putF32(m.viewScaleY);
        payload.put(m.displayId);
        STR(m.productCode, "productCode");
        STR(m.connector, "connector");
        payload.put(m.renderMajor);
        payload.put(m.renderMinor);
        payload.putBytes(m.deviceUuid);
        payload.put(m.lens);
        payload.put(m.tracking);
        STR(m.runtimeVersion, "runtimeVersion");
        STR(m.message, "message");
    } else if constexpr (std::is_same_v<T, SFormats>) {
        if (m.modifiers.size() > MAX_MODIFIERS) {
            err = std::format("{} modifiers, at most {}", m.modifiers.size(), MAX_MODIFIERS);
            return err;
        }
        payload.put(m.role);
        payload.put(m.fourcc);
        payload.put(sc<uint16_t>(m.modifiers.size()));
        for (const auto MOD : m.modifiers) {
            payload.put(MOD);
        }
    } else if constexpr (std::is_same_v<T, SImportBuffer>) {
        if (m.planes.empty() || m.planes.size() > MAX_PLANES) {
            err = std::format("{} planes, need 1..{}", m.planes.size(), MAX_PLANES);
            return err;
        }
        if (m.fds.size() != m.planes.size()) {
            err = std::format("{} fds for {} planes", m.fds.size(), m.planes.size());
            return err;
        }
        for (const auto& FD : m.fds) {
            if (!FD.isValid()) {
                err = "invalid plane fd";
                return err;
            }
            fds.push_back(FD.get());
        }
        payload.put(m.bufferId);
        payload.put(m.role);
        payload.put(m.width);
        payload.put(m.height);
        payload.put(m.fourcc);
        payload.put(m.modifier);
        payload.put(sc<uint16_t>(m.planes.size()));
        for (const auto& PLANE : m.planes) {
            payload.put(PLANE.offset);
            payload.put(PLANE.stride);
        }
    } else if constexpr (std::is_same_v<T, SImportResult>) {
        payload.put(m.bufferId);
        payload.put(m.status);
        STR(m.message, "message");
    } else if constexpr (std::is_same_v<T, SReleaseBuffer>) {
        payload.put(m.bufferId);
    } else if constexpr (std::is_same_v<T, SWeave>) {
        uint32_t flags = m.flags & ~WEAVE_HAS_ACQUIRE_FENCE;
        if (m.acquireFence.isValid()) {
            flags |= WEAVE_HAS_ACQUIRE_FENCE;
            fds.push_back(m.acquireFence.get());
        }
        payload.put(m.frameId);
        payload.put(m.inputId);
        payload.put(m.outputId);
        payload.put(m.layerId);
        payload.put(flags);
        payload.put(m.originX);
        payload.put(m.originY);
        payload.put(m.targetPresentNs);
    } else if constexpr (std::is_same_v<T, SWeaveDone>) {
        uint32_t flags = m.flags & ~DONE_HAS_RELEASE_FENCE;
        if (m.releaseFence.isValid()) {
            flags |= DONE_HAS_RELEASE_FENCE;
            fds.push_back(m.releaseFence.get());
        }
        payload.put(m.frameId);
        payload.put(m.outputId);
        payload.put(m.status);
        payload.put(flags);
        payload.put(m.cpuUs);
        payload.put(m.horizonUs);
        payload.put(m.tracking);
    } else if constexpr (std::is_same_v<T, SSetLens>) {
        payload.put(m.want);
    } else if constexpr (std::is_same_v<T, SSetParams>) {
        payload.put(m.mask);
        payload.putF32(m.contrast);
        payload.put(m.actMode);
        payload.putF32(m.phaseAdjust);
        payload.put(m.simulated);
        putVec3(payload, m.leftEye);
        putVec3(payload, m.rightEye);
    } else if constexpr (std::is_same_v<T, SShutdown>) {
        ;
    } else if constexpr (std::is_same_v<T, SSetAct>) {
        payload.put(m.mask);
        payload.put(m.mode);
        payload.putF32(m.staticFactor);
        payload.putF32(m.dynamicFactor);
    } else if constexpr (std::is_same_v<T, SActState>) {
        payload.put(m.known);
        payload.put(m.refused);
        payload.put(m.mode);
        payload.putF32(m.staticFactor);
        payload.putF32(m.dynamicFactor);
        payload.put(m.ownMode);
        payload.putF32(m.ownStatic);
        payload.putF32(m.ownDynamic);
    } else {
        err = std::format("cannot encode a message of unknown type {}", m.type);
    }
    return err;
}

template <typename T>
std::expected<SEncoded, std::string> SrWeave::Proto::encode(const T& msg, uint32_t seq) {
    CWireWriter      payload;
    std::vector<int> fds;
    if (auto err = encodePayload(msg, payload, fds); !err.empty())
        return std::unexpected(err);

    auto& body = payload.bytes();
    if (HEADER_SIZE + body.size() > MAX_PACKET)
        return std::unexpected(std::format("{} payload is {} bytes, at most {}", messageName(typeOf(msg)), body.size(), MAX_PACKET - HEADER_SIZE));
    if (fds.size() > MAX_FDS)
        return std::unexpected(std::format("{} fds, at most {}", fds.size(), MAX_FDS));

    CWireWriter header;
    header.put(MAGIC);
    header.put(VERSION);
    header.put(typeOf(msg));
    header.put(sc<uint32_t>(body.size()));
    header.put(seq);

    SEncoded out;
    out.bytes = std::move(header.bytes());
    out.bytes.insert(out.bytes.end(), body.begin(), body.end());
    out.fds = std::move(fds);
    return out;
}

std::expected<SEncoded, std::string> SrWeave::Proto::encodeVariant(const UMessage& msg, uint32_t seq) {
    return std::visit([seq](const auto& m) { return encode(m, seq); }, msg);
}

template std::expected<SEncoded, std::string> SrWeave::Proto::encode<SHello>(const SHello&, uint32_t);
template std::expected<SEncoded, std::string> SrWeave::Proto::encode<SStatus>(const SStatus&, uint32_t);
template std::expected<SEncoded, std::string> SrWeave::Proto::encode<SFormats>(const SFormats&, uint32_t);
template std::expected<SEncoded, std::string> SrWeave::Proto::encode<SImportBuffer>(const SImportBuffer&, uint32_t);
template std::expected<SEncoded, std::string> SrWeave::Proto::encode<SImportResult>(const SImportResult&, uint32_t);
template std::expected<SEncoded, std::string> SrWeave::Proto::encode<SReleaseBuffer>(const SReleaseBuffer&, uint32_t);
template std::expected<SEncoded, std::string> SrWeave::Proto::encode<SWeave>(const SWeave&, uint32_t);
template std::expected<SEncoded, std::string> SrWeave::Proto::encode<SWeaveDone>(const SWeaveDone&, uint32_t);
template std::expected<SEncoded, std::string> SrWeave::Proto::encode<SSetLens>(const SSetLens&, uint32_t);
template std::expected<SEncoded, std::string> SrWeave::Proto::encode<SSetParams>(const SSetParams&, uint32_t);
template std::expected<SEncoded, std::string> SrWeave::Proto::encode<SShutdown>(const SShutdown&, uint32_t);
template std::expected<SEncoded, std::string> SrWeave::Proto::encode<SSetAct>(const SSetAct&, uint32_t);
template std::expected<SEncoded, std::string> SrWeave::Proto::encode<SActState>(const SActState&, uint32_t);
template std::expected<SEncoded, std::string> SrWeave::Proto::encode<SUnknown>(const SUnknown&, uint32_t);

static std::unexpected<SDecodeError>          fail(eDecodeError code, std::string what) {
    return std::unexpected(SDecodeError{.code = code, .what = std::move(what)});
}

// The fd count a message of `type` must carry, given its decoded flags / plane count.
static bool checkFds(size_t have, size_t want, const char* name, SDecodeError& err) {
    if (have == want)
        return true;
    err = {.code = DECODE_FD_MISMATCH, .what = std::format("{} carries {} fds, expected {}", name, have, want)};
    return false;
}

std::expected<SDecoded, SDecodeError> SrWeave::Proto::decode(std::span<const uint8_t> packet, std::vector<CFileDescriptor>&& fdsIn) {
    // own the fds for the whole call: anything not moved into the message closes on return
    std::vector<CFileDescriptor> fds = std::move(fdsIn);

    if (packet.size() > MAX_PACKET)
        return fail(DECODE_TOO_LARGE, std::format("packet is {} bytes, at most {}", packet.size(), MAX_PACKET));
    if (packet.size() < HEADER_SIZE)
        return fail(DECODE_SHORT_HEADER, std::format("packet is {} bytes, the header alone is {}", packet.size(), HEADER_SIZE));
    if (fds.size() > MAX_FDS)
        return fail(DECODE_FD_MISMATCH, std::format("{} fds, at most {}", fds.size(), MAX_FDS));

    CWireReader head(packet.first(HEADER_SIZE));
    uint32_t    magic = 0, size = 0, seq = 0;
    uint16_t    version = 0, type = 0;
    head.get(magic);
    head.get(version);
    head.get(type);
    head.get(size);
    head.get(seq);

    if (magic != MAGIC)
        return fail(DECODE_BAD_MAGIC, std::format("bad magic {:#010x}", magic));
    if (version != VERSION)
        return fail(DECODE_BAD_VERSION, std::format("protocol version {}, this side speaks {}", version, VERSION));
    if (size != packet.size() - HEADER_SIZE)
        return fail(DECODE_SIZE_MISMATCH, std::format("header says {} payload bytes, packet has {}", size, packet.size() - HEADER_SIZE));

    CWireReader  r(packet.subspan(HEADER_SIZE));
    SDecoded     out{.type = type, .seq = seq, .msg = SUnknown{.type = type}};
    SDecodeError err;
    bool         fdsOk = true;

    switch (type) {
        case MSG_HELLO: {
            SHello m;
            r.get(m.protoMin);
            r.get(m.protoMax);
            r.get(m.flags);
            r.getString(m.clientName);
            fdsOk   = checkFds(fds.size(), 0, "HELLO", err);
            out.msg = std::move(m);
            break;
        }
        case MSG_STATUS: {
            SStatus m;
            r.get(m.protocol);
            r.get(m.state);
            r.get(m.reason);
            r.get(m.caps);
            r.get(m.panelWidth);
            r.get(m.panelHeight);
            r.get(m.locLeft);
            r.get(m.locTop);
            r.get(m.locRight);
            r.get(m.locBottom);
            r.get(m.recTexWidth);
            r.get(m.recTexHeight);
            r.getF32(m.viewScaleX);
            r.getF32(m.viewScaleY);
            r.get(m.displayId);
            r.getString(m.productCode);
            r.getString(m.connector);
            r.get(m.renderMajor);
            r.get(m.renderMinor);
            r.getBytes(m.deviceUuid);
            r.get(m.lens);
            r.get(m.tracking);
            r.getString(m.runtimeVersion);
            r.getString(m.message);
            fdsOk   = checkFds(fds.size(), 0, "STATUS", err);
            out.msg = std::move(m);
            break;
        }
        case MSG_FORMATS: {
            SFormats m;
            uint16_t count = 0;
            r.get(m.role);
            r.get(m.fourcc);
            r.get(count);
            if (r.ok() && count > MAX_MODIFIERS)
                return fail(DECODE_BAD_VALUE, std::format("FORMATS lists {} modifiers, at most {}", count, MAX_MODIFIERS));
            for (uint16_t i = 0; r.ok() && i < count; ++i) {
                uint64_t mod = 0;
                if (r.get(mod))
                    m.modifiers.push_back(mod);
            }
            fdsOk   = checkFds(fds.size(), 0, "FORMATS", err);
            out.msg = std::move(m);
            break;
        }
        case MSG_IMPORT_BUFFER: {
            SImportBuffer m;
            uint16_t      planes = 0;
            r.get(m.bufferId);
            r.get(m.role);
            r.get(m.width);
            r.get(m.height);
            r.get(m.fourcc);
            r.get(m.modifier);
            r.get(planes);
            if (r.ok() && (planes == 0 || planes > MAX_PLANES))
                return fail(DECODE_BAD_VALUE, std::format("IMPORT_BUFFER has {} planes, need 1..{}", planes, MAX_PLANES));
            for (uint16_t i = 0; r.ok() && i < planes; ++i) {
                SPlane p;
                r.get(p.offset);
                r.get(p.stride);
                m.planes.push_back(p);
            }
            if (!r.ok())
                break;
            fdsOk = checkFds(fds.size(), planes, "IMPORT_BUFFER", err);
            if (fdsOk)
                m.fds = std::move(fds);
            out.msg = std::move(m);
            break;
        }
        case MSG_IMPORT_RESULT: {
            SImportResult m;
            r.get(m.bufferId);
            r.get(m.status);
            r.getString(m.message);
            fdsOk   = checkFds(fds.size(), 0, "IMPORT_RESULT", err);
            out.msg = std::move(m);
            break;
        }
        case MSG_RELEASE_BUFFER: {
            SReleaseBuffer m;
            r.get(m.bufferId);
            fdsOk   = checkFds(fds.size(), 0, "RELEASE_BUFFER", err);
            out.msg = m;
            break;
        }
        case MSG_WEAVE: {
            SWeave m;
            r.get(m.frameId);
            r.get(m.inputId);
            r.get(m.outputId);
            r.get(m.layerId);
            r.get(m.flags);
            r.get(m.originX);
            r.get(m.originY);
            r.get(m.targetPresentNs);
            if (!r.ok())
                break;
            fdsOk = checkFds(fds.size(), (m.flags & WEAVE_HAS_ACQUIRE_FENCE) ? 1 : 0, "WEAVE", err);
            if (fdsOk && !fds.empty())
                m.acquireFence = std::move(fds.front());
            out.msg = std::move(m);
            break;
        }
        case MSG_WEAVE_DONE: {
            SWeaveDone m;
            r.get(m.frameId);
            r.get(m.outputId);
            r.get(m.status);
            r.get(m.flags);
            r.get(m.cpuUs);
            r.get(m.horizonUs);
            r.get(m.tracking);
            if (!r.ok())
                break;
            fdsOk = checkFds(fds.size(), (m.flags & DONE_HAS_RELEASE_FENCE) ? 1 : 0, "WEAVE_DONE", err);
            if (fdsOk && !fds.empty())
                m.releaseFence = std::move(fds.front());
            out.msg = std::move(m);
            break;
        }
        case MSG_SET_LENS: {
            SSetLens m;
            r.get(m.want);
            if (r.ok() && m.want != LENS_OFF && m.want != LENS_ON)
                return fail(DECODE_BAD_VALUE, std::format("SET_LENS wants {}, not off or on", m.want));
            fdsOk   = checkFds(fds.size(), 0, "SET_LENS", err);
            out.msg = m;
            break;
        }
        case MSG_SET_PARAMS: {
            SSetParams m;
            r.get(m.mask);
            r.getF32(m.contrast);
            r.get(m.actMode);
            r.getF32(m.phaseAdjust);
            r.get(m.simulated);
            getVec3(r, m.leftEye);
            getVec3(r, m.rightEye);
            fdsOk   = checkFds(fds.size(), 0, "SET_PARAMS", err);
            out.msg = m;
            break;
        }
        case MSG_SHUTDOWN: {
            fdsOk   = checkFds(fds.size(), 0, "SHUTDOWN", err);
            out.msg = SShutdown{};
            break;
        }
        case MSG_SET_ACT: {
            SSetAct m;
            r.get(m.mask);
            r.get(m.mode);
            r.getF32(m.staticFactor);
            r.getF32(m.dynamicFactor);
            fdsOk   = checkFds(fds.size(), 0, "SET_ACT", err);
            out.msg = m;
            break;
        }
        case MSG_ACT_STATE: {
            SActState m;
            r.get(m.known);
            r.get(m.refused);
            r.get(m.mode);
            r.getF32(m.staticFactor);
            r.getF32(m.dynamicFactor);
            r.get(m.ownMode);
            r.getF32(m.ownStatic);
            r.getF32(m.ownDynamic);
            fdsOk   = checkFds(fds.size(), 0, "ACT_STATE", err);
            out.msg = m;
            break;
        }
        default:
            // forward compatibility: a newer peer's message is skipped, not fatal; its fds close here
            return out;
    }

    if (r.tooLong())
        return fail(DECODE_BAD_VALUE, std::format("{} carries a string longer than {} bytes", messageName(type), MAX_STRING));
    if (!r.ok())
        return fail(DECODE_TRUNCATED, std::format("{} payload of {} bytes is truncated", messageName(type), size));
    if (!fdsOk)
        return std::unexpected(err);

    return out;
}
