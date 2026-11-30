"""Write a small, synthetic Nasdaq lifecycle and recovery example."""

import argparse
import struct
from pathlib import Path


SESSION = b"NEXUSDEMO1"
STOCK = b"EXAMPLE "


def message(kind, sequence, body):
    header = struct.pack(">cHH", kind, 1, sequence) + (sequence * 1000).to_bytes(6, "big")
    return header + body


def add(sequence, order, side, qty, price, mpid=b""):
    body = struct.pack(">QcI8sI", order, side, qty, STOCK, price) + mpid
    return message(b"F" if mpid else b"A", sequence, body)


def packet(first, *messages):
    body = struct.pack(">10sQH", SESSION, first, len(messages))
    body += b"".join(struct.pack(">H", len(m)) + m for m in messages)
    return struct.pack(">I", len(body)) + body


def write_pcap(path, packets):
    # Classic nanosecond PCAP. The middle pair shares a timestamp to model a burst.
    times = (0, 50_000, 50_000, 200_000)
    ethernet = bytes.fromhex("01005e000005 020000000001 0800")
    with path.open("wb") as output:
        output.write(struct.pack("<IHHIIII", 0xa1b23c4d, 2, 4, 0, 0, 65535, 1))
        for identifier, (record, ns) in enumerate(zip(packets, times)):
            payload = record[4:]
            udp = struct.pack(">HHHH", 18001, 18000, 8 + len(payload), 0)
            ip = bytearray(struct.pack(">BBHHHBBH4s4s", 0x45, 0, 20 + len(udp) + len(payload),
                                       identifier, 0x4000, 64, 17, 0,
                                       bytes((192, 0, 2, 1)), bytes((239, 0, 0, 5))))
            total = sum(struct.unpack(">10H", ip))
            while total >> 16:
                total = (total & 0xffff) + (total >> 16)
            struct.pack_into(">H", ip, 10, total ^ 0xffff)
            frame = ethernet + ip + udp + payload
            output.write(struct.pack("<IIII", 0, ns, len(frame), len(frame)) + frame)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--pcap", action="store_true", help="also write the complete session as Ethernet PCAP")
    args = parser.parse_args()
    directory = args.directory
    directory.mkdir(parents=True, exist_ok=True)
    first = packet(1, add(1, 101, b"B", 10, 10000), add(2, 102, b"B", 15, 10000),
                   add(3, 103, b"B", 30, 9999), add(4, 201, b"S", 40, 10001, b"TEST"))
    missing = packet(5, message(b"E", 5, struct.pack(">QIQ", 101, 4, 1)),
                     message(b"C", 6, struct.pack(">QIQcI", 102, 2, 2, b"Y", 10002)),
                     message(b"X", 7, struct.pack(">QI", 201, 5)))
    following = packet(8, message(b"D", 8, struct.pack(">Q", 101)),
                       message(b"U", 9, struct.pack(">QQII", 102, 104, 12, 9998)))
    last = packet(10, message(b"E", 10, struct.pack(">QIQ", 201, 35, 3)),
                  add(11, 202, b"S", 7, 10003))
    captures = {
        "full": first + missing + following + last,
        "prefix": first + missing,
        "suffix": following + last,
        "gap": first + following + last,
        "repair": missing,
    }
    for name, capture in captures.items():
        (directory / (name + ".mold")).write_bytes(capture)
    if args.pcap:
        write_pcap(directory / "full.pcap", (first, missing, following, last))


if __name__ == "__main__":
    main()
