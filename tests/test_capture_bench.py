#!/usr/bin/env python3
"""Black-box checks for PCAP framing, the clock model and quote publication."""

import argparse
import json
from pathlib import Path
import select
import socket
import struct
import subprocess
import tempfile
import unittest

from test_replay import SESSION, add, cancel, checksum, packet


LIVE = None


def snapshot(locate, next_sequence, orders, ended=False):
    header = struct.pack("!8sIIIHHQ10sBBI", b"NXSBOOK1", 1, 0, 16, locate, 0,
                         next_sequence, SESSION, 3 if ended else 1, 0, len(orders))
    data = header + b"".join(struct.pack("!QIIBBIH", *order, 0, 0, 0) for order in orders)
    return data + checksum(data)


def ethernet(payload, port=18000, vlan=False):
    tags = (bytes.fromhex("88a80001810000020800") if vlan else bytes.fromhex("0800"))
    udp = struct.pack("!HHHH", 14000, port, len(payload) + 8, 0) + payload
    ip = struct.pack("!BBHHHBBH4s4s", 0x46, 0, 24 + len(udp), 1, 0x4000, 64, 17,
                     0, bytes([10, 0, 0, 1]), bytes([239, 0, 0, 5])) + bytes(4)
    return bytes(12) + tags + ip + udp + bytes(4)


def pcap(frames, endian="<", nanos=True):
    header = struct.pack(endian + "IHHIIII", 0xa1b23c4d if nanos else 0xa1b2c3d4,
                         2, 4, 0, 0, 65535, 1)
    parts = [header]
    for seconds, subsecond, data in frames:
        parts.extend((struct.pack(endian + "IIII", seconds, subsecond, len(data), len(data)), data))
    return b"".join(parts)


