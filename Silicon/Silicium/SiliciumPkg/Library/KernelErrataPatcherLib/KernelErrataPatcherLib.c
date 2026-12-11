/**
  Based on https://github.com/SamuelTulach/rainbow

  Copyright (c) 2021 Samuel Tulach
  Copyright (c) 2022-2023 DuoWoA authors
  Copyright (c) 2026 Project Silicium

  SPDX-License-Identifier: MIT
**/

#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DebugLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/ErrataPatchesLib.h>
#include <Library/PerformanceLib.h>

#include <Protocol/LoadedImage.h>

#include "KernelErrataPatcherLib.h"

#define HAOTIAN_RAMOOPS_CONSOLE_BASE   0xA3500000ULL
#define HAOTIAN_RAMOOPS_CONSOLE_SIZE   0x00040000ULL
#define HAOTIAN_RAMOOPS_SIG            0x43474244U
#define HAOTIAN_RAMOOPS_MAGIC_OFFSET   0x0003FF00ULL
#define HAOTIAN_RAMOOPS_MAGIC_COOKIE   0x57494E4C4F473837ULL

typedef EFI_STATUS (EFIAPI *HAOTIAN_PM_PON_SET_SPARE_REG) (
  IN UINT32  PmicDeviceIndex,
  IN UINT32  SpareReg,
  IN UINT8   SetValue,
  IN UINT8   Mask
  );

typedef struct {
  UINT64                        Revision;
  VOID                          *GetSpareReg;
  HAOTIAN_PM_PON_SET_SPARE_REG  SetSpareReg;
} HAOTIAN_PMIC_PON_PROTOCOL;

STATIC
UINT64
HaotianQcomScmCall (
  IN UINT64  FnId,
  IN UINT64  Arg1,
  IN UINT64  Arg2,
  IN UINT64  Arg3
  )
{
  UINT64  R0   = FnId;
  UINT64  R1   = Arg1;
  UINT64  R2   = Arg2;
  UINT64  R3   = Arg3;
  UINT64  R6   = 0;
  UINTN   Spin = 0;

  do {
    register UINT64  X0 __asm__ ("x0") = R0;
    register UINT64  X1 __asm__ ("x1") = R1;
    register UINT64  X2 __asm__ ("x2") = R2;
    register UINT64  X3 __asm__ ("x3") = R3;
    register UINT64  X4 __asm__ ("x4") = 0;
    register UINT64  X5 __asm__ ("x5") = 0;
    register UINT64  X6 __asm__ ("x6") = R6;
    register UINT64  X7 __asm__ ("x7") = 0;

    __asm__ volatile (
      "smc #0"
      : "+r" (X0), "+r" (X1), "+r" (X2), "+r" (X3), "+r" (X6)
      : "r" (X4), "r" (X5), "r" (X7)
      : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory"
      );

    if (X0 != 1ULL) {
      return X0;
    }

    R0 = 1ULL;
    R6 = X6;
  } while (++Spin < 64U);

  return 1ULL;
}

STATIC
VOID
RamoopsAppendStr (
  IN OUT UINT8        *Buf,
  IN OUT UINT32       *Pos,
  IN     CONST CHAR8  *Str
  )
{
  while (*Str != '\0' && *Pos < 0x3EF00U) {
    Buf[12 + (*Pos)++] = (UINT8)(*Str++);
  }
}

STATIC
VOID
RamoopsAppendHex32 (
  IN OUT UINT8   *Buf,
  IN OUT UINT32  *Pos,
  IN     UINT32  Val
  )
{
  INTN   Shift;
  UINT8  Nib;

  for (Shift = 28; Shift >= 0 && *Pos < 0x3EF00U; Shift -= 4) {
    Nib = (UINT8)((Val >> Shift) & 0xFU);
    Buf[12 + (*Pos)++] = (UINT8)((Nib < 10) ? ('0' + Nib) : ('a' + Nib - 10));
  }
}

