#!/usr/bin/env python3
"""
Remove heartbeat-only packets from a pcapng capture.

This script is designed for `pktmon etl2pcap` output. It preserves every
pcapng block verbatim except packet blocks whose TCP payload bytes belong
entirely to framed transport heartbeat messages after TCP stream reassembly.

Current heartbeat detection covers:
- client <-> gateway `ConnHeartbeat` (`op_code = 0x12`)
- gateway <-> storer `LinkHeartbeat` (`op_code = 0x21`)

Limitations:
- If heartbeat bytes are coalesced with non-heartbeat bytes in the same TCP
  packet, that packet is kept.
- It does not rewrite mixed packets to surgically strip heartbeat bytes.
"""

from __future__ import annotations

import argparse
import struct
import sys
from collections import defaultdict
from dataclasses import dataclass
from pathlib import Path


PCAPNG_SECTION_HEADER = 0x0A0D0D0A
PCAPNG_INTERFACE_DESCRIPTION = 0x00000001
PCAPNG_SIMPLE_PACKET = 0x00000003
PCAPNG_ENHANCED_PACKET = 0x00000006

BYTE_ORDER_MAGIC_LE = b"\x4d\x3c\x2b\x1a"
BYTE_ORDER_MAGIC_BE = b"\x1a\x2b\x3c\x4d"

LINKTYPE_ETHERNET = 1
LINKTYPE_RAW = 101

ETHERTYPE_VLAN = 0x8100
ETHERTYPE_QINQ = 0x88A8
ETHERTYPE_IPV4 = 0x0800
ETHERTYPE_IPV6 = 0x86DD
IPPROTO_TCP = 6

FRAME_HEADER_BYTES = 4
PROTOCOL_VERSION = 5
PROTOCOL_HEADER_LEN = 24
FLAG_RESPONSE = 1
OP_CONN_HEARTBEAT = 0x12
OP_LINK_HEARTBEAT = 0x21


@dataclass
class Stats:
    total_packet_blocks: int = 0
    removed_packet_blocks: int = 0


@dataclass
class PacketPayloadSlice:
    block_index: int
    stream_key: tuple[object, ...]
    stream_start: int
    stream_end: int


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Remove heartbeat-only packets from a pcapng capture."
    )
    parser.add_argument("--input", required=True, help="Input pcapng file")
    parser.add_argument("--output", required=True, help="Output pcapng file")
    return parser.parse_args()


def align4(length: int) -> int:
    return (length + 3) & ~3


def read_u16(data: bytes, offset: int, endian: str) -> int:
    return struct.unpack_from(f"{endian}H", data, offset)[0]


def read_u32(data: bytes, offset: int, endian: str) -> int:
    return struct.unpack_from(f"{endian}I", data, offset)[0]


def determine_section_endian(block: bytes) -> str:
    if len(block) < 12:
        raise ValueError("section header block too small")
    magic = block[8:12]
    if magic == BYTE_ORDER_MAGIC_LE:
        return "<"
    if magic == BYTE_ORDER_MAGIC_BE:
        return ">"
    raise ValueError("unsupported pcapng byte-order magic")


def parse_blocks(data: bytes):
    offset = 0
    current_endian: str | None = None
    while offset < len(data):
        if offset + 12 > len(data):
            raise ValueError("truncated pcapng block header")

        raw_type = data[offset : offset + 4]
        if raw_type == b"\x0a\x0d\x0d\x0a":
            tentative = data[offset : offset + 32]
            current_endian = determine_section_endian(tentative)
            block_type = PCAPNG_SECTION_HEADER
            block_len = read_u32(data, offset + 4, current_endian)
        else:
            if current_endian is None:
                raise ValueError("pcapng file does not start with a section header")
            block_type = read_u32(data, offset, current_endian)
            block_len = read_u32(data, offset + 4, current_endian)

        if block_len < 12 or offset + block_len > len(data):
            raise ValueError("invalid pcapng block length")

        block = data[offset : offset + block_len]
        trailing_len = read_u32(block, block_len - 4, current_endian)
        if trailing_len != block_len:
            raise ValueError("pcapng block trailing length mismatch")

        yield current_endian, block_type, block
        offset += block_len


