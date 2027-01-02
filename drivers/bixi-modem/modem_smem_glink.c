/*
 * modem_smem_glink.c — SM8750 SMEM Partition Scanner/Allocator, SMP2P (428/435),
 * IPCC Doorbell (0x00406000), and GLINK-SMEM IPCRTR Transport (478/479/480).
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "bixi_modem.h"

#define GLINK_CMD_VERSION               0u
#define GLINK_CMD_VERSION_ACK           1u
#define GLINK_CMD_OPEN                  2u
#define GLINK_CMD_CLOSE                 3u
#define GLINK_CMD_OPEN_ACK              4u
#define GLINK_CMD_INTENT                5u
#define GLINK_CMD_RX_DONE               6u
#define GLINK_CMD_RX_INTENT_REQ         7u
#define GLINK_CMD_RX_INTENT_REQ_ACK     8u
#define GLINK_CMD_TX_DATA               9u
#define GLINK_CMD_TX_SHORT_DATA         10u
#define GLINK_CMD_CLOSE_ACK             11u
#define GLINK_CMD_TX_DATA_CONT          12u
#define GLINK_CMD_READ_NOTIF            13u
#define GLINK_CMD_RX_DONE_REUSE         14u
#define GLINK_CMD_SIGNALS               15u
#define GLINK_FEATURE_INTENT_REUSE      (1u << 0)
#define GLINK_OUR_CID                   1u
#define GLINK_MAX_INTENTS               64u
#define GLINK_REASM_MAX                 8192u

typedef struct _SMP2P_ITEM {
    ULONG Magic;
    ULONG Version;
    USHORT Local;
    USHORT Remote;
    USHORT Total;
    USHORT Valid;
    ULONG Flags;
    struct {
        CHAR Name[16];
        ULONG Value;
    } Entry[16];
} SMP2P_ITEM;

typedef struct _GLINK_INTENT {
    ULONG   Id;
    ULONG   Size;
    BOOLEAN Valid;
    BOOLEAN Busy;
} GLINK_INTENT;

static volatile UCHAR *gSmemBase = NULL;
static volatile UCHAR *gIpccBase = NULL;
static volatile UCHAR *gTcsrMutex3Base = NULL;
static BM_LOCK         gSmemLock;
static BM_LOCK         gGlinkLock;
static BOOLEAN         gLocksInit = FALSE;
static BOOLEAN         gSmp2pSsrAck = FALSE;
static BOOLEAN         gSmp2pIpaClkOn = FALSE;
static BOOLEAN         gSmp2pIpaInSeen = FALSE;
static ULONG           gSmp2pIpaInVal = 0;

static struct {
    ULONG   DescOff;
    ULONG   OurQOff, OurQSz;
    ULONG   TheirQOff, TheirQSz;
    ULONG   OurFeatures;
    ULONG   TheirCid;
    ULONG   NextOurIid;
    ULONG   TxCount, RxCount;
    ULONG   RxLogCount, OpenLogCount;
    BOOLEAN Ready;
    BOOLEAN VersionSent;
    BOOLEAN Agreed;
    BOOLEAN IpcrtrAsked;
    BOOLEAN IpcrtrAck;
    BOOLEAN IpcrtrOpen;
    BOOLEAN IntentsSent;
    GLINK_INTENT TheirIntents[GLINK_MAX_INTENTS];
    ULONG   TheirIntentCount;
    ULONG   IntentLogCount;
    BOOLEAN IntentReqPending;
    ULONG   IntentReqSize;
    ULONG   IntentReqWaitTurns;
    BOOLEAN ReasmActive;
    BOOLEAN ReasmDrop;
    ULONG   ReasmLen;
    ULONG   ReasmTotal;
    UCHAR   ReasmBuf[GLINK_REASM_MAX];
} gGlink;

static __inline ULONG SmemRd(ULONG Off)
{
    ULONG v = *(volatile ULONG *)(gSmemBase + Off);
    __asm__ volatile("dmb ishld" ::: "memory");
    return v;
}

static __inline VOID SmemWr(ULONG Off, ULONG Val)
{
    __asm__ volatile("dsb sy" ::: "memory");
    *(volatile ULONG *)(gSmemBase + Off) = Val;
    __asm__ volatile("dsb sy" ::: "memory");
}

static VOID
SmemReadBytes(ULONG Off, PVOID Dst, ULONG Len)
{
    if (!gSmemBase || (ULONGLONG)Off + Len > BIXI_SMEM_SIZE) return;
    for (ULONG i = 0; i < Len; i++) {
        ((UCHAR *)Dst)[i] = gSmemBase[Off + i];
    }
    __asm__ volatile("dmb ishld" ::: "memory");
}

static VOID
IpccRingMpss(ULONG Signal)
{
    if (gIpccBase) {
        __asm__ volatile("dsb sy" ::: "memory");
        WRITE_REGISTER_ULONG((volatile ULONG *)(gIpccBase + IPCC_REG_SEND),
                             (IPCC_CLIENT_MPSS << 16) | (Signal & 0xFFFFu));
        __asm__ volatile("dsb sy" ::: "memory");
    }
}

/* ---- SMEM Partition & Item Scanner ---- */
static ULONG
SmemFindTocOffset(VOID)
{
    ULONG off = BIXI_SMEM_SIZE - 0x1000u;
    if (SmemRd(off) == 0x434F5424u) return off;
    if (SmemRd(0u) == 0x434F5424u) return 0u;
    off = SmemRd(0x0Cu) + SmemRd(0x10u);
    if (off != 0 && off + 32u <= BIXI_SMEM_SIZE && SmemRd(off) == 0x434F5424u) return off;
    return BIXI_SMEM_SIZE;
}