class CaptureBench(unittest.TestCase):
    def invoke(self, data, *args, status=0):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "input.pcap"
            path.write_bytes(data)
            result = subprocess.run([PROGRAM, "--input", str(path), *args],
                                    capture_output=True, text=True, timeout=5)
        self.assertEqual(result.returncode, status, (result.stdout, result.stderr))
        return result

    def test_endian_resolution_vlan_filter_and_multiple_symbols(self):
        bid = add(0, quantity=11)
        ask = bytearray(add(1, quantity=13, price=103, buy=False))
        ask[1:3] = struct.pack("!H", 2)
        frames = [(100, 0, bytes(12) + bytes.fromhex("0806") + bytes(28)),
                  (100, 0, ethernet(b"unrelated", port=18001)),
                  (100, 3, ethernet(packet(1, bid, bytes(ask)), vlan=True)),
                  (100, 7, ethernet(packet(3)))]
        for endian in "<>":
            for nanos in (True, False):
                with self.subTest(endian=endian, nanos=nanos):
                    proc = self.invoke(pcap(frames, endian, nanos), "--dst-port", "18000",
                                       "--dst-ip", "239.0.0.5", "--symbol", "1:0:4",
                                       "--symbol", "2:0:4", "--speed", "1")
                    row = json.loads(proc.stdout)
                    self.assertTrue(row["complete"] and row["valid"])
                    self.assertEqual((row["capture_frames"], row["selected_packets"]), (4, 2))
                    self.assertEqual((row["next_sequence"], row["committed_data_packets"],
                                      row["queue_drops"], row["bbo_samples"]), (3, 1, 0, 1))
                    self.assertEqual(row["pcap_resolution_ns"], 1 if nanos else 1000)
                    self.assertEqual(row["capture_span_ns"], 4 if nanos else 4000)
                    self.assertEqual(row["worst_capture_frame"], 3)
                    self.assertLessEqual(1, row["worst_frame_queue_depth"])
                    self.assertLessEqual(row["max_queue_depth"], 2)
                    self.assertEqual(row["books"][0]["bid"], {"price": 100, "quantity": 11})
                    self.assertEqual(row["books"][1]["ask"], {"price": 103, "quantity": 13})
                    for p in ("p50", "p99", "p99_9", "max"):
                        self.assertGreaterEqual(row["scheduled_to_bbo_ns"][p], row["admission_to_bbo_ns"][p])

    def test_duplicate_gap_and_end(self):
        one = ethernet(packet(1, add(0)))
        data = pcap([(28, 0, one), (28, 0, one), (28, 2, ethernet(packet(4)))])
        row = json.loads(self.invoke(data, "--speed", "0", status=2).stdout)
        self.assertEqual((row["next_sequence"], row["duplicate_packets"], row["gap_packets"]), (2, 1, 1))
        self.assertFalse(row["complete"] or row["valid"])
        end = pcap([(28, 0, ethernet(packet(1, count=65535)))])
        row = json.loads(self.invoke(end).stdout)
        self.assertTrue(row["complete"] and row["ended"])
        self.assertIsNone(row["scheduled_to_bbo_ns"])
        self.assertEqual(row["bbo_samples"], 0)

    def test_scaled_clock_keeps_unscaled_span_and_timestamp_checks(self):
        heartbeat = ethernet(packet(1))
        frames = [(1, 500, heartbeat), (2, 503, heartbeat)]
        for speed in ("0", "1000000"):
            with self.subTest(speed=speed):
                row = json.loads(self.invoke(pcap(frames), "--speed", speed).stdout)
                self.assertEqual(row["capture_span_ns"], 1_000_000_003)
                lag = row["generator_lag_ns"]
                self.assertLessEqual(lag["p50"], lag["max"])
                self.assertEqual((lag["p99"], lag["p99_9"]), (lag["max"], lag["max"]))
                # Scaling would hide this one-nanosecond reversal.
                bad = self.invoke(pcap(frames + [(2, 502, heartbeat)]), "--speed", speed, status=2)
                self.assertIn("timestamps move backwards", bad.stderr)

    def test_only_final_changed_quotes_reach_the_callback(self):
        from test_replay import delete
        ask = add(4, 3, 120, False)
        stock_two = ask[:1] + struct.pack("!H", 2) + ask[3:]
        packets = [packet(1, add(1), add(2), stock_two), packet(4, add(3, price=90)),
                   packet(5, add(5, price=110), delete(5)), packet(7, b"S" + bytes(10) + b"O"),
                   packet(8, delete(3)), packet(9, cancel(1, 1))]
        tape = pcap([(1, i, ethernet(p)) for i, p in enumerate(packets)])
        row = json.loads(self.invoke(tape, "--symbol", "1:0:16", "--symbol", "2:0:16").stdout)
        self.assertEqual((row["committed_data_packets"], row["bbo_samples"], row["published_quotes"]),
                         (6, 2, 3))
        self.assertEqual(row["books"][0]["bid"], {"price": 100, "quantity": 19})

    def test_invalid_capture(self):
        frame = ethernet(packet(1))
        valid = pcap([(100, 0, frame)])
        ipv4 = frame[:16] + bytes.fromhex("ffff") + frame[18:]
        fragment = frame[:20] + bytes.fromhex("2000") + frame[22:]
        bad_udp = frame[:42] + bytes.fromhex("0008") + frame[44:]
        for broken in [valid[:23], valid[:-1], valid[:20] + bytes(4) + valid[24:],
                       valid[:36] + struct.pack("<I", len(frame) + 7) + valid[40:],
                       pcap([(100, 1_000_000, frame)], nanos=False),
                       pcap([(101, 0, frame), (100, 0, frame)]),
                       *(pcap([(100, 0, f)]) for f in [b"short", ipv4, fragment, bad_udp])]:
            with self.subTest(size=len(broken)):
                self.assertFalse(self.invoke(broken, status=2).stdout)

    def test_malformed_early_packet_cancels_a_long_schedule(self):
        data = pcap([(10, 0, ethernet(packet(1, b"S"))), (8000, 0, ethernet(packet(2)))])
        result = self.invoke(data, status=2)
        self.assertIn("Invalid ITCH", result.stderr)

    def test_midday_snapshot_reconstructs_prior_fifo(self):
        data = pcap([(600, 0, ethernet(packet(51, cancel(73, 4), add(76, 3))))])
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "book.snapshot"
            path.write_bytes(snapshot(1, 51, [(73, 100, 10, 1), (74, 100, 2, 1)]))
            row = json.loads(self.invoke(data, "--snapshot-in", str(path)).stdout)
            self.assertEqual(row["next_sequence"], 53)
            book = row["books"][0]
            self.assertEqual(book["bid"], {"price": 100, "quantity": 11})
            expected = snapshot(1, 53, [(73, 100, 6, 1), (74, 100, 2, 1), (76, 100, 3, 1)])
            self.assertEqual(book["snapshot_checksum"], expected[-8:].hex())
            self.assertFalse(self.invoke(data, "--snapshot-in", str(path), "--start-sequence",
                                         "51", status=2).stdout)

    def test_udp_loopback_matches_capture_state(self):
        if LIVE is None:
            self.skipTest("live receiver unavailable")
        def stock_two(message):
            return message[:1] + struct.pack("!H", 2) + message[3:]

        symbols = ["--symbol", "1:0:16", "--symbol", "2:0:16"]
        initial = packet(1, add(73, 11), stock_two(add(73, 5, 106, False)), add(42, 4))
        packets = [initial, initial, packet(4), packet(4, cancel(73, 2), stock_two(cancel(73, 1))),
                   packet(6, count=65535)]
        tape = pcap([(1, i, ethernet(p)) for i, p in enumerate(packets)])
        capture = json.loads(self.invoke(tape, *symbols).stdout)
        live = subprocess.Popen([LIVE, "--line-a", "127.0.0.1:0", "--max-packets", str(len(packets)),
                                 "--idle-ms", "3000", *symbols], stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, text=True)
        try:
            self.assertTrue(select.select([live.stdout], [], [], 5)[0], "live startup timed out")
            ready = json.loads(live.stdout.readline())
            self.assertEqual(ready["event"], "ready")
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sender:
                for datagram in packets:
                    sender.sendto(datagram, ("127.0.0.1", ready["port_a"]))
            output, err = live.communicate(timeout=5)
            self.assertEqual(live.returncode, 0, err)
        finally:
            if live.poll() is None:
                live.kill()
                live.communicate()
        final = json.loads(output)
        self.assertEqual(final["event"], "summary")
        for key in ("next_sequence", "valid", "ended", "books"):
            self.assertEqual(capture[key], final[key], key)
        self.assertTrue(capture["complete"] and final["ended"])
        self.assertEqual((final["duplicates"], capture["duplicate_packets"]), (1, 1))
        expected = [snapshot(1, 6, [(73, 100, 9, 1), (42, 100, 4, 1)], True),
                    snapshot(2, 6, [(73, 106, 4, 0)], True)]
        self.assertEqual([book["snapshot_checksum"] for book in final["books"]],
                         [data[-8:].hex() for data in expected])


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--program", required=True)
    parser.add_argument("--live")
    args, remaining = parser.parse_known_args()
    PROGRAM = str(Path(args.program).resolve())
    LIVE = str(Path(args.live).resolve()) if args.live else None
    unittest.main(argv=[__file__, *remaining])
