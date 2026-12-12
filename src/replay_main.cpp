#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "nexus/md/feed_book.h"
#include "nexus/replay/capture.h"
#include "nexus/replay/snapshot.h"

namespace {
using nexus::replay::Packet;
using nexus::replay::Snapshot;

struct Options {
    std::filesystem::path input;
    std::filesystem::path recovery;
    std::filesystem::path snapshot_in;
    std::filesystem::path snapshot_out;
    std::optional<std::uint32_t> base;
    std::optional<std::uint32_t> capacity;
    std::optional<std::uint16_t> locate;
    std::optional<std::uint64_t> next;
    bool event_quotes{false};
};

template <class T>
T number(std::string_view value, std::string_view option) {
    std::uint64_t parsed = 0;
    const auto result = std::from_chars(value.data(), value.data() + value.size(), parsed);
    if (result.ec != std::errc{} || result.ptr != value.data() + value.size() ||
        parsed > std::numeric_limits<T>::max())
        throw std::runtime_error("Invalid numeric value for " + std::string(option));
    return static_cast<T>(parsed);
}

Options options(int argc, char** argv) {
    Options result;
    for (int i = 1; i < argc; ++i) {
        const std::string_view option(argv[i]);
        if (option == "--event-quotes") {
            result.event_quotes = true;
            continue;
        }
        const auto value = [&]() -> std::string_view {
            if (i + 1 == argc || argv[i + 1][0] == '\0')
                throw std::runtime_error("Missing value for " + std::string(option));
            return argv[++i];
        };
        if (option == "--input") result.input = value();
        else if (option == "--recovery") result.recovery = value();
        else if (option == "--snapshot-in") result.snapshot_in = value();
        else if (option == "--snapshot-out") result.snapshot_out = value();
        else if (option == "--base-price") result.base = number<std::uint32_t>(value(), option);
        else if (option == "--capacity") result.capacity = number<std::uint32_t>(value(), option);
        else if (option == "--locate") result.locate = number<std::uint16_t>(value(), option);
        else if (option == "--start-sequence") result.next = number<std::uint64_t>(value(), option);
        else throw std::runtime_error("Unknown replay option: " + std::string(option));
    }
    if (result.input.empty()) throw std::runtime_error("--input is required");
    if (result.next && *result.next == 0) throw std::runtime_error("Sequence zero is invalid");
    if (result.capacity && *result.capacity > nexus::replay::snapshot_detail::maximum_capacity)
        throw std::runtime_error("Order capacity exceeds the pool limit");
    return result;
}

Snapshot initial_state(const Options& opts) {
    Snapshot state;
    if (!opts.snapshot_in.empty()) {
        state = nexus::replay::read_snapshot(opts.snapshot_in);
        if ((opts.base && *opts.base != state.base_price) ||
            (opts.capacity && *opts.capacity != state.capacity) ||
            (opts.locate && *opts.locate != state.locate) ||
            (opts.next && *opts.next != state.next_sequence))
            throw std::runtime_error("CLI configuration conflicts with snapshot");
    } else {
        state.base_price = opts.base.value_or(state.base_price);
        state.capacity = opts.capacity.value_or(state.capacity);
        state.locate = opts.locate.value_or(state.locate);
        state.next_sequence = opts.next.value_or(state.next_sequence);
    }
    return state;
}

void validate_output_path(const Options& opts) {
    if (opts.snapshot_out.empty()) return;
    const auto filename = opts.snapshot_out.filename();
    if (filename.empty() || filename == "." || filename == ".." ||
        std::filesystem::is_directory(opts.snapshot_out))
        throw std::runtime_error("Snapshot output must name a file");
    for (const auto& input : {opts.input, opts.recovery}) {
        if (input.empty()) continue;
        if (std::filesystem::weakly_canonical(opts.snapshot_out) ==
            std::filesystem::weakly_canonical(input) ||
            (std::filesystem::exists(opts.snapshot_out) && std::filesystem::exists(input) &&
             std::filesystem::equivalent(opts.snapshot_out, input)))
            throw std::runtime_error("Snapshot output aliases an input capture");
    }
}

}  // namespace

namespace nexus::replay {

class Replay {
    struct PendingEvent {
        hft::ItchOrderEvent order;
        std::uint64_t sequence;
    };

public:
    explicit Replay(Snapshot initial, bool event_quotes)
        : state_(std::move(initial)),
          committed_(state_.locate, state_.base_price, state_.capacity),
          staging_(state_.locate, state_.base_price, state_.capacity), event_quotes_(event_quotes) {
        if (!state_.orders.empty()) {
            // Keep the decoded checkpoint only until both live books own it.
            std::vector<hft::RestingOrder> orders;
            orders.swap(state_.orders);
            if (!committed_.load_initial_orders(orders) || !staging_.load_initial_orders(orders))
                throw std::runtime_error("Snapshot cannot initialize the book");
        }
        events_.reserve(kMaxPacketOrderEvents);
        market_.reserve(kMaxDatagramBytes / 14);
    }

