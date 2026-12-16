#!/usr/bin/env python3
"""Offline analysis for YumeDisk disk captures (.ydcap) and gateway pcaps.

The tool only reads bytes already written by rust-cli `debug capture` and by
tcpdump on the server.  It reconstructs the plaintext `zydn://` frame stream,
keeps `ReadAt (0x10)` / `WriteAt (0x11)` frames, and prints a macro summary so
the cache slowdown question can be answered from data instead of guesses.

Examples:
  python -I tools/analyze_yumedisk_io.py --disk-cap tmp/disk.ydcap
  python -I tools/analyze_yumedisk_io.py --pcap tmp/server.pcap
  python -I tools/analyze_yumedisk_io.py --pcap tmp/server.pcap --csv tmp/io.csv
"""

from __future__ import annotations

import argparse
import struct
import sys
from collections import Counter
from collections import defaultdict
from dataclasses import dataclass
from dataclasses import field
from pathlib import Path
from typing import Iterable

PROTO_VERSION = 5
PROTO_HEADER_SIZE = 24
OP_READ_AT = 0x10
OP_WRITE_AT = 0x11
OP_NAMES = {OP_READ_AT: "ReadAt", OP_WRITE_AT: "WriteAt"}

YDCAP_MAGIC = b"YDCAP1\x00\x00"
YDCAP_RECORD_MIN_SIZE = 72


# ---------------------------------------------------------------------------
# pcap reader (classic libpcap, Ethernet)
# ---------------------------------------------------------------------------


@dataclass
class TcpSegment:
    ts: float
    src: str
    sport: int
    dst: str
    dport: int
    seq: int
    payload: bytes


def read_pcap(path: Path) -> Iterable[TcpSegment]:
    data = path.read_bytes()
    if len(data) < 24:
        raise ValueError("pcap shorter than global header")
    magic = data[0:4]
    if magic == b"\xd4\xc3\xb2\xa1":
        endian = "<"
        ts_units_per_second = 1_000_000
    elif magic == b"\xa1\xb2\xc3\xd4":
        endian = ">"
        ts_units_per_second = 1_000_000
    elif magic == b"\x4d\x3c\xb2\xa1":
        endian = "<"  # nanosecond precision, same layout
        ts_units_per_second = 1_000_000_000
    elif magic == b"\xa1\xb2\x3c\x4d":
        endian = ">"
        ts_units_per_second = 1_000_000_000
    else:
        raise ValueError(f"unsupported pcap magic {magic.hex()}")
    linktype = struct.unpack_from(endian + "I", data, 20)[0]
    if linktype != 1:
        raise ValueError(f"unsupported pcap linktype {linktype}, only Ethernet is handled")

    offset = 24
    while offset + 16 <= len(data):
        ts_sec, ts_frac, incl_len, _orig_len = struct.unpack_from(endian + "IIII", data, offset)
        offset += 16
        frame = data[offset : offset + incl_len]
        offset += incl_len
        ts = ts_sec + ts_frac / ts_units_per_second
        segment = parse_ethernet_ipv4_tcp(frame)
        if segment is not None:
            segment.ts = ts
            yield segment


def parse_ethernet_ipv4_tcp(frame: bytes) -> TcpSegment | None:
    if len(frame) < 14:
        return None
    ethertype = struct.unpack_from("!H", frame, 12)[0]
    cursor = 14
    while ethertype == 0x8100:  # 802.1Q VLAN
        if len(frame) < cursor + 4:
            return None
        ethertype = struct.unpack_from("!H", frame, cursor + 2)[0]
        cursor += 4
    if ethertype != 0x0800:
        return None

    ip = frame[cursor:]
    if len(ip) < 20 or (ip[0] >> 4) != 4:
        return None
    ihl = (ip[0] & 0x0F) * 4
    if len(ip) < ihl or ip[9] != 6:  # TCP
        return None
    frag_field = struct.unpack_from("!H", ip, 6)[0]
    if frag_field & 0x1FFF:
        return None  # non-first fragment: no TCP header

    total_len = struct.unpack_from("!H", ip, 2)[0]
    total_len = min(total_len, len(ip))
    src = ".".join(str(byte) for byte in ip[12:16])
    dst = ".".join(str(byte) for byte in ip[16:20])

    tcp = ip[ihl:total_len]
    if len(tcp) < 20:
        return None
    sport, dport, seq = struct.unpack_from("!HHI", tcp, 0)
    data_offset = (tcp[12] >> 4) * 4
    if data_offset < 20 or len(tcp) < data_offset:
        return None
    return TcpSegment(
        ts=0.0,
        src=src,
        sport=sport,
        dst=dst,
        dport=dport,
        seq=seq,
        payload=tcp[data_offset:],
    )


