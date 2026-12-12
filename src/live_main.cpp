#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <system_error>

#include "nexus/md/channel_report.h"
#include "nexus/net/dpdk_rx.h"
#include "nexus/net/glimpse_client.h"
#include "nexus/net/udp_receive_batch.h"
#include "nexus/replay/dual_feed.h"

namespace {
using namespace std::chrono;
using Clock = hft::DualFeed::Clock;

struct Endpoint { in_addr address{}; std::uint16_t port{}; };

in_addr address(std::string_view text) {
    in_addr value{};
    if (::inet_pton(AF_INET, std::string(text).c_str(), &value) != 1)
        throw std::invalid_argument("Expected an IPv4 address");
    return value;
}
Endpoint endpoint(std::string_view text) {
    const auto split = text.rfind(':');
    if (split == text.npos) throw std::invalid_argument("Expected ADDRESS:PORT");
    return {address(text.substr(0, split)), hft::channel_number<std::uint16_t>(text.substr(split + 1))};
}

struct Options {
    std::optional<Endpoint> a, b, server, glimpse;
    in_addr interface{};
    std::optional<in_addr> interface_a, interface_b;
    std::vector<hft::BookConfig> symbols;
    std::vector<nexus::replay::Snapshot> snapshots;
    std::optional<std::uint64_t> first;
    std::uint64_t limit = 0;
    unsigned window = 128, gap_ms = 50, idle_ms = 5000;
    std::optional<unsigned> repair_at;
    std::uint64_t gap_messages = 256;
    unsigned heartbeat_ms = 3000, batch = 8, retry_ms = 50, attempts = 3, snapshot_wait_ms = 1000;
    std::string recovery;
    std::vector<std::filesystem::path> recovery_snapshots;
    bool event_quotes = false;
#ifdef HFT_DPDK
    std::optional<std::uint16_t> dpdk_a, dpdk_b;
    std::vector<std::string> eal;
#endif
};

Options options(int argc, char** argv) {
    Options result;
    for (int i = 1; i < argc; ++i) {
        const std::string_view option = argv[i];
        if (option == "--event-quotes") { result.event_quotes = true; continue; }
#ifdef HFT_DPDK
        if (option == "--") {
            result.eal.emplace_back(argv[0]);
            while (++i < argc) result.eal.emplace_back(argv[i]);
            break;
        }
#endif
        if (++i == argc || !*argv[i]) throw std::invalid_argument("Missing live option value");
        const std::string_view value = argv[i];
        if (option == "--line-a") result.a = endpoint(value);
        else if (option == "--line-b") result.b = endpoint(value);
#ifdef HFT_DPDK
        else if (option == "--dpdk-port-a") result.dpdk_a = hft::channel_number<std::uint16_t>(value);
        else if (option == "--dpdk-port-b") result.dpdk_b = hft::channel_number<std::uint16_t>(value);
#endif
        else if (option == "--interface") result.interface = address(value);
        else if (option == "--interface-a") result.interface_a = address(value);
        else if (option == "--interface-b") result.interface_b = address(value);
        else if (option == "--symbol") result.symbols.push_back(hft::parse_book_config(value));
        else if (option == "--snapshot-in") result.snapshots.push_back(nexus::replay::read_snapshot(argv[i]));
        else if (option == "--start-sequence") result.first = hft::channel_number<std::uint64_t>(value);
        else if (option == "--max-packets") result.limit = hft::channel_number<std::uint64_t>(value);
        else if (option == "--gap-ms") result.gap_ms = hft::channel_number<unsigned>(value);
        else if (option == "--repair-at") result.repair_at = hft::channel_number<unsigned>(value);
        else if (option == "--gap-messages") result.gap_messages = hft::channel_number<std::uint64_t>(value);
        else if (option == "--idle-ms") result.idle_ms = hft::channel_number<unsigned>(value);
        else if (option == "--heartbeat-ms") result.heartbeat_ms = hft::channel_number<unsigned>(value);
        else if (option == "--rx-batch") result.batch = hft::channel_number<unsigned>(value);
        else if (option == "--recovery-server") result.server = endpoint(value);
        else if (option == "--glimpse") result.glimpse = endpoint(value);
        else if (option == "--retry-ms") result.retry_ms = hft::channel_number<unsigned>(value);
        else if (option == "--attempts") result.attempts = hft::channel_number<unsigned>(value);
        else if (option == "--snapshot-wait-ms") result.snapshot_wait_ms = hft::channel_number<unsigned>(value);
        else if (option == "--recovery-snapshot") result.recovery_snapshots.emplace_back(value);
        else if (option == "--window") result.window = hft::channel_number<unsigned>(value);
        else if (option == "--recovery") result.recovery = value;
        else throw std::invalid_argument("Unknown live option: " + std::string(option));
    }
    if (!result.a || result.idle_ms == 0 || result.gap_ms == 0)
        throw std::invalid_argument("--line-a and positive timeouts are required");
    if (!result.window || result.window > 1024) throw std::invalid_argument("Expected --window in [1,1024]");
    if (!result.repair_at) result.repair_at = std::min(16u, (result.window + 1) / 2);
    if (!*result.repair_at || *result.repair_at > result.window || !result.gap_messages)
        throw std::invalid_argument("Expected --repair-at in [1,window] and positive --gap-messages");
    if (!result.heartbeat_ms || !result.retry_ms || !result.attempts || !result.snapshot_wait_ms ||
        !result.batch || result.batch > 32)
        throw std::invalid_argument("Expected positive timers and attempts, and --rx-batch in [1,32]");
    if (result.server && (!result.server->port || !result.server->address.s_addr ||
                          IN_MULTICAST(ntohl(result.server->address.s_addr))))
        throw std::invalid_argument("Expected a unicast recovery address and port");
    if (result.glimpse && (!result.glimpse->port || !result.glimpse->address.s_addr ||
                           IN_MULTICAST(ntohl(result.glimpse->address.s_addr)) ||
                           result.glimpse->address.s_addr == INADDR_BROADCAST ||
                           !result.recovery_snapshots.empty()))
        throw std::invalid_argument("Use a unicast --glimpse endpoint without --recovery-snapshot");
#ifdef HFT_DPDK
    if (result.dpdk_a || result.dpdk_b || !result.eal.empty()) {
        if (!result.dpdk_a || result.dpdk_b.has_value() != result.b.has_value() || result.dpdk_a == result.dpdk_b)
            throw std::invalid_argument("Each live line requires a distinct DPDK port");
        if (result.eal.size() < 2) throw std::invalid_argument("Supply DPDK EAL options after --");
        if (result.batch % 8) throw std::invalid_argument("DPDK requires --rx-batch 8, 16, 24 or 32");
        if (result.interface_a || result.interface_b || result.interface.s_addr)
            throw std::invalid_argument("Socket multicast interfaces cannot be used with DPDK");
        if (!result.a->port || !result.a->address.s_addr ||
            (result.b && (!result.b->port || !result.b->address.s_addr)))
            throw std::invalid_argument("DPDK requires an explicit destination IP and UDP port");
        return result;
    }
#endif
    if (result.b && result.a->address.s_addr == result.b->address.s_addr &&
        result.interface_a.value_or(result.interface).s_addr == result.interface_b.value_or(result.interface).s_addr &&
        result.a->port != 0 && result.a->port == result.b->port)
        throw std::invalid_argument("A and B must have distinct endpoints");
    return result;
}

void checked(int result, const char* operation) {
    if (result < 0) throw std::system_error(errno, std::generic_category(), operation);
}
class Socket {
public:
    int fd{-1};
    std::uint16_t port{};
    std::uint32_t drops{};
    ~Socket() { if (fd >= 0) ::close(fd); }
    Socket() = default;
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;

