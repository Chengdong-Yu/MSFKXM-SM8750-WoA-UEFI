/**
  Based on https://github.com/SamuelTulach/rainbow

  Copyright (c) 2021 Samuel Tulach
  Copyright (c) 2022-2023 DuoWoA authors
  Copyright (c) 2026 Project Silicium

  SPDX-License-Identifier: MIT
**/

#include <Library/DebugLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/AssemblyUtilsLib.h>
#include <Library/BaseLib.h>

#include "KernelErrataPatcherLib.h"
#include "Winload.h"

#define ARM64_MAX_BRANCH_DISTANCE  0x07FFFFFCULL

//
// Winload Memory
//
EFI_PHYSICAL_ADDRESS mWinloadBase     = 0;
EFI_PHYSICAL_ADDRESS mWinloadEnd      = 0;
STATIC EFI_PHYSICAL_ADDRESS mWinloadUsedEnd = 0;

/**
  Locates the .text section of an in-memory PE64 image and returns its base,
  unpadded code end, and page-aligned mapped end.
**/
EFI_STATUS
GetPeTextSectionRange (
  IN  EFI_PHYSICAL_ADDRESS  Base,
  IN  UINTN                 ImageSize,
  OUT EFI_PHYSICAL_ADDRESS  *TextBase,
  OUT EFI_PHYSICAL_ADDRESS  *TextUsedEnd,
  OUT EFI_PHYSICAL_ADDRESS  *TextMappedEnd
  )
{
  EFI_IMAGE_DOS_HEADER      *DosHeader;
  EFI_IMAGE_NT_HEADERS64    *NtHeader;
  EFI_IMAGE_SECTION_HEADER  *SectionHeader;
  UINTN                     SectionHeadersEnd;
  UINT32                    UsedSize;
  UINT32                    MappedSize;

  if ((Base == 0) || (ImageSize < sizeof (EFI_IMAGE_DOS_HEADER)) ||
      (TextBase == NULL) || (TextUsedEnd == NULL) || (TextMappedEnd == NULL))
  {
    return EFI_INVALID_PARAMETER;
  }

  DosHeader = (EFI_IMAGE_DOS_HEADER *)(UINTN)Base;
  if ((DosHeader->e_magic != EFI_IMAGE_DOS_SIGNATURE) ||
      ((UINTN)DosHeader->e_lfanew + sizeof (EFI_IMAGE_NT_HEADERS64) > ImageSize))
  {
    return EFI_NOT_FOUND;
  }

  NtHeader = (EFI_IMAGE_NT_HEADERS64 *)(UINTN)(Base + DosHeader->e_lfanew);
  if ((NtHeader->Signature != EFI_IMAGE_NT_SIGNATURE) ||
      (NtHeader->OptionalHeader.Magic != EFI_IMAGE_NT_OPTIONAL_HDR64_MAGIC))
  {
    return EFI_NOT_FOUND;
  }

  SectionHeader     = (EFI_IMAGE_SECTION_HEADER *)((UINTN)&NtHeader->OptionalHeader + NtHeader->FileHeader.SizeOfOptionalHeader);
  SectionHeadersEnd = (UINTN)SectionHeader - (UINTN)Base +
                      (UINTN)NtHeader->FileHeader.NumberOfSections * sizeof (EFI_IMAGE_SECTION_HEADER);
  if (SectionHeadersEnd > ImageSize) {
    return EFI_NOT_FOUND;
  }

  for (UINT16 i = 0; i < NtHeader->FileHeader.NumberOfSections; i++) {
    if (AsciiStrnCmp ((CHAR8 *)SectionHeader[i].Name, ".text", EFI_IMAGE_SIZEOF_SHORT_NAME) != 0) {
      continue;
    }

    UsedSize   = SectionHeader[i].Misc.VirtualSize;
    MappedSize = MAX (UsedSize, SectionHeader[i].SizeOfRawData);
    if ((UsedSize == 0) ||
        ((UINTN)SectionHeader[i].VirtualAddress + UsedSize > ImageSize))
    {
      return EFI_NOT_FOUND;
    }

    *TextBase      = Base + SectionHeader[i].VirtualAddress;
    *TextUsedEnd   = *TextBase + UsedSize;
    *TextMappedEnd = *TextBase + ALIGN_VALUE ((UINTN)MappedSize, EFI_PAGE_SIZE);
    return EFI_SUCCESS;
  }

  return EFI_NOT_FOUND;
}

STATIC
EFI_STATUS
GetTextMemory (
  IN EFI_PHYSICAL_ADDRESS  Base,
  IN EFI_PHYSICAL_ADDRESS  End
  )
{
  return GetPeTextSectionRange (
           Base,
           (UINTN)(End - Base),
           &mWinloadBase,
           &mWinloadUsedEnd,
           &mWinloadEnd
           );
}