# ---------------------------------------------------------------------------
# TCP stream reassembly
# ---------------------------------------------------------------------------


@dataclass
class ReassembledStream:
    payload: bytearray = field(default_factory=bytearray)
    spans: list[tuple[int, int, float]] = field(default_factory=list)  # stream offset, end, ts
    gaps: list[tuple[int, int]] = field(default_factory=list)

    def add_segments(self, segments: list[TcpSegment]) -> None:
        if not segments:
            return
        segments = sorted(segments, key=lambda item: item.seq)
        next_seq: int | None = None
        for segment in segments:
            if not segment.payload:
                continue
            if next_seq is None:
                next_seq = segment.seq
            if segment.seq > next_seq:
                self.gaps.append((next_seq, segment.seq))
                # Keep the byte stream aligned to sequence space.  The gap
                # bytes are never parsed as frames because parse_frames stops
                # at the first invalid header; keeping them makes offsets
                # comparable with segment timestamps.
                self.payload.extend(b"\x00" * (segment.seq - next_seq))
                next_seq = segment.seq
            overlap = next_seq - segment.seq
            if overlap >= len(segment.payload):
                continue
            chunk = segment.payload[overlap:]
            begin = len(self.payload)
            self.payload.extend(chunk)
            self.spans.append((begin, begin + len(chunk), segment.ts))
            next_seq += len(chunk)

    def time_at(self, offset: int) -> float:
        best = 0.0
        for begin, end, ts in self.spans:
            if begin <= offset < end:
                return ts
            if begin > offset:
                break
            best = ts
        return best


def split_streams(
    segments: Iterable[TcpSegment], server_port: int
) -> dict[tuple, dict[str, ReassembledStream]]:
    grouped: dict[tuple, dict[str, list[TcpSegment]]] = defaultdict(lambda: defaultdict(list))
    for segment in segments:
        endpoints = tuple(
            sorted(((segment.src, segment.sport), (segment.dst, segment.dport)))
        )
        if segment.dport == server_port:
            direction = "C->S"
        elif segment.sport == server_port:
            direction = "S->C"
        elif segment.dport < segment.sport:
            direction = "C->S"
        else:
            direction = "S->C"
        grouped[endpoints][direction].append(segment)

    streams: dict[tuple, dict[str, ReassembledStream]] = {}
    for endpoints, directions in grouped.items():
        streams[endpoints] = {}
        for direction, items in directions.items():
            stream = ReassembledStream()
            stream.add_segments(items)
            streams[endpoints][direction] = stream
    return streams


# ---------------------------------------------------------------------------
# Protocol frame parsing
# ---------------------------------------------------------------------------


@dataclass
class IoFrame:
    ts: float
    connection: tuple
    direction: str
    opcode: int
    flags: int
    status: int
    request_id: int
    session_id: int
    offset: int | None
    length: int | None
    frame_bytes: int
    body_bytes: int
    compress: int | None


