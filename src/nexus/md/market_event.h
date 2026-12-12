#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <ostream>
#include <span>
#include <string_view>

#include "nexus/md/itch_parser.h"

namespace hft {

using StockSymbol = std::array<char, 8>;

inline bool valid_stock(const char* stock) noexcept {
    return stock[0] != ' ' && std::all_of(stock, stock + 8,
        [](unsigned char c) { return c >= 32 && c <= 126; });
}

// A replay may begin between the directory and the first status message.
inline bool matches_stock(const StockSymbol& symbol, const char* stock) noexcept {
    return symbol == StockSymbol{} || std::memcmp(symbol.data(), stock, symbol.size()) == 0;
}

// A current feed can still report a halted instrument. Zero means unknown,
// including on restoration from an order-only checkpoint.
struct MarketState {
    StockSymbol symbol{};
    std::array<char, 4> reason{};
    char trading{};
    std::array<char, 3> operational{}; // Nasdaq, BX, PSX
    bool operator==(const MarketState&) const = default;

    [[nodiscard]] bool valid_codes() const noexcept {
        if (*this != MarketState{} && !valid_stock(symbol.data())) return false;
        if (trading && std::string_view("HPQT").find(trading) == std::string_view::npos)
            return false;
        return std::all_of(operational.begin(), operational.end(),
                           [](char c) { return !c || c == 'H' || c == 'T'; });
    }
};

// Views borrow the datagram until its synchronous commit callbacks return.
struct MarketEvent {
    std::span<const std::uint8_t> wire;
    std::uint64_t sequence;

    [[nodiscard]] char type() const noexcept { return static_cast<char>(wire.front()); }
    [[nodiscard]] const char* data() const noexcept {
        return reinterpret_cast<const char*>(wire.data());
    }
    [[nodiscard]] std::uint16_t locate() const noexcept { return load_be<std::uint16_t>(data() + 1); }
    [[nodiscard]] bool persistent() const noexcept {
        return type() == 'R' || type() == 'H' || type() == 'h';
    }
    // Called only after the ITCH length check. Unknown extensions remain skippable.
    [[nodiscard]] bool supported() const noexcept {
        return persistent() || type() == 'S' || type() == 'I' ||
               type() == 'P' || type() == 'Q' || type() == 'B';
    }
    [[nodiscard]] bool valid_fields() const noexcept {
        if (persistent() && !valid_stock(data() + 11)) return false;
        if (type() == 'H') return std::string_view("HPQT").find(data()[19]) != std::string_view::npos;
        if (type() == 'h') return std::string_view("QBX").find(data()[19]) != std::string_view::npos &&
                                  (data()[20] == 'H' || data()[20] == 'T');
        return true;
    }
    void apply(MarketState& state) const noexcept {
        if (!persistent()) return;
        std::memcpy(state.symbol.data(), data() + 11, state.symbol.size());
        if (type() == 'H') {
            state.trading = data()[19];
            std::memcpy(state.reason.data(), data() + 21, state.reason.size());
        } else if (type() == 'h') {
            const auto venue = std::string_view("QBX").find(data()[19]);
            if (venue < state.operational.size()) state.operational[venue] = data()[20];
        }
    }
};

using MarketListener = void (*)(void*, const MarketEvent&, const MarketState&, bool) noexcept;

// ITCH character fields are space-padded. Escape arbitrary bytes for JSON output.
inline void write_market_text(std::ostream& out, std::string_view field) {
    constexpr char hex[] = "0123456789abcdef";
    while (!field.empty() && (field.back() == ' ' || field.back() == 0)) field.remove_suffix(1);
    if (field.empty()) { out << "null"; return; }
    out << '"';
    for (unsigned char c : field) {
        if (c < 32 || c >= 127 || c == '"' || c == '\\')
            out << "\\u00" << hex[c >> 4] << hex[c & 15];
        else out << c;
    }
    out << '"';
}

inline void write_market_state(std::ostream& out, const MarketState& state) {
    out << ",\"symbol\":";
    write_market_text(out, {state.symbol.data(), state.symbol.size()});
    out << ",\"trading_state\":";
    write_market_text(out, {&state.trading, 1});
    out << ",\"reason\":";
    write_market_text(out, {state.reason.data(), state.reason.size()});
    out << ",\"operational\":{";
    for (std::size_t i = 0; i < state.operational.size(); ++i) {
        if (i) out << ',';
        out << '"' << "QBX"[i] << "\":";
        write_market_text(out, {&state.operational[i], 1});
    }
    out << '}';
}

inline void write_market_event(void* context, const MarketEvent& event,
                               const MarketState& state, bool current) noexcept {
    auto& out = *static_cast<std::ostream*>(context);
    const char* p = event.data();
    out << "{\"event\":\"market\",\"type\":\"" << event.type() << "\",\"sequence\":" << event.sequence
        << ",\"locate\":" << event.locate() << ",\"ts_ns\":" << load_be48(p + 5)
        << ",\"feed_current\":" << (current ? "true" : "false");
    const auto code = [&](unsigned i) { write_market_text(out, {p + i, 1}); };
    switch (event.type()) {
        case 'S': out << ",\"system\":"; code(11); break;
        case 'I':
            out << ",\"paired\":" << load_be<std::uint64_t>(p + 11)
                << ",\"imbalance\":" << load_be<std::uint64_t>(p + 19)
                << ",\"far_price\":" << load_be<std::uint32_t>(p + 36)
                << ",\"near_price\":" << load_be<std::uint32_t>(p + 40)
                << ",\"reference_price\":" << load_be<std::uint32_t>(p + 44)
                << ",\"direction\":"; code(27);
            out << ",\"cross_type\":"; code(48);
            out << ",\"variation\":"; code(49);
            break;
        case 'P':
            out << ",\"shares\":" << load_be<std::uint32_t>(p + 20)
                << ",\"price\":" << load_be<std::uint32_t>(p + 32)
                << ",\"match\":" << load_be<std::uint64_t>(p + 36);
            break;
        case 'Q':
            out << ",\"shares\":" << load_be<std::uint64_t>(p + 11)
                << ",\"price\":" << load_be<std::uint32_t>(p + 27)
                << ",\"match\":" << load_be<std::uint64_t>(p + 31)
                << ",\"cross_type\":"; code(39);
            break;
        case 'B': out << ",\"match\":" << load_be<std::uint64_t>(p + 11); break;
        default: write_market_state(out, state); break;
    }
    out << "}\n" << std::flush;
}

}  // namespace hft
