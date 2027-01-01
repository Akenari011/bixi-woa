/*
 * Xiaomi MIX Flip 2 (bixi / O8, Qualcomm SM8750-AB)
 * Clean-room Windows 11 ARM64 UFS 4.0 HS-Gear5 Link Equalization Keep-Alive Driver
 *
 * Background:
 *   - Windows 11 ARM64 inbox storufs.sys (ACPI\QCOM24A5) drives SM8750 UFS 4.0
 *     (ufshc@1d84000, 2 lanes, HS-Gear5 Rate-B) at full speed, but skips MIPI
 *     UniPro receiver adaptation (PA_TxHsAdaptType = PA_INITIAL_ADAPT) when
 *     gear == 5 (checking only gear == 4).
 *   - Without HS-Gear5 initial adaptation, high chassis temperatures on a
 *     compact flip phone cause UniPro RX eye closure and storage stalls.
 *   - This lightweight kernel service periodically inspects UFSHCI (0x01D84000)
 *     during idle windows across an all-CPU IPI barrier (~300 us) and applies
 *     PA_INITIAL_ADAPT (0x01) whenever storufs starts or resets the link.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#include "bixi_wdm_min.h"

/* Standard JEDEC UFSHCI operational registers (ufshc@1d84000) */
#define BIXI_UFSHC_PHYS_BASE        0x01D84000ULL
#define BIXI_UFSHC_MAP_SIZE         0x00001000UL

#define UFSHCI_REG_VER              0x08U
#define UFSHCI_REG_IS               0x20U
#define UFSHCI_REG_HCS              0x30U
#define UFSHCI_REG_UTRLDBR          0x58U
#define UFSHCI_REG_UTMRLDBR         0x78U
#define UFSHCI_REG_UICCMD           0x90U
#define UFSHCI_REG_UICCMDARG1       0x94U
#define UFSHCI_REG_UICCMDARG2       0x98U
#define UFSHCI_REG_UICCMDARG3       0x9CU

#define UFSHCI_IS_UPMS              (1U << 4)
#define UFSHCI_IS_UCCS              (1U << 10)
#define UFSHCI_HCS_READY_MASK       0x0FU
#define UFSHCI_HCS_UCRDY            (1U << 3)
#define UFSHCI_UPMCRS_PWR_LOCAL     1U

#define UIC_CMD_DME_GET             0x01U
#define UIC_CMD_DME_SET             0x02U

/* Standard MIPI UniPro v1.8 / v2.0 PHY Adapter (PA) attribute IDs */
#define UNIPRO_PA_TX_GEAR           0x1568U
#define UNIPRO_PA_TX_TERMINATION    0x1569U
#define UNIPRO_PA_HS_SERIES         0x156AU
#define UNIPRO_PA_PWR_MODE          0x1571U
#define UNIPRO_PA_RX_GEAR           0x1583U
#define UNIPRO_PA_RX_TERMINATION    0x1584U
#define UNIPRO_PA_TX_HS_ADAPT_TYPE  0x15D4U

#define UNIPRO_ADAPT_INITIAL        0x01U
#define UNIPRO_PWRMODE_FAST_TXRX    0x11U
#define UNIPRO_HSSERIES_RATE_B      0x02U

/* ARM64 19.2 MHz architectural counter for microsecond diagnostics */
static inline uint64_t BixiReadCntvct(void) {
    uint64_t v = 0;
    __asm__ __volatile__("mrs %0, cntvct_el0" : "=r"(v));
    return v;
}

static inline uint64_t BixiReadCntfrq(void) {
    uint64_t f = 0;
    __asm__ __volatile__("mrs %0, cntfrq_el0" : "=r"(f));
    return f ? f : 19200000ULL;
}

