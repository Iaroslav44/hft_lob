#include <algorithm>
#include <chrono>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <sys/resource.h>

#include "nexus/md/channel_report.h"
#include "nexus/md/market_event.h"
#include "nexus/replay/history.h"

namespace {
using Clock = std::chrono::steady_clock;
using nexus::replay::HistoryReader;

struct Options {
    std::string path;
    std::set<std::string> symbols;
    std::uint64_t limit{};
    std::uint32_t capacity = hft::MAX_ORDERS - 1;
    bool depth{};
};

Options options(int argc, char** argv) {
    Options opts;
    for (int i = 1; i < argc; ++i) {
        const std::string_view key(argv[i]);
        if (++i == argc || !*argv[i]) throw std::invalid_argument("Missing history option value");
        if (key == "--input") opts.path = argv[i];
        else if (key == "--symbol") opts.symbols.emplace(argv[i]);
        else if (key == "--depth") {
            if (std::string_view(argv[i]) != "10") throw std::invalid_argument("Expected --depth 10");
            opts.depth = true;
        } else if (key == "--limit") {
            opts.limit = hft::channel_number<std::uint64_t>(argv[i]);
            if (!opts.limit) throw std::invalid_argument("Expected a positive record limit");
        } else if (key == "--capacity") {
            opts.capacity = hft::channel_number<std::uint32_t>(argv[i]);
            if (!opts.capacity || opts.capacity >= hft::MAX_ORDERS)
                throw std::invalid_argument("Invalid per-symbol order capacity");
        } else throw std::invalid_argument("Unknown history option");
    }
    if (opts.path.empty()) throw std::invalid_argument("--input is required");
    return opts;
}

[[noreturn]] void invalid(std::uint64_t record, const char* message) {
    throw std::runtime_error(std::string(message) + " at record " + std::to_string(record));
}

std::string_view ticker(const char* field) {
    std::string_view name(field, 8);
    while (!name.empty() && name.back() == ' ') name.remove_suffix(1);
    return name;
}

// Fold complete unsigned words in a fixed logical order, independent of
// host object layout. These digests are for replay comparisons.
struct Digest {
    std::uint64_t value = 14695981039346656037ULL;
    void add(std::uint64_t word) noexcept { value = (value ^ word) * 1099511628211ULL; }
    void quote(hft::BestQuote q) noexcept {
        add(q.valid);
        add(q.price);
        add(q.qty);
    }
};

std::ostream& operator<<(std::ostream& out, Digest digest) {
    return out << '"' << std::hex << std::setfill('0') << std::setw(16) << digest.value << std::dec << '"';
}

Digest fifo_digest(const hft::FeedBook& book) {
    Digest digest;
    for (const auto& o : book.export_orders()) {
        digest.add(o.order_id);
        digest.add(o.price);
        digest.add(o.qty);
        digest.add(o.is_buy);
        digest.add(o.attributed);
        digest.add(o.attribution);
    }
    return digest;
}

void write_side(std::ostream& out, const hft::BookDepth::Side& rows, std::size_t count) {
    out << '[';
    for (std::size_t i = 0; i < count; ++i) {
        if (i) out << ',';
        const auto& level = rows[i];
        out << "{\"price\":" << level.price << ",\"quantity\":" << level.qty
            << ",\"orders\":" << level.orders << '}';
    }
    out << ']';
}

struct Summary {
    std::uint64_t updates{};
    std::uint32_t peak{};
    Digest stream;
    Digest fifo;
    hft::MarketState market;
};

struct Instrument {
    std::string symbol;
    std::unique_ptr<hft::FeedBook> book;
    Summary expected, actual;
    bool selected{};
    bool announced{};