    void open(Endpoint ep, in_addr interface) {
        fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        checked(fd, "socket");
        const int on = 1;
        checked(::setsockopt(fd, SOL_SOCKET, SO_RXQ_OVFL, &on, sizeof(on)), "SO_RXQ_OVFL");
        const bool multicast = IN_MULTICAST(ntohl(ep.address.s_addr));
        if (multicast) {
            checked(::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)), "SO_REUSEADDR");
            const int off = 0;
            checked(::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_ALL, &off, sizeof(off)), "IP_MULTICAST_ALL");
        }
        sockaddr_in local{};
        local.sin_family = AF_INET;
        local.sin_addr = ep.address;
        local.sin_port = htons(ep.port);
        checked(::bind(fd, reinterpret_cast<const sockaddr*>(&local), sizeof(local)), "bind");
        if (multicast) {
            const ip_mreq request{ep.address, interface};
            checked(::setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &request, sizeof(request)), "IP_ADD_MEMBERSHIP");
        }
        socklen_t len = sizeof(local);
        checked(::getsockname(fd, reinterpret_cast<sockaddr*>(&local), &len), "getsockname");
        port = ntohs(local.sin_port);
    }

    void connect_recovery(Endpoint ep) {
        fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        checked(fd, "recovery socket");
        sockaddr_in peer{};
        peer.sin_family = AF_INET;
        peer.sin_addr = ep.address;
        peer.sin_port = htons(ep.port);
        checked(::connect(fd, reinterpret_cast<sockaddr*>(&peer), sizeof(peer)), "connect recovery");
    }
    bool request(const hft::MoldRequest& range) const {
        std::array<char, nexus::replay::kMoldHeaderBytes> wire{};
        std::memcpy(wire.data(), range.session.data(), range.session.size());
        hft::store_be(wire.data() + 10, range.first);
        hft::store_be(wire.data() + 18, range.count);
        const auto sent = ::send(fd, wire.data(), wire.size(), MSG_DONTWAIT);
        if (sent < 0 && (errno == EAGAIN || errno == EINTR || errno == ECONNREFUSED ||
                         errno == EHOSTUNREACH || errno == ENETUNREACH)) return false;
        checked(static_cast<int>(sent), "send recovery request");
        return true;
    }
};

