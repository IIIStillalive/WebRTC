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
    parser.add_argument("--rtcp-sr-port", type=int, default=0)
    parser.add_argument("--sync-start-ms", type=int)
    args = parser.parse_args()
    if not 1 <= args.port <= 65535 or args.packets <= 0:
        parser.error("use a valid UDP port and a positive packet count")
    if not 0 <= args.ssrc <= 0xFFFFFFFF or not 0 <= args.timestamp_start <= 0xFFFFFFFF:
        parser.error("SSRC and RTP timestamp must be unsigned 32-bit integers")
    if not 0 <= args.seq_start <= 0xFFFF:
        parser.error("sequence start must be an unsigned 16-bit integer")
    if not 0 <= args.rtcp_sr_port <= 65535 or args.rtcp_sr_port == args.port:
        parser.error("RTCP must use a UDP port other than the RTP port")
    if args.sync_start_ms is not None:
        now_ms = time.time_ns() // 1_000_000
        if not args.rtcp_sr_port or not now_ms <= args.sync_start_ms <= now_ms + 60_000:
            parser.error("sync start requires RTCP and a Unix millisecond time in the next minute")

    samples_per_packet = 160
    payload = bytes(
        encode_mulaw(round(4096 * math.sin(math.tau * sample / 20)))
        for sample in range(samples_per_packet)
    )
    silence = bytes([0xFF]) * samples_per_packet
    target = (socket.gethostbyname(args.host), args.port)
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sender:
        start_ns = time.monotonic_ns()
        if args.sync_start_ms is not None:
            start_ns += args.sync_start_ms * 1_000_000 - time.time_ns()
        for index in range(args.packets):
            due_ns = start_ns + index * 20_000_000
            time.sleep(max(0, due_ns - time.monotonic_ns()) / 1_000_000_000)
            sequence = (args.seq_start + index) & 0xFFFF
            timestamp = (args.timestamp_start + index * samples_per_packet) & 0xFFFFFFFF
            header = struct.pack("!BBHII", 0x80, 0x80 if index == 0 else 0,
                                 sequence, timestamp, args.ssrc)
            playing_tone = args.sync_start_ms is None or index % 50 < 5
            sender.sendto(header + (payload if playing_tone else silence), target)
            if args.rtcp_sr_port and index % 50 == 0:
                wall_ns = time.time_ns()
                elapsed_ns = max(0, time.monotonic_ns() - start_ns)
                report_timestamp = (args.timestamp_start + elapsed_ns * 8000 // 1_000_000_000) & 0xFFFFFFFF
                seconds, fraction_ns = divmod(wall_ns, 1_000_000_000)
                report = struct.pack("!BBHIIIIII", 0x80, 200, 6, args.ssrc,
                                     (seconds + 2208988800) & 0xFFFFFFFF,
                                     (fraction_ns << 32) // 1_000_000_000, report_timestamp,
                                     index + 1, (index + 1) * samples_per_packet)
                cname = b"av-sync-demo" if args.sync_start_ms is not None else b"rtp-pcmu-sender"
                chunk = struct.pack("!IBB", args.ssrc, 1, len(cname)) + cname + b"\0"
                chunk += bytes(-len(chunk) % 4)
                sdes = struct.pack("!BBH", 0x81, 202, len(chunk) // 4) + chunk
                sender.sendto(report + sdes, (target[0], args.rtcp_sr_port))
                if args.sync_start_ms is not None:
                    print(f"[sync-marker] audio tone rtp_ts={timestamp}")
    print(f"PCMU packets={args.packets} samples={args.packets * samples_per_packet} ssrc={args.ssrc}")


if __name__ == "__main__":
    main()
