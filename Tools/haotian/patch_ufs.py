#!/usr/bin/env python3
"""Apply the two reviewed UFS wake-up patches to haotian's stock UFSDxe PE."""

from __future__ import annotations

import argparse
import hashlib
import struct
import sys
from dataclasses import dataclass
from pathlib import Path


STOCK_SHA256 = "0d94644da4e6ac5c5f0f18520a22a8b61c71ae5f69c36c0f2386dffc72101d95"
PATCHED_SHA256 = "b1211321bb379e6fe21de181778cebb22ee64c5477cbd1b285528868c1857b62"

IMAGE_BASE = 0
ENTRY_RVA = 0x1000
PE_OFFSET = 0xE58
OPTIONAL_HEADER_SIZE = 0xF0
SECTION_ALIGNMENT = 0x1000
FILE_ALIGNMENT = 0x1000
ORIGINAL_IMAGE_SIZE = 0x26000
PATCHED_IMAGE_SIZE = 0x27000
EXTRA_RVA = 0x26000
EXTRA_SIZE = 0x1000
EXTRA_CHARACTERISTICS = 0x60000020  # executable code, readable

SLEEP_PATCH_RVA = 0xAFA8
SLEEP_OLD = bytes.fromhex("b405009480fdff35")
SLEEP_NEW = bytes.fromhex("21008052fe050094")

LINK_WAKE_PATCH_RVA = 0x124A8
LINK_WAKE_OLD = bytes.fromhex("5afeff97")
LINK_WAKE_NEW = bytes.fromhex("d64e0014")
TRAMPOLINE_RVA = EXTRA_RVA

# Rebased from the known annibale helper after matching the surrounding
# haotian functions and call sites instruction-by-instruction.
TRAMPOLINE_WORDS = (
    0x2A1F03E9,  # mov   w9, wzr
    0x3912A409,  # strb  w9, [x0, #0x4a9]
    0x2A1F03E1,  # mov   w1, wzr
    0x97FFAC67,  # bl    0x111a8 (UFS link wake-up)
    0x35000080,  # cbnz  w0, 0x26020
    0xAA1303E0,  # mov   x0, x19
    0x97FFAF7E,  # bl    0x11e10 (original init call)
    0x17FFB124,  # b     0x124ac (success continuation)
    0x2A0003F6,  # mov   w22, w0
    0x528008E1,  # mov   w1, #0x47
    0x17FFB15A,  # b     0x12590 (original error path)
)
TRAMPOLINE = struct.pack("<11I", *TRAMPOLINE_WORDS)


class PatchError(Exception):
    """Input PE does not match the audited stock or patched layout."""


@dataclass(frozen=True)
class Section:
    name: str
    virtual_size: int
    virtual_address: int
    raw_size: int
    raw_pointer: int
    characteristics: int
    header_offset: int


@dataclass(frozen=True)
class PeImage:
    data: bytes
    pe_offset: int
    optional_offset: int
    section_table_offset: int
    number_of_sections: int
    size_of_image: int
    image_base: int
    entry_rva: int
    section_alignment: int
    file_alignment: int
    sections: tuple[Section, ...]


def require(condition: bool, message: str) -> None:
    if not condition:
        raise PatchError(message)


def sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def parse_pe(data: bytes, label: str) -> PeImage:
    require(len(data) >= 0x40, f"{label}: file is too short for a DOS header")
    require(data[:2] == b"MZ", f"{label}: missing MZ signature")
    pe_offset = struct.unpack_from("<I", data, 0x3C)[0]
    require(pe_offset == PE_OFFSET, f"{label}: unexpected PE header offset 0x{pe_offset:x}")
    require(data[pe_offset : pe_offset + 4] == b"PE\0\0", f"{label}: invalid PE signature")

    machine, section_count = struct.unpack_from("<HH", data, pe_offset + 4)
    optional_size = struct.unpack_from("<H", data, pe_offset + 20)[0]
    require(machine == 0xAA64, f"{label}: expected AArch64 PE machine, got 0x{machine:04x}")
    require(optional_size == OPTIONAL_HEADER_SIZE, f"{label}: unexpected optional-header size")
    optional = pe_offset + 24
    require(struct.unpack_from("<H", data, optional)[0] == 0x20B, f"{label}: expected PE32+ header")

    image_base = struct.unpack_from("<Q", data, optional + 24)[0]
    entry_rva = struct.unpack_from("<I", data, optional + 16)[0]
    section_alignment, file_alignment = struct.unpack_from("<II", data, optional + 32)
    size_of_image = struct.unpack_from("<I", data, optional + 56)[0]
    size_of_headers = struct.unpack_from("<I", data, optional + 60)[0]
    require(image_base == IMAGE_BASE, f"{label}: unexpected image base 0x{image_base:x}")
    require(entry_rva == ENTRY_RVA, f"{label}: unexpected entry RVA 0x{entry_rva:x}")
    require(section_alignment == SECTION_ALIGNMENT, f"{label}: unexpected section alignment")
    require(file_alignment == FILE_ALIGNMENT, f"{label}: unexpected file alignment")
    require(size_of_headers == SECTION_ALIGNMENT, f"{label}: unexpected SizeOfHeaders")

    section_table = optional + optional_size
    require(section_table + section_count * 40 <= len(data), f"{label}: truncated section table")
    sections: list[Section] = []
    for index in range(section_count):
        header = section_table + index * 40
        name = data[header : header + 8].split(b"\0", 1)[0].decode("ascii", errors="strict")
        vsize, va, raw_size, raw_pointer = struct.unpack_from("<IIII", data, header + 8)
        characteristics = struct.unpack_from("<I", data, header + 36)[0]
        require(raw_pointer + raw_size <= len(data), f"{label}: {name} raw section exceeds file")
        sections.append(Section(name, vsize, va, raw_size, raw_pointer, characteristics, header))

    require(len(set(section.name for section in sections)) == len(sections), f"{label}: duplicate section name")
    return PeImage(
        data, pe_offset, optional, section_table, section_count, size_of_image,
        image_base, entry_rva, section_alignment, file_alignment, tuple(sections)
    )


def assert_section(section: Section, expected: tuple[str, int, int, int, int, int], label: str) -> None:
    got = (
        section.name, section.virtual_size, section.virtual_address,
        section.raw_size, section.raw_pointer, section.characteristics,
    )
    require(got == expected, f"{label}: section mismatch: expected {expected!r}, got {got!r}")


def va_to_file(pe: PeImage, rva: int, length: int = 4) -> int:
    for section in pe.sections:
        start = section.virtual_address
        end = start + max(section.virtual_size, section.raw_size)
        if start <= rva and rva + length <= end:
            offset = section.raw_pointer + rva - start
            require(offset + length <= len(pe.data), f"RVA 0x{rva:x} is outside file data")
            return offset
    raise PatchError(f"RVA 0x{rva:x} is not covered by a section")


def read_rva(pe: PeImage, rva: int, length: int) -> bytes:
    offset = va_to_file(pe, rva, length)
    return pe.data[offset : offset + length]


def write_rva(image: bytearray, pe: PeImage, rva: int, value: bytes) -> None:
    offset = va_to_file(pe, rva, len(value))
    image[offset : offset + len(value)] = value


def decode_branch_target(word: int, pc: int, link: bool) -> int:
    expected_opcode = 0x94000000 if link else 0x14000000
    require((word & 0xFC000000) == expected_opcode, f"RVA 0x{pc:x}: expected {'BL' if link else 'B'}")
    imm26 = word & 0x03FFFFFF
    if imm26 & (1 << 25):
        imm26 -= 1 << 26
    return pc + (imm26 << 2)


def assert_branch(pe: PeImage, rva: int, target: int, link: bool, label: str) -> None:
    word = struct.unpack("<I", read_rva(pe, rva, 4))[0]
    actual_target = decode_branch_target(word, rva, link)
    require(actual_target == target, f"{label}: branch at 0x{rva:x} targets 0x{actual_target:x}, expected 0x{target:x}")


