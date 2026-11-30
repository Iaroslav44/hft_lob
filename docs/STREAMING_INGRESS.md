# Streaming MoldUDP64 ingress

`nexus_streaming_mold_ingress` uses the packet, record, completion and configuration interfaces of `nexus_mold_ingress_with_completion`. It scans eight payload bytes per accepted beat, assembles ITCH records in the selected format and writes them to a private packet bank. The descriptor becomes eligible for publication after the final beat has passed framing and integrity checks. Two banks allow reception of a second packet while the first packet's output is stalled. The downstream consumer commits the records on their packet completion handshake. The single-port `caught_up` output requires an armed session and all complete frames to have left the banks. If another complete frame is buffered, retiring the older descriptor keeps the book stale until the queued frame is classified or retired.

`nexus_ab_mold_ingress` accepts two independently framed copies of one Mold session with two banks per input. A occupies the low 64 data bits and the low eight lane enables. Each port has independent ready, valid, last and error signals. The arbiter selects a complete packet that covers the next missing message. When both lines offer such a packet together, A wins. The shared sequence advances when the consumer accepts the completion. An overlapping copy contributes only the suffix beyond this cursor, including the sequence positions of unsupported messages. The event version selects four- or five-beat records; each event retains its source message sequence on the output sideband.

The repair window is bounded by the available banks and `GAP_WAIT_CYCLES` (default 256). Future packets can wait for a missing range on either port. `waiting_for_copy` identifies an unresolved gap while the arbiter can make progress. Expiry latches fault 4 at the first missing sequence and requires a trusted checkpoint. Downstream output stalls during an admitted packet do not consume this arbitration budget. Size the window against measured differences in feed arrival time. The integration shell supplies lossless clock-domain crossings or explicit overflow reporting, UDP payload boundaries, and an error indication for a damaged frame. Both ports of this top use one clock.

`caught_up` indicates that both lines' known ranges have retired and the channel has a trusted active checkpoint. It stays low across output backpressure when records are outstanding, an unresolved loss or an observed end marker. Use this level when deciding whether the host can publish a current book. A verified transport can deliver a malformed Mold payload whose intact header bounds the missing range. Each port records that range at the final input beat, even if an older packet is still at the head of the same bank pair. A supplied end-of-session sequence must also cover the trusted extent of a damaged packet. An upstream integrity abort leaves the Mold header untrusted by default, including a plausible sequence below the cursor. Unknown loss keeps the channel stale through subsequent data until end of session or checkpoint recovery. Set `TRUST_ABORT_HEADER=1` only in a shell that independently guarantees the Mold header bytes of aborted frames.

The repair deadline includes the final input handshake. A validated data packet
accepted on the last wait edge qualifies if it covers the missing sequence. A
covering packet already buffered behind a retired duplicate also qualifies.
The arbiter holds the timer at its limit until the qualifying bank entry is
visible. Unrelated data, heartbeats and damaged copies cannot extend the wait.
A verified session end at the missing sequence goes through the terminal check.

If the validated end-of-session sequence contradicts an already observed data
range, the A/B ingress immediately asserts `recovery_needed` with fault 5 and
the end sequence. A stalled descriptor and its records keep their ready/valid
ownership until drained. Once the conflict is visible, that drain cannot
advance `next_sequence`. A shell using raw descriptors must propagate the
terminal status and invalidate the affected batch before committing it.

## Select the event format

Set the top-level parameter `EVENT_VERSION=2` on either streaming ingress to carry every displayed-order mutation used by the CPU book. The FuseSoC targets `lifecycle` and `redundant_lifecycle` select this format. The default parameter value 1 selects the original 32-byte Add Order ABI. Choose the same version in the FPGA image and host consumer before enabling the queue.

Version 2 sends five 64-bit beats, all lanes valid, least significant byte first. These 40 bytes are independent of compiler padding. A packet descriptor keeps the existing 32-byte format and counts all source messages. Administrative or empty messages advance positions without producing book events. Every accepted record contributes one to the descriptor's record count.

| Byte offset | Field |
|---:|---|
| 0–7 | Order reference, unsigned little-endian |
| 8–13 | 48-bit ITCH timestamp, little-endian |
| 14, 15 | ASCII event type and format version 2 |
| 16–19 | Limit price for A/F/U, execution price for C, zero otherwise |
| 20–23 | Shares for A/F/E/C/X/U, zero for D |
| 24–31 | Replacement order ID for U, numeric big-endian-packed four-character MPID for F, zero otherwise. The integer is stored little-endian. |
| 32–33 | Stock locate |
| 34, 35 | Buy flag for A/F (1 for buy, 0 for sell), then a zero byte. Other types carry flag zero. |
| 36–37 | Source message offset relative to the descriptor's first sequence, including after overlap trimming |
| 38–39 | Zero |