def parse_frames(
    stream: ReassembledStream, connection: tuple, direction: str
) -> Iterable[IoFrame]:
    data = bytes(stream.payload)
    cursor = 0
    # Every connection starts with the fixed 12-byte YDHL hello exchange
    # before the length-prefixed YumeDisk protocol frames.  Skip it so the
    # first protocol frame is not mistaken for an unknown stream.
    if data[cursor : cursor + 4] == b"YDHL" and len(data) >= cursor + 12:
        body_len = struct.unpack_from("!I", data, cursor + 8)[0]
        cursor += 12 + body_len
    # The length prefix is a 4-byte field.  Requiring four remaining bytes
    # keeps a truncated record tail (1-3 bytes) from raising struct.error and
    # aborting analysis of the complete frames already collected.
    while cursor + 4 <= len(data):
        frame_len = struct.unpack_from("!I", data, cursor)[0] + 1
        begin = cursor + 4
        end = begin + frame_len
        if end > len(data):
            break
        payload = data[begin:end]
        cursor = end
        if len(payload) < PROTO_HEADER_SIZE:
            continue
        if payload[0] != PROTO_VERSION or payload[1] != PROTO_HEADER_SIZE:
            # TLS or a non-YumeDisk stream: stop instead of emitting noise.
            break
        opcode = payload[2]
        if opcode not in OP_NAMES:
            continue
        flags = payload[3]
        status = struct.unpack_from("!H", payload, 4)[0]
        request_id = struct.unpack_from("!Q", payload, 8)[0]
        session_id = struct.unpack_from("!Q", payload, 16)[0]
        body = payload[PROTO_HEADER_SIZE:]
        offset = None
        length = None
        compress = None
        if flags == 0 and len(body) >= 12:
            offset = struct.unpack_from("!Q", body, 0)[0]
            length = struct.unpack_from("!I", body, 8)[0]
            if opcode == OP_WRITE_AT and len(body) >= 13:
                compress = body[12]
        elif flags == 1 and opcode == OP_READ_AT and body:
            compress = body[0]
        yield IoFrame(
            ts=stream.time_at(begin),
            connection=connection,
            direction=direction,
            opcode=opcode,
            flags=flags,
            status=status,
            request_id=request_id,
            session_id=session_id,
            offset=offset,
            length=length,
            frame_bytes=frame_len,
            body_bytes=len(body),
            compress=compress,
        )


def analyze_pcap(
    path: Path, csv_path: Path | None, rmw_window: float, server_port: int
) -> None:
    all_segments: list[TcpSegment] = []
    for segment in read_pcap(path):
        if segment.payload:
            all_segments.append(segment)
    if not all_segments:
        print("pcap: no TCP payload found")
        return

    streams = split_streams(all_segments, server_port)
    frames: list[IoFrame] = []
    for endpoints, directions in streams.items():
        for direction, stream in directions.items():
            if stream.gaps:
                total_gap = sum(end - begin for begin, end in stream.gaps)
                print(
                    f"pcap: stream {endpoints[0][0]}:{endpoints[0][1]} -> "
                    f"{endpoints[1][0]}:{endpoints[1][1]} {direction} has "
                    f"{len(stream.gaps)} gap(s), {total_gap} bytes"
                )
            frames.extend(parse_frames(stream, endpoints, direction))

    frames.sort(key=lambda item: item.ts)
    io_frames = [frame for frame in frames if frame.opcode in OP_NAMES]
    if not io_frames:
        print("pcap: no ReadAt/WriteAt frames found (encrypted zydns or wrong port?)")
        return

    print(f"pcap: {len(io_frames)} IO frames")
    print(f"pcap: time span {io_frames[0].ts:.6f} .. {io_frames[-1].ts:.6f}")

    totals: dict[tuple[str, str, int], list[int]] = defaultdict(lambda: [0, 0, 0, 0])
    for frame in io_frames:
        key = (frame.direction, "request" if frame.flags == 0 else "response", frame.opcode)
        entry = totals[key]
        entry[0] += 1
        entry[1] += frame.length or 0
        entry[2] += frame.frame_bytes
        entry[3] += frame.body_bytes
    print("pcap: direction, role, op, frames, logical_bytes, frame_bytes, body_bytes")
    for key in sorted(totals):
        direction, role, opcode = key
        count, logical, frame_bytes, body_bytes = totals[key]
        print(
            f"  {direction:4s} {role:8s} {OP_NAMES[opcode]:7s} "
            f"frames={count:6d} logical={logical:10d} "
            f"frame_bytes={frame_bytes:10d} body_bytes={body_bytes:10d}"
        )

    write_lengths = Counter(
        frame.length or 0 for frame in io_frames if frame.flags == 0 and frame.opcode == OP_WRITE_AT
    )
    read_lengths = Counter(
        frame.length or 0 for frame in io_frames if frame.flags == 0 and frame.opcode == OP_READ_AT
    )
    print("pcap: top request lengths (length, count)")
    print(f"  write: {write_lengths.most_common(10)}")
    print(f"  read : {read_lengths.most_common(10)}")

    aligned_writes = sum(
        count
        for length, count in write_lengths.items()
        if length and length % 32768 == 0
    )
    aligned_write_bytes = sum(
        length * count
        for length, count in write_lengths.items()
        if length and length % 32768 == 0
    )
    print(
        f"pcap: 32KiB-multiple write requests={aligned_writes}, "
        f"logical_bytes={aligned_write_bytes}"
    )

    rmw_count = 0
    rmw_bytes = 0
    recent_reads: dict[tuple[int, int], list[tuple[int, int, float]]] = defaultdict(list)
    for frame in io_frames:
        if frame.flags != 0 or frame.offset is None or frame.length is None:
            continue
        key = (frame.connection, frame.session_id)
        if frame.opcode == OP_READ_AT:
            recent_reads[key].append((frame.offset, frame.offset + frame.length, frame.ts))
            continue
        begin = frame.offset
        end = frame.offset + frame.length
        hit = False
        for read_begin, read_end, read_ts in recent_reads[key]:
            if frame.ts - read_ts <= rmw_window and begin < read_end and end > read_begin:
                hit = True
                break
        if hit:
            rmw_count += 1
            rmw_bytes += frame.length
    print(
        f"pcap: writes overlapping a ReadAt within {rmw_window:g}s "
        f"(RMW candidates)={rmw_count}, logical_bytes={rmw_bytes}"
    )

    compressed = Counter(
        frame.compress for frame in io_frames if frame.compress is not None
    )
    if compressed:
        print(f"pcap: compression markers={compressed.most_common()}")

    if csv_path is not None:
        with csv_path.open("w", encoding="utf-8", newline="") as handle:
            handle.write(
                "frame_time_epoch,direction,role,opcode,offset,length,"
                "wire_bytes,tcp_payload_bytes,request_id,session_id,status,compress\n"
            )
            for frame in io_frames:
                handle.write(
                    f"{frame.ts:.6f},{frame.direction},"
                    f"{'request' if frame.flags == 0 else 'response'},"
                    f"{OP_NAMES[frame.opcode]},"
                    f"{'' if frame.offset is None else frame.offset},"
                    f"{'' if frame.length is None else frame.length},"
                    f"{frame.frame_bytes},{frame.body_bytes},"
                    f"{frame.request_id},{frame.session_id},{frame.status},"
                    f"{'' if frame.compress is None else frame.compress}\n"
                )
        print(f"pcap: csv written to {csv_path}")