def extract_packet_bytes(
    block_type: int, block: bytes, endian: str, interface_linktypes: list[int]
) -> tuple[int | None, bytes | None]:
    if block_type == PCAPNG_ENHANCED_PACKET:
        interface_id = read_u32(block, 8, endian)
        if interface_id >= len(interface_linktypes):
            return None, None
        captured_len = read_u32(block, 20, endian)
        packet_start = 28
        packet_end = packet_start + captured_len
        if packet_end > len(block) - 4:
            return None, None
        return interface_linktypes[interface_id], block[packet_start:packet_end]

    if block_type == PCAPNG_SIMPLE_PACKET:
        if not interface_linktypes:
            return None, None
        original_len = read_u32(block, 8, endian)
        packet_start = 12
        packet_storage_end = len(block) - 4
        packet_storage = block[packet_start:packet_storage_end]
        packet_len = min(original_len, len(packet_storage))
        return interface_linktypes[0], packet_storage[:packet_len]

    return None, None


def extract_tcp_stream_payload(
    linktype: int, packet: bytes
) -> tuple[tuple[object, ...] | None, bytes | None]:
    if linktype == LINKTYPE_ETHERNET:
        return extract_tcp_stream_payload_from_ethernet(packet)
    if linktype == LINKTYPE_RAW:
        return extract_tcp_stream_payload_from_raw_ip(packet)
    return None, None


def extract_tcp_stream_payload_from_ethernet(
    packet: bytes,
) -> tuple[tuple[object, ...] | None, bytes | None]:
    if len(packet) < 14:
        return None, None

    offset = 12
    ether_type = struct.unpack_from("!H", packet, offset)[0]
    offset += 2
    while ether_type in (ETHERTYPE_VLAN, ETHERTYPE_QINQ):
        if len(packet) < offset + 4:
            return None, None
        ether_type = struct.unpack_from("!H", packet, offset + 2)[0]
        offset += 4

    if ether_type == ETHERTYPE_IPV4:
        return extract_tcp_stream_payload_from_ipv4(packet[offset:])
    if ether_type == ETHERTYPE_IPV6:
        return extract_tcp_stream_payload_from_ipv6(packet[offset:])
    return None, None


def extract_tcp_stream_payload_from_raw_ip(
    packet: bytes,
) -> tuple[tuple[object, ...] | None, bytes | None]:
    if not packet:
        return None, None
    version = packet[0] >> 4
    if version == 4:
        return extract_tcp_stream_payload_from_ipv4(packet)
    if version == 6:
        return extract_tcp_stream_payload_from_ipv6(packet)
    return None, None


def extract_tcp_stream_payload_from_ipv4(
    packet: bytes,
) -> tuple[tuple[object, ...] | None, bytes | None]:
    if len(packet) < 20:
        return None, None
    version = packet[0] >> 4
    ihl = (packet[0] & 0x0F) * 4
    if version != 4 or ihl < 20 or len(packet) < ihl:
        return None, None
    if packet[9] != IPPROTO_TCP:
        return None, None
    total_length = struct.unpack_from("!H", packet, 2)[0]
    if total_length < ihl:
        return None, None
    available = min(total_length, len(packet))
    return extract_tcp_stream_payload_from_tcp_segment(
        packet[ihl:available],
        (
            4,
            packet[12:16],
            packet[16:20],
        ),
    )


def extract_tcp_stream_payload_from_ipv6(
    packet: bytes,
) -> tuple[tuple[object, ...] | None, bytes | None]:
    if len(packet) < 40:
        return None, None
    if packet[0] >> 4 != 6:
        return None, None
    next_header = packet[6]
    payload_length = struct.unpack_from("!H", packet, 4)[0]
    if next_header != IPPROTO_TCP:
        return None, None
    available = min(40 + payload_length, len(packet))
    return extract_tcp_stream_payload_from_tcp_segment(
        packet[40:available],
        (
            6,
            packet[8:24],
            packet[24:40],
        ),
    )


def extract_tcp_stream_payload_from_tcp_segment(
    segment: bytes, flow_prefix: tuple[object, ...]
) -> tuple[tuple[object, ...] | None, bytes | None]:
    if len(segment) < 20:
        return None, None
    data_offset = (segment[12] >> 4) * 4
    if data_offset < 20 or len(segment) < data_offset:
        return None, None
    src_port = struct.unpack_from("!H", segment, 0)[0]
    dst_port = struct.unpack_from("!H", segment, 2)[0]
    payload = segment[data_offset:]
    return (*flow_prefix, src_port, dst_port), payload


