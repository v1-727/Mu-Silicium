#include <Library/DebugLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/BaseLib.h>
#include <Library/DmaLib.h>
#include <Library/PcdLib.h>
#include <Library/IoLib.h>
#include <Library/TimerLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/DevicePathLib.h>
#include "UfsHostBridge.h"
#include "UfsPlatform.h"

#include "UfsDxe.h"

UINT8 gQueryParams[][5] = {
  /* [0] unused */
  {0,                    0,                              0,                           0, 0},
  /* FLAG_W_FDEVICEINIT */
  {UFS_STD_WRITE_REQ,    UPIU_QUERY_OPCODE_SET_FLAG,     UPIU_FLAG_ID_DEVICEINIT,     0, 0},
  /* FLAG_R_FDEVICEINIT */
  {UFS_STD_READ_REQ,     UPIU_QUERY_OPCODE_READ_FLAG,    UPIU_FLAG_ID_DEVICEINIT,     0, 0},
  /* DESC_R_DEVICE_DESC */
  {UFS_STD_READ_REQ,     UPIU_QUERY_OPCODE_READ_DESC,    UPIU_DESC_ID_DEVICE,         0, 0},
  /* DESC_W_CONFIG_DESC */
  {UFS_STD_WRITE_REQ,    UPIU_QUERY_OPCODE_WRITE_DESC,   UPIU_DESC_ID_CONFIGURATION,  0, 0},
  /* DESC_R_CONFIG_DESC */
  {UFS_STD_READ_REQ,     UPIU_QUERY_OPCODE_READ_DESC,    UPIU_DESC_ID_CONFIGURATION,  0, 0},
  /* DESC_R_UNIT_DESC */
  {UFS_STD_READ_REQ,     UPIU_QUERY_OPCODE_READ_DESC,    UPIU_DESC_ID_UNIT,           0, 0},
  /* DESC_R_GEOMETRY_DESC */
  {UFS_STD_READ_REQ,     UPIU_QUERY_OPCODE_READ_DESC,    UPIU_DESC_ID_GEOMETRY,       0, 0},
  /* ATTR_W_BOOTLUNEN */
  {UFS_STD_WRITE_REQ,    UPIU_QUERY_OPCODE_WRITE_ATTR,   UPIU_ATTR_ID_BOOTLUNEN,      0, 0},
  /* ATTR_R_BOOTLUNEN */
  {UFS_STD_READ_REQ,     UPIU_QUERY_OPCODE_READ_ATTR,    UPIU_ATTR_ID_BOOTLUNEN,      0, 0},
  /* ATTR_W_REFCLKFREQ */
  {UFS_STD_WRITE_REQ,    UPIU_QUERY_OPCODE_WRITE_ATTR,   UPIU_ATTR_ID_REFCLKFREQ,     0, 0},
  /* ATTR_R_REFCLKFREQ */
  {UFS_STD_READ_REQ,     UPIU_QUERY_OPCODE_READ_ATTR,    UPIU_ATTR_ID_REFCLKFREQ,     0, 0},
};

STATIC
VOID
UfsMapSg (struct UfsHost *Ufs)
{
  UINT32 i, len, sg_segs, remaining, seg_bytes;
  len = Ufs->ScsiCmd->DataLen;
  sg_segs = (len + UFS_SG_BLOCK_SIZE - 1) / UFS_SG_BLOCK_SIZE;

  for (i = 0; i < sg_segs; i++) {
    UINT64 phys = Ufs->Data.Device + (UINT64)i * UFS_SG_BLOCK_SIZE;
    remaining = len - i * UFS_SG_BLOCK_SIZE;
    seg_bytes = (remaining < UFS_SG_BLOCK_SIZE) ? remaining : UFS_SG_BLOCK_SIZE;
    Ufs->CmdDescAddr->PrdTable[i].Size = ALIGN_VALUE (seg_bytes, sizeof (UINT32)) - 1;
    Ufs->CmdDescAddr->PrdTable[i].BaseAddr  = (UINT32)(phys & 0xFFFFFFFFULL);
    Ufs->CmdDescAddr->PrdTable[i].UpperAddr = (UINT32)(phys >> 32);
  }
}

STATIC
UINT32
UfsCmdGetDir (ScsiCommandMeta *Cmd)
{
  if (!Cmd->DataLen) return UTP_NO_DATA_TRANSFER;
  switch (Cmd->Cdb[0]) {
  case SCSI_OP_WRITE_10:
  case SCSI_OP_WRITE_BUFFER:
  case SCSI_OP_FORMAT_UNIT:
  case SCSI_OP_UNMAP:
  case SCSI_OP_SECU_PROT_OUT:
  case SCSI_OP_START_STOP_UNIT:
    return UTP_HOST_TO_DEVICE;
  default:
    return UTP_DEVICE_TO_HOST;
  }
}

STATIC
UINT32
UfsCmdGetFlags (ScsiCommandMeta *Cmd)
{
  if (!Cmd->DataLen) return UPIU_CMD_FLAGS_NONE;
  switch (Cmd->Cdb[0]) {
  case SCSI_OP_WRITE_10:
  case SCSI_OP_WRITE_BUFFER:
  case SCSI_OP_FORMAT_UNIT:
  case SCSI_OP_UNMAP:
  case SCSI_OP_SECU_PROT_OUT:
  case SCSI_MODE_SEL10:
    return UPIU_CMD_FLAGS_WRITE;
  case SCSI_OP_START_STOP_UNIT:
    return UPIU_CMD_FLAGS_NONE;
  default:
    return UPIU_CMD_FLAGS_READ;
  }
}

STATIC
INT32
UfsHandleUtpInt (
  struct UfsHost *Ufs
)
{
  if (!(MmioRead32((UINTN)(Ufs->IoAddr + REG_UTP_TRANSFER_REQ_DOOR_BELL)) & 1))
    return UFS_NO_ERROR;
  return UFS_IN_PROGRESS;
}

STATIC
INT32
UfsHandleInt (
  struct UfsHost *Ufs
)
{
  UINT32 Stat;
  INT32 Ret;

  Ret = UfsHandleUtpInt (Ufs);
  Stat = MmioRead32((UINTN)(Ufs->IoAddr + REG_INTERRUPT_STATUS));

  if (Stat & INT_FATAL_ERRORS) {
    DEBUG ((EFI_D_ERROR, "UFS Fatal error 0x%08x\n", Stat));
    Ret = UFS_ERROR;
  }

  if (Ret == UFS_IN_PROGRESS) {
    if (Ufs->Timeout--)
      MicroSecondDelay(1);
    else {
      Ret = UFS_TIMEOUT;
      DEBUG ((EFI_D_ERROR, "UFS Timeout\n"));
    }
  }

  return Ret;
}

STATIC
VOID
UfsUtpInit (
  struct UfsHost *Ufs,
  UINT32 Lun
)
{
  Ufs->Lun = Lun;
  Ufs->ScsiCmd = NULL;

  ZeroMem(Ufs->CmdDescAddr, sizeof (struct UfsCmdDesc));
  ZeroMem(Ufs->UtrdAddr, sizeof (struct UfsUtrd));

  Ufs->UtrdAddr->cmd_desc_addr_l = (UINT32)Ufs->CommandDescriptor.Device;
  Ufs->UtrdAddr->cmd_desc_addr_h = (UINT32)(Ufs->CommandDescriptor.Device >> 32);
  Ufs->UtrdAddr->rsp_upiu_off = OFFSET_OF (struct UfsCmdDesc, ResponseUpiu) / sizeof (UINT32);
  Ufs->UtrdAddr->rsp_upiu_len = ALIGNED_UPIU_SIZE / sizeof (UINT32);
}

