# Live UDP and redundant MoldUDP64 feeds

`hft_live` receives IPv4 unicast or multicast on Linux. Both feed lines carry
copies of one MoldUDP64 session. The receiver orders messages by their channel
sequence, then routes ITCH lifecycle events to subscribed stock locates. Orders
from different locates can use the same ID. Informational records, empty blocks
and unsubscribed locates still advance the shared cursor.

## Run under Linux or WSL

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --target hft_live -j
python3 tests/test_udp_live.py --program ./build/hft_live

./build/hft_live --line-a 127.0.0.1:18001 --line-b 127.0.0.1:18002 \
  --symbol 1:0:4096 --symbol 2:0:4096 --window 128 --gap-ms 50
```

On a multicast network, substitute the subscribed group endpoints and the local
IPv4 addresses of the receiving interfaces, e.g. `--line-a 239.10.0.1:18001
--line-b 239.10.0.2:18001 --interface-a 192.0.2.10 --interface-b 198.51.100.10`. Each socket joins its own
group. Omitting line B runs the same sequencer with one input. Port zero asks
Linux to select a port; the first JSON record contains `port_a` and `port_b`
once both sockets are ready.

| Option | Meaning |
| --- | --- |
| `--symbol LOCATE:BASE:CAPACITY` | One book per occurrence. The default is `1:0:4096`. |
| `--start-sequence N` | First expected sequence on a known empty book. Default 1. |
| `--snapshot-in FILE` | Repeat once per subscribed locate to resume a populated channel. The snapshots supply all symbol settings and the start sequence. |
| `--window N` | Maximum retained future datagrams, 1–1024. Default 128. Slots are reserved at startup. |
| `--interface-a IPV4`, `--interface-b IPV4` | Multicast membership interface per line. `--interface IPV4` supplies the common default. |
| `--rx-batch N` | 1 uses one nonblocking `recvmsg`. Values 2–32 use `recvmmsg(MSG_DONTWAIT)`. Default 8. Each ready socket gets at most one batch per pass and the first socket rotates. |
| `--gap-ms N` | Maximum initial wait for a redundant copy. Default 50 ms. |
| `--repair-at N` | Issue the first unicast request once N future datagrams are retained. Default 16, reduced to half the window rounded up for windows smaller than 32. Range 1–window. |
| `--gap-messages N` | Also request early if the observed frontier is at least N messages beyond the cursor. Default 256. |
| `--heartbeat-ms N` | Per-line freshness interval, default 3000 ms, capped at the configured idle interval. A timely in-sequence heartbeat keeps a quiet market live. |
| `--idle-ms N` | Stop after this much inactivity on both live lines. Default 5000 ms. An unresolved gap must still be repaired. |
| `--max-packets N` | Stop after N matching live datagrams, including duplicates. Default 0 runs until idle or session end. |
| `--event-quotes` | Emit status transitions, supported market events and committed changed BBOs as newline-delimited JSON on stdout. |
| `--recovery-server IPV4:PORT` | Unicast MoldUDP64 re-request endpoint. Both live lines continue receiving during repair. |
| `--attempts N`, `--retry-ms N` | Request budget per missing cursor and wait between attempts, defaults 3 and 50 ms. A short reply advances the cursor and triggers the next request immediately. |
| `--recovery FILE` | Optional length-prefixed Mold repair capture. A worker reads at most one batch ahead while the live sockets stay active. |
| `--recovery-snapshot FILE` | Repeat in subscription order for trusted, active NXSBOOK1 images. Each must match its locate, configuration, session and common cursor. |
| `--glimpse IPV4:PORT` | Obtain a fresh Nasdaq GLIMPSE spin after a gap. Mutually exclusive with `--recovery-snapshot`. |
| `--snapshot-wait-ms N` | Deadline for a fresh file handoff or GLIMPSE spin. Default 1000 ms. |

## Optional DPDK input

The default build uses Linux UDP sockets. Enable the poll-mode driver with
`-DHFT_DPDK=ON` and a `libdpdk` pkg-config installation (21.11 or later).
The DPDK build still uses sockets unless a DPDK port is selected. Every line
needs a dedicated port ID and a nonzero destination IP and UDP port. Two
separate ports may receive the same destination. Pass EAL arguments after
`--`. For example, with the optional `net_pcap` driver:

```sh
cmake -S . -B build-dpdk -DCMAKE_BUILD_TYPE=Release -DHFT_DPDK=ON
cmake --build build-dpdk --target hft_live -j
./build-dpdk/hft_live --line-a 192.0.2.1:18000 --dpdk-port-a 0 \
  --symbol 1:0:4096 --rx-batch 8 -- -l 2 --no-pci --no-huge \
  --vdev=net_pcap0,rx_pcap=feed.pcap
