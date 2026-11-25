#!/usr/bin/env python3
"""Map YumeDisk .ydcap writes onto an NTFS image and decode what changed.

Run this next to the raw NTFS image, for example on the server VM:

  python3 tools/analyze_ntfs_writes.py \
      --image /dev/shm/yumedisk-analysis.img \
      --ydcap /home/user/vm-share/s3-cf-r1.ydcap

The tool parses the boot sector, $MFT data runs and every non-resident
attribute, so each write offset is attributed to a file and attribute.
FILE / INDX / RCRD / RSTR / bitmap payloads get a small amount of extra
decoding.  It is intentionally read-only and uses mmap, so a sparse 2 GiB
image does not need 2 GiB of RAM.
"""

from __future__ import annotations

import argparse
import mmap
import struct
import sys
from dataclasses import dataclass
from pathlib import Path
from typing import Dict
from typing import Iterable
from typing import List
from typing import Optional
from typing import Tuple

ATTR_NAMES = {
    0x10: "$STANDARD_INFORMATION",
    0x20: "$ATTRIBUTE_LIST",
    0x30: "$FILE_NAME",
    0x40: "$OBJECT_ID",
    0x50: "$SECURITY_DESCRIPTOR",
    0x60: "$VOLUME_NAME",
    0x70: "$VOLUME_INFORMATION",
    0x80: "$DATA",
    0x90: "$INDEX_ROOT",
    0xA0: "$INDEX_ALLOCATION",
    0xB0: "$BITMAP",
    0xC0: "$REPARSE_POINT",
    0xD0: "$EA_INFORMATION",
    0xE0: "$EA",
    0xF0: "$PROPERTY_SET",
    0x100: "$LOGGED_UTILITY_STREAM",
}

INDEX_ENTRY_END = 0x02


def u16(data: bytes, offset: int) -> int:
    return struct.unpack_from("<H", data, offset)[0]


def u32(data: bytes, offset: int) -> int:
    return struct.unpack_from("<I", data, offset)[0]


def u64(data: bytes, offset: int) -> int:
    return struct.unpack_from("<Q", data, offset)[0]


def u16be(data: bytes, offset: int) -> int:
    return struct.unpack_from(">H", data, offset)[0]


def utf16_name(data: bytes) -> str:
    if len(data) % 2:
        data = data[:-1]
    return data.decode("utf-16le", errors="replace").rstrip("\x00")


def apply_fixup(raw: bytes, sector_size: int) -> Optional[bytes]:
    if len(raw) < 48:
        return None
    usa_offset = u16(raw, 4)
    usa_count = u16(raw, 6)
    if usa_count < 2 or usa_offset + usa_count * 2 > len(raw):
        return None
    usa = raw[usa_offset : usa_offset + usa_count * 2]
    usn = usa[0:2]
    record = bytearray(raw)
    for index in range(1, usa_count):
        position = index * sector_size - 2
        if position + 2 > len(record):
            return None
        if bytes(record[position : position + 2]) != usn:
            return None
        record[position : position + 2] = usa[index * 2 : index * 2 + 2]
    return bytes(record)


def decode_runlist(
    data: bytes, offset: int
) -> List[Tuple[Optional[int], int]]:
    runs: List[Tuple[Optional[int], int]] = []
    lcn = 0
    position = offset
    while position < len(data):
        header = data[position]
        if header == 0:
            break
        position += 1
        length_bytes = header & 0x0F
        offset_bytes = header >> 4
        if length_bytes == 0 or position + length_bytes + offset_bytes > len(data):
            break
        length = int.from_bytes(
            data[position : position + length_bytes], "little", signed=False
        )
        position += length_bytes
        if offset_bytes == 0:
            # Sparse run: no LCN.  $BadClus uses this to cover the whole volume
            # without allocating it.
            runs.append((None, length))
            continue
        delta = int.from_bytes(
            data[position : position + offset_bytes], "little", signed=True
        )
        position += offset_bytes
        lcn += delta
        runs.append((lcn, length))
    return runs


