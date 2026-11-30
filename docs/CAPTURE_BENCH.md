# Capture-paced market-data benchmark

`hft_capture_bench` replays timestamped UDP packets from classic Ethernet PCAP
through the same `ChannelBooks` implementation as the live receiver. A separate
producer thread follows the capture schedule while a single consumer validates
Mold/ITCH and commits the packet. The same callback as the live receiver gets
one batch with the final changed bid/ask for each affected subscribed locate.

To try the benchmark on the included four-packet lifecycle example, generate a
capture with a synthetic burst. The run commits 11 source messages. Its final
bid is 9999 for 30 shares and its ask is 10003 for 7.

```sh
python3 examples/make_replay_demo.py build/demo --pcap
./build/hft_capture_bench --input build/demo/full.pcap --dst-port 18000
```

For a market capture, select the destination flow and the books to maintain.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --target hft_capture_bench -j
./build/hft_capture_bench --input opening.pcap --dst-ip 239.0.0.5 --dst-port 18000 \
  --symbol 1:0:65536 --symbol 2:100000:32768 --start-sequence 1 --speed 1
```

Each `--symbol` takes `LOCATE:BASE_PRICE:ORDER_CAPACITY`, using integer ITCH
price units. The default is `1:0:4096`. Start an empty book from its initial
feed sequence. For a mid-session capture, pass one `--snapshot-in FILE` per
subscribed locate. Each snapshot must belong to the same active session and
channel cursor. The snapshots supply the symbol configuration, resting FIFO
and starting sequence. With empty books, `--start-sequence` sets only the cursor.

## Input and pacing

The reader accepts classic PCAP 2.4 in either byte order, with microsecond or
nanosecond timestamps and plain Ethernet link type 1. It handles 802.1Q/802.1ad
tags, IPv4 options and Ethernet padding. Use one Mold channel per run. Use
`--dst-ip` and `--dst-port` to exclude unrelated flows in a mixed capture.
Packet lengths must be intact, selected timestamps must be nondecreasing and
UDP over IPv4 must be unfragmented. Frames larger than 256 KiB, truncated
records and PCAPNG are rejected. Input is assumed to come from a trusted
capture point; Ethernet, IP and UDP checksums are not recomputed.

The program loads selected UDP payloads, their original frame numbers and
arrival times into memory before starting the clock. Storage scales with the
selected traffic and sample count. For large captures, use windows covering
the opening, steady trading and microbursts, each with a reconstructible
initial book. Timing excludes disk I/O, Ethernet decapsulation, initial book
allocation, histogram sorting and JSON formatting.

At integer `--speed N` the producer uses an absolute deadline
`epoch + (capture_time - first_capture_time) / N` on the local monotonic clock.
The default `1` preserves captured inter-packet gaps. Higher factors compress
the schedule and `0` makes all packets due together. Identical timestamps
remain coincident. Capture resolution limits how accurately a burst can be
reproduced. The producer never waits for space. `--queue-capacity` sets the
admission limit from 1 to 65536 packet references (default 65536).

## JSON results

| Field | Meaning |
|---|---|
| `scheduled_to_bbo_ns` | Intended release deadline to entry into the changed-quote callback. Includes generator lateness, handoff, queueing and processing. |
| `admission_to_bbo_ns` | Local time of the producer's successful submission attempt to the same committed BBO. |
| `generator_lag_ns` | Actual attempt time minus the intended deadline for all selected packets, including dropped packets. |
| `bbo_samples`, `published_quotes` | Number of timed callbacks and total instrument updates they delivered. Administrative packets, deep updates and same-packet reversals that leave the BBO unchanged contribute zero samples. |
| `worst_capture_frame`, `worst_frame_queue_depth` | One-based source frame number with maximum scheduled latency and sampled backlog at its admission. |
| `max_queue_depth` | Producer-side high-water sample of published packets minus observed dequeues, including the new reservation. A concurrent dequeue can make this sample conservative. |
| `queue_drops`, `gap_packets` | Packets refused by the local admission queue and packets observed ahead of the expected channel sequence. A gap count is a count of observations, not the number of missing messages. |
| `capture_span_ns`, `elapsed_ns` | Source time span between first and last selected packets, and local time from producer epoch to final drain. |
| `books`, `next_sequence`, `valid`, `ended` | Final committed state per locate, channel cursor, validity and end-of-session status. Each complete book includes the canonical snapshot checksum covering identities, quantities, FIFO order and session metadata. |

Distributions contain exact nearest-rank `p50`, `p99`, `p99_9` and `max` in
nanoseconds. An empty distribution is JSON `null`. A queue drop or observed
sequence gap produces exit code 2, `complete:false` and `valid:false`. The
report retains the committed prefix for diagnosis. Invalid wire data or an invalid book transition
also exits with code 2 and a diagnostic on stderr.

For a comparison, replay the same tape, symbol set and send rate. Record
CPU affinity, machine configuration, packet counts, backlog, generator lag
and sample counts beside each latency distribution. These intervals measure
software replay. A physical wire-to-output measurement requires
hardware timestamps in a common clock domain.

## Subscription scaling

On 30 November 2026, a WSL2 run replayed 32,768 packets at `--speed 0` on
CPUs 0 and 15. One locate alternately added and deleted the same best bid.
Each subscription had capacity 16. The table shows median `elapsed_ns`
converted to milliseconds across seven interleaved runs per configuration.
Both binaries used GCC Release, native code generation and LTO disabled.
Every run produced 32,768 samples, the same final active-book checksum and
zero queue drops.

| Subscribed locates | Previous book and subscription scan | Sparse book and changed-quote callback |
|---:|---:|---:|
| 1 | 4.01 ms | 4.30 ms |
| 64 | 15.66 ms | 4.25 ms |

This workload measures time to drain a burst with one active instrument.
A separate single-packet run with 64 configured locates measured peak process
RSS of 531,708 KiB before and 6,748 KiB after the change.

A follow-up on the one-locate tape compared three ways to measure admission
depth with the same book. Across 28 interleaved runs, a separate dequeue
counter took 4.00 ms to drain the tape. Sampling the ring's consumer cursor
took 4.16 ms, and combining the sample with the slot reservation took
4.31 ms. The producer therefore reads a separate counter for telemetry.
Release/acquire on the ring cursors continues to govern slot ownership.
