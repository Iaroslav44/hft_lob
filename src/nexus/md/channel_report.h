#pragma once

#include <charconv>
#include <chrono>
#include <ostream>
#include <string_view>

#include "nexus/md/channel_books.h"

namespace hft {

template <typename T>
T channel_number(std::string_view text) {
    T n{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), n);
    if (text.empty() || error != std::errc{} || end != text.data() + text.size())
        throw std::invalid_argument("Invalid numeric channel option");
    return n;
}

inline BookConfig parse_book_config(std::string_view text) {
    const auto first = text.find(':');
    const auto last = text.rfind(':');
    if (first == last) throw std::invalid_argument("Expected LOCATE:BASE:CAPACITY");
    return {channel_number<std::uint16_t>(text.substr(0, first)),
            channel_number<std::uint32_t>(text.substr(first + 1, last - first - 1)),
            channel_number<std::uint32_t>(text.substr(last + 1))};
}

inline std::uint64_t configure_channel(std::vector<BookConfig>& symbols,
                                       std::span<const nexus::replay::Snapshot> snapshots,
                                       std::optional<std::uint64_t> first) {
    if (!snapshots.empty()) {
        if (first || !symbols.empty())
            throw std::invalid_argument("Snapshot files already define symbols and starting sequence");
        for (const auto& s : snapshots) symbols.push_back({s.locate, s.base_price, s.capacity});
        return snapshots.front().next_sequence;
    }
    if (symbols.empty()) symbols.push_back({1, 0, 4096});
    return first.value_or(1);
}

inline void write_quote(std::ostream& out, BestQuote q) {
    if (q.valid) out << "{\"price\":" << q.price << ",\"quantity\":" << q.qty << '}';
    else out << "null";
}

inline void write_quote_batch(std::ostream& out, std::uint64_t next, std::span<const QuoteChange> changes,
                              const ChannelBooks* channel = nullptr) {
    const auto published_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    for (const auto& change : changes) {
        out << "{\"event\":\"quote\",\"next_sequence\":" << next << ",\"published_monotonic_ns\":" << published_ns
            << ",\"locate\":" << change.locate << ",\"bid\":";
        write_quote(out, change.bid);
        out << ",\"ask\":";
        write_quote(out, change.ask);
        if (channel) write_market_state(out, channel->market(change.locate));
        out << "}\n";
    }
}

inline void write_channel_state(std::ostream& out, const ChannelBooks& channel,
                                std::span<const BookConfig> configs, bool transport_complete = true,
                                bool feed_fresh = true) {
    out << "\"next_sequence\":" << channel.next_sequence() << ",\"valid\":" << (channel.valid() && transport_complete && feed_fresh ? "true" : "false")
        << ",\"ended\":" << (channel.ended() ? "true" : "false") << ",\"books\":[";
    for (std::size_t i = 0; i < configs.size(); ++i) {
        const auto& b = channel.book(configs[i].locate);
        if (i) out << ',';
        out << "{\"locate\":" << b.locate() << ",\"orders\":" << b.size() << ",\"bid\":";
        write_quote(out, b.best_bid());
        out << ",\"ask\":";
        write_quote(out, b.best_ask());
        const auto& market = channel.market(b.locate());
        if (market != MarketState{}) write_market_state(out, market);
        out << ",\"snapshot_checksum\":";
        if (transport_complete && (channel.valid() || channel.ended())) {
            const auto bytes = nexus::replay::encode_snapshot(channel.checkpoint(b.locate()));
            constexpr char hex[] = "0123456789abcdef";
            out << '"';
            for (auto byte : std::span(bytes).last<8>())
                out << hex[byte >> 4] << hex[byte & 15];
            out << '"';
        } else {
            out << "null";
        }
        out << '}';
    }
    out << ']';
}

}  // namespace hft