//
// gBS Function Backups
//
STATIC EFI_IMAGE_START        mOrigStartImage       = NULL;
STATIC EFI_ALLOCATE_PAGES     mOrigAllocatePages    = NULL;
STATIC EFI_EXIT_BOOT_SERVICES mOrigExitBootServices = NULL;

//
// Winload Memory
//
extern EFI_PHYSICAL_ADDRESS mWinloadBase;
extern EFI_PHYSICAL_ADDRESS mWinloadEnd;

/**
  Patches trapped system-register reads inside a UEFI boot application (such as
  bootmgfw.efi's BlArchTrapHandler) right before execution begins.
**/
STATIC
EFI_STATUS
EFIAPI
KepStartImageHook (
  IN  EFI_HANDLE  ImageHandle,
  OUT UINTN       *ExitDataSize,
  OUT CHAR16      **ExitData OPTIONAL
  )
{
  EFI_LOADED_IMAGE_PROTOCOL  *LoadedImage;
  EFI_PHYSICAL_ADDRESS       TextBase;
  EFI_PHYSICAL_ADDRESS       TextUsedEnd;
  EFI_PHYSICAL_ADDRESS       TextMappedEnd;
  EFI_STATUS                 Status;

  gBS->StartImage = mOrigStartImage;
  gBS->Hdr.CRC32  = 0;
  gBS->CalculateCrc32 (gBS, sizeof (EFI_BOOT_SERVICES), &gBS->Hdr.CRC32);

  Status = gBS->HandleProtocol (
                  ImageHandle,
                  &gEfiLoadedImageProtocolGuid,
                  (VOID **)&LoadedImage
                  );
  if (!EFI_ERROR (Status) && (LoadedImage != NULL) &&
      (LoadedImage->ImageBase != NULL) && (LoadedImage->ImageSize != 0))
  {
    Status = GetPeTextSectionRange (
               (EFI_PHYSICAL_ADDRESS)(UINTN)LoadedImage->ImageBase,
               (UINTN)LoadedImage->ImageSize,
               &TextBase,
               &TextUsedEnd,
               &TextMappedEnd
               );
    if (!EFI_ERROR (Status)) {
      if (!EFI_ERROR (SetMemoryRangeProtection (TextBase, (UINTN)(TextMappedEnd - TextBase), FALSE))) {
        ApplyPlatformErrataPatches (TextBase, TextUsedEnd);
        SetMemoryRangeProtection (TextBase, (UINTN)(TextMappedEnd - TextBase), TRUE);
      }
    }
  }

  return mOrigStartImage (ImageHandle, ExitDataSize, ExitData);
}

STATIC
BOOLEAN
KepParseAllocatedMemory (
  IN EFI_PHYSICAL_ADDRESS Base,
  IN UINTN                Pages,
  IN EFI_MEMORY_TYPE      MemoryType)
{
  // Set Default Loader Range Details
  STATIC EFI_PHYSICAL_ADDRESS LoaderBase[MAX_LOADER_RANGES] = {0};
  STATIC EFI_PHYSICAL_ADDRESS LoaderEnd[MAX_LOADER_RANGES]  = {0};
  STATIC UINT8                LoaderCount                   = 0;

  // Save Memory Allocation
  if (MemoryType == EfiLoaderCode && LoaderCount < MAX_LOADER_RANGES) {
    LoaderBase[LoaderCount] = Base;
    LoaderEnd[LoaderCount]  = Base + EFI_PAGES_TO_SIZE (Pages);
    LoaderCount++;
  }

  // Go thru Saved Memory Allocations
  for (UINT8 i = 0; i < LoaderCount; i++) {
    // Check for Winload Memory
    if (IsWinloadMemory (LoaderBase[i], LoaderEnd[i])) {
      return TRUE;
    }
  }

  return FALSE;
}

