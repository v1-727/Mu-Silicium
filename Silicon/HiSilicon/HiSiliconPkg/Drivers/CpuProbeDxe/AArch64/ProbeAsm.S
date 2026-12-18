//
// Copyright (c) 2026
// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Isolated single-instruction AArch64 probe helpers so a synchronous exception
// handler can safely advance ELR_EL1 by 4 bytes and return on trapped/UNDEF
// system registers, TLBIs, HVC/SMC calls, or MMIO accesses.
//

#include <AsmMacroLib.h>

.macro DEFINE_READ_REG Name, SysReg
ASM_FUNC (ProbeRead_\Name)
  mov   x0, #0
  mrs   x0, \SysReg
  ret
.endm

.macro DEFINE_WRITE_REG Name, SysReg
ASM_FUNC (ProbeWrite_\Name)
  msr   \SysReg, x0
  isb
  ret
.endm

// Basic state & ID registers
DEFINE_READ_REG CurrentEL,       CurrentEL
DEFINE_READ_REG  DAIF,            DAIF
DEFINE_WRITE_REG DAIF,            DAIF
DEFINE_READ_REG SPSel,           SPSel
DEFINE_READ_REG MIDR_EL1,        S3_0_C0_C0_0
DEFINE_READ_REG MPIDR_EL1,       S3_0_C0_C0_5
DEFINE_READ_REG REVIDR_EL1,      S3_0_C0_C0_6
DEFINE_READ_REG CTR_EL0,         S3_3_C0_C0_1
DEFINE_READ_REG DCZID_EL0,       S3_3_C0_C0_7
DEFINE_READ_REG CLIDR_EL1,       S3_1_C0_C0_1
DEFINE_READ_REG ID_AA64PFR0,     S3_0_C0_C4_0
DEFINE_READ_REG ID_AA64PFR1,     S3_0_C0_C4_1
DEFINE_READ_REG ID_AA64DFR0,     S3_0_C0_C5_0
DEFINE_READ_REG ID_AA64ISAR0,    S3_0_C0_C6_0
DEFINE_READ_REG ID_AA64ISAR1,    S3_0_C0_C6_1
DEFINE_READ_REG ID_AA64MMFR0,    S3_0_C0_C7_0
DEFINE_READ_REG ID_AA64MMFR1,    S3_0_C0_C7_1
DEFINE_READ_REG ID_AA64MMFR2,    S3_0_C0_C7_2

// Generic timer & counter
DEFINE_READ_REG  CNTFRQ_EL0,     S3_3_C14_C0_0
DEFINE_READ_REG  CNTPCT_EL0,     S3_3_C14_C0_1
DEFINE_READ_REG  CNTVCT_EL0,     S3_3_C14_C0_2
DEFINE_READ_REG  CNTKCTL_EL1,    S3_0_C14_C1_0
DEFINE_WRITE_REG CNTKCTL_EL1,    S3_0_C14_C1_0
DEFINE_READ_REG  CNTP_CTL_EL0,   S3_3_C14_C2_1
DEFINE_WRITE_REG CNTP_CTL_EL0,   S3_3_C14_C2_1
DEFINE_READ_REG  CNTV_CTL_EL0,   S3_3_C14_C3_1
DEFINE_WRITE_REG CNTV_CTL_EL0,   S3_3_C14_C3_1
DEFINE_READ_REG  CNTP_TVAL_EL0,  S3_3_C14_C2_2
DEFINE_WRITE_REG CNTP_TVAL_EL0,  S3_3_C14_C2_2
DEFINE_READ_REG  CNTV_TVAL_EL0,  S3_3_C14_C3_2
DEFINE_WRITE_REG CNTV_TVAL_EL0,  S3_3_C14_C3_2

