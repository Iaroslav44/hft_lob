#pragma once

#include <algorithm>
#include <charconv>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <vector>

#include "nexus/md/channel_books.h"

namespace nexus::replay {

inline std::uint64_t glimpse_sequence(std::string_view field) {
    if (field.size() != 20) throw std::runtime_error("Expected a 20-byte sequence");
    const auto start = field.find_first_not_of(' ');
    if (start == field.npos) throw std::runtime_error("Missing sequence");
    std::uint64_t n{};
    const auto end = field.data() + field.size();
    const auto [ptr, ec] = std::from_chars(field.data() + start, end, n);
    if (ec != std::errc{} || ptr != end || !n) throw std::runtime_error("Invalid sequence");
    return n;
}

// All work stays private to the recovery worker until a complete spin is available.
// The Soup session identifies the snapshot service, not the live Mold channel.
class GlimpseSpin {
    struct Entry {
        Snapshot* state{};
        bool directory{};
    };
    std::span<const hft::BookConfig> configs_;
    std::vector<Snapshot> states_;
    std::vector<Entry> routes_;

public:
    GlimpseSpin(std::span<const hft::BookConfig> configs, const Session& mold)
        : configs_(configs), states_(configs.size()), routes_(65536) {
        if (configs.empty()) throw std::invalid_argument("Missing GLIMPSE subscription");
        for (std::size_t i = 0; i != configs.size(); ++i) {
            auto& s = states_[i];
            const auto& c = configs[i];
            if (routes_[c.locate].state) throw std::invalid_argument("Duplicate GLIMPSE subscription");
            s.locate = c.locate;
            s.base_price = c.base_price;
            s.capacity = c.capacity;
            s.session = mold;
            s.session_bound = true;
            routes_[c.locate].state = &s;
        }
    }
    GlimpseSpin(const GlimpseSpin&) = delete;
    GlimpseSpin& operator=(const GlimpseSpin&) = delete;

    // One sequenced Soup payload. G names the first live message to apply.
    std::unique_ptr<hft::ChannelBooks> consume(std::span<const std::uint8_t> msg) {
        if (msg.empty()) throw std::runtime_error("Empty GLIMPSE message");
        const auto* p = reinterpret_cast<const char*>(msg.data());
        if (*p == 'G') {
            const auto next = glimpse_sequence({p + 1, msg.size() - 1});
            for (auto& s : states_) {
                if (!routes_[s.locate].directory)
                    throw std::runtime_error("GLIMPSE omitted a subscribed directory entry");
                s.next_sequence = next;
                // Canonical checkpoint order preserves arrival priority within a level.
                std::stable_sort(s.orders.begin(), s.orders.end(), [](const auto& a, const auto& b) {
                    return a.price != b.price ? a.price < b.price : a.is_buy > b.is_buy;
                });
            }
            return std::make_unique<hft::ChannelBooks>(configs_, next, states_);
        }
        hft::ItchOrderEvent order;
        const auto parsed = hft::parse_itch_order_event(p, msg.size(), order);
        if (parsed == hft::ItchParseResult::Invalid ||
            std::string_view("SRHhYNAF").find(*p) == std::string_view::npos)
            throw std::runtime_error("Invalid GLIMPSE message");
        if (*p == 'S' || *p == 'Y' || *p == 'N') return {};
        const hft::MarketEvent info{msg, 0};
        auto& entry = routes_[info.locate()];
        if (!entry.state) return {};
        auto& s = *entry.state;
        if (info.persistent() && !info.valid_fields()) throw std::runtime_error("Invalid GLIMPSE market state");
        if (*p == 'R') {
            if (entry.directory) throw std::runtime_error("Duplicate GLIMPSE directory entry");
            entry.directory = true;
            info.apply(s.market);
            return {};
        }
        if (!entry.directory || std::memcmp(p + (info.persistent() ? 11 : 24),
                                            s.market.symbol.data(), s.market.symbol.size()) != 0)
            throw std::runtime_error("GLIMPSE symbol does not match directory");
        if (info.persistent()) {
            info.apply(s.market);
            return {};
        }
        if (s.orders.size() == s.capacity) throw std::runtime_error("GLIMPSE order capacity exceeded");
        s.orders.push_back({order.order_id, order.price, order.qty, order.is_buy,
                            static_cast<std::uint8_t>(order.attributed), order.attribution});
        return {};
    }
};

}  // namespace nexus::replay
