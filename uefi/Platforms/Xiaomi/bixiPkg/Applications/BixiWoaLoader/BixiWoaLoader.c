/** @file
  bixi-woa Stage 2 Zero-Flash Windows ARM64 Chainloader (BixiWoaLoader.efi).

  Runs inside PABL-FB v3.1.0 without touching boot_a/boot_b, A/B slots, AVB lock
  state, or GPT partitions. Dynamically installs clean SM8750/bixi Windows ACPI
  tables, enumerates USB-C removable media, and chainloads bootmgfw.efi.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <IndustryStandard/Acpi64.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DevicePathLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiApplicationEntryPoint.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Protocol/BlockIo.h>
#include <Protocol/GraphicsOutput.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/PciIo.h>
#include <Protocol/SimpleFileSystem.h>
#include <Protocol/Usb2HostController.h>
#include <Protocol/UsbIo.h>
#include <Guid/Acpi.h>

#include "BixiAcpiBlobs.h"

#define LOG_BUF_CAP     (64 * 1024)
#define ACPI_POOL_PAGES 4

STATIC EFI_GUID  mBixiFdtTableGuid = {
  0xb1b621d5, 0xf19c, 0x41a5, { 0x83, 0x0b, 0xd9, 0x15, 0x2c, 0x69, 0xaa, 0xe0 }
};

STATIC EFI_GUID  mQcomInitUsbControllerGuid = {
  0x1c0cffce, 0xfc8d, 0x4e44, { 0x8c, 0x78, 0x9c, 0x9e, 0x5b, 0x53, 0x0d, 0x36 }
};

STATIC EFI_GUID  mQcomUsbConfigProtocolGuid = {
  0xe722b03f, 0xb250, 0x42ce, { 0x8e, 0xbd, 0x5b, 0xd5, 0x18, 0x12, 0xd0, 0x37 }
};

STATIC EFI_GUID  mQcomUsbInitProtocolGuid = {
  0x2da15ac7, 0x4909, 0x4c4c, { 0xb8, 0xc3, 0xa7, 0x42, 0x19, 0x5e, 0xa4, 0x6e }
};

STATIC EFI_GUID  mQcomUsbfnIoProtocolGuid = {
  0x32d2963a, 0xfe5d, 0x4f30, { 0xb6, 0x33, 0x6e, 0x5d, 0xc5, 0x58, 0x03, 0xcc }
};

STATIC EFI_GUID  mQcomUsbPwrCtrlProtocolGuid = {
  0xe07df17e, 0xe79e, 0x4150, { 0x93, 0x78, 0x50, 0x62, 0x3a, 0x14, 0x99, 0x4a }
};

STATIC EFI_GUID  mQcomPmicSchgProtocolGuid = {
  0xae6ae96e, 0x483f, 0x42ae, { 0x9c, 0xc1, 0x9f, 0xac, 0x1b, 0x58, 0x47, 0x28 }
};

// Verified against bixi Pakala BOOT.MXF.2.5.1 UsbInitDxe + UsbConfigDxe ABI
#define QCOM_USB_CORE_0                0U
#define QCOM_USB_MODE_HOST_XHCI        0x08U
#define QCOM_USB_MODE_DEVICE_SS        0x10U
#define QCOM_USB_CONFIG_OFF_START      0x50U
#define QCOM_USB_CONFIG_OFF_STOP       0x58U
#define QCOM_USB_CONFIG_OFF_GET_MODES  0x80U

// Verified against bixi Pakala BOOT.MXF.2.5.1 UsbPwrCtrlDxe ABI (no This arg!)
#define QCOM_USBPWR_OFF_GET_VBUS_DET   0x10U
#define QCOM_USBPWR_OFF_GET_VBUS_OK    0x18U
#define QCOM_USBPWR_OFF_SET_SRC_CURR   0x48U
#define QCOM_USBPWR_OFF_SET_VBUS_EN    0x50U

// Verified against bixi Pakala BOOT.MXF.2.5.1 PmicDxe + UsbPwrCtrlDxe ABI (no This arg!)
#define QCOM_SCHG_OFF_SET_OTG_ILIM     0x38U
#define QCOM_SCHG_OFF_ENABLE_OTG       0x60U
#define QCOM_SCHG_OFF_GET_OTG_STATUS   0x78U
#define QCOM_SCHG_OFF_GET_PMIC_INFO    0x110U

typedef EFI_STATUS (EFIAPI *QCOM_USB_CONFIG_START_FN) (
  IN VOID    *This,
  IN UINT32  CoreNum,
  IN UINT32  ModeType
  );

typedef EFI_STATUS (EFIAPI *QCOM_USB_CONFIG_STOP_FN) (
  IN VOID    *This,
  IN UINT32  CoreNum,
  IN UINT32  ModeType
  );

typedef EFI_STATUS (EFIAPI *QCOM_USB_CONFIG_GET_MODES_FN) (
  IN  VOID    *This,
  IN  UINT32  CoreNum,
  OUT UINT32  *SupportedModes
  );

typedef EFI_STATUS (EFIAPI *QCOM_USBPWR_GET_BOOL_FN) (
  IN  UINT8    PortIndex,
  OUT BOOLEAN  *OutVal
  );

typedef EFI_STATUS (EFIAPI *QCOM_USBPWR_SET_CURR_FN) (
  IN UINT8   PortIndex,
  IN UINT32  MaxCurrentMa
  );

typedef EFI_STATUS (EFIAPI *QCOM_USBPWR_SET_VBUS_FN) (
  IN UINT8    PortIndex,
  IN BOOLEAN  Enable
  );

typedef EFI_STATUS (EFIAPI *QCOM_SCHG_GET_PMIC_INFO_FN) (
  OUT VOID  *SchgPmicInfo
  );

typedef EFI_STATUS (EFIAPI *QCOM_SCHG_SET_OTG_ILIM_FN) (
  IN UINT32  PmicDeviceIndex,
  IN UINT32  CurrentMa
  );

typedef EFI_STATUS (EFIAPI *QCOM_SCHG_ENABLE_OTG_FN) (
  IN UINT32   PmicDeviceIndex,
  IN BOOLEAN  Enable
  );

typedef EFI_STATUS (EFIAPI *QCOM_SCHG_GET_OTG_STATUS_FN) (
  IN  UINT32  PmicDeviceIndex,
  OUT UINT32  *OtgStatus
  );

STATIC CHAR8                 *mLogBuf          = NULL;
STATIC UINTN                 mLogUsed          = 0;
STATIC VOID                  *mOrigAcpi20      = NULL;
STATIC VOID                  *mOrigAcpi10      = NULL;
STATIC VOID                  *mOrigFdt         = NULL;
STATIC EFI_PHYSICAL_ADDRESS  mAcpiPoolPhys     = 0;
STATIC BOOLEAN               mAcpiReplaced     = FALSE;
STATIC VOID                  *mUsbConfigProto  = NULL;
STATIC VOID                  *mUsbPwrProto     = NULL;
STATIC VOID                  *mPmicSchgProto   = NULL;
STATIC UINT32                mSchgPmicIdx      = 7;
STATIC BOOLEAN               mSwitchedToHost   = FALSE;
STATIC BOOLEAN               mEnabledVbus      = FALSE;
STATIC BOOLEAN               mEnabledSchgOtg   = FALSE;

#pragma pack(1)
typedef struct {
  EFI_ACPI_DESCRIPTION_HEADER  Header;
  UINT64                       Entry[4];
} BIXI_XSDT;
#pragma pack()

STATIC
VOID
EFIAPI
DummyUsbNotify (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
}

STATIC
VOID
LogAppendAscii (
  IN CONST CHAR8  *Str
  )
{
  UINTN  Len;

  if ((mLogBuf == NULL) || (Str == NULL)) {
    return;
  }

  Len = AsciiStrLen (Str);
  if (mLogUsed + Len + 1 >= LOG_BUF_CAP) {
    if (mLogUsed + 1 >= LOG_BUF_CAP) {
      return;
    }
    Len = LOG_BUF_CAP - 1 - mLogUsed;
  }

  CopyMem (mLogBuf + mLogUsed, Str, Len);
  mLogUsed          += Len;
  mLogBuf[mLogUsed]  = '\0';
}

STATIC
VOID
EFIAPI
LogPrint (
  IN CONST CHAR8  *Format,
  ...
  )
{
  VA_LIST  Marker;
  CHAR8    LineA[512];
  CHAR16   LineW[512];
  UINTN    Idx;

  VA_START (Marker, Format);
  AsciiVSPrint (LineA, sizeof (LineA), Format, Marker);
  VA_END (Marker);

  LogAppendAscii (LineA);

  for (Idx = 0; Idx < 511 && LineA[Idx] != '\0'; Idx++) {
    LineW[Idx] = (CHAR16)(UINT8)LineA[Idx];
  }
  LineW[Idx] = L'\0';
  Print (L"%s", LineW);
}

STATIC
VOID
FixAcpiHeaderChecksum (
  IN OUT EFI_ACPI_DESCRIPTION_HEADER  *Hdr
  )
{
  Hdr->Checksum = 0;
  Hdr->Checksum = CalculateCheckSum8 ((UINT8 *)Hdr, Hdr->Length);
}

STATIC
EFI_STATUS
OpenOwnRoot (
  IN  EFI_HANDLE          ImageHandle,
  OUT EFI_FILE_PROTOCOL   **OutRoot
  )
{
  EFI_STATUS                       Status;
  EFI_LOADED_IMAGE_PROTOCOL        *LoadedImage = NULL;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs          = NULL;

  *OutRoot = NULL;
  Status   = gBS->HandleProtocol (ImageHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&LoadedImage);
  if (EFI_ERROR (Status) || (LoadedImage == NULL) || (LoadedImage->DeviceHandle == NULL)) {
    return EFI_NOT_FOUND;
  }

  Status = gBS->HandleProtocol (LoadedImage->DeviceHandle, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs);
  if (EFI_ERROR (Status) || (Fs == NULL)) {
    return Status;
  }

  return Fs->OpenVolume (Fs, OutRoot);
}

STATIC
EFI_STATUS
WriteFileBuffer (
  IN EFI_FILE_PROTOCOL  *Dir,
  IN CONST CHAR16       *Name,
  IN CONST VOID         *Buf,
  IN UINTN              Size
  )
{
  EFI_STATUS         Status;
  EFI_FILE_PROTOCOL  *File = NULL;
  UINTN              WriteSz;

  Status = Dir->Open (Dir, &File, (CHAR16 *)Name, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE, 0);
  if (EFI_ERROR (Status) || (File == NULL)) {
    return Status;
  }

  // Truncate existing content by setting size via SetPosition(0) + write; delete & recreate for exact length
  File->Delete (File);
  File   = NULL;
  Status = Dir->Open (Dir, &File, (CHAR16 *)Name, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE, 0);
  if (EFI_ERROR (Status) || (File == NULL)) {
    return Status;
  }

  WriteSz = Size;
  Status  = File->Write (File, &WriteSz, (VOID *)Buf);
  File->Flush (File);
  File->Close (File);
  return Status;
}

STATIC
VOID
SaveLogToOwnVolume (
  IN EFI_HANDLE  ImageHandle
  )
{
  EFI_FILE_PROTOCOL  *Root = NULL;

  if ((mLogBuf == NULL) || (mLogUsed == 0)) {
    return;
  }
  if (!EFI_ERROR (OpenOwnRoot (ImageHandle, &Root)) && (Root != NULL)) {
    WriteFileBuffer (Root, L"bixi_woa_loader.log", mLogBuf, mLogUsed);
    Root->Close (Root);
  }
}

STATIC
VOID
BackupStockAcpiOnce (
  IN EFI_HANDLE  ImageHandle
  )
{
  EFI_STATUS                                    Status;
  VOID                                          *Acpi20 = NULL;
  EFI_ACPI_2_0_ROOT_SYSTEM_DESCRIPTION_POINTER  *Rsdp;
  EFI_ACPI_DESCRIPTION_HEADER                   *Xsdt;
  EFI_FILE_PROTOCOL                             *Root     = NULL;
  EFI_FILE_PROTOCOL                             *AcpiDir  = NULL;
  EFI_FILE_PROTOCOL                             *Marker   = NULL;
  UINT64                                        *Entries;
  UINTN                                         Count;
  UINTN                                         Idx;
  UINTN                                         SavedCount = 0;

  LogPrint ("\r\n=== [1] Stock QCOM ACPI Backup ===\r\n");

  EfiGetSystemConfigurationTable (&gEfiAcpi20TableGuid, &Acpi20);
  if (Acpi20 == NULL) {
    LogPrint ("  No existing ACPI 2.0 RSDP found; skipping backup.\r\n");
    return;
  }

  Status = OpenOwnRoot (ImageHandle, &Root);
  if (EFI_ERROR (Status) || (Root == NULL)) {
    LogPrint ("  Cannot open launching FAT volume (%r); skipping backup.\r\n", Status);
    return;
  }

  Status = Root->Open (
                   Root,
                   &AcpiDir,
                   L"bixi_stock_acpi",
                   EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
                   EFI_FILE_DIRECTORY
                   );
  if (EFI_ERROR (Status) || (AcpiDir == NULL)) {
    LogPrint ("  Cannot open/create \\bixi_stock_acpi (%r)\r\n", Status);
    Root->Close (Root);
    return;
  }

  if (!EFI_ERROR (AcpiDir->Open (AcpiDir, &Marker, L"DONE.TXT", EFI_FILE_MODE_READ, 0)) && (Marker != NULL)) {
    Marker->Close (Marker);
    LogPrint ("  Stock ACPI already backed up in \\bixi_stock_acpi\\ (DONE.TXT present).\r\n");
    AcpiDir->Close (AcpiDir);
    Root->Close (Root);
    return;
  }

  Rsdp = (EFI_ACPI_2_0_ROOT_SYSTEM_DESCRIPTION_POINTER *)Acpi20;
  if (Rsdp->XsdtAddress != 0) {
    Xsdt = (EFI_ACPI_DESCRIPTION_HEADER *)(UINTN)Rsdp->XsdtAddress;
    if (Xsdt->Length >= sizeof (EFI_ACPI_DESCRIPTION_HEADER)) {
      Count   = (Xsdt->Length - sizeof (EFI_ACPI_DESCRIPTION_HEADER)) / sizeof (UINT64);
      Entries = (UINT64 *)((UINT8 *)Xsdt + sizeof (EFI_ACPI_DESCRIPTION_HEADER));
      for (Idx = 0; Idx < Count && Idx < 32; Idx++) {
        UINT64                       Addr;
        EFI_ACPI_DESCRIPTION_HEADER  *Tbl;
        CHAR16                       FileName[32];

        CopyMem (&Addr, &Entries[Idx], sizeof (UINT64));
        if (Addr == 0) {
          continue;
        }
        Tbl = (EFI_ACPI_DESCRIPTION_HEADER *)(UINTN)Addr;
        if ((Tbl->Length < sizeof (EFI_ACPI_DESCRIPTION_HEADER)) || (Tbl->Length > 256 * 1024)) {
          continue;
        }

        UnicodeSPrint (
          FileName,
          sizeof (FileName),
          L"%02u_%c%c%c%c.bin",
          (UINT32)Idx,
          (CHAR16)(UINT8)(Tbl->Signature & 0xFF),
          (CHAR16)(UINT8)((Tbl->Signature >> 8) & 0xFF),
          (CHAR16)(UINT8)((Tbl->Signature >> 16) & 0xFF),
          (CHAR16)(UINT8)((Tbl->Signature >> 24) & 0xFF)
          );
        Status = WriteFileBuffer (AcpiDir, FileName, Tbl, Tbl->Length);
        if (!EFI_ERROR (Status)) {
          SavedCount++;
        }

        // Also dump DSDT referenced by stock FACP
        if ((Tbl->Signature == EFI_ACPI_6_4_FIXED_ACPI_DESCRIPTION_TABLE_SIGNATURE) &&
            (Tbl->Length >= sizeof (EFI_ACPI_5_0_FIXED_ACPI_DESCRIPTION_TABLE)))
        {
          EFI_ACPI_5_0_FIXED_ACPI_DESCRIPTION_TABLE  *OldFadt = (EFI_ACPI_5_0_FIXED_ACPI_DESCRIPTION_TABLE *)Tbl;
          UINT64                                     DsdtAddr = (OldFadt->XDsdt != 0) ? OldFadt->XDsdt : (UINT64)OldFadt->Dsdt;
          if (DsdtAddr != 0) {
            EFI_ACPI_DESCRIPTION_HEADER  *OldDsdt = (EFI_ACPI_DESCRIPTION_HEADER *)(UINTN)DsdtAddr;
            if ((OldDsdt->Length >= sizeof (EFI_ACPI_DESCRIPTION_HEADER)) && (OldDsdt->Length <= 512 * 1024)) {
              WriteFileBuffer (AcpiDir, L"DSDT_stock.bin", OldDsdt, OldDsdt->Length);
            }
          }
        }
      }
    }
  }

  WriteFileBuffer (AcpiDir, L"DONE.TXT", "OK\r\n", 4);
  LogPrint ("  Backed up %u stock QCOM ACPI tables to \\bixi_stock_acpi\\\r\n", (UINT32)SavedCount);

  AcpiDir->Close (AcpiDir);
  Root->Close (Root);
}

STATIC
VOID
WaitMsWithEvents (
  IN UINTN  Ms
  )
{
  EFI_STATUS  Status;
  EFI_EVENT   TimerEvt = NULL;
  UINTN       Index    = 0;

  Status = gBS->CreateEvent (EVT_TIMER, 0, NULL, NULL, &TimerEvt);
  if (!EFI_ERROR (Status) && (TimerEvt != NULL)) {
    Status = gBS->SetTimer (TimerEvt, TimerRelative, (UINT64)Ms * 10000ULL);
    if (!EFI_ERROR (Status)) {
      gBS->WaitForEvent (1, &TimerEvt, &Index);
      gBS->CloseEvent (TimerEvt);
      return;
    }
    gBS->CloseEvent (TimerEvt);
  }
  gBS->Stall (Ms * 1000U);
}

STATIC
VOID
RestoreOriginalTables (
  VOID
  )
{
  if (mSwitchedToHost && (mUsbConfigProto != NULL)) {
    QCOM_USB_CONFIG_START_FN  StartFn = NULL;
    CopyMem (&StartFn, (UINT8 *)mUsbConfigProto + QCOM_USB_CONFIG_OFF_START, sizeof (StartFn));
    if (StartFn != NULL) {
      StartFn (mUsbConfigProto, QCOM_USB_CORE_0, QCOM_USB_MODE_DEVICE_SS);
    }
    mSwitchedToHost = FALSE;
  }

  if (mEnabledSchgOtg && (mPmicSchgProto != NULL)) {
    QCOM_SCHG_ENABLE_OTG_FN  EnOtgFn = NULL;
    CopyMem (&EnOtgFn, (UINT8 *)mPmicSchgProto + QCOM_SCHG_OFF_ENABLE_OTG, sizeof (EnOtgFn));
    if (EnOtgFn != NULL) {
      EnOtgFn (mSchgPmicIdx, FALSE);
    }
    mEnabledSchgOtg = FALSE;
  }

  if (mEnabledVbus && (mUsbPwrProto != NULL)) {
    QCOM_USBPWR_SET_VBUS_FN  SetVbusFn = NULL;
    CopyMem (&SetVbusFn, (UINT8 *)mUsbPwrProto + QCOM_USBPWR_OFF_SET_VBUS_EN, sizeof (SetVbusFn));
    if (SetVbusFn != NULL) {
      SetVbusFn (0, FALSE);
    }
    mEnabledVbus = FALSE;
  }

  if (mAcpiReplaced) {
    if (mOrigAcpi20 != NULL) {
      gBS->InstallConfigurationTable (&gEfiAcpi20TableGuid, mOrigAcpi20);
    }
    if (mOrigAcpi10 != NULL) {
      gBS->InstallConfigurationTable (&gEfiAcpi10TableGuid, mOrigAcpi10);
    }
    if (mOrigFdt != NULL) {
      gBS->InstallConfigurationTable (&mBixiFdtTableGuid, mOrigFdt);
    }
    mAcpiReplaced = FALSE;
  }

  if (mAcpiPoolPhys != 0) {
    gBS->FreePages (mAcpiPoolPhys, ACPI_POOL_PAGES);
    mAcpiPoolPhys = 0;
  }
}

STATIC
EFI_STATUS
InstallBixiAcpiTables (
  VOID
  )
{
  EFI_STATUS                                    Status;
  EFI_PHYSICAL_ADDRESS                          PoolPhys = 0xFFFFFFFFULL;
  UINT8                                         *Cursor;
  EFI_ACPI_DESCRIPTION_HEADER                   *Dsdt;
  EFI_ACPI_6_4_FIXED_ACPI_DESCRIPTION_TABLE     *Fadt;
  EFI_ACPI_DESCRIPTION_HEADER                   *Madt;
  EFI_ACPI_DESCRIPTION_HEADER                   *Gtdt;
  EFI_ACPI_DESCRIPTION_HEADER                   *Pptt;
  BIXI_XSDT                                     *Xsdt;
  EFI_ACPI_2_0_ROOT_SYSTEM_DESCRIPTION_POINTER  *Rsdp;

  LogPrint ("\r\n=== [2] Installing Clean SM8750 / bixi Windows ACPI ===\r\n");

  EfiGetSystemConfigurationTable (&gEfiAcpi20TableGuid, &mOrigAcpi20);
  EfiGetSystemConfigurationTable (&gEfiAcpi10TableGuid, &mOrigAcpi10);
  EfiGetSystemConfigurationTable (&mBixiFdtTableGuid, &mOrigFdt);

  Status = gBS->AllocatePages (AllocateMaxAddress, EfiACPIReclaimMemory, ACPI_POOL_PAGES, &PoolPhys);
  if (EFI_ERROR (Status)) {
    LogPrint ("  ERROR: AllocatePages(<4GiB, ACPIReclaim) failed: %r\r\n", Status);
    return Status;
  }

  mAcpiPoolPhys = PoolPhys;
  ZeroMem ((VOID *)(UINTN)PoolPhys, ACPI_POOL_PAGES * 4096);
  Cursor = (UINT8 *)(UINTN)PoolPhys;

  // 1. DSDT
  Dsdt = (EFI_ACPI_DESCRIPTION_HEADER *)Cursor;
  CopyMem (Dsdt, gBixiDsdtAml, sizeof (gBixiDsdtAml));
  FixAcpiHeaderChecksum (Dsdt);
  Cursor = (UINT8 *)ALIGN_POINTER (Cursor + sizeof (gBixiDsdtAml), 64);

  // 2. FADT (link both 32-bit Dsdt and 64-bit XDsdt to our clean DSDT)
  Fadt = (EFI_ACPI_6_4_FIXED_ACPI_DESCRIPTION_TABLE *)Cursor;
  CopyMem (Fadt, gBixiFadtAcpi, sizeof (gBixiFadtAcpi));
  Fadt->FirmwareCtrl  = 0;
  Fadt->XFirmwareCtrl = 0;
  Fadt->Dsdt          = (UINT32)(UINTN)Dsdt;
  Fadt->XDsdt         = (UINT64)(UINTN)Dsdt;
  FixAcpiHeaderChecksum (&Fadt->Header);
  Cursor = (UINT8 *)ALIGN_POINTER (Cursor + sizeof (gBixiFadtAcpi), 64);

  // 3. MADT (708 bytes, 8-core Oryon V2 GICv3, NO Gunyah-trapped GIC ITS)
  Madt = (EFI_ACPI_DESCRIPTION_HEADER *)Cursor;
  CopyMem (Madt, gBixiMadtAcpi, sizeof (gBixiMadtAcpi));
  FixAcpiHeaderChecksum (Madt);
  Cursor = (UINT8 *)ALIGN_POINTER (Cursor + sizeof (gBixiMadtAcpi), 64);

  // 4. GTDT (104 bytes, aligned with stock bixi 05_GTDT.bin flags=0x4)
  Gtdt = (EFI_ACPI_DESCRIPTION_HEADER *)Cursor;
  CopyMem (Gtdt, gBixiGtdtAcpi, sizeof (gBixiGtdtAcpi));
  FixAcpiHeaderChecksum (Gtdt);
  Cursor = (UINT8 *)ALIGN_POINTER (Cursor + sizeof (gBixiGtdtAcpi), 64);

  // 5. PPTT (832 bytes, 6+2 cluster + 12 MiB shared L2)
  Pptt = (EFI_ACPI_DESCRIPTION_HEADER *)Cursor;
  CopyMem (Pptt, gBixiPpttAcpi, sizeof (gBixiPpttAcpi));
  FixAcpiHeaderChecksum (Pptt);
  Cursor = (UINT8 *)ALIGN_POINTER (Cursor + sizeof (gBixiPpttAcpi), 64);

  // 6. XSDT
  Xsdt = (BIXI_XSDT *)Cursor;
  Xsdt->Header.Signature       = EFI_ACPI_6_4_EXTENDED_SYSTEM_DESCRIPTION_TABLE_SIGNATURE;
  Xsdt->Header.Length          = sizeof (BIXI_XSDT);
  Xsdt->Header.Revision        = EFI_ACPI_6_4_EXTENDED_SYSTEM_DESCRIPTION_TABLE_REVISION;
  CopyMem (Xsdt->Header.OemId, "XIAOMI", 6);
  Xsdt->Header.OemTableId      = SIGNATURE_64 ('B', 'I', 'X', 'I', '8', '7', '5', '0');
  Xsdt->Header.OemRevision     = 0x20261231;
  Xsdt->Header.CreatorId       = SIGNATURE_32 ('B', 'I', 'X', 'I');
  Xsdt->Header.CreatorRevision = 1;
  Xsdt->Entry[0]               = (UINT64)(UINTN)Fadt;
  Xsdt->Entry[1]               = (UINT64)(UINTN)Madt;
  Xsdt->Entry[2]               = (UINT64)(UINTN)Gtdt;
  Xsdt->Entry[3]               = (UINT64)(UINTN)Pptt;
  FixAcpiHeaderChecksum (&Xsdt->Header);
  Cursor = (UINT8 *)ALIGN_POINTER (Cursor + sizeof (BIXI_XSDT), 64);

  // 7. RSDP v2.0
  Rsdp = (EFI_ACPI_2_0_ROOT_SYSTEM_DESCRIPTION_POINTER *)Cursor;
  Rsdp->Signature        = EFI_ACPI_2_0_ROOT_SYSTEM_DESCRIPTION_POINTER_SIGNATURE;
  CopyMem (Rsdp->OemId, "XIAOMI", 6);
  Rsdp->Revision         = EFI_ACPI_2_0_ROOT_SYSTEM_DESCRIPTION_POINTER_REVISION;
  Rsdp->RsdtAddress      = 0;
  Rsdp->Length           = sizeof (EFI_ACPI_2_0_ROOT_SYSTEM_DESCRIPTION_POINTER);
  Rsdp->XsdtAddress      = (UINT64)(UINTN)Xsdt;
  Rsdp->Checksum         = 0;
  Rsdp->Checksum         = CalculateCheckSum8 ((UINT8 *)Rsdp, 20);
  Rsdp->ExtendedChecksum = 0;
  Rsdp->ExtendedChecksum = CalculateCheckSum8 ((UINT8 *)Rsdp, Rsdp->Length);

  // Verify every single table checksum before touching system table
  if ((CalculateSum8 ((UINT8 *)Dsdt, Dsdt->Length) != 0) ||
      (CalculateSum8 ((UINT8 *)Fadt, Fadt->Header.Length) != 0) ||
      (CalculateSum8 ((UINT8 *)Madt, Madt->Length) != 0) ||
      (CalculateSum8 ((UINT8 *)Gtdt, Gtdt->Length) != 0) ||
      (CalculateSum8 ((UINT8 *)Pptt, Pptt->Length) != 0) ||
      (CalculateSum8 ((UINT8 *)Xsdt, Xsdt->Header.Length) != 0) ||
      (CalculateSum8 ((UINT8 *)Rsdp, 20) != 0) ||
      (CalculateSum8 ((UINT8 *)Rsdp, Rsdp->Length) != 0))
  {
    LogPrint ("  ERROR: ACPI checksum self-check failed!\r\n");
    RestoreOriginalTables ();
    return EFI_CRC_ERROR;
  }

  Status = gBS->InstallConfigurationTable (&gEfiAcpi20TableGuid, Rsdp);
  if (EFI_ERROR (Status)) {
    LogPrint ("  ERROR: InstallConfigurationTable(ACPI20) failed: %r\r\n", Status);
    RestoreOriginalTables ();
    return Status;
  }

  // Clear ACPI 1.0 and FDT entries so Windows exclusively consumes clean ACPI 2.0
  gBS->InstallConfigurationTable (&gEfiAcpi10TableGuid, NULL);
  gBS->InstallConfigurationTable (&mBixiFdtTableGuid, NULL);
  mAcpiReplaced = TRUE;

  LogPrint ("  [OK] Installed clean RSDP @0x%08lx -> XSDT @0x%08lx\r\n",
            (UINT64)(UINTN)Rsdp, (UINT64)(UINTN)Xsdt);
  LogPrint ("       DSDT=%u B @0x%08lx | FACP=%u B | APIC=%u B (no ITS) | GTDT=%u B (flags=0x4) | PPTT=%u B\r\n",
            Dsdt->Length, (UINT64)(UINTN)Dsdt,
            Fadt->Header.Length, Madt->Length, Gtdt->Length, Pptt->Length);
  return EFI_SUCCESS;
}

STATIC
UINTN
CountProtocolHandles (
  IN EFI_GUID  *Guid
  )
{
  EFI_HANDLE  *Handles = NULL;
  UINTN       Count    = 0;

  if (!EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, Guid, NULL, &Count, &Handles))) {
    if (Handles != NULL) {
      FreePool (Handles);
    }
    return Count;
  }
  return 0;
}

STATIC
VOID
EnableUsbTypeCVbus (
  IN EFI_HANDLE  ImageHandle
  )
{
  EFI_STATUS                  Status;
  QCOM_USBPWR_GET_BOOL_FN     GetVbusOkFn  = NULL;
  QCOM_USBPWR_SET_VBUS_FN     SetVbusFn    = NULL;
  QCOM_SCHG_GET_PMIC_INFO_FN  GetPmicInfFn = NULL;
  QCOM_SCHG_SET_OTG_ILIM_FN   SetOtgIlimFn = NULL;
  QCOM_SCHG_ENABLE_OTG_FN     EnOtgFn      = NULL;
  QCOM_SCHG_GET_OTG_STATUS_FN GetOtgStFn   = NULL;
  BOOLEAN                     VbusOk       = FALSE;
  UINT32                      PmicInfo[32];
  UINT32                      OtgSt        = 0xFF;

  Status = gBS->LocateProtocol (&mQcomUsbPwrCtrlProtocolGuid, NULL, &mUsbPwrProto);
  LogPrint ("  QcomUsbPwrCtrlProtocol: %a (%r)\r\n", EFI_ERROR (Status) ? "ABSENT" : "PRESENT", Status);
  if (mUsbPwrProto != NULL) {
    CopyMem (&GetVbusOkFn, (UINT8 *)mUsbPwrProto + QCOM_USBPWR_OFF_GET_VBUS_OK, sizeof (GetVbusOkFn));
    CopyMem (&SetVbusFn,   (UINT8 *)mUsbPwrProto + QCOM_USBPWR_OFF_SET_VBUS_EN, sizeof (SetVbusFn));
    if (SetVbusFn != NULL) {
      Status = SetVbusFn (0, TRUE);
      LogPrint ("  UsbPwrCtrl.SetVbusEn(0, 1) -> %r\r\n", Status);
      if (!EFI_ERROR (Status)) {
        mEnabledVbus = TRUE;
      }
    }
  }

  Status = gBS->LocateProtocol (&mQcomPmicSchgProtocolGuid, NULL, &mPmicSchgProto);
  LogPrint ("  QcomPmicSchgProtocol  : %a (%r)\r\n", EFI_ERROR (Status) ? "ABSENT" : "PRESENT", Status);
  if (mPmicSchgProto != NULL) {
    CopyMem (&GetPmicInfFn, (UINT8 *)mPmicSchgProto + QCOM_SCHG_OFF_GET_PMIC_INFO,  sizeof (GetPmicInfFn));
    CopyMem (&SetOtgIlimFn, (UINT8 *)mPmicSchgProto + QCOM_SCHG_OFF_SET_OTG_ILIM,   sizeof (SetOtgIlimFn));
    CopyMem (&EnOtgFn,      (UINT8 *)mPmicSchgProto + QCOM_SCHG_OFF_ENABLE_OTG,     sizeof (EnOtgFn));
    CopyMem (&GetOtgStFn,   (UINT8 *)mPmicSchgProto + QCOM_SCHG_OFF_GET_OTG_STATUS, sizeof (GetOtgStFn));

    ZeroMem (PmicInfo, sizeof (PmicInfo));
    if (GetPmicInfFn != NULL) {
      Status = GetPmicInfFn (PmicInfo);
      LogPrint ("  Schg.GetPmicInfo -> %r (idx@+0x20=%u, raw0..3=%u,%u,%u,%u)\r\n",
                Status, PmicInfo[8], PmicInfo[0], PmicInfo[1], PmicInfo[2], PmicInfo[3]);
      if (!EFI_ERROR (Status) && (PmicInfo[8] < 16)) {
        mSchgPmicIdx = PmicInfo[8];
      }
    }

    SaveLogToOwnVolume (ImageHandle);

    if (SetOtgIlimFn != NULL) {
      Status = SetOtgIlimFn (mSchgPmicIdx, 900);
      LogPrint ("  Schg.SetOtgIlim(pmic=%u, 900mA) -> %r\r\n", mSchgPmicIdx, Status);
    }
    if (EnOtgFn != NULL) {
      Status = EnOtgFn (mSchgPmicIdx, TRUE);
      LogPrint ("  Schg.EnableOtg(pmic=%u, TRUE)   -> %r\r\n", mSchgPmicIdx, Status);
      if (!EFI_ERROR (Status)) {
        mEnabledSchgOtg = TRUE;
      }
    }
    WaitMsWithEvents (500);
    if (GetOtgStFn != NULL) {
      Status = GetOtgStFn (mSchgPmicIdx, &OtgSt);
      LogPrint ("  Schg.GetOtgStatus(pmic=%u)      -> %u (%r)\r\n", mSchgPmicIdx, OtgSt, Status);
    }
  }

  if (GetVbusOkFn != NULL) {
    VbusOk = FALSE;
    Status = GetVbusOkFn (0, &VbusOk);
    LogPrint ("  VBUS SrcOK (after)    : %u (%r)\r\n", VbusOk ? 1 : 0, Status);
  }
}

STATIC
VOID
SwitchQcomUsbToHost (
  IN EFI_HANDLE  ImageHandle
  )
{
  EFI_STATUS                     Status;
  VOID                           *ProtoProbe = NULL;
  QCOM_USB_CONFIG_GET_MODES_FN   GetModesFn  = NULL;
  QCOM_USB_CONFIG_START_FN       StartFn     = NULL;
  QCOM_USB_CONFIG_STOP_FN        StopFn      = NULL;
  UINT32                         Modes       = 0;

  Status = gBS->LocateProtocol (&mQcomUsbConfigProtocolGuid, NULL, &mUsbConfigProto);
  LogPrint ("  QcomUsbConfigProtocol : %a (%r)\r\n", EFI_ERROR (Status) ? "ABSENT" : "PRESENT", Status);
  Status = gBS->LocateProtocol (&mQcomUsbInitProtocolGuid, NULL, &ProtoProbe);
  LogPrint ("  QcomUsbInitProtocol   : %a (%r)\r\n", EFI_ERROR (Status) ? "ABSENT" : "PRESENT", Status);
  Status = gBS->LocateProtocol (&mQcomUsbfnIoProtocolGuid, NULL, &ProtoProbe);
  LogPrint ("  UsbfnIoProtocol       : %a (%r)\r\n", EFI_ERROR (Status) ? "ABSENT" : "PRESENT", Status);

  // Power up 5V USB-C OTG VBUS first so attached flash drives wake up before XHCI probe
  EnableUsbTypeCVbus (ImageHandle);

  if (mUsbConfigProto == NULL) {
    return;
  }

  CopyMem (&GetModesFn, (UINT8 *)mUsbConfigProto + QCOM_USB_CONFIG_OFF_GET_MODES, sizeof (GetModesFn));
  CopyMem (&StartFn,    (UINT8 *)mUsbConfigProto + QCOM_USB_CONFIG_OFF_START,     sizeof (StartFn));
  CopyMem (&StopFn,     (UINT8 *)mUsbConfigProto + QCOM_USB_CONFIG_OFF_STOP,      sizeof (StopFn));

  if (GetModesFn != NULL) {
    Status = GetModesFn (mUsbConfigProto, QCOM_USB_CORE_0, &Modes);
    LogPrint ("  Core0 SupportedModes  : 0x%x (%r)\r\n", Modes, Status);
  }

  // Only force-switch if Host Controller is not already active
  if ((CountProtocolHandles (&gEfiUsb2HcProtocolGuid) == 0) && (StartFn != NULL)) {
    LogPrint ("  Switching USB Core0 from Device -> Host (XHCI, 0x08)...\r\n");
    SaveLogToOwnVolume (ImageHandle);

    Status = StartFn (mUsbConfigProto, QCOM_USB_CORE_0, QCOM_USB_MODE_HOST_XHCI);
    LogPrint ("  StartController(0, HOST) -> %r\r\n", Status);
    if (EFI_ERROR (Status) && (StopFn != NULL)) {
      EFI_STATUS  StopSt = StopFn (mUsbConfigProto, QCOM_USB_CORE_0, QCOM_USB_MODE_DEVICE_SS);
      LogPrint ("  Retry: StopController(0, DEVICE) -> %r\r\n", StopSt);
      WaitMsWithEvents (300);
      Status = StartFn (mUsbConfigProto, QCOM_USB_CORE_0, QCOM_USB_MODE_HOST_XHCI);
      LogPrint ("  Retry: StartController(0, HOST)  -> %r\r\n", Status);
    }

    if (!EFI_ERROR (Status)) {
      mSwitchedToHost = TRUE;
      LogPrint ("  Waiting 1500 ms for USB-C link & flash drive boot...\r\n");
      WaitMsWithEvents (1500);
    }
  }
}

STATIC
VOID
DumpXhciBar0Regs (
  IN EFI_HANDLE  HcHandle
  )
{
  EFI_PCI_IO_PROTOCOL  *PciIo   = NULL;
  UINT32               Cap0     = 0;
  UINT32               Hcs1     = 0;
  UINT32               UsbCmd   = 0;
  UINT32               UsbSts   = 0;
  UINT32               PortSc0  = 0;
  UINT32               PortSc1  = 0;
  UINT32               CapLen;

  if (EFI_ERROR (gBS->HandleProtocol (HcHandle, &gEfiPciIoProtocolGuid, (VOID **)&PciIo)) || (PciIo == NULL)) {
    return;
  }
  if (EFI_ERROR (PciIo->Mem.Read (PciIo, EfiPciIoWidthUint32, 0, 0x00, 1, &Cap0))) {
    return;
  }
  CapLen = Cap0 & 0xFFU;
  PciIo->Mem.Read (PciIo, EfiPciIoWidthUint32, 0, 0x04, 1, &Hcs1);
  if ((CapLen >= 0x20U) && (CapLen <= 0x80U)) {
    PciIo->Mem.Read (PciIo, EfiPciIoWidthUint32, 0, CapLen + 0x00,  1, &UsbCmd);
    PciIo->Mem.Read (PciIo, EfiPciIoWidthUint32, 0, CapLen + 0x04,  1, &UsbSts);
    PciIo->Mem.Read (PciIo, EfiPciIoWidthUint32, 0, CapLen + 0x400, 1, &PortSc0);
    PciIo->Mem.Read (PciIo, EfiPciIoWidthUint32, 0, CapLen + 0x410, 1, &PortSc1);
  }
  LogPrint ("    XHCI BAR0: CapLen=0x%02x HCS1=0x%08x CMD=0x%08x STS=0x%08x PORTSC0=0x%08x PORTSC1=0x%08x\r\n",
            CapLen, Hcs1, UsbCmd, UsbSts, PortSc0, PortSc1);
}

STATIC
VOID
ProbeAndReconnectUsb2Hc (
  VOID
  )
{
  EFI_STATUS             Status;
  EFI_HANDLE             *HcHandles = NULL;
  UINTN                  HcCount    = 0;
  UINTN                  Idx;

  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiUsb2HcProtocolGuid, NULL, &HcCount, &HcHandles);
  if (EFI_ERROR (Status) || (HcHandles == NULL) || (HcCount == 0)) {
    return;
  }

  for (Idx = 0; Idx < HcCount; Idx++) {
    EFI_USB2_HC_PROTOCOL  *Usb2Hc   = NULL;
    EFI_USB_HC_STATE      HcState   = EfiUsbHcStateHalt;
    UINT8                 MaxSpeed  = 0;
    UINT8                 PortCount = 0;
    UINT8                 Is64Bit   = 0;

    if (EFI_ERROR (gBS->HandleProtocol (HcHandles[Idx], &gEfiUsb2HcProtocolGuid, (VOID **)&Usb2Hc)) || (Usb2Hc == NULL)) {
      continue;
    }

    Status = Usb2Hc->GetState (Usb2Hc, &HcState);
    LogPrint ("  Usb2Hc[%u]: State=%u (%r)\r\n", (UINT32)Idx, (UINT32)HcState, Status);
    if (!EFI_ERROR (Status) && (HcState != EfiUsbHcStateOperational)) {
      EFI_STATUS  StSet = Usb2Hc->SetState (Usb2Hc, EfiUsbHcStateOperational);
      LogPrint ("    SetState(Operational) -> %r\r\n", StSet);
      WaitMsWithEvents (300);
    }

    DumpXhciBar0Regs (HcHandles[Idx]);

    Status = Usb2Hc->GetCapability (Usb2Hc, &MaxSpeed, &PortCount, &Is64Bit);
    LogPrint ("  Usb2Hc[%u]: Cap(%r) MaxSpeed=%u Ports=%u Is64=%u\r\n",
              (UINT32)Idx, Status, MaxSpeed, PortCount, Is64Bit);

    for (UINT8 p = 0; p < PortCount && p < 8; p++) {
      EFI_USB_PORT_STATUS  Ps;
      Usb2Hc->SetRootHubPortFeature (Usb2Hc, p, EfiUsbPortPower);
      ZeroMem (&Ps, sizeof (Ps));
      Status = Usb2Hc->GetRootHubPortStatus (Usb2Hc, p, &Ps);
      LogPrint ("    RootPort[%u]: (%r) Stat=0x%04x Chg=0x%04x [CONN=%u EN=%u PWR=%u HS=%u]\r\n",
                p, Status, Ps.PortStatus, Ps.PortChangeStatus,
                (Ps.PortStatus & USB_PORT_STAT_CONNECTION) ? 1 : 0,
                (Ps.PortStatus & USB_PORT_STAT_ENABLE) ? 1 : 0,
                (Ps.PortStatus & USB_PORT_STAT_POWER) ? 1 : 0,
                (Ps.PortStatus & USB_PORT_STAT_HIGH_SPEED) ? 1 : 0);
    }
  }

  // If UsbBusDxe bound before the drive finished powering up, bounce Disconnect+Connect to force full port scan
  if (CountProtocolHandles (&gEfiUsbIoProtocolGuid) == 0) {
    LogPrint ("  UsbIo=0 -> bouncing Disconnect+Connect on Usb2Hc to force UsbBusDxe rescan...\r\n");
    WaitMsWithEvents (500);
    for (Idx = 0; Idx < HcCount; Idx++) {
      gBS->DisconnectController (HcHandles[Idx], NULL, NULL);
    }
    WaitMsWithEvents (300);
    for (Idx = 0; Idx < HcCount; Idx++) {
      gBS->ConnectController (HcHandles[Idx], NULL, NULL, TRUE);
    }
    WaitMsWithEvents (1200);

    for (Idx = 0; Idx < HcCount; Idx++) {
      EFI_USB2_HC_PROTOCOL  *Usb2Hc   = NULL;
      UINT8                 MaxSpeed  = 0;
      UINT8                 PortCount = 0;
      UINT8                 Is64Bit   = 0;
      if (EFI_ERROR (gBS->HandleProtocol (HcHandles[Idx], &gEfiUsb2HcProtocolGuid, (VOID **)&Usb2Hc)) || (Usb2Hc == NULL)) {
        continue;
      }
      DumpXhciBar0Regs (HcHandles[Idx]);
      if (!EFI_ERROR (Usb2Hc->GetCapability (Usb2Hc, &MaxSpeed, &PortCount, &Is64Bit))) {
        for (UINT8 p = 0; p < PortCount && p < 8; p++) {
          EFI_USB_PORT_STATUS  Ps;
          ZeroMem (&Ps, sizeof (Ps));
          Status = Usb2Hc->GetRootHubPortStatus (Usb2Hc, p, &Ps);
          LogPrint ("    RootPort[%u] (after): (%r) Stat=0x%04x Chg=0x%04x [CONN=%u EN=%u PWR=%u HS=%u]\r\n",
                    p, Status, Ps.PortStatus, Ps.PortChangeStatus,
                    (Ps.PortStatus & USB_PORT_STAT_CONNECTION) ? 1 : 0,
                    (Ps.PortStatus & USB_PORT_STAT_ENABLE) ? 1 : 0,
                    (Ps.PortStatus & USB_PORT_STAT_POWER) ? 1 : 0,
                    (Ps.PortStatus & USB_PORT_STAT_HIGH_SPEED) ? 1 : 0);
        }
      }
    }
  }

  FreePool (HcHandles);
}

STATIC
VOID
ReconnectUsbAndStorage (
  IN EFI_HANDLE  ImageHandle
  )
{
  EFI_STATUS  Status;
  EFI_EVENT   UsbEvt = NULL;
  EFI_HANDLE  *Handles;
  UINTN       Count;
  UINTN       Idx;
  EFI_GUID    *Guids[4];

  LogPrint ("\r\n=== [3] Probing USB-C Host & Storage Volumes ===\r\n");

  SwitchQcomUsbToHost (ImageHandle);

  if (CountProtocolHandles (&gEfiUsb2HcProtocolGuid) == 0) {
    Status = gBS->CreateEventEx (
                    EVT_NOTIFY_SIGNAL,
                    TPL_CALLBACK,
                    DummyUsbNotify,
                    NULL,
                    &mQcomInitUsbControllerGuid,
                    &UsbEvt
                    );
    if (!EFI_ERROR (Status) && (UsbEvt != NULL)) {
      gBS->SignalEvent (UsbEvt);
      gBS->CloseEvent (UsbEvt);
      LogPrint ("  Fallback: signaled InitUsbControllerGuid; waiting 1500 ms...\r\n");
      WaitMsWithEvents (1500);
    }
  }

  ProbeAndReconnectUsb2Hc ();

  Guids[0] = &gEfiPciIoProtocolGuid;
  Guids[1] = &gEfiUsb2HcProtocolGuid;
  Guids[2] = &gEfiUsbIoProtocolGuid;
  Guids[3] = &gEfiBlockIoProtocolGuid;

  for (UINTN g = 0; g < 4; g++) {
    Handles = NULL;
    Count   = 0;
    if (!EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, Guids[g], NULL, &Count, &Handles)) && (Handles != NULL)) {
      for (Idx = 0; Idx < Count; Idx++) {
        gBS->ConnectController (Handles[Idx], NULL, NULL, TRUE);
      }
      FreePool (Handles);
    }
  }

  LogPrint ("  Bus handles: PciIo=%u | Usb2Hc=%u | UsbIo=%u | BlockIo=%u\r\n",
            (UINT32)CountProtocolHandles (&gEfiPciIoProtocolGuid),
            (UINT32)CountProtocolHandles (&gEfiUsb2HcProtocolGuid),
            (UINT32)CountProtocolHandles (&gEfiUsbIoProtocolGuid),
            (UINT32)CountProtocolHandles (&gEfiBlockIoProtocolGuid));

  // Dump any removable BlockIo devices even if not yet FAT32-formatted
  Handles = NULL;
  Count   = 0;
  if (!EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &Count, &Handles)) && (Handles != NULL)) {
    UINTN  RemovCount = 0;
    for (Idx = 0; Idx < Count; Idx++) {
      EFI_BLOCK_IO_PROTOCOL  *Blk = NULL;
      if (!EFI_ERROR (gBS->HandleProtocol (Handles[Idx], &gEfiBlockIoProtocolGuid, (VOID **)&Blk)) &&
          (Blk != NULL) && (Blk->Media != NULL) && Blk->Media->RemovableMedia)
      {
        UINT64  MiB = ((Blk->Media->LastBlock + 1ULL) * Blk->Media->BlockSize) / (1024ULL * 1024ULL);
        CHAR16  *DpTxt = ConvertDevicePathToText (DevicePathFromHandle (Handles[Idx]), TRUE, TRUE);
        RemovCount++;
        if (DpTxt != NULL) {
          if (StrLen (DpTxt) > 96) {
            DpTxt[96] = L'\0';
          }
          LogPrint ("  [REMOVABLE BLK #%u] Part=%u BlkSz=%u Size~%lu MiB DP=%s\r\n",
                    (UINT32)RemovCount, Blk->Media->LogicalPartition ? 1 : 0,
                    Blk->Media->BlockSize, MiB, DpTxt);
          FreePool (DpTxt);
        } else {
          LogPrint ("  [REMOVABLE BLK #%u] Part=%u BlkSz=%u Size~%lu MiB\r\n",
                    (UINT32)RemovCount, Blk->Media->LogicalPartition ? 1 : 0,
                    Blk->Media->BlockSize, MiB);
        }
      }
    }
    if (RemovCount == 0) {
      LogPrint ("  Removable BlockIo devices: 0\r\n");
    }
    FreePool (Handles);
  }
}

STATIC
BOOLEAN
FindWindowsBootManager (
  IN  EFI_HANDLE  ImageHandle,
  OUT EFI_HANDLE  *OutVolumeHandle,
  OUT CHAR16      *OutPathBuf,
  IN  UINTN       OutPathBufBytes
  )
{
  EFI_STATUS                   Status;
  EFI_LOADED_IMAGE_PROTOCOL    *LoadedImage = NULL;
  EFI_HANDLE                   SelfDev      = NULL;
  EFI_HANDLE                   *Handles     = NULL;
  UINTN                        Count        = 0;
  UINTN                        Idx;
  CONST CHAR16                 *Candidates[2];

  *OutVolumeHandle = NULL;
  Candidates[0]    = L"\\EFI\\Microsoft\\Boot\\bootmgfw.efi";
  Candidates[1]    = L"\\EFI\\bixi\\bootmgfw.efi";

  if (!EFI_ERROR (gBS->HandleProtocol (ImageHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&LoadedImage)) &&
      (LoadedImage != NULL))
  {
    SelfDev = LoadedImage->DeviceHandle;
  }

  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL, &Count, &Handles);
  if (EFI_ERROR (Status) || (Handles == NULL) || (Count == 0)) {
    LogPrint ("  No SimpleFileSystem volumes found (%r)\r\n", Status);
    return FALSE;
  }

  LogPrint ("  SimpleFileSystem FAT volumes (%u):\r\n", (UINT32)Count);
  for (Idx = 0; Idx < Count; Idx++) {
    EFI_BLOCK_IO_PROTOCOL  *Blk   = NULL;
    BOOLEAN                Remov  = FALSE;
    UINT64                 MiB    = 0;
    UINT32                 BlkSz  = 0;
    BOOLEAN                IsSelf = (Handles[Idx] == SelfDev);
    CHAR16                 *DpTxt = NULL;

    if (!EFI_ERROR (gBS->HandleProtocol (Handles[Idx], &gEfiBlockIoProtocolGuid, (VOID **)&Blk)) &&
        (Blk != NULL) && (Blk->Media != NULL))
    {
      Remov = Blk->Media->RemovableMedia;
      BlkSz = Blk->Media->BlockSize;
      MiB   = ((Blk->Media->LastBlock + 1ULL) * BlkSz) / (1024ULL * 1024ULL);
    }

    DpTxt = ConvertDevicePathToText (DevicePathFromHandle (Handles[Idx]), TRUE, TRUE);
    if (DpTxt != NULL) {
      if (StrLen (DpTxt) > 96) {
        DpTxt[96] = L'\0';
      }
      LogPrint ("    FS[%02u]%a: Remov=%u BlkSz=%u Size~%lu MiB DP=%s\r\n",
                (UINT32)Idx, IsSelf ? " [SELF]" : "", Remov ? 1 : 0, BlkSz, MiB, DpTxt);
      FreePool (DpTxt);
    } else {
      LogPrint ("    FS[%02u]%a: Remov=%u BlkSz=%u Size~%lu MiB\r\n",
                (UINT32)Idx, IsSelf ? " [SELF]" : "", Remov ? 1 : 0, BlkSz, MiB);
    }
  }

  // Two passes: removable USB drives first, then internal UFS volumes
  for (UINTN Pass = 0; Pass < 2; Pass++) {
    for (Idx = 0; Idx < Count; Idx++) {
      EFI_BLOCK_IO_PROTOCOL            *Blk   = NULL;
      EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs    = NULL;
      EFI_FILE_PROTOCOL                *Root  = NULL;
      BOOLEAN                          Remov  = FALSE;

      if (!EFI_ERROR (gBS->HandleProtocol (Handles[Idx], &gEfiBlockIoProtocolGuid, (VOID **)&Blk)) &&
          (Blk != NULL) && (Blk->Media != NULL))
      {
        Remov = Blk->Media->RemovableMedia;
      }
      if (((Pass == 0) && !Remov) || ((Pass == 1) && Remov)) {
        continue;
      }
      if (EFI_ERROR (gBS->HandleProtocol (Handles[Idx], &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs)) || (Fs == NULL)) {
        continue;
      }
      if (EFI_ERROR (Fs->OpenVolume (Fs, &Root)) || (Root == NULL)) {
        continue;
      }

      for (UINTN c = 0; c < 2; c++) {
        EFI_FILE_PROTOCOL  *Test = NULL;
        if (!EFI_ERROR (Root->Open (Root, &Test, (CHAR16 *)Candidates[c], EFI_FILE_MODE_READ, 0)) && (Test != NULL)) {
          Test->Close (Test);
          Root->Close (Root);
          *OutVolumeHandle = Handles[Idx];
          UnicodeSPrint (OutPathBuf, OutPathBufBytes, L"%s", Candidates[c]);
          LogPrint ("  [FOUND] Windows Boot Manager on FS[%02u] (Remov=%u): %s\r\n",
                    (UINT32)Idx, Remov ? 1 : 0, Candidates[c]);
          FreePool (Handles);
          return TRUE;
        }
      }
      Root->Close (Root);
    }
  }

  FreePool (Handles);
  LogPrint ("  No \\EFI\\Microsoft\\Boot\\bootmgfw.efi found yet.\r\n");
  return FALSE;
}

EFI_STATUS
EFIAPI
UefiMain (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS                Status;
  EFI_HANDLE                WinVol   = NULL;
  CHAR16                    WinPath[128];
  EFI_DEVICE_PATH_PROTOCOL  *WinDp   = NULL;
  EFI_HANDLE                WinImage = NULL;
  EFI_INPUT_KEY             Key;

  mLogBuf = AllocateZeroPool (LOG_BUF_CAP);
  if (gST->ConOut != NULL) {
    gST->ConOut->ClearScreen (gST->ConOut);
  }

  LogPrint ("=========================================================\r\n");
  LogPrint (" bixi-woa Stage 2 Zero-Flash Windows Loader (SM8750 / O8)\r\n");
  LogPrint ("=========================================================\r\n");

  // 1. Backup stock QCOM ACPI tables once for driver reverse engineering
  BackupStockAcpiOnce (ImageHandle);

  // 2. Replace UEFI ACPI 2.0 tables with clean SM8750/bixi tables (no ITS, real DSDT)
  Status = InstallBixiAcpiTables ();
  if (EFI_ERROR (Status)) {
    SaveLogToOwnVolume (ImageHandle);
    RestoreOriginalTables ();
    gBS->Stall (5000000);
    if (mLogBuf != NULL) {
      FreePool (mLogBuf);
    }
    return Status;
  }

  // 3. Probe USB-C Host + FAT volumes (with interactive rescan loop if bootmgfw.efi absent)
  for (;;) {
    ReconnectUsbAndStorage (ImageHandle);
    if (FindWindowsBootManager (ImageHandle, &WinVol, WinPath, sizeof (WinPath))) {
      break;
    }

    SaveLogToOwnVolume (ImageHandle);
    Print (L"\r\n[Vol+] Rescan USB drive   |   [Vol-] or 15s timeout -> Return to PABL-FB\r\n");

    if (gST->ConIn != NULL) {
      gST->ConIn->Reset (gST->ConIn, FALSE);
    }

    BOOLEAN  Rescan = FALSE;
    for (UINTN ticks = 150; ticks > 0; ticks--) {
      if ((gST->ConIn != NULL) && !EFI_ERROR (gST->ConIn->ReadKeyStroke (gST->ConIn, &Key))) {
        if (Key.ScanCode == SCAN_UP) {
          Rescan = TRUE;
          break;
        }
        if ((Key.ScanCode == SCAN_DOWN) || (Key.ScanCode == SCAN_ESC) || (Key.UnicodeChar == CHAR_CARRIAGE_RETURN)) {
          break;
        }
      }
      gBS->Stall (100000);
    }

    if (!Rescan) {
      LogPrint ("  Restoring stock UEFI tables and returning to PABL-FB...\r\n");
      SaveLogToOwnVolume (ImageHandle);
      RestoreOriginalTables ();
      if (mLogBuf != NULL) {
        FreePool (mLogBuf);
      }
      return EFI_SUCCESS;
    }
    LogPrint ("\r\n--- Rescanning USB-C & storage ---\r\n");
  }

  // 4. Countdown 3 seconds (Vol- cancels back to PABL-FB) before launching Windows
  LogPrint ("\r\n=== [4] Launching Windows Boot Manager in 3s (Vol- to cancel) ===\r\n");
  SaveLogToOwnVolume (ImageHandle);

  if (gST->ConIn != NULL) {
    gST->ConIn->Reset (gST->ConIn, FALSE);
  }
  for (UINTN i = 0; i < 30; i++) {
    if ((gST->ConIn != NULL) && !EFI_ERROR (gST->ConIn->ReadKeyStroke (gST->ConIn, &Key))) {
      if ((Key.ScanCode == SCAN_DOWN) || (Key.ScanCode == SCAN_ESC)) {
        LogPrint ("  Launch canceled by user. Restoring stock tables & returning to PABL-FB.\r\n");
        SaveLogToOwnVolume (ImageHandle);
        RestoreOriginalTables ();
        if (mLogBuf != NULL) {
          FreePool (mLogBuf);
        }
        return EFI_SUCCESS;
      }
    }
    gBS->Stall (100000);
  }

  WinDp = FileDevicePath (WinVol, WinPath);
  if (WinDp == NULL) {
    LogPrint ("  ERROR: FileDevicePath failed!\r\n");
    SaveLogToOwnVolume (ImageHandle);
    RestoreOriginalTables ();
    gBS->Stall (5000000);
    if (mLogBuf != NULL) {
      FreePool (mLogBuf);
    }
    return EFI_OUT_OF_RESOURCES;
  }

  Status = gBS->LoadImage (FALSE, ImageHandle, WinDp, NULL, 0, &WinImage);
  FreePool (WinDp);
  if (EFI_ERROR (Status) || (WinImage == NULL)) {
    LogPrint ("  ERROR: LoadImage(bootmgfw.efi) failed: %r\r\n", Status);
    SaveLogToOwnVolume (ImageHandle);
    RestoreOriginalTables ();
    gBS->Stall (8000000);
    if (mLogBuf != NULL) {
      FreePool (mLogBuf);
    }
    return Status;
  }

  LogPrint ("  LoadImage OK -> calling StartImage(bootmgfw.efi)...\r\n");
  SaveLogToOwnVolume (ImageHandle);

  Status = gBS->StartImage (WinImage, NULL, NULL);
  LogPrint ("  bootmgfw.efi returned: %r\r\n", Status);
  SaveLogToOwnVolume (ImageHandle);
  RestoreOriginalTables ();
  gBS->Stall (8000000);
  if (mLogBuf != NULL) {
    FreePool (mLogBuf);
  }
  return Status;
}