def tcp_payload_from_packet(linktype: int, packet: bytes) -> bytes | None:
    if linktype == LINKTYPE_ETHERNET:
        return tcp_payload_from_ethernet(packet)
    if linktype == LINKTYPE_RAW:
        return tcp_payload_from_raw_ip(packet)
    return None


def tcp_payload_from_ethernet(packet: bytes) -> bytes | None:
    if len(packet) < 14:
        return None

    offset = 12
    ether_type = struct.unpack_from("!H", packet, offset)[0]
    offset += 2
    while ether_type in (ETHERTYPE_VLAN, ETHERTYPE_QINQ):
        if len(packet) < offset + 4:
            return None
        ether_type = struct.unpack_from("!H", packet, offset + 2)[0]
        offset += 4

    if ether_type == ETHERTYPE_IPV4:
        return tcp_payload_from_ipv4(packet[offset:])
    if ether_type == ETHERTYPE_IPV6:
        return tcp_payload_from_ipv6(packet[offset:])
    return None


def tcp_payload_from_raw_ip(packet: bytes) -> bytes | None:
    if not packet:
        return None
    version = packet[0] >> 4
    if version == 4:
        return tcp_payload_from_ipv4(packet)
    if version == 6:
        return tcp_payload_from_ipv6(packet)
    return None


def tcp_payload_from_ipv4(packet: bytes) -> bytes | None:
    if len(packet) < 20:
        return None
    version = packet[0] >> 4
    ihl = (packet[0] & 0x0F) * 4
    if version != 4 or ihl < 20 or len(packet) < ihl:
        return None
    if packet[9] != IPPROTO_TCP:
        return None
    total_length = struct.unpack_from("!H", packet, 2)[0]
    if total_length < ihl:
        return None
    available = min(total_length, len(packet))
    return tcp_payload_from_tcp_segment(packet[ihl:available])


def tcp_payload_from_ipv6(packet: bytes) -> bytes | None:
    if len(packet) < 40:
        return None
    if packet[0] >> 4 != 6:
        return None
    next_header = packet[6]
    payload_length = struct.unpack_from("!H", packet, 4)[0]
    if next_header != IPPROTO_TCP:
        return None
    available = min(40 + payload_length, len(packet))
    return tcp_payload_from_tcp_segment(packet[40:available])


def tcp_payload_from_tcp_segment(segment: bytes) -> bytes | None:
    if len(segment) < 20:
        return None
    data_offset = (segment[12] >> 4) * 4
    if data_offset < 20 or len(segment) < data_offset:
        return None
    return segment[data_offset:]


def tcp_payload_is_heartbeat_only(payload: bytes) -> bool:
    if not payload:
        return False

    offset = 0
    saw_heartbeat = False
    while offset + FRAME_HEADER_BYTES <= len(payload):
        frame_len = struct.unpack_from("!I", payload, offset)[0] + 1
        frame_start = offset + FRAME_HEADER_BYTES
        frame_end = frame_start + frame_len
        if frame_end > len(payload):
            return False
        if not transport_frame_is_heartbeat(payload[frame_start:frame_end]):
            return False
        saw_heartbeat = True
        offset = frame_end

    return saw_heartbeat and offset == len(payload)


def transport_frame_is_heartbeat(frame: bytes) -> bool:
    if len(frame) not in (24, 32):
        return False
    if frame[0] != PROTOCOL_VERSION or frame[1] != PROTOCOL_HEADER_LEN:
        return False

    op_code = frame[2]
    flags = frame[3]
    reserved = struct.unpack_from("!H", frame, 6)[0]
    request_id = struct.unpack_from("!Q", frame, 8)[0]
    session_id = struct.unpack_from("!Q", frame, 16)[0]

    if flags not in (0, FLAG_RESPONSE):
        return False
    if reserved != 0 or request_id == 0 or session_id != 0:
        return False

    if op_code == OP_CONN_HEARTBEAT:
        return len(frame) == 24
    if op_code == OP_LINK_HEARTBEAT:
        return len(frame) == 32
    return False


