/*
 * BixiModem.c — Xiaomi MIX Flip 2 (bixi / SM8750-AB) Snapdragon X80 5G Modem Driver Entry
 *
 * Stage 4A: Standalone WDM kernel service bringing up SM8750 MPSS via RPMh/AOSS + TrustZone
 * SCM PAS + SMEM/SMP2P + IPCC/GLINK-SMEM + QRTR v1 + Read-Only RAM RMTFS + MEMSHARE +
 * SERVREG + TFTP/RFS + QTEELS Hold + QMI DMS/UIM/NAS Dual-SIM 5G-A/LTE.
 *
 * Safety:
 *   - StartTries boot-loop guard (auto-bypass if >= 2; cleared once steady).
 *   - Physical UFS EFS partitions are NEVER touched.
 *   - Clean PAS_SHUTDOWN + HYP_UNASSIGN on DriverUnload / IRP_MJ_SHUTDOWN.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "bixi_modem.h"
#include <stdarg.h>

BIXI_MODEM_STATE gModem;

static HANDLE      gParamsKey = NULL;
static PDEVICE_OBJECT gDevObj = NULL;
static PKTHREAD    gWorkerThread = NULL;
static BM_LOCK     gLogLock;
static BOOLEAN     gLogLockInit = FALSE;
static ULONG       gLogLines = 0;
static BOOLEAN     gDsm1Assigned = FALSE;
static BOOLEAN     gDsm2Assigned = FALSE;
static BOOLEAN     gDtbAuthed = FALSE;
static BOOLEAN     gFwAuthed = FALSE;
static BOOLEAN     gAossOn = FALSE;

/* Relocation anchor so .reloc is never empty */
PVOID NxRelocAnchor = (PVOID)&gModem;

/* ---- Sleep, Registry, File I/O, and Persistent File Logger ---- */
VOID
BmSleepMs(ULONG Ms)
{
    LARGE_INTEGER d;
    d.QuadPart = -(LONGLONG)Ms * 10000LL;
    (VOID)KeDelayExecutionThread(KernelMode, FALSE, &d);
}

static VOID
OpenParamsKey(PUNICODE_STRING RegistryPath)
{
    WCHAR buf[256];
    UNICODE_STRING path;
    OBJECT_ATTRIBUTES oa;

    RtlStringCchPrintfW(buf, RTL_NUMBER_OF(buf), L"%wZ\\Parameters", RegistryPath);
    RtlInitUnicodeString(&path, buf);
    InitializeObjectAttributes(&oa, &path, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    (VOID)ZwCreateKey(&gParamsKey, KEY_ALL_ACCESS, &oa, 0, NULL, REG_OPTION_NON_VOLATILE, NULL);
}

ULONG
BmRegGetDword(PCWSTR Name, ULONG DefaultValue)
{
    UNICODE_STRING n;
    UCHAR buf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + 16];
    ULONG resLen = 0;
    NTSTATUS st;

    if (!gParamsKey) return DefaultValue;
    RtlInitUnicodeString(&n, Name);
    st = ZwQueryValueKey(gParamsKey, &n, KeyValuePartialInformation, buf, sizeof(buf), &resLen);
    if (NT_SUCCESS(st)) {
        PKEY_VALUE_PARTIAL_INFORMATION info = (PKEY_VALUE_PARTIAL_INFORMATION)buf;
        if (info->Type == REG_DWORD && info->DataLength == sizeof(ULONG)) {
            ULONG v = 0;
            RtlCopyMemory(&v, info->Data, sizeof(ULONG));
            return v;
        }
    }
    return DefaultValue;
}

VOID
BmRegSetDword(PCWSTR Name, ULONG Value)
{
    UNICODE_STRING n;
    if (!gParamsKey) return;
    RtlInitUnicodeString(&n, Name);
    (VOID)ZwSetValueKey(gParamsKey, &n, 0, REG_DWORD, &Value, sizeof(Value));
}

