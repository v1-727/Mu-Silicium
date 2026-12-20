#include <Uefi.h>

#include <Library/DebugLib.h>
#include <Library/UefiBootServicesTableLib.h>

#include <Protocol/PowerKey.h>
#include <Protocol/Spmi.h>

#define YALE_PMIC_SID                  9
#define YALE_PMIC_IRQ_MASK_REGISTER    0x02A2
#define YALE_PMIC_IRQ_STATUS_REGISTER  0x02B3
#define YALE_POWER_KEY_IRQ_MASK        (BIT6 | BIT7)
#define YALE_POWER_KEY_DOWN_IRQ        BIT7
#define YALE_POWER_KEY_UP_IRQ          BIT6
#define POWER_KEY_POLL_INTERVAL_100NS  100000

STATIC HISILICON_SPMI_PROTOCOL  *mSpmiProtocol;
STATIC BOOLEAN                   mPowerKeyPressed;

STATIC
EFI_STATUS
ReadPowerKeyEvents (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       Pending;
  UINT8       KeyEvents;

  Status = mSpmiProtocol->Read (
                          mSpmiProtocol,
                          YALE_PMIC_SID,
                          YALE_PMIC_IRQ_STATUS_REGISTER,
                          1,
                          &Pending
                          );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  KeyEvents = Pending & YALE_POWER_KEY_IRQ_MASK;
  if (KeyEvents == 0) {
    return EFI_SUCCESS;
  }

  Status = mSpmiProtocol->Write (
                          mSpmiProtocol,
                          YALE_PMIC_SID,
                          YALE_PMIC_IRQ_STATUS_REGISTER,
                          1,
                          &KeyEvents
                          );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if ((KeyEvents & YALE_POWER_KEY_IRQ_MASK) == YALE_POWER_KEY_IRQ_MASK) {
    mPowerKeyPressed = FALSE;
    DEBUG ((DEBUG_ERROR, "PowerKeyDxe: press and release events observed\n"));
  } else if ((KeyEvents & YALE_POWER_KEY_DOWN_IRQ) != 0) {
    mPowerKeyPressed = TRUE;
    DEBUG ((DEBUG_ERROR, "PowerKeyDxe: power button pressed\n"));
  } else if ((KeyEvents & YALE_POWER_KEY_UP_IRQ) != 0) {
    mPowerKeyPressed = FALSE;
    DEBUG ((DEBUG_ERROR, "PowerKeyDxe: power button released\n"));
  }

  return EFI_SUCCESS;
}

STATIC
VOID
EFIAPI
PowerKeyPollHandler (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  EFI_STATUS  Status;

  Status = ReadPowerKeyEvents ();
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "PowerKeyDxe: SPMI poll failed: %r\n", Status));
  }
}

STATIC
EFI_STATUS
EFIAPI
PowerKeyGetState (
  IN  HISILICON_POWER_KEY_PROTOCOL  *This,
  OUT BOOLEAN                       *Pressed
  )
{
  EFI_TPL  OldTpl;

  if ((This == NULL) || (Pressed == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  OldTpl = gBS->RaiseTPL (TPL_NOTIFY);
  *Pressed = mPowerKeyPressed;
  gBS->RestoreTPL (OldTpl);

  return EFI_SUCCESS;
}

STATIC HISILICON_POWER_KEY_PROTOCOL  mPowerKeyProtocol = {
  PowerKeyGetState
};

EFI_STATUS
EFIAPI
PowerKeyDxeEntryPoint (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;
  EFI_EVENT   PollEvent;
  UINT8       Mask;
  UINT64      PollPeriod;

  DEBUG ((DEBUG_ERROR, "PowerKeyDxe: entry\n"));

  Status = gBS->LocateProtocol (&gHiSiliconSpmiProtocolGuid, NULL, (VOID **)&mSpmiProtocol);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "PowerKeyDxe: SPMI protocol lookup failed: %r\n", Status));
    return Status;
  }

  Status = mSpmiProtocol->Read (mSpmiProtocol, YALE_PMIC_SID, YALE_PMIC_IRQ_MASK_REGISTER, 1, &Mask);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "PowerKeyDxe: IRQ mask read failed: %r\n", Status));
    return Status;
  }

  Mask &= (UINT8)~YALE_POWER_KEY_IRQ_MASK;
  Status = mSpmiProtocol->Write (mSpmiProtocol, YALE_PMIC_SID, YALE_PMIC_IRQ_MASK_REGISTER, 1, &Mask);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "PowerKeyDxe: IRQ unmask failed: %r\n", Status));
    return Status;
  }

  Status = ReadPowerKeyEvents ();
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "PowerKeyDxe: initial IRQ status read failed: %r\n", Status));
    return Status;
  }

  Status = gBS->CreateEvent (
                  EVT_TIMER | EVT_NOTIFY_SIGNAL,
                  TPL_CALLBACK,
                  PowerKeyPollHandler,
                  NULL,
                  &PollEvent
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = gBS->InstallProtocolInterface (
                  &ImageHandle,
                  &gHiSiliconPowerKeyProtocolGuid,
                  EFI_NATIVE_INTERFACE,
                  &mPowerKeyProtocol
                  );
  if (EFI_ERROR (Status)) {
    gBS->CloseEvent (PollEvent);
    return Status;
  }

  PollPeriod = POWER_KEY_POLL_INTERVAL_100NS;
  Status = gBS->SetTimer (PollEvent, TimerPeriodic, PollPeriod);
  if (EFI_ERROR (Status)) {
    gBS->UninstallProtocolInterface (
           ImageHandle,
           &gHiSiliconPowerKeyProtocolGuid,
           &mPowerKeyProtocol
           );
    gBS->CloseEvent (PollEvent);
    return Status;
  }

  DEBUG ((DEBUG_ERROR, "PowerKeyDxe: state protocol installed\n"));
  return EFI_SUCCESS;
}
