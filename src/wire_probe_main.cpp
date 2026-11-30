#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#include <arpa/inet.h>
#include <linux/errqueue.h>
#include <linux/net_tstamp.h>
#include <net/if.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "nexus/md/channel_report.h"
#include "nexus/net/udp_receive_batch.h"
#include "nexus/replay/dual_feed.h"

namespace {
using Clock = std::chrono::steady_clock;
constexpr std::string_view usage =
    "Usage: hft_wire_probe IFACE BIND_IPV4 PORT LOCATE BASE CAPACITY SAMPLES [START] "
    "[--software] [--line-b-port PORT] [--gap-ms MS] [--window N]";

void check(int rc, const char* operation) {
    if (rc < 0) throw std::system_error(errno, std::generic_category(), operation);
}

struct Socket {
    int fd = -1;
    std::uint32_t receive_drops{};
    // Linux restarts the TX notification ID at zero for each socket.
    std::vector<std::uint32_t> sample_ids;
    Socket() = default;
    ~Socket() { if (fd >= 0) close(fd); }
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;

    std::uint16_t open(const char* iface, in_addr address, std::uint16_t port, int flags) {
        fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        check(fd, "socket");
        check(setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, iface, std::strlen(iface) + 1), "SO_BINDTODEVICE");
        check(setsockopt(fd, SOL_SOCKET, SO_TIMESTAMPING_NEW, &flags, sizeof(flags)), "SO_TIMESTAMPING_NEW");
        const int report_drops = 1;
        check(setsockopt(fd, SOL_SOCKET, SO_RXQ_OVFL, &report_drops, sizeof(report_drops)), "SO_RXQ_OVFL");
        sockaddr_in local{};
        local.sin_family = AF_INET;
        local.sin_addr = address;
        local.sin_port = htons(port);
        check(bind(fd, reinterpret_cast<sockaddr*>(&local), sizeof(local)), "bind");
        socklen_t extent = sizeof(local);
        check(getsockname(fd, reinterpret_cast<sockaddr*>(&local), &extent), "getsockname");
        return ntohs(local.sin_port);
    }
};

struct Mark {
    std::int64_t ns = 0;
    std::uint32_t id = 0;
    bool has_id = false;
    std::optional<std::uint32_t> receive_drops;
};

Mark timestamp(msghdr& message, bool software) {
    if (message.msg_flags & (MSG_CTRUNC | MSG_TRUNC)) throw std::runtime_error("Truncated timestamp or packet");
    Mark result;
    for (auto* c = CMSG_FIRSTHDR(&message); c; c = CMSG_NXTHDR(&message, c)) {
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SO_TIMESTAMPING_NEW &&
            c->cmsg_len >= CMSG_LEN(sizeof(scm_timestamping64))) {
            scm_timestamping64 stamps{};
            std::memcpy(&stamps, CMSG_DATA(c), sizeof(stamps));
            const auto& t = stamps.ts[software ? 0 : 2];
            if (t.tv_sec < 0 || t.tv_nsec < 0 || t.tv_nsec >= 1000000000 ||
                t.tv_sec > (std::numeric_limits<std::int64_t>::max() - t.tv_nsec) / 1000000000)
                throw std::runtime_error("Invalid kernel timestamp");
            result.ns = t.tv_sec * 1000000000 + t.tv_nsec;
        }
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SO_RXQ_OVFL &&
            c->cmsg_len >= CMSG_LEN(sizeof(std::uint32_t))) {
            std::uint32_t drops;
            std::memcpy(&drops, CMSG_DATA(c), sizeof(drops));
            result.receive_drops = drops;
        }
        if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_RECVERR &&
            c->cmsg_len >= CMSG_LEN(sizeof(sock_extended_err))) {
            sock_extended_err err{};
            std::memcpy(&err, CMSG_DATA(c), sizeof(err));
            if (err.ee_origin != SO_EE_ORIGIN_TIMESTAMPING || err.ee_errno != ENOMSG ||
                err.ee_info != SCM_TSTAMP_SND)
                throw std::runtime_error("Unexpected UDP error queue notification");
            result.id = err.ee_data;
            result.has_id = true;
        }
    }
    return result;
}

