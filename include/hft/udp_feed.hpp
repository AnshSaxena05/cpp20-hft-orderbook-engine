#pragma once

#include "itch_protocol.hpp"
#include "os_tuning.hpp"

#include <arpa/inet.h>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace hft::net {

// Low-latency Linux UDP socket wrapper using:
// - Non-blocking I/O (O_NONBLOCK) for zero-sleep busy-poll loops
// - Batched syscalls via sendmmsg() / recvmmsg() to amortize user/kernel transitions
// - Kernel socket buffer tuning (SO_RCVBUF / SO_SNDBUF) and SO_BUSY_POLL hint
class UdpFeedSocket {
public:
    UdpFeedSocket() = default;
    ~UdpFeedSocket() { close_socket(); }

    UdpFeedSocket(const UdpFeedSocket&) = delete;
    UdpFeedSocket& operator=(const UdpFeedSocket&) = delete;

    bool bind_receiver(const char* ip, uint16_t port, int rcvbuf_bytes = 4 * 1024 * 1024) noexcept {
        fd_ = ::socket(AF_INET, SOCK_DGRAM, 0);
        if (fd_ < 0) return false;

        int reuse = 1;
        ::setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        ::setsockopt(fd_, SOL_SOCKET, SO_RCVBUF, &rcvbuf_bytes, sizeof(rcvbuf_bytes));

#ifdef SO_BUSY_POLL
        int busy_poll_us = 50; // Request 50us kernel-side NAPI busy polling
        ::setsockopt(fd_, SOL_SOCKET, SO_BUSY_POLL, &busy_poll_us, sizeof(busy_poll_us));
#endif
        set_nonblocking(fd_);

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port   = htons(port);
        if (::inet_pton(AF_INET, ip, &addr.sin_addr) != 1) {
            close_socket();
            return false;
        }
        if (::bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
            close_socket();
            return false;
        }

        // Resolve actual ephemeral port if port == 0
        socklen_t len = sizeof(addr);
        if (::getsockname(fd_, reinterpret_cast<sockaddr*>(&addr), &len) == 0) {
            bound_port_ = ntohs(addr.sin_port);
        }
        return true;
    }

    bool connect_sender(const char* ip, uint16_t port, int sndbuf_bytes = 4 * 1024 * 1024) noexcept {
        fd_ = ::socket(AF_INET, SOCK_DGRAM, 0);
        if (fd_ < 0) return false;

        ::setsockopt(fd_, SOL_SOCKET, SO_SNDBUF, &sndbuf_bytes, sizeof(sndbuf_bytes));
        set_nonblocking(fd_);

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port   = htons(port);
        if (::inet_pton(AF_INET, ip, &addr.sin_addr) != 1) {
            close_socket();
            return false;
        }
        if (::connect(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
            close_socket();
            return false;
        }
        return true;
    }

    // Batched send using Linux sendmmsg() — sends up to batch_size packets in 1 syscall.
    int send_batch(const proto::WireOrderPacket* pkts, size_t count) noexcept {
        constexpr size_t kMaxBatch = 64;
        const size_t n = (count < kMaxBatch) ? count : kMaxBatch;

        mmsghdr msgs[kMaxBatch];
        iovec   iovs[kMaxBatch];
        std::memset(msgs, 0, sizeof(mmsghdr) * n);

        for (size_t i = 0; i < n; ++i) {
            iovs[i].iov_base = const_cast<proto::WireOrderPacket*>(&pkts[i]);
            iovs[i].iov_len  = sizeof(proto::WireOrderPacket);
            msgs[i].msg_hdr.msg_iov    = &iovs[i];
            msgs[i].msg_hdr.msg_iovlen = 1;
        }

        int sent = ::sendmmsg(fd_, msgs, static_cast<unsigned int>(n), MSG_DONTWAIT);
        return (sent < 0) ? 0 : sent;
    }

    // Batched receive using Linux recvmmsg() — drains up to max_batch packets in 1 syscall.
    int recv_batch(proto::WireOrderPacket* out_pkts, size_t max_batch) noexcept {
        constexpr size_t kMaxBatch = 64;
        const size_t n = (max_batch < kMaxBatch) ? max_batch : kMaxBatch;

        mmsghdr msgs[kMaxBatch];
        iovec   iovs[kMaxBatch];
        std::memset(msgs, 0, sizeof(mmsghdr) * n);

        for (size_t i = 0; i < n; ++i) {
            iovs[i].iov_base = &out_pkts[i];
            iovs[i].iov_len  = sizeof(proto::WireOrderPacket);
            msgs[i].msg_hdr.msg_iov    = &iovs[i];
            msgs[i].msg_hdr.msg_iovlen = 1;
        }

        int recvd = ::recvmmsg(fd_, msgs, static_cast<unsigned int>(n), MSG_DONTWAIT, nullptr);
        return (recvd < 0) ? 0 : recvd;
    }

    [[nodiscard]] uint16_t bound_port() const noexcept { return bound_port_; }
    [[nodiscard]] int fd() const noexcept { return fd_; }

    void close_socket() noexcept {
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
    }

private:
    static void set_nonblocking(int fd) noexcept {
        int flags = ::fcntl(fd, F_GETFL, 0);
        if (flags >= 0) {
            ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        }
    }

    int      fd_{-1};
    uint16_t bound_port_{0};
};

} // namespace hft::net