STATIC
VOID
UfsUtpSend (
  struct UfsHost *Ufs,
  UINT32 Type
)
{
  MmioWrite32 ((UINTN)(Ufs->IoAddr + REG_INTERRUPT_STATUS), UTP_TRANSFER_REQ_COMPL);
  MemoryFence ();

  switch (Type & 0xFF) {
  case UPIU_TRANSACTION_NOP_OUT:
  case UPIU_TRANSACTION_COMMAND:
  case UPIU_TRANSACTION_QUERY_REQ:
    MmioWrite32((UINTN)(Ufs->IoAddr + REG_UTP_TRANSFER_REQ_DOOR_BELL), 1);
    break;
  default:
    break;
  }
}

STATIC
INT32
UfsUtpWaitResponse (
  struct UfsHost *Ufs,
  UINT32 Type
)
{
  int err;
  UINT32 Interrupts;

  if (Type == UPIU_TRANSACTION_COMMAND && Ufs->ScsiCmd->Cdb[0] == SCSI_OP_FORMAT_UNIT)
    Ufs->Timeout = FORMAT_CMD_TIMEOUT;
  else if (Type == UPIU_TRANSACTION_NOP_OUT)
    Ufs->Timeout = NOP_OUT_TIMEOUT;
  else
    Ufs->Timeout = Ufs->UfsCmdTimeout;

  while (UFS_IN_PROGRESS == (err = UfsHandleInt (Ufs)));

  MemoryFence ();

  Interrupts = MmioRead32 ((UINTN)(Ufs->IoAddr + REG_INTERRUPT_STATUS));
  if ((Interrupts & INT_FATAL_ERRORS) != 0) err = UFS_ERROR;

  if (err != UFS_NO_ERROR) {
    Ufs->Failed = TRUE;
    DEBUG ((EFI_D_ERROR, "UFS: transfer failed IS=%08x HCS=%08x OCS=%08x\n",
            Interrupts,
            MmioRead32 ((UINTN)(Ufs->IoAddr + REG_CONTROLLER_STATUS)),
            Ufs->UtrdAddr->dw[2]));
    UfsPlatformStop ();
  }

  MmioWrite32 ((UINTN)(Ufs->IoAddr + REG_INTERRUPT_STATUS), Interrupts);
  return err;
}

STATIC
EFI_STATUS
UfsUtpCheckResult (struct UfsHost *Ufs)
{
  struct UfsUtrd *utrd = Ufs->UtrdAddr;
  struct UfsUpiu *resp = &Ufs->CmdDescAddr->ResponseUpiu;
  struct UfsUpiuHeader *hdr = &resp->Header;

  if (Ufs->ScsiCmd)
    Ufs->ScsiCmd->Status = hdr->Status;

  if (((utrd->dw[2] & MASK_OCS) != OCS_SUCCESS) ||
      (hdr->Type != (Ufs->CmdDescAddr->CommandUpiu.Header.Type | 0x20)) ||
      (hdr->Tag != 0) || (hdr->Response > (Ufs->ScsiCmd ? 1 : 0)) ||
      ((hdr->Response == 1) && (hdr->Status == SCSI_STATUS_GOOD))) {
    DEBUG ((EFI_D_ERROR, "UFS OCS=%02x response=%02x type=%02x tag=%02x\n",
            utrd->dw[2], hdr->Response, hdr->Type, hdr->Tag));
    return EFI_DEVICE_ERROR;
  }

  if (Ufs->ScsiCmd && (hdr->Lun != Ufs->Lun)) {
    return EFI_DEVICE_ERROR;
  }

  if (Ufs->ScsiCmd && (hdr->DataLength != 0)) {
    UINT16 DataLength = SwapBytes16 (hdr->DataLength);
    UINT16 SenseLength;
    CopyMem (&SenseLength, resp->Data, sizeof (SenseLength));
    SenseLength = SwapBytes16 (SenseLength);
    if ((DataLength < 2) || (DataLength > sizeof (resp->Data)) || (SenseLength > DataLength - 2)) {
      return EFI_DEVICE_ERROR;
    }
    Ufs->ScsiCmd->SenseLength = (UINT8)MIN (SenseLength, sizeof (Ufs->ScsiCmd->Sense_buf));
    CopyMem (Ufs->ScsiCmd->Sense_buf, resp->Data + 2, Ufs->ScsiCmd->SenseLength);
  }

  /* OCS is good, but also check SCSI status for COMMAND UPIUs */
  if (Ufs->ScsiCmd && hdr->Status != SCSI_STATUS_GOOD)
  {
    UINT8 *Sense = Ufs->ScsiCmd->Sense_buf;
    BOOLEAN DescriptorSense = (BOOLEAN)(((Sense[0] & 0x7F) == 0x72) || ((Sense[0] & 0x7F) == 0x73));
    DEBUG ((EFI_D_ERROR, "UFS SCSI: op=%02x lun=%02x response=%02x status=%02x sense=%02x/%02x/%02x\n",
            Ufs->ScsiCmd->Cdb[0], Ufs->Lun, hdr->Response, hdr->Status,
            DescriptorSense ? (Sense[1] & 0x0F) : (Sense[2] & 0x0F),
            DescriptorSense ? Sense[2] : Sense[12], DescriptorSense ? Sense[3] : Sense[13]));
    return EFI_DEVICE_ERROR;
  }

  if (Ufs->ScsiCmd && ((hdr->Flags & BIT6) != 0)) {
    return EFI_DEVICE_ERROR;
  }

  if (Ufs->ScsiCmd && ((hdr->Flags & BIT5) != 0)) {
    UINT32 Residual;
    CopyMem (&Residual, resp->Tsf, sizeof (Residual));
    Residual = SwapBytes32 (Residual);
    if (Residual > Ufs->ScsiCmd->DataLen) {
      return EFI_DEVICE_ERROR;
    }
    Ufs->ScsiCmd->Transferred -= Residual;
  }

  return EFI_SUCCESS;
}

STATIC
INT32
UfsWriteUtrd (
  struct UfsHost *Ufs,
  UINT32 type
)
{
  struct UfsUtrd *utrd = Ufs->UtrdAddr;
  UINT32 Length, SgSegs;

  switch (type) {
  case UPIU_TRANSACTION_COMMAND:
    Length = Ufs->ScsiCmd->DataLen;
    SgSegs = (Length + UFS_SG_BLOCK_SIZE - 1) / UFS_SG_BLOCK_SIZE;

    utrd->dw[0] = UfsCmdGetDir (Ufs->ScsiCmd) | UTP_NATIVE_UFS_COMMAND | UTP_REQ_DESC_INT_CMD;
    utrd->dw[2] = OCS_INVALID_COMMAND_STATUS;
    if (Length) {
      utrd->prdt_len = (UINT16)SgSegs;
      utrd->prdt_off = OFFSET_OF (struct UfsCmdDesc, PrdTable) / sizeof (UINT32);
    } else {
      utrd->prdt_len = 0;
      utrd->prdt_off = 0;
    }
    break;
  case UPIU_TRANSACTION_QUERY_REQ:
  case UPIU_TRANSACTION_NOP_OUT:
    utrd->dw[0] = UTP_NATIVE_UFS_COMMAND | UTP_REQ_DESC_INT_CMD;
    utrd->dw[2] = OCS_INVALID_COMMAND_STATUS;
    break;
  default:
    return -1;
  }
  return 0;
}

