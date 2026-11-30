# Packet completion and FPGA-to-host publication

`nexus_mold_ingress_with_completion` has an independent ready/valid completion channel for every
admitted Mold packet. A completion retires the whole packet, including empty
messages, administrative messages and packets that emitted no Add Order. This
closes the distinction between sequence admission and consumption of output
records. It does not supply a PCIe/DMA engine, board driver or snapshot service.

The single-port and A/B streaming alternatives also support five-beat lifecycle records for A/F/E/C/X/D/U. Select the v2 FPGA and host pair described in [Streaming ingress](STREAMING_INGRESS.md).

## Selecting the interface

The original `nexus_mold_ingress` module retains its exact original ports and
positional order. It is a thin wrapper that automatically drains completions,
so existing named and positional instantiations keep working without new inputs.
Its stream-only interface does not expose packet-commit evidence to a host driver.

Instantiate `nexus_mold_ingress_with_completion` to opt into the descriptor channel
below. Both modules are in the original `src/nexus/fpga/nexus_mold_ingress.sv`, so
existing source file lists remain sufficient. The FuseSoC `default` target still
selects `nexus_mold_ingress`; target `completion` selects the new top. In an
enclosing Vivado project, explicitly select the new module when using descriptors.
The cocotb ingress suite and shared-capture comparison select the new interface;
`tb_legacy_ingress.sv` sends two consecutive packets through the untouched original
positional port list and verifies automatic progress and both output records.

## RTL interface and ownership

| Port | Width | Meaning |
|---|---:|---|
| `m_completion_valid` / `m_completion_ready` | 1 each | Independent descriptor handshake |
| `m_completion_session` | 80 | Original ten session bytes, first byte at bits 79:72 |
| `m_completion_first_sequence` | 64 | First source message sequence |
| `m_completion_next_sequence` | 64 | First sequence plus original message count |
| `m_completion_message_count` | 16 | All source messages, including skipped/empty ones |
| `m_completion_record_count` | 32 | Fully accepted four-beat canonical Add Order records |

Completion becomes valid only after the packet buffer has finished replay and
the normalizer has accepted the final output record's TLAST. The record count
increments on `m_axis_tvalid && m_axis_tready && m_axis_tlast`, not on decode,
admission or an offered but stalled output. A packet ending with a skipped
message still completes after its final surviving order has been accepted.

The descriptor remains stable until its own ready/valid handshake. While it is
pending, `idle`, `cfg_ready` and new-packet `s_axis_tready` remain low. The complete
packet slot is retained, so subsequent input and a new checkpoint cannot overtake
or overwrite the pending descriptor. An additional cycle may separate retirement
from the next packet; this is a bounded correctness interface, not a throughput
claim. Consumers of the new top must connect `m_completion_ready`. The original
top already ties this input high internally for compatibility; deliberately
discarding descriptors provides no host packet-commit evidence.

An admitted heartbeat produces a completion with both counts zero and unchanged
next sequence. A non-A-only data packet advances next sequence with record count
zero. Rejected packets, duplicates, gaps, partial overlaps and end-of-session
faults produce no completion. The existing `accepted_pulse` excludes heartbeats
and reports admission; it is not a replacement for this descriptor.
`expected_sequence` remains the admission checkpoint. Recovery must use the last
host-applied completion, not an admission value observed before output retirement.

An unexpected internal `decoder_reject` suppresses completion and retains the
packet until coordinated reset. The ingress latches `recovery_needed=1`,
`fault_code=8` and the packet's first sequence so a polling driver can observe
the failure after the decoder pulse has passed.

## Fixed 32-byte host wire format

Use a separate completion channel or descriptor type. Both order records and
completions occupy 32 bytes, so the size alone is not a type discriminator.
The host value struct is not its wire/object representation.

| Byte offset | Width | Encoding |
|---|---:|---|
| 0 | 10 | Opaque session bytes in original wire order |
| 10 | 2 | Little-endian original message count |
| 12 | 4 | Little-endian emitted record count |
| 16 | 8 | Little-endian first sequence |
| 24 | 8 | Little-endian next sequence |

`src/nexus/hw/fpga_completion.h` defines `FpgaPacketCompletion`,
`decode_fpga_packet_completion` and `FpgaCompletionTracker`. The decoder accepts
exactly 32 accessible bytes, supports unaligned buffers, rejects end markers,
record counts above the message count and overflowing/inconsistent sequence sums,
and leaves its output unchanged on failure. A heartbeat at UINT64_MAX is valid;
advancing beyond it is not.