def validate_stock(data: bytes) -> PeImage:
    require(sha256(data) == STOCK_SHA256, "stock UFSDxe SHA-256 does not match audited haotian binary")
    require(len(data) == ORIGINAL_IMAGE_SIZE, f"stock UFSDxe size is 0x{len(data):x}, expected 0x{ORIGINAL_IMAGE_SIZE:x}")
    pe = parse_pe(data, "stock UFSDxe")
    require(pe.number_of_sections == 3, "stock UFSDxe must have exactly three sections")
    require(pe.size_of_image == ORIGINAL_IMAGE_SIZE, "stock UFSDxe SizeOfImage changed")
    expected = (
        (".text", 0x20000, 0x1000, 0x20000, 0x1000, 0x60000020),
        (".data", 0x4000, 0x21000, 0x4000, 0x21000, 0xC0000040),
        (".reloc", 0x1000, 0x25000, 0x1000, 0x25000, 0x42000040),
    )
    for section, wanted in zip(pe.sections, expected, strict=True):
        assert_section(section, wanted, "stock UFSDxe")

    next_header = pe.section_table_offset + pe.number_of_sections * 40
    first_raw = min(section.raw_pointer for section in pe.sections)
    require(next_header + 40 <= first_raw, "no room for a fourth section header")
    require(not any(data[next_header : next_header + 40]), "new section-header slot is not empty")

    require(read_rva(pe, SLEEP_PATCH_RVA, len(SLEEP_OLD)) == SLEEP_OLD,
            "sleep-to-wakeup site bytes differ from audited stock")
    assert_branch(pe, SLEEP_PATCH_RVA, 0xC678, True, "stock sleep call")
    require(read_rva(pe, LINK_WAKE_PATCH_RVA, len(LINK_WAKE_OLD)) == LINK_WAKE_OLD,
            "link-wakeup call site bytes differ from audited stock")
    assert_branch(pe, LINK_WAKE_PATCH_RVA, 0x11E10, True, "stock link call")
    return pe


def build_patched(stock: bytes, stock_pe: PeImage) -> bytes:
    image = bytearray(stock)
    write_rva(image, stock_pe, SLEEP_PATCH_RVA, SLEEP_NEW)
    write_rva(image, stock_pe, LINK_WAKE_PATCH_RVA, LINK_WAKE_NEW)

    require(len(image) == ORIGINAL_IMAGE_SIZE, "stock length changed before appending helper")
    image.extend(bytes(EXTRA_SIZE))
    image[ORIGINAL_IMAGE_SIZE : ORIGINAL_IMAGE_SIZE + len(TRAMPOLINE)] = TRAMPOLINE

    header = stock_pe.section_table_offset + stock_pe.number_of_sections * 40
    section_header = bytearray(40)
    section_header[:8] = b".extra\0\0"
    struct.pack_into("<IIII", section_header, 8,
                     EXTRA_SIZE, EXTRA_RVA, EXTRA_SIZE, ORIGINAL_IMAGE_SIZE)
    struct.pack_into("<I", section_header, 36, EXTRA_CHARACTERISTICS)
    image[header : header + 40] = section_header
    struct.pack_into("<H", image, stock_pe.pe_offset + 6, 4)
    struct.pack_into("<I", image, stock_pe.optional_offset + 56, PATCHED_IMAGE_SIZE)
    return bytes(image)


