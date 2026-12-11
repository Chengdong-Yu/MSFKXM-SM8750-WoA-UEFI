// SPDX-License-Identifier: BSD-2-Clause-Patent
DefinitionBlock ("Dsdt.aml", "DSDT", 2, "XIAOMI", "HAOTIAN ", 4)
{
    Scope (\_SB)
    {
        // Standard ACPI 6.4 §6.2.11.2 Platform-Wide _OSC (Operating System Capabilities).
        // Confirms Platform-Coordinated _LPI (clears Bit 8 OS-Initiated _LPI), Processor
        // Aggregator (ACPI000C), and _OST while preserving safe OS-advertised features.
        Method (_OSC, 4, NotSerialized)
        {
            CreateDWordField (Arg3, 0, STS0)
            CreateDWordField (Arg3, 4, CAP0)
            If ((Arg0 == ToUUID ("0811b06e-4a27-44f9-8d60-3cbbc22e7b48")))
            {
                If ((Arg1 != 1))
                {
                    STS0 |= 0x08
                }
                // Supported platform bits: Bit 1 (ACPI000C/PAD), Bit 4 (_OST),
                // Bit 7 (Platform-Coordinated _LPI), Bit 12 (PRMT/generic).
                // Explicitly clear Bit 8 (OS-Initiated _LPI) to match SYSM/CLS0/CLS1 _LPI.
                Local0 = (CAP0 & 0xFFFFFEFF)
                If ((Local0 != CAP0))
                {
                    STS0 |= 0x10
                    CAP0 = Local0
                }
                Return (Arg3)
            }
            Else
            {
                STS0 |= 0x04
                Return (Arg3)
            }
        }

        // Qualcomm-style hierarchical processor container tree (aligned to PPTT.aslc & SM8750-AB miro.dts):
        //   SYSM (_UID 0x200) -> CLS0 (_UID 0x100, 6x Oryon-M, MADT EffClass 0) -> C000..C005
        //                     -> CLS1 (_UID 0x101, 2x Oryon-L, MADT EffClass 1) -> C006..C007
        // Provides Platform-Coordinated PSCI _LPI states for Windows 11 ARM64 inbox HAL/PPM
        // without requiring proprietary qcpep.sys:
        //   - Core C1: architectural WFI (FFixedHW 0xFFFFFFFF)
        //   - Core C4: SM8750 Oryon core retention ("ret", PSCI 0x00000004, StateType=0, zero context loss)
        //   - Cluster CL5: SM8750 cluster ret-pll-off (LevelId 0x01000000 | 0x50 | 0x04 = 0x01000054)
        //   - System DRIPS: SM8750 apps-pc (0x0200C354) kept disabled (Flags=0) without PDC wake driver
        Device (SYSM)
        {
            Name (_HID, "ACPI0010")
            Name (_UID, 0x200)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }

            Name (_LPI, Package ()
            {
                0,                      // Revision
                0x02000000,             // Level ID (System power level)
                2,                      // State Count
                Package ()
                {
                    10150,              // MinResidency (us) - dual-cluster CL5 S0ix DRIPS retention
                    4500,               // WorstCaseWakeupLatency (us)
                    1,                  // Flags: Enabled (safe S0ix DRIPS with both clusters ret-pll-off, zero GIC loss)
                    0,                  // ArchContextLostFlags: none (retention, GIC/timer preserved for instant wake)
                    0,                  // ResidencyCounterFrequency
                    0,                  // EnabledParentState
                    0x01000054,         // PSCI cluster ret-pll-off retention (safe without PDC)
                    ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
                    ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
                    "platform.S0ix"
                },
                Package ()
                {
                    15000,              // MinResidency (us) - miro.dts cluster-ss3 apps-pc
                    7200,               // WorstCaseWakeupLatency (us) - 2800 + 4400
                    0,                  // Flags: Disabled (no PDC/qcpep wake driver to restore GIC)
                    0x20,               // ArchContextLostFlags (GIC/local timer lost in apps-pc)
                    0,                  // ResidencyCounterFrequency
                    0,                  // EnabledParentState
                    0x0200C354,         // Exact miro.dts cluster-ss3 apps-pc PSCI state (disabled without PDC)
                    ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
                    ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
                    "platform.DRIPS"
                }
            })

            // Cluster 0: 6x Oryon-M Performance cores (CPUs 0..5, shared 12 MiB L2, SCMI Domain 0)
            Device (CLS0)
            {
                Name (_HID, "ACPI0010")
                Name (_UID, 0x100)
                Method (_STA, 0, NotSerialized) { Return (0x0F) }

                Name (_LPI, Package ()
                {
                    0,                  // Revision
                    0x01000000,         // Level ID (Cluster power level)
                    1,                  // State Count
                    Package ()
                    {
                        9144,           // MinResidency (us) - miro.dts medium-cluster-cl5 (0x23B8)
                        4133,           // WorstCaseWakeupLatency (us) - 2150 + 1983
                        1,              // Flags: Enabled (ret-pll-off, StateType=0, zero context loss)
                        0,              // ArchContextLostFlags: none (retention)
                        0,              // ResidencyCounterFrequency
                        1,              // EnabledParentState: allows SYSM platform.S0ix DRIPS
                        0x01000054,     // Exact miro.dts cluster-cl5 ret-pll-off PSCI state (0x01000054 | 0x04 == 0x01000054)
                        ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
                        ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
                        "Cluster0.CL5"
                    }
                })

                // Shared core _LPI table for Cluster 0 (Oryon-M, miro.dts medium-cluster0-c4)
                Name (LPIM, Package ()
                {
                    0,                  // Revision
                    0,                  // Level ID (Core level)
                    2,                  // State Count
                    Package ()
                    {
                        1,              // MinResidency (us)
                        1,              // WorstCaseWakeupLatency (us)
                        1,              // Flags: Enabled
                        0,              // ArchContextLostFlags: none
                        0,              // ResidencyCounterFrequency
                        0,              // EnabledParentState: none
                        ResourceTemplate () { Register (FFixedHW, 0x20, 0, 0xFFFFFFFF, 3) },
                        ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
                        ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
                        "OryonM.C1"
                    },
                    Package ()
                    {
                        560,            // MinResidency (us) - miro.dts medium-cluster0-c4 (0x230)
                        222,            // WorstCaseWakeupLatency (us) - 93 + 129
                        1,              // Flags: Enabled
                        0,              // ArchContextLostFlags: none (PSCI retention, StateType=0)
                        0,              // ResidencyCounterFrequency
                        1,              // EnabledParentState: allows Cluster0.CL5
                        ResourceTemplate () { Register (FFixedHW, 0x20, 0, 0x00000004, 3) },
                        ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
                        ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
                        "OryonM.C4"
                    }
                })

                Device (C000) { Name (_HID, "ACPI0007") Name (_UID, 0) Method (_STA, 0, NotSerialized) { Return (0x0F) } Method (_LPI, 0, NotSerialized) { Return (LPIM) } }
                Device (C001) { Name (_HID, "ACPI0007") Name (_UID, 1) Method (_STA, 0, NotSerialized) { Return (0x0F) } Method (_LPI, 0, NotSerialized) { Return (LPIM) } }
                Device (C002) { Name (_HID, "ACPI0007") Name (_UID, 2) Method (_STA, 0, NotSerialized) { Return (0x0F) } Method (_LPI, 0, NotSerialized) { Return (LPIM) } }
                Device (C003) { Name (_HID, "ACPI0007") Name (_UID, 3) Method (_STA, 0, NotSerialized) { Return (0x0F) } Method (_LPI, 0, NotSerialized) { Return (LPIM) } }
                Device (C004) { Name (_HID, "ACPI0007") Name (_UID, 4) Method (_STA, 0, NotSerialized) { Return (0x0F) } Method (_LPI, 0, NotSerialized) { Return (LPIM) } }
                Device (C005) { Name (_HID, "ACPI0007") Name (_UID, 5) Method (_STA, 0, NotSerialized) { Return (0x0F) } Method (_LPI, 0, NotSerialized) { Return (LPIM) } }
            }

            // Cluster 1: 2x Oryon-L Prime cores (CPUs 6..7, shared 12 MiB L2, SCMI Domain 1)
            Device (CLS1)
            {
                Name (_HID, "ACPI0010")
                Name (_UID, 0x101)
                Method (_STA, 0, NotSerialized) { Return (0x0F) }

                Name (_LPI, Package ()
                {
                    0,                  // Revision
                    0x01000000,         // Level ID (Cluster power level)
                    1,                  // State Count
                    Package ()
                    {
                        9144,           // MinResidency (us) - miro.dts large-cluster-cl5 (0x23B8)
                        4133,           // WorstCaseWakeupLatency (us) - 2150 + 1983
                        1,              // Flags: Enabled (ret-pll-off, StateType=0, zero context loss)
                        0,              // ArchContextLostFlags: none (retention)
                        0,              // ResidencyCounterFrequency
                        1,              // EnabledParentState: allows SYSM platform.S0ix DRIPS
                        0x01000054,     // Exact miro.dts cluster-cl5 ret-pll-off PSCI state (0x01000054 | 0x04 == 0x01000054)
                        ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
                        ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
                        "Cluster1.CL5"
                    }
                })

                // Shared core _LPI table for Cluster 1 (Oryon-L Prime, miro.dts large-cluster1-c4)
                Name (LPIL, Package ()
                {
                    0,                  // Revision
                    0,                  // Level ID (Core level)
                    2,                  // State Count
                    Package ()
                    {
                        1,              // MinResidency (us)
                        1,              // WorstCaseWakeupLatency (us)
                        1,              // Flags: Enabled
                        0,              // ArchContextLostFlags: none
                        0,              // ResidencyCounterFrequency
                        0,              // EnabledParentState: none
                        ResourceTemplate () { Register (FFixedHW, 0x20, 0, 0xFFFFFFFF, 3) },
                        ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
                        ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
                        "OryonL.C1"
                    },
                    Package ()
                    {
                        686,            // MinResidency (us) - miro.dts large-cluster1-c4 (0x2AE)
                        302,            // WorstCaseWakeupLatency (us) - 172 + 130
                        1,              // Flags: Enabled
                        0,              // ArchContextLostFlags: none (PSCI retention, StateType=0)
                        0,              // ResidencyCounterFrequency
                        1,              // EnabledParentState: allows Cluster1.CL5
                        ResourceTemplate () { Register (FFixedHW, 0x20, 0, 0x00000004, 3) },
                        ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
                        ResourceTemplate () { Register (SystemMemory, 0, 0, 0, 0) },
                        "OryonL.C4"
                    }
                })

                Device (C006) { Name (_HID, "ACPI0007") Name (_UID, 6) Method (_STA, 0, NotSerialized) { Return (0x0F) } Method (_LPI, 0, NotSerialized) { Return (LPIL) } }
                Device (C007) { Name (_HID, "ACPI0007") Name (_UID, 7) Method (_STA, 0, NotSerialized) { Return (0x0F) } Method (_LPI, 0, NotSerialized) { Return (LPIL) } }
            }
        }

        // Generic Buttons Device (ACPI0011) — Power Button + Volume Up + Volume Down
        // Conforms to Microsoft ACPI 5.1+ Generic Buttons Device specification
        // (UUID fa6bd625-9ce8-470d-a2c7-b3ca36c4282e, aligned to Qualcomm Kailua/X2 Elite DSDT).
        // Physical hardware on Xiaomi 15 Pro (haotian / SM8750, verified from haotian.dts):
        //   - Power Button (0x01/0x81): PMK8550 PON_HLOS (SPMI0 SID 0, PID 0x13, RT_STS bit 7)
        //   - Volume Up    (0x0C/0xE9): PM8550 GPIO6     (SPMI0 SID 1, PID 0x8D, RT_STS bit 0, active-low)
        //   - Volume Down  (0x0C/0xEA): PMK8550 PON_HLOS (SPMI0 SID 0, PID 0x13, RT_STS bit 6)
        Device (BTNS)
        {
            Name (_HID, "ACPI0011")
            Name (_UID, 0)
            // Keep Generic Buttons armed in D0 during S0ix Modern Standby so HIDCLASS
            // keeps IOCTL_HID_READ_REPORT active for instant Power Button wake.
            Name (_S0W, 0)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }

            Name (_DSD, Package (0x02)
            {
                ToUUID ("fa6bd625-9ce8-470d-a2c7-b3ca36c4282e"),
                Package (0x04)
                {
                    // Collection 1: Usage Page 0x01 (Generic Desktop), Usage 0x0D (Portable Device Control)
                    Package (0x05) { Zero, One,  Zero, One,  0x0D },
                    // Button 0: Power Button (Collection 1, Usage Page 0x01, Usage 0x81 System Power Down)
                    Package (0x05) { One,  Zero, One,  One,  0x81 },
                    // Button 1: Volume Up    (Collection 1, Usage Page 0x0C, Usage 0xE9 Volume Increment)
                    Package (0x05) { One,  One,  One,  0x0C, 0xE9 },
                    // Button 2: Volume Down  (Collection 1, Usage Page 0x0C, Usage 0xEA Volume Decrement)
                    Package (0x05) { One,  0x02, One,  0x0C, 0xEA }
                }
            })
        }

        // Standard Microsoft Low Power S0 Idle (S0ix / Modern Standby) uPEP Controller (PNP0D80)
        // Binds to Windows inbox machine.inf (*PNP0D80) and supplies LPS0 _DSM constraints & hooks
        // (UUID c4eb40a0-6cd2-11e2-bcfd-0800200c9a66) for Windows 11 ARM64 Modern Standby.
        Device (PEP0)
        {
            Name (_HID, "PNP0D80")
            Name (_UID, 0)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }

            Method (_DSM, 4, Serialized)
            {
                If ((Arg0 == ToUUID ("c4eb40a0-6cd2-11e2-bcfd-0800200c9a66")))
                {
                    If ((Arg2 == Zero))
                    {
                        // Functions 0..6 supported: Query, Constraints, Crashdump,
                        // Screen Off, Screen On, LPS0 Entry, LPS0 Exit
                        Return (Buffer (0x01) { 0x7F })
                    }
                    If ((Arg2 == One))
                    {
                        // Device D3 constraints for S0ix DRIPS entry
                        Return (Package ()
                        {
                            Package () { "\\_SB.GPU0", 0x01, 0x00, Package () { 0x00, 0x03 } },
                            Package () { "\\_SB.UFS0", 0x01, 0x00, Package () { 0x00, 0x03 } },
                            Package () { "\\_SB.TP00", 0x01, 0x00, Package () { 0x00, 0x03 } },
                            Package () { "\\_SB.USB0", 0x01, 0x00, Package () { 0x00, 0x03 } },
                            Package () { "\\_SB.BTHU", 0x01, 0x00, Package () { 0x00, 0x03 } },
                            Package () { "\\_SB.VID0", 0x01, 0x00, Package () { 0x00, 0x03 } },
                            Package () { "\\_SB.QUP0", 0x01, 0x00, Package () { 0x00, 0x03 } },
                            Package () { "\\_SB.ADSP", 0x01, 0x00, Package () { 0x00, 0x03 } },
                            Package () { "\\_SB.NSP0", 0x01, 0x00, Package () { 0x00, 0x03 } }
                        })
                    }
                    If ((Arg2 == 0x02))
                    {
                        Return (Package () {})
                    }
                    // Functions 3 (Display Off), 4 (Display On), 5 (LPS0 Entry), 6 (LPS0 Exit)
                    Return (Zero)
                }
                Return (Buffer (0x01) { 0x00 })
            }
        }

        // Standard ACPI Processor Aggregator Device (aligned to Qualcomm Kailua/X2 Elite DSDT)
        Device (AGR0)
        {
            Name (_HID, "ACPI000C")
            Name (_UID, 0)
            Name (_PUR, Package (0x02) { 1, 0 })
            Method (_STA, 0, NotSerialized) { Return (0x0F) }
        }

        Device (UFS0)
        {
            Name (_HID, "HTN8750")
            Name (_UID, 0)
            Name (_CCA, 1)
            Name (_S0W, 3)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }

            // Addresses and interrupt are taken from the haotian UFS DT node.
            // DT SPI 0x109 maps to ACPI GSI 0x129; flag 0x4 is level-high.
            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0x01D84000, 0x00003000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive, ,, )
                    { 0x129 }
            })

            Device (DEV0)
            {
                Name (_ADR, 0)
                Name (_RMV, 0)
            }
        }

        Device (TP00)
        {
            Name (_HID, "HTN3910")
            Name (_UID, 0)
            Name (_S0W, 3)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }

            // SM8750 TLMM (0x0F000000, size 0x202000) and APPS RSC DRV2 (0x16520000, size 0x10000)
            // verified from live_fdt.dtb, pinctrl-sun.ko, and RpmhDxe.efi.
            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0x0F000000, 0x00202000)
                Memory32Fixed (ReadWrite, 0x16520000, 0x00010000)
            })
        }

        // Adreno 830v2 Full Display + 3D + Video GPU (chip_id 0x44050001, GMU, GPUCC, GX_CLKCTL, Adreno SMMU).
        // Aligned to Qualcomm Snapdragon X2 Elite / Kailua ACPI GPU0: _CLS Display Controller,
        // _S0W=3 (D3hot in Modern Standby), _DOD + MON0 (_ADR 0x00010100 matching PostDisplayAcpiId 0x100).
        // WCN0 (Peach v2 WLAN) is installed dynamically via PcieSsdt only after PCIe0 link-up.
        Device (GPU0)
        {
            Name (_HID, "HTN0830")
            Name (_CID, "QCOM0830")
            Name (_UID, 0)
            Name (_CCA, 1)
            Name (_CLS, Package (0x03) { 0x03, 0x00, 0x00 })
            Name (_S0W, 3)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }

            Name (_DOD, Package (0x01)
            {
                0x00010100
            })

            Device (MON0)
            {
                Name (_ADR, 0x00010100)
            }

            Name (_CRS, ResourceTemplate ()
            {
                // GPU_SUBSYS: core (0x03D00000), RSCC (0x03D50000), cx_dbgc (0x03D61000),
                // gxclkctl (0x03D64000), GMU (0x03D6C000), GPUCC (0x03D90000), cx_misc (0x03D9E000)
                Memory32Fixed (ReadWrite, 0x03D00000, 0x000A0000)
                // Adreno SMMU-500 (dma-coherent, SIDs 0/1 GPU, 5 GMU)
                Memory32Fixed (ReadWrite, 0x03DA0000, 0x00040000)
                // GCC GPU clocks (gcc_qmip_gpu_ahb, gcc_gpu_gemnoc_gfx, gcc_ddrss_gpu_axi)
                Memory32Fixed (ReadWrite, 0x00171000, 0x00001000)
                // QFPROM speed_bin fuse (offset 0x138, bits [8:0])
                Memory32Fixed (ReadWrite, 0x221C8000, 0x00001000)
                // GPU IRQ (SPI 300 -> GSI 0x14C), GMU HFI (SPI 304 -> 0x150),
                // GMU (SPI 305 -> 0x151), Adreno SMMU Global (SPI 674 -> 0x2C2)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive, ,, )
                    { 0x14C, 0x150, 0x151, 0x2C2 }
            })
        }

        // =====================================================================
        // SM8750-AB Hardware ACPI Prerequisite Nodes (verified from haotian live_fdt.dts)
        // Custom HTN* HIDs reserve non-overlapping _CRS MMIO/GSI windows for future
        // Haotian KMDF/WDM drivers without triggering inbox drivers on unclocked/TZ MMIO.
        // =====================================================================

        // USB 3.2 Gen2 (DWC3 + SSUSB wrapper + eUSB2 HS PHY + QMP USB3/DP combo PHY)
        Device (USB0)
        {
            Name (_HID, "HTN0A60")
            Name (_UID, 0)
            Name (_CCA, 1)
            Name (_S0W, 3)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }

            Name (_CRS, ResourceTemplate ()
            {
                // DWC3 + SSUSB core (0x0A600000, 1 MiB)
                Memory32Fixed (ReadWrite, 0x0A600000, 0x00100000)
                // TCSR USB3 dyn_en_dis page (0x01FC6000, 4 KiB)
                Memory32Fixed (ReadWrite, 0x01FC6000, 0x00001000)
                // eUSB2 HS PHY + EUD enable (0x088E2000..0x088E3FFF)
                Memory32Fixed (ReadWrite, 0x088E2000, 0x00002000)
                // QMP USB3/DP Combo PHY (0x088E8000, 16 KiB)
                Memory32Fixed (ReadWrite, 0x088E8000, 0x00004000)
                // DWC3 IRQ (SPI 0x85 -> GSI 0xA5), SSUSB pwr_event (SPI 0x82 -> GSI 0xA2)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive, ,, )
                    { 0xA5, 0xA2 }
            })
        }

        // SPMI PMIC Arbiter (PM8550 / PMK8550 / PM8010 battery, charger, PON, haptics)
        Device (SPMI)
        {
            Name (_HID, "HTN0C40")
            Name (_UID, 0)
            Name (_S0W, 3)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }

            Name (_CRS, ResourceTemplate ()
            {
                // cnfg, core, chnls, obsrvr, intr (live_fdt.dts qcom,spmi@c42d000)
                Memory32Fixed (ReadWrite, 0x0C42D000, 0x00004000)
                Memory32Fixed (ReadWrite, 0x0C400000, 0x00003000)
                Memory32Fixed (ReadWrite, 0x0C500000, 0x00400000)
                Memory32Fixed (ReadWrite, 0x0C440000, 0x00080000)
                Memory32Fixed (ReadWrite, 0x0C4C0000, 0x00010000)
            })
        }

        // IPCC Inter-Processor Communication + AOSS QMP (GLINK / ADSP / CDSP / AOP)
        Device (IPCC)
        {
            Name (_HID, "HTN0406")
            Name (_UID, 0)
            Name (_S0W, 3)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }

            Name (_CRS, ResourceTemplate ()
            {
                // IPCC MPROC (0x00406000), IPCC Compute L0 (0x00443000), AOSS QMP (0x0C300000)
                Memory32Fixed (ReadWrite, 0x00406000, 0x00001000)
                Memory32Fixed (ReadWrite, 0x00443000, 0x00001000)
                Memory32Fixed (ReadWrite, 0x0C300000, 0x00001000)
                // IPCC MPROC (SPI 0xE5 -> GSI 0x105), IPCC Compute L0 (SPI 0xE6 -> GSI 0x106)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive, ,, )
                    { 0x105, 0x106 }
            })
        }

        // ADSP Subsystem (Audio, PMIC GLINK Battery/Charger/UCSI, Sensors)
        Device (ADSP)
        {
            Name (_HID, "HTN0300")
            Name (_UID, 0)
            Name (_S0W, 3)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }

            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0x03000000, 0x00010000)
            })
        }

        // CDSP / Hexagon NPU Subsystem
        Device (NSP0)
        {
            Name (_HID, "HTN3230")
            Name (_UID, 0)
            Name (_S0W, 3)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }

            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0x32300000, 0x00010000)
            })
        }

        // Iris Video Codec v2 (Hardware H.264/HEVC/AV1/VP9 decode & encode)
        Device (VID0)
        {
            Name (_HID, "HTN0AA0")
            Name (_UID, 0)
            Name (_CCA, 1)
            Name (_S0W, 3)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }

            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0x0AA00000, 0x000F0000)
                // VIDC IRQ (SPI 0xAE -> GSI 0xCE)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive, ,, )
                    { 0xCE }
            })
        }

        // TSENS v2 Thermal Sensors (4 controllers: TSENS0..3, TM + SROT)
        Device (TSEN)
        {
            Name (_HID, "HTN0C22")
            Name (_UID, 0)
            Name (_S0W, 3)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }

            Name (_CRS, ResourceTemplate ()
            {
                // TSENS0..3 TM (0x0C222000..0x0C225FFF) and SROT (0x0C228000..0x0C22BFFF)
                Memory32Fixed (ReadWrite, 0x0C222000, 0x00004000)
                Memory32Fixed (ReadWrite, 0x0C228000, 0x00004000)
                // uplow (SPI 0x303..0x306 -> GSI 0x323..0x326), critical (SPI 0x1E4..0x1E7 -> GSI 0x204..0x207)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive, ,, )
                    { 0x323, 0x324, 0x325, 0x326, 0x204, 0x205, 0x206, 0x207 }
            })
        }

        // CPUCP v2 + SCMI Shared Memory (DVFS / thermal telemetry mailbox)
        Device (CPCP)
        {
            Name (_HID, "HTN1783")
            Name (_UID, 0)
            Name (_S0W, 3)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }

            Name (_CRS, ResourceTemplate ()
            {
                // SCMI shmem (0x17B4E000), CPUCP TX (0x17830000), CPUCP RX (0x16430000)
                Memory32Fixed (ReadWrite, 0x17B4E000, 0x00001000)
                Memory32Fixed (ReadWrite, 0x17830000, 0x00001000)
                Memory32Fixed (ReadWrite, 0x16430000, 0x00005000)
                // CPUCP IRQ (SPI 0x1A -> GSI 0x3A)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive, ,, )
                    { 0x3A }
            })
        }

        // Bluetooth HCI GENI High-Speed UART (hsuart0 @ 0x00898000)
        Device (BTHU)
        {
            Name (_HID, "HTN0898")
            Name (_UID, 0)
            Name (_CCA, 1)
            Name (_S0W, 3)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }

            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0x00898000, 0x00004000)
                // GENI HSUART0 IRQ (SPI 0x1CD -> GSI 0x1ED)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive, ,, )
                    { 0x1ED }
            })
        }

        // QUPv3 GENI Serial Engine Wrappers (I2C Hub, QUPv3_1, QUPv3_2)
        Device (QUP0)
        {
            Name (_HID, "HTN09C0")
            Name (_UID, 0)
            Name (_CCA, 1)
            Name (_S0W, 3)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }

            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0x009C0000, 0x00002000)
                Memory32Fixed (ReadWrite, 0x00AC0000, 0x00002000)
                Memory32Fixed (ReadWrite, 0x008C0000, 0x00002000)
            })
        }

        // APPS SMMU-500 (System IOMMU for PCIe, USB, UFS, QUPv3, VIDC)
        Device (MMU0)
        {
            Name (_HID, "HTN1500")
            Name (_UID, 0)
            Name (_CCA, 1)
            Name (_S0W, 3)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }

            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0x15000000, 0x00100000)
                // APPS SMMU Global Fault IRQ (SPI 0x41 -> GSI 0x61)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive, ,, )
                    { 0x61 }
            })
        }
    }
}
