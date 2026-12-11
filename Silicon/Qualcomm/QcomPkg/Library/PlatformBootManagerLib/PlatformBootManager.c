#include <Library/DebugLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/BaseLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DevicePathLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootManagerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/DeviceBootManagerLib.h>
#include <Library/RfsProtectionLib.h>
#include <Protocol/BlockIo.h>
#include <Protocol/DevicePath.h>
#include <Protocol/DiskIo.h>
#include <Protocol/PartitionInfo.h>
#include <Protocol/EFIScm.h>
#include <Protocol/SimpleFileSystem.h>
#include <Guid/Gpt.h>
#include <Library/UefiLib.h>

STATIC
VOID
DummyNotify (
  IN EFI_EVENT Event,
  IN VOID     *Context) 
{
  return;
}

STATIC BOOLEAN mUsbControllerInitSignaled = FALSE;
STATIC BOOLEAN mEnableWindowsBoot = TRUE;

// The Windows image is a 4Kn GPT disk stored inside the Android GPT's WINDOWS
// partition.  PartitionDxe will not recursively parse a GPT inside an outer
// logical partition, and Windows Boot Manager (bootmgfw.efi) requires both a
// whole-disk BlockIo handle (LogicalPartition == FALSE) matching the BCD disk
// GUID and partition BlockIo handles for the inner ESP and Windows volumes.
// Expose the WINDOWS partition as a read-only virtual whole disk backed by a
// page-aligned 256 KiB DMA bounce buffer, with a direct partition-child
// fallback if the platform PartitionDxe skips VendorDevicePath roots.
#define NESTED_BLOCK_VOLUME_SIGNATURE  SIGNATURE_32 ('N', 'W', 'B', 'V')
#define NESTED_DISK_BOUNCE_PAGES       64U
#define NESTED_DISK_BOUNCE_BYTES       EFI_PAGES_TO_SIZE (NESTED_DISK_BOUNCE_PAGES)
#define MAX_NESTED_GPT_PARTITIONS      8U

typedef struct {
  VENDOR_DEVICE_PATH        Vendor;
  EFI_DEVICE_PATH_PROTOCOL  End;
} NESTED_DISK_DEVICE_PATH;

typedef struct {
  UINT32                       Signature;
  EFI_BLOCK_IO_PROTOCOL        BlockIo;
  EFI_BLOCK_IO_MEDIA           Media;
  EFI_PARTITION_INFO_PROTOCOL  PartitionInfo;
  EFI_BLOCK_IO_PROTOCOL        *ParentBlockIo;
  VOID                         *BounceBuffer;
  EFI_LBA                      BaseLba;
  EFI_DEVICE_PATH_PROTOCOL     *DevicePath;
  EFI_HANDLE                   Handle;
} NESTED_BLOCK_VOLUME;

STATIC CONST EFI_GUID mNestedWindowsDiskVendorGuid = {
  0x8E4B7C21, 0x6D9A, 0x4F3E, { 0x9A, 0x12, 0x5C, 0x8B, 0x4D, 0x71, 0xE0, 0x35 }
};

STATIC NESTED_BLOCK_VOLUME *mNestedDiskVolume = NULL;
STATIC EFI_HANDLE          mNestedEspHandle   = NULL;

