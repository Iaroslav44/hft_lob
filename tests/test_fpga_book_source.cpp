#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>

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

template<std::size_t N>
auto pair(const std::array<std::uint8_t, N>& a, const std::array<std::uint8_t, N>& b) {
    std::array<std::uint8_t, 2 * N> out{};
    std::copy(a.begin(), a.end(), out.begin());
    std::copy(b.begin(), b.end(), out.begin() + N);
    return out;
}

using LifecycleBytes = std::array<std::uint8_t, 40>;

LifecycleBytes event(char type, std::uint8_t id, std::uint8_t offset) {
    LifecycleBytes r{};
    r[0] = id;
    r[14] = static_cast<std::uint8_t>(type);
    r[15] = 2;
    r[32] = 1;
    r[36] = offset;
    return r;
}

struct QuoteLog {
    unsigned calls{};
    std::uint64_t next{};
    std::size_t count{};
    std::array<hft::QuoteChange, 2> changes{};
    static void record(void* context, std::uint64_t next, std::span<const hft::QuoteChange> image) noexcept {
        auto& log = *static_cast<QuoteLog*>(context);
        require(image.size() <= log.changes.size(), "Quote callback overflow");
        std::copy(image.begin(), image.end(), log.changes.begin());
        ++log.calls;
        log.next = next;
        log.count = image.size();
    }
};

void test_lifecycle_transactions() {
    constexpr std::array configs{hft::BookConfig{1, 0, 1}, hft::BookConfig{2, 0, 1}};
    hft::ChannelBooks channel(configs, 1);
    QuoteLog log;
    channel.set_quote_listener(QuoteLog::record, &log);
    nexus::hw::FpgaLifecycleChannelSource source(channel, session, 2);
    auto a = event('A', 7, 0);
    a[34] = 1;
    a[16] = 100;
    a[20] = 10;
    auto e = event('E', 7, 1);
    e[20] = 4;
    require(source.consume(completion(1, 2, 2), pair(a, e), true) && channel.book(1).best_bid().qty == 6 &&
            log.calls == 1 && log.next == 3 && log.count == 1 && log.changes[0].bid.qty == 6,
            "A dependent execution was lost after Add");

    auto u = event('U', 7, 0);
    u[24] = 9;
    u[16] = 101;
    u[20] = 3;
    auto second = a;
    second[0] = 9;
    second[32] = 2;
    second[16] = 195;
    second[36] = 1;
    require(source.consume(completion(3, 2, 2), pair(u, second), true) &&
            !channel.book(1).contains_id(7) && channel.book(1).contains_id(9) && channel.book(2).contains_id(9),
            "Replacement at full capacity or identical ID on a second locate failed");
    require(log.calls == 2 && log.next == 5 && log.count == 2 &&
            log.changes[0].locate == 1 && log.changes[0].bid.price == 101 && log.changes[0].bid.qty == 3 &&
            log.changes[1].locate == 2 && log.changes[1].bid.price == 195 && log.changes[1].bid.qty == 10,
            "Changed quotes from two locates did not arrive in one callback");

    const std::array checkpoint{channel.checkpoint(1), channel.checkpoint(2)};
    auto x = event('X', 9, 0);
    x[20] = 1;
    auto missing = event('D', 8, 1);
    missing[32] = 2;
    require(!source.consume(completion(5, 2, 2), pair(x, missing), true) && !channel.valid() && !source.ready() &&
            source.next_sequence() == 5 && channel.book(1).export_orders() == checkpoint[0].orders &&
            channel.book(2).export_orders() == checkpoint[1].orders && log.calls == 2 &&
            !source.consume(completion(5, 1, 1), x, true),
            "A failed transition on the second locate published a partial packet");

    auto d = event('D', 9, 1);
    d[32] = 2;
    for (auto field : {15, 34, 35, 36, 38}) {
        hft::ChannelBooks restarted(configs, 5, checkpoint);
        nexus::hw::FpgaLifecycleChannelSource recovered(restarted, session, 2);
        restarted.set_quote_listener(QuoteLog::record, &log);
        auto invalid = d;
        invalid[field] = field == 36 ? 0 : 4;
        require(!recovered.consume(completion(5, 2, 2), pair(x, invalid), true) && !restarted.valid() &&
                restarted.next_sequence() == 5 && restarted.book(1).best_bid().qty == 3 &&
                restarted.book(2).best_bid().qty == 10 && log.calls == 2,
                "Malformed lifecycle record changed a public book or callback");
    }
    hft::ChannelBooks restarted(configs, 5, checkpoint);
    nexus::hw::FpgaLifecycleChannelSource recovered(restarted, session, 2);
    restarted.set_quote_listener(QuoteLog::record, &log);
    require(recovered.consume(completion(5, 2, 2), pair(x, d), true) && restarted.book(1).best_bid().qty == 2 &&
            restarted.book(2).size() == 0 && recovered.next_sequence() == 7 && log.calls == 3 &&
            log.next == 7 && log.count == 2, "Restart from the trusted multi-locate checkpoint failed");
}

