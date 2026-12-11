#include <Library/DebugLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/MemoryMapHelperLib.h>
#include <Library/FdtLib.h>

//
// Global Variables
//
STATIC CHAR8 *XblDtMemoryName[] = {"DT BLOB", "XBL DT", "XBL_DT"};

EFI_STATUS
ModifyDtIort (IN CONST VOID *XblDt)
{
  INT32 FdtStatus;
  INT32 PropertySize;

  // Get UFS IORT Node Offset
  INT32 UfsIortNodeOffset = FdtPathOffset (XblDt, "/soc/iort/NAMEDNODE_UFS_95MEM");

  // Verify Node Offset
  if (UfsIortNodeOffset < 0) {
    DEBUG ((EFI_D_ERROR, "Failed to Find UFS IORT Node!\n"));
    return EFI_NOT_FOUND;
  }

  // Reject a malformed existing cell, but preserve FdtSetProp's ability to
  // insert the value when the stock tree does not already have this property.
  if ((FdtGetProp (XblDt, UfsIortNodeOffset, "CacheCoherency", &PropertySize) != NULL) &&
      (PropertySize != sizeof (UINT32))) {
    DEBUG ((EFI_D_ERROR, "Invalid UFS IORT CacheCoherency property!\n"));
    return EFI_COMPROMISED_DATA;
  }

  // Set UFS Cache Coherency Value
  UINT32 UfsCacheCoherency = CpuToFdt32 (1);

  // Enable UFS Cache Coherency
  FdtStatus = FdtSetProp ((VOID *)XblDt, UfsIortNodeOffset, "CacheCoherency", &UfsCacheCoherency, sizeof (UfsCacheCoherency));
  if (FdtStatus < 0) {
    DEBUG ((EFI_D_ERROR, "Failed to Enable UFS Cache Coherency! FDT Status = %a\n", FdtStrerror (FdtStatus)));
    return EFI_ABORTED;
  }

  DEBUG ((EFI_D_WARN, "Successfully Enabled UFS Cache Coherency\n"));

  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
DiscoverDt (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE *SystemTable)
{
  EFI_MEMORY_REGION_DESCRIPTOR XblDtRegion = {0};
  EFI_STATUS                   Status;
  EFI_STATUS                   LastStatus = EFI_NOT_FOUND;
  UINT64                       Offset;

  // Locate XBL DT Memory Region
  for (UINT8 i = 0; i < ARRAY_SIZE (XblDtMemoryName); i++) {
    Status = LocateMemoryRegionByName (XblDtMemoryName[i], &XblDtRegion);
    if (!EFI_ERROR (Status)) {
      break;
    }
  }

  // Verify XBL DT Memory Region
  if (EFI_ERROR (Status) || XblDtRegion.Address == 0 ||
      XblDtRegion.Length < sizeof (FDT_HEADER) ||
      XblDtRegion.Address > MAX_UINTN ||
      XblDtRegion.Length - 1 > MAX_UINTN - XblDtRegion.Address) {
    DEBUG ((EFI_D_ERROR, "Failed to Locate XBL DT Memory Region!\n"));
    return EFI_NOT_FOUND;
  }

  // Find XBL DT
  for (Offset = 0; Offset <= XblDtRegion.Length - sizeof (FDT_HEADER); Offset += 4) {
    // Set DT Memory Location
    CONST VOID *XblDt = (CONST VOID *)(UINTN)(XblDtRegion.Address + Offset);

    // Verify DT Header
    if (FdtCheckHeader (XblDt) < 0) {
      continue;
    }

    // FdtCheckHeader validates header fields, not the enclosing allocation.
    if (FdtTotalSize (XblDt) < sizeof (FDT_HEADER) ||
        FdtTotalSize (XblDt) > XblDtRegion.Length - Offset) {
      LastStatus = EFI_COMPROMISED_DATA;
      continue;
    }

    // Modify IORT in DT
    Status = ModifyDtIort (XblDt);
    if (!EFI_ERROR (Status)) {
      return EFI_SUCCESS;
    }

    // A reserved region may contain more than one DT. Keep looking if this
    // one is unrelated rather than stopping at its first valid header.
    if (Status != EFI_NOT_FOUND) {
      LastStatus = Status;
    }
  }

  DEBUG ((EFI_D_ERROR, "Failed to Find the XBL DT!\n"));

  return LastStatus;
}
