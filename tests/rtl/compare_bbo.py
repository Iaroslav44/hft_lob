#!/usr/bin/env python3
"""Replay raw A/B datagrams through the RTL book and compare each quote with hft_replay."""

import argparse
import json
from pathlib import Path
import random
import statistics
import sys

from compare_capture import run
from run_tests import REPOSITORY, compiler_arguments, resolve_tool

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from test_replay import add, cancel, capture, common, delete, execute, packet, replace


def host(directory, reference, packets, recovery=(), fault=False, *, base_price=100, capacity=128):
    source = directory / "reference.mold"
    source.write_bytes(capture(*packets))
    command = [reference, "--input", source, "--locate", "1", "--base-price", str(base_price),
               "--capacity", str(capacity), "--start-sequence", "1"]
    if recovery:
        repair = directory / "recovery.mold"
        repair.write_bytes(capture(*recovery))
        command += ["--recovery", repair]
    log = directory / "reference.log"
    run(command, log, expected_error="Invalid ITCH message or book transition" if fault else None)
    rows = [json.loads(line) for line in log.read_text().splitlines() if line.startswith("{")]
    if fault and (rows[-1]["event"] != "error" or rows[-1]["next_sequence"] != 2
                  or rows[-1]["valid"] or rows[-1]["bid"] != rows[1]["bid"]):
        raise AssertionError("C++ replay did not reject the invalid packet atomically")
    return [(row["session"], 1, row["next_sequence"], row["bid"], row["ask"])
            for row in rows if row["event"] in ("packet", "heartbeat")]


class Schedule:
    def __init__(self):
        self.datagrams = []
        self.commands = ["config 1"]

    def send(self, data, port=0):
        self.datagrams.append(data)
        self.step("packet", port)

    def step(self, command, value):
        self.commands.append(f"{command} {value}")

    def simulate(self, directory, simulator, expected, current_at=None):
        source = directory / "wire.mold"
        schedule = directory / "schedule.txt"
        trace = directory / "trace.txt"
        source.write_bytes(capture(*self.datagrams))
        schedule.write_text("\n".join(self.commands) + "\n")
        log = run([*simulator, f"+CAPTURE={source}", f"+SCHEDULE={schedule}", f"+TRACE={trace}"],
                  directory / "simulation.log")
        if "BBO_DRIVER_PASS" not in log:
            raise AssertionError(f"Incomplete simulation: {directory}")
        actual = []
        timestamps = {"first": [], "last": [], "offer": []}
        for line in trace.read_text().splitlines():
            kind, *value = line.split()
            if kind in timestamps:
                timestamps[kind].append(tuple(map(int, value)))
            elif kind == "bbo":
                session, locate, cursor, *sides, current = value
                if current not in ("0", "1"):
                    raise ValueError(f"Unknown freshness bit: {line}")
                if current_at and len(actual) in current_at and int(current) != current_at[len(actual)]:
                    raise AssertionError(f"{directory.name}: wrong freshness at quote {len(actual)}")
                def quote(valid, price, qty):
                    if valid not in ("0", "1"):
                        raise ValueError(f"Unknown validity bit: {line}")
                    if valid == "0" and (int(price) or int(qty)):
                        raise AssertionError(f"Nonzero empty side: {line}")
                    return {"price": int(price), "quantity": int(qty)} if valid == "1" else None
                actual.append((session, int(locate), int(cursor), quote(*sides[:3]), quote(*sides[3:])))
            else:
                raise ValueError(f"Unexpected trace record: {line}")
        if len(actual) != len(expected):
            raise AssertionError(f"{directory.name}: expected {len(expected)} quotes, got {len(actual)}")
        for i, (got, want) in enumerate(zip(actual, expected)):
            if got != want:
                raise AssertionError(f"{directory.name} quote {i}: RTL {got}, C++ {want}")
        return timestamps