STATIC
BOOLEAN
IsValidString (
  IN CONST CHAR8 *String,
  IN CONST VOID  *End)
{
  BOOLEAN ValidString = FALSE;

  // Go thru each Character
  for (UINT8 i = 0; i < 32; i++) {
    // Check for Memory End
    if ((CONST VOID *)(String + i) >= End) {
      return FALSE;
    }

    // Check for Null-Termination
    if (String[i] == '\0') {
      ValidString = TRUE;
      break;
    }

    // Check for Invalid Characters
    if (String[i] < 0x20 || String[i] > 0x7E) {
      break;
    }
  }

  return ValidString;
}

BOOLEAN
IsWinloadMemory (
  IN EFI_PHYSICAL_ADDRESS Base,
  IN EFI_PHYSICAL_ADDRESS End)
{
  // Verify Parameter
  if (Base == 0) {
    return FALSE;
  }

  // Verify Memory Size
  if (sizeof (EFI_IMAGE_DOS_HEADER) > (End - Base)) {
    return FALSE;
  }

  // Populate DOS Header
  EFI_IMAGE_DOS_HEADER *DosHeader = (EFI_IMAGE_DOS_HEADER *)Base;

  // Verify DOS Signature
  if (DosHeader->e_magic != EFI_IMAGE_DOS_SIGNATURE) {
    return FALSE;
  }

  // Verify Memory Size
  if ((DosHeader->e_lfanew + sizeof (EFI_IMAGE_NT_HEADERS64)) > (End - Base)) {
    return FALSE;
  }

  // Populate NT Header
  EFI_IMAGE_NT_HEADERS64 *NtHeader = (EFI_IMAGE_NT_HEADERS64 *)(Base + DosHeader->e_lfanew);

  // Verify NT Signature
  if (NtHeader->Signature != EFI_IMAGE_NT_SIGNATURE) {
    return FALSE;
  }

  // Verify Optional Header Magic
  if (NtHeader->OptionalHeader.Magic != EFI_IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
    return FALSE;
  }

  // Verify Data Directory Presense
  if (NtHeader->OptionalHeader.NumberOfRvaAndSizes == 0) {
    return FALSE;
  }

  // Get Export Directory
  UINT32 ExportDirRva  = NtHeader->OptionalHeader.DataDirectory[EFI_IMAGE_DIRECTORY_ENTRY_EXPORT].VirtualAddress;
  UINT32 ExportDirSize = NtHeader->OptionalHeader.DataDirectory[EFI_IMAGE_DIRECTORY_ENTRY_EXPORT].Size;

  // Verify Export Directory Presense
  if (ExportDirRva == 0 || ExportDirSize == 0) {
    return FALSE;
  }

  // Verify Memory Size
  if ((ExportDirRva + ExportDirSize) > (End - Base)) {
    return FALSE;
  }

  // Populate Export Directory
  EFI_IMAGE_EXPORT_DIRECTORY *ImgDirExport = (EFI_IMAGE_EXPORT_DIRECTORY *)(Base + ExportDirRva);

  // Verify Name Presense
  if (ImgDirExport->Name == 0) {
    return FALSE;
  }

  // Verify Memory Size
  if (ImgDirExport->Name > (End - Base)) {
    return FALSE;
  }

  // Get Export Directory Name
  CHAR8 *EntryExportName = (CHAR8 *)(Base + ImgDirExport->Name);

  // Verify Entry Export Name
  if (!IsValidString (EntryExportName, (CONST VOID *)End)) {
    return FALSE;
  }

  // Compare Export Directory Name
  if (AsciiStriCmp (EntryExportName, "winload.sys") == 0) {
    // Get Winload .text Memory
    return GetTextMemory (Base, End) == EFI_SUCCESS ? TRUE : FALSE;
  }

  return FALSE;
}

STATIC
BOOLEAN
IsBranchInRange (
  IN EFI_PHYSICAL_ADDRESS  FromAddr,
  IN EFI_PHYSICAL_ADDRESS  ToAddr
  )
{
  INT64  Delta;

  Delta = (INT64)ToAddr - (INT64)FromAddr;
  return (Delta >= -(INT64)ARM64_MAX_BRANCH_DISTANCE) &&
         (Delta <= (INT64)ARM64_MAX_BRANCH_DISTANCE);
}