typedef struct _BIXI_UFS_IPI_WORK {
    volatile LONG LeaderClaimed;
    volatile LONG Finished;
    BOOLEAN       ApplyTraining;
    uint32_t      ResultCode;     /* 0=ok, 1=busy, 2=not_hsg4_5, 3=uic_err, 4=upms_timeout, 5=upmcrs_err */
    uint32_t      UfsVer;
    uint32_t      HcsSnap;
    uint32_t      TxGear;
    uint32_t      RxGear;
    uint32_t      HsSeries;
    uint32_t      AdaptBefore;
    uint32_t      AdaptAfter;
    uint32_t      Upmcrs;
    uint32_t      UicErr;
    uint32_t      ElapsedUs;
} BIXI_UFS_IPI_WORK;

static volatile uint8_t *g_UfshcBase = NULL;
static KEVENT            g_StopEvent;
static PVOID             g_WorkerThread = NULL;
static uint32_t          g_TrainCount = 0;
static BOOLEAN           g_LoggedInitial = FALSE;

static BOOLEAN UfsWaitMask(uint32_t reg, uint32_t mask, uint32_t expect, uint32_t timeout_us) {
    for (uint32_t i = 0; i < timeout_us; i++) {
        if ((BixiMmioRead32(g_UfshcBase, reg) & mask) == expect) {
            return TRUE;
        }
        KeStallExecutionProcessor(1);
    }
    return FALSE;
}

static uint32_t UfsDmeCmd(uint32_t opcode, uint32_t attr_id, uint32_t *val_inout) {
    if (!UfsWaitMask(UFSHCI_REG_HCS, UFSHCI_HCS_UCRDY, UFSHCI_HCS_UCRDY, 1000)) {
        return 0x100U;
    }
    /* Clear stale UCCS status bit */
    BixiMmioWrite32Barrier(g_UfshcBase, UFSHCI_REG_IS, UFSHCI_IS_UCCS);
    BixiMmioWrite32(g_UfshcBase, UFSHCI_REG_UICCMDARG1, (attr_id << 16));
    BixiMmioWrite32(g_UfshcBase, UFSHCI_REG_UICCMDARG2, 0U);
    BixiMmioWrite32(g_UfshcBase, UFSHCI_REG_UICCMDARG3, *val_inout);
    BixiMmioWrite32Barrier(g_UfshcBase, UFSHCI_REG_UICCMD, opcode);

    if (!UfsWaitMask(UFSHCI_REG_IS, UFSHCI_IS_UCCS, UFSHCI_IS_UCCS, 3000)) {
        return 0x200U;
    }
    uint32_t cfg_rc = BixiMmioRead32(g_UfshcBase, UFSHCI_REG_UICCMDARG2) & 0xFFU;
    *val_inout = BixiMmioRead32(g_UfshcBase, UFSHCI_REG_UICCMDARG3);
    BixiMmioWrite32Barrier(g_UfshcBase, UFSHCI_REG_IS, UFSHCI_IS_UCCS);
    return cfg_rc;
}

static uint32_t UfsDmeGet(uint32_t attr_id, uint32_t *out_val) {
    *out_val = 0;
    return UfsDmeCmd(UIC_CMD_DME_GET, attr_id, out_val);
}

static uint32_t UfsDmeSet(uint32_t attr_id, uint32_t val) {
    return UfsDmeCmd(UIC_CMD_DME_SET, attr_id, &val);
}

