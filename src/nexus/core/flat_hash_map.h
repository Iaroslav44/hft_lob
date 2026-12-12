#pragma once

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <vector>

namespace nexus::core {

// Fixed-storage, single-owner ID-to-slot map. All uint64_t keys are valid.
// A zero result from get() means absent or a stored zero value.
class FlatOrderMap {
    struct Entry {
        std::uint64_t key{};
        std::uint32_t value{};
        bool occupied{};
    };
    static_assert(sizeof(Entry) == 16);

    std::vector<Entry> entries_;
    std::size_t mask_;
    std::size_t size_ = 0;
    std::size_t max_size_;

public:
    // Keep at least twice the requested capacity in power-of-two storage.
    // Admission is limited to 70% of the buckets; zero capacity admits no keys.
    explicit FlatOrderMap(std::size_t capacity)
        : entries_(bucket_count(capacity)),
          mask_(entries_.size() - 1),
          max_size_((entries_.size() / 10) * 7 + (entries_.size() % 10) * 7 / 10) {}

    // No allocation or exception on this path. Rejection leaves the map unchanged;
    // an existing key can always be updated, including at the admission limit.
    [[nodiscard]] bool try_insert(std::uint64_t key, std::uint32_t value) noexcept {
        const auto idx = find_bucket(key);
        if (idx == entries_.size()) return false;
        auto& entry = entries_[idx];
        if (entry.occupied) {
            entry.value = value;
            return true;
        }
        if (size_ >= max_size_) return false;
        entry = {key, value, true};
        ++size_;
        return true;
    }

    // Create a book slot only after finding a free bucket. A zero slot rejects
    // the order and leaves the bucket free. The factory must not re-enter the map.
    template<class MakeSlot>
    [[nodiscard]] bool try_emplace_slot(std::uint64_t key, MakeSlot&& make_slot) noexcept(noexcept(make_slot())) {
        if (size_ >= max_size_) return false;
        const auto idx = find_bucket(key);
        if (idx == entries_.size() || entries_[idx].occupied) return false;
        const std::uint32_t slot = make_slot();
        if (!slot) return false;
        entries_[idx] = {key, slot, true};
        ++size_;
        return true;
    }

    // Validate both IDs before updating the slot. The callback must not re-enter
    // the map. A rejected update leaves the original mapping intact.
    template<class ReplaceSlot>
    [[nodiscard]] bool try_rekey(std::uint64_t from, std::uint64_t to, ReplaceSlot&& replace_slot)
        noexcept(noexcept(replace_slot(std::uint32_t{}))) {
        const auto source = find_bucket(from);
        if (source == entries_.size() || !entries_[source].occupied) return false;
        const auto vacancy = find_bucket(to);
        if (entries_[vacancy].occupied) return false;
        const auto slot = entries_[source].value;
        if (!replace_slot(std::uint32_t{slot})) return false;

        // Backward shifting creates exactly one new vacancy. Reuse the earlier
        // of the two on the new key's probe path, including across wraparound.
        const auto hole = close_hole(source);
        const auto home = hash(to) & mask_;
        const auto dest = ((hole - home) & mask_) < ((vacancy - home) & mask_) ? hole : vacancy;
        entries_[dest] = {to, slot, true};
        return true;
    }

    // Compatibility entry point; use try_insert() when capacity failure is expected.
    void insert(std::uint64_t key, std::uint32_t value) {
        if (!try_insert(key, value)) throw std::runtime_error("Map full");
    }

    [[nodiscard]] std::uint32_t get(std::uint64_t key) const noexcept {
        const auto idx = find_bucket(key);
        return idx != entries_.size() && entries_[idx].occupied ? entries_[idx].value : 0;
    }

    // Remove the key and return its former value, or zero for an absent key.
    [[nodiscard]] std::uint32_t extract(std::uint64_t key) noexcept {
        const auto idx = find_bucket(key);
        if (idx == entries_.size() || !entries_[idx].occupied) return 0;
        const auto value = entries_[idx].value;
        close_hole(idx);
        --size_;
        return value;
    }

    void erase(std::uint64_t key) noexcept { (void)extract(key); }

    // Inspect a live slot and erase it if requested, without a second lookup.
    // The predicate must not re-enter the map.
    template<class Predicate>
    void erase_if(std::uint64_t key, Predicate&& predicate)
        noexcept(noexcept(predicate(std::uint32_t{}))) {
        const auto idx = find_bucket(key);
        if (idx == entries_.size() || !entries_[idx].occupied) return;
        if (predicate(std::uint32_t{entries_[idx].value})) {
            close_hole(idx);
            --size_;
        }
    }

private:
    [[nodiscard]] std::size_t find_bucket(std::uint64_t key) const noexcept {
        if (entries_.empty()) return 0;
        auto idx = hash(key) & mask_;
        // The admission limit always leaves an empty bucket to end the search.
        while (entries_[idx].occupied && entries_[idx].key != key)
            idx = (idx + 1) & mask_;
        return idx;
    }

    [[nodiscard]] static std::size_t bucket_count(std::size_t capacity) {
        const std::size_t limit = std::vector<Entry>{}.max_size();
        if (capacity > limit / 2)
            throw std::length_error("Map capacity exceeds the storage limit");
        const std::size_t required = capacity * 2;
        std::size_t count = 1;
        while (count < required) {
            if (count > limit / 2)
                throw std::length_error("Map capacity exceeds the storage limit");
            count *= 2;
        }
        return count;
    }

    std::size_t close_hole(std::size_t hole) noexcept {
        std::size_t idx = (hole + 1) & mask_;
        while (entries_[idx].occupied) {
            const Entry& entry = entries_[idx];
            const std::size_t home = hash(entry.key) & mask_;
            // Move only when the hole lies on this key's modular probe path.
            // Closing holes avoids tombstone accumulation under sustained churn.
            if (((hole - home) & mask_) < ((idx - home) & mask_)) {
                entries_[hole] = entry;
                hole = idx;
            }
            idx = (idx + 1) & mask_;
        }
        entries_[hole].occupied = false;
        return hole;
    }

    [[nodiscard]] static std::size_t hash(std::uint64_t key) noexcept {
        key ^= key >> 33;
        key *= 0xff51afd7ed558ccdULL;
        key ^= key >> 33;
        key *= 0xc4ceb9fe1a85ec53ULL;
        key ^= key >> 33;
        return static_cast<std::size_t>(key);
    }
};

}  // namespace nexus::core
