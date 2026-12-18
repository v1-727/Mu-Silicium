/** @file
  Standalone Kirin UFS driver. UPIU layout and direct Block I/O design adapted
  from SamsungPkg/Drivers/UfsDxe and SamsungPkg/Include/Library/UfsHostBridge.h.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/
#ifndef KIRIN_UFS_DXE_H_
#define KIRIN_UFS_DXE_H_

#include <Uefi.h>
#include <IndustryStandard/UfsHci.h>
#include <IndustryStandard/Scsi.h>
#include <Guid/EventGroup.h>
#include <Protocol/BlockIo.h>
#include <Protocol/DevicePath.h>
#include <Protocol/DiskInfo.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/DmaLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>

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

#define UFS_UPIU_SIZE            1024
#define UFS_PRD_BYTES            4096
#define UFS_MAX_PRDS             128
#define UFS_MAX_TRANSFER         (UFS_MAX_PRDS * UFS_PRD_BYTES)
#define UFS_COMMAND_TIMEOUT_US   3000000
#define UFS_NOP_TIMEOUT_US       30000
#define UFS_QUERY_RETRIES        3
#define UFS_MAX_LUNS             8
#define UFS_INQUIRY_LENGTH       96
#define UFS_LUN_SIGNATURE        SIGNATURE_32 ('K', 'U', 'F', 'S')
#define UFS_FATAL_INTERRUPTS     (BIT7 | BIT11 | BIT16 | BIT17)

// Samsung's UPIU envelope, with standard UFSHCI DWORD offsets and PRDT counts.
typedef struct {
  UINT8   Type;
  UINT8   Flags;
  UINT8   Lun;
  UINT8   Tag;
  UINT8   CmdType;
  UINT8   Function;
  UINT8   Response;
  UINT8   Status;
  UINT8   EhsLength;
  UINT8   DeviceInfo;
  UINT16  DataLength;
} UFS_UPIU_HEADER;

typedef struct {
  UFS_UPIU_HEADER Header;
  UINT8           Tsf[20];
  UINT8           Data[UFS_UPIU_SIZE - 32];
} UFS_UPIU;

typedef struct {
  UFS_UPIU    CommandUpiu;
  UFS_UPIU    ResponseUpiu;
  UTP_TR_PRD  PrdTable[UFS_MAX_PRDS];
} UFS_COMMAND_DESCRIPTOR;

STATIC_ASSERT (sizeof (UFS_UPIU) == UFS_UPIU_SIZE, "UPIU layout");
STATIC_ASSERT (sizeof (UFS_COMMAND_DESCRIPTOR) == EFI_PAGE_SIZE, "UCD layout");

typedef struct {
  VOID                  *Host;
  PHYSICAL_ADDRESS      Device;
  VOID                  *Mapping;
  UINTN                 Pages;
} UFS_DMA_BUFFER;

typedef struct {
  UINT8     Cdb[16];
  UINT8     Lun;
  BOOLEAN   Write;
  VOID      *Buffer;
  UINT32    DataLength;
  UINT32    Transferred;
  UINT8     Status;
  UINT8     Sense[64];
  UINT8     SenseLength;
} UFS_SCSI_COMMAND;

typedef struct {
  VENDOR_DEVICE_PATH        Controller;
  UFS_DEVICE_PATH           Ufs;
  EFI_DEVICE_PATH_PROTOCOL  End;
} KIRIN_UFS_DEVICE_PATH;

typedef struct _UFS_HOST UFS_HOST;

typedef struct {
  UINT32                    Signature;
  EFI_HANDLE                Handle;
  EFI_BLOCK_IO_PROTOCOL     BlockIo;
  EFI_DISK_INFO_PROTOCOL    DiskInfo;
  EFI_BLOCK_IO_MEDIA        Media;
  KIRIN_UFS_DEVICE_PATH      DevicePath;
  UFS_HOST                  *Host;
  UINT8                     Lun;
  UINT8                     InquiryData[UFS_INQUIRY_LENGTH];
  UINT32                    InquiryLength;
} UFS_LUN_DEV;

struct _UFS_HOST {
  UINTN                    Base;
  UFS_DMA_BUFFER           Trl;
  UFS_DMA_BUFFER           Ucd;
  UFS_DMA_BUFFER           Data;
  UINT8                    TaskTag;
  BOOLEAN                  Failed;
  BOOLEAN                  Stopped;
  BOOLEAN                  Busy;
  EFI_EVENT                ExitEvent;
  UFS_LUN_DEV               Luns[UFS_MAX_LUNS];
};

#define UFS_LUN_FROM_BLOCKIO(a)  CR (a, UFS_LUN_DEV, BlockIo, UFS_LUN_SIGNATURE)
#define UFS_LUN_FROM_DISKINFO(a) CR (a, UFS_LUN_DEV, DiskInfo, UFS_LUN_SIGNATURE)

EFI_STATUS KirinUfsPlatformInit (VOID);
EFI_STATUS KirinUfsPlatformStop (VOID);
EFI_STATUS UfsAllocateTransport (UFS_HOST *Host);
VOID UfsFreeTransport (UFS_HOST *Host);
EFI_STATUS UfsUtpNopProcess (UFS_HOST *Host);
EFI_STATUS UfsReadFlag (UFS_HOST *Host, UINT8 Idn, UINT8 *Value);
EFI_STATUS UfsReadDescriptor (UFS_HOST *Host, UINT8 Idn, UINT8 Index, VOID *Data, UINT16 *Length);
EFI_STATUS UfsUtpCmdProcess (UFS_HOST *Host, UFS_SCSI_COMMAND *Command);
EFI_STATUS UfsScsiCommand (UFS_HOST *Host, UFS_SCSI_COMMAND *Command);
BOOLEAN UfsSenseIs (CONST UFS_SCSI_COMMAND *Command, UINT8 Key, UINT8 Asc, UINT8 Ascq);
EFI_STATUS UfsInitializeDevice (UFS_HOST *Host);

#endif
