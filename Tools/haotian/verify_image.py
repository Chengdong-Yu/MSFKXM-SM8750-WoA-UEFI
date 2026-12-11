#!/usr/bin/env python3
"""Validate a built haotian image without rebuilding or touching a device.

Python 3.11+; standard library only. Run from any working directory:
  python3 Tools/haotian/verify_image.py
  python3 Tools/haotian/verify_image.py --json
  python3 Tools/haotian/verify_image.py --image /path/to/Mu-haotian.img

The proof starts at the Android image, decompresses its single gzip member,
parses the FD and its GUID-defined LZMA section, and walks the nested FV/FFS
structures. UFS and ACPI presence is established from those parsed structures,
not a byte search or a build map. Intermediate files are comparison inputs,
never the sole evidence of final-image inclusion.

ACPI .aslc outputs may intentionally contain a zero checksum placeholder.
Default mode reports that separately, checks the exact final RAW section,
and checks that the included AcpiPlatform driver is the current built output
whose source recalculates the checksum before installation. This is a static
source/binary-chain check, not evidence that firmware actually ran. Use
--strict-acpi-checksum to require every stored table to sum to zero as well.
Exit 0 means the stated static checks passed; it does not certify bootability
or Windows hardware support. No device commands or subprocesses are used.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import lzma
from pathlib import Path
import re
import struct
import sys
import tomllib
import uuid
import zlib


UFS_GUID = "0d35cd8e-97ea-4f9a-96af-0f0d89f76567"
USB_BOOT_MODULES = {
    "UsbPwrCtrlDxe": ("Binaries/annibale/QcomPkg/Drivers/UsbPwrCtrlDxe/UsbPwrCtrlDxe.inf", "11faed4c-b21f-4d88-8e48-c4c28a1e50df"),
    "XhciPciEmulationDxe": ("Binaries/annibale/QcomPkg/Drivers/XhciPciEmulationDxe/XhciPciEmulationDxe.inf", "beb12bee-f6e1-11e1-9fb8-6c626de4aeb1"),
    "XhciDxe": ("Binaries/annibale/QcomPkg/Drivers/XhciDxe/XhciDxe.inf", "b7f50e91-a759-412c-ade4-dcd03e7f7c28"),
    "UsbInitDxe": ("Binaries/annibale/QcomPkg/Drivers/UsbInitDxe/UsbInitDxe.inf", "0a134f0e-075e-40b3-9c63-3b3906804663"),
    "UsbBusDxe": ("Mu_Basecore/MdeModulePkg/Bus/Usb/UsbBusDxe/UsbBusDxe.inf", "240612b7-a063-11d4-9a3a-0090273fc14d"),
    "UsbMassStorageDxe": ("Mu_Basecore/MdeModulePkg/Bus/Usb/UsbMassStorageDxe/UsbMassStorageDxe.inf", "9fb4b4a7-42c0-4bcd-8540-9bcc6711f83e"),
    "DiskIoDxe": ("Binaries/annibale/MdeModulePkg/Universal/Disk/DiskIoDxe/DiskIoDxe.inf", "6b38f7b4-ad98-40e9-9093-aca2b5a253c4"),
    "PartitionDxe": ("Binaries/annibale/MdeModulePkg/Universal/Disk/PartitionDxe/PartitionDxe.inf", "1fa1f39e-feff-4aae-bd7b-38a070a3b609"),
    "Fat": ("Mu_Basecore/FatPkg/EnhancedFatDxe/Fat.inf", "961578fe-b6b7-44c3-af35-6bc705cd2b1f"),
    "EnglishDxe": ("Mu_Basecore/MdeModulePkg/Universal/Disk/UnicodeCollation/EnglishDxe/EnglishDxe.inf", "cd3bafb6-50fb-4fe8-8e4e-ab74d2c1a600"),
}
ACPI_GUID = "7e374e25-8e01-4fee-87f2-390c23c606cd"
ACPI_PLATFORM_GUID = "cb933912-df8f-4305-b1f9-7b44fa11395c"
ACPI_TABLE_GUID = "9622e42c-8e38-4a08-9e8f-54f784652f6b"
BDS_GUID = "6d33944a-ec75-4855-a54d-809c75241f6c"
MS_BOOT_POLICY_GUID = "50670071-478f-4be7-ad13-8754f379c62f"
LZMA_GUID = "ee4e5898-3914-4259-9d6e-dc7bd79403cf"
FFS_FILESYSTEMS = {
    "8c8ce578-8a3d-4f1c-9935-896185c32dd3",
    "5473c07a-3dcb-4dca-bd6f-1e9689e7349a",
}
MAX_DECOMPRESSED = 64 * 1024 * 1024


class ValidationError(Exception):
    pass


def require(condition: bool, message: str) -> None:
    if not condition:
        raise ValidationError(message)


def sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def align(value: int, boundary: int) -> int:
    return (value + boundary - 1) & ~(boundary - 1)


def u16(data: bytes, offset: int) -> int:
    return struct.unpack_from("<H", data, offset)[0]


def u32(data: bytes, offset: int) -> int:
    return struct.unpack_from("<I", data, offset)[0]


def u64(data: bytes, offset: int) -> int:
    return struct.unpack_from("<Q", data, offset)[0]


def guid(data: bytes) -> str:
    return str(uuid.UUID(bytes_le=data))


def read(path: Path) -> bytes:
    require(path.is_file(), f"Required file missing: {path}")
    return path.read_bytes()


def zero_padding(data: bytes, label: str) -> None:
    require(not any(data), f"Non-zero padding: {label}")


def parse_boot_v4(data: bytes) -> tuple[dict, bytes, bytes]:
    require(len(data) >= 4096, "Android image is smaller than one header page")
    require(data[:8] == b"ANDROID!", "Android boot magic is not ANDROID!")
    kernel_size, ramdisk_size, os_version, header_size = struct.unpack_from("<4I", data, 8)
    require(u32(data, 40) == 4, "Android boot header_version is not 4")
    require(header_size == 1584, f"Unexpected v4 header_size: {header_size}")
    zero_padding(data[24:40], "boot header reserved words")
    zero_padding(data[header_size:4096], "boot header page")
    kernel_start = 4096
    kernel_end = kernel_start + kernel_size
    ramdisk_start = align(kernel_end, 4096)
    ramdisk_end = ramdisk_start + ramdisk_size
    signature_start = align(ramdisk_end, 4096)
    signature_size = u32(data, 1580)
    signature_end = signature_start + signature_size
    expected_end = align(signature_end, 4096)
    require(kernel_size > 0 and kernel_end <= len(data), "Invalid kernel bounds")
    require(ramdisk_end <= len(data), "Invalid ramdisk bounds")
    require(signature_end <= len(data), "Invalid signature bounds")
    require(len(data) == expected_end, f"Image length {len(data)} != header-derived {expected_end}")
    zero_padding(data[kernel_end:ramdisk_start], "kernel alignment")
    zero_padding(data[ramdisk_end:signature_start], "ramdisk alignment")
    zero_padding(data[signature_end:expected_end], "signature alignment")
    signature = data[signature_start:signature_end]
    require(signature_size == 4096, "Unexpected generated v4 signature size")
    require(signature == bytes(4096), "Expected unsigned mkbootimg v4 zero signature block")
    cmdline = data[44:1580].split(b"\0", 1)[0].decode("ascii")
    return {
        "header_version": 4, "header_size": header_size, "page_size": 4096,
        "kernel_size": kernel_size, "ramdisk_size": ramdisk_size,
        "os_version_raw": os_version, "cmdline": cmdline,
        "signature_size": signature_size, "signature": "all-zero unsigned placeholder",
        "size": len(data), "sha256": sha256(data),
    }, data[kernel_start:kernel_end], data[ramdisk_start:ramdisk_end]


def parse_dtb(data: bytes) -> dict:
    require(len(data) >= 40, "DTB header is truncated")
    header = struct.unpack_from(">10I", data)
    magic, size, off_struct, off_strings, off_reserve, version, last_version, boot_cpu, strings_size, struct_size = header
    require(magic == 0xD00DFEED, "Trailing gzip data is not a DTB")
    require(size == len(data), "DTB totalsize does not consume the complete gzip tail")
    require(version >= 17 and last_version <= 17, "Unsupported DTB version")
    require(off_struct % 4 == 0 and off_reserve % 8 == 0, "DTB block alignment error")
    require(40 <= off_struct <= off_struct + struct_size <= size, "DTB structure block out of range")
    require(40 <= off_strings <= off_strings + strings_size <= size, "DTB strings block out of range")
    require(off_struct + struct_size <= off_strings or off_strings + strings_size <= off_struct,
            "DTB structure/strings overlap")
    reserve_end = off_reserve
    while True:
        require(40 <= reserve_end and reserve_end + 16 <= size, "DTB reserve map is unterminated")
        address, length = struct.unpack_from(">QQ", data, reserve_end)
        reserve_end += 16
        if address == 0 and length == 0:
            break
    require(reserve_end <= off_struct or off_struct + struct_size <= off_reserve,
            "DTB reserve map/structure overlap")
    require(reserve_end <= off_strings or off_strings + strings_size <= off_reserve,
            "DTB reserve map/strings overlap")
    strings = data[off_strings:off_strings + strings_size]
    block = data[off_struct:off_struct + struct_size]
    offset, depth, nodes, properties = 0, 0, 0, 0
    ended = False
    while offset + 4 <= len(block):
        token = struct.unpack_from(">I", block, offset)[0]
        offset += 4
        if token == 1:  # FDT_BEGIN_NODE
            end = block.find(b"\0", offset)
            require(end != -1, "DTB node name is unterminated")
            block[offset:end].decode("ascii")
            offset = align(end + 1, 4)
            depth += 1
            nodes += 1
        elif token == 2:  # FDT_END_NODE
            require(depth > 0, "DTB END_NODE without matching BEGIN_NODE")
            depth -= 1
        elif token == 3:  # FDT_PROP
            require(depth > 0 and offset + 8 <= len(block), "Invalid DTB property header")
            length, name_offset = struct.unpack_from(">II", block, offset)
            offset += 8
            require(offset + length <= len(block), "DTB property exceeds structure bounds")
            require(name_offset < len(strings), "DTB property name offset exceeds strings")
            end = strings.find(b"\0", name_offset)
            require(end != -1, "DTB property name is unterminated")
            strings[name_offset:end].decode("ascii")
            offset = align(offset + length, 4)
            properties += 1
        elif token == 4:  # FDT_NOP
            pass
        elif token == 9:  # FDT_END
            require(depth == 0, "DTB ended with unclosed nodes")
            zero_padding(block[offset:], "DTB structure end")
            ended = True
            break
        else:
            raise ValidationError(f"Unknown DTB token {token} at structure offset {offset - 4:#x}")
    require(ended and nodes > 0, "DTB has no valid FDT_END/root node")
    return {"size": size, "version": version, "boot_cpu_id": boot_cpu,
            "nodes": nodes, "properties": properties, "sha256": sha256(data)}


class FirmwareParser:
    """Strict parser for the uncompressed/LZMA PI sections used by this build."""

    def __init__(self) -> None:
        self.volumes: list[dict] = []
        self.files: list[dict] = []
        self.guided: list[dict] = []

    def sections(self, data: bytes, path: str, depth: int = 0) -> list[dict]:
        require(depth <= 8, f"Firmware section nesting too deep: {path}")
        result: list[dict] = []
        offset = 0
        while offset < len(data):
            require(offset + 4 <= len(data), f"Truncated section header: {path}+{offset:#x}")
            size = int.from_bytes(data[offset:offset + 3], "little")
            section_type = data[offset + 3]
            header_size = 4
            if size == 0xFFFFFF:
                require(offset + 8 <= len(data), f"Truncated extended section header: {path}")
                size = u32(data, offset + 4)
                header_size = 8
            require(header_size <= size <= len(data) - offset,
                    f"Invalid section size {size:#x}: {path}+{offset:#x}")
            raw = data[offset:offset + size]
            payload = raw[header_size:]
            section_path = f"{path}/section-{offset:x}-type-{section_type:02x}"
            entry = {"type": section_type, "header_size": header_size, "size": size,
                     "data": payload, "raw": raw, "path": section_path}
            result.append(entry)
            if section_type == 0x02:  # EFI_SECTION_GUID_DEFINED
                require(size >= header_size + 20, f"GUID-defined section is truncated: {section_path}")
                definition = guid(raw[header_size:header_size + 16])
                data_offset, attributes = struct.unpack_from("<HH", raw, header_size + 16)
                require(header_size + 20 <= data_offset <= size, "Invalid GUID-defined data offset")
                require(definition == LZMA_GUID, f"Unsupported GUID-defined section: {definition}")
                compressed = raw[data_offset:]
                decoder = lzma.LZMADecompressor(format=lzma.FORMAT_ALONE, memlimit=128 * 1024 * 1024)
                expanded = decoder.decompress(compressed, max_length=MAX_DECOMPRESSED + 1)
                require(len(expanded) <= MAX_DECOMPRESSED, "LZMA result exceeds size limit")
                require(decoder.eof and not decoder.unused_data, "LZMA stream incomplete or has unexpected trailing data")
                self.guided.append({"path": section_path, "guid": definition,
                                    "attributes": attributes, "compressed_size": len(compressed),
                                    "expanded_size": len(expanded), "expanded_sha256": sha256(expanded)})
                entry["children"] = self.sections(expanded, section_path + "/lzma", depth + 1)
            elif section_type == 0x17:  # EFI_SECTION_FIRMWARE_VOLUME_IMAGE
                entry["volume"] = self.volume(payload, section_path + "/fv", depth + 1)
            elif section_type == 0x01:
                raise ValidationError(f"Unsupported standard compression section: {section_path}")
            next_offset = align(offset + size, 4)
            if next_offset <= len(data):
                zero_padding(data[offset + size:next_offset], f"section alignment {section_path}")
                offset = next_offset
            else:
                require(offset + size == len(data), f"Partial section alignment: {section_path}")
                offset += size
        return result

    def volume(self, data: bytes, path: str, depth: int = 0) -> dict:
        require(depth <= 8 and len(data) >= 56, f"Invalid firmware volume: {path}")
        require(data[40:44] == b"_FVH", f"Firmware volume signature missing: {path}")
        require(guid(data[16:32]) in FFS_FILESYSTEMS, f"Unsupported FV filesystem: {path}")
        length, attributes = u64(data, 32), u32(data, 44)
        header_length = u16(data, 48)
        require(length == len(data), f"FV length does not match enclosing section: {path}")
        require(56 <= header_length <= len(data) and header_length % 2 == 0, "Invalid FV header length")
        require(sum(struct.unpack(f"<{header_length // 2}H", data[:header_length])) % 65536 == 0,
                f"FV header checksum failed: {path}")
        require(data[55] == 2, f"Unsupported FV revision {data[55]}")
        block_offset, block_size = 56, 0
        while block_offset + 8 <= header_length:
            blocks, size = struct.unpack_from("<II", data, block_offset)
            block_offset += 8
            if blocks == 0 and size == 0:
                break
            require(blocks and size, "Partially empty FV block map entry")
            block_size += blocks * size
        else:
            raise ValidationError(f"FV block map not terminated: {path}")
        require(block_size == length, f"FV block map length mismatch: {path}")
        erase = 0xFF if attributes & 0x800 else 0x00
        volume = {"path": path, "data": data, "size": length, "sha256": sha256(data), "files": []}
        self.volumes.append(volume)
        offset = align(header_length, 8)
        while offset + 24 <= length:
            if data[offset:offset + 24] == bytes([erase]) * 24:
                require(data[offset:] == bytes([erase]) * (length - offset), f"Non-erased data after free FV space: {path}")
                break
            size = int.from_bytes(data[offset + 20:offset + 23], "little")
            file_attributes = data[offset + 19]
            file_header_size = 24
            if file_attributes & 1:  # FFS_ATTRIB_LARGE_FILE
                require(size == 0 and offset + 32 <= length, "Invalid large FFS header")
                size, file_header_size = u64(data, offset + 24), 32
            require(file_header_size <= size <= length - offset, f"Invalid FFS bounds: {path}+{offset:#x}")
            raw = data[offset:offset + size]
            require((sum(raw[:file_header_size]) - raw[17] - raw[23]) % 256 == 0,
                    f"FFS header checksum failed: {path}+{offset:#x}")
            body = raw[file_header_size:]
            if file_attributes & 0x40:
                require((sum(body) + raw[17]) % 256 == 0, "FFS data checksum failed")
            else:
                require(raw[17] == 0xAA, "FFS fixed data checksum is not 0xAA")
            state = raw[23] ^ erase
            require(state > 0 and 1 << (state.bit_length() - 1) == 0x04,
                    f"FFS is not DATA_VALID: {path}+{offset:#x}")
            file_guid = guid(raw[:16])
            file_type = raw[18]
            if file_type != 0xF0:  # FFS PAD may contain the FV extended header
                entry = {"guid": file_guid, "type": file_type, "path": f"{path}/ffs-{file_guid}",
                         "size": size, "raw": raw, "sections": self.sections(body, f"{path}/ffs-{file_guid}", depth + 1)}
                self.files.append(entry)
                volume["files"].append(entry)
            offset = align(offset + size, 8)
        return volume

    def one_file(self, file_guid: str) -> dict:
        matches = [item for item in self.files if item["guid"] == file_guid.lower()]
        require(len(matches) == 1, f"Expected one final-FV file {file_guid}, found {len(matches)}")
        return matches[0]


def one_section(entry: dict, section_type: int) -> dict:
    matches = [section for section in entry["sections"] if section["type"] == section_type]
    require(len(matches) == 1, f"Expected one type-{section_type:02x} section in {entry['guid']}, found {len(matches)}")
    return matches[0]


def pe_machine(data: bytes) -> str:
    require(len(data) >= 64 and data[:2] == b"MZ", "PE32 section is missing DOS MZ header")
    offset = u32(data, 0x3C)
    require(offset + 26 <= len(data) and data[offset:offset + 4] == b"PE\0\0", "Invalid PE signature offset")
    require(u16(data, offset + 4) == 0xAA64, "PE image is not AARCH64")
    require(u16(data, offset + 24) == 0x20B, "PE optional header is not PE32+")
    return "AARCH64 (0xAA64), PE32+"


def built_pe_section(fv_dir: Path, file_guid: str) -> bytes:
    matches = [p for p in fv_dir.glob("Ffs/*/*.pe32") if p.name.lower().startswith(file_guid.lower())]
    require(len(matches) == 1, f"Expected one intermediate PE32 section for {file_guid}")
    section = read(matches[0])
    require(len(section) >= 4 and section[3] == 0x10, f"Invalid intermediate PE32 section: {matches[0]}")
    require(int.from_bytes(section[:3], "little") == len(section), "Intermediate PE32 section length mismatch")
    return section[4:]


def c_function_body(source: str, name: str) -> str:
    # These functions use EDK II's column-zero function name and closing brace.
    # Bound each check to that function so a later callback cannot satisfy it.
    match = re.search(rf"^{re.escape(name)}\s*\([^)]*\)\s*\{{(.*?)^\}}",
                      source, re.MULTILINE | re.DOTALL)
    require(match is not None, f"Missing function body: {name}")
    return match.group(1)


def check_usb_boot(parser: FirmwareParser, repo: Path, build: Path) -> tuple[list[dict], dict]:
    dxe_config = read(repo / "Platforms/Xiaomi/haotianPkg/Include/DXE.inc").decode("utf-8-sig")
    apriori_config = read(repo / "Platforms/Xiaomi/haotianPkg/Include/APRIORI.inc").decode("utf-8-sig")
    module_reports = []
    for name, (inf_relative, file_guid) in USB_BOOT_MODULES.items():
        inf = read(repo / inf_relative).decode("utf-8-sig")
        inf_guid_match = re.search(r"^\s*FILE_GUID\s*=\s*([0-9A-Fa-f-]+)", inf, re.MULTILINE)
        require(inf_guid_match is not None and inf_guid_match.group(1).lower() == file_guid,
                f"{name} INF GUID does not match the verifier's expected module GUID")
        dxe_path = inf_relative.removeprefix("Mu_Basecore/")
        require(dxe_path in dxe_config, f"{name} is not listed in haotian DXE.inc")
        # APRIORI paths may come from the corresponding source package rather
        # than Binaries; match the INF basename, which is the module identity.
        inf_name = Path(inf_relative).name
        require(inf_name in apriori_config, f"{name} is not ordered in haotian APRIORI.inc")
        ffs = parser.one_file(file_guid)
        pe = one_section(ffs, 0x10)["data"]
        require(pe == built_pe_section(build / "FV", file_guid),
                f"Final-FV {name} PE differs from the built PE32 section")
        module_reports.append({"name": name, "guid": file_guid, "pe_size": len(pe),
                               "pe_sha256": sha256(pe), "machine": pe_machine(pe),
                               "final_fv_equals_build_output": True})

    boot_manager = read(repo / "Mu_Basecore/MdeModulePkg/Library/UefiBootManagerLib/BmBoot.c").decode("utf-8-sig")
    uefi_spec = read(repo / "Mu_Basecore/MdePkg/Include/Uefi/UefiSpec.h").decode("utf-8-sig")
    require("EFI_REMOVABLE_MEDIA_FILE_NAME_AARCH64" in uefi_spec and r'L"\\EFI\\BOOT\\BOOTAA64.EFI"' in uefi_spec,
            "AArch64 removable-media fallback is not BOOTAA64.EFI")
    require("BmEnumerateBootOptions" in boot_manager and "EFI_BLOCK_IO_PROTOCOL" in boot_manager,
            "UEFI boot manager no longer enumerates block I/O boot options")
    require("BmExpandMediaDevicePath" in boot_manager and "EFI_REMOVABLE_MEDIA_FILE_NAME" in boot_manager,
            "UEFI boot manager no longer expands removable-media fallback paths")
    ms_boot_policy = read(repo / "Common/Mu/PcBdsPkg/MsBootPolicy/MsBootPolicy.c").decode("utf-8-sig")
    require("case MsBootUSB:" in ms_boot_policy and "FilterOnlyUSB" in ms_boot_policy and
            "SelectAndBootDevice (&gEfiSimpleFileSystemProtocolGuid, FilterOnlyUSB)" in ms_boot_policy,
            "MsBootPolicy no longer provides an explicit USB filesystem boot path")
    platform_boot_manager = read(repo / "Silicon/Qualcomm/QcomPkg/Library/PlatformBootManagerLib/PlatformBootManager.c").decode("utf-8-sig")
    after_console = c_function_body(platform_boot_manager, "DeviceBootManagerAfterConsole")
    on_demand = c_function_body(platform_boot_manager, "DeviceBootManagerOnDemandConInConnect")
    usb_call = r"\bSignalUsbControllerInitEvent\s*\(\s*\)\s*;"
    usb_after_console = re.search(usb_call, after_console) is not None
    usb_on_demand = re.search(usb_call, on_demand) is not None
    require(usb_after_console or usb_on_demand,
            "USB controller initialization is not called from either BDS connection callback")
    require("mUsbControllerInitSignaled" in platform_boot_manager,
            "USB controller initialization event is not guarded against duplicate signaling")
    register_windows = c_function_body(platform_boot_manager, "RegisterWindowsBootOption")
    connect_index = register_windows.find("EfiBootManagerConnectAll ()")
    filesystem_index = register_windows.find("gEfiSimpleFileSystemProtocolGuid")
    require(connect_index >= 0 and filesystem_index > connect_index and
            r"\\EFI\\Microsoft\\Boot\\bootmgfw.efi" in register_windows,
            "Windows ESP discovery must connect storage first and register the Microsoft loader")
    require(re.search(r"\bRegisterWindowsBootOption\s*\(\s*\)\s*;", after_console) is not None,
            "Windows boot-option registration is not run after console setup")
    windows_enabled_match = re.search(r"^STATIC\s+BOOLEAN\s+mEnableWindowsBoot\s*=\s*(TRUE|FALSE)\s*;",
                                      platform_boot_manager, re.MULTILINE)
    require(windows_enabled_match is not None, "Windows discovery enable switch is missing")
    windows_enabled = windows_enabled_match.group(1) == "TRUE"
    bds = parser.one_file(BDS_GUID)
    bds_pe = one_section(bds, 0x10)["data"]
    require(bds_pe == built_pe_section(build / "FV", BDS_GUID),
            "Final BdsDxe PE differs from built output; platform USB initialization may not be compiled in")
    if windows_enabled:
        require(r"\EFI\Microsoft\Boot\bootmgfw.efi".encode("utf-16-le") in bds_pe,
                "Windows discovery is enabled in source but its loader path is absent from final BdsDxe")
    usb_policy = parser.one_file(MS_BOOT_POLICY_GUID)
    usb_policy_pe = one_section(usb_policy, 0x10)["data"]
    require(usb_policy_pe == built_pe_section(build / "FV", MS_BOOT_POLICY_GUID),
            "Final MsBootPolicy PE differs from built output")
    return module_reports, {
        "removable_media_fallback": r"\EFI\BOOT\BOOTAA64.EFI",
        "block_io_boot_option_enumeration": True,
        "usb_controller_init_signaled_after_console": usb_after_console,
        "usb_controller_init_signaled_on_demand": usb_on_demand,
        "usb_event_duplicate_signal_guard_present": True,
        "windows_autodiscovery_enabled": windows_enabled,
        "bds_dxe_pe_sha256": sha256(bds_pe),
        "bds_dxe_final_fv_equals_build_output": True,
        "ms_boot_policy_pe_sha256": sha256(usb_policy_pe),
        "ms_boot_policy_final_fv_equals_build_output": True,
        "runtime_limit": "Static evidence only; USB host mode, Type-C role/power, DMA, and device enumeration are not exercised.",
    }


def check_acpi(parser: FirmwareParser, repo: Path, build: Path, strict: bool) -> tuple[list[dict], dict]:
    entry = parser.one_file(ACPI_GUID)
    raws = [section["data"] for section in entry["sections"] if section["type"] == 0x19]
    require(len(raws) == 5, f"Expected five ACPI RAW sections, found {len(raws)}")
    sources = {"FACP": "Fadt.acpi", "GTDT": "Gtdt.acpi", "APIC": "Madt.acpi",
               "PPTT": "Pptt.acpi", "DSDT": "Dsdt.aml"}
    output_dir = build / "AARCH64/haotianPkg/AcpiTables/OUTPUT/Acpi"
    table_reports = []
    seen = set()
    for table in raws:
        require(len(table) >= 36, "ACPI table is smaller than its description header")
        signature = table[:4].decode("ascii")
        require(signature in sources and signature not in seen, f"Unexpected/duplicate ACPI signature: {signature}")
        seen.add(signature)
        require(u32(table, 4) == len(table), f"ACPI table length mismatch: {signature}")
        require(table == read(output_dir / sources[signature]), f"Final-FV table differs from ACPI output: {signature}")
        original_sum = sum(table) % 256
        checksum = (table[9] - original_sum) % 256
        normalized = bytearray(table)
        normalized[9] = checksum
        require(sum(normalized) % 256 == 0, f"ACPI runtime checksum simulation failed: {signature}")
        if strict:
            require(original_sum == 0, f"Stored ACPI checksum is not zero: {signature}, sum8={original_sum}")
        else:
            require(original_sum == 0 or (signature in ("FACP", "GTDT", "APIC", "PPTT") and table[9] == 0),
                    f"Unexpected nonzero ACPI checksum/template: {signature}")
        table_reports.append({"signature": signature, "size": len(table), "revision": table[8],
                              "stored_checksum": table[9], "stored_sum8": original_sum,
                              "runtime_recalculated_checksum": checksum, "runtime_recalculated_sum8": 0,
                              "sha256": sha256(table), "output_file": str(output_dir / sources[signature]),
                              "status": "valid stored checksum" if original_sum == 0 else "zero placeholder, runtime checksum required"})
    require(seen == set(sources), "Expected ACPI signatures were not all present")
    platform = parser.one_file(ACPI_PLATFORM_GUID)
    table_driver = parser.one_file(ACPI_TABLE_GUID)
    platform_pe = one_section(platform, 0x10)["data"]
    table_pe = one_section(table_driver, 0x10)["data"]
    require(platform_pe == built_pe_section(build / "FV", ACPI_PLATFORM_GUID), "Final AcpiPlatform PE differs from build output")
    require(table_pe == built_pe_section(build / "FV", ACPI_TABLE_GUID), "Final AcpiTableDxe PE differs from build output")
    source_path = repo / "Mu_Basecore/MdeModulePkg/Universal/Acpi/AcpiPlatformDxe/AcpiPlatform.c"
    source = read(source_path).decode("utf-8-sig")
    require(re.search(r"AcpiPlatformChecksum\s*\(\(UINT8 \*\)CurrentTable,\s*TableSize\)", source) is not None,
            "AcpiPlatform source no longer has the expected checksum call")
    require(source.index("AcpiPlatformChecksum ((UINT8 *)CurrentTable, TableSize)") < source.index("AcpiTable->InstallAcpiTable"),
            "AcpiPlatform checksum call is not before installation")
    return table_reports, {
        "AcpiPlatform_final_sha256": sha256(platform_pe), "AcpiPlatform_machine": pe_machine(platform_pe),
        "AcpiTableDxe_final_sha256": sha256(table_pe), "AcpiTableDxe_machine": pe_machine(table_pe),
        "checksum_source": str(source_path), "checksum_source_sha256": sha256(source.encode("utf-8")),
        "evidence": "final FFS PE bytes match intermediate PE; current source checksums before InstallAcpiTable",
        "limitation": "static evidence only; the driver has not been observed executing",
    }


def verify(args: argparse.Namespace) -> dict:
    repo = args.repo.resolve()
    image_path = args.image.resolve() if args.image else repo / "Mu-haotian.img"
    build = args.build_dir.resolve() if args.build_dir else repo / "Build/haotianPkg/RELEASE_CLANGPDB"
    config = tomllib.loads(read(repo / "Resources/Configs/haotian.toml").decode("utf-8-sig"))
    require(config["boot_image"]["header_version"] == 4, "haotian config is no longer boot v4")
    require(config["boot_image_kernel"] == {"kernel_compression": "gzip", "append_dtb": True},
            "haotian kernel packaging config changed")
    image = read(image_path)
    boot, kernel, ramdisk = parse_boot_v4(image)
    require(ramdisk == read(repo / "Resources/ramdisk"), "Ramdisk differs from Resources/ramdisk")
    require(kernel == read(build.parent / "haotian-kernel"), "Kernel differs from generated haotian-kernel")
    decompressor = zlib.decompressobj(wbits=31)
    payload = decompressor.decompress(kernel, MAX_DECOMPRESSED + 1)
    require(len(payload) <= MAX_DECOMPRESSED and not decompressor.unconsumed_tail, "gzip result exceeds limit")
    require(decompressor.eof, "gzip member did not reach a valid CRC/ISIZE trailer")
    tail = decompressor.unused_data
    require(tail, "gzip kernel has no appended DTB")
    gzip_member = kernel[:len(kernel) - len(tail)]
    require(gzip_member == read(build / "FV/SILICIUM_UEFI.fd-bootshim.gz"), "Final gzip member differs from generated gzip file")
    dtb = parse_dtb(tail)
    require(tail == read(repo / "Resources/DTBs/haotian.dtb"), "Appended DTB differs from haotian.dtb")
    shim = read(repo / "BootShim/BootShim.bin")
    fd = read(build / "FV/SILICIUM_UEFI.fd")
    require(payload == shim + fd, "Decompressed kernel does not equal current BootShim.bin + FD")
    require(payload == read(build / "FV/SILICIUM_UEFI.fd-bootshim"), "BootShim+FD intermediate mismatch")
    require(len(fd) == config["uefi_fd"]["size"], "FD size differs from haotian config")
    require(len(shim) >= 64 and shim[56:60] == b"ARM\x64", "BootShim ARM64 Image header magic missing")
    require(u64(shim, 8) == config["uefi_fd"]["base"] and u64(shim, 16) == len(fd), "BootShim embedded FD base/size mismatch")
    parser = FirmwareParser()
    parser.volume(fd, "android/kernel/gzip/BootShim+FD/FD")
    require(len(parser.volumes) == 2 and len(parser.guided) == 1, "Expected one compact FV and one nested LZMA FV")
    main = parser.volumes[1]
    require(main["data"] == read(build / "FV/FVMAIN.Fv"), "Nested final FVMAIN differs from intermediate FVMAIN.Fv")
    require(fd == read(build / "FV/FVMAIN_COMPACT.Fv"), "Final FD differs from FVMAIN_COMPACT.Fv")
    usb_modules, usb_boot_path = check_usb_boot(parser, repo, build)
    ufs = parser.one_file(UFS_GUID)
    pe_section = one_section(ufs, 0x10)
    depex_section = one_section(ufs, 0x13)
    ufs_source = repo / "Binaries/haotian/QcomPkg/Drivers/UFSDxe"
    # The INF selects the PE32 payload that is actually packaged.  Haotian's
    # current port deliberately selects UFSDxe.patched.efi while retaining
    # UFSDxe.efi as the untouched stock reference.  Read the selection from
    # the source INF so this verifier cannot silently validate the wrong
    # binary when the package switches between those variants.
    ufs_inf = read(ufs_source / "UFSDxe.inf").decode("utf-8-sig")
    pe_matches = re.findall(r"^\s*PE32\|([^|\r\n]+)\|", ufs_inf, re.MULTILINE)
    require(len(pe_matches) == 1, "Expected one PE32 payload in haotian UFSDxe.inf")
    ufs_payload_name = Path(pe_matches[0]).name
    require(ufs_payload_name == pe_matches[0], "UFSDxe INF PE32 payload must be a local filename")
    ufs_payload = ufs_source / ufs_payload_name
    pe = pe_section["data"]
    require(pe_section["header_size"] == 4, "Expected ordinary 4-byte UFS PE32 section header")
    require(pe == read(ufs_payload), "Final UFS PE after stripping section header differs from haotian INF-selected source")
    require(pe == built_pe_section(build / "FV", UFS_GUID), "Final UFS PE differs from generated PE32 section payload")
    require(depex_section["data"] == read(ufs_source / "UFSDxe.depex"), "Final UFS DEPEX differs from haotian source")
    tables, acpi_runtime = check_acpi(parser, repo, build, args.strict_acpi_checksum)
    warnings = [
        "Static image structure/inclusion checks do not prove successful UFS I/O, bootability, or Windows readiness.",
        "USB driver inclusion and removable-media fallback are statically verified; USB host/Type-C/SMMU operation and USB ESP boot remain untested on-device.",
        "Image uses an all-zero v4 signature placeholder; no signed/verified-boot claim is made.",
    ]
    if any(table["stored_sum8"] for table in tables):
        warnings.append("FACP/GTDT/APIC/PPTT are stored as zero-checksum templates; source-side runtime recalculation is statically verified, not executed.")
    return {
        "result": "PASS", "image": str(image_path), "build_dir": str(build),
        "android_boot": boot,
        "gzip": {"member_size": len(gzip_member), "trailing_dtb_size": len(tail),
                 "expanded_size": len(payload), "expanded_sha256": sha256(payload), "crc_and_isize": "valid"},
        "dtb": dtb,
        "BootShim": {"size": len(shim), "sha256": sha256(shim), "fd_base": hex(u64(shim, 8)), "fd_size": hex(u64(shim, 16))},
        "firmware_volumes": [{"path": v["path"], "size": v["size"], "sha256": v["sha256"], "file_count": len(v["files"])} for v in parser.volumes],
        "guided_sections": parser.guided,
        "USB_boot_modules": usb_modules, "USB_boot_path": usb_boot_path,
        "UFS": {"guid": UFS_GUID, "final_path": ufs["path"], "PE32_section_size": pe_section["size"],
                "stripped_section_header_size": pe_section["header_size"], "pe_size": len(pe),
                "pe_sha256": sha256(pe), "machine": pe_machine(pe), "depex_hex": depex_section["data"].hex(),
                "source": str(ufs_payload), "source_equals_final": True},
        "ACPI": tables, "ACPI_runtime_checksum_chain": acpi_runtime,
        "strict_acpi_checksum": args.strict_acpi_checksum, "warnings": warnings,
    }


def main() -> int:
    cli = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    cli.add_argument("--repo", type=Path, default=Path(__file__).resolve().parents[2])
    cli.add_argument("--image", type=Path)
    cli.add_argument("--build-dir", type=Path)
    cli.add_argument("--json", action="store_true", help="Print the complete machine-readable report")
    cli.add_argument("--strict-acpi-checksum", action="store_true", help="Reject stored zero-checksum ACPI templates")
    args = cli.parse_args()
    try:
        report = verify(args)
    except (ValidationError, OSError, ValueError, struct.error, lzma.LZMAError, zlib.error, UnicodeError) as exc:
        report = {"result": "FAIL", "error": str(exc)}
    if args.json:
        print(json.dumps(report, indent=2, ensure_ascii=False))
    elif report["result"] == "FAIL":
        print(f"FAIL: {report['error']}", file=sys.stderr)
    else:
        print(f"PASS: {report['image']}")
        print(f"Image SHA256: {report['android_boot']['sha256']}")
        print(f"boot v4; gzip {report['gzip']['member_size']} bytes; DTB {report['dtb']['size']} bytes")
        print("BootShim+FD exact match; final compact/LZMA FV parsing and checksums passed")
        print(f"USB boot chain: {len(report['USB_boot_modules'])} AARCH64 driver FFS files verified; fallback {report['USB_boot_path']['removable_media_fallback']}")
        print(f"UFS PE SHA256: {report['UFS']['pe_sha256']} (final FV = INF-selected haotian source; 4-byte section header stripped)")
        for table in report["ACPI"]:
            print(f"ACPI {table['signature']}: {table['size']} bytes, stored sum8={table['stored_sum8']}, "
                  f"recalculated checksum={table['runtime_recalculated_checksum']:#04x}: {table['status']}")
        for warning in report["warnings"]:
            print(f"NOTE: {warning}")
    return 0 if report["result"] == "PASS" else 1


if __name__ == "__main__":
    raise SystemExit(main())
