# Xiaomi 15 Pro (haotian)

This package targets the Xiaomi 15 Pro retail SKU `2410DPN6CC` and Qualcomm
SM8750. The captured runtime device tree identifies board ID `0x40008`,
display panel `AV1548H02MA14`, and a 1440 x 3200 display. Read-only device
properties report `soc0` SKU `SUN-2-AB`, revision `2.0`, and eight CPUs present;
these match the SM8750-AB, 8-core `SOC_TYPE=0` branch in `PakalaPkg.dsc.inc`.
The running device tree confirms the ramdump, HWFence, and RAM-window
boundaries used in `MemoryMapLib.c`.

Build entry point:

```sh
python3 build_uefi.py -d haotian
```

The DBI/DXE boundary is not reported by the runtime device tree or by the
stock UEFI's `uefiplat.cfg` (which only says that these settings moved to the
device tree). The current lower-memory split is inherited from the annibale
package; its DBI size was reduced by `0x20000` so the DBI window ends exactly
where the lower DXE heap begins (`0xBD930000`). The upper DXE heap ends at
`0xD8000000`, matching the confirmed RAM window. The lower DBI/DXE split
remains a layout hypothesis pending a stock haotian memory-map capture.

The package mostly consumes shared SM8750 assets from `Binaries/annibale`.
The UFS DXE driver is an exception and is **not distributed in this repository**
because it is Qualcomm proprietary firmware from the phone: before building,
run `python3 Tools/haotian/pull_firmware.py` (with a rooted device on ADB, or
`--input <path/to/uefi_a.img>`) to automatically extract stock `UFSDxe.efi`
(SHA-256 `0d94644da4e6ac5c5f0f18520a22a8b61c71ae5f69c36c0f2386dffc72101d95`)
and `UFSDxe.depex` (module GUID `0D35CD8E-97EA-4F9A-96AF-0F0D89F76567`) into
`Binaries/haotian/QcomPkg/Drivers/UFSDxe/`, run `patch_ufs.py`, and generate
`UFSDxe.inf` (see [Tools/haotian/README.md](../../../Tools/haotian/README.md)).
`build_uefi.py -d haotian` also checks and prepares this automatically when a
rooted device or `--firmware <uefi_a.img>` is supplied.
The annibale UFS image has different bytes, so the haotian package references
`Binaries/haotian/QcomPkg/Drivers/UFSDxe/UFSDxe.inf` in both its DXE component
list and APRIORI order.
Stock-firmware inspection confirms that `SecParti.cfg` matches the content
used by haotian. A read-only GPT check also confirmed that the `uefivarstore`
and `qweslicstore_a` type GUIDs and capacities satisfy the config's variable
store and QWES allocations. `uefipil.cfg` contains only a migration notice
because PIL settings moved to the device tree. The stock FV contains the O2
panel XML whose name matches the haotian boot panel `o2_42_02_0a_dsc_cmd`; it
declares 1440 x 3200 LTPO, command-mode DSC timing. `USE_CUSTOM_DISPLAY_DRIVER=0`
keeps the package on `SimpleFbDxe`, so that XML and `DisplayDxe` are not active
in this build. Linux detects the haotian UFS controller and SK hynix storage,
but the UEFI UFS Block I/O and GPT/FAT enumeration still require runtime
validation. `MemoryMapLib.c` maps the six page-aligned UFS PHY/HCI/ICE/MCQ
windows as device MMIO. It also maps the Apps SMMU at `0x15000000/0x100000`,
matching both the captured device tree and `/proc/iomem`.

The UEFI image now includes the ACPI table installation drivers and a
haotian-specific baseline table set: FADT uses the observed PSCI SMC conduit,
GTDT uses the timer PPIs, MADT uses the captured eight-core GICv3/ITS topology,
PPTT describes the observed package/two-cluster/eight-core topology, and DSDT
describes those CPUs plus the UFS controller. The UFS `_CRS` uses the four
register windows, level-high GIC interrupt, and DMA-coherent flag from the
haotian device tree. The MADT performance-interrupt and VGIC-maintenance
interrupt fields remain template values because the captured device tree does
not provide direct ACPI equivalents; they need runtime validation. This is an initial handoff description, not a validated
Windows platform port. The OS-facing IORT/SMMU handoff remains unverified: the
device tree identifies Qualcomm `qcom,qsmmu-v500` and UFS stream ID `0x60`, but
the Windows stream mapping and Qualcomm-specific IOMMU cell semantics have not
been established. The local Windows `storufs.inf` associates `ACPI\QCOM24A5`
only under `NTamd64` with its Qualcomm 8996 install section; that entry does not
establish SM8750/ARM64 driver support. The board-specific power, clock, USB,
and display descriptions Windows needs are also incomplete. ACPI table
installation and the UEFI Block I/O/GPT/FAT chain have not been tested
on-device.

The captured Android GPT has no EFI System Partition. A Windows installation
target and ESP layout remain to be planned; this work does not alter the
device's partition table or install Windows.
The existing BDS path supports the standard ARM64 fallback file
`\EFI\BOOT\BOOTAA64.EFI` and scans connected EFI filesystems. If a future
ESP contains only `\EFI\Microsoft\Boot\bootmgfw.efi`, it needs a valid
NVRAM Windows boot entry; the current firmware does not create that entry from
the Microsoft path by itself.

The captured haotian device tree records the UFS resources that an ACPI port
must reconcile: controller registers `0x1D84000/0x3000`, ICE registers
`0x1D88000/0x18000`, MCQ ranges `0x1DA5000/0x2000` and `0x1DA4000/0x10`,
interrupt specifier `<0 0x109 0x4>`, and a two-lane QMP v4 SUN PHY at
`0x1D80000/0x2000`. It also marks the controller DMA-coherent and assigns IOMMU
stream ID `0x60`. These are source DT values; the corresponding ACPI resource
descriptors and interrupt number still need platform validation.

No image from this package has been booted on the phone, and no device
partition has been written by this work.
