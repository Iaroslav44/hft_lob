#!/usr/bin/env python3
"""Compare actual RTL records and packet completions with one host capture replay."""

import argparse
import hashlib
import json
import struct
import subprocess
import tempfile
from pathlib import Path

from run_tests import compiler_arguments, resolve_tool

ROOT = Path(__file__).resolve().parents[2]
SESSION = b"ABCDEFGHIJ"
INITIAL_SEQUENCE = 100
MAX_PACKET_BYTES = 2048
SOURCES = ["market_data/moldudp64_packet_buffer.sv", "market_data/itch_a_normalizer.sv",
           "mold_session_gate.sv", "nexus_mold_ingress.sv"]


def fixture_bytes(lifecycle=False, overlap=False):
    def add(order_id, price, quantity, buy=True):
        return (b"A" + struct.pack(">HH", 1, 0) + (order_id * 100).to_bytes(6, "big") +
                order_id.to_bytes(8, "big") + (b"B" if buy else b"S") +
                quantity.to_bytes(4, "big") + b"TEST    " + price.to_bytes(4, "big"))

    def packet(sequence, messages):
        return (SESSION + sequence.to_bytes(8, "big") + len(messages).to_bytes(2, "big") +
                b"".join(len(message).to_bytes(2, "big") + message for message in messages))

    # A real ITCH System Event is administrative and does not mutate the book.
    administrative = b"S" + bytes(10) + b"O"
    last = packet(108, [add(4, 104, 9, False), add(5, 99, 7)])
    packets = [packet(100, [add(1, 100, 10), administrative, b"", add(2, 103, 12, False)]),
               packet(104, [add(3, 100, 5), administrative]),
               packet(106, [administrative, b""]), packet(108, []), last, last,
               packet(110, [administrative]), packet(111, [add(6, 98, 1)])]
    if lifecycle:
        def event(kind, body):
            return kind + struct.pack(">HH", 1, 0) + bytes.fromhex("aabbccddeeff") + body

        attributed = b"F" + add(7, 103, 17, False)[1:] + b"TEST"
        execute = event(b"E", struct.pack(">QIQ", 1, 4, 123))
        priced = event(b"C", struct.pack(">QIQcI", 7, 5, 321, b"N", 104))
        replace = event(b"U", struct.pack(">QQII", 7, 1234567890123, 8, 103))
        cancel = event(b"X", struct.pack(">QI", 1234567890123, 3))
        delete = event(b"D", struct.pack(">Q", 2))
        packets.extend([packet(112, [attributed, execute]), packet(114, [priced, replace]),
                        packet(115, [replace, cancel, delete]) if overlap else packet(116, [cancel, delete])])
        # More Deletes fit in a packet than 32-byte and 40-byte output slots
        # estimated from the input byte count; fill a bank to its true limit.
        for base in (1000, 1048):
            packets.append(packet(118 + base - 1000, [add(j, 100, 1) for j in range(base, base + 48)]))
        packets.append(packet(214, [event(b"D", struct.pack(">Q", j)) for j in range(1000, 1096)]))
        packets.append(packet(310, [add(0, 99, 10, False), event(b"E", struct.pack(">QIQ", 0, 4, 178))]))
        packets.append(packet(312, [event(b"X", struct.pack(">QI", 0, 6))]))
        def second_locate(msg):
            return msg[:1] + struct.pack(">H", 2) + msg[3:]

        packets.append(packet(313, [add(8, 99, 9), second_locate(add(8, 25100, 6)),
                                    second_locate(event(b"E", struct.pack(">QIQ", 8, 2, 87)))]))
        packets.append(packet(316, [event(b"D", struct.pack(">Q", 8)),
                                    second_locate(event(b"U", struct.pack(">QQII", 8, 9, 7, 25200)))]))
    return b"".join(len(packet).to_bytes(4, "big") + packet for packet in packets)


def validate_capture(data):
    offset = packets = 0
    while offset < len(data):
        if len(data) - offset < 4:
            raise ValueError("Truncated capture length")
        size = int.from_bytes(data[offset:offset + 4], "big")
        offset += 4
        if size > MAX_PACKET_BYTES:
            raise ValueError(f"Capture packet exceeds the RTL limit of {MAX_PACKET_BYTES} bytes")
        if size < 20 or size > len(data) - offset:
            raise ValueError("Invalid or truncated capture payload")
        offset += size
        packets += 1
    if not packets:
        raise ValueError("Capture must contain at least one packet")
    return packets