// Windows ARM64 trap / errata candidates (ACTLR, AMU, PMU, Debug, CPACR, CONTEXTIDR)
DEFINE_READ_REG  ACTLR_EL1,       S3_0_C1_C0_1
DEFINE_WRITE_REG ACTLR_EL1,       S3_0_C1_C0_1
DEFINE_READ_REG  CPACR_EL1,       S3_0_C1_C0_2
DEFINE_WRITE_REG CPACR_EL1,       S3_0_C1_C0_2
DEFINE_READ_REG  CONTEXTIDR_EL1,  S3_0_C13_C0_1
DEFINE_WRITE_REG CONTEXTIDR_EL1,  S3_0_C13_C0_1
DEFINE_READ_REG  AMCFGR_EL0,      S3_3_C13_C2_1
DEFINE_READ_REG  AMCNTENSET0_EL0, S3_3_C13_C2_5
DEFINE_READ_REG  PMCR_EL0,        S3_3_C9_C12_0
DEFINE_WRITE_REG PMCR_EL0,        S3_3_C9_C12_0
DEFINE_READ_REG  PMCNTENSET_EL0,  S3_3_C9_C12_1
DEFINE_WRITE_REG PMCNTENSET_EL0,  S3_3_C9_C12_1
DEFINE_READ_REG  PMCEID0_EL0,     S3_3_C9_C12_6
DEFINE_READ_REG  PMCCNTR_EL0,     S3_3_C9_C13_0
DEFINE_READ_REG  PMUSERENR_EL0,   S3_3_C9_C14_0
DEFINE_WRITE_REG PMUSERENR_EL0,   S3_3_C9_C14_0
DEFINE_READ_REG  MDSCR_EL1,       S2_0_C0_C2_2
DEFINE_WRITE_REG MDSCR_EL1,       S2_0_C0_C2_2
DEFINE_WRITE_REG OSLAR_EL1,       S2_0_C1_C0_4
DEFINE_READ_REG  OSLSR_EL1,       S2_0_C1_C1_4
DEFINE_READ_REG  DBGBVR0_EL1,     S2_0_C0_C0_4
DEFINE_WRITE_REG DBGBVR0_EL1,     S2_0_C0_C0_4
DEFINE_READ_REG  DBGBCR0_EL1,     S2_0_C0_C0_5
DEFINE_WRITE_REG DBGBCR0_EL1,     S2_0_C0_C0_5
DEFINE_READ_REG  DBGWVR0_EL1,     S2_0_C0_C0_6
DEFINE_WRITE_REG DBGWVR0_EL1,     S2_0_C0_C0_6
DEFINE_READ_REG  DBGWCR0_EL1,     S2_0_C0_C0_7
DEFINE_WRITE_REG DBGWCR0_EL1,     S2_0_C0_C0_7

// GICv3 system registers
DEFINE_READ_REG  ICC_PMR_EL1,     S3_0_C4_C6_0
DEFINE_WRITE_REG ICC_PMR_EL1,     S3_0_C4_C6_0
DEFINE_READ_REG  ICC_BPR1_EL1,    S3_0_C12_C12_3
DEFINE_WRITE_REG ICC_BPR1_EL1,    S3_0_C12_C12_3
DEFINE_READ_REG  ICC_CTLR_EL1,    S3_0_C12_C12_4
DEFINE_WRITE_REG ICC_CTLR_EL1,    S3_0_C12_C12_4
DEFINE_READ_REG  ICC_SRE_EL1,     S3_0_C12_C12_5
DEFINE_WRITE_REG ICC_SRE_EL1,     S3_0_C12_C12_5
DEFINE_READ_REG  ICC_IGRPEN1_EL1, S3_0_C12_C12_7
DEFINE_WRITE_REG ICC_IGRPEN1_EL1, S3_0_C12_C12_7
DEFINE_READ_REG  ICC_IAR1_EL1,    S3_0_C12_C12_0
DEFINE_WRITE_REG ICC_EOIR1_EL1,   S3_0_C12_C12_1
DEFINE_WRITE_REG ICC_SGI1R_EL1,   S3_0_C12_C11_5

