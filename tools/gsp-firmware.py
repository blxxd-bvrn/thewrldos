#!/usr/bin/env python3
"""Inspect, validate, and install NVIDIA-signed GSP firmware bundles.

The WRLD OS does not bundle or download NVIDIA firmware. This tool only works
with firmware files supplied by the user, for example from linux-firmware's
nvidia/ directory or extracted from an NVIDIA driver package.

Expected layout (the same as Linux nouveau):

    <firmware-root>/nvidia/<chip>/gsp/
        gsp-<version>.bin
        bootloader-<version>.bin
        booter_load-<version>.bin
        booter_unload-<version>.bin

The <chip> directory may be any chip directory actually present. The known
chips are listed in the help text and in `list` output.
"""

import argparse
import os
import re
import shutil
import struct
import sys
import tempfile
from dataclasses import dataclass, field
from pathlib import Path
from typing import Dict, List, Optional, Sequence, Tuple


KNOWN_CHIPS = (
    "tu102",
    "tu104",
    "tu106",
    "tu116",
    "tu117",
    "ga100",
    "ga102",
    "ga103",
    "ga104",
    "ga106",
    "ga107",
    "ad102",
    "ad103",
    "ad104",
    "ad106",
    "ad107",
    "gh100",
    "gb100",
    "gb202",
    "gb203",
    "gb205",
)

FIRMWARE_ROLES = ("gsp", "bootloader", "booter_load", "booter_unload")

DEFAULT_INSTALL_ROOT = "rootfs/WRLD/firmware"

BIN_HEADER_SIZE = 24
ELF_HEADER_SIZE = 64
ELF_SECTION_HEADER_SIZE = 64
BOOTLOADER_DESC_MIN_SIZE = 76
BOOTLOADER_DESC_U32_COUNT = 19
HS_HEADER_SIZE = 36
HS_LOAD_HEADER_SIZE = 20
HS_APP_HEADER_SIZE = 16
# Real NVIDIA HS headers store a file offset in the num_sig field (pointing to
# a u32 signature count). Very small values cannot be such offsets in a normal
# container, so accept the compact count-style encoding used by some bundles
# where the field itself is the count and the u32 at that offset matches it.
HS_NUM_SIG_COMPACT_MAX = 15

BUNDLE_FILE_RE = re.compile(
    r"^(gsp|bootloader|booter_load|booter_unload)-(.+)\.bin$"
)
VERSION_PART_RE = re.compile(r"(\d+)")


class FirmwareToolError(Exception):
    """A user-facing error (bad directory, no bundles, I/O failure, etc.)."""


class ValidationError(FirmwareToolError):
    """A firmware file failed format validation."""


@dataclass(frozen=True)
class BinHeader:
    magic: int
    version: int
    bin_size: int
    header_offset: int
    data_offset: int
    data_size: int


@dataclass
class ElfFirmwareInfo:
    fwimage_sections: List[Tuple[str, int]]
    signature_sections: List[Tuple[str, int]]


@dataclass
class BootloaderInfo:
    bin_header: BinHeader
    descriptor_version: int
    bootloader_offset: int
    bootloader_size: int
    bootloader_param_offset: int
    bootloader_param_size: int
    riscv_elf_offset: int
    riscv_elf_size: int
    app_version: int
    manifest_offset: int
    manifest_size: int
    monitor_data_offset: int
    monitor_data_size: int
    monitor_code_offset: int
    monitor_code_size: int


@dataclass
class BooterInfo:
    bin_header: BinHeader
    signature_product_offset: int
    signature_product_size: int
    patch_loc_offset: int
    patch_sig_offset: int
    patch_loc_value: int
    patch_sig_value: int
    meta_data_offset: int
    meta_data_size: int
    fuse: int
    engine: int
    ucode: int
    num_sig_offset: int
    num_sig_count: int
    header_offset: int
    header_size: int
    os_code_offset: int
    os_code_size: int
    os_data_offset: int
    os_data_size: int
    num_apps: int
    app_offset: int
    app_size: int
    app_data_offset: int
    app_data_size: int


@dataclass
class Bundle:
    chip: str
    version: str
    gsp_dir: Path
    files: Dict[str, Path]
    sizes: Dict[str, Optional[int]]
    missing: List[str]

    @property
    def complete(self) -> bool:
        return not self.missing

    def filename(self, role: str) -> str:
        path = self.files.get(role)
        if path is not None:
            return path.name
        return expected_filename(role, self.version)


@dataclass
class DiscoveryResult:
    nvidia_dir: Path
    bundles: List[Bundle]
    errors: List[str] = field(default_factory=list)


@dataclass
class BundleValidation:
    bundle: Bundle
    gsp: Optional[ElfFirmwareInfo] = None
    bootloader: Optional[BootloaderInfo] = None
    booter_load: Optional[BooterInfo] = None
    booter_unload: Optional[BooterInfo] = None
    errors: List[str] = field(default_factory=list)

    @property
    def valid(self) -> bool:
        return self.bundle.complete and not self.errors


def expected_filename(role: str, version: str) -> str:
    return "{}-{}.bin".format(role, version)