def read_batches(path, record_bytes):
    data = path.read_bytes()
    offset = 0
    records, completions = [], []
    while offset < len(data):
        if len(data) - offset < 32:
            raise ValueError("Truncated RTL completion")
        descriptor = data[offset:offset + 32]
        offset += 32
        count = int.from_bytes(descriptor[12:16], "little")
        if count > (len(data) - offset) // record_bytes:
            raise ValueError("RTL completion precedes missing record bytes")
        completions.append(descriptor.hex())
        for _ in range(count):
            records.append(data[offset:offset + record_bytes].hex())
            offset += record_bytes
    return {"records": records, "completions": completions}


def run(command, log, timeout=60, *, expected_error=None):
    result = subprocess.run([str(part) for part in command], cwd=ROOT, capture_output=True,
                            text=True, timeout=timeout, check=False)
    log.write_text(result.stdout + result.stderr, encoding="utf-8")
    if expected_error is not None:
        if not result.returncode or expected_error not in result.stdout + result.stderr:
            raise AssertionError(f"Expected failure '{expected_error}'; see {log}")
    elif result.returncode:
        raise RuntimeError(f"Command failed ({result.returncode}); see {log}\n" +
                           (result.stdout + result.stderr)[-4000:])
    return result.stdout


def simulation_args(capture, batches, session, first, reference):
    return [f"+CAPTURE={capture}", f"+OUTPUT={batches}", f"+SESSION={session.hex()}",
            f"+SEQUENCE={first:016x}", f"+FINAL_SEQUENCE={reference['next_sequence']:016x}",
            f"+FINAL_ENDED={int(reference['ended'])}"]


def check_malformed_lifecycle(simulator, output):
    good_add = b"A" + bytes(10) + struct.pack(">QcI8sI", 1, b"B", 10, b"TEST    ", 100)
    cases = {
        "side": b"F" + good_add[1:19] + b"Z" + good_add[20:] + b"MM01",
        "quantity": b"X" + bytes(10) + struct.pack(">QI", 1, 0),
        "printable": b"C" + bytes(10) + struct.pack(">QIQcI", 1, 6, 99, b"?", 101),
    }
    with tempfile.TemporaryDirectory(dir=output) as directory:
        for name, bad in cases.items():
            capture = Path(directory) / "invalid.mold"
            batches = Path(directory) / "batches.bin"
            header = SESSION + struct.pack(">QH", INITIAL_SEQUENCE, 2)
            frame = header + b"".join(len(msg).to_bytes(2, "big") + msg for msg in (good_add, bad))
            capture.write_bytes(len(frame).to_bytes(4, "big") + frame)
            state = {"next_sequence": INITIAL_SEQUENCE, "ended": False}
            log = run([*simulator, *simulation_args(capture, batches, SESSION, INITIAL_SEQUENCE, state),
                       "+MALFORMED_EXPECT"], output / f"malformed-{name}.log")
            if "CAPTURE_PASS" not in log or batches.read_bytes():
                raise AssertionError(f"Malformed {name} exposed events from a rejected packet")


def verify_command(reference_command, batches, version):
    command = [*reference_command, "--verify-events", batches]
    if version == 2:
        command.extend(["--freshness", str(batches) + ".freshness"])
    return command