EFI_STATUS
EFIAPI
KepAllocatePagesHook (
  IN     EFI_ALLOCATE_TYPE     Type,
  IN     EFI_MEMORY_TYPE       MemoryType,
  IN     UINTN                 Pages,
  IN OUT EFI_PHYSICAL_ADDRESS *Memory)
{
  EFI_STATUS Status;

  // Allocate Specified Pages
  Status = mOrigAllocatePages (Type, MemoryType, Pages, Memory);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  // Parse Allocated Memory
  if (!KepParseAllocatedMemory ((EFI_PHYSICAL_ADDRESS)(*Memory), Pages, MemoryType)) {
    return EFI_SUCCESS;
  }

  // Restore Original AllocatePages
  gBS->AllocatePages = mOrigAllocatePages;

  // Calculate new CRC32
  gBS->Hdr.CRC32 = 0;
  gBS->CalculateCrc32 (gBS, sizeof (EFI_BOOT_SERVICES), &gBS->Hdr.CRC32);

  // Show Winload .text Memory Range
  DEBUG ((EFI_D_WARN, "[KEP] Winload .text Memory Range = 0x%p - 0x%p\n", mWinloadBase, mWinloadEnd));

  // Unprotect Winload .text Section
  Status = SetWinloadProtection (FALSE);
  if (EFI_ERROR (Status)) {
    DEBUG ((EFI_D_ERROR, "[KEP] Failed to Unprotect Winload .text Section! Status = %r\n", Status));
    return EFI_SUCCESS;
  }

  // Apply Platform Specific Patches
  ApplyPlatformErrataPatches (mWinloadBase, mWinloadEnd);

  // Reprotect Winload .text Section
  Status = SetWinloadProtection (TRUE);
  if (EFI_ERROR (Status)) {
    DEBUG ((EFI_D_ERROR, "[KEP] Failed to Reprotect Winload .text Section! Status = %r\n", Status));
  }

  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
KepExitBootServicesHook (
  IN EFI_HANDLE ImageHandle,
  IN UINTN      MapKey)
{
  EFI_STATUS  Status;
  UINT8      *ShellCode;
  UINTN       ShellCodeSize;

  // Restore Original EBS
  gBS->ExitBootServices = mOrigExitBootServices;

  // Calculate new CRC32
  gBS->Hdr.CRC32 = 0;
  gBS->CalculateCrc32 (gBS, sizeof (EFI_BOOT_SERVICES), &gBS->Hdr.CRC32);

  // Arm PMIC PON soft-spare reboot reason to 'recovery' (0x01 << 1 = 0x02)
  // so PSCI SYSTEM_RESET2 warm reset boots straight into Recovery without cold-resetting DDR
  {
    STATIC EFI_GUID            PmicPonGuid = { 0x97044B58, 0xFEA4, 0x4AD0, { 0x9D, 0x0B, 0xE4, 0x17, 0xD6, 0x0F, 0x11, 0xA1 } };
    HAOTIAN_PMIC_PON_PROTOCOL  *PmicPon    = NULL;
    EFI_STATUS                 PonSt       = gBS->LocateProtocol (&PmicPonGuid, NULL, (VOID **)&PmicPon);

    // Initialize persistent ramoops console buffer + capture UFS & SMMU handoff state
    UINT8   *RamoopsBase = (UINT8 *)(UINTN)HAOTIAN_RAMOOPS_CONSOLE_BASE;
    UINT32  Pos          = 0;

    // Note: Do NOT pre-arm PMIC PON SOFT_SPARE to recovery here so normal
    // Windows OOBE/setup restarts do not get diverted into Android Recovery.
    (VOID)PmicPon;

    // Arm TZ/PMK8550 warm reset & disable SDI DDR clear (matches SM8750 qcom-scm.ko)
    UINT64 SdiSt  = HaotianQcomScmCall (0xC2000109ULL, 2ULL, 1ULL, 0ULL);
    UINT64 WarmSt = HaotianQcomScmCall (0xC3000922ULL, 0ULL, 0ULL, 0ULL);

    *(UINT32 *)(RamoopsBase + 0x00) = HAOTIAN_RAMOOPS_SIG;
    *(UINT32 *)(RamoopsBase + 0x04) = 0;

    RamoopsAppendStr (RamoopsBase, &Pos, "=== HAOTIAN WIN11 RAMOOPS LOG ===\n[UEFI] EBS PonSt=");
    RamoopsAppendHex32 (RamoopsBase, &Pos, (UINT32)PonSt);
    RamoopsAppendStr (RamoopsBase, &Pos, " SdiSt=");
    RamoopsAppendHex32 (RamoopsBase, &Pos, (UINT32)SdiSt);
    RamoopsAppendStr (RamoopsBase, &Pos, " WarmSt=");
    RamoopsAppendHex32 (RamoopsBase, &Pos, (UINT32)WarmSt);

    // Snapshot UFS_MEM (0x01D84000) registers left by UFSDxe
    {
      volatile UINT32 *Ufs = (volatile UINT32 *)(UINTN)0x01D84000ULL;
      RamoopsAppendStr (RamoopsBase, &Pos, "\n[UFS] CAP=");
      RamoopsAppendHex32 (RamoopsBase, &Pos, Ufs[0x00 / 4]);
      RamoopsAppendStr (RamoopsBase, &Pos, " VER=");
      RamoopsAppendHex32 (RamoopsBase, &Pos, Ufs[0x08 / 4]);
      RamoopsAppendStr (RamoopsBase, &Pos, " HCS=");
      RamoopsAppendHex32 (RamoopsBase, &Pos, Ufs[0x30 / 4]);
      RamoopsAppendStr (RamoopsBase, &Pos, " HCE=");
      RamoopsAppendHex32 (RamoopsBase, &Pos, Ufs[0x34 / 4]);
      RamoopsAppendStr (RamoopsBase, &Pos, " UTRL=");
      RamoopsAppendHex32 (RamoopsBase, &Pos, Ufs[0x54 / 4]);
      RamoopsAppendHex32 (RamoopsBase, &Pos, Ufs[0x50 / 4]);
      RamoopsAppendStr (RamoopsBase, &Pos, " RSR=");
      RamoopsAppendHex32 (RamoopsBase, &Pos, Ufs[0x60 / 4]);
      RamoopsAppendStr (RamoopsBase, &Pos, " MCFG=");
      RamoopsAppendHex32 (RamoopsBase, &Pos, Ufs[0x300 / 4]);
    }

    // Snapshot SMMU-500 (0x15000000) StreamID 0x60 (UFS) state left by HALIOMMUDxe
    {
      UINTN   SmmuBase = 0x15000000ULL;
      UINT32  Cr0      = *(volatile UINT32 *)(SmmuBase + 0x00);
      UINT32  Id0      = *(volatile UINT32 *)(SmmuBase + 0x20);
      UINT32  Id1      = *(volatile UINT32 *)(SmmuBase + 0x24);
      UINT32  NumSmr   = Id0 & 0xFFU;
      UINT32  PgShift  = (Id1 & (1U << 31)) ? 16U : 12U;
      UINTN   CbBase   = SmmuBase + ((UINTN)(1U << (((Id1 >> 28) & 7U) + 1U)) << PgShift);
      UINT32  Idx;

      RamoopsAppendStr (RamoopsBase, &Pos, "\n[SMMU] CR0=");
      RamoopsAppendHex32 (RamoopsBase, &Pos, Cr0);
      RamoopsAppendStr (RamoopsBase, &Pos, " ID0=");
      RamoopsAppendHex32 (RamoopsBase, &Pos, Id0);
      RamoopsAppendStr (RamoopsBase, &Pos, " ID1=");
      RamoopsAppendHex32 (RamoopsBase, &Pos, Id1);

      for (Idx = 0; Idx < NumSmr && Idx < 128U; Idx++) {
        UINT32 Smr  = *(volatile UINT32 *)(SmmuBase + 0x800U + 4U * Idx);
        UINT32 S2cr = *(volatile UINT32 *)(SmmuBase + 0xC00U + 4U * Idx);
        if ((Smr & (1U << 31)) != 0) {
          UINT32 Mask = (Smr >> 16) & 0x7FFFU;
          UINT32 Id   = Smr & 0x7FFFU;
          if (((0x60U ^ Id) & ~Mask) == 0) {
            UINT32 Cb    = S2cr & 0xFFU;
            UINTN  Bank  = CbBase + ((UINTN)Cb << PgShift);
            UINT32 Cbar  = *(volatile UINT32 *)(SmmuBase + (1ULL << PgShift) + 4U * Cb);
            UINT32 Cba2r = *(volatile UINT32 *)(SmmuBase + (1ULL << PgShift) + 0x800U + 4U * Cb);
            UINT32 Sctlr = *(volatile UINT32 *)(Bank + 0x00);
            UINT32 Tcr   = *(volatile UINT32 *)(Bank + 0x30);
            UINT32 Tcr2  = *(volatile UINT32 *)(Bank + 0x10);
            UINT32 TtbrL = *(volatile UINT32 *)(Bank + 0x20);
            UINT32 TtbrH = *(volatile UINT32 *)(Bank + 0x24);

            RamoopsAppendStr (RamoopsBase, &Pos, "\n[SMMU-UFS] SMR=");
            RamoopsAppendHex32 (RamoopsBase, &Pos, Smr);
            RamoopsAppendStr (RamoopsBase, &Pos, " S2CR=");
            RamoopsAppendHex32 (RamoopsBase, &Pos, S2cr);
            RamoopsAppendStr (RamoopsBase, &Pos, " CBAR=");
            RamoopsAppendHex32 (RamoopsBase, &Pos, Cbar);
            RamoopsAppendStr (RamoopsBase, &Pos, " CBA2R=");
            RamoopsAppendHex32 (RamoopsBase, &Pos, Cba2r);
            RamoopsAppendStr (RamoopsBase, &Pos, " SCTLR=");
            RamoopsAppendHex32 (RamoopsBase, &Pos, Sctlr);
            RamoopsAppendStr (RamoopsBase, &Pos, " TCR=");
            RamoopsAppendHex32 (RamoopsBase, &Pos, Tcr);
            RamoopsAppendStr (RamoopsBase, &Pos, " TCR2=");
            RamoopsAppendHex32 (RamoopsBase, &Pos, Tcr2);
            RamoopsAppendStr (RamoopsBase, &Pos, " TTBR0=");
            RamoopsAppendHex32 (RamoopsBase, &Pos, TtbrH);
            RamoopsAppendHex32 (RamoopsBase, &Pos, TtbrL);
          }
        }
      }
    }
    // Also log HaotianPcieInitDxe v2 diagnostic struct saved at ramoops +0x3FE00
    {
      const volatile UINT32 *PcieDiag = (const volatile UINT32 *)(RamoopsBase + 0x0003FE00U);
      RamoopsAppendStr (RamoopsBase, &Pos, "\n[PCIE] MAG=");
      RamoopsAppendHex32 (RamoopsBase, &Pos, PcieDiag[0]);
      RamoopsAppendStr (RamoopsBase, &Pos, " STG=");
      RamoopsAppendHex32 (RamoopsBase, &Pos, PcieDiag[2]);
      RamoopsAppendStr (RamoopsBase, &Pos, " FLG=");
      RamoopsAppendHex32 (RamoopsBase, &Pos, PcieDiag[3]);
      RamoopsAppendStr (RamoopsBase, &Pos, " VRM=");
      RamoopsAppendHex32 (RamoopsBase, &Pos, PcieDiag[4]);
      RamoopsAppendStr (RamoopsBase, &Pos, " QMP=");
      RamoopsAppendHex32 (RamoopsBase, &Pos, PcieDiag[5]);
      RamoopsAppendStr (RamoopsBase, &Pos, " CBCR=");
      RamoopsAppendHex32 (RamoopsBase, &Pos, PcieDiag[8]);
      RamoopsAppendStr (RamoopsBase, &Pos, " PHY=");
      RamoopsAppendHex32 (RamoopsBase, &Pos, PcieDiag[9]);
      RamoopsAppendStr (RamoopsBase, &Pos, " LTSSM=");
      RamoopsAppendHex32 (RamoopsBase, &Pos, PcieDiag[10]);
      RamoopsAppendStr (RamoopsBase, &Pos, " EP=");
      RamoopsAppendHex32 (RamoopsBase, &Pos, PcieDiag[12]);
      RamoopsAppendStr (RamoopsBase, &Pos, " ACPI=");
      RamoopsAppendHex32 (RamoopsBase, &Pos, PcieDiag[19]);
    }
    RamoopsAppendStr (RamoopsBase, &Pos, "\n");
    *(UINT32 *)(RamoopsBase + 0x08) = Pos;

    ZeroMem (RamoopsBase + HAOTIAN_RAMOOPS_MAGIC_OFFSET, 0x100);
    *(UINT64 *)(RamoopsBase + HAOTIAN_RAMOOPS_MAGIC_OFFSET) = HAOTIAN_RAMOOPS_MAGIC_COOKIE;
    WriteBackInvalidateDataCacheRange (RamoopsBase, (UINTN)HAOTIAN_RAMOOPS_CONSOLE_SIZE);
  }

  // Verify Winload Memory Range
  if (mWinloadBase == 0 || mWinloadEnd == 0) {
    goto exit;
  }

  // Get Platform Shell Code
  GetPlatformShellCode (&ShellCode, &ShellCodeSize);
  if (ShellCode == NULL || ShellCodeSize == 0) {
    goto exit;
  }

  // Unprotect Winload .text Section
  Status = SetWinloadProtection (FALSE);
  if (EFI_ERROR (Status)) {
    DEBUG ((EFI_D_ERROR, "[KEP] Failed to Unprotect Winload .text Section! Status = %r\n", Status));
    goto exit;
  }

  // Patch Transfer to Kernel
  PatchWinloadTransferToKernel (ShellCode, ShellCodeSize);

  // Reprotect Winload .text Section
  Status = SetWinloadProtection (TRUE);
  if (EFI_ERROR (Status)) {
    DEBUG ((EFI_D_ERROR, "[KEP] Failed to Reprotect Winload .text Section! Status = %r\n", Status));
  }

exit:
  // Call Original EBS first so UFSDxe's EBS callback completes its final
  // SYNCHRONIZE_CACHE(10) while SMMU StreamID 0x60 is still mapped for UFSDxe.
  Status = gBS->ExitBootServices (ImageHandle, MapKey);

  // If EBS succeeded, UFSDxe will never touch UFS again. Switch SMMU-500
  // (0x15000000) StreamID 0x60 (UFS_MEM) from UFSDxe's narrow Stage-1 context
  // bank to Bypass (Type = 1) so Windows haotianufs.sys physical DMA works
  // across all 64-bit system RAM without SMMU translation faults.
  if (!EFI_ERROR (Status)) {
    UINTN   SmmuBase = 0x15000000ULL;
    UINT32  Id0      = *(volatile UINT32 *)(SmmuBase + 0x20U);
    UINT32  Id1      = *(volatile UINT32 *)(SmmuBase + 0x24U);
    UINT32  NumSmr   = Id0 & 0xFFU;
    UINT32  PgShift  = (Id1 & (1U << 31)) ? 16U : 12U;
    UINTN   CbBase   = SmmuBase + ((UINTN)(1U << (((Id1 >> 28) & 7U) + 1U)) << PgShift);
    UINT32  Idx;

    for (Idx = 0; Idx < NumSmr && Idx < 128U; Idx++) {
      UINT32 Smr = *(volatile UINT32 *)(SmmuBase + 0x800U + 4U * Idx);
      if ((Smr & (1U << 31)) != 0) {
        UINT32 Mask = (Smr >> 16) & 0x7FFFU;
        UINT32 Id   = Smr & 0x7FFFU;
        if (((0x60U ^ Id) & ~Mask) == 0) {
          UINT32 S2cr = *(volatile UINT32 *)(SmmuBase + 0xC00U + 4U * Idx);
          if (((S2cr >> 16) & 3U) == 0U) {
            UINT32 Cb   = S2cr & 0xFFU;
            UINTN  Bank = CbBase + ((UINTN)Cb << PgShift);
            UINT32 Spin;

            // Disable Stage-1 MMU (M=0) in UFSDxe's Context Bank while keeping S2CR
            // routed to this CB (S2CR.TYPE=0). That gives 1:1 physical DMA passthrough
            // across all 64-bit DDR while preserving HALIOMMUDxe's exact EnableUfsIOC
            // cache-coherency attributes (0x0a9f00e0: MTCFG=1, MemAttr=0xF, SHCFG=2,
            // RACFG=2, WACFG=2) and avoids writing global S2CR/TLB registers.
            *(volatile UINT32 *)(Bank + 0x00U) &= ~1U;
            __asm__ volatile ("dsb sy" ::: "memory");
            *(volatile UINT32 *)(Bank + 0x618U) = 0U; // CB_S1_TLBIALL
            *(volatile UINT32 *)(Bank + 0x7F0U) = 0U; // CB_TLBSYNC
            __asm__ volatile ("dsb sy" ::: "memory");
            for (Spin = 0; Spin < 10000U; Spin++) {
              if ((*(volatile UINT32 *)(Bank + 0x7F4U) & 1U) == 0U) {
                break;
              }
            }
          }
        }
      }
    }
  }

  return Status;
}

VOID
EFIAPI
ReadyToBootHandler (
  IN EFI_EVENT  Event,
  IN VOID      *Context)
{
  // Save Original gBS Functions
  mOrigStartImage       = gBS->StartImage;
  mOrigExitBootServices = gBS->ExitBootServices;
  mOrigAllocatePages    = gBS->AllocatePages;

  // Hook into gBS
  gBS->StartImage       = KepStartImageHook;
  gBS->AllocatePages    = KepAllocatePagesHook;
  gBS->ExitBootServices = KepExitBootServicesHook;

  // Calculate new CRC32
  gBS->Hdr.CRC32 = 0;
  gBS->CalculateCrc32 (gBS, sizeof (EFI_BOOT_SERVICES), &gBS->Hdr.CRC32);

  // Close Event
  gBS->CloseEvent (Event);
}

EFI_STATUS
EFIAPI
KernelErrataPatcherLibConstructor (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE *SystemTable)
{
  EFI_STATUS Status;
  EFI_EVENT  ReadyToBootEvent;

  // Create Ready To Boot Event
  Status = gBS->CreateEventEx (EVT_NOTIFY_SIGNAL, TPL_CALLBACK, ReadyToBootHandler, NULL, &gEfiEventReadyToBootGuid, &ReadyToBootEvent);
  if (EFI_ERROR (Status)) {
    DEBUG ((EFI_D_ERROR, "%a: Failed to Create Ready To Boot Event! Status = %r\n", __FUNCTION__, Status));
    return EFI_SUCCESS;
  }

  // Locate Memory Attribute Protocol
  return LocateMemoryAttributeProtocol ();
}