using ReceiveBatch = nexus::net::UdpReceiveBatch<CMSG_SPACE(sizeof(std::uint32_t))>;

unsigned receive(ReceiveBatch& batch, const Socket& socket, unsigned limit, bool recovery) {
    const int n = batch.read(socket.fd, limit);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return 0;
    if (recovery && n < 0 && (errno == ECONNREFUSED || errno == EHOSTUNREACH || errno == ENETUNREACH))
        return 0;
    checked(n, "receive UDP batch");
    return static_cast<unsigned>(n);
}

std::span<const std::uint8_t> payload(ReceiveBatch& batch, Socket& socket, unsigned i) {
    auto& h = batch.header(i);
    if (h.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) throw std::runtime_error("Truncated UDP receive");
    for (auto* c = CMSG_FIRSTHDR(&h); c; c = CMSG_NXTHDR(&h, c)) {
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SO_RXQ_OVFL &&
            c->cmsg_len >= CMSG_LEN(sizeof(socket.drops)))
            std::memcpy(&socket.drops, CMSG_DATA(c), sizeof(socket.drops));
    }
    return batch.payload(i);
}

// Only valid, non-regressing exchange frontiers refresh a line. A backlog of
// old duplicates cannot keep a dead primary apparently up.
struct LineHealth {
    std::optional<Clock::time_point> last;
    std::uint64_t frontier{};
    bool live(Clock::time_point now, milliseconds interval) const noexcept {
        return last && now < *last + interval;
    }
    bool observe(std::span<const std::uint8_t> bytes, std::uint64_t cursor, Clock::time_point now) {
        const auto* p = reinterpret_cast<const char*>(bytes.data());
        const auto first = hft::load_be<std::uint64_t>(p + 10);
        const auto count = hft::load_be<std::uint16_t>(p + 18);
        const auto next = first + (count == nexus::replay::kEndSessionCount ? 0u : count);
        if (next < frontier || next < cursor || (count != 0 && last && next == frontier)) return false;
        frontier = next;
        last = now;
        return true;
    }
};