STATIC
EFI_STATUS
EFIAPI
NestedVolumeReset (
  IN EFI_BLOCK_IO_PROTOCOL  *This,
  IN BOOLEAN                ExtendedVerification
  )
{
  NESTED_BLOCK_VOLUME *Volume;

  if (This == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  Volume = BASE_CR (This, NESTED_BLOCK_VOLUME, BlockIo);
  if ((Volume->Signature != NESTED_BLOCK_VOLUME_SIGNATURE) ||
      (Volume->ParentBlockIo == NULL) ||
      (Volume->ParentBlockIo->Reset == NULL))
  {
    return EFI_DEVICE_ERROR;
  }

  return Volume->ParentBlockIo->Reset (Volume->ParentBlockIo, ExtendedVerification);
}

STATIC
EFI_STATUS
EFIAPI
NestedVolumeReadBlocks (
  IN EFI_BLOCK_IO_PROTOCOL  *This,
  IN UINT32                 MediaId,
  IN EFI_LBA                Lba,
  IN UINTN                  BufferSize,
  OUT VOID                  *Buffer
  )
{
  NESTED_BLOCK_VOLUME    *Volume;
  EFI_BLOCK_IO_PROTOCOL  *ParentBlockIo;
  UINT32                 BlockSize;
  UINTN                  BlockCount;
  EFI_LBA                ParentLba;
  UINTN                  Remaining;
  UINTN                  ChunkBytes;
  UINT8                  *Destination;
  EFI_STATUS             Status;

  if (This == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  Volume = BASE_CR (This, NESTED_BLOCK_VOLUME, BlockIo);
  if ((Volume->Signature != NESTED_BLOCK_VOLUME_SIGNATURE) ||
      (Volume->ParentBlockIo == NULL) ||
      (Volume->ParentBlockIo->Media == NULL) ||
      (Volume->ParentBlockIo->ReadBlocks == NULL) ||
      (Volume->BounceBuffer == NULL))
  {
    return EFI_DEVICE_ERROR;
  }

  ParentBlockIo = Volume->ParentBlockIo;
  BlockSize     = Volume->Media.BlockSize;
  if (!ParentBlockIo->Media->MediaPresent ||
      (BlockSize == 0) ||
      (ParentBlockIo->Media->BlockSize != BlockSize) ||
      (NESTED_DISK_BOUNCE_BYTES < BlockSize))
  {
    return EFI_DEVICE_ERROR;
  }

  if (MediaId != Volume->Media.MediaId) {
    return EFI_MEDIA_CHANGED;
  }
  if (BufferSize == 0) {
    return EFI_SUCCESS;
  }
  if (Buffer == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  if ((BufferSize % BlockSize) != 0) {
    return EFI_BAD_BUFFER_SIZE;
  }

  BlockCount = BufferSize / BlockSize;
  if ((Lba > Volume->Media.LastBlock) ||
      ((BlockCount - 1) > (Volume->Media.LastBlock - Lba)))
  {
    return EFI_INVALID_PARAMETER;
  }

  if ((Volume->BaseLba > ParentBlockIo->Media->LastBlock) ||
      (Lba > (MAX_UINT64 - Volume->BaseLba)))
  {
    return EFI_VOLUME_CORRUPTED;
  }

  ParentLba = Volume->BaseLba + Lba;
  if ((ParentLba > ParentBlockIo->Media->LastBlock) ||
      ((BlockCount - 1) > (ParentBlockIo->Media->LastBlock - ParentLba)))
  {
    return EFI_VOLUME_CORRUPTED;
  }

  // Bounce through a 4 KiB-aligned 256 KiB buffer so UFSDxe never receives an
  // unaligned pool pointer or a multi-megabyte transfer exceeding PRDT limits.
  Destination = (UINT8 *)Buffer;
  Remaining   = BufferSize;
  while (Remaining > 0) {
    ChunkBytes = MIN (Remaining, (NESTED_DISK_BOUNCE_BYTES / BlockSize) * BlockSize);
    WriteBackInvalidateDataCacheRange (Volume->BounceBuffer, ChunkBytes);
    Status = ParentBlockIo->ReadBlocks (
                              ParentBlockIo,
                              ParentBlockIo->Media->MediaId,
                              ParentLba,
                              ChunkBytes,
                              Volume->BounceBuffer
                              );
    if (EFI_ERROR (Status)) {
      return Status;
    }

    InvalidateDataCacheRange (Volume->BounceBuffer, ChunkBytes);
    CopyMem (Destination, Volume->BounceBuffer, ChunkBytes);

    Destination += ChunkBytes;
    Remaining   -= ChunkBytes;
    ParentLba   += ChunkBytes / BlockSize;
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
NestedVolumeWriteBlocks (
  IN EFI_BLOCK_IO_PROTOCOL  *This,
  IN UINT32                 MediaId,
  IN EFI_LBA                Lba,
  IN UINTN                  BufferSize,
  IN VOID                   *Buffer
  )
{
  return EFI_WRITE_PROTECTED;
}

STATIC
EFI_STATUS
EFIAPI
NestedVolumeFlushBlocks (
  IN EFI_BLOCK_IO_PROTOCOL  *This
  )
{
  return EFI_SUCCESS;
}

/**
  Creates and installs a read-only BlockIo handle backed by ParentBlockIo.
  When PartitionEntry is NULL, installs the root virtual whole-disk handle;
  otherwise installs a GPT partition child handle under ParentDevicePath.
**/
STATIC
EFI_STATUS
InstallNestedBlockVolume (
  IN  EFI_BLOCK_IO_PROTOCOL     *ParentBlockIo,
  IN  VOID                      *BounceBuffer,
  IN  EFI_DEVICE_PATH_PROTOCOL  *DevicePath,
  IN  EFI_LBA                   BaseLba,
  IN  EFI_LBA                   BlockCount,
  IN  CONST EFI_PARTITION_ENTRY *PartitionEntry OPTIONAL,
  OUT NESTED_BLOCK_VOLUME       **OutVolume
  )
{
  NESTED_BLOCK_VOLUME  *Volume;
  BOOLEAN              IsEsp;
  EFI_STATUS           Status;

  if ((ParentBlockIo == NULL) || (ParentBlockIo->Media == NULL) ||
      (BounceBuffer == NULL) || (DevicePath == NULL) ||
      (BlockCount == 0) || (OutVolume == NULL))
  {
    return EFI_INVALID_PARAMETER;
  }

  *OutVolume = NULL;
  Volume = AllocateZeroPool (sizeof (*Volume));
  if (Volume == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Volume->Signature               = NESTED_BLOCK_VOLUME_SIGNATURE;
  Volume->ParentBlockIo           = ParentBlockIo;
  Volume->BounceBuffer            = BounceBuffer;
  Volume->BaseLba                 = BaseLba;
  Volume->DevicePath              = DevicePath;
  Volume->BlockIo.Revision        = EFI_BLOCK_IO_PROTOCOL_REVISION;
  Volume->BlockIo.Media           = &Volume->Media;
  Volume->BlockIo.Reset           = NestedVolumeReset;
  Volume->BlockIo.ReadBlocks      = NestedVolumeReadBlocks;
  Volume->BlockIo.WriteBlocks     = NestedVolumeWriteBlocks;
  Volume->BlockIo.FlushBlocks     = NestedVolumeFlushBlocks;

  CopyMem (&Volume->Media, ParentBlockIo->Media, sizeof (Volume->Media));
  Volume->Media.RemovableMedia   = FALSE;
  Volume->Media.MediaPresent     = TRUE;
  Volume->Media.LogicalPartition = (PartitionEntry != NULL);
  Volume->Media.ReadOnly         = TRUE;
  Volume->Media.WriteCaching     = FALSE;
  Volume->Media.IoAlign          = 1;
  Volume->Media.LastBlock        = BlockCount - 1;

  if (PartitionEntry == NULL) {
    Status = gBS->InstallMultipleProtocolInterfaces (
                    &Volume->Handle,
                    &gEfiDevicePathProtocolGuid, Volume->DevicePath,
                    &gEfiBlockIoProtocolGuid,    &Volume->BlockIo,
                    NULL
                    );
  } else {
    IsEsp = CompareGuid (&PartitionEntry->PartitionTypeGUID, &gEfiPartTypeSystemPartGuid);
    Volume->PartitionInfo.Revision = EFI_PARTITION_INFO_PROTOCOL_REVISION;
    Volume->PartitionInfo.Type     = PARTITION_TYPE_GPT;
    Volume->PartitionInfo.System   = IsEsp ? 1 : 0;
    CopyMem (&Volume->PartitionInfo.Info.Gpt, PartitionEntry, sizeof (*PartitionEntry));

    if (IsEsp) {
      Status = gBS->InstallMultipleProtocolInterfaces (
                      &Volume->Handle,
                      &gEfiDevicePathProtocolGuid,    Volume->DevicePath,
                      &gEfiBlockIoProtocolGuid,       &Volume->BlockIo,
                      &gEfiPartitionInfoProtocolGuid, &Volume->PartitionInfo,
                      &gEfiPartTypeSystemPartGuid,    NULL,
                      NULL
                      );
    } else {
      Status = gBS->InstallMultipleProtocolInterfaces (
                      &Volume->Handle,
                      &gEfiDevicePathProtocolGuid,    Volume->DevicePath,
                      &gEfiBlockIoProtocolGuid,       &Volume->BlockIo,
                      &gEfiPartitionInfoProtocolGuid, &Volume->PartitionInfo,
                      NULL
                      );
    }
  }

  if (EFI_ERROR (Status)) {
    FreePool (Volume);
    return Status;
  }

  *OutVolume = Volume;
  return EFI_SUCCESS;
}

/**
  Reads and validates the primary GPT header and partition array from the outer
  WINDOWS partition using the page-aligned bounce buffer.
**/
STATIC
EFI_STATUS
ReadNestedGptPartitions (
  IN  EFI_BLOCK_IO_PROTOCOL  *OuterBlockIo,
  IN  VOID                   *BounceBuffer,
  OUT EFI_PARTITION_ENTRY    *ValidEntries,
  OUT UINT32                 *PartitionNumbers,
  OUT UINTN                  *ValidCount,
  OUT BOOLEAN                *FoundEsp
  )
{
  EFI_STATUS                  Status;
  EFI_PARTITION_TABLE_HEADER  HeaderCopy;
  EFI_PARTITION_TABLE_HEADER  *Header;
  EFI_PARTITION_ENTRY         *Entry;
  UINT8                       *EntryBuffer;
  UINT32                      BlockSize;
  UINTN                       EntryBytes;
  UINTN                       EntryBufferBytes;
  UINTN                       Remaining;
  UINTN                       ChunkBytes;
  EFI_LBA                     CurrentLba;
  UINTN                       Index;

  if ((OuterBlockIo == NULL) || (OuterBlockIo->Media == NULL) ||
      (OuterBlockIo->ReadBlocks == NULL) || (BounceBuffer == NULL) ||
      (ValidEntries == NULL) || (PartitionNumbers == NULL) ||
      (ValidCount == NULL) || (FoundEsp == NULL))
  {
    return EFI_INVALID_PARAMETER;
  }

  *ValidCount = 0;
  *FoundEsp   = FALSE;
  BlockSize   = OuterBlockIo->Media->BlockSize;
  if ((BlockSize < sizeof (EFI_PARTITION_TABLE_HEADER)) ||
      (BlockSize > NESTED_DISK_BOUNCE_BYTES) ||
      (OuterBlockIo->Media->LastBlock < PRIMARY_PART_HEADER_LBA))
  {
    return EFI_UNSUPPORTED;
  }

  WriteBackInvalidateDataCacheRange (BounceBuffer, BlockSize);
  Status = OuterBlockIo->ReadBlocks (
                           OuterBlockIo,
                           OuterBlockIo->Media->MediaId,
                           PRIMARY_PART_HEADER_LBA,
                           BlockSize,
                           BounceBuffer
                           );
  if (EFI_ERROR (Status)) {
    return Status;
  }
  InvalidateDataCacheRange (BounceBuffer, BlockSize);

  Header = (EFI_PARTITION_TABLE_HEADER *)BounceBuffer;
  if ((Header->Header.Signature != EFI_PTAB_HEADER_ID) ||
      (Header->MyLBA != PRIMARY_PART_HEADER_LBA) ||
      (Header->Header.HeaderSize < sizeof (EFI_PARTITION_TABLE_HEADER)) ||
      (Header->Header.HeaderSize > BlockSize) ||
      (Header->NumberOfPartitionEntries == 0) ||
      (Header->NumberOfPartitionEntries > 4096) ||
      (Header->SizeOfPartitionEntry < sizeof (EFI_PARTITION_ENTRY)) ||
      (Header->SizeOfPartitionEntry > 4096))
  {
    return EFI_NOT_FOUND;
  }

  CopyMem (&HeaderCopy, Header, sizeof (HeaderCopy));
  EntryBytes       = (UINTN)HeaderCopy.NumberOfPartitionEntries * HeaderCopy.SizeOfPartitionEntry;
  EntryBufferBytes = ((EntryBytes + BlockSize - 1) / BlockSize) * BlockSize;
  if ((HeaderCopy.PartitionEntryLBA > OuterBlockIo->Media->LastBlock) ||
      ((EntryBufferBytes / BlockSize) > (OuterBlockIo->Media->LastBlock - HeaderCopy.PartitionEntryLBA + 1)))
  {
    return EFI_VOLUME_CORRUPTED;
  }

  EntryBuffer = AllocateZeroPool (EntryBufferBytes);
  if (EntryBuffer == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  CurrentLba = HeaderCopy.PartitionEntryLBA;
  Remaining  = EntryBufferBytes;
  while (Remaining > 0) {
    ChunkBytes = MIN (Remaining, (NESTED_DISK_BOUNCE_BYTES / BlockSize) * BlockSize);
    WriteBackInvalidateDataCacheRange (BounceBuffer, ChunkBytes);
    Status = OuterBlockIo->ReadBlocks (
                             OuterBlockIo,
                             OuterBlockIo->Media->MediaId,
                             CurrentLba,
                             ChunkBytes,
                             BounceBuffer
                             );
    if (EFI_ERROR (Status)) {
      FreePool (EntryBuffer);
      return Status;
    }
    InvalidateDataCacheRange (BounceBuffer, ChunkBytes);
    CopyMem (EntryBuffer + (EntryBufferBytes - Remaining), BounceBuffer, ChunkBytes);
    Remaining  -= ChunkBytes;
    CurrentLba += ChunkBytes / BlockSize;
  }

  for (Index = 0; Index < HeaderCopy.NumberOfPartitionEntries; Index++) {
    Entry = (EFI_PARTITION_ENTRY *)(EntryBuffer + Index * HeaderCopy.SizeOfPartitionEntry);
    if (IsZeroGuid (&Entry->PartitionTypeGUID) ||
        (Entry->StartingLBA == 0) ||
        (Entry->StartingLBA > Entry->EndingLBA) ||
        (Entry->EndingLBA > OuterBlockIo->Media->LastBlock))
    {
      continue;
    }

    if (*ValidCount < MAX_NESTED_GPT_PARTITIONS) {
      CopyMem (&ValidEntries[*ValidCount], Entry, sizeof (EFI_PARTITION_ENTRY));
      PartitionNumbers[*ValidCount] = (UINT32)Index + 1;
      (*ValidCount)++;
    }

    if (CompareGuid (&Entry->PartitionTypeGUID, &gEfiPartTypeSystemPartGuid)) {
      *FoundEsp = TRUE;
    }
  }

  FreePool (EntryBuffer);
  return (*FoundEsp) ? EFI_SUCCESS : EFI_NOT_FOUND;
}

/**
  Checks whether DevicePath starts with our virtual nested Windows disk vendor node.
**/
STATIC
BOOLEAN
IsNestedWindowsDiskPath (
  IN EFI_DEVICE_PATH_PROTOCOL  *DevicePath
  )
{
  VENDOR_DEVICE_PATH  *VendorNode;

  if (DevicePath == NULL) {
    return FALSE;
  }

  if ((DevicePathType (DevicePath) != HARDWARE_DEVICE_PATH) ||
      (DevicePathSubType (DevicePath) != HW_VENDOR_DP) ||
      (DevicePathNodeLength (DevicePath) != sizeof (VENDOR_DEVICE_PATH)))
  {
    return FALSE;
  }

  VendorNode = (VENDOR_DEVICE_PATH *)DevicePath;
  return CompareGuid (&VendorNode->Guid, &mNestedWindowsDiskVendorGuid);
}

/**
  Locates a SimpleFileSystem handle created under our virtual nested Windows disk.
**/
STATIC
EFI_HANDLE
FindNestedEspFileSystemHandle (
  VOID
  )
{
  EFI_STATUS  Status;
  EFI_HANDLE  *Handles;
  UINTN       HandleCount;
  UINTN       Index;
  EFI_HANDLE  Found;

  Handles     = NULL;
  HandleCount = 0;
  Found       = NULL;
  Status = gBS->LocateHandleBuffer (
                  ByProtocol,
                  &gEfiSimpleFileSystemProtocolGuid,
                  NULL,
                  &HandleCount,
                  &Handles
                  );
  if (EFI_ERROR (Status)) {
    return NULL;
  }

  for (Index = 0; Index < HandleCount; Index++) {
    if (IsNestedWindowsDiskPath (DevicePathFromHandle (Handles[Index]))) {
      Found = Handles[Index];
      break;
    }
  }

  FreePool (Handles);
  return Found;
}

STATIC
EFI_STATUS
CreateNestedWindowsEspBridge (
  VOID
  )
{
  EFI_STATUS                   Status;
  EFI_HANDLE                   *Handles;
  UINTN                        HandleCount;
  UINTN                        Index;
  UINTN                        PartIndex;
  EFI_PARTITION_INFO_PROTOCOL  *PartitionInfo;
  EFI_BLOCK_IO_PROTOCOL        *OuterBlockIo;
  EFI_PARTITION_ENTRY          ValidEntries[MAX_NESTED_GPT_PARTITIONS];
  UINT32                       PartitionNumbers[MAX_NESTED_GPT_PARTITIONS];
  UINTN                        ValidCount;
  BOOLEAN                      FoundEsp;
  EFI_PHYSICAL_ADDRESS         BouncePhys;
  VOID                         *BounceBuffer;
  NESTED_DISK_DEVICE_PATH      DiskPathTemplate;
  EFI_DEVICE_PATH_PROTOCOL     *DiskPath;
  EFI_DEVICE_PATH_PROTOCOL     *ChildPath;
  HARDDRIVE_DEVICE_PATH        HardDriveNode;
  NESTED_BLOCK_VOLUME          *DiskVolume;
  NESTED_BLOCK_VOLUME          *ChildVolume;
  EFI_LBA                      PartBlocks;

  if (mNestedDiskVolume != NULL) {
    return EFI_ALREADY_STARTED;
  }

  Handles     = NULL;
  HandleCount = 0;
  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiPartitionInfoProtocolGuid, NULL, &HandleCount, &Handles);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  BounceBuffer = NULL;
  Status       = gBS->AllocatePages (AllocateAnyPages, EfiBootServicesData, NESTED_DISK_BOUNCE_PAGES, &BouncePhys);
  if (!EFI_ERROR (Status)) {
    BounceBuffer = (VOID *)(UINTN)BouncePhys;
  } else {
    FreePool (Handles);
    return Status;
  }

  for (Index = 0; Index < HandleCount; Index++) {
    Status = gBS->HandleProtocol (Handles[Index], &gEfiPartitionInfoProtocolGuid, (VOID **)&PartitionInfo);
    if (EFI_ERROR (Status) || (PartitionInfo == NULL) ||
        (PartitionInfo->Type != PARTITION_TYPE_GPT))
    {
      continue;
    }

    if (StrnCmp (
           PartitionInfo->Info.Gpt.PartitionName,
           L"WINDOWS",
           sizeof (PartitionInfo->Info.Gpt.PartitionName) / sizeof (CHAR16)
           ) != 0)
    {
      continue;
    }

    Status = gBS->HandleProtocol (Handles[Index], &gEfiBlockIoProtocolGuid, (VOID **)&OuterBlockIo);
    if (EFI_ERROR (Status) || (OuterBlockIo == NULL) ||
        (OuterBlockIo->Media == NULL) || !OuterBlockIo->Media->MediaPresent)
    {
      continue;
    }

    Status = ReadNestedGptPartitions (
               OuterBlockIo,
               BounceBuffer,
               ValidEntries,
               PartitionNumbers,
               &ValidCount,
               &FoundEsp
               );
    if (EFI_ERROR (Status) || !FoundEsp) {
      continue;
    }

    ZeroMem (&DiskPathTemplate, sizeof (DiskPathTemplate));
    DiskPathTemplate.Vendor.Header.Type    = HARDWARE_DEVICE_PATH;
    DiskPathTemplate.Vendor.Header.SubType = HW_VENDOR_DP;
    SetDevicePathNodeLength (&DiskPathTemplate.Vendor.Header, sizeof (VENDOR_DEVICE_PATH));
    CopyGuid (&DiskPathTemplate.Vendor.Guid, &mNestedWindowsDiskVendorGuid);
    SetDevicePathEndNode (&DiskPathTemplate.End);

    DiskPath = DuplicateDevicePath ((EFI_DEVICE_PATH_PROTOCOL *)&DiskPathTemplate);
    if (DiskPath == NULL) {
      break;
    }

    Status = InstallNestedBlockVolume (
               OuterBlockIo,
               BounceBuffer,
               DiskPath,
               0,
               OuterBlockIo->Media->LastBlock + 1,
               NULL,
               &DiskVolume
               );
    if (EFI_ERROR (Status)) {
      FreePool (DiskPath);
      break;
    }

    mNestedDiskVolume = DiskVolume;
    gBS->ConnectController (DiskVolume->Handle, NULL, NULL, TRUE);
    mNestedEspHandle = FindNestedEspFileSystemHandle ();

    // Fallback: if the binary PartitionDxe did not enumerate children on our
    // virtual disk, expose all valid inner GPT partitions directly under DiskPath
    // so both ESP (FAT32) and Windows (NTFS) are visible alongside DiskVolume.
    if (mNestedEspHandle == NULL) {
      for (PartIndex = 0; PartIndex < ValidCount; PartIndex++) {
        PartBlocks = ValidEntries[PartIndex].EndingLBA - ValidEntries[PartIndex].StartingLBA + 1;
        ZeroMem (&HardDriveNode, sizeof (HardDriveNode));
        HardDriveNode.Header.Type     = MEDIA_DEVICE_PATH;
        HardDriveNode.Header.SubType  = MEDIA_HARDDRIVE_DP;
        SetDevicePathNodeLength (&HardDriveNode.Header, sizeof (HardDriveNode));
        HardDriveNode.PartitionNumber = PartitionNumbers[PartIndex];
        HardDriveNode.MBRType         = MBR_TYPE_EFI_PARTITION_TABLE_HEADER;
        HardDriveNode.PartitionStart  = ValidEntries[PartIndex].StartingLBA;
        HardDriveNode.PartitionSize   = PartBlocks;
        HardDriveNode.SignatureType   = SIGNATURE_TYPE_GUID;
        CopyMem (HardDriveNode.Signature, &ValidEntries[PartIndex].UniquePartitionGUID, sizeof (EFI_GUID));

        ChildPath = AppendDevicePathNode (DiskPath, (EFI_DEVICE_PATH_PROTOCOL *)&HardDriveNode);
        if (ChildPath == NULL) {
          continue;
        }

        Status = InstallNestedBlockVolume (
                   OuterBlockIo,
                   BounceBuffer,
                   ChildPath,
                   ValidEntries[PartIndex].StartingLBA,
                   PartBlocks,
                   &ValidEntries[PartIndex],
                   &ChildVolume
                   );
        if (EFI_ERROR (Status)) {
          FreePool (ChildPath);
          continue;
        }

        gBS->ConnectController (ChildVolume->Handle, NULL, NULL, TRUE);
        if (CompareGuid (&ValidEntries[PartIndex].PartitionTypeGUID, &gEfiPartTypeSystemPartGuid)) {
          mNestedEspHandle = ChildVolume->Handle;
        }
      }
    }

    break;
  }

  FreePool (Handles);
  if (mNestedDiskVolume == NULL) {
    gBS->FreePages (BouncePhys, NESTED_DISK_BOUNCE_PAGES);
    return EFI_NOT_FOUND;
  }

  return EFI_SUCCESS;
}

/**
  Re-run the recursive driver connection after storage devices have appeared.

  UFS exposes the physical disk first.  PartitionDxe then creates a child for
  the WINDOWS partition; DiskIoDxe and PartitionDxe must be allowed to bind to
  that newly-created child before FAT can expose the nested ESP.  A single
  ConnectAll call is not sufficient on all UFS firmware revisions, so make a
  bounded number of passes and stop once the filesystem handle count is stable.
**/
STATIC
VOID
ConnectStorageUntilStable (
  VOID
  )
{
  EFI_STATUS  Status;
  EFI_HANDLE  *Handles;
  UINTN       HandleCount;
  UINTN       PreviousFileSystemCount;
  UINTN       FileSystemCount;
  UINTN       Pass;

  PreviousFileSystemCount = MAX_UINTN;
  for (Pass = 0; Pass < 4; Pass++) {
    EfiBootManagerConnectAll ();

    Handles = NULL;
    HandleCount = 0;
    FileSystemCount = 0;
    Status = gBS->LocateHandleBuffer (
                    ByProtocol,
                    &gEfiSimpleFileSystemProtocolGuid,
                    NULL,
                    &HandleCount,
                    &Handles
                    );
    if (!EFI_ERROR (Status)) {
      FileSystemCount = HandleCount;
    }

    DEBUG ((
      EFI_D_INFO,
      "%a: storage connect pass %u: filesystem handles=%u status=%r\n",
      __FUNCTION__,
      (UINT32)Pass,
      (UINT32)FileSystemCount,
      Status
      ));

    if (Handles != NULL) {
      FreePool (Handles);
    }

    if ((Pass != 0) && (FileSystemCount == PreviousFileSystemCount)) {
      break;
    }

    PreviousFileSystemCount = FileSystemCount;
  }
}

/**
  Register the canonical Windows loader after connecting storage controllers.

  The generic removable-media fallback remains enabled. This direct option
  makes a fixed UFS ESP using the Microsoft loader path bootable as well.
**/
STATIC
VOID
RegisterWindowsBootOption (
  VOID
  )
{
  EFI_STATUS                       Status;
  EFI_HANDLE                       *Handles;
  UINTN                            HandleCount;
  UINTN                            Index;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *FileSystem;
  EFI_FILE_PROTOCOL                *Root;
  EFI_FILE_PROTOCOL                *BootManager;
  EFI_DEVICE_PATH_PROTOCOL         *DevicePath;
  EFI_BOOT_MANAGER_LOAD_OPTION     NewOption;
  EFI_BOOT_MANAGER_LOAD_OPTION     *BootOptions;
  UINTN                            BootOptionCount;
  INTN                             ExistingOption;
  CONST CHAR16                     *LoaderPath;
  EFI_HANDLE                       SwapHandle;

  Handles         = NULL;
  HandleCount     = 0;
  BootOptions     = NULL;
  BootOptionCount = 0;
  ExistingOption  = -1;
  LoaderPath      = NULL;
  ZeroMem (&NewOption, sizeof (NewOption));

  // Keep the diagnostic candidate on the standard BDS path. The enabled path
  // connects the UFS ESP and registers Windows in BootOrder.
  if (!mEnableWindowsBoot) {
    return;
  }

  // Connect UFS, partitions, FAT filesystems, and other boot devices.  The
  // repeated passes are required when PartitionDxe creates a nested child
  // for the raw GPT stored inside the WINDOWS partition.
  ConnectStorageUntilStable ();

  // Expose the nested 4Kn GPT inside WINDOWS as a virtual disk before
  // connecting filesystem drivers.
  CreateNestedWindowsEspBridge ();
  EfiBootManagerConnectAll ();
  if (mNestedEspHandle == NULL) {
    mNestedEspHandle = FindNestedEspFileSystemHandle ();
  }

  Status = gBS->LocateHandleBuffer (
                  ByProtocol,
                  &gEfiSimpleFileSystemProtocolGuid,
                  NULL,
                  &HandleCount,
                  &Handles
                  );
  if (EFI_ERROR (Status)) {
    return;
  }

  // The nested Windows ESP is the intended fixed-disk boot target. Put it
  // first so an unrelated USB or Android FAT volume cannot win the scan.
  for (Index = 0; Index < HandleCount; Index++) {
    if ((Handles[Index] == mNestedEspHandle) ||
        IsNestedWindowsDiskPath (DevicePathFromHandle (Handles[Index])))
    {
      SwapHandle     = Handles[0];
      Handles[0]     = Handles[Index];
      Handles[Index] = SwapHandle;
      break;
    }
  }

  for (Index = 0; Index < HandleCount; Index++) {
    Status = gBS->HandleProtocol (
                    Handles[Index],
                    &gEfiSimpleFileSystemProtocolGuid,
                    (VOID **)&FileSystem
                    );
    if (EFI_ERROR (Status)) {
      continue;
    }

    Status = FileSystem->OpenVolume (FileSystem, &Root);
    if (EFI_ERROR (Status)) {
      continue;
    }

    Status = Root->Open (
                    Root,
                    &BootManager,
                    L"\\EFI\\Microsoft\\Boot\\bootmgfw.efi",
                    EFI_FILE_MODE_READ,
                    0
                    );
    if (EFI_ERROR (Status)) {
      // Accept the removable-media fallback path as well.  This is useful
      // when the BCD was generated with the standard ARM64 fallback name.
      Status = Root->Open (
                      Root,
                      &BootManager,
                      L"\\EFI\\BOOT\\BOOTAA64.EFI",
                      EFI_FILE_MODE_READ,
                      0
                      );
      if (EFI_ERROR (Status)) {
        Root->Close (Root);
        continue;
      }

      LoaderPath = L"\\EFI\\BOOT\\BOOTAA64.EFI";
    } else {
      LoaderPath = L"\\EFI\\Microsoft\\Boot\\bootmgfw.efi";
    }

    BootManager->Close (BootManager);
    Root->Close (Root);

    DevicePath = FileDevicePath (
                   Handles[Index],
                   LoaderPath
                   );
    if (DevicePath == NULL) {
      break;
    }

    Status = EfiBootManagerInitializeLoadOption (
               &NewOption,
               LoadOptionNumberUnassigned,
               LoadOptionTypeBoot,
               LOAD_OPTION_ACTIVE,
               L"Windows Boot Manager",
               DevicePath,
               NULL,
               0
               );
    if (!EFI_ERROR (Status)) {
      BootOptions = EfiBootManagerGetLoadOptions (
                      &BootOptionCount,
                      LoadOptionTypeBoot
                      );
      if (BootOptions != NULL) {
        ExistingOption = EfiBootManagerFindLoadOption (
                           &NewOption,
                           BootOptions,
                           BootOptionCount
                           );
      }

      if (ExistingOption == -1) {
        // Put the discovered Windows loader first for this boot attempt.  If
        // it returns an error, BDS will continue with the remaining options.
        Status = EfiBootManagerAddLoadOptionVariable (&NewOption, 0);
        if (EFI_ERROR (Status)) {
          DEBUG ((
            EFI_D_WARN,
            "%a: unable to register Windows Boot Manager: %r\n",
            __FUNCTION__,
            Status
            ));
        }
      }
    }

    if (BootOptions != NULL) {
      EfiBootManagerFreeLoadOptions (BootOptions, BootOptionCount);
    }
    EfiBootManagerFreeLoadOption (&NewOption);
    FreePool (DevicePath);
    break;
  }

  if (Handles != NULL) {
    FreePool (Handles);
  }
}

STATIC
VOID
SignalUsbControllerInitEvent (
  VOID
  )
{
  EFI_STATUS Status;
  EFI_EVENT  InitEvent;

  if (mUsbControllerInitSignaled) {
    return;
  }

  Status = gBS->CreateEventEx (EVT_NOTIFY_SIGNAL, TPL_CALLBACK, DummyNotify, NULL, &gUsbControllerInitGuid, &InitEvent);
  if (EFI_ERROR (Status)) {
    DEBUG ((EFI_D_ERROR, "%a: Failed to Create USB Controller Init Event! Status = %r\n", __FUNCTION__, Status));
    return;
  }

  Status = gBS->SignalEvent (InitEvent);
  gBS->CloseEvent (InitEvent);
  if (EFI_ERROR (Status)) {
    DEBUG ((EFI_D_ERROR, "%a: Failed to Signal USB Controller Init Event! Status = %r\n", __FUNCTION__, Status));
    return;
  }

  mUsbControllerInitSignaled = TRUE;
}

EFI_HANDLE
EFIAPI
DeviceBootManagerBeforeConsole (
  OUT EFI_DEVICE_PATH_PROTOCOL  **DevicePath,
  OUT BDS_CONSOLE_CONNECT_ENTRY **PlatformConsoles)
{
  return NULL;
}

EFI_DEVICE_PATH_PROTOCOL**
EFIAPI
DeviceBootManagerAfterConsole ()
{
  EFI_STATUS Status;
  EFI_EVENT  InitEvent;

  // Create SD Card Init Event
  Status = gBS->CreateEventEx (EVT_NOTIFY_SIGNAL, TPL_CALLBACK, DummyNotify, NULL, &gSdCardInitGuid, &InitEvent);
  if (EFI_ERROR (Status)) {
    DEBUG ((EFI_D_ERROR, "%a: Failed to Create SD Card Init Event! Status = %r\n", __FUNCTION__, Status));
  } else {
    // Init SD Card
    gBS->SignalEvent (InitEvent);
    gBS->CloseEvent  (InitEvent);
  }

  // Diagnostic candidate: leave Windows discovery out while isolating the exception.
  RegisterWindowsBootOption ();

  return NULL;
}

EFI_DEVICE_PATH_PROTOCOL**
EFIAPI
DeviceBootManagerOnDemandConInConnect ()
{
  SignalUsbControllerInitEvent ();

  return NULL;
}

VOID
EFIAPI
DeviceBootManagerProcessBootCompletion (OUT EFI_BOOT_MANAGER_LOAD_OPTION *BootOption)
{
  return;
}

EFI_STATUS
EFIAPI
DeviceBootManagerPriorityBoot (IN OUT EFI_BOOT_MANAGER_LOAD_OPTION *BootOption)
{
  return EFI_SUCCESS;
}

VOID
EFIAPI
DeviceBootManagerUnableToBoot ()
{
  return;
}

STATIC
VOID
ExitBootServicesCallback (
  IN EFI_EVENT Event,
  IN VOID     *Context)
{
  EFI_STATUS Status;
  QCOM_SCM_PROTOCOL *ScmProtocol;

  // Locate SCM Protocol
  Status = gBS->LocateProtocol (&gQcomScmProtocolGuid, NULL, (VOID *)&ScmProtocol);
  if (EFI_ERROR (Status)) {
    DEBUG ((EFI_D_ERROR, "%a: Failed to Locate SCM Protocol! Status = %r\n", __FUNCTION__, Status));
    return;
  }

  // Call Exit Boot Services Callback
  Status = ScmProtocol->ScmExitBootServicesHandler(ScmProtocol);
  if (EFI_ERROR (Status)) {
    DEBUG ((EFI_D_ERROR, "%a: Failed to Call Exit Boot Services Callback! Status = %r\n", __FUNCTION__, Status));
    return;
  }

  return;
}

STATIC
VOID
EFIAPI
RegisterEBSCallback ()
{
  EFI_STATUS Status;
  EFI_EVENT  EBSEvent;

  // Create Exit Boot Services Event
  Status = gBS->CreateEventEx (EVT_NOTIFY_SIGNAL, TPL_CALLBACK, ExitBootServicesCallback, NULL, &gEfiEventExitBootServicesGuid, &EBSEvent);
  if (EFI_ERROR (Status)) {
    DEBUG ((EFI_D_ERROR, "%a: Failed to Create ExitBootServices Event! Status = %r\n", __FUNCTION__, Status));
  }

  return;
}

VOID
EFIAPI
DeviceBootManagerBdsEntry ()
{
  // Protect Shared RFS Area
  ProtectRfsSharedArea ();

  // Register EBS Callback
  RegisterEBSCallback ();
}
