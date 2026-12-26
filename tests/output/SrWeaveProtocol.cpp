#include <output/srweave/Protocol.hpp>
#include <output/srweave/Transport.hpp>

#include <hyprutils/memory/Casts.hpp>

#include <gtest/gtest.h>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <cstring>
#include <string>
#include <vector>

// docs/openxr/13-stereo-sr.md §10 T1 — the hypxr-srweave wire protocol. The compositor and the
// LeiaSR helper run this exact codec (src/output/srweave/), so everything the helper can be sent
// is pinned here: every message round-trips, every malformed packet is refused with its fds closed.

using namespace SrWeave;
using namespace SrWeave::Proto;
using Hyprutils::Memory::sc;
using Hyprutils::OS::CFileDescriptor;

static CFileDescriptor makeMemfd(const char* name) {
    return CFileDescriptor{memfd_create(name, MFD_CLOEXEC)};
}

static ino_t inodeOf(int fd) {
    struct stat st{};
    if (fstat(fd, &st) != 0)
        return 0;
    return st.st_ino;
}

static bool fdIsOpen(int fd) {
    return fcntl(fd, F_GETFD) != -1;
}

template <typename T>
static T roundTrip(const UMessage& msg, std::vector<CFileDescriptor> fds = {}) {
    auto enc = encodeVariant(msg, 42);
    EXPECT_TRUE(enc.has_value()) << (enc ? "" : enc.error());
    if (!enc)
        return T{};
    auto dec = decode(enc->bytes, std::move(fds));
    EXPECT_TRUE(dec.has_value()) << (dec ? "" : dec.error().what);
    if (!dec)
        return T{};
    EXPECT_EQ(dec->seq, 42u);
    EXPECT_EQ(dec->type, messageType(msg));
    EXPECT_TRUE(std::holds_alternative<T>(dec->msg));
    if (!std::holds_alternative<T>(dec->msg))
        return T{};
    return std::move(std::get<T>(dec->msg));
}

// duplicate the borrowed fds of an encoded packet, as SCM_RIGHTS would
static std::vector<CFileDescriptor> dupFds(const SEncoded& enc) {
    std::vector<CFileDescriptor> out;
    for (const int FD : enc.fds) {
        out.emplace_back(fcntl(FD, F_DUPFD_CLOEXEC, 0));
    }
    return out;
}

TEST(SrWeaveProtocol, HeaderLayoutIsPinned) {
    auto enc = encode(SShutdown{}, 0x01020304);
    ASSERT_TRUE(enc.has_value());
    ASSERT_EQ(enc->bytes.size(), HEADER_SIZE);
    const std::array<uint8_t, HEADER_SIZE> EXPECTED = {
        'H',          'X',  'S',  'R',  // magic, little-endian 0x52535848
        0x01,         0x00,             // version 1
        MSG_SHUTDOWN, 0x00,             // type
        0x00,         0x00, 0x00, 0x00, // payload size
        0x04,         0x03, 0x02, 0x01, // seq
    };
    EXPECT_TRUE(std::equal(EXPECTED.begin(), EXPECTED.end(), enc->bytes.begin()));
}

TEST(SrWeaveProtocol, HelloRoundTrip) {
    const SHello IN{.protoMin = 1, .protoMax = 3, .flags = 0xA5, .clientName = "hyprland DP-4"};
    EXPECT_EQ(roundTrip<SHello>(IN), IN);
}

TEST(SrWeaveProtocol, StatusRoundTrip) {
    SStatus in;
    in.state          = STATE_READY;
    in.reason         = REASON_NONE;
    in.caps           = CAP_EXTERNAL_ROUTING | CAP_LATE_LATCH | CAP_SYNC_FD_IMPORT | CAP_SYNC_FD_EXPORT;
    in.panelWidth     = 3840;
    in.panelHeight    = 2160;
    in.locLeft        = 2560;
    in.locTop         = 0;
    in.locRight       = 6400;
    in.locBottom      = 2160;
    in.recTexWidth    = 3840;
    in.recTexHeight   = 1080;
    in.viewScaleX     = 0.5F;
    in.viewScaleY     = -0.25F;
    in.displayId      = 0x1122334455667788ULL;
    in.productCode    = "ET";
    in.connector      = "DP-4";
    in.renderMajor    = 226;
    in.renderMinor    = 129;
    in.deviceUuid     = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    in.lens           = LENS_ON;
    in.tracking       = TRACKING_SIMULATED;
    in.runtimeVersion = "1.39.2";
    in.message        = std::string(MAX_STRING, 'x');
    EXPECT_EQ(roundTrip<SStatus>(in), in);
}