struct Recovery {
    struct Identity {
        dev_t device{};
        ino_t inode{};
        bool operator==(const Identity&) const = default;
    };
    static std::vector<Identity> generations(const Options& opts) {
        std::vector<Identity> found;
        for (const auto& path : opts.recovery_snapshots) {
            struct stat info{};
            if (::stat(path.c_str(), &info) < 0) {
                if (errno != ENOENT) throw std::system_error(errno, std::generic_category(), "stat recovery snapshot");
                found.push_back({});
            } else {
                if (!S_ISREG(info.st_mode)) throw std::runtime_error("Expected a regular recovery snapshot");
                found.push_back({info.st_dev, info.st_ino});
            }
        }
        return found;
    }
    using Chunk = std::vector<std::vector<std::uint8_t>>;
    std::ifstream file;
    std::future<Chunk> read_chunk;
    Chunk tape;
    bool file_enabled{}, eof{};
    std::size_t position{};
    bool snapshots_used{}, fresh_handoff{};
    std::vector<Identity> previous_generation;
    Clock::time_point handoff_deadline;
    std::uint64_t requests{}, early_requests{}, ignored{}, installed{};
    std::optional<hft::MoldRequest> outstanding;
    std::uint64_t request_cursor{};
    unsigned attempts{};
    std::future<std::unique_ptr<hft::ChannelBooks>> checkpoint;
    std::uint64_t episode{}, checkpoint_episode{}, checkpoint_loss{};

