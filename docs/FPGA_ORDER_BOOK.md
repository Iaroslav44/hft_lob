# Hardware best bid and offer

`nexus_ab_book_top` builds the displayed book for one Nasdaq ITCH stock locate.
Both A/B inputs carry complete MoldUDP64 payloads in the same clock domain.
The top checks packet integrity and sequence continuity, filters the selected
locate, applies the order lifecycle and produces the best bid and offer (BBO).
A strategy in the same FPGA clock domain can consume the quote directly.
The enclosing shell provides the MAC, UDP framing, clock crossings and any DMA
transport to a CPU.

Select the FuseSoC target `redundant_book` or source `fpga/market_data.tcl`
in a Vivado project and instantiate `nexus_ab_book_top`. The book takes the
320-bit lifecycle record directly from the packet bank in one transfer.

## Book state

* A and F insert the full 64-bit exchange reference, side, limit price and
  displayed quantity. Reference zero and price zero are legal.
* E, C and X reduce the resting quantity. C can carry a different execution
  price. Its shares still come off the original limit price. D removes the
  remaining shares.
* U changes the exchange reference, price and quantity while preserving side.
  The FPGA retains the information required for BBO. The host book also
  provides individual FIFO order lists.
* Bid and ask sizes are **64-bit sums** of the resting shares on each side at
  its best price. Valid bits distinguish an empty side from an occupied level
  priced at zero. An empty side reports zero price and size.

Set `ORDER_BITS` and `PRICE_BITS` at synthesis (2 through 16). The default profile (8 each)
provides 256 order slots across both sides and 256 consecutive integer ITCH
prices starting at `cfg_price_base`. The index has two ways per set and compares
the full reference. A third simultaneous reference mapping to the same set
exhausts that set even if other sets have free slots. Size and position the
book for the instrument and session being replayed. A selected add or replace
outside the price window, duplicate add, unknown reference, excessive reduction
or exhausted set latches a book fault. The enclosing shell must withhold trading
on a fault. Reconfiguration clears all working state.

The order rows and per-side level totals use synchronous RAM. The internal
sum needs only `32 + ORDER_BITS` bits because each live order can contribute
at most 2³² − 1 shares. A same-price replacement applies the signed difference
between the old and new order sizes in one level write. A change of reference
alone updates only the order index. Both paths check that the new reference is
available before completing. For a price change, the level RAM reads the new
tick on the same edge that it writes the old one.

When a best level empties, the engine selects the next group in parallel with
the level write. The group mask accounts for the pending removal or insertion.
Surviving ticks in the former best group take priority over all other groups.
Deleting the only order on a side clears its quote immediately. Repricing that
order establishes the new best directly, even at a worse price.

## Commit, freshness and restart

The packet's working updates stay private until the ingress has validated the
whole frame and the engine has consumed its selected events. The quote carries
the ten-byte Mold session and the **exclusive** next message sequence. Skipped
messages and messages for other locates still occupy sequence positions.
An admitted heartbeat also produces a snapshot at the unchanged cursor.

| Output | Meaning |
|---|---|
| `m_bbo_session`, `m_bbo_stock_locate`, `m_bbo_next_sequence` | Session, subscribed instrument and first message beyond this snapshot |
| `m_bbo_{bid,ask}_{valid,price,qty}` | Presence, unsigned 32-bit ITCH price and unsigned 64-bit shares for each side |
| `book_fault`, `fault_sequence` | Sticky book failure (1 invalid order, 2 set full, 3 price outside window) and failing message sequence |
| `recovery_needed`, `caught_up`, `next_sequence` | Combined channel/book recovery status, live freshness and last committed book cursor |

