// SPDX-License-Identifier: BSD-2-Clause-Patent
// Dynamic SSDT for SM8750 PCIe0 Peach v2 WLAN (WCN7861, 17cb:110e).
// Installed by HaotianPcieInitDxe ONLY after PCIe0 link-up (LTSSM L0),
// BAR0 assignment (0x40400000), and apps_smmu SID 0x1400/0x1401 bypass succeed.
// Exposed as direct ACPI\HTN110E so Windows pci.sys never probes non-ECAM
// DWC Bus 0 Dev 1..31 (0x40008000..0x400FFFFF) without a PARF ECAM blocker.
DefinitionBlock ("PcieSsdt.aml", "SSDT", 2, "XIAOMI", "HAOPCI  ", 1)
{
    External (\_SB, DeviceObj)

    Scope (\_SB)
    {
        Device (WCN0)
        {
            Name (_HID, "HTN110E")
            Name (_UID, 0)
            Name (_CCA, 1)
            Name (_S0W, 3)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }

            Name (_CRS, ResourceTemplate ()
            {
                // Peach v2 BAR0 MMIO window (2 MiB, assigned by HaotianPcieInitDxe)
                Memory32Fixed (ReadWrite, 0x40400000, 0x00200000)
                // Peach v2 PCIe CFG0 config space (Bus 1 Dev 0 Fn 0, 4 KiB)
                Memory32Fixed (ReadWrite, 0x40100000, 0x00001000)
            })
        }
    }
}