STATIC
VOID
UfsWriteCmdUcd (struct UfsHost *Ufs)
{
  struct UfsUpiu *cmd = &Ufs->CmdDescAddr->CommandUpiu;
  struct UfsUpiuHeader *hdr = &cmd->Header;
  UINT8 *tsf  = cmd->Tsf;
  UINT32 dlen = SwapBytes32(Ufs->ScsiCmd->DataLen);

  hdr->Type = UPIU_TRANSACTION_COMMAND;
  hdr->Flags = (UINT8)UfsCmdGetFlags (Ufs->ScsiCmd);
  hdr->Lun = (UINT8)Ufs->Lun;
  hdr->Tag = 0;

  CopyMem (&tsf[0], &dlen, sizeof (UINT32));
  CopyMem (&tsf[4], Ufs->ScsiCmd->Cdb, MAX_CDB_SIZE);
}

STATIC
INT32
UfsWriteQueryUcd (
  struct UfsHost *Ufs,
  QueryIndex qry
)
{
  struct UfsUpiu *cmd = &Ufs->CmdDescAddr->CommandUpiu;
  struct UfsUpiuHeader*Header = &cmd->Header;
  UINT8 *Tsf = cmd->Tsf;
  UINT16 dlen;
  UINT32 info;
  UINT32 lun;

  Header->Type = UPIU_TRANSACTION_QUERY_REQ;
  Header->Flags = UPIU_CMD_FLAGS_NONE;
  Header->Tag = 0;
  Header->Function = gQueryParams[qry][0];

  Tsf[0] = gQueryParams[qry][1]; /* OPCODE */
  Tsf[1] = gQueryParams[qry][2]; /* IDN */
  Tsf[2] = gQueryParams[qry][3]; /* INDEX */
  Tsf[3] = gQueryParams[qry][4]; /* SELECTOR */

  if (Header->Function == UFS_STD_WRITE_REQ && Tsf[0] == UPIU_QUERY_OPCODE_WRITE_DESC && Tsf[1] == UPIU_DESC_ID_CONFIGURATION)
  {
    Ufs->DataSegLen = Ufs->DeviceDesc.bUD0BaseOffset + (8 * Ufs->DeviceDesc.bUDConfigPlength);
    dlen = Ufs->DataSegLen;
    if (dlen > UPIU_DATA_SIZE) return -1;
    Header->DataLength = SwapBytes16(dlen);
    info = SwapBytes16(dlen);
    CopyMem(&Tsf[6], &info, sizeof (UINT16));
  } else if ((Header->Function == UFS_STD_READ_REQ) && (Tsf[0] == UPIU_QUERY_OPCODE_READ_DESC)) {
    info = SwapBytes16(UPIU_DATA_SIZE);
    CopyMem(&Tsf[6], &info, sizeof (UINT16));
  } else if (Header->Function == UFS_STD_WRITE_REQ) {
    Header->DataLength = 0;
  }

  if (Tsf[0] == UPIU_QUERY_OPCODE_WRITE_ATTR) {
    info = SwapBytes32(Ufs->Attributes.Array[Tsf[1]]);
    CopyMem(&Tsf[8], &info, sizeof(UINT32));
  } else if (Tsf[0] == UPIU_QUERY_OPCODE_SET_FLAG)
    Tsf[11] = Ufs->Flags.Array[Tsf[1]];

  if (Tsf[0] == UPIU_QUERY_OPCODE_WRITE_DESC && Tsf[1] == UPIU_DESC_ID_CONFIGURATION) {
    CopyMem(cmd->Data, &Ufs->ConfigDesc.Header, Ufs->DeviceDesc.bUD0BaseOffset);
    for (lun = 0; lun < 8; lun++)
      CopyMem(cmd->Data + Ufs->DeviceDesc.bUD0BaseOffset + lun * Ufs->DeviceDesc.bUDConfigPlength, &Ufs->ConfigDesc.Unit[lun], Ufs->DeviceDesc.bUDConfigPlength);
  }
  return 0;
}

static void UfsQueryReadInfo (struct UfsHost *Ufs, UINT8 idn)
{
  struct UfsUpiu *resp = &Ufs->CmdDescAddr->ResponseUpiu;
  UINT8 *data = resp->Data;
  VOID *dst = NULL;
  UINTN len = 0;
  UINT32 lun;

  switch (idn) {
  case UPIU_DESC_ID_UNIT:
    if (data[2] >= 8) {
      DEBUG((EFI_D_ERROR, "UFS unit desc response INDEX %d out of range\n", data[2]));
      return;
    }
    dst = &Ufs->UnitDesc[data[2]];
    len = MIN(data[0], sizeof (struct UfsUnitDesc));
    break;
  case UPIU_DESC_ID_DEVICE:
    dst = &Ufs->DeviceDesc;
    len = MIN(data[0], sizeof (struct UfsDeviceDesc));
    break;
  case UPIU_DESC_ID_CONFIGURATION:
    Ufs->DataSegLen = Ufs->DeviceDesc.bUD0BaseOffset + 8 * Ufs->DeviceDesc.bUDConfigPlength;
    len = MIN(data[0], (UINT8)Ufs->DataSegLen);

    CopyMem (&Ufs->ConfigDesc.Header, resp->Data, Ufs->DeviceDesc.bUD0BaseOffset);

    for (lun = 0; lun < 8; lun++)
      CopyMem (&Ufs->ConfigDesc.Unit[lun], resp->Data + Ufs->DeviceDesc.bUD0BaseOffset + lun * Ufs->DeviceDesc.bUDConfigPlength, Ufs->DeviceDesc.bUDConfigPlength);
    return;
  case UPIU_DESC_ID_GEOMETRY:
    dst = &Ufs->GeometryDesc;
    len = MIN (data[0], sizeof (struct UfsGeometryDesc));
    break;
  default:
    return;
  }

  if (dst)
    CopyMem (dst, resp->Data, len);
}

static void UfsQueryGetData (struct UfsHost *Ufs, QueryIndex qry)
{
  struct UfsUpiu *resp = &Ufs->CmdDescAddr->ResponseUpiu;
  UINT8 opcode = gQueryParams[qry][1];
  UINT8 *tsf = resp->Tsf;
  UINT32 val;

  switch (opcode) {
  case UPIU_QUERY_OPCODE_READ_DESC:
    UfsQueryReadInfo(Ufs, gQueryParams[qry][2]);
    break;
  case UPIU_QUERY_OPCODE_READ_ATTR:
    val = (UINT32)(((UINT32)tsf[8] << 24) | ((UINT32)tsf[9] << 16) | ((UINT32)tsf[10] << 8) | ((UINT32)tsf[11]));
    Ufs->Attributes.Array[gQueryParams[qry][2]] = val;
    break;
  case UPIU_QUERY_OPCODE_READ_FLAG:
    Ufs->Flags.Array[gQueryParams[qry][2]] = (UINT32)tsf[11];
    break;
  default:
    break;
  }
}