    // Only the untimed sizing pass can grow a book. The second pass
    // starts with the measured peak number of slots for each locate.
    void ensure_space(std::uint16_t locate, std::uint32_t ceiling, std::uint64_t record) {
        if (book && book->size() < book->capacity()) return;
        if (book && book->size() == ceiling) invalid(record, "Order capacity exceeded");
        const auto capacity = std::min(ceiling, book ? 2 * book->capacity() : 16U);
        auto next = std::make_unique<hft::FeedBook>(locate, 0, capacity);
        if (book && !next->import_orders(book->export_orders()))
            throw std::logic_error("Book resize failed");
        book = std::move(next);
    }
};

class History {
    const Options& options_;
    std::vector<std::unique_ptr<Instrument>> routes_{65536};
    std::set<std::string> symbols_;
    std::uint64_t total_{};

    template<bool Sizing>
    void directory(std::uint16_t locate, std::string_view name, std::uint64_t record) {
        auto& route = routes_[locate];
        if constexpr (Sizing) {
            if (!route) {
                if (!locate || name.empty() || std::any_of(name.begin(), name.end(),
                        [](unsigned char c) { return c < 32 || c > 126; }))
                    invalid(record, "Invalid stock directory entry");
                route = std::make_unique<Instrument>();
                route->symbol = name;
                if (!symbols_.insert(route->symbol).second) invalid(record, "Duplicate ticker mapping");
                route->selected = options_.symbols.empty() || options_.symbols.contains(route->symbol);
            }
        }
        if (!route || route->symbol != name) invalid(record, "Changed stock directory mapping");
        route->announced = true;
    }

    template<bool Sizing>
    void message(const char* row, std::size_t length, std::uint64_t record) {
        const auto locate = hft::load_be<std::uint16_t>(row + 1);
        const auto type = row[0];
        if (type == 'R' || type == 'H' || type == 'h') {
            if (!hft::valid_itch_message_length(type, length)) invalid(record, "Malformed market event");
            const auto name = ticker(row + 11);
            if (type == 'R') directory<Sizing>(locate, name, record);
            auto* route = routes_[locate].get();
            const hft::MarketEvent event{{reinterpret_cast<const std::uint8_t*>(row), length}, record};
            if (!route || !route->announced || name != route->symbol || !event.valid_fields())
                invalid(record, "Invalid market event or ticker");
            event.apply(route->actual.market);
            return;
        }

        auto* route = routes_[locate].get();
        if (type == 'A' || type == 'F') {
            if (!hft::valid_itch_message_length(type, length) || !route || !route->announced ||
                ticker(row + 24) != route->symbol) invalid(record, "Add does not match stock directory");
            if constexpr (Sizing) {
                if (route->selected) route->ensure_space(locate, options_.capacity, record);
            }
        }
        if (!route || !route->book) {
            // Filter only after checking the shape of every record.
            hft::ItchOrderEvent event;
            const auto result = hft::parse_itch_order_event(row, length, event);
            if (result == hft::ItchParseResult::Invalid) invalid(record, "Invalid ITCH message");
            if (result == hft::ItchParseResult::Parsed &&
                (!route || !route->announced || route->selected)) invalid(record, "Missing initial book");
            return;
        }
        const auto& book = *route->book;
        const auto result = route->book->ingest(row, length);
        if (result == hft::IngestResult::Skipped) return;
        if (result == hft::IngestResult::Invalid) invalid(record, "Invalid ITCH message or transition");
        auto& summary = route->actual;
        ++summary.updates;
        summary.peak = std::max(summary.peak, book.size());
        summary.stream.add(record);
        summary.stream.quote(book.best_bid());
        summary.stream.quote(book.best_ask());
    }

public:
    explicit History(const Options& opts) : options_(opts) {}

    void prepare() {
        HistoryReader input(options_.path);
        total_ = input.scan(options_.limit, [this](auto... args) { message<true>(args...); });
        for (const auto& symbol : options_.symbols)
            if (!symbols_.contains(symbol)) throw std::runtime_error("Ticker not found in stock directory: " + symbol);
        for (auto& route : routes_) {
            if (!route) continue;
            route->announced = false;
            if (route->book) route->actual.fifo = fifo_digest(*route->book);
            route->expected = route->actual;
            route->actual = {};
            if (route->book)
                route->book = std::make_unique<hft::FeedBook>(route->book->locate(), 0, route->expected.peak);
        }
    }