bool checkpoint_refused(const hft::ChannelBooks& channel, std::uint16_t locate) {
    try {
        (void)channel.checkpoint(locate);
        return false;
    } catch (const std::runtime_error&) {
        return true;
    }
}

LifecycleBytes add(std::uint8_t id, std::uint8_t locate, std::uint8_t price) {
    auto r = event('A', id, 0);
    r[32] = locate;
    r[34] = 1;
    r[16] = price;
    r[20] = 10;
    return r;
}

void test_lifecycle_freshness() {
    constexpr std::array configs{hft::BookConfig{1, 0, 2}, hft::BookConfig{2, 0, 1}};
    hft::ChannelBooks channel(configs, 1);
    QuoteLog log;
    channel.set_quote_listener(QuoteLog::record, &log);
    nexus::hw::FpgaLifecycleChannelSource source(channel, session, 1);
    require(source.consume(completion(1, 1, 1), add(1, 1, 100), true) &&
            channel.valid() && log.calls == 1 && log.next == 2,
            "Initial BBO did not arrive at the current cursor");
    require(source.set_caught_up(2, false) && source.ready() && !channel.valid() &&
            source.next_sequence() == 2 && log.calls == 1 && checkpoint_refused(channel, 1),
            "A stale status at the current cursor left the book publishable");

    require(source.consume(completion(2, 1, 1), add(2, 1, 110), false) &&
            source.consume(completion(3, 1, 1), add(3, 2, 200), false) &&
            source.consume(completion(4, 1, 1), event('D', 2, 0), false) &&
            channel.book(1).best_bid().price == 100 && channel.book(2).best_bid().price == 200 &&
            source.next_sequence() == 5 && !channel.valid() && log.calls == 1 &&
            checkpoint_refused(channel, 2),
            "A coherent but stale prefix lost state or published a quote");

    require(source.set_caught_up(5, true) && channel.valid() && log.calls == 2 && log.next == 5 &&
            log.count == 1 && log.changes[0].locate == 2 && log.changes[0].bid.price == 200 &&
            log.changes[0].bid.qty == 10 && channel.checkpoint(2).next_sequence == 5,
            "Catch-up did not publish exactly the net BBO change at the latest cursor");
    require(source.set_caught_up(5, true) && log.calls == 2,
            "A repeated current status republished the previous BBO");

    require(source.consume(completion(5, 1, 1), add(4, 1, 120), false) &&
            !channel.valid() && log.calls == 2 &&
            source.consume(completion(6, 1, 0), {}, true) && channel.valid() &&
            log.calls == 3 && log.next == 7 && log.count == 1 &&
            log.changes[0].locate == 1 && log.changes[0].bid.price == 120,
            "A current administrative completion did not release the held BBO");
}

void test_lifecycle_checkpoint_session() {
    constexpr std::array configs{hft::BookConfig{1, 0, 1}};
    hft::ChannelBooks channel(configs);
    nexus::hw::FpgaLifecycleChannelSource source(channel, session, 1);
    require(source.consume(completion(1, 1, 1), add(1, 1, 100), true), "Could not establish a checkpoint");
    const std::array snapshots{channel.checkpoint(1)};
    hft::ChannelBooks restored(configs, 2, snapshots);
    auto foreign = session;
    ++foreign[0];
    try {
        nexus::hw::FpgaLifecycleChannelSource rejected(restored, foreign, 1);
        require(false, "Opened a DMA source for another checkpoint session");
    } catch (const std::invalid_argument&) {}
    require(restored.valid() && restored.checkpoint(1).session == session,
            "Rejected DMA source changed the restored book");
}