def known_chips_text() -> str:
    return ", ".join(KNOWN_CHIPS)


def version_sort_key(version: str) -> Tuple[Tuple[int, object], ...]:
    """Natural sort key so that 9 sorts before 10 within dotted versions."""
    parts = VERSION_PART_RE.split(version)
    return tuple(
        (0, int(part)) if part.isdigit() else (1, part)
        for part in parts
        if part
    )


def chip_sort_key(chip: str) -> Tuple[int, int, str]:
    try:
        return (0, KNOWN_CHIPS.index(chip), "")
    except ValueError:
        return (1, 0, chip)


def resolve_nvidia_dir(path_value: str) -> Path:
    """Resolve a firmware root (containing nvidia/) or an nvidia/ directory."""
    try:
        path = Path(path_value)
        if not path.exists():
            raise FirmwareToolError(
                "directory does not exist: {}".format(path)
            )
        if not path.is_dir():
            raise FirmwareToolError(
                "not a directory: {}".format(path)
            )

        nested = path / "nvidia"
        try:
            if nested.is_dir():
                return nested
        except OSError as exc:
            raise FirmwareToolError(
                "cannot access {}: {}".format(nested, exc)
            )

        # The path may itself be an nvidia/ directory. Check for the usual
        # <chip>/gsp layout, and also accept a directory explicitly named
        # "nvidia" (which may simply have no bundles yet).
        if path.name.lower() == "nvidia" or _contains_chip_gsp_dir(path):
            return path

        raise FirmwareToolError(
            "{} is neither a firmware root containing an nvidia/ directory "
            "nor an nvidia/ directory with <chip>/gsp/ subdirectories".format(path)
        )
    except FirmwareToolError:
        raise
    except OSError as exc:
        raise FirmwareToolError(
            "cannot access {}: {}".format(path_value, exc)
        )


def _contains_chip_gsp_dir(nvidia_dir: Path) -> bool:
    try:
        with os.scandir(str(nvidia_dir)) as entries:
            for entry in entries:
                try:
                    if not entry.is_dir(follow_symlinks=True):
                        continue
                    if (Path(entry.path) / "gsp").is_dir():
                        return True
                except OSError:
                    continue
    except OSError:
        return False
    return False


def discover_bundles(path_value: str) -> DiscoveryResult:
    """Discover all <chip>/gsp/ bundles under a firmware root or nvidia/ dir."""
    nvidia_dir = resolve_nvidia_dir(path_value)
    result = DiscoveryResult(nvidia_dir=nvidia_dir, bundles=[])

    try:
        with os.scandir(str(nvidia_dir)) as entries:
            chip_entries = sorted(list(entries), key=lambda item: item.name)
    except OSError as exc:
        raise FirmwareToolError(
            "cannot read directory {}: {}".format(nvidia_dir, exc)
        )

    for chip_entry in chip_entries:
        try:
            if not chip_entry.is_dir(follow_symlinks=True):
                continue
        except OSError as exc:
            result.errors.append(
                "cannot access {}: {}".format(chip_entry.path, exc)
            )
            continue

        gsp_dir = Path(chip_entry.path) / "gsp"
        try:
            if not gsp_dir.is_dir():
                continue
        except OSError as exc:
            result.errors.append(
                "cannot access {}: {}".format(gsp_dir, exc)
            )
            continue

        try:
            with os.scandir(str(gsp_dir)) as gsp_entries:
                file_entries = sorted(list(gsp_entries), key=lambda item: item.name)
        except OSError as exc:
            result.errors.append(
                "cannot read directory {}: {}".format(gsp_dir, exc)
            )
            continue

        versions: Dict[
            str, Dict[str, Tuple[Path, Optional[int]]]
        ] = {}

        for file_entry in file_entries:
            match = BUNDLE_FILE_RE.match(file_entry.name)
            if not match:
                continue
            role, version = match.group(1), match.group(2)
            try:
                if not file_entry.is_file(follow_symlinks=True):
                    continue
            except OSError as exc:
                result.errors.append(
                    "cannot access {}: {}".format(file_entry.path, exc)
                )
                continue

            file_path = Path(file_entry.path)
            size: Optional[int]
            try:
                size = os.stat(file_entry.path, follow_symlinks=True).st_size
            except OSError as exc:
                size = None
                result.errors.append(
                    "cannot stat {}: {}".format(file_path, exc)
                )

            versions.setdefault(version, {})[role] = (file_path, size)

        for version, role_map in versions.items():
            files = {role: role_map[role][0] for role in role_map}
            sizes = {role: role_map[role][1] for role in role_map}
            missing = [
                expected_filename(role, version)
                for role in FIRMWARE_ROLES
                if role not in files
            ]
            result.bundles.append(
                Bundle(
                    chip=chip_entry.name,
                    version=version,
                    gsp_dir=gsp_dir,
                    files=files,
                    sizes=sizes,
                    missing=missing,
                )
            )

    result.bundles.sort(
        key=lambda bundle: (
            chip_sort_key(bundle.chip),
            version_sort_key(bundle.version),
            bundle.version,
        )
    )
    return result