@dataclass
class Attribute:
    type: int
    name: str
    non_resident: bool
    raw_offset: int
    length: int
    runs: List[Tuple[Optional[int], int]]  # (lcn, cluster_count); lcn None = sparse
    start_vcn: int
    data_size: int
    value: bytes


@dataclass
class Record:
    number: int
    sequence: int
    flags: int
    used_size: int
    names: List[str]
    attributes: List[Attribute]
    raw: bytes


@dataclass
class Extent:
    disk_start: int
    disk_end: int
    file_offset_start: int
    label: str
    attr_type: int
    attr_name: str
    record_number: int


class NtfsImage:
    def __init__(self, path: Path) -> None:
        self.path = path
        self.file = path.open("rb")
        self.mm = mmap.mmap(self.file.fileno(), 0, access=mmap.ACCESS_READ)
        self.base_offset = self._partition_base()
        boot = self.mm[self.base_offset : self.base_offset + 512]
        if boot[3:11] != b"NTFS    ":
            raise SystemExit("not an NTFS image: boot sector OEM id mismatch")
        self.bytes_per_sector = u16(boot, 0x0B)
        self.sectors_per_cluster = boot[0x0D]
        self.cluster_size = self.bytes_per_sector * self.sectors_per_cluster
        self.total_sectors = u64(boot, 0x28)
        self.mft_lcn = u64(boot, 0x30)
        self.serial = u64(boot, 0x48)
        clusters_per_record = struct.unpack_from("<b", boot, 0x40)[0]
        if clusters_per_record > 0:
            self.record_size = clusters_per_record * self.cluster_size
        else:
            self.record_size = 1 << (-clusters_per_record)
        clusters_per_index = struct.unpack_from("<b", boot, 0x44)[0]
        if clusters_per_index > 0:
            self.index_size = clusters_per_index * self.cluster_size
        else:
            self.index_size = 1 << (-clusters_per_index)

        mft_raw = self.mm[
            self.base_offset + self.mft_lcn * self.cluster_size :
            self.base_offset + self.mft_lcn * self.cluster_size + self.record_size
        ]
        fixed = apply_fixup(mft_raw, self.bytes_per_sector)
        if fixed is None:
            raise SystemExit("cannot fix up $MFT record 0")
        self.record_zero = self.parse_record(fixed, 0)
        data_attr = self._find_attr(self.record_zero, 0x80)
        if data_attr is None or not data_attr.non_resident:
            raise SystemExit("$MFT has no non-resident $DATA")
        self.mft_runs = data_attr.runs
        self.mft_data_size = data_attr.data_size
        self.mft_data = self._read_runs(self.mft_runs, self.mft_data_size)
        self.records: Dict[int, Record] = {}
        self.extents: List[Extent] = []
        self._load_records()
        self._build_extents()

    def close(self) -> None:
        self.mm.close()
        self.file.close()

    def _partition_base(self) -> int:
        mbr = self.mm[0:512]
        if mbr[3:11] == b"NTFS    ":
            return 0
        if mbr[510:512] != b"\x55\xaa":
            raise SystemExit("neither a bare NTFS volume nor an MBR image")
        for index in range(4):
            entry = 446 + index * 16
            lba = u32(mbr, entry + 8)
            if lba:
                return lba * 512
        raise SystemExit("MBR has no partition")

    @staticmethod
    def _find_attr(record: Record, attr_type: int) -> Optional[Attribute]:
        for attr in record.attributes:
            if attr.type == attr_type:
                return attr
        return None

    def _read_runs(self, runs: List[Tuple[Optional[int], int]], size: int) -> bytes:
        out = bytearray()
        remaining = size
        for lcn, count in runs:
            take = min(remaining, count * self.cluster_size)
            if take <= 0:
                break
            if lcn is None:
                out.extend(b"\x00" * take)
            else:
                start = self.base_offset + lcn * self.cluster_size
                out.extend(self.mm[start : start + take])
            remaining -= take
        if remaining > 0:
            out.extend(b"\x00" * remaining)
        return bytes(out)

    def parse_record(self, raw: bytes, number: int) -> Record:
        if raw[0:4] != b"FILE":
            return Record(number, 0, 0, 0, [], [], raw)
        sequence = u16(raw, 0x10)
        flags = u16(raw, 0x16)
        used_size = min(u32(raw, 0x18), len(raw))
        attr_offset = u16(raw, 0x14)
        attributes: List[Attribute] = []
        names: List[str] = []
        position = attr_offset
        while position + 8 <= used_size:
            attr_type = u32(raw, position)
            if attr_type == 0xFFFFFFFF:
                break
            length = u32(raw, position + 4)
            if length < 0x18 or position + length > len(raw):
                break
            non_resident = raw[position + 8]
            name_length = raw[position + 9]
            name_offset = u16(raw, position + 0x0A)
            name = ""
            if name_length:
                begin = position + name_offset
                name = utf16_name(raw[begin : begin + name_length * 2])
            runs: List[Tuple[int, int]] = []
            start_vcn = 0
            data_size = 0
            value = b""
            if non_resident:
                start_vcn = u64(raw, position + 0x10)
                run_offset = u16(raw, position + 0x20)
                data_size = u64(raw, position + 0x30)
                runs = decode_runlist(raw, position + run_offset)
            else:
                value_length = u32(raw, position + 0x10)
                value_offset = u16(raw, position + 0x14)
                begin = position + value_offset
                value = raw[begin : begin + value_length]
            attributes.append(
                Attribute(
                    type=attr_type,
                    name=name,
                    non_resident=bool(non_resident),
                    raw_offset=position,
                    length=length,
                    runs=runs,
                    start_vcn=start_vcn,
                    data_size=data_size,
                    value=value,
                )
            )
            position += length

        for attr in attributes:
            if attr.type == 0x30 and attr.value:
                name_length = attr.value[0x40]
                namespace = attr.value[0x41]
                name = utf16_name(attr.value[0x42 : 0x42 + name_length * 2])
                if name:
                    names.append(name)
        return Record(number, sequence, flags, used_size, names, attributes, raw)

    def _load_records(self) -> None:
        count = self.mft_data_size // self.record_size
        for number in range(count):
            start = number * self.record_size
            raw = self.mft_data[start : start + self.record_size]
            if len(raw) < self.record_size or raw[0:4] != b"FILE":
                continue
            fixed = apply_fixup(raw, self.bytes_per_sector)
            if fixed is None:
                continue
            record = self.parse_record(fixed, number)
            if record.flags & 0x01:
                self.records[number] = record

    def _label(self, record: Record) -> str:
        if record.names:
            # Prefer Win32/POSIX names over short DOS names.
            return record.names[0]
        return f"record {record.number}"

    def _build_extents(self) -> None:
        for number, record in self.records.items():
            label = self._label(record)
            for attr in record.attributes:
                if not attr.non_resident:
                    continue
                file_offset = attr.start_vcn * self.cluster_size
                for lcn, count in attr.runs:
                    if lcn is None:
                        file_offset += count * self.cluster_size
                        continue
                    self.extents.append(
                        Extent(
                            disk_start=self.base_offset + lcn * self.cluster_size,
                            disk_end=self.base_offset + (lcn + count) * self.cluster_size,
                            file_offset_start=file_offset,
                            label=label,
                            attr_type=attr.type,
                            attr_name=ATTR_NAMES.get(attr.type, f"0x{attr.type:02x}"),
                            record_number=number,
                        )
                    )
                    file_offset += count * self.cluster_size
        self.extents.sort(key=lambda extent: extent.disk_start)

    def record_for_offset(self, offset: int) -> Optional[Tuple[int, int]]:
        """Return (record_number, byte_offset_inside_record) for $MFT space."""
        file_base = 0
        for lcn, count in self.mft_runs:
            if lcn is None:
                file_base += count * self.cluster_size
                continue
            disk_start = self.base_offset + lcn * self.cluster_size
            disk_end = disk_start + count * self.cluster_size
            if disk_start <= offset < disk_end:
                file_offset = file_base + (offset - disk_start)
                return (
                    file_offset // self.record_size,
                    file_offset % self.record_size,
                )
            file_base += count * self.cluster_size
        return None

    def owner(self, offset: int) -> Tuple[str, str, int]:
        mft = self.record_for_offset(offset)
        if mft is not None:
            number, inside = mft
            record = self.records.get(number)
            name = self._label(record) if record else "?"
            return ("$MFT", f"record {number} ({name})", inside)
        for extent in self.extents:
            if extent.disk_start <= offset < extent.disk_end:
                return (
                    extent.label,
                    f"{extent.attr_name} file_off=0x{extent.file_offset_start + offset - extent.disk_start:x}",
                    extent.file_offset_start + offset - extent.disk_start,
                )
        return ("unallocated", "", 0)

    def read_record(self, number: int) -> Optional[Record]:
        return self.records.get(number)