// MMU / VBAR registers (TVM / HHEE trap candidates)
DEFINE_READ_REG  SCTLR_EL1,      S3_0_C1_C0_0
DEFINE_WRITE_REG SCTLR_EL1,      S3_0_C1_C0_0
DEFINE_READ_REG  TTBR0_EL1,      S3_0_C2_C0_0
DEFINE_WRITE_REG TTBR0_EL1,      S3_0_C2_C0_0
DEFINE_READ_REG  TTBR1_EL1,      S3_0_C2_C0_1
DEFINE_WRITE_REG TTBR1_EL1,      S3_0_C2_C0_1
DEFINE_READ_REG  TCR_EL1,        S3_0_C2_C0_2
DEFINE_WRITE_REG TCR_EL1,        S3_0_C2_C0_2
DEFINE_READ_REG  MAIR_EL1,       S3_0_C10_C2_0
DEFINE_WRITE_REG MAIR_EL1,       S3_0_C10_C2_0
DEFINE_READ_REG  VBAR_EL1,       S3_0_C12_C0_0
DEFINE_WRITE_REG VBAR_EL1,       S3_0_C12_C0_0

// TLB invalidations (HCR_EL2.TTLB trap candidates)
ASM_FUNC (ProbeTlbiVmalle1)
  tlbi  vmalle1
  dsb   sy
  isb
  ret

ASM_FUNC (ProbeTlbiVmalle1is)
  tlbi  vmalle1is
  dsb   ish
  isb
  ret

ASM_FUNC (ProbeTlbiVale1)
  tlbi  vale1, x0
  dsb   sy
  isb
  ret

ASM_FUNC (ProbeTlbiVale1Is)
  tlbi  vale1is, x0
  dsb   ish
  isb
  ret

ASM_FUNC (ProbeTlbiVae1Is)
  tlbi  vae1is, x0
  dsb   ish
  isb
  ret

// Address translation (AT) probe: input VA in x0, result in PAR_EL1
DEFINE_READ_REG PAR_EL1,        S3_0_C7_C4_0

ASM_FUNC (ProbeAtS1E1R)
  at    s1e1r, x0
  dsb   sy
  isb
  ret

// Cache maintenance probes: input address in x0
ASM_FUNC (ProbeDcZva)
  dc    zva, x0
  dsb   sy
  ret

ASM_FUNC (ProbeDcCvac)
  dc    cvac, x0
  dsb   sy
  ret

// Isolated MMIO reads
ASM_FUNC (ProbeReadMmio32)
  mov   x1, x0
  mov   x0, #0
  ldr   w0, [x1]
  ret

ASM_FUNC (ProbeReadMmio64)
  mov   x1, x0
  mov   x0, #0
  ldr   x0, [x1]
  ret

// Isolated HVC / SMC calls: x0 = PROBE_SMCCC_REGS* { UINT64 X0, X1, X2, X3; }
ASM_FUNC (ProbeHvcCall)
  stp   x19, x30, [sp, #-16]!
  mov   x19, x0
  ldp   x0, x1, [x19, #0]
  ldp   x2, x3, [x19, #16]
  mov   x4, #0
  mov   x5, #0
  mov   x6, #0
  mov   x7, #0
  hvc   #0
  stp   x0, x1, [x19, #0]
  stp   x2, x3, [x19, #16]
  ldp   x19, x30, [sp], #16
  ret

ASM_FUNC (ProbeSmcCall)
  stp   x19, x30, [sp, #-16]!
  mov   x19, x0
  ldp   x0, x1, [x19, #0]
  ldp   x2, x3, [x19, #16]
  mov   x4, #0
  mov   x5, #0
  mov   x6, #0
  mov   x7, #0
  smc   #0
  stp   x0, x1, [x19, #0]
  stp   x2, x3, [x19, #16]
  ldp   x19, x30, [sp], #16
  ret
