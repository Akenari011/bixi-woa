/*
 * modem_tz_rpmh.c — SM8750 TrustZone SCM (PAS + HYP_ASSIGN + WaitQ),
 * AOSS QMP Mailbox, RPMh CMD_DB/RSC DRV2 Voter, and MDT+ELF32 Firmware Loader.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "bixi_modem.h"

/* ---- ARM64 Barriers & Cache Maintenance ---- */
static __inline VOID
BmDsbSy(VOID)
{
    __asm__ volatile("dsb sy" ::: "memory");
}

VOID
BmCacheCleanInvalidate(const VOID *Va, SIZE_T Len)
{
    ULONG_PTR p = ((ULONG_PTR)Va) & ~(ULONG_PTR)63;
    ULONG_PTR end = (ULONG_PTR)Va + Len;
    while (p < end) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
        p += 64;
    }
    BmDsbSy();
}

/* ---- TrustZone SCM (SM8750 64-bit SIP Fast/Std + WaitQ) ---- */
#define SCM_64                  (1ULL << 30)
#define SCM_SIP                 (2ULL << 24)
#define SCM_FAST                (1ULL << 31)
#define SCM_CALL(svc, cmd)      (((ULONGLONG)(svc) << 8) | (ULONGLONG)(cmd))

#define SCM_PAS_INIT_IMAGE      SCM_CALL(0x02, 0x01)
#define SCM_PAS_MEM_SETUP       SCM_CALL(0x02, 0x02)
#define SCM_PAS_AUTH_AND_RESET  SCM_CALL(0x02, 0x05)
#define SCM_PAS_SHUTDOWN        SCM_CALL(0x02, 0x06)
#define SCM_PAS_IS_SUPPORTED    SCM_CALL(0x02, 0x07)
#define SCM_MP_ASSIGN           SCM_CALL(0x0C, 0x16)
#define SCM_MP_ASSIGN_ARGINFO   0x1117ULL

#define SCM_WAITQ_SLEEP         2LL
#define SCM_WAITQ_WAKE          3LL
#define SCM_WAITQ_ACK           SCM_CALL(0x24, 0x01)
#define SCM_WAITQ_RESUME        SCM_CALL(0x24, 0x02)
#define SCM_WAITQ_GET           SCM_CALL(0x24, 0x03)

#define TZ_HDR_SLOT_SZ          0x10000UL /* 64 KiB per slot: [0]=dtb/ipa, [1]=modem, [2]=hyp_assign */
#define TZ_HDR_SLOTS            3UL

static BM_LOCK    gTzLock;
static BOOLEAN    gTzLockInit = FALSE;
static PUCHAR     gTzBufVa = NULL;
static ULONGLONG  gTzBufPa = 0;

static BOOLEAN
TzEnsureScratch(VOID)
{
    PHYSICAL_ADDRESS low, high, boundary;
    if (gTzBufVa != NULL) return TRUE;
    low.QuadPart = 0;
    high.QuadPart = 0xFFFFFFFFULL;
    boundary.QuadPart = 0;
    gTzBufVa = (PUCHAR)MmAllocateContiguousNodeMemory(
        TZ_HDR_SLOT_SZ * TZ_HDR_SLOTS, low, high, boundary,
        PAGE_READWRITE, MM_ANY_NODE_OK);
    if (!gTzBufVa) {
        high.QuadPart = 0xFFFFFFFFFULL;
        gTzBufVa = (PUCHAR)MmAllocateContiguousNodeMemory(
            TZ_HDR_SLOT_SZ * TZ_HDR_SLOTS, low, high, boundary,
            PAGE_READWRITE, MM_ANY_NODE_OK);
    }
    if (!gTzBufVa) {
        BmLog("TZ: failed to allocate 192 KiB contiguous scratch");
        return FALSE;
    }
    RtlZeroMemory(gTzBufVa, TZ_HDR_SLOT_SZ * TZ_HDR_SLOTS);
    gTzBufPa = (ULONGLONG)MmGetPhysicalAddress(gTzBufVa).QuadPart;
    BmCacheCleanInvalidate(gTzBufVa, TZ_HDR_SLOT_SZ * TZ_HDR_SLOTS);
    BmLog("TZ: scratch pa=0x%llx sz=0x%x (3 slots)", gTzBufPa, TZ_HDR_SLOT_SZ * TZ_HDR_SLOTS);
    return TRUE;
}

static LONG
TzWaitqPoll(ULONG WantQueue)
{
    for (ULONG ms = 0; ms < 5000; ms++) {
        ULONGLONG more = 0;
        do {
            register ULONGLONG x0 __asm__("x0") = SCM_WAITQ_GET | SCM_SIP | SCM_64 | SCM_FAST;
            register ULONGLONG x1 __asm__("x1") = 0;
            register ULONGLONG x2 __asm__("x2") = 0;
            register ULONGLONG x3 __asm__("x3") = 0;
            __asm__ volatile("smc #0"
                : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
                :
                : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
                  "x12", "x13", "x14", "x15", "x16", "x17", "memory", "cc");
            if (x0 != 0) return -1;
            more = x3;
            if (x2 == 0) break;
            if ((ULONG)x1 == WantQueue) return 0;
        } while (more != 0);
        BmSleepMs(1);
    }
    return -1;
}

