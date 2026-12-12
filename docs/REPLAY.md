# MoldUDP64 replay, recovery and checkpoints

`hft_replay` rebuilds one instrument's order book from a portable packet capture.
It handles the ITCH `A`, `F`, `E`, `C`, `X`, `D` and `U` lifecycle through
`hft::FeedBook`. Prices remain integer ITCH price units. `--locate` selects the
instrument; valid messages for other instruments and supported informational
messages still advance the transport sequence.

## Build and run

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --target hft_replay -j
python3 examples/make_replay_demo.py build/demo

./build/hft_replay --input build/demo/full.mold --event-quotes \
  --snapshot-out build/demo/full.snapshot
./build/hft_replay --input build/demo/gap.mold \
  --recovery build/demo/repair.mold --snapshot-out build/demo/repaired.snapshot
cmp build/demo/full.snapshot build/demo/repaired.snapshot

./build/hft_replay --input build/demo/prefix.mold \
  --snapshot-out build/demo/checkpoint.snapshot
./build/hft_replay --input build/demo/suffix.mold \
  --snapshot-in build/demo/checkpoint.snapshot --snapshot-out build/demo/resumed.snapshot
cmp build/demo/full.snapshot build/demo/resumed.snapshot

python3 tests/test_replay.py --program ./build/hft_replay
```

The generated demo is synthetic and redistributable. No exchange capture or
market-data entitlement is required.

## CLI and observable state

| Option | Meaning |
| --- | --- |
| `--input FILE` | Required length-prefixed MoldUDP64 capture. |
| `--recovery FILE` | A separate capture supplying missing messages when a gap occurs. |
| `--snapshot-in FILE` | Restore a validated logical checkpoint before replay. |
| `--snapshot-out FILE` | Atomically save a checkpoint after successful input EOF. |
| `--locate N` | ITCH stock-locate code; default `1`. |
| `--base-price N` | Inclusive price floor; sparse levels cover all higher 32-bit prices; default `0`. |
| `--capacity N` | Maximum live orders; default `65536`, maximum `MAX_ORDERS - 1`. |
| `--start-sequence N` | Initial next expected message; default `1`, zero rejected. |
| `--event-quotes` | Also report lifecycle BBOs and supported market events in wire order. |

A restored snapshot supplies its own locate, capacity, price floor and next
sequence. Explicit CLI values must match. `--start-sequence` changes the sequence
baseline of an **empty** book; use `--snapshot-in` to resume a populated book.
Snapshot output may replace the input snapshot atomically, but cannot alias the
input or recovery capture, including through symlinks or hard links.

Standard output contains JSON lines. Every book-state line includes `event`, `valid`, the
20-digit hexadecimal session, `session_bound`, `next_sequence`, live `orders`,
and `bid`/`ask`. A quote is `null` when its side is empty; otherwise it contains
`price` and the total `quantity` at that level. Normal lines describe state after
an entire accepted packet. `--event-quotes` adds `event: "event"` lines with the
exact applied `sequence` and post-event BBO. Empty transport blocks, duplicates,
other instruments and informational messages do not produce event quotes.

### Trading state and market messages

`R` establishes a ticker, `H` carries its trading state and reason, and
`h` sets an operational halt or resumption independently for Nasdaq (`Q`),
BX (`B`) or PSX (`X`). When known, this state travels with book reports.
`valid` indicates session and sequence integrity. A valid quote can belong
to a halted stock. A missing or null status is unknown.

With `--event-quotes` the separate `market` record reports the ITCH type,
locate, wire sequence, exchange timestamp and `feed_current`. In addition
to the three state-bearing types, it carries system events (`S`), imbalance
indicators (`I`), non-displayed trades (`P`), crosses (`Q`) and broken
trade references (`B`). None change displayed orders. A broken-trade
reference identifies the original match for downstream consumers. The
reader does not maintain a trade ledger. A rejected packet publishes no
part of its updates. Repeated prefixes publish no duplicate events.

`valid: false` marks an unbound session, a detected gap, an error, or session end.
A gap line carries `request_first` and `request_count`, the missing half-open
range `[request_first, request_first + request_count)`. These are observable
logical recovery requests; this offline executable does not open a retransmission
socket. Diagnostics go to standard error. Exit code `0` means complete replay;
`2` means an invalid argument, input, state transition or I/O failure. A startup
failure before a book is constructed may have no JSON output.

## Capture format

There is no host-dependent structure dump or global file header. Each record is:

| Field | Encoding |
| --- | --- |
| Datagram length | Unsigned 32-bit big-endian, from `20` through `65507`. |
| UDP payload | Exactly that many bytes, beginning with a MoldUDP64 header. |

The UDP payload starts with the 10 raw session bytes, an unsigned 64-bit
big-endian first sequence and an unsigned 16-bit big-endian message count. Each
data block is an unsigned 16-bit big-endian length followed by that many ITCH
bytes. A zero-length block consumes one sequence without a book mutation.
For each nonempty block, replay checks known TotalView-ITCH 5.0 message
types against their specified wire length. Unknown extension types are skipped
when they contain at least the 11-byte common header.
Count `0` denotes a heartbeat; count `65535` denotes end of session. Both control
forms must contain exactly the 20-byte MoldUDP64 header.

Record lengths, block counts, message extents, trailing bytes and integer
overflow are checked. EOF is valid only between records. Sequence zero is
rejected and sequence arithmetic never wraps. `nexus::replay::read_datagram`
reads one record; `parse_packet` returns message spans borrowing its buffer.
Keep that buffer alive until those spans are no longer used.

## Sequence and recovery policy

The first accepted packet, or the first packet retained across a gap, binds
the raw session identifier. This ensures that repair data must match the held
packet even when the capture starts mid-session. A session change fails closed
and requires an explicit fresh replay or a matching snapshot.
Fully consumed data packets and stale heartbeats are reported as duplicates.
Replay validates framing and ITCH wire fields in retransmitted prefixes.
For an overlapping packet, it applies book transitions only for the suffix
beginning at `next_sequence`.

A packet ahead of `next_sequence` is retained intact while the separate recovery
capture is read. The book immediately becomes stale and emits the missing range.
Recovery must provide contiguous coverage from the current checkpoint; duplicate
prefixes are allowed. Recovery may extend beyond the originally missing range.
The retained packet is then processed normally, including any remaining suffix,
or explicitly reported as a duplicate if recovery already covered all of it.
Quotes emitted during repair remain stale until the requested range is filled
and the retained suffix has validated. A held end marker closes the session
before the `recovered` notification, so both `recovered` and `end` carry
`valid: false`. The recovery reader retains its position for later gaps.

An absent, truncated, mismatched-session or still-gapped recovery stream ends
replay with an error. No new snapshot is written on failure. End markers inside
a missing range are rejected. Recovery cannot extend past a retained end marker.
Both replay and the FPGA session gate reject a same-session end marker behind
the committed sequence. The gate records fault code 5 for this overlap.
Replay accepts a matching repeated end marker and rejects data and heartbeats
after session end. Snapshots preserve the terminal session state.

## Packet publication and allocation boundaries

Two bounded `FeedBook` instances are allocated before replay. Each new packet
suffix is first applied to the staging book. Only after every message validates
is the same suffix applied to the committed book, where quotes can be emitted.
An invalid later message therefore cannot publish an earlier mutation from the
same packet. An error leaves the last committed packet's state observable as
stale. Invalid staging state is never reused; replay terminates immediately.

Replay decodes each wire message once. A bounded buffer retains the validated
mutations for the subscribed locate and their original sequence numbers.
The commit pass reads only those mutations. The live and recovery readers
reuse separate packet buffers so a repair cannot overwrite a held datagram.
The lifecycle mutations remain bounded and allocation-free. File I/O, packet
framing vectors, JSON output and snapshot
serialization are offline control-path work; this CLI is not a latency benchmark
or an allocation-free network receive loop.

## Snapshot versions 1 and 2

Snapshots encode logical resting orders, not pool indices, hash buckets or C++
padding. All multibyte integers are unsigned big-endian. The header is 48 bytes:

| Offset | Bytes | Field |
| --- | --- | --- |
| 0 | 8 | ASCII `NXSBOOK1`. |
| 8 | 4 | Version, `1` or `2`. |
| 12 | 4 | Base price. |
| 16 | 4 | Order capacity. |
| 20 | 2 | Stock-locate code. |
| 22 | 2 | Reserved, zero. |
| 24 | 8 | Next expected sequence. |
| 32 | 10 | Raw session identifier. |
| 42 | 1 | Flags: bit 0 session bound, bit 1 session ended; other bits zero. |
| 43 | 1 | Reserved, zero. |
| 44 | 4 | Number of resting orders. |

Order-only checkpoints retain the version 1 byte layout, with the first
order at byte 48. A checkpoint with market state uses version 2. It places
the raw ticker at bytes 48–55, the reason at 56–59, trading state at 60 and
operational states in Q/B/X order at 61–63. Zero encodes an unknown code.
The order array starts at 64. The checksum covers the extension.

Each 24-byte order record contains order ID (8 bytes), price (4), quantity (4),
buy flag (1), attributed flag (1), four-byte MPID as a big-endian integer (4),
and two zero reserved bytes. Flags are `0` or `1`; an unattributed order has a
zero MPID. Orders are stored by ascending price, bids before asks at the same
price, then in the original FIFO order within each price/side queue. This also
preserves attribution across `F` additions, `U` replacements and restoration.

The final eight bytes contain the big-endian FNV-1a-64 checksum of every preceding
byte (offset basis `14695981039346656037`, multiplier `1099511628211`, arithmetic
modulo `2^64`). This detects accidental corruption; it is not an authenticity
signature. The reader checks the version, exact file size, flags, checksum,
sequence, capacity, price domain, positive quantities, unique IDs and canonical
ordering before initializing a book. Unbound sessions must contain no orders
and a zero session identifier. Unknown versions and malformed snapshots are
rejected rather than partially imported.

Writing creates a private temporary file in the destination directory, writes
and `fsync`s it, then renames it over the destination and `fsync`s the directory.
Readers never observe a partially written checkpoint. A late directory-sync
failure is reported even if the complete new file has already been renamed.
Equal logical book/session states serialize identically regardless of allocator
slot reuse. No stale recovery-in-progress checkpoint is created.
