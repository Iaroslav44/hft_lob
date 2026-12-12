#pragma once

#include <algorithm>
#include <cstdint>
#include <functional>
#include <span>
#include <stdexcept>
#include <vector>

#include "nexus/hw/fpga_completion.h"
#include "nexus/hw/fpga_event.h"
#include "nexus/md/channel_books.h"

namespace nexus::hw {

// One CPU consumer owns this Add-only source and the book while applying a
// completed packet. The driver must make the completion and all records visible
// before calling consume(). A new instance starts at a trusted book checkpoint.
class FpgaBookSource {
public:
    FpgaBookSource(hft::FeedBook& book, const FpgaSession& session,
                   std::uint64_t next_sequence, std::size_t max_records)
        : book_(book), decoded_(max_records), ids_(max_records) {
        tracker_.arm(session, next_sequence);
    }

    FpgaBookSource(const FpgaBookSource&) = delete;
    FpgaBookSource& operator=(const FpgaBookSource&) = delete;

    [[nodiscard]] bool ready() const noexcept { return tracker_.ready(); }
    [[nodiscard]] std::uint64_t next_sequence() const noexcept { return tracker_.next_sequence(); }

    // The caller must first restore this book and discard DMA work from the old epoch.
    [[nodiscard]] bool rearm(const FpgaSession& session, std::uint64_t next_sequence) noexcept {
        tracker_.arm(session, next_sequence);
        return tracker_.ready();
    }

    [[nodiscard]] bool consume(std::span<const std::uint8_t> completion,
                               std::span<const std::uint8_t> records) noexcept {
        FpgaPacketCompletion descriptor{};
        if (!ready() || !decode_fpga_packet_completion(completion.data(), completion.size(), descriptor) ||
            records.size() % kFpgaAddOrderBytes != 0)
            return reject();
        const auto count = records.size() / kFpgaAddOrderBytes;
        if (count > decoded_.size() || !tracker_.validate(descriptor, count)) return reject();

        // Validate the entire DMA batch before making any update visible. Scratch
        // space is bounded when the queue is opened, including the duplicate check.
        std::size_t selected = 0;
        for (std::size_t i = 0; i < count; ++i) {
            hft::MdAddOrder order{};
            if (!decode_fpga_add_order(records.data() + i * kFpgaAddOrderBytes,
                                       kFpgaAddOrderBytes, order))
                return reject();
            if (order.locate != book_.locate()) continue;
            if (order.price < book_.base_price() || book_.contains_id(order.order_id))
                return reject();
            decoded_[selected] = order;
            ids_[selected++] = order.order_id;
        }
        if (selected > book_.capacity() - book_.size()) return reject();
        // Strictly increasing references are already unique. Sort only the
        // scratch IDs on an inversion, preserving arrival order in decoded_.
        const auto last = ids_.begin() + selected;
        if (std::adjacent_find(ids_.begin(), last, std::greater_equal<>{}) != last) {
            std::sort(ids_.begin(), last);
            if (std::adjacent_find(ids_.begin(), last) != last) return reject();
        }
        for (std::size_t i = 0; i < selected; ++i) {
            // Capacity, uniqueness, fields and price range are already checked.
            if (book_.apply_add(decoded_[i]) != hft::IngestResult::Applied)
                return reject();
        }
        return tracker_.commit(descriptor, count);
    }

private:
    bool reject() noexcept {
        tracker_.reset();
        return false;
    }

    hft::FeedBook& book_;
    FpgaCompletionTracker tracker_;
    std::vector<hft::MdAddOrder> decoded_;
    std::vector<std::uint64_t> ids_;
};

// A single consumer owns this queue and the channel. After a rejected packet,
// restore every subscribed book at the same checkpoint and open a fresh queue.
class FpgaLifecycleChannelSource {
public:
    FpgaLifecycleChannelSource(hft::ChannelBooks& channel, const FpgaSession& session,
                               std::size_t max_records)
        : channel_(channel), max_records_(std::min(max_records, channel.events_.size())) {
        if (channel.failed_ || !channel.ingress_current_ ||
            (channel.session_ && (*channel.session_ != session || !channel.valid())))
            throw std::invalid_argument("Expected a current checkpoint for the configured FPGA session");
        channel_.session_ = session;
        channel_.set_fpga_fresh(false);
    }
    FpgaLifecycleChannelSource(const FpgaLifecycleChannelSource&) = delete;
    FpgaLifecycleChannelSource& operator=(const FpgaLifecycleChannelSource&) = delete;

    [[nodiscard]] bool ready() const noexcept { return ready_; }
    [[nodiscard]] std::uint64_t next_sequence() const noexcept { return channel_.next_sequence(); }

    // A terminal device, DMA or session fault requires a fresh checkpoint.
    void invalidate() noexcept {
        ready_ = false;
        channel_.invalidate();
    }

    // The driver delivers same-generation status in order with DMA completions.
    // A held channel can continue committing coherent prefixes without publishing BBO.
    [[nodiscard]] bool set_caught_up(std::uint64_t observed_next_sequence, bool caught_up) noexcept {
        if (!ready_ || observed_next_sequence != channel_.next_sequence()) return reject();
        channel_.set_fpga_fresh(caught_up);
        return true;
    }

    [[nodiscard]] bool consume(std::span<const std::uint8_t> completion,
                               std::span<const std::uint8_t> records,
                               bool caught_up_at_completion) noexcept {
        FpgaPacketCompletion descriptor{};
        const auto count = records.size() / kFpgaLifecycleBytes;
        if (!ready_ || records.size() % kFpgaLifecycleBytes || count > max_records_ ||
            !decode_fpga_packet_completion(completion.data(), completion.size(), descriptor) ||
            descriptor.record_count != count || descriptor.first_sequence != channel_.next_sequence() ||
            channel_.session_ != descriptor.session)
            return reject();

        channel_.event_count_ = 0;
        std::uint16_t previous{};
        for (std::size_t i = 0; i < count; ++i) {
            FpgaLifecycleEvent decoded{};
            if (!decode_fpga_lifecycle(records.data() + i * kFpgaLifecycleBytes, kFpgaLifecycleBytes, decoded) ||
                decoded.message_offset >= descriptor.message_count || (i && decoded.message_offset <= previous))
                return reject();
            previous = decoded.message_offset;
            channel_.route_event(decoded.order);
        }
        if (!channel_.commit_normalized(descriptor.next_sequence, caught_up_at_completion)) return reject();
        return true;
    }

private:
    bool reject() noexcept {
        invalidate();
        return false;
    }

    hft::ChannelBooks& channel_;
    const std::size_t max_records_;
    bool ready_{true};
};

}  // namespace nexus::hw