def lifecycle(directory, reference, simulator):
    def other(msg):
        return msg[:1] + b"\x00\x02" + msg[3:]

    maximum = (1 << 32) - 1
    opening = packet(1, add(0, maximum), add(1, maximum, attributed=True),
                     add(2, 11, 300, False), other(add(0, 9, 305)))
    second = packet(5, execute(0, 5), add(3, 4, 355))
    priced = execute(2, 2, with_price=True)
    third = packet(7, delete(3), priced)
    overlap = packet(8, priced, replace(1, 10, 12, 130))
    heartbeat = packet(10)
    repair = packet(10, delete(10))
    ahead = packet(11, cancel(0, maximum - 5), delete(2))
    good = packet(13, add(4, 3, 312), delete(4))
    # The first Add is complete before the truncated Delete is detected at TLAST.
    damaged = good[:-1]
    administrative = packet(15, common("S", 0) + b"O", other(delete(88)))
    final = packet(17)
    expected = host(directory, reference,
                    [opening, opening, second, third, overlap, heartbeat, ahead, good, administrative, final],
                    recovery=[repair])
    s = Schedule()
    s.step("ready", 0)
    s.send(opening)
    s.step("hold", 5)
    s.step("fresh", 1)
    s.send(opening, 1)
    s.send(second)
    s.step("hold", 5)
    s.step("fresh", 0)
    s.step("ready", 1)
    s.step("drain", 2)
    s.step("settle", 7)
    for i, data in enumerate([third, overlap, heartbeat], 3):
        s.send(data)
        s.step("drain", i)
    s.send(ahead)
    s.step("gap", 10)
    s.send(repair, 1)
    s.step("drain", 7)
    s.step("settle", 13)
    s.send(damaged)
    s.step("gap", 13)
    s.send(good, 1)
    s.step("drain", 8)
    s.send(administrative)
    s.step("drain", 9)
    s.send(final)
    s.step("drain", 10)
    s.step("settle", 17)
    # The repair quote is historical until the previously buffered suffix retires.
    s.simulate(directory, simulator, expected, current_at={0: 0, 5: 0, 6: 1})


def fault_and_rebuild(directory, reference, simulator):
    opening = packet(1, add(5, 12, 105))
    invalid = packet(2, add(6, 9, 300), delete(999))
    repaired = packet(2, add(6, 9, 300), delete(5))
    before = directory / "before"
    before.mkdir(exist_ok=True)
    expected = host(before, reference, [opening, invalid], fault=True)
    expected += host(directory, reference, [packet(1), opening, repaired])
    s = Schedule()
    s.step("ready", 0)
    s.send(opening)
    s.step("hold", 2)
    s.send(invalid)
    s.step("fault_at", 3)
    s.step("hold", 2)
    s.step("fresh", 0)
    s.step("ready", 1)
    s.step("drain", 1)
    s.send(packet(4, add(7, 5, 120)))
    s.step("fault", 2)
    s.step("baseline", 0)
    s.step("config", 2)
    s.send(repaired)
    s.step("unarmed", 2)
    s.step("baseline", 1)
    s.step("config", 1)
    s.send(packet(1))
    s.step("drain", 2)
    s.send(opening)
    s.send(repaired, 1)
    s.step("drain", 4)
    s.step("settle", 4)
    s.simulate(directory, simulator, expected)


def conflicting_end(directory, reference, simulator):
    opening = packet(1, add(5, 12, 105))
    s = Schedule()
    s.step("ready", 0)
    s.send(opening)
    s.step("hold", 2)
    s.send(packet(2, add(6, 9, 300), delete(5)))
    s.step("pending", 4)
    # Line B ends the session inside A's range while its completion is stalled.
    s.send(packet(3, count=65535), 1)
    s.step("conflict", 3)
    s.step("hold", 2)
    s.step("ready", 1)
    s.step("drain", 1)
    s.simulate(directory, simulator, host(directory, reference, [opening]), current_at={0: 0})


