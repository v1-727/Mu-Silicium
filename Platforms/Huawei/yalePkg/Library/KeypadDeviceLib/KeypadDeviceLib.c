// Based on the x1s keypad library, using PMIC state for the power key.
#include <Uefi.h>

#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/KeypadDeviceLib.h>
#include <Library/UefiBootServicesTableLib.h>

#include <Protocol/EmbeddedGpio.h>
#include <Protocol/PowerKey.h>

// PL061 exposes GPIO26 as local pins 0..7 at PcdPL061GpioBase.
#define YALE_VOLUME_UP_GPIO    5
#define YALE_VOLUME_DOWN_GPIO  2
#define MS2NS(ms)              (((UINT64)(ms)) * 1000000ULL)

typedef struct {
  KEY_CONTEXT        EfiKeyContext;
  EMBEDDED_GPIO_PIN  Pin;
  BOOLEAN            IsPowerKey;
} KEY_CONTEXT_PRIVATE;

STATIC EMBEDDED_GPIO  *mGpioProtocol;
STATIC HISILICON_POWER_KEY_PROTOCOL  *mPowerKeyProtocol;

STATIC
inline
VOID
LibKeyInitializeKeyContext (KEY_CONTEXT *Context)
{
  SetMem(&Context->KeyData, sizeof(Context->KeyData), 0);

  Context->Time      = 0;
  Context->State     = KEYSTATE_RELEASED;
  Context->Repeat    = FALSE;
  Context->Longpress = FALSE;
}

STATIC
inline
VOID
LibKeyUpdateKeyStatus (
  KEY_CONTEXT       *Context,
  KEYPAD_RETURN_API *KeypadReturnApi,
  BOOLEAN            IsPressed,
  UINT64             Delta)
{
  // Update Key Time
  Context->Time += Delta;

  switch (Context->State) {
    case KEYSTATE_RELEASED:
      if (IsPressed) {
        // Change to Pressed
        Context->Time  = 0;
        Context->State = KEYSTATE_PRESSED;
      }

      break;

    case KEYSTATE_PRESSED:
      if (IsPressed) {
        // Key Repeat
        if (Context->Repeat && Context->Time >= MS2NS(100)) {
          KeypadReturnApi->PushEfikeyBufTail (KeypadReturnApi, &Context->KeyData);
          Context->Time   = 0;
          Context->Repeat = TRUE;
        } else if (!Context->Longpress && Context->Time >= MS2NS(500)) {
          // Start key repeat after holding a volume button for 500 ms.
          KeypadReturnApi->PushEfikeyBufTail (KeypadReturnApi, &Context->KeyData);
          Context->Time   = 0;
          Context->Repeat = TRUE;

          Context->Longpress = TRUE;
        }
      } else {
        if (!Context->Longpress) {
          // We Supressed Down, so Report it Now
          KeypadReturnApi->PushEfikeyBufTail (KeypadReturnApi, &Context->KeyData);
          Context->State = KEYSTATE_LONGPRESS_RELEASE;
        } else if (Context->Time >= MS2NS(10)) {
          // We Reported another Key Already
          Context->Time      = 0;
          Context->Repeat    = FALSE;
          Context->Longpress = FALSE;
          Context->State     = KEYSTATE_RELEASED;
        }
      }

      break;

    case KEYSTATE_LONGPRESS_RELEASE:
      // Change to Released
      Context->Time      = 0;
      Context->Repeat    = FALSE;
      Context->Longpress = FALSE;
      Context->State     = KEYSTATE_RELEASED;
      break;

    default:
      ASSERT(FALSE);
      break;
  }
}

STATIC KEY_CONTEXT_PRIVATE  mKeyContextVolumeUp = {
  .Pin        = YALE_VOLUME_UP_GPIO,
  .IsPowerKey = FALSE
};
STATIC KEY_CONTEXT_PRIVATE  mKeyContextVolumeDown = {
  .Pin        = YALE_VOLUME_DOWN_GPIO,
  .IsPowerKey = FALSE
};
STATIC KEY_CONTEXT_PRIVATE  mKeyContextPower = {
  .IsPowerKey = TRUE
};

STATIC KEY_CONTEXT_PRIVATE  *mKeyList[] = {
  &mKeyContextVolumeUp,
  &mKeyContextVolumeDown,
  &mKeyContextPower
};

RETURN_STATUS
EFIAPI
KeypadDeviceConstructor (
  VOID
  )
{
  return KeypadDeviceReset (NULL);
}

EFI_STATUS
EFIAPI
KeypadDeviceReset (
  KEYPAD_DEVICE_PROTOCOL  *This
  )
{
  LibKeyInitializeKeyContext (&mKeyContextVolumeUp.EfiKeyContext);
  mKeyContextVolumeUp.EfiKeyContext.KeyData.Key.ScanCode = SCAN_UP;

  LibKeyInitializeKeyContext (&mKeyContextVolumeDown.EfiKeyContext);
  mKeyContextVolumeDown.EfiKeyContext.KeyData.Key.ScanCode = SCAN_DOWN;

  LibKeyInitializeKeyContext (&mKeyContextPower.EfiKeyContext);
  mKeyContextPower.EfiKeyContext.KeyData.Key.UnicodeChar = CHAR_CARRIAGE_RETURN;

  return EFI_SUCCESS;
}

EFI_STATUS
KeypadDeviceGetKeys (
  KEYPAD_DEVICE_PROTOCOL  *This,
  KEYPAD_RETURN_API       *KeypadReturnApi,
  UINT64                  Delta
  )
{
  EFI_STATUS           Status;
  BOOLEAN              IsPressed;
  UINTN                GpioValue;
  UINTN                Index;
  KEY_CONTEXT_PRIVATE  *Context;

  // Retry on each poll if PL061 has not published its protocol yet.
  if (mGpioProtocol == NULL) {
    Status = gBS->LocateProtocol (&gEmbeddedGpioProtocolGuid, NULL, (VOID **)&mGpioProtocol);
  }

  for (Index = 0; Index < ARRAY_SIZE (mKeyList); Index++) {
    Context = mKeyList[Index];

    if (Context->IsPowerKey) {
      if (mPowerKeyProtocol == NULL) {
        Status = gBS->LocateProtocol (
                        &gHiSiliconPowerKeyProtocolGuid,
                        NULL,
                        (VOID **)&mPowerKeyProtocol
                        );
        if (EFI_ERROR (Status)) {
          continue;
        }
      }

      Status = mPowerKeyProtocol->GetState (mPowerKeyProtocol, &IsPressed);
      if (EFI_ERROR (Status)) {
        return Status;
      }

      LibKeyUpdateKeyStatus (&Context->EfiKeyContext, KeypadReturnApi, IsPressed, Delta);
      continue;
    }

    if (mGpioProtocol == NULL) {
      continue;
    }

    Status  = mGpioProtocol->Get (mGpioProtocol, Context->Pin, &GpioValue);
    if (EFI_ERROR (Status)) {
      return Status;
    }

    // Active low. Leave mux, direction and pulls as set by the bootloader.
    LibKeyUpdateKeyStatus (&Context->EfiKeyContext, KeypadReturnApi, GpioValue == 0, Delta);
  }

  return EFI_SUCCESS;
}