def filter_bundles(
    bundles: Sequence[Bundle],
    chip: Optional[str],
    version: Optional[str],
) -> List[Bundle]:
    selected: List[Bundle] = []
    for bundle in bundles:
        if chip is not None and bundle.chip != chip:
            continue
        if version is not None and bundle.version != version:
            continue
        selected.append(bundle)
    return selected


def no_bundles_message(
    nvidia_dir: Path,
    chip: Optional[str],
    version: Optional[str],
) -> str:
    filters: List[str] = []
    if chip is not None:
        filters.append("chip={}".format(chip))
    if version is not None:
        filters.append("version={}".format(version))
    filter_text = " matching " + ", ".join(filters) if filters else ""
    return (
        "no GSP firmware bundles found in {}{}\n"
        "Known chips: {}".format(nvidia_dir, filter_text, known_chips_text())
    )


def _require_range(offset: int, size: int, limit: int, what: str) -> None:
    if (
        offset < 0
        or size < 0
        or offset > limit
        or size > limit - offset
    ):
        raise ValidationError(
            "{} offset/size {}+{} is outside the valid range (limit {} bytes)".format(
                what, offset, size, limit
            )
        )


def _read_u32(data: bytes, offset: int, what: str) -> int:
    if offset < 0 or offset > len(data) - 4:
        raise ValidationError(
            "{}: u32 at file offset {} is outside the file ({} bytes)".format(
                what, offset, len(data)
            )
        )
    return struct.unpack_from("<I", data, offset)[0]


def parse_bin_container(data: bytes) -> BinHeader:
    """Validate the common 24-byte BIN container header."""
    file_size = len(data)
    if file_size < BIN_HEADER_SIZE:
        raise ValidationError(
            "file is too small for the 24-byte BIN header ({} bytes)".format(
                file_size
            )
        )

    (
        magic,
        version,
        bin_size,
        header_offset,
        data_offset,
        data_size,
    ) = struct.unpack_from("<6I", data, 0)

    if version == 0:
        raise ValidationError("BIN header bin_ver is 0")
    if data_size == 0:
        raise ValidationError("BIN header data_size is 0")
    if data_offset < BIN_HEADER_SIZE:
        raise ValidationError(
            "BIN header data_offset {} overlaps the 24-byte header".format(
                data_offset
            )
        )
    if data_offset > file_size or data_size > file_size - data_offset:
        raise ValidationError(
            "BIN data segment (offset {}, size {}) exceeds file size {} bytes".format(
                data_offset, data_size, file_size
            )
        )
    if header_offset > file_size - 4:
        raise ValidationError(
            "BIN header_offset {} does not leave 4 bytes inside the file "
            "({} bytes)".format(header_offset, file_size)
        )
    if bin_size != 0 and bin_size > file_size:
        raise ValidationError(
            "BIN header bin_size {} exceeds file size {} bytes".format(
                bin_size, file_size
            )
        )

    return BinHeader(
        magic=magic,
        version=version,
        bin_size=bin_size,
        header_offset=header_offset,
        data_offset=data_offset,
        data_size=data_size,
    )


def parse_gsp_elf(data: bytes) -> ElfFirmwareInfo:
    """Validate the ELF64 .fwimage container and return section information."""
    file_size = len(data)
    if file_size < ELF_HEADER_SIZE:
        raise ValidationError(
            "file is too small for an ELF64 header ({} bytes)".format(file_size)
        )
    if data[0:4] != b"\x7fELF":
        raise ValidationError("bad ELF magic (expected \\x7fELF)")
    if data[4] != 2:
        raise ValidationError(
            "ELF EI_CLASS is {} (expected 2 for ELF64)".format(data[4])
        )
    if data[5] != 1:
        raise ValidationError(
            "ELF EI_DATA is {} (expected 1 for little-endian)".format(data[5])
        )

    e_shoff = struct.unpack_from("<Q", data, 0x28)[0]
    e_shentsize = struct.unpack_from("<H", data, 0x3A)[0]
    e_shnum = struct.unpack_from("<H", data, 0x3C)[0]
    e_shstrndx = struct.unpack_from("<H", data, 0x3E)[0]

    if e_shentsize != ELF_SECTION_HEADER_SIZE:
        raise ValidationError(
            "ELF e_shentsize is {} (expected 64)".format(e_shentsize)
        )
    if e_shnum == 0:
        raise ValidationError("ELF has no section headers (e_shnum is 0)")
    if e_shstrndx == 0 or e_shstrndx >= e_shnum:
        raise ValidationError(
            "ELF e_shstrndx {} is invalid for e_shnum {}".format(
                e_shstrndx, e_shnum
            )
        )
    if e_shoff < ELF_HEADER_SIZE:
        raise ValidationError(
            "ELF e_shoff {} overlaps the ELF header".format(e_shoff)
        )
    _require_range(
        e_shoff,
        e_shnum * ELF_SECTION_HEADER_SIZE,
        file_size,
        "ELF section header table",
    )

    raw_sections: List[Tuple[int, int, int]] = []
    for index in range(e_shnum):
        base = e_shoff + index * ELF_SECTION_HEADER_SIZE
        sh_name = struct.unpack_from("<I", data, base)[0]
        sh_offset = struct.unpack_from("<Q", data, base + 0x18)[0]
        sh_size = struct.unpack_from("<Q", data, base + 0x20)[0]
        raw_sections.append((sh_name, sh_offset, sh_size))

    for index, (_sh_name, sh_offset, sh_size) in enumerate(raw_sections):
        _require_range(
            sh_offset,
            sh_size,
            file_size,
            "ELF section {} data".format(index),
        )

    _shstr_name, shstr_offset, shstr_size = raw_sections[e_shstrndx]
    if shstr_size == 0:
        raise ValidationError("ELF section name string table is empty")
    _require_range(
        shstr_offset,
        shstr_size,
        file_size,
        "ELF section name string table",
    )
    shstrtab = data[shstr_offset : shstr_offset + shstr_size]

    named_sections: List[Tuple[str, int]] = []
    for index, (sh_name, _sh_offset, sh_size) in enumerate(raw_sections):
        if sh_name >= shstr_size:
            raise ValidationError(
                "ELF section {} sh_name {} is outside the section name table "
                "(size {})".format(index, sh_name, shstr_size)
            )
        name_end = shstrtab.find(b"\x00", sh_name)
        if name_end < 0:
            raise ValidationError(
                "ELF section {} name is not NUL-terminated in the section "
                "name table".format(index)
            )
        name = shstrtab[sh_name:name_end].decode("utf-8", errors="replace")
        named_sections.append((name, sh_size))

    fwimage_sections = [
        (name, size)
        for name, size in named_sections
        if name == ".fwimage"
    ]
    signature_sections = [
        (name, size)
        for name, size in named_sections
        if name.startswith(".fwsignature_")
    ]

    if not any(size > 0 for _name, size in fwimage_sections):
        raise ValidationError(
            "ELF has no nonempty .fwimage section"
        )
    if not any(size > 0 for _name, size in signature_sections):
        raise ValidationError(
            "ELF has no nonempty .fwsignature_* section"
        )

    return ElfFirmwareInfo(
        fwimage_sections=fwimage_sections,
        signature_sections=signature_sections,
    )


