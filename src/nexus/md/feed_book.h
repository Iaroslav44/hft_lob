#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include "nexus/core/flat_hash_map.h"
#include "nexus/md/itch_parser.h"
#include "nexus/md/order_book.h"

namespace hft {

enum class IngestResult : std::uint8_t { Applied, Skipped, Invalid };

// Logical checkpoint fields. Serialize each field explicitly, never struct padding.
struct RestingOrder {
    std::uint64_t order_id{};
    std::uint32_t price{};
    std::uint32_t qty{};
    std::uint8_t is_buy{};
    std::uint8_t attributed{};
    std::uint32_t attribution{};
    bool operator==(const RestingOrder&) const = default;
};

// One owner and one locate code per book. The caller supplies a gap-free stream
// and changes trading-day/session state explicitly; this class does not repair gaps.
class FeedBook {
    struct Storage {
        OrderBook book;
        nexus::core::FlatOrderMap ids;
        Storage(std::uint32_t base, std::uint32_t capacity) : book(base, capacity), ids(capacity) {}
    };

    std::unique_ptr<Storage> storage_;
    std::uint16_t locate_;

public:
    explicit FeedBook(std::uint16_t locate, std::uint32_t base_price = 0,
                      std::uint32_t capacity = static_cast<std::uint32_t>(MAX_ORDERS - 1))
        : storage_(std::make_unique<Storage>(base_price, capacity)), locate_(locate) {}

    FeedBook(const FeedBook&) = delete;
    FeedBook& operator=(const FeedBook&) = delete;

    [[nodiscard]] std::uint16_t locate() const noexcept { return locate_; }
    [[nodiscard]] std::uint32_t base_price() const noexcept { return storage_->book.base_price(); }
    [[nodiscard]] std::uint32_t capacity() const noexcept { return storage_->book.capacity(); }
    [[nodiscard]] std::uint32_t size() const noexcept { return storage_->book.size(); }
    [[nodiscard]] bool contains_id(std::uint64_t id) const noexcept { return storage_->ids.get(id) != 0; }
    [[nodiscard]] BestQuote best_bid() const noexcept { return storage_->book.best_bid(); }
    [[nodiscard]] BestQuote best_ask() const noexcept { return storage_->book.best_ask(); }

    // The view expires on any mutation or checkpoint import.
    [[nodiscard]] const Order* find_order(std::uint64_t id) const noexcept {
        return storage_->book.get_order(storage_->ids.get(id));
    }

    [[nodiscard]] IngestResult apply_add(const MdAddOrder& message) noexcept {
        return add(message, false, 0);
    }

    // Each rejected message leaves all order, FIFO, ID-map and quote state intact.
    // Non-lifecycle messages and valid messages for another locate are skipped.
    [[nodiscard]] IngestResult ingest(const char* data, std::size_t bytes) noexcept {
        ItchOrderEvent event;
        const auto parsed = parse_itch_order_event(data, bytes, event);
        if (parsed == ItchParseResult::Invalid) return IngestResult::Invalid;
        if (parsed == ItchParseResult::Skipped) return IngestResult::Skipped;
        return apply_parsed(event);
    }

private:
    friend class ChannelBooks;
    [[nodiscard]] IngestResult apply_parsed(const ItchOrderEvent& event) noexcept {
        if (event.locate != locate_) return IngestResult::Skipped;

        if (event.type == 'A' || event.type == 'F') {
            const MdAddOrder message{event.order_id, event.ts_ns, event.price, event.qty,
                                     event.locate, event.is_buy};
            return add(message, event.attributed, event.attribution);
        }

        const auto slot = storage_->ids.get(event.order_id);
        const Order* const order = storage_->book.get_order(slot);
        if (order == nullptr) return IngestResult::Invalid;
        if (event.type == 'D') {
            (void)storage_->book.remove_order(slot);
            storage_->ids.erase(event.order_id);
            return IngestResult::Applied;
        }
        if (event.type == 'U') {
            if (!valid_price(event.price) || contains_id(event.replacement_id))
                return IngestResult::Invalid;
            // Reusing this live slot makes replacement possible even at capacity.
            // The ID table admits at least capacity() keys, so reinsertion cannot fail.
            if (!storage_->book.replace_order(slot, event.replacement_id, event.price, event.qty))
                return IngestResult::Invalid;
            storage_->ids.erase(event.order_id);
            (void)storage_->ids.try_insert(event.replacement_id, slot);
            return IngestResult::Applied;
        }

        if (event.qty > order->qty) return IngestResult::Invalid;
        const bool exhausted = event.qty == order->qty;
        (void)storage_->book.execute_order(slot, event.qty);
        if (exhausted) storage_->ids.erase(event.order_id);
        return IngestResult::Applied;
    }

public:
    // Checkpoints allocate outside ingestion. Canonical order is ascending price,
    // bids before asks at equal prices, followed by each level's FIFO order.
    [[nodiscard]] std::vector<RestingOrder> export_orders() const {
        std::vector<RestingOrder> result;
        result.reserve(size());
        storage_->book.for_each_order([&](const Order& order) {
            result.push_back({order.id, order.price, order.qty,
                              static_cast<std::uint8_t>(order.is_buy),
                              static_cast<std::uint8_t>(order.attributed), order.attribution});
        });
        return result;
    }

    // Invalid snapshots leave the book unchanged. Allocation failure may throw;
    // only a completely validated staging book is installed.
    [[nodiscard]] bool import_orders(std::span<const RestingOrder> orders) {
        if (orders.size() > capacity()) return false;
        FeedBook staged(locate_, base_price(), capacity());
        const RestingOrder* previous = nullptr;
        for (const RestingOrder& order : orders) {
            if (order.is_buy > 1 || order.attributed > 1 ||
                (order.attributed == 0 && order.attribution != 0)) return false;
            if (previous != nullptr &&
                (order.price < previous->price ||
                 (order.price == previous->price && order.is_buy > previous->is_buy))) return false;
            const MdAddOrder message{order.order_id, 0, order.price, order.qty, locate_, order.is_buy};
            if (staged.add(message, order.attributed != 0, order.attribution) != IngestResult::Applied)
                return false;
            previous = &order;
        }
        storage_.swap(staged.storage_);
        return true;
    }

private:
    [[nodiscard]] bool valid_price(std::uint32_t price) const noexcept {
        return price >= base_price();
    }

    [[nodiscard]] IngestResult add(const MdAddOrder& message, bool attributed,
                                    std::uint32_t attribution) noexcept {
        if (message.locate != locate_) return IngestResult::Skipped;
        if (message.qty == 0 || message.is_buy > 1 || (message.ts_ns >> 48) != 0 ||
            !valid_price(message.price) || contains_id(message.order_id) || size() == capacity())
            return IngestResult::Invalid;
        const auto slot = storage_->book.add_order(message.order_id, message.price, message.qty,
                                                   message.is_buy != 0, attributed, attribution);
        // Both capacities and uniqueness were checked before either structure changed.
        (void)storage_->ids.try_insert(message.order_id, slot);
        return IngestResult::Applied;
    }
};

}  // namespace hft
