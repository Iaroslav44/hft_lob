#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <istream>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "nexus/core/platform.h"

namespace nexus::replay {

using Session = std::array<std::uint8_t, 10>;
inline constexpr unsigned kMoldHeaderBytes = 20;
inline constexpr unsigned kMaxDatagramBytes = 65507;
// Delete is the shortest ITCH book event, with 19 bytes plus the Mold length.
inline constexpr std::size_t kMaxPacketOrderEvents = kMaxDatagramBytes / 21;
inline constexpr std::uint16_t kEndSessionCount = 0xffff;

// Each file record holds one complete UDP payload, prefixed by its BE32 size.
// A clean EOF is valid only between records.
inline bool read_datagram(std::istream& input, std::vector<std::uint8_t>& bytes) {
    std::array<char, 4> prefix{};
    input.read(prefix.data(), prefix.size());
    if (input.gcount() == 0 && input.eof() && !input.bad()) return false;
    if (!input) throw std::runtime_error("Truncated capture length");
    const auto size = hft::load_be<std::uint32_t>(prefix.data());
    if (size < kMoldHeaderBytes || size > kMaxDatagramBytes)
        throw std::runtime_error("Invalid UDP payload length");
    bytes.resize(size);
    if (!input.read(reinterpret_cast<char*>(bytes.data()), size))
        throw std::runtime_error("Truncated UDP payload");
    return true;
}

// Message views borrow the datagram and expire when its buffer is reused.
struct Packet {
    Session session{};
    std::uint64_t first{};
    std::uint16_t count{};
    std::vector<std::span<const std::uint8_t>> messages;
};

inline void parse_packet(std::span<const std::uint8_t> bytes, Packet& packet) {
    packet.messages.clear();
    if (bytes.size() < kMoldHeaderBytes || bytes.size() > kMaxDatagramBytes)
        throw std::runtime_error("Invalid MoldUDP64 datagram size");
    std::copy_n(bytes.begin(), packet.session.size(), packet.session.begin());
    const auto* wire = reinterpret_cast<const char*>(bytes.data());
    packet.first = hft::load_be<std::uint64_t>(wire + 10);
    if (packet.first == 0) throw std::runtime_error("MoldUDP64 sequence zero is invalid");
    packet.count = hft::load_be<std::uint16_t>(wire + 18);
    auto payload = bytes.subspan(kMoldHeaderBytes);
    if (packet.count == kEndSessionCount || packet.count == 0) {
        if (!payload.empty()) throw std::runtime_error("Unexpected payload in control packet");
        return;
    }
    if (packet.count > payload.size() / 2)
        throw std::runtime_error("Message count exceeds packet extent");
    if (packet.first > std::numeric_limits<std::uint64_t>::max() - packet.count)
        throw std::runtime_error("Sequence wraps within session");
    packet.messages.reserve(packet.count);
    for (unsigned i = 0; i < packet.count; ++i) {
        if (payload.size() < 2) throw std::runtime_error("Truncated MoldUDP64 block length");
        const auto size = hft::load_be<std::uint16_t>(reinterpret_cast<const char*>(payload.data()));
        payload = payload.subspan(2);
        if (payload.size() < size) throw std::runtime_error("Truncated MoldUDP64 message");
        packet.messages.push_back(payload.first(size));
        payload = payload.subspan(size);
    }
    if (!payload.empty()) throw std::runtime_error("Unexpected trailing MoldUDP64 bytes");
}

inline Packet parse_packet(std::span<const std::uint8_t> bytes) {
    Packet packet;
    parse_packet(bytes, packet);
    return packet;
}

inline std::string session_hex(const Session& session) {
    constexpr char digits[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(2 * session.size());
    for (auto c : session) {
        hex.push_back(digits[c >> 4]);
        hex.push_back(digits[c & 15]);
    }
    return hex;
}

}  // namespace nexus::replay