# ---------------------------------------------------------------------------
# Disk capture (.ydcap)
# ---------------------------------------------------------------------------


@dataclass
class DiskRecord:
    seq: int
    start_unix_ns: int
    end_unix_ns: int
    start_mono_ns: int
    duration_ns: int
    offset: int
    device_id: int
    op: int
    path: int
    status: int
    length: int
    payload: bytes


def read_ydcap(path: Path) -> tuple[list[DiskRecord], int, int]:
    data = path.read_bytes()
    if len(data) < 24 or data[0:8] != YDCAP_MAGIC:
        raise ValueError("not a .ydcap file: bad magic")
    version, header_size, record_size, _flags = struct.unpack_from("<IIII", data, 8)
    if version != 1:
        raise ValueError(f"unsupported .ydcap version {version}")
    records: list[DiskRecord] = []
    cursor = header_size
    while cursor + record_size <= len(data):
        (
            seq,
            start_unix_ns,
            end_unix_ns,
            start_mono_ns,
            duration_ns,
            offset,
            device_id,
        ) = struct.unpack_from("<QQQQQQI", data, cursor)
        op = data[cursor + 52]
        path_id = data[cursor + 53]
        status = struct.unpack_from("<i", data, cursor + 56)[0]
        length = struct.unpack_from("<I", data, cursor + 60)[0]
        payload_len = struct.unpack_from("<I", data, cursor + 64)[0]
        body_begin = cursor + record_size
        body_end = body_begin + payload_len
        if body_end > len(data):
            break
        records.append(
            DiskRecord(
                seq=seq,
                start_unix_ns=start_unix_ns,
                end_unix_ns=end_unix_ns,
                start_mono_ns=start_mono_ns,
                duration_ns=duration_ns,
                offset=offset,
                device_id=device_id,
                op=op,
                path=path_id,
                status=status,
                length=length,
                payload=data[body_begin:body_end],
            )
        )
        cursor = body_end
    return records, version, record_size