The single-owner tracker is initially unarmed. `arm(session, next)` installs an
explicit checkpoint; `validate(descriptor, observed_records)` checks the whole
batch without changing state. Decode and validate all payloads before changing
the book. After successful application, `commit(descriptor, applied_records)`
advances the checkpoint. A failed commit disarms the tracker and leaves the old
checkpoint unchanged. Empty completed batches must still pass through this path.
The tracker neither applies orders nor rolls back an application failure.
The replay profile reserves sequence zero. A zero checkpoint disarms the tracker
and preserves the previous cursor. A zero first sequence invalidates a descriptor,
including a heartbeat. After restoring the book and invalidating outstanding DMA,
`FpgaBookSource::rearm` reuses the existing scratch buffers.

## Driver and reset contract

RTL output acceptance is an ownership transfer to the enclosing DMA engine. It
does not mean that PCIe writes have arrived in host memory. Before publishing a
host-visible completion, that engine must finish all of its packet's record
writes and satisfy the device/driver ordering contract. The driver must establish
ownership and any required DMA synchronization for both the descriptor and the
payload, retain their buffers until the CPU finishes, and reject partial records.
A CPU acquire load, `volatile`, CLWB or SFENCE cannot substitute for a missing DMA
coherence or descriptor protocol.

Reset aborts an in-flight packet, a partial output record and an unaccepted
completion. Earlier accepted records cannot be retracted. Therefore recovery is:

1. Stop ingress and the DMA producer; drain or invalidate outstanding descriptors
   and payloads, including partial records and records without a completion.
2. Restore the host book and its last completely applied checkpoint.
3. Reset/rearm the FPGA and host tracker at that same session/sequence.
4. Resume replay or ingress only after checkpoint acceptance.

This 32-byte descriptor does not include a reset generation. If the device queue
can retain stale work across rearm, the enclosing descriptor envelope must carry
a generation or provide an equivalent proven invalidation protocol. Reusing the
same session/sequence while old descriptors remain visible is unsafe. No physical
adapter, IOMMU mapping, cache-coherence or PCIe ordering validation is claimed by
the host-only tests.

## Executed verification

`tests/rtl/tb_completion.sv` checks final-beat backpressure, held descriptors and
configuration interlocks, non-A/empty packets, heartbeats, duplicate suppression,
reset of a held completion and partial record, and rejection of a later malformed
A without leaking an earlier record. `tests/test_fpga_completion.cpp` covers exact
wire decoding, invalid extents, 64-bit boundaries, batch counts, sticky host
continuity failures and explicit rearm.

The differential runner consumes one immutable binary capture: repeated
`[4-byte big-endian UDP payload length][complete UDP payload]`. Its default fixture
contains mixed Add Order/System Event/empty messages, zero-record packets, a
heartbeat and a duplicate. It sends the same capture to the actual Icarus RTL
simulation and the C++ reference executable, then compares every canonical record
and descriptor byte. The simulator independently stalls final record beats and
completions, checks field stability and verifies that records precede completion.

```bash
python3 tests/rtl/compare_capture.py \
  --reference ./build/hft_fpga_reference --build-dir ./build/fpga-capture
```

The reference CLI is `hft_fpga_reference <capture> <session_hex20> <start_sequence>`.
It emits JSON arrays `records` and `completions`, each containing 64-digit hex
strings, and final `next_sequence` and `ended` fields. Before reporting success,
the simulator checks the gate cursor, the last retired cursor and the terminal
fault state against the reference, including streams with no output records.
The simulator additionally writes per-packet batches as one 32-byte
completion followed by exactly `record_count * 32` record bytes. The runner passes
these **actual RTL bytes** back through `--verify-events <batchfile>`; the host
consumer compares its resulting FIFO/BBO with replay of the original capture.
Optional runner arguments `--capture`, `--session`, `--sequence`, `--locate`,
`--base-price` and `--capacity` select an external capture and book profile.
The runner instantiates a 2048-byte packet buffer and enforces this payload
limit on external captures. CTest passes `--check-boundaries` to exercise
repeated end markers at the maximum sequence and an oversized stale packet.
Only the default fixture automatically runs the prescribed loss/rearm scenario.

That second simulation deliberately omits a data packet. The following packet
must trigger a sticky gap and produce no records or completion; repeating it must
not heal the fault. The test rearms at the last consumed completion checkpoint,
replays the omitted packet and subsequent traffic, and compares the exact same
final records, descriptors and host book with the uninterrupted capture.

On 23 November 2026, Icarus passed the directed completion bench and the shared
capture comparison: 8 source packets, 6 records and 7 completions in both normal
and loss/rearm runs. Logs, source hashes and the capture hash are retained under
the selected build directory. These are simulator/host results, not synthesis,
timing closure, hardware DMA or network interoperability measurements.
