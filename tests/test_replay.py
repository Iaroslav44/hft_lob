#!/usr/bin/env python3
"""Black-box regressions for replay transactions, recovery and snapshots."""

import argparse
import json
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest


SESSION = b"DEMO000001"
PROGRAM = None


def common(kind, locate=1):
    return kind.encode("ascii") + struct.pack(">HH", locate, 0) + bytes(6)


def add(order_id, quantity=10, price=100, buy=True, attributed=False):
    result = common("F" if attributed else "A")
    result += struct.pack(">QcI8sI", order_id, b"B" if buy else b"S", quantity, b"DEMO    ", price)
    return result + (b"ABCD" if attributed else b"")


def execute(order_id, quantity, with_price=False):
    result = common("C" if with_price else "E") + struct.pack(">QIQ", order_id, quantity, 99)
    return result + (b"Y" + struct.pack(">I", 101) if with_price else b"")


def cancel(order_id, quantity):
    return common("X") + struct.pack(">QI", order_id, quantity)


def delete(order_id):
    return common("D") + struct.pack(">Q", order_id)


def replace(order_id, new_id, quantity, price):
    return common("U") + struct.pack(">QQII", order_id, new_id, quantity, price)


def packet(sequence, *messages, session=SESSION, count=None):
    header = session + struct.pack(">QH", sequence, len(messages) if count is None else count)
    return header + b"".join(struct.pack(">H", len(message)) + message for message in messages)


def capture(*packets):
    return b"".join(struct.pack(">I", len(item)) + item for item in packets)


def checksum(data):
    value = 14695981039346656037
    for byte in data:
        value = ((value ^ byte) * 1099511628211) & ((1 << 64) - 1)
    return struct.pack(">Q", value)


def snapshot_orders(data):
    count = struct.unpack_from(">I", data, 44)[0]
    start = 64 if struct.unpack_from(">I", data, 8)[0] == 2 else 48
    return [struct.unpack_from(">QIIBBIH", data, start + index * 24) for index in range(count)]


class ReplayTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="hft-replay-")
        self.root = Path(self.temporary.name)
        self.counter = 0

    def tearDown(self):
        self.temporary.cleanup()

    def run_replay(self, data, *arguments, expected=0):
        self.counter += 1
        path = self.root / f"capture-{self.counter}.mold"
        path.write_bytes(data)
        result = subprocess.run(
            [PROGRAM, "--input", str(path), "--capacity", "64", *map(str, arguments)],
            text=True, capture_output=True, timeout=15, check=False)
        self.assertEqual(result.returncode, expected, result.stderr + result.stdout)
        rows = [json.loads(line) for line in result.stdout.splitlines()]
        if expected != 0 and rows:
            self.assertEqual(rows[-1]["event"], "error")
            self.assertFalse(rows[-1]["valid"])
        return rows, result

    def test_quote_validity_requires_a_session(self):
        rows, _ = self.run_replay(b"")
        self.assertFalse(any(row["valid"] for row in rows))
        rows, _ = self.run_replay(capture(packet(1)))
        self.assertFalse(rows[0]["valid"])
        self.assertTrue(rows[-1]["valid"] and rows[-1]["session_bound"])

    def test_trading_state_is_transactional_and_resumable(self):
        path = self.root / "market.snap"
        halt = common("H") + b"DEMO    H T1  "
        resume = common("H") + b"DEMO    T     "
        venue = common("h") + b"DEMO    XH"
        rows, _ = self.run_replay(capture(packet(1, halt, add(3), venue), packet(2, add(3), venue)),
                                  "--event-quotes", "--snapshot-out", path)
        self.assertEqual([r["sequence"] for r in rows if r["event"] in ("market", "event")], [1, 2, 3])
        self.assertEqual(rows[-1]["operational"]["X"], "H")
        self.assertTrue(rows[-1]["valid"])
        self.assertEqual(rows[-1]["trading_state"], "H")
        self.assertEqual(path.read_bytes()[8:12], struct.pack(">I", 2))
        self.assertEqual(snapshot_orders(path.read_bytes())[0][0], 3)
        rows, _ = self.run_replay(capture(packet(4, resume, delete(999))), "--snapshot-in", path,
                                  "--event-quotes", expected=2)
        self.assertFalse(any(r["event"] == "market" for r in rows))
        self.assertEqual((rows[-1]["trading_state"], rows[-1]["reason"]), ("H", "T1"))
        rows, _ = self.run_replay(capture(packet(4, resume)), "--snapshot-in", path)
        self.assertEqual(rows[-1]["trading_state"], "T")
        self.assertIsNone(rows[-1]["reason"])
        damaged = bytearray(path.read_bytes()[:-8])
        damaged[60] = ord("Z")
        path.write_bytes(damaged + checksum(damaged))
        self.run_replay(b"", "--snapshot-in", path, expected=2)

    def test_market_prints_do_not_affect_displayed_liquidity(self):
        messages = [common("S", 0) + b"O", common("R") + b"DEMO    " + bytes(20),
                    common("I") + struct.pack(">QQc8sIIIcc", 12, 7, b"B", b"DEMO    ", 9, 8, 7, b"O", b"A"),
                    common("P") + struct.pack(">QcI8sIQ", 0, b"B", 3, b"DEMO    ", 54, 77),
                    common("Q") + struct.pack(">Q8sIQc", 7, b"DEMO    ", 51, 78, b"C"),
                    common("B") + struct.pack(">Q", 77)]
        rows, _ = self.run_replay(capture(packet(1, *messages)), "--event-quotes")
        events = [r for r in rows if r["event"] == "market"]
        self.assertEqual("".join(r["type"] for r in events), "SRIPQB")
        self.assertEqual((events[2]["imbalance"], events[3]["shares"], events[4]["price"],
                          events[5]["match"], rows[-1]["orders"]), (7, 3, 51, 77, 0))

    def test_sparse_prices_and_snapshot_resume(self):
        # Two bids separated by $10 and two orders at the distant level.
        high, low = 1_100_000, 1_000_000
        initial = capture(packet(1, add(1, 5, high), add(2, 7, low), add(3, 9, low)))
        before, after = self.root / "before.snap", self.root / "after.snap"
        rows, _ = self.run_replay(initial, "--snapshot-out", before)
        self.assertEqual(rows[-1]["bid"], {"price": high, "quantity": 5})
        rows, _ = self.run_replay(capture(packet(4, delete(1))), "--snapshot-in", before,
                                  "--snapshot-out", after)
        self.assertEqual(rows[-1]["bid"], {"price": low, "quantity": 16})
        self.assertEqual([r[0] for r in snapshot_orders(after.read_bytes())], [2, 3])

    def test_lifecycle_and_snapshot_resume(self):
        messages = [add(1), add(2, 6), add(3, 9, 105, False), add(4, 4, 99, attributed=True),
                    execute(1, 3), execute(3, 2, True), cancel(2, 2), replace(4, 44, 5, 102),
                    delete(2), execute(1, 7)]
        datagrams = [packet(index, message) for index, message in enumerate(messages, 1)]
        full = self.root / "full.snapshot"
        prefix = self.root / "prefix.snapshot"
        resumed = self.root / "resumed.snapshot"
        rows, _ = self.run_replay(capture(*datagrams), "--snapshot-out", full)
        self.assertEqual(rows[-1]["next_sequence"], 11)
        self.assertEqual(rows[-1]["orders"], 2)
        self.assertEqual(rows[-1]["bid"], {"price": 102, "quantity": 5})
        self.assertEqual(rows[-1]["ask"], {"price": 105, "quantity": 7})
        self.run_replay(capture(*datagrams[:4]), "--snapshot-out", prefix)
        self.run_replay(capture(*datagrams[4:]), "--snapshot-in", prefix,
                        "--snapshot-out", resumed)
        self.assertEqual(full.read_bytes(), resumed.read_bytes())
        restored_orders = snapshot_orders(resumed.read_bytes())
        self.assertEqual(restored_orders[0], (44, 102, 5, 1, 1, 0x41424344, 0))

    def test_snapshot_matches_wire_layout_at_field_limits(self):
        target = self.root / "limits.snapshot"
        u64, u32 = (1 << 64) - 1, (1 << 32) - 1
        source = capture(packet(1, add(0, u32, 0, attributed=True),
                                add(u64, 1, u32, buy=False)))
        self.run_replay(source, "--snapshot-out", target)
        header = struct.pack(">8sIIIHHQ10sBBI", b"NXSBOOK1", 1, 0, 64, 1, 0, 3, SESSION, 1, 0, 2)
        bid = struct.pack(">QIIBB4sH", 0, 0, u32, 1, 1, b"ABCD", 0)
        ask = struct.pack(">QIIBBIH", u64, u32, 1, 0, 0, 0, 0)
        body = header + bid + ask
        self.assertEqual(target.read_bytes(), body + checksum(body))
        self.run_replay(capture(packet(3, delete(u64), delete(0))), "--snapshot-in", target)

    def test_fifo_and_byte_deterministic_empty_resume(self):
        first = self.root / "first.snapshot"
        second = self.root / "second.snapshot"
        source = capture(packet(1, add(8), add(3), add(5, buy=False), add(7)),
                         packet(5, delete(3), add(9)))
        self.run_replay(source, "--snapshot-out", first)
        self.run_replay(b"", "--snapshot-in", first, "--snapshot-out", second)
        self.assertEqual(first.read_bytes(), second.read_bytes())
        self.assertEqual([record[0] for record in snapshot_orders(second.read_bytes())],
                         [8, 7, 9, 5])

    def test_sparse_snapshot_merges_sides_across_bitmap_boundaries(self):
        orders = [(1, 99999, False), (2, 4096, True), (3, 63, False), (4, 64, True),
                  (5, 0, False), (6, 4095, True), (7, 99999, True), (8, 99999, False),
                  (9, 98304, False), (10, 4095, True), (11, 0, True), (12, 64, False)]
        messages = [add(order_id, price=price, buy=buy) for order_id, price, buy in orders]
        path = self.root / "sparse.snapshot"
        self.run_replay(capture(packet(1, *messages, delete(2))), "--snapshot-out", path)
        self.assertEqual([record[0] for record in snapshot_orders(path.read_bytes())],
                         [11, 5, 3, 4, 12, 6, 10, 9, 7, 1, 8])
        messages = [add(price, price=price, buy=price % 2 == 0)
                    for price in reversed(range(4096, 4160))]
        self.run_replay(capture(packet(1, *messages)), "--snapshot-out", path)
        self.assertEqual([record[0] for record in snapshot_orders(path.read_bytes())],
                         list(range(4096, 4160)))

    def test_gap_recovery_replays_held_packet(self):
        recovery = self.root / "recovery.mold"
        recovery.write_bytes(capture(packet(2, add(2, price=101))))
        source = capture(packet(1, add(1)), packet(3, add(3, price=102)), packet(4, cancel(1, 2)))
        rows, _ = self.run_replay(source, "--recovery", recovery)
        gap = next(row for row in rows if row["event"] == "gap")
        self.assertFalse(gap["valid"])
        self.assertEqual((gap["request_first"], gap["request_count"]), (2, 1))
        repaired = next(row for row in rows if row["event"] == "packet" and row["next_sequence"] == 3)
        self.assertFalse(repaired["valid"])
        held = next(row for row in rows if row["event"] == "packet" and row["next_sequence"] == 4)
        self.assertTrue(held["valid"])
        self.assertEqual(rows[-1]["orders"], 3)
        self.assertEqual(rows[-1]["next_sequence"], 5)
        self.assertEqual(rows[-1]["bid"]["price"], 102)

    def test_overlap_duplicates_and_recovery_beyond_held(self):
        recovery = self.root / "recovery.mold"
        recovery.write_bytes(capture(packet(1, add(1)), packet(2, add(2), add(3), add(4))))
        source = capture(packet(1, add(1)), packet(3, add(3), add(4)),
                         packet(4, add(4), add(5)), packet(1, add(1), add(2)))
        rows, _ = self.run_replay(source, "--recovery", recovery)
        self.assertEqual(rows[-1]["next_sequence"], 6)
        self.assertEqual(rows[-1]["orders"], 5)
        self.assertGreaterEqual(sum(row["event"] == "duplicate" for row in rows), 3)

    def test_malformed_retransmission_cannot_pass_as_a_duplicate(self):
        for suffix in [(), (add(2),)]:
            with self.subTest(overlap=bool(suffix)):
                source = capture(packet(1, add(1)), packet(1, common("S", locate=0), *suffix))
                rows, result = self.run_replay(source, expected=2)
                self.assertIn("Invalid ITCH message at sequence 1", result.stderr)
                self.assertEqual((rows[-1]["next_sequence"], rows[-1]["orders"]), (2, 1))
                self.assertFalse(rows[-1]["valid"])

    def test_gap_fails_closed_and_preserves_existing_snapshot(self):
        output = self.root / "existing.snapshot"
        output.write_bytes(b"keep existing")
        rows, result = self.run_replay(capture(packet(1, add(1)), packet(3, add(3))),
                                       "--snapshot-out", output, expected=2)
        self.assertIn("requires --recovery", result.stderr)
        self.assertEqual(rows[-1]["orders"], 1)
        self.assertEqual(rows[-1]["next_sequence"], 2)
        self.assertEqual(output.read_bytes(), b"keep existing")

    def test_partial_recovery_and_recovery_session_mismatch(self):
        source = capture(packet(1, add(1)), packet(4, add(4)))
        for repair in [capture(packet(2, add(2))),
                       capture(packet(3, add(3))),
                       capture(packet(2, add(2), session=b"OTHER00001")),
                       capture(packet(2, count=65535))]:
            with self.subTest(repair=repair[:20]):
                recovery = self.root / "repair.mold"
                recovery.write_bytes(repair)
                rows, _ = self.run_replay(source, "--recovery", recovery, expected=2)
                self.assertFalse(rows[-1]["valid"])
                self.assertLess(rows[-1]["next_sequence"], 4)

    def test_semantic_packet_failure_is_atomic(self):
        source = capture(packet(1, add(1)), packet(2, add(2, price=101), delete(99)))
        rows, result = self.run_replay(source, expected=2)
        self.assertIn("sequence 3", result.stderr)
        self.assertEqual(rows[-1]["orders"], 1)
        self.assertEqual(rows[-1]["next_sequence"], 2)
        self.assertEqual(rows[-1]["bid"], {"price": 100, "quantity": 10})
        self.assertFalse(any(row["next_sequence"] == 4 for row in rows))

    def test_malformed_framing_and_sequence_boundaries(self):
        malformed = [b"\x00", struct.pack(">I", 19) + bytes(19),
                     struct.pack(">I", 65508), capture(packet(1, add(1)))[:-1],
                     capture(packet(1, add(1), count=2)), capture(packet(1, add(1)) + b"x"),
                     capture(packet(1, b"Z")), capture(packet(1, common("S", locate=0))),
                     capture(packet(0, add(1))), capture(packet(0)), capture(packet(0, count=65535)),
                     capture(packet((1 << 64) - 1, add(1))),
                     capture(packet(1, add(1), count=0)),
                     capture(packet(1, add(1), count=65535))]
        for index, source in enumerate(malformed):
            with self.subTest(index=index):
                rows, _ = self.run_replay(source, expected=2)
                self.assertEqual(rows[-1]["orders"], 0)
                self.assertEqual(rows[-1]["next_sequence"], 1)
        rows, _ = self.run_replay(capture(packet((1 << 64) - 2, add(1))),
                                  "--start-sequence", (1 << 64) - 2)
        self.assertEqual(rows[-1]["next_sequence"], (1 << 64) - 1)

    def test_heartbeat_end_and_session_change(self):
        rows, _ = self.run_replay(capture(packet(1), packet(1, add(1)), packet(2),
                                          packet(2, count=65535), packet(2, count=65535)))
        self.assertEqual(rows[-1]["orders"], 1)
        self.assertFalse(rows[-1]["valid"])
        for source in [capture(packet(1, count=65535), packet(1, add(1))),
                       capture(packet(1, add(1)), packet(1, count=65535)),
                       capture(packet(1, add(1)), packet(2, add(2), session=b"OTHER00001"))]:
            self.run_replay(source, expected=2)

    def test_recovery_cannot_overrun_terminal_sequence(self):
        path = self.root / "repair.mold"
        path.write_bytes(capture(packet(2, add(2), add(3))))
        rows, result = self.run_replay(capture(packet(1, add(1)), packet(3, count=65535)),
                                       "--recovery", path, expected=2)
        self.assertEqual(rows[-1]["next_sequence"], 2)
        self.assertEqual(rows[-1]["orders"], 1)
        self.assertIn("beyond end", result.stderr)

    def test_held_end_never_republishes_a_live_quote(self):
        repair = self.root / "repair.mold"
        repair.write_bytes(capture(packet(1, add(1))))
        end = packet(2, count=65535)
        restored = self.root / "restored.snapshot"
        direct = self.root / "direct.snapshot"
        rows, _ = self.run_replay(capture(end), "--recovery", repair, "--event-quotes",
                                  "--snapshot-out", restored)
        self.assertEqual([row["event"] for row in rows],
                         ["start", "gap", "event", "packet", "recovered", "end", "complete"])
        self.assertTrue(all(not row["valid"] for row in rows))
        self.assertEqual(rows[-1]["next_sequence"], 2)
        self.assertEqual(rows[-1]["orders"], 1)
        self.run_replay(capture(packet(1, add(1)), end), "--snapshot-out", direct)
        self.assertEqual(restored.read_bytes(), direct.read_bytes())

    def test_invalid_held_suffix_never_announces_recovery(self):
        repair = self.root / "repair.mold"
        repair.write_bytes(capture(packet(1, add(1))))
        rows, _ = self.run_replay(capture(packet(2, add(2), delete(99))),
                                  "--recovery", repair, "--event-quotes", expected=2)
        self.assertFalse(any(row["valid"] or row["event"] == "recovered" for row in rows))
        self.assertEqual((rows[-1]["orders"], rows[-1]["next_sequence"]), (1, 2))

    def test_initial_gap_binds_the_recovery_session(self):
        repair = self.root / "repair.mold"
        repair.write_bytes(capture(packet(1, add(1), session=b"OTHER00001")))
        rows, result = self.run_replay(capture(packet(2, add(2))), "--recovery", repair, expected=2)
        self.assertIn("session mismatch", result.stderr)
        self.assertEqual([row["event"] for row in rows], ["start", "gap", "error"])
        self.assertTrue(rows[-1]["session_bound"])
        self.assertEqual(rows[-1]["session"], SESSION.hex())
        self.assertEqual(rows[-1]["orders"], 0)

    def test_corrupt_snapshots_are_rejected(self):
        original = self.root / "original.snapshot"
        self.run_replay(capture(packet(1, add(1), add(2))), "--snapshot-out", original)
        data = original.read_bytes()
        invalid = [data[:-1], data + b"x", b"BADMAGIC" + data[8:]]
        for offset, value in [(8, 2), (42, 4), (22, 1), (48 + 16, 2), (48 + 17, 2),
                              (48 + 18, 1), (48 + 22, 1)]:
            changed = bytearray(data)
            changed[offset] = value
            invalid.append(bytes(changed[:-8]) + checksum(changed[:-8]))
        duplicate = bytearray(data)
        duplicate[72:80] = duplicate[48:56]
        invalid.append(bytes(duplicate[:-8]) + checksum(duplicate[:-8]))
        for index, blob in enumerate(invalid):
            with self.subTest(index=index):
                path = self.root / "bad.snapshot"
                path.write_bytes(blob)
                _, result = self.run_replay(b"", "--snapshot-in", path, expected=2)
                self.assertIn("snapshot", result.stderr.lower())
        self.run_replay(b"", "--snapshot-in", original, "--locate", 2, expected=2)

    def test_ended_snapshot_cannot_resume_data(self):
        path = self.root / "ended.snapshot"
        self.run_replay(capture(packet(1, add(1)), packet(2, count=65535)),
                        "--snapshot-out", path)
        self.run_replay(capture(packet(2, add(2))), "--snapshot-in", path, expected=2)

    def test_event_quotes_and_empty_sequenced_blocks(self):
        rows, _ = self.run_replay(capture(packet(1, add(1), b"", add(2), cancel(1, 3))),
                                  "--event-quotes")
        events = [row for row in rows if row["event"] == "event"]
        self.assertEqual([row["sequence"] for row in events], [1, 3, 4])
        self.assertEqual([row["bid"]["quantity"] for row in events], [10, 20, 17])
        self.assertEqual(rows[-1]["next_sequence"], 5)
        rows, _ = self.run_replay(capture(packet(1, add(1), delete(99))),
                                  "--event-quotes", expected=2)
        self.assertFalse(any(row["event"] == "event" for row in rows))

    def test_event_cursors_across_overlap_and_filtered_messages(self):
        foreign = common("D", locate=2) + struct.pack(">Q", 1)
        data = capture(packet(1, add(1), b""),
                       packet(1, add(1), b"", foreign, cancel(1, 2), b"", add(2), foreign),
                       packet(8, foreign, b""))
        rows, _ = self.run_replay(data, "--event-quotes")
        self.assertEqual([(r["sequence"], r["next_sequence"], r["bid"]["quantity"])
                          for r in rows if r["event"] == "event"],
                         [(1, 2, 10), (4, 5, 8), (6, 7, 18)])
        self.assertEqual([r["next_sequence"] for r in rows if r["event"] == "packet"], [3, 8, 10])

    def test_snapshot_output_cannot_replace_capture(self):
        source = self.root / "source.mold"
        data = capture(packet(1, add(1)))
        source.write_bytes(data)
        link = self.root / "alias.mold"
        link.hardlink_to(source)
        for destination in (source, link):
            result = subprocess.run([PROGRAM, "--input", str(source), "--snapshot-out",
                                     str(destination)], text=True, capture_output=True,
                                    check=False, timeout=15)
            self.assertEqual(result.returncode, 2)
            self.assertIn("aliases", result.stderr)
            self.assertEqual(source.read_bytes(), data)

    def test_cli_rejects_unknown_options_and_empty_paths(self):
        for args, error in [(("--unknown",), "Unknown replay option: --unknown"),
                            (("--snapshot-out",), "Missing value for --snapshot-out")]:
            with self.subTest(args=args):
                rows, result = self.run_replay(b"", *args, expected=2)
                self.assertFalse(rows)
                self.assertIn(error, result.stderr)
        for option in ("--input", "--recovery", "--snapshot-in", "--snapshot-out"):
            with self.subTest(option=option):
                rows, result = self.run_replay(b"", option, "", expected=2)
                self.assertFalse(rows)
                self.assertIn("Missing value for " + option, result.stderr)

    def test_snapshot_directory_is_rejected_before_replay(self):
        for suffix in ("", "/", "/.", "/.."):
            with self.subTest(suffix=suffix):
                rows, result = self.run_replay(b"", "--snapshot-out", str(self.root) + suffix, expected=2)
                self.assertFalse(rows)
                self.assertIn("must name a file", result.stderr)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--program", required=True)
    args, remaining = parser.parse_known_args()
    PROGRAM = str(Path(args.program).resolve())
    unittest.main(argv=[__file__, *remaining])