def validate_patched(stock: bytes, patched: bytes) -> PeImage:
    stock_pe = validate_stock(stock)
    require(len(patched) == PATCHED_IMAGE_SIZE,
            f"patched UFSDxe size is 0x{len(patched):x}, expected 0x{PATCHED_IMAGE_SIZE:x}")
    require(sha256(patched) == PATCHED_SHA256, "patched UFSDxe SHA-256 does not match reproducible output")
    pe = parse_pe(patched, "patched UFSDxe")
    require(pe.number_of_sections == 4, "patched UFSDxe must have exactly four sections")
    require(pe.size_of_image == PATCHED_IMAGE_SIZE, "patched UFSDxe SizeOfImage is wrong")
    for section, wanted in zip(pe.sections[:3], stock_pe.sections, strict=True):
        assert_section(section, (
            wanted.name, wanted.virtual_size, wanted.virtual_address,
            wanted.raw_size, wanted.raw_pointer, wanted.characteristics,
        ), "patched UFSDxe original section")
    assert_section(pe.sections[3],
                   (".extra", EXTRA_SIZE, EXTRA_RVA, EXTRA_SIZE, ORIGINAL_IMAGE_SIZE,
                    EXTRA_CHARACTERISTICS), "patched UFSDxe")
    require(read_rva(pe, SLEEP_PATCH_RVA, len(SLEEP_NEW)) == SLEEP_NEW,
            "patched sleep-to-wakeup instruction bytes are wrong")
    require(read_rva(pe, LINK_WAKE_PATCH_RVA, len(LINK_WAKE_NEW)) == LINK_WAKE_NEW,
            "patched link-wakeup branch bytes are wrong")
    require(read_rva(pe, EXTRA_RVA, len(TRAMPOLINE)) == TRAMPOLINE,
            "patched helper machine code differs from audited trampoline")
    require(not any(read_rva(pe, EXTRA_RVA + len(TRAMPOLINE), EXTRA_SIZE - len(TRAMPOLINE))),
            "unexpected data follows the trampoline in .extra")

    assert_branch(pe, SLEEP_PATCH_RVA + 4, 0xC7A4, True, "patched wake call")
    assert_branch(pe, LINK_WAKE_PATCH_RVA, TRAMPOLINE_RVA, False, "patched helper jump")
    assert_branch(pe, EXTRA_RVA + 12, 0x111A8, True, "helper link wake-up call")
    assert_branch(pe, EXTRA_RVA + 24, 0x11E10, True, "helper init call")
    assert_branch(pe, EXTRA_RVA + 28, 0x124AC, False, "helper success continuation")
    assert_branch(pe, EXTRA_RVA + 40, 0x12590, False, "helper error continuation")

    # The executable payload must be exactly the two instruction edits, the
    # new helper page, and the PE metadata needed to register that page.
    allowed_ranges = [
        (SLEEP_PATCH_RVA, SLEEP_PATCH_RVA + len(SLEEP_NEW)),
        (LINK_WAKE_PATCH_RVA, LINK_WAKE_PATCH_RVA + len(LINK_WAKE_NEW)),
        (ORIGINAL_IMAGE_SIZE, PATCHED_IMAGE_SIZE),
        (pe.section_table_offset + 3 * 40, pe.section_table_offset + 4 * 40),
        (pe.pe_offset + 6, pe.pe_offset + 8),
        (pe.optional_offset + 56, pe.optional_offset + 60),
    ]
    for offset, (before, after) in enumerate(zip(stock, patched[:len(stock)], strict=True)):
        if before == after:
            continue
        require(any(start <= offset < end for start, end in allowed_ranges),
                f"unexpected changed byte at file offset 0x{offset:x}")
    return pe


def main() -> int:
    root = Path(__file__).resolve().parents[2]
    default_dir = root / "Binaries/haotian/QcomPkg/Drivers/UFSDxe"
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--stock", type=Path, default=default_dir / "UFSDxe.efi",
                        help="unmodified haotian stock PE (default: %(default)s)")
    parser.add_argument("--output", type=Path, default=default_dir / "UFSDxe.patched.efi",
                        help="patched PE destination (default: %(default)s)")
    parser.add_argument("--verify-only", action="store_true",
                        help="verify an existing output without writing it")
    args = parser.parse_args()

    stock_path = args.stock.resolve()
    output_path = args.output.resolve()
    require(stock_path != output_path, "stock and output paths must be different")
    stock = stock_path.read_bytes()
    stock_pe = validate_stock(stock)
    expected = build_patched(stock, stock_pe)

    if args.verify_only:
        require(output_path.is_file(), f"patched output does not exist: {output_path}")
        actual = output_path.read_bytes()
        validate_patched(stock, actual)
        require(actual == expected, "patched output does not exactly match replayed patch")
    else:
        if output_path.exists():
            actual = output_path.read_bytes()
            validate_patched(stock, actual)
            require(actual == expected, "existing output differs; refusing to overwrite it")
        else:
            output_path.parent.mkdir(parents=True, exist_ok=True)
            output_path.write_bytes(expected)
            actual = output_path.read_bytes()
            validate_patched(stock, actual)
            require(actual == expected, "written output differs from replayed patch")

    print(f"stock SHA-256:   {sha256(stock)}")
    print(f"patched SHA-256: {sha256(expected)}")
    print(f"patched PE:      {output_path}")
    print("verified: sleep->wakeup, link-wakeup helper, PE sections, SizeOfImage, and branch targets")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (OSError, PatchError, struct.error) as exc:
        print(f"patch_ufs.py: error: {exc}", file=sys.stderr)
        raise SystemExit(1)
