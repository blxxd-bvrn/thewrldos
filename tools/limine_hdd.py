#!/usr/bin/env python3
"""Extract Limine's BIOS hard-disk boot loader from limine-bios-hdd.h.

The official limine-binary release embeds the BIOS boot sector and stage 2 in
this header; the host `limine bios-install` tool writes it to a disk. Setup
does the same job from the live CD, so the build stages the raw image as
C:\\boot\\limine\\limine-hdd.bin.
"""
import re
import sys


def main() -> int:
    if len(sys.argv) != 3:
        print(f"usage: {sys.argv[0]} limine-bios-hdd.h limine-hdd.bin", file=sys.stderr)
        return 2
    text = open(sys.argv[1], "r", encoding="ascii").read()
    start = text.find("{", text.find("binary_limine_hdd_bin_data"))
    end = text.find("}", start)
    if start < 0 or end < 0:
        print(f"{sys.argv[1]}: binary_limine_hdd_bin_data was not found", file=sys.stderr)
        return 1
    data = bytes(int(x, 16) for x in re.findall(r"0x([0-9a-fA-F]{2})", text[start:end]))
    if len(data) < 512 or data[510:512] != b"\x55\xaa":
        print(f"{sys.argv[1]}: the extracted boot image is invalid", file=sys.stderr)
        return 1
    with open(sys.argv[2], "wb") as f:
        f.write(data)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