def percentile(values: list[int], fraction: float) -> int:
    if not values:
        return 0
    ordered = sorted(values)
    index = min(len(ordered) - 1, max(0, int(round(fraction * (len(ordered) - 1)))))
    return ordered[index]


def analyze_disk_capture(path: Path, csv_path: Path | None) -> None:
    records, version, record_size = read_ydcap(path)
    print(f"ydcap: version={version} record_size={record_size} records={len(records)}")
    if not records:
        return

    start = min(record.start_unix_ns for record in records)
    end = max(record.end_unix_ns for record in records)
    print(
        f"ydcap: wall span {(end - start) / 1e6:.3f} ms, "
        f"mono span {(max(r.start_mono_ns for r in records) - min(r.start_mono_ns for r in records)) / 1e6:.3f} ms"
    )

    by_op_path: dict[tuple[int, int], list[DiskRecord]] = defaultdict(list)
    for record in records:
        by_op_path[(record.op, record.path)].append(record)
    print("ydcap: op, path, count, logical_bytes, payload_bytes, total_ms, p50_ms, p95_ms, max_ms")
    for key in sorted(by_op_path):
        op, path_id = key
        group = by_op_path[key]
        durations = [record.duration_ns for record in group]
        total_ms = sum(durations) / 1e6
        print(
            f"  op={'read' if op == 1 else 'write'}, path={'cached' if path_id else 'direct'}, "
            f"count={len(group)}, logical={sum(r.length for r in group)}, "
            f"payload={sum(len(r.payload) for r in group)}, total_ms={total_ms:.3f}, "
            f"p50_ms={percentile(durations, 0.50) / 1e6:.3f}, "
            f"p95_ms={percentile(durations, 0.95) / 1e6:.3f}, "
            f"max_ms={max(durations) / 1e6:.3f}"
        )

    write_lengths = Counter(record.length for record in records if record.op == 2)
    read_lengths = Counter(record.length for record in records if record.op == 1)
    print(f"ydcap: top write lengths {write_lengths.most_common(10)}")
    print(f"ydcap: top read lengths {read_lengths.most_common(10)}")

    failed = [record for record in records if record.status != 0]
    if failed:
        print(f"ydcap: failed requests={len(failed)} first_seq={failed[0].seq}")

    if csv_path is not None:
        with csv_path.open("w", encoding="utf-8", newline="") as handle:
            handle.write(
                "seq,start_unix_ns,end_unix_ns,duration_ns,offset,device_id,"
                "op,path,status,length,payload_len\n"
            )
            for record in records:
                handle.write(
                    f"{record.seq},{record.start_unix_ns},{record.end_unix_ns},"
                    f"{record.duration_ns},{record.offset},{record.device_id},"
                    f"{record.op},{record.path},{record.status},{record.length},"
                    f"{len(record.payload)}\n"
                )
        print(f"ydcap: csv written to {csv_path}")


# ---------------------------------------------------------------------------


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--disk-cap", type=Path, help="rust-cli .ydcap file")
    parser.add_argument("--pcap", type=Path, help="server-side tcpdump pcap file")
    parser.add_argument("--csv", type=Path, help="write per-record CSV here")
    parser.add_argument(
        "--rmw-window",
        type=float,
        default=10.0,
        help="seconds to look back for a ReadAt covering a WriteAt (default 10)",
    )
    parser.add_argument(
        "--server-port",
        type=int,
        default=9736,
        help="gateway client port used to label C->S / S->C (default 9736)",
    )
    args = parser.parse_args(argv)

    if not args.disk_cap and not args.pcap:
        parser.error("give --disk-cap and/or --pcap")
    if args.csv is not None and args.disk_cap and args.pcap:
        parser.error("--csv can only be used with one input at a time")

    if args.disk_cap:
        analyze_disk_capture(args.disk_cap, args.csv)
    if args.pcap:
        analyze_pcap(args.pcap, args.csv, args.rmw_window, args.server_port)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
