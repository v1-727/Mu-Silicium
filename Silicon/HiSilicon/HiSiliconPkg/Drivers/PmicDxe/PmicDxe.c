#include <Uefi.h>

#include <Library/UefiBootServicesTableLib.h>

#include <Protocol/Pmic.h>
#include <Protocol/Spmi.h>

#define YALE_PMIC_SID             9
#define HI6421V700_LDO23_CTRL     0x002A
#define HI6421V700_LDO23_ENABLE   BIT0
#define HI6421V700_LDO23_VSET     0x006D
#define HI6421V700_LDO23_VSET_MASK 0x07

STATIC CONST UINT32  mLdo23Voltages[] = {
  2500000,
  2600000,
  2700000,
  2800000,
  3000000,
  3100000,
  3200000,
  3300000
};

STATIC HISILICON_SPMI_PROTOCOL  *mSpmiProtocol;

STATIC
EFI_STATUS
ReadRegister (
  IN  UINT16  Address,
  OUT UINT8   *Value
  )
{
  return mSpmiProtocol->Read (mSpmiProtocol, YALE_PMIC_SID, Address, 1, Value);
}

STATIC
EFI_STATUS
WriteRegister (
  IN UINT16  Address,
  IN UINT8   Value
  )
{
  return mSpmiProtocol->Write (mSpmiProtocol, YALE_PMIC_SID, Address, 1, &Value);
}

STATIC
EFI_STATUS
EFIAPI
PmicSetLdo23Enabled (
  IN HISILICON_PMIC_PROTOCOL  *This,
  IN BOOLEAN                   Enabled
  )
{
  EFI_STATUS  Status;
  UINT8       Value;

  if (This == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  Status = ReadRegister (HI6421V700_LDO23_CTRL, &Value);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (Enabled) {
    Value |= HI6421V700_LDO23_ENABLE;
  } else {
    Value &= (UINT8)~HI6421V700_LDO23_ENABLE;
  }

  return WriteRegister (HI6421V700_LDO23_CTRL, Value);
}

STATIC
EFI_STATUS
EFIAPI
PmicGetLdo23Enabled (
  IN  HISILICON_PMIC_PROTOCOL  *This,
  OUT BOOLEAN                  *Enabled
  )
{
  EFI_STATUS  Status;
  UINT8       Value;

  if ((This == NULL) || (Enabled == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  Status = ReadRegister (HI6421V700_LDO23_CTRL, &Value);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  *Enabled = ((Value & HI6421V700_LDO23_ENABLE) != 0);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
PmicSetLdo23Voltage (
  IN HISILICON_PMIC_PROTOCOL  *This,
  IN UINT32                    Microvolts
  )
{
  EFI_STATUS  Status;
  UINT8       Value;
  UINTN       Selector;

  if (This == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  for (Selector = 0; Selector < ARRAY_SIZE (mLdo23Voltages); Selector++) {
    if (mLdo23Voltages[Selector] == Microvolts) {
      break;
    }
  }

  if (Selector == ARRAY_SIZE (mLdo23Voltages)) {
    return EFI_UNSUPPORTED;
  }

  Status = ReadRegister (HI6421V700_LDO23_VSET, &Value);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Value = (UINT8)((Value & (UINT8)~HI6421V700_LDO23_VSET_MASK) | (UINT8)Selector);
  return WriteRegister (HI6421V700_LDO23_VSET, Value);
}

STATIC
EFI_STATUS
EFIAPI
PmicGetLdo23Voltage (
  IN  HISILICON_PMIC_PROTOCOL  *This,
  OUT UINT32                   *Microvolts
  )
{
  EFI_STATUS  Status;
  UINT8       Value;

  if ((This == NULL) || (Microvolts == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  Status = ReadRegister (HI6421V700_LDO23_VSET, &Value);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Value &= HI6421V700_LDO23_VSET_MASK;
  if (Value >= ARRAY_SIZE (mLdo23Voltages)) {
    return EFI_DEVICE_ERROR;
  }

  *Microvolts = mLdo23Voltages[Value];
  return EFI_SUCCESS;
}

STATIC HISILICON_PMIC_PROTOCOL  mPmicProtocol = {
  PmicSetLdo23Enabled,
  PmicGetLdo23Enabled,
  PmicSetLdo23Voltage,
  PmicGetLdo23Voltage
};

EFI_STATUS
EFIAPI
PmicDxeEntryPoint (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;

  Status = gBS->LocateProtocol (&gHiSiliconSpmiProtocolGuid, NULL, (VOID **)&mSpmiProtocol);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  return gBS->InstallProtocolInterface (
                &ImageHandle,
                &gHiSiliconPmicProtocolGuid,
                EFI_NATIVE_INTERFACE,
                &mPmicProtocol
                );
}
