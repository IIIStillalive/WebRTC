"""Send a quiet 400 Hz test tone as paced PCMU/8000 mono RTP."""

import argparse
import math
import socket
import struct
import time


def encode_mulaw(sample: int) -> int:
    magnitude = min(abs(sample), 32635) + 132
    exponent = magnitude.bit_length() - 8
    mantissa = (magnitude >> (exponent + 3)) & 15
    sign = 0x80 if sample < 0 else 0
    return (~(sign | (exponent << 4) | mantissa)) & 0xFF


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("host")
    parser.add_argument("port", type=int)
    parser.add_argument("--ssrc", type=int, default=7001)
    parser.add_argument("--packets", type=int, default=200)
    parser.add_argument("--seq-start", type=int, default=0)
    parser.add_argument("--timestamp-start", type=int, default=0)
    args = parser.parse_args()
    if not 1 <= args.port <= 65535 or args.packets <= 0:
        parser.error("use a valid UDP port and a positive packet count")
    if not 0 <= args.ssrc <= 0xFFFFFFFF or not 0 <= args.timestamp_start <= 0xFFFFFFFF:
        parser.error("SSRC and RTP timestamp must be unsigned 32-bit integers")
    if not 0 <= args.seq_start <= 0xFFFF:
        parser.error("sequence start must be an unsigned 16-bit integer")

    samples_per_packet = 160
    payload = bytes(
        encode_mulaw(round(4096 * math.sin(math.tau * sample / 20)))
        for sample in range(samples_per_packet)
    )
    target = (socket.gethostbyname(args.host), args.port)
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sender:
        start = time.monotonic()
        for index in range(args.packets):
            due = start + index * 0.020
            time.sleep(max(0, due - time.monotonic()))
            sequence = (args.seq_start + index) & 0xFFFF
            timestamp = (args.timestamp_start + index * samples_per_packet) & 0xFFFFFFFF
            header = struct.pack("!BBHII", 0x80, 0x80 if index == 0 else 0,
                                 sequence, timestamp, args.ssrc)
            sender.sendto(header + payload, target)
    print(f"PCMU packets={args.packets} samples={args.packets * samples_per_packet} ssrc={args.ssrc}")


if __name__ == "__main__":
    main()
