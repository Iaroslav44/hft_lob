#pragma once

#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <system_error>

#include "nexus/replay/glimpse.h"

namespace nexus::net {

// SoupBinTCP 4.1. One socket, one deadline and one complete snapshot per worker.
class GlimpseClient {
    using Clock = std::chrono::steady_clock;
    using Ms = std::chrono::milliseconds;
    using Bytes = std::span<const std::uint8_t>;
    int fd_{-1};
    Clock::time_point deadline_, heartbeat_;
    std::array<std::uint8_t, 65537> buffer_;
    std::size_t first_{}, last_{};

    [[noreturn]] static void fail(const char* operation) {
        throw std::system_error(errno, std::generic_category(), operation);
    }
    void wait(short events, Clock::time_point until) const {
        pollfd p{fd_, events, 0};
        for (;;) {
            const auto ms = std::chrono::ceil<Ms>(until - Clock::now()).count();
            if (ms <= 0) return;
            const int result = ::poll(&p, 1, static_cast<int>(std::min<Ms::rep>(INT_MAX, ms)));
            if (result >= 0) return;
            if (errno != EINTR) fail("GLIMPSE poll");
        }
    }
    void check_deadline() const {
        if (Clock::now() >= deadline_) throw std::runtime_error("GLIMPSE spin timed out");
    }
    void send_all(Bytes bytes) {
        while (!bytes.empty()) {
            check_deadline();
            const auto n = ::send(fd_, bytes.data(), bytes.size(), MSG_NOSIGNAL);
            if (n > 0) bytes = bytes.subspan(static_cast<std::size_t>(n));
            else if (!n) throw std::runtime_error("GLIMPSE socket closed during send");
            else if (errno == EAGAIN || errno == EWOULDBLOCK) wait(POLLOUT, deadline_);
            else if (errno != EINTR) fail("GLIMPSE send");
        }
        heartbeat_ = Clock::now() + Ms(1000);
    }
    static void field(std::uint8_t* out, const char* name, std::size_t width) {
        const char* value = std::getenv(name);
        if (!value || !*value || std::strlen(value) > width)
            throw std::invalid_argument("Missing or invalid GLIMPSE login fields");
        std::memcpy(out, value, std::strlen(value));
    }
    void login(in_addr address, std::uint16_t port) {
        std::array<std::uint8_t, 54> request;
        request.fill(' ');
        request[0] = 0;
        request[1] = 52;
        request[2] = 'L';
        field(request.data() + 3, "HFT_GLIMPSE_USER", 6);
        field(request.data() + 9, "HFT_GLIMPSE_PASSWORD", 10);
        request[48] = '1';
        std::memcpy(request.data() + 49, " 5000", 5);
        fd_ = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (fd_ < 0) fail("GLIMPSE socket");
        sockaddr_in peer{};
        peer.sin_family = AF_INET;
        peer.sin_addr = address;
        peer.sin_port = htons(port);
        if (::connect(fd_, reinterpret_cast<const sockaddr*>(&peer), sizeof(peer)) < 0) {
            if (errno != EINPROGRESS) fail("GLIMPSE connect");
            wait(POLLOUT, deadline_);
            check_deadline();
            int error{};
            socklen_t len = sizeof(error);
            if (::getsockopt(fd_, SOL_SOCKET, SO_ERROR, &error, &len) != 0) fail("GLIMPSE connect status");
            if (error) throw std::system_error(error, std::generic_category(), "GLIMPSE connect");
        }
        send_all(request);
    }
    // A frame can straddle any number of TCP segments. Consume complete frames
    // in place and compact only when the next frame needs more bytes.
    Bytes frame(bool accepted) {
        for (;;) {
            check_deadline();
            if (accepted && Clock::now() >= heartbeat_) {
                constexpr std::array<std::uint8_t, 3> request{0, 1, 'R'};
                send_all(request);
            }
            const auto available = last_ - first_;
            if (available >= 2) {
                const auto len = (std::size_t{buffer_[first_]} << 8) | buffer_[first_ + 1];
                if (!len) throw std::runtime_error("Empty Soup frame");
                if (available >= len + 2) {
                    const auto payload = Bytes(buffer_).subspan(first_ + 2, len);
                    first_ += len + 2;
                    return payload;
                }
            }
            if (first_) {
                if (available) std::memmove(buffer_.data(), buffer_.data() + first_, available);
                first_ = 0;
                last_ = available;
            }
            const auto n = ::recv(fd_, buffer_.data() + last_, buffer_.size() - last_, 0);
            if (n > 0) last_ += static_cast<std::size_t>(n);
            else if (!n) throw std::runtime_error("GLIMPSE closed before the snapshot cursor");
            else if (errno == EAGAIN || errno == EWOULDBLOCK)
                wait(POLLIN, accepted ? std::min(deadline_, heartbeat_) : deadline_);
            else if (errno != EINTR) fail("GLIMPSE receive");
        }
    }

public:
    explicit GlimpseClient(Ms timeout) : deadline_(Clock::now() + timeout) {}
    GlimpseClient(const GlimpseClient&) = delete;
    GlimpseClient& operator=(const GlimpseClient&) = delete;
    ~GlimpseClient() { if (fd_ >= 0) ::close(fd_); }

    std::unique_ptr<hft::ChannelBooks> fetch(in_addr address, std::uint16_t port,
                                             std::span<const hft::BookConfig> configs,
                                             const replay::Session& session) {
        replay::GlimpseSpin spin(configs, session);
        login(address, port);
        bool accepted = false;
        for (;;) {
            const auto data = frame(accepted);
            if (data.front() == '+') continue;
            if (!accepted) {
                if (data.front() != 'A' || data.size() != 31 ||
                    replay::glimpse_sequence({reinterpret_cast<const char*>(data.data()) + 11, 20}) != 1)
                    throw std::runtime_error("GLIMPSE login failed or spin does not begin at one");
                accepted = true;
                continue;
            }
            if (data.front() == 'H' && data.size() == 1) continue;
            if (data.front() != 'S') throw std::runtime_error("Unexpected GLIMPSE frame");
            if (auto books = spin.consume(data.subspan(1))) {
                check_deadline();
                return books;
            }
        }
    }
};

}  // namespace nexus::net
