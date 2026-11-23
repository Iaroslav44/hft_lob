#pragma once

#include <algorithm>
#include <cstdint>
#include <span>
#include <vector>

#include "nexus/hw/fpga_completion.h"
#include "nexus/hw/fpga_event.h"
#include "nexus/md/feed_book.h"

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
            if (std::uint64_t{order.price} - book_.base_price() >= hft::MAX_PRICE_LEVELS ||
                book_.contains_id(order.order_id))
                return reject();
            decoded_[selected] = order;
            ids_[selected++] = order.order_id;
        }
        if (selected > book_.capacity() - book_.size()) return reject();
        const auto last = ids_.begin() + selected;
        std::sort(ids_.begin(), last);
        if (std::adjacent_find(ids_.begin(), last) != last) return reject();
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

}  // namespace nexus::hw