static LONG
TzSmcCall(ULONGLONG Fn, ULONGLONG ArgInfo, ULONGLONG A0, ULONGLONG A1,
          ULONGLONG A2, ULONGLONG A3, ULONGLONG *Res1Out)
{
    ULONGLONG x0 = Fn | SCM_SIP | SCM_64;
    ULONGLONG x1 = ArgInfo, x2 = A0, x3 = A1, x4 = A2, x5 = A3, x6 = 0;
    ULONG ebusy = 0;

    for (ULONG tries = 0; tries < 2000; tries++) {
        register ULONGLONG rx0 __asm__("x0") = x0;
        register ULONGLONG rx1 __asm__("x1") = x1;
        register ULONGLONG rx2 __asm__("x2") = x2;
        register ULONGLONG rx3 __asm__("x3") = x3;
        register ULONGLONG rx4 __asm__("x4") = x4;
        register ULONGLONG rx5 __asm__("x5") = x5;
        register ULONGLONG rx6 __asm__("x6") = x6;
        register ULONGLONG rx7 __asm__("x7") = 0;

        __asm__ volatile("smc #0"
            : "+r"(rx0), "+r"(rx1), "+r"(rx2), "+r"(rx3),
              "+r"(rx4), "+r"(rx5), "+r"(rx6), "+r"(rx7)
            :
            : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15",
              "x16", "x17", "memory", "cc");

        if (rx0 == 1ULL) {
            /* Interrupted: resume with same session token in x6 */
            x0 = 1ULL;
            x6 = rx6;
            BmSleepMs(1);
            continue;
        }

        LONGLONG sr0 = ((rx0 >> 32) == 0) ? (LONGLONG)(LONG)rx0 : (LONGLONG)rx0;

        if (sr0 == SCM_WAITQ_WAKE) {
            x0 = SCM_WAITQ_ACK | SCM_SIP | SCM_64;
            x1 = 1ULL;
            x2 = rx2;
            x3 = x4 = x5 = x6 = 0;
            continue;
        }
        if (sr0 == SCM_WAITQ_SLEEP) {
            if (TzWaitqPoll((ULONG)rx1) == 0) {
                x0 = SCM_WAITQ_RESUME | SCM_SIP | SCM_64;
                x1 = 1ULL;
                x2 = rx2;
                x3 = x4 = x5 = x6 = 0;
                continue;
            }
            if (Res1Out) *Res1Out = rx1;
            return -110;
        }
        if ((sr0 == -12LL && ebusy < 120) || sr0 == -3145800LL) {
            if (sr0 == -12LL) ebusy++;
            x0 = Fn | SCM_SIP | SCM_64;
            x1 = ArgInfo;
            x2 = A0; x3 = A1; x4 = A2; x5 = A3; x6 = 0;
            BmSleepMs(sr0 == -12LL ? 30 : 1);
            continue;
        }

        if (Res1Out) *Res1Out = rx1;
        return (LONG)sr0;
    }

    if (Res1Out) *Res1Out = 0;
    return -110;
}

LONG
BmTzPasIsSupported(ULONG PasId, ULONGLONG *Res1Out)
{
    LONG rc;
    BmLockAcquire(&gTzLock);
    rc = TzSmcCall(SCM_PAS_IS_SUPPORTED, 1ULL, PasId, 0, 0, 0, Res1Out);
    BmLockRelease(&gTzLock);
    return rc;
}

LONG
BmTzPasInitImage(ULONG PasId, ULONGLONG HdrPa, ULONGLONG *Res1Out)
{
    LONG rc;
    BmLockAcquire(&gTzLock);
    rc = TzSmcCall(SCM_PAS_INIT_IMAGE, 2ULL | (2ULL << 6), PasId, HdrPa, 0, 0, Res1Out);
    BmLockRelease(&gTzLock);
    return rc;
}

LONG
BmTzPasMemSetup(ULONG PasId, ULONGLONG Phys, ULONGLONG Size, ULONGLONG *Res1Out)
{
    LONG rc;
    BmLockAcquire(&gTzLock);
    rc = TzSmcCall(SCM_PAS_MEM_SETUP, 3ULL, PasId, Phys, Size, 0, Res1Out);
    BmLockRelease(&gTzLock);
    return rc;
}

LONG
BmTzPasAuthReset(ULONG PasId, ULONGLONG *Res1Out)
{
    LONG rc;
    BmLockAcquire(&gTzLock);
    rc = TzSmcCall(SCM_PAS_AUTH_AND_RESET, 1ULL, PasId, 0, 0, 0, Res1Out);
    BmLockRelease(&gTzLock);
    return rc;
}

LONG
BmTzPasShutdown(ULONG PasId, ULONGLONG *Res1Out)
{
    LONG rc;
    BmLockAcquire(&gTzLock);
    rc = TzSmcCall(SCM_PAS_SHUTDOWN, 1ULL, PasId, 0, 0, 0, Res1Out);
    BmLockRelease(&gTzLock);
    return rc;
}

typedef struct _TZ_ASSIGN_MEM {
    ULONGLONG Addr;
    ULONGLONG Size;
} TZ_ASSIGN_MEM;

typedef struct _TZ_ASSIGN_PERM {
    ULONG Vmid;
    ULONG Perm;
    ULONGLONG Context;
    ULONG ContextSize;
    ULONG Pad;
} TZ_ASSIGN_PERM;

static LONG
TzAssignRaw(ULONGLONG RegionPa, ULONGLONG RegionSz,
            const ULONG *SrcVmids, ULONG SrcCnt,
            const ULONG *DstVmids, const ULONG *DstPerms, ULONG DstCnt,
            ULONGLONG *Res1Out)
{
    PUCHAR va;
    ULONGLONG pa, srcPa, memPa, dstPa, extPa;
    TZ_ASSIGN_MEM mem;
    TZ_ASSIGN_PERM dst[4];
    ULONGLONG ext[7];
    LONG rc;

    if (Res1Out) *Res1Out = 0;
    if (RegionSz == 0 || SrcCnt == 0 || SrcCnt > 4 || DstCnt == 0 || DstCnt > 4) return -1;

    BmLockAcquire(&gTzLock);
    if (!TzEnsureScratch()) {
        BmLockRelease(&gTzLock);
        return -12;
    }

    va = gTzBufVa + (TZ_HDR_SLOT_SZ * 2); /* slot 2 reserved exclusively for HYP_ASSIGN */
    pa = gTzBufPa + (TZ_HDR_SLOT_SZ * 2);
    srcPa = pa + 0x000ULL;
    memPa = pa + 0x040ULL;
    dstPa = pa + 0x080ULL;
    extPa = pa + 0x100ULL;

    RtlZeroMemory(va, 0x200);
    RtlCopyMemory(va + 0x000, SrcVmids, SrcCnt * sizeof(ULONG));

    mem.Addr = RegionPa;
    mem.Size = RegionSz;
    RtlCopyMemory(va + 0x040, &mem, sizeof(mem));

    RtlZeroMemory(dst, sizeof(dst));
    for (ULONG i = 0; i < DstCnt; i++) {
        dst[i].Vmid = DstVmids[i];
        dst[i].Perm = DstPerms[i];
    }
    RtlCopyMemory(va + 0x080, dst, DstCnt * sizeof(TZ_ASSIGN_PERM));

    RtlZeroMemory(ext, sizeof(ext));
    ext[0] = (ULONGLONG)SrcCnt * sizeof(ULONG);
    ext[1] = dstPa;
    ext[2] = (ULONGLONG)DstCnt * sizeof(TZ_ASSIGN_PERM);
    ext[3] = 0;
    RtlCopyMemory(va + 0x100, ext, sizeof(ext));

    BmCacheCleanInvalidate(va, 0x200);
    rc = TzSmcCall(SCM_MP_ASSIGN, SCM_MP_ASSIGN_ARGINFO, memPa, sizeof(mem), srcPa, extPa, Res1Out);
    BmLockRelease(&gTzLock);
    return rc;
}

