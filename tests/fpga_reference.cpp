#include <algorithm>
#include <array>
#include <charconv>
#include <fstream>
#include <iostream>
#include <stdexcept>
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
    std::uint16_t locate = 1;
    std::uint32_t base = 0;
    std::uint32_t capacity = 4096;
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
        throw std::runtime_error("Usage: hft_fpga_reference CAPTURE SESSION_HEX START [--verify-events FILE] "
                                 "[--locate N] [--base-price N] [--capacity N]");
    Options opt{argv[1]};
    for (std::size_t i = 0; i < opt.session.size(); ++i)
        opt.session[i] = number<std::uint8_t>(std::string_view(argv[2] + 2 * i, 2), 16);
    opt.first = number<std::uint64_t>(argv[3]);
    if (opt.first == 0) throw std::runtime_error("Checkpoint sequence must be positive");
    for (int i = 4; i < argc; i += 2) {
        if (i + 1 == argc) throw std::runtime_error("Missing option value");
        std::string_view key = argv[i];
        if (key == "--verify-events") opt.batches = argv[i + 1];
        else if (key == "--locate") opt.locate = number<std::uint16_t>(argv[i + 1]);
        else if (key == "--base-price") opt.base = number<std::uint32_t>(argv[i + 1]);
        else if (key == "--capacity") opt.capacity = number<std::uint32_t>(argv[i + 1]);
        else throw std::runtime_error("Unexpected option");
    }
    return opt;
}

// The reference builds explicit wire bytes, independent of RTL bit slicing and
// host decoder layout. No native object padding is copied into the comparison.
template<typename T>
void little(Record& bytes, std::size_t offset, T value) {
    for (std::size_t i = 0; i < sizeof(T); ++i) {
        bytes[offset + i] = static_cast<std::uint8_t>(value);
        value >>= 8;
    }
}

Record encode(const hft::MdAddOrder& order) {
    Record bytes{};
    little(bytes, 0, order.order_id);
    little(bytes, 8, order.ts_ns);
    little(bytes, 16, order.price);
    little(bytes, 20, order.qty);
    little(bytes, 24, order.locate);
    bytes[26] = order.is_buy;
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
        std::vector<Record> records;
        for (const auto msg : packet.messages) {
            if (msg.empty()) continue;
            if (!hft::valid_itch_message_length(static_cast<char>(msg[0]), msg.size()))
                throw std::runtime_error("Invalid ITCH extent at packet " + std::to_string(packet.first));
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
        if (packet.first != next)
            throw std::runtime_error("Sequence discontinuity, expected " + std::to_string(next));
        Record completion{};
        std::copy(packet.session.begin(), packet.session.end(), completion.begin());
        little(completion, 10, packet.count);
        little(completion, 12, static_cast<std::uint32_t>(records.size()));
        little(completion, 16, packet.first);
        little(completion, 24, end);
        visitor(packet, records, completion);
        next = end;
    }
    return {next, ended};
}

void print_record(const Record& record, bool& first) {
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
    visit(opt, [&](const Packet&, const auto& records, const Record&) {
        for (const auto& r : records) print_record(r, first);
    });
    first = true;
    std::cout << "],\"completions\":[";
    const auto state = visit(opt, [&](const Packet&, const auto&, const Record& c) { print_record(c, first); });
    std::cout << "],\"next_sequence\":" << state.next
              << ",\"ended\":" << (state.ended ? "true" : "false") << "}\n";
}

void verify(const Options& opt) {
    std::ifstream batches(opt.batches, std::ios::binary);
    if (!batches) throw std::runtime_error("Cannot open FPGA completion log");
    hft::FeedBook wire_book(opt.locate, opt.base, opt.capacity);
    hft::FeedBook dma_book(opt.locate, opt.base, opt.capacity);
    nexus::hw::FpgaBookSource source(dma_book, opt.session, opt.first, kMaxDatagramBytes / 38);
    const auto quote = [](const auto& q) { return std::tuple(q.valid, q.price, q.qty); };
    visit(opt, [&](const Packet& p, const auto& records, const Record& expected) {
        const auto where = " at packet " + std::to_string(p.first);
        Record actual{};
        if (!batches.read(reinterpret_cast<char*>(actual.data()), actual.size()) || actual != expected)
            throw std::runtime_error("FPGA completion differs" + where);
        std::vector<std::uint8_t> payload(records.size() * 32);
        if (!payload.empty() && !batches.read(reinterpret_cast<char*>(payload.data()), payload.size()))
            throw std::runtime_error("Incomplete FPGA records" + where);
        std::size_t record = 0;
        for (std::size_t i = 0; i < p.messages.size(); ++i) {
            const auto msg = p.messages[i];
            if (msg.empty()) continue;
            if (msg[0] == 'A') {
                if (!std::equal(records[record].begin(), records[record].end(), payload.data() + 32 * record))
                    throw std::runtime_error("FPGA Add Order differs at sequence " + std::to_string(p.first + i));
                ++record;
            }
            const auto result = wire_book.ingest(reinterpret_cast<const char*>(msg.data()), msg.size());
            if (result == hft::IngestResult::Invalid)
                throw std::runtime_error("Invalid ITCH event or book state" + where);
            if (result == hft::IngestResult::Applied && msg[0] != 'A')
                throw std::runtime_error("Book update outside FPGA Add-only profile" + where);
        }
        if (!source.consume(actual, payload) || source.next_sequence() != p.first + p.count ||
            wire_book.size() != dma_book.size() ||
            quote(wire_book.best_bid()) != quote(dma_book.best_bid()) ||
            quote(wire_book.best_ask()) != quote(dma_book.best_ask()))
            throw std::runtime_error("FPGA book or cursor differs" + where);
    });
    if (batches.peek() != std::char_traits<char>::eof() || batches.bad())
        throw std::runtime_error("Unexpected data after final completion");
    if (wire_book.export_orders() != dma_book.export_orders())
        throw std::runtime_error("Final resting orders or FIFO differ");
    std::cout << "Verified FPGA records, completions, BBO and final FIFO; next sequence "
              << source.next_sequence() << '\n';
}
}  // namespace

int main(int argc, char** argv) {
    try {
        const auto opt = options(argc, argv);
        if (opt.batches) verify(opt);
        else trace(opt);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