    std::uint64_t next() const noexcept { return state_.next_sequence; }

    void check_session(const Packet& packet) const {
        if (state_.ended && !(packet.count == nexus::replay::kEndSessionCount &&
            packet.first == next() && packet.session == state_.session))
            throw std::runtime_error("Packet received after end of session");
        if (state_.session_bound && packet.session != state_.session)
            throw std::runtime_error("MoldUDP64 session mismatch");
    }

    void gap(const Packet& held) {
        check_session(held);
        bind(held);
        stale_ = true;
        emit("gap", held.first);
    }

    void process(const Packet& packet, bool closes_gap = false) {
        check_session(packet);
        if (packet.first > next()) throw std::runtime_error("Unrepaired sequence gap");
        const auto consumed = next() - packet.first;
        const bool terminal = packet.count == nexus::replay::kEndSessionCount;
        if (terminal && consumed != 0)
            throw std::runtime_error("End-of-session sequence precedes committed state");
        const bool duplicate = consumed != 0 && consumed >= packet.count;
        const auto skip = static_cast<std::size_t>(std::min<std::uint64_t>(consumed, packet.messages.size()));
        // Validate the retransmitted prefix without replaying its transitions.
        events_.clear();
        market_.clear();
        auto symbol = state_.market.symbol;
        for (std::size_t i = 0; i != packet.messages.size(); ++i) {
            const auto message = packet.messages[i];
            if (message.empty()) continue;
            hft::ItchOrderEvent order;
            const auto parsed = hft::parse_itch_order_event(
                reinterpret_cast<const char*>(message.data()), message.size(), order);
            if (parsed == hft::ItchParseResult::Invalid)
                throw std::runtime_error("Invalid ITCH message at sequence " + std::to_string(packet.first + i));
            if (parsed == hft::ItchParseResult::Skipped) {
                const hft::MarketEvent info{message, packet.first + i};
                if (!info.supported() || (!info.persistent() && !event_quotes_)) continue;
                if (info.type() != 'S' && info.locate() != state_.locate) continue;
                if (!info.valid_fields())
                    throw std::runtime_error("Invalid ITCH status at sequence " + std::to_string(info.sequence));
                if (i < skip) continue;
                if (info.persistent()) {
                    if (!hft::matches_stock(symbol, info.data() + 11))
                        throw std::runtime_error("ITCH symbol mismatch at sequence " + std::to_string(info.sequence));
                    std::memcpy(symbol.data(), info.data() + 11, symbol.size());
                }
                market_.push_back(info);
                continue;
            }
            if (i < skip) continue;
            if (order.locate == state_.locate && (order.type == 'A' || order.type == 'F') &&
                !hft::matches_stock(symbol, reinterpret_cast<const char*>(message.data()) + 24))
                throw std::runtime_error("ITCH symbol mismatch at sequence " + std::to_string(packet.first + i));
            const auto result = staging_.apply_parsed(order);
            if (result == hft::IngestResult::Invalid)
                throw std::runtime_error("Invalid ITCH message or book transition at sequence " +
                                         std::to_string(packet.first + i));
            if (result == hft::IngestResult::Applied) events_.push_back({order, packet.first + i});
        }
        if (!duplicate) bind(packet);
        if (terminal) state_.ended = true;
        // The retained suffix has validated. A known session end takes effect
        // before publishing recovery at that sequence.
        if (closes_gap) {
            stale_ = false;
            emit("recovered");
        }
        if (duplicate) {
            emit("duplicate");
            return;
        }
        if (packet.messages.empty()) {
            emit(terminal ? "end" : "heartbeat");
            return;
        }
        auto info = market_.begin();
        const auto publish_before = [&](std::uint64_t limit) {
            while (info != market_.end() && info->sequence < limit) {
                info->apply(state_.market);
                if (event_quotes_)
                    hft::write_market_event(&std::cout, *info, state_.market,
                                            state_.session_bound && !stale_ && !state_.ended);
                ++info;
            }
        };
        for (const auto& event : events_) {
            publish_before(event.sequence);
            if (committed_.apply_parsed(event.order) != hft::IngestResult::Applied)
                throw std::logic_error("Replay staging invariant failed");
            if (event_quotes_) {
                state_.next_sequence = event.sequence + 1;
                emit("event", {}, event.sequence);
            }
        }
        state_.next_sequence = packet.first + packet.count;
        publish_before(state_.next_sequence);
        emit("packet");
    }