def reset_during_packet(directory, reference, simulator):
    s = Schedule()
    s.step("ready", 0)
    s.send(packet(1, add(7, 80, 310)))
    s.step("hold", 2)
    s.send(packet(2, add(11, 4, 110, buy=False), add(12, 9, 140), delete(7)), 1)
    s.step("reset_at", 3)
    s.step("ready", 1)
    s.send(packet(1, add(9, 1, 350)))
    s.step("unarmed", 1)

    # Replay from the same cursor and reuse both committed and uncommitted IDs.
    session = b"DEMO000002"
    s.step("session", int.from_bytes(session, "big"))
    s.step("config", 1)
    replay = [packet(1, session=session),
              packet(1, add(7, 3, 220, buy=False), add(11, 2, 135), session=session),
              packet(3, delete(7), delete(11), session=session)]
    for index, data in enumerate(replay):
        s.send(data)
        s.step("drain", index + 1)
    s.step("settle", 5)
    s.simulate(directory, simulator, host(directory, reference, replay),
               current_at=dict.fromkeys(range(len(replay)), 1))


def generated(directory, reference, simulator, *, sparse=False):
    rng = random.Random(0x49544348)
    quantities = {}
    sequence = 1
    s = Schedule()
    # Orders 0..47 map to distinct sets in this profile. The generator tracks
    # only remaining quantities to produce valid transitions; C++ computes BBO.
    for _ in range(120):
        messages = []
        for _ in range(rng.randint(1, 6)):
            free = sorted(set(range(48)) - quantities.keys())
            kind = rng.choice("AAFECXDU") if free and quantities else ("A" if free else "D")
            qty = rng.randrange(1, 1 << 32)
            price = (rng.choice([0, 1, 0xffffffff, 0x80000000, rng.getrandbits(32)]) if sparse
                     else rng.choice([100, 355, 215, 250, rng.randint(100, 355)]))
            if kind in "AF":
                order = rng.choice(free)
                quantities[order] = qty
                msg = add(order, qty, price, bool(rng.getrandbits(1)), kind == "F")
            else:
                order = rng.choice(sorted(quantities))
                if kind == "U":
                    new = rng.choice(free)
                    del quantities[order]
                    quantities[new] = qty
                    msg = replace(order, new, qty, price)
                elif kind == "D":
                    del quantities[order]
                    msg = delete(order)
                else:
                    removed = rng.choice([quantities[order], rng.randint(1, quantities[order])])
                    quantities[order] -= removed
                    if quantities[order] == 0:
                        del quantities[order]
                    msg = cancel(order, removed) if kind == "X" else execute(order, removed, kind == "C")
            messages.append(msg)
        s.send(packet(sequence, *messages), rng.randrange(2))
        sequence += len(messages)
    s.step("drain", len(s.datagrams))
    s.step("settle", sequence)
    s.simulate(directory, simulator, host(directory, reference, s.datagrams, base_price=0 if sparse else 100))


def sparse_collisions(directory, reference, simulator):
    # Both eleven-bit projections XOR to zero. Each successive price also
    # folds to row zero, displacing the ninth and tenth levels into row one.
    ids = [(n << 22) | ((n ^ (n << 1)) << 11) | (n << 1) for n in range(13)]
    maximum = (1 << 32) - 1
    events = [add(ids[n], maximum, n * 33) for n in range(10)]
    events += [
        delete(ids[0]),                           # Free a home slot in both tables.
        execute(ids[9], 7),                       # The best is still in overflow.
        add(ids[10], maximum, 9 * 33),            # Must find the displaced level.
        replace(ids[9], ids[11], 2, 9 * 33),      # Reuse the released CAM entry.
        replace(ids[11], ids[9], 2, 9 * 33),      # Reference-only move.
        replace(ids[10], ids[0], 4, maximum),
        replace(ids[0], ids[10], 13, 0),          # Reselect the next best.
        delete(ids[9]),                           # Last order at the displaced best.
        add(ids[11], 99, 0, False),
    ]
    schedule = Schedule()
    for seq, event in enumerate(events, 1):
        schedule.send(packet(seq, event))
        schedule.step("drain", seq)
    expected = host(directory, reference, schedule.datagrams, base_price=0)
    seq = len(events) + 1
    schedule.send(packet(seq, add(ids[12], 1, maximum)))
    schedule.step("orders_full", seq)
    schedule.simulate(directory, simulator, expected)