def read_ydcap(path: Path) -> List[Tuple[int, int, int, bytes]]:
    data = path.read_bytes()
    if len(data) < 24 or data[0:8] != b"YDCAP1\x00\x00":
        raise SystemExit("not a .ydcap file")
    version, header_size, record_size, _flags = struct.unpack_from("<IIII", data, 8)
    if version != 1:
        raise SystemExit(f"unsupported .ydcap version {version}")
    records: List[Tuple[int, int, int, bytes]] = []
    cursor = header_size
    while cursor + record_size <= len(data):
        seq = u64(data, cursor)
        offset = u64(data, cursor + 40)
        op = data[cursor + 52]
        length = u32(data, cursor + 60)
        payload_len = u32(data, cursor + 64)
        begin = cursor + record_size
        end = begin + payload_len
        if end > len(data):
            break
        if op == 2:
            records.append((seq, offset, length, data[begin:end]))
        cursor = end
    return records


def index_entries(raw: bytes, record_size: int, sector_size: int) -> List[str]:
    fixed = apply_fixup(raw, sector_size)
    if fixed is None:
        return []
    if fixed[0:4] != b"INDX":
        return []
    header = 0x18
    entries_offset = u16(fixed, header)
    entries_size = u32(fixed, header + 4)
    position = header + entries_offset
    end = min(len(fixed), header + entries_size)
    names: List[str] = []
    while position + 16 <= end:
        file_ref = u64(fixed, position)
        length = u16(fixed, position + 8)
        key_length = u16(fixed, position + 10)
        flags = u16(fixed, position + 12)
        if length < 16 or position + length > end:
            break
        if flags & INDEX_ENTRY_END:
            break
        if key_length >= 0x42:
            name_length = fixed[position + 0x10 + 0x40]
            names.append(
                utf16_name(fixed[position + 0x10 + 0x42 : position + 0x10 + 0x42 + name_length * 2])
            )
        position += length
    return names