    void emit(std::string_view event, std::optional<std::uint64_t> missing_end = {},
              std::optional<std::uint64_t> sequence = {}) const {
        std::cout << "{\"event\":\"" << event << "\",\"valid\":"
                  << ((state_.session_bound && !stale_ && !state_.ended) ? "true" : "false")
                  << ",\"session\":\"" << nexus::replay::session_hex(state_.session)
                  << "\",\"session_bound\":" << (state_.session_bound ? "true" : "false")
                  << ",\"next_sequence\":" << next() << ",\"orders\":" << committed_.size();
        quote("bid", committed_.best_bid());
        quote("ask", committed_.best_ask());
        if (state_.market != hft::MarketState{}) hft::write_market_state(std::cout, state_.market);
        if (sequence) std::cout << ",\"sequence\":" << *sequence;
        if (missing_end)
            std::cout << ",\"request_first\":" << next()
                      << ",\"request_count\":" << (*missing_end - next());
        std::cout << "}\n";
        if (!std::cout) throw std::runtime_error("Cannot write replay output");
    }

    void fail() {
        stale_ = true;
        emit("error");
    }

    Snapshot checkpoint() const {
        if (stale_) throw std::runtime_error("Cannot snapshot a stale book");
        Snapshot result = state_;
        result.orders = committed_.export_orders();
        return result;
    }

private:
    void bind(const Packet& packet) {
        if (!state_.session_bound) {
            state_.session = packet.session;
            state_.session_bound = true;
        }
    }

    static void quote(const char* side, const hft::BestQuote& quote) {
        std::cout << ",\"" << side << "\":";
        if (quote.valid)
            std::cout << "{\"price\":" << quote.price << ",\"quantity\":" << quote.qty << '}';
        else
            std::cout << "null";
    }

    Snapshot state_;
    hft::FeedBook committed_;
    hft::FeedBook staging_;
    std::vector<PendingEvent> events_;
    std::vector<hft::MarketEvent> market_;
    bool stale_{false};
    bool event_quotes_{false};
};

}  // namespace nexus::replay

namespace {
using nexus::replay::Replay;

void run(const Options& opts, Replay& replay) {
    std::ifstream input(opts.input, std::ios::binary);
    if (!input) throw std::runtime_error("Cannot open input capture");
    std::ifstream recovery;
    if (!opts.recovery.empty()) {
        recovery.open(opts.recovery, std::ios::binary);
        if (!recovery) throw std::runtime_error("Cannot open recovery capture");
    }
    replay.emit("start");
    std::vector<std::uint8_t> bytes;
    std::vector<std::uint8_t> recovery_bytes;
    Packet packet, repair;
    while (nexus::replay::read_datagram(input, bytes)) {
        nexus::replay::parse_packet(bytes, packet);
        const bool gap = packet.first > replay.next();
        if (gap) {
            // The future packet and its borrowed message spans remain alive
            // while a separate buffer supplies the missing range.
            replay.gap(packet);
            if (!recovery.is_open()) throw std::runtime_error("Sequence gap requires --recovery");
            while (replay.next() < packet.first) {
                if (!nexus::replay::read_datagram(recovery, recovery_bytes))
                    throw std::runtime_error("Recovery capture does not fill the requested range");
                nexus::replay::parse_packet(recovery_bytes, repair);
                if (repair.count == nexus::replay::kEndSessionCount)
                    throw std::runtime_error("End of session inside missing range");
                if (packet.count == nexus::replay::kEndSessionCount && repair.count != 0 &&
                    repair.first + repair.count > packet.first)
                    throw std::runtime_error("Recovery extends beyond end of session");
                replay.process(repair);
            }
        }
        replay.process(packet, gap);
    }
    if (!opts.snapshot_out.empty())
        nexus::replay::write_snapshot_atomic(opts.snapshot_out, replay.checkpoint());
    replay.emit("complete");
}
}  // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--help") {
        std::cout << "Usage: hft_replay --input CAPTURE [--recovery CAPTURE]\n"
                     "       [--snapshot-in FILE] [--snapshot-out FILE]\n"
                     "       [--locate N] [--base-price N] [--capacity N] [--start-sequence N]\n"
                     "       [--event-quotes]\n"
                     "Capture: repeated BE32 length + raw MoldUDP64 UDP payload.\n"
                     "Defaults: locate=1, base-price=0, capacity=65536, start-sequence=1.\n"
                     "Snapshot configuration overrides defaults; explicit options must match.\n"
                     "JSON lines report committed BBO and validity; errors return status 2.\n";
        return 0;
    }
    std::unique_ptr<Replay> replay;
    try {
        const auto opts = options(argc, argv);
        validate_output_path(opts);
        replay = std::make_unique<Replay>(initial_state(opts), opts.event_quotes);
        run(opts, *replay);
        return 0;
    } catch (const std::exception& error) {
        if (replay) {
            try { replay->fail(); }
            catch (const std::exception&) { }
        }
        std::cerr << "Replay error: " << error.what() << '\n';
        return 2;
    }
}