def parse_bootloader(data: bytes) -> BootloaderInfo:
    """Validate bootloader-<ver>.bin: BIN container + RM_RISCV_UCODE_DESC."""
    bin_header = parse_bin_container(data)
    file_size = len(data)
    desc_offset = bin_header.header_offset

    if desc_offset > file_size - BOOTLOADER_DESC_MIN_SIZE:
        raise ValidationError(
            "RM_RISCV_UCODE_DESC at header_offset {} requires 76 bytes "
            "inside the file ({} bytes)".format(desc_offset, file_size)
        )

    fields = struct.unpack_from(
        "<{}I".format(BOOTLOADER_DESC_U32_COUNT), data, desc_offset
    )
    (
        descriptor_version,
        bootloader_offset,
        bootloader_size,
        bootloader_param_offset,
        bootloader_param_size,
        riscv_elf_offset,
        riscv_elf_size,
        app_version,
        manifest_offset,
        manifest_size,
        monitor_data_offset,
        monitor_data_size,
        monitor_code_offset,
        monitor_code_size,
    ) = fields[:14]

    if descriptor_version < 1 or descriptor_version > 7:
        raise ValidationError(
            "RM_RISCV_UCODE_DESC version {} is outside the supported range 1..7".format(
                descriptor_version
            )
        )

    _require_range(
        manifest_offset,
        manifest_size,
        bin_header.data_size,
        "bootloader manifest (relative to data segment)",
    )
    _require_range(
        monitor_data_offset,
        monitor_data_size,
        bin_header.data_size,
        "bootloader monitor data (relative to data segment)",
    )
    _require_range(
        monitor_code_offset,
        monitor_code_size,
        bin_header.data_size,
        "bootloader monitor code (relative to data segment)",
    )

    return BootloaderInfo(
        bin_header=bin_header,
        descriptor_version=descriptor_version,
        bootloader_offset=bootloader_offset,
        bootloader_size=bootloader_size,
        bootloader_param_offset=bootloader_param_offset,
        bootloader_param_size=bootloader_param_size,
        riscv_elf_offset=riscv_elf_offset,
        riscv_elf_size=riscv_elf_size,
        app_version=app_version,
        manifest_offset=manifest_offset,
        manifest_size=manifest_size,
        monitor_data_offset=monitor_data_offset,
        monitor_data_size=monitor_data_size,
        monitor_code_offset=monitor_code_offset,
        monitor_code_size=monitor_code_size,
    )