def sparse_capacity(directory, reference, simulator):
    schedule = Schedule()
    for first in range(0, 256, 8):
        schedule.send(packet(first + 1, *(add(n, 3, n * 10001) for n in range(first, first + 8))))
        schedule.step("drain", len(schedule.datagrams))
    # A move can reuse its own slot. A distinct ask also fits when bids are full.
    schedule.send(packet(257, replace(255, 256, 11, 0xffffffff), add(257, 2, 0, False)))
    schedule.step("drain", len(schedule.datagrams))
    expected = host(directory, reference, schedule.datagrams, base_price=0, capacity=512)
    schedule.send(packet(259, add(258, 2, 1)))
    schedule.step("levels_full", 259)
    schedule.simulate(directory, simulator, expected)


def timed_edges(directory, reference, simulator, s):
    count = len(s.datagrams)
    expected = host(directory, reference, s.datagrams)
    times = s.simulate(directory, simulator, expected, current_at=dict.fromkeys(range(count), 1))
    if ([index for index, _ in times["first"]] != list(range(count)) or
            [index for index, _ in times["last"]] != list(range(count)) or
            [cursor for cursor, _ in times["offer"]] != [row[2] for row in expected]):
        raise AssertionError("Timing samples do not cover the complete capture")
    starts = [cycle for _, cycle in times["first"]]
    ends = [cycle for _, cycle in times["last"]]
    offers = [cycle for _, cycle in times["offer"]]
    return starts, ends, offers


def cycle_stats(label, values, limit):
    for sample, cycles in enumerate(values):
        if not 1 <= cycles <= limit:
            raise AssertionError(f"{label}[{sample}] took {cycles} cycles, expected 1..{limit}")
    return {"min": min(values), "median": statistics.median(values), "max": max(values)}


def timing(directory, reference, simulator, per_packet, max_latency, max_interval):
    s = Schedule()
    sequence = 1
    for _ in range(12):
        s.send(packet(sequence, *(add(sequence + i, 20, 120) for i in range(per_packet))))
        sequence += per_packet
    s.step("drain", len(s.datagrams))
    s.step("settle", sequence)
    starts, ends, offers = timed_edges(directory, reference, simulator, s)
    return {"tlast_to_offer": cycle_stats("tlast_to_offer", [b-a for a, b in zip(ends, offers)], max_latency),
            "first_beat_interval": cycle_stats("first_beat_interval", [b-a for a, b in zip(starts, starts[1:])], max_interval),
            "quote_interval": cycle_stats("quote_interval", [b-a for a, b in zip(offers, offers[1:])], max_interval)}