static ULONG
SmemFindPartition(USHORT HostA, USHORT HostB, ULONG *SizeOut, ULONG *CachelineOut)
{
    ULONG tocOff, count;
    if (!gSmemBase) return 0;
    tocOff = SmemFindTocOffset();
    if (tocOff >= BIXI_SMEM_SIZE || tocOff + 32u > BIXI_SMEM_SIZE) return 0;
    count = SmemRd(tocOff + 8u);
    for (ULONG i = 0; i < count && i < 64u; i++) {
        ULONG e = tocOff + 32u + i * 48u;
        ULONG off, sz, hosts, cl;
        USHORT h0, h1;
        if (e + 48u > BIXI_SMEM_SIZE) break;
        off   = SmemRd(e + 0u);
        sz    = SmemRd(e + 4u);
        hosts = SmemRd(e + 12u);
        cl    = SmemRd(e + 16u);
        h0 = (USHORT)(hosts & 0xFFFFu);
        h1 = (USHORT)(hosts >> 16);
        if (((h0 == HostA && h1 == HostB) || (h0 == HostB && h1 == HostA)) &&
            off != 0 && sz >= 64u && (ULONGLONG)off + sz <= BIXI_SMEM_SIZE &&
            SmemRd(off) == 0x54525024u) {
            if (SizeOut) *SizeOut = sz;
            if (CachelineOut) *CachelineOut = cl;
            return off;
        }
    }
    return 0;
}

static ULONG
SmemFindItemInPart(USHORT HostA, USHORT HostB, ULONG ItemId, ULONG *SizeOut)
{
    ULONG partSz = 0, cl = 0, part, uncachedEnd, cachedStart;
    part = SmemFindPartition(HostA, HostB, &partSz, &cl);
    if (!part) return 0;
    uncachedEnd = SmemRd(part + 12u);
    cachedStart = SmemRd(part + 16u);
    if (uncachedEnd > partSz || cachedStart > partSz || uncachedEnd > cachedStart) return 0;

    for (ULONG at = 32u; at + 16u <= uncachedEnd; ) {
        ULONG hdr = SmemRd(part + at);
        ULONG sz  = SmemRd(part + at + 4u);
        ULONG pad = SmemRd(part + at + 8u);
        ULONG padData = pad & 0xFFFFu;
        ULONG padHdr  = pad >> 16;
        if ((hdr & 0xFFFFu) != SMEM_CANARY || padData > sz || sz > partSz ||
            (ULONGLONG)at + 16u + padHdr + sz > uncachedEnd) {
            break;
        }
        if ((hdr >> 16) == ItemId) {
            if (SizeOut) *SizeOut = sz - padData;
            return part + at + 16u + padHdr;
        }
        at += 16u + padHdr + sz;
    }

    if (cl != 0 && cl <= partSz) {
        for (ULONG at = partSz - cl; at >= cachedStart && at < partSz; ) {
            ULONG hdr = SmemRd(part + at);
            ULONG sz  = SmemRd(part + at + 4u);
            ULONG pad = SmemRd(part + at + 8u);
            ULONG padData = pad & 0xFFFFu;
            ULONG padHdr  = pad >> 16;
            ULONGLONG subOff = (ULONGLONG)padHdr + sz;
            ULONGLONG decr   = subOff + cl;
            if ((hdr & 0xFFFFu) != SMEM_CANARY || padData > sz ||
                sz > at - cachedStart || at < subOff || (at - (ULONG)subOff) < cachedStart) {
                break;
            }
            if ((hdr >> 16) == ItemId) {
                if (SizeOut) *SizeOut = sz - padData;
                return part + at - (ULONG)subOff;
            }
            if (at < decr) break;
            at -= (ULONG)decr;
        }
    }
    return 0;
}

static ULONG
SmemFindMpssItem(ULONG ItemId, ULONG *SizeOut)
{
    return SmemFindItemInPart(SMEM_HOST_APPS, SMEM_HOST_MPSS, ItemId, SizeOut);
}

static ULONG
SmemAllocMpssItem(ULONG ItemId, ULONG ReqSize)
{
    ULONG existSz = 0;
    ULONG off = SmemFindMpssItem(ItemId, &existSz);
    if (off != 0) return (existSz >= ReqSize) ? off : 0;

    BmLockAcquire(&gSmemLock);
    {
        ULONG partSz = 0, part = SmemFindPartition(SMEM_HOST_APPS, SMEM_HOST_MPSS, &partSz, NULL);
        if (part != 0) {
            ULONG uncachedEnd = SmemRd(part + 12u);
            ULONG cachedStart = SmemRd(part + 16u);
            ULONG alignedSz   = (ReqSize + 7u) & ~7u;
            ULONG padData     = alignedSz - ReqSize;
            if (uncachedEnd >= 32u && uncachedEnd + 16u + alignedSz <= cachedStart) {
                off = part + uncachedEnd + 16u;
                for (ULONG i = 0; i < alignedSz; i += 4u) SmemWr(off + i, 0u);
                SmemWr(part + uncachedEnd + 0u,  SMEM_CANARY | (ItemId << 16));
                SmemWr(part + uncachedEnd + 4u,  alignedSz);
                SmemWr(part + uncachedEnd + 8u,  padData);
                SmemWr(part + uncachedEnd + 12u, 0u);
                SmemWr(part + 12u, uncachedEnd + 16u + alignedSz);
            }
        }
    }
    BmLockRelease(&gSmemLock);
    return off;
}

