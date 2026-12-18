/** @file
  Exercise the actual driver against a simulated Kirin UFS register bank.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#undef NULL
#include "../KirinUfsPlatform.c"

#define HC_BASE  0xFF3C0000U
#define SC_BASE  0xFF3E0000U
#define REG(o)   mRegisters[(o) / sizeof (UINT32)]

STATIC UINT32  mRegisters[KIRIN_UFS_MMIO_SIZE / sizeof (UINT32)];
STATIC UINT32  mSysRegisters[EFI_PAGE_SIZE / sizeof (UINT32)];
STATIC UINT32  mAttributes[0x10000][6];
STATIC UINTN   mWrites;
STATIC UINTN   mDelay;
STATIC UINTN   mStartupCommands;
STATIC UINTN   mH8Commands;
STATIC UINTN   mDmeSets;
STATIC UINTN   mPhyRestores;
STATIC UINTN   mUniProResets;
STATIC UINTN   mUniProEnables;
STATIC UINTN   mStartupFailures;
STATIC BOOLEAN mMissingDevice;
STATIC BOOLEAN mUicTimeout;
STATIC BOOLEAN mStartupTimeout;
STATIC BOOLEAN mMissingH8Completion;
STATIC BOOLEAN mBadH8PowerStatus;
STATIC BOOLEAN mNeedsPhyRestore;
STATIC BOOLEAN mPhyStuck;
STATIC UINT16  mFailedPhyAttribute;
STATIC BOOLEAN mPhyAttributeTimeout;
STATIC BOOLEAN mDiagnosticTimeout;
STATIC BOOLEAN mWakeSetsDevicePresent;
STATIC BOOLEAN mWakeRejected;
STATIC BOOLEAN mNeedsUniProReset;
STATIC BOOLEAN mEnableRejected;
STATIC BOOLEAN mResetChangesSram;
STATIC BOOLEAN mEnableChangesSram;
STATIC UINT32  mTimeoutOpcode;
STATIC UINTN   mCommandsAfterTimeout;
STATIC BOOLEAN mCommandTimedOut;


STATIC VOID *RegisterAddress (UINTN Address, UINTN Size)
{
  if ((Address >= HC_BASE) && (Address - HC_BASE <= sizeof (mRegisters) - Size)) {
    return (UINT8 *)mRegisters + Address - HC_BASE;
  }

  assert ((Address >= SC_BASE) && (Address - SC_BASE <= sizeof (mSysRegisters) - Size));
  return (UINT8 *)mSysRegisters + Address - SC_BASE;
}

UINT8 EFIAPI MmioRead8 (UINTN Address) { return *(UINT8 *)RegisterAddress (Address, 1); }
UINT16 EFIAPI MmioRead16 (UINTN Address) { return *(UINT16 *)RegisterAddress (Address, 2); }
UINT32 EFIAPI MmioRead32 (UINTN Address) { return *(UINT32 *)RegisterAddress (Address, 4); }
UINT64 EFIAPI MmioRead64 (UINTN Address) { UINT64 Value; memcpy (&Value, RegisterAddress (Address, 8), 8); return Value; }

UINT8 EFIAPI MmioWrite8 (UINTN Address, UINT8 Value) { mWrites++; *(UINT8 *)RegisterAddress (Address, 1) = Value; return Value; }
UINT16 EFIAPI MmioWrite16 (UINTN Address, UINT16 Value) { mWrites++; *(UINT16 *)RegisterAddress (Address, 2) = Value; return Value; }
UINT64 EFIAPI MmioWrite64 (UINTN Address, UINT64 Value) { mWrites++; memcpy (RegisterAddress (Address, 8), &Value, 8); return Value; }

UINT32 EFIAPI MmioWrite32 (UINTN Address, UINT32 Value)
{
  UINTN   Offset;
  UINT16  Attribute;
  UINT16  Selector;

  mWrites++;
  // Any HCE write, reset, SRAM or CR-port programming is a test failure.
  assert (Address != HC_BASE + UFS_HC_ENABLE_OFFSET);
  if (Address >= SC_BASE) {
    assert ((Address == SC_BASE + KIRIN_UFS_CLOCK_GATE_BYPASS) ||
            (Address == SC_BASE + KIRIN_UFS_SYSCTRL));
  }

  Offset = Address - HC_BASE;
  if (Offset == UFS_HC_IS_OFFSET) {
    REG (Offset) &= ~Value; // IS is write-one-to-clear.
    return Value;
  }

  *(UINT32 *)RegisterAddress (Address, 4) = Value;
  if (Offset != UFS_HC_UIC_CMD_OFFSET) {
    return Value;
  }

  Attribute = (UINT16)(REG (UFS_HC_UCMD_ARG1_OFFSET) >> 16);
  Selector  = (UINT16)REG (UFS_HC_UCMD_ARG1_OFFSET);
  assert (Selector < 6);
  if (mCommandTimedOut) {
    mCommandsAfterTimeout++;
  }

  if (Value == UfsUicDmeLinkStartup) {
    mStartupCommands++;
  }

  if (mUicTimeout || ((Value == UfsUicDmeLinkStartup) && mStartupTimeout) || (Value == mTimeoutOpcode)) {
    mCommandTimedOut = TRUE;
    return Value;
  }

  if ((Value == UfsUicDmeSet) && (Attribute == mFailedPhyAttribute) && mPhyAttributeTimeout) {
    mCommandTimedOut = TRUE;
    return Value;
  }

  if ((Value == UfsUicDmeGet) && (Attribute == KIRIN_UFS_VS_POWER_STATE) && mDiagnosticTimeout) {
    mCommandTimedOut = TRUE;
    return Value;
  }

  REG (UFS_HC_UCMD_ARG2_OFFSET) = 0;
  switch (Value) {
    case UfsUicDmeGet:
      REG (UFS_HC_UCMD_ARG3_OFFSET) = mAttributes[Attribute][Selector];
      break;
    case UfsUicDmeSet:
      assert ((Attribute < 0x8116) || (Attribute > 0x811F));
      mDmeSets++;
      if (Attribute == mFailedPhyAttribute) {
        REG (UFS_HC_UCMD_ARG2_OFFSET) = 1;
        break;
      }

      if ((Attribute == KIRIN_UFS_VS_MPHY_DISABLE) && (REG (UFS_HC_UCMD_ARG3_OFFSET) == 1)) {
        // The fallback must only run after ordinary link reuse failed.
        assert (mStartupCommands == (mUniProResets != 0 ? 2 : 1) * KIRIN_UFS_LINK_RETRIES);
        assert ((REG (UFS_HC_STATUS_OFFSET) & UFS_HC_HCS_DP) == 0);
        mPhyRestores++;
      }

      if ((Attribute == KIRIN_UFS_VS_MPHY_DISABLE) &&
          (REG (UFS_HC_UCMD_ARG3_OFFSET) == 0) && (mPhyRestores != 0) && !mPhyStuck)
      {
        mAttributes[KIRIN_UFS_TX_FSM_STATE][0] = KIRIN_UFS_TX_FSM_HIBERN8;
        mAttributes[KIRIN_UFS_TX_FSM_STATE][1] = KIRIN_UFS_TX_FSM_HIBERN8;
      }

      mAttributes[Attribute][Selector] = REG (UFS_HC_UCMD_ARG3_OFFSET);
      break;
    case UfsUicDmeLinkStartup:
      if ((mStartupCommands <= mStartupFailures) || (mNeedsPhyRestore && (mPhyRestores == 0)) ||
          (mNeedsUniProReset && ((mUniProResets == 0) || (mUniProEnables == 0))))
      {
        REG (UFS_HC_UCMD_ARG2_OFFSET) = 1;
      } else if (!mMissingDevice) {
        REG (UFS_HC_STATUS_OFFSET) |= UFS_HC_HCS_DP;
      }

      REG (UFS_HC_IS_OFFSET) |= UFS_HC_IS_ULSS;
      break;
    case UfsUicDmeHibernateExit:
      mH8Commands++;
      if (mWakeRejected) {
        REG (UFS_HC_UCMD_ARG2_OFFSET) = 1;
        break;
      }

      if (!mMissingH8Completion) {
        REG (UFS_HC_IS_OFFSET) |= KIRIN_UFS_IS_UHXS;
      }

      if (mBadH8PowerStatus) {
        REG (UFS_HC_STATUS_OFFSET) &= ~KIRIN_UFS_HCS_UPMCRS_MASK;
      }

      mAttributes[KIRIN_UFS_TX_FSM_STATE][0] = 3;
      mAttributes[KIRIN_UFS_TX_FSM_STATE][1] = 3;
      if (mWakeSetsDevicePresent) {
        REG (UFS_HC_STATUS_OFFSET) |= UFS_HC_HCS_DP;
      }

      break;
    case UfsUicDmeReset:
      assert (mStartupCommands == 2 * KIRIN_UFS_LINK_RETRIES);
      assert (REG (UFS_HC_UCMD_ARG1_OFFSET) == 0);
      mUniProResets++;
      memset (mAttributes, 0, sizeof (mAttributes));
      // DME_RESET has no normal ARG2 result: stale bits must be ignored.
      REG (UFS_HC_UCMD_ARG2_OFFSET) = 0xFF;
      if (mResetChangesSram) {
        mSysRegisters[KIRIN_UFS_PHY_SRAM_CTRL / 4] ^= KIRIN_UFS_PHY_FW_LOADED;
      }

      break;
    case UfsUicDmeEnable:
      assert (mUniProResets == 1);
      mUniProEnables++;
      if (mEnableRejected) {
        REG (UFS_HC_UCMD_ARG2_OFFSET) = 1;
      }

      if (mEnableChangesSram) {
        mSysRegisters[KIRIN_UFS_PHY_SRAM_CTRL / 4] ^= KIRIN_UFS_PHY_FW_LOADED;
      }

      break;
    default:
      assert (0 && "unexpected UIC command");
  }

  REG (UFS_HC_IS_OFFSET) |= UFS_HC_IS_UCCS;
  return Value;
}

UINT32 EFIAPI MmioAnd32 (UINTN Address, UINT32 AndData) { return MmioWrite32 (Address, MmioRead32 (Address) & AndData); }
UINT32 EFIAPI MmioOr32 (UINTN Address, UINT32 OrData) { return MmioWrite32 (Address, MmioRead32 (Address) | OrData); }
VOID EFIAPI MemoryFence (VOID) {}
BOOLEAN EFIAPI DebugCodeEnabled (VOID) { return TRUE; }
UINTN EFIAPI MicroSecondDelay (UINTN Delay) { mDelay += Delay; return Delay; }
VOID *EFIAPI CopyMem (VOID *To, CONST VOID *From, UINTN Length) { return memmove (To, From, Length); }

STATIC VOID Reset (VOID)
{
  memset (mRegisters, 0, sizeof (mRegisters));
  memset (mSysRegisters, 0, sizeof (mSysRegisters));
  memset (mAttributes, 0, sizeof (mAttributes));
  mUfsBase = HC_BASE;
  mSysCtrlBase = SC_BASE;
  mOwnsQueues = FALSE;
  mWrites = mDelay = mStartupCommands = mH8Commands = mDmeSets = mStartupFailures = 0;
  mPhyRestores = mCommandsAfterTimeout = 0;
  mUniProResets = mUniProEnables = 0;
  mWakeSetsDevicePresent = mWakeRejected = mNeedsUniProReset = mEnableRejected = FALSE;
  mResetChangesSram = mEnableChangesSram = FALSE;
  mTimeoutOpcode = 0;
  mNeedsPhyRestore = mPhyStuck = mPhyAttributeTimeout = mDiagnosticTimeout = mCommandTimedOut = FALSE;
  mFailedPhyAttribute = 0;
  mMissingDevice = mUicTimeout = mStartupTimeout = mMissingH8Completion = FALSE;
  mBadH8PowerStatus = FALSE;
  REG (UFS_HC_CAP_OFFSET) = 0x0187071F;
  REG (UFS_HC_VER_OFFSET) = 0x00000210;
  REG (UFS_HC_ENABLE_OFFSET) = 1;
  REG (UFS_HC_STATUS_OFFSET) = 0x108; // The real yale probe state: DP=0.
  mSysRegisters[KIRIN_UFS_PHY_SRAM_CTRL / 4] = BIT26 | KIRIN_UFS_PHY_FW_LOADED;
  mAttributes[KIRIN_UFS_TX_FSM_STATE][0] = 3;
  mAttributes[KIRIN_UFS_TX_FSM_STATE][1] = 3;
}

STATIC VOID TestProbeState (VOID)
{
  Reset ();
  assert (CheckController () == EFI_SUCCESS);
  assert (mWrites == 0);
  REG (UFS_HC_AHIT_OFFSET) = 0xC55;
  REG (UFS_HC_UTRLRSR_OFFSET) = REG (UFS_HC_UTMRLRSR_OFFSET) = 1;
  assert (PrepareController () == EFI_SUCCESS);
  assert (mOwnsQueues);
  assert (REG (UFS_HC_AHIT_OFFSET) == 0xC00);
  assert ((REG (UFS_HC_UTRLRSR_OFFSET) | REG (UFS_HC_UTMRLRSR_OFFSET)) == 0);
  assert (CheckController () == EFI_SUCCESS);
  assert (StartLink () == EFI_SUCCESS);
  assert ((mStartupCommands == 1) && (mH8Commands == 0));
  assert (mPhyRestores == 0);
  assert (mAttributes[KIRIN_UFS_PA_ADAPT_AFTER_LRST][0] == 1);
  assert (mAttributes[KIRIN_UFS_DL_TX_FC][0] == 9);
  assert (WaitRegister (UFS_HC_STATUS_OFFSET, UFS_HC_HCS_DP, UFS_HC_HCS_DP) == EFI_SUCCESS);
  REG (UFS_HC_UTRLRSR_OFFSET) = REG (UFS_HC_UTMRLRSR_OFFSET) = 1;
  assert (KirinUfsPlatformStop () == EFI_SUCCESS);
  assert ((REG (UFS_HC_UTRLRSR_OFFSET) | REG (UFS_HC_UTMRLRSR_OFFSET)) == 0);
  assert (REG (UFS_HC_ENABLE_OFFSET) == 1);
}

STATIC VOID TestInheritedLink (VOID)
{
  Reset ();
  REG (UFS_HC_STATUS_OFFSET) |= UFS_HC_HCS_DP;
  assert (StartLink () == EFI_SUCCESS);
  assert ((mStartupCommands | mH8Commands | mDmeSets) == 0);
  mAttributes[KIRIN_UFS_TX_FSM_STATE][0] = KIRIN_UFS_TX_FSM_HIBERN8;
  assert (StartLink () == EFI_SUCCESS);
  assert ((mStartupCommands == 0) && (mH8Commands == 1) && (mDmeSets == 0));
  mAttributes[KIRIN_UFS_TX_FSM_STATE][0] = 0;
  assert (StartLink () == EFI_NOT_READY);
  Reset ();
  REG (UFS_HC_STATUS_OFFSET) |= UFS_HC_HCS_DP;
  mAttributes[KIRIN_UFS_TX_FSM_STATE][0] = KIRIN_UFS_TX_FSM_HIBERN8;
  mMissingH8Completion = TRUE;
  assert (StartLink () == EFI_TIMEOUT);
  assert (mDelay == KIRIN_UFS_TIMEOUT_US);
  Reset ();
  REG (UFS_HC_STATUS_OFFSET) |= UFS_HC_HCS_DP;
  mAttributes[KIRIN_UFS_TX_FSM_STATE][0] = KIRIN_UFS_TX_FSM_HIBERN8;
  mBadH8PowerStatus = TRUE;
  assert (StartLink () == EFI_DEVICE_ERROR);
}

STATIC VOID TestFailuresAndRetries (VOID)
{
  Reset ();
  REG (UFS_HC_ENABLE_OFFSET) = 0;
  assert (KirinUfsPlatformInit () == EFI_NOT_READY);
  assert (mWrites == 0);
  assert (KirinUfsPlatformStop () == EFI_SUCCESS);
  assert (mWrites == 0);
  Reset ();
  REG (UFS_HC_VER_OFFSET) = MAX_UINT32;
  assert (KirinUfsPlatformInit () == EFI_UNSUPPORTED);
  assert (mWrites == 0);
  Reset ();
  REG (UFS_HC_STATUS_OFFSET) &= ~UFS_HC_HCS_UCRDY;
  assert (PrepareController () == EFI_TIMEOUT);
  assert ((mDelay == KIRIN_UFS_TIMEOUT_US) && (mWrites == 0));
  Reset ();
  REG (UFS_HC_UTRLDBR_OFFSET) = 1;
  REG (UFS_HC_UTRLRSR_OFFSET) = 1;
  assert (PrepareController () == EFI_TIMEOUT);
  assert (!mOwnsQueues && (REG (UFS_HC_UTRLDBR_OFFSET) == 1) && (REG (UFS_HC_UTRLRSR_OFFSET) == 1));
  Reset ();
  mStartupFailures = 2;
  assert (StartLink () == EFI_SUCCESS);
  assert (mStartupCommands == 3);
  Reset ();
  mMissingDevice = TRUE;
  assert (StartLink () == EFI_NOT_FOUND);
  assert (mStartupCommands == 3 * KIRIN_UFS_LINK_RETRIES);
  Reset ();
  mStartupTimeout = TRUE;
  assert (StartLink () == EFI_TIMEOUT);
  assert (mStartupCommands == 1); // No overlapping retry after a timeout.
  assert ((mPhyRestores | mCommandsAfterTimeout) == 0);
  Reset ();
  mAttributes[KIRIN_UFS_VS_MPHY_DISABLE][0] = 1;
  mSysRegisters[KIRIN_UFS_PHY_SRAM_CTRL / 4] = 0;
  assert (StartLink () == EFI_NOT_READY);
  assert ((mStartupCommands | mDmeSets) == 0);
  mSysRegisters[KIRIN_UFS_PHY_SRAM_CTRL / 4] = KIRIN_UFS_PHY_FW_LOADED;
  assert (StartLink () == EFI_SUCCESS);
  assert (mAttributes[KIRIN_UFS_VS_MPHY_DISABLE][0] == 0);
}

STATIC VOID TestPhyRecovery (VOID)
{
  UINT32  Sram;

  Reset ();
  mNeedsPhyRestore = TRUE;
  Sram = mSysRegisters[KIRIN_UFS_PHY_SRAM_CTRL / 4] = 0x0C005858;
  assert (StartLink () == EFI_SUCCESS);
  assert ((mStartupCommands == KIRIN_UFS_LINK_RETRIES + 1) && (mPhyRestores == 1));
  assert (mSysRegisters[KIRIN_UFS_PHY_SRAM_CTRL / 4] == Sram);
  assert (REG (UFS_HC_ENABLE_OFFSET) == 1);
  assert (mAttributes[KIRIN_UFS_MPHY_CAP_WRITE][0] == 0);
  assert (mAttributes[KIRIN_UFS_VS_MPHY_DISABLE][0] == 0);
  assert ((mAttributes[0x008C][4] == 0xF) && (mAttributes[0x008C][5] == 0xF));
  assert ((mAttributes[0x0095][4] == 0x4F) && (mAttributes[0x0095][5] == 0x4F));
  assert ((mAttributes[0x000F][0] == 5) && (mAttributes[0x000F][1] == 5));
  assert ((mAttributes[0x0037][0] == 1) && (mAttributes[0x0037][1] == 1));
  assert ((mSysRegisters[KIRIN_UFS_CLOCK_GATE_BYPASS / 4] & KIRIN_UFS_CLOCK_GATE_MASK) == 0);
  assert ((mSysRegisters[KIRIN_UFS_SYSCTRL / 4] & KIRIN_UFS_SYSCTRL_BYPASS_MASK) == 0);
  assert (mCommandsAfterTimeout == 0);

  Reset ();
  mNeedsPhyRestore = TRUE;
  mSysRegisters[KIRIN_UFS_PHY_SRAM_CTRL / 4] = 0;
  assert (StartLink () == EFI_NOT_READY);
  assert ((mPhyRestores == 0) && (mStartupCommands == KIRIN_UFS_LINK_RETRIES));
  mSysRegisters[KIRIN_UFS_PHY_SRAM_CTRL / 4] = KIRIN_UFS_PHY_FW_LOADED;
  assert (StartLink () == EFI_NOT_READY); // Load-done alone cannot satisfy recovery.
  assert (mPhyRestores == 0);

  Reset ();
  mNeedsPhyRestore = TRUE;
  mPhyStuck = TRUE;
  mAttributes[KIRIN_UFS_TX_FSM_STATE][0] = KIRIN_UFS_TX_FSM_HIBERN8;
  mAttributes[KIRIN_UFS_TX_FSM_STATE][1] = 0; // One unready lane must block startup.
  assert (StartLink () == EFI_NOT_READY);
  assert ((mPhyRestores == 1) && (mStartupCommands == KIRIN_UFS_LINK_RETRIES));

  Reset ();
  mNeedsPhyRestore = TRUE;
  mFailedPhyAttribute = 0x008C;
  assert (StartLink () == EFI_DEVICE_ERROR);
  assert (mAttributes[KIRIN_UFS_VS_MPHY_DISABLE][0] == 0);
  assert (mAttributes[KIRIN_UFS_MPHY_CAP_WRITE][0] == 0);
  assert (mStartupCommands == KIRIN_UFS_LINK_RETRIES);

  Reset ();
  mNeedsPhyRestore = TRUE;
  mFailedPhyAttribute = 0x008C;
  mPhyAttributeTimeout = TRUE;
  assert (StartLink () == EFI_TIMEOUT);
  assert (mCommandsAfterTimeout == 0);
  assert (mStartupCommands == KIRIN_UFS_LINK_RETRIES);

  Reset ();
  mNeedsPhyRestore = TRUE;
  mDiagnosticTimeout = TRUE;
  assert (StartLink () == EFI_TIMEOUT);
  assert ((mPhyRestores | mCommandsAfterTimeout) == 0);
}

STATIC VOID SetReportedHibern8State (VOID)
{
  // User's yale dump: HCS has no DP, all PHY lanes are in Hibern8.
  mAttributes[KIRIN_UFS_TX_FSM_STATE][0] = 1;
  mAttributes[KIRIN_UFS_TX_FSM_STATE][1] = 1;
  mAttributes[KIRIN_UFS_RX_FSM_STATE][4] = 1;
  mAttributes[KIRIN_UFS_RX_FSM_STATE][5] = 1;
  mAttributes[KIRIN_UFS_VS_POWER_STATE][0] = 3;
  mAttributes[KIRIN_UFS_VS_L2_STATUS][0] = 0;
  mAttributes[KIRIN_UFS_VS_DEBUG_STARTUP][0] = 0x3B;
  mAttributes[KIRIN_UFS_VS_DEBUG_STATES][0] = 0x04060000;
  mSysRegisters[KIRIN_UFS_PHY_SRAM_CTRL / 4] = 0x0C005858;
  mSysRegisters[0x10 / 4] = 0x01000226;
  mSysRegisters[0x60 / 4] = 1;
  mSysRegisters[KIRIN_UFS_CLOCK_GATE_BYPASS / 4] = 0x3F;
  mSysRegisters[KIRIN_UFS_SYSCTRL / 4] = 0x003F0000;
}

STATIC VOID TestHibern8WithoutDevicePresent (VOID)
{
  Reset ();
  SetReportedHibern8State ();
  mWakeSetsDevicePresent = TRUE;
  assert (StartLink () == EFI_SUCCESS);
  assert ((mH8Commands == 1) && (mStartupCommands == 0));
  assert ((mPhyRestores | mUniProResets | mUniProEnables | mDmeSets) == 0);

  Reset ();
  SetReportedHibern8State ();
  // Hibern8 PHY lanes can also exist before a link was ever established.
  // A completed rejected wake must allow the normal startup path.
  mWakeRejected = TRUE;
  assert (StartLink () == EFI_SUCCESS);
  assert ((mH8Commands == 1) && (mStartupCommands == 1));
  assert ((mUniProResets | mUniProEnables | mPhyRestores) == 0);

  Reset ();
  SetReportedHibern8State ();
  mAttributes[KIRIN_UFS_RX_FSM_STATE][5] = 0;
  assert (StartLink () == EFI_SUCCESS);
  assert ((mH8Commands == 0) && (mStartupCommands == 1));

  Reset ();
  SetReportedHibern8State ();
  mMissingH8Completion = TRUE;
  assert (StartLink () == EFI_TIMEOUT);
  assert ((mStartupCommands | mUniProResets | mCommandsAfterTimeout) == 0);

  Reset ();
  SetReportedHibern8State ();
  mTimeoutOpcode = UfsUicDmeHibernateExit;
  assert (StartLink () == EFI_TIMEOUT);
  assert ((mStartupCommands | mUniProResets | mCommandsAfterTimeout) == 0);
}

STATIC VOID TestUniProRecovery (VOID)
{
  Reset ();
  mNeedsUniProReset = TRUE;
  assert (StartLink () == EFI_SUCCESS);
  assert ((mStartupCommands == 2 * KIRIN_UFS_LINK_RETRIES + 1) && (mUniProResets == 1) && (mUniProEnables == 1));
  assert ((mPhyRestores == 2) && (mAttributes[KIRIN_UFS_DL_TX_FC][0] == 9));
  assert (mAttributes[KIRIN_UFS_PA_ADAPT_AFTER_LRST][0] == 1);
  assert (REG (UFS_HC_ENABLE_OFFSET) == 1);
  assert (mSysRegisters[KIRIN_UFS_PHY_SRAM_CTRL / 4] == (BIT26 | KIRIN_UFS_PHY_FW_LOADED));
  assert (mCommandsAfterTimeout == 0);

  Reset ();
  REG (UFS_HC_STATUS_OFFSET) |= UFS_HC_HCS_DP;
  assert (ResetUniPro () == EFI_ALREADY_STARTED);
  assert (mWrites == 0);
  Reset ();
  REG (UFS_HC_UTRLDBR_OFFSET) = 1;
  assert (ResetUniPro () == EFI_NOT_READY);
  assert (mWrites == 0);
  Reset ();
  REG (UFS_HC_UTMRLRSR_OFFSET) = 1;
  assert (ResetUniPro () == EFI_NOT_READY);
  assert (mWrites == 0);
  Reset ();
  mSysRegisters[KIRIN_UFS_PHY_SRAM_CTRL / 4] = 0;
  assert (ResetUniPro () == EFI_NOT_READY);
  assert (mWrites == 0);

  Reset ();
  mNeedsUniProReset = TRUE;
  mTimeoutOpcode = UfsUicDmeReset;
  assert (StartLink () == EFI_TIMEOUT);
  assert ((mUniProEnables | mCommandsAfterTimeout) == 0);

  Reset ();
  mNeedsUniProReset = TRUE;
  mTimeoutOpcode = UfsUicDmeEnable;
  assert (StartLink () == EFI_TIMEOUT);
  assert (mCommandsAfterTimeout == 0);
  assert (mPhyRestores == 1);

  Reset ();
  mNeedsUniProReset = TRUE;
  mEnableRejected = TRUE;
  assert (StartLink () == EFI_DEVICE_ERROR);
  assert (mPhyRestores == 1);

  Reset ();
  mNeedsUniProReset = TRUE;
  mResetChangesSram = TRUE;
  assert (StartLink () == EFI_NOT_READY);
  assert (mUniProEnables == 0);

  Reset ();
  mNeedsUniProReset = TRUE;
  mEnableChangesSram = TRUE;
  assert (StartLink () == EFI_NOT_READY);
  assert (mPhyRestores == 1);
}

STATIC VOID TestUicStatus (VOID)
{
  UINT32 Value;
  Reset ();
  REG (UFS_HC_IS_OFFSET) = BIT0 | BIT2;
  assert (DmeGet (KIRIN_UFS_TX_FSM_STATE, 0, &Value) == EFI_SUCCESS);
  assert ((REG (UFS_HC_IS_OFFSET) & (BIT0 | BIT2)) == (BIT0 | BIT2));
  Reset ();
  assert (KirinUfsPlatformInit () == EFI_SUCCESS);
  assert (mOwnsQueues && (mStartupCommands == 1));
}

int main (void)
{
  TestProbeState ();
  TestInheritedLink ();
  TestFailuresAndRetries ();
  TestPhyRecovery ();
  TestHibern8WithoutDevicePresent ();
  TestUniProRecovery ();
  TestUicStatus ();
  puts ("Kirin UFS: all host tests passed");
  return 0;
}
