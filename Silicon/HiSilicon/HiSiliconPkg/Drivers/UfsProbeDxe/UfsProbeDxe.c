/** @file
  Read-only Kirin UFS register probe. Always halts boot after reporting results.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>

#include <Library/BaseLib.h>
#include <Library/IoLib.h>
#include <Library/PrintLib.h>
#include <Library/SerialPortLib.h>

// Register offsets and version encodings from the Kirin kernel's ufshci.h.
#define UFS_BASE       0xFF3C0000U
#define UFS_CAP        0x00
#define UFS_VER        0x08
#define UFS_HCDDID     0x10
#define UFS_HCPMID     0x14
#define UFS_HCS        0x30
#define UFS_HCE        0x34

STATIC
VOID
ProbePrint (
  IN CONST CHAR8 *Message
  )
{
  // Direct output also works when DEBUG() is compiled out in RELEASE builds.
  SerialPortWrite ((UINT8 *)Message, AsciiStrLen (Message));
}

STATIC
UINT32
ReadUfsRegister (
  IN CONST CHAR8 *Name,
  IN UINTN        Offset
  )
{
  CHAR8  Buffer[96];
  UINTN  Length;
  UINT32 Value;

  // Finish printing the address before a potentially faulting or hanging read.
  Length = AsciiSPrint (
             Buffer, sizeof (Buffer),
             "UFS probe: reading %a at 0x%08x\r\n", Name, (UINT32)(UFS_BASE + Offset));
  SerialPortWrite ((UINT8 *)Buffer, Length);

  Value = MmioRead32 (UFS_BASE + Offset);

  Length = AsciiSPrint (Buffer, sizeof (Buffer), "UFS probe: %a = 0x%08x\r\n", Name, Value);
  SerialPortWrite ((UINT8 *)Buffer, Length);
  return Value;
}

EFI_STATUS
EFIAPI
UfsProbeDxeEntryPoint (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE *SystemTable
  )
{
  CHAR8      Buffer[96];
  UINTN      Length;
  UINT32     Cap;
  UINT32     Version;
  UINT32     DeviceId;
  UINT32     ProductId;
  UINT32     Hce;
  UINT32     Hcs;
  UINT32     CapAgain;
  UINT32     VersionAgain;
  BOOLEAN    Valid;
  EFI_STATUS Status;

  ProbePrint ("\r\nUFS probe: begin; no controller writes; boot will halt.\r\n");
  Status = SystemTable->BootServices->SetWatchdogTimer (0, 0, 0, NULL);
  if (EFI_ERROR (Status)) {
    ProbePrint ("UFS probe: could not disable the UEFI watchdog.\r\n");
  }

  Cap          = ReadUfsRegister ("CAP", UFS_CAP);
  Version      = ReadUfsRegister ("VER", UFS_VER);
  DeviceId     = ReadUfsRegister ("HCDDID", UFS_HCDDID);
  ProductId    = ReadUfsRegister ("HCPMID", UFS_HCPMID);
  Hce          = ReadUfsRegister ("HCE", UFS_HCE);
  Hcs          = ReadUfsRegister ("HCS", UFS_HCS);
  CapAgain     = ReadUfsRegister ("CAP again", UFS_CAP);
  VersionAgain = ReadUfsRegister ("VER again", UFS_VER);

  // Zero HCE/HCS can describe a disabled controller with a readable register bank.
  // CAP is immutable; VER must use one of the encodings supported by this kernel.
  Valid = (Cap != MAX_UINT32) && (Cap == CapAgain) &&
          (Version == VersionAgain) &&
          ((Version == 0x00010000) || (Version == 0x00010100) ||
           (Version == 0x00020000) || (Version == 0x00000210)) &&
          (DeviceId != MAX_UINT32) && (ProductId != MAX_UINT32) &&
          ((Hce & ~BIT0) == 0) && (Hcs != MAX_UINT32);

  Length = AsciiSPrint (
             Buffer, sizeof (Buffer),
             "UFS probe: enabled=%u UIC-ready=%u device-present=%u\r\n",
             (UINT32)((Hce & BIT0) != 0),
             (UINT32)((Hcs & BIT3) != 0),
             (UINT32)((Hcs & BIT0) != 0));
  SerialPortWrite ((UINT8 *)Buffer, Length);

  if (Valid) {
    ProbePrint ("UFS probe: PASS - controller registers are readable and stable.\r\n");
  } else {
    ProbePrint ("UFS probe: FAIL - invalid, unrecognized or unstable register data.\r\n");
  }

  ProbePrint ("UFS probe: complete; boot halted.\r\n");
  CpuDeadLoop ();
  return EFI_ABORTED;
}