TEST(SrWeaveProtocol, FormatsRoundTripAtTheCap) {
    SFormats in{.role = ROLE_OUTPUT, .fourcc = 0x34325258};
    for (size_t i = 0; i < MAX_MODIFIERS; ++i) {
        in.modifiers.push_back(0x0200000000000000ULL | i);
    }
    EXPECT_EQ(roundTrip<SFormats>(in), in);

    in.modifiers.push_back(0);
    EXPECT_FALSE(encode(in, 0).has_value());
}

TEST(SrWeaveProtocol, ImportBufferCarriesOneFdPerPlane) {
    SImportBuffer      in{.bufferId = 7, .role = ROLE_INPUT, .width = 7680, .height = 2160, .fourcc = 0x34324241, .modifier = 0x0200000018c01b04ULL};
    std::vector<ino_t> inodes;
    for (uint32_t i = 0; i < MAX_PLANES; ++i) {
        in.planes.push_back({.offset = i * 4096, .stride = 30720 + i});
        in.fds.push_back(makeMemfd("plane"));
        inodes.push_back(inodeOf(in.fds.back().get()));
    }

    auto enc = encode(in, 1);
    ASSERT_TRUE(enc.has_value()) << enc.error();
    ASSERT_EQ(enc->fds.size(), MAX_PLANES);

    auto dec = decode(enc->bytes, dupFds(*enc));
    ASSERT_TRUE(dec.has_value()) << dec.error().what;
    const auto& OUT = std::get<SImportBuffer>(dec->msg);
    EXPECT_EQ(OUT.bufferId, 7u);
    EXPECT_EQ(OUT.role, ROLE_INPUT);
    EXPECT_EQ(OUT.width, 7680u);
    EXPECT_EQ(OUT.height, 2160u);
    EXPECT_EQ(OUT.fourcc, in.fourcc);
    EXPECT_EQ(OUT.modifier, in.modifier);
    EXPECT_EQ(OUT.planes, in.planes);
    ASSERT_EQ(OUT.fds.size(), MAX_PLANES);
    for (size_t i = 0; i < MAX_PLANES; ++i) {
        EXPECT_EQ(inodeOf(OUT.fds[i].get()), inodes[i]); // plane order is fd order
    }
}

TEST(SrWeaveProtocol, ImportBufferEncodeRefusesMismatchedFds) {
    SImportBuffer in{.bufferId = 1, .planes = {{.offset = 0, .stride = 16}}};
    EXPECT_FALSE(encode(in, 0).has_value()); // no fd for the plane

    in.fds.push_back(CFileDescriptor{}); // an invalid one
    EXPECT_FALSE(encode(in, 0).has_value());

    in.planes.clear();
    in.fds.clear();
    EXPECT_FALSE(encode(in, 0).has_value()); // zero planes
}

TEST(SrWeaveProtocol, WeaveFenceFlagFollowsTheFence) {
    SWeave in{
        .frameId         = 0xFFFFFFFF00000001ULL,
        .inputId         = 3,
        .outputId        = 4,
        .layerId         = 0,
        .flags           = WEAVE_HAS_ACQUIRE_FENCE | WEAVE_LAYER_UNCHANGED,
        .originX         = -5,
        .originY         = 7,
        .targetPresentNs = 123456789012345ULL,
    };

    // a stale HAS_ACQUIRE_FENCE without a fence is cleared, not sent as a lie
    auto enc = encode(in, 0);
    ASSERT_TRUE(enc.has_value());
    EXPECT_TRUE(enc->fds.empty());
    auto dec = decode(enc->bytes, {});
    ASSERT_TRUE(dec.has_value()) << dec.error().what;
    const auto& NOFENCE = std::get<SWeave>(dec->msg);
    EXPECT_EQ(NOFENCE.flags, sc<uint32_t>(WEAVE_LAYER_UNCHANGED));
    EXPECT_FALSE(NOFENCE.acquireFence.isValid());
    EXPECT_EQ(NOFENCE.frameId, in.frameId);
    EXPECT_EQ(NOFENCE.originX, -5);
    EXPECT_EQ(NOFENCE.originY, 7);
    EXPECT_EQ(NOFENCE.targetPresentNs, in.targetPresentNs);

    in.acquireFence = makeMemfd("fence");
    enc             = encode(in, 0);
    ASSERT_TRUE(enc.has_value());
    ASSERT_EQ(enc->fds.size(), 1u);
    dec = decode(enc->bytes, dupFds(*enc));
    ASSERT_TRUE(dec.has_value()) << dec.error().what;
    const auto& FENCED = std::get<SWeave>(dec->msg);
    EXPECT_TRUE(FENCED.flags & WEAVE_HAS_ACQUIRE_FENCE);
    ASSERT_TRUE(FENCED.acquireFence.isValid());
    EXPECT_EQ(inodeOf(FENCED.acquireFence.get()), inodeOf(in.acquireFence.get()));
}

