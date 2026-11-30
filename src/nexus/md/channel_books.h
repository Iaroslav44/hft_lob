#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <vector>

#include "nexus/md/feed_book.h"
#include "nexus/replay/capture.h"
#include "nexus/replay/snapshot.h"

namespace nexus::hw { class FpgaLifecycleChannelSource; }

namespace hft {

struct BookConfig {
    std::uint16_t locate;
    std::uint32_t base_price;
    std::uint32_t capacity;
};

enum class ChannelResult { Committed, Duplicate, Gap, Heartbeat, End };

struct QuoteChange {
    std::uint16_t locate;
    BestQuote bid, ask;
};

// The span is valid only during this call on the channel's single writer.
using QuoteListener = void (*)(void*, std::uint64_t, std::span<const QuoteChange>) noexcept;

class InvalidItch : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// A single writer owns the Mold sequence before dispatch by locate. Each
// packet is applied to staging books before any public book can change.
class ChannelBooks {
    using Packet = nexus::replay::Packet;
    using Session = nexus::replay::Session;
    struct Books {
        FeedBook staged;
        FeedBook visible;
        BestQuote last_bid{}, last_ask{};
        bool dirty{};
        explicit Books(BookConfig c) : staged(c.locate, c.base_price, c.capacity),
                                       visible(c.locate, c.base_price, c.capacity) {}
    };
    struct RoutedEvent {
        Books* books;
        ItchOrderEvent event;
    };

public:
    explicit ChannelBooks(std::span<const BookConfig> configs, std::uint64_t first_sequence = 1,
                          std::span<const nexus::replay::Snapshot> initial = {})
        : routes_(65536, nullptr), next_(first_sequence), required_(first_sequence) {
        if (!first_sequence || configs.empty()) throw std::invalid_argument("Expected a positive sequence and at least one book");
        if (!initial.empty() && initial.size() != configs.size())
            throw std::invalid_argument("Expected one snapshot per subscribed locate");
        for (std::size_t i = 0; i < configs.size(); ++i) {
            const auto config = configs[i];
            if (routes_[config.locate]) throw std::invalid_argument("Duplicate book locate");
            auto books = std::make_unique<Books>(config);
            if (!initial.empty()) {
                const auto& s = initial[i];
                if (!s.session_bound || s.ended || s.next_sequence != next_ ||
                    (session_ && *session_ != s.session) || s.locate != config.locate ||
                    s.base_price != config.base_price || s.capacity != config.capacity ||
                    s.orders.size() > config.capacity || !books->staged.load_initial_orders(s.orders) ||
                    !books->visible.load_initial_orders(s.orders))
                    throw std::invalid_argument("Incompatible channel checkpoint");
                session_ = s.session;
            }
            routes_[config.locate] = books.get();
            books_.push_back(std::move(books));
        }
        scratch_.messages.reserve(nexus::replay::kMaxDatagramBytes / 2);
        // The smallest routed ITCH record is a 19-byte Delete with a two-byte prefix.
        events_.reserve(nexus::replay::kMaxDatagramBytes / 21);
        dirty_.reserve(configs.size());
        changes_.reserve(configs.size());
    }
    // Register at a packet boundary. Initial snapshots establish the comparison baseline.
    void set_quote_listener(QuoteListener listener, void* context) noexcept {
        listener_ = listener;
        context_ = context;
        force_image_ = false;
        dirty_.clear();
        for (const auto& b : books_) {
            b->dirty = false;
            b->last_bid = b->visible.best_bid();
            b->last_ask = b->visible.best_ask();
        }
    }
    [[nodiscard]] std::uint64_t next_sequence() const noexcept { return next_; }
    [[nodiscard]] bool ended() const noexcept { return ended_; }
    [[nodiscard]] bool valid() const noexcept {
        return session_.has_value() && !failed_ && !terminal_ && ingress_current_ && next_ >= required_;
    }
    [[nodiscard]] const FeedBook& book(std::uint16_t locate) const {
        if (!routes_[locate]) throw std::out_of_range("Unsubscribed book locate");
        return routes_[locate]->visible;
    }
    [[nodiscard]] nexus::replay::Snapshot checkpoint(std::uint16_t locate) const {
        if (failed_ || (!valid() && !ended_)) throw std::runtime_error("Cannot snapshot an incomplete channel");
        const auto& b = book(locate);
        nexus::replay::Snapshot result;
        result.base_price = b.base_price();
        result.capacity = b.capacity();
        result.locate = b.locate();
        result.next_sequence = next_;
        result.session = *session_;
        result.session_bound = true;
        result.ended = ended_;
        result.orders = b.export_orders();
        return result;
    }

    ChannelResult consume(std::span<const std::uint8_t> bytes) {
        try {
            nexus::replay::parse_packet(bytes, scratch_);
            const auto result = consume_packet(scratch_);
            if (result == ChannelResult::Committed) publish_quotes();
            return result;
        } catch (...) {
            failed_ = true;
            throw;
        }
    }

private:
    friend class DualFeed;
    friend class nexus::hw::FpgaLifecycleChannelSource;

    void invalidate() noexcept { failed_ = true; }

    // An FPGA can retire a coherent prefix while either input still holds a
    // later range. Release its accumulated quotes only at a current cursor.
    void set_fpga_fresh(bool current) noexcept {
        const bool release = current && !ingress_current_;
        ingress_current_ = current;
        if (release) publish_quotes();
    }

