#!/usr/bin/env python3
"""Measure quiet-line send-to-publication latency during redundant UDP bursts on Linux."""

import argparse
import concurrent.futures
import json
import math
from pathlib import Path
import socket
import struct
import subprocess
import time


def packet(sequence, message):
    return struct.pack(">10sQHH", b"LATENCY001", sequence, 1, len(message)) + message


def add(order, price):
    return b"A" + struct.pack(">HH6sQcI8sI", 1, 0, bytes(6), order, b"B", 1, b"TEST    ", price)


def compare(program, batch, count, burst, period_ns):
    # A repeatedly delivers an already committed range. B changes the BBO once
    # per burst, without depending on the relative arrival order of the sockets.
    seed = packet(1, add(1, 50))
    remove = b"D" + struct.pack(">HH6sQ", 1, 0, bytes(6), 2)
    updates = [packet(2 + i, remove if i % 2 else add(2, 100)) for i in range(count)]
    offered = 1 + count * (burst + 1)
    cmd = [str(program), "--line-a", "127.0.0.1:0", "--line-b", "127.0.0.1:0",
           "--rx-batch", str(batch), "--max-packets", str(offered), "--idle-ms", "3000",
           "--symbol", "1:0:16", "--event-quotes"]
    with subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as receiver:
        try:
            ready = json.loads(receiver.stdout.readline())
            line_a = ("127.0.0.1", ready["port_a"])
            line_b = ("127.0.0.1", ready["port_b"])
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sender:
                sender.sendto(seed, line_a)
                for raw in receiver.stdout:
                    event = json.loads(raw)
                    if event["event"] == "quote" and event["next_sequence"] == 2:
                        break
                else:
                    raise RuntimeError("Receiver did not publish the seed quote")
                sent = []
                start = time.monotonic_ns()
                # Drain stdout while sending so a full diagnostic pipe cannot stall RX.
                with concurrent.futures.ThreadPoolExecutor(1) as executor:
                    collection = executor.submit(receiver.communicate, timeout=10 + count * period_ns / 1e9)
                    try:
                        for i, payload in enumerate(updates):
                            remaining = start + i * period_ns - time.monotonic_ns()
                            if remaining > 0:
                                time.sleep(remaining / 1e9)
                            for _ in range(burst // 2):
                                sender.sendto(seed, line_a)
                            sent.append(time.monotonic_ns())
                            sender.sendto(payload, line_b)
                            for _ in range(burst - burst // 2):
                                sender.sendto(seed, line_a)
                        duration = time.monotonic_ns() - start
                        output, error = collection.result()
                    finally:
                        if receiver.poll() is None:
                            receiver.kill()
            if receiver.returncode:
                raise RuntimeError(error or "Receiver failed")
        finally:
            if receiver.poll() is None:
                receiver.kill()

    events = [json.loads(row) for row in output.splitlines()]
    summary = events[-1]
    quotes = [event for event in events if event["event"] == "quote"]
    if len(quotes) != count or summary["packets_a"] + summary["packets_b"] != offered or not summary["valid"]:
        raise RuntimeError(f"Incomplete trial, {len(quotes)}/{count} matched quotes: {summary}")
    latency = []
    for i, quote in enumerate(quotes):
        expected_price = 50 if i % 2 else 100
        if (quote["next_sequence"] != i + 3 or quote["bid"] != {"price": expected_price, "quantity": 1}
                or quote["ask"] is not None):
            raise RuntimeError(f"Unexpected BBO at quiet-line sample {i}")
        ns = quote["published_monotonic_ns"] - sent[i]
        if ns < 0:
            raise RuntimeError("Sender and receiver require the same Linux monotonic clock")
        latency.append(ns)
    latency.sort()
    return {"rx_batch": batch, "offered_packets": offered, "quiet_samples": count,
            "burst_a": burst, "target_period_ns": period_ns,
            "offered_pps": round((offered - 1) * 1e9 / duration),
            "drops_a": summary["socket_drops_a"], "drops_b": summary["socket_drops_b"],
            "quiet_p50_ns": latency[math.ceil(count * .5) - 1],
            "quiet_p99_ns": latency[math.ceil(count * .99) - 1],
            "quiet_p99_9_ns": latency[math.ceil(count * .999) - 1], "quiet_max_ns": latency[-1]}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--program", required=True, type=Path)
    parser.add_argument("--samples", type=int, default=2000)
    parser.add_argument("--burst", type=int, default=32)
    parser.add_argument("--period-us", type=int, default=1000)
    parser.add_argument("--repeats", type=int, default=1)
    args = parser.parse_args()
    if min(args.samples, args.burst, args.repeats) < 1 or args.period_us < 0:
        parser.error("Counts must be positive and period nonnegative")
    sizes = [1, 8, 32]
    for run in range(args.repeats):
        order = sizes[run % 3:] + sizes[:run % 3]
        for batch in order:
            print(json.dumps(compare(args.program.resolve(), batch, args.samples, args.burst,
                                     args.period_us * 1000)), flush=True)


if __name__ == "__main__":
    main()
