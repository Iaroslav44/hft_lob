#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include <netinet/in.h>
#include <sys/socket.h>

#include "nexus/replay/capture.h"

namespace nexus::net {

// Single-reader Linux UDP batch. Source addresses and ancillary data belong
// to the batch until its next read.
template<std::size_t ControlBytes, bool CapturePeer = false>
class UdpReceiveBatch {
    struct Slot {
        std::array<std::uint8_t, replay::kMaxDatagramBytes> bytes;
        alignas(cmsghdr) std::array<char, ControlBytes> control;
        sockaddr_in peer;
        iovec io;
    };
    std::vector<Slot> slots_;
    std::vector<mmsghdr> messages_;
    unsigned used_{};

    void reset_extents(unsigned i) noexcept {
        auto& h = messages_[i].msg_hdr;
        h.msg_controllen = ControlBytes;
        if constexpr (CapturePeer) h.msg_namelen = sizeof(sockaddr_in);
    }

public:
    explicit UdpReceiveBatch(unsigned capacity) : slots_(capacity), messages_(capacity) {
        for (unsigned i = 0; i < capacity; ++i) {
            auto& slot = slots_[i];
            auto& h = messages_[i].msg_hdr;
            slot.io = {slot.bytes.data(), slot.bytes.size()};
            h.msg_iov = &slot.io;
            h.msg_iovlen = 1;
            h.msg_control = slot.control.data();
            if constexpr (CapturePeer) h.msg_name = &slot.peer;
            reset_extents(i);
        }
    }
    UdpReceiveBatch(const UdpReceiveBatch&) = delete;
    UdpReceiveBatch& operator=(const UdpReceiveBatch&) = delete;

    int read(int fd, unsigned limit, bool error_queue = false) noexcept {
        limit = std::min(limit, static_cast<unsigned>(slots_.size()));
        if (!limit) return 0;
        const int flags = MSG_DONTWAIT | (error_queue ? MSG_ERRQUEUE : 0);
        // Linux rewrites these lengths only for slots it delivered.
        for (unsigned i = 0; i < used_; ++i) reset_extents(i);
        used_ = 0;
        int n;
        if (slots_.size() == 1) {
            const auto size = ::recvmsg(fd, &messages_[0].msg_hdr, flags);
            if (size < 0) return -1;
            messages_[0].msg_len = static_cast<unsigned>(size);
            n = 1;
        } else {
            n = ::recvmmsg(fd, messages_.data(), limit, flags, nullptr);
        }
        if (n > 0) used_ = static_cast<unsigned>(n);
        return n;
    }

    msghdr& header(unsigned i) noexcept { return messages_[i].msg_hdr; }
    std::span<const std::uint8_t> payload(unsigned i) const noexcept {
        return std::span(slots_[i].bytes).first(messages_[i].msg_len);
    }
};

} // namespace nexus::net