def describe_payload(payload: bytes, offset: int, image: NtfsImage) -> List[str]:
    notes: List[str] = []
    signature = payload[0:4]
    if signature == b"FILE":
        for base in range(0, len(payload), image.record_size):
            chunk = payload[base : base + image.record_size]
            if len(chunk) < image.record_size or chunk[0:4] != b"FILE":
                continue
            fixed = apply_fixup(chunk, image.bytes_per_sector)
            if fixed is None:
                continue
            number = u32(fixed, 0x2C) if len(fixed) >= 0x30 else 0
            record = image.parse_record(fixed, number)
            notes.append(
                f"FILE record={number} seq={record.sequence} flags=0x{record.flags:x} "
                f"names={record.names[:2]}"
            )
    elif signature == b"INDX":
        for base in range(0, len(payload), image.index_size):
            chunk = payload[base : base + image.index_size]
            if len(chunk) < 0x30 or chunk[0:4] != b"INDX":
                continue
            notes.append(
                f"INDX entries={index_entries(chunk, image.index_size, image.bytes_per_sector)[:12]}"
            )
    elif signature in (b"RCRD", b"RSTR"):
        lsn = u64(payload, 8) if len(payload) >= 16 else 0
        notes.append(f"{signature.decode()} page lsn=0x{lsn:x} first_u32=0x{u32(payload, 0):x}")
    elif payload.startswith(b"$STANDARD_INFORMATION"):
        notes.append("$AttrDef data ($STANDARD_INFORMATION attribute definition block)")
    elif signature == b"\xff\xff\xff\xff":
        notes.append("bitmap-like all-ones block")
    elif signature == b"\x00\x00\x00\x00":
        notes.append("zero block")
    return notes