    void replay() {
        HistoryReader input(options_.path);
        const auto start = Clock::now();
        const auto count = input.scan(options_.limit, [this](auto... args) { message<false>(args...); });
        const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
        if (elapsed <= 0) throw std::runtime_error("Invalid replay clock interval");
        if (count != total_) throw std::runtime_error("Record count changed between passes");

        std::uint64_t updates = 0, slots = 0;
        for (auto& route : routes_) {
            if (!route) continue;
            if (!route->announced || route->actual.market != route->expected.market)
                throw std::runtime_error("Market state changed between passes for " + route->symbol);
            if (!route->book) continue;
            auto& actual = route->actual;
            actual.fifo = fifo_digest(*route->book);
            const auto& expected = route->expected;
            if (actual.updates != expected.updates || actual.peak != expected.peak ||
                actual.stream.value != expected.stream.value || actual.fifo.value != expected.fifo.value)
                throw std::runtime_error("Inconsistent replay for " + route->symbol);
            updates += actual.updates;
            slots += actual.peak;
        }
        rusage usage{};
        if (::getrusage(RUSAGE_SELF, &usage) != 0) throw std::runtime_error("Cannot read peak memory usage");
        std::uint64_t rss = static_cast<std::uint64_t>(usage.ru_maxrss);
#if defined(__APPLE__)
        rss /= 1024;
#endif
        std::cout << "{\"messages\":" << count << ",\"updates\":" << updates
                  << ",\"directory_symbols\":" << symbols_.size() << ",\"order_slots\":" << slots
                  << ",\"peak_rss_kib\":" << rss << ",\"elapsed_ns\":" << elapsed
                  << ",\"messages_per_second\":" << std::fixed << std::setprecision(2)
                  << count * 1e9 / elapsed << ",\"books\":[";
        bool first = true;
        for (const auto& route : routes_) {
            if (!route || !route->book) continue;
            const auto& book = *route->book;
            const auto& summary = route->actual;
            if (!first) std::cout << ',';
            first = false;
            std::cout << "{\"locate\":" << book.locate();
            hft::write_market_state(std::cout, summary.market);
            std::cout << ",\"updates\":" << summary.updates << ",\"peak\":" << summary.peak
                      << ",\"orders\":" << book.size() << ",\"bid\":";
            hft::write_quote(std::cout, book.best_bid());
            std::cout << ",\"ask\":";
            hft::write_quote(std::cout, book.best_ask());
            if (options_.depth) {
                const auto depth = book.top10();
                std::cout << ",\"bids\":";
                write_side(std::cout, depth.bids, depth.bid_count);
                std::cout << ",\"asks\":";
                write_side(std::cout, depth.asks, depth.ask_count);
            }
            std::cout << ",\"stream_checksum\":" << summary.stream
                      << ",\"fifo_checksum\":" << summary.fifo << '}';
        }
        std::cout << "],\"inactive_markets\":[";
        first = true;
        for (std::size_t locate = 0; locate < routes_.size(); ++locate) {
            const auto& route = routes_[locate];
            if (!route || !route->selected || route->book) continue;
            const auto& state = route->actual.market;
            if (!state.trading && state.operational == hft::MarketState{}.operational) continue;
            if (!first) std::cout << ',';
            first = false;
            std::cout << "{\"locate\":" << locate;
            hft::write_market_state(std::cout, state);
            std::cout << '}';
        }
        std::cout << "]}\n";
        if (!std::cout) throw std::runtime_error("Cannot write history report");
    }
};
}  // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--help") {
        std::cout << "Usage: hft_history --input FILE [--symbol TICKER ...] [--limit N] [--capacity N] [--depth 10]\n"
                     "Read Nasdaq BinaryFILE ITCH 5.0 from the stock directory onwards.\n"
#if defined(HFT_HISTORY_ZLIB)
                     "Gzip input enabled.\n"
#endif
                     "Use one --symbol per ticker. The default selects all instruments.\n";
        return 0;
    }
    try {
        const auto opts = options(argc, argv);
        History history(opts);
        history.prepare();
        history.replay();
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "History error: " << e.what() << '\n';
        return 2;
    }
}