TEST(SrWeaveProtocol, WeaveDoneRoundTrip) {
    SWeaveDone in{.frameId = 9, .outputId = 2, .status = STATUS_DEVICE_LOST, .flags = DONE_WOVEN, .cpuUs = 812, .horizonUs = 33333, .tracking = TRACKING_LOST};
    in.releaseFence = makeMemfd("release");
    auto enc        = encode(in, 0);
    ASSERT_TRUE(enc.has_value());
    auto dec = decode(enc->bytes, dupFds(*enc));
    ASSERT_TRUE(dec.has_value()) << dec.error().what;
    const auto& OUT = std::get<SWeaveDone>(dec->msg);
    EXPECT_EQ(OUT.frameId, 9u);
    EXPECT_EQ(OUT.outputId, 2u);
    EXPECT_EQ(OUT.status, STATUS_DEVICE_LOST);
    EXPECT_EQ(OUT.flags, sc<uint32_t>(DONE_WOVEN | DONE_HAS_RELEASE_FENCE));
    EXPECT_EQ(OUT.cpuUs, 812u);
    EXPECT_EQ(OUT.horizonUs, 33333u);
    EXPECT_EQ(OUT.tracking, TRACKING_LOST);
    EXPECT_TRUE(OUT.releaseFence.isValid());
}

TEST(SrWeaveProtocol, SmallMessagesRoundTrip) {
    EXPECT_EQ(roundTrip<SImportResult>(SImportResult{.bufferId = 5, .status = STATUS_IMPORT_FAILED, .message = "modifier unsupported"}),
              (SImportResult{.bufferId = 5, .status = STATUS_IMPORT_FAILED, .message = "modifier unsupported"}));
    EXPECT_EQ(roundTrip<SReleaseBuffer>(SReleaseBuffer{.bufferId = 77}), SReleaseBuffer{.bufferId = 77});
    EXPECT_EQ(roundTrip<SSetLens>(SSetLens{.want = LENS_ON}), SSetLens{.want = LENS_ON});
    EXPECT_EQ(roundTrip<SShutdown>(SShutdown{}), SShutdown{});

    const SSetParams PARAMS{.mask        = PARAM_CONTRAST | PARAM_SIMULATED_VIEWER,
                            .contrast    = 0.75F,
                            .actMode     = 2,
                            .phaseAdjust = 0.5F,
                            .simulated   = 1,
                            .leftEye     = {.x = -32.F, .y = 10.F, .z = 600.F},
                            .rightEye    = {.x = 32.F, .y = 10.F, .z = 600.F}};
    EXPECT_EQ(roundTrip<SSetParams>(PARAMS), PARAMS);
}

TEST(SrWeaveProtocol, RejectsBadHeaders) {
    auto good = encode(SReleaseBuffer{.bufferId = 1}, 0);
    ASSERT_TRUE(good.has_value());

    {
        auto bytes = good->bytes;
        bytes.resize(HEADER_SIZE - 1);
        auto dec = decode(bytes, {});
        ASSERT_FALSE(dec.has_value());
        EXPECT_EQ(dec.error().code, DECODE_SHORT_HEADER);
    }
    {
        auto bytes = good->bytes;
        bytes[0]   = 'X';
        auto dec   = decode(bytes, {});
        ASSERT_FALSE(dec.has_value());
        EXPECT_EQ(dec.error().code, DECODE_BAD_MAGIC);
    }
    {
        auto bytes = good->bytes;
        bytes[4]   = 2; // a future major version
        auto dec   = decode(bytes, {});
        ASSERT_FALSE(dec.has_value());
        EXPECT_EQ(dec.error().code, DECODE_BAD_VERSION);
    }
    {
        auto bytes = good->bytes;
        bytes.push_back(0); // the header's size no longer matches the packet
        auto dec = decode(bytes, {});
        ASSERT_FALSE(dec.has_value());
        EXPECT_EQ(dec.error().code, DECODE_SIZE_MISMATCH);
    }
    {
        std::vector<uint8_t> huge(MAX_PACKET + 1, 0);
        auto                 dec = decode(huge, {});
        ASSERT_FALSE(dec.has_value());
        EXPECT_EQ(dec.error().code, DECODE_TOO_LARGE);
    }
}

