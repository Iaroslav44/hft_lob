#pragma once

#include <chrono>

#include "nexus/md/channel_books.h"

namespace hft {

enum class FeedLine { A, B, Repair };

struct DualFeedStats {
    std::uint64_t datagrams[3]{};
    std::uint64_t duplicates{}, rejected{}, gaps{}, healed{}, healed_with_alternate{};
    std::uint64_t max_stale_ns{};
    std::size_t peak_pending{};
};

struct MoldRequest {
    nexus::replay::Session session;
    std::uint64_t first;
    std::uint16_t count;
};

// Both lines carry one logical session. Reassembly holds whole validated UDP
// datagrams; overlapping packet ranges are trimmed at the shared message cursor.
class DualFeed {
public:
    using Clock = std::chrono::steady_clock;
    using Time = Clock::time_point;

    DualFeed(ChannelBooks& channel, std::size_t window, Clock::duration wait)
        : channel_(channel), packet_(channel.scratch_), wait_(wait) {
        if (!window || window > 1024 || wait <= Clock::duration::zero())
            throw std::invalid_argument("Invalid feed recovery window");
        pending_.resize(window);
        for (auto& slot : pending_) slot.bytes.reserve(nexus::replay::kMaxDatagramBytes);
    }
    [[nodiscard]] const DualFeedStats& stats() const noexcept { return stats_; }
    [[nodiscard]] bool waiting() const noexcept { return gap_since_.has_value(); }
    [[nodiscard]] bool expired(Time now) const noexcept { return waiting() && now >= deadline_; }
    [[nodiscard]] bool valid() const noexcept { return channel_.valid(); }
    [[nodiscard]] std::optional<Time> deadline() const noexcept {
        if (gap_since_) return deadline_;
        return std::nullopt;
    }
    void wait_for_reply(Time until) noexcept { deadline_ = until; }
    void defer_publication() noexcept { automatic_publication_ = false; }
    void publish_if_current() noexcept {
        if (valid()) channel_.publish_quotes();
    }
    [[nodiscard]] bool unknown_loss() const noexcept { return unknown_loss_; }
    [[nodiscard]] const std::optional<nexus::replay::Session>& session() const noexcept { return channel_.session_; }
    [[nodiscard]] std::uint64_t next_sequence() const noexcept { return channel_.next_; }
    void hold_for_checkpoint() noexcept { hold_ = true; }
    [[nodiscard]] std::optional<MoldRequest> missing_range() const noexcept {
        const auto first = channel_.next_sequence();
        if (!waiting() || !channel_.session_ || first >= channel_.required_) return std::nullopt;
        auto until = channel_.required_;
        for (const auto& slot : pending_)
            if (!slot.bytes.empty() && slot.first > first) until = std::min(until, slot.first);
        return MoldRequest{*channel_.session_, first,
                           static_cast<std::uint16_t>(std::min<std::uint64_t>(65535, until - first))};
    }
    // Swap the configured books with an authoritative active checkpoint. The
    // caller takes back the stale prefix; all observed future evidence stays here.
    void restore(ChannelBooks& replacement, Time now, bool fresh_after_loss = false) {
        if (!waiting() || (unknown_loss_ && !fresh_after_loss) || !replacement.valid() || !replacement.session_ ||
            (channel_.session_ && replacement.session_ != channel_.session_) ||
            replacement.next_ < channel_.next_ ||
            (channel_.terminal_ && replacement.next_ > *channel_.terminal_))
            throw std::runtime_error("Recovery checkpoint is stale or incompatible with this session");
        if (replacement.books_.size() != channel_.books_.size())
            throw std::runtime_error("Recovery checkpoint subscription count differs");
        for (const auto& entry : channel_.books_) {
            const auto& existing = entry->visible;
            const auto* other = replacement.routes_[existing.locate()];
            if (!other || other->visible.capacity() != existing.capacity() ||
                other->visible.base_price() != existing.base_price())
                throw std::runtime_error("Recovery checkpoint subscription differs");
        }
        replacement.required_ = std::max(replacement.required_, channel_.required_);
        replacement.terminal_ = channel_.terminal_;
        replacement.ingress_current_ = false;
        replacement.inherit_quote_listener(channel_);
        std::swap(channel_, replacement);
        channel_.queue_quote_image();
        unknown_loss_ = hold_ = false;
        repair_used_ = true;
        drain();
        finish_gap(now);
    }
    void require_complete() {
        if (waiting()) channel_.fail("Unresolved feed gap; restore a trusted checkpoint");
    }
    void note_receive_loss(FeedLine line, Time now) {
        unknown_loss_ = true;
        ++loss_generation_;
        begin_gap(line, now);
    }
    [[nodiscard]] std::uint64_t loss_generation() const noexcept { return loss_generation_; }

