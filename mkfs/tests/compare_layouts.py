#!/usr/bin/env python3
"""Compare two mkfs images while ignoring documented random IDs and time fields.

Usage:
  python3 mkfs/tests/compare_layouts.py --fs <fat16|fat32|exfat|ntfs> \
      --table <gpt|mbr> baseline.img new.img

Only 512-byte logical sector images with a single partition are handled; this
matches the baseline comparison inputs used for the mkfs migration.
"""

import argparse
import struct
import sys


def le16(data, offset):
    return struct.unpack_from("<H", data, offset)[0]


def le32(data, offset):
    return struct.unpack_from("<I", data, offset)[0]


def le64(data, offset):
    return struct.unpack_from("<Q", data, offset)[0]


def mask_range(mask, offset, length, size):
    if offset < 0 or offset + length > size:
        raise ValueError(f"mask range outside image: {offset:#x}+{length}")
    for index in range(offset, offset + length):
        mask[index] = True


def partition_offset(data, table):
    if table == "mbr":
        return le32(data, 454) * 512
    primary = 512
    if data[primary:primary + 8] != b"EFI PART":
        raise ValueError("missing primary GPT signature")
    entries_lba = le64(data, primary + 72)
    entries = entries_lba * 512
    return le64(data, entries + 32) * 512


def add_gpt_random_mask(mask, data):
    size = len(data)
    primary = 512
    backup = le64(data, primary + 32) * 512
    for header in (primary, backup):
        if data[header:header + 8] != b"EFI PART":
            raise ValueError(f"missing GPT header at {header:#x}")
        mask_range(mask, header + 16, 4, size)   # header CRC
        mask_range(mask, header + 56, 16, size)  # disk GUID
        mask_range(mask, header + 88, 4, size)   # entries CRC
        entries_lba = le64(data, header + 72)
        mask_range(mask, entries_lba * 512 + 16, 16, size)  # partition GUID


def ntfs_timestamp(data, offset):
    boot = offset
    sector_size = le16(data, boot + 11)
    cluster_size = data[boot + 13] * sector_size
    mft_lcn = le64(data, boot + 48)
    record_code = struct.unpack_from("<b", data, boot + 64)[0]
    if record_code > 0:
        record_size = record_code * cluster_size
    else:
        record_size = 1 << (-record_code)
    record = offset + mft_lcn * cluster_size
    if data[record:record + 4] != b"FILE":
        raise ValueError("missing MFT record")
    attr = record + le16(data, record + 20)
    limit = record + record_size
    while attr + 16 <= limit:
        attr_type = le32(data, attr)
        if attr_type == 0xFFFFFFFF:
            break
        attr_len = le32(data, attr + 4)
        if attr_len < 16:
            raise ValueError("invalid MFT attribute length")
        if attr_type == 0x10 and (data[attr + 8] & 1) == 0:
            value_offset = le16(data, attr + 20)
            return le64(data, attr + value_offset)
        attr += attr_len
    raise ValueError("missing NTFS standard information attribute")


def add_mask_for_image(data, fs, table):
    size = len(data)
    mask = [False] * size
    part = partition_offset(data, table)

    if table == "gpt":
        add_gpt_random_mask(mask, data)
    elif table != "mbr":
        raise ValueError(f"unknown table: {table}")

    if fs == "fat16":
        mask_range(mask, part + 39, 4, size)  # volume serial
    elif fs == "fat32":
        mask_range(mask, part + 67, 4, size)  # boot serial
        mask_range(mask, part + 6 * 512 + 67, 4, size)  # backup boot serial
    elif fs == "exfat":
        mask_range(mask, part + 100, 4, size)  # volume serial
        mask_range(mask, part + 11 * 512, 512, size)  # boot checksum
        mask_range(mask, part + 12 * 512 + 100, 4, size)  # backup serial
        mask_range(mask, part + 23 * 512, 512, size)  # backup checksum
    elif fs == "ntfs":
        mask_range(mask, part + 72, 8, size)  # volume serial
        total_sectors_field = le64(data, part + 40)
        backup_boot = part + (total_sectors_field * 512)
        mask_range(mask, backup_boot + 72, 8, size)  # backup boot serial
        stamp = ntfs_timestamp(data, part)
        # NTFS uses one timestamp value for all MFT/index FILE_NAME fields.
        # Apply sector fixup can overwrite the trailing two bytes of a field,
        # so match the stable leading six bytes and mask the full field.
        pattern = struct.pack("<Q", stamp)[:6]
        start = 0
        while True:
            index = data.find(pattern, start)
            if index < 0:
                break
            mask_range(mask, index, min(8, size - index), size)
            start = index + 1
    else:
        raise ValueError(f"unknown filesystem: {fs}")
    return mask


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--fs", required=True, choices=["fat16", "fat32", "exfat", "ntfs"])
    parser.add_argument("--table", required=True, choices=["gpt", "mbr"])
    parser.add_argument("baseline")
    parser.add_argument("new")
    args = parser.parse_args()

    with open(args.baseline, "rb") as stream:
        baseline = stream.read()
    with open(args.new, "rb") as stream:
        new = stream.read()
    if len(baseline) != len(new):
        print(f"MISMATCH size baseline={len(baseline)} new={len(new)}")
        return 1

    mask_a = add_mask_for_image(baseline, args.fs, args.table)
    mask_b = add_mask_for_image(new, args.fs, args.table)
    diffs = [
        index for index, (left, right) in enumerate(zip(baseline, new))
        if left != right and not mask_a[index] and not mask_b[index]
    ]
    if diffs:
        ranges = []
        for index in diffs:
            if ranges and index == ranges[-1][1] + 1:
                ranges[-1][1] = index
            else:
                ranges.append([index, index])
        print(f"MISMATCH unmasked={len(diffs)} ranges={[(hex(a), hex(b)) for a, b in ranges[:20]]}")
        return 1
    print(
        f"LAYOUT_MATCH fs={args.fs} table={args.table} "
        f"size={len(baseline)} masked={sum(mask_a) + sum(mask_b)}"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