// rewrite the header's payload size after editing a payload by hand
static void fixSize(std::vector<uint8_t>& bytes) {
    const uint32_t SIZE = bytes.size() - HEADER_SIZE;
    for (int i = 0; i < 4; ++i) {
        bytes[8 + i] = (SIZE >> (8 * i)) & 0xFF;
    }
}

TEST(SrWeaveProtocol, RejectsTruncatedPayloads) {
    SStatus st;
    st.connector = "DP-4";
    auto enc     = encode(st, 0);
    ASSERT_TRUE(enc.has_value());

    // every proper prefix of the payload is refused
    for (size_t cut = HEADER_SIZE; cut < enc->bytes.size(); ++cut) {
        std::vector<uint8_t> bytes(enc->bytes.begin(), enc->bytes.begin() + cut);
        fixSize(bytes);
        auto dec = decode(bytes, {});
        ASSERT_FALSE(dec.has_value()) << "cut at " << cut;
        EXPECT_EQ(dec.error().code, DECODE_TRUNCATED) << "cut at " << cut;
    }
}

TEST(SrWeaveProtocol, TrailingBytesAreAMinorExtension) {
    auto enc = encode(SSetLens{.want = LENS_ON}, 0);
    ASSERT_TRUE(enc.has_value());
    enc->bytes.insert(enc->bytes.end(), {0xDE, 0xAD, 0xBE, 0xEF});
    fixSize(enc->bytes);
    auto dec = decode(enc->bytes, {});
    ASSERT_TRUE(dec.has_value()) << dec.error().what;
    EXPECT_EQ(std::get<SSetLens>(dec->msg).want, LENS_ON);
}

TEST(SrWeaveProtocol, RejectsOutOfRangeValues) {
    {
        // SET_LENS with a value that is neither off nor on
        auto enc = encode(SSetLens{.want = LENS_ON}, 0);
        ASSERT_TRUE(enc.has_value());
        enc->bytes[HEADER_SIZE] = 9;
        auto dec                = decode(enc->bytes, {});
        ASSERT_FALSE(dec.has_value());
        EXPECT_EQ(dec.error().code, DECODE_BAD_VALUE);
    }
    {
        // FORMATS claiming more modifiers than the cap (count field follows role u16 + fourcc u32)
        auto enc = encode(SFormats{.role = ROLE_INPUT, .fourcc = 1, .modifiers = {0}}, 0);
        ASSERT_TRUE(enc.has_value());
        enc->bytes[HEADER_SIZE + 6] = MAX_MODIFIERS + 1;
        auto dec                    = decode(enc->bytes, {});
        ASSERT_FALSE(dec.has_value());
        EXPECT_EQ(dec.error().code, DECODE_BAD_VALUE);
    }
    {
        // IMPORT_BUFFER with zero planes (plane count is the u16 after id/role/w/h/fourcc/modifier)
        SImportBuffer in{.bufferId = 1, .planes = {{.offset = 0, .stride = 64}}};
        in.fds.push_back(makeMemfd("p"));
        auto enc = encode(in, 0);
        ASSERT_TRUE(enc.has_value());
        const size_t PLANES_AT = HEADER_SIZE + 4 + 2 + 4 + 4 + 4 + 8;
        enc->bytes[PLANES_AT]  = 0;
        auto dec               = decode(enc->bytes, dupFds(*enc));
        ASSERT_FALSE(dec.has_value());
        EXPECT_EQ(dec.error().code, DECODE_BAD_VALUE);
    }
    {
        // a string length past MAX_STRING
        auto enc = encode(SHello{.clientName = "x"}, 0);
        ASSERT_TRUE(enc.has_value());
        const size_t LEN_AT    = HEADER_SIZE + 2 + 2 + 4;
        enc->bytes[LEN_AT]     = 0xFF;
        enc->bytes[LEN_AT + 1] = 0x7F;
        auto dec               = decode(enc->bytes, {});
        ASSERT_FALSE(dec.has_value());
        EXPECT_EQ(dec.error().code, DECODE_BAD_VALUE);
    }
    EXPECT_FALSE(encode(SHello{.clientName = std::string(MAX_STRING + 1, 'y')}, 0).has_value());
}

