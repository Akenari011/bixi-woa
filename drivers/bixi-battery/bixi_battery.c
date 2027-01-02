/*
 * Xiaomi MIX Flip 2 (bixi / O8, Qualcomm SM8750-AB)
 * Clean-room Windows 11 ARM64 Dual-Cell Battery Miniclass Driver (BixiBattery.sys)
 *
 * Hardware verified from live bixi_live.dts (SM8750-AB):
 *   - Main cell: TI BQ27Z561 @ 7-bit I2C 0x55 on QUP1 SE5 (i2c@a94000)
 *       SDA = TLMM GPIO 52, SCL = TLMM GPIO 53, Design = 3900 mAh (0x0F3C)
 *   - Sub cell:  TI BQ27Z561 @ 7-bit I2C 0x55 on QUP1 SE6 (i2c@a98000)
 *       SDA = TLMM GPIO 56, SCL = TLMM GPIO 57, Design = 1265 mAh (0x04F1)
 *   - Combined dual-cell pack: 5165 mAh (~20092 mWh @ 3.89 V nominal)
 *   - TLMM base = 0x0F100000; GPIO 52/53/56/57 are NOT in qcom,gpios-reserved.
 *
 * Design:
 *   - Pure open-drain TLMM GPIO Bit-Bang I2C (~100 kHz, ARM64 cntvct_el0 timing,
 *     SCL clock-stretching wait, 9-clock bus recovery, 80 us TI t_BUF gap).
 *   - Zero dependency on ADSP/GLink/PMIC/SMMU/QUP firmware or clocks.
 *   - Standard Windows Battery Miniclass Driver registering with BATTC.SYS so
 *     Windows 11 Taskbar, Power & Battery Settings, and powercfg show live
 *     dual-cell percentage, charging state, capacity (mWh), voltage, and rate.
 *   - Strict anti-false-shutdown guard: transient I2C errors never report
 *     Capacity=0 or BATTERY_CRITICAL.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#include "bixi_wdm_min.h"

#define BIXI_BAT_POOL_TAG               0x74614242UL /* 'BBat' */

/* SM8750 TLMM window covering GPIO 52..57 (0x0F134000 .. 0x0F139FFF) */
#define BIXI_TLMM_WINDOW_PA             0x0F130000ULL
#define BIXI_TLMM_WINDOW_SIZE           0x00010000UL
#define BIXI_TLMM_WINDOW_FIRST_GPIO     48U

#define BIXI_GPIO_MAIN_SDA              52U
#define BIXI_GPIO_MAIN_SCL              53U
#define BIXI_GPIO_SUB_SDA               56U
#define BIXI_GPIO_SUB_SCL               57U

/* TLMM GPIO_CFG bits: [1:0]=PULL (3=PU, 0=NP), [5:2]=FUNC(0=GPIO), [8:6]=DRV, [9]=OE */
#define TLMM_CFG_OD_LOW                 (1U << 9) /* OE=1, 2mA, GPIO, NO_PULL */
#define TLMM_CFG_OD_HIGH                3U        /* OE=0, 2mA, GPIO, PULL_UP */

/* TI BQ27Z561 7-bit address & Standard Data Commands (16-bit LE) */
#define BQ27Z561_ADDR_7BIT              0x55U
#define BQ_CMD_TEMP                     0x06U /* 0.1 K */
#define BQ_CMD_VOLT                     0x08U /* mV */
#define BQ_CMD_CURR                     0x0CU /* signed mA (instantaneous) */
#define BQ_CMD_RM                       0x10U /* mAh RemainingCapacity */
#define BQ_CMD_FCC                      0x12U /* mAh FullChargeCapacity */
#define BQ_CMD_AVG_CURR                 0x14U /* signed mA (average) */
#define BQ_CMD_CYCLE_CNT                0x2AU /* cycles */
#define BQ_CMD_RSOC                     0x2CU /* 0..100 % */
#define BQ_CMD_DESIGN_CAP               0x3CU /* mAh DesignCapacity */

/* Verified Xiaomi MIX Flip 2 dual-cell nominal specs */
#define BIXI_MAIN_DESIGN_MAH            3900U
#define BIXI_SUB_DESIGN_MAH             1265U
#define BIXI_TOTAL_DESIGN_MAH           (BIXI_MAIN_DESIGN_MAH + BIXI_SUB_DESIGN_MAH)
#define BIXI_NOMINAL_MV                 3890U

#define BIXI_I2C_HALF_US                5U    /* ~100 kHz Standard-mode I2C */
#define BIXI_I2C_TBUF_US                80U   /* TI BQ27Z561 requires t_BUF >= 66 us */
#define BIXI_I2C_STRETCH_TIMEOUT_US     3000U /* Max clock stretching wait */
#define BIXI_POLL_INTERVAL_MS           2000U

typedef struct _BIXI_CELL_DATA {
    BOOLEAN  Valid;
    uint16_t VoltageMv;
    int16_t  CurrentMa;
    int16_t  AvgCurrentMa;
    uint16_t RmMah;
    uint16_t FccMah;
    uint16_t DesignMah;
    uint16_t SocPct;
    uint16_t Temp01K;
    uint16_t CycleCount;
} BIXI_CELL_DATA;

typedef struct _BIXI_PACK_SNAPSHOT {
    BOOLEAN  HasLiveData;
    UCHAR    ValidCells;      /* bit0=main, bit1=sub */
    ULONG    PowerState;
    ULONG    DesignCapMwh;
    ULONG    FullChargeCapMwh;
    ULONG    RemCapMwh;
    ULONG    VoltageMv;
    LONG     RateMw;
    ULONG    Temp01K;
    ULONG    CycleCount;
    ULONG    SocPct;
    BIXI_CELL_DATA Main;
    BIXI_CELL_DATA Sub;
} BIXI_PACK_SNAPSHOT;

typedef struct _BIXI_BAT_EXT {
    PDEVICE_OBJECT     Fdo;
    PDEVICE_OBJECT     Pdo;
    PDEVICE_OBJECT     LowerDevice;
    PVOID volatile     ClassData;
    volatile uint8_t  *TlmmBase;
    uint64_t           CntFrqHz;

    KSPIN_LOCK         Lock;
    KEVENT             ClassInitLock;
    ULONG              BatteryTag;
    BOOLEAN            Started;
    BOOLEAN            NotifyEnabled;
    BATTERY_NOTIFY     NotifyCriteria;
    BIXI_PACK_SNAPSHOT Snap;

    volatile LONG      StopThread;
    KEVENT             WakeEvent;
    PVOID              ThreadObj;
    ULONG              PollCount;
    ULONG              FailStreak;
    ULONG              LogWrites;
} BIXI_BAT_EXT;

/* Forward declarations */
NTSTATUS NTAPI DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath);
static NTSTATUS BixiBatAddDevice(PDRIVER_OBJECT DriverObject, PDEVICE_OBJECT PhysicalDeviceObject);
static VOID BixiBatUnload(PDRIVER_OBJECT DriverObject);
static NTSTATUS BixiBatCreateClose(PDEVICE_OBJECT DeviceObject, PIRP Irp);
static NTSTATUS BixiBatDeviceControl(PDEVICE_OBJECT DeviceObject, PIRP Irp);
static NTSTATUS BixiBatPnp(PDEVICE_OBJECT DeviceObject, PIRP Irp);
static NTSTATUS BixiBatPower(PDEVICE_OBJECT DeviceObject, PIRP Irp);
static NTSTATUS BixiBatSystemControl(PDEVICE_OBJECT DeviceObject, PIRP Irp);
static NTSTATUS BixiBatQueryTag(PVOID Context, PULONG BatteryTag);
static NTSTATUS BixiBatQueryInformation(
    PVOID Context,
    ULONG BatteryTag,
    BATTERY_QUERY_INFORMATION_LEVEL Level,
    LONG AtRate,
    PVOID Buffer,
    ULONG BufferLength,
    PULONG ReturnedLength);