LONG
BmTzAssignMem(ULONGLONG Phys, ULONGLONG Size, ULONG PeerVmid, BOOLEAN Shared, ULONGLONG *Res1Out)
{
    ULONG src[1] = { BIXI_VMID_HLOS };
    /* Match qcom_q6v5_pas.ko & HackiOS SM8750: both shared and exclusive MSS_MSA use PERM_RW (6u) */
    ULONG dstV[2] = { Shared ? BIXI_VMID_HLOS : PeerVmid, PeerVmid };
    ULONG dstP[2] = { BIXI_PERM_RW, BIXI_PERM_RW };
    return TzAssignRaw(Phys, Size, src, 1, dstV, dstP, Shared ? 2u : 1u, Res1Out);
}

LONG
BmTzUnassignMem(ULONGLONG Phys, ULONGLONG Size, ULONG PeerVmid, BOOLEAN Shared, ULONGLONG *Res1Out)
{
    ULONG src[2];
    ULONG srcCnt;
    ULONG dstV[1] = { BIXI_VMID_HLOS };
    ULONG dstP[1] = { BIXI_PERM_RW };

    if (Shared) {
        src[0] = BIXI_VMID_HLOS;
        src[1] = PeerVmid;
        srcCnt = 2;
    } else {
        src[0] = PeerVmid;
        srcCnt = 1;
    }
    return TzAssignRaw(Phys, Size, src, srcCnt, dstV, dstP, 1, Res1Out);
}

/* ---- AOSS QMP Mailbox (0x0C300000 + IPCC 0x0040600C) ---- */
#define AOP_UP                  0x0000FFFFUL
#define AOP_MSG_BYTES           96UL

static BOOLEAN
AopRing(volatile ULONG *Box, volatile ULONG *Bell, ULONG Off, ULONG Want)
{
    BmDsbSy();
    WRITE_REGISTER_ULONG(Bell, (IPCC_CLIENT_AOP << 16) | 0u);
    for (ULONG i = 0; i < 200; i++) {
        if (READ_REGISTER_ULONG(Box + Off / 4) == Want) return TRUE;
        BmSleepMs(1);
    }
    return READ_REGISTER_ULONG(Box + Off / 4) == Want;
}

