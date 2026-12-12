#pragma once
#ifdef HFT_DPDK

#include <rte_eal.h>
#include <rte_errno.h>
#include <rte_ethdev.h>
#include <rte_ip.h>
#include <rte_mbuf.h>

#include <arpa/inet.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "nexus/replay/pcap.h"

namespace nexus::net {

class DpdkEnvironment {
public:
    explicit DpdkEnvironment(std::vector<std::string>& args) {
        std::vector<char*> argv;
        argv.reserve(args.size() + 2);
        for (auto& arg : args) argv.push_back(arg.data());
        // EAL leaves the separator as argv[0] of the remaining application.
        char separator[] = "--";
        argv.push_back(separator);
        argv.push_back(nullptr);
        const int consumed = rte_eal_init(static_cast<int>(args.size() + 1), argv.data());
        if (consumed < 0) throw std::runtime_error(std::string("rte_eal_init: ") + rte_strerror(rte_errno));
        if (static_cast<std::size_t>(consumed) != args.size()) {
            rte_eal_cleanup();
            throw std::invalid_argument("Unexpected arguments after DPDK options");
        }
    }
    ~DpdkEnvironment() { rte_eal_cleanup(); }
    DpdkEnvironment(const DpdkEnvironment&) = delete;
    DpdkEnvironment& operator=(const DpdkEnvironment&) = delete;
};

class DpdkRxPoller {
protected:
    std::uint16_t port_id_;
    std::uint16_t queue_id_;

public:
    DpdkRxPoller(std::uint16_t port_id, std::uint16_t queue_id)
        : port_id_(port_id), queue_id_(queue_id) {}

    // All mbufs belong to this burst, including any suffix after a stop
    // request or an exception. Consumers may borrow the data only in callback.
    template<typename Handler>
    void poll(unsigned batch, Handler&& handler) const {
        struct Burst {
            std::array<rte_mbuf*, 32> packets;
            std::uint16_t count{};
            ~Burst() { if (count) rte_pktmbuf_free_bulk(packets.data(), count); }
        } burst;
        if (!batch || batch > burst.packets.size() || batch % 8)
            throw std::invalid_argument("Expected a DPDK burst of 8, 16, 24 or 32");
        burst.count = rte_eth_rx_burst(port_id_, queue_id_, burst.packets.data(), batch);
        for (unsigned i = 0; i < burst.count; ++i) {
            auto* packet = burst.packets[i];
            if (packet->nb_segs != 1 && rte_pktmbuf_linearize(packet) != 0)
                throw std::runtime_error("DPDK packet exceeds the contiguous receive buffer");
            const std::span frame{rte_pktmbuf_mtod(packet, const std::uint8_t*), rte_pktmbuf_data_len(packet)};
            if (!handler(frame, packet->ol_flags)) break;
        }
    }
};

// One dedicated RX-only port per feed. The EAL must outlive all ports.
class DpdkPort {
    std::uint16_t port_{}, udp_port_{};
    std::uint32_t destination_{};
    rte_mempool* pool_{};
    bool configured_{}, started_{};
    std::uint64_t baseline_{}, losses_{};

    static void check(int rc, const char* operation) {
        if (rc < 0) throw std::runtime_error(std::string(operation) + ": " + rte_strerror(-rc));
    }
    std::uint64_t errors() const {
        rte_eth_stats stats{};
        check(rte_eth_stats_get(port_, &stats), "rte_eth_stats_get");
        return stats.imissed + stats.ierrors + stats.rx_nombuf;
    }
    static bool valid_checksums(const replay::UdpDatagram& d, std::uint64_t flags) noexcept {
        const auto ip = flags & RTE_MBUF_F_RX_IP_CKSUM_MASK;
        const auto udp = flags & RTE_MBUF_F_RX_L4_CKSUM_MASK;
        if (ip == RTE_MBUF_F_RX_IP_CKSUM_BAD || udp == RTE_MBUF_F_RX_L4_CKSUM_BAD) return false;
        if (ip == RTE_MBUF_F_RX_IP_CKSUM_UNKNOWN &&
            rte_raw_cksum(d.ip_header.data(), d.ip_header.size()) != 0xffff) return false;
        // IPv4 permits an omitted UDP checksum. For UNKNOWN offload status
        // include both addresses, protocol and UDP length in the pseudo-header.
        if (udp != RTE_MBUF_F_RX_L4_CKSUM_UNKNOWN || !(d.udp[6] | d.udp[7])) return true;
        std::uint32_t sum = ntohs(rte_raw_cksum(d.ip_header.data() + 12, 8)) +
                            ntohs(rte_raw_cksum(d.udp.data(), d.udp.size())) + 17u + d.udp.size();
        sum = (sum & 0xffff) + (sum >> 16);
        return (sum & 0xffff) + (sum >> 16) == 0xffff;
    }
public:
    DpdkPort() = default;
    DpdkPort(const DpdkPort&) = delete;
    DpdkPort& operator=(const DpdkPort&) = delete;
    ~DpdkPort() {
        if (started_) rte_eth_dev_stop(port_);
        if (configured_) rte_eth_dev_close(port_);
        if (pool_) rte_mempool_free(pool_);
    }