static NTSTATUS BixiBatSetInformation(
    PVOID Context,
    ULONG BatteryTag,
    BATTERY_SET_INFORMATION_LEVEL Level,
    PVOID Buffer);
static NTSTATUS BixiBatQueryStatus(PVOID Context, ULONG BatteryTag, PBATTERY_STATUS BatteryStatus);
static NTSTATUS BixiBatSetStatusNotify(PVOID Context, ULONG BatteryTag, PBATTERY_NOTIFY BatteryNotify);
static NTSTATUS BixiBatDisableStatusNotify(PVOID Context);

/* Writable .data anchor emitting valid DIR64 .reloc (matches BixiTouchS3910) */
static PVOID volatile g_BixiBatRelocAnchor = (PVOID)(ULONG_PTR)&DriverEntry;

/* =========================================================================
 * Minimal freestanding memory & logging helpers
 * ========================================================================= */

static inline void BixiMemZero(void *dst, size_t n) {
    volatile uint8_t *p = (volatile uint8_t *)dst;
    while (n--) {
        *p++ = 0;
    }
}

static inline void BixiMemCopy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) {
        *d++ = *s++;
    }
}

/*
 * File logger strictly for dedicated PASSIVE_LEVEL poll thread (never called
 * from IRP dispatch, PnP, or BATTC callbacks). Uses FILE_WRITE_THROUGH on the
 * first 8 startup checkpoints so boot diagnostics hit physical UFS immediately.
 */
