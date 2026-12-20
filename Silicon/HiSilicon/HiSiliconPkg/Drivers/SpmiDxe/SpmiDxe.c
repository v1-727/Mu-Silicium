#include <Uefi.h>

#include <Library/ArmSmcLib.h>
#include <Library/UefiBootServicesTableLib.h>

#include <Protocol/Spmi.h>

#define HISI_SPMI_SMC_BASE  0xC500EEE0U
#define HISI_SPMI_READ      0U
#define HISI_SPMI_WRITE     1U
#define HISI_SPMI_MAX_SID   15U
#define HISI_SPMI_MAX_BYTES 16U

STATIC
EFI_STATUS
SpmiTransferByte (
  IN     UINT8   SlaveId,
  IN     UINT16  Address,
  IN OUT UINT8   *Value,
  IN     BOOLEAN  Write
  )
{
  UINTN  SidArgument;
  UINTN  AddressArgument;
  UINTN  ValueArgument;
  UINTN  Result;

  SidArgument     = SlaveId;
  AddressArgument = Address;
  ValueArgument   = Write ? *Value : 0;
  Result          = ArmCallSmc3 (
                      HISI_SPMI_SMC_BASE | (Write ? HISI_SPMI_WRITE : HISI_SPMI_READ),
                      &SidArgument,
                      &AddressArgument,
                      &ValueArgument
                      );
  if (!Write && ((INTN)Result < 0)) {
    return EFI_DEVICE_ERROR;
  }

  if (!Write) {
    *Value = (UINT8)Result;
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
SpmiRead (
  IN  HISILICON_SPMI_PROTOCOL  *This,
  IN  UINT8                     SlaveId,
  IN  UINT16                    Address,
  IN  UINTN                     Length,
  OUT UINT8                    *Buffer
  )
{
  EFI_STATUS  Status;
  EFI_TPL     OldTpl;
  UINTN       Index;

  if ((SlaveId > HISI_SPMI_MAX_SID) || ((Length != 0) && (Buffer == NULL))) {
    return EFI_INVALID_PARAMETER;
  }

  if (Length > HISI_SPMI_MAX_BYTES) {
    return EFI_BAD_BUFFER_SIZE;
  }

  if (Length > (0x10000U - (UINTN)Address)) {
    return EFI_INVALID_PARAMETER;
  }

  OldTpl = gBS->RaiseTPL (TPL_NOTIFY);
  for (Index = 0; Index < Length; Index++) {
    Status = SpmiTransferByte (SlaveId, (UINT16)(Address + Index), &Buffer[Index], FALSE);
    if (EFI_ERROR (Status)) {
      gBS->RestoreTPL (OldTpl);
      return Status;
    }
  }

  gBS->RestoreTPL (OldTpl);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
SpmiWrite (
  IN HISILICON_SPMI_PROTOCOL  *This,
  IN UINT8                     SlaveId,
  IN UINT16                    Address,
  IN UINTN                     Length,
  IN UINT8                    *Buffer
  )
{
  EFI_STATUS  Status;
  EFI_TPL     OldTpl;
  UINTN       Index;

  if ((SlaveId > HISI_SPMI_MAX_SID) || ((Length != 0) && (Buffer == NULL))) {
    return EFI_INVALID_PARAMETER;
  }

  if (Length > HISI_SPMI_MAX_BYTES) {
    return EFI_BAD_BUFFER_SIZE;
  }

  if (Length > (0x10000U - (UINTN)Address)) {
    return EFI_INVALID_PARAMETER;
  }

  OldTpl = gBS->RaiseTPL (TPL_NOTIFY);
  for (Index = 0; Index < Length; Index++) {
    Status = SpmiTransferByte (SlaveId, (UINT16)(Address + Index), &Buffer[Index], TRUE);
    if (EFI_ERROR (Status)) {
      gBS->RestoreTPL (OldTpl);
      return Status;
    }
  }

  gBS->RestoreTPL (OldTpl);
  return EFI_SUCCESS;
}

STATIC HISILICON_SPMI_PROTOCOL  mSpmiProtocol = {
  SpmiRead,
  SpmiWrite
};

EFI_STATUS
EFIAPI
SpmiDxeEntryPoint (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  return gBS->InstallProtocolInterface (
                &ImageHandle,
                &gHiSiliconSpmiProtocolGuid,
                EFI_NATIVE_INTERFACE,
                &mSpmiProtocol
                );
}