python3 tests/test_dpdk_live.py --program ./build-dpdk/hft_live
```

For a second line, add `--line-b IP:PORT --dpdk-port-b 1` before the separator
and supply the second device through EAL. On hardware, use the site's EAL
allowlist, memory, NUMA and core settings. The receiver owns queue 0, starts
each dedicated port with one RX queue and polls bursts of 8, 16, 24 or 32
frames. It alternates first service between A and B. Only the recovery socket
uses kernel UDP, so it needs its own reachable kernel route. On a dedicated
hardware port DPDK configures multicast MAC reception. Arrange switch forwarding or IGMP membership
externally. The socket `--interface*` arguments do not apply to these ports.

For a kernel-managed NIC, a DPDK installation with the
[AF_XDP driver](https://doc.dpdk.org/guides/nics/af_xdp.html) can expose one
dedicated host queue as a virtual port. For example, pass
`--no-pci --vdev=net_af_xdp0,iface=feed0,start_queue=0,queue_count=1` to EAL.
The receiver configures the [required queue pair](https://github.com/DPDK/dpdk/blob/main/drivers/net/af_xdp/rte_eth_af_xdp.c)
and uses only RX. The host must provide XDP socket support, permission to
attach the program, flow steering and multicast membership. Isolate the feed
from management and recovery traffic. Filtering by destination in userspace
occurs after XDP redirects frames away from the kernel. Supply complete wire
checksums when the driver cannot report verification. Zero-copy support
depends on the NIC, driver and kernel.

The parser checks Ethernet VLAN tags, IPv4 and UDP extents, destination IP
and port. It accepts a verified hardware checksum status and checks unknown
status in software. An omitted IPv4 UDP checksum is permitted. Use a standard
MTU and complete frames with wire checksums. Fragmented IP, invalid checksums
and packets too large to linearise fail closed. Each burst keeps ownership of
its packet buffers until the handler returns. Future ranges are copied to
the same bounded reorder window as socket traffic.

The receiver samples PMD errors once per millisecond and at the packet limit.
`dpdk_rx_errors_a` and `dpdk_rx_errors_b` sum reported changes in `imissed`,
`ierrors` and `rx_nombuf` since start. A change marks the channel stale with
unknown loss. Counter coverage depends on the driver and errors can overlap.
These values count error indications and cannot establish an exact number of
missing messages.

## Commit and recovery boundaries

The receiver validates the complete datagram before committing its new suffix.
It applies routed events to a staging book for each locate, then repeats the
validated transitions on the visible books. This preserves a common packet
boundary across instruments, even when a later instrument has an invalid
transition. A late duplicate or the overlapping prefix of a repacketized copy
cannot apply twice. The redundant lines are expected to carry identical message
content for a given session and sequence. There is no historical payload archive.

A future datagram makes the channel stale. The bounded window holds payloads
and the end marker while either line can supply the missing prefix. Future
heartbeats advance the observed frontier without consuming a slot. A framed packet
with invalid ITCH bytes is quarantined until a valid copy covers its whole
range. With unreadable framing or an observed kernel receive-queue drop the
upper bound is unknown. A delayed heartbeat from the other line cannot clear
this uncertainty. The channel refuses checkpoint export throughout the gap.
An explicit fresh checkpoint or a contiguous session end resolves the loss.

With a recovery server or GLIMPSE configured, the first of three conditions starts
repair for a known range: the gap timer expires, pending occupancy reaches
`--repair-at`, or the observed sequence distance reaches `--gap-messages`.
The distance includes buffered data and heartbeat evidence. Repeated copies
of a retained packet consume no extra slots. Only the initial request can
be accelerated by pressure. Persistent pressure cannot spend another retry
at the same cursor before `--retry-ms`. The `early_requests` counter is a
subset of `requests`. File-only recovery still uses the gap timer.

Allow headroom beyond the trigger for distinct datagrams that can arrive
while the reply is in flight. A starting estimate is the peak arrival rate
times the repair round trip, rounded up, plus a burst margin. Increase the
window or lower the trigger if this exceeds the remaining capacity. During
normal reordering a full receiver can still accept a missing prefix or an exact
duplicate. A further distinct future datagram fails closed.

Network repair requests contain the ten session bytes, the first missing sequence
and the requested message count in network byte order. The connected unicast
socket admits replies from the configured server. Each reply must start at the
requested cursor and fit within its requested count. A short response can be a
successful partial repair. See the [MoldUDP64 request specification](https://nasdaqtrader.com/content/technicalsupport/specifications/dataproducts/moldudp64.pdf).

On exhaustion, the optional [repair file](REPLAY.md) and trusted checkpoint
files supply fallback. A known gap may use an existing checkpoint at or ahead
of the committed cursor; retained suffixes are reapplied and earlier ranges
discarded. Checkpoints load on a worker while the receiver services the sockets.
An unknown loss emits a `snapshot_required` record containing the session,
cursor, gap episode and loss generation. A cooperating provider must acquire
a fresh, common-cursor image **after** that request, then atomically rename
each completed NXSBOOK1 file over its configured pathname. In-place overwrites
and already present generations cannot clear unknown loss. The receiver buffers
live ranges during the handoff. Only while waiting for this fresh image, a
full window keeps the latest sequence ranges and the session end marker.
`handoff_discards` counts displaced packets and arrivals too old or redundant to retain.
The channel keeps the maximum observed sequence frontier even when a payload
leaves the window. Any discarded prefix must be covered by the snapshot or
recovered before the book becomes current. The snapshot deadline remains in
effect as these ranges arrive. Network retries resume only after the snapshot
swap if a known range still needs repair. Another loss requires a new generation.
The producer supplies authoritative FIFO state. Authentication, obtaining a venue
snapshot, and conversion from venue-specific ordering are external to this
native file interface. An exhausted reorder window, incompatible checkpoint,
unrepaired gap or session change fails closed.

### Nasdaq GLIMPSE over SoupBinTCP

Configure `--glimpse IPV4:PORT` on a trusted private feed connection and set
`HFT_GLIMPSE_USER` and `HFT_GLIMPSE_PASSWORD` through the deployment's
environment. Their field widths are six and ten bytes. The client uses
[SoupBinTCP 4.1](https://www.nasdaq.com/docs/SoupBinTCP_4.1) with the
five-byte client heartbeat timeout field. The transport is plain TCP.
Use a matching server profile. Supply enough `--snapshot-wait-ms` for a
full spin and private book construction.

The receiver binds the session from live Mold traffic. A gap first uses
configured retransmission and file repair, then starts a recovery worker.
If all receive slots fill before those attempts finish, the worker starts
immediately so the next distinct datagram can enter the handoff window.
The worker requests sequence 1 in the current Soup session. It accepts
only a complete [GLIMPSE](https://www.nasdaqtrader.com/content/technicalsupport/specifications/dataproducts/NQGlimpseSpecification.pdf)
spin with a directory entry for each subscription, matching stock names
and valid order references. The order of Adds within a price and side is
preserved. The end message `G` names the **first** live sequence to apply.
The Soup session identifier is independent of the Mold session. Deployment
must pair the correct trading day and source feed with the GLIMPSE endpoint.

The live receiver retains the bounded tail while the worker runs. A new
receive loss invalidates the in-flight generation. After a complete spin,
one swap replaces every subscribed book. Any remaining gap must be repaired
before the channel publishes a current quote. An incomplete spin, timeout,
invalid subscription or inconsistent cursor fails closed. There is no
automatic retry of a rejected login.

### Output and freshness

The final JSON record reports the next expected sequence, quoting validity,
session-end flag and each book's order count, bid, ask and canonical snapshot
checksum. A clean end has `ended:true` and `valid:false`. The checksum is the
16-digit hexadecimal FNV-1a value from the [snapshot](REPLAY.md#snapshot-versions-1-and-2),
including FIFO order, attribution, cursor and any version 2 market fields.
It is generated outside ingestion.
An incomplete book reports `null` checksums. Link silence preserves the
checksum of a consistent prefix. `book_consistent` reports contiguous,
validated book state through the observed frontier. `feed_live` requires
activity on at least one line within its freshness interval and an active
session. `valid` requires both. `line_a_live`, `line_b_live`, `degraded` and
`stop_reason` identify single-line loss, an idle timeout, the packet limit and
the end of a session. Network repair traffic does not refresh a multicast line.
In event mode, the receiver emits quote changes only at a current, validated
commit. Intermediate repairs are coalesced; installing a checkpoint emits its
full current BBO image. Every event-mode quote includes the instrument's
trading and operational state, even if the checkpoint supplied it. Null
means unknown. Supported [market events](REPLAY.md#trading-state-and-market-messages)
carry `feed_current` for sequence integrity. During repair these events may
be historical. Trading permission is independent of quote freshness.
JSON encoding and stdout flush are enabled only for
explicit monitoring; a downstream pipe can backpressure that mode.

The live counters cover datagrams
per source, whole duplicates, wire rejections, gap episodes, completed repairs,
alternate-line heals, maximum pending depth and maximum completed gap duration
in host nanoseconds. Kernel receive-queue drop counts are reported as last
observed on each socket.

The single-writer path preallocates books, locate routing, parser scratch and
reorder buffers at startup. Accepted in-order traffic takes no heap allocations
or pending-window scans. During recovery a preallocated index orders occupied
slots by sequence, with end markers following data at the same sequence.
Draining checks only the earliest pending packet. Linux socket scheduling
and the host-clock gap statistics describe this receiver;
physical RX/TX measurements require hardware timestamps.

## Quiet-line latency during bursts

From the repository root, run the sender and receiver in the same Linux
monotonic clock domain. Each line B update is bracketed by two groups of 16
duplicate packets on line A. The harness checks every resulting quote and
rotates the order of the batch sizes across runs.

```sh
taskset -c 8,12 python3 benchmarks/udp_bursts.py --program ./build/hft_live \
  --samples 2000 --burst 32 --period-us 1000 --repeats 3
```

Two WSL2 runs on 30 November 2026 each compared three trials per batch size,
with 2,000 quiet-line updates per trial and approximately 33,000 offered
packets/s. All expected quotes arrived and both socket drop counters stayed
at zero. The table gives each run's median of the three p99.9 values, from
the call to send on line B to entry into the receiver's quote callback.

| Receive batch | First run | Second run |
|---:|---:|---:|
| 1 | 196.9 µs | 189.4 µs |
| 8 | 168.3 µs | 348.3 µs |
| 32 | 264.5 µs | 290.5 µs |

The lowest tail moved between batches 8 and 1 across the two runs. Scheduler
delay, loopback delivery, and receiver work for preceding packets all contribute.
