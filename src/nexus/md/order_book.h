#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <new>
#include <stdexcept>
#include <type_traits>

#include "nexus/core/platform.h"
#include "nexus/md/sparse_price_levels.h"

namespace hft {

inline constexpr std::size_t MAX_ORDERS = 1000000;

// Two nodes fit in a 64-byte cache line. Links are pool indices;
// index zero terminates a list.
struct alignas(32) Order {
    std::uint64_t id;
    std::uint32_t price;
    std::uint32_t qty;
    std::uint32_t prev_order_idx;
    std::uint32_t next_order_idx;
    bool is_buy;
    bool attributed;
    std::uint32_t attribution;
};
static_assert(sizeof(Order) == 32);
static_assert(std::is_trivially_copyable_v<Order>);
static_assert(offsetof(Order, is_buy) == 24);
static_assert(offsetof(Order, attribution) == 28);

struct BestQuote {
    bool valid{};
    std::uint32_t price{};
    std::uint64_t qty{};
};

struct DepthLevel {
    std::uint32_t price{};
    std::uint32_t orders{};
    std::uint64_t qty{};
    bool operator==(const DepthLevel&) const = default;
};

struct BookDepth {
    using Side = std::array<DepthLevel, 10>;
    Side bids{}, asks{};
    std::size_t bid_count{}, ask_count{};
    bool operator==(const BookDepth&) const = default;
};

// Single-instrument, single-threaded book with FIFO queues at each price level.
// A pool index is valid until its order is released and may then be reused;
// callers must not retain stale indices. The feed handler owns exchange ID
// uniqueness and the mapping from IDs to pool indices. Exchange ID zero is valid.
class OrderBook {
public:
    // The configured base is the lower price bound. Every higher uint32 price
    // is representable; storage is bounded by the maximum resting order count.
    explicit OrderBook(std::uint32_t base_price = 0,
                       std::uint32_t capacity = static_cast<std::uint32_t>(MAX_ORDERS - 1))
        : OrderBook(allocate_storage(capacity), base_price, capacity) {}

    ~OrderBook() { free_prefaulted(orders_); }

    OrderBook(const OrderBook&) = delete;
    OrderBook& operator=(const OrderBook&) = delete;

    // Return zero for a price below the configured floor, zero quantity, or exhausted pool.
    // A rejected order leaves the book unchanged.
    [[nodiscard]] HFT_ALWAYS_INLINE std::uint32_t add_order(
        std::uint64_t id, std::uint32_t price, std::uint32_t qty, bool is_buy) noexcept {
        return add_order(id, price, qty, is_buy, false, 0);
    }

    [[nodiscard]] HFT_ALWAYS_INLINE std::uint32_t add_order(
        std::uint64_t id, std::uint32_t price, std::uint32_t qty, bool is_buy,
        bool attributed, std::uint32_t attribution) noexcept {
        if (qty == 0 || size_ == capacity_) [[unlikely]] return 0;
        auto* level = levels_.ensure(price, is_buy);
        if (!level) [[unlikely]] return 0;

        std::uint32_t idx;
        if (free_head_ != 0) {
            // Reuse released nodes before growing the working set.
            idx = free_head_;
            free_head_ = orders_[idx].next_order_idx;
        } else {
            idx = next_free_++;
        }

        orders_[idx] = Order{id, price, qty, level->tail, 0, is_buy, attributed, attribution};
        link_tail(idx, orders_[idx], *level);
        ++size_;
        return idx;
    }

    [[nodiscard]] HFT_ALWAYS_INLINE bool remove_order(std::uint32_t idx) noexcept {
        if (!is_live(idx)) [[unlikely]] return false;
        release_order(idx, orders_[idx]);
        return true;
    }

    // Partial execution preserves FIFO priority; full execution releases the node.
    // Reject zero or excessive quantities without modifying the order.
    [[nodiscard]] HFT_ALWAYS_INLINE bool execute_order(std::uint32_t idx,
                                                      std::uint32_t qty) noexcept {
        if (!is_live(idx) || qty == 0) [[unlikely]] return false;
        Order& order = orders_[idx];
        if (qty > order.qty) [[unlikely]] return false;
        if (qty == order.qty) {
            release_order(idx, order);
        } else {
            order.qty -= qty;
            levels_.existing(order.price, order.is_buy).qty -= qty;
        }
        return true;
    }

    // Replacement loses time priority but retains the slot, side and attribution.
    [[nodiscard]] HFT_ALWAYS_INLINE bool replace_order(
        std::uint32_t idx, std::uint64_t id, std::uint32_t price, std::uint32_t qty) noexcept {
        if (!is_live(idx) || qty == 0 || price < base_price_) return false;
        auto& order = orders_[idx];
        order.id = id;
        SparsePriceLevels::Level* level;
        if (price == order.price) {
            // A pure ID change at the tail need not touch the level.
            if (!order.next_order_idx && qty == order.qty) return true;
            level = &levels_.existing(price, order.is_buy);
            if (!order.next_order_idx) {
                level->qty = level->qty - order.qty + qty;
                order.qty = qty;
                return true;
            }
            unlink_order(order, *level);
        } else {
            detach_order(order);
            // At most capacity - 1 orders remain linked, so the level pool
            // can always accommodate this already validated price.
            level = levels_.ensure(price, order.is_buy);
            order.price = price;
        }
        order.qty = qty;
        order.prev_order_idx = level->tail;
        order.next_order_idx = 0;
        link_tail(idx, order, *level);
        return true;
    }

    // The returned view remains valid until the corresponding node is modified.
    [[nodiscard]] HFT_ALWAYS_INLINE const Order* get_order(std::uint32_t idx) const noexcept {
        return is_live(idx) ? &orders_[idx] : nullptr;
    }

