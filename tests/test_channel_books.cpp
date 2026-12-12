#include <array>
#include <cstdio>
#include <cstdlib>
#include <limits>

#include "nexus/replay/dual_feed.h"

namespace {
using Bytes = std::vector<std::uint8_t>;
const std::array configs{hft::BookConfig{1, 0, 32}, hft::BookConfig{2, 0, 32}};
const hft::DualFeed::Time now{};
constexpr auto budget = std::chrono::milliseconds(20);

void check(bool ok, const char* message) {
    if (!ok) { std::fprintf(stderr, "%s\n", message); std::abort(); }
}
template<class Fn> void rejected(Fn fn, const char* message) {
    try { fn(); } catch (const std::runtime_error&) { return; }
    check(false, message);
}
Bytes add(std::uint16_t locate, std::uint64_t id, bool buy = true) {
    Bytes b(36);
    const char stock[8] = {'M','O','L','D',' ',' ',' ',' '};
    hft::encode_add_order(reinterpret_cast<char*>(b.data()), locate, 0, id, buy, 3, stock, buy ? 99 : 101);
    return b;
}
Bytes frame(std::uint64_t seq, std::initializer_list<Bytes> body, bool end = false) {
    Bytes bytes(20);
    auto* p = reinterpret_cast<char*>(bytes.data());
    std::memcpy(p, "SESSION001", 10);
    hft::store_be<std::uint64_t>(p + 10, seq);
    hft::store_be<std::uint16_t>(p + 18, end ? 0xffff : static_cast<std::uint16_t>(body.size()));
    for (const auto& m : body) {
        bytes.push_back(static_cast<std::uint8_t>(m.size() >> 8));
        bytes.push_back(static_cast<std::uint8_t>(m.size()));
        bytes.insert(bytes.end(), m.begin(), m.end());
    }
    return bytes;
}

void atomic_channel() {
    hft::ChannelBooks books(configs);
    check(books.consume(frame(1, {add(1, 7), add(2, 7, false), add(9, 7), {}})) == hft::ChannelResult::Committed,
          "Mixed-locate packet rejected");
    check(books.valid() && books.next_sequence() == 5 && books.book(1).best_bid().qty == 3 &&
          books.book(2).best_ask().qty == 3, "Channel cursor or routing diverged");
    check(books.consume(frame(3, {add(9, 7), {}, add(1, 8)})) == hft::ChannelResult::Committed &&
          books.next_sequence() == 6, "Overlap suffix not applied");
    rejected([&]{ books.consume(frame(6, {add(1, 10), add(2, 7)})); }, "Invalid second book accepted");
    check(!books.valid() && books.next_sequence() == 6 && !books.book(1).contains_id(10),
          "Late invalid transition escaped staging");
    rejected([&]{ books.consume(frame(6, {add(1, 10)})); }, "Poisoned staging reused");
}
void market_publication() {
    hft::ChannelBooks books(configs);
    Bytes directory(39), halt(25), venue(21);
    directory[0] = 'R';
    halt[0] = 'H';
    venue[0] = 'h';
    for (auto* message : {&directory, &halt, &venue}) {
        (*message)[2] = 1;
        std::memcpy(message->data() + 11, "MOLD    ", 8);
    }
    halt[19] = 'H';
    venue[19] = 'B';
    venue[20] = 'H';
    struct Context {
        hft::ChannelBooks& books;
        unsigned calls{};
    } result{books};
    books.set_market_listener([](void* p, const hft::MarketEvent& event,
                                 const hft::MarketState& state, bool current) noexcept {
        auto& c = *static_cast<Context*>(p);
        ++c.calls;
        check(current && event.sequence == c.calls, "Market event cursor mismatch");
        check(state.operational[1] == (event.type() == 'h' ? 'H' : 0), "Wrong event state");
        const auto snapshot = c.books.checkpoint(1);
        check(snapshot.next_sequence == 5 && snapshot.market.operational[1] == 'H' &&
              snapshot.orders.size() == 1, "Partial checkpoint escaped a market callback");
    }, &result);
    books.consume(frame(1, {directory, halt, venue, add(1, 5)}));
    check(result.calls == 3 && books.market(1).trading == 'H', "Market state lost");

    hft::ChannelBooks other(configs);
    hft::DualFeed feed(other, 2, budget);
    auto wrong = directory;
    wrong[11] = 'Z';
    check(!feed.push(hft::FeedLine::A, frame(1, {wrong, halt}), now), "Mixed symbols accepted");
    check(feed.push(hft::FeedLine::B, frame(1, {directory, halt}), now) && feed.valid(),
          "Malformed copy poisoned the replacement ticker");
    feed.note_receive_loss(hft::FeedLine::A, now);
    hft::ChannelBooks incompatible(configs, 3);
    incompatible.consume(frame(3, {wrong}));
    rejected([&]{ feed.restore(incompatible, now, true); }, "Snapshot changed the stock directory");
}
void packet_publication() {
    struct Result {
        unsigned calls{};
        std::size_t count{};
        std::uint64_t next{};
        std::array<hft::QuoteChange, 2> changes{};
    } result;
    hft::ChannelBooks books(configs);
    books.set_quote_listener([](void* context, std::uint64_t next,
                                std::span<const hft::QuoteChange> changes) noexcept {
        auto& out = *static_cast<Result*>(context);
        ++out.calls;
        out.count = changes.size();
        out.next = next;
        check(changes.size() <= out.changes.size(), "Published too many locates");
        std::copy(changes.begin(), changes.end(), out.changes.begin());
    }, &result);
    books.consume(frame(1, {add(2, 1), add(1, 1, false), add(2, 2)}));
    check(result.calls == 1 && result.count == 2 && result.next == 4 &&
          result.changes[0].locate == 2 && result.changes[0].bid.qty == 6 &&
          result.changes[1].locate == 1 && result.changes[1].ask.qty == 3, "Partial packet publication");
    books.consume(frame(4, {add(9, 7), {}}));
    rejected([&]{ books.consume(frame(6, {add(1, 3), add(2, 1)})); }, "Expected late rejection");
    check(result.calls == 1 && books.next_sequence() == 6 && !books.book(1).contains_id(3),
          "No-op or rejected packet triggered a quotation");
}
void overlap_and_repair() {
    hft::ChannelBooks books(configs), golden(configs);
    hft::DualFeed feed(books, 4, budget);
    feed.push(hft::FeedLine::A, frame(1, {add(1, 10)}), now);
    const auto later = frame(4, {add(2, 21, false), add(1, 12)});
    feed.push(hft::FeedLine::A, later, now);
    feed.push(hft::FeedLine::B, later, now);
    check(feed.waiting() && !feed.valid() && books.next_sequence() == 2, "Forward gap published a valid quote");
    feed.push(hft::FeedLine::B, frame(1, {add(1, 10), add(2, 20, false), add(1, 11), add(2, 21, false)}),
              now + budget / 2);
    golden.consume(frame(1, {add(1, 10), add(2, 20, false), add(1, 11), add(2, 21, false), add(1, 12)}));
    for (const auto c : configs)
        check(books.book(c.locate).export_orders() == golden.book(c.locate).export_orders(),
              "Repacketized feeds changed FIFO state");
    check(feed.valid() && books.next_sequence() == 6 && feed.stats().gaps == 1 &&
          feed.stats().healed_with_alternate == 1 && feed.stats().duplicates == 1, "Incorrect A/B gap counters");
}
void terminal_and_corruption() {
    hft::ChannelBooks books(configs);
    hft::DualFeed feed(books, 3, budget);
    feed.push(hft::FeedLine::A, frame(1, {add(1, 1), Bytes{'S'}}), now);
    check(feed.waiting() && !feed.valid() && books.book(1).size() == 0, "Bad final ITCH block was partially applied");
    feed.push(hft::FeedLine::B, frame(1, {add(1, 1), add(1, 2)}), now);
    check(feed.valid() && books.book(1).size() == 2, "Intact redundant copy did not heal damage");
    feed.push(hft::FeedLine::A, frame(4, {}, true), now);
    feed.push(hft::FeedLine::B, frame(4, {}), now);
    check(!feed.valid() && !books.ended(), "Future EOS made the channel tradable");
    feed.push(hft::FeedLine::Repair, frame(3, {add(2, 1, false)}), now + budget);
    check(books.ended() && !feed.waiting() && !feed.valid() && books.next_sequence() == 4,
          "Repair did not retire held EOS");
}
void bounded_reorder() {
    hft::ChannelBooks books(configs);
    hft::DualFeed feed(books, 1, budget);
    feed.push(hft::FeedLine::A, frame(3, {add(1, 3)}), now);
    rejected([&]{ feed.push(hft::FeedLine::A, frame(5, {add(1, 5)}), now); }, "Reorder window grew past capacity");
    check(!books.valid() && books.next_sequence() == 1, "Overflow published an uncommitted message");
    hft::ChannelBooks other(configs);
    hft::DualFeed timer(other, 1, budget);
    timer.push(hft::FeedLine::A, frame(3, {}), now);
    check(!timer.expired(now) && timer.expired(now + budget), "Gap timeout boundary incorrect");
    rejected([&]{ timer.push(hft::FeedLine::B, frame(1, {add(1, 1)}), now + budget); }, "Expired gap healed silently");
}
void early_repair_thresholds() {
    hft::ChannelBooks books(configs);
    hft::DualFeed feed(books, 4, budget);
    const auto later = frame(3, {add(1, 3)});
    feed.push(hft::FeedLine::A, later, now);
    feed.push(hft::FeedLine::B, later, now);
    check(!feed.repair_pressure(2, 4), "Redundant copy advanced repair pressure");
    feed.push(hft::FeedLine::A, frame(4, {add(1, 4)}), now + budget / 2);
    check(feed.repair_pressure(2, 10) && feed.repair_pressure(4, 4) &&
          !feed.repair_pressure(3, 5) && feed.deadline() == now + budget,
          "Repair threshold or original deadline changed");
    feed.push(hft::FeedLine::B, frame(1, {add(1, 1), add(1, 2)}), now + budget / 2);
    check(!feed.repair_pressure(1, 1) && feed.valid(), "Healed gap still requires repair");
    feed.push(hft::FeedLine::B, frame(13, {}), now + budget);
    check(feed.repair_pressure(4, 8) && !feed.repair_pressure(1, 9),
          "Heartbeat did not advance only the message frontier");
    feed.hold_for_checkpoint();
    check(!feed.repair_pressure(1, 1), "Checkpoint handoff triggered another request");
}
void bounded_checkpoint_tail() {
    hft::ChannelBooks books(configs);
    hft::DualFeed feed(books, 2, budget);
    feed.note_receive_loss(hft::FeedLine::A, now);
    feed.hold_for_checkpoint();
    Bytes status(25);
    status[0] = 'H';
    status[2] = 1;
    status[19] = '?';
    check(!feed.push(hft::FeedLine::A, frame(3, {status}), now) && feed.stats().peak_pending == 0,
          "Malformed trading status entered the checkpoint tail");
    for (auto seq : {3u, 4u, 5u, 2u, 5u})
        feed.push(hft::FeedLine::A, frame(seq, {add(1, seq)}), now);
    feed.push(hft::FeedLine::B, frame(6, {}, true), now);
    check(feed.stats().handoff_discards == 3 && feed.stats().duplicates == 1 &&
          feed.stats().peak_pending == 2 && !feed.valid(), "Checkpoint failed to retain the latest bounded tail");
    hft::ChannelBooks replacement(configs, 4);
    replacement.consume(frame(4, {}));
    feed.restore(replacement, now, true);
    const auto range = feed.missing_range();
    check(!feed.valid() && range && range->first == 4 && range->count == 1,
          "A discarded prefix was published without repair");
    feed.push(hft::FeedLine::Repair, frame(4, {add(1, 4)}), now);
    check(!feed.waiting() && books.ended() && books.next_sequence() == 6 && books.book(1).contains_id(5),
          "Checkpoint repair lost a held payload or end marker");

    hft::ChannelBooks terminal(configs);
    hft::DualFeed one(terminal, 1, budget);
    one.note_receive_loss(hft::FeedLine::A, now);
    one.hold_for_checkpoint();
    one.push(hft::FeedLine::A, frame(4, {}, true), now);
    one.push(hft::FeedLine::B, frame(3, {add(1, 3)}), now);
    hft::ChannelBooks at_end(configs, 4);
    at_end.consume(frame(4, {}));
    one.restore(at_end, now, true);
    check(terminal.ended() && !one.waiting() && one.stats().handoff_discards == 1,
          "Late data displaced the only end marker");

    hft::ChannelBooks overlap(configs);
    hft::DualFeed ranges(overlap, 1, budget);
    ranges.note_receive_loss(hft::FeedLine::A, now);
    ranges.hold_for_checkpoint();
    ranges.push(hft::FeedLine::A, frame(5, {add(1, 5), add(1, 6), add(1, 7)}), now);
    ranges.push(hft::FeedLine::B, frame(6, {add(1, 6)}), now);
    ranges.push(hft::FeedLine::B, frame(5, {add(1, 5)}), now);
    hft::ChannelBooks spin(configs, 5);
    spin.consume(frame(5, {}));
    ranges.restore(spin, now, true);
    check(ranges.valid() && overlap.next_sequence() == 8 && overlap.book(1).size() == 3,
          "A shorter copy displaced the complete retained range");
}
void partial_repair_and_slot_reuse() {
    hft::ChannelBooks books(configs);
    hft::DualFeed feed(books, 4, budget);
    const auto pair = frame(7, {add(1, 7), add(1, 8)});
    feed.push(hft::FeedLine::A, frame(3, {add(1, 3)}), now);
    feed.push(hft::FeedLine::A, pair, now);
    feed.push(hft::FeedLine::A, frame(6, {add(1, 6)}), now);
    feed.push(hft::FeedLine::A, frame(5, {add(1, 5)}), now);
    feed.push(hft::FeedLine::B, pair, now);
    const auto first = feed.missing_range();
    check(first && first->first == 1 && first->count == 2 && feed.stats().duplicates == 1,
          "Full window rejected a redundant copy or requested an overlapping repair");
    feed.push(hft::FeedLine::Repair, frame(1, {add(1, 1), add(1, 2)}), now);
    const auto second = feed.missing_range();
    check(second && second->first == 4 && second->count == 1 && !feed.valid(),
          "Partial repair skipped the next gap");
    // The freed lowest slot still precedes the longer packet at the same cursor.
    feed.push(hft::FeedLine::B, frame(7, {add(1, 7)}), now);
    feed.push(hft::FeedLine::Repair, frame(4, {add(1, 4)}), now);
    check(feed.valid() && !feed.waiting() && books.next_sequence() == 9 && books.book(1).size() == 8 &&
          feed.stats().duplicates == 1 && feed.stats().peak_pending == 4,
          "Slot reuse changed the replay order or dropped a pending suffix");
}
void unknown_extent() {
    hft::ChannelBooks books(configs);
    hft::DualFeed feed(books, 2, budget);
    feed.push(hft::FeedLine::A, Bytes{2, 5}, now);
    feed.push(hft::FeedLine::B, frame(1, {}), now);
    feed.push(hft::FeedLine::B, frame(1, {add(1, 4)}), now);
    check(feed.waiting() && !feed.valid(), "Old heartbeat cleared an unknown loss interval");
    check(!books.valid(), "Unbounded loss leaked a valid channel");
    rejected([&]{ (void)books.checkpoint(1); }, "Saved a checkpoint across unbounded loss");
    feed.push(hft::FeedLine::B, frame(2, {}, true), now);
    check(!feed.waiting() && books.ended(), "Contiguous terminal frontier did not retire unknown loss");
    check(books.checkpoint(1).ended, "Contiguous end did not release the checkpoint");
}
void snapshot_subscription_boundary() {
    hft::ChannelBooks books(configs);
    hft::DualFeed feed(books, 4, budget);
    feed.push(hft::FeedLine::A, frame(3, {add(2, 11)}), now);
    const std::array wrong{hft::BookConfig{1, 0, 32}, hft::BookConfig{3, 0, 32}};
    hft::ChannelBooks incompatible(wrong, 3);
    incompatible.consume(frame(3, {}));
    rejected([&]{ feed.restore(incompatible, now); }, "Recovery changed the subscription set");
    check(feed.waiting() && books.next_sequence() == 1 && books.book(2).size() == 0,
          "Rejected checkpoint changed the old book");
    hft::ChannelBooks correct(configs, 3);
    correct.consume(frame(3, {}));
    feed.restore(correct, now);
    check(feed.valid() && books.next_sequence() == 4 && books.book(2).contains_id(11),
          "Checkpoint did not apply its pending suffix");
    check(!correct.valid() && correct.next_sequence() == 1 && correct.book(2).size() == 0,
          "Checkpoint swap left an unusable retired book");
}
}  // namespace

int main() {
    atomic_channel();
    market_publication();
    packet_publication();
    overlap_and_repair();
    terminal_and_corruption();
    bounded_reorder();
    early_repair_thresholds();
    bounded_checkpoint_tail();
    partial_repair_and_slot_reuse();
    unknown_extent();
    snapshot_subscription_boundary();
}
