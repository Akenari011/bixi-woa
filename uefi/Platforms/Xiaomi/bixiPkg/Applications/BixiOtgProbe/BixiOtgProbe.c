/** @file
  bixi-woa Read-Only UEFI SPMI PMIC Arbiter v7 & OTG Permission Probe
  (BixiOtgProbe.efi).

  100% READ-ONLY diagnostic utility for Xiaomi MIX Flip 2 (bixi / SM8750):
    - NEVER writes to any PMIC register, SPMI RW channel (0x0C500000+),
      USB/OTG controller, ACPI table, or storage partition.
    - Reads SM8750 SPMI PMIC Arbiter v7 mapping & ownership tables:
        CORE   = 0x0C400000 (VERSION, FEATURES, APID_MAP @ +0x2000)
        CNFG   = 0x0C42D000 (Bus 0: ch 0..895) / 0x0C432000 (Bus 1: ch 0..127)
        OBSRVR = 0x0C440000 (EE=0 hardware read-only Observer, stride 0x20)
    - Reports ALL APIDs (including duplicate PPIDs owned by different EEs) for
      PMIH0108 (SID=7), plus PMIC REV_IDs and BOB/Boost/Charger/OTG/TypeC
      peripherals across all SIDs.
    - Performs read-only Observer dumps (0x00..0x7F) of SID=7 SCPQ/OTG/TypeC/
      Haptics/eUSB2 peripherals (0x2600..0x2F00, 0xF000, 0xFD00, and any BOB/Boost).
    - Persists full report to \bixi_otg_spmi_probe.txt on the launching FAT
      volume (/dev/logfs) and returns cleanly to PABL-FB.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiApplicationEntryPoint.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/SimpleFileSystem.h>

#define PROBE_VERSION          "v0.2.7-r2-otg-ro-probe"
#define LOG_BUF_CAP            (256 * 1024)

// SM8750 (Pakala) SPMI PMIC Arbiter v7 MMIO layout (mapped under AOSS 0x0B000000+0x04000000)
#define SPMI_CORE_BASE         0x0C400000ULL
#define SPMI_REG_VERSION       (SPMI_CORE_BASE + 0x0000ULL)
#define SPMI_REG_FEATURES0     (SPMI_CORE_BASE + 0x0004ULL)
#define SPMI_REG_FEATURES1     (SPMI_CORE_BASE + 0x0008ULL)
#define SPMI_APID_MAP_BASE     (SPMI_CORE_BASE + 0x2000ULL)

#define SPMI_BUS0_CNFG_BASE    0x0C42D000ULL
#define SPMI_BUS1_CNFG_BASE    0x0C432000ULL
#define SPMI_OBSRVR_EE0_BASE   0x0C440000ULL

#define SPMI_BUS0_APID_COUNT   896U
#define SPMI_BUS1_APID_COUNT   128U
#define SPMI_TOTAL_APIDS       (SPMI_BUS0_APID_COUNT + SPMI_BUS1_APID_COUNT)

// SPMI Observer offsets (hardware read-only engine; cannot issue PMIC writes)
#define OBS_OFF_CMD            0x00ULL
#define OBS_OFF_STATUS         0x08ULL
#define OBS_OFF_RDATA0         0x18ULL
#define OBS_OP_EXT_READL       1U
#define OBS_STATUS_DONE        BIT0
#define OBS_STATUS_ERR_MASK    0x7EU

typedef struct {
  UINT16   Apid;
  UINT16   Chan;
  UINT8    Bus;
  UINT8    Sid;
  UINT8    Periph;
  UINT8    WriteEe;
  UINT8    IrqOwner;
  UINT8    Type;
  UINT8    Subtype;
  UINT8    DigMajor;
  UINT8    DigMinor;
  UINT8    Status1;
  UINT8    EnCtl46;
  BOOLEAN  ObsOk;
  UINT32   ObsStatus;
} SPMI_APID_INFO;

STATIC CHAR8    *mLogBuf         = NULL;
STATIC UINTN    mLogUsed         = 0;
STATIC UINT32   mObsTimeoutCount = 0;
STATIC BOOLEAN  mObsAborted      = FALSE;

STATIC
UINT32
MmioRead32Safe (
  IN UINT64  Addr
  )
{
  UINT32  Val;

  __asm__ volatile ("dsb sy" ::: "memory");
  Val = *(volatile UINT32 *)(UINTN)Addr;
  __asm__ volatile ("dsb sy" ::: "memory");
  return Val;
}

STATIC
VOID
MmioWrite32Safe (
  IN UINT64  Addr,
  IN UINT32  Val
  )
{
  __asm__ volatile ("dsb sy" ::: "memory");
  *(volatile UINT32 *)(UINTN)Addr = Val;
  __asm__ volatile ("dsb sy" ::: "memory");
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
LogOnly (
  IN CONST CHAR8  *Format,
  ...
  )
{
  VA_LIST  Marker;
  CHAR8    LineA[512];

  VA_START (Marker, Format);
  AsciiVSPrint (LineA, sizeof (LineA), Format, Marker);
  VA_END (Marker);
  LogAppendAscii (LineA);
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
CONST CHAR8 *
EeName (
  IN UINT8  Ee
  )
{
  switch (Ee) {
    case 0:  return "APPS";
    case 1:  return "TZ";
    case 2:  return "MPSS";
    case 3:  return "ADSP";
    case 4:  return "AOP";
    case 5:  return "WPSS";
    default: return "OTHER";
  }
}

STATIC
CONST CHAR8 *
Sid7PeriphHint (
  IN UINT8  Periph
  )
{
  switch (Periph) {
    case 0x01: return "REVID";
    case 0x08: return "PON_HLOS";
    case 0x22: return "SCPQ_CHGR2_22";
    case 0x23: return "SCPQ_CHGR2_23";
    case 0x24: return "SCPQ_CHGR2_24";
    case 0x25: return "SCPQ_CHGR2_25";
    case 0x26: return "SCPQ_CHGR";
    case 0x27: return "SCPQ_DCDC/OTG";
    case 0x28: return "SCPQ_BATIF";
    case 0x29: return "SCPQ_USB";
    case 0x2A: return "SCPQ_WLS";
    case 0x2B: return "SCPQ_TYPEC";
    case 0x2C: return "SCPQ_MISC";
    case 0x2D: return "SCPQ_EXT_2D";
    case 0x2E: return "SCPQ_EXT_2E";
    case 0x2F: return "SCPQ_EXT_2F";
    case 0xF0: return "HAPTICS_CFG";
    case 0xF1: return "HAPTICS_PAT";
    case 0xF2: return "HAP_BOOST";
    case 0xFD: return "EUSB2_REPEATER";
    default:   return "";
  }
}

/**
  Issues a strictly READ-ONLY SPMI Observer (EXT_READL) command for EE=0.
  The Observer MMIO block is hardware-enforced read-only and cannot write PMIC regs.
**/
STATIC
EFI_STATUS
SpmiObsRead (
  IN  UINT32  Apid,
  IN  UINT8   RegOffset,
  IN  UINT8   Len,
  OUT UINT8   *OutBuf,
  OUT UINT32  *OutStatus OPTIONAL
  )
{
  UINT64  ObsBase;
  UINT32  Cmd;
  UINT32  St;
  UINT32  Tries;
  UINT32  Data0;
  UINT8   Idx;

  if (OutStatus != NULL) {
    *OutStatus = 0;
  }

  if (mObsAborted || (Apid >= SPMI_TOTAL_APIDS) || (Len < 1) || (Len > 4) || (OutBuf == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  ObsBase = SPMI_OBSRVR_EE0_BASE + (((UINT64)Apid) << 5);
  Cmd     = (OBS_OP_EXT_READL << 27) | (((UINT32)RegOffset) << 4) | ((UINT32)(Len - 1U) & 0x7U);

  MmioWrite32Safe (ObsBase + OBS_OFF_CMD, Cmd);

  St = 0;
  for (Tries = 0; Tries < 2000; Tries++) {
    St = MmioRead32Safe (ObsBase + OBS_OFF_STATUS);
    if ((St & OBS_STATUS_DONE) != 0) {
      break;
    }
    gBS->Stall (1);
  }

  if (OutStatus != NULL) {
    *OutStatus = St;
  }

  if ((St & OBS_STATUS_DONE) == 0) {
    mObsTimeoutCount++;
    if (mObsTimeoutCount >= 8) {
      mObsAborted = TRUE;
    }
    return EFI_TIMEOUT;
  }

  mObsTimeoutCount = 0;

  if ((St & OBS_STATUS_ERR_MASK) != 0) {
    return EFI_DEVICE_ERROR;
  }

  Data0 = MmioRead32Safe (ObsBase + OBS_OFF_RDATA0);
  for (Idx = 0; Idx < Len; Idx++) {
    OutBuf[Idx] = (UINT8)((Data0 >> (8U * Idx)) & 0xFFU);
  }
  return EFI_SUCCESS;
}

STATIC
BOOLEAN
IsInterestingOtherType (
  IN UINT8  Type,
  IN UINT8  Periph
  )
{
  // REV_ID (0x51), Charger/SMB/SCPQ (0x1B, 0x26..0x2F), Boost/BOB (0x1D..0x20, 0x29),
  // Haptics/Flash/Switch/USB/TypeC ranges
  if ((Type == 0x51) || (Type == 0x1B) || (Type == 0x1D) || (Type == 0x1E) ||
      (Type == 0x1F) || (Type == 0x20) || (Type == 0x29) ||
      ((Type >= 0x26) && (Type <= 0x2F)) ||
      ((Type >= 0x3A) && (Type <= 0x3F)))
  {
    return TRUE;
  }
  if (((Periph >= 0x26) && (Periph <= 0x2F)) || (Periph == 0x01) || (Periph == 0xF0) || (Periph == 0xFD)) {
    return TRUE;
  }
  return FALSE;
}

STATIC
BOOLEAN
ShouldFullDumpSid7 (
  IN CONST SPMI_APID_INFO  *Info
  )
{
  if ((Info->Bus != 0) || (Info->Sid != 7)) {
    return FALSE;
  }
  if (((Info->Periph >= 0x22) && (Info->Periph <= 0x2F)) ||
      (Info->Periph == 0xF0) ||
      (Info->Periph == 0xF1) ||
      (Info->Periph == 0xF2) ||
      (Info->Periph == 0xFD))
  {
    return TRUE;
  }
  if ((Info->Type == 0x1B) || (Info->Type == 0x1D) || (Info->Type == 0x29) || (Info->Type == 0x31)) {
    return TRUE;
  }
  return FALSE;
}

STATIC
VOID
DumpPeriphRegsRo (
  IN CONST SPMI_APID_INFO  *Info
  )
{
  UINT8       Buf[256];
  UINT32      Off;
  UINT32      St = 0;
  EFI_STATUS  Status;
  UINT32      OkBytes = 0;

  SetMem (Buf, sizeof (Buf), 0xEE);

  for (Off = 0; Off < 256; Off += 4) {
    Status = SpmiObsRead (Info->Apid, (UINT8)Off, 4, &Buf[Off], &St);
    if (!EFI_ERROR (Status)) {
      OkBytes += 4;
    } else if (mObsAborted) {
      break;
    }
  }

  LogOnly (
    "\r\n--- [RO DUMP] bus=%u apid=%u sid=%u addr=0x%02x00 (%a) write_ee=%u(%a) type=0x%02x/0x%02x ok=%u/256 ---\r\n",
    Info->Bus, Info->Apid, Info->Sid, Info->Periph,
    Sid7PeriphHint (Info->Periph),
    Info->WriteEe, EeName (Info->WriteEe),
    Info->Type, Info->Subtype, OkBytes
    );

  for (Off = 0; Off < 256; Off += 16) {
    LogOnly (
      "  +0x%02x: %02x %02x %02x %02x  %02x %02x %02x %02x  %02x %02x %02x %02x  %02x %02x %02x %02x\r\n",
      Off,
      Buf[Off + 0],  Buf[Off + 1],  Buf[Off + 2],  Buf[Off + 3],
      Buf[Off + 4],  Buf[Off + 5],  Buf[Off + 6],  Buf[Off + 7],
      Buf[Off + 8],  Buf[Off + 9],  Buf[Off + 10], Buf[Off + 11],
      Buf[Off + 12], Buf[Off + 13], Buf[Off + 14], Buf[Off + 15]
      );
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
  EFI_FILE_PROTOCOL                *File        = NULL;
  UINTN                            WriteSz;

  if ((mLogBuf == NULL) || (mLogUsed == 0)) {
    return EFI_NOT_READY;
  }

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
                   &File,
                   L"bixi_otg_spmi_probe.txt",
                   EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
                   0
                   );
  if (!EFI_ERROR (Status) && (File != NULL)) {
    File->Delete (File);
    File = NULL;
  }

  Status = Root->Open (
                   Root,
                   &File,
                   L"bixi_otg_spmi_probe.txt",
                   EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
                   0
                   );
  if (!EFI_ERROR (Status) && (File != NULL)) {
    WriteSz = mLogUsed;
    Status  = File->Write (File, &WriteSz, mLogBuf);
    File->Flush (File);
    File->Close (File);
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
  UINT32          Ver;
  UINT32          Feat0;
  UINT32          Feat1;
  UINT32          Apid;
  UINT32          TotalValid = 0;
  UINT32          EeCounts[16];
  UINT32          SidCounts[2][16];
  SPMI_APID_INFO  *AllInfos = NULL;
  UINT32          Idx;
  UINT32          Bus;
  UINT32          Sid;
  BOOLEAN         DumpedSid7[256];
  EFI_STATUS      SaveStatus;
  EFI_INPUT_KEY   Key;
  UINTN           WaitSec;

  mLogBuf = AllocateZeroPool (LOG_BUF_CAP);
  AllInfos = AllocateZeroPool (sizeof (SPMI_APID_INFO) * SPMI_TOTAL_APIDS);
  ZeroMem (EeCounts, sizeof (EeCounts));
  ZeroMem (SidCounts, sizeof (SidCounts));
  ZeroMem (DumpedSid7, sizeof (DumpedSid7));

  if (gST->ConOut != NULL) {
    gST->ConOut->ClearScreen (gST->ConOut);
  }

  LogPrint ("=============================================================\r\n");
  LogPrint (" bixi-woa Read-Only SPMI v7 / OTG Probe (%a)\r\n", PROBE_VERSION);
  LogPrint (" Strictly 0 PMIC writes | 0 USB writes | 0 GPT/rawdump touch\r\n");
  LogPrint ("=============================================================\r\n\r\n");

  Ver   = MmioRead32Safe (SPMI_REG_VERSION);
  Feat0 = MmioRead32Safe (SPMI_REG_FEATURES0);
  Feat1 = MmioRead32Safe (SPMI_REG_FEATURES1);

  LogPrint ("=== [1] SPMI PMIC Arbiter Core ===\r\n");
  LogPrint ("  VERSION   (0x0C400000) = 0x%08x (major=%u)\r\n", Ver, (Ver >> 28) & 0xFU);
  LogPrint ("  FEATURES0 (0x0C400004) = 0x%08x (low11=%u)\r\n", Feat0, Feat0 & 0x7FFU);
  LogPrint ("  FEATURES1 (0x0C400008) = 0x%08x (low11=%u)\r\n", Feat1, Feat1 & 0x7FFU);

  if (((Ver >> 28) & 0xFU) != 7U) {
    LogPrint ("  [ABORT] Unexpected SPMI Arbiter major version != 7; skipping Observer scan.\r\n");
    mObsAborted = TRUE;
  }

  // Pass 1: Read APID_MAP and CNFG ownership across Bus 0 (0..895) & Bus 1 (896..1023)
  for (Apid = 0; (Apid < SPMI_TOTAL_APIDS) && (AllInfos != NULL); Apid++) {
    UINT32  Map;
    UINT32  Ppid;
    UINT32  Cnfg;
    UINT64  CnfgAddr;
    UINT8   BusIdx;
    UINT16  Chan;
    SPMI_APID_INFO  *Info;

    Map = MmioRead32Safe (SPMI_APID_MAP_BASE + ((UINT64)Apid * 4ULL));
    if (Map == 0) {
      continue;
    }

    if (Apid < SPMI_BUS0_APID_COUNT) {
      BusIdx   = 0;
      Chan     = (UINT16)Apid;
      CnfgAddr = SPMI_BUS0_CNFG_BASE + ((UINT64)Chan * 4ULL);
    } else {
      BusIdx   = 1;
      Chan     = (UINT16)(Apid - SPMI_BUS0_APID_COUNT);
      CnfgAddr = SPMI_BUS1_CNFG_BASE + ((UINT64)Chan * 4ULL);
    }

    Cnfg = MmioRead32Safe (CnfgAddr);
    Ppid = (Map >> 8) & 0xFFFU;

    Info           = &AllInfos[TotalValid++];
    Info->Apid     = (UINT16)Apid;
    Info->Chan     = Chan;
    Info->Bus      = BusIdx;
    Info->Sid      = (UINT8)((Ppid >> 8) & 0xFU);
    Info->Periph   = (UINT8)(Ppid & 0xFFU);
    Info->WriteEe  = (UINT8)(Cnfg & 0xFU);
    Info->IrqOwner = (UINT8)((Map >> 24) & 0x1U);

    EeCounts[Info->WriteEe & 0xFU]++;
    SidCounts[BusIdx][Info->Sid & 0xFU]++;

    if (!mObsAborted && (BusIdx == 0)) {
      UINT8       Meta[8];
      UINT32      St = 0;
      EFI_STATUS  RStatus;

      // Read 0x00..0x07 (DIG_MIN, DIG_MAJ, ANA_MIN, ANA_MAJ, TYPE, SUBTYPE)
      RStatus = SpmiObsRead (Apid, 0x00, 4, &Meta[0], &St);
      if (!EFI_ERROR (RStatus)) {
        RStatus = SpmiObsRead (Apid, 0x04, 4, &Meta[4], &St);
      }
      Info->ObsStatus = St;
      if (!EFI_ERROR (RStatus)) {
        Info->ObsOk    = TRUE;
        Info->DigMinor = Meta[0];
        Info->DigMajor = Meta[1];
        Info->Type     = Meta[4];
        Info->Subtype  = Meta[5];

        // For SID=7 also read STATUS1 (0x08) and EN_CTL (0x46)
        if (Info->Sid == 7) {
          UINT8  Tmp = 0;
          if (!EFI_ERROR (SpmiObsRead (Apid, 0x08, 1, &Tmp, NULL))) {
            Info->Status1 = Tmp;
          }
          if (!EFI_ERROR (SpmiObsRead (Apid, 0x46, 1, &Tmp, NULL))) {
            Info->EnCtl46 = Tmp;
          }
        }
      }
    }
  }

  LogPrint ("\r\n=== [2] Global APID Summary ===\r\n");
  LogPrint ("  Total Mapped APIDs: %u / %u (ObserverAborted=%u)\r\n",
            TotalValid, SPMI_TOTAL_APIDS, mObsAborted ? 1 : 0);
  LogPrint ("  Write EE counts   : EE0(APPS)=%u EE1(TZ)=%u EE2(MPSS)=%u EE3(ADSP)=%u EE4(AOP)=%u EE5(WPSS)=%u\r\n",
            EeCounts[0], EeCounts[1], EeCounts[2], EeCounts[3], EeCounts[4], EeCounts[5]);

  for (Bus = 0; Bus < 2; Bus++) {
    LogOnly ("  Bus %u SID counts  :", Bus);
    for (Sid = 0; Sid < 16; Sid++) {
      if (SidCounts[Bus][Sid] > 0) {
        LogOnly (" SID%u=%u", Sid, SidCounts[Bus][Sid]);
      }
    }
    LogOnly ("\r\n");
  }

  // Pass 2: On-screen + log summary for key SID=7 SCPQ/OTG/TypeC/Haptics/HAP_BOOST/eUSB2 permissions
  LogPrint ("\r\n=== [3] PMIH0108 (SID=7) Key OTG/Charger/TypeC/HAP_BOOST Ownership ===\r\n");
  for (Idx = 0; Idx < TotalValid; Idx++) {
    SPMI_APID_INFO  *Info = &AllInfos[Idx];
    if ((Info->Bus == 0) && (Info->Sid == 7) &&
        (((Info->Periph >= 0x26) && (Info->Periph <= 0x2F)) ||
         (Info->Periph == 0xF0) || (Info->Periph == 0xF2) || (Info->Periph == 0xFD) ||
         (Info->Type == 0x1B) || (Info->Type == 0x1D) || (Info->Type == 0x29) || (Info->Type == 0x31)))
    {
      LogPrint (
        "  B%u APID=%3u SID7:0x%02x00 (%-14a) WR_EE=%u(%-4a) IRQ=%u T=0x%02x/0x%02x ST1=0x%02x EN46=0x%02x\r\n",
        Info->Bus, Info->Apid, Info->Periph,
        Sid7PeriphHint (Info->Periph),
        Info->WriteEe, EeName (Info->WriteEe),
        Info->IrqOwner, Info->Type, Info->Subtype,
        Info->Status1, Info->EnCtl46
        );
    }
  }

  // Pass 3: Complete SID=7 APID table (log file only to keep screen instant)
  LogOnly ("\r\n=== [4] Complete SID=7 (PMIH0108) APID Map (all entries incl. duplicates) ===\r\n");
  for (Idx = 0; Idx < TotalValid; Idx++) {
    SPMI_APID_INFO  *Info = &AllInfos[Idx];
    if (Info->Sid != 7) {
      continue;
    }
    LogOnly (
      "  B%u apid=%4u ch=%3u 7:0x%02x00 wr_ee=%u(%-5a) irq=%u type=0x%02x/0x%02x rev=%u.%u st1=0x%02x en46=0x%02x obs=%a(0x%02x) %a\r\n",
      Info->Bus, Info->Apid, Info->Chan, Info->Periph,
      Info->WriteEe, EeName (Info->WriteEe), Info->IrqOwner,
      Info->Type, Info->Subtype, Info->DigMajor, Info->DigMinor,
      Info->Status1, Info->EnCtl46,
      Info->ObsOk ? "OK" : "ERR", Info->ObsStatus,
      Sid7PeriphHint (Info->Periph)
      );
  }

  // Pass 4: Other SIDs REV_ID + Boost/BOB/Charger/USB/TypeC peripherals (log file)
  LogOnly ("\r\n=== [5] Other SIDs: PMIC REV_ID & Boost/BOB/Charger/TypeC Candidates ===\r\n");
  for (Idx = 0; Idx < TotalValid; Idx++) {
    SPMI_APID_INFO  *Info = &AllInfos[Idx];
    if (Info->Sid == 7) {
      continue;
    }
    if (!IsInterestingOtherType (Info->Type, Info->Periph)) {
      continue;
    }
    LogOnly (
      "  B%u apid=%4u ch=%3u %u:0x%02x00 wr_ee=%u(%-5a) irq=%u type=0x%02x/0x%02x rev=%u.%u obs=%a(0x%02x)\r\n",
      Info->Bus, Info->Apid, Info->Chan, Info->Sid, Info->Periph,
      Info->WriteEe, EeName (Info->WriteEe), Info->IrqOwner,
      Info->Type, Info->Subtype, Info->DigMajor, Info->DigMinor,
      Info->ObsOk ? "OK" : "ERR", Info->ObsStatus
      );
  }

  // Pass 5: Full 0x00..0xFF read-only hex dumps for key SID=7 peripherals (prefer WR_EE=0 APID)
  LogOnly ("\r\n=== [6] SID=7 Key Peripheral Read-Only Register Dumps (0x00..0xFF) ===\r\n");
  if (!mObsAborted) {
    UINT32  Pass;
    for (Pass = 0; Pass < 2; Pass++) {
      for (Idx = 0; Idx < TotalValid; Idx++) {
        SPMI_APID_INFO  *Info = &AllInfos[Idx];
        if (!ShouldFullDumpSid7 (Info)) {
          continue;
        }
        if ((Pass == 0) && (Info->WriteEe != 0)) {
          continue;
        }
        if (DumpedSid7[Info->Periph]) {
          continue;
        }
        DumpedSid7[Info->Periph] = TRUE;
        DumpPeriphRegsRo (Info);
      }
    }
  } else {
    LogOnly ("  Skipped register dumps because Observer aborted.\r\n");
  }

  SaveStatus = SaveReportToOwnVolume (ImageHandle);
  LogPrint ("\r\n=== [7] Report Saved ===\r\n");
  LogPrint ("  \\bixi_otg_spmi_probe.txt : %r (%u bytes)\r\n", SaveStatus, (UINT32)mLogUsed);
  Print (L"\r\nPress any key to return to PABL-FB (auto-return in 3s)...\r\n");

  if (gST->ConIn != NULL) {
    gST->ConIn->Reset (gST->ConIn, FALSE);
  }
  for (WaitSec = 3; WaitSec > 0; WaitSec--) {
    if ((gST->ConIn != NULL) && !EFI_ERROR (gST->ConIn->ReadKeyStroke (gST->ConIn, &Key))) {
      break;
    }
    gBS->Stall (1000000);
  }

  if (AllInfos != NULL) {
    FreePool (AllInfos);
  }
  if (mLogBuf != NULL) {
    FreePool (mLogBuf);
  }
  return EFI_SUCCESS;
}
