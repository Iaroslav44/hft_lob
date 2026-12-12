#pragma once
#include "dpdk_rx.h"

#ifdef HFT_DPDK
namespace nexus::net {

class DpdkRxTx : public DpdkRxPoller {
public:
    using DpdkRxPoller::DpdkRxPoller;

    // Requires a separately configured TX queue. The caller retains the
    // unsent suffix starting at the returned index.
    std::uint16_t transmit(rte_mbuf** packets, std::uint16_t count) const noexcept {
        return rte_eth_tx_burst(port_id_, queue_id_, packets, count);
    }
};

} // namespace nexus::net
#endif
