# Timestamp a UDP quote reply

`hft_wire_probe` measures a single Linux host receiving a unicast MoldUDP64 datagram, applying the ITCH updates and sending the resulting best bid and ask to the sender. Run on a dedicated interface with hardware receive and transmit timestamping enabled in the driver for ordinary UDP traffic. Check the timestamp modes and PTP Hardware Clock with `ethtool -T IFACE`. The interface must timestamp both directions on the same clock. The program binds the UDP socket to that interface. Interface binding can require additional privileges on some Linux configurations.

```sh
cmake --build build --target hft_wire_probe
./build/hft_wire_probe enp5s0 192.0.2.2 18000 1 0 65536 10000 > samples.csv
```

Replace the interface and local IPv4 address with those of the receiving host. Send a feed segment that produces 10,000 changed quotes for the subscribed stock. Keep the peer's UDP socket open to receive replies. The positional arguments after the port are stock locate, base price, order capacity and number of reply samples. An optional final integer sets the initial message sequence (default 1). Books start empty. Use a feed segment with a reconstructible initial book.

The probe uses the live receiver's A/B sequencer and changed-quote callback. A published
change produces one 43-byte UDP reply to the sender of the triggering datagram.
Duplicates, deep-book changes that preserve the BBO, and unhealed gaps produce no
reply. Once a gap heals, the response contains the final quote at the recovered
cursor. All integers use network byte order.

| Offset | Size | Value |
|---:|---:|---|
| 0 | 10 | Mold session |
| 10 | 8 | Next expected message sequence |
| 18 | 1 | Bit 0 marks a valid bid, bit 1 a valid ask |
| 19 | 4 + 8 | Bid price and total quantity |
| 31 | 4 + 8 | Ask price and total quantity |

Use `--line-b-port PORT` for a second input on the same interface and hardware
clock. `--window N` and `--gap-ms MS` control A/B reordering. Missing ranges
can be filled from the other port. A socket overflow with unknown extent also
withholds publication. An unresolved gap fails the run. Linux TX
IDs are local to a socket, so the CSV identifies each sample by line and ID.
The RX-to-TX interval uses the receive timestamp of the datagram that released
the publication. `recovered=1` flags a previously held gap. This interval
excludes time spent waiting for that datagram. `host_apply_ns` measures from
entry to the sequencer through entry to the changed-quote callback on the
monotonic host clock. The five-second watchdog detects missing quote changes
or TX notifications. A missing timestamp on a measured packet or reply,
or a backwards clock step, fails the run. In software mode the probe verifies
kernel RX stamping on a private loopback socket before announcing the ports.
This startup check uses its own socket and contributes no quote samples.

The probe drains at most eight RX packets and eight TX timestamps per ready
socket and rotates the first line. Each datagram retains its own timestamp,
peer and ancillary data. On a 96-quote WSL loopback burst, three traced runs
each used 13 polls and 24 receive calls during measurement, down from 192 of each with the
one-message receive loop. All 96 replies and TX IDs matched in every run.

For a local smoke test using Linux software timestamps, run the following from the repository root. It checks every quote, sequence and TX ID using real UDP loopback.

```sh
python3 tests/test_wire_probe.py --program ./build/hft_wire_probe
```

Software mode requires the explicit `--software` flag and identifies each CSV row accordingly. See the [Linux socket timestamping documentation](https://docs.kernel.org/networking/timestamping.html) for RX/TX timestamp points, error-queue delivery and per-socket IDs.