static void BixiBatLogFile(BIXI_BAT_EXT *ext, const char *fmt, ...) {
    char buf[256];
    va_list ap;
    int len;
    UNICODE_STRING path;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE hFile = NULL;
    ULONG createOpts = FILE_SYNCHRONOUS_IO_NONALERT;
    NTSTATUS st;

    va_start(ap, fmt);
    len = _vsnprintf(buf, sizeof(buf) - 1, fmt, ap);
    va_end(ap);
    if (len <= 0) {
        return;
    }
    if ((size_t)len >= sizeof(buf)) {
        len = (int)(sizeof(buf) - 1);
    }
    buf[len] = '\0';

    DbgPrint("[BixiBattery] %s", buf);

    if (ext != NULL && ext->LogWrites < 8U) {
        ext->LogWrites++;
        createOpts |= FILE_WRITE_THROUGH;
    }

    RtlInitUnicodeString(&path, (PCWSTR)u"\\??\\C:\\Windows\\Temp\\bixi_battery.log");
    InitializeObjectAttributes(&oa, &path, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    st = ZwCreateFile(
        &hFile,
        FILE_APPEND_DATA | SYNCHRONIZE,
        &oa,
        &iosb,
        NULL,
        FILE_ATTRIBUTE_NORMAL,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        FILE_OPEN_IF,
        createOpts,
        NULL,
        0);
    if (!NT_SUCCESS(st)) {
        RtlInitUnicodeString(&path, (PCWSTR)u"\\??\\X:\\bixi_battery.log");
        InitializeObjectAttributes(&oa, &path, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
        st = ZwCreateFile(
            &hFile,
            FILE_APPEND_DATA | SYNCHRONIZE,
            &oa,
            &iosb,
            NULL,
            FILE_ATTRIBUTE_NORMAL,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            FILE_OPEN_IF,
            createOpts,
            NULL,
            0);
    }
    if (NT_SUCCESS(st) && hFile != NULL) {
        ZwWriteFile(hFile, NULL, NULL, NULL, &iosb, buf, (ULONG)len, NULL, NULL);
        ZwClose(hFile);
    }
}

/* =========================================================================
 * ARM64 Generic Timer precise microsecond delay
 * ========================================================================= */

static inline uint64_t BixiReadCntvct(void) {
    uint64_t v;
    __asm__ __volatile__("isb; mrs %0, cntvct_el0" : "=r"(v) :: "memory");
    return v;
}

static inline uint64_t BixiReadCntfrq(void) {
    uint64_t v;
    __asm__ __volatile__("mrs %0, cntfrq_el0" : "=r"(v) :: "memory");
    if (v < 1000000ULL || v > 1000000000ULL) {
        return 19200000ULL;
    }
    return v;
}

static inline void BixiDelayUs(uint64_t frqHz, uint32_t us) {
    uint64_t start = BixiReadCntvct();
    uint64_t ticks = ((uint64_t)us * frqHz + 999999ULL) / 1000000ULL;
    while ((BixiReadCntvct() - start) < ticks) {
        __asm__ __volatile__("yield" ::: "memory");
    }
}

/* =========================================================================
 * Open-Drain TLMM Bit-Bang I2C (SM8750-AB)
 * NEVER drives SDA or SCL push-pull HIGH!
 * ========================================================================= */

static inline uint32_t BixiGpioCfgOff(uint32_t gpio) {
    return (gpio - BIXI_TLMM_WINDOW_FIRST_GPIO) * 0x1000U + 0x0U;
}

static inline uint32_t BixiGpioIoOff(uint32_t gpio) {
    return (gpio - BIXI_TLMM_WINDOW_FIRST_GPIO) * 0x1000U + 0x4U;
}

static inline void I2cPinLow(volatile uint8_t *tlmm, uint32_t gpio) {
    BixiMmioWrite32Barrier(tlmm, BixiGpioIoOff(gpio), 0U);
    BixiMmioWrite32Barrier(tlmm, BixiGpioCfgOff(gpio), TLMM_CFG_OD_LOW);
}

static inline void I2cPinRelease(volatile uint8_t *tlmm, uint32_t gpio) {
    BixiMmioWrite32Barrier(tlmm, BixiGpioCfgOff(gpio), TLMM_CFG_OD_HIGH);
}

static inline uint32_t I2cPinRead(volatile uint8_t *tlmm, uint32_t gpio) {
    return BixiMmioRead32(tlmm, BixiGpioIoOff(gpio)) & 1U;
}

/* Release SCL HIGH and wait for slave clock stretching to release */
static BOOLEAN I2cSclHighWait(BIXI_BAT_EXT *ext, uint32_t scl) {
    uint64_t start;
    uint64_t limit;

    I2cPinRelease(ext->TlmmBase, scl);
    if (I2cPinRead(ext->TlmmBase, scl)) {
        return TRUE;
    }

    start = BixiReadCntvct();
    limit = ((uint64_t)BIXI_I2C_STRETCH_TIMEOUT_US * ext->CntFrqHz) / 1000000ULL;
    while ((BixiReadCntvct() - start) < limit) {
        if (I2cPinRead(ext->TlmmBase, scl)) {
            return TRUE;
        }
        __asm__ __volatile__("yield" ::: "memory");
    }
    return FALSE;
}

static void I2cBusRecover(BIXI_BAT_EXT *ext, uint32_t sda, uint32_t scl) {
    uint32_t i;

    I2cPinRelease(ext->TlmmBase, sda);
    I2cPinRelease(ext->TlmmBase, scl);
    BixiDelayUs(ext->CntFrqHz, BIXI_I2C_HALF_US);

    if (I2cPinRead(ext->TlmmBase, sda) && I2cPinRead(ext->TlmmBase, scl)) {
        return;
    }

    for (i = 0; i < 9; i++) {
        I2cPinLow(ext->TlmmBase, scl);
        BixiDelayUs(ext->CntFrqHz, BIXI_I2C_HALF_US);
        I2cPinRelease(ext->TlmmBase, scl);
        BixiDelayUs(ext->CntFrqHz, BIXI_I2C_HALF_US);
        if (I2cPinRead(ext->TlmmBase, sda)) {
            break;
        }
    }

    /* Emit STOP */
    I2cPinLow(ext->TlmmBase, scl);
    BixiDelayUs(ext->CntFrqHz, BIXI_I2C_HALF_US);
    I2cPinLow(ext->TlmmBase, sda);
    BixiDelayUs(ext->CntFrqHz, BIXI_I2C_HALF_US);
    I2cPinRelease(ext->TlmmBase, scl);
    BixiDelayUs(ext->CntFrqHz, BIXI_I2C_HALF_US);
    I2cPinRelease(ext->TlmmBase, sda);
    BixiDelayUs(ext->CntFrqHz, BIXI_I2C_TBUF_US);
}

static BOOLEAN I2cStart(BIXI_BAT_EXT *ext, uint32_t sda, uint32_t scl) {
    I2cPinRelease(ext->TlmmBase, sda);
    if (!I2cSclHighWait(ext, scl)) {
        return FALSE;
    }
    BixiDelayUs(ext->CntFrqHz, BIXI_I2C_HALF_US);
    if (!I2cPinRead(ext->TlmmBase, sda)) {
        I2cBusRecover(ext, sda, scl);
        if (!I2cPinRead(ext->TlmmBase, sda)) {
            return FALSE;
        }
    }
    I2cPinLow(ext->TlmmBase, sda);
    BixiDelayUs(ext->CntFrqHz, BIXI_I2C_HALF_US);
    I2cPinLow(ext->TlmmBase, scl);
    BixiDelayUs(ext->CntFrqHz, BIXI_I2C_HALF_US);
    return TRUE;
}

static BOOLEAN I2cRepeatedStart(BIXI_BAT_EXT *ext, uint32_t sda, uint32_t scl) {
    I2cPinRelease(ext->TlmmBase, sda);
    BixiDelayUs(ext->CntFrqHz, BIXI_I2C_HALF_US);
    if (!I2cSclHighWait(ext, scl)) {
        return FALSE;
    }
    BixiDelayUs(ext->CntFrqHz, BIXI_I2C_HALF_US);
    I2cPinLow(ext->TlmmBase, sda);
    BixiDelayUs(ext->CntFrqHz, BIXI_I2C_HALF_US);
    I2cPinLow(ext->TlmmBase, scl);
    BixiDelayUs(ext->CntFrqHz, BIXI_I2C_HALF_US);
    return TRUE;
}

static void I2cStop(BIXI_BAT_EXT *ext, uint32_t sda, uint32_t scl) {
    I2cPinLow(ext->TlmmBase, sda);
    BixiDelayUs(ext->CntFrqHz, BIXI_I2C_HALF_US);
    (void)I2cSclHighWait(ext, scl);
    BixiDelayUs(ext->CntFrqHz, BIXI_I2C_HALF_US);
    I2cPinRelease(ext->TlmmBase, sda);
    BixiDelayUs(ext->CntFrqHz, BIXI_I2C_TBUF_US);
}

static BOOLEAN I2cWriteByte(BIXI_BAT_EXT *ext, uint32_t sda, uint32_t scl, uint8_t val) {
    int bit;
    uint32_t nack;

    for (bit = 7; bit >= 0; bit--) {
        if (val & (1U << bit)) {
            I2cPinRelease(ext->TlmmBase, sda);
        } else {
            I2cPinLow(ext->TlmmBase, sda);
        }
        BixiDelayUs(ext->CntFrqHz, BIXI_I2C_HALF_US);
        if (!I2cSclHighWait(ext, scl)) {
            return FALSE;
        }
        BixiDelayUs(ext->CntFrqHz, BIXI_I2C_HALF_US);
        I2cPinLow(ext->TlmmBase, scl);
    }

    /* Read ACK bit (slave pulls SDA LOW = ACK) */
    I2cPinRelease(ext->TlmmBase, sda);
    BixiDelayUs(ext->CntFrqHz, BIXI_I2C_HALF_US);
    if (!I2cSclHighWait(ext, scl)) {
        return FALSE;
    }
    BixiDelayUs(ext->CntFrqHz, BIXI_I2C_HALF_US);
    nack = I2cPinRead(ext->TlmmBase, sda);
    I2cPinLow(ext->TlmmBase, scl);
    BixiDelayUs(ext->CntFrqHz, BIXI_I2C_HALF_US);

    return (nack == 0U) ? TRUE : FALSE;
}

static BOOLEAN I2cReadByte(BIXI_BAT_EXT *ext, uint32_t sda, uint32_t scl, BOOLEAN sendAck, uint8_t *outVal) {
    int bit;
    uint8_t val = 0;

    I2cPinRelease(ext->TlmmBase, sda);
    for (bit = 7; bit >= 0; bit--) {
        BixiDelayUs(ext->CntFrqHz, BIXI_I2C_HALF_US);
        if (!I2cSclHighWait(ext, scl)) {
            return FALSE;
        }
        BixiDelayUs(ext->CntFrqHz, BIXI_I2C_HALF_US);
        if (I2cPinRead(ext->TlmmBase, sda)) {
            val |= (uint8_t)(1U << bit);
        }
        I2cPinLow(ext->TlmmBase, scl);
    }

    /* Send ACK (LOW) or NACK (HIGH) */
    if (sendAck) {
        I2cPinLow(ext->TlmmBase, sda);
    } else {
        I2cPinRelease(ext->TlmmBase, sda);
    }
    BixiDelayUs(ext->CntFrqHz, BIXI_I2C_HALF_US);
    if (!I2cSclHighWait(ext, scl)) {
        return FALSE;
    }
    BixiDelayUs(ext->CntFrqHz, BIXI_I2C_HALF_US);
    I2cPinLow(ext->TlmmBase, scl);
    I2cPinRelease(ext->TlmmBase, sda);
    BixiDelayUs(ext->CntFrqHz, BIXI_I2C_HALF_US);

    *outVal = val;
    return TRUE;
}

static BOOLEAN BqReadWord(BIXI_BAT_EXT *ext, uint32_t sda, uint32_t scl, uint8_t cmd, uint16_t *outWord) {
    uint8_t lsb = 0, msb = 0;
    uint32_t attempt;

    for (attempt = 0; attempt < 2; attempt++) {
        if (!I2cStart(ext, sda, scl)) {
            I2cStop(ext, sda, scl);
            continue;
        }
        if (!I2cWriteByte(ext, sda, scl, (uint8_t)(BQ27Z561_ADDR_7BIT << 1)) ||
            !I2cWriteByte(ext, sda, scl, cmd) ||
            !I2cRepeatedStart(ext, sda, scl) ||
            !I2cWriteByte(ext, sda, scl, (uint8_t)((BQ27Z561_ADDR_7BIT << 1) | 1U)) ||
            !I2cReadByte(ext, sda, scl, TRUE, &lsb) ||
            !I2cReadByte(ext, sda, scl, FALSE, &msb)) {
            I2cStop(ext, sda, scl);
            continue;
        }
        I2cStop(ext, sda, scl);
        *outWord = (uint16_t)lsb | ((uint16_t)msb << 8);
        return TRUE;
    }
    return FALSE;
}

/* =========================================================================
 * TI BQ27Z561 Dual-Cell Telemetry Reader & Aggregator
 * ========================================================================= */

static BOOLEAN BixiReadOneCell(
    BIXI_BAT_EXT *ext,
    uint32_t sda,
    uint32_t scl,
    uint16_t fallbackDesignMah,
    BIXI_CELL_DATA *out)
{
    uint16_t volt = 0, rm = 0, fcc = 0, rsoc = 0;
    uint16_t curr = 0, avgCurr = 0, temp = 0, cyc = 0, dcap = 0;

    BixiMemZero(out, sizeof(*out));

    if (!BqReadWord(ext, sda, scl, BQ_CMD_VOLT, &volt)) {
        return FALSE;
    }
    /* Reject open-bus / stuck-bus readings */
    if (volt < 2500U || volt > 4800U) {
        return FALSE;
    }

    if (!BqReadWord(ext, sda, scl, BQ_CMD_FCC, &fcc) ||
        !BqReadWord(ext, sda, scl, BQ_CMD_RM, &rm) ||
        !BqReadWord(ext, sda, scl, BQ_CMD_RSOC, &rsoc)) {
        return FALSE;
    }

    if (fcc < 100U || fcc > 10000U || rsoc > 100U) {
        return FALSE;
    }
    if (rm > fcc) {
        rm = fcc;
    }

    if (!BqReadWord(ext, sda, scl, BQ_CMD_CURR, &curr)) {
        curr = 0;
    }
    if (!BqReadWord(ext, sda, scl, BQ_CMD_AVG_CURR, &avgCurr)) {
        avgCurr = curr;
    }
    if (!BqReadWord(ext, sda, scl, BQ_CMD_TEMP, &temp) || temp < 2331U || temp > 3731U) {
        temp = 2982U; /* 25.0 C safe fallback */
    }
    if (!BqReadWord(ext, sda, scl, BQ_CMD_CYCLE_CNT, &cyc) || cyc > 50000U) {
        cyc = 0;
    }
    if (!BqReadWord(ext, sda, scl, BQ_CMD_DESIGN_CAP, &dcap) || dcap < 500U || dcap > 8000U) {
        dcap = fallbackDesignMah;
    }

    out->Valid        = TRUE;
    out->VoltageMv    = volt;
    out->CurrentMa    = (int16_t)curr;
    out->AvgCurrentMa = (int16_t)avgCurr;
    out->RmMah        = rm;
    out->FccMah       = fcc;
    out->DesignMah    = dcap;
    out->SocPct       = rsoc;
    out->Temp01K      = temp;
    out->CycleCount   = cyc;
    return TRUE;
}

static inline ULONG MahToMwh(ULONG mah) {
    return (ULONG)(((uint64_t)mah * (uint64_t)BIXI_NOMINAL_MV + 500ULL) / 1000ULL);
}

static void BixiInitDefaultSnapshot(BIXI_PACK_SNAPSHOT *snap) {
    BixiMemZero(snap, sizeof(*snap));
    snap->HasLiveData      = FALSE;
    snap->ValidCells       = 0;
    snap->PowerState       = BATTERY_DISCHARGING;
    snap->DesignCapMwh     = MahToMwh(BIXI_TOTAL_DESIGN_MAH);
    snap->FullChargeCapMwh = snap->DesignCapMwh;
    snap->RemCapMwh        = snap->FullChargeCapMwh / 2;
    snap->VoltageMv        = BIXI_NOMINAL_MV;
    snap->RateMw           = BATTERY_UNKNOWN_RATE;
    snap->Temp01K          = 2982U;
    snap->CycleCount       = 0;
    snap->SocPct           = 50;
}

static BOOLEAN BixiPollPack(BIXI_BAT_EXT *ext, BIXI_PACK_SNAPSHOT *outSnap) {
    BIXI_CELL_DATA mainCell;
    BIXI_CELL_DATA subCell;
    BOOLEAN okMain, okSub;
    ULONG designMah, fccMah, rmMah, voltMv, temp01K, cyc, socPct;
    LONG currMa, rateMw;
    ULONG pwrState;

    if (ext->TlmmBase == NULL) {
        return FALSE;
    }

    okMain = BixiReadOneCell(ext, BIXI_GPIO_MAIN_SDA, BIXI_GPIO_MAIN_SCL, BIXI_MAIN_DESIGN_MAH, &mainCell);
    okSub  = BixiReadOneCell(ext, BIXI_GPIO_SUB_SDA,  BIXI_GPIO_SUB_SCL,  BIXI_SUB_DESIGN_MAH,  &subCell);

    if (!okMain && !okSub) {
        return FALSE;
    }

    BixiMemZero(outSnap, sizeof(*outSnap));
    outSnap->HasLiveData = TRUE;
    outSnap->Main = mainCell;
    outSnap->Sub  = subCell;

    if (okMain && okSub) {
        int32_t cMain = (mainCell.CurrentMa != 0) ? (int32_t)mainCell.CurrentMa : (int32_t)mainCell.AvgCurrentMa;
        int32_t cSub  = (subCell.CurrentMa != 0)  ? (int32_t)subCell.CurrentMa  : (int32_t)subCell.AvgCurrentMa;

        outSnap->ValidCells = 0x03;
        designMah = (ULONG)mainCell.DesignMah + (ULONG)subCell.DesignMah;
        fccMah    = (ULONG)mainCell.FccMah + (ULONG)subCell.FccMah;
        rmMah     = (ULONG)mainCell.RmMah + (ULONG)subCell.RmMah;
        voltMv    = (ULONG)(((uint64_t)mainCell.VoltageMv * (uint64_t)mainCell.FccMah +
                             (uint64_t)subCell.VoltageMv  * (uint64_t)subCell.FccMah) /
                            (uint64_t)fccMah);
        currMa    = (LONG)(cMain + cSub);
        temp01K   = (mainCell.Temp01K >= subCell.Temp01K) ? mainCell.Temp01K : subCell.Temp01K;
        cyc       = mainCell.CycleCount;
    } else if (okMain) {
        int32_t cMain = (mainCell.CurrentMa != 0) ? (int32_t)mainCell.CurrentMa : (int32_t)mainCell.AvgCurrentMa;

        outSnap->ValidCells = 0x01;
        designMah = BIXI_TOTAL_DESIGN_MAH;
        fccMah    = (ULONG)(((uint64_t)mainCell.FccMah * BIXI_TOTAL_DESIGN_MAH) / BIXI_MAIN_DESIGN_MAH);
        rmMah     = (ULONG)(((uint64_t)mainCell.RmMah  * BIXI_TOTAL_DESIGN_MAH) / BIXI_MAIN_DESIGN_MAH);
        voltMv    = mainCell.VoltageMv;
        currMa    = (LONG)(((int64_t)cMain * BIXI_TOTAL_DESIGN_MAH) / BIXI_MAIN_DESIGN_MAH);
        temp01K   = mainCell.Temp01K;
        cyc       = mainCell.CycleCount;
    } else {
        int32_t cSub = (subCell.CurrentMa != 0) ? (int32_t)subCell.CurrentMa : (int32_t)subCell.AvgCurrentMa;

        outSnap->ValidCells = 0x02;
        designMah = BIXI_TOTAL_DESIGN_MAH;
        fccMah    = (ULONG)(((uint64_t)subCell.FccMah * BIXI_TOTAL_DESIGN_MAH) / BIXI_SUB_DESIGN_MAH);
        rmMah     = (ULONG)(((uint64_t)subCell.RmMah  * BIXI_TOTAL_DESIGN_MAH) / BIXI_SUB_DESIGN_MAH);
        voltMv    = subCell.VoltageMv;
        currMa    = (LONG)(((int64_t)cSub * BIXI_TOTAL_DESIGN_MAH) / BIXI_SUB_DESIGN_MAH);
        temp01K   = subCell.Temp01K;
        cyc       = subCell.CycleCount;
    }

    if (rmMah > fccMah) {
        rmMah = fccMah;
    }
    socPct = (fccMah > 0) ? (ULONG)(((uint64_t)rmMah * 100ULL + (fccMah / 2U)) / (uint64_t)fccMah) : 0U;
    if (socPct > 100U) {
        socPct = 100U;
    }

    outSnap->DesignCapMwh     = MahToMwh(designMah);
    outSnap->FullChargeCapMwh = MahToMwh(fccMah);
    outSnap->RemCapMwh        = MahToMwh(rmMah);
    if (outSnap->RemCapMwh > outSnap->FullChargeCapMwh) {
        outSnap->RemCapMwh = outSnap->FullChargeCapMwh;
    }
    /* Anti-false-shutdown: never report 0 mWh while pack voltage is healthy */
    if (outSnap->RemCapMwh == 0 && voltMv >= 3500U && outSnap->FullChargeCapMwh > 0) {
        outSnap->RemCapMwh = 1;
    }

    outSnap->VoltageMv  = voltMv;
    outSnap->Temp01K    = temp01K;
    outSnap->CycleCount = cyc;
    outSnap->SocPct     = socPct;

    rateMw = (LONG)(((int64_t)currMa * (int64_t)voltMv) / 1000LL);
    outSnap->RateMw = rateMw;

    if (currMa > 20) {
        pwrState = BATTERY_POWER_ON_LINE | BATTERY_CHARGING;
    } else if (currMa < -20) {
        pwrState = BATTERY_DISCHARGING;
    } else if (socPct >= 98U && voltMv >= 4250U) {
        pwrState = BATTERY_POWER_ON_LINE;
    } else {
        pwrState = BATTERY_DISCHARGING;
    }

    /* Strictly gated critical flag so Windows never hibernates on I2C noise */
    if (voltMv < 3400U && socPct <= 3U && !(pwrState & BATTERY_CHARGING)) {
        pwrState |= BATTERY_CRITICAL;
    }
    outSnap->PowerState = pwrState;
    return TRUE;
}

/* =========================================================================
 * Background 2-second Polling Thread
 * ========================================================================= */

static VOID BixiBatPollThread(PVOID StartContext) {
    BIXI_BAT_EXT *ext = (BIXI_BAT_EXT *)StartContext;
    LARGE_INTEGER timeout;
    BIXI_PACK_SNAPSHOT initial;
    NTSTATUS st;

    /* Wait 300 ms so IRP_MN_START_DEVICE completes and PnP locks unwind first */
    timeout.QuadPart = -3000000LL;
    KeWaitForSingleObject(&ext->WakeEvent, Executive, KernelMode, FALSE, &timeout);
    if (ext->StopThread) {
        PsTerminateSystemThread(STATUS_SUCCESS);
        return;
    }

    BixiBatLogFile(
        ext,
        "[STAGE 1] v0.4.5 poll thread started (FDO=%p PDO=%p TLMM=%p cntfrq=%llu Hz)\r\n",
        ext->Fdo,
        ext->Pdo,
        (const void *)ext->TlmmBase,
        (unsigned long long)ext->CntFrqHz);

    /* Stage 2: initial BQ27Z561 dual-cell telemetry probe */
    if (BixiPollPack(ext, &initial)) {
        KIRQL irql = KeAcquireSpinLockRaiseToDpc(&ext->Lock);
        ext->Snap = initial;
        KeReleaseSpinLock(&ext->Lock, irql);
        BixiBatLogFile(
            ext,
            "[STAGE 2] BQ27Z561 OK: cells=0x%x soc=%u%% rm=%u/%u mWh V=%u mV rate=%d mW st=0x%x "
            "[M:%u mV %d mA %u/%u mAh] [S:%u mV %d mA %u/%u mAh]\r\n",
            (unsigned)initial.ValidCells,
            (unsigned)initial.SocPct,
            (unsigned)initial.RemCapMwh,
            (unsigned)initial.FullChargeCapMwh,
            (unsigned)initial.VoltageMv,
            (int)initial.RateMw,
            (unsigned)initial.PowerState,
            (unsigned)initial.Main.VoltageMv, (int)initial.Main.CurrentMa,
            (unsigned)initial.Main.RmMah, (unsigned)initial.Main.FccMah,
            (unsigned)initial.Sub.VoltageMv, (int)initial.Sub.CurrentMa,
            (unsigned)initial.Sub.RmMah, (unsigned)initial.Sub.FccMah);
    } else {
        BixiBatLogFile(ext, "[STAGE 2] BQ27Z561 initial probe NACKed (will keep retrying)\r\n");
    }

    if (ext->StopThread) {
        PsTerminateSystemThread(STATUS_SUCCESS);
        return;
    }

    /*
     * Stage 3: register with BATTC.SYS using BATTERY_MINIPORT_INFO_V1_1 under
     * ClassInitLock (matching Microsoft SimBatt) so incoming CAD.sys IOCTLs
     * triggered by IoSetDeviceInterfaceState wait until ext->ClassData is set.
     */
    if (ext->ClassData == NULL) {
        BATTERY_MINIPORT_INFO_V1_1 mi;
        PVOID classData = NULL;
        BixiMemZero(&mi, sizeof(mi));
        mi.MajorVersion        = BATTERY_CLASS_MAJOR_VERSION;
        mi.MinorVersion        = BATTERY_CLASS_MINOR_VERSION_1;
        mi.Context             = ext;
        mi.QueryTag            = BixiBatQueryTag;
        mi.QueryInformation    = BixiBatQueryInformation;
        mi.SetInformation      = BixiBatSetInformation;
        mi.QueryStatus         = BixiBatQueryStatus;
        mi.SetStatusNotify     = BixiBatSetStatusNotify;
        mi.DisableStatusNotify = BixiBatDisableStatusNotify;
        mi.Pdo                 = ext->Pdo;
        mi.DeviceName          = NULL;
        mi.Fdo                 = ext->Fdo;

        KeWaitForSingleObject(&ext->ClassInitLock, Executive, KernelMode, FALSE, NULL);
        st = BatteryClassInitializeDevice((PBATTERY_MINIPORT_INFO)&mi, &classData);
        if (NT_SUCCESS(st) && classData != NULL) {
            ext->ClassData = classData;
            __asm__ __volatile__("dmb ish" ::: "memory");
        }
        KeSetEvent(&ext->ClassInitLock, IO_NO_INCREMENT, FALSE);

        if (NT_SUCCESS(st) && classData != NULL) {
            BixiBatLogFile(ext, "[STAGE 3] BatteryClassInitializeDevice(V1_1) OK (ClassData=%p)\r\n", classData);
        } else {
            BixiBatLogFile(ext, "[STAGE 3] BatteryClassInitializeDevice(V1_1) FAILED: 0x%08X\r\n", (unsigned)st);
        }
    }

    while (!ext->StopThread) {
        BIXI_PACK_SNAPSHOT next;
        BOOLEAN ok;
        BOOLEAN shouldNotify = FALSE;
        PVOID classData;

        timeout.QuadPart = -((LONGLONG)BIXI_POLL_INTERVAL_MS * 10000LL);
        KeWaitForSingleObject(&ext->WakeEvent, Executive, KernelMode, FALSE, &timeout);
        if (ext->StopThread) {
            break;
        }

        ok = BixiPollPack(ext, &next);
        if (ok) {
            KIRQL irql = KeAcquireSpinLockRaiseToDpc(&ext->Lock);
            ULONG prevState = ext->Snap.PowerState;
            ULONG prevCap   = ext->Snap.RemCapMwh;

            ext->Snap = next;
            ext->FailStreak = 0;

            if (ext->NotifyEnabled) {
                if (next.PowerState != ext->NotifyCriteria.PowerState ||
                    next.RemCapMwh < ext->NotifyCriteria.LowCapacity ||
                    next.RemCapMwh > ext->NotifyCriteria.HighCapacity) {
                    ext->NotifyEnabled = FALSE;
                    shouldNotify = TRUE;
                }
            } else if (next.PowerState != prevState || next.RemCapMwh != prevCap) {
                shouldNotify = TRUE;
            }
            KeReleaseSpinLock(&ext->Lock, irql);

            ext->PollCount++;
            /* Log first 4 polls, then every 30 polls (~1 min) to keep log compact */
            if (ext->PollCount <= 4 || (ext->PollCount % 30U) == 0) {
                BixiBatLogFile(
                    ext,
                    "poll#%u cells=0x%x soc=%u%% rm=%u/%u mWh V=%u mV rate=%d mW st=0x%x T=%u.%uC "
                    "[M:%u mV %d mA %u/%u mAh] [S:%u mV %d mA %u/%u mAh]\r\n",
                    ext->PollCount,
                    (unsigned)next.ValidCells,
                    (unsigned)next.SocPct,
                    (unsigned)next.RemCapMwh,
                    (unsigned)next.FullChargeCapMwh,
                    (unsigned)next.VoltageMv,
                    (int)next.RateMw,
                    (unsigned)next.PowerState,
                    (unsigned)((next.Temp01K >= 2731U) ? (next.Temp01K - 2731U) / 10U : 0U),
                    (unsigned)((next.Temp01K >= 2731U) ? (next.Temp01K - 2731U) % 10U : 0U),
                    (unsigned)next.Main.VoltageMv, (int)next.Main.CurrentMa,
                    (unsigned)next.Main.RmMah, (unsigned)next.Main.FccMah,
                    (unsigned)next.Sub.VoltageMv, (int)next.Sub.CurrentMa,
                    (unsigned)next.Sub.RmMah, (unsigned)next.Sub.FccMah);
            }

            classData = ext->ClassData;
            if (shouldNotify && classData != NULL) {
                BatteryClassStatusNotify(classData);
            }
        } else {
            ext->FailStreak++;
            if (ext->FailStreak <= 3 || (ext->FailStreak % 30U) == 0) {
                BixiBatLogFile(
                    ext,
                    "poll failed (streak=%u), holding last valid snapshot\r\n",
                    (unsigned)ext->FailStreak);
            }
        }
    }

    BixiBatLogFile(ext, "poll thread exiting\r\n");
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* =========================================================================
 * Windows Battery Miniclass Callbacks (BATTC.SYS)
 * ========================================================================= */

static NTSTATUS BixiBatQueryTag(PVOID Context, PULONG BatteryTag) {
    BIXI_BAT_EXT *ext = (BIXI_BAT_EXT *)Context;
    KIRQL irql;
    ULONG tag;

    if (ext == NULL || BatteryTag == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    irql = KeAcquireSpinLockRaiseToDpc(&ext->Lock);
    tag = ext->Started ? ext->BatteryTag : BATTERY_TAG_INVALID;
    KeReleaseSpinLock(&ext->Lock, irql);

    *BatteryTag = tag;
    return (tag != BATTERY_TAG_INVALID) ? STATUS_SUCCESS : STATUS_NO_SUCH_DEVICE;
}

static NTSTATUS BixiBatCopyOut(
    const void *src,
    ULONG srcLen,
    PVOID dst,
    ULONG dstLen,
    PULONG returnedLen)
{
    *returnedLen = srcLen;
    if (dstLen < srcLen) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    if (dst == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    BixiMemCopy(dst, src, srcLen);
    return STATUS_SUCCESS;
}

static NTSTATUS BixiBatQueryInformation(
    PVOID Context,
    ULONG BatteryTag,
    BATTERY_QUERY_INFORMATION_LEVEL Level,
    LONG AtRate,
    PVOID Buffer,
    ULONG BufferLength,
    PULONG ReturnedLength)
{
    BIXI_BAT_EXT *ext = (BIXI_BAT_EXT *)Context;
    BIXI_PACK_SNAPSHOT snap;
    KIRQL irql;
    ULONG tag;

    if (ext == NULL || ReturnedLength == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    irql = KeAcquireSpinLockRaiseToDpc(&ext->Lock);
    tag  = ext->BatteryTag;
    snap = ext->Snap;
    KeReleaseSpinLock(&ext->Lock, irql);

    if (BatteryTag == BATTERY_TAG_INVALID || BatteryTag != tag) {
        *ReturnedLength = 0;
        return STATUS_NO_SUCH_DEVICE;
    }

    switch (Level) {
    case BatteryInformation: {
        BATTERY_INFORMATION info;
        BixiMemZero(&info, sizeof(info));
        info.Capabilities        = BATTERY_SYSTEM_BATTERY;
        info.Technology          = 1; /* Secondary rechargeable */
        info.Chemistry[0]        = 'L';
        info.Chemistry[1]        = 'I';
        info.Chemistry[2]        = 'O';
        info.Chemistry[3]        = 'N';
        info.DesignedCapacity    = snap.DesignCapMwh;
        info.FullChargedCapacity = snap.FullChargeCapMwh;
        info.DefaultAlert1       = snap.DesignCapMwh / 20U; /* 5% */
        info.DefaultAlert2       = snap.DesignCapMwh / 10U; /* 10% */
        info.CriticalBias        = 0;
        info.CycleCount          = snap.CycleCount;
        return BixiBatCopyOut(&info, sizeof(info), Buffer, BufferLength, ReturnedLength);
    }

    case BatteryGranularityInformation: {
        BATTERY_REPORTING_SCALE scale;
        scale.Granularity = 10; /* 10 mWh resolution */
        scale.Capacity    = snap.FullChargeCapMwh;
        return BixiBatCopyOut(&scale, sizeof(scale), Buffer, BufferLength, ReturnedLength);
    }

    case BatteryTemperature: {
        ULONG temp = snap.Temp01K;
        return BixiBatCopyOut(&temp, sizeof(temp), Buffer, BufferLength, ReturnedLength);
    }

    case BatteryEstimatedTime: {
        ULONG seconds = BATTERY_UNKNOWN_TIME;
        LONG drainRate = (AtRate != 0) ? AtRate : snap.RateMw;
        if (drainRate < -50 && ((AtRate != 0) || (snap.PowerState & BATTERY_DISCHARGING))) {
            uint64_t s = ((uint64_t)snap.RemCapMwh * 3600ULL) / (uint64_t)(-drainRate);
            if (s > 86400ULL * 14ULL) {
                s = 86400ULL * 14ULL;
            }
            seconds = (ULONG)s;
        }
        return BixiBatCopyOut(&seconds, sizeof(seconds), Buffer, BufferLength, ReturnedLength);
    }

    case BatteryDeviceName: {
        static const WCHAR kDevName[] = u"MIX Flip 2 Dual-Cell";
        return BixiBatCopyOut(kDevName, (ULONG)sizeof(kDevName), Buffer, BufferLength, ReturnedLength);
    }

    case BatteryManufactureDate: {
        BATTERY_MANUFACTURE_DATE mdate;
        mdate.Day   = 1;
        mdate.Month = 5;
        mdate.Year  = 2025;
        return BixiBatCopyOut(&mdate, sizeof(mdate), Buffer, BufferLength, ReturnedLength);
    }

    case BatteryManufactureName: {
        static const WCHAR kMfgName[] = u"Xiaomi / TI BQ27Z561";
        return BixiBatCopyOut(kMfgName, (ULONG)sizeof(kMfgName), Buffer, BufferLength, ReturnedLength);
    }

    case BatteryUniqueID: {
        static const WCHAR kUid[] = u"BIXI-BQ27Z561-DUAL";
        return BixiBatCopyOut(kUid, (ULONG)sizeof(kUid), Buffer, BufferLength, ReturnedLength);
    }

    case BatterySerialNumber: {
        static const WCHAR kSerial[] = u"O8-5165MAH";
        return BixiBatCopyOut(kSerial, (ULONG)sizeof(kSerial), Buffer, BufferLength, ReturnedLength);
    }

    default:
        *ReturnedLength = 0;
        return STATUS_INVALID_PARAMETER;
    }
}

static NTSTATUS BixiBatSetInformation(
    PVOID Context,
    ULONG BatteryTag,
    BATTERY_SET_INFORMATION_LEVEL Level,
    PVOID Buffer)
{
    BIXI_BAT_EXT *ext = (BIXI_BAT_EXT *)Context;
    KIRQL irql;
    ULONG tag;

    if (ext == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    irql = KeAcquireSpinLockRaiseToDpc(&ext->Lock);
    tag  = ext->BatteryTag;
    KeReleaseSpinLock(&ext->Lock, irql);

    if (BatteryTag == BATTERY_TAG_INVALID || BatteryTag != tag) {
        return STATUS_NO_SUCH_DEVICE;
    }
    if (Level == BatteryChargingSource) {
        return (Buffer != NULL) ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
    }
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS BixiBatQueryStatus(
    PVOID Context,
    ULONG BatteryTag,
    PBATTERY_STATUS BatteryStatus)
{
    BIXI_BAT_EXT *ext = (BIXI_BAT_EXT *)Context;
    BIXI_PACK_SNAPSHOT snap;
    KIRQL irql;
    ULONG tag;

    if (ext == NULL || BatteryStatus == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    irql = KeAcquireSpinLockRaiseToDpc(&ext->Lock);
    tag  = ext->BatteryTag;
    snap = ext->Snap;
    KeReleaseSpinLock(&ext->Lock, irql);

    if (BatteryTag == BATTERY_TAG_INVALID || BatteryTag != tag) {
        return STATUS_NO_SUCH_DEVICE;
    }

    BatteryStatus->PowerState = snap.PowerState;
    BatteryStatus->Capacity   = snap.RemCapMwh;
    BatteryStatus->Voltage    = snap.VoltageMv;
    BatteryStatus->Rate       = snap.RateMw;
    return STATUS_SUCCESS;
}

static NTSTATUS BixiBatSetStatusNotify(
    PVOID Context,
    ULONG BatteryTag,
    PBATTERY_NOTIFY BatteryNotify)
{
    BIXI_BAT_EXT *ext = (BIXI_BAT_EXT *)Context;
    KIRQL irql;

    if (ext == NULL || BatteryNotify == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    irql = KeAcquireSpinLockRaiseToDpc(&ext->Lock);
    if (BatteryTag == BATTERY_TAG_INVALID || BatteryTag != ext->BatteryTag) {
        KeReleaseSpinLock(&ext->Lock, irql);
        return STATUS_NO_SUCH_DEVICE;
    }
    ext->NotifyCriteria = *BatteryNotify;
    ext->NotifyEnabled  = TRUE;
    KeReleaseSpinLock(&ext->Lock, irql);
    return STATUS_SUCCESS;
}

static NTSTATUS BixiBatDisableStatusNotify(PVOID Context) {
    BIXI_BAT_EXT *ext = (BIXI_BAT_EXT *)Context;
    KIRQL irql;

    if (ext == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    irql = KeAcquireSpinLockRaiseToDpc(&ext->Lock);
    ext->NotifyEnabled = FALSE;
    KeReleaseSpinLock(&ext->Lock, irql);
    return STATUS_SUCCESS;
}

/* =========================================================================
 * WDM IRP Dispatchers & PnP Lifecycle
 * ========================================================================= */

static NTSTATUS BixiBatSyncCompletion(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID Context) {
    UNREFERENCED_PARAMETER(DeviceObject);
    UNREFERENCED_PARAMETER(Irp);
    KeSetEvent((PKEVENT)Context, IO_NO_INCREMENT, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

static NTSTATUS BixiBatForwardSync(BIXI_BAT_EXT *ext, PIRP Irp) {
    KEVENT ev;
    NTSTATUS st;

    KeInitializeEvent(&ev, NotificationEvent, FALSE);
    IoCopyCurrentIrpStackLocationToNext(Irp);
    IoSetCompletionRoutine(Irp, BixiBatSyncCompletion, &ev, TRUE, TRUE, TRUE);
    st = IoCallDriver(ext->LowerDevice, Irp);
    if (st == STATUS_PENDING) {
        KeWaitForSingleObject(&ev, Executive, KernelMode, FALSE, NULL);
        st = Irp->IoStatus.Status;
    }
    return st;
}

static VOID BixiBatStopHardware(BIXI_BAT_EXT *ext) {
    PVOID classData;

    ext->Started = FALSE;

    if (ext->ThreadObj != NULL) {
        ext->StopThread = 1;
        KeSetEvent(&ext->WakeEvent, IO_NO_INCREMENT, FALSE);
        KeWaitForSingleObject(ext->ThreadObj, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(ext->ThreadObj);
        ext->ThreadObj = NULL;
    }

    KeWaitForSingleObject(&ext->ClassInitLock, Executive, KernelMode, FALSE, NULL);
    classData = ext->ClassData;
    ext->ClassData = NULL;
    if (classData != NULL) {
        BatteryClassUnload(classData);
    }
    KeSetEvent(&ext->ClassInitLock, IO_NO_INCREMENT, FALSE);

    if (ext->TlmmBase != NULL) {
        MmUnmapIoSpace((PVOID)ext->TlmmBase, BIXI_TLMM_WINDOW_SIZE);
        ext->TlmmBase = NULL;
    }
}

static NTSTATUS BixiBatStartDevice(BIXI_BAT_EXT *ext) {
    PHYSICAL_ADDRESS pa;
    HANDLE hThread = NULL;
    NTSTATUS st;

    if (ext->TlmmBase == NULL) {
        pa.QuadPart = (LONGLONG)BIXI_TLMM_WINDOW_PA;
        ext->TlmmBase = (volatile uint8_t *)MmMapIoSpace(pa, BIXI_TLMM_WINDOW_SIZE, MmNonCached);
        if (ext->TlmmBase == NULL) {
            DbgPrint("[BixiBattery] MmMapIoSpace(TLMM 0x%llx) failed\n",
                     (unsigned long long)BIXI_TLMM_WINDOW_PA);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }

    ext->CntFrqHz = BixiReadCntfrq();
    ext->Started  = TRUE;

    /*
     * Defer initial BQ27Z561 I2C probe, BatteryClassInitializeDevice(V1_1), and
     * write-through file logging to BixiBatPollThread so IRP_MN_START_DEVICE
     * completes cleanly on the PnP thread stack in <1 ms with zero re-entrancy.
     */
    if (ext->ThreadObj == NULL) {
        ext->StopThread = 0;
        KeInitializeEvent(&ext->WakeEvent, SynchronizationEvent, FALSE);
        st = PsCreateSystemThread(
            &hThread,
            THREAD_ALL_ACCESS,
            NULL,
            NULL,
            NULL,
            BixiBatPollThread,
            ext);
        if (NT_SUCCESS(st)) {
            st = ObReferenceObjectByHandle(
                hThread,
                THREAD_ALL_ACCESS,
                NULL,
                KernelMode,
                &ext->ThreadObj,
                NULL);
            ZwClose(hThread);
            if (!NT_SUCCESS(st)) {
                ext->ThreadObj = NULL;
            }
        } else {
            DbgPrint("[BixiBattery] PsCreateSystemThread failed: 0x%08X\n", (unsigned)st);
            BixiBatStopHardware(ext);
            return st;
        }
    }

    return STATUS_SUCCESS;
}

static NTSTATUS BixiBatCreateClose(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
    UNREFERENCED_PARAMETER(DeviceObject);
    Irp->IoStatus.Status      = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS BixiBatDeviceControl(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
    BIXI_BAT_EXT *ext = (BIXI_BAT_EXT *)DeviceObject->DeviceExtension;
    NTSTATUS st = STATUS_NOT_SUPPORTED;

    /*
     * Serialize with BatteryClassInitializeDevice / BatteryClassUnload just like
     * Microsoft SimBatt's ClassInitLock so IOCTLs from CAD.sys arriving during
     * device interface activation never observe ext->ClassData == NULL.
     */
    KeWaitForSingleObject(&ext->ClassInitLock, Executive, KernelMode, FALSE, NULL);
    if (ext->ClassData != NULL) {
        st = BatteryClassIoctl(ext->ClassData, Irp);
    }
    KeSetEvent(&ext->ClassInitLock, IO_NO_INCREMENT, FALSE);

    if (st != STATUS_NOT_SUPPORTED) {
        return st;
    }

    /*
     * CRITICAL: NEVER forward unhandled IRP_MJ_DEVICE_CONTROL (e.g. CAD.sys
     * IOCTL_BATTERY_CHARGING_SOURCE_CHANGE 0x00294050) down to ACPI.sys PDO!
     * ACPI.sys ignores non-ACPI IOCTLs and completes them with Irp->IoStatus.Status
     * untouched (STATUS_SUCCESS), causing CAD.sys's completion routine to re-issue
     * synchronously in an infinite recursion -> BSOD 0x2B (PANIC_STACK_SWITCH).
     * Complete directly with STATUS_NOT_SUPPORTED (matching Microsoft SimBatt).
     */
    Irp->IoStatus.Status      = STATUS_NOT_SUPPORTED;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS BixiBatPnp(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
    BIXI_BAT_EXT *ext = (BIXI_BAT_EXT *)DeviceObject->DeviceExtension;
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS st;

    switch (sp->MinorFunction) {
    case IRP_MN_START_DEVICE:
        st = BixiBatForwardSync(ext, Irp);
        if (NT_SUCCESS(st)) {
            st = BixiBatStartDevice(ext);
        }
        Irp->IoStatus.Status = st;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return st;

    case IRP_MN_QUERY_STOP_DEVICE:
    case IRP_MN_CANCEL_STOP_DEVICE:
    case IRP_MN_QUERY_REMOVE_DEVICE:
    case IRP_MN_CANCEL_REMOVE_DEVICE:
        Irp->IoStatus.Status = STATUS_SUCCESS;
        IoSkipCurrentIrpStackLocation(Irp);
        return IoCallDriver(ext->LowerDevice, Irp);

    case IRP_MN_STOP_DEVICE:
        BixiBatStopHardware(ext);
        Irp->IoStatus.Status = STATUS_SUCCESS;
        IoSkipCurrentIrpStackLocation(Irp);
        return IoCallDriver(ext->LowerDevice, Irp);

    case IRP_MN_SURPRISE_REMOVAL:
        BixiBatStopHardware(ext);
        Irp->IoStatus.Status = STATUS_SUCCESS;
        IoSkipCurrentIrpStackLocation(Irp);
        return IoCallDriver(ext->LowerDevice, Irp);

    case IRP_MN_REMOVE_DEVICE: {
        PDEVICE_OBJECT lower = ext->LowerDevice;
        BixiBatStopHardware(ext);
        Irp->IoStatus.Status = STATUS_SUCCESS;
        IoSkipCurrentIrpStackLocation(Irp);
        st = IoCallDriver(lower, Irp);
        IoDetachDevice(lower);
        IoDeleteDevice(DeviceObject);
        return st;
    }

    default:
        IoSkipCurrentIrpStackLocation(Irp);
        return IoCallDriver(ext->LowerDevice, Irp);
    }
}

static NTSTATUS BixiBatPower(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
    BIXI_BAT_EXT *ext = (BIXI_BAT_EXT *)DeviceObject->DeviceExtension;
    PoStartNextPowerIrp(Irp);
    IoSkipCurrentIrpStackLocation(Irp);
    return PoCallDriver(ext->LowerDevice, Irp);
}

static NTSTATUS BixiBatSystemControl(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
    BIXI_BAT_EXT *ext = (BIXI_BAT_EXT *)DeviceObject->DeviceExtension;
    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(ext->LowerDevice, Irp);
}

static NTSTATUS BixiBatAddDevice(PDRIVER_OBJECT DriverObject, PDEVICE_OBJECT PhysicalDeviceObject) {
    PDEVICE_OBJECT fdo = NULL;
    BIXI_BAT_EXT *ext;
    NTSTATUS st;

    st = IoCreateDevice(
        DriverObject,
        sizeof(BIXI_BAT_EXT),
        NULL,
        FILE_DEVICE_BATTERY,
        FILE_DEVICE_SECURE_OPEN,
        FALSE,
        &fdo);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    ext = (BIXI_BAT_EXT *)fdo->DeviceExtension;
    BixiMemZero(ext, sizeof(*ext));
    KeInitializeSpinLock(&ext->Lock);
    KeInitializeEvent(&ext->ClassInitLock, SynchronizationEvent, TRUE);
    ext->Fdo        = fdo;
    ext->Pdo        = PhysicalDeviceObject;
    ext->BatteryTag = 1U;
    BixiInitDefaultSnapshot(&ext->Snap);

    ext->LowerDevice = IoAttachDeviceToDeviceStack(fdo, PhysicalDeviceObject);
    if (ext->LowerDevice == NULL) {
        IoDeleteDevice(fdo);
        return STATUS_NO_SUCH_DEVICE;
    }

    fdo->Flags |= DO_BUFFERED_IO | DO_POWER_PAGABLE;
    fdo->Flags &= ~DO_DEVICE_INITIALIZING;

    DbgPrint("[BixiBattery] AddDevice OK (FDO=%p PDO=%p)\n", fdo, PhysicalDeviceObject);
    return STATUS_SUCCESS;
}

static VOID BixiBatUnload(PDRIVER_OBJECT DriverObject) {
    UNREFERENCED_PARAMETER(DriverObject);
    DbgPrint("[BixiBattery] DriverUnload\n");
}

NTSTATUS NTAPI DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath) {
    UNREFERENCED_PARAMETER(RegistryPath);

    DriverObject->DriverExtension->AddDevice            = BixiBatAddDevice;
    DriverObject->DriverUnload                          = BixiBatUnload;
    DriverObject->MajorFunction[IRP_MJ_CREATE]          = BixiBatCreateClose;
    DriverObject->MajorFunction[IRP_MJ_CLOSE]           = BixiBatCreateClose;
    DriverObject->MajorFunction[IRP_MJ_CLEANUP]         = BixiBatCreateClose;
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL]  = BixiBatDeviceControl;
    DriverObject->MajorFunction[IRP_MJ_PNP]             = BixiBatPnp;
    DriverObject->MajorFunction[IRP_MJ_POWER]           = BixiBatPower;
    DriverObject->MajorFunction[IRP_MJ_SYSTEM_CONTROL]  = BixiBatSystemControl;

    DbgPrint("[BixiBattery] DriverEntry v0.4.5 (Dual-Cell TI BQ27Z561 3900+1265 mAh, anchor=%p)\n",
             g_BixiBatRelocAnchor);
    return STATUS_SUCCESS;
}