// Linux can enable RX software stamping asynchronously. Keep the measurement
// sockets armed while a private loopback socket verifies the receive path.
void wait_for_software_timestamp() {
    Socket probe;
    probe.fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    check(probe.fd, "timestamp readiness socket");
    const int flags = SOF_TIMESTAMPING_SOFTWARE | SOF_TIMESTAMPING_RX_SOFTWARE;
    check(setsockopt(probe.fd, SOL_SOCKET, SO_TIMESTAMPING_NEW, &flags, sizeof(flags)), "SO_TIMESTAMPING_NEW");
    sockaddr_in loop{};
    loop.sin_family = AF_INET;
    loop.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    check(bind(probe.fd, reinterpret_cast<sockaddr*>(&loop), sizeof(loop)), "bind timestamp readiness socket");
    socklen_t len = sizeof(loop);
    check(getsockname(probe.fd, reinterpret_cast<sockaddr*>(&loop), &len), "getsockname");
    check(connect(probe.fd, reinterpret_cast<sockaddr*>(&loop), len), "connect timestamp readiness socket");
    char byte{};
    iovec io{&byte, sizeof(byte)};
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(scm_timestamping64))];
    const auto deadline = Clock::now() + std::chrono::seconds(2);
    do {
        if (send(probe.fd, &byte, sizeof(byte), 0) < 0 && errno != EINTR && errno != EAGAIN)
            check(-1, "send timestamp readiness packet");
        msghdr msg{};
        msg.msg_iov = &io;
        msg.msg_iovlen = 1;
        msg.msg_control = control;
        msg.msg_controllen = sizeof(control);
        const auto n = recvmsg(probe.fd, &msg, 0);
        if (n >= 0 && timestamp(msg, true).ns != 0) return;
        if (n < 0 && errno != EINTR && errno != EAGAIN) check(-1, "receive timestamp readiness packet");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    } while (Clock::now() < deadline);
    throw std::runtime_error("Kernel did not supply an RX software timestamp during startup");
}

struct Sample {
    std::uint64_t next = 0;
    std::int64_t rx = 0, tx = 0, process_ns = 0;
    std::uint32_t tx_id = 0;
    unsigned line = 0;
    bool recovered = false;
};

struct Publication {
    std::uint64_t next{};
    hft::QuoteChange quote{};
    Clock::time_point time{};

    static void capture(void* context, std::uint64_t next, std::span<const hft::QuoteChange> changes) noexcept {
        auto& publication = *static_cast<Publication*>(context);
        publication.time = Clock::now();
        publication.next = next;
        publication.quote = changes.front();
    }
};

