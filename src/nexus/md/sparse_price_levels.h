#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>

#include "nexus/core/platform.h"

namespace hft {

// Near ticks use direct levels. Outside the band, eight consecutive ticks
// share a page and a path-compressed trie tests at most 29 key bits per lookup.
class SparsePriceLevels {
public:
    struct Level {
        std::uint32_t head;
        std::uint32_t tail;
        std::uint64_t qty;
    };

private:
    static constexpr unsigned page_bits = 3;
    static constexpr unsigned page_size = 1U << page_bits;
    static constexpr std::uint32_t branch_tag = 1U << 31;
    struct Page {
        std::uint32_t key;
        std::uint32_t occupied;
        std::uint32_t levels[page_size];
    };
    struct Branch {
        std::uint32_t mask;
        std::uint32_t child[2];
    };

    // One resting order can occupy at most one level and one page. A binary
    // trie with P leaves contains P-1 forks. Order capacity therefore bounds
    // each pool, including a replace operation on a full book.
    template<class T>
    class Pool {
        union Slot { T value; std::uint32_t next; };
        Slot* slots_;
        std::uint32_t unused_{1}, free_{};
    public:
        static std::size_t bytes(std::size_t capacity) noexcept {
            return (capacity + 1) * sizeof(Slot);
        }
        Pool(void* memory, std::size_t capacity) noexcept
            : slots_(::new (memory) Slot[capacity + 1]) {}
        std::uint32_t acquire() noexcept {
            const auto id = free_ ? free_ : unused_++;
            if (free_) free_ = slots_[id].next;
            ::new (static_cast<void*>(&slots_[id].value)) T{};
            return id;
        }
        void release(std::uint32_t id) noexcept {
            slots_[id].next = free_;
            free_ = id;
        }
        T& operator[](std::uint32_t id) noexcept { return slots_[id].value; }
        const T& operator[](std::uint32_t id) const noexcept { return slots_[id].value; }
    };

    // Dense ticks use two bitmap levels. Opening or closing a level inside
    // the band never allocates or recycles a sparse page.
    static constexpr unsigned max_dense_ticks = 512;
    Level* dense_;
    unsigned dense_ticks_;
    const std::uint32_t floor_;
    static constexpr std::uint64_t unbound = std::uint64_t{1} << 32;
    std::uint64_t dense_base_{unbound};
    std::uint64_t occupied_ticks_[2][max_dense_ticks / 64]{};
    unsigned occupied_words_[2]{};
    unsigned best_dense_[2]{};
    Pool<Level> levels_;
    Pool<Page> pages_;
    Pool<Branch> branches_;
    std::uint32_t roots_[2]{}, best_[2]{};

    static unsigned dense_ticks(std::uint32_t capacity) noexcept {
        return std::min(max_dense_ticks, capacity);
    }
    HFT_ALWAYS_INLINE Level* dense_level(std::uint32_t price, bool buy) const noexcept {
        const auto offset = std::uint64_t{price} - dense_base_;
        return offset < dense_ticks_ ? &dense_[offset * 2 + !buy] : nullptr;
    }

    std::uint32_t leaf(std::uint32_t link, std::uint32_t key) const noexcept {
        while (link & branch_tag) {
            const auto& b = branches_[link ^ branch_tag];
            link = b.child[(key & b.mask) != 0];
        }
        return link;
    }

    std::uint32_t insert_page(unsigned side, std::uint32_t key, std::uint32_t neighbour) noexcept {
        const auto page = pages_.acquire();
        pages_[page].key = key;
        auto* link = &roots_[side];
        if (neighbour) {
            // Split above the first branch less significant than the highest
            // differing key bit; all leaves below it share the opposite bit.
            const auto mask = std::bit_floor(key ^ pages_[neighbour].key);
            while (*link & branch_tag) {
                auto& b = branches_[*link ^ branch_tag];
                if (b.mask < mask) break;
                link = &b.child[(key & b.mask) != 0];
            }
            const auto id = branches_.acquire();
            auto& fork = branches_[id];
            fork.mask = mask;
            const bool right = (key & mask) != 0;
            fork.child[right] = page;
            fork.child[!right] = *link;
            *link = id | branch_tag;
        } else {
            *link = page;
        }
        if (!best_[side] || (side == 0 ? key > pages_[best_[side]].key : key < pages_[best_[side]].key))
            best_[side] = page;
        return page;
    }

    void remove_page(unsigned side, std::uint32_t page) noexcept {
        const auto key = pages_[page].key;
        auto* link = &roots_[side];
        if (*link == page) {
            *link = 0;
        } else {
            for (;;) {
                const auto id = *link ^ branch_tag;
                auto& fork = branches_[id];
                const bool right = (key & fork.mask) != 0;
                if (fork.child[right] == page) {
                    *link = fork.child[!right];
                    branches_.release(id);
                    break;
                }
                link = &fork.child[right];
            }
        }
        if (best_[side] == page)
            best_[side] = leaf(roots_[side], side == 0 ? ~std::uint32_t{0} : 0U);
        pages_.release(page);
    }

