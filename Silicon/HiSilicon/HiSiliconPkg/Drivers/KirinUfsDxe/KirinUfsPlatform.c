/** @file
  Kirin 980 UFS link handoff for an already powered and clocked controller.

  Based on OpenPlatformPkg/Drivers/Block/DwUfsHcDxe (HiKey970) and the working
  yale 1.6 driver. Called directly by the standalone Kirin storage driver.
  Keep the bootloader's calibrated PHY and firmware, including on link retries.

  Copyright (c) 2014 - 2015, Intel Corporation. All rights reserved.
  Copyright (c) 2016 - 2017, Linaro Ltd. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "KirinUfsDxe.h"

STATIC UINTN       mUfsBase;
STATIC UINTN       mSysCtrlBase;
STATIC BOOLEAN     mOwnsQueues;

STATIC
VOID
DumpState (
  VOID
  )
{
  DEBUG ((DEBUG_ERROR, "Kirin UFS: HCE=%08x HCS=%08x IS=%08x SRAM=%08x\n",
    MmioRead32 (mUfsBase + UFS_HC_ENABLE_OFFSET),
    MmioRead32 (mUfsBase + UFS_HC_STATUS_OFFSET),
    MmioRead32 (mUfsBase + UFS_HC_IS_OFFSET),
    MmioRead32 (mSysCtrlBase + KIRIN_UFS_PHY_SRAM_CTRL)));
  DEBUG ((DEBUG_ERROR, "Kirin UFS: UECPA=%08x UECDL=%08x UECN=%08x UECT=%08x UECDME=%08x\n",
    MmioRead32 (mUfsBase + UFS_HC_UECPA_OFFSET),
    MmioRead32 (mUfsBase + UFS_HC_UECDL_OFFSET),
    MmioRead32 (mUfsBase + UFS_HC_UECN_OFFSET),
    MmioRead32 (mUfsBase + UFS_HC_UECT_OFFSET),
    MmioRead32 (mUfsBase + UFS_HC_UECDME_OFFSET)));
}

STATIC
EFI_STATUS
WaitRegister (
  IN UINTN   Offset,
  IN UINT32  Mask,
  IN UINT32  Expected
  )
{
  UINTN  Elapsed;

  for (Elapsed = 0; Elapsed < KIRIN_UFS_TIMEOUT_US; Elapsed += KIRIN_UFS_POLL_US) {
    if ((MmioRead32 (mUfsBase + Offset) & Mask) == Expected) {
      return EFI_SUCCESS;
    }

    MicroSecondDelay (KIRIN_UFS_POLL_US);
  }

  DEBUG ((DEBUG_ERROR, "Kirin UFS: timeout at register 0x%x, mask=%08x expected=%08x\n",
    (UINT32)Offset, Mask, Expected));
  DumpState ();
  return EFI_TIMEOUT;
}

// Acknowledge only the status owned by this command. In particular, do not
// discard transfer completions or error evidence while executing a DME_GET.
STATIC
EFI_STATUS
UicCommand (
  IN     UINT32  Opcode,
  IN     UINT32  Arg1,
  IN OUT UINT32  *Value
  )
{
  EFI_STATUS  Status;
  UINT32      Result;
  UINT32      Clear;

  Status = WaitRegister (UFS_HC_STATUS_OFFSET, UFS_HC_HCS_UCRDY, UFS_HC_HCS_UCRDY);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Clear = UFS_HC_IS_UCCS;
  if (Opcode == UfsUicDmeLinkStartup) {
    Clear |= UFS_HC_IS_ULSS;
  } else if (Opcode == UfsUicDmeHibernateExit) {
    Clear |= KIRIN_UFS_IS_UHXS;
  }

  MmioWrite32 (mUfsBase + UFS_HC_IS_OFFSET, Clear);
  MmioWrite32 (mUfsBase + UFS_HC_UCMD_ARG1_OFFSET, Arg1);
  MmioWrite32 (mUfsBase + UFS_HC_UCMD_ARG2_OFFSET, 0);
  MmioWrite32 (mUfsBase + UFS_HC_UCMD_ARG3_OFFSET, *Value);
  MemoryFence ();
  MmioWrite32 (mUfsBase + UFS_HC_UIC_CMD_OFFSET, Opcode);

  Status = WaitRegister (UFS_HC_IS_OFFSET, UFS_HC_IS_UCCS, UFS_HC_IS_UCCS);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Kirin UFS: UIC opcode=%02x arg1=%08x timed out\n", Opcode, Arg1));
    return Status;
  }

  // Like Mu's UfsExecUicCommands, do not interpret ARG2/3 after DME_RESET:
  // they do not contain a normal command result for that opcode.
  Result = 0;
  if (Opcode != UfsUicDmeReset) {
    Result = MmioRead32 (mUfsBase + UFS_HC_UCMD_ARG2_OFFSET) & 0xFF;
    *Value = MmioRead32 (mUfsBase + UFS_HC_UCMD_ARG3_OFFSET);
  }
  MmioWrite32 (mUfsBase + UFS_HC_IS_OFFSET, UFS_HC_IS_UCCS);
  if (Result != 0) {
    DEBUG ((DEBUG_ERROR, "Kirin UFS: UIC opcode=%02x arg1=%08x result=%02x\n", Opcode, Arg1, Result));
    DumpState ();
    return EFI_DEVICE_ERROR;
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
DmeGet (
  IN  UINT16  Attribute,
  IN  UINT16  Selector,
  OUT UINT32  *Value
  )
{
  *Value = 0;
  return UicCommand (UfsUicDmeGet, ((UINT32)Attribute << 16) | Selector, Value);
}

STATIC
EFI_STATUS
DmeSetSelector (
  IN UINT16  Attribute,
  IN UINT16  Selector,
  IN UINT32  Value
  )
{
  return UicCommand (UfsUicDmeSet, ((UINT32)Attribute << 16) | Selector, &Value);
}

STATIC
EFI_STATUS
DmeSet (
  IN UINT16  Attribute,
  IN UINT32  Value
  )
{
  return DmeSetSelector (Attribute, 0, Value);
}

STATIC
EFI_STATUS
DumpLinkState (
  IN CONST CHAR8  *Stage
  )
{
  DEBUG_CODE_BEGIN ();
  STATIC CONST struct {
    UINT16    Attribute;
    UINT16    Selector;
  } Attributes[] = {
    { KIRIN_UFS_VS_MPHY_DISABLE,  0 },
    { KIRIN_UFS_TX_FSM_STATE,     0 },
    { KIRIN_UFS_TX_FSM_STATE,     1 },
    { KIRIN_UFS_RX_FSM_STATE,     4 },
    { KIRIN_UFS_RX_FSM_STATE,     5 },
    { KIRIN_UFS_VS_POWER_STATE,   0 },
    { KIRIN_UFS_VS_L2_STATUS,     0 },
    { KIRIN_UFS_VS_DEBUG_STARTUP, 0 },
    { KIRIN_UFS_VS_DEBUG_STATES,  0 }
  };
  UINT32      Values[ARRAY_SIZE (Attributes)];
  UINTN       Index;
  EFI_STATUS  Status;

  // Only call after a completed command. A timed-out UIC command might still
  // be using the argument registers; diagnostics must not overwrite them.
  for (Index = 0; Index < ARRAY_SIZE (Attributes); Index++) {
    Status = DmeGet (Attributes[Index].Attribute, Attributes[Index].Selector, &Values[Index]);
    if (EFI_ERROR (Status)) {
      return Status;
    }
  }

  DEBUG ((DEBUG_ERROR, "Kirin UFS: state after %a\n", Stage));
  DEBUG ((DEBUG_ERROR, "Kirin UFS: PHY disable=%x TX0=%x TX1=%x RX0=%x RX1=%x\n",
    Values[0], Values[1], Values[2], Values[3], Values[4]));
  DEBUG ((DEBUG_ERROR, "Kirin UFS: UniPro power=%x L2=%x startup=%x states=%x\n",
    Values[5], Values[6], Values[7], Values[8]));
  DEBUG ((DEBUG_ERROR, "Kirin UFS: PHYCLK=%08x RESET=%08x GATE=%08x SYSCTRL=%08x\n",
    MmioRead32 (mSysCtrlBase + 0x10),
    MmioRead32 (mSysCtrlBase + 0x60),
    MmioRead32 (mSysCtrlBase + KIRIN_UFS_CLOCK_GATE_BYPASS),
    MmioRead32 (mSysCtrlBase + KIRIN_UFS_SYSCTRL)));
  DEBUG_CODE_END ();
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
CheckController (
  VOID
  )
{
  UINT32  Hce;

  Hce = MmioRead32 (mUfsBase + UFS_HC_ENABLE_OFFSET);
  if ((Hce == MAX_UINT32) || (MmioRead32 (mUfsBase + UFS_HC_STATUS_OFFSET) == MAX_UINT32)) {
    return EFI_DEVICE_ERROR;
  }

  if ((Hce & UFS_HC_HCE_EN) == 0) {
    DEBUG ((DEBUG_ERROR, "Kirin UFS: controller disabled; bootloader PHY initialization required\n"));
    return EFI_NOT_READY;
  }

  return WaitRegister (UFS_HC_STATUS_OFFSET, UFS_HC_HCS_UCRDY, UFS_HC_HCS_UCRDY);
}

STATIC
EFI_STATUS
PrepareController (
  VOID
  )
{
  EFI_STATUS  Status;

  Status = CheckController ();
  if (EFI_ERROR (Status)) {
    return Status;
  }

  // This stack polls completions and does not manage automatic Hibern8. Stop
  // the inherited timer without changing its scale or the PHY clock source.
  MmioAnd32 (mUfsBase + UFS_HC_AHIT_OFFSET, ~KIRIN_UFS_AHIT_INTERVAL_MASK);
  MicroSecondDelay (1000);

  // Drain the previous owner's requests before replacing its descriptor bases.
  // Never clear its doorbells or reset HCE to force a takeover.
  Status = WaitRegister (UFS_HC_UTRLDBR_OFFSET, MAX_UINT32, 0);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = WaitRegister (UFS_HC_UTMRLDBR_OFFSET, MAX_UINT32, 0);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  MmioWrite32 (mUfsBase + UFS_HC_UTRLRSR_OFFSET, 0);
  MmioWrite32 (mUfsBase + UFS_HC_UTMRLRSR_OFFSET, 0);
  Status = WaitRegister (UFS_HC_UTRLRSR_OFFSET, UFS_HC_UTRLRSR, 0);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = WaitRegister (UFS_HC_UTMRLRSR_OFFSET, UFS_HC_UTMRLRSR, 0);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  MmioWrite32 (mUfsBase + UFS_HC_IE_OFFSET, 0);
  MmioWrite32 (mUfsBase + UFS_HC_UTRIACR_OFFSET, 0);
  MemoryFence ();
  mOwnsQueues = TRUE;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
ResumeLink (
  IN BOOLEAN  DevicePresent
  )
{
  EFI_STATUS  Status;
  UINT32      Fsm;
  UINT32      Value;
  UINTN       Index;
  STATIC CONST struct {
    UINT16    Attribute;
    UINT16    Selector;
  } OtherLanes[] = {
    { KIRIN_UFS_TX_FSM_STATE, 1 },
    { KIRIN_UFS_RX_FSM_STATE, 4 },
    { KIRIN_UFS_RX_FSM_STATE, 5 }
  };

  Status = DmeGet (KIRIN_UFS_TX_FSM_STATE, 0, &Fsm);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (Fsm != KIRIN_UFS_TX_FSM_HIBERN8) {
    if (!DevicePresent) {
      return EFI_NOT_FOUND;
    }

    // An enabled link cannot be reused with a disabled transmitter.
    return (Fsm == 0) ? EFI_NOT_READY : EFI_SUCCESS;
  }

  if (!DevicePresent) {
    // HCS.DP is not sufficient to recognize an inherited Hibern8 state on
    // yale. Try a wake before LINKSTARTUP if all four PHY lanes agree. Do not
    // decode the undocumented VS_DebugLinkStartup / VS_DebugStates values.
    for (Index = 0; Index < ARRAY_SIZE (OtherLanes); Index++) {
      Status = DmeGet (OtherLanes[Index].Attribute, OtherLanes[Index].Selector, &Fsm);
      if (EFI_ERROR (Status)) {
        return Status;
      }

      if (Fsm != KIRIN_UFS_TX_FSM_HIBERN8) {
        return EFI_NOT_FOUND;
      }
    }
  }

  DEBUG ((DEBUG_INFO, "Kirin UFS: trying inherited Hibern8 exit, device-present=%u\n", (UINT32)DevicePresent));
  Value  = 0;
  Status = UicCommand (UfsUicDmeHibernateExit, 0, &Value);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = WaitRegister (UFS_HC_IS_OFFSET, KIRIN_UFS_IS_UHXS, KIRIN_UFS_IS_UHXS);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  MmioWrite32 (mUfsBase + UFS_HC_IS_OFFSET, KIRIN_UFS_IS_UHXS);
  if ((MmioRead32 (mUfsBase + UFS_HC_STATUS_OFFSET) & KIRIN_UFS_HCS_UPMCRS_MASK) != KIRIN_UFS_HCS_PWR_LOCAL) {
    DumpState ();
    return EFI_DEVICE_ERROR;
  }

  return EFI_SUCCESS;
}

STATIC
BOOLEAN
InheritedFirmwareReady (
  IN UINT32  Sram
  )
{
  return (Sram != MAX_UINT32) &&
         (((Sram & (KIRIN_UFS_PHY_SRAM_READY | KIRIN_UFS_PHY_FW_LOADED)) ==
           (KIRIN_UFS_PHY_SRAM_READY | KIRIN_UFS_PHY_FW_LOADED)) ||
          ((Sram & KIRIN_UFS_PHY_SRAM_BYPASS) != 0));
}

STATIC
EFI_STATUS
ResetUniPro (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT32      Value;
  UINT32      Sram;

  if ((MmioRead32 (mUfsBase + UFS_HC_STATUS_OFFSET) & UFS_HC_HCS_DP) != 0) {
    return EFI_ALREADY_STARTED;
  }

  if ((MmioRead32 (mUfsBase + UFS_HC_UTRLDBR_OFFSET) != 0) ||
      (MmioRead32 (mUfsBase + UFS_HC_UTMRLDBR_OFFSET) != 0) ||
      ((MmioRead32 (mUfsBase + UFS_HC_UTRLRSR_OFFSET) & UFS_HC_UTRLRSR) != 0) ||
      ((MmioRead32 (mUfsBase + UFS_HC_UTMRLRSR_OFFSET) & UFS_HC_UTMRLRSR) != 0))
  {
    return EFI_NOT_READY;
  }

  Sram = MmioRead32 (mSysCtrlBase + KIRIN_UFS_PHY_SRAM_CTRL);
  if (!InheritedFirmwareReady (Sram)) {
    return EFI_NOT_READY;
  }

  Status = CheckController ();
  if (EFI_ERROR (Status)) {
    return Status;
  }

  // LINKSTARTUP has already failed with and without restored M-PHY settings.
  // Reset/re-enable UniPro through UIC, keeping HCE, device RESET_N, power,
  // clocks and PHY firmware SRAM untouched. Never use DME_ENDPOINT_RESET.
  DEBUG ((DEBUG_INFO, "Kirin UFS: UniPro recovery: DME_RESET -> DME_ENABLE; SRAM=%08x\n", Sram));
  Value  = 0;
  Status = UicCommand (UfsUicDmeReset, 0, &Value);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (MmioRead32 (mSysCtrlBase + KIRIN_UFS_PHY_SRAM_CTRL) != Sram) {
    DEBUG ((DEBUG_ERROR, "Kirin UFS: firmware handshake changed after DME_RESET\n"));
    return EFI_NOT_READY;
  }

  Status = CheckController ();
  if (EFI_ERROR (Status)) {
    return Status;
  }

  MicroSecondDelay (1000);
  Value  = 0;
  Status = UicCommand (UfsUicDmeEnable, 0, &Value);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (MmioRead32 (mSysCtrlBase + KIRIN_UFS_PHY_SRAM_CTRL) != Sram) {
    DEBUG ((DEBUG_ERROR, "Kirin UFS: firmware handshake changed after DME_ENABLE\n"));
    return EFI_NOT_READY;
  }

  return CheckController ();
}

STATIC
EFI_STATUS
ConfigureLink (
  IN BOOLEAN  BeforeStartup
  )
{
  STATIC CONST struct {
    UINT16    Attribute;
    UINT32    Value;
  } Before[] = {
    { KIRIN_UFS_PA_TX_LCC_ENABLE,    0 },
    { KIRIN_UFS_VS_TRAILING_CLOCKS,  0xF0 },
    { KIRIN_UFS_VS_SAVE_CONFIG_TIME, 3 },
    { KIRIN_UFS_PA_ADAPT_AFTER_LRST, 1 },
    { KIRIN_UFS_VS_MK2_SUPPORT,      0 }
  }, After[] = {
    { KIRIN_UFS_DL_AFC_CREDIT, 0 },
    { KIRIN_UFS_DL_OUT_ACK,    0 },
    { KIRIN_UFS_DL_TX_FC,      9 }
  };
  EFI_STATUS  Status;
  UINTN       Index;

  // UniPro settings from ufs-cancer.c, not the HiKey970 PHY tuning table.
  // Do not disable the M-PHY or touch its CR port / SRAM firmware interface.
  for (Index = 0; Index < (BeforeStartup ? ARRAY_SIZE (Before) : ARRAY_SIZE (After)); Index++) {
    Status = DmeSet (
               BeforeStartup ? Before[Index].Attribute : After[Index].Attribute,
               BeforeStartup ? Before[Index].Value : After[Index].Value
               );
    if (EFI_ERROR (Status)) {
      return Status;
    }
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
RestorePhyAttributes (
  VOID
  )
{
  STATIC CONST struct {
    UINT16    Attribute;
    UINT16    Selector;
    UINT32    Value;
  } Attributes[] = {
    { 0x8132, 0, 0x80 }, // CBREFCLKCTRL2: reference clock present at calibration.
    { KIRIN_UFS_VS_MPHY_CFG_UPDATE, 0, 1 },
    { 0x156A, 0, 2 },    // PA_HSSeries: rate B, as specified by yale's FDT.
    { 0x8114, 0, 1 },    // CBRATESEL.
    { KIRIN_UFS_VS_MPHY_CFG_UPDATE, 0, 1 },
    { 0x8009, 4, 1 },    // RXSQCONTROL, both receive lanes.
    { 0x8009, 5, 1 },
    { KIRIN_UFS_VS_MPHY_CFG_UPDATE, 0, 1 },
    { KIRIN_UFS_MPHY_CAP_WRITE, 0, 1 },
    { KIRIN_UFS_VS_MPHY_CFG_UPDATE, 0, 1 },
    { 0x008C, 4, 0x0F }, // RX_HS_G1_PREPARE_LENGTH_CAPABILITY.
    { 0x008C, 5, 0x0F },
    { KIRIN_UFS_VS_MPHY_CFG_UPDATE, 0, 1 },
    { 0x0092, 4, 0x0A }, // RX_HIBERN8TIME_CAPABILITY.
    { 0x0092, 5, 0x0A },
    { 0x008F, 4, 0x0A }, // RX_MIN_ACTIVATETIME_CAPABILITY.
    { 0x008F, 5, 0x0A },
    { 0x0095, 4, 0x4F }, // RX_HS_G3_SYNC_LENGTH_CAPABILITY.
    { 0x0095, 5, 0x4F },
    { 0x0094, 4, 0x4F }, // RX_HS_G2_SYNC_LENGTH_CAPABILITY.
    { 0x0094, 5, 0x4F },
    { 0x008B, 4, 0x4F }, // RX_HS_G1_SYNC_LENGTH_CAPABILITY.
    { 0x008B, 5, 0x4F },
    { 0x000F, 0, 5 },    // TX_HIBERN8TIME_CAPABILITY, both transmit lanes.
    { 0x000F, 1, 5 },
    { KIRIN_UFS_VS_MPHY_CFG_UPDATE, 0, 1 },
    { 0x0037, 0, 1 },    // Kirin 980's default 3.5 dB TX equalizer.
    { 0x0037, 1, 1 }
  };
  EFI_STATUS  Status;
  EFI_STATUS  CleanupStatus;
  UINT32      Sram;
  UINT32      Tx0;
  UINT32      Tx1;
  UINTN       Index;

  Sram = MmioRead32 (mSysCtrlBase + KIRIN_UFS_PHY_SRAM_CTRL);
  if (!InheritedFirmwareReady (Sram)) {
    DEBUG ((DEBUG_ERROR, "Kirin UFS: PHY recovery requires inherited firmware, SRAM=%08x\n", Sram));
    return EFI_NOT_READY;
  }

  if ((MmioRead32 (mUfsBase + UFS_HC_STATUS_OFFSET) & UFS_HC_HCS_DP) != 0) {
    return EFI_ALREADY_STARTED;
  }

  DEBUG ((DEBUG_INFO, "Kirin UFS: restoring Kirin 980 PHY attributes; retaining firmware SRAM=%08x\n", Sram));
  // The kernel bypasses internal gates during pre-link setup. No clock source,
  // power, reset or SRAM control is changed; restore normal gating after linkup.
  MmioOr32 (mSysCtrlBase + KIRIN_UFS_CLOCK_GATE_BYPASS, KIRIN_UFS_CLOCK_GATE_MASK);
  MmioOr32 (mSysCtrlBase + KIRIN_UFS_SYSCTRL, KIRIN_UFS_SYSCTRL_BYPASS_MASK);

  Status = DmeSet (KIRIN_UFS_VS_MPHY_DISABLE, 1);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  // Restore the DME-visible pre-link settings from ufs-cancer.c. Firmware
  // load-done does not guarantee these survived a bootloader link shutdown.
  // Keep analog calibration, CR-port registers and PHY SRAM unchanged.
  for (Index = 0; Index < ARRAY_SIZE (Attributes); Index++) {
    Status = DmeSetSelector (Attributes[Index].Attribute, Attributes[Index].Selector, Attributes[Index].Value);
    if (EFI_ERROR (Status)) {
      break;
    }
  }

  if (Status == EFI_TIMEOUT) {
    return Status;
  }

  CleanupStatus = DmeSet (KIRIN_UFS_MPHY_CAP_WRITE, 0);
  if (EFI_ERROR (CleanupStatus)) {
    if (CleanupStatus == EFI_TIMEOUT) {
      return CleanupStatus;
    }

    if (!EFI_ERROR (Status)) {
      Status = CleanupStatus;
    }
  }

  CleanupStatus = DmeSet (KIRIN_UFS_VS_MPHY_CFG_UPDATE, 1);
  if (EFI_ERROR (CleanupStatus)) {
    if (CleanupStatus == EFI_TIMEOUT) {
      return CleanupStatus;
    }

    if (!EFI_ERROR (Status)) {
      Status = CleanupStatus;
    }
  }

  CleanupStatus = DmeSet (KIRIN_UFS_VS_MPHY_DISABLE, 0);
  if (EFI_ERROR (CleanupStatus)) {
    return CleanupStatus;
  }

  if (EFI_ERROR (Status)) {
    return Status;
  }

  // ufs-cancer.c requires both transmitters in Hibern8 before LINKSTARTUP.
  // Each DME command has its own timeout; never continue after a timed-out one.
  for (Index = 0; Index < 100; Index++) {
    Status = DmeGet (KIRIN_UFS_TX_FSM_STATE, 0, &Tx0);
    if (EFI_ERROR (Status)) {
      return Status;
    }

    Status = DmeGet (KIRIN_UFS_TX_FSM_STATE, 1, &Tx1);
    if (EFI_ERROR (Status)) {
      return Status;
    }

    if ((Tx0 == KIRIN_UFS_TX_FSM_HIBERN8) && (Tx1 == KIRIN_UFS_TX_FSM_HIBERN8)) {
      return EFI_SUCCESS;
    }

    MicroSecondDelay (1000);
  }

  DEBUG ((DEBUG_ERROR, "Kirin UFS: PHY did not reach Hibern8, TX0=%x TX1=%x\n", Tx0, Tx1));
  return EFI_NOT_READY;
}

STATIC
EFI_STATUS
TryLinkStartup (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT32      Value;
  UINTN       Retry;

  Status = ConfigureLink (TRUE);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  for (Retry = 0; Retry < KIRIN_UFS_LINK_RETRIES; Retry++) {
    DEBUG ((DEBUG_INFO, "Kirin UFS: link startup attempt %u\n", (UINT32)Retry + 1));
    Value  = 0;
    Status = UicCommand (UfsUicDmeLinkStartup, 0, &Value);
    if (Status == EFI_TIMEOUT) {
      return Status;
    }

    if (!EFI_ERROR (Status)) {
      Status = WaitRegister (UFS_HC_STATUS_OFFSET, UFS_HC_HCS_DP, UFS_HC_HCS_DP);
      if (!EFI_ERROR (Status)) {
        return EFI_SUCCESS;
      }
    }

    // Kirin's kernel waits for the line-reset/startup indication between
    // completed failures. Also allow a peer time to settle before retrying.
    MicroSecondDelay (50000);
  }

  // A timeout here means the last command completed but DP never appeared.
  // Use NOT_FOUND to distinguish it from an in-flight UIC command timeout.
  return (Status == EFI_TIMEOUT) ? EFI_NOT_FOUND : Status;
}

STATIC
EFI_STATUS
StartLink (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT32      Value;

  if ((MmioRead32 (mUfsBase + UFS_HC_STATUS_OFFSET) & UFS_HC_HCS_DP) != 0) {
    DEBUG ((DEBUG_INFO, "Kirin UFS: reusing existing link\n"));
    Status = ResumeLink (TRUE);
    if (EFI_ERROR (Status)) {
      return Status;
    }

    return WaitRegister (UFS_HC_STATUS_OFFSET, UFS_HC_HCS_DP, UFS_HC_HCS_DP);
  }

  Status = ResumeLink (FALSE);
  if (Status == EFI_TIMEOUT) {
    return Status;
  }

  if (!EFI_ERROR (Status)) {
    Status = WaitRegister (UFS_HC_STATUS_OFFSET, UFS_HC_HCS_DP, UFS_HC_HCS_DP);
    if (!EFI_ERROR (Status)) {
      DEBUG ((DEBUG_INFO, "Kirin UFS: reused inherited link after Hibern8 exit\n"));
      return EFI_SUCCESS;
    }
  }

  Status = DmeGet (KIRIN_UFS_VS_MPHY_DISABLE, 0, &Value);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (Value != 0) {
    // Some bootloaders leave the configured PHY disabled. Release it only
    // when their SRAM handshake says firmware is loaded (or ROM is selected).
    if ((MmioRead32 (mSysCtrlBase + KIRIN_UFS_PHY_SRAM_CTRL) &
         (KIRIN_UFS_PHY_FW_LOADED | KIRIN_UFS_PHY_SRAM_BYPASS)) == 0)
    {
      DEBUG ((DEBUG_ERROR, "Kirin UFS: disabled PHY has no inherited firmware\n"));
      DumpState ();
      return EFI_NOT_READY;
    }

    Status = DmeSet (KIRIN_UFS_VS_MPHY_DISABLE, 0);
    if (EFI_ERROR (Status)) {
      return Status;
    }
  }

  Status = TryLinkStartup ();
  if (Status == EFI_TIMEOUT) {
    // No diagnostic UIC commands or recovery after an in-flight timeout.
    return Status;
  }

  if (EFI_ERROR (Status)) {
    Status = DumpLinkState ("direct startup");
    if (Status == EFI_TIMEOUT) {
      return Status;
    }

    Status = RestorePhyAttributes ();
    if (EFI_ERROR (Status)) {
      return Status;
    }

    Status = TryLinkStartup ();
    if (EFI_ERROR (Status) && (Status != EFI_TIMEOUT)) {
      Status = DumpLinkState ("PHY attribute recovery");
      if (Status == EFI_TIMEOUT) {
        return Status;
      }

      Status = ResetUniPro ();
      if (EFI_ERROR (Status)) {
        return Status;
      }

      Status = RestorePhyAttributes ();
      if (EFI_ERROR (Status)) {
        return Status;
      }

      Status = TryLinkStartup ();
    }
  }

  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Kirin UFS: link startup failed; preserving PHY firmware\n"));
    DumpState ();
    if (Status != EFI_TIMEOUT) {
      DumpLinkState ("UniPro recovery");
    }
    return Status;
  }

  Status = ConfigureLink (FALSE);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  // yale's FDT specifies broken-clk-gate-bypass. Match the Kirin 980 kernel's
  // post-link handling, and keep automatic low-power transitions disabled.
  MmioAnd32 (mSysCtrlBase + KIRIN_UFS_CLOCK_GATE_BYPASS, ~KIRIN_UFS_CLOCK_GATE_MASK);
  MmioAnd32 (mSysCtrlBase + KIRIN_UFS_SYSCTRL, ~KIRIN_UFS_SYSCTRL_BYPASS_MASK);
  MmioAnd32 (mUfsBase + KIRIN_UFS_OCPTHRTL, ~KIRIN_UFS_LP_POWER_GATING);
  DEBUG ((DEBUG_INFO, "Kirin UFS: link established with inherited PHY firmware\n"));
  return EFI_SUCCESS;
}

EFI_STATUS
KirinUfsPlatformInit (
  VOID
  )
{
  EFI_STATUS Status;
  UINT32 Capabilities;
  UINT32 Version;

  mUfsBase = (UINTN)FixedPcdGet64 (PcdUfsHcBaseAddress);
  mSysCtrlBase = (UINTN)FixedPcdGet64 (PcdUfsSysCtrlBaseAddress);
  if ((mUfsBase == 0) || (mSysCtrlBase == 0) ||
      (mUfsBase > MAX_UINTN - KIRIN_UFS_MMIO_SIZE) ||
      (mSysCtrlBase > MAX_UINTN - EFI_PAGE_SIZE) ||
      ((mUfsBase & (EFI_PAGE_SIZE - 1)) != 0) ||
      ((mSysCtrlBase & (EFI_PAGE_SIZE - 1)) != 0))
  {
    return EFI_UNSUPPORTED;
  }

  Capabilities = MmioRead32 (mUfsBase + UFS_HC_CAP_OFFSET);
  Version = MmioRead32 (mUfsBase + UFS_HC_VER_OFFSET);
  if ((Capabilities == 0) || (Capabilities == MAX_UINT32) ||
      (Capabilities != MmioRead32 (mUfsBase + UFS_HC_CAP_OFFSET)) ||
      (Version != 0x210) || (Version != MmioRead32 (mUfsBase + UFS_HC_VER_OFFSET)))
  {
    return EFI_UNSUPPORTED;
  }

  Status = PrepareController ();
  if (!EFI_ERROR (Status)) {
    Status = StartLink ();
  }

  return Status;
}

EFI_STATUS
KirinUfsPlatformStop (
  VOID
  )
{
  EFI_STATUS Status;

  if (!mOwnsQueues) {
    return EFI_SUCCESS;
  }

  MmioWrite32 (mUfsBase + UFS_HC_IE_OFFSET, 0);
  MmioAnd32 (mUfsBase + UFS_HC_AHIT_OFFSET, ~KIRIN_UFS_AHIT_INTERVAL_MASK);
  MmioWrite32 (mUfsBase + UFS_HC_UTRLRSR_OFFSET, 0);
  MmioWrite32 (mUfsBase + UFS_HC_UTMRLRSR_OFFSET, 0);
  MemoryFence ();
  Status = WaitRegister (UFS_HC_UTRLRSR_OFFSET, UFS_HC_UTRLRSR, 0);
  if (!EFI_ERROR (Status)) {
    Status = WaitRegister (UFS_HC_UTMRLRSR_OFFSET, UFS_HC_UTMRLRSR, 0);
  }

  if (!EFI_ERROR (Status)) {
    Status = WaitRegister (UFS_HC_UTRLDBR_OFFSET, MAX_UINT32, 0);
  }

  if (!EFI_ERROR (Status)) {
    Status = WaitRegister (UFS_HC_UTMRLDBR_OFFSET, MAX_UINT32, 0);
  }

  return Status;
}
