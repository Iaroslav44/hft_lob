#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>

#include "nexus/core/platform.h"

namespace hft {

// Eight consecutive price ticks share a bitmap. A path-compressed binary trie
// indexes occupied pages on each side; a search tests at most 29 key bits.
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

    // Bind a compact dense band on the first order. Directory entries for
    // these prices refer to the same levels, so BBO and snapshots still have
    // one ordered index. Distant prices use pooled levels.
    static constexpr unsigned max_dense_ticks = 512;
    Level* dense_;
    unsigned dense_ticks_;
    const std::uint32_t floor_;
    static constexpr std::uint64_t unbound = std::uint64_t{1} << 32;
    std::uint64_t dense_base_{unbound};
    Pool<Level> levels_;
    Pool<Page> pages_;
    Pool<Branch> branches_;
    std::uint32_t roots_[2]{}, best_[2]{};

    static unsigned dense_ticks(std::uint32_t capacity) noexcept {
        return std::min(max_dense_ticks, capacity);
    }
    const Level& level(std::uint32_t id) const noexcept {
        return id & branch_tag ? dense_[id ^ branch_tag] : levels_[id];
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

    // Left-to-right iteration needs one pending right subtree per price bit.
    class Cursor {
        const SparsePriceLevels& tree_;
        std::uint32_t deferred_[32 - page_bits];
        unsigned depth_{};
        void descend(std::uint32_t link) noexcept {
            while (link & branch_tag) {
                const auto& b = tree_.branches_[link ^ branch_tag];
                deferred_[depth_++] = b.child[1];
                link = b.child[0];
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

    std::uint32_t ensure_level(std::uint32_t price, unsigned side, std::uint32_t dense_id) noexcept {
        const auto key = price >> page_bits;
        auto page = leaf(roots_[side], key);
        if (!page || pages_[page].key != key) page = insert_page(side, key, page);
        auto& p = pages_[page];
        const auto offset = price % page_size;
        if (!p.levels[offset]) {
            p.levels[offset] = dense_id ? dense_id : levels_.acquire();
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
        return &levels_[ensure_level(price, !buy, 0)];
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
    [[gnu::noinline]] void mark(std::uint32_t price, bool buy) noexcept {
        if (auto* slot = dense_level(price, buy))
            ensure_level(price, !buy, branch_tag | static_cast<std::uint32_t>(slot - dense_));
    }

    const Level* find(std::uint32_t price, bool buy) const noexcept {
        if (const auto* slot = dense_level(price, buy)) return slot->head ? slot : nullptr;
        const auto key = price >> page_bits;
        const auto page = leaf(roots_[!buy], key);
        if (!page || pages_[page].key != key) return nullptr;
        const auto id = pages_[page].levels[price % page_size];
        return id ? &levels_[id] : nullptr;
    }
    Level& existing(std::uint32_t price, bool buy) noexcept {
        return *const_cast<Level*>(find(price, buy));
    }
    void erase(std::uint32_t price, bool buy) noexcept {
        const unsigned side = !buy;
        const auto page = leaf(roots_[side], price >> page_bits);
        auto& p = pages_[page];
        const auto offset = price % page_size;
        if (!(p.levels[offset] & branch_tag)) levels_.release(p.levels[offset]);
        p.levels[offset] = 0;
        p.occupied &= ~(1U << offset);
        if (!p.occupied) remove_page(side, page);
    }

    const Level* best(bool buy, std::uint32_t& price) const noexcept {
        const auto page = best_[!buy];
        if (!page) return nullptr;
        const auto& p = pages_[page];
        const auto offset = buy ? std::bit_width(p.occupied) - 1U : std::countr_zero(p.occupied);
        price = (p.key << page_bits) | offset;
        return &level(p.levels[offset]);
    }

    template<class Visitor>
    void for_each(Visitor&& visit) const {
        Cursor bid(*this, 0), ask(*this, 1);
        while (bid.page || ask.page) {
            const auto key = std::min(bid.key(), ask.key());
            const auto* b = bid.key() == key ? &pages_[bid.page] : nullptr;
            const auto* a = ask.key() == key ? &pages_[ask.page] : nullptr;
            auto occupied = (b ? b->occupied : 0U) | (a ? a->occupied : 0U);
            while (occupied) {
                const auto offset = std::countr_zero(occupied);
                if (b && b->levels[offset]) visit(level(b->levels[offset]));
                if (a && a->levels[offset]) visit(level(a->levels[offset]));
                occupied &= occupied - 1;
            }
            if (b) bid.advance();
            if (a) ask.advance();
        }
    }
};

}  // namespace hft