    // Ordered traversal needs at most one deferred subtree per price bit.
    template<bool Descending = false>
    class Cursor {
        const SparsePriceLevels& tree_;
        std::uint32_t deferred_[32 - page_bits];
        unsigned depth_{};
        void descend(std::uint32_t link) noexcept {
            while (link & branch_tag) {
                const auto& b = tree_.branches_[link ^ branch_tag];
                deferred_[depth_++] = b.child[!Descending];
                link = b.child[Descending];
            }
            page = link;
        }
    public:
        std::uint32_t page;
        Cursor(const SparsePriceLevels& tree, unsigned side) noexcept : tree_(tree) {
            descend(tree.roots_[side]);
        }
        std::uint32_t key() const noexcept {
            return page ? tree_.pages_[page].key : std::numeric_limits<std::uint32_t>::max();
        }
        void advance() noexcept { descend(depth_ ? deferred_[--depth_] : 0U); }
    };

    std::uint32_t ensure_sparse(std::uint32_t price, unsigned side) noexcept {
        const auto key = price >> page_bits;
        auto page = leaf(roots_[side], key);
        if (!page || pages_[page].key != key) page = insert_page(side, key, page);
        auto& p = pages_[page];
        const auto offset = price % page_size;
        if (!p.levels[offset]) {
            p.levels[offset] = levels_.acquire();
            p.occupied |= 1U << offset;
        }
        return p.levels[offset];
    }

    [[gnu::noinline]] Level* outside_band(std::uint32_t price, bool buy) noexcept {
        if (price < floor_) return nullptr;
        if (dense_base_ == unbound) {
            const auto margin = dense_ticks_ / 4;
            dense_base_ = std::max(floor_, price > margin ? price - margin : 0U);
        }
        if (auto* slot = dense_level(price, buy)) return slot;
        return &levels_[ensure_sparse(price, !buy)];
    }

public:
    static std::size_t storage_bytes(std::uint32_t capacity) noexcept {
        return 2 * dense_ticks(capacity) * sizeof(Level) + Pool<Level>::bytes(capacity)
             + Pool<Page>::bytes(capacity) + Pool<Branch>::bytes(capacity);
    }
    SparsePriceLevels(std::byte* storage, std::uint32_t capacity, std::uint32_t floor) noexcept
        : dense_(::new (storage) Level[2 * dense_ticks(capacity)]{}), dense_ticks_(dense_ticks(capacity)),
          floor_(floor),
          levels_(storage + 2 * dense_ticks(capacity) * sizeof(Level), capacity),
          pages_(storage + 2 * dense_ticks(capacity) * sizeof(Level) + Pool<Level>::bytes(capacity), capacity),
          branches_(storage + 2 * dense_ticks(capacity) * sizeof(Level) + Pool<Level>::bytes(capacity)
                    + Pool<Page>::bytes(capacity), capacity) {}

    HFT_ALWAYS_INLINE Level* ensure(std::uint32_t price, bool buy) noexcept {
        if (auto* slot = dense_level(price, buy)) return slot;
        return outside_band(price, buy);
    }
    void mark(std::uint32_t price, bool buy) noexcept {
        const auto tick = std::uint64_t{price} - dense_base_;
        if (tick < dense_ticks_) {
            const unsigned side = !buy;
            if (!occupied_words_[side] || (buy ? tick > best_dense_[side] : tick < best_dense_[side]))
                best_dense_[side] = static_cast<unsigned>(tick);
            occupied_ticks_[side][tick / 64] |= std::uint64_t{1} << (tick % 64);
            occupied_words_[side] |= 1U << (tick / 64);
        }
    }

    const Level* find(std::uint32_t price, bool buy) const noexcept {
        if (const auto* slot = dense_level(price, buy)) return slot->head ? slot : nullptr;
        const auto key = price >> page_bits;
        const auto page = leaf(roots_[!buy], key);
        if (!page || pages_[page].key != key) return nullptr;
        const auto id = pages_[page].levels[price % page_size];
        return id ? &levels_[id] : nullptr;
    }
    // Callers hold a live order, so the level and its page are present.
    Level& existing(std::uint32_t price, bool buy) noexcept {
        if (auto* slot = dense_level(price, buy)) return *slot;
        const auto page = leaf(roots_[!buy], price >> page_bits);
        return levels_[pages_[page].levels[price % page_size]];
    }
    void erase(std::uint32_t price, bool buy) noexcept {
        const unsigned side = !buy;
        const auto tick = std::uint64_t{price} - dense_base_;
        if (tick < dense_ticks_) {
            dense_[tick * 2 + side] = {};
            auto& bits = occupied_ticks_[side][tick / 64];
            bits &= ~(std::uint64_t{1} << (tick % 64));
            if (!bits) occupied_words_[side] &= ~(1U << (tick / 64));
            const auto words = occupied_words_[side];
            if (words && tick == best_dense_[side]) {
                const auto word = buy ? std::bit_width(words) - 1U : std::countr_zero(words);
                const auto live = occupied_ticks_[side][word];
                const auto bit = buy ? std::bit_width(live) - 1U : std::countr_zero(live);
                best_dense_[side] = static_cast<unsigned>(word * 64 + bit);
            }
            return;
        }
        const auto page = leaf(roots_[side], price >> page_bits);
        auto& p = pages_[page];
        const auto offset = price % page_size;
        levels_.release(p.levels[offset]);
        p.levels[offset] = 0;
        p.occupied &= ~(1U << offset);
        if (!p.occupied) remove_page(side, page);
    }

