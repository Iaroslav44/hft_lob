#pragma once

#include <array>
#include <cstdint>
#include <istream>
#include <optional>
#include <span>
#include <stdexcept>
#include <vector>

#include "nexus/core/platform.h"

namespace nexus::replay {

// Classic PCAP 2.4, LINKTYPE_ETHERNET. Frame timestamps remain in the capture clock.
class PcapReader {
    std::istream& stream_;
    bool little_{};
    bool nanos_{};
    std::uint32_t snaplen_{};

    template<hft::WireInteger T>
    T field(const std::uint8_t* p) const noexcept {
        const auto value = hft::load_be<T>(reinterpret_cast<const char*>(p));
        return little_ ? hft::bswap(value) : value;
    }

public:
    explicit PcapReader(std::istream& stream) : stream_(stream) {
        std::array<std::uint8_t, 24> header;
        if (!stream_.read(reinterpret_cast<char*>(header.data()), header.size()))
            throw std::runtime_error("Truncated PCAP file header");
        const auto magic = hft::load_be<std::uint32_t>(reinterpret_cast<const char*>(header.data()));
        switch (magic) {
            case 0xd4c3b2a1: little_ = true; break;
            case 0x4d3cb2a1: little_ = true; nanos_ = true; break;
            case 0xa1b23c4d: nanos_ = true; break;
            case 0xa1b2c3d4: break;
            default: throw std::runtime_error("Expected classic PCAP");
        }
        if (field<std::uint16_t>(&header[4]) != 2 || field<std::uint16_t>(&header[6]) != 4)
            throw std::runtime_error("Unsupported PCAP version");
        if (field<std::uint32_t>(&header[20]) != 1)
            throw std::runtime_error("Expected Ethernet PCAP without link-layer extensions");
        snaplen_ = field<std::uint32_t>(&header[16]);
        if (snaplen_ == 0) throw std::runtime_error("Invalid PCAP snapshot length");
    }

    [[nodiscard]] unsigned resolution_ns() const noexcept { return nanos_ ? 1 : 1000; }

    bool next(std::vector<std::uint8_t>& frame, std::uint64_t& time_ns) {
        std::array<std::uint8_t, 16> header;
        stream_.read(reinterpret_cast<char*>(header.data()), header.size());
        if (stream_.gcount() == 0 && stream_.eof() && !stream_.bad()) return false;
        if (!stream_) throw std::runtime_error("Truncated PCAP record header");
        const auto sec = field<std::uint32_t>(&header[0]);
        const auto subsec = field<std::uint32_t>(&header[4]);
        if (subsec >= (nanos_ ? 1000000000U : 1000000U))
            throw std::runtime_error("Invalid PCAP timestamp");
        time_ns = std::uint64_t{sec} * 1000000000 + std::uint64_t{subsec} * resolution_ns();
        const auto size = field<std::uint32_t>(&header[8]);
        if (!size || size > snaplen_ || size != field<std::uint32_t>(&header[12]))
            throw std::runtime_error("Truncated or invalid captured frame");
        // An IPv4 datagram fits in 65535 bytes plus Ethernet and VLAN headers.
        if (size > 262144) throw std::runtime_error("PCAP frame exceeds reader limit");
        frame.resize(size);
        if (!stream_.read(reinterpret_cast<char*>(frame.data()), size))
            throw std::runtime_error("Truncated PCAP frame data");
        return true;
    }
};

struct UdpDatagram {
    std::span<const std::uint8_t> ip_header;
    std::span<const std::uint8_t> udp;
};

inline std::optional<UdpDatagram> udp_datagram(
        std::span<const std::uint8_t> frame, std::optional<std::uint16_t> dst_port,
        std::optional<std::uint32_t> dst_ip = std::nullopt) {
    const auto be16 = [](const std::uint8_t* p) {
        return hft::load_be<std::uint16_t>(reinterpret_cast<const char*>(p));
    };
    if (frame.size() < 14) throw std::runtime_error("Truncated Ethernet header");
    auto type = be16(frame.data() + 12);
    frame = frame.subspan(14);
    while (type == 0x8100 || type == 0x88a8) {
        if (frame.size() < 4) throw std::runtime_error("Truncated VLAN header");
        type = be16(frame.data() + 2);
        frame = frame.subspan(4);
    }
    if (type != 0x0800) return std::nullopt;
    if (frame.size() < 20 || (frame[0] >> 4) != 4)
        throw std::runtime_error("Invalid IPv4 header");
    const std::size_t ihl = (frame[0] & 15) * 4U;
    const std::size_t ip_size = be16(frame.data() + 2);
    if (ihl < 20 || ip_size < ihl || ip_size > frame.size())
        throw std::runtime_error("Invalid IPv4 extent");
    if (frame[9] != 17) return std::nullopt;
    if (dst_ip && hft::load_be<std::uint32_t>(reinterpret_cast<const char*>(frame.data() + 16)) != *dst_ip)
        return std::nullopt;
    if ((be16(frame.data() + 6) & 0x3fff) != 0)
        throw std::runtime_error("Fragmented UDP is unsupported");
    const auto udp = frame.subspan(ihl, ip_size - ihl);
    if (udp.size() < 8 || be16(udp.data() + 4) != udp.size())
        throw std::runtime_error("Invalid UDP extent");
    if (dst_port && be16(udp.data() + 2) != *dst_port) return std::nullopt;
    return UdpDatagram{frame.first(ihl), udp};
}

inline std::optional<std::span<const std::uint8_t>> udp_payload(
        std::span<const std::uint8_t> frame, std::optional<std::uint16_t> dst_port,
        std::optional<std::uint32_t> dst_ip = std::nullopt) {
    const auto datagram = udp_datagram(frame, dst_port, dst_ip);
    if (!datagram) return std::nullopt;
    return datagram->udp.subspan(8);
}

} // namespace nexus::replay
