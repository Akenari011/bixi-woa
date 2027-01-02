/** @file
  bixi-woa Stage 2 Zero-Flash Windows ARM64 Chainloader (BixiWoaLoader.efi).

  Runs inside PABL-FB v3.1.0 without touching boot_a/boot_b, A/B slots, AVB lock
  state, or physical UFS GPT partitions:
    1. Backs up stock QCOM ACPI tables once.
    2. Dynamically installs clean SM8750/bixi Windows ACPI 2.0 tables.
    3. Probes unused rawdump (+1 MiB) for a virtual 512B-sector GPT/FAT32 WinPE
       image ("BIXI_WINPE") without touching the stock Raw_Dmp! 1 MiB header,
       and attaches a read-only virtual EFI_BLOCK_IO_PROTOCOL disk so stock
       PartitionDxe + FatDxe mount it natively at full UFS 4.0 speed.
    4. Prioritizes volumes containing both bootmgfw.efi and \sources\boot.wim,
       with powered USB-C Host fallback and full stock-table restoration on exit.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <IndustryStandard/Acpi64.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DevicePathLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiApplicationEntryPoint.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Protocol/BlockIo.h>
#include <Protocol/Cpu.h>
#include <Protocol/DevicePath.h>
#include <Protocol/GraphicsOutput.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/PciIo.h>
#include <Protocol/SimpleFileSystem.h>
#include <Protocol/Usb2HostController.h>
#include <Protocol/UsbIo.h>
#include <Guid/Acpi.h>
#include <Guid/FileInfo.h>
#include <Guid/GlobalVariable.h>

#include "../../Include/Protocol/BixiRtVarControl.h"
#include "BixiAcpiBlobs.h"
#include "BixiPcieSeq.h"
#include "BixiRtVarDxeBlob.h"

#define BIXI_LOADER_VER        "v0.5.0-stage3c-bt-wifi-gpu"
#define LOG_BUF_CAP            (64 * 1024)
#define ACPI_POOL_PAGES        12
#define BIXI_XSDT_MAX_ENTRIES  8
#define VIRT_DISK_SECTOR_SZ    512U
#define VIRT_DISK_OFFSET_BYTES (1024ULL * 1024ULL)  // Preserve stock 1 MiB Raw_Dmp! header
#define VIRT_BOUNCE_PAGES      16                   // 64 KiB 4K-aligned bounce buffer

// Verified SM8750 (bixi / O8) TLMM physical base & outer OLED (DSI-1) reset pin:
//   - Outer panel (xiaomi,bixi-sec-42-02-0a, 1208x1392): qcom,platform-sec-reset-gpio = TLMM GPIO 110 (active-low)
//   - Inner panel (xiaomi,bixi-prim-42-02-0a, 1224x2912): qcom,platform-reset-gpio = TLMM GPIO 117 (untouched!)
#define BIXI_TLMM_BASE              0x0F100000ULL
#define BIXI_GPIO_OUTER_DISP_RST    110U
#define BIXI_TLMM_GPIO_CFG_ADDR(n)  (BIXI_TLMM_BASE + ((UINT64)(n) * 0x1000ULL) + 0x0ULL)
#define BIXI_TLMM_GPIO_IO_ADDR(n)   (BIXI_TLMM_BASE + ((UINT64)(n) * 0x1000ULL) + 0x4ULL)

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

// Matches kDiskGuid in tools/mk_virtgpt.c: B1C12610-2505-4B1C-8A50-57494E504500
STATIC EFI_GUID  mBixiVirtDiskGuid = {
  0xb1c12610, 0x2505, 0x4b1c, { 0x8a, 0x50, 0x57, 0x49, 0x4e, 0x50, 0x45, 0x00 }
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

#pragma pack(1)
typedef struct {
  EFI_ACPI_DESCRIPTION_HEADER  Header;
  UINT64                       Entry[BIXI_XSDT_MAX_ENTRIES];
} BIXI_XSDT;

typedef struct {
  VENDOR_DEVICE_PATH        Vendor;
  EFI_DEVICE_PATH_PROTOCOL  End;
} BIXI_VIRT_DISK_DP;

typedef struct {
  MEMMAP_DEVICE_PATH        MemMap;
  EFI_DEVICE_PATH_PROTOCOL  End;
} BIXI_MEMMAP_DP;
#pragma pack()

typedef struct {
  EFI_BLOCK_IO_PROTOCOL  BlkIo;
  EFI_BLOCK_IO_MEDIA     Media;
  EFI_BLOCK_IO_PROTOCOL  *ParentBlkIo;
  UINT64                 BaseOffsetBytes;
  UINT8                  *BounceBuf;
  UINTN                  BounceSize;
} BIXI_VIRT_DISK_CTX;

STATIC CHAR8                 *mLogBuf          = NULL;
STATIC UINTN                 mLogUsed          = 0;
STATIC VOID                  *mOrigAcpi20      = NULL;
STATIC VOID                  *mOrigAcpi10      = NULL;
STATIC VOID                  *mOrigFdt         = NULL;
STATIC EFI_PHYSICAL_ADDRESS  mAcpiPoolPhys     = 0;
STATIC BOOLEAN               mAcpiReplaced     = FALSE;
STATIC VOID                  *mUsbConfigProto  = NULL;
STATIC BOOLEAN               mSwitchedToHost   = FALSE;
STATIC EFI_HANDLE            mVirtDiskHandle   = NULL;
STATIC EFI_PHYSICAL_ADDRESS  mBouncePhys       = 0;
STATIC BIXI_VIRT_DISK_CTX    mVirtDisk;

STATIC BIXI_VIRT_DISK_DP  mVirtDiskDp = {
  {
    {
      HARDWARE_DEVICE_PATH,
      HW_VENDOR_DP,
      { (UINT8)(sizeof (VENDOR_DEVICE_PATH)), (UINT8)(sizeof (VENDOR_DEVICE_PATH) >> 8) }
    },
    { 0xb1c12610, 0x2505, 0x4b1c, { 0x8a, 0x50, 0x57, 0x49, 0x4e, 0x50, 0x45, 0x00 } }
  },
  {
    END_DEVICE_PATH_TYPE,
    END_ENTIRE_DEVICE_PATH_SUBTYPE,
    { (UINT8)(sizeof (EFI_DEVICE_PATH_PROTOCOL)), 0 }
  }
};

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
  EFI_HANDLE                       *Handles     = NULL;
  UINTN                            Count        = 0;

  *OutRoot = NULL;
  Status   = gBS->HandleProtocol (ImageHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&LoadedImage);
  if (!EFI_ERROR (Status) && (LoadedImage != NULL) && (LoadedImage->DeviceHandle != NULL)) {
    Status = gBS->HandleProtocol (LoadedImage->DeviceHandle, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs);
    if (!EFI_ERROR (Status) && (Fs != NULL) && !EFI_ERROR (Fs->OpenVolume (Fs, OutRoot)) && (*OutRoot != NULL)) {
      return EFI_SUCCESS;
    }
  }

  // Fallback: locate the FAT volume carrying \EFI\bixi-woa\BixiWoaLoader.efi
  if (!EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL, &Count, &Handles)) &&
      (Handles != NULL))
  {
    for (UINTN i = 0; i < Count; i++) {
      EFI_FILE_PROTOCOL  *Root = NULL;
      EFI_FILE_PROTOCOL  *Probe = NULL;
      Fs = NULL;
      if (EFI_ERROR (gBS->HandleProtocol (Handles[i], &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs)) || (Fs == NULL)) {
        continue;
      }
      if (EFI_ERROR (Fs->OpenVolume (Fs, &Root)) || (Root == NULL)) {
        continue;
      }
      if (!EFI_ERROR (Root->Open (Root, &Probe, L"\\EFI\\bixi-woa\\BixiWoaLoader.efi", EFI_FILE_MODE_READ, 0)) &&
          (Probe != NULL))
      {
        Probe->Close (Probe);
        FreePool (Handles);
        *OutRoot = Root;
        return EFI_SUCCESS;
      }
      Root->Close (Root);
    }
    FreePool (Handles);
  }

  return EFI_NOT_FOUND;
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
  EFI_FILE_PROTOCOL  *Root   = NULL;
  EFI_FILE_PROTOCOL  *WoaDir = NULL;

  if ((mLogBuf == NULL) || (mLogUsed == 0)) {
    return;
  }
  if (!EFI_ERROR (OpenOwnRoot (ImageHandle, &Root)) && (Root != NULL)) {
    if (!EFI_ERROR (Root->Open (Root, &WoaDir, L"EFI\\bixi-woa", EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0)) &&
        (WoaDir != NULL))
    {
      WriteFileBuffer (WoaDir, L"bixi_woa_loader.txt", mLogBuf, mLogUsed);
      WoaDir->Close (WoaDir);
    } else {
      WriteFileBuffer (Root, L"bixi_woa_loader.txt", mLogBuf, mLogUsed);
    }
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
  EFI_FILE_PROTOCOL                             *WoaDir   = NULL;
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

  if ((!EFI_ERROR (Root->Open (Root, &Marker, L"bixi_stock_acpi\\DONE.TXT", EFI_FILE_MODE_READ, 0)) && (Marker != NULL)) ||
      (!EFI_ERROR (Root->Open (Root, &Marker, L"EFI\\bixi-woa\\stock_acpi\\DONE.TXT", EFI_FILE_MODE_READ, 0)) && (Marker != NULL)))
  {
    Marker->Close (Marker);
    LogPrint ("  Stock ACPI already backed up (DONE.TXT present).\r\n");
    Root->Close (Root);
    return;
  }

  if (!EFI_ERROR (Root->Open (Root, &WoaDir, L"EFI\\bixi-woa", EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0)) &&
      (WoaDir != NULL))
  {
    Status = WoaDir->Open (
                       WoaDir,
                       &AcpiDir,
                       L"stock_acpi",
                       EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
                       EFI_FILE_DIRECTORY
                       );
    WoaDir->Close (WoaDir);
  } else {
    Status = Root->Open (
                     Root,
                     &AcpiDir,
                     L"bixi_stock_acpi",
                     EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
                     EFI_FILE_DIRECTORY
                     );
  }
  if (EFI_ERROR (Status) || (AcpiDir == NULL)) {
    LogPrint ("  Cannot open/create stock_acpi backup dir (%r)\r\n", Status);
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
EFI_STATUS
EFIAPI
VirtDiskReset (
  IN EFI_BLOCK_IO_PROTOCOL  *This,
  IN BOOLEAN                ExtendedVerification
  )
{
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
VirtDiskWriteBlocks (
  IN EFI_BLOCK_IO_PROTOCOL  *This,
  IN UINT32                 MediaId,
  IN EFI_LBA                Lba,
  IN UINTN                  BufferSize,
  IN VOID                   *Buffer
  )
{
  return EFI_WRITE_PROTECTED;
}

STATIC
EFI_STATUS
EFIAPI
VirtDiskFlushBlocks (
  IN EFI_BLOCK_IO_PROTOCOL  *This
  )
{
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
VirtDiskReadBlocks (
  IN  EFI_BLOCK_IO_PROTOCOL  *This,
  IN  UINT32                 MediaId,
  IN  EFI_LBA                Lba,
  IN  UINTN                  BufferSize,
  OUT VOID                   *Buffer
  )
{
  EFI_STATUS             Status;
  EFI_BLOCK_IO_PROTOCOL  *Parent;
  UINT32                 PBlkSz;
  UINT32                 PAlign;
  UINT64                 ByteOff;
  UINTN                  Remain;
  UINT8                  *OutPtr;

  if ((This == NULL) || (Buffer == NULL) || (mVirtDisk.ParentBlkIo == NULL)) {
    return EFI_INVALID_PARAMETER;
  }
  if (MediaId != mVirtDisk.Media.MediaId) {
    return EFI_MEDIA_CHANGED;
  }
  if (BufferSize == 0) {
    return EFI_SUCCESS;
  }
  if ((BufferSize % VIRT_DISK_SECTOR_SZ) != 0) {
    return EFI_BAD_BUFFER_SIZE;
  }
  if ((Lba > mVirtDisk.Media.LastBlock) ||
      ((BufferSize / VIRT_DISK_SECTOR_SZ) > (mVirtDisk.Media.LastBlock - Lba + 1ULL)))
  {
    return EFI_INVALID_PARAMETER;
  }

  Parent  = mVirtDisk.ParentBlkIo;
  PBlkSz  = Parent->Media->BlockSize;
  PAlign  = (Parent->Media->IoAlign > 1) ? Parent->Media->IoAlign : 1;
  ByteOff = mVirtDisk.BaseOffsetBytes + (Lba * (UINT64)VIRT_DISK_SECTOR_SZ);

  // Fast zero-copy passthrough for 4K-aligned bulk reads (boot.wim loads at full UFS 4.0 speed)
  if (((ByteOff % PBlkSz) == 0) &&
      ((BufferSize % PBlkSz) == 0) &&
      ((((UINTN)Buffer) % PAlign) == 0))
  {
    return Parent->ReadBlocks (Parent, Parent->Media->MediaId, ByteOff / PBlkSz, BufferSize, Buffer);
  }

  // General unaligned path using 4K-aligned 64 KiB bounce buffer
  OutPtr = (UINT8 *)Buffer;
  Remain = BufferSize;
  while (Remain > 0) {
    UINT64  PLba     = ByteOff / PBlkSz;
    UINTN   InBlkOff = (UINTN)(ByteOff % PBlkSz);
    UINTN   ReadSz;
    UINTN   CopySz;

    if ((InBlkOff == 0) && (Remain >= PBlkSz)) {
      UINTN  MaxBlks = mVirtDisk.BounceSize / PBlkSz;
      UINTN  NeedBlks = Remain / PBlkSz;
      UINTN  DoBlks  = (NeedBlks < MaxBlks) ? NeedBlks : MaxBlks;
      ReadSz = DoBlks * PBlkSz;
      CopySz = ReadSz;
    } else {
      ReadSz = PBlkSz;
      CopySz = PBlkSz - InBlkOff;
      if (CopySz > Remain) {
        CopySz = Remain;
      }
    }

    Status = Parent->ReadBlocks (Parent, Parent->Media->MediaId, PLba, ReadSz, mVirtDisk.BounceBuf);
    if (EFI_ERROR (Status)) {
      return Status;
    }

    CopyMem (OutPtr, mVirtDisk.BounceBuf + InBlkOff, CopySz);
    OutPtr  += CopySz;
    ByteOff += CopySz;
    Remain  -= CopySz;
  }

  return EFI_SUCCESS;
}

STATIC
VOID
DetachRawdumpVirtualDisk (
  VOID
  )
{
  if (mVirtDiskHandle != NULL) {
    gBS->DisconnectController (mVirtDiskHandle, NULL, NULL);
    gBS->UninstallMultipleProtocolInterfaces (
           mVirtDiskHandle,
           &gEfiDevicePathProtocolGuid,
           &mVirtDiskDp,
           &gEfiBlockIoProtocolGuid,
           &mVirtDisk.BlkIo,
           NULL
           );
    mVirtDiskHandle = NULL;
  }
  if (mBouncePhys != 0) {
    gBS->FreePages (mBouncePhys, VIRT_BOUNCE_PAGES);
    mBouncePhys = 0;
  }
}

STATIC
VOID
AttachRawdumpVirtualDisk (
  VOID
  )
{
  EFI_STATUS  Status;
  EFI_HANDLE  *Handles = NULL;
  UINTN       Count    = 0;
  UINTN       Idx;
  UINT8       *ProbeBuf;

  LogPrint ("\r\n=== [3A] Probing rawdump (+1 MiB) Virtual WinPE Disk ===\r\n");

  Status = gBS->AllocatePages (AllocateAnyPages, EfiBootServicesData, VIRT_BOUNCE_PAGES, &mBouncePhys);
  if (EFI_ERROR (Status) || (mBouncePhys == 0)) {
    LogPrint ("  Cannot allocate 64 KiB bounce buffer (%r)\r\n", Status);
    return;
  }
  ProbeBuf = (UINT8 *)(UINTN)mBouncePhys;

  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &Count, &Handles);
  if (EFI_ERROR (Status) || (Handles == NULL) || (Count == 0)) {
    LogPrint ("  No BlockIo handles found (%r)\r\n", Status);
    return;
  }

  for (Idx = 0; Idx < Count; Idx++) {
    EFI_BLOCK_IO_PROTOCOL  *Blk = NULL;
    UINT64                 PartBytes;
    UINT64                 VirtBytes;

    if (EFI_ERROR (gBS->HandleProtocol (Handles[Idx], &gEfiBlockIoProtocolGuid, (VOID **)&Blk)) ||
        (Blk == NULL) || (Blk->Media == NULL) ||
        !Blk->Media->MediaPresent || !Blk->Media->LogicalPartition ||
        (Blk->Media->BlockSize != 4096))
    {
      continue;
    }

    PartBytes = (Blk->Media->LastBlock + 1ULL) * (UINT64)Blk->Media->BlockSize;
    // Match rawdump partition size (~300 MiB: accept 280..512 MiB for future devices too)
    if ((PartBytes < (280ULL * 1024ULL * 1024ULL)) || (PartBytes > (512ULL * 1024ULL * 1024ULL))) {
      continue;
    }

    // Read LBA 256 (offset +1 MiB) -> 4096 bytes covers virtual LBA 0 (MBR) + LBA 1 (GPT Header)
    ZeroMem (ProbeBuf, 4096);
    Status = Blk->ReadBlocks (Blk, Blk->Media->MediaId, VIRT_DISK_OFFSET_BYTES / 4096ULL, 4096, ProbeBuf);
    if (EFI_ERROR (Status)) {
      continue;
    }

    // Verify "EFI PART" at virtual LBA 1 (offset 512) AND exact bixi virtual DiskGUID at +56
    if ((CompareMem (ProbeBuf + 512, "EFI PART", 8) != 0) ||
        (CompareMem (ProbeBuf + 512 + 56, &mBixiVirtDiskGuid, 16) != 0))
    {
      continue;
    }

    // Secondary check: verify Part1 FAT32 VBR at +1 MiB + 128 KiB (LBA 288)
    ZeroMem (ProbeBuf, 4096);
    Status = Blk->ReadBlocks (Blk, Blk->Media->MediaId, (VIRT_DISK_OFFSET_BYTES + 128ULL * 1024ULL) / 4096ULL, 4096, ProbeBuf);
    if (EFI_ERROR (Status) || (ProbeBuf[510] != 0x55) || (ProbeBuf[511] != 0xAA) ||
        (CompareMem (ProbeBuf + 82, "FAT32   ", 8) != 0))
    {
      LogPrint ("  Found virtual GPT header on handle #%u, but Part1 FAT32 signature invalid.\r\n", (UINT32)Idx);
      continue;
    }

    VirtBytes = PartBytes - VIRT_DISK_OFFSET_BYTES;
    ZeroMem (&mVirtDisk, sizeof (mVirtDisk));
    mVirtDisk.ParentBlkIo              = Blk;
    mVirtDisk.BaseOffsetBytes          = VIRT_DISK_OFFSET_BYTES;
    mVirtDisk.BounceBuf                = ProbeBuf;
    mVirtDisk.BounceSize               = VIRT_BOUNCE_PAGES * 4096U;

    mVirtDisk.Media.MediaId            = 0xB1C12610U;
    mVirtDisk.Media.RemovableMedia     = FALSE;
    mVirtDisk.Media.MediaPresent       = TRUE;
    mVirtDisk.Media.LogicalPartition   = FALSE;
    mVirtDisk.Media.ReadOnly           = TRUE;
    mVirtDisk.Media.WriteCaching       = FALSE;
    mVirtDisk.Media.BlockSize          = VIRT_DISK_SECTOR_SZ;
    mVirtDisk.Media.IoAlign            = 1;
    mVirtDisk.Media.LastBlock          = (VirtBytes / VIRT_DISK_SECTOR_SZ) - 1ULL;

    mVirtDisk.BlkIo.Revision           = EFI_BLOCK_IO_PROTOCOL_REVISION;
    mVirtDisk.BlkIo.Media              = &mVirtDisk.Media;
    mVirtDisk.BlkIo.Reset              = VirtDiskReset;
    mVirtDisk.BlkIo.ReadBlocks         = VirtDiskReadBlocks;
    mVirtDisk.BlkIo.WriteBlocks        = VirtDiskWriteBlocks;
    mVirtDisk.BlkIo.FlushBlocks        = VirtDiskFlushBlocks;

    Status = gBS->InstallMultipleProtocolInterfaces (
                    &mVirtDiskHandle,
                    &gEfiDevicePathProtocolGuid,
                    &mVirtDiskDp,
                    &gEfiBlockIoProtocolGuid,
                    &mVirtDisk.BlkIo,
                    NULL
                    );
    if (EFI_ERROR (Status)) {
      LogPrint ("  ERROR: InstallMultipleProtocolInterfaces(VirtDisk) failed: %r\r\n", Status);
      FreePool (Handles);
      return;
    }

    LogPrint ("  [OK] Attached virtual WinPE disk (Handle=0x%lx, %lu MiB, 512B/sec, +1MiB safe offset)\r\n",
              (UINT64)(UINTN)mVirtDiskHandle, VirtBytes / (1024ULL * 1024ULL));

    // Trigger stock PartitionDxe + FatDxe to parse our Virtual GPT and mount Part1 FAT32
    Status = gBS->ConnectController (mVirtDiskHandle, NULL, NULL, TRUE);
    LogPrint ("  ConnectController(VirtDisk) -> %r\r\n", Status);

    // Extra pass on all BlockIo handles in case PartitionDxe created child partition asynchronously
    {
      EFI_HANDLE  *BlkHandles = NULL;
      UINTN       BlkCount    = 0;
      if (!EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &BlkCount, &BlkHandles)) &&
          (BlkHandles != NULL))
      {
        for (UINTN b = 0; b < BlkCount; b++) {
          EFI_DEVICE_PATH_PROTOCOL  *Dp = DevicePathFromHandle (BlkHandles[b]);
          if ((Dp != NULL) && (Dp->Type == HARDWARE_DEVICE_PATH) && (Dp->SubType == HW_VENDOR_DP)) {
            VENDOR_DEVICE_PATH  *Vdp = (VENDOR_DEVICE_PATH *)Dp;
            if (CompareGuid (&Vdp->Guid, &mBixiVirtDiskGuid)) {
              gBS->ConnectController (BlkHandles[b], NULL, NULL, TRUE);
            }
          }
        }
        FreePool (BlkHandles);
      }
    }

    FreePool (Handles);
    return;
  }

  FreePool (Handles);
  LogPrint ("  No BIXI_WINPE virtual disk staged at rawdump +1 MiB (skipping).\r\n");
}

STATIC
VOID
RestoreOriginalTables (
  VOID
  )
{
  DetachRawdumpVirtualDisk ();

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

STATIC BOOLEAN  mPcieUp = FALSE;

#define BIXI_CMD_DB_PA   0x81C60000ULL
#define BIXI_CMD_DB_SZ   0x20000U
#define BIXI_RSC_TCS0    0x16520D00ULL
#define BIXI_PCIE0_DBI   0x40000000ULL
#define BIXI_V2M_INTID   178U

STATIC
EFI_STATUS
BixiMapMmio (
  IN UINT64  Base,
  IN UINT64  Len
  )
{
  EFI_CPU_ARCH_PROTOCOL  *Cpu = NULL;
  EFI_STATUS             Status;

  Status = gBS->LocateProtocol (&gEfiCpuArchProtocolGuid, NULL, (VOID **)&Cpu);
  if (EFI_ERROR (Status) || (Cpu == NULL)) {
    return Status;
  }
  return Cpu->SetMemoryAttributes (Cpu, Base, Len, EFI_MEMORY_UC | EFI_MEMORY_XP);
}

STATIC
UINT32
BixiCmdDbLookup (
  IN CONST CHAR8  *Name
  )
{
  CONST UINT8  *Db = (CONST UINT8 *)(UINTN)BIXI_CMD_DB_PA;
  UINT8        Key[8];
  UINTN        Len = AsciiStrLen (Name);
  UINTN        Off;

  ZeroMem (Key, sizeof (Key));
  if (Len > 8) {
    Len = 8;
  }
  CopyMem (Key, Name, Len);

  for (Off = 0; Off + 24 <= BIXI_CMD_DB_SZ; Off += 8) {
    if (CompareMem (Db + Off, Key, 8) == 0) {
      UINT32  Addr = ReadUnaligned32 ((CONST UINT32 *)(Db + Off + 16));
      if ((Addr >= 0x40000U) && (Addr < 0x50000U)) {
        return Addr;
      }
    }
  }
  return 0;
}

STATIC
BOOLEAN
BixiRpmhWrite (
  IN UINT32  Addr,
  IN UINT32  Data
  )
{
  UINTN    T    = (UINTN)BIXI_RSC_TCS0;
  UINTN    i;
  BOOLEAN  Done = FALSE;

  MmioWrite32 (T + 0x2C, 0);
  MmioWrite32 (T + 0x08, 1);
  MmioWrite32 (T + 0x34, 8U | (1U << 8) | (1U << 16));
  MmioWrite32 (T + 0x38, Addr);
  MmioWrite32 (T + 0x3C, Data);
  MmioWrite32 (T + 0x2C, 1);
  MmioWrite32 (T + 0x24, 0);
  MmioWrite32 (T + 0x24, BIT16);
  MmioWrite32 (T + 0x24, BIT16 | BIT24);
  for (i = 0; i < 200 && !Done; i++) {
    gBS->Stall (100);
    Done = (MmioRead32 (T + 0x40) & BIT16) != 0;
  }
  MmioWrite32 (T + 0x24, BIT16);
  MmioWrite32 (T + 0x24, 0);
  MmioWrite32 (T + 0x2C, 0);
  MmioWrite32 (T + 0x08, 1);
  return Done;
}

STATIC
VOID
BixiGpioOut (
  IN UINT32   Pin,
  IN BOOLEAN  High
  )
{
  UINTN  Cfg = (UINTN)BIXI_TLMM_GPIO_CFG_ADDR (Pin);
  UINTN  Io  = (UINTN)BIXI_TLMM_GPIO_IO_ADDR (Pin);
  UINT32 Val = High ? 2U : 0U;

  MmioWrite32 (Io, Val);
  MmioWrite32 (Cfg, (1U << 9) | (1U << 6));
  MmioWrite32 (Io, Val);
}

STATIC
VOID
BixiPcie0BringUp (
  IN EFI_HANDLE  ImageHandle
  )
{
  EFI_FILE_PROTOCOL  *Root   = NULL;
  EFI_FILE_PROTOCOL  *WoaDir = NULL;
  EFI_FILE_PROTOCOL  *Flag   = NULL;
  UINTN              i;
  UINT32             Link    = 0;
  UINT32             EpId    = 0;
  UINT32             ClkAddr;
  STATIC CONST struct {
    CONST CHAR8  *Name;
    UINT32       Mv;
    UINT32       Mode;
  } kBixiRails[] = {
    { "ldof1", 880,  7 },
    { "ldog3", 1200, 7 },
    { "ldof2", 1200, 7 },
    { "ldof3", 1800, 7 },
    { "ldok6", 1800, 7 },
    { "smpd4", 876,  0 },
    { "smpf5", 876,  0 },
    { "smpg3", 1866, 7 },
    { "smpi7", 1316, 0 },
  };

  mPcieUp = FALSE;
  LogPrint ("\r\n=== [1B] PCIe0 / WCN7860 (17CB:110E) Bring-Up ===\r\n");

  if (!EFI_ERROR (OpenOwnRoot (ImageHandle, &Root)) && (Root != NULL)) {
    if (!EFI_ERROR (Root->Open (Root, &WoaDir, L"EFI\\bixi-woa", EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0)) &&
        (WoaDir != NULL))
    {
      if (!EFI_ERROR (WoaDir->Open (WoaDir, &Flag, L"no_pcie", EFI_FILE_MODE_READ, 0)) && (Flag != NULL)) {
        Flag->Close (Flag);
        LogPrint ("  [SKIP] \\EFI\\bixi-woa\\no_pcie flag present; skipping PCIe0 bring-up.\r\n");
        WoaDir->Close (WoaDir);
        Root->Close (Root);
        return;
      }
      if (!EFI_ERROR (WoaDir->Open (WoaDir, &Flag, L"pcie_in_progress", EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0)) &&
          (Flag != NULL))
      {
        Flag->Delete (Flag);
        LogPrint ("  [GUARD] Previous boot aborted inside PCIe0 bring-up! Skipping PCIe0 this boot for safety.\r\n");
        WoaDir->Close (WoaDir);
        Root->Close (Root);
        return;
      }
      {
        UINT8  Mark = '1';
        WriteFileBuffer (WoaDir, L"pcie_in_progress", &Mark, 1);
      }
    }
  }

  if (EFI_ERROR (BixiMapMmio (0x00100000ULL, 0x00200000ULL)) ||
      EFI_ERROR (BixiMapMmio (0x01C00000ULL, 0x00010000ULL)) ||
      EFI_ERROR (BixiMapMmio (0x0F100000ULL, 0x00200000ULL)) ||
      EFI_ERROR (BixiMapMmio (0x16520000ULL, 0x00010000ULL)) ||
      EFI_ERROR (BixiMapMmio (0x40000000ULL, 0x00200000ULL)))
  {
    LogPrint ("  [WARN] BixiMapMmio failed; skipping PCIe0 bring-up.\r\n");
    goto Cleanup;
  }

  // Dynamic AOP cmd-db lookup for bixi's verified 9 WCN7860/PCIe0 rails (ZERO smpd1!)
  for (i = 0; i < ARRAY_SIZE (kBixiRails); i++) {
    UINT32  Addr = BixiCmdDbLookup (kBixiRails[i].Name);
    if (Addr == 0) {
      LogPrint ("  [WARN] cmd-db rail '%a' not found; aborting PCIe0.\r\n", kBixiRails[i].Name);
      goto Cleanup;
    }
    if (!BixiRpmhWrite (Addr, kBixiRails[i].Mv) || !BixiRpmhWrite (Addr + 4U, 1U)) {
      LogPrint ("  [WARN] RPMh vote failed on %a @0x%05x.\r\n", kBixiRails[i].Name, Addr);
      goto Cleanup;
    }
    if (kBixiRails[i].Mode != 0) {
      (VOID)BixiRpmhWrite (Addr + 8U, kBixiRails[i].Mode);
    }
    gBS->Stall (2000);
  }

  // Enable RF_CLK1 (clka1) write-only (+4 = 1)
  ClkAddr = BixiCmdDbLookup ("clka1");
  if (ClkAddr != 0) {
    (VOID)BixiRpmhWrite (ClkAddr + 4U, 1U);
    gBS->Stall (2000);
  }
  LogPrint ("  [OK] 9 bixi WCN7860 rails + clka1 voted via live cmd-db @0x%lx (clka1=0x%05x)\r\n",
            BIXI_CMD_DB_PA, ClkAddr);

  // bixi verified WCN7860 GPIOs (bixi_live.dts + bixi-ios v0.5.7)
  BixiGpioOut (102, FALSE);                                      // PERST# LOW
  MmioWrite32 ((UINTN)BIXI_TLMM_GPIO_CFG_ADDR (104), 0x003U);    // WAKE input pull-up
  MmioWrite32 ((UINTN)BIXI_TLMM_GPIO_CFG_ADDR (18), 0x004U);     // WCN_SW_CTRL func1
  MmioWrite32 ((UINTN)BIXI_TLMM_GPIO_CFG_ADDR (19), 0x004U);     // WCN_SW func1
  MmioWrite32 ((UINTN)BIXI_TLMM_GPIO_CFG_ADDR (202), 0x041U);    // WLAN_HOST_SOL pd 4mA
  BixiGpioOut (16, FALSE);                                       // WLAN_EN LOW
  gBS->Stall (400000);
  BixiGpioOut (16, TRUE);                                        // WLAN_EN HIGH
  gBS->Stall (100000);

  // Run bixi-tuned PCIe0 GCC + PHY (128 bixi_live.dts entries) + LTSSM + iATU + PARF SID 0x1401
  for (i = 0; i < ARRAY_SIZE (mBixiPcieSeq); i++) {
    UINT32  Op = mBixiPcieSeq[i].Op;
    UINT32  A  = mBixiPcieSeq[i].Addr;
    UINT32  V  = mBixiPcieSeq[i].Val;
    if (Op == 0) {
      MmioWrite32 (A, V);
    } else if (Op == 1) {
      gBS->Stall (V);
    } else if (Op == 2) {
      MmioOr32 (A, V);
    } else if (Op == 3) {
      MmioAnd32 (A, ~V);
    }
  }

  for (i = 0; i < 100; i++) {
    Link = MmioRead32 (BIXI_PCIE0_DBI + 0x72C);
    if ((Link & BIT4) != 0) {
      break;
    }
    gBS->Stall (10000);
  }
  if ((Link & BIT4) != 0) {
    EpId = MmioRead32 (0x40100000U);
    mPcieUp = (EpId == 0x110E17CBU);
    LogPrint ("  [%a] PCIe0 link=0x%08x Bus1:0.0 ID=0x%08x Class=0x%08x\r\n",
              mPcieUp ? "OK" : "WARN", Link, EpId, MmioRead32 (0x40100008U));
  } else {
    LogPrint ("  [WARN] PCIe0 link did not train (link=0x%08x phy=0x%08x ltssm=0x%08x)\r\n",
              Link, MmioRead32 (0x01C06414U), MmioRead32 (0x01C001B0U));
  }

Cleanup:
  if (WoaDir != NULL) {
    if (!EFI_ERROR (WoaDir->Open (WoaDir, &Flag, L"pcie_in_progress", EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0)) &&
        (Flag != NULL))
    {
      Flag->Delete (Flag);
    }
    WoaDir->Close (WoaDir);
  }
  if (Root != NULL) {
    Root->Close (Root);
  }
}

STATIC
BOOLEAN
PatchDsdtPcieFlag (
  IN OUT UINT8  *Aml,
  IN     UINTN  Len,
  IN     UINT32 NewVal
  )
{
  UINTN  i;
  for (i = 36; i + 10 <= Len; i++) {
    if ((Aml[i] == 0x08) && (Aml[i + 1] == 'P') && (Aml[i + 2] == 'C') &&
        (Aml[i + 3] == 'I') && (Aml[i + 4] == 'E') && (Aml[i + 5] == 0x0C))
    {
      WriteUnaligned32 ((UINT32 *)(Aml + i + 6), NewVal);
      return TRUE;
    }
  }
  return FALSE;
}

STATIC
EFI_STATUS
InstallBixiAcpiTables (
  VOID
  )
{
  EFI_STATUS                                    Status;
  EFI_PHYSICAL_ADDRESS                          PoolPhys = 0xFFFFFFFFULL;
  EFI_PHYSICAL_ADDRESS                          V2mFrame = 0xFFFFF000ULL;
  UINT8                                         *Cursor;
  EFI_ACPI_DESCRIPTION_HEADER                   *Dsdt;
  EFI_ACPI_6_4_FIXED_ACPI_DESCRIPTION_TABLE     *Fadt;
  EFI_ACPI_DESCRIPTION_HEADER                   *Madt;
  EFI_ACPI_DESCRIPTION_HEADER                   *Gtdt;
  EFI_ACPI_DESCRIPTION_HEADER                   *Pptt;
  EFI_ACPI_DESCRIPTION_HEADER                   *Mcfg = NULL;
  BIXI_XSDT                                     *Xsdt;
  EFI_ACPI_2_0_ROOT_SYSTEM_DESCRIPTION_POINTER  *Rsdp;
  UINTN                                         EntryCount = 0;
  BOOLEAN                                       V2mAdded   = FALSE;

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

  // 1. DSDT (UFS0 + TP00 + BAT0 + BTH0 + GPU0 + gated PCI0/WIF0)
  Dsdt = (EFI_ACPI_DESCRIPTION_HEADER *)Cursor;
  CopyMem (Dsdt, gBixiDsdtAml, sizeof (gBixiDsdtAml));
  if (mPcieUp) {
    if (PatchDsdtPcieFlag ((UINT8 *)Dsdt, Dsdt->Length, 0x10000001U)) {
      LogPrint ("  [OK] Patched DSDT PCIE=0x10000001 (PCI0 Bus1 + WIF0 BIXI7861 enabled)\r\n");
    }
  }
  FixAcpiHeaderChecksum (Dsdt);
  Cursor = (UINT8 *)ALIGN_POINTER (Cursor + sizeof (gBixiDsdtAml), 64);

  // 2. FADT
  Fadt = (EFI_ACPI_6_4_FIXED_ACPI_DESCRIPTION_TABLE *)Cursor;
  CopyMem (Fadt, gBixiFadtAcpi, sizeof (gBixiFadtAcpi));
  Fadt->FirmwareCtrl  = 0;
  Fadt->XFirmwareCtrl = 0;
  Fadt->Dsdt          = (UINT32)(UINTN)Dsdt;
  Fadt->XDsdt         = (UINT64)(UINTN)Dsdt;
  FixAcpiHeaderChecksum (&Fadt->Header);
  Cursor = (UINT8 *)ALIGN_POINTER (Cursor + sizeof (gBixiFadtAcpi), 64);

  // 3. MADT (708 bytes base, 8-core Oryon V2 GICv3, NO Gunyah-trapped GIC ITS;
  //    when PCIe0 is up, append 24-byte GIC MSI Frame Type 13 for DesignWare iMSI-RX INTID 178)
  Madt = (EFI_ACPI_DESCRIPTION_HEADER *)Cursor;
  CopyMem (Madt, gBixiMadtAcpi, sizeof (gBixiMadtAcpi));
  if (mPcieUp) {
    Status = gBS->AllocatePages (AllocateMaxAddress, EfiACPIMemoryNVS, 1, &V2mFrame);
    if (!EFI_ERROR (Status) && (V2mFrame != 0) && (V2mFrame <= 0xFFFFF000ULL)) {
      UINT8   *E   = ((UINT8 *)Madt) + Madt->Length;
      UINT32  Bank = BIXI_V2M_INTID / 32U;
      UINT32  Bit  = BIXI_V2M_INTID % 32U;
      UINT32  Ctl  = (UINT32)BIXI_PCIE0_DBI + 0x828U + Bank * 12U;

      ZeroMem ((VOID *)(UINTN)V2mFrame, EFI_PAGE_SIZE);
      *(volatile UINT32 *)(UINTN)(V2mFrame + 0x008ULL) = (BIXI_V2M_INTID << 16) | 1U;

      ZeroMem (E, 24);
      E[0] = 13;                                                 // GIC MSI Frame
      E[1] = 24;
      WriteUnaligned32 ((UINT32 *)(E + 4), 0U);                  // Frame ID
      WriteUnaligned32 ((UINT32 *)(E + 8), (UINT32)V2mFrame);    // Physical base low
      WriteUnaligned32 ((UINT32 *)(E + 12), 0U);                 // Physical base high
      WriteUnaligned32 ((UINT32 *)(E + 16), 1U);                 // Flags: SPI count/base override
      E[20] = 1;                                                 // SPI count
      E[21] = 0;
      E[22] = (UINT8)(BIXI_V2M_INTID & 0xFFU);                   // SPI base (INTID 178)
      E[23] = (UINT8)(BIXI_V2M_INTID >> 8);
      Madt->Length += 24U;

      // Program PCIe0 DesignWare iMSI-RX to catch MSI writes to V2mFrame + 0x40
      MmioWrite32 (BIXI_PCIE0_DBI + 0x820U, (UINT32)V2mFrame + 0x40U);
      MmioWrite32 (BIXI_PCIE0_DBI + 0x824U, 0U);
      MmioWrite32 (Ctl + 4U, ~(1U << Bit));
      MmioWrite32 (Ctl + 8U, 0xFFFFFFFFU);
      MmioWrite32 (Ctl + 0U, 1U << Bit);
      V2mAdded = TRUE;
      LogPrint ("  [OK] MADT GICv2m MSI frame @0x%08lx (INTID %u) + iMSI-RX armed\r\n",
                (UINT64)V2mFrame, BIXI_V2M_INTID);
    }
  }
  FixAcpiHeaderChecksum (Madt);
  Cursor = (UINT8 *)ALIGN_POINTER (Cursor + Madt->Length, 64);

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

  // 5b. Clean 60-byte MCFG (ECAM 0x40000000, Seg 0, Bus 1..1) when PCIe0 is up.
  //     NOTE: Stock APIC (GIC_ITS) and CSRT/IORT are intentionally EXCLUDED so ntoskrnl
  //     does not trap on ITS or disturb apps_smmu CB0 (UFS SID 0x60) & CB2 (SimpleFB).
  if (mPcieUp && V2mAdded) {
    UINT8  *M = Cursor;
    ZeroMem (M, 60);
    Mcfg = (EFI_ACPI_DESCRIPTION_HEADER *)M;
    Mcfg->Signature       = SIGNATURE_32 ('M', 'C', 'F', 'G');
    Mcfg->Length          = 60U;
    Mcfg->Revision        = 1;
    CopyMem (Mcfg->OemId, "XIAOMI", 6);
    Mcfg->OemTableId      = SIGNATURE_64 ('B', 'I', 'X', 'I', '8', '7', '5', '0');
    Mcfg->OemRevision     = 0x20270102;
    Mcfg->CreatorId       = SIGNATURE_32 ('B', 'I', 'X', 'I');
    Mcfg->CreatorRevision = 2;
    // Entry 0 at offset 44: BaseAddress=0x40000000, Segment=0, StartBus=1, EndBus=1
    WriteUnaligned64 ((UINT64 *)(M + 44), 0x0000000040000000ULL);
    WriteUnaligned16 ((UINT16 *)(M + 52), 0U);
    M[54] = 1;
    M[55] = 1;
    FixAcpiHeaderChecksum (Mcfg);
    Cursor = (UINT8 *)ALIGN_POINTER (Cursor + 60U, 64);
  }

  // 6. XSDT
  Xsdt = (BIXI_XSDT *)Cursor;
  Xsdt->Header.Signature       = EFI_ACPI_6_4_EXTENDED_SYSTEM_DESCRIPTION_TABLE_SIGNATURE;
  Xsdt->Header.Revision        = EFI_ACPI_6_4_EXTENDED_SYSTEM_DESCRIPTION_TABLE_REVISION;
  CopyMem (Xsdt->Header.OemId, "XIAOMI", 6);
  Xsdt->Header.OemTableId      = SIGNATURE_64 ('B', 'I', 'X', 'I', '8', '7', '5', '0');
  Xsdt->Header.OemRevision     = 0x20270102;
  Xsdt->Header.CreatorId       = SIGNATURE_32 ('B', 'I', 'X', 'I');
  Xsdt->Header.CreatorRevision = 2;
  Xsdt->Entry[EntryCount++]    = (UINT64)(UINTN)Fadt;
  Xsdt->Entry[EntryCount++]    = (UINT64)(UINTN)Madt;
  Xsdt->Entry[EntryCount++]    = (UINT64)(UINTN)Gtdt;
  Xsdt->Entry[EntryCount++]    = (UINT64)(UINTN)Pptt;
  if (Mcfg != NULL) {
    Xsdt->Entry[EntryCount++]  = (UINT64)(UINTN)Mcfg;
  }
  Xsdt->Header.Length          = (UINT32)(sizeof (EFI_ACPI_DESCRIPTION_HEADER) + EntryCount * sizeof (UINT64));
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

  if ((CalculateSum8 ((UINT8 *)Dsdt, Dsdt->Length) != 0) ||
      (CalculateSum8 ((UINT8 *)Fadt, Fadt->Header.Length) != 0) ||
      (CalculateSum8 ((UINT8 *)Madt, Madt->Length) != 0) ||
      (CalculateSum8 ((UINT8 *)Gtdt, Gtdt->Length) != 0) ||
      (CalculateSum8 ((UINT8 *)Pptt, Pptt->Length) != 0) ||
      ((Mcfg != NULL) && (CalculateSum8 ((UINT8 *)Mcfg, Mcfg->Length) != 0)) ||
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

  gBS->InstallConfigurationTable (&gEfiAcpi10TableGuid, NULL);
  gBS->InstallConfigurationTable (&mBixiFdtTableGuid, NULL);
  mAcpiReplaced = TRUE;

  LogPrint ("  [OK] Installed clean RSDP @0x%08lx -> XSDT @0x%08lx (%u entries)\r\n",
            (UINT64)(UINTN)Rsdp, (UINT64)(UINTN)Xsdt, (UINT32)EntryCount);
  LogPrint ("       DSDT=%u B | FACP=%u B | APIC=%u B (%a) | GTDT=%u B (0x4) | PPTT=%u B | MCFG=%u B\r\n",
            Dsdt->Length, Fadt->Header.Length, Madt->Length, V2mAdded ? "+GICv2m" : "no ITS",
            Gtdt->Length, Pptt->Length, (Mcfg != NULL) ? Mcfg->Length : 0U);
  LogPrint ("       SMMU Guard: CSRT/IORT omitted -> apps_smmu SID 0x60 (UFS) & MDSS 1:1 DMA preserved\r\n");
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

  LogPrint ("\r\n=== [3C] Powered USB-C Hub / Removable Storage Fallback ===\r\n");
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
FileExistsOnRoot (
  IN EFI_FILE_PROTOCOL  *Root,
  IN CONST CHAR16       *Path
  )
{
  EFI_FILE_PROTOCOL  *Test = NULL;

  if (!EFI_ERROR (Root->Open (Root, &Test, (CHAR16 *)Path, EFI_FILE_MODE_READ, 0)) && (Test != NULL)) {
    Test->Close (Test);
    return TRUE;
  }
  return FALSE;
}

STATIC
BOOLEAN
FindWindowsBootTargets (
  IN  EFI_HANDLE  ImageHandle,
  OUT EFI_HANDLE  *OutPrimaryVol,
  OUT CHAR16      *OutPrimaryPath,
  IN  UINTN       OutPrimaryPathBytes,
  OUT BOOLEAN     *OutPrimaryIsWinPe,
  OUT EFI_HANDLE  *OutRescuePeVol,
  OUT CHAR16      *OutRescuePePath,
  IN  UINTN       OutRescuePePathBytes,
  IN  BOOLEAN     VerboseList
  )
{
  EFI_STATUS                 Status;
  EFI_LOADED_IMAGE_PROTOCOL  *LoadedImage = NULL;
  EFI_HANDLE                 SelfDev      = NULL;
  EFI_HANDLE                 *Handles     = NULL;
  UINTN                      Count        = 0;
  UINTN                      Idx;
  CONST CHAR16               *Candidates[2];

  *OutPrimaryVol     = NULL;
  *OutPrimaryIsWinPe = FALSE;
  *OutRescuePeVol    = NULL;
  OutPrimaryPath[0]  = L'\0';
  OutRescuePePath[0] = L'\0';

  Candidates[0] = L"\\EFI\\Microsoft\\Boot\\bootmgfw.efi";
  Candidates[1] = L"\\EFI\\bixi\\bootmgfw.efi";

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

  // First record any internal/virtual WinPE rescue volume (contains both bootmgfw.efi and \sources\boot.wim)
  for (Idx = 0; Idx < Count; Idx++) {
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs   = NULL;
    EFI_FILE_PROTOCOL                *Root = NULL;

    if (EFI_ERROR (gBS->HandleProtocol (Handles[Idx], &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs)) || (Fs == NULL)) {
      continue;
    }
    if (EFI_ERROR (Fs->OpenVolume (Fs, &Root)) || (Root == NULL)) {
      continue;
    }
    if (FileExistsOnRoot (Root, L"\\sources\\boot.wim")) {
      for (UINTN c = 0; c < 2; c++) {
        if (FileExistsOnRoot (Root, Candidates[c])) {
          *OutRescuePeVol = Handles[Idx];
          UnicodeSPrint (OutRescuePePath, OutRescuePePathBytes, L"%s", Candidates[c]);
          LogPrint ("  [RESCUE-PE] Found WinPE volume on FS[%02u]: %s\r\n", (UINT32)Idx, Candidates[c]);
          break;
        }
      }
    }
    Root->Close (Root);
    if (*OutRescuePeVol != NULL) {
      break;
    }
  }

  // Primary boot priority passes for Stage 3 Quad-Boot:
  //   Pass 0: Launching win_esp [SELF] containing Full Windows 11 (bootmgfw.efi without \sources\boot.wim)
  //   Pass 1: Other internal UFS FAT volume containing Full Windows 11 (bootmgfw.efi without \sources\boot.wim)
  //   Pass 2: External Removable USB volume with bootmgfw.efi
  for (UINTN Pass = 0; Pass < 3; Pass++) {
    for (Idx = 0; Idx < Count; Idx++) {
      EFI_BLOCK_IO_PROTOCOL            *Blk   = NULL;
      EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs    = NULL;
      EFI_FILE_PROTOCOL                *Root  = NULL;
      BOOLEAN                          Remov  = FALSE;
      BOOLEAN                          IsSelf = (Handles[Idx] == SelfDev);
      BOOLEAN                          HasWim = FALSE;

      UINT64                           VolBytes = 0;

      if (!EFI_ERROR (gBS->HandleProtocol (Handles[Idx], &gEfiBlockIoProtocolGuid, (VOID **)&Blk)) &&
          (Blk != NULL) && (Blk->Media != NULL))
      {
        Remov    = Blk->Media->RemovableMedia;
        VolBytes = (Blk->Media->LastBlock + 1ULL) * (UINT64)Blk->Media->BlockSize;
      }

      if ((Pass == 0) && (!IsSelf || Remov)) {
        continue;
      }
      if ((Pass == 1) && (IsSelf || Remov)) {
        continue;
      }
      if ((Pass < 2) && (VolBytes < (64ULL * 1024ULL * 1024ULL))) {
        // Never treat tiny firmware FAT partitions (e.g. 8 MiB logfs with stale Stage 2B-1 stubs) as Full Win11 ESP
        continue;
      }
      if ((Pass == 2) && !Remov) {
        continue;
      }

      if (EFI_ERROR (gBS->HandleProtocol (Handles[Idx], &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs)) || (Fs == NULL)) {
        continue;
      }
      if (EFI_ERROR (Fs->OpenVolume (Fs, &Root)) || (Root == NULL)) {
        continue;
      }

      HasWim = FileExistsOnRoot (Root, L"\\sources\\boot.wim");
      if ((Pass < 2) && HasWim) {
        Root->Close (Root);
        continue;
      }

      for (UINTN c = 0; c < 2; c++) {
        if (FileExistsOnRoot (Root, Candidates[c])) {
          Root->Close (Root);
          *OutPrimaryVol     = Handles[Idx];
          *OutPrimaryIsWinPe = HasWim;
          UnicodeSPrint (OutPrimaryPath, OutPrimaryPathBytes, L"%s", Candidates[c]);
          LogPrint ("  [PRIMARY] Selected Windows Boot Manager on FS[%02u]%a (Remov=%u, WinPE=%u): %s\r\n",
                    (UINT32)Idx, IsSelf ? " [SELF]" : "", Remov ? 1 : 0, HasWim ? 1 : 0, Candidates[c]);
          FreePool (Handles);
          return TRUE;
        }
      }
      Root->Close (Root);
    }
  }

  // Fallback: if Full Windows 11 is not installed on win_esp yet, boot WinPE rescue/probe directly
  if (*OutRescuePeVol != NULL) {
    *OutPrimaryVol     = *OutRescuePeVol;
    *OutPrimaryIsWinPe = TRUE;
    UnicodeSPrint (OutPrimaryPath, OutPrimaryPathBytes, L"%s", OutRescuePePath);
    LogPrint ("  [FALLBACK] No Full Win11 on win_esp yet -> defaulting to WinPE Rescue volume.\r\n");
    FreePool (Handles);
    return TRUE;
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
    LogFileSizeCheck (Root, L"\\EFI\\Microsoft\\Boot\\zh-cn\\bootmgfw.efi.mui");
    LogFileSizeCheck (Root, L"\\boot\\boot.sdi");
    LogFileSizeCheck (Root, L"\\sources\\boot.wim");
    Root->Close (Root);
  }
}

STATIC
VOID
SelfHealBootMenuOnOwnVolume (
  IN EFI_HANDLE  ImageHandle
  )
{
  EFI_FILE_PROTOCOL  *Root    = NULL;
  EFI_FILE_PROTOCOL  *BakFile = NULL;
  EFI_FILE_PROTOCOL  *CurFile = NULL;
  EFI_FILE_PROTOCOL  *BootDir = NULL;
  UINT8              BakInfoBuf[sizeof (EFI_FILE_INFO) + 128];
  UINT8              CurInfoBuf[sizeof (EFI_FILE_INFO) + 128];
  UINTN              BakInfoSz = sizeof (BakInfoBuf);
  UINTN              CurInfoSz = sizeof (CurInfoBuf);
  UINTN              BakSize   = 0;
  UINTN              CurSize   = 0;
  BOOLEAN            NeedHeal  = FALSE;

  if (EFI_ERROR (OpenOwnRoot (ImageHandle, &Root)) || (Root == NULL)) {
    return;
  }

  if (EFI_ERROR (Root->Open (Root, &BakFile, L"\\EFI\\bixi-woa\\BixiBootMenu.bak", EFI_FILE_MODE_READ, 0)) ||
      (BakFile == NULL))
  {
    Root->Close (Root);
    return;
  }

  if (!EFI_ERROR (BakFile->GetInfo (BakFile, &gEfiFileInfoGuid, &BakInfoSz, BakInfoBuf))) {
    BakSize = (UINTN)((EFI_FILE_INFO *)BakInfoBuf)->FileSize;
  }

  if ((BakSize >= 4096U) && (BakSize <= (512U * 1024U))) {
    if (EFI_ERROR (Root->Open (Root, &CurFile, L"\\EFI\\BOOT\\BOOTAA64.EFI", EFI_FILE_MODE_READ, 0)) ||
        (CurFile == NULL))
    {
      NeedHeal = TRUE;
    } else {
      if (!EFI_ERROR (CurFile->GetInfo (CurFile, &gEfiFileInfoGuid, &CurInfoSz, CurInfoBuf))) {
        CurSize = (UINTN)((EFI_FILE_INFO *)CurInfoBuf)->FileSize;
      }
      if (CurSize != BakSize) {
        // e.g. Windows bfsvc.dll replaced 12.8 KB BixiBootMenu.efi with 3.12 MB bootmgfw.efi
        NeedHeal = TRUE;
      }
      CurFile->Close (CurFile);
    }
  }

  if (NeedHeal) {
    VOID   *Buf    = AllocatePool (BakSize);
    UINTN  ReadSz  = BakSize;
    if (Buf != NULL) {
      if (!EFI_ERROR (BakFile->Read (BakFile, &ReadSz, Buf)) && (ReadSz == BakSize)) {
        if (!EFI_ERROR (Root->Open (Root, &BootDir, L"EFI\\BOOT", EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE, EFI_FILE_DIRECTORY)) &&
            (BootDir != NULL))
        {
          if (!EFI_ERROR (WriteFileBuffer (BootDir, L"BOOTAA64.EFI", Buf, BakSize))) {
            LogPrint ("  [HEAL] Restored win_esp:\\EFI\\BOOT\\BOOTAA64.EFI (%u B) from BixiBootMenu.bak!\r\n",
                      (UINT32)BakSize);
          }
          BootDir->Close (BootDir);
        }
      }
      FreePool (Buf);
    }
  }

  BakFile->Close (BakFile);
  Root->Close (Root);
}

STATIC
VOID
BlankOuterDisplayForBurnInProtection (
  VOID
  )
{
  volatile UINT32  *CfgReg = (volatile UINT32 *)(UINTN)BIXI_TLMM_GPIO_CFG_ADDR (BIXI_GPIO_OUTER_DISP_RST);
  volatile UINT32  *IoReg  = (volatile UINT32 *)(UINTN)BIXI_TLMM_GPIO_IO_ADDR (BIXI_GPIO_OUTER_DISP_RST);
  UINT32           OldCfg;
  UINT32           OldIo;
  UINT32           NewCfg;
  UINT32           NewIo;

  MemoryFence ();
  OldCfg = *CfgReg;
  OldIo  = *IoReg;
  MemoryFence ();

  // Assert active-low outer OLED reset (TLMM GPIO 110, qcom,platform-sec-reset-gpio):
  //   IN_OUT = 0 (LOW), CFG = OE(1<<9) | 2mA | func=0 | no-pull.
  // Inner panel uses a completely separate pin (TLMM GPIO 117) and DSI-0 pipeline.
  *IoReg  = 0x0U;
  MemoryFence ();
  *CfgReg = (1U << 9);
  MemoryFence ();

  gBS->Stall (2000);

  NewCfg = *CfgReg;
  NewIo  = *IoReg;
  MemoryFence ();

  LogPrint ("  [OLED] Outer screen (DSI-1, TLMM GPIO 110) powered OFF for burn-in protection (CFG 0x%08x->0x%08x, IO 0x%08x->0x%08x)\r\n",
            OldCfg, NewCfg, OldIo, NewIo);
}

STATIC
BIXI_RTVAR_CONTROL_PROTOCOL *
ArmRtVarEmulator (
  IN EFI_HANDLE    ImageHandle,
  IN EFI_HANDLE    WinVol,
  IN CONST CHAR16  *WinPath
  )
{
  STATIC EFI_GUID              RtCtrlGuid = BIXI_RTVAR_CONTROL_PROTOCOL_GUID;
  BIXI_RTVAR_CONTROL_PROTOCOL  *Ctrl      = NULL;
  EFI_HANDLE                   RtImg      = NULL;
  BIXI_MEMMAP_DP               MemDp;
  EFI_STATUS                   St;
  UINT32                       SnapCnt    = 0;
  UINT32                       UsedBytes  = 0;
  UINT32                       OrigMask   = 0;
  UINT32                       NewMask    = 0;

  St = gBS->LocateProtocol (&RtCtrlGuid, NULL, (VOID **)&Ctrl);
  if (EFI_ERROR (St) || (Ctrl == NULL)) {
    ZeroMem (&MemDp, sizeof (MemDp));
    MemDp.MemMap.Header.Type     = HARDWARE_DEVICE_PATH;
    MemDp.MemMap.Header.SubType  = HW_MEMMAP_DP;
    SetDevicePathNodeLength (&MemDp.MemMap.Header, sizeof (MEMMAP_DEVICE_PATH));
    MemDp.MemMap.MemoryType      = EfiBootServicesData;
    MemDp.MemMap.StartingAddress = (EFI_PHYSICAL_ADDRESS)(UINTN)mBixiRtVarDxeBlob;
    MemDp.MemMap.EndingAddress   = (EFI_PHYSICAL_ADDRESS)(UINTN)mBixiRtVarDxeBlob + sizeof (mBixiRtVarDxeBlob) - 1;
    SetDevicePathEndNode (&MemDp.End);

    St = gBS->LoadImage (
                FALSE,
                ImageHandle,
                (EFI_DEVICE_PATH_PROTOCOL *)&MemDp,
                (VOID *)mBixiRtVarDxeBlob,
                sizeof (mBixiRtVarDxeBlob),
                &RtImg
                );
    if (EFI_ERROR (St) || (RtImg == NULL)) {
      LogPrint ("  [WARN] LoadImage(BixiRtVarDxe) failed: %r\r\n", St);
      return NULL;
    }

    St = gBS->StartImage (RtImg, NULL, NULL);
    if (EFI_ERROR (St)) {
      LogPrint ("  [WARN] StartImage(BixiRtVarDxe) failed: %r\r\n", St);
      return NULL;
    }

    St = gBS->LocateProtocol (&RtCtrlGuid, NULL, (VOID **)&Ctrl);
    if (EFI_ERROR (St) || (Ctrl == NULL)) {
      LogPrint ("  [WARN] LocateProtocol(BixiRtVarControl) failed: %r\r\n", St);
      return NULL;
    }
  }

  St = Ctrl->Activate (WinVol, WinPath, &SnapCnt, &UsedBytes, &OrigMask, &NewMask);
  if (EFI_ERROR (St)) {
    LogPrint ("  [WARN] BixiRtVarControl->Activate failed: %r\r\n", St);
    return NULL;
  }

  LogPrint ("  [RTVAR] Armed In-RAM Runtime Variable Emulator (%u vars, %u B, RtProp 0x%x->0x%x, Boot0000=win_esp)\r\n",
            SnapCnt, UsedBytes, OrigMask, NewMask);
  return Ctrl;
}

EFI_STATUS
EFIAPI
UefiMain (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS                   Status;
  EFI_HANDLE                   WinVol         = NULL;
  CHAR16                       WinPath[128];
  BOOLEAN                      PrimaryIsWinPe = FALSE;
  EFI_HANDLE                   RescuePeVol    = NULL;
  CHAR16                       RescuePePath[128];
  BOOLEAN                      HasDualTarget  = FALSE;
  EFI_DEVICE_PATH_PROTOCOL     *WinDp         = NULL;
  EFI_HANDLE                   WinImage       = NULL;
  EFI_LOADED_IMAGE_PROTOCOL    *WinLoaded     = NULL;
  BIXI_RTVAR_CONTROL_PROTOCOL  *RtVarCtrl     = NULL;
  EFI_INPUT_KEY                Key;

  mLogBuf = AllocateZeroPool (LOG_BUF_CAP);
  if (gST->ConOut != NULL) {
    gST->ConOut->ClearScreen (gST->ConOut);
  }

  LogPrint ("=========================================================\r\n");
  LogPrint (" bixi-woa Stage 3 Zero-Flash Loader %a (SM8750/O8)\r\n", BIXI_LOADER_VER);
  LogPrint ("=========================================================\r\n");

  // 0. Self-heal win_esp:\EFI\BOOT\BOOTAA64.EFI if Windows bfsvc ever touched it
  SelfHealBootMenuOnOwnVolume (ImageHandle);

  // 1. Backup stock QCOM ACPI tables once
  BackupStockAcpiOnce (ImageHandle);

  // 1B. Bring up PCIe0 + WCN7860 (17CB:110E) with crash-guard & dynamic cmd-db rails
  BixiPcie0BringUp (ImageHandle);

  // 2. Replace UEFI ACPI 2.0 tables with clean SM8750/bixi tables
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

  // 3A. Attach virtual WinPE disk inside rawdump (+1 MiB) if staged
  AttachRawdumpVirtualDisk ();

  // 3B. Fast-path: scan win_esp (Full Win11) + rawdump virtual WinPE rescue
  LogPrint ("\r\n=== [3B] Fast-Path Volume Scan (win_esp Full Win11 / Rescue WinPE) ===\r\n");
  if (FindWindowsBootTargets (
        ImageHandle,
        &WinVol,
        WinPath,
        sizeof (WinPath),
        &PrimaryIsWinPe,
        &RescuePeVol,
        RescuePePath,
        sizeof (RescuePePath),
        TRUE
        ))
  {
    LogPrint ("  [FAST-PATH] Skipping USB-C Host switch to keep stock UEFI state clean.\r\n");
  } else {
    // 3C. Fallback: switch USB-C to Host for powered hub / external USB drives
    for (;;) {
      ReconnectUsbAndStorage (ImageHandle);
      if (FindWindowsBootTargets (
            ImageHandle,
            &WinVol,
            WinPath,
            sizeof (WinPath),
            &PrimaryIsWinPe,
            &RescuePeVol,
            RescuePePath,
            sizeof (RescuePePath),
            TRUE
            ))
      {
        break;
      }

      SaveLogToOwnVolume (ImageHandle);
      Print (L"\r\n[Vol+] Rescan USB drive   |   [Vol-] or 15s timeout -> Return to Boot Menu\r\n");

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
        LogPrint ("  Restoring stock UEFI tables and returning to Boot Menu...\r\n");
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

  HasDualTarget = (!PrimaryIsWinPe && (RescuePeVol != NULL) && (RescuePeVol != WinVol));

  // 4. Diagnose SecureBoot, MemoryAttributeProtocol, GOP, and Windows boot files
  DiagnoseWinBootEnv (WinVol);

  // 5. Countdown 3 seconds
  if (HasDualTarget) {
    LogPrint ("\r\n=== [5] Booting Full Win11 in 3s (Power=Now | Vol+=Rescue WinPE | Vol-=Cancel) ===\r\n");
  } else {
    LogPrint ("\r\n=== [5] Booting %a in 3s (Vol+/Power=Now | Vol-=Cancel) ===\r\n",
              PrimaryIsWinPe ? "WinPE (UFS Probe/Rescue)" : "Full Win11");
  }
  SaveLogToOwnVolume (ImageHandle);

  if (gST->ConIn != NULL) {
    gST->ConIn->Reset (gST->ConIn, FALSE);
  }
  for (UINTN i = 0; i < 30; i++) {
    if ((gST->ConIn != NULL) && !EFI_ERROR (gST->ConIn->ReadKeyStroke (gST->ConIn, &Key))) {
      if (Key.ScanCode == SCAN_UP) {
        if (HasDualTarget) {
          LogPrint ("  Vol+ pressed -> switching target to Rescue WinPE volume!\r\n");
          WinVol = RescuePeVol;
          UnicodeSPrint (WinPath, sizeof (WinPath), L"%s", RescuePePath);
        } else {
          LogPrint ("  Vol+ pressed -> launching immediately.\r\n");
        }
        break;
      }
      if (Key.UnicodeChar == CHAR_CARRIAGE_RETURN) {
        LogPrint ("  Power/Enter pressed -> launching primary target immediately.\r\n");
        break;
      }
      if ((Key.ScanCode == SCAN_DOWN) || (Key.ScanCode == SCAN_ESC)) {
        LogPrint ("  Launch canceled by user. Restoring stock tables & returning to Boot Menu.\r\n");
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

  // Turn off outer OLED display (DSI-1, TLMM GPIO 110) before handing off to Windows to prevent static-logo burn-in
  BlankOuterDisplayForBurnInProtection ();

  // Arm zero-flash in-RAM UEFI Runtime Variable Emulator (BootCurrent/BootOrder/Boot0000 + runtime SetVariable)
  RtVarCtrl = ArmRtVarEmulator (ImageHandle, WinVol, WinPath);

  // Disarm UEFI 5-minute BDS watchdog so first-boot Windows Setup specialize never gets interrupted
  gBS->SetWatchdogTimer (0, 0, 0, NULL);

  LogPrint ("  Flushing log & calling StartImage(bootmgfw.efi)...\r\n");
  SaveLogToOwnVolume (ImageHandle);

  Status = gBS->StartImage (WinImage, NULL, NULL);
  if (RtVarCtrl != NULL) {
    RtVarCtrl->Deactivate ();
  }
  SelfHealBootMenuOnOwnVolume (ImageHandle);
  LogPrint ("\r\n  bootmgfw.efi returned: %r\r\n", Status);
  LogPrint ("  Restoring stock QCOM UEFI tables -> returning to Boot Menu in 5s...\r\n");
  SaveLogToOwnVolume (ImageHandle);
  RestoreOriginalTables ();
  gBS->Stall (5000000);
  if (mLogBuf != NULL) {
    FreePool (mLogBuf);
  }
  return Status;
}

