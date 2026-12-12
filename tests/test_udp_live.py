#!/usr/bin/env python3
"""Exercise both UDP lines on loopback and the checkpoint recovery boundary."""

import argparse
import json
import os
from pathlib import Path
import selectors
import socket
import struct
import subprocess
import sys
import tempfile
import time
import unittest
from unittest.mock import patch

from test_replay import SESSION, add, cancel, capture, checksum, common, delete, packet


class LiveTests(unittest.TestCase):
    def interact(self, options, drive, expected=0, streaming=False):
        command = [PROGRAM, "--line-a", "127.0.0.1:0", "--line-b", "127.0.0.1:0", *map(str, options)]
        with subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as process:
            try:
                with selectors.DefaultSelector() as selector:
                    selector.register(process.stdout, selectors.EVENT_READ)
                    self.assertTrue(selector.select(5), "Receiver did not announce readiness")
                ports = json.loads(process.stdout.readline())
                with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sender:
                    def send(line, data):
                        sender.sendto(data, ("127.0.0.1", ports["port_" + line]))
                    if streaming:
                        drive(send, lambda: json.loads(process.stdout.readline()))
                    else:
                        drive(send)
                output, error = process.communicate(timeout=5)
                self.assertEqual(process.returncode, expected, error)
                return [json.loads(row) for row in output.splitlines()], error
            finally:
                if process.poll() is None:
                    process.kill()
                    process.communicate()

    def test_glimpse_snapshot_boundary(self):
        def frame(payload):
            return struct.pack(">H", len(payload)) + payload

        def spin(messages, expected=0):
            with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as server:
                server.bind(("127.0.0.1", 0))
                server.listen()
                server.settimeout(3)
                endpoint = "127.0.0.1:" + str(server.getsockname()[1])
                def drive(send):
                    send("a", packet(5, cancel(8, 3)))
                    conn, _ = server.accept()
                    with conn:
                        conn.settimeout(3)
                        request = conn.recv(54, socket.MSG_WAITALL)
                        self.assertEqual(request[:3], b"\x004L")
                        self.assertEqual(request[19:49], b" " * 29 + b"1")
                        body = frame(b"A" + b"SNAP000123" + b"1".rjust(20)) + frame(b"H")
                        body += b"".join(frame(b"S" + message) for message in messages)
                        conn.sendall(body[:1])
                        conn.sendall(body[1:29])
                        conn.sendall(body[29:])
                with patch.dict(os.environ, HFT_GLIMPSE_USER="local",
                                HFT_GLIMPSE_PASSWORD=os.urandom(4).hex()):
                    return self.interact(["--glimpse", endpoint, "--gap-ms", 20, "--max-packets", 1,
                                          "--snapshot-wait-ms", 2500, "--event-quotes"], drive, expected)[0]

        directory = common("R") + b"DEMO    " + bytes(20)
        status = common("H") + b"DEMO    H T1  "
        cursor = b"G" + b"5".rjust(20)
        rows = spin([directory, status, add(8, attributed=True), add(9, price=90), cursor])
        self.assertEqual([(r["next_sequence"], r["bid"]["quantity"]) for r in rows
                          if r["event"] == "quote"], [(6, 7)])
        self.assertEqual(rows[-1]["books"][0]["trading_state"], "H")
        self.assertEqual(next(r["trading_state"] for r in rows if r["event"] == "quote"), "H")
        self.assertEqual(rows[-1]["restored_snapshots"], 1)
        for bad in ([directory, add(8)], [add(8), cursor], [directory, add(8), add(8), cursor],
                    [directory, add(8), b"G" + b"0".rjust(20)]):
            rows = spin(bad, expected=2)
            self.assertFalse(any(r["event"] == "quote" for r in rows))
            self.assertFalse(rows[-1]["valid"])
            self.assertEqual(rows[-1]["restored_snapshots"], 0)

    def test_line_health_idle_and_clean_stop(self):
        def drive(send):
            send("a", packet(1, add(7)))
            send("b", packet(2))
            for _ in range(8):
                time.sleep(0.01)
                send("b", packet(2))
        rows, _ = self.interact(["--idle-ms", 110, "--heartbeat-ms", 40, "--event-quotes"], drive)
        summary = rows[-1]
        self.assertEqual((summary["stop_reason"], summary["book_consistent"], summary["feed_live"],
                          summary["valid"], summary["ended"]), ("idle_timeout", True, False, False, False))
        self.assertIsNotNone(summary["books"][0]["snapshot_checksum"])
        self.assertTrue(any(r["event"] == "status" and not r["line_a_live"] and r["line_b_live"]
                            and r["valid"] for r in rows))
        self.assertEqual(sum(r["event"] == "quote" for r in rows), 1)
        rows, _ = self.interact([], lambda send: (send("a", packet(1)), send("a", packet(1, count=65535))))
        self.assertEqual((rows[-1]["stop_reason"], rows[-1]["book_consistent"], rows[-1]["feed_live"]),
                         ("end_session", True, False))

    def test_unicast_partial_replies_while_receiving_multicast(self):
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as server:
            server.bind(("127.0.0.1", 0))
            server.settimeout(2)
            endpoint = "127.0.0.1:" + str(server.getsockname()[1])
            def drive(send):
                send("a", packet(4, cancel(8, 2)))
                send("b", packet(4, cancel(8, 2)))
                raw, peer = server.recvfrom(256)
                self.assertEqual(raw, SESSION + struct.pack(">QH", 1, 3))
                send("b", packet(5, cancel(8, 1)))
                server.sendto(packet(99, add(9)), peer)
                server.sendto(packet(1, add(8)), peer)
                raw, peer = server.recvfrom(256)
                self.assertEqual(raw, SESSION + struct.pack(">QH", 2, 2))
                server.sendto(packet(2, cancel(8, 1), cancel(8, 2)), peer)
            rows, _ = self.interact(["--recovery-server", endpoint, "--gap-ms", 10, "--retry-ms", 150,
                                     "--idle-ms", 1500, "--max-packets", 3, "--event-quotes"], drive)
        state = rows[-1]
        self.assertEqual((state["requests"], state["ignored_replies"], state["repair_packets"],
                          state["next_sequence"], state["packets_b"]), (2, 1, 2, 6, 2))
        quotes = [r for r in rows if r["event"] == "quote"]
        self.assertEqual([(q["next_sequence"], q["bid"]["quantity"]) for q in quotes], [(6, 4)])
        self.assertTrue(state["valid"])

    def test_default_window_absorbs_more_than_32_future_datagrams(self):
        datagrams = [("a", packet(i, add(i))) for i in range(3, 36)]
        datagrams.append(("a", packet(1, add(1), add(2))))
        state, _ = self.run_live(datagrams, "--gap-ms", 1000)
        self.assertEqual((state["peak_pending"], state["next_sequence"], state["books"][0]["orders"]),
                         (33, 36, 35))

    def test_early_request_preserves_retries_during_a_b_burst(self):
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as server:
            server.bind(("127.0.0.1", 0))
            server.settimeout(1)
            endpoint = "127.0.0.1:" + str(server.getsockname()[1])
            def drive(send):
                for i in (1, *range(3, 36)):
                    for line in ("a", "b"):
                        send(line, packet(i, add(i)))
                raw, peer = server.recvfrom(256)
                self.assertEqual(raw, SESSION + struct.pack(">QH", 2, 1))
                server.sendto(packet(2, add(2)), peer)
            rows, _ = self.interact(["--recovery-server", endpoint, "--gap-ms", 2000,
                                     "--retry-ms", 1000, "--max-packets", 68], drive)
        state = rows[-1]
        self.assertEqual((state["early_requests"], state["requests"], state["healed"],
                          state["next_sequence"], state["books"][0]["orders"]), (1, 1, 1, 36, 35))
        self.assertGreaterEqual(state["peak_pending"], 16)

    def test_future_heartbeat_triggers_message_threshold_without_a_slot(self):
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as server:
            server.bind(("127.0.0.1", 0))
            server.settimeout(1)
            endpoint = "127.0.0.1:" + str(server.getsockname()[1])
            def drive(send):
                send("a", packet(5))
                raw, peer = server.recvfrom(256)
                self.assertEqual(raw, SESSION + struct.pack(">QH", 1, 4))
                server.sendto(packet(1, *(add(i) for i in range(1, 5))), peer)
            rows, _ = self.interact(["--recovery-server", endpoint, "--gap-ms", 2000,
                                     "--repair-at", 64, "--gap-messages", 4, "--max-packets", 1], drive)
        state = rows[-1]
        self.assertEqual((state["early_requests"], state["peak_pending"], state["next_sequence"]), (1, 0, 5))

    def test_retransmission_retries_and_fails_closed(self):
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as server:
            server.bind(("127.0.0.1", 0))
            endpoint = "127.0.0.1:" + str(server.getsockname()[1])
            rows, error = self.interact(["--recovery-server", endpoint, "--gap-ms", 5, "--retry-ms", 10,
                                         "--attempts", 2, "--max-packets", 1],
                                        lambda send: send("a", packet(2, add(6))), expected=2)
        self.assertIn("Unresolved feed gap", error)
        self.assertEqual((rows[-1]["requests"], rows[-1]["next_sequence"], rows[-1]["valid"]), (2, 1, False))

    def test_snapshot_fallback_replays_buffered_suffix(self):
        header = struct.pack(">8sIIIHHQ10sBBI", b"NXSBOOK1", 1, 0, 16, 1, 0, 3, SESSION, 1, 0, 1)
        record = struct.pack(">QIIBBIH", 25, 100, 7, 1, 0, 0, 0)
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "trusted.snap"
            path.write_bytes(header + record + checksum(header + record))
            rows, _ = self.interact(["--symbol", "1:0:16", "--gap-ms", 5, "--event-quotes",
                                     "--max-packets", 1, "--recovery-snapshot", path],
                                    lambda send: send("a", packet(3, cancel(25, 3))))
        summary = rows[-1]
        self.assertEqual((summary["restored_snapshots"], summary["next_sequence"], summary["valid"]), (1, 4, True))
        self.assertEqual([(r["next_sequence"], r["bid"]["quantity"]) for r in rows if r["event"] == "quote"],
                         [(4, 4)])

    def test_batches_preserve_fifo(self):
        for batch in (1, 8, 32):
            options = ["--rx-batch", batch, "--interface-a", "127.0.0.1", "--interface-b", "127.0.0.1"]
            state, _ = self.run_live([("a", packet(i, add(i))) for i in range(1, 41)], *options)
            self.assertEqual((state["books"][0]["orders"], state["next_sequence"]), (40, 41))

    def test_future_heartbeats_share_the_observed_frontier(self):
        datagrams = [("a", packet(i)) for i in (2, 3, 4)]
        datagrams.append(("a", packet(1, add(1), add(2), add(3))))
        state, _ = self.run_live(datagrams, "--window", 1, "--gap-ms", 500)
        self.assertEqual((state["valid"], state["next_sequence"], state["peak_pending"]), (True, 4, 0))

    def test_buffered_end_publishes_terminal_status(self):
        def drive(send):
            send("a", packet(3, count=65535))
            send("a", packet(1, add(1), add(2)))
        rows, _ = self.interact(["--event-quotes", "--gap-ms", 500], drive)
        last = [r for r in rows if r["event"] == "status"][-1]
        self.assertEqual((last["next_sequence"], last["book_consistent"], last["feed_live"],
                          last["valid"]), (3, True, False, False))

    def test_snapshot_handoff_keeps_its_deadline_with_future_data(self):
        with tempfile.TemporaryDirectory() as tmp, socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as server:
            server.bind(("127.0.0.1", 0))
            snap = Path(tmp) / "fresh.snap"
            opts = ["--symbol", "1:0:16", "--recovery-server", "127.0.0.1:" + str(server.getsockname()[1]),
                    "--recovery-snapshot", snap, "--event-quotes", "--attempts", 1, "--retry-ms", 1500,
                    "--snapshot-wait-ms", 600, "--gap-ms", 5, "--max-packets", 3]
            def drive(send, read):
                send("a", packet(1, add(5)))
                send("a", b"short")
                while read()["event"] != "snapshot_required":
                    pass
                send("b", packet(3, cancel(5, 2)))
                while True:
                    row = read()
                    if row["event"] == "status" and row["line_b_live"]:
                        break
                header = struct.pack(">8sIIIHHQ10sBBI", b"NXSBOOK1", 1, 0, 16, 1, 0, 3, SESSION, 1, 0, 1)
                data = header + struct.pack(">QIIBBIH", 5, 100, 10, 1, 0, 0, 0)
                staged = snap.with_suffix(".new")
                staged.write_bytes(data + checksum(data))
                staged.replace(snap)
            rows, _ = self.interact(opts, drive, streaming=True)
            summary = rows[-1]
            self.assertEqual((summary["requests"], summary["restored_snapshots"], summary["next_sequence"],
                              summary["books"][0]["bid"]["quantity"]), (0, 1, 4, 8))

    def test_unknown_loss_requires_new_checkpoint_generation(self):
        header = struct.pack(">8sIIIHHQ10sBBI", b"NXSBOOK1", 1, 0, 16, 1, 0, 3, SESSION, 1, 0, 1)
        record = struct.pack(">QIIBBIH", 5, 100, 10, 1, 0, 0, 0)
        image = header + record + checksum(header + record)
        with tempfile.TemporaryDirectory() as tmp:
            snap = Path(tmp) / "book.snap"
            snap.write_bytes(image)
            opts = ["--symbol", "1:0:16", "--recovery-snapshot", snap, "--gap-ms", 5,
                    "--snapshot-wait-ms", 100, "--max-packets", 2]
            def corrupt(send):
                send("a", packet(1, add(5)))
                send("a", b"broken")
            rows, _ = self.interact(opts, corrupt, expected=2)
            self.assertEqual(rows[-2]["event"], "snapshot_required")
            self.assertEqual((rows[-1]["restored_snapshots"], rows[-1]["valid"]), (0, False))

            def replace_after_request(send, read):
                corrupt(send)
                self.assertEqual(read()["event"], "snapshot_required")
                send("b", packet(3, cancel(5, 2)))
                fresh = snap.with_suffix(".new")
                fresh.write_bytes(image)
                fresh.replace(snap)
            rows, _ = self.interact([*opts, "--max-packets", 3, "--snapshot-wait-ms", 1000],
                                    replace_after_request, streaming=True)
            self.assertEqual((rows[-1]["restored_snapshots"], rows[-1]["next_sequence"], rows[-1]["valid"],
                              rows[-1]["books"][0]["bid"]["quantity"]), (1, 4, True, 8))

    def test_repeated_checkpoint_recovery(self):
        with tempfile.TemporaryDirectory() as tmp:
            snap = Path(tmp) / "book.snap"
            def write(first, qty):
                header = struct.pack(">8sIIIHHQ10sBBI", b"NXSBOOK1", 1, 0, 16, 1, 0, first, SESSION, 1, 0, 1)
                record = struct.pack(">QIIBBIH", 25, 100, qty, 1, 0, 0, 0)
                blob = header + record
                snap.write_bytes(blob + checksum(blob))
            def drive(send, read):
                write(3, 10)
                send("a", packet(3, cancel(25, 2)))
                while True:
                    row = read()
                    if row["event"] == "quote" and row["next_sequence"] == 4:
                        self.assertEqual(row["bid"]["quantity"], 8)
                        break
                write(6, 5)
                send("b", packet(6, cancel(25, 2)))
            rows, _ = self.interact(["--symbol", "1:0:16", "--recovery-snapshot", snap, "--gap-ms", 5,
                                     "--event-quotes", "--max-packets", 2], drive, streaming=True)
            self.assertEqual((rows[-1]["restored_snapshots"], rows[-1]["next_sequence"],
                              rows[-1]["books"][0]["bid"]["quantity"]), (2, 7, 3))

    def run_live(self, datagrams, *options, expected=0, multicast=False):
        hosts = {"a": "239.250.173.1", "b": "239.250.173.2"} if multicast else dict.fromkeys("ab", "127.0.0.1")
        command = [PROGRAM, "--line-a", hosts["a"] + ":0", "--line-b", hosts["b"] + ":0",
                   "--max-packets", str(len(datagrams)), "--idle-ms", "3000", *map(str, options)]
        if multicast:
            command.extend(["--interface", "127.0.0.1"])
        with subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as process:
            try:
                with selectors.DefaultSelector() as selector:
                    selector.register(process.stdout, selectors.EVENT_READ)
                    self.assertTrue(selector.select(5), "Receiver did not announce readiness")
                line = process.stdout.readline()
                self.assertTrue(line, "Receiver exited before binding UDP")
                ports = json.loads(line)
                self.assertEqual(ports["event"], "ready")
                with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sender:
                    if multicast:
                        sender.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF, socket.inet_aton("127.0.0.1"))
                        sender.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_LOOP, 1)
                    for channel, data in datagrams:
                        sender.sendto(data, (hosts[channel], ports["port_" + channel]))
                output, errors = process.communicate(timeout=5)
                self.assertEqual(process.returncode, expected, errors)
                return json.loads(output), errors
            finally:
                if process.poll() is None:
                    process.kill()
                    process.communicate()

    def test_duplicate_across_udp_lines(self):
        first = packet(1, add(7))
        state, _ = self.run_live([("a", first), ("b", first)])
        self.assertTrue(state["valid"])
        self.assertEqual((state["next_sequence"], state["books"][0]["orders"], state["duplicates"]), (2, 1, 1))

    def test_multicast_memberships(self):
        datagram = packet(1, add(7))
        state, _ = self.run_live([("a", datagram), ("b", datagram)], multicast=True)
        self.assertTrue(state["valid"])
        self.assertEqual((state["packets_a"], state["packets_b"], state["duplicates"]), (1, 1, 1))

    def test_repair_file_releases_held_packet(self):
        with tempfile.TemporaryDirectory() as tmp:
            repair = Path(tmp) / "repair.mold"
            repair.write_bytes(capture(packet(1, add(1))))
            state, _ = self.run_live([("a", packet(2, cancel(1, 3)))], "--recovery", repair)
        self.assertTrue(state["valid"])
        self.assertEqual((state["next_sequence"], state["books"][0]["bid"]["quantity"]), (3, 7))
        self.assertEqual((state["gaps"], state["healed"], state["repair_packets"], state["healed_with_alternate"]),
                         (1, 1, 1, 0))

    def test_gap_times_out_without_followup_traffic(self):
        state, error = self.run_live([("a", packet(2, add(1)))], "--max-packets", 0, "--gap-ms", 10, expected=2)
        self.assertIn("Unresolved feed gap", error)
        self.assertFalse(state["valid"])
        self.assertEqual((state["next_sequence"], state["books"][0]["orders"]), (1, 0))

    def test_restore_and_continue(self):
        header = struct.pack(">8sIIIHHQ10sBBI", b"NXSBOOK1", 1, 0, 8, 1, 0, 4, SESSION, 1, 0, 1)
        record = struct.pack(">QIIBBIH", 25, 100, 7, 1, 0, 0, 0)
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "book.snapshot"
            path.write_bytes(header + record + checksum(header + record))
            state, _ = self.run_live([("b", packet(4, delete(25)))], "--snapshot-in", path)
        self.assertTrue(state["valid"])
        self.assertEqual((state["next_sequence"], state["books"][0]["orders"]), (5, 0))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--program", required=True)
    args, extra = parser.parse_known_args()
    PROGRAM = str(Path(args.program).resolve())
    unittest.main(argv=[sys.argv[0], *extra])
