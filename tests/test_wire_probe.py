#!/usr/bin/env python3
"""Exercise Linux RX/TX timestamp correlation on the loopback interface."""

import argparse
import csv
import io
import socket
import struct
import subprocess

from test_replay import SESSION, add, cancel, packet


def check_alternate_line(program):
    command = [program, "lo", "127.0.0.1", "0", "1", "0", "16", "3", "10",
               "--line-b-port", "0", "--gap-ms", "2000", "--software"]
    with subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as probe:
        try:
            a, b = [("127.0.0.1", int(probe.stderr.readline().split()[-1])) for _ in range(2)]
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as client:
                client.settimeout(5)

                def receive(peer, quote):
                    data, address = client.recvfrom(512)
                    assert address == peer and struct.unpack(">10sQBIQIQ", data) == (SESSION, *quote)

                client.sendto(packet(10, add(1)), a)
                receive(a, (11, 1, 100, 10, 0, 0))
                client.sendto(packet(12, cancel(1, 3)), a)
                client.settimeout(0.05)
                try:
                    client.recvfrom(512)
                except socket.timeout:
                    pass
                else:
                    raise AssertionError("Future packet produced a quote before repair")
                client.settimeout(5)
                client.sendto(packet(11, add(2, 6, 105, False)), b)
                receive(b, (13, 3, 100, 7, 105, 6))
                client.sendto(packet(13, add(3, price=80)), a)
                client.sendto(packet(14, cancel(1, 1)), a)
                receive(a, (15, 3, 100, 6, 105, 6))
            output, errors = probe.communicate(timeout=8)
            assert probe.returncode == 0, errors
            rows = list(csv.DictReader(io.StringIO(output)))
            assert [(r["line"], int(r["tx_id"]), int(r["next_sequence"]), int(r["recovered"])) for r in rows] == [
                ("A", 0, 11, 0), ("B", 0, 13, 1), ("A", 1, 15, 0)], rows
            assert all(int(r["rx_ns"]) <= int(r["tx_ns"]) for r in rows)
        finally:
            if probe.poll() is None:
                probe.kill()


def check_unknown_loss(program):
    cmd = [program, "lo", "127.0.0.1", "0", "1", "0", "16", "2", "--gap-ms", "100", "--software"]
    with subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as probe:
        try:
            peer = ("127.0.0.1", int(probe.stderr.readline().split()[-1]))
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as client:
                client.settimeout(2)
                client.sendto(packet(1, add(1)), peer)
                assert struct.unpack(">10sQBIQIQ", client.recv(512)) == (SESSION, 2, 1, 100, 10, 0, 0)
                client.sendto(b"short", peer)
                client.sendto(packet(2, cancel(1, 1)), peer)
                output, errors = probe.communicate(timeout=3)
                assert probe.returncode != 0 and "Unresolved feed gap" in errors and not output
                client.setblocking(False)
                try:
                    client.recv(512)
                except BlockingIOError:
                    pass
                else:
                    raise AssertionError("Unbounded loss produced a quote")
        finally:
            if probe.poll() is None:
                probe.kill()


def check_burst(program, count=64):
    command = [program, "lo", "127.0.0.1", "0", "1", "0", str(count), str(count), "--software"]
    with subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as probe:
        try:
            peer = ("127.0.0.1", int(probe.stderr.readline().split()[-1]))
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as client:
                client.settimeout(5)
                for seq in range(1, count + 1):
                    client.sendto(packet(seq, add(seq, quantity=1)), peer)
                for seq in range(1, count + 1):
                    data, address = client.recvfrom(512)
                    assert address == peer and struct.unpack(">10sQBIQIQ", data) == (SESSION, seq + 1, 1, 100, seq, 0, 0)
            output, errors = probe.communicate(timeout=5)
            assert probe.returncode == 0, errors
            rows = list(csv.DictReader(io.StringIO(output)))
            assert len(rows) == count
            for seq, row in enumerate(rows, 1):
                assert int(row["next_sequence"]) == seq + 1 and int(row["tx_id"]) == seq - 1
                assert 0 < int(row["rx_ns"]) <= int(row["tx_ns"])
        finally:
            if probe.poll() is None:
                probe.kill()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--program", required=True)
    args = parser.parse_args()
    command = [args.program, "lo", "127.0.0.1", "0", "1", "90", "16", "3", "10", "--software"]
    with subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as probe:
        try:
            greeting = probe.stderr.readline()
            assert greeting.startswith("Listening on port "), greeting
            peer = ("127.0.0.1", int(greeting.split()[-1]))
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as client:
                client.settimeout(5)
                messages = [packet(10, add(1)), packet(11, add(2, 6, 105, False)), packet(12, cancel(1, 3))]
                quotes = [(11, 1, 100, 10, 0, 0), (12, 3, 100, 10, 105, 6), (13, 3, 100, 7, 105, 6)]
                client.sendto(packet(10), peer)
                for message in [messages[0], *messages]:
                    client.sendto(message, peer)
                for quote in quotes:
                    try:
                        data, address = client.recvfrom(512)
                    except TimeoutError as error:
                        output, errors = probe.communicate(timeout=3)
                        raise AssertionError(f"No reply at cursor {quote[0]}: {errors} {output}") from error
                    assert address == peer and struct.unpack(">10sQBIQIQ", data) == (SESSION, *quote)
            output, errors = probe.communicate(timeout=8)
            assert probe.returncode == 0, errors
            rows = list(csv.DictReader(io.StringIO(output)))
            assert len(rows) == len(quotes), output
            for tx_id, (row, quote) in enumerate(zip(rows, quotes)):
                rx, tx = int(row["rx_ns"]), int(row["tx_ns"])
                assert row["stamp_source"] == "software" and int(row["next_sequence"]) == quote[0]
                assert int(row["tx_id"]) == tx_id
                assert 0 < rx <= tx and tx - rx == int(row["rx_to_tx_ns"])
                assert int(row["host_apply_ns"]) >= 0
        finally:
            if probe.poll() is None:
                probe.kill()
    check_alternate_line(args.program)
    check_unknown_loss(args.program)
    check_burst(args.program)


if __name__ == "__main__":
    main()