BOOLEAN
BmAossSendMsg(const CHAR *Msg)
{
    PHYSICAL_ADDRESS pa;
    volatile ULONG *box = NULL, *bell = NULL;
    ULONG buf[AOP_MSG_BYTES / 4];
    ULONG size, at, i;
    BOOLEAN ok = FALSE;

    pa.QuadPart = (LONGLONG)BIXI_AOSS_QMP_PHYS;
    box = (volatile ULONG *)MmMapIoSpaceEx(pa, BIXI_AOSS_QMP_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    pa.QuadPart = (LONGLONG)(BIXI_IPCC_MPROC_PHYS + IPCC_REG_SEND);
    bell = (volatile ULONG *)MmMapIoSpaceEx(pa, sizeof(ULONG), PAGE_READWRITE | PAGE_NOCACHE);
    if (!box || !bell) goto done;

    if (READ_REGISTER_ULONG(box + 0) != 0x4D41494Cu || READ_REGISTER_ULONG(box + 1) != 1u) {
        BmLog("AOSS: bad magic 0x%x / ver %u", READ_REGISTER_ULONG(box), READ_REGISTER_ULONG(box + 1));
        goto done;
    }
    size = READ_REGISTER_ULONG(box + 0x34 / 4);
    at   = READ_REGISTER_ULONG(box + 0x38 / 4);
    if (size < AOP_MSG_BYTES + 4 || (at & 3) || at < 0x3C || at + size > 0x400) {
        BmLog("AOSS: bad mbox geometry at=0x%x size=0x%x", at, size);
        goto done;
    }

    if (READ_REGISTER_ULONG(box + 0x24 / 4) != AOP_UP ||
        READ_REGISTER_ULONG(box + 0x28 / 4) != AOP_UP ||
        READ_REGISTER_ULONG(box + 0x2C / 4) != AOP_UP ||
        READ_REGISTER_ULONG(box + 0x30 / 4) != AOP_UP) {
        WRITE_REGISTER_ULONG(box + 0x10 / 4, READ_REGISTER_ULONG(box + 0x0C / 4));
        WRITE_REGISTER_ULONG(box + 0x24 / 4, AOP_UP);
        if (!AopRing(box, bell, 0x28, AOP_UP)) goto done;
        WRITE_REGISTER_ULONG(box + 0x2C / 4, AOP_UP);
        if (!AopRing(box, bell, 0x14, AOP_UP)) goto done;
        WRITE_REGISTER_ULONG(box + 0x18 / 4, AOP_UP);
        if (!AopRing(box, bell, 0x30, AOP_UP)) goto done;
    }

    for (i = 0; i < 40 && READ_REGISTER_ULONG(box + at / 4); i++) BmSleepMs(5);
    if (READ_REGISTER_ULONG(box + at / 4)) goto done;

    RtlZeroMemory(buf, sizeof(buf));
    for (i = 0; Msg[i] && i < AOP_MSG_BYTES - 1; i++) ((CHAR *)buf)[i] = Msg[i];
    for (i = 0; i < RTL_NUMBER_OF(buf); i++) {
        WRITE_REGISTER_ULONG(box + (at + 4 + 4 * i) / 4, buf[i]);
    }
    BmDsbSy();
    WRITE_REGISTER_ULONG(box + at / 4, AOP_MSG_BYTES);
    (VOID)READ_REGISTER_ULONG(box + at / 4);
    if (!AopRing(box, bell, at, 0)) {
        WRITE_REGISTER_ULONG(box + at / 4, 0);
        goto done;
    }
    ok = TRUE;

done:
    if (bell) MmUnmapIoSpace((PVOID)bell, sizeof(ULONG));
    if (box)  MmUnmapIoSpace((PVOID)box, BIXI_AOSS_QMP_SIZE);
    return ok;
}

/* ---- SM8750 RPMh CMD_DB (0x81C60000) + Apps RSC DRV2 (0x16520000) ---- */
#define RSC_TCS_BASE            0x0D00u
#define RSC_IRQ_ENABLE          (RSC_TCS_BASE + 0x00u)
#define RSC_IRQ_STATUS          (RSC_TCS_BASE + 0x04u)
#define RSC_IRQ_CLEAR           (RSC_TCS_BASE + 0x08u)
#define RSC_TCS(n)              (RSC_TCS_BASE + 0x2A0u * (n))
#define TCS_ACTIVE_MODE         (1u << 16)
#define TCS_TRIGGER             (1u << 24)
#define RSC_ACTIVE_SLOTS        3u
#define MSGID_WRITE_WAITED      (8u | (1u << 8) | (1u << 16))

#define BCM_VOTE_MASK           0x3FFFu
#define BCM_CMD_COMMIT          (1u << 30)
#define BCM_CMD_VALID           (1u << 29)
#define BCM_VOTE_X_SHIFT        14u

#define RPMPD_LEVEL_NOM_L1      0x140u
#define RPMPD_LEVEL_TURBO       0x180u
#define MPSS_PROXY_BOOT_KBPS    1600000u

#pragma pack(push, 1)
typedef struct _CMD_DB_SLAVE {
    USHORT Id, HeaderOffset, DataOffset, Count, Version, Reserved[3];
} CMD_DB_SLAVE;

typedef struct _CMD_DB_HEADER {
    ULONG Version;
    UCHAR Magic[4];
    CMD_DB_SLAVE Slave[8];
    ULONG Checksum, Reserved;
    UCHAR Data[1];
} CMD_DB_HEADER;

typedef struct _CMD_DB_ENTRY {
    CHAR Id[8];
    ULONG Priority[2], Address;
    USHORT Length, Offset;
} CMD_DB_ENTRY;
#pragma pack(pop)

static const CMD_DB_HEADER *gCmdDbVa = NULL;
static volatile UCHAR      *gRscVa   = NULL;
static BOOLEAN              gTcs0Used = FALSE;
static ULONG                gProxyHeldMask = 0;

static __inline ULONG RscRd(ULONG Off)
{
    ULONG v = READ_REGISTER_ULONG((volatile ULONG *)(gRscVa + Off));
    BmDsbSy();
    return v;
}

static __inline VOID RscWr(ULONG Off, ULONG Val)
{
    BmDsbSy();
    WRITE_REGISTER_ULONG((volatile ULONG *)(gRscVa + Off), Val);
    BmDsbSy();
}

static ULONG
CmdDbLookup(const CHAR *Name, const UCHAR **DataOut, ULONG *LenOut)
{
    CHAR id[8];
    SIZE_T nlen = 0;

    if (!Name) return 0;
    while (nlen < 8 && Name[nlen]) nlen++;
    RtlZeroMemory(id, sizeof(id));
    RtlCopyMemory(id, Name, nlen);

    if (!gCmdDbVa) {
        PHYSICAL_ADDRESS pa;
        pa.QuadPart = (LONGLONG)BIXI_CMD_DB_PHYS;
        gCmdDbVa = (const CMD_DB_HEADER *)MmMapIoSpaceEx(
            pa, BIXI_CMD_DB_SIZE, PAGE_READONLY);
        if (!gCmdDbVa) return 0;
    }
    if (gCmdDbVa->Magic[0] != 0xDB || gCmdDbVa->Magic[1] != 0x30 ||
        gCmdDbVa->Magic[2] != 0x03 || gCmdDbVa->Magic[3] != 0x0C) {
        return 0;
    }
    for (ULONG s = 0; s < 8; s++) {
        const CMD_DB_SLAVE *slv = &gCmdDbVa->Slave[s];
        const CMD_DB_ENTRY *ent;
        if (slv->Id == 0 || (ULONG)slv->HeaderOffset >= BIXI_CMD_DB_SIZE - 0x1000u || slv->Count > 512u) {
            continue;
        }
        ent = (const CMD_DB_ENTRY *)(gCmdDbVa->Data + slv->HeaderOffset);
        for (ULONG i = 0; i < slv->Count; i++) {
            if (RtlCompareMemory(ent[i].Id, id, 8) != 8) continue;
            if ((ULONG)slv->DataOffset + ent[i].Offset + ent[i].Length > BIXI_CMD_DB_SIZE - 0x1000u) {
                return 0;
            }
            if (DataOut) *DataOut = gCmdDbVa->Data + slv->DataOffset + ent[i].Offset;
            if (LenOut)  *LenOut  = ent[i].Length;
            return ent[i].Address;
        }
    }
    return 0;
}

static BOOLEAN
RpmhTcsSendBatch(const ULONG *Addrs, const ULONG *Vals, ULONG Count, ULONG WaitMask)
{
    ULONG id, major;
    ULONG offCtrl, offStatus, offEnable, offWait, offCmd, stride;
    ULONG slot = RSC_ACTIVE_SLOTS;
    ULONG enableMask;

    if (!Addrs || !Vals || Count == 0 || Count > 8u) return FALSE;
    enableMask = (1u << Count) - 1u;
    if (WaitMask == 0xFFFFFFFFu) WaitMask = enableMask;
    if ((WaitMask & ~enableMask) != 0) return FALSE;

    if (!gRscVa) {
        PHYSICAL_ADDRESS pa;
        pa.QuadPart = (LONGLONG)BIXI_RSC_DRV2_PHYS;
        gRscVa = (volatile UCHAR *)MmMapIoSpaceEx(
            pa, BIXI_RSC_DRV2_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
        if (!gRscVa) return FALSE;
    }

    id = RscRd(0);
    if (id == 0xFFFFFFFFu) return FALSE;
    major = (id >> 16) & 0xFFu;
    if (major >= 3u) {
        offWait = 0x20u; offCtrl = 0x24u; offStatus = 0x28u;
        offEnable = 0x2Cu; offCmd = 0x34u; stride = 24u;
    } else {
        offWait = 0x10u; offCtrl = 0x14u; offStatus = 0x18u;
        offEnable = 0x1Cu; offCmd = 0x30u; stride = 20u;
    }

    /* Strictly use active TCS slots 1..2 so slot 0 (UEFI's inherited DDR vote) is never clobbered. */
    for (ULONG attempt = 0; attempt < 200 && slot == RSC_ACTIVE_SLOTS; attempt++) {
        for (ULONG idx = 1u; idx < RSC_ACTIVE_SLOTS; idx++) {
            ULONG base = RSC_TCS(idx);
            ULONG ctrl = RscRd(base + offCtrl);
            ULONG en   = RscRd(base + offEnable);
            ULONG st   = RscRd(base + offStatus);
            BOOLEAN busy = ((ctrl & TCS_TRIGGER) != 0) || (en != 0);
            if (!busy && st == 1u) {
                slot = idx;
                break;
            }
        }
        if (slot == RSC_ACTIVE_SLOTS) KeStallExecutionProcessor(50);
    }
    if (slot == RSC_ACTIVE_SLOTS) return FALSE;

    {
        ULONG base = RSC_TCS(slot);
        ULONG bit  = 1u << slot;
        ULONG irqBefore = RscRd(RSC_IRQ_ENABLE);
        ULONG ctrl = RscRd(base + offCtrl);
        ULONG cmdBase = base + offCmd;

        RscWr(RSC_IRQ_CLEAR, bit);
        if (ctrl & TCS_TRIGGER) RscWr(base + offCtrl, ctrl & ~TCS_TRIGGER);
        ctrl &= ~(TCS_TRIGGER | TCS_ACTIVE_MODE);
        RscWr(base + offCtrl, ctrl);

        for (ULONG i = 0; i < Count; i++) {
            ULONG cOff = cmdBase + i * stride;
            RscWr(cOff + 0u, MSGID_WRITE_WAITED);
            RscWr(cOff + 4u, Addrs[i]);
            RscWr(cOff + 8u, Vals[i]);
        }

        RscWr(base + offWait, WaitMask);
        RscWr(base + offEnable, enableMask);
        RscWr(RSC_IRQ_ENABLE, irqBefore | bit);

        (VOID)gTcs0Used;
        RscWr(base + offCtrl, ctrl | TCS_ACTIVE_MODE);
        RscWr(base + offCtrl, ctrl | TCS_ACTIVE_MODE | TCS_TRIGGER);

        for (ULONG poll = 0; poll < 2000; poll++) {
            ULONG irq = RscRd(RSC_IRQ_STATUS);
            ULONG st  = RscRd(base + offStatus);
            if ((irq & bit) != 0 && st == 1u) {
                RscWr(base + offCtrl, ctrl);
                RscWr(base + offEnable, 0u);
                RscWr(base + offWait, 0u);
                RscWr(RSC_IRQ_CLEAR, bit);
                RscWr(RSC_IRQ_ENABLE, irqBefore);
                return TRUE;
            }
            KeStallExecutionProcessor(25);
        }
    }
    return FALSE;
}

static BOOLEAN
RpmhTcsSendOne(ULONG Addr, ULONG Val)
{
    return RpmhTcsSendBatch(&Addr, &Val, 1u, 1u);
}

static ULONG
RpmhBcmKbps(const CHAR *Name, ULONGLONG Kbps, ULONG Divisor)
{
    const UCHAR *data = NULL;
    ULONG len = 0, unit, width;
    ULONGLONG v;

    if (Kbps == 0 || !CmdDbLookup(Name, &data, &len) || !data || len < 8u) return 0;
    unit  = (ULONG)data[0] | ((ULONG)data[1] << 8) | ((ULONG)data[2] << 16) | ((ULONG)data[3] << 24);
    width = (ULONG)data[4] | ((ULONG)data[5] << 8);
    if (unit == 0) return 0;
    v = (Divisor != 0) ? (Kbps * width) : Kbps;
    v = (Divisor == 0) ? v : ((v < Divisor) ? 1ULL : (v / Divisor));
    v *= 1000ULL;
    v = (v < unit) ? 1ULL : (v / unit);
    return (v > BCM_VOTE_MASK) ? BCM_VOTE_MASK : (ULONG)v;
}

static BOOLEAN
RpmhVoteArc(const CHAR *Name, ULONG MinLevel)
{
    const UCHAR *data = NULL;
    ULONG len = 0, addr, sel = 0;
    BOOLEAN matched = (MinLevel == 0);

    addr = CmdDbLookup(Name, &data, &len);
    if (!addr || !data || len < 2) return FALSE;
    for (ULONG i = 0; MinLevel != 0 && i < len / 2 && i < 16; i++) {
        ULONG lv = (ULONG)data[2 * i] | ((ULONG)data[2 * i + 1] << 8);
        if (lv >= MinLevel) {
            sel = i;
            matched = TRUE;
            break;
        }
    }
    return matched ? RpmhTcsSendOne(addr, sel) : FALSE;
}

static BOOLEAN
RpmhVoteBcm(const CHAR *Name, ULONG Kbps, BOOLEAN Keepalive)
{
    const UCHAR *data = NULL;
    ULONG len = 0, addr, vote = 0, cmd;

    addr = CmdDbLookup(Name, &data, &len);
    if (!addr || !data || len < 8) return FALSE;
    if (Kbps > 0) {
        ULONG unit = (ULONG)data[0] | ((ULONG)data[1] << 8) |
                     ((ULONG)data[2] << 16) | ((ULONG)data[3] << 24);
        if (unit == 0) return FALSE;
        ULONGLONG v = (ULONGLONG)Kbps * 1000ULL;
        v = (v < unit) ? 1ULL : (v / unit);
        if (v > BCM_VOTE_MASK) v = BCM_VOTE_MASK;
        vote = (ULONG)v;
    } else if (Keepalive) {
        vote = 1u;
    }
    cmd = BCM_CMD_COMMIT | ((vote != 0) ? BCM_CMD_VALID : 0u) |
          (vote << BCM_VOTE_X_SHIFT) | vote;
    return RpmhTcsSendOne(addr, cmd);
}

ULONG
BmRpmhTakeMpssProxyVotes(VOID)
{
    /*
     * Windows PEP / UEFI shares Apps RSC DRV2 (0x16520000) without software vote aggregation,
     * and already holds cx.lvl, SH0 (LLCC), and MC0 (DDR) active while Windows is running.
     * Only vote MPSS-exclusive proxy resources (mss.lvl + CE0) so HANDOVER drop never lowers
     * Apps DRV2's system cx.lvl / SH0 / MC0 votes!
     */
    ULONG mask = 0;
    if (RpmhVoteArc("mss.lvl", RPMPD_LEVEL_NOM_L1))          mask |= (1u << 1);
    if (RpmhVoteBcm("CE0",     MPSS_PROXY_BOOT_KBPS, FALSE)) mask |= (1u << 2);
    gProxyHeldMask = mask;
    return mask;
}

VOID
BmRpmhDropMpssProxyVotes(VOID)
{
    if (gProxyHeldMask & (1u << 1)) (VOID)RpmhVoteArc("mss.lvl", 0);
    if (gProxyHeldMask & (1u << 2)) (VOID)RpmhVoteBcm("CE0",     0, FALSE);
    gProxyHeldMask = 0;
}

BOOLEAN
BmRpmhAcquireIpaPower(VOID)
{
    /*
     * SM8750 IPA v5.5 SVS2 active-set ICC paths (in VCD order) + IP0 120 MHz BCM clock vote,
     * ported from bixi-ios annibale_rpmh_ipa_icc_active() + bixi-rpmh-ipa-icc-alloc-slots.
     * Never dropped while Windows is running so shared MC0/SH0/CN0 rails remain active.
     */
    static const struct {
        const CHAR *Name;
        UCHAR       Vcd;
        UCHAR       IsMask;
    } icc[5] = {
        { "MC0", 0u, 0u },
        { "SH0", 1u, 0u },
        { "SH1", 1u, 1u },
        { "SN0", 3u, 0u },
        { "CN0", 5u, 1u },
    };
    const UCHAR *ip0Aux = NULL;
    ULONG ip0Len = 0, ip0Addr, ip0Khz, ip0Vote;
    ULONG addrs[5], vals[5], waitMask = 0;
    ULONG mc0Peak, sh0Peak;

    ip0Addr = CmdDbLookup("IP0", &ip0Aux, &ip0Len);
    if (((ip0Addr >> 16) & 7u) != 5u || !ip0Aux || ip0Len != 8u) {
        BmLog("IPA POWER: IP0 CMD_DB invalid addr=0x%x len=%u", ip0Addr, ip0Len);
        return FALSE;
    }
    ip0Khz  = (ULONG)ip0Aux[0] | ((ULONG)ip0Aux[1] << 8) | ((ULONG)ip0Aux[2] << 16) | ((ULONG)ip0Aux[3] << 24);
    ip0Vote = (ip0Khz != 0) ? (120000u / ip0Khz) : 0u;
    if (ip0Vote == 0 || ip0Vote > BCM_VOTE_MASK) {
        BmLog("IPA POWER: IP0 quantize failed khz=%u vote=%u", ip0Khz, ip0Vote);
        return FALSE;
    }

    mc0Peak = RpmhBcmKbps("MC0", 1300000ULL, 4u);
    sh0Peak = RpmhBcmKbps("SH0", 1300000ULL, 16u);
    if (mc0Peak == 0) {
        BmLog("IPA POWER: MC0 quantize failed");
        return FALSE;
    }
    if (sh0Peak == 0) sh0Peak = 1u;

    for (ULONG i = 0; i < 5u; i++) {
        const UCHAR *data = NULL;
        ULONG len = 0, x = 0, y = 0;
        addrs[i] = CmdDbLookup(icc[i].Name, &data, &len);
        if (((addrs[i] >> 16) & 7u) != 5u || !data || len != 8u || data[6] != icc[i].Vcd) {
            BmLog("IPA POWER: %hs CMD_DB mismatch addr=0x%x len=%u vcd=%u",
                  icc[i].Name, addrs[i], len, (data && len >= 7u) ? data[6] : 0xFFu);
            return FALSE;
        }
        if (i == 0u) {
            x = (mc0Peak >= 4u) ? (mc0Peak / 4u) : 1u;
            y = mc0Peak;
        } else if (i == 1u) {
            x = (sh0Peak >= 4u) ? (sh0Peak / 4u) : 1u;
            y = sh0Peak;
        } else if (icc[i].IsMask) {
            x = 0u;
            y = 1u;
        } else {
            x = 1u;
            y = 1u;
        }
        vals[i] = BCM_CMD_VALID | ((x & BCM_VOTE_MASK) << BCM_VOTE_X_SHIFT) | (y & BCM_VOTE_MASK);
        if (i > 0u && icc[i].Vcd != icc[i - 1u].Vcd) {
            vals[i - 1u] |= BCM_CMD_COMMIT;
            waitMask     |= (1u << (i - 1u));
        }
    }
    vals[4]  |= BCM_CMD_COMMIT;
    waitMask |= (1u << 4u);

    if (!RpmhTcsSendBatch(addrs, vals, 5u, waitMask)) {
        BmLog("IPA POWER: ICC active batch TCS failed");
        return FALSE;
    }
    if (!RpmhTcsSendOne(ip0Addr, BCM_CMD_COMMIT | BCM_CMD_VALID | ip0Vote)) {
        BmLog("IPA POWER: IP0 clock TCS failed addr=0x%x vote=%u", ip0Addr, ip0Vote);
        return FALSE;
    }
    BmSleepMs(1);
    BmLog("IPA POWER: ICC(5) + IP0(0x%x, vote=%u, mc0=%u, sh0=%u) ok",
          ip0Addr, ip0Vote, mc0Peak, sh0Peak);
    return TRUE;
}

/* ---- Bounded Carveout Copy/Zero & ELF32 MDT Firmware Loader ---- */
#pragma pack(push, 1)
typedef struct _ELF32_PHDR {
    ULONG Type, Offset, Vaddr, Paddr, Filesz, Memsz, Flags, Align;
} ELF32_PHDR;
#pragma pack(pop)

#define CARVEOUT_WIN_SZ (4UL * 1024UL * 1024UL) /* 4 MiB max per MmMapIoSpaceEx window */

static BOOLEAN
CarveoutCopyOrZero(ULONGLONG DestPhys, const UCHAR *Src, ULONG Len)
{
    ULONG done = 0;
    while (done < Len) {
        ULONGLONG pa = DestPhys + done;
        ULONGLONG alignedPa = pa & ~0xFFFULL;
        ULONG pageOff = (ULONG)(pa - alignedPa);
        ULONG chunk = Len - done;
        if (chunk > CARVEOUT_WIN_SZ - pageOff) chunk = CARVEOUT_WIN_SZ - pageOff;
        ULONG mapSz = (pageOff + chunk + 0xFFFUL) & ~0xFFFUL;

        PHYSICAL_ADDRESS p;
        p.QuadPart = (LONGLONG)alignedPa;
        volatile UCHAR *va = (volatile UCHAR *)MmMapIoSpaceEx(
            p, mapSz, PAGE_READWRITE | PAGE_WRITECOMBINE);
        if (!va) {
            BmLog("MDT: MmMapIoSpaceEx failed pa=0x%llx sz=0x%x", alignedPa, mapSz);
            return FALSE;
        }
        if (Src) {
            ULONG i = 0;
            const UCHAR *s = Src + done;
            volatile UCHAR *d = va + pageOff;
            while (i < chunk && ((((ULONG_PTR)(d + i)) & 7u) != 0 || (((ULONG_PTR)(s + i)) & 7u) != 0)) {
                d[i] = s[i];
                i++;
            }
            while (i + 8u <= chunk) {
                *(volatile ULONGLONG *)(d + i) = *(const ULONGLONG *)(s + i);
                i += 8u;
            }
            while (i < chunk) {
                d[i] = s[i];
                i++;
            }
        } else {
            ULONG i = 0;
            volatile UCHAR *d = va + pageOff;
            while (i < chunk && (((ULONG_PTR)(d + i)) & 7u) != 0) {
                d[i] = 0;
                i++;
            }
            while (i + 8u <= chunk) {
                *(volatile ULONGLONG *)(d + i) = 0ULL;
                i += 8u;
            }
            while (i < chunk) {
                d[i] = 0;
                i++;
            }
        }
        BmDsbSy();
        MmUnmapIoSpace((PVOID)va, mapSz);
        done += chunk;
    }
    return TRUE;
}

static BOOLEAN
CarveoutStreamFile(PCWSTR Path, ULONGLONG DestPhys, ULONG ExpectedBytes)
{
    PUCHAR bounce = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, 256 * 1024, BIXI_MODEM_TAG);
    ULONG done = 0;
    BOOLEAN ok = TRUE;
    if (!bounce) return FALSE;

    while (done < ExpectedBytes) {
        ULONG chunk = ExpectedBytes - done;
        ULONG got = 0;
        if (chunk > 256 * 1024) chunk = 256 * 1024;
        if (!NT_SUCCESS(BmReadFileRange(Path, done, bounce, chunk, &got)) || got != chunk) {
            BmLog("MDT: stream read fail off=0x%x want=0x%x got=0x%x", done, chunk, got);
            ok = FALSE;
            break;
        }
        if (!CarveoutCopyOrZero(DestPhys + done, bounce, chunk)) {
            ok = FALSE;
            break;
        }
        done += chunk;
    }
    ExFreePoolWithTag(bounce, BIXI_MODEM_TAG);
    return ok;
}

BOOLEAN
BmLoadMdtImage(const CHAR *Prefix, ULONG PasId, ULONGLONG MemPhys, ULONGLONG RegionSize, BOOLEAN FullSetup)
{
    WCHAR path[192];
    PUCHAR mdtBuf = NULL;
    ULONG mdtSz = 0;
    ULONG phnum, lowest = 0xFFFFFFFFu, basePaddr;
    ULONGLONG highestOff = 0, span, setupSize;
    BOOLEAN reloc = FALSE;
    ULONGLONG res1 = 0;
    LONG rc;

    RtlStringCchPrintfW(path, RTL_NUMBER_OF(path), L"%ws\\%hs.mdt", BIXI_FW_ROOT, Prefix);
    if (!NT_SUCCESS(BmReadFileAlloc(path, &mdtBuf, &mdtSz, TZ_HDR_SLOT_SZ))) {
        BmLog("MDT: cannot read %hs.mdt", Prefix);
        return FALSE;
    }
    if (mdtSz < 52 || mdtBuf[0] != 0x7F || mdtBuf[1] != 'E' || mdtBuf[2] != 'L' || mdtBuf[3] != 'F' || mdtBuf[4] != 1) {
        BmLog("MDT: %hs.mdt invalid ELF32 header sz=%u", Prefix, mdtSz);
        ExFreePoolWithTag(mdtBuf, BIXI_MODEM_TAG);
        return FALSE;
    }
    phnum = (ULONG)mdtBuf[44] | ((ULONG)mdtBuf[45] << 8);
    if (phnum < 2 || phnum > 128 || 52u + phnum * 32u > mdtSz) {
        BmLog("MDT: %hs.mdt bad phnum=%u sz=%u", Prefix, phnum, mdtSz);
        ExFreePoolWithTag(mdtBuf, BIXI_MODEM_TAG);
        return FALSE;
    }

    for (ULONG i = 0; i < phnum; i++) {
        ELF32_PHDR ph;
        RtlCopyMemory(&ph, mdtBuf + 52 + i * 32, sizeof(ph));
        if (ph.Type != 1 || ((ph.Flags >> 24) & 7u) == 2u || ph.Memsz == 0) continue;
        if (ph.Flags & (1u << 27)) reloc = TRUE;
        if (ph.Paddr < lowest) lowest = ph.Paddr;
    }
    if (lowest == 0xFFFFFFFFu) {
        BmLog("MDT: %hs.mdt no loadable segments", Prefix);
        ExFreePoolWithTag(mdtBuf, BIXI_MODEM_TAG);
        return FALSE;
    }
    basePaddr = reloc ? lowest : (ULONG)MemPhys;

    for (ULONG i = 0; i < phnum; i++) {
        ELF32_PHDR ph;
        ULONGLONG endOff;
        RtlCopyMemory(&ph, mdtBuf + 52 + i * 32, sizeof(ph));
        if (ph.Type != 1 || ((ph.Flags >> 24) & 7u) == 2u || ph.Memsz == 0) continue;
        if (ph.Paddr < basePaddr || ph.Filesz > ph.Memsz ||
            (ULONGLONG)(ph.Paddr - basePaddr) + ph.Memsz > RegionSize) {
            BmLog("MDT: %hs seg %u OOR paddr=0x%x base=0x%x memsz=0x%x", Prefix, i, ph.Paddr, basePaddr, ph.Memsz);
            ExFreePoolWithTag(mdtBuf, BIXI_MODEM_TAG);
            return FALSE;
        }
        endOff = (ULONGLONG)(ph.Paddr - basePaddr) + ph.Memsz;
        if (endOff > highestOff) highestOff = endOff;
    }

    span = (highestOff + 0xFFFULL) & ~0xFFFULL;
    setupSize = FullSetup ? RegionSize : span;
    if (span == 0 || span > RegionSize) {
        ExFreePoolWithTag(mdtBuf, BIXI_MODEM_TAG);
        return FALSE;
    }

    {
        ULONG slot = (PasId == BIXI_MPSS_FW_PAS_ID) ? 1u : 0u;
        PUCHAR hdrVa;
        ULONGLONG hdrPa;

        BmLockAcquire(&gTzLock);
        if (!TzEnsureScratch()) {
            BmLockRelease(&gTzLock);
            ExFreePoolWithTag(mdtBuf, BIXI_MODEM_TAG);
            return FALSE;
        }
        hdrVa = gTzBufVa + slot * TZ_HDR_SLOT_SZ;
        hdrPa = gTzBufPa + slot * TZ_HDR_SLOT_SZ;
        RtlZeroMemory(hdrVa, TZ_HDR_SLOT_SZ);
        RtlCopyMemory(hdrVa, mdtBuf, mdtSz);
        BmCacheCleanInvalidate(hdrVa, TZ_HDR_SLOT_SZ);
        BmLockRelease(&gTzLock);

        rc = BmTzPasInitImage(PasId, hdrPa, &res1);
    }
    BmLog("PAS_INIT_IMAGE(%hs, pas=%u) -> rc=%d res1=0x%llx (mdt=%uB phnum=%u)",
          Prefix, PasId, rc, res1, mdtSz, phnum);
    if (rc != 0 || res1 != 0) {
        ExFreePoolWithTag(mdtBuf, BIXI_MODEM_TAG);
        return FALSE;
    }

    rc = BmTzPasMemSetup(PasId, MemPhys, setupSize, &res1);
    BmLog("PAS_MEM_SETUP(%hs, pas=%u, pa=0x%llx, sz=0x%llx) -> rc=%d res1=0x%llx",
          Prefix, PasId, MemPhys, setupSize, rc, res1);
    if (rc != 0 || res1 != 0) {
        (VOID)BmTzPasShutdown(PasId, &res1);
        ExFreePoolWithTag(mdtBuf, BIXI_MODEM_TAG);
        return FALSE;
    }

    for (ULONG i = 0; i < phnum; i++) {
        ELF32_PHDR ph;
        ULONG relOff;
        RtlCopyMemory(&ph, mdtBuf + 52 + i * 32, sizeof(ph));
        if (ph.Type != 1 || ((ph.Flags >> 24) & 7u) == 2u || ph.Memsz == 0) continue;
        relOff = ph.Paddr - basePaddr;

        if (ph.Filesz > 0) {
            RtlStringCchPrintfW(path, RTL_NUMBER_OF(path), L"%ws\\%hs.b%02u", BIXI_FW_ROOT, Prefix, i);
            if (!CarveoutStreamFile(path, MemPhys + relOff, ph.Filesz)) {
                BmLog("MDT: failed loading %hs.b%02u (filesz=0x%x)", Prefix, i, ph.Filesz);
                (VOID)BmTzPasShutdown(PasId, &res1);
                ExFreePoolWithTag(mdtBuf, BIXI_MODEM_TAG);
                return FALSE;
            }
        }
        if (ph.Memsz > ph.Filesz) {
            if (!CarveoutCopyOrZero(MemPhys + relOff + ph.Filesz, NULL, ph.Memsz - ph.Filesz)) {
                (VOID)BmTzPasShutdown(PasId, &res1);
                ExFreePoolWithTag(mdtBuf, BIXI_MODEM_TAG);
                return FALSE;
            }
        }
    }
    if (span > highestOff) {
        (VOID)CarveoutCopyOrZero(MemPhys + highestOff, NULL, (ULONG)(span - highestOff));
    }

    BmLog("MDT: staged %hs ok (pa=0x%llx span=0x%llx setup=0x%llx)", Prefix, MemPhys, span, setupSize);
    ExFreePoolWithTag(mdtBuf, BIXI_MODEM_TAG);
    return TRUE;
}

VOID
BmTzRpmhInit(VOID)
{
    if (!gTzLockInit) {
        BmLockInit(&gTzLock);
        gTzLockInit = TRUE;
    }
}

VOID
BmTzRpmhCleanup(VOID)
{
    if (gRscVa) {
        MmUnmapIoSpace((PVOID)gRscVa, BIXI_RSC_DRV2_SIZE);
        gRscVa = NULL;
    }
    if (gCmdDbVa) {
        MmUnmapIoSpace((PVOID)gCmdDbVa, BIXI_CMD_DB_SIZE);
        gCmdDbVa = NULL;
    }
    if (gTzBufVa) {
        MmFreeContiguousMemory(gTzBufVa);
        gTzBufVa = NULL;
        gTzBufPa = 0;
    }
}