static ULONG_PTR BixiUfsIpiCallback(ULONG_PTR Context) {
    BIXI_UFS_IPI_WORK *w = (BIXI_UFS_IPI_WORK *)(uintptr_t)Context;

    if (__atomic_exchange_n(&w->LeaderClaimed, 1, __ATOMIC_ACQ_REL) != 0) {
        /* Non-leader cores spin until leader completes (~15..350 us) */
        for (uint32_t i = 0; i < 50000; i++) {
            if (__atomic_load_n(&w->Finished, __ATOMIC_ACQUIRE) != 0) {
                break;
            }
            KeStallExecutionProcessor(1);
        }
        return 0;
    }

    uint64_t t0 = BixiReadCntvct();
    uint64_t freq = BixiReadCntfrq();

    w->UfsVer  = BixiMmioRead32(g_UfshcBase, UFSHCI_REG_VER);
    w->HcsSnap = BixiMmioRead32(g_UfshcBase, UFSHCI_REG_HCS);

    /* Never touch UIC if any transfer/task doorbell is active or controller not ready */
    if (BixiMmioRead32(g_UfshcBase, UFSHCI_REG_UTRLDBR) != 0 ||
        BixiMmioRead32(g_UfshcBase, UFSHCI_REG_UTMRLDBR) != 0 ||
        (w->HcsSnap & UFSHCI_HCS_READY_MASK) != UFSHCI_HCS_READY_MASK)
    {
        w->ResultCode = 1;
        goto done;
    }

    if ((w->UicErr = UfsDmeGet(UNIPRO_PA_TX_HS_ADAPT_TYPE, &w->AdaptBefore)) != 0) {
        w->ResultCode = 3;
        goto done;
    }

    if (!w->ApplyTraining) {
        w->AdaptAfter = w->AdaptBefore;
        w->ResultCode = 0;
        goto done;
    }

    if ((w->UicErr = UfsDmeGet(UNIPRO_PA_TX_GEAR, &w->TxGear)) != 0 ||
        (w->UicErr = UfsDmeGet(UNIPRO_PA_RX_GEAR, &w->RxGear)) != 0 ||
        (w->UicErr = UfsDmeGet(UNIPRO_PA_HS_SERIES, &w->HsSeries)) != 0)
    {
        w->ResultCode = 3;
        goto done;
    }

    if (w->TxGear < 4 || w->TxGear > 5 || w->HsSeries != UNIPRO_HSSERIES_RATE_B) {
        w->AdaptAfter = w->AdaptBefore;
        w->ResultCode = 2;
        goto done;
    }

    if ((w->UicErr = UfsDmeSet(UNIPRO_PA_RX_GEAR, w->RxGear)) != 0 ||
        (w->UicErr = UfsDmeSet(UNIPRO_PA_TX_GEAR, w->TxGear)) != 0 ||
        (w->UicErr = UfsDmeSet(UNIPRO_PA_RX_TERMINATION, 1U)) != 0 ||
        (w->UicErr = UfsDmeSet(UNIPRO_PA_TX_TERMINATION, 1U)) != 0 ||
        (w->UicErr = UfsDmeSet(UNIPRO_PA_HS_SERIES, UNIPRO_HSSERIES_RATE_B)) != 0 ||
        (w->UicErr = UfsDmeSet(UNIPRO_PA_TX_HS_ADAPT_TYPE, UNIPRO_ADAPT_INITIAL)) != 0)
    {
        w->ResultCode = 3;
        goto done;
    }

    BixiMmioWrite32Barrier(g_UfshcBase, UFSHCI_REG_IS, UFSHCI_IS_UPMS);
    if ((w->UicErr = UfsDmeSet(UNIPRO_PA_PWR_MODE, UNIPRO_PWRMODE_FAST_TXRX)) != 0) {
        w->ResultCode = 3;
        goto done;
    }

    if (!UfsWaitMask(UFSHCI_REG_IS, UFSHCI_IS_UPMS, UFSHCI_IS_UPMS, 20000)) {
        w->ResultCode = 4;
        goto done;
    }

    w->HcsSnap = BixiMmioRead32(g_UfshcBase, UFSHCI_REG_HCS);
    w->Upmcrs  = (w->HcsSnap >> 8) & 0x07U;
    BixiMmioWrite32Barrier(g_UfshcBase, UFSHCI_REG_IS, UFSHCI_IS_UPMS);

    (void)UfsDmeGet(UNIPRO_PA_TX_HS_ADAPT_TYPE, &w->AdaptAfter);
    w->ResultCode = (w->Upmcrs == UFSHCI_UPMCRS_PWR_LOCAL) ? 0 : 5;

done:
    uint64_t t1 = BixiReadCntvct();
    w->ElapsedUs = (uint32_t)(((t1 - t0) * 1000000ULL) / freq);
    __atomic_store_n(&w->Finished, 1, __ATOMIC_RELEASE);
    return 0;
}