def parse_booter(data: bytes) -> BooterInfo:
    """Validate booter_load/unload-<ver>.bin: BIN + HS v2 + load header."""
    bin_header = parse_bin_container(data)
    file_size = len(data)
    hs_offset = bin_header.header_offset

    if hs_offset > file_size - HS_HEADER_SIZE:
        raise ValidationError(
            "HS header v2 at header_offset {} requires 36 bytes inside the "
            "file ({} bytes)".format(hs_offset, file_size)
        )

    (
        sig_prod_offset,
        sig_prod_size,
        patch_loc,
        patch_sig,
        meta_data_offset,
        meta_data_size,
        num_sig_offset,
        load_header_offset,
        load_header_size,
    ) = struct.unpack_from("<9I", data, hs_offset)

    if num_sig_offset == 0:
        raise ValidationError("HS header num_sig offset is 0")

    # patch_loc, patch_sig, and num_sig are file offsets to u32 values.
    for field_name, value_offset in (
        ("patch_loc", patch_loc),
        ("patch_sig", patch_sig),
        ("num_sig", num_sig_offset),
    ):
        if value_offset > file_size - 4:
            raise ValidationError(
                "HS header {} offset {} does not leave 4 bytes inside the "
                "file ({} bytes)".format(field_name, value_offset, file_size)
            )

    _require_range(
        sig_prod_offset,
        sig_prod_size,
        file_size,
        "HS signature product",
    )

    if meta_data_offset > file_size - 12:
        raise ValidationError(
            "HS metadata offset {} requires at least 12 bytes inside the "
            "file ({} bytes)".format(meta_data_offset, file_size)
        )
    if meta_data_size < 12:
        raise ValidationError(
            "HS metadata size {} is smaller than 12 bytes".format(meta_data_size)
        )

    patch_loc_value = _read_u32(data, patch_loc, "patch_loc value")
    patch_sig_value = _read_u32(data, patch_sig, "patch_sig value")
    num_sig_value = _read_u32(data, num_sig_offset, "num_sig value")

    if num_sig_offset <= HS_NUM_SIG_COMPACT_MAX:
        # Compact count-style HS header: num_sig is the signature count and
        # the u32 stored at that offset confirms it.
        if num_sig_value != num_sig_offset:
            raise ValidationError(
                "HS num_sig field is {} but the u32 at that offset is {}".format(
                    num_sig_offset, num_sig_value
                )
            )
        num_sig_count = num_sig_offset
        if sig_prod_size < num_sig_count:
            raise ValidationError(
                "HS sig_prod_size {} is smaller than signature count {}".format(
                    sig_prod_size, num_sig_count
                )
            )
    else:
        # Standard NVIDIA HS header: num_sig is a file offset to the u32
        # signature count.
        if num_sig_value == 0:
            raise ValidationError("HS signature count at num_sig is 0")
        if sig_prod_size < num_sig_value:
            raise ValidationError(
                "HS sig_prod_size {} is smaller than signature count {}".format(
                    sig_prod_size, num_sig_value
                )
            )
        num_sig_count = num_sig_value

    if sig_prod_offset + patch_sig_value >= file_size:
        raise ValidationError(
            "HS sig_prod_offset {} + patch_sig_value {} is not inside the "
            "file ({} bytes)".format(
                sig_prod_offset, patch_sig_value, file_size
            )
        )

    fuse, engine, ucode = struct.unpack_from("<3I", data, meta_data_offset)

    if load_header_offset > file_size - HS_LOAD_HEADER_SIZE:
        raise ValidationError(
            "HS load header at header_offset2 {} requires 20 bytes inside "
            "the file ({} bytes)".format(load_header_offset, file_size)
        )

    (
        os_code_offset,
        os_code_size,
        os_data_offset,
        os_data_size,
        num_apps,
    ) = struct.unpack_from("<5I", data, load_header_offset)

    if num_apps < 1:
        raise ValidationError("HS load header num_apps is 0")
    if (
        HS_APP_HEADER_SIZE * num_apps
        > file_size - load_header_offset - HS_LOAD_HEADER_SIZE
    ):
        raise ValidationError(
            "HS load header at {} with {} app(s) does not fit inside the "
            "file ({} bytes)".format(load_header_offset, num_apps, file_size)
        )

    app0_offset = load_header_offset + HS_LOAD_HEADER_SIZE
    app_offset, app_size, app_data_offset, app_data_size = struct.unpack_from(
        "<4I", data, app0_offset
    )

    _require_range(
        app_offset,
        app_size,
        bin_header.data_size,
        "app[0] code (relative to data segment)",
    )
    _require_range(
        os_code_offset,
        os_code_size,
        bin_header.data_size,
        "OS code (relative to data segment)",
    )
    _require_range(
        os_data_offset,
        os_data_size,
        bin_header.data_size,
        "OS data (relative to data segment)",
    )

    if app_size == 0:
        raise ValidationError("app[0] code size is 0")
    if os_data_size == 0:
        raise ValidationError("OS data size is 0")
    if patch_loc_value < os_data_offset:
        raise ValidationError(
            "patch_loc value {} is below os_data_offset {}".format(
                patch_loc_value, os_data_offset
            )
        )
    if patch_loc_value > bin_header.data_size:
        raise ValidationError(
            "patch_loc value {} exceeds data_size {}".format(
                patch_loc_value, bin_header.data_size
            )
        )

    return BooterInfo(
        bin_header=bin_header,
        signature_product_offset=sig_prod_offset,
        signature_product_size=sig_prod_size,
        patch_loc_offset=patch_loc,
        patch_sig_offset=patch_sig,
        patch_loc_value=patch_loc_value,
        patch_sig_value=patch_sig_value,
        meta_data_offset=meta_data_offset,
        meta_data_size=meta_data_size,
        fuse=fuse,
        engine=engine,
        ucode=ucode,
        num_sig_offset=num_sig_offset,
        num_sig_count=num_sig_count,
        header_offset=load_header_offset,
        header_size=load_header_size,
        os_code_offset=os_code_offset,
        os_code_size=os_code_size,
        os_data_offset=os_data_offset,
        os_data_size=os_data_size,
        num_apps=num_apps,
        app_offset=app_offset,
        app_size=app_size,
        app_data_offset=app_data_offset,
        app_data_size=app_data_size,
    )


