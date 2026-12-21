#ifndef UFS_PLATFORM_H_
#define UFS_PLATFORM_H_

#include <Uefi.h>
#include <IndustryStandard/UfsHci.h>
#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/PcdLib.h>
#include <Library/TimerLib.h>

#define KIRIN_UFS_MMIO_SIZE              0x20000
#define KIRIN_UFS_POLL_US                10
#define KIRIN_UFS_TIMEOUT_US             500000
#define KIRIN_UFS_LINK_RETRIES           3
#define KIRIN_UFS_AHIT_INTERVAL_MASK      0x3FFU
#define KIRIN_UFS_IS_UHXS                BIT5
#define KIRIN_UFS_HCS_UPMCRS_MASK         (BIT8 | BIT9 | BIT10)
#define KIRIN_UFS_HCS_PWR_LOCAL          BIT8
#define KIRIN_UFS_OCPTHRTL               0xC0
#define KIRIN_UFS_LP_POWER_GATING        (BIT16 | BIT17)
#define KIRIN_UFS_CLOCK_GATE_BYPASS      0x18
#define KIRIN_UFS_CLOCK_GATE_MASK        0x3FU
#define KIRIN_UFS_SYSCTRL                0x5C
#define KIRIN_UFS_SYSCTRL_BYPASS_MASK     (0x3FU << 16)
#define KIRIN_UFS_PHY_SRAM_CTRL          0xEC
#define KIRIN_UFS_PHY_SRAM_READY         BIT26
#define KIRIN_UFS_PHY_FW_LOADED          BIT27
#define KIRIN_UFS_PHY_SRAM_BYPASS        BIT28
#define KIRIN_UFS_TX_FSM_STATE           0x0041
#define KIRIN_UFS_TX_FSM_HIBERN8         1
#define KIRIN_UFS_RX_FSM_STATE           0x00C1
#define KIRIN_UFS_VS_POWER_STATE         0xD083
#define KIRIN_UFS_VS_L2_STATUS           0xD082
#define KIRIN_UFS_VS_DEBUG_STARTUP       0xD095
#define KIRIN_UFS_VS_DEBUG_STATES        0xD097
#define KIRIN_UFS_VS_MPHY_CFG_UPDATE     0xD085
#define KIRIN_UFS_MPHY_CAP_WRITE         0x8113
#define KIRIN_UFS_PA_TX_LCC_ENABLE       0x155E
#define KIRIN_UFS_PA_ADAPT_AFTER_LRST    0x15D5
#define KIRIN_UFS_VS_TRAILING_CLOCKS     0xD086
#define KIRIN_UFS_VS_SAVE_CONFIG_TIME    0xD0A0
#define KIRIN_UFS_VS_MK2_SUPPORT         0xD0AB
#define KIRIN_UFS_VS_MPHY_DISABLE        0xD0C1
#define KIRIN_UFS_DL_AFC_CREDIT          0x2044
#define KIRIN_UFS_DL_OUT_ACK             0x2045
#define KIRIN_UFS_DL_TX_FC               0x2040

EFI_STATUS UfsPlatformInit (VOID);
EFI_STATUS UfsPlatformStop (VOID);

#endif