STATIC
EFI_STATUS
UfsUtpQueryProcess (struct UfsHost *Ufs, QueryIndex qry, UINT32 lun)
{
  INT32 Result;
  if (Ufs->Failed) return EFI_DEVICE_ERROR;

  UfsUtpInit(Ufs, lun);

  if (UfsWriteQueryUcd(Ufs, qry))
    return EFI_DEVICE_ERROR;

  if (UfsWriteUtrd(Ufs, UPIU_TRANSACTION_QUERY_REQ))
    return EFI_DEVICE_ERROR;

  MemoryFence();

  UfsUtpSend(Ufs, UPIU_TRANSACTION_QUERY_REQ);

  Result = UfsUtpWaitResponse(Ufs, UPIU_TRANSACTION_QUERY_REQ);
  if (Result != UFS_NO_ERROR)
    return (Result == UFS_TIMEOUT) ? EFI_TIMEOUT : EFI_DEVICE_ERROR;

  if (EFI_ERROR(UfsUtpCheckResult(Ufs)))
    return EFI_DEVICE_ERROR;

  if ((gQueryParams[qry][1] == UPIU_QUERY_OPCODE_READ_DESC) &&
      ((SwapBytes16 (Ufs->CmdDescAddr->ResponseUpiu.Header.DataLength) < 2) ||
       (SwapBytes16 (Ufs->CmdDescAddr->ResponseUpiu.Header.DataLength) > UPIU_DATA_SIZE) ||
       (Ufs->CmdDescAddr->ResponseUpiu.Data[1] != gQueryParams[qry][2]))) {
    return EFI_DEVICE_ERROR;
  }

  if (gQueryParams[qry][1] == UPIU_QUERY_OPCODE_READ_DESC) {
    struct UfsUpiu *Response = &Ufs->CmdDescAddr->ResponseUpiu;
    UINT16 Length;
    CopyMem (&Length, &Response->Tsf[6], sizeof (Length));
    Length = SwapBytes16 (Length);
    if ((Length != SwapBytes16 (Response->Header.DataLength)) ||
        (Response->Data[0] > Length) ||
        ((gQueryParams[qry][2] == UPIU_DESC_ID_DEVICE) && (Response->Data[0] < 0x1F)) ||
        ((gQueryParams[qry][2] == UPIU_DESC_ID_UNIT) &&
         ((Response->Data[0] < 0x23) || (Response->Data[2] != lun)))) {
      return EFI_DEVICE_ERROR;
    }
  }

  UfsQueryGetData(Ufs, qry);

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
UfsUtpQueryRetry (struct UfsHost *Ufs, QueryIndex qry, UINT32 lun)
{
  EFI_STATUS Status;
  int retries;
  for (retries = QUERY_REQ_RETRIES; retries > 0; retries--)
  {
    Status = UfsUtpQueryProcess (Ufs, qry, lun);
    if ((Status == EFI_SUCCESS) || Ufs->Failed) break;
    DEBUG ((DEBUG_WARN, "UFS Query retry (left=%d)\n", retries - 1));
  }
  return Status;
}

STATIC
EFI_STATUS
UfsUtpCmdProcess (
  struct UfsHost *Ufs,
  ScsiCommandMeta *Cmd)
{
  EFI_STATUS Status;
  EFI_TPL OldTpl;
  BOOLEAN Write;
  INT32 Result;

  if (Ufs->Failed) return EFI_DEVICE_ERROR;
  if ((Cmd->DataLen > UFS_MAX_XFER_LEN) ||
      ((Cmd->DataLen != 0) && (Cmd->Buf == NULL))) {
    return EFI_INVALID_PARAMETER;
  }

  OldTpl = gBS->RaiseTPL (TPL_NOTIFY);
  if (Ufs->Busy) {
    gBS->RestoreTPL (OldTpl);
    return EFI_NOT_READY;
  }
  Ufs->Busy = TRUE;

  UfsUtpInit(Ufs, 0);
  Ufs->ScsiCmd = Cmd;
  Ufs->Lun = Cmd->Lun;
  Cmd->Status = 0;
  Cmd->SenseLength = 0;
  ZeroMem (Cmd->Sense_buf, sizeof (Cmd->Sense_buf));
  Cmd->Transferred = Cmd->DataLen;
  Write = (BOOLEAN)(UfsCmdGetDir (Cmd) == UTP_HOST_TO_DEVICE);
  ZeroMem (Ufs->Data.Host, ALIGN_VALUE (Cmd->DataLen, sizeof (UINT32)));
  if (Write && (Cmd->DataLen != 0)) {
    CopyMem (Ufs->Data.Host, Cmd->Buf, Cmd->DataLen);
  }

  UfsWriteCmdUcd(Ufs);
  UfsMapSg(Ufs);
  Status = EFI_DEVICE_ERROR;
  if (UfsWriteUtrd(Ufs, UPIU_TRANSACTION_COMMAND) == 0) {
    UfsUtpSend(Ufs, UPIU_TRANSACTION_COMMAND);
    Result = UfsUtpWaitResponse(Ufs, UPIU_TRANSACTION_COMMAND);
    if (Result != UFS_NO_ERROR) {
      Status = (Result == UFS_TIMEOUT) ? EFI_TIMEOUT : EFI_DEVICE_ERROR;
    } else {
      Status = UfsUtpCheckResult(Ufs);
      if (!EFI_ERROR (Status) && !Write && (Cmd->Transferred != 0)) {
        CopyMem (Cmd->Buf, Ufs->Data.Host, Cmd->Transferred);
      }
    }
  }

  Ufs->ScsiCmd = NULL;
  Ufs->Busy = FALSE;
  gBS->RestoreTPL (OldTpl);
  return Status;
}

STATIC
EFI_STATUS
UfsUtpNopProcess (struct UfsHost *Ufs)
{
  INT32 Result;
  if (Ufs->Failed) return EFI_DEVICE_ERROR;

  UfsUtpInit(Ufs, 0);
  UfsWriteUtrd(Ufs, UPIU_TRANSACTION_NOP_OUT);
  MemoryFence();

  UfsUtpSend(Ufs, UPIU_TRANSACTION_NOP_OUT);

  Result = UfsUtpWaitResponse(Ufs, UPIU_TRANSACTION_NOP_OUT);
  if (Result != UFS_NO_ERROR)
    return (Result == UFS_TIMEOUT) ? EFI_TIMEOUT : EFI_DEVICE_ERROR;

  return UfsUtpCheckResult(Ufs);
}

STATIC
BOOLEAN
UfsSenseIs (ScsiCommandMeta *Cmd, UINT8 Key, UINT8 Asc, UINT8 Ascq)
{
  UINT8 Format = Cmd->Sense_buf[0] & 0x7F;

  if ((Cmd->Status != SCSI_STATUS_CHECK_CONDITION) || (Cmd->SenseLength < 4)) return FALSE;
  if (((Format == 0x70) || (Format == 0x71)) && (Cmd->SenseLength >= 14)) {
    return ((Cmd->Sense_buf[2] & 0x0F) == Key) &&
           ((Asc == 0xFF) || (Cmd->Sense_buf[12] == Asc)) &&
           ((Ascq == 0xFF) || (Cmd->Sense_buf[13] == Ascq));
  }

  return ((Format == 0x72) || (Format == 0x73)) &&
         ((Cmd->Sense_buf[1] & 0x0F) == Key) &&
         ((Asc == 0xFF) || (Cmd->Sense_buf[2] == Asc)) &&
         ((Ascq == 0xFF) || (Cmd->Sense_buf[3] == Ascq));
}

STATIC
EFI_STATUS
UfsScsiCmdProcess (struct UfsHost *Ufs, ScsiCommandMeta *Cmd)
{
  EFI_STATUS Status;
  UINTN Retry;

  for (Retry = 0; Retry < 3; Retry++) {
    Status = UfsUtpCmdProcess (Ufs, Cmd);
    if (!EFI_ERROR (Status) || Ufs->Failed || !UfsSenseIs (Cmd, 6, 0xFF, 0xFF)) break;
  }

  return Status;
}

STATIC
EFI_STATUS
UfsActivateDevice (struct UfsHost *Ufs, UINT8 Lun)
{
  ScsiCommandMeta Cmd;
  EFI_STATUS Status;
  UINT8 Sense[18];

  ZeroMem (&Cmd, sizeof (Cmd));
  Cmd.Lun = Lun;
  Status = UfsScsiCmdProcess (Ufs, &Cmd);
  if (!EFI_ERROR (Status) || !UfsSenseIs (&Cmd, 2, 4, 2)) return Status;

  DEBUG ((EFI_D_INFO, "UFS: waking Device W-LUN D0 from sleep\n"));
  ZeroMem (&Cmd, sizeof (Cmd));
  Cmd.Lun = 0xD0;
  Cmd.Cdb[0] = SCSI_OP_REQUEST_SENSE;
  Cmd.Cdb[4] = sizeof (Sense);
  Cmd.Buf = Sense;
  Cmd.DataLen = sizeof (Sense);
  Status = UfsScsiCmdProcess (Ufs, &Cmd);
  if (EFI_ERROR (Status)) return Status;

  ZeroMem (&Cmd, sizeof (Cmd));
  Cmd.Lun = 0xD0;
  Cmd.Cdb[0] = SCSI_OP_START_STOP_UNIT;
  Cmd.Cdb[4] = 0x10;
  Status = UfsScsiCmdProcess (Ufs, &Cmd);
  if (EFI_ERROR (Status)) return Status;

  ZeroMem (&Cmd, sizeof (Cmd));
  Cmd.Lun = Lun;
  return UfsScsiCmdProcess (Ufs, &Cmd);
}

STATIC
EFI_STATUS 
UfsEndBootMode (struct UfsHost *Ufs)
{
  int Retry = 3000;
  UINT8 Flag;
  EFI_STATUS Status;

  for (int i = 0; i < NOP_OUT_RETRY; i++) {
    Status = UfsUtpNopProcess (Ufs);
    if ((Status == EFI_SUCCESS) || Ufs->Failed) break;
  }
  if (Status != EFI_SUCCESS) {
    DEBUG ((EFI_D_ERROR, "UFS NOP OUT failed\n"));
    return Status;
  }

  do {
    Status = UfsUtpQueryRetry (Ufs, FLAG_R_FDEVICEINIT, 0);
    if (Status != EFI_SUCCESS)
      return Status;
  
    Flag = Ufs->Flags.Array[UPIU_FLAG_ID_DEVICEINIT];
    if (!Flag)
      break;

    MicroSecondDelay (1000);
  } while (Retry-- > 0);

  if (Flag)
  {
    DEBUG ((DEBUG_INFO, "UFS fDeviceInit timeout\n"));
    return EFI_DEVICE_ERROR;
  }
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
UfsInitInterface (struct UfsHost *Ufs)
{
  EFI_STATUS Status;

  MmioWrite32 ((UINTN)(Ufs->IoAddr + REG_UTP_TASK_REQ_LIST_BASE_L), (UINT32)Ufs->TaskList.Device);
  MmioWrite32 ((UINTN)(Ufs->IoAddr + REG_UTP_TASK_REQ_LIST_BASE_H), (UINT32)(Ufs->TaskList.Device >> 32));
  MmioWrite32 ((UINTN)(Ufs->IoAddr + REG_UTP_TRANSFER_REQ_LIST_BASE_L), (UINT32)Ufs->TransferList.Device);
  MmioWrite32 ((UINTN)(Ufs->IoAddr + REG_UTP_TRANSFER_REQ_LIST_BASE_H), (UINT32)(Ufs->TransferList.Device >> 32));
  MemoryFence ();
  MmioWrite32 ((UINTN)(Ufs->IoAddr + REG_UTP_TRANSFER_REQ_LIST_RUN_STOP), 1);

  Status = UfsEndBootMode (Ufs);
  if (EFI_ERROR (Status)) return Status;
  Status = UfsUtpQueryRetry (Ufs, DESC_R_DEVICE_DESC, 0);
  if (EFI_ERROR (Status)) return Status;

  DEBUG ((EFI_D_INFO, "UFS: HiSilicon link ready, device has %u ordinary LUNs\n", Ufs->DeviceDesc.bNumberLU));
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
UfsAllocateDmaBuffer (UFS_DMA_BUFFER *Buffer, UINTN Pages)
{
  EFI_STATUS Status;
  UINTN Bytes;

  Buffer->Pages = Pages;
  Status = DmaAllocateBuffer (EfiBootServicesData, Pages, &Buffer->Host);
  if (EFI_ERROR (Status)) return Status;

  Bytes = EFI_PAGES_TO_SIZE (Pages);
  Status = DmaMap (MapOperationBusMasterCommonBuffer, Buffer->Host, &Bytes, 0, 0,
                  &Buffer->Device, &Buffer->Mapping);
  if (EFI_ERROR (Status) || (Bytes != EFI_PAGES_TO_SIZE (Pages)) ||
      ((Buffer->Device & (EFI_PAGE_SIZE - 1)) != 0)) {
    if (Buffer->Mapping != NULL) DmaUnmap (Buffer->Mapping);
    DmaFreeBuffer (Pages, Buffer->Host);
    ZeroMem (Buffer, sizeof (*Buffer));
    return EFI_DEVICE_ERROR;
  }

  ZeroMem (Buffer->Host, Bytes);
  return EFI_SUCCESS;
}

STATIC
VOID
UfsFreeHost (struct UfsHost *Ufs)
{
  UFS_DMA_BUFFER *Buffers[] = { &Ufs->Data, &Ufs->TaskList, &Ufs->TransferList, &Ufs->CommandDescriptor };
  UINTN Index;

  if (EFI_ERROR (UfsPlatformStop ())) {
    DEBUG ((EFI_D_ERROR, "UFS: queues did not stop; retaining DMA buffers\n"));
    return;
  }

  for (Index = 0; Index < ARRAY_SIZE (Buffers); Index++) {
    if (Buffers[Index]->Host != NULL) {
      DmaUnmap (Buffers[Index]->Mapping);
      DmaFreeBuffer (Buffers[Index]->Pages, Buffers[Index]->Host);
    }
  }
  FreePool (Ufs);
}

struct UfsHost *UfsAllocHost (VOID)
{
  struct UfsHost *Ufs;
  EFI_STATUS Status;

  Ufs = AllocateZeroPool (sizeof (struct UfsHost));
  if (!Ufs) return NULL;

  Status = UfsAllocateDmaBuffer (&Ufs->CommandDescriptor, EFI_SIZE_TO_PAGES (UFS_NUTRS * sizeof (struct UfsCmdDesc)));
  if (!EFI_ERROR (Status)) Status = UfsAllocateDmaBuffer (&Ufs->TransferList, 1);
  if (!EFI_ERROR (Status)) Status = UfsAllocateDmaBuffer (&Ufs->TaskList, 1);
  if (!EFI_ERROR (Status)) Status = UfsAllocateDmaBuffer (&Ufs->Data, EFI_SIZE_TO_PAGES (UFS_MAX_XFER_LEN));
  if (EFI_ERROR (Status)) {
    UfsFreeHost (Ufs);
    return NULL;
  }

  Ufs->CmdDescAddr = Ufs->CommandDescriptor.Host;
  Ufs->UtrdAddr = Ufs->TransferList.Host;
  Ufs->UtmrdAddr = Ufs->TaskList.Host;
  return Ufs;
}

STATIC
EFI_STATUS
UfsInitHost (struct UfsHost *Ufs)
{
  EFI_STATUS Status;
  UFS_DMA_BUFFER *Buffers[] = { &Ufs->CommandDescriptor, &Ufs->TransferList, &Ufs->TaskList, &Ufs->Data };
  UINTN Index;

  Ufs->IoAddr = (VOID *)(UINTN)FixedPcdGet64 (PcdUfsHcBaseAddress);
  Ufs->UfsCmdTimeout = UTP_CMD_TIMEOUT;
  Status = UfsPlatformInit ();
  if (EFI_ERROR (Status)) return Status;

  if ((MmioRead32 ((UINTN)Ufs->IoAddr) & BIT24) == 0) {
    for (Index = 0; Index < ARRAY_SIZE (Buffers); Index++) {
      if (Buffers[Index]->Device + EFI_PAGES_TO_SIZE (Buffers[Index]->Pages) - 1 > MAX_UINT32) {
        return EFI_UNSUPPORTED;
      }
    }
  }

  return EFI_SUCCESS;
}

EFI_STATUS
UfsRequestSense (
  struct UfsHost *Ufs,
  UINT32 Lun
)
{
  ScsiCommandMeta Cmd;
  UINT8 *Buf;
  EFI_STATUS Status;

  Buf = AllocateAlignedPages (1, SIZE_4KB);
  if (!Buf)
    return EFI_OUT_OF_RESOURCES;

  ZeroMem (Buf, SIZE_4KB);

  ZeroMem (&Cmd, sizeof (Cmd));
  Cmd.Cdb[0] = SCSI_OP_REQUEST_SENSE;
  Cmd.Cdb[4] = 18;
  Cmd.Buf = Buf;
  Cmd.DataLen = 18;
  Cmd.Lun = Lun;

  Status = UfsScsiCmdProcess(Ufs, &Cmd);

  DEBUG ((EFI_D_INFO, "UFS: LUN%d REQUEST SENSE sense_key=0x%02x ASC=0x%02x ASCQ=0x%02x\n", Lun, Buf[2] & 0x0F, Buf[12], Buf[13]));

  FreeAlignedPages(Buf, 1);
  return Status;
}

STATIC
EFI_STATUS
UfsReadCapacity (
  struct UfsHost *Ufs,
  UINT32 Lun,
  UINT64 *BlkCnt,
  UINT32 *BlkSize
)
{
  ScsiCommandMeta Cmd;
  UINT8 *Buf;

  Buf = AllocateAlignedPages (1, SIZE_4KB);
  if (!Buf)
    return EFI_OUT_OF_RESOURCES;

  ZeroMem (Buf, SIZE_4KB);
  ZeroMem (&Cmd, sizeof (Cmd));

  Cmd.Cdb[0] = SCSI_OP_READ_CAPACITY;
  Cmd.Buf = Buf;
  Cmd.DataLen = 8;
  Cmd.Lun = Lun;

  if (UfsScsiCmdProcess (Ufs, &Cmd))
  {
    FreeAlignedPages (Buf, 1);
    return EFI_DEVICE_ERROR;
  }

  if ((Cmd.Transferred != 8) ||
      ((Buf[0] == 0xFF) && (Buf[1] == 0xFF) && (Buf[2] == 0xFF) && (Buf[3] == 0xFF))) {
    FreeAlignedPages (Buf, 1);
    return EFI_UNSUPPORTED;
  }

  *BlkCnt  = (UINT64)(((UINT32)Buf[0] << 24) | ((UINT32)Buf[1] << 16) | ((UINT32)Buf[2] <<  8) |  (UINT32)Buf[3]) + 1;
  *BlkSize = ((UINT32)Buf[4] << 24) | ((UINT32)Buf[5] << 16) | ((UINT32)Buf[6] <<  8) |  (UINT32)Buf[7];

  FreeAlignedPages (Buf, 1);
  if ((*BlkSize < 512) || (*BlkSize > UFS_MAX_XFER_LEN) ||
      ((*BlkSize & (*BlkSize - 1)) != 0)) {
    return EFI_DEVICE_ERROR;
  }
  return EFI_SUCCESS;
}

EFI_STATUS
UfsRead (
  struct UfsHost *Ufs,
  UINT32 Lun,
  UINT32 Lba,
  UINTN BlkCnt,
  UINT32 BlkSize,
  VOID *Buf)
{
  EFI_STATUS Status;
  ScsiCommandMeta Cmd;
  UINTN MaxBlksPerChunk;
  UINTN ChunkBlks;
  UINT8 *BufPtr;

  MaxBlksPerChunk = UFS_MAX_XFER_LEN / BlkSize;
  BufPtr = (UINT8 *)Buf;

  while (BlkCnt > 0) {
    ChunkBlks = MIN (BlkCnt, MaxBlksPerChunk);

    ZeroMem (&Cmd, sizeof (Cmd));

    Cmd.Cdb[0] = SCSI_OP_READ_10;
    Cmd.Cdb[1] = 0;
    Cmd.Cdb[2] = (UINT8)((Lba >> 24) & 0xFF);
    Cmd.Cdb[3] = (UINT8)((Lba >> 16) & 0xFF);
    Cmd.Cdb[4] = (UINT8)((Lba >> 8) & 0xFF);
    Cmd.Cdb[5] = (UINT8)(Lba & 0xFF);
    Cmd.Cdb[6] = 0;
    Cmd.Cdb[7] = (UINT8)((ChunkBlks >> 8) & 0xFF);
    Cmd.Cdb[8] = (UINT8)(ChunkBlks & 0xFF);
    Cmd.Cdb[9] = 0;
    Cmd.Buf = BufPtr;
    Cmd.DataLen = (UINT32)(ChunkBlks * BlkSize);
    Cmd.Lun = Lun;

    Status = UfsScsiCmdProcess (Ufs, &Cmd);
    if (EFI_ERROR (Status) || (Cmd.Transferred != Cmd.DataLen))
    {
      return EFI_ERROR (Status) ? Status : EFI_DEVICE_ERROR;
    }

    Lba += ChunkBlks;
    BufPtr += ChunkBlks * BlkSize;
    BlkCnt -= ChunkBlks;
  }

  return EFI_SUCCESS;
}

EFI_STATUS
UfsWrite (
  struct UfsHost *Ufs,
  UINT32 Lun,
  UINT32 Lba,
  UINTN BlkCnt,
  UINT32 BlkSize,
  VOID *Buf)
{
  EFI_STATUS Status;
  ScsiCommandMeta Cmd;
  UINTN MaxBlksPerChunk;
  UINTN ChunkBlks;
  UINT8 *BufPtr;

  MaxBlksPerChunk = UFS_MAX_XFER_LEN / BlkSize;
  BufPtr = (UINT8 *)Buf;

  while (BlkCnt > 0) {
    ChunkBlks = MIN (BlkCnt, MaxBlksPerChunk);

    ZeroMem (&Cmd, sizeof (Cmd));

    Cmd.Cdb[0] = SCSI_OP_WRITE_10;
    Cmd.Cdb[1] = 0;
    Cmd.Cdb[2] = (UINT8)((Lba >> 24) & 0xFF);
    Cmd.Cdb[3] = (UINT8)((Lba >> 16) & 0xFF);
    Cmd.Cdb[4] = (UINT8)((Lba >> 8) & 0xFF);
    Cmd.Cdb[5] = (UINT8)(Lba & 0xFF);
    Cmd.Cdb[6] = 0;
    Cmd.Cdb[7] = (UINT8)((ChunkBlks >> 8) & 0xFF);
    Cmd.Cdb[8] = (UINT8)(ChunkBlks & 0xFF);
    Cmd.Cdb[9] = 0;
    Cmd.Buf = BufPtr;
    Cmd.DataLen = (UINT32)(ChunkBlks * BlkSize);
    Cmd.Lun = Lun;

    Status = UfsScsiCmdProcess(Ufs, &Cmd);
    if (EFI_ERROR (Status) || (Cmd.Transferred != Cmd.DataLen))
    {
      return EFI_ERROR (Status) ? Status : EFI_DEVICE_ERROR;
    }

    Lba += ChunkBlks;
    BufPtr += ChunkBlks * BlkSize;
    BlkCnt -= ChunkBlks;
  }

  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI
UfsReadBlocks (
  IN  EFI_BLOCK_IO_PROTOCOL *This,
  IN  UINT32                 MediaId,
  IN  EFI_LBA                Lba,
  IN  UINTN                  BufferSize,
  OUT VOID                  *Buffer)
{
  UFS_LUN_DEV *Dev = UFS_LUN_FROM_BLOCKIO(This);

  if (MediaId != Dev->Media.MediaId) return EFI_MEDIA_CHANGED;
  if (!Dev->Media.MediaPresent)      return EFI_NO_MEDIA;
  if (BufferSize == 0)               return EFI_SUCCESS;
  if (!Buffer)                       return EFI_INVALID_PARAMETER;
  if (BufferSize % Dev->Media.BlockSize) return EFI_BAD_BUFFER_SIZE;
  if ((Lba > Dev->Media.LastBlock) || (Lba > MAX_UINT32) ||
      (BufferSize / Dev->Media.BlockSize - 1 > Dev->Media.LastBlock - Lba)) return EFI_INVALID_PARAMETER;

  return UfsRead(
    Dev->Ufs,
    Dev->Lun,
    (UINT32)Lba,
    BufferSize / Dev->Media.BlockSize,
    Dev->Media.BlockSize,
    Buffer
  );
}

STATIC EFI_STATUS EFIAPI
UfsWriteBlocks (
  IN EFI_BLOCK_IO_PROTOCOL *This,
  IN UINT32                 MediaId,
  IN EFI_LBA                Lba,
  IN UINTN                  BufferSize,
  IN VOID                  *Buffer)
{
  UFS_LUN_DEV *Dev = UFS_LUN_FROM_BLOCKIO(This);

  if (MediaId != Dev->Media.MediaId) return EFI_MEDIA_CHANGED;
  if (!Dev->Media.MediaPresent)      return EFI_NO_MEDIA;
  if (Dev->Media.ReadOnly)           return EFI_WRITE_PROTECTED;
  if (BufferSize == 0)               return EFI_SUCCESS;
  if (!Buffer)                       return EFI_INVALID_PARAMETER;
  if (BufferSize % Dev->Media.BlockSize) return EFI_BAD_BUFFER_SIZE;
  if ((Lba > Dev->Media.LastBlock) || (Lba > MAX_UINT32) ||
      (BufferSize / Dev->Media.BlockSize - 1 > Dev->Media.LastBlock - Lba)) return EFI_INVALID_PARAMETER;

  return UfsWrite(
    Dev->Ufs,
    Dev->Lun,
    (UINT32)Lba,
    BufferSize / Dev->Media.BlockSize,
    Dev->Media.BlockSize,
    Buffer
  );
}

STATIC EFI_STATUS EFIAPI
UfsFlushBlocks (IN EFI_BLOCK_IO_PROTOCOL *This)
{
  UFS_LUN_DEV *Dev = UFS_LUN_FROM_BLOCKIO (This);
  ScsiCommandMeta Cmd;
  ZeroMem (&Cmd, sizeof (Cmd));
  Cmd.Lun = Dev->Lun;
  Cmd.Cdb[0] = 0x35;
  return UfsScsiCmdProcess (Dev->Ufs, &Cmd);
}

STATIC EFI_STATUS EFIAPI
UfsBlockReset (
  IN EFI_BLOCK_IO_PROTOCOL *This,
  IN BOOLEAN ExtendedVerification
)
{
  UFS_LUN_DEV *Dev = UFS_LUN_FROM_BLOCKIO (This);
  return UfsActivateDevice (Dev->Ufs, (UINT8)Dev->Lun);
}

STATIC
EFI_STATUS
UfsCacheInquiry (IN OUT UFS_LUN_DEV *Dev)
{
  EFI_STATUS      Status;
  ScsiCommandMeta Cmd;
  UINT8          *Buffer;

  Buffer = AllocateAlignedPages (1, SIZE_4KB);
  if (Buffer == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  ZeroMem (Buffer, SIZE_4KB);
  ZeroMem (&Cmd, sizeof (Cmd));
  Cmd.Cdb[0] = SCSI_OP_INQUIRY;
  Cmd.Cdb[4] = UFS_INQUIRY_LENGTH;
  Cmd.Buf = Buffer;
  Cmd.DataLen = UFS_INQUIRY_LENGTH;
  Cmd.Lun = Dev->Lun;
  Status = UfsScsiCmdProcess (Dev->Ufs, &Cmd);
  Dev->Ufs->ScsiCmd = NULL;
  if (!EFI_ERROR (Status)) {
    if (Cmd.Status != SCSI_STATUS_GOOD || Cmd.Transferred < UFS_INQUIRY_LENGTH ||
        Buffer[4] < UFS_INQUIRY_LENGTH - 5) {
      Status = EFI_DEVICE_ERROR;
    } else {
      CopyMem (Dev->InquiryData, Buffer, sizeof (Dev->InquiryData));
      Dev->InquiryValid = TRUE;
    }
  }

  FreeAlignedPages (Buffer, 1);
  return Status;
}

STATIC
EFI_STATUS
EFIAPI
UfsDiskInfoInquiry (
  IN EFI_DISK_INFO_PROTOCOL *This,
  IN OUT VOID              *InquiryData,
  IN OUT UINT32            *InquiryDataSize
  )
{
  UFS_LUN_DEV *Dev;
  UINT32       BufferSize;

  if (This == NULL || InquiryDataSize == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  Dev = UFS_LUN_FROM_DISKINFO (This);
  if (!Dev->InquiryValid) {
    return EFI_NOT_FOUND;
  }

  BufferSize = *InquiryDataSize;
  *InquiryDataSize = sizeof (Dev->InquiryData);
  if (BufferSize < sizeof (Dev->InquiryData)) {
    return EFI_BUFFER_TOO_SMALL;
  }

  if (InquiryData == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  CopyMem (InquiryData, Dev->InquiryData, sizeof (Dev->InquiryData));
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
UfsDiskInfoIdentify (
  IN EFI_DISK_INFO_PROTOCOL *This,
  IN OUT VOID              *IdentifyData,
  IN OUT UINT32            *IdentifyDataSize
  )
{
  if (This == NULL || IdentifyDataSize == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  return EFI_NOT_FOUND;
}

STATIC
EFI_STATUS
EFIAPI
UfsDiskInfoSenseData (
  IN EFI_DISK_INFO_PROTOCOL *This,
  IN OUT VOID              *SenseData,
  IN OUT UINT32            *SenseDataSize,
  OUT UINT8                *SenseDataNumber
  )
{
  if (This == NULL || SenseDataSize == NULL || SenseDataNumber == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  return EFI_NOT_FOUND;
}

STATIC
EFI_STATUS
EFIAPI
UfsDiskInfoWhichIde (
  IN EFI_DISK_INFO_PROTOCOL *This,
  OUT UINT32               *IdeChannel,
  OUT UINT32               *IdeDevice
  )
{
  if (This == NULL || IdeChannel == NULL || IdeDevice == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  return EFI_UNSUPPORTED;
}

STATIC
HISI_UFS_DEVICE_PATH *
UfsBuildDevicePath (UINT8 Lun)
{
  STATIC CONST EFI_GUID *CONST LunGuids[] = {
    &gEfiUfsLU0Guid, &gEfiUfsLU1Guid,
    &gEfiUfsLU2Guid, &gEfiUfsLU3Guid,
    &gEfiUfsLU4Guid, &gEfiUfsLU5Guid,
    &gEfiUfsLU6Guid, &gEfiUfsLU7Guid
  };
  HISI_UFS_DEVICE_PATH *Dp;

  if (Lun >= ARRAY_SIZE (LunGuids))
    return NULL;

  Dp = AllocateZeroPool (sizeof (HISI_UFS_DEVICE_PATH));
  if (!Dp)
    return NULL;

  Dp->VendorDp.Header.Type    = HARDWARE_DEVICE_PATH;
  Dp->VendorDp.Header.SubType = HW_VENDOR_DP;
  SetDevicePathNodeLength (&Dp->VendorDp.Header, sizeof (VENDOR_DEVICE_PATH));
  CopyMem (&Dp->VendorDp.Guid, LunGuids[Lun], sizeof (EFI_GUID));

  SetDevicePathEndNode (&Dp->End);
  return Dp;
}

EFI_STATUS
EFIAPI
InitUfsDriver (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE *SystemTable)
{
  EFI_STATUS Status;
  struct UfsHost *Ufs;
  UINTN Published = 0;
  UINT8 SingleLun = FixedPcdGet8 (PcdUfsSingleLun);

  if ((SingleLun != MAX_UINT8) && (SingleLun >= 8)) return EFI_INVALID_PARAMETER;

  Ufs = UfsAllocHost();

  if (!Ufs) {
    DEBUG((EFI_D_ERROR, "Failed to allocate UFS host\n"));
    return EFI_OUT_OF_RESOURCES;
  }

  Status = UfsInitHost(Ufs);
  if (EFI_ERROR(Status)) {
    DEBUG((EFI_D_ERROR, "Failed to initialize UFS host: %r\n", Status));
    UfsFreeHost (Ufs);
    return Status;
  }

  Status = UfsInitInterface(Ufs);
  if (EFI_ERROR(Status)) {
    DEBUG((EFI_D_ERROR, "Failed to initialize UFS interface: %r\n", Status));
    UfsFreeHost (Ufs);
    return Status;
  }

  if (!UfsUtpQueryRetry (Ufs, ATTR_R_BOOTLUNEN, 0)) {
    DEBUG ((EFI_D_INFO, "UFS bBootLunEn=0x%x\n", Ufs->Attributes.Array[UPIU_ATTR_ID_BOOTLUNEN]));
  }

  for (UINT32 Lun = 0; Lun < 8; Lun++)
  {
    UINT64 BlkCnt;
    UINT32 BlkSize;
    UFS_LUN_DEV *Dev;
    HISI_UFS_DEVICE_PATH *Dp;
    EFI_HANDLE Handle = NULL;

    if ((SingleLun != MAX_UINT8) && (Lun != SingleLun)) continue;

    Dev = AllocateZeroPool(sizeof(UFS_LUN_DEV));
    if (!Dev)
    {
      DEBUG((EFI_D_ERROR, "Failed to allocate UFS disk io struct\n"));
      break;
    }

    gQueryParams[DESC_R_UNIT_DESC][3] = (UINT8)Lun;
    if (UfsUtpQueryRetry (Ufs, DESC_R_UNIT_DESC, Lun))
    {
      DEBUG((EFI_D_ERROR, "UFS LUN %d unit desc read failed\n", Lun));
      FreePool (Dev);
      if (Ufs->Failed) break;
      continue;
    }

    if (!Ufs->UnitDesc[Lun].bLUEnable)
    {
      FreePool (Dev);
      continue;
    }

    UfsRequestSense(Ufs, Lun);

    Status = UfsActivateDevice (Ufs, (UINT8)Lun);
    if (!EFI_ERROR (Status)) Status = UfsReadCapacity(Ufs, Lun, &BlkCnt, &BlkSize);
    if (EFI_ERROR(Status))
    {
      DEBUG((EFI_D_ERROR, "UFS LUN %d read capacity failed\n", Lun));
      FreePool (Dev);
      if (Ufs->Failed) break;
      continue;
    }
    
    Dev->Signature = UFS_LUN_SIGNATURE;
    Dev->Ufs = Ufs;
    Dev->Lun = Lun;
    Dev->Media.MediaId = 1;
    Dev->Media.RemovableMedia = FALSE;
    Dev->Media.MediaPresent = TRUE;
    Dev->Media.LogicalPartition = (BOOLEAN)(SingleLun != MAX_UINT8);
    Dev->Media.ReadOnly = (BOOLEAN)(Ufs->UnitDesc[Lun].bLUWriteProtect != 0);
    Dev->Media.WriteCaching = FALSE;
    Dev->Media.BlockSize = BlkSize;
    Dev->Media.IoAlign = 0;
    Dev->Media.LastBlock = (BlkCnt > 0) ? (BlkCnt - 1) : 0;

    Dev->BlockIo.Revision = EFI_BLOCK_IO_PROTOCOL_REVISION2;
    Dev->BlockIo.Media = &Dev->Media;
    Dev->BlockIo.Reset = UfsBlockReset;
    Dev->BlockIo.ReadBlocks = UfsReadBlocks;
    Dev->BlockIo.WriteBlocks = UfsWriteBlocks;
    Dev->BlockIo.FlushBlocks = UfsFlushBlocks;

    CopyGuid (&Dev->DiskInfo.Interface, &gEfiDiskInfoUfsInterfaceGuid);
    Dev->DiskInfo.Inquiry = UfsDiskInfoInquiry;
    Dev->DiskInfo.Identify = UfsDiskInfoIdentify;
    Dev->DiskInfo.SenseData = UfsDiskInfoSenseData;
    Dev->DiskInfo.WhichIde = UfsDiskInfoWhichIde;
    Status = UfsCacheInquiry (Dev);
    if (EFI_ERROR (Status)) {
      DEBUG ((EFI_D_WARN, "UFS LUN %d inquiry failed: %r\n", Lun, Status));
    }

    DEBUG ((EFI_D_INFO, "UFS: physical LUN %u -> storage slot %u, %llu MB\n",
            Lun, (SingleLun == MAX_UINT8) ? Lun : 0, (BlkCnt * BlkSize) / (1024 * 1024)));

    Dp = UfsBuildDevicePath((SingleLun == MAX_UINT8) ? (UINT8)Lun : 0);
    if (!Dp)
    {
      FreePool(Dev);
      continue;
    }

    Status = gBS->InstallMultipleProtocolInterfaces(&Handle, &gEfiBlockIoProtocolGuid, &Dev->BlockIo, &gEfiDiskInfoProtocolGuid, &Dev->DiskInfo, &gEfiDevicePathProtocolGuid, Dp, NULL);

    if (EFI_ERROR (Status)) {
      DEBUG ((EFI_D_ERROR, "UFS LUN %d Failed to DiskIO Protocol!\n", Lun));
      FreePool (Dp);
      FreePool (Dev);
    }
    else
    {
      Published++;
      DEBUG ((EFI_D_INFO, "UFS LUN %d Block I/O installed\n", Lun));
    }
  }

  if (Published == 0) {
    UfsFreeHost (Ufs);
    return EFI_NOT_FOUND;
  }

  return EFI_SUCCESS;
}
