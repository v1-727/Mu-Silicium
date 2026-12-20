#ifndef HI_SILICON_SPMI_PROTOCOL_H
#define HI_SILICON_SPMI_PROTOCOL_H

#include <Uefi.h>

typedef struct _HISILICON_SPMI_PROTOCOL HISILICON_SPMI_PROTOCOL;

typedef
EFI_STATUS
(EFIAPI *HISILICON_SPMI_READ)(
  IN  HISILICON_SPMI_PROTOCOL  *This,
  IN  UINT8                     SlaveId,
  IN  UINT16                    Address,
  IN  UINTN                     Length,
  OUT UINT8                    *Buffer
  );

typedef
EFI_STATUS
(EFIAPI *HISILICON_SPMI_WRITE)(
  IN HISILICON_SPMI_PROTOCOL  *This,
  IN UINT8                     SlaveId,
  IN UINT16                    Address,
  IN UINTN                     Length,
  IN UINT8                    *Buffer
  );

struct _HISILICON_SPMI_PROTOCOL {
  HISILICON_SPMI_READ   Read;
  HISILICON_SPMI_WRITE  Write;
};

extern EFI_GUID  gHiSiliconSpmiProtocolGuid;

#endif