TEST(SrWeaveProtocol, FdCountMustMatchAndRejectedFdsAreClosed) {
    // a fence fd attached to a message that declares none
    auto enc = encode(SReleaseBuffer{.bufferId = 1}, 0);
    ASSERT_TRUE(enc.has_value());
    std::vector<CFileDescriptor> fds;
    fds.push_back(makeMemfd("stray"));
    const int RAW = fds.back().get();
    auto      dec = decode(enc->bytes, std::move(fds));
    ASSERT_FALSE(dec.has_value());
    EXPECT_EQ(dec.error().code, DECODE_FD_MISMATCH);
    EXPECT_FALSE(fdIsOpen(RAW)) << "a rejected packet must close the fds it arrived with";

    // WEAVE declaring a fence but arriving without one
    SWeave w;
    w.acquireFence = makeMemfd("fence");
    enc            = encode(w, 0);
    ASSERT_TRUE(enc.has_value());
    dec = decode(enc->bytes, {});
    ASSERT_FALSE(dec.has_value());
    EXPECT_EQ(dec.error().code, DECODE_FD_MISMATCH);

    // IMPORT_BUFFER with fewer fds than planes
    SImportBuffer in{.bufferId = 1, .planes = {{.offset = 0, .stride = 64}, {.offset = 64, .stride = 64}}};
    in.fds.push_back(makeMemfd("a"));
    in.fds.push_back(makeMemfd("b"));
    enc = encode(in, 0);
    ASSERT_TRUE(enc.has_value());
    auto one = dupFds(*enc);
    one.pop_back();
    dec = decode(enc->bytes, std::move(one));
    ASSERT_FALSE(dec.has_value());
    EXPECT_EQ(dec.error().code, DECODE_FD_MISMATCH);
}

TEST(SrWeaveProtocol, UnknownTypeIsSkippedAndItsFdsClosed) {
    auto enc = encode(SShutdown{}, 0);
    ASSERT_TRUE(enc.has_value());
    enc->bytes[6] = 0xF0; // type 0x00F0
    enc->bytes.insert(enc->bytes.end(), {1, 2, 3});
    fixSize(enc->bytes);

    std::vector<CFileDescriptor> fds;
    fds.push_back(makeMemfd("future"));
    const int RAW = fds.back().get();
    auto      dec = decode(enc->bytes, std::move(fds));
    ASSERT_TRUE(dec.has_value()) << dec.error().what;
    ASSERT_TRUE(std::holds_alternative<SUnknown>(dec->msg));
    EXPECT_EQ(std::get<SUnknown>(dec->msg).type, 0xF0);
    EXPECT_FALSE(fdIsOpen(RAW));
    EXPECT_FALSE(encode(SUnknown{.type = 0xF0}, 0).has_value());
}

