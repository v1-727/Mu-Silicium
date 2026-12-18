/** @file
  Bootloader device handoff for the standalone Kirin UFS driver.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/
#include "KirinUfsDxe.h"

STATIC
EFI_STATUS
UfsProbeInquiry (
  UFS_HOST         *Host,
  UFS_SCSI_COMMAND *Command,
  VOID             *Data
  )
{
  ZeroMem (Command, sizeof (*Command));
  Command->Cdb[0] = EFI_SCSI_OP_INQUIRY;
  Command->Cdb[4] = UFS_INQUIRY_LENGTH;
  Command->Buffer = Data;
  Command->DataLength = UFS_INQUIRY_LENGTH;
  return UfsScsiCommand (Host, Command);
}

EFI_STATUS
UfsInitializeDevice (
  UFS_HOST *Host
  )
{
  EFI_STATUS Status = EFI_DEVICE_ERROR;
  UINTN Retry;
  UINT32 Timeout;
  UINT8 Flag;
  UINT8 DeviceDescriptor[0x40];
  UINT16 Length;
  UFS_SCSI_COMMAND Command;
  UINT8 Data[UFS_INQUIRY_LENGTH];

  for (Retry = 0; Retry < 3; Retry++) {
    Status = UfsUtpNopProcess (Host);
    if (!EFI_ERROR (Status) || Host->Failed || (Status == EFI_TIMEOUT)) {
      break;
    }
  }

  if (EFI_ERROR (Status)) {
    return Status;
  }

  // The bootloader already initialized the device. Never SET fDeviceInit.
  Timeout = UFS_COMMAND_TIMEOUT_US;
  for (;;) {
    Status = UfsReadFlag (Host, 1, &Flag);
    if (EFI_ERROR (Status)) {
      return Status;
    }

    if (Flag == 0) {
      break;
    }

    if (Flag != 1) {
      return EFI_DEVICE_ERROR;
    }

    if (Timeout == 0) {
      return EFI_TIMEOUT;
    }

    MicroSecondDelay (1000);
    Timeout -= 1000;
  }

  Length = sizeof (DeviceDescriptor);
  ZeroMem (DeviceDescriptor, sizeof (DeviceDescriptor));
  Status = UfsReadDescriptor (Host, 0, 0, DeviceDescriptor, &Length);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if ((Length != sizeof (DeviceDescriptor)) || (DeviceDescriptor[0] < Length) ||
      (DeviceDescriptor[1] != 0) || (DeviceDescriptor[6] == 0) || (DeviceDescriptor[6] > UFS_MAX_LUNS))
  {
    return EFI_DEVICE_ERROR;
  }

  DEBUG ((DEBUG_INFO, "Kirin UFS: reusing bootloader device initialization, LUs=%u\n", DeviceDescriptor[6]));
  Status = UfsProbeInquiry (Host, &Command, Data);
  if (!EFI_ERROR (Status)) {
    return (Command.Transferred >= 36) ? EFI_SUCCESS : EFI_DEVICE_ERROR;
  }

  if (!UfsSenseIs (&Command, EFI_SCSI_SK_NOT_READY, 4, 2)) {
    return Status;
  }

  // This is the condition observed on yale: TARGET FAILURE / CHECK CONDITION,
  // sense 02/04/02. Kirin Linux uses the UFS Device W-LUN for activation.
  DEBUG ((DEBUG_INFO, "Kirin UFS: sense=02/04/02; waking UFS Device LUN D0\n"));
  ZeroMem (&Command, sizeof (Command));
  Command.Lun = 0xD0;
  Command.Cdb[0] = EFI_SCSI_OP_REQUEST_SENSE;
  Command.Cdb[4] = sizeof (Data);
  Command.Buffer = Data;
  Command.DataLength = sizeof (Data);
  Status = UfsScsiCommand (Host, &Command);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  ZeroMem (&Command, sizeof (Command));
  Command.Lun = 0xD0;
  Command.Cdb[0] = EFI_SCSI_OP_START_STOP_UNIT;
  Command.Cdb[4] = 0x10; // POWER CONDITION=ACTIVE, not START=1.
  Status = UfsScsiCommand (Host, &Command);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = UfsProbeInquiry (Host, &Command, Data);
  if (EFI_ERROR (Status) || (Command.Transferred < 36)) {
    return EFI_ERROR (Status) ? Status : EFI_DEVICE_ERROR;
  }

  DEBUG ((DEBUG_INFO, "Kirin UFS: device ACTIVE; INQUIRY ready for Block I/O\n"));
  return EFI_SUCCESS;
}
