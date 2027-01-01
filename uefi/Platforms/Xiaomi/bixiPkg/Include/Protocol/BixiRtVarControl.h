/** @file
  Boot-time control protocol between BixiWoaLoader.efi and BixiRtVarDxe.efi.

  Allows BixiWoaLoader.efi to arm the in-RAM UEFI Runtime Variable emulator
  immediately before calling StartImage(bootmgfw.efi), and cleanly disarm/restore
  stock PABL-FB gRT variable pointers if bootmgfw.efi returns without booting.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef BIXI_RTVAR_CONTROL_H_
#define BIXI_RTVAR_CONTROL_H_

#include <Uefi.h>

// {B1C15254-2505-4F12-9B1C-525456415230}
#define BIXI_RTVAR_CONTROL_PROTOCOL_GUID \
  { 0xb1c15254, 0x2505, 0x4f12, { 0x9b, 0x1c, 0x52, 0x54, 0x56, 0x41, 0x52, 0x30 } }

typedef
EFI_STATUS
(EFIAPI *BIXI_RTVAR_ACTIVATE_FN)(
  IN  EFI_HANDLE    WinVol,
  IN  CONST CHAR16  *WinPath,
  OUT UINT32        *OutSnapCount,
  OUT UINT32        *OutUsedBytes,
  OUT UINT32        *OutOrigRtPropMask,
  OUT UINT32        *OutNewRtPropMask
  );

typedef
VOID
(EFIAPI *BIXI_RTVAR_DEACTIVATE_FN)(
  VOID
  );

typedef struct {
  UINT32                    Revision;
  BIXI_RTVAR_ACTIVATE_FN    Activate;
  BIXI_RTVAR_DEACTIVATE_FN  Deactivate;
} BIXI_RTVAR_CONTROL_PROTOCOL;

#endif