def _read_bundle_file(bundle: Bundle, role: str) -> bytes:
    path = bundle.files[role]
    try:
        with open(str(path), "rb") as handle:
            return handle.read()
    except OSError as exc:
        raise ValidationError(
            "cannot read {}: {}".format(path, exc)
        )


def validate_bundle(bundle: Bundle) -> BundleValidation:
    """Parse and validate every file in a complete bundle."""
    result = BundleValidation(bundle=bundle)
    if not bundle.complete:
        result.errors.append(
            "incomplete bundle; missing: {}".format(", ".join(bundle.missing))
        )
        return result

    for role in FIRMWARE_ROLES:
        try:
            data = _read_bundle_file(bundle, role)
            if role == "gsp":
                result.gsp = parse_gsp_elf(data)
            elif role == "bootloader":
                result.bootloader = parse_bootloader(data)
            elif role == "booter_load":
                result.booter_load = parse_booter(data)
            elif role == "booter_unload":
                result.booter_unload = parse_booter(data)
        except (ValidationError, OSError, struct.error, MemoryError) as exc:
            result.errors.append("{}: {}".format(bundle.filename(role), exc))

    return result


def print_listing(result: DiscoveryResult) -> None:
    print("Known chips: {}".format(known_chips_text()))
    print("Firmware directory: {}".format(result.nvidia_dir))
    if not result.bundles:
        print("No GSP firmware bundles found.")
        return

    print("Found {} bundle(s):".format(len(result.bundles)))
    for bundle in result.bundles:
        status = "COMPLETE" if bundle.complete else "INCOMPLETE"
        suffix = ""
        if bundle.missing:
            suffix = " (missing: {})".format(", ".join(bundle.missing))
        print("")
        print("{} {}: {}{}".format(bundle.chip, bundle.version, status, suffix))
        for role in FIRMWARE_ROLES:
            filename = bundle.filename(role)
            if role in bundle.files:
                size = bundle.sizes.get(role)
                if size is None:
                    size_text = "size unavailable"
                else:
                    size_text = "{} bytes".format(size)
                print("  {}: {}".format(filename, size_text))
            else:
                print("  {}: MISSING".format(filename))


def print_validation_report(report: BundleValidation) -> None:
    bundle = report.bundle
    prefix = "{} {}".format(bundle.chip, bundle.version)

    if not bundle.complete:
        missing_text = ", ".join(bundle.missing)
        print("{}: INCOMPLETE (missing: {})".format(prefix, missing_text))
        print(
            "error: {}: incomplete bundle; missing: {}".format(
                prefix, missing_text
            ),
            file=sys.stderr,
        )
        return

    status = "VALID" if report.valid else "INVALID"
    print("{}: {}".format(prefix, status))

    if report.gsp is not None:
        sections = report.gsp.fwimage_sections + report.gsp.signature_sections
        section_text = ", ".join(
            "{}={} bytes".format(name, size) for name, size in sections
        )
        print("  gsp ELF: {}".format(section_text))

    if report.bootloader is not None:
        info = report.bootloader
        print(
            "  bootloader: version={} appVersion={} "
            "monitorDataOffset={} monitorDataSize={} "
            "monitorCodeOffset={} monitorCodeSize={} "
            "manifestOffset={} manifestSize={} data_size={}".format(
                info.descriptor_version,
                info.app_version,
                info.monitor_data_offset,
                info.monitor_data_size,
                info.monitor_code_offset,
                info.monitor_code_size,
                info.manifest_offset,
                info.manifest_size,
                info.bin_header.data_size,
            )
        )

    for role, info in (
        ("booter_load", report.booter_load),
        ("booter_unload", report.booter_unload),
    ):
        if info is None:
            continue
        print(
            "  {}: fuse={} (0x{:08x}) engine={} (0x{:08x}) "
            "ucode={} (0x{:08x}) meta_data_size={} data_size={} "
            "num_sig={} sig_prod_size={} os_code_offset={} "
            "os_code_size={} os_data_offset={} os_data_size={} "
            "app0_offset={} app0_size={} patch_loc={}".format(
                role,
                info.fuse,
                info.fuse,
                info.engine,
                info.engine,
                info.ucode,
                info.ucode,
                info.meta_data_size,
                info.bin_header.data_size,
                info.num_sig_count,
                info.signature_product_size,
                info.os_code_offset,
                info.os_code_size,
                info.os_data_offset,
                info.os_data_size,
                info.app_offset,
                info.app_size,
                info.patch_loc_value,
            )
        )

    for error in report.errors:
        print("error: {}: {}".format(prefix, error), file=sys.stderr)