void test_lifecycle_record_limit() {
    constexpr std::array configs{hft::BookConfig{1, 0, 4}};
    hft::ChannelBooks channel(configs);
    nexus::hw::FpgaLifecycleChannelSource source(channel, session, 1);
    auto second = add(8, 2, 99);
    second[36] = 1;
    require(!source.consume(completion(1, 2, 2), pair(add(7, 1, 100), second), true) &&
            !source.ready() && channel.next_sequence() == 1 && channel.book(1).size() == 0,
            "Filtering an unsubscribed record bypassed the DMA queue limit");
}

void test_lifecycle_terminal_faults() {
    enum class Fault { StaleCursor, FutureCursor, Device, Transition };
    constexpr std::array configs{hft::BookConfig{1, 0, 1}};
    for (auto fault : {Fault::StaleCursor, Fault::FutureCursor, Fault::Device, Fault::Transition}) {
        hft::ChannelBooks channel(configs, 1);
        QuoteLog log;
        channel.set_quote_listener(QuoteLog::record, &log);
        nexus::hw::FpgaLifecycleChannelSource source(channel, session, 1);
        require(source.consume(completion(1, 1, 1), add(1, 1, 100), false) &&
                !channel.valid() && log.calls == 0, "Could not stage an unpublished BBO");
        switch (fault) {
        case Fault::StaleCursor:
            require(!source.set_caught_up(1, true), "Accepted an obsolete status cursor");
            break;
        case Fault::FutureCursor:
            require(!source.set_caught_up(3, true), "Accepted a status ahead of retirement");
            break;
        case Fault::Device:
            source.invalidate();
            break;
        case Fault::Transition:
            require(!source.consume(completion(2, 1, 1), event('D', 9, 0), true),
                    "A delete of an absent order passed validation");
            break;
        }
        require(!source.ready() && !channel.valid() && !source.set_caught_up(2, true) &&
                !source.consume(completion(2, 1, 0), {}, true) && source.next_sequence() == 2 &&
                checkpoint_refused(channel, 1) && log.calls == 0,
                "A terminal fault released a quote or allowed the old queue to resume");
    }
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

void test_batch_id_order() {
    hft::FeedBook book(1, 90, 8);
    nexus::hw::FpgaBookSource source(book, session, 1, 4);
    const auto ordered = pair(pair(order(0, 1), order(1, 1)), pair(order(2, 1), order(3, 1)));
    const auto mixed = pair(pair(order(7, 1), order(5, 1)), pair(order(6, 1), order(4, 1)));
    require(source.consume(completion(1, 4, 4), ordered) &&
            source.consume(completion(5, 4, 4), mixed), "Unique batch rejected");
    const auto fifo = book.export_orders();
    constexpr std::array expected{0U, 1U, 2U, 3U, 7U, 5U, 6U, 4U};
    require(fifo.size() == expected.size(), "Incorrect batch size");
    for (std::size_t i = 0; i < expected.size(); ++i)
        require(fifo[i].order_id == expected[i], "Duplicate check reordered the FIFO");

    hft::FeedBook empty(1, 90, 4);
    nexus::hw::FpgaBookSource other(empty, session, 1, 4);
    const auto repeated = pair(pair(order(7, 1), order(0, 1)), pair(order(4, 1), order(7, 1)));
    require(!other.consume(completion(1, 4, 4), repeated) && empty.size() == 0 &&
            other.next_sequence() == 1 && !other.ready(), "Non-adjacent duplicate was committed");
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
    test_batch_id_order();
    test_source_recovery();
    test_lifecycle_transactions();
    test_lifecycle_freshness();
    test_lifecycle_checkpoint_session();
    test_lifecycle_record_limit();
    test_lifecycle_terminal_faults();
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
