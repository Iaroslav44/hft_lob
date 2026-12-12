#!/usr/bin/env python3
"""BinaryFILE framing, directory routing and deterministic history digests."""

import argparse
import gzip
import json
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest

from test_replay import add, cancel, common, delete, execute, replace


def record(message):
    return struct.pack(">H", len(message)) + message


def directory(symbol="DEMO", locate=1):
    return common("R", locate) + symbol.ljust(8).encode("ascii") + bytes(20)


def digest(*words):
    value = 14695981039346656037
    for word in words:
        value = ((value ^ word) * 1099511628211) % (1 << 64)
    return f"{value:016x}"


class HistoryTests(unittest.TestCase):
    def invoke(self, data, *args, fails=False):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "history.bin"
            path.write_bytes(data)
            result = subprocess.run([PROGRAM, "--input", str(path), *args],
                                    capture_output=True, text=True, timeout=20)
        self.assertEqual(result.returncode, 2 if fails else 0, result.stderr)
        if fails:
            self.assertFalse(result.stdout)
            return result.stderr
        return json.loads(result.stdout)

    def test_active_books_and_digests(self):
        second = common("A", 2) + add(0, price=103, buy=False)[11:24] + b"ALT     " + struct.pack(">I", 103)
        data = b"".join(map(record, (directory(), directory("ALT", 2), directory("QUIET", 3),
                                     add(0, attributed=True), second, execute(0, 3, True),
                                     replace(0, 8, 9, 105), cancel(8, 4))))
        result = self.invoke(data)
        self.assertEqual((result["messages"], result["updates"], result["directory_symbols"]), (8, 5, 3))
        self.assertEqual(result["order_slots"], 2)
        first, other = result["books"]
        self.assertEqual(first["symbol"], "DEMO")
        self.assertEqual(first["bid"], {"price": 105, "quantity": 5})
        self.assertIsNone(first["ask"])
        self.assertEqual(first["stream_checksum"], digest(
            4, 1, 100, 10, 0, 0, 0,
            6, 1, 100, 7, 0, 0, 0,
            7, 1, 105, 9, 0, 0, 0,
            8, 1, 105, 5, 0, 0, 0))
        self.assertEqual(first["fifo_checksum"], digest(8, 105, 5, 1, 1, 0x41424344))
        self.assertEqual(other["ask"], {"price": 103, "quantity": 10})
        self.assertEqual(self.invoke(data, "--symbol", "ALT")["books"], [other])
        self.assertEqual(self.invoke(data, "--symbol", "QUIET")["books"], [])
        self.assertEqual(self.invoke(data, "--limit", "5")["updates"], 2)

    def test_peak_sizing_and_fifo(self):
        messages = [directory(), *(add(i) for i in range(40)), delete(1), add(41)]
        data = b"".join(map(record, messages))
        result = self.invoke(data, "--capacity", "40")
        book, = result["books"]
        self.assertEqual((book["peak"], book["orders"]), (40, 40))
        self.assertEqual(book["bid"], {"price": 100, "quantity": 400})
        words = [w for i in [0, *range(2, 40), 41] for w in (i, 100, 10, 1, 0, 0)]
        self.assertEqual(book["fifo_checksum"], digest(*words))
        self.invoke(data, "--capacity", "39", fails=True)

    def test_status_and_optional_depth(self):
        action = common("H") + b"DEMO    H T1  "
        halt = common("h") + b"DEMO    QH"
        inactive = common("h", 2) + b"QUIET   BT"
        messages = [directory(), directory("QUIET", 2), action, inactive, add(0, quantity=7),
                    *(add(i, price=100 + i) for i in range(1, 12)), add(12, price=111),
                    add(13, price=115, buy=False), halt]
        data = b"".join(map(record, messages))
        default = self.invoke(data)
        self.assertNotIn("bids", default["books"][0])
        result = self.invoke(data, "--depth", "10")
        book, = result["books"]
        self.assertEqual(book["stream_checksum"], default["books"][0]["stream_checksum"])
        self.assertEqual(book["trading_state"], "H")
        self.assertEqual(book["reason"], "T1")
        self.assertEqual(book["operational"], {"Q": "H", "B": None, "X": None})
        self.assertEqual([row["price"] for row in book["bids"]], list(range(111, 101, -1)))
        self.assertEqual(book["bids"][0], {"price": 111, "quantity": 20, "orders": 2})
        self.assertEqual(book["asks"], [{"price": 115, "quantity": 10, "orders": 1}])
        quiet, = result["inactive_markets"]
        self.assertEqual((quiet["symbol"], quiet["operational"]["B"]), ("QUIET", "T"))
        self.assertEqual(self.invoke(data, "--symbol", "DEMO")["inactive_markets"], [])
        self.invoke(data, "--depth", "2", fails=True)
        for bad in (halt[:-1], halt[:-1] + b"?", action[:19] + b"Z" + action[20:],
                    common("h") + b"OTHER   QH"):
            self.invoke(record(directory()) + record(bad), fails=True)

    def test_invalid_history(self):
        valid = record(directory()) + record(add(1))
        for data in (b"", b"\x00", b"\x00\x00", valid[:-1], valid + b"\x00", record(add(1)),
                     valid + record(delete(7)), valid + record(add(1)), record(directory("OTHER")) + record(add(1)),
                     valid + record(directory("NEW")), valid + record(directory(locate=2)),
                     valid + record(add(2)[:-1]), valid + record(add(2, quantity=0))):
            with self.subTest(size=len(data)):
                self.invoke(data, fails=True)
        for key, value in (("--symbol", "UNKNOWN"), ("--limit", "0"), ("--capacity", "0"),
                           ("--limit", "-1"), ("--bad", "x")):
            with self.subTest(option=key):
                self.invoke(valid, key, value, fails=True)
        self.assertEqual(self.invoke(valid + b"\x00", "--limit", "2")["messages"], 2)

    def test_split_prefix_and_gzip(self):
        # Sixteen large extension records and a short one place the next
        # length field across the one-MiB buffer boundary.
        part = record(common("?", 0) + bytes(65522))
        prefix = part * 16 + record(common("?", 0) + bytes(2))
        data = prefix + record(directory()) + record(add(7))
        original = self.invoke(data)
        self.assertEqual(original["messages"], 19)
        compressed = gzip.compress(data)
        if HAS_GZIP:
            self.assertEqual(self.invoke(compressed)["books"], original["books"])
            self.invoke(compressed[:-6], fails=True)
            self.invoke(compressed[:-8] + bytes(8), fails=True)
        else:
            self.assertIn("zlib", self.invoke(compressed, fails=True))


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--program", required=True)
    PROGRAM = parser.parse_args().program
    HAS_GZIP = "Gzip input enabled" in subprocess.check_output([PROGRAM, "--help"], text=True)
    unittest.main(argv=["test_history"])