def cmd_list(args: argparse.Namespace) -> int:
    try:
        result = discover_bundles(args.dir)
    except FirmwareToolError as exc:
        print("error: {}".format(exc), file=sys.stderr)
        return 1

    print_listing(result)
    for error in result.errors:
        print("error: {}".format(error), file=sys.stderr)
    return 1 if result.errors else 0


def cmd_validate(args: argparse.Namespace) -> int:
    try:
        result = discover_bundles(args.dir)
    except FirmwareToolError as exc:
        print("error: {}".format(exc), file=sys.stderr)
        return 1

    for error in result.errors:
        print("error: {}".format(error), file=sys.stderr)

    selected = filter_bundles(result.bundles, args.chip, args.version)
    if not selected:
        print(
            "error: {}".format(
                no_bundles_message(result.nvidia_dir, args.chip, args.version)
            ),
            file=sys.stderr,
        )
        return 1

    reports = [validate_bundle(bundle) for bundle in selected]
    for report in reports:
        print_validation_report(report)

    failed = [report for report in reports if not report.valid]
    if failed or result.errors:
        summary = "{} of {} selected bundle(s) are incomplete or invalid".format(
            len(failed), len(reports)
        )
        if result.errors:
            summary += "; firmware discovery reported errors"
        print("error: validation failed: {}".format(summary), file=sys.stderr)
        return 1

    print("All {} selected bundle(s) are valid.".format(len(reports)))
    return 0


def _build_install_operations(
    reports: Sequence[BundleValidation],
    root_value: str,
) -> List[Tuple[Path, Path, str]]:
    nvidia_target = Path(root_value) / "nvidia"
    operations: List[Tuple[Path, Path, str]] = []
    for report in reports:
        bundle = report.bundle
        for role in FIRMWARE_ROLES:
            source = bundle.files[role]
            destination = nvidia_target / bundle.chip / "gsp" / source.name
            operations.append((source, destination, role))
    return operations


def cmd_install(args: argparse.Namespace) -> int:
    try:
        result = discover_bundles(args.source)
    except FirmwareToolError as exc:
        print("error: {}".format(exc), file=sys.stderr)
        print(
            "error: install aborted: no files were copied.",
            file=sys.stderr,
        )
        return 1

    if result.errors:
        for error in result.errors:
            print("error: {}".format(error), file=sys.stderr)
        print(
            "error: install aborted: firmware discovery reported errors; "
            "no files were copied.",
            file=sys.stderr,
        )
        return 1

    selected = filter_bundles(result.bundles, args.chip, args.version)
    if not selected:
        print(
            "error: {}".format(
                no_bundles_message(result.nvidia_dir, args.chip, args.version)
            ),
            file=sys.stderr,
        )
        print(
            "error: install aborted: no files were copied.",
            file=sys.stderr,
        )
        return 1

    # Validate every selected bundle before touching the destination tree.
    reports = [validate_bundle(bundle) for bundle in selected]
    failed = [report for report in reports if not report.valid]
    if failed:
        for report in failed:
            bundle = report.bundle
            prefix = "{} {}".format(bundle.chip, bundle.version)
            if not bundle.complete:
                print(
                    "error: {}: incomplete bundle; missing: {}".format(
                        prefix, ", ".join(bundle.missing)
                    ),
                    file=sys.stderr,
                )
            else:
                for error in report.errors:
                    print(
                        "error: {}: {}".format(prefix, error),
                        file=sys.stderr,
                    )
        print(
            "error: install aborted: validation failed; no files were copied.",
            file=sys.stderr,
        )
        return 1

    root_value = args.root if args.root is not None else DEFAULT_INSTALL_ROOT
    operations = _build_install_operations(reports, root_value)

    directory_conflicts: List[Path] = []
    existing_conflicts: List[Path] = []
    existed_before: Dict[Path, bool] = {}
    for _source, destination, _role in operations:
        exists = os.path.lexists(str(destination))
        existed_before[destination] = exists
        if not exists:
            continue
        if os.path.isdir(str(destination)):
            directory_conflicts.append(destination)
        elif not args.force:
            existing_conflicts.append(destination)

    if directory_conflicts:
        for destination in directory_conflicts:
            print(
                "error: destination path is a directory: {}".format(
                    destination
                ),
                file=sys.stderr,
            )
        print(
            "error: install aborted: no files were copied.",
            file=sys.stderr,
        )
        return 1

    if existing_conflicts:
        for destination in existing_conflicts:
            print(
                "error: refusing to overwrite existing file (use --force): "
                "{}".format(destination),
                file=sys.stderr,
            )
        print(
            "error: install aborted: no files were copied.",
            file=sys.stderr,
        )
        return 1

    # Stage all copies as temporary files first so validation and overwrite
    # checks happen before any destination firmware file is created/replaced.
    staged: List[Tuple[Path, Path, Path, str]] = []
    try:
        for source, destination, role in operations:
            destination.parent.mkdir(parents=True, exist_ok=True)
            fd, temp_name = tempfile.mkstemp(
                prefix=".gsp-firmware-",
                suffix=".tmp",
                dir=str(destination.parent),
            )
            os.close(fd)
            temp_path = Path(temp_name)
            staged.append((temp_path, source, destination, role))
            shutil.copyfile(str(source), str(temp_path))
            try:
                shutil.copymode(str(source), str(temp_path))
            except OSError:
                # Permissions are best-effort; the firmware bytes are what
                # matter for the build.
                pass
    except OSError as exc:
        for temp_path, _source, _destination, _role in staged:
            try:
                if temp_path.exists():
                    temp_path.unlink()
            except OSError:
                pass
        print(
            "error: failed to stage firmware files for installation: {}".format(
                exc
            ),
            file=sys.stderr,
        )
        print(
            "error: install aborted: no destination files were copied.",
            file=sys.stderr,
        )
        return 1

    installed = 0
    try:
        for temp_path, source, destination, role in staged:
            os.replace(str(temp_path), str(destination))
            installed += 1
    except OSError as exc:
        for temp_path, _source, _destination, _role in staged:
            try:
                if temp_path.exists():
                    temp_path.unlink()
            except OSError:
                pass
        print(
            "error: failed while installing firmware files: {}".format(exc),
            file=sys.stderr,
        )
        return 1

    nvidia_target = Path(root_value) / "nvidia"
    print(
        "Copied {} firmware file(s) to {}:".format(
            installed, nvidia_target
        )
    )
    for _temp_path, source, destination, _role in staged:
        overwritten = " (overwrote existing)" if existed_before[destination] else ""
        print("  {} -> {}{}".format(source, destination, overwritten))

    print(
        "NOTE: NVIDIA GSP firmware is NVIDIA-proprietary. Use it only for "
        "the user's own machine and only if you are entitled to use it. "
        "This tool does not download or redistribute firmware."
    )
    return 0