TEST(SrWeaveTransport, SocketPairCarriesMessagesAndFds) {
    CFileDescriptor a, b;
    ASSERT_TRUE(Transport::makeSocketPair(a, b));

    SImportBuffer in{.bufferId = 11, .role = ROLE_OUTPUT, .width = 3840, .height = 2160, .fourcc = 0x34325258, .modifier = 0};
    in.planes.push_back({.offset = 0, .stride = 15360});
    in.fds.push_back(makeMemfd("dmabuf"));
    const ino_t INODE = inodeOf(in.fds.back().get());

    auto        sent = Transport::send(a.get(), in, 5);
    ASSERT_TRUE(sent.has_value()) << sent.error();

    auto got = Transport::receive(b.get(), true);
    ASSERT_EQ(got.status, Transport::RECV_OK) << got.error;
    EXPECT_EQ(got.decoded.seq, 5u);
    const auto& OUT = std::get<SImportBuffer>(got.decoded.msg);
    ASSERT_EQ(OUT.fds.size(), 1u);
    EXPECT_EQ(inodeOf(OUT.fds[0].get()), INODE);
    EXPECT_NE(OUT.fds[0].get(), in.fds[0].get());
    EXPECT_TRUE(fcntl(OUT.fds[0].get(), F_GETFD) & FD_CLOEXEC) << "received fds must be CLOEXEC";

    // nothing queued: a non-blocking receive says so instead of stalling
    EXPECT_EQ(Transport::receive(b.get(), true).status, Transport::RECV_WOULD_BLOCK);

    // message boundaries survive back-to-back sends
    ASSERT_TRUE(Transport::send(a.get(), SSetLens{.want = LENS_ON}, 6).has_value());
    ASSERT_TRUE(Transport::send(a.get(), SShutdown{}, 7).has_value());
    auto first = Transport::receive(b.get(), true);
    ASSERT_EQ(first.status, Transport::RECV_OK) << first.error;
    EXPECT_EQ(std::get<SSetLens>(first.decoded.msg).want, LENS_ON);
    auto second = Transport::receive(b.get(), true);
    ASSERT_EQ(second.status, Transport::RECV_OK) << second.error;
    EXPECT_TRUE(std::holds_alternative<SShutdown>(second.decoded.msg));

    a.reset();
    EXPECT_EQ(Transport::receive(b.get(), true).status, Transport::RECV_EOF);
}

TEST(SrWeaveTransport, TooManyFdsAreRefusedAndClosed) {
    CFileDescriptor a, b;
    ASSERT_TRUE(Transport::makeSocketPair(a, b));

    // hand-roll a packet carrying MAX_FDS + 1 fds, which neither encoder would produce
    auto enc = encode(SShutdown{}, 0);
    ASSERT_TRUE(enc.has_value());
    std::vector<CFileDescriptor> extra;
    std::vector<int>             raw;
    for (size_t i = 0; i < MAX_FDS + 1; ++i) {
        extra.push_back(makeMemfd("x"));
        raw.push_back(extra.back().get());
    }
    iovec  iov{.iov_base = enc->bytes.data(), .iov_len = enc->bytes.size()};
    msghdr hdr{};
    hdr.msg_iov    = &iov;
    hdr.msg_iovlen = 1;
    std::vector<char> control(CMSG_SPACE(sizeof(int) * raw.size()));
    hdr.msg_control    = control.data();
    hdr.msg_controllen = control.size();
    cmsghdr* cmsg      = CMSG_FIRSTHDR(&hdr);
    cmsg->cmsg_level   = SOL_SOCKET;
    cmsg->cmsg_type    = SCM_RIGHTS;
    cmsg->cmsg_len     = CMSG_LEN(sizeof(int) * raw.size());
    std::memcpy(CMSG_DATA(cmsg), raw.data(), sizeof(int) * raw.size());
    ASSERT_GT(sendmsg(a.get(), &hdr, MSG_NOSIGNAL), 0);

    // count our own open fds before and after, so a leak of the received ones shows up
    const auto COUNTFDS = []() {
        int n = 0;
        for (int fd = 0; fd < 1024; ++fd) {
            n += fdIsOpen(fd) ? 1 : 0;
        }
        return n;
    };
    const int BEFORE = COUNTFDS();
    auto      got    = Transport::receive(b.get(), true);
    EXPECT_EQ(got.status, Transport::RECV_ERROR);
    EXPECT_FALSE(got.error.empty());
    EXPECT_EQ(COUNTFDS(), BEFORE) << "fds from a refused packet must not leak";
}

TEST(SrWeaveProtocol, RevisionNegotiation) {
    // this build speaks revisions 1..3 within wire major 1
    EXPECT_EQ(VERSION, 1);
    EXPECT_EQ(REVISION, 3);
    const SHello DEFAULT;
    EXPECT_EQ(DEFAULT.protoMin, 1);
    EXPECT_EQ(DEFAULT.protoMax, REVISION);

    EXPECT_EQ(negotiateRevision(1, 3), 3); // this compositor with this helper
    EXPECT_EQ(negotiateRevision(1, 2), 2); // a revision-2 compositor: no SET_ACT, no ACT_STATE
    EXPECT_EQ(negotiateRevision(1, 1), 1); // a revision-1 compositor: no re-weave flag
    EXPECT_EQ(negotiateRevision(1, 7), 3); // a newer compositor: the highest both speak
    EXPECT_EQ(negotiateRevision(2, 2), 2);
    EXPECT_EQ(negotiateRevision(4, 7), 0); // nothing in common: refused
    EXPECT_EQ(negotiateRevision(0, 0), 0);
    EXPECT_EQ(negotiateRevision(2, 1), 0); // an empty range
}

