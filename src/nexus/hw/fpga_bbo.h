#pragma once

#include <array>
#include <cstdint>
#include <span>

#include "nexus/hw/fpga_completion.h"

namespace nexus::hw {

inline constexpr std::size_t kFpgaBboBytes = 64;

struct FpgaBbo {
    std::uint32_t bid_price{}, ask_price{};
    std::uint64_t bid_qty{}, ask_qty{};
};

template<std::size_t Lanes>
struct FpgaBboImage {
    static_assert(Lanes >= 1 && Lanes <= 255);
    std::array<FpgaBbo, Lanes> quotes{};
    std::uint64_t next_sequence{};
    bool current_at_capture{};
};

// The driver hands over an immutable, fully DMA-visible frame. A valid image
// describes one historical cursor. Check live status separately before use.
template<std::size_t Lanes>
[[nodiscard]] bool decode_fpga_bbo(std::span<const std::uint8_t> wire,
                                   const FpgaSession& session,
                                   const std::array<std::uint16_t, Lanes>& locates,
                                   std::uint64_t generation, std::uint64_t expected_ordinal,
                                   std::uint64_t minimum_next, FpgaBboImage<Lanes>& output) noexcept {
    if (wire.size() != Lanes * kFpgaBboBytes || !generation || !expected_ordinal || !minimum_next)
        return false;
    using detail::read_event_le;
    FpgaBboImage<Lanes> image;
    image.next_sequence = read_event_le<std::uint64_t>(wire.data() + 16);
    if (image.next_sequence < minimum_next) return false;
    image.current_at_capture = (wire[11] & 4) != 0;
    for (std::size_t i = 0; i < Lanes; ++i) {
        const auto* p = wire.data() + kFpgaBboBytes * i;
        for (std::size_t j = 0; j < session.size(); ++j)
            if (p[j] != session[j]) return false;
        const auto flags = p[11];
        if (p[10] != 1 || (flags & 0xfc) != (wire[11] & 4) ||
            read_event_le<std::uint16_t>(p + 12) != locates[i] || p[14] != i || p[15] != Lanes ||
            read_event_le<std::uint64_t>(p + 16) != image.next_sequence ||
            read_event_le<std::uint64_t>(p + 24) != generation ||
            read_event_le<std::uint64_t>(p + 56) != expected_ordinal) return false;
        auto& q = image.quotes[i];
        q.bid_price = read_event_le<std::uint32_t>(p + 32);
        q.ask_price = read_event_le<std::uint32_t>(p + 36);
        q.bid_qty = read_event_le<std::uint64_t>(p + 40);
        q.ask_qty = read_event_le<std::uint64_t>(p + 48);
        if (((flags & 1) != 0) != (q.bid_qty != 0) || ((flags & 2) != 0) != (q.ask_qty != 0) ||
            (!q.bid_qty && q.bid_price) || (!q.ask_qty && q.ask_price)) return false;
    }
    output = image;
    return true;
}

}  // namespace nexus::hw