    bool push(FeedLine line, std::span<const std::uint8_t> bytes, Time now) {
        if (line != FeedLine::Repair && expired(now)) require_complete();
        ++stats_.datagrams[static_cast<std::size_t>(line)];
        if (line == FeedLine::Repair && waiting()) repair_used_ = true;
        try {
            nexus::replay::parse_packet(bytes, packet_);
        } catch (const std::runtime_error&) {
            ++stats_.rejected;
            if (line != FeedLine::Repair) note_receive_loss(line, now);
            return false;
        }
        const auto before = channel_.next_sequence();
        if (hold_) {
            // The provider is preparing a snapshot at a cursor we do not know
            // yet. Retain live ranges from the request until the snapshot swap.
            channel_.observe(packet_);
            for (const auto msg : packet_.messages) {
                ItchOrderEvent event;
                if (!msg.empty() && parse_itch_order_event(reinterpret_cast<const char*>(msg.data()), msg.size(), event)
                                        == ItchParseResult::Invalid) {
                    ++stats_.rejected;
                    return false;
                }
            }
            if (packet_.count == nexus::replay::kEndSessionCount ||
                (packet_.count != 0 && packet_.first + packet_.count > before))
                retain(bytes);
            return true;
        }
        ChannelResult result;
        try {
            result = channel_.consume_packet(packet_);
        } catch (const InvalidItch&) {
            ++stats_.rejected;
            // Framing is intact: another copy must cover the damaged sequence
            // range before quotes become usable. Older copies cannot open a gap.
            channel_.observe(packet_);
            if (packet_.first + packet_.count > before) begin_gap(line, now);
            return false;
        }
        if (result == ChannelResult::Gap) {
            begin_gap(line, now);
            // observe() has already recorded the heartbeat frontier. Only
            // payload and an end marker need to be replayed after the gap.
            if (packet_.count != 0) retain(bytes);
            return true;
        }
        if (result == ChannelResult::Duplicate) ++stats_.duplicates;
        // An old redundant heartbeat cannot bound a discarded datagram with
        // unknown extent. The session end gives a definitive upper bound.
        if (result == ChannelResult::End) unknown_loss_ = false;
        if (waiting() && result == ChannelResult::Committed && line != gap_line_ && line != FeedLine::Repair)
            alternate_ = true;
        if (waiting()) {
            drain();
            finish_gap(now);
        } else if (automatic_publication_ && result == ChannelResult::Committed) channel_.publish_quotes();
        return true;
    }

private:
    void finish_gap(Time now) {
        if (!unknown_loss_ && pending_count_ == 0 && channel_.next_sequence() >= channel_.required_) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(now - *gap_since_).count();
            stats_.max_stale_ns = std::max(stats_.max_stale_ns, static_cast<std::uint64_t>(elapsed));
            ++stats_.healed;
            if (alternate_ && !repair_used_) ++stats_.healed_with_alternate;
            gap_since_.reset();
            channel_.ingress_current_ = true;
            if (automatic_publication_) channel_.publish_quotes();
        }
    }

    struct Pending {
        std::uint64_t first{};
        bool end_marker{};
        std::vector<std::uint8_t> bytes;
    };
    void begin_gap(FeedLine line, Time now) {
        if (gap_since_) return;
        channel_.ingress_current_ = false;
        gap_since_ = now;
        deadline_ = now + wait_;
        gap_line_ = line;
        alternate_ = false;
        repair_used_ = false;
        ++stats_.gaps;
    }
    void retain(std::span<const std::uint8_t> bytes) {
        Pending* free = nullptr;
        for (auto& entry : pending_) {
            if (entry.bytes.empty()) { if (!free) free = &entry; }
            else if (entry.first == packet_.first && std::ranges::equal(bytes, entry.bytes)) {
                ++stats_.duplicates;
                return;
            }
        }
        if (!free) channel_.fail("Redundant feed window exhausted; restore a trusted checkpoint");
        free->first = packet_.first;
        free->end_marker = packet_.count == nexus::replay::kEndSessionCount;
        free->bytes.assign(bytes.begin(), bytes.end());
        stats_.peak_pending = std::max(stats_.peak_pending, ++pending_count_);
    }
    void drain() {
        while (pending_count_) {
            Pending* selected = nullptr;
            for (auto& slot : pending_) {
                if (!slot.bytes.empty() && slot.first <= channel_.next_sequence() &&
                    (!selected || slot.first < selected->first ||
                     (slot.first == selected->first && selected->end_marker && !slot.end_marker)))
                    selected = &slot;
            }
            if (!selected) return;
            nexus::replay::parse_packet(selected->bytes, packet_);
            const auto result = channel_.consume_packet(packet_);
            if (result == ChannelResult::Duplicate) ++stats_.duplicates;
            if (result == ChannelResult::End) unknown_loss_ = false;
            selected->bytes.clear();
            --pending_count_;
        }
    }

    ChannelBooks& channel_;
    std::vector<Pending> pending_;
    // The channel owns its single-writer decode scratch across checkpoint swaps.
    nexus::replay::Packet& packet_;
    Clock::duration wait_;
    std::optional<Time> gap_since_;
    Time deadline_{};
    FeedLine gap_line_{FeedLine::A};
    bool alternate_{}, repair_used_{}, unknown_loss_{}, hold_{}, automatic_publication_{true};
    std::size_t pending_count_{};
    std::uint64_t loss_generation_{};
    DualFeedStats stats_;
};

}  // namespace hft
