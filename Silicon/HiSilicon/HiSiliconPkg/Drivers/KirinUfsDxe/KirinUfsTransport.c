/** @file
  Kirin transport adapted from SamsungPkg UfsDxe's UfsUtp* flow and UPIU layout.
  Standard Kirin UFSHCI descriptors replace Exynos byte units and nexus writes.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/
#include "KirinUfsDxe.h"

STATIC
EFI_STATUS
UfsAllocateDmaBuffer (
  UFS_DMA_BUFFER *Buffer,
  UINTN          Pages
  )
{
  EFI_STATUS Status;
  UINTN      Bytes;

  Buffer->Pages = Pages;
  Status = DmaAllocateBuffer (EfiBootServicesData, Pages, &Buffer->Host);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Bytes = EFI_PAGES_TO_SIZE (Pages);
  Status = DmaMap (MapOperationBusMasterCommonBuffer, Buffer->Host, &Bytes, 0, 0,
                  &Buffer->Device, &Buffer->Mapping);
  if (EFI_ERROR (Status) || (Bytes != EFI_PAGES_TO_SIZE (Pages)) ||
      ((Buffer->Device & (EFI_PAGE_SIZE - 1)) != 0))
  {
    if (Buffer->Mapping != NULL) {
      DmaUnmap (Buffer->Mapping);
    }

    DmaFreeBuffer (Pages, Buffer->Host);
    ZeroMem (Buffer, sizeof (*Buffer));
    return EFI_DEVICE_ERROR;
  }

  ZeroMem (Buffer->Host, EFI_PAGES_TO_SIZE (Pages));
  return EFI_SUCCESS;
}

VOID
UfsFreeTransport (
  UFS_HOST *Host
  )
{
  UFS_DMA_BUFFER *Buffers[] = { &Host->Data, &Host->Ucd, &Host->Trl };
  UINTN Index;

  // Never release DMA memory while the controller might still own it.
  if (EFI_ERROR (KirinUfsPlatformStop ())) {
    Host->Failed = TRUE;
    DEBUG ((DEBUG_ERROR, "Kirin UFS: queues did not stop; retaining DMA buffers\n"));
    return;
  }

  for (Index = 0; Index < ARRAY_SIZE (Buffers); Index++) {
    if (Buffers[Index]->Host != NULL) {
      DmaUnmap (Buffers[Index]->Mapping);
      DmaFreeBuffer (Buffers[Index]->Pages, Buffers[Index]->Host);
      ZeroMem (Buffers[Index], sizeof (*Buffers[Index]));
    }
  }
}

EFI_STATUS
UfsAllocateTransport (
  UFS_HOST *Host
  )
{
  EFI_STATUS Status;

  Host->Base = (UINTN)FixedPcdGet64 (PcdUfsHcBaseAddress);
  Status = UfsAllocateDmaBuffer (&Host->Trl, 1);
  if (!EFI_ERROR (Status)) {
    Status = UfsAllocateDmaBuffer (&Host->Ucd, 1);
  }

  if (!EFI_ERROR (Status)) {
    Status = UfsAllocateDmaBuffer (&Host->Data, EFI_SIZE_TO_PAGES (UFS_MAX_TRANSFER));
  }

  if (!EFI_ERROR (Status) &&
      ((MmioRead32 (Host->Base + UFS_HC_CAP_OFFSET) & UFS_HC_CAP_64ADDR) == 0) &&
      ((Host->Trl.Device + EFI_PAGE_SIZE - 1 > MAX_UINT32) ||
       (Host->Ucd.Device + EFI_PAGE_SIZE - 1 > MAX_UINT32) ||
       (Host->Data.Device + UFS_MAX_TRANSFER - 1 > MAX_UINT32)))
  {
    Status = EFI_UNSUPPORTED;
  }

  if (EFI_ERROR (Status)) {
    UfsFreeTransport (Host);
    return Status;
  }

  // One serialized slot; allocate the complete 32-entry transfer list page.
  MmioWrite32 (Host->Base + UFS_HC_UTRLBA_OFFSET, (UINT32)Host->Trl.Device);
  MmioWrite32 (Host->Base + UFS_HC_UTRLBAU_OFFSET, (UINT32)(Host->Trl.Device >> 32));
  MemoryFence ();
  MmioWrite32 (Host->Base + UFS_HC_UTRLRSR_OFFSET, 1);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
UfsUtpInit (
  UFS_HOST *Host
  )
{
  UTP_TRD *Trd = Host->Trl.Host;

  if (Host->Failed || Host->Stopped) {
    return EFI_DEVICE_ERROR;
  }

  if (MmioRead32 (Host->Base + UFS_HC_UTRLDBR_OFFSET) != 0) {
    Host->Failed = TRUE;
    return EFI_NOT_READY;
  }

  ZeroMem (Host->Ucd.Host, sizeof (UFS_COMMAND_DESCRIPTOR));
  ZeroMem (Trd, sizeof (*Trd));
  Trd->Int = 1;
  Trd->Ct = 1; // Kirin uses native UFS CT for NOP, query and SCSI alike.
  Trd->Ocs = 0x0F;
  Trd->UcdBa = (UINT32)(Host->Ucd.Device >> 7);
  Trd->UcdBaU = (UINT32)(Host->Ucd.Device >> 32);
  Trd->RuO = OFFSET_OF (UFS_COMMAND_DESCRIPTOR, ResponseUpiu) / sizeof (UINT32);
  Trd->RuL = sizeof (UFS_UPIU) / sizeof (UINT32);
  ((UFS_COMMAND_DESCRIPTOR *)Host->Ucd.Host)->CommandUpiu.Header.Tag = Host->TaskTag++;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
UfsUtpSend (
  UFS_HOST *Host,
  UINT8     ResponseType,
  UINT32    Timeout
  )
{
  UFS_COMMAND_DESCRIPTOR *Descriptor = Host->Ucd.Host;
  UTP_TRD *Trd = Host->Trl.Host;
  UINT32 Interrupts;

  if (Host->Failed || Host->Stopped) {
    return EFI_DEVICE_ERROR;
  }

  if (MmioRead32 (Host->Base + UFS_HC_UTRLDBR_OFFSET) != 0) {
    Host->Failed = TRUE;
    return EFI_NOT_READY;
  }

  // Poll the doorbell, not interrupt status. Disable aggregation in platform init.
  MmioWrite32 (Host->Base + UFS_HC_IS_OFFSET, BIT0);
  MemoryFence ();
  MmioWrite32 (Host->Base + UFS_HC_UTRLDBR_OFFSET, 1);
  while ((MmioRead32 (Host->Base + UFS_HC_UTRLDBR_OFFSET) & 1) != 0) {
    Interrupts = MmioRead32 (Host->Base + UFS_HC_IS_OFFSET);
    if (((Interrupts & UFS_FATAL_INTERRUPTS) != 0) || (Timeout == 0)) {
      Host->Failed = TRUE;
      // Do not reuse a timed-out descriptor or free its memory while DMA runs.
      KirinUfsPlatformStop ();
      DEBUG ((DEBUG_ERROR, "Kirin UFS: transfer failed IS=%08x timeout=%u; queues stopped\n", Interrupts, Timeout));
      return (Timeout == 0) ? EFI_TIMEOUT : EFI_DEVICE_ERROR;
    }

    MicroSecondDelay (KIRIN_UFS_POLL_US);
    Timeout = (Timeout > KIRIN_UFS_POLL_US) ? Timeout - KIRIN_UFS_POLL_US : 0;
  }

  MemoryFence ();
  Interrupts = MmioRead32 (Host->Base + UFS_HC_IS_OFFSET);
  if ((Interrupts & UFS_FATAL_INTERRUPTS) != 0) {
    Host->Failed = TRUE;
    KirinUfsPlatformStop ();
    return EFI_DEVICE_ERROR;
  }

  if ((Trd->Ocs != 0) || (Descriptor->ResponseUpiu.Header.Type != ResponseType) ||
      (Descriptor->ResponseUpiu.Header.Tag != Descriptor->CommandUpiu.Header.Tag))
  {
    DEBUG ((DEBUG_ERROR, "Kirin UFS: OCS=%x response type=%02x tag=%02x expected=%02x/%02x\n",
      Trd->Ocs, Descriptor->ResponseUpiu.Header.Type, Descriptor->ResponseUpiu.Header.Tag,
      ResponseType, Descriptor->CommandUpiu.Header.Tag));
    return EFI_DEVICE_ERROR;
  }

  return EFI_SUCCESS;
}

EFI_STATUS
UfsUtpNopProcess (
  UFS_HOST *Host
  )
{
  EFI_STATUS Status;

  Status = UfsUtpInit (Host);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = UfsUtpSend (Host, 0x20, UFS_NOP_TIMEOUT_US);
  if (!EFI_ERROR (Status) &&
      (((UFS_COMMAND_DESCRIPTOR *)Host->Ucd.Host)->ResponseUpiu.Header.Response != 0))
  {
    Status = EFI_DEVICE_ERROR;
  }

  return Status;
}

STATIC
EFI_STATUS
UfsUtpQueryProcess (
  UFS_HOST *Host,
  UINT8     Opcode,
  UINT8     Idn,
  UINT8     Index,
  VOID     *Data,
  UINT16   *Length
  )
{
  UFS_COMMAND_DESCRIPTOR *Descriptor = Host->Ucd.Host;
  UFS_UPIU *Request = &Descriptor->CommandUpiu;
  UFS_UPIU *Response = &Descriptor->ResponseUpiu;
  EFI_STATUS Status = EFI_DEVICE_ERROR;
  UINTN Retry;
  UINT16 Returned;

  for (Retry = 0; Retry < UFS_QUERY_RETRIES; Retry++) {
    Status = UfsUtpInit (Host);
    if (EFI_ERROR (Status)) {
      return Status;
    }

    Request->Header.Type = 0x16;
    Request->Header.Function = 0x01; // Read-only queries; never SET fDeviceInit.
    Request->Tsf[0] = Opcode;
    Request->Tsf[1] = Idn;
    Request->Tsf[2] = Index;
    if (Opcode == 1) {
      UINT16 BigLength = SwapBytes16 (*Length);
      CopyMem (&Request->Tsf[6], &BigLength, sizeof (BigLength));
    }

    // Query payloads are in the UPIU. DD and PRDT must remain zero.
    Status = UfsUtpSend (Host, 0x36, UFS_COMMAND_TIMEOUT_US);
    if (EFI_ERROR (Status)) {
      if ((Status == EFI_TIMEOUT) || Host->Failed) {
        return Status;
      }

      continue;
    }

    if ((Response->Header.Response != 0) ||
        (CompareMem (Request->Tsf, Response->Tsf, 4) != 0))
    {
      DEBUG ((DEBUG_ERROR, "Kirin UFS query: op=%02x idn=%02x index=%02x response=%02x\n",
        Opcode, Idn, Index, Response->Header.Response));
      if (Response->Header.Response == 0xFC) {
        return EFI_NOT_FOUND;
      }

      Status = EFI_DEVICE_ERROR;
      continue;
    }

    if (Opcode == 5) {
      *(UINT8 *)Data = Response->Tsf[11];
    } else {
      CopyMem (&Returned, &Response->Tsf[6], sizeof (Returned));
      Returned = SwapBytes16 (Returned);
      if ((Returned > *Length) || (Returned > sizeof (Response->Data)) ||
          (SwapBytes16 (Response->Header.DataLength) != Returned))
      {
        return EFI_DEVICE_ERROR;
      }

      CopyMem (Data, Response->Data, Returned);
      *Length = Returned;
    }

    return EFI_SUCCESS;
  }

  return Status;
}

EFI_STATUS
UfsReadFlag (
  UFS_HOST *Host,
  UINT8     Idn,
  UINT8    *Value
  )
{
  return UfsUtpQueryProcess (Host, 5, Idn, 0, Value, NULL);
}

EFI_STATUS
UfsReadDescriptor (
  UFS_HOST *Host,
  UINT8     Idn,
  UINT8     Index,
  VOID     *Data,
  UINT16   *Length
  )
{
  if ((*Length == 0) || (*Length > sizeof (((UFS_UPIU *)0)->Data))) {
    return EFI_INVALID_PARAMETER;
  }

  return UfsUtpQueryProcess (Host, 1, Idn, Index, Data, Length);
}

BOOLEAN
UfsSenseIs (
  CONST UFS_SCSI_COMMAND *Command,
  UINT8                  Key,
  UINT8                  Asc,
  UINT8                  Ascq
  )
{
  UINT8 Format = Command->Sense[0] & 0x7F;

  if ((Command->Status != 2) || (Command->SenseLength < 4)) {
    return FALSE;
  }

  if (((Format == 0x70) || (Format == 0x71)) && (Command->SenseLength >= 14)) {
    return ((Command->Sense[2] & 0x0F) == Key) &&
           ((Asc == 0xFF) || (Command->Sense[12] == Asc)) &&
           ((Ascq == 0xFF) || (Command->Sense[13] == Ascq));
  }

  return ((Format == 0x72) || (Format == 0x73)) &&
         ((Command->Sense[1] & 0x0F) == Key) &&
         ((Asc == 0xFF) || (Command->Sense[2] == Asc)) &&
         ((Ascq == 0xFF) || (Command->Sense[3] == Ascq));
}

EFI_STATUS
UfsUtpCmdProcess (
  UFS_HOST        *Host,
  UFS_SCSI_COMMAND *Command
  )
{
  UFS_COMMAND_DESCRIPTOR *Descriptor = Host->Ucd.Host;
  UFS_UPIU *Request = &Descriptor->CommandUpiu;
  UFS_UPIU *Response = &Descriptor->ResponseUpiu;
  UTP_TRD *Trd = Host->Trl.Host;
  EFI_STATUS Status;
  UINT32 BigLength;
  UINT32 DmaLength;
  UINT32 Remaining;
  UINT32 Index;
  UINT32 Residual;
  UINT16 SenseLength;
  UINT16 DataLength;
  UINT8 SenseKey;
  UINT8 Asc;
  UINT8 Ascq;
  PHYSICAL_ADDRESS Address;

  if ((Command->DataLength > UFS_MAX_TRANSFER) ||
      ((Command->DataLength != 0) && (Command->Buffer == NULL)))
  {
    return EFI_INVALID_PARAMETER;
  }

  Command->Status = 0xFF;
  Command->SenseLength = 0;
  Command->Transferred = 0;
  ZeroMem (Command->Sense, sizeof (Command->Sense));
  Status = UfsUtpInit (Host);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Request->Header.Type = 1;
  Request->Header.Lun = Command->Lun;
  if (Command->DataLength != 0) {
    Request->Header.Flags = Command->Write ? 0x20 : 0x40; // SIMPLE task.
    Trd->Dd = Command->Write ? UfsDataOut : UfsDataIn;
  }

  BigLength = SwapBytes32 (Command->DataLength);
  CopyMem (&Request->Tsf[0], &BigLength, sizeof (BigLength));
  CopyMem (&Request->Tsf[4], Command->Cdb, sizeof (Command->Cdb));
  DmaLength = (Command->DataLength + 3U) & ~3U;
  ZeroMem (Host->Data.Host, DmaLength);
  if (Command->Write && (Command->DataLength != 0)) {
    CopyMem (Host->Data.Host, Command->Buffer, Command->DataLength);
  }

  Remaining = DmaLength;
  Address = Host->Data.Device;
  for (Index = 0; Remaining != 0; Index++) {
    UINT32 Bytes = MIN (Remaining, UFS_PRD_BYTES);
    Descriptor->PrdTable[Index].DbAddr = (UINT32)(Address >> 2);
    Descriptor->PrdTable[Index].DbAddrU = (UINT32)(Address >> 32);
    Descriptor->PrdTable[Index].DbCount = Bytes - 1;
    Address += Bytes;
    Remaining -= Bytes;
  }

  Trd->PrdtL = (UINT16)Index; // Entry count, not Samsung's byte count.
  if (Index != 0) {
    Trd->PrdtO = OFFSET_OF (UFS_COMMAND_DESCRIPTOR, PrdTable) / sizeof (UINT32);
  }

  Status = UfsUtpSend (Host, 0x21, UFS_COMMAND_TIMEOUT_US);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if ((Response->Header.Lun != Command->Lun) || (Response->Header.Response > 1) ||
      ((Response->Header.Response == 1) && (Response->Header.Status == 0)))
  {
    DEBUG ((DEBUG_ERROR, "Kirin UFS: invalid SCSI response op=%02x lun=%02x response lun=%02x code=%02x status=%02x\n",
      Command->Cdb[0], Command->Lun, Response->Header.Lun, Response->Header.Response, Response->Header.Status));
    return EFI_DEVICE_ERROR;
  }

  Command->Status = Response->Header.Status;
  DataLength = SwapBytes16 (Response->Header.DataLength);
  if (DataLength != 0) {
    CopyMem (&SenseLength, Response->Data, sizeof (SenseLength));
    SenseLength = SwapBytes16 (SenseLength);
    if ((DataLength < 2) || (DataLength > sizeof (Response->Data)) || (SenseLength > DataLength - 2)) {
      return EFI_DEVICE_ERROR;
    }

    Command->SenseLength = (UINT8)MIN (SenseLength, sizeof (Command->Sense));
    CopyMem (Command->Sense, Response->Data + 2, Command->SenseLength);
  }

  if (Command->Status != 0) {
    SenseKey = Command->Sense[2] & 0x0F;
    Asc = Command->Sense[12];
    Ascq = Command->Sense[13];
    if (((Command->Sense[0] & 0x7F) == 0x72) || ((Command->Sense[0] & 0x7F) == 0x73)) {
      SenseKey = Command->Sense[1] & 0x0F;
      Asc = Command->Sense[2];
      Ascq = Command->Sense[3];
    }

    DEBUG ((DEBUG_ERROR, "Kirin UFS SCSI: op=%02x lun=%02x response=%02x status=%02x sense=%02x/%02x/%02x\n",
      Command->Cdb[0], Command->Lun, Response->Header.Response, Command->Status,
      SenseKey, Asc, Ascq));
    return EFI_DEVICE_ERROR;
  }

  CopyMem (&Residual, Response->Tsf, sizeof (Residual));
  Residual = SwapBytes32 (Residual);
  if (((Response->Header.Flags & BIT6) != 0) ||
      (((Response->Header.Flags & BIT5) != 0) && (Residual > Command->DataLength)))
  {
    return EFI_DEVICE_ERROR;
  }

  Command->Transferred = Command->DataLength;
  if ((Response->Header.Flags & BIT5) != 0) {
    Command->Transferred -= Residual;
  }

  if (!Command->Write && (Command->Transferred != 0)) {
    CopyMem (Command->Buffer, Host->Data.Host, Command->Transferred);
  }

  return EFI_SUCCESS;
}

EFI_STATUS
UfsScsiCommand (
  UFS_HOST         *Host,
  UFS_SCSI_COMMAND *Command
  )
{
  EFI_STATUS Status;
  UINTN Retry;

  for (Retry = 0; Retry < 3; Retry++) {
    Status = UfsUtpCmdProcess (Host, Command);
    if (!EFI_ERROR (Status) || Host->Failed || (Status == EFI_TIMEOUT) ||
        !UfsSenseIs (Command, EFI_SCSI_SK_UNIT_ATTENTION, 0xFF, 0xFF))
    {
      return Status;
    }
  }

  return Status;
}
