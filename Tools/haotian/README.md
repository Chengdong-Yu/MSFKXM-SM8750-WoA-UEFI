# Haotian image verification

`verify_image.py` validates the already-built `Mu-haotian.img` and traces the
actual firmware bytes through its Android boot v4, gzip, BootShim, FD, compact
firmware volume, guided LZMA section, nested FV, and FFS files. It uses only the
Python 3.11+ standard library and does not rebuild, invoke external programs,
or connect to a device.

Run it from the repository root, or invoke it from another directory:

```sh
python3 Tools/haotian/verify_image.py
python3 Tools/haotian/verify_image.py --json
python3 Tools/haotian/verify_image.py --strict-acpi-checksum
```

The default run validates the image and checks the final FFS UFS driver's PE32
payload against the configured haotian UFS image after removing the standard
four-byte PE32 section header. It finds ACPI tables by parsing their final FFS
file and RAW sections, verifies table signatures, declared lengths, and any
stored checksum, and reports the checksum value required for zero-sum tables.
FADT, GTDT, MADT and PPTT are built as zero-checksum templates; the verifier confirms
that their exact final-FV bytes match the build outputs, that the final FV
includes the built AARCH64 `AcpiPlatformDxe` and `AcpiTableDxe` images, and that
the current `AcpiPlatform.c` recalculates each ACPI checksum before calling
`InstallAcpiTable`. This is static evidence only; it does not prove driver
execution. `--strict-acpi-checksum` intentionally rejects these templates.

A passing report proves structural consistency and selected file inclusion in
this artifact. It does not establish that the device can boot it, that UFS
works at runtime, or that Windows can boot. The generated Android v4 image
contains an all-zero signature placeholder; the verifier does not assert a
 signature or AVB acceptance.

## Pulling and patching haotian UFSDxe firmware

Proprietary stock firmware (`Binaries/haotian/QcomPkg/Drivers/UFSDxe/`) is not
stored in the repository. Use `pull_firmware.py` before building so compilation
has the required `UFSDxe.efi`, `UFSDxe.depex`, `UFSDxe.patched.efi`, and
`UFSDxe.inf`:

```sh
# Pull directly from a connected rooted Xiaomi 15 Pro (reads /dev/block/by-name/uefi_<slot>)
python3 Tools/haotian/pull_firmware.py

# Or extract from a local stock uefi_a.img / uefi_b.img dump
python3 Tools/haotian/pull_firmware.py --input /path/to/uefi_a.img

# Check whether Binaries/haotian/QcomPkg/Drivers/UFSDxe/ is ready for build
python3 Tools/haotian/pull_firmware.py --check
```

`pull_firmware.py` parses the ELF/PI firmware volumes in `uefi_a`/`uefi_b` to
extract FFS `0D35CD8E-97EA-4F9A-96AF-0F0D89F76567` (`UFSDxe.efi` + `UFSDxe.depex`),
automatically invokes `patch_ufs.py` to create/verify `UFSDxe.patched.efi`, and
writes `UFSDxe.inf`. `build_uefi.py -d haotian` (and `--firmware <uefi_a.img>`)
and `Platforms/Xiaomi/haotianPkg/DeviceBuild.py` also invoke `pull_firmware.py`
pre-build checks so builds fail fast instead of compiling without firmware.

You can also run `patch_ufs.py` standalone once `UFSDxe.efi` is in place:

```sh
python3 Tools/haotian/patch_ufs.py
python3 Tools/haotian/patch_ufs.py --verify-only
```

The optional `Tools/haotian/CpuExceptionHandler-haotian.patch` can also be
applied to `Mu_Basecore` (`git -C Mu_Basecore apply ../Tools/haotian/CpuExceptionHandler-haotian.patch`)
to enhance AArch64 synchronous exception diagnostics.

The script accepts only the audited stock PE SHA-256
`0d94644da4e6ac5c5f0f18520a22a8b61c71ae5f69c36c0f2386dffc72101d95`, checks
its AArch64 PE32+ headers and three original sections, the exact bytes at both
patch sites, and room for the new section header. It replaces the sleep call
with the existing wake-up routine and routes the original link-init call
through a new `.extra` trampoline that wakes the UFS link before continuing
the original init/error paths. It recalculates the AArch64 branch immediates
for haotian's matched helper addresses, then verifies all branch targets,
section fields, `SizeOfImage`, the helper bytes and zero-filled remainder.
The script refuses a changed stock image or a different existing output.
Expected patched PE SHA-256:
`b1211321bb379e6fe21de181778cebb22ee64c5477cbd1b285528868c1857b62`.

These patches address the two UFS sleep/link wake-up sequences documented for
annibale. They do not establish that haotian's `qcom,qsmmu-v500` register model
matches the shared SMMU detach library, that the UFS SID is reconfigured after
SEC detaches it, or that Windows can take over UFS DMA. Those remain separate
platform handoff questions and require validation before claiming Windows boot
readiness.

## USB ESP boot support

The haotian DXE/APRIORI configuration includes Qualcomm USB power/controller
initialization and XHCI drivers, the USB bus and mass-storage drivers, block
I/O and partition drivers, FAT, and English Unicode collation. The platform
boot manager now signals USB controller initialization after console setup,
before BDS enumerates boot options. The event is shared with the on-demand
console-input path and sent only once. The image verifier checks each driver's
final FV FFS file against its generated PE section, along with the AArch64
removable-media fallback path `\EFI\BOOT\BOOTAA64.EFI`.

This establishes the static software path to an ESP using the standard
fallback filename. It does not prove that haotian's Type-C port enters host
mode, provides sufficient power, maps USB DMA correctly through Apps SMMU SID
`0x40`, enumerates a particular drive, or boots it. Those require runtime
validation; this build workflow does not start or flash the phone.