def heartbeat_byte_ranges(stream_payload: bytes) -> list[tuple[int, int]]:
    ranges: list[tuple[int, int]] = []
    offset = 0
    while offset + FRAME_HEADER_BYTES <= len(stream_payload):
        frame_len = struct.unpack_from("!I", stream_payload, offset)[0] + 1
        frame_start = offset + FRAME_HEADER_BYTES
        frame_end = frame_start + frame_len
        if frame_end > len(stream_payload):
            break
        if transport_frame_is_heartbeat(stream_payload[frame_start:frame_end]):
            ranges.append((offset, frame_end))
        offset = frame_end
    return merge_ranges(ranges)


def merge_ranges(ranges: list[tuple[int, int]]) -> list[tuple[int, int]]:
    if not ranges:
        return []

    merged = [ranges[0]]
    for start, end in ranges[1:]:
        current_start, current_end = merged[-1]
        if start <= current_end:
            merged[-1] = (current_start, max(current_end, end))
            continue
        merged.append((start, end))
    return merged


def range_is_fully_covered(
    start: int, end: int, covered_ranges: list[tuple[int, int]]
) -> bool:
    cursor = start
    for covered_start, covered_end in covered_ranges:
        if covered_end <= cursor:
            continue
        if covered_start > cursor:
            return False
        cursor = min(end, covered_end)
        if cursor >= end:
            return True
    return cursor >= end


def clean_capture(input_path: Path, output_path: Path) -> Stats:
    data = input_path.read_bytes()
    blocks: list[bytes] = []
    interface_linktypes: list[int] = []
    section_index = -1
    stats = Stats()
    packet_slices: list[PacketPayloadSlice] = []
    streams: dict[tuple[object, ...], bytearray] = defaultdict(bytearray)

    for endian, block_type, block in parse_blocks(data):
        blocks.append(block)

        if block_type == PCAPNG_SECTION_HEADER:
            section_index += 1
            interface_linktypes = []
            continue

        if block_type == PCAPNG_INTERFACE_DESCRIPTION:
            interface_linktypes.append(read_u16(block, 8, endian))
            continue

        if block_type in (PCAPNG_ENHANCED_PACKET, PCAPNG_SIMPLE_PACKET):
            stats.total_packet_blocks += 1
            linktype, packet = extract_packet_bytes(
                block_type, block, endian, interface_linktypes
            )
            if linktype is not None and packet is not None:
                stream_key, tcp_payload = extract_tcp_stream_payload(linktype, packet)
                if (
                    stream_key is not None
                    and tcp_payload is not None
                    and len(tcp_payload) > 0
                ):
                    stream_key = (section_index, *stream_key)
                    stream_payload = streams[stream_key]
                    stream_start = len(stream_payload)
                    stream_payload.extend(tcp_payload)
                    packet_slices.append(
                        PacketPayloadSlice(
                            block_index=len(blocks) - 1,
                            stream_key=stream_key,
                            stream_start=stream_start,
                            stream_end=len(stream_payload),
                        )
                    )

    heartbeat_ranges_by_stream = {
        stream_key: heartbeat_byte_ranges(stream_payload)
        for stream_key, stream_payload in streams.items()
    }
    dropped_block_indexes: set[int] = set()
    for packet_slice in packet_slices:
        covered_ranges = heartbeat_ranges_by_stream.get(packet_slice.stream_key, [])
        if range_is_fully_covered(
            packet_slice.stream_start, packet_slice.stream_end, covered_ranges
        ):
            dropped_block_indexes.add(packet_slice.block_index)
            stats.removed_packet_blocks += 1

    output = bytearray()
    for block_index, block in enumerate(blocks):
        if block_index in dropped_block_indexes:
            continue
        output.extend(block)

    output_path.write_bytes(output)
    return stats


def main() -> int:
    args = parse_args()
    input_path = Path(args.input)
    output_path = Path(args.output)

    try:
        stats = clean_capture(input_path, output_path)
    except Exception as error:  # pragma: no cover - CLI error path
        print(f"error: {error}", file=sys.stderr)
        return 1

    print(
        "clean_pcap_heartbeats "
        f"input={input_path} output={output_path} "
        f"packet_blocks={stats.total_packet_blocks} "
        f"removed={stats.removed_packet_blocks}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