`m_bbo_valid` and `m_bbo_ready` transfer a snapshot. Its payload is stable
under backpressure. `m_bbo_current` reports live freshness for the offered snapshot.
Drain historical snapshots as well as current ones. Gating `m_bbo_ready` on
`m_bbo_current` can stall the completion that would bring the book up to date.
A strategy can act on `m_bbo_valid && m_bbo_ready && m_bbo_current`.
Freshness on that edge reflects frames accepted through the preceding clock
edge. A new gap observed at a coincident input TLAST takes effect after the edge.
If the consumer retains a quote, track the live channel status and retirement
cursor. Across DMA or a clock boundary, deliver these in order and invalidate
retained quotes at every reset or accepted reconfiguration, even if the cursor
is reused.

A confirmed end-of-session sequence inside a pending data range raises a
terminal overlap fault immediately. The book discards the pending completion
and keeps its last committed cursor. A snapshot already offered under
backpressure remains available as a historical quote until the consumer drains it.

The arbiter can accept an in-sequence repair from either feed within
`GAP_WAIT_CYCLES`. The existing book survives that repair. After an unrepaired
gap, a semantic fault or reset, restart from a trusted **empty** book for this
locate and replay the missing history from that baseline. `cfg_empty_baseline`
is the caller's assertion that the selected book is empty at the supplied
session and nonzero sequence. A later transport cursor alone cannot restore the
resting orders. Drain or invalidate prior output before starting a new generation.

## Verification

```sh
cmake -S . -B build-fpga -DCMAKE_BUILD_TYPE=Release -DHFT_FPGA_TESTS=ON
cmake --build build-fpga --target hft_replay
ctest --test-dir build-fpga -R hft_fpga_hardware_bbo -V
python3 tests/rtl/run_tests.py --build-dir build-fpga/rtl-book --bench tb_nexus_itch_book
python3 tests/rtl/run_tests.py --build-dir build-fpga/rtl-synthesis --synth
```

The differential test compares FPGA snapshots at each packet boundary with
`hft_replay` reading the wire bytes. It includes A/B repair, repacketised overlap,
a malformed frame followed by a good copy, semantic failure after an earlier
valid event, and a deterministic 120-packet lifecycle stream. It checks loss of
freshness on a held snapshot and rejection of a checkpoint without an empty
baseline. A reset test interrupts the next packet while its predecessor's quote
is stalled, then replays a new session with the same cursor and order IDs.

The following Icarus measurements use twelve consecutive packets on input A,
an always-ready output, a 512-byte packet limit, 128 order slots and 256 prices.
All twelve TLAST-to-offer samples and all eleven intervals agree within each burst.
For these fixtures, each table entry is also the maximum allowed in regression
tests. Every sample must be positive and each quote must be current at transfer.

| Add messages per packet | Accepted TLAST to first sampled BBO valid (cycles) | Interval between accepted packet starts (cycles) | Interval between quote offers (cycles) |
|---:|---:|---:|---:|
| 1 | 6 | 8 | 8 |
| 4 | 15 | 22 | 22 |

The mutation fixture drains the previous packet before issuing one U or D
message. It exercises each case six times per side and compares every quote
with the C++ replay. The following cycle counts run from the accepted final
input beat to the first quote offer. The baseline is commit `61bf34f`.

| Single-message packet | Baseline cycles | Optimised cycles |
|---|---:|---:|
| Replace only the order reference | 12 | 6 |
| Replace at the same price with a different size | 12 | 7 |
| Reprice between deeper levels, move away from a shared best, or establish a better price | 12 | 8 |
| Move the best order onto the next occupied price or past an intervening level | 12 | 10 |
| Move the only order on a side to a worse price | 12 | 8 |
| Delete the best and select another tick in the same or a different group | 9 | 8 |
| Delete the last order on the side | 7 | 6 |

The test writes the raw cycle traces and `rtl-bbo/timing.json` in the build
directory. At the default widths, Yosys 0.69 maps the two order ways and the
level totals of the book core to six RAMB18E2 and one RAMB36E2 on UltraScale+.
The synthesis runner checks each of the three memories for block RAM mapping.
The timing above ends at the FPGA quote interface. Physical port latency
and achievable clock frequency require timing closure on the target part and
measurement on the configured board.
