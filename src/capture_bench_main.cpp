#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "nexus/core/spsc_queue.h"
#include "nexus/md/channel_report.h"
#include "nexus/replay/pcap.h"

namespace {
constexpr std::size_t ring_slots = 65536;

struct Options {
    std::string input;
    std::vector<hft::BookConfig> symbols;
    std::vector<nexus::replay::Snapshot> snapshots;
    std::optional<std::uint16_t> dst_port;
    std::optional<std::uint32_t> dst_ip;
    std::optional<std::uint64_t> first;
    unsigned speed = 1;
    std::size_t queue_limit = ring_slots;
};

Options options(int argc, char** argv) {
    Options result;
    for (int i = 1; i < argc; ++i) {
        const std::string_view key = argv[i];
        if (++i == argc || !*argv[i]) throw std::runtime_error("Missing option value");
        const std::string_view value = argv[i];
        if (key == "--input") result.input = value;
        else if (key == "--symbol") result.symbols.push_back(hft::parse_book_config(value));
        else if (key == "--snapshot-in") result.snapshots.push_back(nexus::replay::read_snapshot(argv[i]));
        else if (key == "--dst-port") result.dst_port = hft::channel_number<std::uint16_t>(value);
        else if (key == "--dst-ip") {
            in_addr ip{};
            if (::inet_pton(AF_INET, argv[i], &ip) != 1) throw std::runtime_error("Invalid destination IPv4");
            result.dst_ip = ntohl(ip.s_addr);
        } else if (key == "--speed") result.speed = hft::channel_number<unsigned>(value);
        else if (key == "--start-sequence") result.first = hft::channel_number<std::uint64_t>(value);
        else if (key == "--queue-capacity") result.queue_limit = hft::channel_number<std::size_t>(value);
        else throw std::runtime_error("Unknown option");
    }
    if (result.input.empty()) throw std::runtime_error("--input is required");
    if (!result.queue_limit || result.queue_limit > ring_slots)
        throw std::runtime_error("Invalid queue capacity");
    return result;
}

struct Arrival {
    std::int64_t due_offset_ns;
    std::size_t offset;
    std::uint32_t length;
    std::size_t frame;
};

struct Tape {
    std::vector<std::uint8_t> bytes;
    std::vector<Arrival> arrivals;
    std::uint64_t capture_span_ns = 0;
    std::size_t frames = 0;
    unsigned resolution_ns = 0;
};

Tape load_tape(const Options& opts) {
    std::ifstream file(opts.input, std::ios::binary);
    if (!file) throw std::runtime_error("Cannot open PCAP file");
    nexus::replay::PcapReader reader(file);
    Tape tape;
    tape.resolution_ns = reader.resolution_ns();
    std::vector<std::uint8_t> frame;
    std::uint64_t timestamp, first = 0, previous = 0;
    while (reader.next(frame, timestamp)) {
        ++tape.frames;
        const auto payload = nexus::replay::udp_payload(frame, opts.dst_port, opts.dst_ip);
        if (!payload) continue;
        if (tape.arrivals.empty()) first = timestamp;
        if (timestamp < previous)
            throw std::runtime_error("Selected packet timestamps move backwards");
        previous = timestamp;
        // Scale absolute offsets once, outside the timed producer. Rounding
        // individual inter-packet intervals would accumulate scheduling drift.
        const auto due = opts.speed ? (timestamp - first) / opts.speed : 0;
        tape.arrivals.push_back({static_cast<std::int64_t>(due), tape.bytes.size(),
                                 static_cast<std::uint32_t>(payload->size()), tape.frames});
        tape.bytes.insert(tape.bytes.end(), payload->begin(), payload->end());
    }
    if (tape.arrivals.empty()) throw std::runtime_error("No matching UDP packets");
    tape.capture_span_ns = previous - first;
    return tape;
}

using Nanoseconds = std::chrono::nanoseconds;
std::int64_t now_ns() noexcept {
    return std::chrono::duration_cast<Nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void distribution(std::vector<std::int64_t>& values) {
    if (values.empty()) {
        std::cout << "null";
        return;
    }
    // Each successive rank is in the upper partition. Keep its first element
    // in range because small samples can map several percentiles to one rank.
    auto first = values.begin();
    const auto percentile = [&](std::size_t permille) {
        // Nearest-rank percentile, including the smallest populations.
        const auto rank = (values.size() / 1000) * permille + (values.size() % 1000 * permille + 999) / 1000;
        const auto nth = values.begin() + (rank - 1);
        std::nth_element(first, nth, values.end());
        first = nth;
        return *nth;
    };
    std::cout << "{\"p50\":" << percentile(500) << ",\"p99\":" << percentile(990)
              << ",\"p99_9\":" << percentile(999) << ",\"max\":" << *std::max_element(first, values.end()) << '}';
}

struct Ticket {
    std::size_t index;
    std::size_t depth;
    std::int64_t due;
    std::int64_t admission;
};

struct QuoteArrival {
    std::int64_t time{};
    std::size_t quotes{};

    static void publish(void* context, std::uint64_t, std::span<const hft::QuoteChange> changes) noexcept {
        auto& arrival = *static_cast<QuoteArrival*>(context);
        arrival.time = now_ns();
        arrival.quotes += changes.size();
    }
};

int run(Options opts) {
    const auto first = hft::configure_channel(opts.symbols, opts.snapshots, opts.first);
    hft::ChannelBooks channel(opts.symbols, first, opts.snapshots);
    std::vector<nexus::replay::Snapshot>{}.swap(opts.snapshots);
    const auto tape = load_tape(opts);
    hft::SPSCQueue<Ticket, ring_slots> ring;
    std::atomic<bool> done{false};
    // Sampling the ring head for every arrival contends with its consumer.
    // This separate counter measures backlog. The ring synchronises slot reuse.
    alignas(hft::kFalseSharingRange) std::atomic<std::size_t> dequeued{0};
    std::size_t dropped = 0, highwater = 0, gaps = 0, duplicates = 0, committed = 0;
    std::vector<std::int64_t> lag(tape.arrivals.size());
    // Touch sample storage before starting the open-loop producer.
    std::vector<std::int64_t> due_to_book(tape.arrivals.size()), admission_to_book(tape.arrivals.size());
    std::size_t samples = 0;
    QuoteArrival arrival_stamp;
    channel.set_quote_listener(QuoteArrival::publish, &arrival_stamp);
    std::optional<std::size_t> worst_frame;
    std::size_t worst_depth = 0;
    std::int64_t worst_latency = -1;
    std::int64_t epoch = 0;

    std::jthread generator([&](std::stop_token stop) {
        epoch = now_ns();
        std::size_t published = 0;
        for (std::size_t i = 0; i < tape.arrivals.size(); ++i) {
            const auto due = epoch + tape.arrivals[i].due_offset_ns;
            std::int64_t now;
            do {
                if (stop.stop_requested()) return;
                now = now_ns();
                if (now >= due) break;
                if (due - now > 200000)
                    std::this_thread::sleep_for(Nanoseconds(std::min<std::int64_t>(due - now - 100000, 1000000)));
                else hft::cpu_relax();
            } while (true);
            lag[i] = now - due;
            // Sampled backlog includes the new reservation and excludes observed dequeues.
            const auto depth = published - dequeued.load(std::memory_order_relaxed);
            if (depth >= opts.queue_limit || !ring.push({i, depth + 1, due, now})) {
                ++dropped;
                continue;
            }
            ++published;
            highwater = std::max(highwater, depth + 1);
        }
        done.store(true, std::memory_order_release);
    });

    std::size_t received = 0;
    while (true) {
        Ticket ticket;
        if (!ring.pop(ticket)) {
            if (!done.load(std::memory_order_acquire)) {
                hft::cpu_relax();
                continue;
            }
            if (!ring.pop(ticket)) break;
        }
        dequeued.store(++received, std::memory_order_relaxed);
        const auto& arrival = tape.arrivals[ticket.index];
        const auto payload = std::span(tape.bytes).subspan(arrival.offset, arrival.length);
        arrival_stamp.time = 0;
        const auto result = channel.consume(payload);
        if (result == hft::ChannelResult::Duplicate) ++duplicates;
        if (result == hft::ChannelResult::Gap) ++gaps;
        if (result != hft::ChannelResult::Committed) continue;
        ++committed;
        if (!arrival_stamp.time) continue;
        const auto finished = arrival_stamp.time;
        due_to_book[samples] = finished - ticket.due;
        admission_to_book[samples] = finished - ticket.admission;
        if (due_to_book[samples] > worst_latency) {
            worst_latency = due_to_book[samples];
            worst_frame = arrival.frame;
            worst_depth = ticket.depth;
        }
        ++samples;
    }
    const auto end = now_ns();
    generator.join();
    due_to_book.resize(samples);
    admission_to_book.resize(samples);
    const bool complete = !dropped && !gaps;
    std::cout << "{\"complete\":" << (complete ? "true" : "false")
              << ",\"speed\":" << opts.speed << ",\"queue_capacity\":" << opts.queue_limit
              << ",\"capture_span_ns\":" << tape.capture_span_ns
              << ",\"elapsed_ns\":" << end - epoch
              << ",\"pcap_resolution_ns\":" << tape.resolution_ns << ",\"capture_frames\":" << tape.frames
              << ",\"selected_packets\":" << tape.arrivals.size() << ",\"dequeued_packets\":" << received
              << ",\"queue_drops\":" << dropped << ",\"max_queue_depth\":" << highwater
              << ",\"gap_packets\":" << gaps << ",\"duplicate_packets\":" << duplicates
              << ",\"committed_data_packets\":" << committed << ",\"published_quotes\":" << arrival_stamp.quotes
              << ",\"bbo_samples\":" << due_to_book.size()
              << ",\"worst_frame_queue_depth\":" << worst_depth << ",\"worst_capture_frame\":";
    if (worst_frame) std::cout << *worst_frame;
    else std::cout << "null";
    std::cout << ",\"generator_lag_ns\":";
    distribution(lag);
    std::cout << ",\"scheduled_to_bbo_ns\":";
    distribution(due_to_book);
    std::cout << ",\"admission_to_bbo_ns\":";
    distribution(admission_to_book);
    std::cout << ',';
    hft::write_channel_state(std::cout, channel, opts.symbols, complete);
    std::cout << "}\n";
    return complete ? 0 : 2;
}
} // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--help") {
        std::cout << "Usage: hft_capture_bench --input FILE [--symbol LOCATE:BASE:CAPACITY]... [--snapshot-in FILE]... "
                     "[--dst-ip ADDR] [--dst-port PORT] [--start-sequence N] [--speed N] "
                     "[--queue-capacity N]\n";
        return 0;
    }
    try {
        return run(options(argc, argv));
    } catch (const std::exception& error) {
        std::cerr << "Capture benchmark error: " << error.what() << '\n';
        return 2;
    }
}
