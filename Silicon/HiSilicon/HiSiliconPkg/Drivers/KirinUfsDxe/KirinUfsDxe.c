/** @file
  Standalone Kirin 980 UFS Block I/O driver, based on SamsungPkg UfsDxe.
  Retains the bootloader's powered, clocked and firmware-initialized PHY.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/
#include "KirinUfsDxe.h"

STATIC UFS_HOST mHost;
STATIC CONST EFI_GUID mControllerGuid =
  { 0x99263714, 0xED5B, 0x4AB3, { 0xBB, 0x6D, 0x63, 0xF4, 0x56, 0x48, 0x95, 0x70 } };

STATIC
EFI_STATUS
UfsBeginIo (
  UFS_HOST *Host,
  EFI_TPL  *OldTpl
  )
{
  *OldTpl = gBS->RaiseTPL (TPL_NOTIFY);
  if (Host->Busy || Host->Stopped || Host->Failed) {
    gBS->RestoreTPL (*OldTpl);
    return Host->Busy ? EFI_NOT_READY : EFI_DEVICE_ERROR;
  }

  Host->Busy = TRUE;
  return EFI_SUCCESS;
}

STATIC
VOID
UfsEndIo (
  UFS_HOST *Host,
  EFI_TPL   OldTpl
  )
{
  Host->Busy = FALSE;
  gBS->RestoreTPL (OldTpl);
}

STATIC
VOID
UfsPutBigEndian (
  UINT8  *Buffer,
  UINT64  Value,
  UINTN   Bytes
  )
{
  while (Bytes != 0) {
    Buffer[--Bytes] = (UINT8)Value;
    Value >>= 8;
  }
}

STATIC
UINT64
UfsGetBigEndian (
  CONST UINT8 *Buffer,
  UINTN        Bytes
  )
{
  UINT64 Value = 0;
  while (Bytes-- != 0) {
    Value = (Value << 8) | *Buffer++;
  }

  return Value;
}

// Samsung's chunked READ/WRITE flow, extended to preserve 64-bit EFI LBAs.
STATIC
EFI_STATUS
UfsTransferBlocks (
  UFS_LUN_DEV *Dev,
  EFI_LBA      Lba,
  UINTN        Blocks,
  VOID        *Buffer,
  BOOLEAN      Write
  )
{
  UFS_SCSI_COMMAND Command;
  EFI_STATUS Status;
  UINTN Chunk;
  UINT8 *Position = Buffer;

  while (Blocks != 0) {
    Chunk = MIN (Blocks, UFS_MAX_TRANSFER / Dev->Media.BlockSize);
    ZeroMem (&Command, sizeof (Command));
    Command.Lun = Dev->Lun;
    Command.Write = Write;
    Command.Buffer = Position;
    Command.DataLength = (UINT32)(Chunk * Dev->Media.BlockSize);
    if ((Lba <= MAX_UINT32) && (Chunk <= MAX_UINT16) && (Chunk - 1 <= MAX_UINT32 - Lba)) {
      Command.Cdb[0] = Write ? 0x2A : 0x28;
      UfsPutBigEndian (Command.Cdb + 2, Lba, 4);
      UfsPutBigEndian (Command.Cdb + 7, Chunk, 2);
    } else {
      Command.Cdb[0] = Write ? 0x8A : 0x88;
      UfsPutBigEndian (Command.Cdb + 2, Lba, 8);
      UfsPutBigEndian (Command.Cdb + 10, Chunk, 4);
    }

    Status = UfsScsiCommand (Dev->Host, &Command);
    if (EFI_ERROR (Status) || (Command.Transferred != Command.DataLength)) {
      if (UfsSenseIs (&Command, EFI_SCSI_SK_DATA_PROTECT, 0xFF, 0xFF)) {
        return EFI_WRITE_PROTECTED;
      }

      return EFI_ERROR (Status) ? Status : EFI_DEVICE_ERROR;
    }

    Lba += Chunk;
    Blocks -= Chunk;
    Position += Command.DataLength;
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
UfsBlockIo (
  EFI_BLOCK_IO_PROTOCOL *This,
  UINT32                 MediaId,
  EFI_LBA                Lba,
  UINTN                  BufferSize,
  VOID                   *Buffer,
  BOOLEAN                Write
  )
{
  UFS_LUN_DEV *Dev;
  EFI_STATUS Status;
  EFI_TPL OldTpl;
  UINTN Blocks;

  if (This == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  Dev = UFS_LUN_FROM_BLOCKIO (This);
  if (!Dev->Media.MediaPresent) {
    return EFI_NO_MEDIA;
  }

  if (MediaId != Dev->Media.MediaId) {
    return EFI_MEDIA_CHANGED;
  }

  if (BufferSize == 0) {
    return EFI_SUCCESS;
  }

  if (Buffer == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  if ((BufferSize % Dev->Media.BlockSize) != 0) {
    return EFI_BAD_BUFFER_SIZE;
  }

  Blocks = BufferSize / Dev->Media.BlockSize;
  if ((Lba > Dev->Media.LastBlock) || (Blocks - 1 > Dev->Media.LastBlock - Lba) ||
      (BufferSize > MAX_UINTN - (UINTN)Buffer))
  {
    return EFI_INVALID_PARAMETER;
  }

  if (Write && Dev->Media.ReadOnly) {
    return EFI_WRITE_PROTECTED;
  }

  Status = UfsBeginIo (Dev->Host, &OldTpl);
  if (!EFI_ERROR (Status)) {
    Status = UfsTransferBlocks (Dev, Lba, Blocks, Buffer, Write);
    UfsEndIo (Dev->Host, OldTpl);
  }

  return Status;
}

STATIC EFI_STATUS EFIAPI
UfsReadBlocks (EFI_BLOCK_IO_PROTOCOL *This, UINT32 MediaId, EFI_LBA Lba, UINTN Size, VOID *Buffer)
{
  return UfsBlockIo (This, MediaId, Lba, Size, Buffer, FALSE);
}

STATIC EFI_STATUS EFIAPI
UfsWriteBlocks (EFI_BLOCK_IO_PROTOCOL *This, UINT32 MediaId, EFI_LBA Lba, UINTN Size, VOID *Buffer)
{
  return UfsBlockIo (This, MediaId, Lba, Size, Buffer, TRUE);
}

STATIC
EFI_STATUS
EFIAPI
UfsFlushBlocks (
  EFI_BLOCK_IO_PROTOCOL *This
  )
{
  UFS_LUN_DEV *Dev;
  UFS_SCSI_COMMAND Command;
  EFI_STATUS Status;
  EFI_TPL OldTpl;

  if (This == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  Dev = UFS_LUN_FROM_BLOCKIO (This);
  ZeroMem (&Command, sizeof (Command));
  Command.Lun = Dev->Lun;
  Command.Cdb[0] = 0x35; // SYNCHRONIZE CACHE(10), whole LU, IMMED=0.
  Status = UfsBeginIo (Dev->Host, &OldTpl);
  if (!EFI_ERROR (Status)) {
    Status = UfsScsiCommand (Dev->Host, &Command);
    UfsEndIo (Dev->Host, OldTpl);
  }

  return Status;
}

STATIC
EFI_STATUS
EFIAPI
UfsBlockReset (
  EFI_BLOCK_IO_PROTOCOL *This,
  BOOLEAN                ExtendedVerification
  )
{
  UFS_LUN_DEV *Dev;
  UFS_SCSI_COMMAND Command;
  EFI_STATUS Status;
  EFI_TPL OldTpl;

  if (This == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  Dev = UFS_LUN_FROM_BLOCKIO (This);
  ZeroMem (&Command, sizeof (Command));
  Command.Lun = Dev->Lun;
  // TEST UNIT READY verifies health while retaining the inherited hardware state.
  Status = UfsBeginIo (Dev->Host, &OldTpl);
  if (!EFI_ERROR (Status)) {
    Status = UfsScsiCommand (Dev->Host, &Command);
    UfsEndIo (Dev->Host, OldTpl);
  }

  return Status;
}

STATIC
EFI_STATUS
EFIAPI
UfsDiskInfoInquiry (
  EFI_DISK_INFO_PROTOCOL *This,
  VOID                  *InquiryData,
  UINT32                *InquiryDataSize
  )
{
  UFS_LUN_DEV *Dev;
  UINT32 Size;

  if ((This == NULL) || (InquiryDataSize == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  Dev = UFS_LUN_FROM_DISKINFO (This);
  Size = *InquiryDataSize;
  *InquiryDataSize = Dev->InquiryLength;
  if (Size < Dev->InquiryLength) {
    return EFI_BUFFER_TOO_SMALL;
  }

  if (InquiryData == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  CopyMem (InquiryData, Dev->InquiryData, Dev->InquiryLength);
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI
UfsDiskInfoIdentify (EFI_DISK_INFO_PROTOCOL *This, VOID *Data, UINT32 *Size)
{
  return ((This == NULL) || (Size == NULL)) ? EFI_INVALID_PARAMETER : EFI_NOT_FOUND;
}

STATIC EFI_STATUS EFIAPI
UfsDiskInfoSenseData (EFI_DISK_INFO_PROTOCOL *This, VOID *Data, UINT32 *Size, UINT8 *Number)
{
  return ((This == NULL) || (Size == NULL) || (Number == NULL)) ? EFI_INVALID_PARAMETER : EFI_NOT_FOUND;
}

STATIC EFI_STATUS EFIAPI
UfsDiskInfoWhichIde (EFI_DISK_INFO_PROTOCOL *This, UINT32 *Channel, UINT32 *Device)
{
  return ((This == NULL) || (Channel == NULL) || (Device == NULL)) ? EFI_INVALID_PARAMETER : EFI_UNSUPPORTED;
}

STATIC
EFI_STATUS
UfsReadCapacity (
  UFS_LUN_DEV *Dev
  )
{
  UFS_SCSI_COMMAND Command;
  EFI_STATUS Status;
  UINT8 Data[32];
  UINT64 LastBlock;
  UINT32 BlockSize;

  ZeroMem (&Command, sizeof (Command));
  Command.Lun = Dev->Lun;
  Command.Cdb[0] = 0x25;
  Command.Buffer = Data;
  Command.DataLength = 8;
  Status = UfsScsiCommand (Dev->Host, &Command);
  if (EFI_ERROR (Status) || (Command.Transferred != 8)) {
    return EFI_ERROR (Status) ? Status : EFI_DEVICE_ERROR;
  }

  LastBlock = UfsGetBigEndian (Data, 4);
  BlockSize = (UINT32)UfsGetBigEndian (Data + 4, 4);
  if (LastBlock == MAX_UINT32) {
    ZeroMem (&Command, sizeof (Command));
    Command.Lun = Dev->Lun;
    Command.Cdb[0] = 0x9E;
    Command.Cdb[1] = 0x10;
    Command.Cdb[13] = sizeof (Data);
    Command.Buffer = Data;
    Command.DataLength = sizeof (Data);
    Status = UfsScsiCommand (Dev->Host, &Command);
    if (EFI_ERROR (Status) || (Command.Transferred < 12)) {
      return EFI_ERROR (Status) ? Status : EFI_DEVICE_ERROR;
    }

    LastBlock = UfsGetBigEndian (Data, 8);
    BlockSize = (UINT32)UfsGetBigEndian (Data + 8, 4);
  }

  if ((LastBlock == MAX_UINT64) || (BlockSize < 512) || (BlockSize > UFS_MAX_TRANSFER) ||
      ((BlockSize & (BlockSize - 1)) != 0))
  {
    return EFI_DEVICE_ERROR;
  }

  Dev->Media.BlockSize = BlockSize;
  Dev->Media.LastBlock = LastBlock;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
UfsPrepareLun (
  UFS_HOST    *Host,
  UINT8        Lun,
  CONST UINT8 *UnitDescriptor
  )
{
  UFS_LUN_DEV *Dev = &Host->Luns[Lun];
  UFS_SCSI_COMMAND Command;
  EFI_STATUS Status;

  Dev->Signature = UFS_LUN_SIGNATURE;
  Dev->Host = Host;
  Dev->Lun = Lun;
  ZeroMem (&Command, sizeof (Command));
  Command.Lun = Lun;
  Command.Cdb[0] = EFI_SCSI_OP_INQUIRY;
  Command.Cdb[4] = sizeof (Dev->InquiryData);
  Command.Buffer = Dev->InquiryData;
  Command.DataLength = sizeof (Dev->InquiryData);
  Status = UfsScsiCommand (Host, &Command);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if ((Command.Transferred < 36) || (Dev->InquiryData[0] != 0) || (Dev->InquiryData[4] < 31)) {
    return EFI_UNSUPPORTED;
  }

  Dev->InquiryLength = MIN (Command.Transferred, (UINT32)Dev->InquiryData[4] + 5);
  Status = UfsReadCapacity (Dev);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Dev->Media.MediaId = 1;
  Dev->Media.MediaPresent = TRUE;
  Dev->Media.ReadOnly = UnitDescriptor[5] != 0;
  Dev->Media.WriteCaching = TRUE; // FlushBlocks sends SYNCHRONIZE CACHE.
  Dev->Media.IoAlign = 1; // All data goes through our aligned, uncached DMA buffer.
  Dev->BlockIo.Revision = EFI_BLOCK_IO_PROTOCOL_REVISION2;
  Dev->BlockIo.Media = &Dev->Media;
  Dev->BlockIo.Reset = UfsBlockReset;
  Dev->BlockIo.ReadBlocks = UfsReadBlocks;
  Dev->BlockIo.WriteBlocks = UfsWriteBlocks;
  Dev->BlockIo.FlushBlocks = UfsFlushBlocks;
  Dev->DiskInfo.Interface = gEfiDiskInfoUfsInterfaceGuid;
  Dev->DiskInfo.Inquiry = UfsDiskInfoInquiry;
  Dev->DiskInfo.Identify = UfsDiskInfoIdentify;
  Dev->DiskInfo.SenseData = UfsDiskInfoSenseData;
  Dev->DiskInfo.WhichIde = UfsDiskInfoWhichIde;
  Dev->DevicePath.Controller.Header.Type = HARDWARE_DEVICE_PATH;
  Dev->DevicePath.Controller.Header.SubType = HW_VENDOR_DP;
  SetDevicePathNodeLength (&Dev->DevicePath.Controller.Header, sizeof (VENDOR_DEVICE_PATH));
  Dev->DevicePath.Controller.Guid = mControllerGuid;
  Dev->DevicePath.Ufs.Header.Type = MESSAGING_DEVICE_PATH;
  Dev->DevicePath.Ufs.Header.SubType = MSG_UFS_DP;
  SetDevicePathNodeLength (&Dev->DevicePath.Ufs.Header, sizeof (UFS_DEVICE_PATH));
  Dev->DevicePath.Ufs.Lun = Lun;
  SetDevicePathEndNode (&Dev->DevicePath.End);
  return EFI_SUCCESS;
}

STATIC
VOID
EFIAPI
UfsExitBootServices (
  EFI_EVENT Event,
  VOID     *Context
  )
{
  UFS_HOST *Host = Context;
  Host->Stopped = TRUE;
  KirinUfsPlatformStop ();
}

EFI_STATUS
EFIAPI
KirinUfsEntryPoint (
  EFI_HANDLE        ImageHandle,
  EFI_SYSTEM_TABLE *SystemTable
  )
{
  EFI_STATUS Status;
  UINTN Lun;
  UINTN Published = 0;
  UINT8 UnitDescriptor[0x23];
  UINT16 Length;
  UFS_LUN_DEV *Dev;

  DEBUG ((DEBUG_INFO, "Kirin UFS: standalone driver 2.0 (Samsung Block I/O design)\n"));
  Status = KirinUfsPlatformInit ();
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Kirin UFS: platform initialization failed: %r\n", Status));
    return Status;
  }

  Status = UfsAllocateTransport (&mHost);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Kirin UFS: transport allocation failed: %r\n", Status));
    return Status;
  }

  Status = UfsInitializeDevice (&mHost);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Kirin UFS: device handoff failed: %r\n", Status));
    goto Error;
  }

  // Cache and validate each ordinary LU before publishing any protocols.
  // RPMB and the UFS Device W-LUN are not ordinary Block I/O disks.
  for (Lun = 0; Lun < UFS_MAX_LUNS; Lun++) {
    Length = sizeof (UnitDescriptor);
    ZeroMem (UnitDescriptor, sizeof (UnitDescriptor));
    Status = UfsReadDescriptor (&mHost, 2, (UINT8)Lun, UnitDescriptor, &Length);
    if (Status == EFI_NOT_FOUND) {
      continue;
    }

    if (EFI_ERROR (Status)) {
      goto Error;
    }

    if ((Length != sizeof (UnitDescriptor)) || (UnitDescriptor[0] < Length) ||
        (UnitDescriptor[1] != 2) || (UnitDescriptor[2] != Lun))
    {
      Status = EFI_DEVICE_ERROR;
      goto Error;
    }

    if (UnitDescriptor[3] == 0) {
      continue;
    }

    Status = UfsPrepareLun (&mHost, (UINT8)Lun, UnitDescriptor);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, "Kirin UFS: LU%u probe failed: %r\n", (UINT32)Lun, Status));
      goto Error;
    }
  }

  Status = gBS->CreateEventEx (EVT_NOTIFY_SIGNAL, TPL_NOTIFY, UfsExitBootServices,
                              &mHost, &gEfiEventExitBootServicesGuid, &mHost.ExitEvent);
  if (EFI_ERROR (Status)) {
    goto Error;
  }

  for (Lun = 0; Lun < UFS_MAX_LUNS; Lun++) {
    Dev = &mHost.Luns[Lun];
    if (!Dev->Media.MediaPresent) {
      continue;
    }

    Status = gBS->InstallMultipleProtocolInterfaces (
                    &Dev->Handle, &gEfiBlockIoProtocolGuid, &Dev->BlockIo,
                    &gEfiDiskInfoProtocolGuid, &Dev->DiskInfo,
                    &gEfiDevicePathProtocolGuid, &Dev->DevicePath, NULL);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, "Kirin UFS: LU%u protocol installation failed: %r\n", (UINT32)Lun, Status));
      continue;
    }

    Published++;
    DEBUG ((DEBUG_INFO, "Kirin UFS: LU%u Block I/O installed, last LBA=%Lu block size=%u\n",
      (UINT32)Lun, Dev->Media.LastBlock, Dev->Media.BlockSize));
  }

  if (Published == 0) {
    gBS->CloseEvent (mHost.ExitEvent);
    Status = EFI_NOT_FOUND;
    goto Error;
  }

  return EFI_SUCCESS;

Error:
  UfsFreeTransport (&mHost);
  return Status;
}
