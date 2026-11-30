#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "nexus/md/itch_parser.h"

namespace nexus::hw {

// DMA records use a fixed little-endian wire layout independent of host endianness.
// The caller owns a completed, CPU-readable buffer and has performed any required
// driver-specific DMA synchronization. This decoder does not read device MMIO.
inline constexpr std::size_t kFpgaAddOrderBytes = 32;
static_assert(sizeof(hft::MdAddOrder) == kFpgaAddOrderBytes);
static_assert(offsetof(hft::MdAddOrder, order_id) == 0);
static_assert(offsetof(hft::MdAddOrder, ts_ns) == 8);
static_assert(offsetof(hft::MdAddOrder, price) == 16);
static_assert(offsetof(hft::MdAddOrder, qty) == 20);
static_assert(offsetof(hft::MdAddOrder, locate) == 24);
static_assert(offsetof(hft::MdAddOrder, is_buy) == 26);

namespace detail {
template <hft::WireInteger T>
[[nodiscard]] inline T read_event_le(const std::uint8_t* bytes) noexcept {
    T value;
    std::memcpy(&value, bytes, sizeof(value));
    if constexpr (std::endian::native == std::endian::big) return hft::bswap(value);
    return value;
}
}  // namespace detail

inline constexpr std::size_t kFpgaLifecycleBytes = 40;

struct FpgaLifecycleEvent {
    hft::ItchOrderEvent order;
    std::uint16_t message_offset;
};

// V2 transports book mutations in five little-endian beats. Unused fields
// have a canonical zero value, including the unused half of a four-byte MPID.
[[nodiscard]] inline bool decode_fpga_lifecycle(
    const void* data, std::size_t bytes, FpgaLifecycleEvent& output) noexcept {
    if (!data || bytes != kFpgaLifecycleBytes) return false;
    const auto* wire = static_cast<const std::uint8_t*>(data);
    if (wire[15] != 2 || wire[35] || wire[38] || wire[39]) return false;
    hft::ItchOrderEvent e;
    e.order_id = detail::read_event_le<std::uint64_t>(wire);
    e.ts_ns = detail::read_event_le<std::uint64_t>(wire + 8) & 0xffffffffffffULL;
    e.type = static_cast<char>(wire[14]);
    e.price = detail::read_event_le<std::uint32_t>(wire + 16);
    e.qty = detail::read_event_le<std::uint32_t>(wire + 20);
    const auto extra = detail::read_event_le<std::uint64_t>(wire + 24);
    e.locate = detail::read_event_le<std::uint16_t>(wire + 32);
    e.is_buy = wire[34];
    if (e.is_buy > 1 || (e.type == 'D') != (e.qty == 0)) return false;
    switch (e.type) {
        case 'A':
            if (extra) return false;
            break;
        case 'F':
            if (extra >> 32) return false;
            e.attributed = true;
            e.attribution = static_cast<std::uint32_t>(extra);
            break;
        case 'U':
            if (e.is_buy) return false;
            e.replacement_id = extra;
            break;
        case 'D': case 'X': case 'E': case 'C':
            if (extra || e.is_buy || (e.type != 'C' && e.price)) return false;
            break;
        default:
            return false;
    }
    output = {e, detail::read_event_le<std::uint16_t>(wire + 36)};
    return true;
}

// Failure leaves the output unchanged. Reserved bytes must be zero so that a
// future wire format cannot be accepted silently as the current record type.
[[nodiscard]] inline bool decode_fpga_add_order(
    const void* data, std::size_t bytes, hft::MdAddOrder& output) noexcept {
    if (data == nullptr || bytes != kFpgaAddOrderBytes) return false;
    const auto* wire = static_cast<const std::uint8_t*>(data);
    if (wire[26] > 1 || wire[27] || wire[28] || wire[29] || wire[30] || wire[31])
        return false;

    hft::MdAddOrder decoded{};
    decoded.order_id = detail::read_event_le<std::uint64_t>(wire);
    decoded.ts_ns = detail::read_event_le<std::uint64_t>(wire + 8);
    decoded.price = detail::read_event_le<std::uint32_t>(wire + 16);
    decoded.qty = detail::read_event_le<std::uint32_t>(wire + 20);
    decoded.locate = detail::read_event_le<std::uint16_t>(wire + 24);
    decoded.is_buy = wire[26];
    if (decoded.qty == 0 || (decoded.ts_ns >> 48) != 0) return false;
    output = decoded;
    return true;
}

}  // namespace nexus::hw
