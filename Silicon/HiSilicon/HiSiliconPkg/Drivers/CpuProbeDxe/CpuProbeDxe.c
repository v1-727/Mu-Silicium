/** @file
  Kirin 980 / ARM64 Windows boot CPU, Timer, GICv3, PSCI, HHEE, MemMap & ACPI probe.
  Installs temporary AArch64 synchronous/SError handlers so trapped/UNDEF
  instructions report ESR_EL1 instead of crashing. Clears the framebuffer cursor
  before dumping so the full compact report fits on one screen, then halts.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <IndustryStandard/Acpi.h>
#include <Guid/Acpi.h>
#include <Protocol/Cpu.h>

#include <Library/ArmLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/MemoryMapHelperLib.h>
#include <Library/PcdLib.h>
#include <Library/PrintLib.h>
#include <Library/SerialPortLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>

// SMCCC / PSCI / HHEE HVC IDs (from Kirin 980 kernel hisi_hhee.h)
#define SMCCC_VERSION_ID             0x80000000ULL
#define PSCI_VERSION_ID              0x84000000ULL
#define PSCI_CPU_SUSPEND_64_ID       0xC4000001ULL
#define PSCI_CPU_ON_64_ID            0xC4000003ULL
#define PSCI_AFFINITY_INFO_64_ID     0xC4000004ULL
#define PSCI_FEATURES_ID             0x8400000AULL
#define PSCI_MEM_PROTECT_ID          0x84000013ULL
#define ARM_STD_HVC_VERSION_ID       0x8400FF03ULL
#define HHEE_HVC_VERSION_ID          0xC9000000ULL
#define HHEE_HCR_EL2_ID              0xC9000002ULL
#define HHEE_VTTBR_EL2_ID            0xC9000003ULL
#define HHEE_PROT_LVL_ID             0xC9000004ULL
#define HHEE_RETURN_STAGE2_INFO_ID   0xC60000FEULL

typedef struct {
  UINT64 X0;
  UINT64 X1;
  UINT64 X2;
  UINT64 X3;
} PROBE_SMCCC_REGS;

typedef UINT64 (*PROBE_READ_FN) (VOID);
typedef VOID   (*PROBE_WRITE_FN) (UINT64 Value);

#define DECL_READ_REG(Name)   UINT64 ProbeRead_##Name (VOID)
#define DECL_WRITE_REG(Name)  VOID   ProbeWrite_##Name (UINT64 Value)

DECL_READ_REG (CurrentEL);
DECL_READ_REG  (DAIF);
DECL_WRITE_REG (DAIF);
DECL_READ_REG (MIDR_EL1);
DECL_READ_REG (MPIDR_EL1);
DECL_READ_REG (CTR_EL0);
DECL_READ_REG (ID_AA64PFR0);
DECL_READ_REG (ID_AA64PFR1);
DECL_READ_REG (ID_AA64DFR0);
DECL_READ_REG (ID_AA64ISAR0);
DECL_READ_REG (ID_AA64ISAR1);
DECL_READ_REG (ID_AA64MMFR0);
DECL_READ_REG (ID_AA64MMFR1);
DECL_READ_REG (ID_AA64MMFR2);

DECL_READ_REG  (CNTFRQ_EL0);
DECL_READ_REG  (CNTPCT_EL0);
DECL_READ_REG  (CNTVCT_EL0);
DECL_READ_REG  (CNTKCTL_EL1);
DECL_WRITE_REG (CNTKCTL_EL1);
DECL_READ_REG  (CNTP_CTL_EL0);
DECL_WRITE_REG (CNTP_CTL_EL0);
DECL_READ_REG  (CNTV_CTL_EL0);
DECL_WRITE_REG (CNTV_CTL_EL0);
DECL_READ_REG  (CNTP_TVAL_EL0);
DECL_WRITE_REG (CNTP_TVAL_EL0);
DECL_READ_REG  (CNTV_TVAL_EL0);
DECL_WRITE_REG (CNTV_TVAL_EL0);

DECL_READ_REG  (ACTLR_EL1);
DECL_WRITE_REG (ACTLR_EL1);
DECL_READ_REG  (CPACR_EL1);
DECL_WRITE_REG (CPACR_EL1);
DECL_READ_REG  (CONTEXTIDR_EL1);
DECL_WRITE_REG (CONTEXTIDR_EL1);
DECL_READ_REG  (AMCFGR_EL0);
DECL_READ_REG  (AMCNTENSET0_EL0);
DECL_READ_REG  (PMCR_EL0);
DECL_WRITE_REG (PMCR_EL0);
DECL_READ_REG  (PMCNTENSET_EL0);
DECL_WRITE_REG (PMCNTENSET_EL0);
DECL_READ_REG  (PMCEID0_EL0);
DECL_READ_REG  (PMCCNTR_EL0);
DECL_READ_REG  (PMUSERENR_EL0);
DECL_WRITE_REG (PMUSERENR_EL0);
DECL_READ_REG  (MDSCR_EL1);
DECL_WRITE_REG (MDSCR_EL1);
DECL_WRITE_REG (OSLAR_EL1);
DECL_READ_REG  (OSLSR_EL1);
DECL_READ_REG  (DBGBVR0_EL1);
DECL_WRITE_REG (DBGBVR0_EL1);
DECL_READ_REG  (DBGBCR0_EL1);
DECL_WRITE_REG (DBGBCR0_EL1);
DECL_READ_REG  (DBGWVR0_EL1);
DECL_WRITE_REG (DBGWVR0_EL1);
DECL_READ_REG  (DBGWCR0_EL1);
DECL_WRITE_REG (DBGWCR0_EL1);

DECL_READ_REG  (ICC_PMR_EL1);
DECL_WRITE_REG (ICC_PMR_EL1);
DECL_READ_REG  (ICC_BPR1_EL1);
DECL_WRITE_REG (ICC_BPR1_EL1);
DECL_READ_REG  (ICC_CTLR_EL1);
DECL_WRITE_REG (ICC_CTLR_EL1);
DECL_READ_REG  (ICC_SRE_EL1);
DECL_WRITE_REG (ICC_SRE_EL1);
DECL_READ_REG  (ICC_IGRPEN1_EL1);
DECL_WRITE_REG (ICC_IGRPEN1_EL1);
DECL_READ_REG  (ICC_IAR1_EL1);
DECL_WRITE_REG (ICC_EOIR1_EL1);
DECL_WRITE_REG (ICC_SGI1R_EL1);
DECL_READ_REG  (PAR_EL1);

DECL_READ_REG  (SCTLR_EL1);
DECL_WRITE_REG (SCTLR_EL1);
DECL_READ_REG  (TTBR0_EL1);
DECL_WRITE_REG (TTBR0_EL1);
DECL_READ_REG  (TTBR1_EL1);
DECL_WRITE_REG (TTBR1_EL1);
DECL_READ_REG  (TCR_EL1);
DECL_WRITE_REG (TCR_EL1);
DECL_READ_REG  (MAIR_EL1);
DECL_WRITE_REG (MAIR_EL1);
DECL_READ_REG  (VBAR_EL1);
DECL_WRITE_REG (VBAR_EL1);

VOID   ProbeTlbiVmalle1   (VOID);
VOID   ProbeTlbiVmalle1is (VOID);
VOID   ProbeTlbiVale1     (UINT64 VaPage);
VOID   ProbeTlbiVale1Is   (UINT64 VaPage);
VOID   ProbeTlbiVae1Is    (UINT64 VaPage);
VOID   ProbeAtS1E1R       (UINT64 Va);
VOID   ProbeDcZva         (UINT64 Va);
VOID   ProbeDcCvac        (UINT64 Va);
UINT32 ProbeReadMmio32    (UINTN Address);
UINT64 ProbeReadMmio64    (UINTN Address);
VOID   ProbeHvcCall       (IN OUT PROBE_SMCCC_REGS *Regs);
VOID   ProbeSmcCall       (IN OUT PROBE_SMCCC_REGS *Regs);

STATIC volatile BOOLEAN mProbeActive    = FALSE;
STATIC volatile BOOLEAN mProbeFaulted   = FALSE;
STATIC volatile BOOLEAN mProbeSError    = FALSE;
STATIC volatile UINT64  mProbeEsr       = 0;
STATIC volatile UINT64  mProbeFar       = 0;
STATIC volatile UINT64  mProbeSErrorEsr = 0;

STATIC
VOID
ProbePrint (
  IN CONST CHAR8 *Format,
  ...
  )
{
  CHAR8   Buffer[160];
  VA_LIST Marker;
  UINTN   Length;

  VA_START (Marker, Format);
  Length = AsciiVSPrint (Buffer, sizeof (Buffer), Format, Marker);
  VA_END (Marker);

  SerialPortWrite ((UINT8 *)Buffer, Length);
}

STATIC
VOID
ClearFrameBufferConsole (
  VOID
  )
{
  EFI_MEMORY_REGION_DESCRIPTOR FbRegion;

  ZeroMem (&FbRegion, sizeof (FbRegion));
  LocateMemoryRegionByName ("Display Reserved", &FbRegion);
  if (FbRegion.Address == 0 || FbRegion.Length < 8) {
    LocateMemoryRegionByName ("Display_Reserved", &FbRegion);
  }
  if (FbRegion.Address == 0 || FbRegion.Length < 8) {
    return;
  }

  // Clear pixels and reset FrameBufferSerialPortLib cursor stored in last 8 bytes.
  ZeroMem ((VOID *)(UINTN)FbRegion.Address, (UINTN)FbRegion.Length);
  WriteBackInvalidateDataCacheRange ((VOID *)(UINTN)FbRegion.Address, (UINTN)FbRegion.Length);
}

STATIC
VOID
EFIAPI
ProbeSyncExceptionHandler (
  IN     EFI_EXCEPTION_TYPE ExceptionType,
  IN OUT EFI_SYSTEM_CONTEXT SystemContext
  )
{
  if (mProbeActive) {
    mProbeFaulted = TRUE;
    mProbeEsr     = SystemContext.SystemContextAArch64->ESR;
    mProbeFar     = SystemContext.SystemContextAArch64->FAR;
    SystemContext.SystemContextAArch64->ELR += 4;
    return;
  }

  ProbePrint (
    "\r\n[UNEXPECTED SYNC] ELR=0x%lx ESR=0x%lx FAR=0x%lx\r\n",
    SystemContext.SystemContextAArch64->ELR,
    SystemContext.SystemContextAArch64->ESR,
    SystemContext.SystemContextAArch64->FAR
    );
  CpuDeadLoop ();
}

STATIC
VOID
EFIAPI
ProbeSErrorHandler (
  IN     EFI_EXCEPTION_TYPE ExceptionType,
  IN OUT EFI_SYSTEM_CONTEXT SystemContext
  )
{
  mProbeSError    = TRUE;
  mProbeSErrorEsr = SystemContext.SystemContextAArch64->ESR;
}

STATIC
VOID
ProbeBegin (
  VOID
  )
{
  mProbeFaulted   = FALSE;
  mProbeSError    = FALSE;
  mProbeEsr       = 0;
  mProbeFar       = 0;
  mProbeSErrorEsr = 0;
  MemoryFence ();
  mProbeActive    = TRUE;
  MemoryFence ();
}

STATIC
VOID
ProbeEnd (
  VOID
  )
{
  MemoryFence ();
  mProbeActive = FALSE;
  MemoryFence ();
}

STATIC
BOOLEAN
ReadSysRegSilent (
  IN  PROBE_READ_FN  ReadFn,
  OUT UINT64        *ValueOut,
  OUT UINT32        *EcOut,
  OUT UINT32        *IssOut
  )
{
  UINT64 Value;

  ProbeBegin ();
  Value = ReadFn ();
  ProbeEnd ();

  if (mProbeFaulted) {
    *EcOut  = (UINT32)((mProbeEsr >> 26) & 0x3F);
    *IssOut = (UINT32)(mProbeEsr & 0x1FFFFFF);
    return FALSE;
  }

  *ValueOut = Value;
  return TRUE;
}

STATIC
VOID
FormatRegToken (
  OUT CHAR8         *Buf,
  IN  UINTN          BufSize,
  IN  CONST CHAR8   *Name,
  IN  PROBE_READ_FN  ReadFn,
  OUT UINT64        *ValueOut OPTIONAL
  )
{
  UINT64 Val = 0;
  UINT32 Ec  = 0;
  UINT32 Iss = 0;

  if (ReadSysRegSilent (ReadFn, &Val, &Ec, &Iss)) {
    if (ValueOut != NULL) {
      *ValueOut = Val;
    }
    if (mProbeSError) {
      AsciiSPrint (Buf, BufSize, "%a=%016lx!SE", Name, Val);
    } else {
      AsciiSPrint (Buf, BufSize, "%a=%016lx", Name, Val);
    }
  } else {
    AsciiSPrint (Buf, BufSize, "%a=FLT(EC=%02x)", Name, Ec);
  }
}

STATIC
VOID
PrintRegPair (
  IN  CONST CHAR8   *NameA,
  IN  PROBE_READ_FN  FnA,
  OUT UINT64        *OutA OPTIONAL,
  IN  CONST CHAR8   *NameB,
  IN  PROBE_READ_FN  FnB,
  OUT UINT64        *OutB OPTIONAL
  )
{
  CHAR8 A[42];
  CHAR8 B[42];

  FormatRegToken (A, sizeof (A), NameA, FnA, OutA);
  FormatRegToken (B, sizeof (B), NameB, FnB, OutB);
  ProbePrint ("%-38a %a\r\n", A, B);
}

STATIC
VOID
FormatRwToken (
  OUT CHAR8          *Buf,
  IN  UINTN           BufSize,
  IN  CONST CHAR8    *Name,
  IN  PROBE_READ_FN   ReadFn,
  IN  PROBE_WRITE_FN  WriteFn,
  OUT UINT64         *ValueOut OPTIONAL
  )
{
  UINT64 Val = 0;
  UINT32 Ec  = 0;
  UINT32 Iss = 0;

  if (!ReadSysRegSilent (ReadFn, &Val, &Ec, &Iss)) {
    AsciiSPrint (Buf, BufSize, "%a=RD-FLT(%02x)", Name, Ec);
    return;
  }

  if (ValueOut != NULL) {
    *ValueOut = Val;
  }

  ProbeBegin ();
  WriteFn (Val);
  ProbeEnd ();

  if (mProbeFaulted) {
    AsciiSPrint (Buf, BufSize, "%a=%lx WR-FLT(%02x)", Name, Val, (UINT32)((mProbeEsr >> 26) & 0x3F));
  } else if (mProbeSError) {
    AsciiSPrint (Buf, BufSize, "%a=%lx WR-SE", Name, Val);
  } else {
    AsciiSPrint (Buf, BufSize, "%a=%lx RW-OK", Name, Val);
  }
}

STATIC
VOID
PrintRwPair (
  IN  CONST CHAR8    *NameA,
  IN  PROBE_READ_FN   RdA,
  IN  PROBE_WRITE_FN  WrA,
  IN  CONST CHAR8    *NameB,
  IN  PROBE_READ_FN   RdB,
  IN  PROBE_WRITE_FN  WrB
  )
{
  CHAR8 A[42];
  CHAR8 B[42];

  FormatRwToken (A, sizeof (A), NameA, RdA, WrA, NULL);
  FormatRwToken (B, sizeof (B), NameB, RdB, WrB, NULL);
  ProbePrint ("%-40a %a\r\n", A, B);
}

#if 0 // Only used by disabled sec. 8 same-value write tests (verified OK)
STATIC
VOID
TryAnnouncedWrite (
  IN CONST CHAR8    *Name,
  IN PROBE_READ_FN   ReadFn,
  IN PROBE_WRITE_FN  WriteFn
  )
{
  UINT64 Val = 0;
  UINT32 Ec  = 0;
  UINT32 Iss = 0;

  if (!ReadSysRegSilent (ReadFn, &Val, &Ec, &Iss)) {
    ProbePrint ("WR %-10a: RD-FLT EC=0x%02x\r\n", Name, Ec);
    return;
  }

  ProbePrint ("WR %-10a=%016lx -> ", Name, Val);
  ProbeBegin ();
  WriteFn (Val);
  ProbeEnd ();

  if (mProbeFaulted) {
    ProbePrint ("FAULT EC=0x%02x ISS=0x%x\r\n", (UINT32)((mProbeEsr >> 26) & 0x3F), (UINT32)(mProbeEsr & 0x1FFFFFF));
  } else if (mProbeSError) {
    ProbePrint ("OK (SERR 0x%lx)\r\n", mProbeSErrorEsr);
  } else {
    ProbePrint ("OK\r\n");
  }
}
#endif

STATIC
VOID
TrySmcccCall (
  IN  CONST CHAR8 *Kind,
  IN  BOOLEAN      UseSmc,
  IN  CONST CHAR8 *Name,
  IN  UINT64       Fid,
  IN  UINT64       Arg1,
  OUT UINT64      *Ret0 OPTIONAL
  )
{
  PROBE_SMCCC_REGS Regs;

  Regs.X0 = Fid;
  Regs.X1 = Arg1;
  Regs.X2 = 0;
  Regs.X3 = 0;

  ProbePrint ("%a %-13a: ", Kind, Name);
  ProbeBegin ();
  if (UseSmc) {
    ProbeSmcCall (&Regs);
  } else {
    ProbeHvcCall (&Regs);
  }
  ProbeEnd ();

  if (mProbeFaulted) {
    ProbePrint (
      "FAULT EC=0x%02x ISS=0x%x\r\n",
      (UINT32)((mProbeEsr >> 26) & 0x3F),
      (UINT32)(mProbeEsr & 0x1FFFFFF)
      );
    return;
  }

  if (Ret0 != NULL) {
    *Ret0 = Regs.X0;
  }

  ProbePrint ("x0=0x%lx x1=0x%lx\r\n", Regs.X0, Regs.X1);
}

STATIC
VOID
FormatMmio32 (
  OUT CHAR8       *Buf,
  IN  UINTN        BufSize,
  IN  CONST CHAR8 *Name,
  IN  UINTN        Address
  )
{
  UINT32 Val;

  ProbeBegin ();
  Val = ProbeReadMmio32 (Address);
  ProbeEnd ();

  if (mProbeFaulted) {
    AsciiSPrint (Buf, BufSize, "%a=FLT(%02x)", Name, (UINT32)((mProbeEsr >> 26) & 0x3F));
  } else {
    AsciiSPrint (Buf, BufSize, "%a=%08x", Name, Val);
  }
}

STATIC
VOID
DumpMemMapSummary (
  VOID
  )
{
  EFI_STATUS             Status;
  UINTN                  MapSize = 0;
  EFI_MEMORY_DESCRIPTOR *Map     = NULL;
  UINTN                  MapKey;
  UINTN                  DescSize;
  UINT32                 DescVer;
  UINT64                 ConvBytes = 0;
  UINT64                 MaxPhys   = 0;
  UINTN                  ConvCount = 0;
  UINTN                  TotalCount;
  UINTN                  Idx;

  Status = gBS->GetMemoryMap (&MapSize, Map, &MapKey, &DescSize, &DescVer);
  if (Status != EFI_BUFFER_TOO_SMALL) {
    ProbePrint ("MemMap: GetSize failed %r\r\n", Status);
    return;
  }

  MapSize += 2 * DescSize;
  Map = AllocatePool (MapSize);
  if (Map == NULL) {
    ProbePrint ("MemMap: OOM\r\n");
    return;
  }

  Status = gBS->GetMemoryMap (&MapSize, Map, &MapKey, &DescSize, &DescVer);
  if (EFI_ERROR (Status)) {
    FreePool (Map);
    ProbePrint ("MemMap: GetMap failed %r\r\n", Status);
    return;
  }

  TotalCount = MapSize / DescSize;
  for (Idx = 0; Idx < TotalCount; Idx++) {
    EFI_MEMORY_DESCRIPTOR *D = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)Map + Idx * DescSize);
    UINT64                 End = D->PhysicalStart + EFI_PAGES_TO_SIZE (D->NumberOfPages);
    if (D->Type == EfiConventionalMemory) {
      ConvBytes += EFI_PAGES_TO_SIZE (D->NumberOfPages);
      ConvCount++;
      if (End > MaxPhys) {
        MaxPhys = End;
      }
    }
  }

  ProbePrint (
    "MemMap: descs=%u conv=%u (%lu MiB) maxConv=0x%lx\r\n",
    (UINT32)TotalCount,
    (UINT32)ConvCount,
    ConvBytes >> 20,
    MaxPhys
    );
#if 0 // Full descriptor dump verified (55 descs, maxConv=0x1C0000000); disabled for screen space
  // Full descriptor dump: Windows (winload/ntoskrnl) consumes exactly
  // this map after ExitBootServices, so holes/overlaps/zero-length
  // descriptors and >4GiB (rank1) ranges must be visible on screen.
  for (Idx = 0; Idx < TotalCount; Idx++) {
    EFI_MEMORY_DESCRIPTOR *D = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)Map + Idx * DescSize);

    ProbePrint (
      "MM %u t=%u a=0x%lx p=%lu attr=0x%lx\r\n",
      (UINT32)Idx,
      (UINT32)D->Type,
      D->PhysicalStart,
      D->NumberOfPages,
      D->Attribute
      );
  }
#endif
  FreePool (Map);
}

#if 0 // Verified consistent (Aff1=0..7, ProcNo 0..7, LAST only on frame 7)
STATIC
VOID
DumpGicrFrames (
  IN UINTN GicrBase
  )
{
  UINTN Idx;

  // GICR frames are 0x20000 apart (fdt redistributor-stride). TYPER
  // packs Aff3..Aff0 at bits [63:56]..[39:32]; a valid discovery range
  // ends with the frame whose TYPER Last bit (bit 4 of the low word
  // per GICv3 spec layout used by Windows) is set. Raw values are
  // printed so Affinity-vs-MADT mismatches can be spotted by eye.
  for (Idx = 0; Idx < 8; Idx++) {
    UINT64 Typer = 0;

    ProbeBegin ();
    Typer = ProbeReadMmio64 (GicrBase + Idx * 0x20000 + 0x0008);
    ProbeEnd ();
    if (mProbeFaulted) {
      ProbePrint ("GICR%u TYPER=FLT(EC=0x%02x)\r\n", (UINT32)Idx, (UINT32)((mProbeEsr >> 26) & 0x3F));
    } else {
      ProbePrint (
        "GICR%u TYPER=0x%016lx Aff=%lx/%lx/%lx/%lx\r\n",
        (UINT32)Idx,
        Typer,
        (Typer >> 56) & 0xFF,
        (Typer >> 48) & 0xFF,
        (Typer >> 40) & 0xFF,
        (Typer >> 32) & 0xFF
        );
    }
  }
}
#endif

#if 0 // Verified: SCBAKDATA7 decodes 6 GiB, rank1 RW works at 0x100000000..0x1C0000000
STATIC
VOID
DumpSctrlDdrAndRank1 (
  VOID
  )
{
  UINT32 BakData7;
  UINT32 Orig0;
  UINT32 Orig1;
  UINT32 Read0;
  UINT32 Read1;

  // SCTRL SCBAKDATA7 (0xFFF0A428): bits[15:8] = total_MiB>>10 per xloader.
  BakData7 = ProbeReadMmio32 (0xFFF0A428);
  ProbePrint (
    "SCTRL SCBAKDATA7=0x%08x (&FF=%lu GiB, &F=%lu GiB)\r\n",
    BakData7,
    (UINT64)((BakData7 >> 8) & 0xFF),
    (UINT64)((BakData7 >> 8) & 0xF)
    );

  // Rank0/rank1 gap + rank1 accessibility under the HHEE stage-2
  // hypervisor: read-modify-write-restore two words at the start of
  // rank1 (0x100000000) and the top page of rank1 on a 6 GiB unit
  // (0x1C0000000-0x1000). Original values are restored before return.
  ProbeBegin ();
  Orig0 = ProbeReadMmio32 (0x100000000ULL + 0x1000);
  Orig1 = ProbeReadMmio32 (0x1C0000000ULL - 0x1000);
  ProbeEnd ();
  if (mProbeFaulted) {
    ProbePrint ("RANK1 rd FLT EC=0x%02x\r\n", (UINT32)((mProbeEsr >> 26) & 0x3F));
    return;
  }
  ProbeBegin ();
  *(volatile UINT32 *)(UINTN)(0x100000000ULL + 0x1000) = 0x4B495231U; // "KIR1"
  *(volatile UINT32 *)(UINTN)(0x1C0000000ULL - 0x1000) = 0x4B495232U; // "KIR2"
  ProbeEnd ();
  ProbeBegin ();
  Read0 = ProbeReadMmio32 (0x100000000ULL + 0x1000);
  Read1 = ProbeReadMmio32 (0x1C0000000ULL - 0x1000);
  ProbeEnd ();
  if (mProbeFaulted) {
    ProbePrint ("RANK1 rb FLT EC=0x%02x\r\n", (UINT32)((mProbeEsr >> 26) & 0x3F));
    return;
  }
  ProbePrint (
    "RANK1 rw: lo=%08x (orig %08x) hi=%08x (orig %08x)%a\r\n",
    Read0,
    Orig0,
    Read1,
    Orig1,
    mProbeFaulted ? " FLT" : ""
    );
  ProbeBegin ();
  *(volatile UINT32 *)(UINTN)(0x100000000ULL + 0x1000) = Orig0;
  *(volatile UINT32 *)(UINTN)(0x1C0000000ULL - 0x1000) = Orig1;
  ProbeEnd ();
  WriteBackInvalidateDataCacheRange ((VOID *)(UINTN)(0x100000000ULL + 0x1000), 4);
  WriteBackInvalidateDataCacheRange ((VOID *)(UINTN)(0x1C0000000ULL - 0x1000), 4);
}
#endif

STATIC
VOID
DumpInstalledAcpiTables (
  IN EFI_SYSTEM_TABLE *SystemTable
  )
{
  UINTN                                         Index;
  EFI_ACPI_6_6_ROOT_SYSTEM_DESCRIPTION_POINTER *Rsdp = NULL;
  EFI_ACPI_DESCRIPTION_HEADER                  *Xsdt;
  UINT64                                       *Entries;
  UINTN                                         Count;

  for (Index = 0; Index < SystemTable->NumberOfTableEntries; Index++) {
    if (CompareGuid (&SystemTable->ConfigurationTable[Index].VendorGuid, &gEfiAcpi20TableGuid)) {
      Rsdp = (EFI_ACPI_6_6_ROOT_SYSTEM_DESCRIPTION_POINTER *)SystemTable->ConfigurationTable[Index].VendorTable;
      break;
    }
  }

  if (Rsdp == NULL) {
    ProbePrint ("ACPI: RSDP 2.0 NOT FOUND\r\n");
    return;
  }

  Xsdt = (EFI_ACPI_DESCRIPTION_HEADER *)(UINTN)Rsdp->XsdtAddress;
  if (Xsdt == NULL || Xsdt->Length < sizeof (EFI_ACPI_DESCRIPTION_HEADER)) {
    ProbePrint ("ACPI: RSDP=%p XSDT=INVALID\r\n", Rsdp);
    return;
  }

  Entries = (UINT64 *)((UINT8 *)Xsdt + sizeof (EFI_ACPI_DESCRIPTION_HEADER));
  Count   = (Xsdt->Length - sizeof (EFI_ACPI_DESCRIPTION_HEADER)) / sizeof (UINT64);
  ProbePrint ("ACPI: RSDP=%p XSDT=%p cnt=%u:", Rsdp, Xsdt, (UINT32)Count);

  for (Index = 0; Index < Count; Index++) {
    EFI_ACPI_DESCRIPTION_HEADER *Hdr = (EFI_ACPI_DESCRIPTION_HEADER *)(UINTN)Entries[Index];
    CHAR8                        Sig[5];
    UINT8                        Sum;

    if (Hdr == NULL) {
      continue;
    }
    CopyMem (Sig, &Hdr->Signature, 4);
    Sig[4] = '\0';
    Sum = CalculateSum8 ((UINT8 *)Hdr, Hdr->Length);
    ProbePrint (" %a(r%u,%a)", Sig, Hdr->Revision, (Sum == 0) ? "ok" : "BAD");
  }
  ProbePrint ("\r\n");

  for (Index = 0; Index < Count; Index++) {
    EFI_ACPI_DESCRIPTION_HEADER *Hdr = (EFI_ACPI_DESCRIPTION_HEADER *)(UINTN)Entries[Index];
    if (Hdr != NULL && Hdr->Signature == EFI_ACPI_6_6_FIXED_ACPI_DESCRIPTION_TABLE_SIGNATURE) {
      EFI_ACPI_6_6_FIXED_ACPI_DESCRIPTION_TABLE *Fadt =
        (EFI_ACPI_6_6_FIXED_ACPI_DESCRIPTION_TABLE *)Hdr;
      if (Fadt->XDsdt != 0) {
        EFI_ACPI_DESCRIPTION_HEADER *Dsdt = (EFI_ACPI_DESCRIPTION_HEADER *)(UINTN)Fadt->XDsdt;
        CHAR8                        DSig[5];
        CopyMem (DSig, &Dsdt->Signature, 4);
        DSig[4] = '\0';
        ProbePrint (
          "FADT: ArmArch=0x%x XDsdt=0x%lx -> %a(r%u len=%u %a)\r\n",
          Fadt->ArmBootArch,
          Fadt->XDsdt,
          DSig,
          Dsdt->Revision,
          Dsdt->Length,
          (CalculateSum8 ((UINT8 *)Dsdt, Dsdt->Length) == 0) ? "ok" : "BAD"
          );
      } else {
        ProbePrint ("FADT: ArmArch=0x%x Dsdt=0x%x XDsdt=0 (NO DSDT!)\r\n", Fadt->ArmBootArch, Fadt->Dsdt);
      }
    }
  }
}

//
// GICR redistributor SGI-frame register offsets (frame base = GicrBase + cpu*0x20000,
// SGI window at +0x10000): ISENABLERn +0x100, ICENABLERn +0x180,
// ISPENDRn +0x200, ICPENDRn +0x280. INTID 32..63 live in the "1" registers.
//
#define GICR_ISENABLER0_OFF  0x10100
#define GICR_ISENABLER1_OFF  0x10104
#define GICR_ICENABLER0_OFF  0x10180
#define GICR_ICENABLER1_OFF  0x10184
#define GICR_ISPENDR0_OFF    0x10200
#define GICR_ISPENDR1_OFF    0x10204
#define GICR_ICPENDR0_OFF    0x10280
#define GICR_ICPENDR1_OFF    0x10284

STATIC
UINT32
ProbeMmioRead32 (
  IN UINTN Address
  )
{
  ProbeBegin ();
  UINT32 Val = ProbeReadMmio32 (Address);
  ProbeEnd ();
  return Val;
}

STATIC
VOID
ProbeMmioWrite32 (
  IN UINTN Address,
  IN UINT32 Value
  )
{
  ProbeBegin ();
  *(volatile UINT32 *)(UINTN)Address = Value;
  ProbeEnd ();
}

//
// Timer interrupt delivery: program a 5 ms CNTV (PPI11/INTID43) and
// CNTP (PPI14/INTID46) expiry with IRQs masked, then poll the
// redistributor pending bits and acknowledge via ICC_IAR1_EL1.
// Counter increments were already proven in UEFI; this proves the
// compare-match asserts an interrupt under the HHEE TRVM trap path,
// which is what winload/kernel actually depend on.
//
STATIC
VOID
ProbeTimerDelivery (
  IN UINTN GicrBase
  )
{
  UINTN  IsenablerAddr;
  UINTN  IsendrAddr;
  UINTN  IcpendrAddr;
  UINT32 BitMask;
  UINT32 ExpectedIntId;
  UINT64 SavedCtl;
  UINT64 SavedTval;
  UINT64 DaifOrig;
  UINT64 Deadline;
  UINT64 Start;
  UINT32 Pend;
  UINT32 Iar;
  UINT8  Idx;

  for (Idx = 0; Idx < 2; Idx++) {
    BOOLEAN IsVirtual = (Idx == 0);

    if (IsVirtual) {
      BitMask        = BIT11;
      ExpectedIntId  = 43;
      IsenablerAddr  = GicrBase + GICR_ISENABLER1_OFF;
      IsendrAddr     = GicrBase + GICR_ISPENDR1_OFF;
      IcpendrAddr    = GicrBase + GICR_ICPENDR1_OFF;
      SavedCtl       = ProbeRead_CNTV_CTL_EL0 ();
      SavedTval      = ProbeRead_CNTV_TVAL_EL0 ();
    } else {
      BitMask        = BIT14;
      ExpectedIntId  = 46;
      IsenablerAddr  = GicrBase + GICR_ISENABLER1_OFF;
      IsendrAddr     = GicrBase + GICR_ISPENDR1_OFF;
      IcpendrAddr    = GicrBase + GICR_ICPENDR1_OFF;
      SavedCtl       = ProbeRead_CNTP_CTL_EL0 ();
      SavedTval      = ProbeRead_CNTP_TVAL_EL0 ();
    }

    ProbePrint (
      "%a timer: saved CTL=%lx TVAL=%lx\r\n",
      IsVirtual ? "CNTV" : "CNTP",
      SavedCtl,
      SavedTval
      );

    // Enable this PPI in the redistributor (remember prior state via ISENABLER read)
    {
      UINT32 OrigEnable = ProbeMmioRead32 (IsenablerAddr);

      ProbeMmioWrite32 (IsenablerAddr, BitMask);
      ProbeMmioWrite32 (IcpendrAddr, BitMask);

      // Mask IRQ delivery to the CPU while polling pending state
      DaifOrig = ProbeRead_DAIF ();
      ProbeBegin ();
      ProbeWrite_DAIF (DaifOrig | 0x80);
      ProbeEnd ();

      // Program 5 ms expiry: disable, load TVAL, enable+unmask
      ProbeBegin ();
      if (IsVirtual) {
        ProbeWrite_CNTV_CTL_EL0 (0);
        ProbeWrite_CNTV_TVAL_EL0 (9600);
        ProbeWrite_CNTV_CTL_EL0 (1);
      } else {
        ProbeWrite_CNTP_CTL_EL0 (0);
        ProbeWrite_CNTP_TVAL_EL0 (9600);
        ProbeWrite_CNTP_CTL_EL0 (1);
      }
      ProbeEnd ();

      if (mProbeFaulted) {
        ProbePrint (
          "  %a prog FLT EC=0x%02x\r\n",
          IsVirtual ? "CNTV" : "CNTP",
          (UINT32)((mProbeEsr >> 26) & 0x3F)
          );
      } else {
        Start    = ProbeRead_CNTPCT_EL0 ();
        Deadline = Start + 192000; // 100 ms at 1920000 Hz
        Pend     = 0;
        while (ProbeRead_CNTPCT_EL0 () < Deadline) {
          if ((ProbeMmioRead32 (IsendrAddr) & BitMask) != 0) {
            Pend = 1;
            break;
          }
        }

        Iar = 1023;
        if (Pend != 0) {
          ProbeBegin ();
          Iar = (UINT32)ProbeRead_ICC_IAR1_EL1 ();
          ProbeEnd ();
          if (!mProbeFaulted && (Iar != 1023)) {
            ProbeBegin ();
            ProbeWrite_ICC_EOIR1_EL1 (Iar);
            ProbeEnd ();
          }
        }

        ProbePrint (
          "  %a pend=%a IAR=%u (expect %u) %a\r\n",
          IsVirtual ? "CNTV" : "CNTP",
          Pend ? "YES" : "NO",
          Iar,
          ExpectedIntId,
          mProbeFaulted ? "FLT" : "OK"
          );
      }

      // Restore timer + GICR enable + DAIF
      ProbeBegin ();
      if (IsVirtual) {
        ProbeWrite_CNTV_CTL_EL0 (0);
        ProbeWrite_CNTV_TVAL_EL0 (SavedTval);
        ProbeWrite_CNTV_CTL_EL0 (SavedCtl);
      } else {
        ProbeWrite_CNTP_CTL_EL0 (0);
        ProbeWrite_CNTP_TVAL_EL0 (SavedTval);
        ProbeWrite_CNTP_CTL_EL0 (SavedCtl);
      }
      ProbeEnd ();
      if ((OrigEnable & BitMask) == 0) {
        ProbeMmioWrite32 (GicrBase + GICR_ICENABLER1_OFF, BitMask);
      }
      ProbeMmioWrite32 (IcpendrAddr, BitMask);
      ProbeBegin ();
      ProbeWrite_DAIF (DaifOrig);
      ProbeEnd ();
    }
  }
}

//
// ICC system-register write-back + SGI0 self-delivery.
// SGI1R encoding (irq-gic-v3.h): TargetList[15:0], Aff1[23:16],
// SGI_ID[27:24], Aff2[39:32], IRM[40], Aff3[55:48]. Boot core has
// MPIDR Aff3..Aff0 = 0, so SGI0-to-self is TargetList bit0 only.
//
STATIC
VOID
ProbeIccSgi (
  IN UINTN GicrBase
  )
{
  PrintRwPair ("ICC_PMR",  ProbeRead_ICC_PMR_EL1,  ProbeWrite_ICC_PMR_EL1,
               "ICC_CTLR", ProbeRead_ICC_CTLR_EL1, ProbeWrite_ICC_CTLR_EL1);
  PrintRwPair ("ICC_SRE",  ProbeRead_ICC_SRE_EL1,  ProbeWrite_ICC_SRE_EL1,
               "ICC_IGRP", ProbeRead_ICC_IGRPEN1_EL1, ProbeWrite_ICC_IGRPEN1_EL1);
  {
    CHAR8 Bpr[48];

    FormatRwToken (Bpr, sizeof (Bpr), "ICC_BPR1", ProbeRead_ICC_BPR1_EL1, ProbeWrite_ICC_BPR1_EL1, NULL);
    ProbePrint ("%a\r\n", Bpr);
  }

  {
    UINTN  IsenablerAddr = GicrBase + GICR_ISENABLER0_OFF;
    UINTN  IsendrAddr    = GicrBase + GICR_ISPENDR0_OFF;
    UINTN  IcpendrAddr   = GicrBase + GICR_ICPENDR0_OFF;
    UINT32 OrigEnable    = ProbeMmioRead32 (IsenablerAddr);
    UINT64 DaifOrig      = ProbeRead_DAIF ();
    UINT64 Deadline;
    UINT32 Pend = 0;
    UINT32 Iar  = 1023;

    ProbeMmioWrite32 (IsenablerAddr, BIT0);
    ProbeMmioWrite32 (IcpendrAddr, BIT0);
    ProbeBegin ();
    ProbeWrite_DAIF (DaifOrig | 0x80);
    ProbeEnd ();

    ProbeBegin ();
    ProbeWrite_ICC_SGI1R_EL1 (1ULL); // SGI0, TargetList={PE0}, Aff1/2/3=0
    ProbeEnd ();
    if (mProbeFaulted) {
      ProbePrint ("SGI1R write FLT EC=0x%02x\r\n", (UINT32)((mProbeEsr >> 26) & 0x3F));
    } else {
      Deadline = ProbeRead_CNTPCT_EL0 () + 192000;
      while (ProbeRead_CNTPCT_EL0 () < Deadline) {
        if ((ProbeMmioRead32 (IsendrAddr) & BIT0) != 0) {
          Pend = 1;
          break;
        }
      }
      if (Pend != 0) {
        ProbeBegin ();
        Iar = (UINT32)ProbeRead_ICC_IAR1_EL1 ();
        ProbeEnd ();
        if (!mProbeFaulted && (Iar != 1023)) {
          ProbeBegin ();
          ProbeWrite_ICC_EOIR1_EL1 (Iar);
          ProbeEnd ();
        }
      }
      ProbePrint (
        "SGI0 pend=%a IAR=%u (expect 0) %a\r\n",
        Pend ? "YES" : "NO",
        Iar,
        mProbeFaulted ? "FLT" : "OK"
        );
    }

    ProbeMmioWrite32 (IcpendrAddr, BIT0);
    if ((OrigEnable & BIT0) == 0) {
      ProbeMmioWrite32 (GicrBase + GICR_ICENABLER0_OFF, BIT0);
    }
    ProbeBegin ();
    ProbeWrite_DAIF (DaifOrig);
    ProbeEnd ();
  }
}

//
// TLBI (IS variants), DC ZVA/CVAC and AT S1E1R with real operands.
// winload/kernel issue these constantly; only VMALLE1/VALE1 with VA 0
// and same-value VA/TCR writes were exercised before.
//
STATIC
VOID
ProbeTlbiDcAt (
  VOID
  )
{
  VOID                 *BufferPtr = AllocatePages (1);
  UINT64               Par;
  UINT32               Word0;

  if (BufferPtr == NULL) {
    ProbePrint ("TLBI/DC/AT: AllocatePages failed\r\n");
    return;
  }
  EFI_PHYSICAL_ADDRESS Buffer = (EFI_PHYSICAL_ADDRESS)(UINTN)BufferPtr;

  SetMem ((VOID *)(UINTN)Buffer, EFI_PAGE_SIZE, 0xAA);

  ProbeBegin ();
  ProbeTlbiVale1Is (Buffer);
  ProbeEnd ();
  ProbePrint (
    "TLBI VALE1IS FLT=%a EC=0x%02x\r\n",
    mProbeFaulted ? "YES" : "NO",
    (UINT32)((mProbeEsr >> 26) & 0x3F)
    );

  ProbeBegin ();
  ProbeTlbiVae1Is (Buffer);
  ProbeEnd ();
  ProbePrint (
    "TLBI VAE1IS FLT=%a EC=0x%02x\r\n",
    mProbeFaulted ? "YES" : "NO",
    (UINT32)((mProbeEsr >> 26) & 0x3F)
    );

  ProbeBegin ();
  ProbeDcZva (Buffer);
  ProbeEnd ();
  Word0 = *(volatile UINT32 *)(UINTN)Buffer;
  ProbePrint (
    "DC ZVA FLT=%a word0=0x%08x (expect 0)\r\n",
    mProbeFaulted ? "YES" : "NO",
    Word0
    );

  ProbeBegin ();
  ProbeDcCvac (Buffer + 64);
  ProbeEnd ();
  ProbePrint (
    "DC CVAC FLT=%a EC=0x%02x\r\n",
    mProbeFaulted ? "YES" : "NO",
    (UINT32)((mProbeEsr >> 26) & 0x3F)
    );

  ProbeBegin ();
  ProbeAtS1E1R (Buffer);
  ProbeEnd ();
  Par = ProbeRead_PAR_EL1 ();
  ProbePrint (
    "AT S1E1R(buf) FLT=%a PAR=0x%lx F=%lu PA=0x%lx\r\n",
    mProbeFaulted ? "YES" : "NO",
    Par,
    Par & 1ULL,
    (Par & ~0xFFFULL) & 0x000FFFFFFFFFF000ULL
    );

  ProbeBegin ();
  ProbeAtS1E1R (0x36500000ULL); // Display Reserved / GOP framebuffer
  ProbeEnd ();
  Par = ProbeRead_PAR_EL1 ();
  ProbePrint (
    "AT S1E1R(FB) FLT=%a PAR=0x%lx F=%lu PA=0x%lx\r\n",
    mProbeFaulted ? "YES" : "NO",
    Par,
    Par & 1ULL,
    (Par & ~0xFFFULL) & 0x000FFFFFFFFFF000ULL
    );

  FreePages (BufferPtr, 1);
}

STATIC
EFI_STATUS
ForceRegisterHandler (
  IN EFI_CPU_ARCH_PROTOCOL       *Cpu,
  IN EFI_EXCEPTION_TYPE           Type,
  IN EFI_CPU_INTERRUPT_HANDLER    Handler
  )
{
  EFI_STATUS Status;

  Status = Cpu->RegisterInterruptHandler (Cpu, Type, Handler);
  if (Status == EFI_ALREADY_STARTED) {
    Cpu->RegisterInterruptHandler (Cpu, Type, NULL);
    Status = Cpu->RegisterInterruptHandler (Cpu, Type, Handler);
  }
  return Status;
}

EFI_STATUS
EFIAPI
CpuProbeDxeEntryPoint (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE *SystemTable
  )
{
  EFI_STATUS             Status;
  EFI_CPU_ARCH_PROTOCOL *Cpu = NULL;
  UINT64                 CurrentEl = 0, Daif = 0;
  UINT64                 CntFrq = 0, Pct1 = 0, Pct2 = 0, Vct1 = 0, Vct2 = 0;
  UINT64                 Pmcr = 0, PmCnt1 = 0, PmCnt2 = 0, Oslsr = 0;
  UINT64                 HcrEl2 = 0, TcrEl1 = 0, Ttbr1 = 0;
  UINTN                  GicdBase = (UINTN)FixedPcdGet64 (PcdGicDistributorBase);
  UINTN                  GicrBase = (UINTN)FixedPcdGet64 (PcdGicRedistributorsBase);
  CHAR8                  T1[32], T2[32], T3[32];
  UINT64                 GicrTyper = 0;
  UINT32                 Ec = 0, Iss = 0;

  SystemTable->BootServices->SetWatchdogTimer (0, 0, 0, NULL);
  ClearFrameBufferConsole ();

  ProbePrint ("=== Kirin 980 CPU / WinPE 19041.662 Probe ===\r\n");

  Status = gBS->LocateProtocol (&gEfiCpuArchProtocolGuid, NULL, (VOID **)&Cpu);
  if (EFI_ERROR (Status)) {
    ProbePrint ("CpuArchProtocol: %r (faults will crash!)\r\n", Status);
  } else {
    EFI_STATUS S1 = ForceRegisterHandler (Cpu, EXCEPT_AARCH64_SYNCHRONOUS_EXCEPTIONS, ProbeSyncExceptionHandler);
    EFI_STATUS S2 = ForceRegisterHandler (Cpu, EXCEPT_AARCH64_SERROR, ProbeSErrorHandler);
    ArmEnableAsynchronousAbort ();
    ProbePrint ("Handlers: Sync=%r SErr=%r (SErr unmasked)\r\n", S1, S2);
  }

  // 1. Core / EL / Feature IDs
  ProbePrint ("-- 1. Core / IDs --\r\n");
  ReadSysRegSilent (ProbeRead_CurrentEL, &CurrentEl, &Ec, &Iss);
  ReadSysRegSilent (ProbeRead_DAIF, &Daif, &Ec, &Iss);
  ProbePrint ("CurrentEL=EL%u (0x%lx)  DAIF=0x%lx\r\n", (UINT32)((CurrentEl >> 2) & 3), CurrentEl, Daif);
  PrintRegPair ("MIDR",   ProbeRead_MIDR_EL1,    NULL, "MPIDR",  ProbeRead_MPIDR_EL1,   NULL);
#if 0 // Verified canonical A55 (r1p0) values; disabled for screen space
  PrintRegPair ("PFR0",   ProbeRead_ID_AA64PFR0, NULL, "PFR1",   ProbeRead_ID_AA64PFR1, NULL);
  PrintRegPair ("DFR0",   ProbeRead_ID_AA64DFR0, NULL, "MMFR0",  ProbeRead_ID_AA64MMFR0,NULL);
  PrintRegPair ("MMFR1",  ProbeRead_ID_AA64MMFR1,NULL, "MMFR2",  ProbeRead_ID_AA64MMFR2,NULL);
  PrintRegPair ("ISAR0",  ProbeRead_ID_AA64ISAR0,NULL, "ISAR1",  ProbeRead_ID_AA64ISAR1,NULL);
#endif

  // 2. Timer / Counter (ntoskrnl bugchecks if CNTFRQ_EL0 == 0)
  ProbePrint ("-- 2. Timer / Counter --\r\n");
  PrintRegPair ("CNTFRQ", ProbeRead_CNTFRQ_EL0, &CntFrq, "CNTKCTL", ProbeRead_CNTKCTL_EL1, NULL);
#if 0 // Verified: PCT/VCT advance at CNTFRQ, CNTP_C=1 CNTV_C=0; superseded by delivery probe (sec. 8)
  PrintRegPair ("CNTP_C", ProbeRead_CNTP_CTL_EL0, NULL,  "CNTV_C",  ProbeRead_CNTV_CTL_EL0, NULL);
  if (ReadSysRegSilent (ProbeRead_CNTPCT_EL0, &Pct1, &Ec, &Iss) &&
      ReadSysRegSilent (ProbeRead_CNTVCT_EL0, &Vct1, &Ec, &Iss)) {
    MicroSecondDelay (10000);
    ReadSysRegSilent (ProbeRead_CNTPCT_EL0, &Pct2, &Ec, &Iss);
    ReadSysRegSilent (ProbeRead_CNTVCT_EL0, &Vct2, &Ec, &Iss);
    ProbePrint (
      "PCT=%lx VCT=%lx | 10ms: dPCT=%lu dVCT=%lu (CNTFRQ=%lu Hz)\r\n",
      Pct1, Vct1, Pct2 - Pct1, Vct2 - Vct1, CntFrq
      );
  } else {
    ProbePrint ("CNTPCT/CNTVCT READ FAULT EC=0x%02x\r\n", Ec);
  }
#endif

#if 0 // Verified RW-OK (AMCFGR/OSLAR/AMCNTENSET0 faults expected, non-fatal); disabled for screen space
  // 3. Windows 10 19041.662 winload/ntoskrnl trap candidates
  ProbePrint ("-- 3. Win10 ARM64 Trap Candidates (RD+WR same) --\r\n");
  PrintRwPair ("ACTLR",   ProbeRead_ACTLR_EL1,      ProbeWrite_ACTLR_EL1,
               "CPACR",   ProbeRead_CPACR_EL1,      ProbeWrite_CPACR_EL1);
  PrintRwPair ("CNTKCTL", ProbeRead_CNTKCTL_EL1,    ProbeWrite_CNTKCTL_EL1,
               "CTXIDR",  ProbeRead_CONTEXTIDR_EL1, ProbeWrite_CONTEXTIDR_EL1);
  PrintRwPair ("PMCR",    ProbeRead_PMCR_EL0,       ProbeWrite_PMCR_EL0,
               "PMUSER",  ProbeRead_PMUSERENR_EL0,  ProbeWrite_PMUSERENR_EL0);
  PrintRegPair ("PMCEID0", ProbeRead_PMCEID0_EL0, NULL, "PMCCNTR", ProbeRead_PMCCNTR_EL0, &PmCnt1);
  if (ReadSysRegSilent (ProbeRead_PMCR_EL0, &Pmcr, &Ec, &Iss)) {
    UINT64 OrigPmcr = Pmcr;
    UINT64 OrigEn   = 0;
    ReadSysRegSilent (ProbeRead_PMCNTENSET_EL0, &OrigEn, &Ec, &Iss);
    ProbeBegin ();
    ProbeWrite_PMCR_EL0 (OrigPmcr | 1ULL);
    ProbeWrite_PMCNTENSET_EL0 (OrigEn | BIT31);
    ProbeEnd ();
    if (!mProbeFaulted) {
      MicroSecondDelay (100);
      ReadSysRegSilent (ProbeRead_PMCCNTR_EL0, &PmCnt2, &Ec, &Iss);
      ProbePrint ("PMCCNTR tick test: %lu -> %lu (delta=%lu)\r\n", PmCnt1, PmCnt2, PmCnt2 - PmCnt1);
      ProbeBegin ();
      ProbeWrite_PMCR_EL0 (OrigPmcr);
      ProbeEnd ();
    } else {
      ProbePrint ("PMU enable FAULT EC=0x%02x\r\n", (UINT32)((mProbeEsr >> 26) & 0x3F));
    }
  }
  PrintRwPair ("MDSCR",   ProbeRead_MDSCR_EL1,   ProbeWrite_MDSCR_EL1,
               "DBGBVR0", ProbeRead_DBGBVR0_EL1, ProbeWrite_DBGBVR0_EL1);
  PrintRwPair ("DBGBCR0", ProbeRead_DBGBCR0_EL1, ProbeWrite_DBGBCR0_EL1,
               "DBGWVR0", ProbeRead_DBGWVR0_EL1, ProbeWrite_DBGWVR0_EL1);
  {
    CHAR8 DbgWcr[42];
    CHAR8 Amcfgr[42];
    FormatRwToken (DbgWcr, sizeof (DbgWcr), "DBGWCR0", ProbeRead_DBGWCR0_EL1, ProbeWrite_DBGWCR0_EL1, NULL);
    FormatRegToken (Amcfgr, sizeof (Amcfgr), "AMCFGR", ProbeRead_AMCFGR_EL0, NULL);
    ProbePrint ("%-40a %a\r\n", DbgWcr, Amcfgr);
  }
  if (ReadSysRegSilent (ProbeRead_OSLSR_EL1, &Oslsr, &Ec, &Iss)) {
    ProbeBegin ();
    ProbeWrite_OSLAR_EL1 ((Oslsr >> 1) & 1ULL);
    ProbeEnd ();
    ProbePrint (
      "OSLSR=%lx OSLAR-WR=%a  AMCNTENSET0=%a\r\n",
      Oslsr,
      mProbeFaulted ? "FLT" : "OK",
      ReadSysRegSilent (ProbeRead_AMCNTENSET0_EL0, &PmCnt1, &Ec, &Iss) ? "OK" : "FLT(ok-on-Win10)"
      );
  } else {
    ProbePrint ("OSLSR=RD-FLT EC=0x%02x\r\n", Ec);
  }
#endif

  // 4. GICv3 SysRegs & MMIO
  ProbePrint ("-- 4. GICv3 SysRegs & MMIO --\r\n");
#if 0 // Verified read values; write-back coverage moved to sec. 9 (ICC/SGI)
  PrintRegPair ("ICC_SRE",  ProbeRead_ICC_SRE_EL1,     NULL, "ICC_PMR",  ProbeRead_ICC_PMR_EL1,     NULL);
  PrintRegPair ("ICC_CTLR", ProbeRead_ICC_CTLR_EL1,    NULL, "ICC_BPR1", ProbeRead_ICC_BPR1_EL1,    NULL);
  PrintRegPair ("ICC_IGRP", ProbeRead_ICC_IGRPEN1_EL1, NULL, "CTR_EL0",  ProbeRead_CTR_EL0,         NULL);
#endif
  FormatMmio32 (T1, sizeof (T1), "GICD_CTLR",  GicdBase + 0x0000);
  FormatMmio32 (T2, sizeof (T2), "GICD_TYPER", GicdBase + 0x0004);
  FormatMmio32 (T3, sizeof (T3), "PIDR2",      GicdBase + 0xFFE8);
  ProbePrint ("%a  %a  %a\r\n", T1, T2, T3);
#if 0 // Verified: GICR_TYPER Aff/ProcNo/LAST consistent for all 8 frames; disabled for screen space
  FormatMmio32 (T1, sizeof (T1), "GICR_IIDR",  GicrBase + 0x0004);
  FormatMmio32 (T2, sizeof (T2), "GICR_WAKER", GicrBase + 0x0014);
  ProbeBegin ();
  GicrTyper = ProbeReadMmio64 (GicrBase + 0x0008);
  ProbeEnd ();
  if (mProbeFaulted) {
    ProbePrint ("%a  %a  GICR_TYPER=FLT(%02x)\r\n", T1, T2, (UINT32)((mProbeEsr >> 26) & 0x3F));
  } else {
    ProbePrint ("%a  %a  GICR_TYPER=%016lx\r\n", T1, T2, GicrTyper);
  }
  DumpGicrFrames (GicrBase);
#endif

  // 5. Installed ACPI Tables (memory map + DDR/rank1 already verified vs fdt.dts)
  ProbePrint ("-- 5. MemMap (summary) & ACPI --\r\n");
  DumpMemMapSummary ();
#if 0 // DumpSctrlDdrAndRank1 verified; function+call disabled for screen space
  DumpSctrlDdrAndRank1 ();
#endif
  DumpInstalledAcpiTables (SystemTable);

  // 6. Standard SMCCC / PSCI (HVC #0 and SMC #0)
  ProbePrint ("-- 6. SMCCC / PSCI --\r\n");
  TrySmcccCall ("HVC", FALSE, "SMCCC_VER",   SMCCC_VERSION_ID,       0, NULL);
  TrySmcccCall ("HVC", FALSE, "PSCI_VER",    PSCI_VERSION_ID,        0, NULL);
  TrySmcccCall ("HVC", FALSE, "PSCI_F_ON",   PSCI_FEATURES_ID,       PSCI_CPU_ON_64_ID, NULL);
  TrySmcccCall ("HVC", FALSE, "PSCI_F_SUSP", PSCI_FEATURES_ID,       PSCI_CPU_SUSPEND_64_ID, NULL);
#if 0 // Verified: MEM_PROTECT NOT_SUPPORTED, AFFINITY_INFO all OFF (x0=1), SMC PSCI_VER ok
  TrySmcccCall ("HVC", FALSE, "PSCI_F_MEMP", PSCI_FEATURES_ID,       PSCI_MEM_PROTECT_ID, NULL);
  TrySmcccCall ("HVC", FALSE, "PSCI_MEMP0",  PSCI_MEM_PROTECT_ID,    0, NULL);
  TrySmcccCall ("HVC", FALSE, "PSCI_AFF0",   PSCI_AFFINITY_INFO_64_ID, 0x000, NULL);
  TrySmcccCall ("HVC", FALSE, "PSCI_AFF1",   PSCI_AFFINITY_INFO_64_ID, 0x100, NULL);
  // Remaining cores use Kirin Aff1-increment MPIDRs (fdt cpu reg):
  // middle cluster 0x400/0x500, big cluster 0x600/0x700. A -2/-4 here
  // vs 1 (OFF) for little cores means BL31 topology differs from MADT.
  TrySmcccCall ("HVC", FALSE, "PSCI_AFF2",   PSCI_AFFINITY_INFO_64_ID, 0x200, NULL);
  TrySmcccCall ("HVC", FALSE, "PSCI_AFF3",   PSCI_AFFINITY_INFO_64_ID, 0x300, NULL);
  TrySmcccCall ("HVC", FALSE, "PSCI_AFF4",   PSCI_AFFINITY_INFO_64_ID, 0x400, NULL);
  TrySmcccCall ("HVC", FALSE, "PSCI_AFF5",   PSCI_AFFINITY_INFO_64_ID, 0x500, NULL);
  TrySmcccCall ("HVC", FALSE, "PSCI_AFF6",   PSCI_AFFINITY_INFO_64_ID, 0x600, NULL);
  TrySmcccCall ("HVC", FALSE, "PSCI_AFF7",   PSCI_AFFINITY_INFO_64_ID, 0x700, NULL);
  TrySmcccCall ("SMC", TRUE,  "PSCI_VER",    PSCI_VERSION_ID,        0, NULL);
#endif

  // 7. HHEE EL2 Hypervisor HVCs (run after standard probes in case HHEE panics)
  ProbePrint ("-- 7. HHEE EL2 Hypervisor --\r\n");
  TrySmcccCall ("HVC", FALSE, "STD_HVC_VER", ARM_STD_HVC_VERSION_ID, 0, NULL);
  TrySmcccCall ("HVC", FALSE, "HHEE_VER",    HHEE_HVC_VERSION_ID,    0, NULL);
  TrySmcccCall ("HVC", FALSE, "HHEE_HCR",    HHEE_HCR_EL2_ID,        0, &HcrEl2);
  if (HcrEl2 != 0 && HcrEl2 != MAX_UINT64) {
    ProbePrint (
      "HCR_EL2: VM=%u TACR=%u TSW=%u TTLB=%u TVM=%u TGE=%u TRVM=%u RW=%u E2H=%u\r\n",
      (UINT32)((HcrEl2 >> 0)  & 1),
      (UINT32)((HcrEl2 >> 21) & 1),
      (UINT32)((HcrEl2 >> 22) & 1),
      (UINT32)((HcrEl2 >> 25) & 1),
      (UINT32)((HcrEl2 >> 26) & 1),
      (UINT32)((HcrEl2 >> 27) & 1),
      (UINT32)((HcrEl2 >> 30) & 1),
      (UINT32)((HcrEl2 >> 31) & 1),
      (UINT32)((HcrEl2 >> 34) & 1)
      );
  }
  TrySmcccCall ("HVC", FALSE, "HHEE_VTTBR",  HHEE_VTTBR_EL2_ID,          0, NULL);
  TrySmcccCall ("HVC", FALSE, "HHEE_PROTLVL",HHEE_PROT_LVL_ID,           0, NULL);
  TrySmcccCall ("HVC", FALSE, "HHEE_STG2",   HHEE_RETURN_STAGE2_INFO_ID, 0, NULL);

#if 0 // Verified RW-OK same-value writes + VMALLE1/VALE1; superseded by sec. 10 with real operands
  // 8. MMU / VBAR / TLBI Write Tests (HHEE TVM / TTLB / Stage-2 enforcement)
  ProbePrint ("-- 8. MMU / VBAR / TLBI Write Tests --\r\n");
  PrintRegPair ("TCR_EL1",   ProbeRead_TCR_EL1,   &TcrEl1, "TTBR1_EL1", ProbeRead_TTBR1_EL1, &Ttbr1);
  TryAnnouncedWrite ("VBAR_EL1",  ProbeRead_VBAR_EL1,  ProbeWrite_VBAR_EL1);
  TryAnnouncedWrite ("MAIR_EL1",  ProbeRead_MAIR_EL1,  ProbeWrite_MAIR_EL1);
  TryAnnouncedWrite ("TTBR1_EL1", ProbeRead_TTBR1_EL1, ProbeWrite_TTBR1_EL1);
  if ((TcrEl1 & BIT23) != 0) {
    ProbePrint ("WR TTBR1_CHG=00000000bc000000 -> ");
    ProbeBegin ();
    ProbeWrite_TTBR1_EL1 (0x00000000BC000000ULL);
    ProbeEnd ();
    if (mProbeFaulted) {
      ProbePrint ("FAULT EC=0x%02x ISS=0x%x\r\n", (UINT32)((mProbeEsr >> 26) & 0x3F), (UINT32)(mProbeEsr & 0x1FFFFFF));
    } else {
      ProbeWrite_TTBR1_EL1 (Ttbr1);
      ProbePrint ("OK (restored)\r\n");
    }
  }
  TryAnnouncedWrite ("TTBR0_EL1", ProbeRead_TTBR0_EL1, ProbeWrite_TTBR0_EL1);
  TryAnnouncedWrite ("TCR_EL1",   ProbeRead_TCR_EL1,   ProbeWrite_TCR_EL1);
  TryAnnouncedWrite ("SCTLR_EL1", ProbeRead_SCTLR_EL1, ProbeWrite_SCTLR_EL1);

  ProbePrint ("TLBI: VMALLE1=");
  ProbeBegin ();
  ProbeTlbiVmalle1 ();
  ProbeEnd ();
  ProbePrint (mProbeFaulted ? "FLT(%02x) " : "OK ", (UINT32)((mProbeEsr >> 26) & 0x3F));

  ProbePrint ("VMALLE1IS=");
  ProbeBegin ();
  ProbeTlbiVmalle1is ();
  ProbeEnd ();
  ProbePrint (mProbeFaulted ? "FLT(%02x) " : "OK ", (UINT32)((mProbeEsr >> 26) & 0x3F));

  ProbePrint ("VALE1=");
  ProbeBegin ();
  ProbeTlbiVale1 (0);
  ProbeEnd ();
  ProbePrint (mProbeFaulted ? "FLT(%02x)\r\n" : "OK\r\n", (UINT32)((mProbeEsr >> 26) & 0x3F));
#endif

  // 8. Timer interrupt delivery (CNTV PPI11/INTID43, CNTP PPI14/INTID46)
  ProbePrint ("-- 8. Timer Delivery --\r\n");
  ProbeTimerDelivery (GicrBase);

  // 9. ICC system-register writes + SGI0 self-delivery
  ProbePrint ("-- 9. ICC/SGI Delivery --\r\n");
  ProbeIccSgi (GicrBase);

  // 10. TLBI (IS forms) / DC ZVA+CVAC / AT S1E1R with real operands
  ProbePrint ("-- 10. TLBI/DC/AT --\r\n");
  ProbeTlbiDcAt ();

  // Variables only referenced by the #if 0 verified sections above
  (void)CntFrq;
  (void)Pct1;
  (void)Pct2;
  (void)Vct1;
  (void)Vct2;
  (void)Pmcr;
  (void)PmCnt1;
  (void)PmCnt2;
  (void)Oslsr;
  (void)TcrEl1;
  (void)Ttbr1;
  (void)GicrTyper;
  (void)Ec;
  (void)Iss;

  if (Cpu != NULL) {
    Cpu->RegisterInterruptHandler (Cpu, EXCEPT_AARCH64_SYNCHRONOUS_EXCEPTIONS, NULL);
    Cpu->RegisterInterruptHandler (Cpu, EXCEPT_AARCH64_SERROR, NULL);
  }

  ProbePrint ("=== Probe complete; halting ===\r\n");
  CpuDeadLoop ();
  return EFI_SUCCESS;
}