def build_parser() -> argparse.ArgumentParser:
    epilog = (
        "Known chips: {known}\n"
        "Expected layout: <root>/nvidia/<chip>/gsp/{{gsp,bootloader,"
        "booter_load,booter_unload}}-<version>.bin\n"
        "Any chip directory actually present is accepted. Firmware is "
        "NVIDIA-proprietary and is not bundled or downloaded by this tool."
    ).format(known=known_chips_text())

    parser = argparse.ArgumentParser(
        prog="gsp-firmware.py",
        description=(
            "Discover, validate, and install user-supplied NVIDIA-signed GSP "
            "firmware bundles (linux-firmware/nvidia or NVIDIA driver layout)."
        ),
        epilog=epilog,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    subparsers = parser.add_subparsers(dest="command", metavar="COMMAND")
    subparsers.required = True

    list_parser = subparsers.add_parser(
        "list",
        help="list discovered chip/version bundles, sizes, and missing files",
        description=(
            "Discover all <chip>/gsp/ directories and firmware versions. "
            "DIR may be a firmware root containing nvidia/ or the nvidia/ "
            "directory itself."
        ),
    )
    list_parser.add_argument("dir", metavar="DIR", help="firmware root or nvidia/ directory")
    list_parser.set_defaults(func=cmd_list)

    validate_parser = subparsers.add_parser(
        "validate",
        help="parse and validate selected firmware bundles",
        description=(
            "Validate every selected complete bundle (ELF64 .fwimage/.fwsignature_*, "
            "bootloader RM_RISCV_UCODE_DESC, and booter HS v2/load headers). "
            "Incomplete or invalid bundles cause a nonzero exit."
        ),
    )
    validate_parser.add_argument("dir", metavar="DIR", help="firmware root or nvidia/ directory")
    validate_parser.add_argument(
        "--chip", metavar="CHIP", help="only select this chip directory (e.g. ga102)"
    )
    validate_parser.add_argument(
        "--version", metavar="VER", help="only select this firmware version (e.g. 570.144)"
    )
    validate_parser.set_defaults(func=cmd_validate)

    install_parser = subparsers.add_parser(
        "install",
        help="validate and copy bundles into the OS firmware tree",
        description=(
            "Validate all selected bundles before copying anything, then "
            "install the four files per bundle under <root>/nvidia/<chip>/gsp/. "
            "Existing files are never overwritten without --force."
        ),
    )
    install_parser.add_argument(
        "--from",
        dest="source",
        metavar="DIR",
        required=True,
        help="source firmware root or nvidia/ directory",
    )
    install_parser.add_argument(
        "--root",
        metavar="PATH",
        default=None,
        help="destination firmware root (default: {})".format(DEFAULT_INSTALL_ROOT),
    )
    install_parser.add_argument(
        "--chip", metavar="CHIP", help="only install this chip directory (e.g. ga102)"
    )
    install_parser.add_argument(
        "--version", metavar="VER", help="only install this firmware version (e.g. 570.144)"
    )
    install_parser.add_argument(
        "--force",
        action="store_true",
        help="overwrite existing destination files",
    )
    install_parser.set_defaults(func=cmd_install)

    return parser


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        return int(args.func(args))
    except FirmwareToolError as exc:
        print("error: {}".format(exc), file=sys.stderr)
        return 1
    except OSError as exc:
        print("error: {}".format(exc), file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
