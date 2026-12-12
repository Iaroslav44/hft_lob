#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <unordered_map>
#include <vector>

#include "nexus/md/feed_book.h"

namespace {

using hft::FeedBook;
using hft::IngestResult;
using hft::RestingOrder;
using Wire = std::vector<char>;

void check(bool condition, const char* expression, int line) {
    if (!condition) {
        std::fprintf(stderr, "FeedBook check failed at line %d: %s\n", line, expression);
        std::exit(EXIT_FAILURE);
    }
}
#define CHECK(expression) check(static_cast<bool>(expression), #expression, __LINE__)

// Independent fixture encoding; production serializers are not used by these tests.
void put(Wire& wire, std::size_t offset, std::size_t width, std::uint64_t value) {
    for (std::size_t i = 0; i < width; ++i)
        wire[offset + i] = static_cast<char>((value >> (8 * (width - i - 1))) & 0xff);
}

Wire header(char type, std::size_t length, std::uint16_t locate = 7) {
    Wire wire(length, 0);
    wire[0] = type;
    put(wire, 1, 2, locate);
    put(wire, 5, 6, 123456789);
    return wire;
}

Wire add(std::uint64_t id, std::uint32_t price, std::uint32_t qty, bool buy = true,
         char type = 'A', std::uint16_t locate = 7, std::uint32_t mpid = 0x41424344) {
    auto wire = header(type, type == 'F' ? 40 : 36, locate);
    put(wire, 11, 8, id);
    wire[19] = buy ? 'B' : 'S';
    put(wire, 20, 4, qty);
    for (std::size_t i = 24; i < 32; ++i) wire[i] = ' ';
    put(wire, 32, 4, price);
    if (type == 'F') put(wire, 36, 4, mpid);
    return wire;
}

Wire reduce(char type, std::uint64_t id, std::uint32_t qty, std::uint16_t locate = 7,
            char printable = 'Y', std::uint32_t execution_price = 0) {
    const std::size_t bytes = type == 'E' ? 31 : type == 'C' ? 36 : 23;
    auto wire = header(type, bytes, locate);
    put(wire, 11, 8, id);
    put(wire, 19, 4, qty);
    if (type == 'E' || type == 'C') put(wire, 23, 8, 9999);
    if (type == 'C') {
        wire[31] = printable;
        put(wire, 32, 4, execution_price);
    }
    return wire;
}

Wire erase(std::uint64_t id, std::uint16_t locate = 7) {
    auto wire = header('D', 19, locate);
    put(wire, 11, 8, id);
    return wire;
}

Wire replace(std::uint64_t old_id, std::uint64_t new_id, std::uint32_t price,
             std::uint32_t qty) {
    auto wire = header('U', 35);
    put(wire, 11, 8, old_id);
    put(wire, 19, 8, new_id);
    put(wire, 27, 4, qty);
    put(wire, 31, 4, price);
    return wire;
}

IngestResult ingest(FeedBook& book, const Wire& wire) {
    return book.ingest(wire.data(), wire.size());
}

// Build full sides from an ascending FIFO checkpoint before truncating.
void check_depth(const FeedBook& book, const std::vector<RestingOrder>& sorted) {
    std::vector<hft::DepthLevel> bids, asks;
    for (const auto& order : sorted) {
        auto& rows = order.is_buy ? bids : asks;
        if (rows.empty() || rows.back().price != order.price)
            rows.push_back({order.price, 0, 0});
        ++rows.back().orders;
        rows.back().qty += order.qty;
    }
    std::reverse(bids.begin(), bids.end());
    const auto depth = book.top10();
    CHECK(depth.bid_count == std::min<std::size_t>(10, bids.size()));
    CHECK(depth.ask_count == std::min<std::size_t>(10, asks.size()));
    for (std::size_t i = 0; i < depth.bid_count; ++i) CHECK(depth.bids[i] == bids[i]);
    for (std::size_t i = 0; i < depth.ask_count; ++i) CHECK(depth.asks[i] == asks[i]);
}

void unchanged(FeedBook& book, const Wire& wire, IngestResult expected) {
    const auto before = book.export_orders();
    const auto bid = book.best_bid();
    const auto ask = book.best_ask();
    CHECK(ingest(book, wire) == expected);
    CHECK(book.export_orders() == before);
    CHECK(book.best_bid().valid == bid.valid && book.best_bid().price == bid.price &&
          book.best_bid().qty == bid.qty);
    CHECK(book.best_ask().valid == ask.valid && book.best_ask().price == ask.price &&
          book.best_ask().qty == ask.qty);
}

void test_lifecycle_and_fifo() {
    FeedBook book(7, 100, 8);
    CHECK(!book.best_bid().valid && !book.best_ask().valid);
    CHECK(ingest(book, add(0, 110, 100)) == IngestResult::Applied);
    CHECK(ingest(book, add(2, 110, 200, true, 'F')) == IngestResult::Applied);
    CHECK(ingest(book, add(3, 120, 90, false)) == IngestResult::Applied);
    CHECK(book.best_bid().price == 110 && book.best_bid().qty == 300);
    CHECK(book.best_ask().price == 120 && book.best_ask().qty == 90);
    CHECK(book.find_order(2)->attributed && book.find_order(2)->attribution == 0x41424344);

    CHECK(ingest(book, reduce('E', 0, 25)) == IngestResult::Applied);
    CHECK(ingest(book, reduce('C', 2, 50, 7, 'N', 999999)) == IngestResult::Applied);
    CHECK(book.best_bid().price == 110 && book.best_bid().qty == 225);
    CHECK(book.find_order(2)->price == 110);
    CHECK(ingest(book, reduce('X', 0, 25)) == IngestResult::Applied);
    auto orders = book.export_orders();
    CHECK(orders[0].order_id == 0 && orders[0].qty == 50 && orders[1].order_id == 2);

    CHECK(ingest(book, replace(0, 4, 110, 70)) == IngestResult::Applied);
    orders = book.export_orders();
    CHECK(orders[0].order_id == 2 && orders[1].order_id == 4);
    CHECK(!book.contains_id(0) && book.contains_id(4));
    CHECK(ingest(book, replace(2, 5, 115, 40)) == IngestResult::Applied);
    CHECK(book.find_order(5)->is_buy && book.find_order(5)->attributed);
    CHECK(book.find_order(5)->attribution == 0x41424344);
    CHECK(book.best_bid().price == 115 && book.best_bid().qty == 40);
    CHECK(ingest(book, reduce('C', 5, 40, 7, 'Y', 1)) == IngestResult::Applied);
    CHECK(!book.contains_id(5) && book.best_bid().price == 110);
    CHECK(ingest(book, erase(4)) == IngestResult::Applied);
    CHECK(!book.best_bid().valid);
    CHECK(ingest(book, reduce('X', 3, 90)) == IngestResult::Applied);
    CHECK(book.size() == 0 && !book.best_ask().valid);
    CHECK(ingest(book, add(std::numeric_limits<std::uint64_t>::max(), 100, 1)) == IngestResult::Applied);
}

void test_rejections_and_full_replace() {
    FeedBook book(7, 100, 2);
    CHECK(ingest(book, add(1, 101, 10)) == IngestResult::Applied);
    CHECK(ingest(book, add(2, 102, 20, false)) == IngestResult::Applied);
    unchanged(book, add(3, 103, 1), IngestResult::Invalid);
    unchanged(book, add(1, 101, 1), IngestResult::Invalid);
    unchanged(book, erase(999), IngestResult::Invalid);
    unchanged(book, reduce('E', 1, 11), IngestResult::Invalid);
    unchanged(book, reduce('X', 1, 0), IngestResult::Invalid);
    unchanged(book, reduce('C', 1, 1, 7, '?'), IngestResult::Invalid);
    unchanged(book, replace(1, 2, 105, 5), IngestResult::Invalid);
    unchanged(book, replace(1, 1, 105, 5), IngestResult::Invalid);
    unchanged(book, replace(1, 3, 99, 5), IngestResult::Invalid);
    unchanged(book, replace(1, 3, 105, 0), IngestResult::Invalid);
    unchanged(book, replace(999, 3, 105, 5), IngestResult::Invalid);
    unchanged(book, add(1, 101, 1, true, 'A', 8), IngestResult::Skipped);
    unchanged(book, erase(1, 8), IngestResult::Skipped);
    unchanged(book, header('S', 12, 0), IngestResult::Skipped);
    CHECK(ingest(book, replace(1, 3, 100100, 5)) == IngestResult::Applied);
    CHECK(book.size() == 2 && !book.contains_id(1) && book.contains_id(3));
    CHECK(book.best_bid().price == 100100 && book.best_bid().qty == 5);

    auto wire = add(4, 100, 1);
    wire[19] = '?';
    unchanged(book, wire, IngestResult::Invalid);
    for (const auto& valid : {add(1, 101, 1), add(1, 101, 1, true, 'F'),
                             reduce('E', 1, 1), reduce('C', 1, 1), reduce('X', 1, 1),
                             erase(1), replace(1, 4, 101, 1)}) {
        for (std::size_t length = 0; length < valid.size(); ++length)
            CHECK(book.ingest(valid.data(), length) == IngestResult::Invalid);
        auto extra = valid;
        extra.push_back(0);
        unchanged(book, extra, IngestResult::Invalid);
    }
    CHECK(book.ingest(nullptr, 36) == IngestResult::Invalid);
}

void test_sparse_replacement_at_capacity() {
    constexpr auto max = std::numeric_limits<std::uint32_t>::max();
    FeedBook book(7, 100, 4);
    CHECK(ingest(book, add(1, 100, 1)) == IngestResult::Applied);
    CHECK(ingest(book, add(2, max, max, false)) == IngestResult::Applied);
    CHECK(ingest(book, add(3, max, 5, false, 'F')) == IngestResult::Applied);
    CHECK(ingest(book, add(4, max, max, false)) == IngestResult::Applied);

    // A middle replacement loses priority. Subsequent tail edits retain
    // attribution, FIFO links and the full width of the aggregate quantity.
    CHECK(ingest(book, replace(3, 0, max, max)) == IngestResult::Applied);
    CHECK(book.best_ask().qty == 3ULL * max);
    CHECK(ingest(book, replace(0, 5, max, max)) == IngestResult::Applied);
    CHECK(ingest(book, replace(5, 6, max, 7)) == IngestResult::Applied);
    CHECK(book.best_ask().qty == 2ULL * max + 7);
    const auto orders = book.export_orders();
    CHECK(orders.size() == 4 && orders[1].order_id == 2 && orders[2].order_id == 4);
    CHECK((orders[3] == RestingOrder{6, max, 7, 0, 1, 0x41424344}));
    CHECK(!book.contains_id(3) && !book.contains_id(0) && !book.contains_id(5));
    CHECK(ingest(book, reduce('X', 4, max)) == IngestResult::Applied);
    CHECK(ingest(book, erase(2)) == IngestResult::Applied);
    CHECK(book.best_ask().qty == 7 && book.find_order(6)->prev_order_idx == 0);
    CHECK(ingest(book, replace(6, 0, 500000, 10)) == IngestResult::Applied);
    CHECK(book.best_ask().price == 500000 && book.best_ask().qty == 10);
    CHECK(ingest(book, reduce('E', 0, 10)) == IngestResult::Applied);
    CHECK(!book.best_ask().valid && book.size() == 1);

    // Reopen the dense level after moving its only order out of the band.
    CHECK(ingest(book, replace(1, 8, max, 2)) == IngestResult::Applied);
    CHECK(ingest(book, add(9, 100, 3)) == IngestResult::Applied);
    CHECK(ingest(book, erase(8)) == IngestResult::Applied);
    CHECK(book.best_bid().price == 100 && book.best_bid().qty == 3);
    CHECK(book.find_order(9)->prev_order_idx == 0);
}

void test_informational_extents() {
    struct Format { char type; std::size_t bytes; };
    constexpr Format formats[] = {
        {'S', 12}, {'R', 39}, {'H', 25}, {'Y', 20}, {'L', 26}, {'V', 35},
        {'W', 12}, {'K', 28}, {'J', 35}, {'h', 21}, {'P', 44}, {'Q', 40},
        {'B', 19}, {'I', 50}, {'N', 20}, {'O', 48},
    };
    FeedBook book(7, 100, 1);
    for (const auto [type, bytes] : formats) {
        auto message = header(type, bytes);
        CHECK(ingest(book, message) == IngestResult::Skipped);
        CHECK(book.ingest(message.data(), bytes - 1) == IngestResult::Invalid);
        message.push_back(0);
        CHECK(ingest(book, message) == IngestResult::Invalid);
    }
    const auto extension = header('Z', 17);
    CHECK(book.ingest(extension.data(), 10) == IngestResult::Invalid);
    CHECK(book.ingest(extension.data(), 11) == IngestResult::Skipped);
    CHECK(ingest(book, extension) == IngestResult::Skipped);
}

void test_depth_after_queue_changes() {
    hft::OrderBook book(0, 3);
    const auto first = book.add_order(1, 0, 4, false);
    const auto middle = book.add_order(2, 0, 5, false);
    const auto last = book.add_order(3, 0, 6, false);
    CHECK(first && middle && last);
    const auto before = book.top10();
    CHECK(before.bid_count == 0 && before.ask_count == 1);
    CHECK((before.asks[0] == hft::DepthLevel{0, 3, 15}));
    CHECK(book.execute_order(first, 2));
    CHECK(book.remove_order(middle));
    CHECK((book.top10().asks[0] == hft::DepthLevel{0, 2, 8}));
    CHECK(book.replace_order(last, 4, 1000, 1));
    const auto after = book.top10();
    CHECK(after.ask_count == 2);
    CHECK((after.asks[0] == hft::DepthLevel{0, 1, 2}));
    CHECK((after.asks[1] == hft::DepthLevel{1000, 1, 1}));
    CHECK(before.asks[0].qty == 15);
}

void test_quotes_bitmap_boundaries() {
    FeedBook book(7, 0, 512);
    CHECK(book.top10() == hft::BookDepth{});
    constexpr std::array<std::uint32_t, 15> prices{
        0, 7, 8, 63, 64, 127, 128, 511, 512, 4095, 4096, 99999,
        1'000'000, 1'100'000, std::numeric_limits<std::uint32_t>::max()};
    std::uint64_t id = 1;
    for (const auto price : prices) {
        CHECK(ingest(book, add(id++, price, std::numeric_limits<std::uint32_t>::max())) == IngestResult::Applied);
        CHECK(ingest(book, add(id++, price, 2, false)) == IngestResult::Applied);
    }
    CHECK(ingest(book, add(id++, prices.back(), std::numeric_limits<std::uint32_t>::max())) == IngestResult::Applied);
    CHECK(book.best_bid().qty == std::uint64_t{2} * std::numeric_limits<std::uint32_t>::max());
    check_depth(book, book.export_orders());
    CHECK(ingest(book, erase(id - 1)) == IngestResult::Applied);
    for (std::size_t i = prices.size(); i != 0; --i) {
        check_depth(book, book.export_orders());
        CHECK(book.best_bid().price == prices[i - 1]);
        CHECK(ingest(book, erase(static_cast<std::uint64_t>((i - 1) * 2 + 1))) == IngestResult::Applied);
    }
    CHECK(!book.best_bid().valid);
    for (std::size_t i = 0; i < prices.size(); ++i) {
        check_depth(book, book.export_orders());
        CHECK(book.best_ask().price == prices[i]);
        CHECK(ingest(book, erase(static_cast<std::uint64_t>(i * 2 + 2))) == IngestResult::Applied);
    }
    CHECK(!book.best_ask().valid);

    constexpr auto maximum = std::numeric_limits<std::uint32_t>::max();
    FeedBook clipped(7, maximum - 1, 2);
    CHECK(ingest(clipped, add(1, maximum, 1)) == IngestResult::Applied);
    CHECK(ingest(clipped, add(2, maximum - 1, 1, false)) == IngestResult::Applied);
    CHECK(clipped.best_bid().price == maximum && clipped.best_ask().price == maximum - 1);
    check_depth(clipped, clipped.export_orders());
    unchanged(clipped, replace(1, 3, 0, 1), IngestResult::Invalid);

    // The first order binds the dense band to [100,102]. Both sparse prices
    // share the same directory page, on opposite sides of the dense band.
    for (const bool buy : {true, false}) {
        FeedBook split(7, 0, 3);
        CHECK(ingest(split, add(1, 100, 1, buy)) == IngestResult::Applied);
        CHECK(ingest(split, add(2, 103, 1, buy)) == IngestResult::Applied);
        CHECK(ingest(split, add(3, 99, 1, buy)) == IngestResult::Applied);
        const auto orders = split.export_orders();
        CHECK(orders.size() == 3 && orders[0].price == 99 && orders[1].price == 100 && orders[2].price == 103);
        check_depth(split, orders);
        CHECK((buy ? split.best_bid() : split.best_ask()).price == (buy ? 103 : 99));
        CHECK(ingest(split, erase(buy ? 2 : 3)) == IngestResult::Applied);
        CHECK((buy ? split.best_bid() : split.best_ask()).price == 100);
        check_depth(split, split.export_orders());
    }
}

void test_sparse_page_split_and_recycle() {
    // Every successive key differs at a higher bit. Reverse traversal uses
    // all 29 page-key bits with this shape, including the UINT32 high bit.
    FeedBook book(7, 0, 30);
    for (unsigned pass = 0; pass < 2; ++pass) {
        const bool buy = pass == 0;
        CHECK(ingest(book, add(0, 0, 2, buy)) == IngestResult::Applied);
        for (unsigned bit = 3; bit < 32; ++bit)
            CHECK(ingest(book, add(bit, 1U << bit, 1, buy)) == IngestResult::Applied);
        CHECK(book.size() == book.capacity());
        const auto snapshot = book.export_orders();
        CHECK(snapshot.size() == 30 && snapshot.front().price == 0);
        check_depth(book, snapshot);
        for (unsigned bit = 3; bit < 32; ++bit) CHECK(snapshot[bit - 2].price == (1U << bit));
        for (unsigned bit = 3; bit < 32; ++bit) CHECK(ingest(book, erase(bit)) == IngestResult::Applied);
        const auto last = buy ? book.best_bid() : book.best_ask();
        CHECK(last.valid && last.price == 0 && last.qty == 2);
        CHECK(ingest(book, erase(0)) == IngestResult::Applied);
    }
}

void test_snapshot_and_dma_add() {
    FeedBook original(7, 100, 8);
    CHECK(ingest(original, add(1, 101, 3, false, 'F')) == IngestResult::Applied);
    CHECK(ingest(original, add(2, 101, 4)) == IngestResult::Applied);
    CHECK(ingest(original, add(3, 101, 5)) == IngestResult::Applied);
    const auto canonical = original.export_orders();
    CHECK(canonical[0].order_id == 2 && canonical[1].order_id == 3 && canonical[2].order_id == 1);
    FeedBook restored(7, 100, 8);
    CHECK(restored.import_orders(canonical));
    CHECK(restored.export_orders() == canonical);
    CHECK(original.top10() == restored.top10());
    const auto continuation = replace(1, 5, 102, 9);
    CHECK(ingest(original, continuation) == IngestResult::Applied);
    CHECK(ingest(restored, continuation) == IngestResult::Applied);
    CHECK(original.export_orders() == restored.export_orders());
    CHECK(restored.find_order(5)->attributed && restored.find_order(5)->attribution == 0x41424344);
    const auto saved = restored.export_orders();
    for (unsigned fault = 0; fault < 7; ++fault) {
        auto invalid = saved;
        switch (fault) {
            case 0: invalid[0].qty = 0; break;
            case 1: invalid[0].is_buy = 2; break;
            case 2: invalid[0].price = 99; break;
            case 3: invalid[1].order_id = invalid[0].order_id; break;
            case 4: std::reverse(invalid.begin(), invalid.end()); break;
            case 5: invalid[0].attributed = 2; break;
            case 6: invalid[0].attribution = 1; break;
        }
        CHECK(!restored.import_orders(invalid));
        CHECK(restored.export_orders() == saved);
    }
    FeedBook small(7, 100, 1);
    CHECK(!small.import_orders(saved));
    CHECK(small.size() == 0);
    CHECK(restored.import_orders({}));
    CHECK(restored.size() == 0 && !restored.best_bid().valid && !restored.best_ask().valid);

    hft::MdAddOrder message{99, 123, 103, 10, 7, 1};
    CHECK(restored.apply_add(message) == IngestResult::Applied);
    CHECK(restored.apply_add(message) == IngestResult::Invalid);
    message.order_id = 100;
    message.is_buy = 2;
    CHECK(restored.apply_add(message) == IngestResult::Invalid);
    message.is_buy = 1;
    message.ts_ns = std::uint64_t{1} << 48;
    CHECK(restored.apply_add(message) == IngestResult::Invalid);
    message.locate = 8;
    CHECK(restored.apply_add(message) == IngestResult::Skipped);
    CHECK(restored.size() == 1);
}

struct ModelOrder {
    RestingOrder order;
    std::uint64_t priority;
};

std::uint64_t random_next(std::uint64_t& state) {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return state;
}

void test_reference_model() {
    constexpr std::size_t capacity = 32;
    FeedBook book(7, 100, capacity);
    std::unordered_map<std::uint64_t, ModelOrder> model;
    std::uint64_t state = 0x315bf08d19c64a27ULL;
    std::uint64_t priority = 0;
    for (unsigned step = 0; step < 6000; ++step) {
        const auto random = random_next(state);
        const auto id = random % 64;
        const auto price = static_cast<std::uint32_t>(100 + ((random >> 8) % 12) * ((random >> 48) % 2 ? 100000U : 1U));
        const auto qty = static_cast<std::uint32_t>(1 + ((random >> 16) % 40));
        const auto operation = (random >> 24) % 4;
        const auto found = model.find(id);
        bool valid = false;
        Wire wire;
        if (operation == 0) {
            const bool buy = ((random >> 32) & 1) != 0;
            const bool attributed = ((random >> 33) & 1) != 0;
            wire = add(id, price, qty, buy, attributed ? 'F' : 'A');
            valid = found == model.end() && model.size() < capacity;
            if (valid) model[id] = {{id, price, qty, static_cast<std::uint8_t>(buy),
                                    static_cast<std::uint8_t>(attributed),
                                    attributed ? 0x41424344U : 0}, priority++};
        } else if (operation == 1) {
            wire = reduce('E', id, qty);
            valid = found != model.end() && qty <= found->second.order.qty;
            if (valid) {
                found->second.order.qty -= qty;
                if (found->second.order.qty == 0) model.erase(found);
            }
        } else if (operation == 2) {
            wire = erase(id);
            valid = found != model.end();
            if (valid) model.erase(found);
        } else {
            const auto replacement = (random >> 40) % 64;
            wire = replace(id, replacement, price, qty);
            valid = found != model.end() && model.find(replacement) == model.end();
            if (valid) {
                auto replacement_order = found->second.order;
                model.erase(found);
                replacement_order.order_id = replacement;
                replacement_order.price = price;
                replacement_order.qty = qty;
                model[replacement] = {replacement_order, priority++};
            }
        }
        CHECK(ingest(book, wire) == (valid ? IngestResult::Applied : IngestResult::Invalid));
        CHECK(book.size() == model.size());
        if (step % 43 != 0 && step + 1 != 6000) continue;

        std::vector<ModelOrder> sorted;
        for (const auto& entry : model) sorted.push_back(entry.second);
        std::sort(sorted.begin(), sorted.end(), [](const ModelOrder& lhs, const ModelOrder& rhs) {
            if (lhs.order.price != rhs.order.price) return lhs.order.price < rhs.order.price;
            if (lhs.order.is_buy != rhs.order.is_buy) return lhs.order.is_buy > rhs.order.is_buy;
            return lhs.priority < rhs.priority;
        });
        const auto snapshot = book.export_orders();
        CHECK(snapshot.size() == sorted.size());
        hft::BestQuote bid{}, ask{};
        for (std::size_t i = 0; i < sorted.size(); ++i) {
            const auto& order = sorted[i].order;
            CHECK(snapshot[i] == order);
            auto& quote = order.is_buy != 0 ? bid : ask;
            if (!quote.valid || (order.is_buy != 0 ? order.price > quote.price : order.price < quote.price))
                quote = {true, order.price, order.qty};
            else if (quote.price == order.price) quote.qty += order.qty;
        }
        CHECK(book.best_bid().valid == bid.valid && book.best_bid().price == bid.price && book.best_bid().qty == bid.qty);
        CHECK(book.best_ask().valid == ask.valid && book.best_ask().price == ask.price && book.best_ask().qty == ask.qty);
        check_depth(book, snapshot);
    }
}

}  // namespace

int main() {
    test_lifecycle_and_fifo();
    test_rejections_and_full_replace();
    test_sparse_replacement_at_capacity();
    test_informational_extents();
    test_depth_after_queue_changes();
    test_quotes_bitmap_boundaries();
    test_sparse_page_split_and_recycle();
    test_snapshot_and_dma_add();
    test_reference_model();
    std::puts("FeedBook lifecycle and model checks passed");
    return EXIT_SUCCESS;
}
