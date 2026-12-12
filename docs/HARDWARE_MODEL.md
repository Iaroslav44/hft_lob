# Theoretical latency and capacity on a trading server

**Engineering model only.** No board run, routed timing result or latency
sample underlies the projections below. The output is a committed BBO
available to logic on the same FPGA. An order, an execution acknowledgement
and a CPU-visible quote each have different endpoints.

## Target configuration

The [AMD Alveo UL3524 product brief](https://www.amd.com/content/dam/amd/en/documents/products/accelerators/alveo/ul3524/ul3524-alveo-accelerator-card-product-brief.pdf)
lists four 10/25 Gb/s ports. Assign two ports to redundant copies of the
same feed. The model uses 10 GbE, a streaming Ethernet/IPv4/UDP front end,
and a 64-bit payload path per input. The front end forwards the payload
while receiving the frame and qualifies the last beat after checking the
frame. A store-and-forward shell would need a different budget. The card's
transceiver specification alone cannot predict the latency of that shell.

Model a 156.25 MHz datapath and an optimistic 250 MHz implementation.
Both are assumptions. The top-level RTL interface starts at MoldUDP64.
The network shell, clock crossing, pin constraints and physical routing
determine which implementation can meet timing.

## Wire and packet budgets

For `n` ordinary 36-byte Add messages, the UDP payload contains a 20-byte
Mold header and `n` blocks of 38 bytes each. Ethernet II, IPv4 without
options, UDP and FCS contribute another 46 bytes. No VLAN tags are present.
The latency interval begins at the first destination-MAC bit. Rate accounting
also charges 8 bytes of preamble/SFD and 12 bytes of inter-frame gap.

```text
frame_bytes       = 66 + 38 n
frame_ns          = 8 × frame_bytes / link_Gbps
packet_spacing_ns = 8 × (frame_bytes + 20) / link_Gbps
wire_Mmsg_s       = 1000 n / packet_spacing_ns
```

| Adds per frame | Frame bytes | Serialisation at 10 Gb/s | Minimum start spacing | Useful line ceiling |
|---:|---:|---:|---:|---:|
| 1 | 104 | 83.2 ns | 99.2 ns | 10.08 Mmsg/s |
| 4 | 218 | 174.4 ns | 190.4 ns | 21.01 Mmsg/s |

A/B duplication does not double the number of unique updates.
The published [dense-book cycle counts](FPGA_ORDER_BOOK.md#historical-dense-profile-measurements)
give 6 and 15 cycles from accepted TLAST to first quote offer, with
start intervals of 8 and 22 cycles for the respective fixtures. Use this
specific historical workload as a reference for the arithmetic. It uses
one input, 128 order slots, 256 prices and an always-ready output.

| Adds | Clock assumption | TLAST to offer | First MAC bit to offer, zero extra delay | Core start interval |
|---:|---:|---:|---:|---:|
| 1 | 156.25 MHz | 38.4 ns | 121.6 ns | 51.2 ns |
| 1 | 250 MHz | 24 ns | 107.2 ns | 32 ns |
| 4 | 156.25 MHz | 96 ns | 270.4 ns | 140.8 ns |
| 4 | 250 MHz | 60 ns | 234.4 ns | 88 ns |

The zero-extra-delay column omits PHY, PCS, MAC pipeline, final CRC
handoff, clock crossing, arbitration between competing packets and stalls.
It cannot be quoted as port-to-quote latency. In particular, 24 ns starts
after the entire payload has been accepted.

At 25 Gb/s four Adds occupy only 76.16 ns of wire time including framing
and the gap. At 250 MHz the same fixture needs 88 ns between packet starts.
The resulting ceiling is `min(52.52, 4 × 250 / 22) = 45.45 Mmsg/s`.
That traffic pattern needs at least 288.87 MHz at 22 cycles per packet
or a shorter initiation interval. Sustained full-width 25 Gb/s payload
input alone would require 390.625 MHz on a 64-bit bus. Widening the payload
bus to 128 bits also requires changes to packet scheduling and retirement.

## Sparse and multi-instrument designs

The new [sparse profile](FPGA_ORDER_BOOK.md#sparse-profile) uses separate
order and price indices. Its state machine gives these **local acceptance
intervals** at a hypothetical 250 MHz, assuming an available first row and
no best-price rescan.

| Operation | Cycles | Interval | Single-lane service ceiling |
|---|---:|---:|---:|
| Add or reduce | 3 | 12 ns | 83.33 M records/s |
| Reprice at the same price with a new size | 4 | 16 ns | 62.50 M records/s |
| Replace across prices | 6 | 24 ns | 41.67 M records/s |

At `PRICE_BITS=8` each extra price row costs 4 ns, up to 124 ns per
price lookup. Reselecting the best across 32 rows adds 33 cycles or
132 ns. A three-cycle deletion followed by that scan therefore takes
144 ns even with no extra row probes. Bursts of such updates on one
instrument can saturate its book before the network link is full.
The dense timing table cannot be reused as sparse packet latency.

With `ORDER_BITS=12` the primary order banks and eight overflow entries
use `(4096 + 8) × 129` logical bits. Add `512 × 78` bits of price storage
for a total of 569,352 bits, about 69.5 KiB per book. Eight books would
use about 556 KiB of those fields. This excludes masks, control state,
packet buffers, routing and physical RAM packing. Hash placement can fail
before all order slots are used. Independent instruments can overlap work
in `nexus_multi_book_top`. The shared dispatcher issues at most one record
per cycle and packet completion waits for the last busy lane.

The [optional BBO stream](FPGA_ORDER_BOOK.md#optional-bbo-stream-for-dma)
uses one 64-byte beat per instrument per snapshot. With eight instruments
and continuous downstream readiness, a 250 MHz serializer can retire at
most 31.25 million complete snapshots per second. A 10 Gb/s feed of single
Adds at 10.08 million packets per second would create about 5.16 GB/s of
host payload if every packet exported all eight quotes. Four Adds per
packet reduce that to 2.69 GB/s. PCIe framing, DMA descriptors, stalls
and host consumption are excluded.

## Conditional latency percentiles

The following is an illustrative **input distribution**, chosen to expose
the effect of stalls. It is independent of the archive and hardware.
Assume an eight-cycle fixed allowance `H` for the front end beyond
serialisation, and added waiting `Q` of 0, 8 or 32 cycles with probabilities
98%, 1.8% and 0.2%. Assume isolated packets, a fixed 250 MHz clock and
the dense cycle counts `C` above. For each packet shape separately,

```text
T_ns = frame_ns + (C + H + Q) × 1000 / clock_MHz
P(Q ≤ 0) = 0.980     P(Q ≤ 8) = 0.998     P(Q ≤ 32) = 1
```

| Hypothetical workload | Model p50 | Model p99 | Model p99.9 |
|---|---:|---:|---:|
| Single Add | 139.2 ns | 171.2 ns | 267.2 ns |
| Four Adds, one packet-level quote | 266.4 ns | 298.4 ns | 394.4 ns |

These quantiles describe only the assumed distribution. Changing the
rarest delay from 32 to 250 cycles moves the single-Add p99.9 to
1,139.2 ns with the same median and p99. No observed tail or service
guarantee follows from this example. A gap, outage or recovery suppresses
current quotes and must be accounted for separately.

## CPU path

The [AMD EPYC 9575F specifications](https://www.amd.com/en/products/processors/server/epyc/9005-series/amd-epyc-9575f.html)
list a 3.3 GHz base clock, 4.5 GHz all-core boost and up to 5 GHz boost.
For one isolated polling core at an assumed 4.5 GHz, the sustainable
cycle budget is `4.5 × packet_spacing_ns / n` per unique message.

| Link | One Add per packet | Four Adds per packet |
|---|---:|---:|
| 10 Gb/s | 446.4 cycles | 214.2 cycles |
| 25 Gb/s | 178.56 cycles | 85.68 cycles |

The budget covers both copies if the same core polls A and B. It includes
packet handling, duplicate detection, decoding, staged and visible book
updates, and publication. For example, a hypothetical total of 300 cycles
per unique update gives 66.7 ns of core service and a capacity of 15 Mmsg/s
at 4.5 GHz. At that cost one core would fall behind four-Add packets at
10 Gb/s. Actual cycles depend on cache locality, traffic mix and polling.
PCIe and DMA visibility, NIC queues and any cross-core handoff are additional
terms for host latency. The in-memory Add benchmark cannot supply them.
