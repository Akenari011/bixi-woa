/** @file
  bixi-woa Stage 2 Zero-Flash Windows ARM64 Chainloader (BixiWoaLoader.efi).

  Runs inside PABL-FB v3.1.0 without touching boot_a/boot_b, A/B slots, AVB lock
  state, or GPT partitions. Dynamically installs clean SM8750/bixi Windows ACPI
  tables, fast-paths local Windows Boot Manager volumes (e.g. logfs), supports
  powered USB-C Host enumeration as fallback, diagnoses Windows boot readiness,
  and chainloads bootmgfw.efi with full stock-table restoration on exit.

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
#include <Guid/FileInfo.h>
#include <Guid/GlobalVariable.h>

#include "BixiAcpiBlobs.h"

#define BIXI_LOADER_VER  "v0.2.4-stage2-winboot"
#define LOG_BUF_CAP      (64 * 1024)
#define ACPI_POOL_PAGES  4

STATIC EFI_GUID  mBixiFdtTableGuid = {
  0xb1b621d5, 0xf19c, 0x41a5, { 0x83, 0x0b, 0xd9, 0x15, 0x2c, 0x69, 0xaa, 0xe0 }
};

STATIC EFI_GUID  mEfiMemoryAttributeProtocolGuid = {
  0xf4560cf6, 0x40ec, 0x4b4a, { 0xa1, 0x92, 0xbf, 0x1d, 0x57, 0xd0, 0xb1, 0x89 }
};

STATIC EFI_GUID  mQcomInitUsbControllerGuid = {
  0x1c0cffce, 0xfc8d, 0x4e44, { 0x8c, 0x78, 0x9c, 0x9e, 0x5b, 0x53, 0x0d, 0x36 }
};

STATIC EFI_GUID  mQcomUsbConfigProtocolGuid = {
  0xe722b03f, 0xb250, 0x42ce, { 0x8e, 0xbd, 0x5b, 0xd5, 0x18, 0x12, 0xd0, 0x37 }
};

// Verified against bixi Pakala BOOT.MXF.2.5.1 UsbInitDxe + UsbConfigDxe ABI
#define QCOM_USB_CORE_0                0U
#define QCOM_USB_MODE_HOST_XHCI        0x08U
#define QCOM_USB_MODE_DEVICE_SS        0x10U
#define QCOM_USB_CONFIG_OFF_START      0x50U
#define QCOM_USB_CONFIG_OFF_STOP       0x58U
#define QCOM_USB_CONFIG_OFF_GET_MODES  0x80U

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

STATIC CHAR8                 *mLogBuf          = NULL;
STATIC UINTN                 mLogUsed          = 0;
STATIC VOID                  *mOrigAcpi20      = NULL;
STATIC VOID                  *mOrigAcpi10      = NULL;
STATIC VOID                  *mOrigFdt         = NULL;
STATIC EFI_PHYSICAL_ADDRESS  mAcpiPoolPhys     = 0;
STATIC BOOLEAN               mAcpiReplaced     = FALSE;
STATIC VOID                  *mUsbConfigProto  = NULL;
STATIC BOOLEAN               mSwitchedToHost   = FALSE;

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

  // Delete and recreate so the new file has exact length without trailing stale bytes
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
SwitchQcomUsbToHost (
  IN EFI_HANDLE  ImageHandle
  )
{
  EFI_STATUS                     Status;
  QCOM_USB_CONFIG_GET_MODES_FN   GetModesFn  = NULL;
  QCOM_USB_CONFIG_START_FN       StartFn     = NULL;
  QCOM_USB_CONFIG_STOP_FN        StopFn      = NULL;
  UINT32                         Modes       = 0;

  Status = gBS->LocateProtocol (&mQcomUsbConfigProtocolGuid, NULL, &mUsbConfigProto);
  LogPrint ("  QcomUsbConfigProtocol : %a (%r)\r\n", EFI_ERROR (Status) ? "ABSENT" : "PRESENT", Status);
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
      WaitMsWithEvents (1200);
    }
  }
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

  LogPrint ("\r\n=== [3B] Powered USB-C Hub / Removable Storage Fallback ===\r\n");
  LogPrint ("  Note: bixi UEFI locks Type-C to Sink-Only; passive USB drives need a powered hub.\r\n");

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
      WaitMsWithEvents (1200);
    }
  }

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
}

STATIC
BOOLEAN
FindWindowsBootManager (
  IN  EFI_HANDLE  ImageHandle,
  OUT EFI_HANDLE  *OutVolumeHandle,
  OUT CHAR16      *OutPathBuf,
  IN  UINTN       OutPathBufBytes,
  IN  BOOLEAN     VerboseList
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

  if (VerboseList) {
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
  }

  // Two passes: removable USB drives first, then internal UFS volumes (including logfs)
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
          LogPrint ("  [FOUND] Windows Boot Manager on FS[%02u]%a (Remov=%u): %s\r\n",
                    (UINT32)Idx, (Handles[Idx] == SelfDev) ? " [SELF]" : "",
                    Remov ? 1 : 0, Candidates[c]);
          FreePool (Handles);
          return TRUE;
        }
      }
      Root->Close (Root);
    }
  }

  FreePool (Handles);
  return FALSE;
}

STATIC
VOID
LogFileSizeCheck (
  IN EFI_FILE_PROTOCOL  *Root,
  IN CONST CHAR16       *Path
  )
{
  EFI_STATUS         Status;
  EFI_FILE_PROTOCOL  *File = NULL;
  UINT8              InfoBuf[sizeof (EFI_FILE_INFO) + 128];
  UINTN              InfoSz = sizeof (InfoBuf);

  Status = Root->Open (Root, &File, (CHAR16 *)Path, EFI_FILE_MODE_READ, 0);
  if (EFI_ERROR (Status) || (File == NULL)) {
    LogPrint ("    [MISS] %s (%r)\r\n", Path, Status);
    return;
  }

  Status = File->GetInfo (File, &gEfiFileInfoGuid, &InfoSz, InfoBuf);
  if (!EFI_ERROR (Status)) {
    EFI_FILE_INFO  *Info = (EFI_FILE_INFO *)InfoBuf;
    LogPrint ("    [ OK ] %s (%lu bytes)\r\n", Path, Info->FileSize);
  } else {
    LogPrint ("    [ OK ] %s (GetInfo=%r)\r\n", Path, Status);
  }
  File->Close (File);
}

STATIC
VOID
DiagnoseWinBootEnv (
  IN EFI_HANDLE  WinVol
  )
{
  EFI_STATUS                       Status;
  UINT8                            Val      = 0xFF;
  UINTN                            ValSz;
  VOID                             *MemAttr = NULL;
  EFI_GRAPHICS_OUTPUT_PROTOCOL     *Gop     = NULL;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs      = NULL;
  EFI_FILE_PROTOCOL                *Root    = NULL;

  LogPrint ("\r\n=== [4] Pre-Launch Windows Boot Readiness ===\r\n");

  Val   = 0xFF;
  ValSz = sizeof (Val);
  Status = gRT->GetVariable (L"SecureBoot", &gEfiGlobalVariableGuid, NULL, &ValSz, &Val);
  LogPrint ("  SecureBoot var        : %r (val=%u)\r\n", Status, Val);

  Val   = 0xFF;
  ValSz = sizeof (Val);
  Status = gRT->GetVariable (L"SetupMode", &gEfiGlobalVariableGuid, NULL, &ValSz, &Val);
  LogPrint ("  SetupMode var         : %r (val=%u)\r\n", Status, Val);

  Status = gBS->LocateProtocol (&mEfiMemoryAttributeProtocolGuid, NULL, &MemAttr);
  LogPrint ("  MemoryAttributeProto  : %a (%r, ptr=0x%lx)\r\n",
            EFI_ERROR (Status) ? "ABSENT" : "PRESENT", Status, (UINT64)(UINTN)MemAttr);

  Status = gBS->LocateProtocol (&gEfiGraphicsOutputProtocolGuid, NULL, (VOID **)&Gop);
  if (!EFI_ERROR (Status) && (Gop != NULL) && (Gop->Mode != NULL) && (Gop->Mode->Info != NULL)) {
    LogPrint ("  Display GOP           : %ux%u (Fmt=%u, FB=0x%lx, Sz=0x%lx)\r\n",
              Gop->Mode->Info->HorizontalResolution,
              Gop->Mode->Info->VerticalResolution,
              Gop->Mode->Info->PixelFormat,
              (UINT64)Gop->Mode->FrameBufferBase,
              (UINT64)Gop->Mode->FrameBufferSize);
  }

  if (!EFI_ERROR (gBS->HandleProtocol (WinVol, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs)) &&
      (Fs != NULL) && !EFI_ERROR (Fs->OpenVolume (Fs, &Root)) && (Root != NULL))
  {
    LogPrint ("  Boot volume payload audit:\r\n");
    LogFileSizeCheck (Root, L"\\EFI\\Microsoft\\Boot\\bootmgfw.efi");
    LogFileSizeCheck (Root, L"\\EFI\\Microsoft\\Boot\\BCD");
    LogFileSizeCheck (Root, L"\\EFI\\Microsoft\\Boot\\Resources\\bootres.dll");
    LogFileSizeCheck (Root, L"\\EFI\\Microsoft\\Boot\\Fonts\\segoe_slboot.ttf");
    LogFileSizeCheck (Root, L"\\EFI\\Microsoft\\Boot\\Fonts\\wgl4_boot.ttf");
    LogFileSizeCheck (Root, L"\\EFI\\Microsoft\\Boot\\en-us\\bootmgfw.efi.mui");
    Root->Close (Root);
  }
}

EFI_STATUS
EFIAPI
UefiMain (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS                 Status;
  EFI_HANDLE                 WinVol       = NULL;
  CHAR16                     WinPath[128];
  EFI_DEVICE_PATH_PROTOCOL   *WinDp       = NULL;
  EFI_HANDLE                 WinImage     = NULL;
  EFI_LOADED_IMAGE_PROTOCOL  *WinLoaded   = NULL;
  EFI_INPUT_KEY              Key;

  mLogBuf = AllocateZeroPool (LOG_BUF_CAP);
  if (gST->ConOut != NULL) {
    gST->ConOut->ClearScreen (gST->ConOut);
  }

  LogPrint ("=========================================================\r\n");
  LogPrint (" bixi-woa Stage 2 Zero-Flash Loader %a (SM8750/O8)\r\n", BIXI_LOADER_VER);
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

  // 3A. Fast-path: check already-mounted volumes first (e.g. logfs) without disturbing USB-C state
  LogPrint ("\r\n=== [3A] Fast-Path Volume Scan (Local / Mounted FAT) ===\r\n");
  if (FindWindowsBootManager (ImageHandle, &WinVol, WinPath, sizeof (WinPath), TRUE)) {
    LogPrint ("  [FAST-PATH] Skipping USB-C Host switch to keep stock UEFI state clean.\r\n");
  } else {
    // 3B. Fallback: switch USB-C to Host for powered hub / external USB drives
    for (;;) {
      ReconnectUsbAndStorage (ImageHandle);
      if (FindWindowsBootManager (ImageHandle, &WinVol, WinPath, sizeof (WinPath), TRUE)) {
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
  }

  // 4. Diagnose SecureBoot, MemoryAttributeProtocol, GOP, and Windows boot files
  DiagnoseWinBootEnv (WinVol);

  // 5. Countdown 3 seconds (Vol+ launch now, Vol- cancel back to PABL-FB)
  LogPrint ("\r\n=== [5] Launching bootmgfw.efi in 3s (Vol+ now | Vol- cancel) ===\r\n");
  SaveLogToOwnVolume (ImageHandle);

  if (gST->ConIn != NULL) {
    gST->ConIn->Reset (gST->ConIn, FALSE);
  }
  for (UINTN i = 0; i < 30; i++) {
    if ((gST->ConIn != NULL) && !EFI_ERROR (gST->ConIn->ReadKeyStroke (gST->ConIn, &Key))) {
      if (Key.ScanCode == SCAN_UP) {
        LogPrint ("  Vol+ pressed -> launching immediately.\r\n");
        break;
      }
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

  if (!EFI_ERROR (gBS->HandleProtocol (WinImage, &gEfiLoadedImageProtocolGuid, (VOID **)&WinLoaded)) &&
      (WinLoaded != NULL))
  {
    LogPrint ("  LoadImage OK: Base=0x%lx Size=0x%lx DevHandle=0x%lx\r\n",
              (UINT64)(UINTN)WinLoaded->ImageBase,
              (UINT64)WinLoaded->ImageSize,
              (UINT64)(UINTN)WinLoaded->DeviceHandle);
  } else {
    LogPrint ("  LoadImage OK\r\n");
  }

  LogPrint ("  Flushing log & calling StartImage(bootmgfw.efi)...\r\n");
  SaveLogToOwnVolume (ImageHandle);

  Status = gBS->StartImage (WinImage, NULL, NULL);
  LogPrint ("\r\n  bootmgfw.efi returned: %r\r\n", Status);
  LogPrint ("  Restoring stock QCOM UEFI tables -> returning to PABL-FB in 5s...\r\n");
  SaveLogToOwnVolume (ImageHandle);
  RestoreOriginalTables ();
  gBS->Stall (5000000);
  if (mLogBuf != NULL) {
    FreePool (mLogBuf);
  }
  return Status;
}