def mutation_timing(directory, reference, simulator):
    s = Schedule()
    labels = []
    sequence = 1
    maximum = (1 << 32) - 1
    for buy in (True, False):
        low, inside, middle, best, improved = (120, 155, 175, 222, 231) if buy else (331, 296, 276, 229, 220)
        steps = [
            (None, 0, [add(0, 10, low, buy), add(1, maximum, best, buy),
                    add(2, maximum, best, buy), add(3, 17, middle, buy),
                    add(4, 5, middle - 1 if buy else middle + 1, buy)]),
            ("rename_best", 6, [replace(1, 7, maximum, best)]),
            ("replace_same_best", 7, [replace(7, 11, 45, best)]),
            ("replace_same_deep", 7, [replace(0, 10, 8, low)]),
            ("replace_between_deep", 8, [replace(10, 12, 33, inside)]),
            ("replace_from_shared_best", 8, [replace(11, 13, maximum, inside)]),
            ("replace_to_better", 8, [replace(12, 14, 31, improved)]),
            ("replace_into_best_group", 10, [replace(14, 16, 23, best)]),
            (None, 0, [replace(16, 17, 31, improved)]),
            ("replace_last_at_best", 10, [replace(17, 15, 12, low)]),
            ("delete_last_at_best", 8, [delete(2)]),
            ("delete_within_group", 8, [delete(3)]),
            (None, 0, [delete(4), delete(13)]),
            ("replace_only_level", 8, [replace(15, 18, 13, low - 1 if buy else low + 1)]),
            ("delete_only_level", 6, [delete(18)]),
        ]
        for _ in range(6):
            for label, limit, messages in steps:
                s.send(packet(sequence, *messages))
                sequence += len(messages)
                labels.append((label, limit))
                # Isolate mutation latency from earlier packets waiting in the banks.
                s.step("drain", len(labels))
    s.step("settle", sequence)
    _, ends, offers = timed_edges(directory, reference, simulator, s)
    latencies = {}
    for case, end, offer in zip(labels, ends, offers):
        if case[0] is not None:
            latencies.setdefault(case, []).append(offer - end)
    return {label: cycle_stats(label, values, limit) for (label, limit), values in latencies.items()}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--reference", type=Path, required=True, help="path to hft_replay")
    parser.add_argument("--build-dir", type=Path, required=True)
    args = parser.parse_args()
    output = args.build_dir.resolve()
    output.mkdir(parents=True, exist_ok=True)
    ivl = resolve_tool("IVERILOG", "iverilog", REPOSITORY / ".tools/iverilog/usr/bin/iverilog")
    vvp = resolve_tool("VVP", "vvp", REPOSITORY / ".tools/iverilog/usr/bin/vvp")
    rtl = REPOSITORY / "src/nexus/fpga"
    def compile_driver(directory, sparse):
        binary = directory / "bbo.vvp"
        run([ivl, *compiler_arguments(ivl), "-g2012", "-Wall", "-s", "bbo_driver",
             f"-Pbbo_driver.SPARSE={int(sparse)}", "-o", binary,
             *sorted(rtl.glob("*.sv")), *sorted((rtl / "market_data").glob("*.sv")),
             Path(__file__).resolve().parent / "differential/bbo_driver.sv"], directory / "compile.log")
        return [vvp, binary]

    simulator = compile_driver(output, False)
    for scenario in (lifecycle, fault_and_rebuild, conflicting_end, reset_during_packet, generated):
        directory = output / scenario.__name__
        directory.mkdir(exist_ok=True)
        scenario(directory, args.reference.resolve(), simulator)
        print(f"PASS {scenario.__name__}", flush=True)
    sparse_output = output / "sparse"
    sparse_output.mkdir(exist_ok=True)
    sparse_simulator = compile_driver(sparse_output, True)
    for scenario in (lifecycle, fault_and_rebuild, reset_during_packet, generated,
                     sparse_collisions, sparse_capacity):
        directory = sparse_output / scenario.__name__
        directory.mkdir(exist_ok=True)
        options = {"sparse": True} if scenario is generated else {}
        scenario(directory, args.reference.resolve(), sparse_simulator, **options)
        print(f"PASS sparse/{scenario.__name__}", flush=True)
    measurements = {}
    for per_packet, max_latency, max_interval in ((1, 6, 8), (4, 15, 22)):
        directory = output / f"burst_{per_packet}"
        directory.mkdir(exist_ok=True)
        measurements[directory.name] = timing(directory, args.reference.resolve(), simulator,
                                              per_packet, max_latency, max_interval)
    directory = output / "mutations"
    directory.mkdir(exist_ok=True)
    measurements[directory.name] = mutation_timing(directory, args.reference.resolve(), simulator)
    (output / "timing.json").write_text(json.dumps(measurements, indent=2) + "\n")
    print("PASS FPGA BBO timing (cycles):", json.dumps(measurements))


if __name__ == "__main__":
    main()