static void BixiWriteLogLine(const char *msg, ULONG len) {
    static const PCWSTR kPaths[2] = {
        L"\\??\\X:\\bixi_ufs_adapt.txt",
        L"\\SystemRoot\\Temp\\bixi_ufs_adapt.txt"
    };

    for (int i = 0; i < 2; i++) {
        UNICODE_STRING uPath;
        OBJECT_ATTRIBUTES oa;
        IO_STATUS_BLOCK iosb;
        HANDLE hFile = NULL;

        RtlInitUnicodeString(&uPath, kPaths[i]);
        InitializeObjectAttributes(&oa, &uPath, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
        NTSTATUS st = ZwCreateFile(
            &hFile,
            FILE_APPEND_DATA | SYNCHRONIZE,
            &oa,
            &iosb,
            NULL,
            FILE_ATTRIBUTE_NORMAL,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            FILE_OPEN_IF,
            FILE_SYNCHRONOUS_IO_NONALERT,
            NULL,
            0);
        if (NT_SUCCESS(st) && hFile != NULL) {
            ZwWriteFile(hFile, NULL, NULL, NULL, &iosb, (PVOID)msg, len, NULL, NULL);
            ZwClose(hFile);
            return;
        }
    }
}

static void BixiLogStatus(const char *tag, const BIXI_UFS_IPI_WORK *w) {
    char buf[256];
    va_list dummy;
    (void)dummy;

    int n = 0;
    /* Minimal safe formatter via DbgPrint + file log */
    DbgPrint("[BixiUfsAdapt] %s rc=%u ver=0x%x hcs=0x%x gear=%u/%u hs=%u adapt=%u->%u upmcrs=%u err=0x%x us=%u count=%u\n",
             tag, w->ResultCode, w->UfsVer, w->HcsSnap, w->TxGear, w->RxGear, w->HsSeries,
             w->AdaptBefore, w->AdaptAfter, w->Upmcrs, w->UicErr, w->ElapsedUs, g_TrainCount);

    /* Format simple ASCII line without external CRT sprintf */
    const char *p = "[BixiUfsAdapt] ";
    while (*p && n < 240) buf[n++] = *p++;
    p = tag;
    while (*p && n < 240) buf[n++] = *p++;

    struct { const char *k; uint32_t v; int hex; } fields[] = {
        { " rc=", w->ResultCode, 0 },
        { " ver=0x", w->UfsVer, 1 },
        { " hcs=0x", w->HcsSnap, 1 },
        { " txG=", w->TxGear, 0 },
        { " rxG=", w->RxGear, 0 },
        { " hs=", w->HsSeries, 0 },
        { " adapt=", w->AdaptBefore, 0 },
        { "->", w->AdaptAfter, 0 },
        { " us=", w->ElapsedUs, 0 },
        { " trained=", g_TrainCount, 0 },
    };
    for (unsigned f = 0; f < sizeof(fields) / sizeof(fields[0]); f++) {
        const char *k = fields[f].k;
        while (*k && n < 230) buf[n++] = *k++;
        uint32_t val = fields[f].v;
        char tmp[16];
        int ti = 0;
        if (val == 0) {
            tmp[ti++] = '0';
        } else if (fields[f].hex) {
            while (val > 0 && ti < 15) {
                uint32_t d = val & 0xFU;
                tmp[ti++] = (char)(d < 10 ? ('0' + d) : ('A' + (d - 10)));
                val >>= 4;
            }
        } else {
            while (val > 0 && ti < 15) {
                tmp[ti++] = (char)('0' + (val % 10U));
                val /= 10U;
            }
        }
        while (ti > 0 && n < 245) buf[n++] = tmp[--ti];
    }
    buf[n++] = '\r';
    buf[n++] = '\n';
    BixiWriteLogLine(buf, (ULONG)n);
}

static uint8_t g_WakeSectorBuf[4096];

/*
 * Ensure the UniPro link is awake (in active FAST_MODE, not Auto-Hibern8) and
 * momentarily idle before triggering PA_INITIAL_ADAPT:
 *   1. Check for 150 ms whether normal OS disk I/O just completed (zero extra I/O).
 *   2. If UFS is completely idle (e.g. WinPE running from RAMDISK X:\), perform a
 *      harmless 4096-byte read of LBA 0 on \Device\Harddisk0\Partition0 through
 *      storufs.sys so storufs wakes the link cleanly, then wait for UTRLDBR == 0.
 */
static BOOLEAN WaitLinkAwakeAndIdle(void) {
    LARGE_INTEGER half_ms;
    half_ms.QuadPart = -5000LL; /* 0.5 ms */

    for (uint32_t t = 0; t < 300; t++) {
        if (BixiMmioRead32(g_UfshcBase, UFSHCI_REG_UTRLDBR) != 0) {
            for (uint32_t spin = 0; spin < 2500; spin++) {
                if (BixiMmioRead32(g_UfshcBase, UFSHCI_REG_UTRLDBR) == 0) {
                    return TRUE;
                }
                KeStallExecutionProcessor(1);
            }
            return TRUE;
        }
        if (KeWaitForSingleObject(&g_StopEvent, Executive, KernelMode, FALSE, &half_ms) == STATUS_SUCCESS) {
            return FALSE;
        }
    }

    UNICODE_STRING uDisk;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE hDisk = NULL;
    LARGE_INTEGER byteOffset;
    byteOffset.QuadPart = 0;

    RtlInitUnicodeString(&uDisk, L"\\Device\\Harddisk0\\Partition0");
    InitializeObjectAttributes(&oa, &uDisk, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    NTSTATUS st = ZwCreateFile(
        &hDisk,
        FILE_READ_DATA | SYNCHRONIZE,
        &oa,
        &iosb,
        NULL,
        FILE_ATTRIBUTE_NORMAL,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        FILE_OPEN,
        FILE_SYNCHRONOUS_IO_NONALERT,
        NULL,
        0);
    if (NT_SUCCESS(st) && hDisk != NULL) {
        st = ZwReadFile(hDisk, NULL, NULL, NULL, &iosb, g_WakeSectorBuf, sizeof(g_WakeSectorBuf), &byteOffset, NULL);
        ZwClose(hDisk);
        if (NT_SUCCESS(st)) {
            for (uint32_t spin = 0; spin < 2500; spin++) {
                if (BixiMmioRead32(g_UfshcBase, UFSHCI_REG_UTRLDBR) == 0) {
                    return TRUE;
                }
                KeStallExecutionProcessor(1);
            }
            return TRUE;
        }
    }

    return FALSE;
}

static BOOLEAN RunIpiPass(BOOLEAN apply_training, BIXI_UFS_IPI_WORK *out_work) {
    LARGE_INTEGER one_ms;
    one_ms.QuadPart = -10000LL;

    for (uint32_t attempt = 0; attempt < 500; attempt++) {
        uint8_t *p = (uint8_t *)out_work;
        for (size_t b = 0; b < sizeof(*out_work); b++) {
            p[b] = 0;
        }
        out_work->ApplyTraining = apply_training;
        KeIpiGenericCall(BixiUfsIpiCallback, (ULONG_PTR)(uintptr_t)out_work);
        if (out_work->ResultCode != 1) {
            return TRUE;
        }
        KeDelayExecutionThread(KernelMode, FALSE, &one_ms);
    }
    return FALSE;
}

static VOID BixiUfsWorker(PVOID StartContext) {
    UNREFERENCED_PARAMETER(StartContext);

    LARGE_INTEGER interval;
    interval.QuadPart = -1500000LL; /* First check after 150 ms */
    uint32_t fail_streak = 0;

    while (KeWaitForSingleObject(&g_StopEvent, Executive, KernelMode, FALSE, &interval) != STATUS_SUCCESS) {
        interval.QuadPart = -20000000LL; /* Subsequent checks every 2.0 s */
        if (fail_streak >= 5) {
            continue;
        }

        BIXI_UFS_IPI_WORK probe;
        if (!RunIpiPass(FALSE, &probe) || probe.ResultCode != 0) {
            continue;
        }

        if (probe.AdaptBefore == UNIPRO_ADAPT_INITIAL) {
            if (!g_LoggedInitial) {
                g_LoggedInitial = TRUE;
                BixiLogStatus("ALREADY_TRAINED", &probe);
            }
            continue;
        }

        /* Link needs HS-G4/G5 receiver adaptation: wait for active->idle I/O proof first */
        if (!WaitLinkAwakeAndIdle()) {
            continue;
        }

        BIXI_UFS_IPI_WORK train;
        if (!RunIpiPass(TRUE, &train)) {
            continue;
        }

        if (train.ResultCode == 0) {
            g_TrainCount++;
            g_LoggedInitial = TRUE;
            fail_streak = 0;
            BixiLogStatus("HS_ADAPT_OK", &train);
        } else if (train.ResultCode == 2) {
            /* Not running in HS-G4/G5 Rate-B; stop retrying */
            g_LoggedInitial = TRUE;
            fail_streak = 5;
            BixiLogStatus("SKIP_NON_HSG5", &train);
        } else {
            fail_streak++;
            BixiLogStatus("HS_ADAPT_ERR", &train);
        }
    }

    PsTerminateSystemThread(STATUS_SUCCESS);
}

static VOID BixiUfsUnload(PDRIVER_OBJECT DriverObject) {
    UNREFERENCED_PARAMETER(DriverObject);
    KeSetEvent(&g_StopEvent, 0, FALSE);
    if (g_WorkerThread != NULL) {
        KeWaitForSingleObject(g_WorkerThread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(g_WorkerThread);
        g_WorkerThread = NULL;
    }
    if (g_UfshcBase != NULL) {
        MmUnmapIoSpace((PVOID)g_UfshcBase, BIXI_UFSHC_MAP_SIZE);
        g_UfshcBase = NULL;
    }
}

NTSTATUS NTAPI DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath) {
    UNREFERENCED_PARAMETER(RegistryPath);

    KeInitializeEvent(&g_StopEvent, NotificationEvent, FALSE);

    PHYSICAL_ADDRESS pa;
    pa.QuadPart = (LONGLONG)BIXI_UFSHC_PHYS_BASE;
    g_UfshcBase = (volatile uint8_t *)MmMapIoSpace(pa, BIXI_UFSHC_MAP_SIZE, MmNonCached);
    if (g_UfshcBase == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    HANDLE hThread = NULL;
    NTSTATUS st = PsCreateSystemThread(
        &hThread,
        THREAD_ALL_ACCESS,
        NULL,
        NULL,
        NULL,
        BixiUfsWorker,
        NULL);
    if (!NT_SUCCESS(st)) {
        MmUnmapIoSpace((PVOID)g_UfshcBase, BIXI_UFSHC_MAP_SIZE);
        g_UfshcBase = NULL;
        return st;
    }

    st = ObReferenceObjectByHandle(hThread, THREAD_ALL_ACCESS, NULL, KernelMode, &g_WorkerThread, NULL);
    ZwClose(hThread);
    if (!NT_SUCCESS(st)) {
        KeSetEvent(&g_StopEvent, 0, FALSE);
        MmUnmapIoSpace((PVOID)g_UfshcBase, BIXI_UFSHC_MAP_SIZE);
        g_UfshcBase = NULL;
        return st;
    }

    DriverObject->DriverUnload = BixiUfsUnload;
    return STATUS_SUCCESS;
}

/* Force non-empty .reloc base relocation directory for Windows ARM64 loader */
void *volatile g_BixiUfsRelocAnchor = (void *)&DriverEntry;
