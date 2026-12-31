/** @file
  bixi-woa Stage 1 PC-Free UEFI Diagnostic & Windows Hand-off Verifier.

  Safe, read-only hardware/firmware probe invoked via PABL-FB "UEFI ESP"
  (one-shot chainload of \EFI\BOOT\BOOTAA64.EFI). Writes a full diagnostic
  report to \bixi_stage1_report.txt on the launching FAT volume and returns
  cleanly to PABL-FB on key press or timeout.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <IndustryStandard/Acpi64.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiApplicationEntryPoint.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Protocol/AcpiTable.h>
#include <Protocol/BlockIo.h>
#include <Protocol/GraphicsOutput.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/SimpleFileSystem.h>
#include <Guid/Acpi.h>
#include <Guid/SmBios.h>

STATIC EFI_GUID  mBixiFdtTableGuid = {
  0xb1b621d5, 0xf19c, 0x41a5, { 0x83, 0x0b, 0xd9, 0x15, 0x2c, 0x69, 0xaa, 0xe0 }
};

#define LOG_BUF_CAP  (64 * 1024)

STATIC CHAR8  *mLogBuf  = NULL;
STATIC UINTN  mLogUsed  = 0;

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
  mLogUsed           += Len;
  mLogBuf[mLogUsed]   = '\0';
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
UINT64
ReadCurrentEl (
  VOID
  )
{
  UINT64  Val;

  __asm__ volatile ("mrs %0, CurrentEL" : "=r" (Val));
  return (Val >> 2) & 0x3ULL;
}

STATIC
UINT64
ReadMidrEl1 (
  VOID
  )
{
  UINT64  Val;

  __asm__ volatile ("mrs %0, midr_el1" : "=r" (Val));
  return Val;
}

STATIC
UINT64
ReadMpidrEl1 (
  VOID
  )
{
  UINT64  Val;

  __asm__ volatile ("mrs %0, mpidr_el1" : "=r" (Val));
  return Val;
}

STATIC
UINT64
ReadCntFrqEl0 (
  VOID
  )
{
  UINT64  Val;

  __asm__ volatile ("mrs %0, cntfrq_el0" : "=r" (Val));
  return Val;
}

STATIC
UINT64
ReadSctlrEl1 (
  VOID
  )
{
  UINT64  Val;

  __asm__ volatile ("mrs %0, sctlr_el1" : "=r" (Val));
  return Val;
}

STATIC
VOID
DumpAcpiConfig (
  VOID
  )
{
  EFI_STATUS                             Status;
  EFI_ACPI_TABLE_PROTOCOL                *AcpiProto = NULL;
  VOID                                   *Acpi20    = NULL;
  VOID                                   *Acpi10    = NULL;
  VOID                                   *Fdt       = NULL;
  VOID                                   *Smbios3   = NULL;
  EFI_ACPI_2_0_ROOT_SYSTEM_DESCRIPTION_POINTER  *Rsdp;
  EFI_ACPI_DESCRIPTION_HEADER            *Xsdt;
  UINTN                                  EntryCount;
  UINTN                                  Idx;
  UINT64                                 *Entries;

  LogPrint ("\r\n=== [2] ACPI / FDT / SMBIOS Configuration Tables ===\r\n");

  Status = gBS->LocateProtocol (&gEfiAcpiTableProtocolGuid, NULL, (VOID **)&AcpiProto);
  LogPrint ("  EFI_ACPI_TABLE_PROTOCOL : %a (%r)\r\n",
            EFI_ERROR (Status) ? "ABSENT" : "PRESENT", Status);

  EfiGetSystemConfigurationTable (&gEfiAcpi20TableGuid, &Acpi20);
  EfiGetSystemConfigurationTable (&gEfiAcpi10TableGuid, &Acpi10);
  EfiGetSystemConfigurationTable (&mBixiFdtTableGuid, &Fdt);
  EfiGetSystemConfigurationTable (&gEfiSmbios3TableGuid, &Smbios3);

  LogPrint ("  ACPI 2.0 RSDP : 0x%016lx\r\n", (UINT64)(UINTN)Acpi20);
  LogPrint ("  ACPI 1.0 RSDP : 0x%016lx\r\n", (UINT64)(UINTN)Acpi10);
  LogPrint ("  FDT Table     : 0x%016lx\r\n", (UINT64)(UINTN)Fdt);
  LogPrint ("  SMBIOS3 Table : 0x%016lx\r\n", (UINT64)(UINTN)Smbios3);

  if (Acpi20 != NULL) {
    Rsdp = (EFI_ACPI_2_0_ROOT_SYSTEM_DESCRIPTION_POINTER *)Acpi20;
    LogPrint ("  RSDP Rev=%u OEM=%c%c%c%c%c%c XSDT=0x%016lx\r\n",
              Rsdp->Revision,
              Rsdp->OemId[0], Rsdp->OemId[1], Rsdp->OemId[2],
              Rsdp->OemId[3], Rsdp->OemId[4], Rsdp->OemId[5],
              Rsdp->XsdtAddress);

    if (Rsdp->XsdtAddress != 0) {
      Xsdt = (EFI_ACPI_DESCRIPTION_HEADER *)(UINTN)Rsdp->XsdtAddress;
      if (Xsdt->Length >= sizeof (EFI_ACPI_DESCRIPTION_HEADER)) {
        EntryCount = (Xsdt->Length - sizeof (EFI_ACPI_DESCRIPTION_HEADER)) / sizeof (UINT64);
        Entries    = (UINT64 *)((UINT8 *)Xsdt + sizeof (EFI_ACPI_DESCRIPTION_HEADER));
        LogPrint ("  XSDT entries (%u):\r\n", (UINT32)EntryCount);
        for (Idx = 0; Idx < EntryCount && Idx < 32; Idx++) {
          EFI_ACPI_DESCRIPTION_HEADER  *Tbl;
          UINT64                       Addr;
          CopyMem (&Addr, &Entries[Idx], sizeof (UINT64));
          if (Addr == 0) {
            continue;
          }
          Tbl = (EFI_ACPI_DESCRIPTION_HEADER *)(UINTN)Addr;
          LogPrint ("    [%02u] %c%c%c%c rev=%u len=%u oem=%c%c%c%c%c%c @0x%016lx\r\n",
                    (UINT32)Idx,
                    (CHAR8)(Tbl->Signature & 0xFF),
                    (CHAR8)((Tbl->Signature >> 8) & 0xFF),
                    (CHAR8)((Tbl->Signature >> 16) & 0xFF),
                    (CHAR8)((Tbl->Signature >> 24) & 0xFF),
                    Tbl->Revision,
                    Tbl->Length,
                    Tbl->OemId[0], Tbl->OemId[1], Tbl->OemId[2],
                    Tbl->OemId[3], Tbl->OemId[4], Tbl->OemId[5],
                    Addr);
        }
      }
    }
  }
}

STATIC
VOID
DumpGop (
  VOID
  )
{
  EFI_STATUS                    Status;
  EFI_GRAPHICS_OUTPUT_PROTOCOL  *Gop = NULL;

  LogPrint ("\r\n=== [3] Display GOP ===\r\n");
  Status = gBS->LocateProtocol (&gEfiGraphicsOutputProtocolGuid, NULL, (VOID **)&Gop);
  if (EFI_ERROR (Status) || (Gop == NULL) || (Gop->Mode == NULL) || (Gop->Mode->Info == NULL)) {
    LogPrint ("  GOP locate failed: %r\r\n", Status);
    return;
  }

  LogPrint ("  Resolution : %u x %u (PixelsPerScanLine=%u, PixelFormat=%u)\r\n",
            Gop->Mode->Info->HorizontalResolution,
            Gop->Mode->Info->VerticalResolution,
            Gop->Mode->Info->PixelsPerScanLine,
            Gop->Mode->Info->PixelFormat);
  LogPrint ("  FrameBuffer: 0x%016lx (Size=0x%lx = %lu KiB)\r\n",
            (UINT64)Gop->Mode->FrameBufferBase,
            (UINT64)Gop->Mode->FrameBufferSize,
            (UINT64)(Gop->Mode->FrameBufferSize / 1024));
}

STATIC
VOID
DumpMemorySummary (
  VOID
  )
{
  EFI_STATUS             Status;
  UINTN                  MapSize = 0;
  EFI_MEMORY_DESCRIPTOR  *Map    = NULL;
  UINTN                  MapKey;
  UINTN                  DescSize;
  UINT32                 DescVer;
  UINT64                 ConvBytes = 0;
  UINT64                 ResvBytes = 0;
  UINT64                 RtBytes   = 0;
  UINT64                 AcpiBytes = 0;
  UINT64                 MaxPhys   = 0;
  UINTN                  Count;
  UINTN                  Idx;

  LogPrint ("\r\n=== [4] UEFI Memory Map Summary ===\r\n");
  Status = gBS->GetMemoryMap (&MapSize, Map, &MapKey, &DescSize, &DescVer);
  if (Status != EFI_BUFFER_TOO_SMALL) {
    LogPrint ("  GetMemoryMap probe failed: %r\r\n", Status);
    return;
  }

  MapSize += 4 * DescSize;
  Map      = AllocatePool (MapSize);
  if (Map == NULL) {
    LogPrint ("  AllocatePool failed\r\n");
    return;
  }

  Status = gBS->GetMemoryMap (&MapSize, Map, &MapKey, &DescSize, &DescVer);
  if (EFI_ERROR (Status)) {
    LogPrint ("  GetMemoryMap failed: %r\r\n", Status);
    FreePool (Map);
    return;
  }

  Count = MapSize / DescSize;
  for (Idx = 0; Idx < Count; Idx++) {
    EFI_MEMORY_DESCRIPTOR  *Desc = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)Map + Idx * DescSize);
    UINT64                 Bytes = Desc->NumberOfPages * 4096ULL;
    UINT64                 End   = Desc->PhysicalStart + Bytes;
    if ((Desc->Type != EfiMemoryMappedIO) && (Desc->Type != EfiMemoryMappedIOPortSpace) && (End > MaxPhys)) {
      MaxPhys = End;
    }
    switch (Desc->Type) {
      case EfiConventionalMemory:
      case EfiBootServicesCode:
      case EfiBootServicesData:
      case EfiLoaderCode:
      case EfiLoaderData:
        ConvBytes += Bytes;
        break;
      case EfiRuntimeServicesCode:
      case EfiRuntimeServicesData:
        RtBytes += Bytes;
        break;
      case EfiACPIReclaimMemory:
      case EfiACPIMemoryNVS:
        AcpiBytes += Bytes;
        break;
      case EfiReservedMemoryType:
        ResvBytes += Bytes;
        break;
      default:
        break;
    }
  }

  LogPrint ("  Descriptors : %u (DescSize=%u, DescVer=%u)\r\n", (UINT32)Count, (UINT32)DescSize, DescVer);
  LogPrint ("  Usable RAM  : %lu MiB\r\n", ConvBytes / (1024ULL * 1024ULL));
  LogPrint ("  Reserved RAM: %lu MiB | Runtime: %lu MiB | ACPI: %lu KiB\r\n",
            ResvBytes / (1024ULL * 1024ULL),
            RtBytes / (1024ULL * 1024ULL),
            AcpiBytes / 1024ULL);
  LogPrint ("  Max RAM End : 0x%016lx\r\n", MaxPhys);

  FreePool (Map);
}

STATIC
VOID
DumpStorage (
  VOID
  )
{
  EFI_STATUS  Status;
  UINTN       HandleCount = 0;
  EFI_HANDLE  *Handles    = NULL;
  UINTN       Idx;
  UINTN       RawCount    = 0;
  UINTN       PartCount   = 0;
  UINTN       RemovCount  = 0;

  LogPrint ("\r\n=== [5] Storage (BlockIo & SimpleFileSystem) ===\r\n");
  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &HandleCount, &Handles);
  if (EFI_ERROR (Status)) {
    LogPrint ("  BlockIo locate failed: %r\r\n", Status);
  } else {
    for (Idx = 0; Idx < HandleCount; Idx++) {
      EFI_BLOCK_IO_PROTOCOL  *Blk = NULL;
      if (EFI_ERROR (gBS->HandleProtocol (Handles[Idx], &gEfiBlockIoProtocolGuid, (VOID **)&Blk)) ||
          (Blk == NULL) || (Blk->Media == NULL))
      {
        continue;
      }
      if (Blk->Media->RemovableMedia) {
        RemovCount++;
      }
      if (Blk->Media->LogicalPartition) {
        PartCount++;
      } else {
        UINT64  TotalMiB = ((Blk->Media->LastBlock + 1ULL) * Blk->Media->BlockSize) / (1024ULL * 1024ULL);
        LogPrint ("  LUN/Disk[%u]: MediaId=%u BlkSz=%u LastBlk=%lu (~%lu MiB) Remov=%u\r\n",
                  (UINT32)RawCount,
                  Blk->Media->MediaId,
                  Blk->Media->BlockSize,
                  Blk->Media->LastBlock,
                  TotalMiB,
                  Blk->Media->RemovableMedia ? 1 : 0);
        RawCount++;
      }
    }
    LogPrint ("  Total BlockIo handles=%u (RawDisks/LUNs=%u, Partitions=%u, Removable=%u)\r\n",
              (UINT32)HandleCount, (UINT32)RawCount, (UINT32)PartCount, (UINT32)RemovCount);
    FreePool (Handles);
  }

  HandleCount = 0;
  Handles     = NULL;
  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL, &HandleCount, &Handles);
  if (!EFI_ERROR (Status)) {
    LogPrint ("  SimpleFileSystem FAT volumes: %u\r\n", (UINT32)HandleCount);
    FreePool (Handles);
  }
}

STATIC
EFI_STATUS
SaveReportToOwnVolume (
  IN EFI_HANDLE  ImageHandle
  )
{
  EFI_STATUS                       Status;
  EFI_LOADED_IMAGE_PROTOCOL        *LoadedImage = NULL;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs          = NULL;
  EFI_FILE_PROTOCOL                *Root        = NULL;
  EFI_FILE_PROTOCOL                *OutFile     = NULL;
  UINTN                            WriteSize;

  Status = gBS->HandleProtocol (ImageHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&LoadedImage);
  if (EFI_ERROR (Status) || (LoadedImage == NULL) || (LoadedImage->DeviceHandle == NULL)) {
    return EFI_NOT_FOUND;
  }

  Status = gBS->HandleProtocol (LoadedImage->DeviceHandle, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs);
  if (EFI_ERROR (Status) || (Fs == NULL)) {
    return Status;
  }

  Status = Fs->OpenVolume (Fs, &Root);
  if (EFI_ERROR (Status) || (Root == NULL)) {
    return Status;
  }

  Status = Root->Open (
                   Root,
                   &OutFile,
                   L"\\bixi_stage1_report.txt",
                   EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
                   0
                   );
  if (!EFI_ERROR (Status) && (OutFile != NULL)) {
    WriteSize = mLogUsed;
    Status    = OutFile->Write (OutFile, &WriteSize, mLogBuf);
    OutFile->Flush (OutFile);
    OutFile->Close (OutFile);
  }

  Root->Close (Root);
  return Status;
}

EFI_STATUS
EFIAPI
UefiMain (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS     Status;
  EFI_INPUT_KEY  Key;
  UINTN          WaitSec;

  mLogBuf = AllocateZeroPool (LOG_BUF_CAP);
  if (gST->ConOut != NULL) {
    gST->ConOut->ClearScreen (gST->ConOut);
  }

  LogPrint ("=========================================================\r\n");
  LogPrint (" bixi-woa Stage 1 PC-Free UEFI Diagnostic (SM8750 / O8)\r\n");
  LogPrint ("=========================================================\r\n\r\n");

  LogPrint ("=== [1] CPU & Firmware Environment ===\r\n");
  LogPrint ("  UEFI Rev   : %u.%u\r\n",
            (UINT32)(gST->Hdr.Revision >> 16),
            (UINT32)(gST->Hdr.Revision & 0xFFFF));
  LogPrint ("  CurrentEL  : EL%lu\r\n", ReadCurrentEl ());
  LogPrint ("  MIDR_EL1   : 0x%016lx\r\n", ReadMidrEl1 ());
  LogPrint ("  MPIDR_EL1  : 0x%016lx\r\n", ReadMpidrEl1 ());
  LogPrint ("  CNTFRQ_EL0 : %lu Hz\r\n", ReadCntFrqEl0 ());
  LogPrint ("  SCTLR_EL1  : 0x%016lx\r\n", ReadSctlrEl1 ());

  DumpAcpiConfig ();
  DumpGop ();
  DumpMemorySummary ();
  DumpStorage ();

  Status = SaveReportToOwnVolume (ImageHandle);
  LogPrint ("\r\n=== [6] Report Persistence ===\r\n");
  LogPrint ("  Write \\bixi_stage1_report.txt : %r (%u bytes)\r\n", Status, (UINT32)mLogUsed);

  Print (L"\r\nPress any key (Vol+/Vol-/Power) to return to PABL-FB,\r\n");
  Print (L"or auto-return in 15 seconds...\r\n");

  if (gST->ConIn != NULL) {
    gST->ConIn->Reset (gST->ConIn, FALSE);
  }

  for (WaitSec = 15; WaitSec > 0; WaitSec--) {
    if ((gST->ConIn != NULL) && !EFI_ERROR (gST->ConIn->ReadKeyStroke (gST->ConIn, &Key))) {
      break;
    }
    gBS->Stall (1000000);
  }

  if (mLogBuf != NULL) {
    FreePool (mLogBuf);
  }
  return EFI_SUCCESS;
}