    const Level* best(bool buy, std::uint32_t& price) const noexcept {
        const unsigned side = !buy;
        const auto words = occupied_words_[side];
        if (const auto page = best_[side]) {
            const auto& p = pages_[page];
            const auto offset = buy ? std::bit_width(p.occupied) - 1U : std::countr_zero(p.occupied);
            price = (p.key << page_bits) | offset;
            // Every sparse tick lies strictly outside the contiguous dense band.
            if (!words || (buy ? price >= dense_base_ : price < dense_base_))
                return &levels_[p.levels[offset]];
        }
        if (!words) return nullptr;
        const auto tick = best_dense_[side];
        price = static_cast<std::uint32_t>(dense_base_ + tick);
        return &dense_[tick * 2 + side];
    }

    // The visitor returns false once it has enough levels on this side.
    template<bool Buy, class Visitor>
    void for_each_best(Visitor&& visit) const {
        constexpr unsigned side = !Buy;
        auto words = occupied_words_[side];
        const auto visit_dense = [&] {
            const Level* levels = dense_;
            while (words) {
                const auto word = take_bit<Buy>(words);
                auto ticks = occupied_ticks_[side][word];
                while (ticks) {
                    const auto tick = word * 64 + take_bit<Buy>(ticks);
                    if (!visit(static_cast<std::uint32_t>(dense_base_ + tick),
                               levels[2 * tick + side])) return false;
                }
            }
            return true;
        };

        // Drain the contiguous band once, between the two sparse ranges.
        for (Cursor<Buy> cursor(*this, side); cursor.page; cursor.advance()) {
            const auto& page = pages_[cursor.page];
            auto offsets = page.occupied;
            while (offsets) {
                const auto offset = take_bit<Buy>(offsets);
                const auto price = (page.key << page_bits) | offset;
                if (words && (Buy ? price < dense_base_ : price >= dense_base_) &&
                    !visit_dense()) return;
                if (!visit(price, levels_[page.levels[offset]])) return;
            }
        }
        if (words) visit_dense();
    }

    template<class Visitor>
    void for_each(Visitor&& visit) const {
        Cursor<> bid(*this, 0), ask(*this, 1);
        bool dense_pending = (occupied_words_[0] | occupied_words_[1]) != 0;
        while (bid.page || ask.page) {
            const auto key = std::min(bid.key(), ask.key());
            const auto* b = bid.key() == key ? &pages_[bid.page] : nullptr;
            const auto* a = ask.key() == key ? &pages_[ask.page] : nullptr;
            auto occupied = (b ? b->occupied : 0U) | (a ? a->occupied : 0U);
            while (occupied) {
                const auto offset = std::countr_zero(occupied);
                if (dense_pending && ((key << page_bits) | offset) >= dense_base_) {
                    for_each_dense(visit);
                    dense_pending = false;
                }
                if (b && b->levels[offset]) visit(levels_[b->levels[offset]]);
                if (a && a->levels[offset]) visit(levels_[a->levels[offset]]);
                occupied &= occupied - 1;
            }
            if (b) bid.advance();
            if (a) ask.advance();
        }
        if (dense_pending) for_each_dense(visit);
    }

private:
    template<bool Descending, class UInt>
    static unsigned take_bit(UInt& mask) noexcept {
        if constexpr (Descending) {
            const auto bit = static_cast<unsigned>(std::bit_width(mask) - 1);
            mask ^= UInt{1} << bit;
            return bit;
        } else {
            const auto bit = std::countr_zero(mask);
            mask &= mask - 1;
            return static_cast<unsigned>(bit);
        }
    }

    template<class Visitor>
    void for_each_dense(Visitor& visit) const {
        const Level* levels = dense_;
        auto words = occupied_words_[0] | occupied_words_[1];
        while (words) {
            const auto word = std::countr_zero(words);
            const auto bids = occupied_ticks_[0][word], asks = occupied_ticks_[1][word];
            auto bits = bids | asks;
            while (bits) {
                const auto bit = std::countr_zero(bits);
                const auto index = 2 * (64 * word + bit);
                const auto mask = std::uint64_t{1} << bit;
                if (bids & mask) visit(levels[index]);
                if (asks & mask) visit(levels[index + 1]);
                bits &= bits - 1;
            }
            words &= words - 1;
        }
    }
};

}  // namespace hft