def check_session_boundaries(reference, simulator, output, scratch, redundant, version):
    # These streams can end with no records. Only the reference checkpoint and
    # the gate status distinguish a retired session from an unexpected fault.
    capture = scratch / "capture.bin"
    batches = scratch / "batches.bin"

    def write_packets(*packets):
        capture.write_bytes(b"".join(len(p).to_bytes(4, "big") + p for p in packets))

    last = (1 << 64) - 1
    eos = SESSION + struct.pack(">QH", last, 65535)
    write_packets(SESSION + struct.pack(">QH", last, 0), eos, eos)
    ref_cmd = [reference, capture, SESSION.hex(), str(last), "--event-version", str(version)]
    state = json.loads(run(ref_cmd, output / "terminal-reference.log"))
    if not state["ended"] or state["next_sequence"] != last:
        raise AssertionError("Repeated end marker changed the terminal checkpoint")
    run([*simulator, *simulation_args(capture, batches, SESSION, last, state)],
        output / "terminal-simulation.log")
    run(verify_command(ref_cmd, batches, version), output / "terminal-host.log")
    old_heartbeat = SESSION + struct.pack(">QH", last - 1, 0)
    write_packets(eos, old_heartbeat)
    run(ref_cmd, output / "post-end-reference.log", expected_error="Packet received after end of session")
    write_packets(SESSION + struct.pack(">QH", last - 1, 65535))
    run(ref_cmd, output / "stale-end-reference.log", expected_error="End-of-session sequence differs")

    # Bypass the CLI extent check once. All messages precede the checkpoint:
    # both paths emit zero records, but the RTL packet buffer reports a fault.
    event = b"S" + bytes(10) + b"O"
    element = len(event).to_bytes(2, "big") + event
    count = (MAX_PACKET_BYTES - 20) // len(element) + 1
    write_packets(SESSION + struct.pack(">QH", 1, count) + element * count)
    first = count + 1
    state = json.loads(run([reference, capture, SESSION.hex(), str(first), "--event-version", str(version)],
                           output / "oversize-reference.log"))
    if state["records"] or state["completions"] or state["ended"] or state["next_sequence"] != first:
        raise AssertionError("An old data packet changed the reference checkpoint")
    # A/B can discard a damaged copy whose entire declared range has retired.
    run([*simulator, *simulation_args(capture, batches, SESSION, first, state)],
        output / "oversize-simulation.log", expected_error=None if redundant else "Final session state differs")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--reference", required=True, type=Path)
    parser.add_argument("--build-dir", required=True, type=Path)
    parser.add_argument("--capture", type=Path)
    frontend = parser.add_mutually_exclusive_group()
    frontend.add_argument("--streaming", action="store_true", help="test the two-bank streaming decoder")
    frontend.add_argument("--redundant", action="store_true", help="inject a damaged copy before each data packet on A/B")
    parser.add_argument("--lifecycle", action="store_true", help="use event ABI v2 for A/F/E/C/X/D/U")
    parser.add_argument("--session", default=SESSION.hex())
    parser.add_argument("--sequence", type=int, default=INITIAL_SEQUENCE)
    parser.add_argument("--locate", type=int, default=1)
    parser.add_argument("--also-locate", type=int, action="append", default=[],
                        help="subscribe a second or subsequent lifecycle book")
    parser.add_argument("--base-price", type=int, default=0)
    parser.add_argument("--capacity", type=int, default=4096)
    parser.add_argument("--check-boundaries", action="store_true",
                        help="also verify end-of-session and oversized duplicate regressions")
    args = parser.parse_args()
    if args.lifecycle and not (args.streaming or args.redundant):
        parser.error("Lifecycle records require streaming or redundant ingress")
    version = 2 if args.lifecycle else 1
    record_bytes = 40 if args.lifecycle else 32
    session = bytes.fromhex(args.session)
    if len(session) != 10 or not 1 <= args.sequence < (1 << 64):
        parser.error("Session must be 10 bytes and sequence a positive 64-bit integer")
    if args.capture is None and (session != SESSION or args.sequence != INITIAL_SEQUENCE):
        parser.error("The built-in fixture has a fixed session and initial sequence")
    output = args.build_dir.resolve()
    output.mkdir(parents=True, exist_ok=True)
    data = args.capture.read_bytes() if args.capture else fixture_bytes(args.lifecycle, args.redundant)
    packet_count = validate_capture(data)
    capture = output / "capture.bin"
    capture.write_bytes(data)
    digest = hashlib.sha256(data).hexdigest()
    reference = args.reference.resolve()
    reference_command = [reference, capture, session.hex(), str(args.sequence),
                         "--locate", str(args.locate), "--base-price", str(args.base_price),
                         "--capacity", str(args.capacity), "--event-version", str(version)]
    additional = list(args.also_locate)
    if args.lifecycle and args.capture is None:
        additional.extend(locate for locate in (1, 2) if locate != args.locate and locate not in additional)
    for locate in additional:
        reference_command.extend(["--also-locate", str(locate)])
    trace = json.loads(run(reference_command, output / "reference.log"))
    expected = {name: trace[name] for name in ("records", "completions")}
    for name, values in expected.items():
        size = record_bytes if name == "records" else 32
        if not isinstance(values, list) or any(not isinstance(value, str) or
                len(value) != 2 * size or len(bytes.fromhex(value)) != size for value in values):
            raise ValueError("Host reference returned an invalid record array")

    iverilog = resolve_tool("IVERILOG", "iverilog", ROOT / ".tools/iverilog/usr/bin/iverilog")
    vvp = resolve_tool("VVP", "vvp", ROOT / ".tools/iverilog/usr/bin/vvp")
    rtl = [ROOT / "src/nexus/fpga" / source for source in SOURCES]
    if args.streaming or args.redundant:
        rtl.append(ROOT / "src/nexus/fpga/nexus_streaming_mold_ingress.sv")
    if args.redundant:
        rtl.append(ROOT / "src/nexus/fpga/nexus_ab_mold_ingress.sv")
    bench = ROOT / "tests/rtl/differential/capture_driver.sv"
    executable = output / "capture.vvp"
    run([iverilog, *compiler_arguments(iverilog), "-g2012", "-s", "capture_driver",
         f"-Pcapture_driver.EVENT_VERSION={version}",
         f"-Pcapture_driver.STREAMING={int(args.streaming)}",
         f"-Pcapture_driver.REDUNDANT={int(args.redundant)}",
         f"-Pcapture_driver.MAX_PACKET_BYTES={MAX_PACKET_BYTES}",
         "-o", executable, *rtl, bench], output / "compile.log")
    simulator = [vvp, executable]
    batch_file = output / "rtl-batches.bin"
    batch_file.unlink(missing_ok=True)
    simulation = run([*simulator, *simulation_args(capture, batch_file, session, args.sequence, trace)],
                     output / "simulation.log")
    if "CAPTURE_PASS " not in simulation:
        raise RuntimeError("Simulation did not reach its completion marker")
    observed = read_batches(batch_file, record_bytes)
    (output / "rtl-results.json").write_text(json.dumps(observed, indent=2) + "\n", encoding="utf-8")
    if capture.read_bytes() != data:
        raise RuntimeError("Capture changed during the differential comparison")
    # This path sends actual RTL output through the production host batch consumer
    # and compares the resulting FIFO/BBO state with the original wire capture.
    run(verify_command(reference_command, batch_file, version), output / "host-consumer.log")
    if observed != expected:
        for name in ("completions", "records"):
            for index in range(max(len(observed[name]), len(expected[name]))):
                actual = observed[name][index] if index < len(observed[name]) else None
                wanted = expected[name][index] if index < len(expected[name]) else None
                if actual != wanted:
                    raise AssertionError(f"RTL/host {name} diverge at index {index}; inspect {output}")
    recovery_verified = False
    if args.capture is None:
        recovery_file = output / "rtl-recovery-batches.bin"
        recovery_file.unlink(missing_ok=True)
        recovery = run([*simulator, *simulation_args(capture, recovery_file, session, args.sequence, trace),
                        "+DROP_PACKET=1"],
                       output / "recovery-simulation.log")
        if "CAPTURE_PASS " not in recovery or "RECOVERY_PASS:" not in recovery:
            raise RuntimeError("Gap/rearm simulation did not reach both completion markers")
        run(verify_command(reference_command, recovery_file, version), output / "recovery-host-consumer.log")
        if read_batches(recovery_file, record_bytes) != expected:
            raise AssertionError("Retransmission after checkpoint rearm changed committed output")
        recovery_verified = True
    if args.check_boundaries:
        with tempfile.TemporaryDirectory(dir=output) as directory:
            check_session_boundaries(reference, simulator, output, Path(directory), args.redundant, version)
    if args.lifecycle and args.capture is None:
        check_malformed_lifecycle(simulator, output)
    report = {"event_version": version, "capture_sha256": digest, "packets": packet_count,
              "records": len(observed["records"]), "completions": len(observed["completions"]),
              "next_sequence": trace["next_sequence"], "ended": trace["ended"],
              "source_sha256": {str(path.relative_to(ROOT)): hashlib.sha256(path.read_bytes()).hexdigest()
                                for path in [*rtl, bench]}, "host_consumer_verified": True,
              "loss_rearm_verified": recovery_verified}
    (output / "report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(f"FPGA capture comparison passed: {packet_count} packets, "
          f"{report['records']} records, {report['completions']} completions; host book verified, "
          f"loss/rearm verified={recovery_verified}")


if __name__ == "__main__":
    main()