    explicit Recovery(const Options& opts) {
        if (opts.recovery.empty()) return;
        if (!std::filesystem::is_regular_file(opts.recovery)) throw std::runtime_error("Expected a regular recovery capture");
        file.open(opts.recovery, std::ios::binary);
        if (!file) throw std::runtime_error("Cannot open recovery capture");
        file_enabled = true;
    }
    bool consume_file(hft::DualFeed& feed, unsigned batch, Clock::time_point now) {
        if (!file_enabled || (eof && position == tape.size())) return false;
        if (position == tape.size()) {
            if (!read_chunk.valid()) {
                read_chunk = std::async(std::launch::async, [this, batch] {
                    Chunk block;
                    block.reserve(batch);
                    std::vector<std::uint8_t> data;
                    while (block.size() < batch && nexus::replay::read_datagram(file, data))
                        block.push_back(std::move(data));
                    return block;
                });
            }
            if (read_chunk.wait_for(milliseconds(0)) != std::future_status::ready) {
                feed.wait_for_reply(now + milliseconds(1));
                return true;
            }
            tape = read_chunk.get();
            position = 0;
            eof = tape.size() < batch;
        }
        while (position < tape.size() && feed.waiting()) feed.push(hft::FeedLine::Repair, tape[position++], now);
        if (!feed.waiting()) return true;
        if (eof) return false;
        feed.wait_for_reply(now + milliseconds(1));
        return true;
    }
    bool accepts(std::span<const std::uint8_t> bytes, const hft::DualFeed& feed) const noexcept {
        if (!outstanding || episode != feed.stats().gaps || !feed.waiting() ||
            bytes.size() < nexus::replay::kMoldHeaderBytes) return false;
        const auto* p = reinterpret_cast<const char*>(bytes.data());
        const auto count = hft::load_be<std::uint16_t>(p + 18);
        return !std::memcmp(p, outstanding->session.data(), outstanding->session.size()) &&
               hft::load_be<std::uint64_t>(p + 10) == outstanding->first &&
               count && count != nexus::replay::kEndSessionCount && count <= outstanding->count;
    }
    void service(hft::DualFeed& feed, Socket& socket, const Options& opts, Clock::time_point now) {
        const auto gap = feed.stats().gaps;
        if (gap != episode) {
            episode = gap;
            outstanding.reset();
            request_cursor = 0;
            attempts = 0;
            snapshots_used = fresh_handoff = false;
        }
        if (checkpoint.valid()) {
            if (checkpoint.wait_for(milliseconds(0)) == std::future_status::ready) {
                if (checkpoint_episode == gap && checkpoint_loss == feed.loss_generation()) {
                    auto candidate = checkpoint.get();
                    feed.restore(*candidate, now, fresh_handoff);
                    ++installed;
                    snapshots_used = true;
                    fresh_handoff = false;
                } else checkpoint = {};
                if (feed.waiting()) feed.wait_for_reply(now + milliseconds(1));
            } else feed.wait_for_reply(now + milliseconds(1));
            return;
        }
        // A short reply may fill only part of a request. Ask for the next
        // missing sequence immediately and give it a fresh retry budget.
        const bool advanced = request_cursor && request_cursor != feed.next_sequence();
        if (advanced) { outstanding.reset(); request_cursor = 0; attempts = 0; }
        // Trigger only the first request early. A persistently full window
        // must not burn the retry budget while the response is in flight.
        const bool early = !advanced && !feed.expired(now);
        const bool urgent_spin = opts.glimpse && !snapshots_used && feed.window_full();
        if (early && !urgent_spin && ((socket.fd < 0 && (!opts.glimpse || snapshots_used)) ||
            request_cursor || fresh_handoff || !feed.repair_pressure(*opts.repair_at, opts.gap_messages))) return;
        if (!fresh_handoff && !urgent_spin) {
            if (socket.fd >= 0 && attempts < opts.attempts) {
                if (const auto range = feed.missing_range()) {
                    request_cursor = range->first;
                    if (socket.request(*range)) {
                        outstanding = range;
                        ++requests;
                        if (early) ++early_requests;
                    }
                    ++attempts;
                    feed.wait_for_reply(now + milliseconds(opts.retry_ms));
                    return;
                }
            }
            if (consume_file(feed, opts.batch, now)) return;
        }
        if (feed.unknown_loss() && checkpoint_loss != feed.loss_generation()) snapshots_used = false;
        if (opts.glimpse && !snapshots_used) {
            if (!feed.session()) {
                if (!fresh_handoff) {
                    fresh_handoff = true;
                    handoff_deadline = now + milliseconds(opts.snapshot_wait_ms);
                }
                if (now >= handoff_deadline)
                    throw std::runtime_error("GLIMPSE needs a live Mold session");
                feed.wait_for_reply(now + milliseconds(1));
                return;
            }
            // Keep the live suffix while the worker builds a private image.
            // A new receive loss invalidates this generation before the swap.
            feed.hold_for_checkpoint();
            fresh_handoff = true;
            outstanding.reset();
            request_cursor = 0;
            attempts = 0;
            checkpoint_episode = gap;
            checkpoint_loss = feed.loss_generation();
            checkpoint = std::async(std::launch::async, [&opts, session = *feed.session()] {
                nexus::net::GlimpseClient client(milliseconds(opts.snapshot_wait_ms));
                return client.fetch(opts.glimpse->address, opts.glimpse->port, opts.symbols, session);
            });
            feed.wait_for_reply(now + milliseconds(1));
            return;
        }
        if (!opts.recovery_snapshots.empty() && !snapshots_used) {
            const auto generation = generations(opts);
            if (feed.unknown_loss()) {
                if (!fresh_handoff || checkpoint_loss != feed.loss_generation()) {
                    previous_generation = generation;
                    fresh_handoff = true;
                    checkpoint_loss = feed.loss_generation();
                    handoff_deadline = now + milliseconds(opts.snapshot_wait_ms);
                    outstanding.reset();
                    request_cursor = 0;
                    feed.hold_for_checkpoint();
                    // A provider must acquire its image after receiving this
                    // request. Replacing the files publishes the complete spin.
                    std::cout << "{\"event\":\"snapshot_required\",\"gap\":" << gap
                              << ",\"generation\":" << checkpoint_loss
                              << ",\"next_sequence\":" << feed.next_sequence() << ",\"session_hex\":";
                    if (feed.session()) std::cout << '"' << nexus::replay::session_hex(*feed.session()) << '"';
                    else std::cout << "null";
                    std::cout << "}\n" << std::flush;
                }
                if (now >= handoff_deadline) feed.require_complete();
                for (std::size_t i = 0; i < generation.size(); ++i)
                    if (!generation[i].inode || generation[i] == previous_generation[i]) {
                        feed.wait_for_reply(std::min(handoff_deadline, now + milliseconds(5)));
                        return;
                    }
            }
            checkpoint_episode = gap;
            checkpoint_loss = feed.loss_generation();
            checkpoint = std::async(std::launch::async, [&opts, generation] {
                std::vector<nexus::replay::Snapshot> states;
                for (const auto& path : opts.recovery_snapshots) {
                    states.push_back(nexus::replay::read_snapshot(path));
                }
                if (generation != generations(opts))
                    throw std::runtime_error("Recovery snapshot files changed during import");
                return std::make_unique<hft::ChannelBooks>(opts.symbols, states.front().next_sequence, states);
            });
            feed.wait_for_reply(now + milliseconds(1));
            return;
        }
        feed.require_complete();
    }
};

