#include <algorithm>
#include <array>
#include <charconv>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <sstream>
#include <string_view>
#include <tuple>
#include <vector>

#include "nexus/hw/fpga_book_source.h"
#include "nexus/replay/capture.h"

namespace {
using namespace nexus::replay;
using Record = std::array<std::uint8_t, 32>;

struct Options {
    const char* capture;
    Session session{};
    std::uint64_t first{};
    const char* batches{};
    const char* freshness{};
    std::uint16_t locate = 1;
    std::uint32_t base = 0;
    std::uint32_t capacity = 4096;
    unsigned version = 1;
    std::vector<std::uint16_t> additional{};
};

template<class T>
T number(std::string_view text, int base = 10) {
    T value{};
    const auto [end, err] = std::from_chars(text.data(), text.data() + text.size(), value, base);
    if (text.empty() || err != std::errc{} || end != text.data() + text.size())
        throw std::runtime_error("Invalid numeric argument");
    return value;
}

Options options(int argc, char** argv) {
    if (argc < 4 || std::string_view(argv[2]).size() != 20)
        throw std::runtime_error("Usage: hft_fpga_reference CAPTURE SESSION_HEX START [--verify-events FILE] [--freshness FILE] "
                                 "[--locate N] [--also-locate N] [--base-price N] [--capacity N] [--event-version 1|2]");
    Options opt{argv[1]};
    for (std::size_t i = 0; i < opt.session.size(); ++i)
        opt.session[i] = number<std::uint8_t>(std::string_view(argv[2] + 2 * i, 2), 16);
    opt.first = number<std::uint64_t>(argv[3]);
    if (opt.first == 0) throw std::runtime_error("Checkpoint sequence must be positive");
    for (int i = 4; i < argc; i += 2) {
        if (i + 1 == argc) throw std::runtime_error("Missing option value");
        std::string_view key = argv[i];
        if (key == "--verify-events") opt.batches = argv[i + 1];
        else if (key == "--freshness") opt.freshness = argv[i + 1];
        else if (key == "--locate") opt.locate = number<std::uint16_t>(argv[i + 1]);
        else if (key == "--also-locate") opt.additional.push_back(number<std::uint16_t>(argv[i + 1]));
        else if (key == "--base-price") opt.base = number<std::uint32_t>(argv[i + 1]);
        else if (key == "--capacity") opt.capacity = number<std::uint32_t>(argv[i + 1]);
        else if (key == "--event-version") opt.version = number<unsigned>(argv[i + 1]);
        else throw std::runtime_error("Unexpected option");
    }
    if (opt.version != 1 && opt.version != 2) throw std::runtime_error("Unknown event version");
    if (opt.freshness && (!opt.batches || opt.version != 2)) throw std::runtime_error("Status requires a v2 completion log");
    if (opt.version == 1 && !opt.additional.empty()) throw std::runtime_error("Multiple locates require v2");
    return opt;
}

// The reference builds explicit wire bytes, independent of RTL bit slicing and
// host decoder layout. No native object padding is copied into the comparison.
template<class Buffer, typename T>
void little(Buffer& bytes, std::size_t offset, T value) {
    for (std::size_t i = 0; i < sizeof(T); ++i) {
        bytes[offset + i] = static_cast<std::uint8_t>(value);
        value >>= 8;
    }
}

using Bytes = std::vector<std::uint8_t>;

Bytes encode(const hft::MdAddOrder& order) {
    Bytes bytes(32);
    little(bytes, 0, order.order_id);
    little(bytes, 8, order.ts_ns);
    little(bytes, 16, order.price);
    little(bytes, 20, order.qty);
    little(bytes, 24, order.locate);
    bytes[26] = order.is_buy;
    return bytes;
}

Bytes encode(const hft::ItchOrderEvent& e, std::uint16_t offset) {
    Bytes bytes(40);
    little(bytes, 0, e.order_id);
    little(bytes, 8, e.ts_ns);
    bytes[14] = static_cast<std::uint8_t>(e.type);
    bytes[15] = 2;
    little(bytes, 16, e.price);
    little(bytes, 20, e.qty);
    little(bytes, 24, e.type == 'U' ? e.replacement_id : e.attribution);
    little(bytes, 32, e.locate);
    bytes[34] = e.is_buy;
    little(bytes, 36, offset);
    return bytes;
}

struct SessionState {
    std::uint64_t next;
    bool ended;
};

template<class Visitor>
SessionState visit(const Options& opt, Visitor&& visitor) {
    std::ifstream in(opt.capture, std::ios::binary);
    if (!in) throw std::runtime_error("Cannot open input capture");
    std::vector<std::uint8_t> datagram;
    std::uint64_t next = opt.first;
    bool ended = false;
    while (read_datagram(in, datagram)) {
        const auto packet = parse_packet(datagram);
        if (packet.session != opt.session) throw std::runtime_error("Unexpected session");
        if (ended && !(packet.first == next && packet.count == kEndSessionCount))
            throw std::runtime_error("Packet received after end of session");
        const auto skipped = packet.first < next ? next - packet.first : 0;
        std::vector<Bytes> records;
        for (std::size_t i = 0; i < packet.messages.size(); ++i) {
            const auto msg = packet.messages[i];
            if (msg.empty()) continue;
            if (!hft::valid_itch_message_length(static_cast<char>(msg[0]), msg.size()))
                throw std::runtime_error("Invalid ITCH extent at packet " + std::to_string(packet.first));
            if (opt.version == 2) {
                hft::ItchOrderEvent e;
                const auto result = hft::parse_itch_order_event(reinterpret_cast<const char*>(msg.data()), msg.size(), e);
                if (result == hft::ItchParseResult::Invalid) throw std::runtime_error("Invalid ITCH lifecycle event");
                if (result == hft::ItchParseResult::Parsed && i >= skipped)
                    records.push_back(encode(e, static_cast<std::uint16_t>(i - skipped)));
                continue;
            }
            if (msg[0] != 'A') continue;
            hft::MdAddOrder order{};
            if (!hft::parse_itch_add_order(reinterpret_cast<const char*>(msg.data()), msg.size(), order))
                throw std::runtime_error("Invalid Add Order at packet " + std::to_string(packet.first));
            records.push_back(encode(order));
        }
        if (packet.count == kEndSessionCount) {
            if (packet.first != next) throw std::runtime_error("End-of-session sequence differs from checkpoint");
            ended = true;
            continue;
        }
        const auto end = packet.first + packet.count;
        if (packet.first < next && end <= next) continue;
        if (packet.first > next || (opt.version == 1 && skipped))
            throw std::runtime_error("Sequence discontinuity, expected " + std::to_string(next));
        Record completion{};
        std::copy(packet.session.begin(), packet.session.end(), completion.begin());
        little(completion, 10, static_cast<std::uint16_t>(packet.count - skipped));
        little(completion, 12, static_cast<std::uint32_t>(records.size()));
        little(completion, 16, next);
        little(completion, 24, end);
        visitor(packet, records, completion, static_cast<std::size_t>(skipped));
        next = end;
    }
    return {next, ended};
}

void print_record(std::span<const std::uint8_t> record, bool& first) {
    constexpr char hex[] = "0123456789abcdef";
    if (!first) std::cout.put(',');
    first = false;
    std::cout.put('"');
    for (auto b : record) { std::cout.put(hex[b >> 4]); std::cout.put(hex[b & 15]); }
    std::cout.put('"');
}

void trace(const Options& opt) {
    bool first = true;
    std::cout << "{\"records\":[";
    visit(opt, [&](const Packet&, const auto& records, const Record&, std::size_t) {
        for (const auto& r : records) print_record(r, first);
    });
    first = true;
    std::cout << "],\"completions\":[";
    const auto state = visit(opt, [&](const Packet&, const auto&, const Record& c, std::size_t) { print_record(c, first); });
    std::cout << "],\"next_sequence\":" << state.next
              << ",\"ended\":" << (state.ended ? "true" : "false") << "}\n";
}

struct Status {
    std::size_t completion;
    std::uint64_t cursor;
    unsigned current;
};

std::vector<Status> read_status(const char* path) {
    std::vector<Status> result;
    if (!path) return result;
    std::ifstream input(path);
    if (!input) throw std::runtime_error("Cannot open FPGA status log");
    for (std::string line; std::getline(input, line);) {
        std::istringstream row(line);
        Status s{};
        char extra;
        if (!(row >> s.completion >> std::hex >> s.cursor >> std::dec >> s.current) || (row >> extra) ||
            s.current > 1 || (!result.empty() && s.completion < result.back().completion))
            throw std::runtime_error("Invalid FPGA status log");
        result.push_back(s);
    }
    if (input.bad() || result.empty()) throw std::runtime_error("Incomplete FPGA status log");
    return result;
}

template<class Source, class Lookup>
void verify_batches(const Options& opt, Source& source, Lookup lookup, std::span<const hft::BookConfig> configs,
                    const hft::ChannelBooks* channel = nullptr) {
    std::ifstream batches(opt.batches, std::ios::binary);
    if (!batches) throw std::runtime_error("Cannot open FPGA completion log");
    std::vector<std::unique_ptr<hft::FeedBook>> wire_books;
    for (const auto& c : configs) wire_books.push_back(std::make_unique<hft::FeedBook>(c.locate, c.base_price, c.capacity));
    const std::size_t record_bytes = opt.version == 2 ? 40 : 32;
    const auto status = read_status(opt.freshness);
    std::size_t status_index = 0, completed = 0;
    const auto observe = [&] {
        if constexpr (requires { source.set_caught_up(0, false); }) {
            if (!opt.freshness) return;
            if (status_index == status.size() || status[status_index].completion != completed)
                throw std::runtime_error("Missing FPGA status at completion " + std::to_string(completed));
            while (status_index < status.size() && status[status_index].completion == completed) {
                const auto& s = status[status_index++];
                if (!source.set_caught_up(s.cursor, s.current) || (completed && channel->valid() != (s.current != 0)))
                    throw std::runtime_error("FPGA status cursor differs at completion " + std::to_string(completed));
            }
        }
    };
    observe();
    const auto quote = [](const auto& q) { return std::tuple(q.valid, q.price, q.qty); };
    visit(opt, [&](const Packet& p, const auto& records, const Record& expected, std::size_t skipped) {
        const auto where = " at packet " + std::to_string(p.first);
        Record actual{};
        if (!batches.read(reinterpret_cast<char*>(actual.data()), actual.size()) || actual != expected)
            throw std::runtime_error("FPGA completion differs" + where);
        std::vector<std::uint8_t> payload(records.size() * record_bytes);
        if (!payload.empty() && !batches.read(reinterpret_cast<char*>(payload.data()), payload.size()))
            throw std::runtime_error("Incomplete FPGA records" + where);
        for (std::size_t i = 0; i < records.size(); ++i)
            if (!std::equal(records[i].begin(), records[i].end(), payload.data() + record_bytes * i))
                throw std::runtime_error("FPGA event differs" + where);
        for (std::size_t i = skipped; i < p.messages.size(); ++i) {
            const auto msg = p.messages[i];
            if (msg.empty()) continue;
            for (auto& book : wire_books) {
                const auto result = book->ingest(reinterpret_cast<const char*>(msg.data()), msg.size());
                if (result == hft::IngestResult::Invalid)
                    throw std::runtime_error("Invalid ITCH event or book state" + where);
                if (opt.version == 1 && result == hft::IngestResult::Applied && msg[0] != 'A')
                    throw std::runtime_error("Book update outside FPGA Add-only profile" + where);
            }
        }
        bool consumed;
        if constexpr (requires { source.consume(actual, payload, false); })
            consumed = source.consume(actual, payload, !opt.freshness);
        else
            consumed = source.consume(actual, payload);
        if (!consumed || source.next_sequence() != p.first + p.count || (opt.freshness && channel->valid()))
            throw std::runtime_error("FPGA packet commit or cursor differs" + where);
        ++completed;
        observe();
        for (const auto& wire : wire_books) {
            const auto& book = lookup(wire->locate());
            if (wire->export_orders() != book.export_orders() ||
                quote(wire->best_bid()) != quote(book.best_bid()) || quote(wire->best_ask()) != quote(book.best_ask()))
                throw std::runtime_error("FPGA BBO or FIFO differs for locate " + std::to_string(wire->locate()) + where);
        }
    });
    if (status_index != status.size()) throw std::runtime_error("Trailing FPGA status samples");
    if (batches.peek() != std::char_traits<char>::eof() || batches.bad())
        throw std::runtime_error("Unexpected data after final completion");
    std::cout << "Verified FPGA records, completions, BBO and FIFO after each packet; next sequence "
              << source.next_sequence() << '\n';
}

void verify(const Options& opt) {
    std::vector<hft::BookConfig> configs{{opt.locate, opt.base, opt.capacity}};
    for (auto locate : opt.additional) configs.push_back({locate, opt.base, opt.capacity});
    if (opt.version == 2) {
        hft::ChannelBooks channel(configs, opt.first);
        nexus::hw::FpgaLifecycleChannelSource source(channel, opt.session, kMaxDatagramBytes / 21);
        verify_batches(opt, source, [&](auto locate) -> const auto& { return channel.book(locate); }, configs, &channel);
    } else {
        hft::FeedBook book(opt.locate, opt.base, opt.capacity);
        nexus::hw::FpgaBookSource source(book, opt.session, opt.first, kMaxDatagramBytes / 38);
        verify_batches(opt, source, [&](auto) -> const auto& { return book; }, configs);
    }
}
}  // namespace

int main(int argc, char** argv) {
    try {
        const auto opt = options(argc, argv);
        if (!opt.batches) trace(opt);
        else verify(opt);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