    [[nodiscard]] HFT_ALWAYS_INLINE std::uint32_t head(std::uint32_t price,
                                                     bool is_buy) const noexcept {
        const auto* level = levels_.find(price, is_buy);
        return level ? level->head : 0;
    }

    [[nodiscard]] HFT_ALWAYS_INLINE std::uint32_t tail(std::uint32_t price,
                                                     bool is_buy) const noexcept {
        const auto* level = levels_.find(price, is_buy);
        return level ? level->tail : 0;
    }

    [[nodiscard]] std::uint32_t size() const noexcept { return size_; }
    [[nodiscard]] std::uint32_t capacity() const noexcept { return capacity_; }
    [[nodiscard]] std::uint32_t base_price() const noexcept { return base_price_; }

    [[nodiscard]] std::uint64_t level_qty(std::uint32_t price, bool is_buy) const noexcept {
        const auto* level = levels_.find(price, is_buy);
        return level ? level->qty : 0;
    }

    [[nodiscard]] BestQuote best_bid() const noexcept { return best(true); }
    [[nodiscard]] BestQuote best_ask() const noexcept { return best(false); }

    // Count orders only on the requested levels. Keep the update path free
    // of extra counters and avoid loading the order pool for singletons.
    [[nodiscard]] BookDepth top10() const noexcept {
        BookDepth result;
        result.bid_count = fill_depth<true>(result.bids);
        result.ask_count = fill_depth<false>(result.asks);
        return result;
    }

    // Checkpoint traversal: ascending price, bid before ask, then level FIFO.
    // The caller must not mutate the book during traversal.
    template <class Visitor>
    void for_each_order(Visitor&& visitor) const {
        levels_.for_each([&](const SparsePriceLevels::Level& level) {
            for (auto idx = level.head; idx; idx = orders_[idx].next_order_idx)
                visitor(static_cast<const Order&>(orders_[idx]));
        });
    }

private:
    template<bool Buy>
    std::size_t fill_depth(BookDepth::Side& rows) const noexcept {
        std::size_t count = 0;
        levels_.for_each_best<Buy>([&](std::uint32_t price, const SparsePriceLevels::Level& level) {
            std::uint32_t orders = 1;
            for (auto idx = level.head; idx != level.tail; idx = orders_[idx].next_order_idx)
                ++orders;
            rows[count++] = {price, orders, level.qty};
            return count < rows.size();
        });
        return count;
    }

    OrderBook(std::byte* storage, std::uint32_t base_price, std::uint32_t capacity) noexcept
        : orders_(::new (storage) Order[static_cast<std::size_t>(capacity) + 1]),
          base_price_(base_price), capacity_(capacity),
          levels_(storage + (static_cast<std::size_t>(capacity) + 1) * sizeof(Order), capacity, base_price) {}

    [[nodiscard]] static std::byte* allocate_storage(std::uint32_t capacity) {
        if (capacity >= MAX_ORDERS)
            throw std::invalid_argument("OrderBook capacity exceeds the pool limit");
        const std::size_t order_count = static_cast<std::size_t>(capacity) + 1;
        const std::size_t bytes = order_count * sizeof(Order) + SparsePriceLevels::storage_bytes(capacity);
        void* const memory = bytes < kHugePage ? alloc_prefaulted<kCacheLine>(bytes) : alloc_prefaulted(bytes);
        return ::new (memory) std::byte[bytes];
    }

    [[nodiscard]] HFT_ALWAYS_INLINE bool is_live(std::uint32_t idx) const noexcept {
        // next_free_ excludes nodes that have never been allocated.
        return idx != 0 && idx < next_free_ && orders_[idx].qty != 0;
    }

    HFT_ALWAYS_INLINE void link_tail(std::uint32_t idx, const Order& order,
                                     SparsePriceLevels::Level& level) noexcept {
        if (level.tail != 0) {
            orders_[level.tail].next_order_idx = idx;
        } else {
            level.head = idx;
            levels_.mark(order.price, order.is_buy);
        }
        level.tail = idx;
        level.qty += order.qty;
    }

    HFT_ALWAYS_INLINE void unlink_order(const Order& order, SparsePriceLevels::Level& level) noexcept {
        if (order.prev_order_idx != 0)
            orders_[order.prev_order_idx].next_order_idx = order.next_order_idx;
        else
            level.head = order.next_order_idx;
        if (order.next_order_idx != 0)
            orders_[order.next_order_idx].prev_order_idx = order.prev_order_idx;
        else
            level.tail = order.prev_order_idx;

        level.qty -= order.qty;
    }

    HFT_ALWAYS_INLINE void detach_order(const Order& order) noexcept {
        // Drop a singleton directly instead of looking up its level twice.
        if (!order.prev_order_idx && !order.next_order_idx)
            levels_.erase(order.price, order.is_buy);
        else
            unlink_order(order, levels_.existing(order.price, order.is_buy));
    }

    HFT_ALWAYS_INLINE void release_order(std::uint32_t idx, Order& order) noexcept {
        detach_order(order);
        order.qty = 0;
        order.prev_order_idx = 0;
        order.next_order_idx = free_head_;
        free_head_ = idx;
        --size_;
    }

    [[nodiscard]] BestQuote best(bool is_buy) const noexcept {
        std::uint32_t price;
        const auto* level = levels_.best(is_buy, price);
        return level ? BestQuote{true, price, level->qty} : BestQuote{};
    }

    alignas(kCacheLine) Order* const orders_;
    const std::uint32_t base_price_;
    const std::uint32_t capacity_;
    std::uint32_t next_free_{1};
    std::uint32_t free_head_{0};
    std::uint32_t size_{0};
    SparsePriceLevels levels_;
};

}  // namespace hft