VOID
PatchWinloadTransferToKernel (
  IN UINT8 *ShellCode,
  IN UINTN  ShellCodeSize)
{
  EFI_PHYSICAL_ADDRESS  CaveAddr;
  EFI_PHYSICAL_ADDRESS  TailJumpAddr;
  UINTN                 TotalPatchBytes;
  CONST UINT8           *CaveBytes;

  // Verify Winload Memory Range
  if ((mWinloadBase == 0) || (mWinloadUsedEnd <= mWinloadBase) || (mWinloadEnd < mWinloadUsedEnd) ||
      (ShellCode == NULL) || (ShellCodeSize == 0) || ((ShellCodeSize % ARM64_INSTRUCTION_LENGTH) != 0))
  {
    return;
  }

  // Place the shellcode + trailing `B TransferToKernelAddr` in the zero-padded
  // tail of winload.efi's mapped .text page rather than below .text start.
  CaveAddr        = ALIGN_VALUE (mWinloadUsedEnd, 16ULL);
  TailJumpAddr    = CaveAddr + ShellCodeSize;
  TotalPatchBytes = ShellCodeSize + ARM64_INSTRUCTION_LENGTH;
  if ((CaveAddr < mWinloadUsedEnd) || (CaveAddr + TotalPatchBytes > mWinloadEnd)) {
    DEBUG ((EFI_D_ERROR, "[WINLOAD] Insufficient .text tail cave for %u bytes!\n", (UINT32)TotalPatchBytes));
    return;
  }

  CaveBytes = (CONST UINT8 *)(UINTN)CaveAddr;
  for (UINTN Offset = 0; Offset < TotalPatchBytes; Offset++) {
    if (CaveBytes[Offset] != 0) {
      DEBUG ((EFI_D_ERROR, "[WINLOAD] Non-zero byte in .text tail cave at +0x%x!\n", (UINT32)Offset));
      return;
    }
  }

  // Go thru each Codebase Semester
  for (UINT8 i = 0; i < ARRAY_SIZE (CodebaseSemester); i++) {
    EFI_PHYSICAL_ADDRESS TransferToKernelAddr = mWinloadBase + CodebaseSemester[i].TransferToKernelOffset;

    if ((TransferToKernelAddr >= mWinloadUsedEnd) ||
        !IsBranchInRange (TailJumpAddr, TransferToKernelAddr))
    {
      continue;
    }

    // Parse TransferToKernel Function Callsite
    for (EFI_PHYSICAL_ADDRESS Current = TransferToKernelAddr;
         Current + ARM64_TOTAL_INSTRUCTION_LENGTH (2) <= mWinloadUsedEnd;
         Current += ARM64_INSTRUCTION_LENGTH)
    {
      if (ARM64_INSTRUCTION (Current) != ARM64_BRANCH_LOCATION_INSTRUCTION (Current, TransferToKernelAddr)) {
        continue;
      }

      if (ARM64_INSTRUCTION (Current + ARM64_TOTAL_INSTRUCTION_LENGTH (1)) != CodebaseSemester[i].TargetInstruction) {
        continue;
      }

      if (!IsBranchInRange (Current, CaveAddr)) {
        continue;
      }

      DEBUG ((EFI_D_WARN, "[WINLOAD] Detected Codebase Semester = %a\n", CodebaseSemester[i].Name));

      // Inject ShellCode + trailing unconditional branch to original TransferToKernelAddr
      CopyMem ((VOID *)(UINTN)CaveAddr, (CONST VOID *)ShellCode, ShellCodeSize);
      ARM64_INSTRUCTION (TailJumpAddr) = ARM64_UNCONDITIONAL_JUMP_INSTRUCTION (TailJumpAddr, TransferToKernelAddr);

      // Redirect callsite BL to CaveAddr
      ARM64_INSTRUCTION (Current) = ARM64_BRANCH_LOCATION_INSTRUCTION (Current, CaveAddr);

      // Flush Cache
      WriteBackInvalidateDataCacheRange ((VOID *)(UINTN)CaveAddr, TotalPatchBytes);
      InvalidateInstructionCacheRange   ((VOID *)(UINTN)CaveAddr, TotalPatchBytes);
      WriteBackInvalidateDataCacheRange ((VOID *)(UINTN)Current, ARM64_INSTRUCTION_LENGTH);
      InvalidateInstructionCacheRange   ((VOID *)(UINTN)Current, ARM64_INSTRUCTION_LENGTH);

      DEBUG ((EFI_D_WARN, "[WINLOAD] Injected Shell Code at 0x%p (%u bytes)\n", CaveAddr, (UINT32)TotalPatchBytes));
      DEBUG ((EFI_D_WARN, "[WINLOAD] Patched Branch Instruction at 0x%p\n", Current));
      return;
    }
  }

  DEBUG ((EFI_D_ERROR, "[WINLOAD] Failed to Detect Codebase Semester!\n"));
}