BOOLEAN
BmSmemGlinkMap(VOID)
{
    PHYSICAL_ADDRESS pa;
    ULONG partSz = 0, partCl = 0, partOff;

    if (!gLocksInit) {
        BmLockInit(&gSmemLock);
        BmLockInit(&gGlinkLock);
        gLocksInit = TRUE;
    }
    if (!gSmemBase) {
        pa.QuadPart = (LONGLONG)BIXI_SMEM_PHYS;
        gSmemBase = (volatile UCHAR *)MmMapIoSpaceEx(
            pa, BIXI_SMEM_SIZE, PAGE_READWRITE | PAGE_WRITECOMBINE);
        if (!gSmemBase) {
            BmLog("SMEM: failed to map 0x%llx", BIXI_SMEM_PHYS);
            return FALSE;
        }
    }
    if (!gIpccBase) {
        pa.QuadPart = (LONGLONG)BIXI_IPCC_MPROC_PHYS;
        gIpccBase = (volatile UCHAR *)MmMapIoSpaceEx(
            pa, BIXI_IPCC_MPROC_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
        if (!gIpccBase) {
            BmLog("IPCC: failed to map 0x%llx", BIXI_IPCC_MPROC_PHYS);
            return FALSE;
        }
    }
    partOff = SmemFindPartition(SMEM_HOST_APPS, SMEM_HOST_MPSS, &partSz, &partCl);
    BmLog("SMEM: mapped 0x%llx, APPS<->MPSS part off=0x%x sz=0x%x cl=%u, IPCC id=0x%x",
          BIXI_SMEM_PHYS, partOff, partSz, partCl,
          READ_REGISTER_ULONG((volatile ULONG *)gIpccBase));
    return (partOff != 0);
}

VOID
BmSmemGlinkUnmap(VOID)
{
    if (gTcsrMutex3Base) {
        MmUnmapIoSpace((PVOID)gTcsrMutex3Base, BIXI_TCSR_MUTEX3_SIZE);
        gTcsrMutex3Base = NULL;
    }
    if (gIpccBase) {
        MmUnmapIoSpace((PVOID)gIpccBase, BIXI_IPCC_MPROC_SIZE);
        gIpccBase = NULL;
    }
    if (gSmemBase) {
        MmUnmapIoSpace((PVOID)gSmemBase, BIXI_SMEM_SIZE);
        gSmemBase = NULL;
    }
}

static BOOLEAN
TcsrMutex3Acquire(VOID)
{
    volatile ULONG *reg;
    if (!gTcsrMutex3Base) {
        PHYSICAL_ADDRESS pa;
        pa.QuadPart = (LONGLONG)BIXI_TCSR_MUTEX3_PHYS;
        gTcsrMutex3Base = (volatile UCHAR *)MmMapIoSpaceEx(
            pa, BIXI_TCSR_MUTEX3_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
        if (!gTcsrMutex3Base) return FALSE;
    }
    reg = (volatile ULONG *)gTcsrMutex3Base;
    for (ULONG i = 0; i < 10000u; i++) {
        WRITE_REGISTER_ULONG(reg, 1u);
        __asm__ volatile("dsb sy" ::: "memory");
        if (READ_REGISTER_ULONG(reg) == 1u) return TRUE;
        KeStallExecutionProcessor(10);
    }
    return FALSE;
}

static VOID
TcsrMutex3Release(VOID)
{
    if (gTcsrMutex3Base) {
        __asm__ volatile("dsb sy" ::: "memory");
        WRITE_REGISTER_ULONG((volatile ULONG *)gTcsrMutex3Base, 0u);
        __asm__ volatile("dsb sy" ::: "memory");
    }
}

ULONG
BmSmemInitIpaFilterTable(const UCHAR *Stats2K)
{
    ULONG dataOff = 0, partSz = 0, cl = 0, part;
    BOOLEAN hwLocked;

    if (!gSmemBase || !Stats2K) return 0;

    BmLockAcquire(&gSmemLock);
    hwLocked = TcsrMutex3Acquire();
    if (hwLocked) {
        ULONG existSz = 0;
        dataOff = SmemFindMpssItem(ITEM_IPA_FILTER_TABLE, &existSz);
        if (dataOff != 0 && existSz < IPA_Q6_SMEM_SIZE) {
            dataOff = 0;
        }
        if (dataOff == 0) {
            part = SmemFindPartition(SMEM_HOST_APPS, SMEM_HOST_MPSS, &partSz, &cl);
            if (part != 0) {
                ULONG uncachedEnd = SmemRd(part + 12u);
                ULONG cachedStart = SmemRd(part + 16u);
                if (uncachedEnd >= 32u && uncachedEnd + 16u + IPA_Q6_SMEM_SIZE <= cachedStart &&
                    cachedStart <= partSz) {
                    ULONG off = part + uncachedEnd + 16u;
                    for (ULONG i = 0; i < IPA_Q6_SMEM_SIZE; i += 4u) SmemWr(off + i, 0u);
                    SmemWr(part + uncachedEnd + 0u,  SMEM_CANARY | (ITEM_IPA_FILTER_TABLE << 16));
                    SmemWr(part + uncachedEnd + 4u,  IPA_Q6_SMEM_SIZE);
                    SmemWr(part + uncachedEnd + 8u,  0u);
                    SmemWr(part + uncachedEnd + 12u, 0u);
                    SmemWr(part + 12u, uncachedEnd + 16u + IPA_Q6_SMEM_SIZE);
                    dataOff = off;
                }
            }
        }
        if (dataOff != 0) {
            for (ULONG i = 0; i < IPA_PER_STATS_SMEM_SIZE; i += 4u) {
                ULONG w = 0;
                RtlCopyMemory(&w, Stats2K + i, 4u);
                SmemWr(dataOff + i, w);
            }
        }
        TcsrMutex3Release();
    }
    BmLockRelease(&gSmemLock);

    return (dataOff != 0) ? (ULONG)(BIXI_SMEM_PHYS + dataOff) : 0u;
}

/* ---- SMP2P Handshake (428 ours, 435 theirs) ---- */
VOID
BmSmp2pSetIpaClk(BOOLEAN Valid, BOOLEAN Enabled)
{
    ULONG sz = 0, at = SmemFindMpssItem(ITEM_SMP2P_MPSS_OURS, &sz);
    ULONG val = (Valid ? 1u : 0u) | (Enabled ? 2u : 0u);

    gSmp2pIpaClkOn = (Valid && Enabled);
    if (!at || sz < sizeof(SMP2P_ITEM)) return;
    SmemWr(at + 56u, val);
    (VOID)SmemRd(at + 56u);
    IpccRingMpss(IPCC_SIG_SMP2P);
    BmLog("SMP2P: ipa-out val=0x%x (valid=%u en=%u)", val, Valid ? 1u : 0u, Enabled ? 1u : 0u);
}

VOID
BmSmp2pInitOurs(VOID)
{
    ULONG at = SmemAllocMpssItem(ITEM_SMP2P_MPSS_OURS, sizeof(SMP2P_ITEM));
    SMP2P_ITEM ours;
    CHAR name[16] = "master-kernel";
    CHAR ipaName[16] = "ipa";

    gSmp2pIpaClkOn  = FALSE;
    gSmp2pIpaInSeen = FALSE;
    gSmp2pIpaInVal  = 0;

    if (!at) {
        BmLog("SMP2P: failed to alloc item 428");
        return;
    }
    SmemReadBytes(at, &ours, sizeof(ours));
    if (ours.Magic == SMP2P_MAGIC) {
        if (ours.Valid < 2u) {
            for (ULONG w = 0; w < 4u; w++) {
                ULONG nw = 0;
                RtlCopyMemory(&nw, ipaName + 4u * w, 4u);
                SmemWr(at + 40u + 4u * w, nw);
            }
            SmemWr(at + 12u, 16u | (2u << 16));
        }
        SmemWr(at + 36u, 0u);
        SmemWr(at + 56u, 0u);
        (VOID)SmemRd(at + 56u);
        IpccRingMpss(IPCC_SIG_SMP2P);
        return;
    }
    SmemWr(at + 0u,  SMP2P_MAGIC);
    SmemWr(at + 4u,  SMP2P_VERSION | (SMP2P_SSR_ACK << 8));
    SmemWr(at + 8u,  (ULONG)SMEM_HOST_APPS | ((ULONG)SMEM_HOST_MPSS << 16));
    SmemWr(at + 12u, 16u | (2u << 16));
    SmemWr(at + 16u, 0u);
    for (ULONG w = 0; w < 4u; w++) {
        ULONG nw = 0;
        RtlCopyMemory(&nw, name + 4u * w, 4u);
        SmemWr(at + 20u + 4u * w, nw);
    }
    SmemWr(at + 36u, 0u);
    for (ULONG w = 0; w < 4u; w++) {
        ULONG nw = 0;
        RtlCopyMemory(&nw, ipaName + 4u * w, 4u);
        SmemWr(at + 40u + 4u * w, nw);
    }
    SmemWr(at + 56u, 0u);
    IpccRingMpss(IPCC_SIG_SMP2P);
}

VOID
BmSmp2pSetStop(VOID)
{
    ULONG sz = 0, at = SmemFindMpssItem(ITEM_SMP2P_MPSS_OURS, &sz);
    if (!at || sz < sizeof(SMP2P_ITEM)) return;
    SmemWr(at + 36u, SmemRd(at + 36u) | 1u);
    (VOID)SmemRd(at + 36u);
    IpccRingMpss(IPCC_SIG_SMP2P);
}

BOOLEAN
BmSmp2pReadSlave(ULONG *ValOut, ULONG *FlagsOut)
{
    ULONG sz = 0, at = SmemFindMpssItem(ITEM_SMP2P_MPSS_THEIRS, &sz);
    SMP2P_ITEM item;
    BOOLEAN foundSlave = FALSE;

    if (!at || sz < sizeof(SMP2P_ITEM)) return FALSE;
    SmemReadBytes(at, &item, sizeof(item));
    if (item.Magic != SMP2P_MAGIC || item.Valid == 0 || item.Valid > 16u) return FALSE;

    if (((item.Version >> 8) & SMP2P_SSR_ACK) != 0 &&
        (((item.Flags & SMP2P_FLAG_RESTART_DONE) != 0) != gSmp2pSsrAck)) {
        ULONG oursSz = 0, ours = SmemFindMpssItem(ITEM_SMP2P_MPSS_OURS, &oursSz);
        if (ours && oursSz >= sizeof(SMP2P_ITEM)) {
            ULONG fl = SmemRd(ours + 16u) & ~SMP2P_FLAG_RESTART_ACK;
            gSmp2pSsrAck = !gSmp2pSsrAck;
            SmemWr(ours + 16u, fl | (gSmp2pSsrAck ? SMP2P_FLAG_RESTART_ACK : 0u));
            (VOID)SmemRd(ours + 16u);
            IpccRingMpss(IPCC_SIG_SMP2P);
        }
    }

    for (ULONG i = 0; i < item.Valid; i++) {
        if (item.Entry[i].Name[0] == 'i' && item.Entry[i].Name[1] == 'p' &&
            item.Entry[i].Name[2] == 'a' && item.Entry[i].Name[3] == '\0') {
            ULONG cur = item.Entry[i].Value;
            BOOLEAN fire = (!gSmp2pIpaInSeen && (cur & 1u) != 0u) ||
                           (gSmp2pIpaInSeen && ((cur ^ gSmp2pIpaInVal) & 1u) != 0u);
            gSmp2pIpaInSeen = TRUE;
            gSmp2pIpaInVal  = cur;
            if (fire && gSmp2pIpaClkOn) {
                BmSmp2pSetIpaClk(TRUE, TRUE);
            }
        }
        if (RtlCompareMemory(item.Entry[i].Name, "slave-kernel", 12) == 12) {
            if (ValOut) *ValOut = item.Entry[i].Value;
            if (FlagsOut) *FlagsOut = item.Flags;
            foundSlave = TRUE;
        }
    }
    return foundSlave;
}

VOID
BmReadCrashReason(CHAR *Out, SIZE_T Cap)
{
    ULONG sz = 0, at, len, o = 0;
    CHAR raw[256];
    if (!Out || Cap < 2) return;
    Out[0] = '\0';
    at = SmemFindMpssItem(ITEM_MPSS_CRASH_REASON, &sz);
    if (!at || !sz) at = SmemFindItemInPart(SMEM_HOST_GLOBAL, SMEM_HOST_GLOBAL, ITEM_MPSS_CRASH_REASON, &sz);
    if (!at || !sz) return;
    len = (sz < sizeof(raw) - 1) ? sz : (ULONG)(sizeof(raw) - 1);
    RtlZeroMemory(raw, sizeof(raw));
    SmemReadBytes(at, raw, len);
    for (ULONG i = 0; i < len && o + 1 < Cap; i++) {
        UCHAR c = (UCHAR)raw[i];
        if (c == 0) break;
        if (c >= 0x20 && c < 0x7F) Out[o++] = (CHAR)c;
        else if (c == '\r' || c == '\n' || c == '\t') Out[o++] = ' ';
    }
    Out[o] = '\0';
}

/* ---- GLINK-SMEM Ring Transport ---- */
static BOOLEAN
GlinkWriteRawLocked(USHORT Cmd, USHORT P1, ULONG P2, const VOID *Payload, ULONG Len)
{
    ULONG aligned = (8u + Len + 7u) & ~7u;
    ULONG tail, head, freeBytes, pos;
    UCHAR hdr[8];

    if (!gGlink.DescOff || !gGlink.OurQOff || gGlink.OurQSz < aligned + 8u) return FALSE;
    tail = SmemRd(gGlink.DescOff + 0u);
    head = SmemRd(gGlink.DescOff + 4u);
    if (head >= gGlink.OurQSz || tail >= gGlink.OurQSz) return FALSE;
    freeBytes = (tail <= head) ? (gGlink.OurQSz - head + tail) : (tail - head);
    if (freeBytes < aligned + 8u) return FALSE;

    hdr[0] = (UCHAR)(Cmd & 0xFFu);
    hdr[1] = (UCHAR)(Cmd >> 8);
    hdr[2] = (UCHAR)(P1 & 0xFFu);
    hdr[3] = (UCHAR)(P1 >> 8);
    RtlCopyMemory(hdr + 4, &P2, 4);

    pos = head;
    for (ULONG i = 0; i < aligned; i += 4u) {
        ULONG w = 0;
        for (ULONG b = 0; b < 4u; b++) {
            ULONG idx = i + b;
            UCHAR byte = (idx < 8u) ? hdr[idx]
                : ((Payload && idx - 8u < Len) ? ((const UCHAR *)Payload)[idx - 8u] : 0u);
            w |= (ULONG)byte << (b * 8u);
        }
        SmemWr(gGlink.OurQOff + pos, w);
        pos = (pos + 4u == gGlink.OurQSz) ? 0u : pos + 4u;
    }
    SmemWr(gGlink.DescOff + 4u, pos);
    (VOID)SmemRd(gGlink.DescOff + 4u);
    IpccRingMpss(IPCC_SIG_GLINK);
    gGlink.TxCount++;
    return TRUE;
}

static VOID
GlinkAddIntentLocked(ULONG Id, ULONG Size)
{
    LONG freeIdx = -1;
    if (!Id || !Size) return;
    if (gGlink.IntentLogCount < 4u) {
        gGlink.IntentLogCount++;
        BmLog("GLINK: peer intent #%u id=%u sz=0x%x", gGlink.IntentLogCount, Id, Size);
    }
    if (gGlink.IntentReqPending && Size >= gGlink.IntentReqSize) {
        gGlink.IntentReqPending   = FALSE;
        gGlink.IntentReqSize      = 0;
        gGlink.IntentReqWaitTurns = 0;
    }
    for (ULONG i = 0; i < GLINK_MAX_INTENTS; i++) {
        if (gGlink.TheirIntents[i].Valid && gGlink.TheirIntents[i].Id == Id) {
            gGlink.TheirIntents[i].Size = Size;
            gGlink.TheirIntents[i].Busy = FALSE;
            return;
        }
        if (!gGlink.TheirIntents[i].Valid && freeIdx < 0) freeIdx = (LONG)i;
    }
    if (freeIdx >= 0) {
        gGlink.TheirIntents[freeIdx].Id = Id;
        gGlink.TheirIntents[freeIdx].Size = Size;
        gGlink.TheirIntents[freeIdx].Valid = TRUE;
        gGlink.TheirIntents[freeIdx].Busy = FALSE;
        gGlink.TheirIntentCount++;
    }
}

static BOOLEAN
GlinkTakeIntentLocked(ULONG MinSize, ULONG *IidOut)
{
    LONG best = -1;
    for (ULONG i = 0; i < GLINK_MAX_INTENTS; i++) {
        if (!gGlink.TheirIntents[i].Valid || gGlink.TheirIntents[i].Busy ||
            gGlink.TheirIntents[i].Size < MinSize) {
            continue;
        }
        if (best < 0 || gGlink.TheirIntents[i].Size < gGlink.TheirIntents[best].Size) {
            best = (LONG)i;
        }
    }
    if (best < 0) return FALSE;
    if (gGlink.IntentReqPending && gGlink.TheirIntents[best].Size >= gGlink.IntentReqSize) {
        gGlink.IntentReqPending   = FALSE;
        gGlink.IntentReqSize      = 0;
        gGlink.IntentReqWaitTurns = 0;
    }
    gGlink.TheirIntents[best].Busy = TRUE;
    *IidOut = gGlink.TheirIntents[best].Id;
    return TRUE;
}

static VOID
GlinkCompleteIntentLocked(ULONG Iid, BOOLEAN Reuse)
{
    for (ULONG i = 0; i < GLINK_MAX_INTENTS; i++) {
        if (gGlink.TheirIntents[i].Valid && gGlink.TheirIntents[i].Id == Iid) {
            gGlink.TheirIntents[i].Busy = FALSE;
            if (!Reuse) {
                gGlink.TheirIntents[i].Valid = FALSE;
                if (gGlink.TheirIntentCount > 0) gGlink.TheirIntentCount--;
            }
            return;
        }
    }
}

static VOID
GlinkQueueIntentsLocked(VOID)
{
    static const ULONG sizes[10] = {
        0x800, 0x800, 0x800, 0x800, 0x800,
        0x2000, 0x2000, 0x2000, 0x4400, 0x4400
    };
    ULONG pairs[20];
    if (gGlink.IntentsSent) return;
    gGlink.IntentsSent = TRUE;
    for (ULONG i = 0; i < 10; i++) {
        pairs[2 * i]     = sizes[i];
        pairs[2 * i + 1] = ++gGlink.NextOurIid;
    }
    (VOID)GlinkWriteRawLocked(GLINK_CMD_INTENT, GLINK_OUR_CID, 10u, pairs, sizeof(pairs));
}

VOID
BmGlinkInitPreboot(VOID)
{
    ULONG desc = SmemAllocMpssItem(ITEM_GLINK_DESCRIPTOR, 32u);
    ULONG ourQ = SmemAllocMpssItem(ITEM_GLINK_OUR_QUEUE, GLINK_QUEUE_SIZE);
    if (!desc || !ourQ) {
        BmLog("GLINK: preboot alloc failed desc=0x%x ourQ=0x%x", desc, ourQ);
        return;
    }
    BmLockAcquire(&gGlinkLock);
    RtlZeroMemory(&gGlink, sizeof(gGlink));
    gGlink.DescOff     = desc;
    gGlink.OurQOff     = ourQ;
    gGlink.OurQSz      = GLINK_QUEUE_SIZE;
    gGlink.OurFeatures = GLINK_FEATURE_INTENT_REUSE;
    for (ULONG off = 0; off < 32u; off += 4u) SmemWr(desc + off, 0u);
    (VOID)SmemRd(desc + 12u);
    BmLockRelease(&gGlinkLock);
}

static BOOLEAN
GlinkLocateQueuesLocked(VOID)
{
    ULONG dSz = 0, oSz = 0, tSz = 0;
    if (gGlink.Ready) return TRUE;
    gGlink.DescOff   = SmemFindMpssItem(ITEM_GLINK_DESCRIPTOR, &dSz);
    gGlink.OurQOff   = SmemFindMpssItem(ITEM_GLINK_OUR_QUEUE, &oSz);
    gGlink.TheirQOff = SmemFindMpssItem(ITEM_GLINK_THEIR_QUEUE, &tSz);
    if (!gGlink.DescOff) { gGlink.DescOff = SmemAllocMpssItem(ITEM_GLINK_DESCRIPTOR, 32u); dSz = 32u; }
    if (!gGlink.OurQOff) { gGlink.OurQOff = SmemAllocMpssItem(ITEM_GLINK_OUR_QUEUE, GLINK_QUEUE_SIZE); oSz = GLINK_QUEUE_SIZE; }
    gGlink.OurQSz   = oSz;
    gGlink.TheirQSz = tSz;
    gGlink.Ready    = (gGlink.DescOff != 0 && dSz >= 16u &&
                       gGlink.OurQOff != 0 && oSz >= 1024u &&
                       gGlink.TheirQOff != 0 && tSz >= 1024u);
    if (gGlink.Ready) {
        BmLog("GLINK: queues ready desc=0x%x our=0x%x/%u their=0x%x/%u",
              gGlink.DescOff, gGlink.OurQOff, gGlink.OurQSz, gGlink.TheirQOff, gGlink.TheirQSz);
        if (!gGlink.VersionSent) {
            SmemWr(gGlink.DescOff + 4u, 0u);
            SmemWr(gGlink.DescOff + 8u, 0u);
            (VOID)SmemRd(gGlink.DescOff + 8u);
            gGlink.VersionSent = GlinkWriteRawLocked(GLINK_CMD_VERSION, 1u, gGlink.OurFeatures, NULL, 0);
        } else {
            IpccRingMpss(IPCC_SIG_GLINK);
        }
    }
    return gGlink.Ready;
}

BOOLEAN
BmGlinkIsOpen(VOID)
{
    return gGlink.IpcrtrOpen;
}

LONG
BmGlinkSendQrtr(const VOID *Data, ULONG Len)
{
    ULONG iid = 0;
    PUCHAR frame;
    BOOLEAN sent;

    BmLockAcquire(&gGlinkLock);
    if (!gGlink.IpcrtrOpen) {
        BmLockRelease(&gGlinkLock);
        return -107; /* ENOTCONN */
    }
    if (!GlinkTakeIntentLocked(Len, &iid)) {
        if (!gGlink.IntentReqPending || Len > gGlink.IntentReqSize || ++gGlink.IntentReqWaitTurns >= 80u) {
            if (GlinkWriteRawLocked(GLINK_CMD_RX_INTENT_REQ, GLINK_OUR_CID, Len, NULL, 0)) {
                gGlink.IntentReqPending   = TRUE;
                gGlink.IntentReqSize      = Len;
                gGlink.IntentReqWaitTurns = 0;
            }
        }
        BmLockRelease(&gGlinkLock);
        return -11; /* EAGAIN */
    }
    frame = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, 8u + Len, BIXI_MODEM_TAG);
    if (!frame) {
        GlinkCompleteIntentLocked(iid, TRUE);
        BmLockRelease(&gGlinkLock);
        return -12;
    }
    RtlCopyMemory(frame, &Len, 4);
    RtlZeroMemory(frame + 4, 4);
    RtlCopyMemory(frame + 8, Data, Len);
    sent = GlinkWriteRawLocked(GLINK_CMD_TX_DATA, GLINK_OUR_CID, iid, frame, 8u + Len);
    ExFreePoolWithTag(frame, BIXI_MODEM_TAG);
    if (!sent) GlinkCompleteIntentLocked(iid, TRUE);
    BmLockRelease(&gGlinkLock);
    return sent ? 0 : -5;
}

VOID
BmGlinkPollRx(VOID)
{
    ULONG tail, head;
    BOOLEAN stopLoop = FALSE;

    if (!gSmemBase) return;
    BmLockAcquire(&gGlinkLock);
    if (!gGlink.Ready && !GlinkLocateQueuesLocked()) {
        BmLockRelease(&gGlinkLock);
        return;
    }
    tail = SmemRd(gGlink.DescOff + 8u);
    head = SmemRd(gGlink.DescOff + 12u);
    if (tail >= gGlink.TheirQSz || head >= gGlink.TheirQSz) {
        if (head < gGlink.TheirQSz) {
            SmemWr(gGlink.DescOff + 8u, head);
            (VOID)SmemRd(gGlink.DescOff + 8u);
        }
        BmLockRelease(&gGlinkLock);
        return;
    }

    while (!stopLoop && tail != head && tail < gGlink.TheirQSz && head < gGlink.TheirQSz) {
        ULONG w0 = SmemRd(gGlink.TheirQOff + tail);
        ULONG w1 = SmemRd(gGlink.TheirQOff + ((tail + 4u) % gGlink.TheirQSz));
        USHORT cmd = (USHORT)(w0 & 0xFFFFu);
        USHORT p1  = (USHORT)(w0 >> 16);
        ULONG  p2  = w1;

        tail = (tail + 8u) % gGlink.TheirQSz;
        gGlink.RxCount++;
        if (gGlink.RxLogCount < 20u) {
            gGlink.RxLogCount++;
            BmLog("GLINK rx #%u cmd=%u p1=%u p2=0x%x", gGlink.RxCount, cmd, p1, p2);
        }

        switch (cmd) {
        case GLINK_CMD_VERSION:
            (VOID)GlinkWriteRawLocked(GLINK_CMD_VERSION_ACK, p1, p2 & gGlink.OurFeatures, NULL, 0);
            if (!gGlink.VersionSent) {
                gGlink.VersionSent = GlinkWriteRawLocked(GLINK_CMD_VERSION, 1u, gGlink.OurFeatures, NULL, 0);
            }
            break;

        case GLINK_CMD_VERSION_ACK:
            if (p1 == 1u && (p2 & gGlink.OurFeatures) != gGlink.OurFeatures) {
                gGlink.OurFeatures &= p2;
                (VOID)GlinkWriteRawLocked(GLINK_CMD_VERSION, 1u, gGlink.OurFeatures, NULL, 0);
            } else {
                gGlink.Agreed = TRUE;
                if (!gGlink.IpcrtrAsked) {
                    gGlink.IpcrtrAsked = TRUE;
                    (VOID)GlinkWriteRawLocked(GLINK_CMD_OPEN, GLINK_OUR_CID, 7u, "IPCRTR", 7u);
                }
            }
            break;

        case GLINK_CMD_OPEN: {
            CHAR cname[32];
            ULONG nlen = p2 & 0xFFFFu;
            ULONG alignedLen = (nlen + 7u) & ~7u;
            RtlZeroMemory(cname, sizeof(cname));
            if (nlen == 0 || alignedLen > gGlink.TheirQSz) {
                tail = head;
                stopLoop = TRUE;
                break;
            }
            for (ULONG i = 0; i < alignedLen && i < sizeof(cname) - 1u; i += 4u) {
                ULONG cw = SmemRd(gGlink.TheirQOff + ((tail + i) % gGlink.TheirQSz));
                ULONG take = (sizeof(cname) - 1u - i >= 4u) ? 4u : (sizeof(cname) - 1u - i);
                RtlCopyMemory(cname + i, &cw, take);
            }
            cname[(nlen < sizeof(cname)) ? nlen : (sizeof(cname) - 1u)] = '\0';
            tail = (tail + alignedLen) % gGlink.TheirQSz;
            if (gGlink.OpenLogCount < 16u) {
                gGlink.OpenLogCount++;
                BmLog("GLINK open rcid=%u name=%hs", p1, cname);
            }
            (VOID)GlinkWriteRawLocked(GLINK_CMD_OPEN_ACK, p1, 0, NULL, 0);
            if (RtlCompareMemory(cname, "IPCRTR", 7) == 7) {
                gGlink.TheirCid = p1;
                if (!gGlink.IpcrtrAsked) {
                    gGlink.IpcrtrAsked = TRUE;
                    (VOID)GlinkWriteRawLocked(GLINK_CMD_OPEN, GLINK_OUR_CID, 7u, "IPCRTR", 7u);
                }
                if (gGlink.IpcrtrAck && !gGlink.IpcrtrOpen) {
                    gGlink.IpcrtrOpen = TRUE;
                    InterlockedExchange(&gModem.GlinkOpen, 1);
                    GlinkQueueIntentsLocked();
                    if (gGlink.TheirIntentCount == 0) {
                        (VOID)GlinkWriteRawLocked(GLINK_CMD_RX_INTENT_REQ, GLINK_OUR_CID, 0x800u, NULL, 0);
                    }
                    BmLog("GLINK IPCRTR channel OPEN (rcid=%u)", p1);
                    stopLoop = TRUE;
                }
            }
            break;
        }

        case GLINK_CMD_OPEN_ACK:
            if (p1 == GLINK_OUR_CID) {
                gGlink.IpcrtrAck = TRUE;
                if (gGlink.TheirCid != 0 && !gGlink.IpcrtrOpen) {
                    gGlink.IpcrtrOpen = TRUE;
                    InterlockedExchange(&gModem.GlinkOpen, 1);
                    GlinkQueueIntentsLocked();
                    if (gGlink.TheirIntentCount == 0) {
                        (VOID)GlinkWriteRawLocked(GLINK_CMD_RX_INTENT_REQ, GLINK_OUR_CID, 0x800u, NULL, 0);
                    }
                    BmLog("GLINK IPCRTR channel OPEN via OPEN_ACK (rcid=%u)", gGlink.TheirCid);
                    stopLoop = TRUE;
                }
            }
            break;

        case GLINK_CMD_INTENT:
            if (p2 > 64u || p2 * 8u > gGlink.TheirQSz) {
                tail = head;
                stopLoop = TRUE;
                break;
            }
            for (ULONG i = 0; i < p2; i++) {
                ULONG isz = SmemRd(gGlink.TheirQOff + ((tail + i * 8u) % gGlink.TheirQSz));
                ULONG iid = SmemRd(gGlink.TheirQOff + ((tail + i * 8u + 4u) % gGlink.TheirQSz));
                if (p1 == gGlink.TheirCid && gGlink.TheirCid != 0) GlinkAddIntentLocked(iid, isz);
            }
            tail = (tail + p2 * 8u) % gGlink.TheirQSz;
            break;

        case GLINK_CMD_RX_DONE:
        case GLINK_CMD_RX_DONE_REUSE:
            if (p1 == gGlink.TheirCid && gGlink.TheirCid != 0) {
                GlinkCompleteIntentLocked(p2, cmd == GLINK_CMD_RX_DONE_REUSE);
            }
            break;

        case GLINK_CMD_RX_INTENT_REQ:
            if (p1 == gGlink.TheirCid && gGlink.TheirCid != 0) {
                if (!gGlink.IntentsSent) {
                    GlinkQueueIntentsLocked();
                } else if (p2 > 0x4400u && p2 <= 0x8000u) {
                    ULONG pair[2] = { p2, ++gGlink.NextOurIid };
                    (VOID)GlinkWriteRawLocked(GLINK_CMD_INTENT, GLINK_OUR_CID, 1u, pair, sizeof(pair));
                }
                (VOID)GlinkWriteRawLocked(GLINK_CMD_RX_INTENT_REQ_ACK, GLINK_OUR_CID, 1u, NULL, 0);
            }
            break;

        case GLINK_CMD_RX_INTENT_REQ_ACK:
            if (p1 == gGlink.TheirCid && gGlink.TheirCid != 0) {
                if (p2 == 0) {
                    BmLog("GLINK: peer NACKed intent req (sz=0x%x)", gGlink.IntentReqSize);
                    gGlink.IntentReqPending = FALSE;
                    gGlink.IntentReqSize    = 0;
                }
            }
            break;

        case GLINK_CMD_CLOSE_ACK:
        case GLINK_CMD_SIGNALS:
            break;

        case GLINK_CMD_READ_NOTIF:
            IpccRingMpss(IPCC_SIG_GLINK);
            break;

        case GLINK_CMD_TX_SHORT_DATA:
            tail = (tail + 16u) % gGlink.TheirQSz;
            break;

        case GLINK_CMD_TX_DATA:
        case GLINK_CMD_TX_DATA_CONT: {
            ULONG fragSz = SmemRd(gGlink.TheirQOff + tail);
            ULONG leftSz = SmemRd(gGlink.TheirQOff + ((tail + 4u) % gGlink.TheirQSz));
            ULONG alignedFrag = (fragSz + 7u) & ~7u;

            tail = (tail + 8u) % gGlink.TheirQSz;
            if (alignedFrag > gGlink.TheirQSz) {
                tail = head;
                stopLoop = TRUE;
                break;
            }
            if (p1 == gGlink.TheirCid && gGlink.TheirCid != 0) {
                if (cmd == GLINK_CMD_TX_DATA) {
                    ULONGLONG tot = (ULONGLONG)fragSz + (ULONGLONG)leftSz;
                    gGlink.ReasmActive = TRUE;
                    gGlink.ReasmLen    = 0;
                    gGlink.ReasmTotal  = (ULONG)tot;
                    gGlink.ReasmDrop   = (tot == 0 || tot > GLINK_REASM_MAX);
                }
                if (gGlink.ReasmActive && !gGlink.ReasmDrop) {
                    if ((ULONGLONG)gGlink.ReasmLen + fragSz > gGlink.ReasmTotal ||
                        (ULONGLONG)gGlink.ReasmLen + fragSz > GLINK_REASM_MAX) {
                        gGlink.ReasmDrop = TRUE;
                    } else {
                        for (ULONG i = 0; i < fragSz; i += 4u) {
                            ULONG dw = SmemRd(gGlink.TheirQOff + ((tail + i) % gGlink.TheirQSz));
                            ULONG take = (fragSz - i >= 4u) ? 4u : (fragSz - i);
                            RtlCopyMemory(gGlink.ReasmBuf + gGlink.ReasmLen + i, &dw, take);
                        }
                        gGlink.ReasmLen += fragSz;
                    }
                }
                tail = (tail + alignedFrag) % gGlink.TheirQSz;
                SmemWr(gGlink.DescOff + 8u, tail);
                (VOID)SmemRd(gGlink.DescOff + 8u);
                if (leftSz == 0) {
                    ULONG pktLen = (!gGlink.ReasmDrop && gGlink.ReasmActive &&
                                    gGlink.ReasmLen == gGlink.ReasmTotal) ? gGlink.ReasmLen : 0u;
                    gGlink.ReasmActive = FALSE;
                    if (gGlink.OurFeatures & GLINK_FEATURE_INTENT_REUSE) {
                        (VOID)GlinkWriteRawLocked(GLINK_CMD_RX_DONE_REUSE, GLINK_OUR_CID, p2, NULL, 0);
                    } else {
                        ULONG pair[2] = { 0x4400u, ++gGlink.NextOurIid };
                        (VOID)GlinkWriteRawLocked(GLINK_CMD_RX_DONE, GLINK_OUR_CID, p2, NULL, 0);
                        (VOID)GlinkWriteRawLocked(GLINK_CMD_INTENT, GLINK_OUR_CID, 1u, pair, sizeof(pair));
                    }
                    if (pktLen != 0) {
                        BmLockRelease(&gGlinkLock);
                        BmQrtrInput(gGlink.ReasmBuf, pktLen);
                        BmLockAcquire(&gGlinkLock);
                    }
                }
                tail = SmemRd(gGlink.DescOff + 8u);
                head = SmemRd(gGlink.DescOff + 12u);
                continue;
            }
            tail = (tail + alignedFrag) % gGlink.TheirQSz;
            break;
        }

        case GLINK_CMD_CLOSE:
            (VOID)GlinkWriteRawLocked(GLINK_CMD_CLOSE_ACK, p1, 0, NULL, 0);
            break;

        default:
            BmLog("GLINK: unknown cmd=%u p1=%u p2=0x%x (resync %u->%u)", cmd, p1, p2, tail, head);
            tail = head;
            stopLoop = TRUE;
            break;
        }
        SmemWr(gGlink.DescOff + 8u, tail);
        (VOID)SmemRd(gGlink.DescOff + 8u);
        head = SmemRd(gGlink.DescOff + 12u);
    }

    BmLockRelease(&gGlinkLock);
}

VOID
BmGlinkLogDiag(ULONG Tick)
{
    ULONG sv = 0, sf = 0;
    BOOLEAN hasSmp2p = BmSmp2pReadSlave(&sv, &sf);
    BmLog("GLINK diag tick=%u ready=%u agreed=%u open=%u tx=%u rx=%u intents=%u smp2p=(%u,0x%x,0x%x)",
          Tick, gGlink.Ready ? 1 : 0, gGlink.Agreed ? 1 : 0, gGlink.IpcrtrOpen ? 1 : 0,
          gGlink.TxCount, gGlink.RxCount, gGlink.TheirIntentCount,
          hasSmp2p ? 1 : 0, sv, sf);
}
