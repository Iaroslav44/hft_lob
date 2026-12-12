#pragma once

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

#include "nexus/core/flat_hash_map.h"
#include "nexus/core/platform.h"
#include "nexus/md/feed_book.h"
#include "nexus/md/market_event.h"

namespace nexus::replay {

struct Snapshot {
    std::uint32_t base_price{0};
    std::uint32_t capacity{65536};
    std::uint16_t locate{1};
    std::uint64_t next_sequence{1};
    std::array<std::uint8_t, 10> session{};
    bool session_bound{false};
    bool ended{false};
    std::vector<hft::RestingOrder> orders;
    hft::MarketState market{};
};

namespace snapshot_detail {
inline constexpr std::array<std::uint8_t, 8> magic{'N', 'X', 'S', 'B', 'O', 'O', 'K', '1'};
inline constexpr std::size_t header_size = 48;
inline constexpr std::size_t record_size = 24;
inline constexpr std::size_t market_size = 16;
inline constexpr std::uint32_t maximum_capacity = static_cast<std::uint32_t>(hft::MAX_ORDERS - 1);

inline void append(std::vector<std::uint8_t>& out, std::uint64_t value, unsigned bytes) {
    for (unsigned i = bytes; i != 0; --i)
        out.push_back(static_cast<std::uint8_t>(value >> ((i - 1) * 8)));
}

inline std::uint64_t read(std::span<const std::uint8_t> data,
                          std::size_t& offset, unsigned bytes) {
    if (offset > data.size() || bytes > data.size() - offset)
        throw std::runtime_error("Truncated snapshot");
    std::uint64_t value = 0;
    for (unsigned i = 0; i != bytes; ++i) value = (value << 8) | data[offset++];
    return value;
}

inline std::uint64_t checksum(std::span<const std::uint8_t> data) noexcept {
    std::uint64_t value = 14695981039346656037ULL;
    for (const auto byte : data) {
        value ^= byte;
        value *= 1099511628211ULL;
    }
    return value;
}

inline void validate(const Snapshot& state) {
    if (state.capacity > maximum_capacity || state.orders.size() > state.capacity)
        throw std::runtime_error("Snapshot order capacity is invalid");
    if (state.next_sequence == 0)
        throw std::runtime_error("Snapshot sequence zero is invalid");
    if (!state.market.valid_codes()) throw std::runtime_error("Invalid snapshot trading state");
    if (!state.session_bound && (state.ended || !state.orders.empty() || state.market != hft::MarketState{} ||
        state.session != std::array<std::uint8_t, 10>{}))
        throw std::runtime_error("Unbound snapshot contains session state");
    if (state.orders.empty()) return;
    // The book index provides a single allocation and admits every ID,
    // including zero. Only membership matters during checkpoint validation.
    nexus::core::FlatOrderMap ids(state.orders.size());
    bool first = true;
    bool previous_buy = true;
    std::uint32_t previous_price = 0;
    for (const auto& order : state.orders) {
        if (order.is_buy > 1 || order.attributed > 1 || order.qty == 0 ||
            order.price < state.base_price)
            throw std::runtime_error("Snapshot order is outside the book domain");
        if (!ids.try_emplace_slot(order.order_id, []() noexcept { return 1U; }))
            throw std::runtime_error("Snapshot contains a duplicate order ID");
        if (!order.attributed && order.attribution != 0)
            throw std::runtime_error("Snapshot attribution is not canonical");
        if (!first && (order.price < previous_price ||
            (order.price == previous_price && !previous_buy && order.is_buy)))
            throw std::runtime_error("Snapshot order traversal is not canonical");
        first = false;
        previous_buy = order.is_buy;
        previous_price = order.price;
    }
}
}  // namespace snapshot_detail

inline std::vector<std::uint8_t> encode_snapshot(const Snapshot& state) {
    snapshot_detail::validate(state);
    std::vector<std::uint8_t> out;
    const bool metadata = state.market != hft::MarketState{};
    const auto first_order = snapshot_detail::header_size + (metadata ? snapshot_detail::market_size : 0);
    const auto body_size = first_order + state.orders.size() * snapshot_detail::record_size;
    out.reserve(body_size + 8);
    out.insert(out.end(), snapshot_detail::magic.begin(), snapshot_detail::magic.end());
    snapshot_detail::append(out, metadata ? 2 : 1, 4);
    snapshot_detail::append(out, state.base_price, 4);
    snapshot_detail::append(out, state.capacity, 4);
    snapshot_detail::append(out, state.locate, 2);
    snapshot_detail::append(out, 0, 2);
    snapshot_detail::append(out, state.next_sequence, 8);
    out.insert(out.end(), state.session.begin(), state.session.end());
    snapshot_detail::append(out, (state.session_bound ? 1U : 0U) | (state.ended ? 2U : 0U), 1);
    snapshot_detail::append(out, 0, 1);
    snapshot_detail::append(out, state.orders.size(), 4);
    if (metadata) {
        const auto& m = state.market;
        out.insert(out.end(), m.symbol.begin(), m.symbol.end());
        out.insert(out.end(), m.reason.begin(), m.reason.end());
        out.push_back(static_cast<std::uint8_t>(m.trading));
        out.insert(out.end(), m.operational.begin(), m.operational.end());
    }
    // Size the whole record area once. Bytes 22 and 23 stay zero.
    out.resize(body_size);
    auto* record = reinterpret_cast<char*>(out.data() + first_order);
    for (const auto& order : state.orders) {
        hft::store_be(record, order.order_id);
        hft::store_be(record + 8, order.price);
        hft::store_be(record + 12, order.qty);
        record[16] = static_cast<char>(order.is_buy);
        record[17] = static_cast<char>(order.attributed);
        hft::store_be(record + 18, order.attribution);
        record += snapshot_detail::record_size;
    }
    snapshot_detail::append(out, snapshot_detail::checksum(out), 8);
    return out;
}

inline Snapshot decode_snapshot(std::span<const std::uint8_t> data) {
    if (data.size() < snapshot_detail::header_size + 8 ||
        !std::equal(snapshot_detail::magic.begin(), snapshot_detail::magic.end(), data.begin()))
        throw std::runtime_error("Invalid snapshot magic or truncated header");
    std::size_t offset = 8;
    const auto version = snapshot_detail::read(data, offset, 4);
    if (version != 1 && version != 2)
        throw std::runtime_error("Unsupported snapshot version");
    Snapshot result;
    result.base_price = static_cast<std::uint32_t>(snapshot_detail::read(data, offset, 4));
    result.capacity = static_cast<std::uint32_t>(snapshot_detail::read(data, offset, 4));
    result.locate = static_cast<std::uint16_t>(snapshot_detail::read(data, offset, 2));
    if (snapshot_detail::read(data, offset, 2) != 0)
        throw std::runtime_error("Invalid snapshot reserved field");
    result.next_sequence = snapshot_detail::read(data, offset, 8);
    for (auto& byte : result.session)
        byte = static_cast<std::uint8_t>(snapshot_detail::read(data, offset, 1));
    const auto flags = snapshot_detail::read(data, offset, 1);
    if (flags > 3 || snapshot_detail::read(data, offset, 1) != 0)
        throw std::runtime_error("Invalid snapshot flags");
    result.session_bound = (flags & 1) != 0;
    result.ended = (flags & 2) != 0;
    const auto count = snapshot_detail::read(data, offset, 4);
    const auto first_order = snapshot_detail::header_size + (version == 2 ? snapshot_detail::market_size : 0);
    if (result.capacity > snapshot_detail::maximum_capacity || count > result.capacity ||
        data.size() != first_order + count * snapshot_detail::record_size + 8)
        throw std::runtime_error("Invalid snapshot extent");
    std::size_t checksum_offset = data.size() - 8;
    if (snapshot_detail::read(data, checksum_offset, 8) !=
        snapshot_detail::checksum(data.first(data.size() - 8)))
        throw std::runtime_error("Snapshot checksum mismatch");
    if (version == 2) {
        auto& m = result.market;
        for (auto& c : m.symbol) c = static_cast<char>(data[offset++]);
        for (auto& c : m.reason) c = static_cast<char>(data[offset++]);
        m.trading = static_cast<char>(data[offset++]);
        for (auto& c : m.operational) c = static_cast<char>(data[offset++]);
        if (m == hft::MarketState{}) throw std::runtime_error("Empty snapshot metadata");
    }
    result.orders.reserve(static_cast<std::size_t>(count));
    for (std::uint64_t i = 0; i != count; ++i) {
        hft::RestingOrder order{};
        order.order_id = snapshot_detail::read(data, offset, 8);
        order.price = static_cast<std::uint32_t>(snapshot_detail::read(data, offset, 4));
        order.qty = static_cast<std::uint32_t>(snapshot_detail::read(data, offset, 4));
        const auto side = snapshot_detail::read(data, offset, 1);
        const auto attributed = snapshot_detail::read(data, offset, 1);
        order.attribution = static_cast<std::uint32_t>(snapshot_detail::read(data, offset, 4));
        if (side > 1 || attributed > 1 || snapshot_detail::read(data, offset, 2) != 0)
            throw std::runtime_error("Invalid snapshot order flags");
        order.is_buy = side != 0;
        order.attributed = attributed != 0;
        result.orders.push_back(order);
    }
    snapshot_detail::validate(result);
    return result;
}

inline Snapshot read_snapshot(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input) throw std::runtime_error("Cannot open snapshot");
    const auto size = input.tellg();
    constexpr auto limit = snapshot_detail::header_size + snapshot_detail::market_size +
        static_cast<std::size_t>(snapshot_detail::maximum_capacity) *
            snapshot_detail::record_size + 8;
    if (size < 0 || static_cast<std::uint64_t>(size) > limit)
        throw std::runtime_error("Snapshot exceeds the size limit");
    std::vector<std::uint8_t> data(static_cast<std::size_t>(size));
    input.seekg(0);
    if (!data.empty() && !input.read(reinterpret_cast<char*>(data.data()), size))
        throw std::runtime_error("Cannot read complete snapshot");
    if (input.peek() != std::char_traits<char>::eof())
        throw std::runtime_error("Snapshot size changed while reading");
    return decode_snapshot(data);
}

