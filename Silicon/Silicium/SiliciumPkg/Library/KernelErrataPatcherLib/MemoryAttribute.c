/**
  Based on https://github.com/SamuelTulach/rainbow

  Copyright (c) 2021 Samuel Tulach
  Copyright (c) 2022-2023 DuoWoA authors
  Copyright (c) 2026 Project Silicium

  SPDX-License-Identifier: MIT
**/

#include <Library/DebugLib.h>
#include <Library/UefiBootServicesTableLib.h>

#include <Protocol/MemoryAttribute.h>

#include "KernelErrataPatcherLib.h"

//
// Global Variables
//
STATIC EFI_MEMORY_ATTRIBUTE_PROTOCOL *mMemoryAttributeProtocol;

//
// Winload Memory
//
extern EFI_PHYSICAL_ADDRESS mWinloadBase;
extern EFI_PHYSICAL_ADDRESS mWinloadEnd;

/**
  Sets or clears EFI_MEMORY_RO on a page-aligned memory range when the
  Memory Attribute Protocol is available.
**/
EFI_STATUS
SetMemoryRangeProtection (
  IN EFI_PHYSICAL_ADDRESS  Base,
  IN UINTN                 Length,
  IN BOOLEAN               Enable
  )
{
  UINTN AlignedLength;

  if (mMemoryAttributeProtocol == NULL) {
    return EFI_SUCCESS;
  }

  if ((Base == 0) || (Length == 0)) {
    return EFI_INVALID_PARAMETER;
  }

  AlignedLength = ALIGN_VALUE (Length, EFI_PAGE_SIZE);

  return Enable ? mMemoryAttributeProtocol->SetMemoryAttributes   (mMemoryAttributeProtocol, Base, AlignedLength, EFI_MEMORY_RO)
                : mMemoryAttributeProtocol->ClearMemoryAttributes (mMemoryAttributeProtocol, Base, AlignedLength, EFI_MEMORY_RO);
}

EFI_STATUS
SetWinloadProtection (IN BOOLEAN Enable)
{
  if ((mWinloadBase == 0) || (mWinloadEnd <= mWinloadBase)) {
    return EFI_INVALID_PARAMETER;
  }

  return SetMemoryRangeProtection (mWinloadBase, (UINTN)(mWinloadEnd - mWinloadBase), Enable);
}

EFI_STATUS
LocateMemoryAttributeProtocol (VOID)
{
  // Locate Memory Attribute Protocol
  gBS->LocateProtocol (&gEfiMemoryAttributeProtocolGuid, NULL, (VOID *)&mMemoryAttributeProtocol);

  return EFI_SUCCESS;
}
