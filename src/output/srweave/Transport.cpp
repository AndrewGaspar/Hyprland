#include "Transport.hpp"

#include <hyprutils/memory/Casts.hpp>

#include <array>
#include <cerrno>
#include <cstring>
#include <format>
#include <sys/socket.h>

using namespace SrWeave;
using namespace SrWeave::Proto;
using Hyprutils::Memory::cc;
using Hyprutils::Memory::sc;

bool Transport::makeSocketPair(CFileDescriptor& a, CFileDescriptor& b) {
    std::array<int, 2> sv = {-1, -1};
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv.data()) != 0)
        return false;
    a = CFileDescriptor{sv[0]};
    b = CFileDescriptor{sv[1]};
    return true;
}

std::expected<void, std::string> Transport::sendEncoded(int fd, const SEncoded& packet, bool nonBlocking) {
    if (packet.bytes.size() < HEADER_SIZE || packet.fds.size() > MAX_FDS)
        return std::unexpected("sendmsg: not an encoded packet");

    // the type, for error messages, straight from the little-endian header
    const char* NAME = messageName(sc<uint16_t>(packet.bytes[6] | (packet.bytes[7] << 8)));

    iovec       iov{.iov_base = cc<uint8_t*>(packet.bytes.data()), .iov_len = packet.bytes.size()};
    msghdr      hdr{};
    hdr.msg_iov    = &iov;
    hdr.msg_iovlen = 1;

    alignas(cmsghdr) std::array<char, CMSG_SPACE(sizeof(int) * MAX_FDS)> control{};
    if (!packet.fds.empty()) {
        const size_t BYTES = sizeof(int) * packet.fds.size();
        hdr.msg_control    = control.data();
        hdr.msg_controllen = CMSG_SPACE(BYTES);
        cmsghdr* cmsg      = CMSG_FIRSTHDR(&hdr);
        cmsg->cmsg_level   = SOL_SOCKET;
        cmsg->cmsg_type    = SCM_RIGHTS;
        cmsg->cmsg_len     = CMSG_LEN(BYTES);
        std::memcpy(CMSG_DATA(cmsg), packet.fds.data(), BYTES);
    }

    ssize_t sent = -1;
    do {
        sent = sendmsg(fd, &hdr, MSG_NOSIGNAL | (nonBlocking ? MSG_DONTWAIT : 0));
    } while (sent < 0 && errno == EINTR);

    if (sent < 0)
        return std::unexpected(std::format("sendmsg {}: {}", NAME, std::strerror(errno)));
    if (sc<size_t>(sent) != packet.bytes.size())
        return std::unexpected(std::format("sendmsg {}: short send {} of {}", NAME, sent, packet.bytes.size()));
    return {};
}

Transport::SReceived Transport::receive(int fd, bool nonBlocking) {
    SReceived                                                            out;
    std::array<uint8_t, MAX_PACKET + 1>                                  buf{}; // one spare byte: a packet that fills it was oversized
    iovec                                                                iov{.iov_base = buf.data(), .iov_len = buf.size()};
    msghdr                                                               hdr{};
    alignas(cmsghdr) std::array<char, CMSG_SPACE(sizeof(int) * MAX_FDS)> control{};
    hdr.msg_iov        = &iov;
    hdr.msg_iovlen     = 1;
    hdr.msg_control    = control.data();
    hdr.msg_controllen = control.size();

    ssize_t got = -1;
    do {
        got = recvmsg(fd, &hdr, MSG_CMSG_CLOEXEC | (nonBlocking ? MSG_DONTWAIT : 0));
    } while (got < 0 && errno == EINTR);

    if (got < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            out.status = RECV_WOULD_BLOCK;
            return out;
        }
        out.error = std::format("recvmsg: {}", std::strerror(errno));
        return out;
    }

    // take ownership of every fd first, so each error path below closes them
    std::vector<CFileDescriptor> fds;
    for (cmsghdr* cmsg = CMSG_FIRSTHDR(&hdr); cmsg; cmsg = CMSG_NXTHDR(&hdr, cmsg)) {
        if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS)
            continue;
        const size_t N = (cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        for (size_t i = 0; i < N; ++i) {
            int raw = -1;
            std::memcpy(&raw, CMSG_DATA(cmsg) + (i * sizeof(int)), sizeof(int));
            fds.emplace_back(raw);
        }
    }

    if (got == 0) {
        out.status = RECV_EOF;
        return out;
    }
    if (hdr.msg_flags & MSG_CTRUNC) {
        out.error = "recvmsg: control data truncated (too many fds)";
        return out;
    }
    if ((hdr.msg_flags & MSG_TRUNC) || sc<size_t>(got) > MAX_PACKET) {
        out.error = std::format("recvmsg: packet larger than {} bytes", MAX_PACKET);
        return out;
    }

    auto decoded = decode(std::span<const uint8_t>{buf.data(), sc<size_t>(got)}, std::move(fds));
    if (!decoded) {
        out.error = decoded.error().what;
        return out;
    }

    out.status  = RECV_OK;
    out.decoded = std::move(*decoded);
    return out;
}