int run(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--help") {
        std::cout << usage << '\n';
        return 0;
    }
    if (argc < 8) throw std::invalid_argument(std::string(usage));
    int arg = 8;
    std::uint64_t first = 1;
    if (arg < argc && !std::string_view(argv[arg]).starts_with("--")) first = hft::channel_number<std::uint64_t>(argv[arg++]);
    bool software = false;
    std::optional<std::uint16_t> port_b;
    unsigned gap_ms = 50, window = 32;
    while (arg < argc) {
        const std::string_view key = argv[arg++];
        if (key == "--software") software = true;
        else if (arg == argc) throw std::invalid_argument(std::string(usage));
        else if (key == "--line-b-port") port_b = hft::channel_number<std::uint16_t>(argv[arg++]);
        else if (key == "--gap-ms") gap_ms = hft::channel_number<unsigned>(argv[arg++]);
        else if (key == "--window") window = hft::channel_number<unsigned>(argv[arg++]);
        else throw std::invalid_argument(std::string(usage));
    }
    if (std::strlen(argv[1]) >= IFNAMSIZ || !if_nametoindex(argv[1]))
        throw std::invalid_argument("Unknown network interface");
    const auto port = hft::channel_number<std::uint16_t>(argv[3]);
    const auto locate = hft::channel_number<std::uint16_t>(argv[4]);
    const std::array config{hft::BookConfig{locate, hft::channel_number<std::uint32_t>(argv[5]), hft::channel_number<std::uint32_t>(argv[6])}};
    const auto count = hft::channel_number<std::uint32_t>(argv[7]);
    if (count == 0) throw std::invalid_argument("Sample count must be positive");
    hft::ChannelBooks books(config, first);
    Publication publication;
    books.set_quote_listener(Publication::capture, &publication);
    hft::DualFeed feed(books, window, std::chrono::milliseconds(gap_ms));
    std::vector<Sample> samples(count);
    in_addr address{};
    if (inet_pton(AF_INET, argv[2], &address) != 1) throw std::invalid_argument("Invalid bind address");
    const int flags = SOF_TIMESTAMPING_OPT_ID | SOF_TIMESTAMPING_OPT_TSONLY |
        (software ? SOF_TIMESTAMPING_SOFTWARE | SOF_TIMESTAMPING_RX_SOFTWARE | SOF_TIMESTAMPING_TX_SOFTWARE :
                    SOF_TIMESTAMPING_RAW_HARDWARE | SOF_TIMESTAMPING_RX_HARDWARE | SOF_TIMESTAMPING_TX_HARDWARE);
    std::array<Socket, 2> sockets;
    std::array<std::uint16_t, 2> ports{};
    const unsigned lines = port_b ? 2 : 1;
    for (unsigned i = 0; i < lines; ++i) {
        ports[i] = sockets[i].open(argv[1], address, i == 0 ? port : *port_b, flags);
        sockets[i].sample_ids.reserve(count);
    }
    if (software) wait_for_software_timestamp();

    constexpr unsigned budget = 8;
    nexus::net::UdpReceiveBatch<512, true> batch(budget);
    for (unsigned i = 0; i < lines; ++i)
        std::cerr << (i == 0 ? "Listening on port " : "Line B on port ") << ports[i] << '\n';
    std::uint32_t sent = 0, finished = 0;
    auto deadline = Clock::now() + std::chrono::seconds(5);
    const auto process = [&](unsigned line, bool tx, unsigned index) {
        auto& sock = sockets[line];
        auto& msg = batch.header(index);
        const auto mark = timestamp(msg, software);
        if (tx) {
            if (!mark.ns) throw std::runtime_error("Selected TX timestamp missing");
            if (!mark.has_id || mark.id >= sock.sample_ids.size()) throw std::runtime_error("Unknown TX timestamp ID");
            auto& sample = samples[sock.sample_ids[mark.id]];
            if (sample.tx || mark.ns < sample.rx) throw std::runtime_error("Duplicate TX stamp or clock discontinuity");
            sample.tx = mark.ns;
            ++finished;
        } else {
            const auto start = Clock::now();
            const auto source = line ? hft::FeedLine::B : hft::FeedLine::A;
            if (mark.receive_drops && *mark.receive_drops != sock.receive_drops) {
                sock.receive_drops = *mark.receive_drops;
                feed.note_receive_loss(source, start);
            }
            const auto was_waiting = feed.waiting();
            publication.next = 0;
            const auto bytes = batch.payload(index);
            feed.push(source, bytes, start);
            if (books.ended()) throw std::runtime_error("Session ended before sample target");
            if (!publication.next || !feed.valid()) return;
            if (!mark.ns) throw std::runtime_error("Selected RX timestamp missing on the triggering datagram");
            const auto& bid = publication.quote.bid;
            const auto& ask = publication.quote.ask;
            std::array<char, 43> reply{};
            std::memcpy(reply.data(), bytes.data(), 10);
            hft::store_be(reply.data() + 10, publication.next);
            reply[18] = static_cast<char>(int(bid.valid) | (int(ask.valid) << 1));
            hft::store_be(reply.data() + 19, bid.price);
            hft::store_be(reply.data() + 23, bid.qty);
            hft::store_be(reply.data() + 31, ask.price);
            hft::store_be(reply.data() + 35, ask.qty);
            const auto written = sendto(sock.fd, reply.data(), reply.size(), 0,
                                        static_cast<const sockaddr*>(msg.msg_name), msg.msg_namelen);
            check(static_cast<int>(written), "sendto");
            if (static_cast<std::size_t>(written) != reply.size()) throw std::runtime_error("Incomplete quote reply");
            samples[sent] = {publication.next, mark.ns, 0,
                std::chrono::duration_cast<std::chrono::nanoseconds>(publication.time - start).count(),
                static_cast<std::uint32_t>(sock.sample_ids.size()), line, was_waiting};
            sock.sample_ids.push_back(sent++);
        }
        deadline = Clock::now() + std::chrono::seconds(5);
    };
    const auto receive = [&](unsigned line, unsigned limit, bool tx) {
        const int n = batch.read(sockets[line].fd, limit, tx);
        if (n < 0 && errno == EINTR) return;
        if (n < 0 && errno == EAGAIN) {
            if (tx) {
                int error{};
                socklen_t size = sizeof(error);
                check(getsockopt(sockets[line].fd, SOL_SOCKET, SO_ERROR, &error, &size), "SO_ERROR");
                if (error) throw std::system_error(error, std::generic_category(), "UDP socket");
            }
            return;
        }
        check(n, "recvmmsg");
        for (int i = 0; i < n; ++i) process(line, tx, static_cast<unsigned>(i));
    };
    std::array<pollfd, 2> pollers{{{sockets[0].fd, 0, 0}, {sockets[1].fd, 0, 0}}};
    unsigned first_line = 0;
    while (finished < count) {
        const auto now = Clock::now();
        if (feed.expired(now)) feed.require_complete();
        if (now >= deadline) throw std::runtime_error("Timed out waiting for a changed quote or its TX timestamp");
        const auto until = std::min(deadline, feed.deadline().value_or(deadline));
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(until - now).count();
        for (auto& socket : pollers) socket.events = sent < count ? POLLIN : 0;
        const int rc = poll(pollers.data(), lines, static_cast<int>(left));
        if (rc < 0 && errno == EINTR) continue;
        check(rc, "poll");
        if (rc == 0) continue;
        // Bound each drain so the other line and the TX error queue get a turn.
        for (unsigned turn = 0; turn < lines; ++turn) {
            const unsigned line = first_line ^ turn;
            const auto ready = pollers[line].revents;
            if (ready & (POLLNVAL | POLLHUP)) throw std::runtime_error("Probe socket unavailable");
            if (ready & POLLERR) receive(line, budget, true);
            if ((ready & POLLIN) && sent < count) receive(line, std::min(count - sent, budget), false);
        }
        if (lines == 2) first_line ^= 1;
    }
    std::cout << "stamp_source,tx_id,next_sequence,rx_ns,tx_ns,rx_to_tx_ns,host_apply_ns,line,recovered\n";
    for (const auto& s : samples) {
        std::cout << (software ? "software" : "hardware") << ',' << s.tx_id << ',' << s.next << ',' << s.rx << ','
                  << s.tx << ',' << s.tx - s.rx << ',' << s.process_ns << ',' << (s.line ? 'B' : 'A')
                  << ',' << s.recovered << '\n';
    }
    return 0;
}
} // namespace

int main(int argc, char** argv) {
    try { return run(argc, argv); }
    catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