TEST(SrWeaveProtocol, ReweaveFlagRoundTrips) {
    // a re-weave carries its fence (the output slot's earlier GL read) and the unchanged-input flag
    SWeave in{.frameId = 77, .inputId = 3, .outputId = 12, .flags = WEAVE_INPUT_UNCHANGED, .targetPresentNs = 5};
    in.acquireFence = makeMemfd("fence");
    auto enc        = encode(in, 0);
    ASSERT_TRUE(enc.has_value());
    auto dec = decode(enc->bytes, dupFds(*enc));
    ASSERT_TRUE(dec.has_value()) << dec.error().what;
    const auto& OUT = std::get<SWeave>(dec->msg);
    EXPECT_EQ(OUT.flags, sc<uint32_t>(WEAVE_INPUT_UNCHANGED | WEAVE_HAS_ACQUIRE_FENCE));
    EXPECT_EQ(OUT.inputId, 3u);
    EXPECT_TRUE(OUT.acquireFence.isValid());

    // the flag is not the fence flag: no fd is expected for it
    in.acquireFence.reset();
    enc = encode(in, 0);
    ASSERT_TRUE(enc.has_value());
    EXPECT_TRUE(enc->fds.empty());
    dec = decode(enc->bytes, {});
    ASSERT_TRUE(dec.has_value()) << dec.error().what;
    EXPECT_EQ(std::get<SWeave>(dec->msg).flags, sc<uint32_t>(WEAVE_INPUT_UNCHANGED));
}

TEST(SrWeaveProtocol, ActMessagesRoundTrip) {
    const SSetAct SET{.mask = ACT_MODE | ACT_DYNAMIC, .mode = ACT_MODE_STATIC, .staticFactor = 0.F, .dynamicFactor = 0.125F};
    EXPECT_EQ(roundTrip<SSetAct>(SET), SET);
    const SActState STATE{
        .known         = ACT_MODE | ACT_STATIC | ACT_DYNAMIC,
        .refused       = ACT_STATIC,
        .mode          = ACT_MODE_STATIC,
        .staticFactor  = 0.1F,
        .dynamicFactor = 0.125F,
        .ownMode       = ACT_MODE_DYNAMIC,
        .ownStatic     = 0.025F,
        .ownDynamic    = 0.01F,
    };
    EXPECT_EQ(roundTrip<SActState>(STATE), STATE);

    // new message types rather than longer old ones: a revision-2 peer's packets still decode, and a
    // revision-2 build would skip these as unknown (UnknownTypeIsSkippedAndItsFdsClosed)
    EXPECT_EQ(MSG_SET_ACT, 12);
    EXPECT_EQ(MSG_ACT_STATE, 13);
    auto enc = encode(SET, 0);
    ASSERT_TRUE(enc.has_value());
    EXPECT_EQ(enc->bytes.size(), HEADER_SIZE + 16);
    enc = encode(STATE, 0);
    ASSERT_TRUE(enc.has_value());
    EXPECT_EQ(enc->bytes.size(), HEADER_SIZE + 32);
}

TEST(SrWeaveProtocol, OlderMessagesKeepTheirRevision2Layout) {
    // what a revision-2 peer sends and expects, byte for byte in length: growing one of these would
    // make its packets "truncated" here, which is a lost helper
    const auto SIZE = [](const auto& m) {
        const auto ENC = encode(m, 0);
        return ENC ? ENC->bytes.size() - HEADER_SIZE : 0;
    };
    EXPECT_EQ(SIZE(SHello{}), 10u);
    EXPECT_EQ(SIZE(SStatus{}), 94u);
    EXPECT_EQ(SIZE(SWeave{}), 40u);
    EXPECT_EQ(SIZE(SWeaveDone{}), 30u);
    EXPECT_EQ(SIZE(SSetLens{}), 2u);
    EXPECT_EQ(SIZE(SSetParams{}), 42u);
}
