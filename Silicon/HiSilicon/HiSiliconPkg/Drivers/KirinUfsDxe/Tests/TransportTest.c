/** @file
  Exercise the real standalone transport, device handoff and Block I/O driver.
  Device DMA addresses intentionally differ from CPU addresses.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#undef NULL
#include "../KirinUfsTransport.c"
#include "../KirinUfsDevice.c"
#include "../KirinUfsDxe.c"

#define REG(o) mRegisters[(o) / 4]
STATIC UINT32 mRegisters[64];
STATIC UINT8 mDisk[2 * 1024 * 1024];
STATIC UINTN mFences, mPolls, mDelay, mSubmissions, mStopped, mPublished, mClosed;
STATIC BOOLEAN mTimeout, mStopFailure, mBadType, mBadTag, mBadLun, mEventFailure;
STATIC BOOLEAN mAsleep, mKeepAsleep, mRejectWake, mDescriptorSense;
STATIC UINT8 mQueryResponse, mOcs, mResponseCode, mScsiStatus, mFlags;
STATIC UINT32 mResidual;
STATIC UINT16 mSenseLength, mSenseDataLength;
STATIC UINT8 mSenseKey, mAsc, mAscq;
STATIC UINTN mWakeAttempts, mRequestSenses, mUnitAttentions, mQueries, mFlagReads;
STATIC UINTN mAllocationCalls, mFailAllocation, mMapCalls, mFailMap, mShortMap;
STATIC UINTN mInitPendingReads, mFlushes, mInstallFailures;
STATIC UINT8 mInitFlag, mDeviceDescriptorLength;
STATIC BOOLEAN mBadDeviceDescriptor, mBadUnitDescriptor;
STATIC UINT64 mLastBlock;
STATIC UINT32 mBlockSize;
STATIC EFI_TPL mTpl;
STATIC EFI_EVENT_NOTIFY mExitNotify;
STATIC VOID *mExitContext;

STATIC struct {
  VOID *Host;
  PHYSICAL_ADDRESS Device;
  UINTN Pages;
  BOOLEAN Mapped;
} mDma[3];
STATIC struct {
  UINT8 Op;
  UINT8 Lun;
  UINT64 Lba;
  UINT32 Blocks;
  UINT32 Bytes;
} mCommands[256];
STATIC UINTN mCommandCount;

EFI_GUID gEfiBlockIoProtocolGuid;
EFI_GUID gEfiDiskInfoProtocolGuid;
EFI_GUID gEfiDevicePathProtocolGuid;
EFI_GUID gEfiDiskInfoUfsInterfaceGuid;
EFI_GUID gEfiEventExitBootServicesGuid;

VOID EFIAPI MemoryFence (VOID) { mFences++; }
BOOLEAN EFIAPI DebugCodeEnabled (VOID) { return FALSE; }
UINTN EFIAPI MicroSecondDelay (UINTN Us) { mDelay += Us; return Us; }
VOID *EFIAPI CopyMem (VOID *To, CONST VOID *From, UINTN Size) { return memmove (To, From, Size); }
VOID *EFIAPI ZeroMem (VOID *To, UINTN Size) { return memset (To, 0, Size); }
INTN EFIAPI CompareMem (CONST VOID *A, CONST VOID *B, UINTN Size) { return memcmp (A, B, Size); }

STATIC VOID *DmaAddress (PHYSICAL_ADDRESS Address)
{
  UINTN Index;
  for (Index = 0; Index < ARRAY_SIZE (mDma); Index++) {
    if ((mDma[Index].Host != NULL) && (Address >= mDma[Index].Device) &&
        (Address - mDma[Index].Device < EFI_PAGES_TO_SIZE (mDma[Index].Pages))) {
      assert (mDma[Index].Mapped);
      return (UINT8 *)mDma[Index].Host + (UINTN)(Address - mDma[Index].Device);
    }
  }

  assert (0 && "unmapped DMA address");
  return NULL;
}

EFI_STATUS EFIAPI DmaAllocateBuffer (EFI_MEMORY_TYPE Type, UINTN Pages, VOID **Host)
{
  UINTN Index;
  assert (Type == EfiBootServicesData);
  if (++mAllocationCalls == mFailAllocation) {
    return EFI_OUT_OF_RESOURCES;
  }

  for (Index = 0; Index < ARRAY_SIZE (mDma); Index++) {
    if (mDma[Index].Host == NULL) {
      mDma[Index].Host = aligned_alloc (EFI_PAGE_SIZE, EFI_PAGES_TO_SIZE (Pages));
      assert (mDma[Index].Host != NULL);
      mDma[Index].Device = 0x100000000ULL + (Index + 1) * 0x100000ULL;
      mDma[Index].Pages = Pages;
      *Host = mDma[Index].Host;
      return EFI_SUCCESS;
    }
  }

  assert (0);
  return EFI_OUT_OF_RESOURCES;
}

EFI_STATUS EFIAPI DmaMap (DMA_MAP_OPERATION Op, VOID *Host, UINTN *Bytes, UINT64 Iommu, UINT32 Id, PHYSICAL_ADDRESS *Device, VOID **Mapping)
{
  UINTN Index;
  assert ((Op == MapOperationBusMasterCommonBuffer) && (Iommu == 0) && (Id == 0));
  mMapCalls++;
  if (mMapCalls == mFailMap) {
    return EFI_DEVICE_ERROR;
  }

  for (Index = 0; Index < ARRAY_SIZE (mDma); Index++) {
    if (mDma[Index].Host == Host) {
      assert (*Bytes == EFI_PAGES_TO_SIZE (mDma[Index].Pages));
      *Device = mDma[Index].Device;
      *Mapping = &mDma[Index];
      mDma[Index].Mapped = TRUE;
      if (mMapCalls == mShortMap) {
        (*Bytes)--;
      }

      return EFI_SUCCESS;
    }
  }

  assert (0);
  return EFI_DEVICE_ERROR;
}

EFI_STATUS EFIAPI DmaUnmap (VOID *Mapping)
{
  UINTN Index;
  for (Index = 0; Index < ARRAY_SIZE (mDma); Index++) {
    if (Mapping == &mDma[Index]) {
      assert (mDma[Index].Mapped);
      mDma[Index].Mapped = FALSE;
      return EFI_SUCCESS;
    }
  }

  assert (0);
  return EFI_DEVICE_ERROR;
}

EFI_STATUS EFIAPI DmaFreeBuffer (UINTN Pages, VOID *Host)
{
  UINTN Index;
  for (Index = 0; Index < ARRAY_SIZE (mDma); Index++) {
    if (Host == mDma[Index].Host) {
      assert (!mDma[Index].Mapped && (Pages == mDma[Index].Pages));
      free (Host);
      memset (&mDma[Index], 0, sizeof (mDma[Index]));
      return EFI_SUCCESS;
    }
  }

  assert (0);
  return EFI_DEVICE_ERROR;
}

STATIC VOID SetSense (UFS_UPIU *Response, UINT8 Key, UINT8 Asc, UINT8 Ascq)
{
  Response->Header.Response = 1;
  Response->Header.Status = 2;
  Response->Header.DataLength = SwapBytes16 (20);
  UINT16 Length = SwapBytes16 (18);
  memcpy (Response->Data, &Length, 2);
  memset (Response->Data + 2, 0, 18);
  if (mDescriptorSense) {
    Response->Data[2] = 0x72;
    Response->Data[3] = Key;
    Response->Data[4] = Asc;
    Response->Data[5] = Ascq;
  } else {
    Response->Data[2] = 0x70;
    Response->Data[4] = Key;
    Response->Data[9] = 10;
    Response->Data[14] = Asc;
    Response->Data[15] = Ascq;
  }
}

STATIC VOID Complete (VOID)
{
  PHYSICAL_ADDRESS TrlAddress = ((UINT64)REG (UFS_HC_UTRLBAU_OFFSET) << 32) | REG (UFS_HC_UTRLBA_OFFSET);
  UTP_TRD *Trd = DmaAddress (TrlAddress);
  PHYSICAL_ADDRESS UcdAddress = ((UINT64)Trd->UcdBaU << 32) | ((UINT64)Trd->UcdBa << 7);
  UFS_COMMAND_DESCRIPTOR *Descriptor = DmaAddress (UcdAddress);
  UFS_UPIU *Request = &Descriptor->CommandUpiu;
  UFS_UPIU *Response = &Descriptor->ResponseUpiu;
  UINT8 *Data = NULL;
  UINTN Index;
  UINT32 Length = 0;
  UINT32 Actual;
  UINT8 *Cdb = Request->Tsf + 4;
  UINT64 Lba = 0;
  UINT32 Blocks = 0;

  assert ((Trd->Ct == 1) && (Trd->Int == 1) && (Trd->Ocs == 0x0F));
  assert ((Trd->RuO == 256) && (Trd->RuL == 256)); // Standard DWORD units.
  assert ((Trd->Rsvd1 | Trd->Rsvd2 | Trd->Rsvd3 | Trd->Rsvd4 | Trd->Rsvd5 | Trd->Rsvd6) == 0);
  assert ((Trd->PrdtL != 0) || ((Trd->PrdtO == 0) && (Trd->Dd == 0)));
  assert (mFences > 0);
  memset (Response, 0, sizeof (*Response));
  Response->Header.Tag = Request->Header.Tag + (mBadTag ? 1 : 0);
  Response->Header.Lun = Request->Header.Lun + (mBadLun ? 1 : 0);
  if (Request->Header.Type == 0) {
    Response->Header.Type = 0x20;
    Response->Header.Response = mResponseCode;
  } else if (Request->Header.Type == 0x16) {
    UINT16 DescLength;
    mQueries++;
    assert ((Request->Header.Function == 1) && (Request->Header.Flags == 0));
    assert ((Request->Tsf[0] == 1) || (Request->Tsf[0] == 5)); // No writes at all.
    Response->Header.Type = 0x36;
    Response->Header.Response = mQueryResponse;
    memcpy (Response->Tsf, Request->Tsf, 4);
    if (Request->Tsf[0] == 5) {
      assert (Request->Tsf[1] == 1);
      mFlagReads++;
      Response->Tsf[11] = mInitPendingReads ? 1 : mInitFlag;
      if (mInitPendingReads != 0) {
        mInitPendingReads--;
      }
    } else {
      memcpy (&DescLength, Request->Tsf + 6, 2);
      DescLength = SwapBytes16 (DescLength);
      Response->Header.DataLength = SwapBytes16 (DescLength);
      UINT16 BigLength = SwapBytes16 (DescLength);
      memcpy (Response->Tsf + 6, &BigLength, 2);
      if (Request->Tsf[1] == 0) {
        assert (DescLength == 0x40);
        Response->Data[0] = mDeviceDescriptorLength;
        Response->Data[1] = mBadDeviceDescriptor ? 1 : 0;
        Response->Data[6] = 4;
      } else {
        assert ((Request->Tsf[1] == 2) && (DescLength == 0x23));
        Response->Data[0] = 0x23;
        Response->Data[1] = 2;
        Response->Data[2] = Request->Tsf[2] + (mBadUnitDescriptor ? 1 : 0);
        Response->Data[3] = Request->Tsf[2] < 4;
      }
    }
  } else {
    assert ((Request->Header.Type == 1) && (Request->Header.CmdType == 0));
    assert ((Request->Header.Flags & 0x1F) == 0); // SIMPLE task.
    Length = (UINT32)UfsGetBigEndian (Request->Tsf, 4);
    Actual = Length;
    assert (Length <= UFS_MAX_TRANSFER);
    if (Length == 0) {
      assert ((Request->Header.Flags == 0) && (Trd->Dd == 0) && (Trd->PrdtL == 0));
    } else {
      assert ((Request->Header.Flags == 0x40) || (Request->Header.Flags == 0x20));
      assert (Trd->Dd == ((Request->Header.Flags == 0x40) ? 2 : 1));
      assert ((Trd->PrdtL == (Length + 4095) / 4096) && (Trd->PrdtO == 512));
      UINTN Total = 0;
      for (Index = 0; Index < Trd->PrdtL; Index++) {
        UTP_TR_PRD *Prd = &Descriptor->PrdTable[Index];
        PHYSICAL_ADDRESS Address = ((UINT64)Prd->DbAddrU << 32) | ((UINT64)Prd->DbAddr << 2);
        UINT8 *Position = DmaAddress (Address);
        if (Index == 0) {
          Data = Position;
        }

        assert (Position == Data + Total);
        assert ((UINTN)Prd->DbCount + 1 == MIN (((Length + 3U) & ~3U) - Total, 4096U));
        assert ((Prd->Rsvd1 | Prd->Rsvd2 | Prd->Rsvd3) == 0);
        Total += Prd->DbCount + 1;
      }

      assert (Total == ((Length + 3U) & ~3U));
    }

    Response->Header.Type = 0x21;
    if (Cdb[0] == 0x12) {
      assert (Length == Cdb[4]);
      memset (Data, 0, Length);
      Data[4] = 31;
      memcpy (Data + 8, "KIRIN   TEST UFS DEVICE ", 23);
      Actual = 36;
      if (mAsleep) {
        SetSense (Response, 2, 4, 2);
      }
    } else if (Cdb[0] == 3) {
      assert ((Request->Header.Lun == 0xD0) && (Length == 96));
      assert ((Cdb[1] | Cdb[2] | Cdb[3] | Cdb[5]) == 0);
      mRequestSenses++;
      Data[0] = 0x70;
    } else if (Cdb[0] == 0x1B) {
      assert (Request->Header.Lun == 0xD0);
      assert ((Cdb[4] == 0x10) && ((Cdb[1] | Cdb[2] | Cdb[3] | Cdb[5]) == 0));
      assert (mRequestSenses == 1);
      mWakeAttempts++;
      if (mUnitAttentions != 0) {
        mUnitAttentions--;
        SetSense (Response, 6, 0x29, 0);
      } else if (mRejectWake) {
        SetSense (Response, 5, 0x20, 0);
      } else if (!mKeepAsleep) {
        mAsleep = FALSE;
      }
    } else if (Cdb[0] == 0x25) {
      assert (Length == 8);
      UfsPutBigEndian (Data, MIN (mLastBlock, MAX_UINT32), 4);
      UfsPutBigEndian (Data + 4, mBlockSize, 4);
    } else if (Cdb[0] == 0x9E) {
      assert ((Cdb[1] == 0x10) && (Length == 32) && (Cdb[13] == 32));
      UfsPutBigEndian (Data, mLastBlock, 8);
      UfsPutBigEndian (Data + 8, mBlockSize, 4);
    } else if ((Cdb[0] == 0x28) || (Cdb[0] == 0x2A) || (Cdb[0] == 0x88) || (Cdb[0] == 0x8A)) {
      BOOLEAN Write = (Cdb[0] == 0x2A) || (Cdb[0] == 0x8A);
      if ((Cdb[0] == 0x28) || (Cdb[0] == 0x2A)) {
        Lba = UfsGetBigEndian (Cdb + 2, 4);
        Blocks = (UINT32)UfsGetBigEndian (Cdb + 7, 2);
      } else {
        Lba = UfsGetBigEndian (Cdb + 2, 8);
        Blocks = (UINT32)UfsGetBigEndian (Cdb + 10, 4);
      }

      assert (Length == Blocks * mBlockSize);
      assert (Request->Header.Flags == (Write ? 0x20 : 0x40));
      if ((Lba < sizeof (mDisk) / mBlockSize) && (Length <= sizeof (mDisk) - Lba * mBlockSize)) {
        if (Write) {
          memcpy (mDisk + Lba * mBlockSize, Data, Length);
        } else {
          memcpy (Data, mDisk + Lba * mBlockSize, Length);
        }
      } else if (!Write) {
        memset (Data, (UINT8)Lba, Length);
      }
    } else {
      assert ((Cdb[0] == 0) || (Cdb[0] == 0x35));
      if (Cdb[0] == 0x35) {
        mFlushes++;
      }
    }

    if (Actual != Length) {
      Response->Header.Flags = BIT5;
      UfsPutBigEndian (Response->Tsf, Length - Actual, 4);
    }

    if (mScsiStatus != 0) {
      SetSense (Response, mSenseKey, mAsc, mAscq);
      Response->Header.Status = mScsiStatus;
    }

    if (mResponseCode != 0) {
      Response->Header.Response = mResponseCode;
    }

    if (mSenseDataLength != 0) {
      Response->Header.DataLength = SwapBytes16 (mSenseDataLength);
      UINT16 BigLength = SwapBytes16 (mSenseLength);
      memcpy (Response->Data, &BigLength, 2);
    }

    if (mFlags != 0) {
      Response->Header.Flags = mFlags;
      UfsPutBigEndian (Response->Tsf, mResidual, 4);
    }

    assert (mCommandCount < ARRAY_SIZE (mCommands));
    mCommands[mCommandCount].Op = Cdb[0];
    mCommands[mCommandCount].Lun = Request->Header.Lun;
    mCommands[mCommandCount].Lba = Lba;
    mCommands[mCommandCount].Blocks = Blocks;
    mCommands[mCommandCount].Bytes = Length;
    mCommandCount++;
  }

  if (mBadType) {
    Response->Header.Type = 0;
  }

  Trd->Ocs = mOcs;
  REG (UFS_HC_UTRLDBR_OFFSET) = 0;
}

UINT32 EFIAPI MmioRead32 (UINTN Address)
{
  UINTN Offset = Address - 0xFF3C0000U;
  assert ((Offset < sizeof (mRegisters)) && ((Offset & 3) == 0));
  if ((Offset == UFS_HC_UTRLDBR_OFFSET) && (REG (Offset) != 0) && !mTimeout && (mPolls-- == 0)) {
    Complete ();
  }

  return REG (Offset);
}

UINT32 EFIAPI MmioWrite32 (UINTN Address, UINT32 Value)
{
  UINTN Offset = Address - 0xFF3C0000U;
  // Exynos nexus registers, HCE and PHY programming are forbidden here.
  assert ((Offset == UFS_HC_UTRLBA_OFFSET) || (Offset == UFS_HC_UTRLBAU_OFFSET) ||
          (Offset == UFS_HC_UTRLRSR_OFFSET) || (Offset == UFS_HC_IS_OFFSET) ||
          (Offset == UFS_HC_UTRLDBR_OFFSET));
  if (Offset == UFS_HC_IS_OFFSET) {
    REG (Offset) &= ~Value;
  } else {
    REG (Offset) = Value;
    if (Offset == UFS_HC_UTRLDBR_OFFSET) {
      assert ((Value == 1) && (REG (UFS_HC_UTRLRSR_OFFSET) == 1));
      mSubmissions++;
      mPolls = 2;
    }
  }

  return Value;
}

EFI_STATUS KirinUfsPlatformInit (VOID) { return EFI_SUCCESS; }
EFI_STATUS KirinUfsPlatformStop (VOID)
{
  mStopped++;
  if (mStopFailure) {
    return EFI_TIMEOUT;
  }

  REG (UFS_HC_UTRLRSR_OFFSET) = 0;
  REG (UFS_HC_UTRLDBR_OFFSET) = 0;
  return EFI_SUCCESS;
}

STATIC EFI_TPL EFIAPI RaiseTpl (EFI_TPL Tpl) { EFI_TPL Old = mTpl; mTpl = Tpl; return Old; }
STATIC VOID EFIAPI RestoreTpl (EFI_TPL Tpl) { mTpl = Tpl; }
STATIC EFI_STATUS EFIAPI CreateEvent (UINT32 Type, EFI_TPL Tpl, EFI_EVENT_NOTIFY Notify, CONST VOID *Context, CONST EFI_GUID *Guid, EFI_EVENT *Event)
{
  assert ((Type == EVT_NOTIFY_SIGNAL) && (Tpl == TPL_NOTIFY) && (Guid == &gEfiEventExitBootServicesGuid));
  mExitNotify = Notify;
  mExitContext = (VOID *)Context;
  *Event = (EFI_EVENT)(UINTN)1;
  return mEventFailure ? EFI_OUT_OF_RESOURCES : EFI_SUCCESS;
}
STATIC EFI_STATUS EFIAPI CloseEvent (EFI_EVENT Event) { mClosed++; return EFI_SUCCESS; }
STATIC EFI_STATUS EFIAPI Install (EFI_HANDLE *Handle, ...)
{
  va_list Args;
  UFS_LUN_DEV *Dev;
  va_start (Args, Handle);
  assert (va_arg (Args, EFI_GUID *) == &gEfiBlockIoProtocolGuid);
  EFI_BLOCK_IO_PROTOCOL *BlockIo = va_arg (Args, VOID *);
  Dev = UFS_LUN_FROM_BLOCKIO (BlockIo);
  assert (va_arg (Args, EFI_GUID *) == &gEfiDiskInfoProtocolGuid);
  assert (va_arg (Args, VOID *) == &Dev->DiskInfo);
  assert (va_arg (Args, EFI_GUID *) == &gEfiDevicePathProtocolGuid);
  assert (va_arg (Args, VOID *) == &Dev->DevicePath);
  assert (va_arg (Args, VOID *) == NULL);
  va_end (Args);
  assert (Dev->DevicePath.Ufs.Lun == Dev->Lun);
  assert (Dev->DevicePath.Ufs.Header.SubType == MSG_UFS_DP);
  assert (Dev->DevicePath.End.Type == END_DEVICE_PATH_TYPE);
  assert ((Dev->InquiryLength >= 36) && Dev->Media.MediaPresent);
  if (mInstallFailures != 0) {
    mInstallFailures--;
    return EFI_OUT_OF_RESOURCES;
  }

  mPublished++;
  *Handle = (EFI_HANDLE)(UINTN)(Dev->Lun + 1);
  return EFI_SUCCESS;
}
STATIC EFI_BOOT_SERVICES mBootServices = {
  .RaiseTPL = RaiseTpl, .RestoreTPL = RestoreTpl, .CreateEventEx = CreateEvent,
  .CloseEvent = CloseEvent, .InstallMultipleProtocolInterfaces = Install
};
EFI_BOOT_SERVICES *gBS = &mBootServices;

STATIC VOID Cleanup (VOID)
{
  mStopFailure = FALSE;
  UfsFreeTransport (&mHost);
  for (UINTN Index = 0; Index < ARRAY_SIZE (mDma); Index++) {
    assert (mDma[Index].Host == NULL);
  }
}

STATIC VOID Reset (VOID)
{
  Cleanup ();
  memset (&mHost, 0, sizeof (mHost));
  memset (mRegisters, 0, sizeof (mRegisters));
  memset (mDisk, 0, sizeof (mDisk));
  mFences = mPolls = mDelay = mSubmissions = mStopped = mPublished = mClosed = 0;
  mAllocationCalls = mMapCalls = mFailAllocation = mFailMap = mShortMap = 0;
  mQueries = mFlagReads = mWakeAttempts = mRequestSenses = mUnitAttentions = 0;
  mCommandCount = mInitPendingReads = mInstallFailures = mFlushes = 0;
  mTimeout = mBadType = mBadTag = mBadLun = mEventFailure = FALSE;
  mAsleep = mKeepAsleep = mRejectWake = mDescriptorSense = FALSE;
  mBadDeviceDescriptor = mBadUnitDescriptor = FALSE;
  mQueryResponse = mOcs = mResponseCode = mScsiStatus = mFlags = mInitFlag = 0;
  mResidual = 0;
  mSenseDataLength = mSenseLength = 0;
  mSenseKey = mAsc = mAscq = 0;
  mDeviceDescriptorLength = 0x40;
  mBlockSize = 4096;
  mLastBlock = 0x1FFFF;
  mTpl = TPL_APPLICATION;
  mExitNotify = NULL;
  REG (UFS_HC_CAP_OFFSET) = 0x0187071F;
}

STATIC VOID StartTransport (VOID)
{
  Reset ();
  assert (UfsAllocateTransport (&mHost) == EFI_SUCCESS);
}

STATIC VOID TestHandoff (VOID)
{
  StartTransport ();
  assert (UfsInitializeDevice (&mHost) == EFI_SUCCESS);
  assert ((mRequestSenses == 0) && (mWakeAttempts == 0));
  assert ((mFlagReads == 1) && (mCommands[0].Op == 0x12));
  StartTransport ();
  mAsleep = TRUE;
  assert (UfsInitializeDevice (&mHost) == EFI_SUCCESS);
  assert (!mAsleep && (mRequestSenses == 1) && (mWakeAttempts == 1));
  assert ((mCommandCount == 4) && (mCommands[0].Op == 0x12) &&
          (mCommands[1].Op == 3) && (mCommands[2].Op == 0x1B) && (mCommands[3].Op == 0x12));
  for (UINTN Mode = 0; Mode < 2; Mode++) {
    StartTransport ();
    mAsleep = TRUE;
    mDescriptorSense = Mode != 0;
    mUnitAttentions = 1;
    assert (UfsInitializeDevice (&mHost) == EFI_SUCCESS);
    assert (mWakeAttempts == 2);
  }

  StartTransport ();
  mAsleep = mRejectWake = TRUE;
  assert (UfsInitializeDevice (&mHost) == EFI_DEVICE_ERROR);
  assert (mAsleep && (mWakeAttempts == 1));
  StartTransport ();
  mAsleep = mKeepAsleep = TRUE;
  assert (UfsInitializeDevice (&mHost) == EFI_DEVICE_ERROR);
  StartTransport ();
  mAsleep = TRUE;
  mUnitAttentions = 4;
  assert (UfsInitializeDevice (&mHost) == EFI_DEVICE_ERROR);
  assert (mWakeAttempts == 3);
  StartTransport ();
  mBadDeviceDescriptor = TRUE;
  assert (UfsInitializeDevice (&mHost) == EFI_DEVICE_ERROR);
  assert (mCommandCount == 0);
  StartTransport ();
  mInitPendingReads = 2;
  assert (UfsInitializeDevice (&mHost) == EFI_SUCCESS);
  assert (mFlagReads == 3);
  StartTransport ();
  mInitFlag = 0xFF;
  assert (UfsInitializeDevice (&mHost) == EFI_DEVICE_ERROR);
  StartTransport ();
  mInitFlag = 1;
  assert (UfsInitializeDevice (&mHost) == EFI_TIMEOUT);
}

STATIC VOID TestMalformedCompletions (VOID)
{
  UFS_SCSI_COMMAND Command;
  UINT8 Data[96];
  for (UINTN Mode = 0; Mode < 7; Mode++) {
    StartTransport ();
    memset (&Command, 0, sizeof (Command));
    Command.Cdb[0] = 0x12;
    Command.Cdb[4] = 96;
    Command.Buffer = Data;
    Command.DataLength = sizeof (Data);
    memset (Data, 0xAA, sizeof (Data));
    switch (Mode) {
      case 0: mOcs = 2; break;
      case 1: mBadType = TRUE; break;
      case 2: mBadTag = TRUE; break;
      case 3: mBadLun = TRUE; break;
      case 4: mResponseCode = 0xFF; break;
      case 5: mResponseCode = 1; break; // Contradictory GOOD / TARGET FAILURE.
      case 6: mFlags = BIT5; mResidual = 97; break;
    }

    assert (UfsUtpCmdProcess (&mHost, &Command) == EFI_DEVICE_ERROR);
    assert ((Command.Transferred == 0) && (Data[0] == 0xAA));
  }

  StartTransport ();
  mBadTag = TRUE;
  assert (UfsUtpNopProcess (&mHost) == EFI_DEVICE_ERROR);
  StartTransport ();
  mQueryResponse = 0xFF;
  UINT8 Flag;
  assert (UfsReadFlag (&mHost, 1, &Flag) == EFI_DEVICE_ERROR);
  assert (mQueries == 3);
  StartTransport ();
  mQueryResponse = 0xFC;
  assert (UfsReadFlag (&mHost, 1, &Flag) == EFI_NOT_FOUND);
  assert (mQueries == 1);

  StartTransport ();
  memset (&Command, 0, sizeof (Command));
  Command.Cdb[0] = 0x12;
  Command.Cdb[4] = 96;
  Command.Buffer = Data;
  Command.DataLength = sizeof (Data);
  mScsiStatus = 2;
  mSenseKey = 2;
  mAsc = 4;
  mAscq = 2;
  assert (UfsUtpCmdProcess (&mHost, &Command) == EFI_DEVICE_ERROR);
  assert (UfsSenseIs (&Command, 2, 4, 2) && (Command.SenseLength == 18));
  mSenseDataLength = 1;
  mSenseLength = 18;
  assert (UfsUtpCmdProcess (&mHost, &Command) == EFI_DEVICE_ERROR);
  assert (Command.SenseLength == 0);
  mSenseDataLength = 200;
  mSenseLength = 198;
  assert (UfsUtpCmdProcess (&mHost, &Command) == EFI_DEVICE_ERROR);
  assert (Command.SenseLength == sizeof (Command.Sense));
}

STATIC VOID TestTimeoutAndDmaFailures (VOID)
{
  UFS_COMMAND_DESCRIPTOR Snapshot;
  for (UINTN Mode = 1; Mode <= 3; Mode++) {
    Reset ();
    mFailAllocation = Mode;
    assert (UfsAllocateTransport (&mHost) == EFI_OUT_OF_RESOURCES);
    assert ((mDma[0].Host == NULL) && (mDma[1].Host == NULL) && (mDma[2].Host == NULL));
    Reset ();
    mFailMap = Mode;
    assert (UfsAllocateTransport (&mHost) == EFI_DEVICE_ERROR);
    assert ((mDma[0].Host == NULL) && (mDma[1].Host == NULL) && (mDma[2].Host == NULL));
    Reset ();
    mShortMap = Mode;
    assert (UfsAllocateTransport (&mHost) == EFI_DEVICE_ERROR);
    assert ((mDma[0].Host == NULL) && (mDma[1].Host == NULL) && (mDma[2].Host == NULL));
  }

  Reset ();
  REG (UFS_HC_CAP_OFFSET) &= ~UFS_HC_CAP_64ADDR;
  assert (UfsAllocateTransport (&mHost) == EFI_UNSUPPORTED);
  StartTransport ();
  mTimeout = mStopFailure = TRUE;
  assert (UfsUtpNopProcess (&mHost) == EFI_TIMEOUT);
  assert (mHost.Failed && (mSubmissions == 1));
  memcpy (&Snapshot, mHost.Ucd.Host, sizeof (Snapshot));
  assert (UfsUtpNopProcess (&mHost) == EFI_DEVICE_ERROR);
  assert ((mSubmissions == 1) && (memcmp (&Snapshot, mHost.Ucd.Host, sizeof (Snapshot)) == 0));
  UfsFreeTransport (&mHost);
  assert ((mHost.Trl.Host != NULL) && (mHost.Ucd.Host != NULL) && (mHost.Data.Host != NULL));
  mStopFailure = FALSE;
  Cleanup ();
}

STATIC VOID TestBlockIo (VOID)
{
  UINTN Bytes = UFS_MAX_TRANSFER + 3 * 4096;
  UINT8 *Write = malloc (Bytes + 1);
  UINT8 *Read = malloc (Bytes + 1);
  assert ((Write != NULL) && (Read != NULL));
  Reset ();
  mAsleep = TRUE;
  assert (KirinUfsEntryPoint (NULL, NULL) == EFI_SUCCESS);
  assert ((mPublished == 4) && (mWakeAttempts == 1));
  UFS_LUN_DEV *Dev = &mHost.Luns[0];
  for (UINTN Index = 0; Index < Bytes; Index++) {
    Write[Index + 1] = (UINT8)(Index * 13 + 7);
  }

  UINTN Count = mCommandCount;
  assert (Dev->BlockIo.WriteBlocks (&Dev->BlockIo, 1, 4, Bytes, Write + 1) == EFI_SUCCESS);
  assert ((mCommandCount == Count + 2) && (mCommands[Count].Bytes == UFS_MAX_TRANSFER));
  assert ((mCommands[Count].Lba == 4) && (mCommands[Count + 1].Lba == 132));
  assert (Dev->BlockIo.ReadBlocks (&Dev->BlockIo, 1, 4, Bytes, Read + 1) == EFI_SUCCESS);
  assert (memcmp (Write + 1, Read + 1, Bytes) == 0);
  assert ((mTpl == TPL_APPLICATION) && !mHost.Busy);
  assert (Dev->BlockIo.FlushBlocks (&Dev->BlockIo) == EFI_SUCCESS);
  assert (mFlushes == 1);
  assert (Dev->BlockIo.Reset (&Dev->BlockIo, TRUE) == EFI_SUCCESS);
  Count = mSubmissions;
  assert (Dev->BlockIo.ReadBlocks (&Dev->BlockIo, 2, 0, 4096, Read) == EFI_MEDIA_CHANGED);
  assert (Dev->BlockIo.ReadBlocks (&Dev->BlockIo, 1, 0, 1, Read) == EFI_BAD_BUFFER_SIZE);
  assert (Dev->BlockIo.ReadBlocks (&Dev->BlockIo, 1, Dev->Media.LastBlock, 8192, Read) == EFI_INVALID_PARAMETER);
  assert (Dev->BlockIo.ReadBlocks (&Dev->BlockIo, 1, MAX_UINT64, 4096, Read) == EFI_INVALID_PARAMETER);
  assert (Dev->BlockIo.ReadBlocks (&Dev->BlockIo, 1, 0, 4096, NULL) == EFI_INVALID_PARAMETER);
  assert (Dev->BlockIo.ReadBlocks (&Dev->BlockIo, 1, 0, 0, NULL) == EFI_SUCCESS);
  Dev->Media.ReadOnly = TRUE;
  assert (Dev->BlockIo.WriteBlocks (&Dev->BlockIo, 1, 0, 4096, Write) == EFI_WRITE_PROTECTED);
  assert (mSubmissions == Count);
  mHost.Busy = TRUE;
  assert (Dev->BlockIo.ReadBlocks (&Dev->BlockIo, 1, 0, 4096, Read) == EFI_NOT_READY);
  mHost.Busy = FALSE;
  UINT32 Size = 0;
  assert (Dev->DiskInfo.Inquiry (&Dev->DiskInfo, NULL, &Size) == EFI_BUFFER_TOO_SMALL);
  assert (Size == 36);
  assert (Dev->DiskInfo.Inquiry (&Dev->DiskInfo, Read, &Size) == EFI_SUCCESS);
  assert (Read[4] == 31);
  mScsiStatus = 2;
  mSenseKey = 5;
  assert (Dev->BlockIo.FlushBlocks (&Dev->BlockIo) == EFI_DEVICE_ERROR);
  mScsiStatus = 0;
  assert (mExitNotify != NULL);
  mExitNotify ((EFI_EVENT)(UINTN)1, mExitContext);
  assert (mHost.Stopped && (REG (UFS_HC_UTRLRSR_OFFSET) == 0));
  assert (Dev->BlockIo.ReadBlocks (&Dev->BlockIo, 1, 0, 4096, Read) == EFI_DEVICE_ERROR);
  free (Read);
  free (Write);
}

STATIC VOID TestLargeMediaAndEntryFailures (VOID)
{
  Reset ();
  mLastBlock = 0x1000000FFULL;
  assert (KirinUfsEntryPoint (NULL, NULL) == EFI_SUCCESS);
  UFS_LUN_DEV *Dev = &mHost.Luns[0];
  assert (Dev->Media.LastBlock == mLastBlock);
  UINT8 Read[4096];
  assert (Dev->BlockIo.ReadBlocks (&Dev->BlockIo, 1, 0x100000005ULL, sizeof (Read), Read) == EFI_SUCCESS);
  assert ((mCommands[mCommandCount - 1].Op == 0x88) && (mCommands[mCommandCount - 1].Lba == 0x100000005ULL));
  assert (Read[0] == 5);
  Reset ();
  mBadUnitDescriptor = TRUE;
  assert (KirinUfsEntryPoint (NULL, NULL) == EFI_DEVICE_ERROR);
  assert ((mPublished == 0) && (mHost.Trl.Host == NULL));
  Reset ();
  mEventFailure = TRUE;
  assert (KirinUfsEntryPoint (NULL, NULL) == EFI_OUT_OF_RESOURCES);
  assert ((mPublished == 0) && (mHost.Trl.Host == NULL));
  Reset ();
  mInstallFailures = 8;
  assert (KirinUfsEntryPoint (NULL, NULL) == EFI_NOT_FOUND);
  assert ((mPublished == 0) && (mClosed == 1) && (mHost.Trl.Host == NULL));
  Reset ();
  mBlockSize = 0;
  assert (KirinUfsEntryPoint (NULL, NULL) == EFI_DEVICE_ERROR);
  assert ((mPublished == 0) && (mHost.Trl.Host == NULL));
}

int main (void)
{
  TestHandoff ();
  TestMalformedCompletions ();
  TestTimeoutAndDmaFailures ();
  TestBlockIo ();
  TestLargeMediaAndEntryFailures ();
  Cleanup ();
  puts ("Kirin UFS: standalone transport, handoff and Block I/O tests passed");
  return 0;
}