def bitmap_changes(image: NtfsImage, offset: int, payload: bytes, file_offset: int) -> str:
    baseline = image.mm[offset : offset + len(payload)]
    changed = 0
    first_cluster: Optional[int] = None
    last_cluster: Optional[int] = None
    for index, (old, new) in enumerate(zip(baseline, payload)):
        if old == new:
            continue
        changed += 1
        bits = old ^ new
        for bit in range(8):
            if bits & (1 << bit):
                cluster = (file_offset + index) * 8 + bit
                if first_cluster is None:
                    first_cluster = cluster
                last_cluster = cluster
    if changed == 0:
        return "bitmap unchanged"
    return f"bitmap bytes_changed={changed} cluster_range={first_cluster}..{last_cluster}"


def main(argv: List[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, required=True)
    parser.add_argument("--ydcap", type=Path, required=True)
    parser.add_argument("--max-detail", type=int, default=40)
    args = parser.parse_args(argv)

    image = NtfsImage(args.image)
    print(
        f"ntfs: base_offset=0x{image.base_offset:x} "
        f"bytes_per_sector={image.bytes_per_sector} "
        f"cluster_size={image.cluster_size} record_size={image.record_size} "
        f"index_size={image.index_size} mft_lcn={image.mft_lcn} "
        f"mft_records={image.mft_data_size // image.record_size}"
    )
    system = []
    for number in range(min(32, image.mft_data_size // image.record_size)):
        record = image.read_record(number)
        if record is not None:
            system.append(f"{number}:{image._label(record)}")
    print("ntfs: system files " + ", ".join(system))

    writes = read_ydcap(args.ydcap)
    print(f"ydcap: {len(writes)} write records")
    totals: Dict[Tuple[str, str], List[int]] = {}
    for seq, offset, length, payload in writes:
        if length != len(payload):
            print(f"seq={seq} WARN length={length} payload={len(payload)}")
        label, detail, file_offset = image.owner(offset)
        key = (label, detail.split(" file_off=")[0])
        totals.setdefault(key, [0, 0])
        totals[key][0] += 1
        totals[key][1] += len(payload)
        notes = describe_payload(payload, offset, image)
        baseline = image.mm[offset : offset + len(payload)]
        changed = sum(1 for old, new in zip(baseline, payload) if old != new)
        if args.max_detail > 0:
            print(
                f"seq={seq:3d} off=0x{offset:09x} len={len(payload):5d} "
                f"owner={label} {detail} changed={changed}/{len(payload)}"
            )
            for note in notes:
                print(f"    {note}")
            if "$BITMAP" in detail or label == "$Bitmap":
                print("    " + bitmap_changes(image, offset, payload, file_offset))
            args.max_detail -= 1

    print("ydcap: writes by owner")
    for (label, detail), (count, total) in sorted(totals.items(), key=lambda item: -item[1][1]):
        print(f"  {label}:{detail} count={count} bytes={total}")

    print("ntfs: non-resident extents covering written offsets")
    seen = set()
    for _, offset, _, _ in writes:
        for extent in image.extents:
            if extent.disk_start <= offset < extent.disk_end:
                key = (extent.label, extent.attr_name, extent.disk_start)
                if key not in seen:
                    seen.add(key)
                    print(
                        f"  {extent.label}:{extent.attr_name} "
                        f"disk=0x{extent.disk_start:x}..0x{extent.disk_end:x}"
                    )
    image.close()
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