`nexus::hw::FpgaLifecycleChannelSource` binds one DMA queue to one single-writer `hft::ChannelBooks`. It checks the record version, canonical fields and strictly increasing offsets within the completion. The channel stages every subscribed locate and commits the batch at one shared sequence.

The driver supplies `consume(descriptor, records, caught_up_at_completion)` with the settled freshness level for that exact retirement cursor. A coherent prefix can advance all books while freshness is false. The channel withholds its quote listener and checkpoint export until it catches up, then publishes the net BBO changes in one callback. A status change between descriptors must be delivered through `set_caught_up(observed_next_sequence, caught_up)` in DMA retirement order. For the A/B top, transport `caught_up` and its cursor together in the same reset generation. An unsynchronised MMIO poll cannot establish that association. Both streaming tops expose `caught_up`. Capture its settled value with the matching retired cursor. A shell that observes additional receive losses must also withhold freshness. Call `invalidate()` on a terminal ingress or DMA fault.

Opening a queue checks the checkpoint session before accepting any freshness status. The decoder routes records directly into the channel’s preallocated transaction buffer. A rejected packet invalidates the channel and leaves every visible book and the cursor at their last committed state. To recover, drain or invalidate the old DMA generation and construct a fresh channel and consumer from trusted snapshots of all subscribed locates at one sequence. The driver owns DMA visibility and reset ordering. The records model displayed orders. Trade match numbers and the printable indicator are outside the payload.

## Reproduce the comparison

The differential replay also exercises the dual-port top. It injects a damaged copy before each data packet, alternates the good line, and compares every output byte, packet descriptor and host FIFO book with the C++ reference. The v2 replay delivers the simulated status transitions in retirement order and checks the host publication gate at each cursor. A separate testbench places competing packets in the banks simultaneously. It verifies repacketised overlaps, loss of both copies, timeout and backpressure. The v2 differential checks all seven message types and compares each committed packet's cursor, BBO, quantities, attribution and full FIFO against the wire replay. The corpus includes a same-packet Add and partial execution, a repacketised A/B suffix, 96 Deletes in one payload and packets updating two subscribed locates with the same order reference. When replaying a custom capture, use `--locate` for the first book and repeat `--also-locate` for other subscriptions. Invalid Add-with-MPID side, zero cancellation and invalid execution printable flag each quarantine a packet containing an earlier valid Add.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DHFT_FPGA_TESTS=ON
cmake --build build --target hft_fpga_reference
ctest --test-dir build -R 'hft_fpga_.*(comparison|lifecycle)|hft_rtl_tests' --output-on-failure
cat build/rtl/tb_streaming_ingress.simulate.log
python3 tests/rtl/run_tests.py --synth --build-dir build/rtl-synthesis
```

The optional synthesis step checks the integrity of the generic netlist for every module. With YoWASP it uses Yosys's internal generic mapping. A native Yosys build also runs the ABC mapping pass. Each check requires a completion marker emitted after the netlist checks.

The directed bench presents the same 72-byte UDP payload to the legacy and streaming single-port paths. It contains one ITCH Add followed by one System Event. The table counts clock edges from acceptance of the final input beat to the **first offer** of each output under the bench's initial ready conditions.

| Single-port ingress | First normalised record | Packet completion |
|---|---:|---:|
| Legacy packet replay | 55 cycles | 74 cycles |
| Streaming event banks, v1 | 2 cycles | 6 cycles |
| Streaming event banks, v2 | 2 cycles | 7 cycles |

Measured from acceptance of the **first** 64-bit payload beat, v2 offers its first record at 10 cycles and retires the packet at 15 cycles with both outputs ready. One additional transfer carries the fifth event beat. These boundaries end at the decoder output, before DMA and host book application.

The absolute savings depend on packet shape. Results in nanoseconds require the routed clock period. Board-level validation should include sustained bursts with both inputs occupied, queue overflows at the MAC boundary, and the resource and timing reports after place and route. FuseSoC exposes `streaming` and `redundant` for v1, and `lifecycle` and `redundant_lifecycle` for v2. Vivado projects can source `fpga/market_data.tcl` and instantiate the appropriate top in their shell.

For a matched out-of-context timing and utilisation comparison of the two single-port tops, supply an installed Vivado part and the desired period (ns). The final argument is the maximum UDP payload in bytes. The script writes per-top reports and routed design checkpoints to the chosen output directory. The enclosing board shell, MAC and clock-domain crossings require their own implementation.

```sh
vivado -mode batch -source fpga/ingress_ooc.tcl -tclargs "$FPGA_PART" "$PERIOD_NS" build/ingress-ooc 2048
```