    void open(std::uint16_t port, std::uint32_t destination, std::uint16_t udp_port) {
        if (configured_ || !rte_eth_dev_is_valid_port(port)) throw std::invalid_argument("Invalid DPDK port");
        port_ = port;
        destination_ = destination;
        udp_port_ = udp_port;
        rte_eth_dev_info info{};
        check(rte_eth_dev_info_get(port, &info), "rte_eth_dev_info_get");
        rte_eth_conf config{};
        config.rxmode.offloads = info.rx_offload_capa &
            (RTE_ETH_RX_OFFLOAD_IPV4_CKSUM | RTE_ETH_RX_OFFLOAD_UDP_CKSUM);
        // The AF_XDP PMD binds a queue pair to one socket, even for RX-only
        // applications. Reserve extra mbufs for its UMEM fill ring.
        const bool xdp = info.driver_name && std::string_view(info.driver_name) == "net_af_xdp";
        check(rte_eth_dev_configure(port, 1, xdp ? 1 : 0, &config), "rte_eth_dev_configure");
        configured_ = true;
        std::uint16_t descriptors = 512, tx_descriptors = 512;
        check(rte_eth_dev_adjust_nb_rx_tx_desc(port, &descriptors, &tx_descriptors), "rte_eth_dev_adjust_nb_rx_tx_desc");
        const int socket = rte_eth_dev_socket_id(port);
        const auto name = "nexus_rx_" + std::to_string(port);
        pool_ = rte_pktmbuf_pool_create(name.c_str(), std::max(xdp ? 8191u : 2047u, 2u * descriptors + 255u),
                                       128, 0, RTE_MBUF_DEFAULT_BUF_SIZE, socket);
        if (!pool_) throw std::runtime_error(std::string("rte_pktmbuf_pool_create: ") + rte_strerror(rte_errno));
        auto rx = info.default_rxconf;
        rx.offloads = config.rxmode.offloads;
        check(rte_eth_rx_queue_setup(port, 0, descriptors, socket, &rx, pool_), "rte_eth_rx_queue_setup");
        if (xdp) check(rte_eth_tx_queue_setup(port, 0, tx_descriptors, socket, nullptr), "rte_eth_tx_queue_setup");
        check(rte_eth_dev_start(port), "rte_eth_dev_start");
        started_ = true;
        if (!xdp && IN_MULTICAST(destination)) {
            rte_ether_addr mac{{0x01, 0x00, 0x5e, static_cast<std::uint8_t>((destination >> 16) & 0x7f),
                                static_cast<std::uint8_t>(destination >> 8), static_cast<std::uint8_t>(destination)}};
            if (rte_eth_dev_set_mc_addr_list(port, &mac, 1) < 0)
                check(rte_eth_allmulticast_enable(port), "rte_eth_allmulticast_enable");
        }
        baseline_ = errors();
    }

    [[nodiscard]] bool observe_loss() {
        const auto observed = errors() - baseline_;
        if (losses_ == observed) return false;
        losses_ = observed;
        return true;
    }
    [[nodiscard]] std::uint64_t losses() const noexcept { return losses_; }

    template<typename Handler>
    void poll(unsigned batch, Handler&& handler) const {
        DpdkRxPoller(port_, 0).poll(batch, [&](auto frame, std::uint64_t flags) {
            const auto d = replay::udp_datagram(frame, udp_port_, destination_);
            if (!d) return true;
            if (!valid_checksums(*d, flags)) throw std::runtime_error("Invalid IPv4 or UDP checksum");
            return handler(d->udp.subspan(8));
        });
    }
};

} // namespace nexus::net
#endif
