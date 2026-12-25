#pragma once

// The socket half of the hypxr-srweave protocol (docs/openxr/13-stereo-sr.md §4): one Protocol.hpp
// message per SOCK_SEQPACKET packet, its fds as SCM_RIGHTS. Received fds are always CLOEXEC, and a
// packet whose payload or control data was truncated is rejected with its fds closed. Shared by the
// compositor (non-blocking, from the event loop) and the helper.

#include "Protocol.hpp"

#include <expected>
#include <string>

namespace SrWeave::Transport {
    enum eRecvStatus : uint8_t {
        RECV_OK = 0,
        RECV_WOULD_BLOCK, // nothing queued on a non-blocking receive
        RECV_EOF,         // the peer closed its end
        RECV_ERROR,       // a socket error or a malformed / truncated packet (see the error text)
    };

    struct SReceived {
        eRecvStatus     status = RECV_ERROR;
        Proto::SDecoded decoded;
        std::string     error = "";
    };

    // AF_UNIX SOCK_SEQPACKET pair, both ends CLOEXEC. false + errno on failure.
    bool makeSocketPair(Proto::CFileDescriptor& a, Proto::CFileDescriptor& b);

    // Encode + sendmsg. Never raises SIGPIPE. `nonBlocking` adds MSG_DONTWAIT; a full socket then
    // fails with "would block" rather than stalling the caller.
    std::expected<void, std::string> sendEncoded(int fd, const Proto::SEncoded& packet, bool nonBlocking = false);

    template <typename T>
    std::expected<void, std::string> send(int fd, const T& msg, uint32_t seq, bool nonBlocking = false) {
        auto encoded = Proto::encode(msg, seq);
        if (!encoded)
            return std::unexpected("encode: " + encoded.error());
        return sendEncoded(fd, *encoded, nonBlocking);
    }

    // recvmsg one packet (MSG_CMSG_CLOEXEC) and decode it.
    SReceived receive(int fd, bool nonBlocking = false);
}
