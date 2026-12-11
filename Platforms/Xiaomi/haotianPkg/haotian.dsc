##
#  Copyright (c) 2011 - 2022, ARM Limited. All rights reserved.
#  Copyright (c) 2014, Linaro Limited. All rights reserved.
#  Copyright (c) 2015 - 2020, Intel Corporation. All rights reserved.
#  Copyright (c) 2018, Bingxing Wang. All rights reserved.
#  Copyright (c) Microsoft Corporation.
#
#  SPDX-License-Identifier: BSD-2-Clause-Patent
##

################################################################################
#
# Defines Section - statements that will be processed to create a Makefile.
#
################################################################################
[Defines]
  PLATFORM_NAME                  = haotian
  PLATFORM_GUID                  = 3A6A0E79-5D5A-4E5A-9E14-4B7F7D9B4A20
  PLATFORM_VERSION               = 0.1
  DSC_SPECIFICATION              = 0x00010005
  OUTPUT_DIRECTORY               = Build/haotianPkg
  SUPPORTED_ARCHITECTURES        = AARCH64
  BUILD_TARGETS                  = RELEASE|DEBUG
  SKUID_IDENTIFIER               = DEFAULT
  FLASH_DEFINITION               = haotianPkg/haotian.fdf
  USE_CUSTOM_DISPLAY_DRIVER      = 0

  #
  # Device evidence: SUN-2-AB SKU, soc0 revision 2.0, and eight CPUs present.
  # This matches the SM8750-AB branch in PakalaPkg and the annibale SOC_TYPE=0.
  # 0 = SM8750-AB
  # 1 = SM8750-3-AB
  # 2 = SM8750-AC
  #
  SOC_TYPE                       = 0

!include PakalaPkg/PakalaPkg.dsc.inc

[PcdsFixedAtBuild]
  #
  # DDR Memory
  #
  gArmTokenSpaceGuid.PcdSystemMemoryBase|0x80000000

  #
  # UEFI Stack
  #
  gArmPlatformTokenSpaceGuid.PcdCPUCoresStackBase|0xA760D000
  gArmPlatformTokenSpaceGuid.PcdCPUCorePrimaryStackSize|0x40000

  #
  # SMBIOS
  #
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemManufacturer|"Xiaomi"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemModel|"Xiaomi 15 Pro"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemRetailModel|"haotian"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemRetailSku|"2410DPN6CC"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemBoardModel|"haotian"

  #
  # Simple Frame Buffer
  #
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferWidth|1440
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferHeight|3200
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferColorDepth|32

  #
  # Platform PEI
  #
  gQcomPkgTokenSpaceGuid.PcdPlatformType|"LA"

[LibraryClasses]
  #
  # Memory Libraries
  #
  MemoryMapLib|haotianPkg/Library/MemoryMapLib/MemoryMapLib.inf

  #
  # Reset Libraries (PSCI SYSTEM_RESET2 warm reset for ramoops retention)
  #
  HwResetSystemLib|haotianPkg/Library/HaotianResetSystemLib/HaotianResetSystemLib.inf
  ResetSystemLib|haotianPkg/Library/HaotianResetSystemLib/HaotianResetSystemLib.inf

  #
  # QCOM Libraries
  #
  ConfigurationMapLib|haotianPkg/Library/ConfigurationMapLib/ConfigurationMapLib.inf

[Components]
  #
  # ACPI Tables
  #
  haotianPkg/AcpiTables.inf

  #
  # Platform Drivers
  #
  haotianPkg/Drivers/HaotianPcieInitDxe/HaotianPcieInitDxe.inf