VOID
BmRegSetSz(PCWSTR Name, const CHAR *Value)
{
    WCHAR wbuf[256];
    UNICODE_STRING n;
    ULONG i = 0;
    if (!gParamsKey || !Value) return;
    while (Value[i] && i + 1 < RTL_NUMBER_OF(wbuf)) {
        wbuf[i] = (WCHAR)(UCHAR)Value[i];
        i++;
    }
    wbuf[i] = L'\0';
    RtlInitUnicodeString(&n, Name);
    (VOID)ZwSetValueKey(gParamsKey, &n, 0, REG_SZ, wbuf, (i + 1) * sizeof(WCHAR));
}

static VOID
EnsureLogDir(VOID)
{
    UNICODE_STRING dir;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE h = NULL;
    RtlInitUnicodeString(&dir, L"\\??\\C:\\BixiLogs");
    InitializeObjectAttributes(&oa, &dir, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (NT_SUCCESS(ZwCreateFile(&h, FILE_LIST_DIRECTORY | SYNCHRONIZE, &oa, &iosb, NULL,
                                FILE_ATTRIBUTE_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                FILE_OPEN_IF, FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0))) {
        ZwClose(h);
    }
}

VOID
BmLog(const CHAR *Fmt, ...)
{
    CHAR line[384];
    CHAR out[416];
    va_list ap;
    LARGE_INTEGER cnt, freq;
    ULONG ms = 0;
    SIZE_T len = 0;

    if (KeGetCurrentIrql() > PASSIVE_LEVEL) return;

    va_start(ap, Fmt);
    (VOID)RtlStringCchVPrintfA(line, sizeof(line), Fmt, ap);
    va_end(ap);

    cnt = KeQueryPerformanceCounter(&freq);
    if (freq.QuadPart > 0) ms = (ULONG)((cnt.QuadPart * 1000ULL) / (ULONGLONG)freq.QuadPart);
    (VOID)RtlStringCchPrintfA(out, sizeof(out), "[%06u.%03u] %hs\r\n", ms / 1000u, ms % 1000u, line);
    (VOID)RtlStringCchLengthA(out, sizeof(out), &len);

    if (gLogLockInit) BmLockAcquire(&gLogLock);
    {
        UNICODE_STRING path;
        OBJECT_ATTRIBUTES oa;
        IO_STATUS_BLOCK iosb;
        LARGE_INTEGER eofOff;
        HANDLE h = NULL;
        ULONG opts = FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT;

        gLogLines++;
        /* Use synchronous write-through only during early hardware/PAS bring-up (Stages 1..8) */
        if (gModem.Stage < 9u && gLogLines <= 48u) {
            opts |= FILE_WRITE_THROUGH;
            BmRegSetDword(L"LogCount", gLogLines);
            BmRegSetSz(L"LastLog", line);
        }
        eofOff.LowPart  = FILE_WRITE_TO_END_OF_FILE;
        eofOff.HighPart = -1;

        RtlInitUnicodeString(&path, BIXI_LOG_PATH);
        InitializeObjectAttributes(&oa, &path, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
        if (NT_SUCCESS(ZwCreateFile(&h,
                                    (gLogLines == 1u ? FILE_GENERIC_WRITE : FILE_APPEND_DATA) | SYNCHRONIZE,
                                    &oa, &iosb, NULL,
                                    FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                    (gLogLines == 1u) ? FILE_OVERWRITE_IF : FILE_OPEN_IF,
                                    opts, NULL, 0))) {
            (VOID)ZwWriteFile(h, NULL, NULL, NULL, &iosb, out, (ULONG)len,
                              (gLogLines == 1u) ? NULL : &eofOff, NULL);
            ZwClose(h);
        }
    }
    if (gLogLockInit) BmLockRelease(&gLogLock);
}

BOOLEAN
BmFileExists(PCWSTR FullPath)
{
    UNICODE_STRING path;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE h = NULL;
    RtlInitUnicodeString(&path, FullPath);
    InitializeObjectAttributes(&oa, &path, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (NT_SUCCESS(ZwCreateFile(&h, FILE_READ_ATTRIBUTES | SYNCHRONIZE, &oa, &iosb, NULL,
                                FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ,
                                FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0))) {
        ZwClose(h);
        return TRUE;
    }
    return FALSE;
}

NTSTATUS
BmReadFileAlloc(PCWSTR FullPath, PUCHAR *BufOut, ULONG *SizeOut, ULONG MaxBytes)
{
    UNICODE_STRING path;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    FILE_STANDARD_INFORMATION fsi;
    HANDLE h = NULL;
    PUCHAR buf;
    NTSTATUS st;

    *BufOut = NULL;
    *SizeOut = 0;
    RtlInitUnicodeString(&path, FullPath);
    InitializeObjectAttributes(&oa, &path, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    st = ZwCreateFile(&h, FILE_READ_DATA | SYNCHRONIZE, &oa, &iosb, NULL,
                      FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ,
                      FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
    if (!NT_SUCCESS(st)) return st;

    st = ZwQueryInformationFile(h, &iosb, &fsi, sizeof(fsi), FileStandardInformation);
    if (!NT_SUCCESS(st) || fsi.EndOfFile.QuadPart <= 0 || (ULONGLONG)fsi.EndOfFile.QuadPart > MaxBytes) {
        ZwClose(h);
        return STATUS_INVALID_BUFFER_SIZE;
    }

    ULONG sz = (ULONG)fsi.EndOfFile.QuadPart;
    buf = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, sz, BIXI_MODEM_TAG);
    if (!buf) {
        ZwClose(h);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    LARGE_INTEGER off;
    off.QuadPart = 0;
    st = ZwReadFile(h, NULL, NULL, NULL, &iosb, buf, sz, &off, NULL);
    ZwClose(h);
    if (!NT_SUCCESS(st) || iosb.Information != sz) {
        ExFreePoolWithTag(buf, BIXI_MODEM_TAG);
        return NT_SUCCESS(st) ? STATUS_END_OF_FILE : st;
    }
    *BufOut  = buf;
    *SizeOut = sz;
    return STATUS_SUCCESS;
}

NTSTATUS
BmReadFileRange(PCWSTR FullPath, ULONGLONG Offset, PVOID Dst, ULONG Len, ULONG *BytesReadOut)
{
    UNICODE_STRING path;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE h = NULL;
    LARGE_INTEGER off;
    NTSTATUS st;

    if (BytesReadOut) *BytesReadOut = 0;
    RtlInitUnicodeString(&path, FullPath);
    InitializeObjectAttributes(&oa, &path, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    st = ZwCreateFile(&h, FILE_READ_DATA | SYNCHRONIZE, &oa, &iosb, NULL,
                      FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ,
                      FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
    if (!NT_SUCCESS(st)) return st;

    off.QuadPart = (LONGLONG)Offset;
    st = ZwReadFile(h, NULL, NULL, NULL, &iosb, Dst, Len, &off, NULL);
    ZwClose(h);
    if (NT_SUCCESS(st) && BytesReadOut) *BytesReadOut = (ULONG)iosb.Information;
    return st;
}

VOID
BmPublishStatus(VOID)
{
    CHAR summary[240];
    BmRegSetDword(L"Stage",         gModem.Stage);
    BmRegSetDword(L"Ready",         (ULONG)gModem.Ready);
    BmRegSetDword(L"Handover",      (ULONG)gModem.Handover);
    BmRegSetDword(L"Fatal",         (ULONG)gModem.Fatal);
    BmRegSetDword(L"GlinkOpen",     (ULONG)gModem.GlinkOpen);
    BmRegSetDword(L"QrtrHello",     (ULONG)gModem.QrtrHello);
    BmRegSetDword(L"QrtrServices",  gModem.QrtrServices);
    BmRegSetDword(L"ProxyMask",     gModem.ProxyMask);
    BmRegSetDword(L"AossOk",        gModem.AossOk);
    BmRegSetDword(L"DtbRc",         (ULONG)gModem.DtbRc);
    BmRegSetDword(L"FwRc",          (ULONG)gModem.FwRc);
    BmRegSetDword(L"ReadyMs",       gModem.ReadyMs);
    BmRegSetDword(L"RmtfsReads",    gModem.RmtfsReads);
    BmRegSetDword(L"RmtfsWrites",   gModem.RmtfsWrites);
    BmRegSetDword(L"TftpReqs",      gModem.TftpReqs);
    BmRegSetDword(L"MemshareAllocs",gModem.MemshareAllocs);
    BmRegSetDword(L"QteelsReqs",    gModem.QteelsReqs);
    BmRegSetDword(L"DmsMode",       gModem.DmsMode);
    BmRegSetDword(L"Sim0Card",      gModem.Sim[0].CardState);
    BmRegSetDword(L"Sim0Reg",       gModem.Sim[0].RegState);
    BmRegSetDword(L"Sim0Rat",       gModem.Sim[0].Rat);
    BmRegSetDword(L"Sim0Bars",      gModem.Sim[0].Bars);
    BmRegSetDword(L"Sim1Card",      gModem.Sim[1].CardState);
    BmRegSetDword(L"Sim1Reg",       gModem.Sim[1].RegState);
    BmRegSetDword(L"Sim1Rat",       gModem.Sim[1].Rat);
    BmRegSetDword(L"Sim1Bars",      gModem.Sim[1].Bars);

    RtlStringCchPrintfA(summary, sizeof(summary),
        "stage=%u rdy=%d glink=%d qrtr=%d svc=%u dms=%u sim0=%u/%u/%u(%hs) sim1=%u/%u/%u(%hs)",
        gModem.Stage, gModem.Ready, gModem.GlinkOpen, gModem.QrtrHello, gModem.QrtrServices,
        gModem.DmsMode,
        gModem.Sim[0].CardState, gModem.Sim[0].RegState, gModem.Sim[0].Rat, gModem.Sim[0].Operator,
        gModem.Sim[1].CardState, gModem.Sim[1].RegState, gModem.Sim[1].Rat, gModem.Sim[1].Operator);
    BmRegSetSz(L"Summary", summary);
    if (gModem.CrashReason[0]) BmRegSetSz(L"CrashReason", gModem.CrashReason);
    if (gParamsKey) (VOID)ZwFlushKey(gParamsKey);
}

/* ---- Clean MPSS Quiesce / Shutdown ---- */
static VOID
ModemShutdownHardware(VOID)
{
    ULONGLONG res1 = 0;

    if (gFwAuthed) {
        BmSmp2pSetStop();
        BmSleepMs(100);
        LONG rc = BmTzPasShutdown(BIXI_MPSS_FW_PAS_ID, &res1);
        BmLog("SHUTDOWN: PAS_SHUTDOWN(modem, 4) -> rc=%d res1=0x%llx", rc, res1);
        gFwAuthed = FALSE;
    }
    if (gDtbAuthed) {
        LONG rc = BmTzPasShutdown(BIXI_MPSS_DTB_PAS_ID, &res1);
        BmLog("SHUTDOWN: PAS_SHUTDOWN(modem_dtb, 38) -> rc=%d res1=0x%llx", rc, res1);
        gDtbAuthed = FALSE;
    }
    if (gDsm2Assigned) {
        (VOID)BmTzUnassignMem(BIXI_MPSS_DSM2_PHYS, BIXI_MPSS_DSM2_SIZE, BIXI_VMID_MSS_MSA, FALSE, &res1);
        gDsm2Assigned = FALSE;
    }
    if (gDsm1Assigned) {
        (VOID)BmTzUnassignMem(BIXI_MPSS_DSM1_PHYS, BIXI_MPSS_DSM1_SIZE, BIXI_VMID_MSS_MSA, FALSE, &res1);
        gDsm1Assigned = FALSE;
    }
    BmServicesCleanup();
    if (gAossOn) {
        (VOID)BmAossSendMsg("{class: image, res: load_state, name: modem, val: off}");
        gAossOn = FALSE;
    }
    BmRpmhDropMpssProxyVotes();
    BmSmemGlinkUnmap();
    BmTzRpmhCleanup();
}

/* ---- Main Bring-Up & Runtime Worker Thread ---- */
static VOID
ModemWorker(PVOID Ctx)
{
    ULONGLONG res1 = 0;
    LONG rc;
    ULONG prevSmp2p = 0;
    ULONG tick = 0;

    UNREFERENCED_PARAMETER(Ctx);

    /* Let early boot settle briefly before touching TZ/RPMh */
    for (ULONG i = 0; i < 8 && !gModem.Stopping; i++) BmSleepMs(100);
    if (gModem.Stopping) goto out;

    EnsureLogDir();
    BmLog("================================================================");
    BmLog("BixiModem Stage 4A v0.6.5 starting (SM8750-AB Snapdragon X80 5G)");
    BmLog("Safety: UFS EFS partitions strictly READ-ONLY via RAM shadow");

    gModem.Stage = 1;
    for (ULONG w = 0; w < 75 && !gModem.Stopping; w++) {
        if (!BmFileExists(L"\\??\\C:\\Windows\\Temp\\bixi_modem_fw.tar") &&
            !BmFileExists(L"\\??\\C:\\Windows\\Temp\\bixi_modem_extra.tar") &&
            BmFileExists(BIXI_FW_ROOT L"\\modem.mdt") &&
            BmFileExists(BIXI_FW_ROOT L"\\modem_dtb.mdt")) {
            break;
        }
        BmSleepMs(200);
    }
    if (!BmFileExists(BIXI_FW_ROOT L"\\modem.mdt") || !BmFileExists(BIXI_FW_ROOT L"\\modem_dtb.mdt")) {
        BmLog("ERROR: modem.mdt or modem_dtb.mdt missing in C:\\BixiFw\\modem\\");
        BmPublishStatus();
        goto out;
    }

    BmTzRpmhInit();
    gModem.Stage = 2;
    if (!BmSmemGlinkMap()) {
        BmLog("ERROR: SMEM/IPCC map failed");
        BmPublishStatus();
        goto out;
    }

    BmQrtrInit();
    if (!BmServicesStart()) {
        BmLog("ERROR: failed to register local QRTR services");
        BmPublishStatus();
        goto out;
    }
    BmQmiClientsStart();

    /* Step 3: AOSS load_state=on + RPMh proxy rails */
    gModem.Stage = 3;
    gModem.AossOk = BmAossSendMsg("{class: image, res: load_state, name: modem, val: on}") ? 1u : 0u;
    gAossOn = (gModem.AossOk != 0);
    gModem.ProxyMask = BmRpmhTakeMpssProxyVotes();
    BmLog("RAILS: aoss=%u proxy_mask=0x%x (cx=%u mss=%u ce0=%u sh0=%u mc0=%u)",
          gModem.AossOk, gModem.ProxyMask,
          (gModem.ProxyMask >> 0) & 1u, (gModem.ProxyMask >> 1) & 1u,
          (gModem.ProxyMask >> 2) & 1u, (gModem.ProxyMask >> 3) & 1u,
          (gModem.ProxyMask >> 4) & 1u);

    {
        ULONGLONG supDtb = 0, supFw = 0;
        LONG rcD = BmTzPasIsSupported(BIXI_MPSS_DTB_PAS_ID, &supDtb);
        LONG rcF = BmTzPasIsSupported(BIXI_MPSS_FW_PAS_ID,  &supFw);
        BmLog("PAS_IS_SUPPORTED: dtb(38)=(%d,0x%llx) fw(4)=(%d,0x%llx)", rcD, supDtb, rcF, supFw);
    }

    /* Step 4: Pre-boot SMP2P + GLINK-SMEM ring init */
    gModem.Stage = 4;
    BmSmp2pInitOurs();
    BmGlinkInitPreboot();

    /* Step 5: Assign DSM1 + DSM2 exclusively to MSS_MSA (VMID 15) */
    gModem.Stage = 5;
    res1 = 0;
    gModem.Dsm1Rc = BmTzAssignMem(BIXI_MPSS_DSM1_PHYS, BIXI_MPSS_DSM1_SIZE, BIXI_VMID_MSS_MSA, FALSE, &res1);
    if (gModem.Dsm1Rc == 0 && res1 == 0) gDsm1Assigned = TRUE;
    BmLog("HYP_ASSIGN(excl) DSM1(0x%llx, 0x%llx) -> rc=%d res1=0x%llx",
          BIXI_MPSS_DSM1_PHYS, BIXI_MPSS_DSM1_SIZE, gModem.Dsm1Rc, res1);

    res1 = 0;
    gModem.Dsm2Rc = BmTzAssignMem(BIXI_MPSS_DSM2_PHYS, BIXI_MPSS_DSM2_SIZE, BIXI_VMID_MSS_MSA, FALSE, &res1);
    if (gModem.Dsm2Rc == 0 && res1 == 0) gDsm2Assigned = TRUE;
    BmLog("HYP_ASSIGN(excl) DSM2(0x%llx, 0x%llx) -> rc=%d res1=0x%llx",
          BIXI_MPSS_DSM2_PHYS, BIXI_MPSS_DSM2_SIZE, gModem.Dsm2Rc, res1);

    if (!gDsm1Assigned || !gDsm2Assigned) {
        BmLog("ERROR: DSM1/DSM2 assign failed; aborting PAS boot safely");
        BmPublishStatus();
        goto cleanup;
    }

    /* Step 6: Stage + Auth modem_dtb.mdt (PAS 38, 0x9B000000, 512 KiB) */
    gModem.Stage = 6;
    if (!BmLoadMdtImage("modem_dtb", BIXI_MPSS_DTB_PAS_ID, BIXI_MPSS_DTB_PHYS, BIXI_MPSS_DTB_SIZE, TRUE)) {
        BmLog("ERROR: staging modem_dtb failed");
        BmPublishStatus();
        goto cleanup;
    }
    res1 = 0;
    rc = BmTzPasAuthReset(BIXI_MPSS_DTB_PAS_ID, &res1);
    gModem.DtbRc = (rc != 0) ? rc : (LONG)res1;
    BmLog("PAS_AUTH_AND_RESET(modem_dtb, 38) -> rc=%d res1=0x%llx", rc, res1);
    if (rc != 0 || res1 != 0) {
        BmPublishStatus();
        goto cleanup;
    }
    gDtbAuthed = TRUE;

    /* Step 7: Stage + Auth modem.mdt (PAS 4, 0x8BA00000, 246 MiB full setup) */
    gModem.Stage = 7;
    if (!BmLoadMdtImage("modem", BIXI_MPSS_FW_PAS_ID, BIXI_MPSS_FW_PHYS, BIXI_MPSS_FW_SIZE, TRUE)) {
        BmLog("ERROR: staging modem failed");
        BmPublishStatus();
        goto cleanup;
    }
    res1 = 0;
    rc = BmTzPasAuthReset(BIXI_MPSS_FW_PAS_ID, &res1);
    gModem.FwRc = (rc != 0) ? rc : (LONG)res1;
    BmLog("PAS_AUTH_AND_RESET(modem, 4) -> rc=%d res1=0x%llx", rc, res1);
    if (rc != 0 || res1 != 0) {
        BmPublishStatus();
        goto cleanup;
    }
    gFwAuthed = TRUE;
    BmPublishStatus();

    /* Step 8: Wait for SMP2P slave-kernel READY (up to 10s), polling GLINK/QRTR concurrently */
    gModem.Stage = 8;
    for (ULONG ms = 0; ms < 10000u && !gModem.Stopping; ms += 20u) {
        ULONG val = 0, flags = 0;
        if (BmSmp2pReadSlave(&val, &flags)) {
            ULONG rose = val & ~prevSmp2p;
            if (val != prevSmp2p) {
                BmLog("SMP2P slave-kernel val=0x%x flags=0x%x at %u ms", val, flags, ms);
                prevSmp2p = val;
            }
            if (rose & SMP2P_MPSS_FATAL) {
                InterlockedExchange(&gModem.Fatal, 1);
                BmReadCrashReason(gModem.CrashReason, sizeof(gModem.CrashReason));
                BmLog("FATAL: MPSS crashed! SMEM 421: %hs", gModem.CrashReason);
                BmPublishStatus();
                break;
            }
            if ((val & SMP2P_MPSS_READY) && !(val & SMP2P_MPSS_FATAL)) {
                if (!gModem.Ready) {
                    InterlockedExchange(&gModem.Ready, 1);
                    gModem.ReadyMs = ms;
                    BmLog("SUCCESS: MPSS SMP2P READY in %u ms!", ms);
                }
            }
            if ((val & SMP2P_MPSS_HANDOVER) && !gModem.Handover) {
                InterlockedExchange(&gModem.Handover, 1);
                BmRpmhDropMpssProxyVotes();
                BmLog("MPSS HANDOVER received at %u ms -> dropped APPS proxy votes", ms);
            }
        }
        BmGlinkPollRx();
        BmQrtrSendHelloIfNeeded();
        (VOID)BmQrtrFlushResumes();
        BmServicesPoll();
        if (gModem.Ready && gModem.GlinkOpen) break;
        BmSleepMs(20);
    }

    if (!gModem.Ready) {
        BmLog("WARN: MPSS SMP2P READY not seen in 10s; continuing runtime poll");
        BmReadCrashReason(gModem.CrashReason, sizeof(gModem.CrashReason));
        if (gModem.CrashReason[0]) BmLog("SMEM 421: %hs", gModem.CrashReason);
    }

    /* Reached runtime without crashing Windows -> clear StartTries guard! */
    BmRegSetDword(L"StartTries", 0u);
    gModem.Stage = 9;
    BmPublishStatus();

    /* Step 9: Continuous runtime GLINK/QRTR/Services/QMI poll loop (1ms during TFTP, 10ms steady) */
    while (!gModem.Stopping) {
        BmGlinkPollRx();
        BmQrtrSendHelloIfNeeded();
        (VOID)BmQrtrFlushResumes();
        BmServicesPoll();
        BmQmiClientsPoll(tick);

        if ((tick % 50u) == 0) {
            ULONG val = 0, flags = 0;
            if (BmSmp2pReadSlave(&val, &flags) && val != prevSmp2p) {
                BmLog("SMP2P runtime val=0x%x flags=0x%x tick=%u", val, flags, tick);
                if ((val & SMP2P_MPSS_FATAL) && !(prevSmp2p & SMP2P_MPSS_FATAL)) {
                    InterlockedExchange(&gModem.Fatal, 1);
                    BmReadCrashReason(gModem.CrashReason, sizeof(gModem.CrashReason));
                    BmLog("FATAL runtime: SMEM 421: %hs", gModem.CrashReason);
                    BmGlinkLogDiag(tick);
                    BmPublishStatus();
                }
                if ((val & SMP2P_MPSS_HANDOVER) && !gModem.Handover) {
                    InterlockedExchange(&gModem.Handover, 1);
                    BmRpmhDropMpssProxyVotes();
                    BmLog("MPSS HANDOVER received at tick=%u", tick);
                }
                prevSmp2p = val;
            }
        }
        if (tick == 500u && !gModem.GlinkOpen) BmGlinkLogDiag(tick);

        tick++;
        BmSleepMs(BmServicesHasPendingTftp() ? 1u : 10u);
    }

cleanup:
    ModemShutdownHardware();
out:
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* ---- WDM Boilerplate (Dispatch, Shutdown, Unload, DriverEntry) ---- */
static NTSTATUS
DispatchOk(PDEVICE_OBJECT Dev, PIRP Irp)
{
    UNREFERENCED_PARAMETER(Dev);
    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS
DispatchShutdown(PDEVICE_OBJECT Dev, PIRP Irp)
{
    LARGE_INTEGER to;
    UNREFERENCED_PARAMETER(Dev);
    InterlockedExchange(&gModem.Stopping, 1);
    if (gWorkerThread) {
        to.QuadPart = -30000000LL; /* 3s bounded wait — never hang Windows shutdown */
        (VOID)KeWaitForSingleObject(gWorkerThread, Executive, KernelMode, FALSE, &to);
        ObDereferenceObject(gWorkerThread);
        gWorkerThread = NULL;
    }
    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static VOID
DriverUnload(PDRIVER_OBJECT Driver)
{
    UNICODE_STRING sym;
    LARGE_INTEGER to;
    InterlockedExchange(&gModem.Stopping, 1);
    if (gWorkerThread) {
        to.QuadPart = -30000000LL;
        (VOID)KeWaitForSingleObject(gWorkerThread, Executive, KernelMode, FALSE, &to);
        ObDereferenceObject(gWorkerThread);
        gWorkerThread = NULL;
    }
    if (gDevObj) {
        IoUnregisterShutdownNotification(gDevObj);
        RtlInitUnicodeString(&sym, L"\\DosDevices\\BixiModem");
        (VOID)IoDeleteSymbolicLink(&sym);
        IoDeleteDevice(gDevObj);
        gDevObj = NULL;
    }
    if (gParamsKey) {
        ZwClose(gParamsKey);
        gParamsKey = NULL;
    }
    UNREFERENCED_PARAMETER(Driver);
}

NTSTATUS
DriverEntry(PDRIVER_OBJECT Driver, PUNICODE_STRING RegistryPath)
{
    UNICODE_STRING devName, symName;
    HANDLE th = NULL;
    NTSTATUS st;
    ULONG tries, enabled;

    RtlZeroMemory(&gModem, sizeof(gModem));
    BmLockInit(&gLogLock);
    gLogLockInit = TRUE;

    OpenParamsKey(RegistryPath);

    Driver->DriverUnload = DriverUnload;
    Driver->MajorFunction[IRP_MJ_CREATE]   = DispatchOk;
    Driver->MajorFunction[IRP_MJ_CLOSE]    = DispatchOk;
    Driver->MajorFunction[IRP_MJ_SHUTDOWN] = DispatchShutdown;

    RtlInitUnicodeString(&devName, L"\\Device\\BixiModem");
    RtlInitUnicodeString(&symName, L"\\DosDevices\\BixiModem");
    st = IoCreateDevice(Driver, 0, &devName, FILE_DEVICE_UNKNOWN, 0, FALSE, &gDevObj);
    if (!NT_SUCCESS(st)) return st;
    (VOID)IoCreateSymbolicLink(&symName, &devName);
    (VOID)IoRegisterShutdownNotification(gDevObj);

    enabled = BmRegGetDword(L"Enabled", 1u);
    tries   = BmRegGetDword(L"StartTries", 0u);
    if (enabled == 0u || tries >= 2u) {
        BmRegSetDword(L"Skipped", (enabled == 0u) ? 1u : 2u);
        if (gParamsKey) (VOID)ZwFlushKey(gParamsKey);
        return STATUS_SUCCESS;
    }
    BmRegSetDword(L"StartTries", tries + 1u);
    BmRegSetDword(L"Skipped", 0u);
    if (gParamsKey) (VOID)ZwFlushKey(gParamsKey);

    st = PsCreateSystemThread(&th, THREAD_ALL_ACCESS, NULL, NULL, NULL, ModemWorker, NULL);
    if (NT_SUCCESS(st)) {
        (VOID)ObReferenceObjectByHandle(th, THREAD_ALL_ACCESS, *PsThreadType, KernelMode,
                                        (PVOID *)&gWorkerThread, NULL);
        ZwClose(th);
    }
    return STATUS_SUCCESS;
}
