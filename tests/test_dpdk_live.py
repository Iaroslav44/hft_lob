#!/usr/bin/env python3
"""Optional DPDK receive regressions using the net_pcap poll-mode driver."""

import argparse
import json
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest

from test_capture_bench import pcap
from test_replay import add, packet


def checksum(data):
    data += bytes(len(data) & 1)
    value = sum(word for word, in struct.iter_unpack("!H", data))
    while value >> 16:
        value = (value >> 16) + (value & 0xffff)
    return value ^ 0xffff


def frame(payload, port=18000, destination=0xc0000201, vlan=False):
    ether_type = bytes.fromhex("810000020800" if vlan else "0800")
    addresses = struct.pack("!II", 0xc0000202, destination)
    udp = struct.pack("!HHHH", 14000, port, 8 + len(payload), 0) + payload
    pseudo = addresses + struct.pack("!HH", 17, len(udp))
    udp = udp[:6] + struct.pack("!H", checksum(pseudo + udp) or 0xffff) + payload
    ip = struct.pack("!BBHHHBBH", 0x45, 0, len(udp) + 20, 1, 0x4000, 64, 17, 0) + addresses
    ip = ip[:10] + struct.pack("!H", checksum(ip)) + addresses
    return bytes(12) + ether_type + ip + udp


class DpdkTests(unittest.TestCase):
    def receive(self, lines, limit, expected=0):
        cpu = min(os.sched_getaffinity(0))
        args = [PROGRAM, "--max-packets", str(limit), "--gap-ms", "1000"]
        eal = ["--no-pci", "--no-huge", "--no-shconf", "--no-telemetry", f"--lcores=0@{cpu}"]
        with tempfile.TemporaryDirectory() as folder:
            for index, frames in enumerate(lines):
                line = "ab"[index]
                path = Path(folder) / f"{line}.pcap"
                path.write_bytes(pcap([(1, n, data) for n, data in enumerate(frames)], nanos=False))
                args.extend([f"--line-{line}", "192.0.2.1:18000", f"--dpdk-port-{line}", str(index)])
                eal.append(f"--vdev=net_pcap{index},rx_pcap={path}")
            result = subprocess.run([*args, "--", *eal], capture_output=True, text=True, timeout=10)
        self.assertEqual(result.returncode, expected, result.stderr)
        return json.loads(result.stdout.splitlines()[-1]), result.stderr

    def test_two_ports_filter_and_repair(self):
        late = frame(packet(3, add(3)), vlan=True)
        first = frame(packet(1, add(1)))
        a = [frame(b"ignored", port=18001), frame(b"ignored", destination=0xc0000203), first, late]
        b = [first, frame(packet(2, add(2)))]
        state, _ = self.receive([a, b], 4)
        self.assertTrue(state["valid"])
        self.assertEqual((state["packets_a"], state["packets_b"], state["duplicates"],
                          state["healed_with_alternate"], state["next_sequence"]), (2, 2, 1, 1, 4))
        self.assertEqual(state["books"][0]["orders"], 3)

    def test_reject_udp_checksum_error_before_commit(self):
        bad = bytearray(frame(packet(1, add(1))))
        bad[-1] ^= 1
        state, error = self.receive([[bad]], 1, expected=2)
        self.assertIn("checksum", error)
        self.assertFalse(state["valid"])
        self.assertEqual(state["books"][0]["orders"], 0)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--program", required=True)
    PROGRAM = parser.parse_args().program
    unittest.main(argv=[__file__])
