#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

#include "nexus/hw/fpga_book_source.h"

namespace {
using Bytes = std::array<std::uint8_t, 32>;
constexpr std::array<std::uint8_t, 10> session{'D','E','M','O',' ',' ',' ',' ',' ',' '};

void require(bool ok, const char* why) {
    if (!ok) { std::fprintf(stderr, "%s\n", why); std::abort(); }
}

Bytes completion(unsigned first, unsigned messages, unsigned records) {
    Bytes c{};
    std::copy(session.begin(), session.end(), c.begin());
    c[10] = static_cast<std::uint8_t>(messages);
    c[12] = static_cast<std::uint8_t>(records);
    c[16] = static_cast<std::uint8_t>(first);
    c[24] = static_cast<std::uint8_t>(first + messages);
    return c;
}

Bytes order(std::uint8_t id, std::uint8_t locate, std::uint8_t price = 100) {
    Bytes r{};
    r[0] = id;
    r[16] = price;
    r[20] = 10;
    r[24] = locate;
    r[26] = 1;
    return r;
}

auto pair(const Bytes& a, const Bytes& b) {
    std::array<std::uint8_t, 64> out{};
    std::copy(a.begin(), a.end(), out.begin());
    std::copy(b.begin(), b.end(), out.begin() + 32);
    return out;
}

void check_rejection(const Bytes& second, unsigned capacity, const char* why) {
    hft::FeedBook book(1, 90, capacity);
    nexus::hw::FpgaBookSource source(book, session, 1, 2);
    const auto batch = pair(order(7, 1), second);
    require(!source.consume(completion(1, 2, 2), batch), why);
    require(!source.ready() && book.size() == 0 && source.next_sequence() == 1,
            "Rejected packet changed the book or checkpoint");
    require(!source.consume(completion(1, 1, 1), order(8, 1)), "Failed source resumed");
}

void test_source_recovery() {
    hft::FeedBook book(1, 90, 2);
    nexus::hw::FpgaBookSource source(book, session, 0, 2);
    require(!source.ready() && !source.consume(completion(0, 0, 0), {}),
            "A zero checkpoint armed the DMA source");
    require(source.rearm(session, 1), "Could not arm at the empty book checkpoint");
    auto bid = order(0, 1);
    require(!source.consume(completion(1, 1, 1), std::span(bid).first(31)),
            "Partial DMA record accepted");
    require(!source.rearm(session, 0) && source.next_sequence() == 1 && book.size() == 0,
            "Invalid rearm changed the checkpoint");
    auto ask = order(0, 1, 101);
    std::fill_n(ask.begin(), 8, 0xff);
    ask[26] = 0;
    require(source.rearm(session, 1) && source.consume(completion(1, 2, 2), pair(bid, ask)),
            "Exact-capacity batch with boundary IDs rejected");
    require(book.size() == 2 && book.best_bid().price == 100 && book.best_ask().price == 101 &&
            book.contains_id(0) && book.contains_id(UINT64_MAX), "Incorrect bid or ask after recovery");

    nexus::hw::FpgaBookSource bounded(book, session, 3, 1);
    require(!bounded.consume(completion(3, 2, 2), pair(order(5, 2), order(6, 2))) && !bounded.ready() &&
            bounded.next_sequence() == 3 && book.size() == 2, "Scratch extent exceeded");
}
}  // namespace

int main() {
    test_source_recovery();
    hft::FeedBook book(1, 90, 3);
    nexus::hw::FpgaBookSource source(book, session, 1, 2);
    require(source.consume(completion(1, 3, 0), {}), "Administrative packet rejected");
    require(source.consume(completion(4, 0, 0), {}), "Heartbeat rejected");
    require(source.consume(completion(4, 2, 2), pair(order(7, 1), order(9, 2))),
            "Valid mixed-instrument batch rejected");
    require(source.next_sequence() == 6 && book.size() == 1 && book.best_bid().qty == 10,
            "Incorrect book or sequence after filtering");
    require(!source.consume(completion(6, 2, 2), pair(order(8, 1), order(7, 1))),
            "Duplicate against a resting order accepted");
    require(!book.contains_id(8) && book.contains_id(7) && source.next_sequence() == 6,
            "Late error partially applied its batch");
    check_rejection(order(7, 1), 2, "Intra-packet duplicate accepted");
    check_rejection(order(8, 1), 1, "Order pool capacity ignored");
    check_rejection(order(8, 1, 89), 2, "Out-of-window order accepted");
    auto damaged = order(8, 1);
    damaged[31] = 1;
    check_rejection(damaged, 2, "Nonzero reserved byte accepted");
}