// Snapshots are cold-path artifacts. A same-directory rename never exposes a
// partial file; fsync persists its contents and then the directory entry.
inline void write_snapshot_atomic(const std::filesystem::path& path, const Snapshot& state) {
    const auto data = encode_snapshot(state);
    const auto directory = path.has_parent_path() ? path.parent_path() : std::filesystem::path(".");
    std::string temporary = (directory / (path.filename().string() + ".tmp.XXXXXX")).string();
    const int descriptor = ::mkstemp(temporary.data());
    if (descriptor < 0) throw std::runtime_error("Cannot create snapshot temporary file");
    bool closed = false;
    bool renamed = false;
    try {
        std::size_t offset = 0;
        while (offset != data.size()) {
            const auto written = ::write(descriptor, data.data() + offset, data.size() - offset);
            if (written < 0 && errno == EINTR) continue;
            if (written <= 0) throw std::runtime_error("Cannot write snapshot");
            offset += static_cast<std::size_t>(written);
        }
        if (::fsync(descriptor) != 0) throw std::runtime_error("Cannot sync snapshot");
        closed = true;
        if (::close(descriptor) != 0) throw std::runtime_error("Cannot close snapshot");
        if (::rename(temporary.c_str(), path.c_str()) != 0)
            throw std::runtime_error("Cannot install snapshot atomically");
        renamed = true;
        const int directory_fd = ::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (directory_fd < 0) throw std::runtime_error("Cannot open snapshot directory");
        const int sync_result = ::fsync(directory_fd);
        const int close_result = ::close(directory_fd);
        if (sync_result != 0 || close_result != 0)
            throw std::runtime_error("Cannot sync snapshot directory");
    } catch (...) {
        if (!closed) ::close(descriptor);
        if (!renamed) ::unlink(temporary.c_str());
        throw;
    }
}

}  // namespace nexus::replay