    // The FPGA consumer validates the record ABI and message offsets before
    // this call. Both ingress paths commit through the same staging books.
    bool commit_normalized(const Session& session, std::uint64_t first, std::uint16_t message_count,
                           std::span<const ItchOrderEvent> decoded) noexcept {
        if (failed_ || ended_ || terminal_ || first != next_ || (session_ && *session_ != session) ||
            message_count == nexus::replay::kEndSessionCount || decoded.size() > message_count ||
            decoded.size() > events_.capacity() || first > std::numeric_limits<std::uint64_t>::max() - message_count) {
            invalidate();
            return false;
        }
        events_.clear();
        for (const auto& event : decoded) {
            if (auto* books = routes_[event.locate]) events_.push_back({books, event});
        }
        if (!apply_events()) return false;
        session_ = session;
        next_ = first + message_count;
        required_ = std::max(required_, next_);
        publish_quotes();
        return true;
    }

    bool apply_events() noexcept {
        for (const auto& item : events_) {
            if (item.books->staged.apply_parsed(item.event) != IngestResult::Applied) {
                invalidate();
                return false;
            }
        }
        for (const auto& item : events_) {
            // Identical books and an already validated event sequence guarantee success.
            if (item.books->visible.apply_parsed(item.event) != IngestResult::Applied) {
                invalidate();
                return false;
            }
            if (listener_) mark_dirty(*item.books);
        }
        return true;
    }
    void inherit_quote_listener(const ChannelBooks& previous) noexcept {
        set_quote_listener(previous.listener_, previous.context_);
    }
    void mark_dirty(Books& b) noexcept {
        if (!b.dirty) {
            b.dirty = true;
            dirty_.push_back(&b);
        }
    }
    void queue_quote_image() noexcept {
        if (!listener_) return;
        force_image_ = true;
        for (const auto& b : books_) mark_dirty(*b);
    }
    void publish_quotes() noexcept {
        if (dirty_.empty() || !valid()) return;
        const auto equal = [](BestQuote a, BestQuote b) {
            return a.valid == b.valid && a.price == b.price && a.qty == b.qty;
        };
        changes_.clear();
        for (Books* b : dirty_) {
            const auto bid = b->visible.best_bid(), ask = b->visible.best_ask();
            if (force_image_ || !equal(bid, b->last_bid) || !equal(ask, b->last_ask)) {
                changes_.push_back({b->visible.locate(), bid, ask});
                b->last_bid = bid;
                b->last_ask = ask;
            }
            b->dirty = false;
        }
        dirty_.clear();
        force_image_ = false;
        if (!changes_.empty()) listener_(context_, next_, changes_);
    }
    [[noreturn]] void fail(const char* message) {
        failed_ = true;
        throw std::runtime_error(message);
    }
    // Called only with an extent-checked Mold packet.
    void observe(const Packet& p) {
        if (failed_) throw std::runtime_error("Channel requires a fresh checkpoint");
        const bool bind_session = !session_;
        if (!bind_session && p.session != *session_) fail("MoldUDP64 session changed");
        const bool end = p.count == nexus::replay::kEndSessionCount;
        if (ended_ && !(end && p.first == next_)) fail("Packet after end of session");
        if (end) {
            if (p.first < required_ || p.first < next_ || (terminal_ && *terminal_ != p.first))
                fail("End marker conflicts with channel sequence");
            terminal_ = p.first;
        }
        const auto boundary = end ? p.first : p.first + p.count;
        if (terminal_ && boundary > *terminal_) fail("Packet extends beyond end of session");
        required_ = std::max(required_, boundary);
        if (bind_session) session_ = p.session;
    }
    ChannelResult consume_packet(const Packet& p) {
        if (failed_) throw std::runtime_error("Channel requires a fresh checkpoint");
        events_.clear();
        for (std::size_t i = 0; i < p.messages.size(); ++i) {
            const auto bytes = p.messages[i];
            if (bytes.empty()) continue;
            ItchOrderEvent event;
            const auto result = parse_itch_order_event(reinterpret_cast<const char*>(bytes.data()), bytes.size(), event);
            if (result == ItchParseResult::Invalid) throw InvalidItch("Invalid ITCH at sequence " + std::to_string(p.first + i));
            if (result == ItchParseResult::Parsed && p.first <= next_ && p.first + i >= next_) {
                if (auto* books = routes_[event.locate]) events_.push_back({books, event});
            }
        }
        observe(p);
        if (p.first > next_) return ChannelResult::Gap;
        if (p.count == nexus::replay::kEndSessionCount) {
            ended_ = true;
            return ChannelResult::End;
        }
        if (p.count == 0) return p.first == next_ ? ChannelResult::Heartbeat : ChannelResult::Duplicate;
        if (p.first + p.count <= next_) return ChannelResult::Duplicate;
        if (!apply_events()) throw std::runtime_error("Invalid ITCH book transition; channel requires a fresh checkpoint");
        next_ = p.first + p.count;
        return ChannelResult::Committed;
    }

    std::vector<Books*> routes_;
    std::vector<std::unique_ptr<Books>> books_;
    std::vector<RoutedEvent> events_;
    std::vector<Books*> dirty_;
    std::vector<QuoteChange> changes_;
    QuoteListener listener_{};
    void* context_{};
    bool force_image_{};
    Packet scratch_;
    std::optional<Session> session_;
    std::uint64_t next_, required_;
    std::optional<std::uint64_t> terminal_;
    bool ended_{}, failed_{}, ingress_current_{true};
};

}  // namespace hft