int run(Options opts) {
#ifdef HFT_DPDK
    std::optional<nexus::net::DpdkEnvironment> eal;
    if (opts.dpdk_a) eal.emplace(opts.eal);
    std::array<nexus::net::DpdkPort, 2> ports;
#endif
    const auto first = hft::configure_channel(opts.symbols, opts.snapshots, opts.first);
    hft::ChannelBooks books(opts.symbols, first, opts.snapshots);
    std::vector<nexus::replay::Snapshot>{}.swap(opts.snapshots);
    hft::DualFeed feed(books, opts.window, milliseconds(opts.gap_ms));
    Recovery repair(opts);
    std::array<Socket, 3> sockets;
#ifdef HFT_DPDK
    if (eal) {
        ports[0].open(*opts.dpdk_a, ntohl(opts.a->address.s_addr), opts.a->port);
        if (opts.b) ports[1].open(*opts.dpdk_b, ntohl(opts.b->address.s_addr), opts.b->port);
    } else
#endif
    {
        sockets[0].open(*opts.a, opts.interface_a.value_or(opts.interface));
        if (opts.b) sockets[1].open(*opts.b, opts.interface_b.value_or(opts.interface));
    }
    if (opts.server) sockets[2].connect_recovery(*opts.server);
    std::array<pollfd, 3> pollers{};
    for (unsigned i = 0; i < pollers.size(); ++i) pollers[i] = {sockets[i].fd, POLLIN, 0};
    const unsigned poll_count = opts.server ? 3 : (opts.b ? 2 : 1);
    ReceiveBatch batch(sockets[0].fd >= 0 || opts.server ? opts.batch : 0);
    std::array<LineHealth, 2> lines{};
    const auto heartbeat = milliseconds(std::min(opts.heartbeat_ms, opts.idle_ms));
    feed.defer_publication();
    if (opts.event_quotes) {
        books.set_market_listener(hft::write_market_event, &std::cout);
        books.set_quote_listener([](void* context, std::uint64_t next, std::span<const hft::QuoteChange> changes) noexcept {
            hft::write_quote_batch(std::cout, next, changes, static_cast<const hft::ChannelBooks*>(context));
            std::cout.flush();
        }, &books);
    }
    std::cout << "{\"event\":\"ready\",\"port_a\":" << (opts.a->port ? opts.a->port : sockets[0].port)
              << ",\"port_b\":" << (opts.b && opts.b->port ? opts.b->port : sockets[1].port)
              << "}\n" << std::flush;

    const char* reason = "receive_error";
    std::uint64_t received = 0;
    auto last = Clock::now();
    unsigned rotation{};
    std::optional<std::array<bool, 4>> previous;
    const auto notify = [&](Clock::time_point now) {
        if (!opts.event_quotes) return;
        const std::array status{lines[0].live(now, heartbeat), lines[1].live(now, heartbeat),
                                feed.valid(), books.ended()};
        if (status != previous) {
            std::cout << "{\"event\":\"status\",\"next_sequence\":" << books.next_sequence()
                      << ",\"line_a_live\":" << std::boolalpha << status[0]
                      << ",\"line_b_live\":" << status[1] << ",\"book_consistent\":" << (status[2] || books.ended())
                      << ",\"feed_live\":" << ((status[0] || status[1]) && !books.ended())
                      << ",\"valid\":" << (status[2] && (status[0] || status[1])) << "}\n" << std::flush;
        }
        previous = status;
        if (status[0] || status[1]) feed.publish_if_current();
    };
    const auto summary = [&](bool success, Clock::time_point now) {
        const auto& stats = feed.stats();
        const bool a = lines[0].live(now, heartbeat), b = lines[1].live(now, heartbeat);
        const bool live = !books.ended() && (a || b);
        const bool complete = success && !feed.waiting() && (books.valid() || books.ended());
        std::cout << "{\"event\":\"summary\",";
        hft::write_channel_state(std::cout, books, opts.symbols, complete, live);
        std::cout << ",\"book_consistent\":" << std::boolalpha << complete << ",\"feed_live\":" << live
                  << ",\"line_a_live\":" << a << ",\"line_b_live\":" << b
                  << ",\"degraded\":" << (opts.b && live && (a != b))
                  << ",\"stop_reason\":\"" << reason << "\",\"packets_a\":" << stats.datagrams[0]
                  << ",\"packets_b\":" << stats.datagrams[1] << ",\"repair_packets\":" << stats.datagrams[2]
                  << ",\"requests\":" << repair.requests << ",\"ignored_replies\":" << repair.ignored
                  << ",\"early_requests\":" << repair.early_requests
                  << ",\"restored_snapshots\":" << repair.installed
                  << ",\"duplicates\":" << stats.duplicates << ",\"rejected\":" << stats.rejected
                  << ",\"gaps\":" << stats.gaps << ",\"healed\":" << stats.healed
                  << ",\"healed_with_alternate\":" << stats.healed_with_alternate
                  << ",\"handoff_discards\":" << stats.handoff_discards
                  << ",\"peak_pending\":" << stats.peak_pending << ",\"max_healed_gap_ns\":" << stats.max_stale_ns;
#ifdef HFT_DPDK
        if (eal) {
            std::cout << ",\"dpdk_rx_errors_a\":" << ports[0].losses() << ",\"dpdk_rx_errors_b\":" << ports[1].losses();
        } else
#endif
        {
            std::cout << ",\"socket_drops_a\":" << sockets[0].drops << ",\"socket_drops_b\":" << sockets[1].drops;
        }
        std::cout << "}\n";
    };
    const auto ingest = [&](unsigned i, std::span<const std::uint8_t> bytes, bool dropped) {
        const auto now = Clock::now();
        reason = "recovery_failed";
        if (feed.expired(now)) repair.service(feed, sockets[2], opts, now);
        if (books.ended()) return;
        const auto source = static_cast<hft::FeedLine>(i);
        if (i == 2) {
            if (!repair.accepts(bytes, feed)) { ++repair.ignored; return; }
            feed.push(source, bytes, now);
        } else {
            ++received;
            if (dropped) feed.note_receive_loss(source, now);
            const auto cursor = books.next_sequence();
            if (feed.push(source, bytes, now) && lines[i].observe(bytes, cursor, now)) last = now;
            if ((opts.server || opts.glimpse) && feed.repair_pressure(*opts.repair_at, opts.gap_messages))
                repair.service(feed, sockets[2], opts, now);
        }
        notify(now);
    };
#ifdef HFT_DPDK
    const unsigned line_count = opts.b ? 2 : 1;
    unsigned first_port{};
    auto sample_errors = last + milliseconds(1);
    bool limit_sampled{};
#endif
    try {
        while (true) {
            auto now = Clock::now();
            const bool limit = opts.limit && received >= opts.limit;
#ifdef HFT_DPDK
            if (eal && !books.ended() && !limit_sampled && (now >= sample_errors || limit)) {
                reason = "receive_error";
                for (unsigned i = 0; i < line_count; ++i)
                    if (ports[i].observe_loss()) feed.note_receive_loss(static_cast<hft::FeedLine>(i), now);
                sample_errors = now + milliseconds(1);
                limit_sampled = limit;
            }
#endif
            reason = "recovery_failed";
            if (feed.waiting()) repair.service(feed, sockets[2], opts, now);
            notify(now);
            if (books.ended()) { reason = "end_session"; break; }
            if (limit && !feed.waiting()) { reason = "packet_limit"; break; }
            const auto idle = last + milliseconds(opts.idle_ms);
            if (!feed.waiting() && now >= idle) { reason = "idle_timeout"; break; }
            reason = "receive_error";
            int timeout = 0;
#ifdef HFT_DPDK
            if (eal && !limit) {
                for (unsigned n = 0; n < line_count; ++n) {
                    const unsigned i = first_port ^ n;
                    ports[i].poll(opts.batch, [&](auto bytes) {
                        ingest(i, bytes, false);
                        return !books.ended() && (!opts.limit || received < opts.limit);
                    });
                    if (books.ended() || (opts.limit && received >= opts.limit)) break;
                    reason = "receive_error";
                }
                if (opts.b) first_port ^= 1;
                // The recovery socket stays in the kernel. Poll it only during
                // a gap and never block while a PMD still needs servicing.
                if (!opts.server || !feed.waiting() || books.ended()) continue;
            } else
#endif
            {
                auto end = feed.deadline().value_or(idle);
                for (const auto& line : lines)
                    if (line.live(now, heartbeat)) end = std::min(end, *line.last + heartbeat);
                const auto ms = ceil<milliseconds>(end - now).count();
                timeout = static_cast<int>(std::clamp<std::int64_t>(ms, 0, INT_MAX));
                for (unsigned i = 0; i < 2; ++i) pollers[i].fd = limit ? -1 : sockets[i].fd;
            }
            const int ready = ::poll(pollers.data(), poll_count, timeout);
            if (ready < 0 && errno == EINTR) continue;
            checked(ready, "poll");
            unsigned next = rotation;
            for (int remaining = ready; remaining && !books.ended();) {
                const unsigned i = next;
                if (++next == poll_count) next = 0;
                if (!pollers[i].revents) continue;
                // Start the next pass after the first ready socket. Disabled
                // and idle sockets cannot bias priority towards line A.
                if (remaining == ready) rotation = next;
                --remaining;
                if (pollers[i].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                    if (i != 2) throw std::runtime_error("UDP receive socket failed");
                    int error = 0;
                    socklen_t len = sizeof(error);
                    checked(::getsockopt(sockets[i].fd, SOL_SOCKET, SO_ERROR, &error, &len), "recovery SO_ERROR");
                    if (!(pollers[i].revents & POLLIN)) continue;
                }
                unsigned budget = opts.batch;
                if (i != 2 && opts.limit) budget = std::min<std::uint64_t>(budget, opts.limit - received);
                if (!budget) continue;
                const auto n = receive(batch, sockets[i], budget, i == 2);
                for (unsigned k = 0; k < n && !books.ended(); ++k) {
                    const auto drops = sockets[i].drops;
                    const auto bytes = payload(batch, sockets[i], k);
                    ingest(i, bytes, drops != sockets[i].drops);
                }
            }
        }
        if (!received) throw std::runtime_error("No datagrams before idle timeout");
    } catch (...) {
        summary(false, Clock::now());
        throw;
    }
    summary(true, Clock::now());
    return 0;
}
}  // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 2 && std::string_view(argv[1]) == "--help") {
            std::cout << "hft_live --line-a IPV4:PORT [--line-b IPV4:PORT] [--interface IPV4] "
                         "[--symbol LOCATE:BASE:CAPACITY] [--start-sequence N] [--snapshot-in FILE] [--window N] "
                         "[--interface-a IPV4] [--interface-b IPV4] [--gap-ms N] [--idle-ms N] [--heartbeat-ms N] [--rx-batch N] "
                         "[--repair-at N] [--gap-messages N] "
                         "[--max-packets N] [--event-quotes] [--recovery-server IPV4:PORT] [--retry-ms N] [--attempts N] "
                         "[--recovery CAPTURE] [--recovery-snapshot FILE]... [--glimpse IPV4:PORT] [--snapshot-wait-ms N] "
#ifdef HFT_DPDK
                         "[--dpdk-port-a ID [--dpdk-port-b ID] -- EAL_OPTIONS] "
#endif
                         "\n";
            return 0;
        }
        return run(options(argc, argv));
    } catch (const std::exception& e) {
        std::cerr << "Live error: " << e.what() << '\n';
        return 2;
    }
}
