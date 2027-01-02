/*
 * modem_services.c — APPS-side QRTR Services Required by SM8750 MPSS on bixi:
 *   1. RMTFS       (0x0E, v1, inst 0) — 100% read-only EFS snapshots + RAM CoW shadow
 *   2. MEMSHARE    (0x34, v1, inst 1) — DHMS dynamic DMA slabs + TrustZone HYP_ASSIGN
 *   3. SERVREG_LOC (0x40, v1, inst 1) — Protection domain locator
 *   4. TFTP / RFS  (0x1000, v1, inst 0) — RFC 1350 + Qualcomm options (rsize/seek/unlink)
 *   5. QTEELS      (0x0423, v1, inst 0) — Smart Transmit IND hold (prevents Code (1,3,1) crash)
 *
 * Safety: Physical UFS EFS partitions are NEVER opened or written.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "bixi_modem.h"

/* ---- WCOMB-safe byte/qword copy helpers ---- */
static VOID
WcombWrite(volatile UCHAR *Dst, const UCHAR *Src, ULONG Len)
{
    ULONG i = 0;
    while (i < Len && ((((ULONG_PTR)(Dst + i)) & 7u) != 0 || (((ULONG_PTR)(Src + i)) & 7u) != 0)) {
        Dst[i] = Src[i];
        i++;
    }
    while (i + 8u <= Len) {
        *(volatile ULONGLONG *)(Dst + i) = *(const ULONGLONG *)(Src + i);
        i += 8u;
    }
    while (i < Len) {
        Dst[i] = Src[i];
        i++;
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static VOID
WcombRead(UCHAR *Dst, volatile const UCHAR *Src, ULONG Len)
{
    ULONG i = 0;
    __asm__ volatile("dmb ishld" ::: "memory");
    while (i < Len && ((((ULONG_PTR)(Src + i)) & 7u) != 0 || (((ULONG_PTR)(Dst + i)) & 7u) != 0)) {
        Dst[i] = Src[i];
        i++;
    }
    while (i + 8u <= Len) {
        *(ULONGLONG *)(Dst + i) = *(volatile const ULONGLONG *)(Src + i);
        i += 8u;
    }
    while (i < Len) {
        Dst[i] = Src[i];
        i++;
    }
}

static VOID
SvcSendQmiResp(ULONG Port, ULONG ToNode, ULONG ToPort, USHORT TxnId, USHORT MsgId, const UCHAR *Tlvs, ULONG TlvLen)
{
    UCHAR pkt[1024];
    ULONG n = BmQmiEncode(pkt, sizeof(pkt), 0x02u, TxnId, MsgId, Tlvs, (USHORT)TlvLen);
    if (n > 0) (VOID)BmQrtrSend(Port, ToNode, ToPort, pkt, n);
}

/* ============================================================================
 * 1. RMTFS (QMI service 0x0E, v1, inst 0) — Read-Only EFS + RAM CoW Shadow
 * ============================================================================ */
#define QMI_RMTFS_OPEN          0x0001u
#define QMI_RMTFS_CLOSE         0x0002u
#define QMI_RMTFS_RW_IOVEC      0x0003u
#define QMI_RMTFS_ALLOC_BUFF    0x0004u
#define QMI_RMTFS_GET_DEV_ERROR 0x0005u

#define RMTFS_SECTOR_SIZE       512u
#define RMTFS_SHARED_SIZE       0x00400000u /* 4 MiB */
#define RMTFS_MAX_CALLERS       16u

typedef struct _RMTFS_PART {
    const CHAR *ReqPath;
    const CHAR *ShortName;
    const CHAR *PartName;
    PCWSTR      FileName;
    ULONG       MaxBytes;
    PUCHAR      Shadow;
    BOOLEAN     ShadowLoaded;
} RMTFS_PART;

static RMTFS_PART gRmtfsParts[4] = {
    { "/boot/modem_fs1", "modem_fs1", "modemst1", L"modemst1.bin", 0x00800000u, NULL, FALSE },
    { "/boot/modem_fs2", "modem_fs2", "modemst2", L"modemst2.bin", 0x00800000u, NULL, FALSE },
    { "/boot/modem_fsg", "modem_fsg", "fsg",      L"fsg.bin",      0x00800000u, NULL, FALSE },
    { "/boot/modem_fsc", "modem_fsc", "fsc",      L"fsc.bin",      0x00100000u, NULL, FALSE },
};

static struct {
    BOOLEAN Open;
    ULONG   PartIdx;
    ULONG   RdOps, WrOps;
} gRmtfsCallers[RMTFS_MAX_CALLERS];

static ULONG           gRmtfsPort = 0;
static volatile UCHAR *gRmtfsVa = NULL;
static ULONGLONG       gRmtfsPa = 0;
static BOOLEAN         gRmtfsAssigned = FALSE;

static BOOLEAN
RmtfsEnsureSharedBuf(VOID)
{
    PHYSICAL_ADDRESS low, high, boundary;
    ULONGLONG res1 = 0;
    LONG rc;

    if (gRmtfsAssigned && gRmtfsVa) return TRUE;
    if (!gRmtfsVa) {
        low.QuadPart = 0;
        high.QuadPart = 0xFFFFFFFFULL;
        boundary.QuadPart = 0;
        gRmtfsVa = (volatile UCHAR *)MmAllocateContiguousNodeMemory(
            RMTFS_SHARED_SIZE, low, high, boundary,
            PAGE_READWRITE | PAGE_WRITECOMBINE, MM_ANY_NODE_OK);
        if (!gRmtfsVa) {
            high.QuadPart = 0xFFFFFFFFFULL; /* 36-bit fallback */
            gRmtfsVa = (volatile UCHAR *)MmAllocateContiguousNodeMemory(
                RMTFS_SHARED_SIZE, low, high, boundary,
                PAGE_READWRITE | PAGE_WRITECOMBINE, MM_ANY_NODE_OK);
        }
        if (!gRmtfsVa) {
            BmLog("RMTFS: failed to alloc 4 MiB contiguous shared buffer");
            return FALSE;
        }
        gRmtfsPa = (ULONGLONG)MmGetPhysicalAddress((PVOID)gRmtfsVa).QuadPart;
        for (ULONG i = 0; i < RMTFS_SHARED_SIZE; i += 8) {
            *(volatile ULONGLONG *)(gRmtfsVa + i) = 0ULL;
        }
        __asm__ volatile("dsb sy" ::: "memory");
    }
    rc = BmTzAssignMem(gRmtfsPa, RMTFS_SHARED_SIZE, BIXI_VMID_MSS_MSA, TRUE, &res1);
    BmLog("RMTFS: shared buf pa=0x%llx sz=0x%x hyp_assign=(%d,0x%llx)", gRmtfsPa, RMTFS_SHARED_SIZE, rc, res1);
    if (rc != 0 || res1 != 0) return FALSE;
    gRmtfsAssigned = TRUE;
    return TRUE;
}

static BOOLEAN
RmtfsEnsureShadow(RMTFS_PART *P)
{
    WCHAR path[192];
    ULONG got = 0;
    NTSTATUS st;

    if (P->Shadow && P->ShadowLoaded) return TRUE;
    if (!P->Shadow) {
        P->Shadow = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, P->MaxBytes, BIXI_MODEM_TAG);
        if (!P->Shadow) return FALSE;
    }
    RtlZeroMemory(P->Shadow, P->MaxBytes);
    RtlStringCchPrintfW(path, RTL_NUMBER_OF(path), L"%ws\\efs\\%ws", BIXI_FW_ROOT, P->FileName);
    st = BmReadFileRange(path, 0, P->Shadow, P->MaxBytes, &got);
    P->ShadowLoaded = TRUE;
    BmLog("RMTFS: loaded RAM shadow %hs (%u / %u B, st=0x%x; UFS strictly read-only)",
          P->PartName, got, P->MaxBytes, (ULONG)st);
    return TRUE;
}

static LONG
RmtfsMatchPath(const CHAR *Path)
{
    for (ULONG i = 0; i < 4; i++) {
        if (strcmp(Path, gRmtfsParts[i].ReqPath) == 0 ||
            strcmp(Path, gRmtfsParts[i].ShortName) == 0 ||
            strcmp(Path, gRmtfsParts[i].PartName) == 0) {
            return (LONG)i;
        }
    }
    return -1;
}

static VOID
SvcRmtfsRx(PVOID Ctx, ULONG FromNode, ULONG FromPort, const UCHAR *Data, ULONG Size)
{
    USHORT txnId, msgId, tlvLen;
    const UCHAR *tlvs;
    UCHAR resp[128];
    ULONG rpos = 0;

    UNREFERENCED_PARAMETER(Ctx);
    if (Size < 7u) return;
    txnId  = (USHORT)Data[1] | ((USHORT)Data[2] << 8);
    msgId  = (USHORT)Data[3] | ((USHORT)Data[4] << 8);
    tlvLen = (USHORT)Data[5] | ((USHORT)Data[6] << 8);
    if (7u + tlvLen > Size) return;
    tlvs = Data + 7;

    switch (msgId) {
    case QMI_RMTFS_OPEN: {
        USHORT plen = 0;
        const UCHAR *pv = BmQmiFindTlv(tlvs, tlvLen, 0x01u, &plen);
        CHAR path[64];
        LONG pIdx, slot = -1;
        if (!pv || plen == 0) { BmQmiTlvPutResult(resp, sizeof(resp), &rpos, 1, 2); break; }
        RtlZeroMemory(path, sizeof(path));
        RtlCopyMemory(path, pv, (plen < sizeof(path) - 1) ? plen : (sizeof(path) - 1));
        pIdx = RmtfsMatchPath(path);
        if (pIdx < 0) {
            BmLog("RMTFS: OPEN unknown path=%hs", path);
            BmQmiTlvPutResult(resp, sizeof(resp), &rpos, 1, 1);
            break;
        }
        for (ULONG i = 1; i < RMTFS_MAX_CALLERS; i++) {
            if (!gRmtfsCallers[i].Open) { slot = (LONG)i; break; }
        }
        if (slot < 0) { BmQmiTlvPutResult(resp, sizeof(resp), &rpos, 1, 1); break; }
        gRmtfsCallers[slot].Open    = TRUE;
        gRmtfsCallers[slot].PartIdx = (ULONG)pIdx;
        gRmtfsCallers[slot].RdOps   = 0;
        gRmtfsCallers[slot].WrOps   = 0;
        BmLog("RMTFS: OPEN %hs -> %hs caller=%d", path, gRmtfsParts[pIdx].PartName, slot);
        BmQmiTlvPutResult(resp, sizeof(resp), &rpos, 0, 0);
        BmQmiTlvPutU32(resp, sizeof(resp), &rpos, 0x10u, (ULONG)slot);
        break;
    }

    case QMI_RMTFS_CLOSE: {
        USHORT clen = 0;
        const UCHAR *cv = BmQmiFindTlv(tlvs, tlvLen, 0x01u, &clen);
        ULONG cid = 0;
        if (!cv || clen < 4) { BmQmiTlvPutResult(resp, sizeof(resp), &rpos, 1, 2); break; }
        RtlCopyMemory(&cid, cv, 4);
        if (cid == 0 || cid >= RMTFS_MAX_CALLERS || !gRmtfsCallers[cid].Open) {
            BmQmiTlvPutResult(resp, sizeof(resp), &rpos, 1, 1);
            break;
        }
        BmLog("RMTFS: CLOSE caller=%u (%hs rd=%u wr=%u)",
              cid, gRmtfsParts[gRmtfsCallers[cid].PartIdx].PartName,
              gRmtfsCallers[cid].RdOps, gRmtfsCallers[cid].WrOps);
        gRmtfsCallers[cid].Open = FALSE;
        BmQmiTlvPutResult(resp, sizeof(resp), &rpos, 0, 0);
        break;
    }

    case QMI_RMTFS_ALLOC_BUFF: {
        USHORT l1 = 0, l2 = 0;
        const UCHAR *v1 = BmQmiFindTlv(tlvs, tlvLen, 0x01u, &l1);
        const UCHAR *v2 = BmQmiFindTlv(tlvs, tlvLen, 0x02u, &l2);
        ULONG cid = 0, bsz = 0;
        if (!v1 || l1 < 4 || !v2 || l2 < 4) { BmQmiTlvPutResult(resp, sizeof(resp), &rpos, 1, 2); break; }
        RtlCopyMemory(&cid, v1, 4);
        RtlCopyMemory(&bsz, v2, 4);
        if (!RmtfsEnsureSharedBuf() || bsz > RMTFS_SHARED_SIZE) {
            BmLog("RMTFS: ALLOC_BUFF cid=%u sz=0x%x FAILED", cid, bsz);
            BmQmiTlvPutResult(resp, sizeof(resp), &rpos, 1, 1);
            break;
        }
        BmLog("RMTFS: ALLOC_BUFF cid=%u sz=0x%x -> pa=0x%llx", cid, bsz, gRmtfsPa);
        BmQmiTlvPutResult(resp, sizeof(resp), &rpos, 0, 0);
        BmQmiTlvPutU64(resp, sizeof(resp), &rpos, 0x10u, gRmtfsPa);
        break;
    }

    case QMI_RMTFS_RW_IOVEC: {
        USHORT l1 = 0, l2 = 0, l3 = 0;
        const UCHAR *v1 = BmQmiFindTlv(tlvs, tlvLen, 0x01u, &l1);
        const UCHAR *v2 = BmQmiFindTlv(tlvs, tlvLen, 0x02u, &l2);
        const UCHAR *v3 = BmQmiFindTlv(tlvs, tlvLen, 0x03u, &l3);
        ULONG cid = 0, sec0 = 0, nsec0 = 0;
        BOOLEAN isWrite, ok = TRUE;
        UCHAR nent;

        if (!v1 || l1 < 4 || !v2 || l2 < 1 || !v3 || l3 < 1) {
            BmQmiTlvPutResult(resp, sizeof(resp), &rpos, 1, 2);
            break;
        }
        RtlCopyMemory(&cid, v1, 4);
        isWrite = (v2[0] != 0);
        nent    = v3[0];
        if (cid == 0 || cid >= RMTFS_MAX_CALLERS || !gRmtfsCallers[cid].Open ||
            1u + (ULONG)nent * 12u > l3 || !gRmtfsAssigned || !gRmtfsVa) {
            BmLog("RMTFS: RW_IOVEC invalid cid=%u nent=%u assigned=%d", cid, nent, gRmtfsAssigned ? 1 : 0);
            BmQmiTlvPutResult(resp, sizeof(resp), &rpos, 1, 1);
            break;
        }
        RMTFS_PART *p = &gRmtfsParts[gRmtfsCallers[cid].PartIdx];
        if (!RmtfsEnsureShadow(p)) {
            BmQmiTlvPutResult(resp, sizeof(resp), &rpos, 1, 1);
            break;
        }
        for (UCHAR i = 0; i < nent; i++) {
            ULONG sec = 0, poff = 0, nsec = 0;
            ULONGLONG byteLen, diskOff, bufOff;
            RtlCopyMemory(&sec,  v3 + 1 + i * 12 + 0, 4);
            RtlCopyMemory(&poff, v3 + 1 + i * 12 + 4, 4);
            RtlCopyMemory(&nsec, v3 + 1 + i * 12 + 8, 4);
            if (i == 0) { sec0 = sec; nsec0 = nsec; }
            byteLen = (ULONGLONG)nsec * RMTFS_SECTOR_SIZE;
            diskOff = (ULONGLONG)sec  * RMTFS_SECTOR_SIZE;
            if (byteLen == 0) continue;
            if ((ULONGLONG)poff >= gRmtfsPa && (ULONGLONG)poff < gRmtfsPa + RMTFS_SHARED_SIZE) {
                bufOff = (ULONGLONG)poff - gRmtfsPa;
            } else if (poff < RMTFS_SHARED_SIZE) {
                bufOff = poff;
            } else {
                ok = FALSE;
                break;
            }
            if (bufOff + byteLen > RMTFS_SHARED_SIZE || diskOff + byteLen > p->MaxBytes) {
                ok = FALSE;
                break;
            }
            if (isWrite) {
                WcombRead(p->Shadow + diskOff, gRmtfsVa + bufOff, (ULONG)byteLen);
                gRmtfsCallers[cid].WrOps++;
                gModem.RmtfsWrites++;
            } else {
                WcombWrite(gRmtfsVa + bufOff, p->Shadow + diskOff, (ULONG)byteLen);
                gRmtfsCallers[cid].RdOps++;
                gModem.RmtfsReads++;
            }
        }
        if ((gModem.RmtfsReads + gModem.RmtfsWrites) <= 16u || !ok) {
            BmLog("RMTFS: RW_IOVEC cid=%u part=%hs %hs nent=%u sec0=%u nsec0=%u -> %hs",
                  cid, p->PartName, isWrite ? "WR(ram)" : "RD(ram)", nent, sec0, nsec0, ok ? "OK" : "ERR");
        }
        BmQmiTlvPutResult(resp, sizeof(resp), &rpos, ok ? 0 : 1, ok ? 0 : 1);
        break;
    }

    case QMI_RMTFS_GET_DEV_ERROR: {
        USHORT clen = 0;
        const UCHAR *cv = BmQmiFindTlv(tlvs, tlvLen, 0x01u, &clen);
        ULONG cid = 0;
        if (!cv || clen < 4) { BmQmiTlvPutResult(resp, sizeof(resp), &rpos, 1, 2); break; }
        RtlCopyMemory(&cid, cv, 4);
        if (cid == 0 || cid >= RMTFS_MAX_CALLERS || !gRmtfsCallers[cid].Open) {
            BmQmiTlvPutResult(resp, sizeof(resp), &rpos, 1, 1);
            break;
        }
        BmQmiTlvPutResult(resp, sizeof(resp), &rpos, 0, 0);
        BmQmiTlvPutU8(resp, sizeof(resp), &rpos, 0x10u, 0u);
        break;
    }

    default:
        BmQmiTlvPutResult(resp, sizeof(resp), &rpos, 1, 1);
        break;
    }

    SvcSendQmiResp(gRmtfsPort, FromNode, FromPort, txnId, msgId, resp, rpos);
}

/* ============================================================================
 * 2. MEMSHARE / DHMS (QMI service 0x34, v1, inst 1)
 * ============================================================================ */
#define QMI_MEM_ALLOC_GENERIC   0x0022u
#define QMI_MEM_FREE_GENERIC    0x0023u
#define QMI_MEM_QUERY_SIZE      0x0024u

typedef struct _MEMSHARE_CLIENT {
    ULONG     ClientId;
    ULONG     DtsSize;
    BOOLEAN   Shared;
    BOOLEAN   Allocated;
    ULONGLONG Pa;
    ULONG     AllocSz;
    PVOID     SharedVa;   /* for Shared=TRUE contiguous alloc */
    PMDL      ExclMdl;    /* for Shared=FALSE unmapped contiguous pages */
} MEMSHARE_CLIENT;

static MEMSHARE_CLIENT gMemClients[7] = {
    { 0u, 0x00000000u, FALSE, FALSE, 0, 0, NULL, NULL },
    { 1u, 0x00500000u, FALSE, FALSE, 0, 0, NULL, NULL },
    { 2u, 0x00000000u, FALSE, FALSE, 0, 0, NULL, NULL },
    { 5u, 0x01000000u, TRUE,  FALSE, 0, 0, NULL, NULL },
    { 6u, 0x00400000u, TRUE,  FALSE, 0, 0, NULL, NULL },
    { 7u, 0x00100000u, TRUE,  FALSE, 0, 0, NULL, NULL },
    { 8u, 0x00100000u, TRUE,  FALSE, 0, 0, NULL, NULL },
};

static ULONG gMemsharePort = 0;

static MEMSHARE_CLIENT *
MemFindClient(ULONG Cid)
{
    for (ULONG i = 0; i < RTL_NUMBER_OF(gMemClients); i++) {
        if (gMemClients[i].ClientId == Cid) return &gMemClients[i];
    }
    return NULL;
}

static BOOLEAN
MemAllocBacking(MEMSHARE_CLIENT *C, ULONG ReqBytes)
{
    ULONG sz = (ReqBytes + 0xFFFu) & ~0xFFFu;
    PHYSICAL_ADDRESS low, high, skip;
    ULONGLONG pa = 0, res1 = 0;
    LONG rc;

    if (sz == 0 || sz > 0x02000000u) return FALSE;
    low.QuadPart  = 0;
    high.QuadPart = 0xFFFFFFFFULL;
    skip.QuadPart = 0;

    if (C->Shared) {
        PVOID va = MmAllocateContiguousNodeMemory(
            sz, low, high, skip, PAGE_READWRITE | PAGE_WRITECOMBINE, MM_ANY_NODE_OK);
        if (!va) {
            high.QuadPart = 0xFFFFFFFFFULL;
            va = MmAllocateContiguousNodeMemory(
                sz, low, high, skip, PAGE_READWRITE | PAGE_WRITECOMBINE, MM_ANY_NODE_OK);
        }
        if (!va) return FALSE;
        pa = (ULONGLONG)MmGetPhysicalAddress(va).QuadPart;
        for (ULONG i = 0; i < sz; i += 8) *(volatile ULONGLONG *)((PUCHAR)va + i) = 0ULL;
        __asm__ volatile("dsb sy" ::: "memory");
        rc = BmTzAssignMem(pa, sz, BIXI_VMID_MSS_MSA, TRUE, &res1);
        BmLog("MEMSHARE: cid=%u shared pa=0x%llx sz=0x%x hyp_assign=(%d,0x%llx)", C->ClientId, pa, sz, rc, res1);
        if (rc != 0 || res1 != 0) {
            MmFreeContiguousMemory(va);
            return FALSE;
        }
        C->SharedVa = va;
    } else {
        /* Exclusive MSA: allocate contiguous physical pages WITHOUT keeping any kernel VA mapped! */
        PMDL mdl = MmAllocatePagesForMdlEx(
            low, high, skip, sz, MmWriteCombined,
            MM_ALLOCATE_REQUIRE_CONTIGUOUS_CHUNKS | MM_ALLOCATE_FULLY_REQUIRED);
        if (!mdl) {
            high.QuadPart = 0xFFFFFFFFFULL;
            mdl = MmAllocatePagesForMdlEx(
                low, high, skip, sz, MmWriteCombined,
                MM_ALLOCATE_REQUIRE_CONTIGUOUS_CHUNKS | MM_ALLOCATE_FULLY_REQUIRED);
        }
        if (!mdl) {
            BmLog("MEMSHARE: cid=%u excl MmAllocatePagesForMdlEx(0x%x) failed", C->ClientId, sz);
            return FALSE;
        }
        PPFN_NUMBER pfns = MmGetMdlPfnArray(mdl);
        pa = ((ULONGLONG)pfns[0]) << PAGE_SHIFT;
        /* Verify true physical contiguity before assigning */
        ULONG npages = sz >> PAGE_SHIFT;
        BOOLEAN contig = TRUE;
        for (ULONG i = 1; i < npages; i++) {
            if (pfns[i] != pfns[0] + i) { contig = FALSE; break; }
        }
        if (!contig) {
            MmFreePagesFromMdl(mdl);
            ExFreePool(mdl);
            return FALSE;
        }
        /* Zero while HLOS still owns it, then immediately unmap VA before HYP_ASSIGN(excl) */
        PVOID tmp = MmMapLockedPagesSpecifyCache(mdl, KernelMode, MmWriteCombined, NULL, FALSE, NormalPagePriority);
        if (tmp) {
            for (ULONG i = 0; i < sz; i += 8) *(volatile ULONGLONG *)((PUCHAR)tmp + i) = 0ULL;
            __asm__ volatile("dsb sy" ::: "memory");
            MmUnmapLockedPages(tmp, mdl);
        }
        rc = BmTzAssignMem(pa, sz, BIXI_VMID_MSS_MSA, FALSE, &res1);
        BmLog("MEMSHARE: cid=%u excl pa=0x%llx sz=0x%x hyp_assign=(%d,0x%llx)", C->ClientId, pa, sz, rc, res1);
        if (rc != 0 || res1 != 0) {
            MmFreePagesFromMdl(mdl);
            ExFreePool(mdl);
            return FALSE;
        }
        C->ExclMdl = mdl;
    }

    C->Allocated = TRUE;
    C->Pa        = pa;
    C->AllocSz   = sz;
    gModem.MemshareAllocs++;
    return TRUE;
}

static VOID
SvcMemshareRx(PVOID Ctx, ULONG FromNode, ULONG FromPort, const UCHAR *Data, ULONG Size)
{
    USHORT txnId, msgId, tlvLen;
    const UCHAR *tlvs;
    UCHAR resp[256];
    ULONG rpos = 0;

    UNREFERENCED_PARAMETER(Ctx);
    if (Size < 7u) return;
    txnId  = (USHORT)Data[1] | ((USHORT)Data[2] << 8);
    msgId  = (USHORT)Data[3] | ((USHORT)Data[4] << 8);
    tlvLen = (USHORT)Data[5] | ((USHORT)Data[6] << 8);
    if (7u + tlvLen > Size) return;
    tlvs = Data + 7;

    if (msgId == QMI_MEM_QUERY_SIZE) {
        USHORT len = 0;
        const UCHAR *cv = BmQmiFindTlv(tlvs, tlvLen, 0x01u, &len);
        ULONG cid = 0;
        MEMSHARE_CLIENT *c;
        if (!cv || len < 4) { BmQmiTlvPutResult(resp, sizeof(resp), &rpos, 1, 2); goto send; }
        RtlCopyMemory(&cid, cv, 4);
        c = MemFindClient(cid);
        if (!c) {
            BmLog("MEMSHARE: QUERY_SIZE unknown cid=%u", cid);
            BmQmiTlvPutResult(resp, sizeof(resp), &rpos, 1, 3);
            goto send;
        }
        BmLog("MEMSHARE: QUERY_SIZE cid=%u -> 0x%x", cid, c->DtsSize);
        BmQmiTlvPutResult(resp, sizeof(resp), &rpos, 0, 0);
        BmQmiTlvPutU32(resp, sizeof(resp), &rpos, 0x10u, c->DtsSize);
    } else if (msgId == QMI_MEM_ALLOC_GENERIC) {
        USHORT l1 = 0, l2 = 0, l4 = 0;
        const UCHAR *v1 = BmQmiFindTlv(tlvs, tlvLen, 0x01u, &l1);
        const UCHAR *v2 = BmQmiFindTlv(tlvs, tlvLen, 0x02u, &l2);
        const UCHAR *v4 = BmQmiFindTlv(tlvs, tlvLen, 0x04u, &l4);
        ULONG numBytes = 0, cid = 0, seqId = 0;
        MEMSHARE_CLIENT *c;

        if (!v1 || l1 < 4 || !v2 || l2 < 4 || !v4 || l4 < 4) {
            BmQmiTlvPutResult(resp, sizeof(resp), &rpos, 1, 2);
            goto send;
        }
        RtlCopyMemory(&numBytes, v1, 4);
        RtlCopyMemory(&cid,      v2, 4);
        RtlCopyMemory(&seqId,    v4, 4);
        c = MemFindClient(cid);
        if (!c) {
            BmLog("MEMSHARE: ALLOC unknown cid=%u bytes=0x%x", cid, numBytes);
            BmQmiTlvPutResult(resp, sizeof(resp), &rpos, 1, 2);
            goto send;
        }
        if (numBytes == 0) {
            BmQmiTlvPutResult(resp, sizeof(resp), &rpos, 0, 0);
            BmQmiTlvPutU32(resp, sizeof(resp), &rpos, 0x10u, seqId);
            goto send;
        }
        if (!c->Allocated) {
            ULONG ask = (c->DtsSize > numBytes && c->DtsSize <= 0x01000000u) ? c->DtsSize : numBytes;
            if (!MemAllocBacking(c, ask)) {
                BmQmiTlvPutResult(resp, sizeof(resp), &rpos, 1, 2);
                goto send;
            }
        }
        if (numBytes > c->AllocSz) {
            BmQmiTlvPutResult(resp, sizeof(resp), &rpos, 1, 2);
            goto send;
        }
        {
            UCHAR info[13];
            info[0] = 1u;
            RtlCopyMemory(info + 1, &c->Pa, 8);
            RtlCopyMemory(info + 9, &c->AllocSz, 4);
            BmQmiTlvPutResult(resp, sizeof(resp), &rpos, 0, 0);
            BmQmiTlvPutU32(resp, sizeof(resp), &rpos, 0x10u, seqId);
            BmQmiTlvPut(resp, sizeof(resp), &rpos, 0x11u, info, sizeof(info));
        }
    } else if (msgId == QMI_MEM_FREE_GENERIC) {
        BmQmiTlvPutResult(resp, sizeof(resp), &rpos, 0, 0);
    } else {
        BmQmiTlvPutResult(resp, sizeof(resp), &rpos, 1, 1);
    }

send:
    SvcSendQmiResp(gMemsharePort, FromNode, FromPort, txnId, msgId, resp, rpos);
}

/* ============================================================================
 * 3. SERVREG_LOCATOR (QMI service 0x40, v1, inst 1)
 * ============================================================================ */
#define QMI_SERVREG_GET_DOMAIN_LIST 0x0021u
#define QMI_SERVREG_PFR             0x0024u

static const struct { const CHAR *Svc; const CHAR *Dom; ULONG Inst; } gServregTable[] = {
    { "tms/servreg",     "msm/modem/root_pd",   180u },
    { "gps/gps_service", "msm/modem/root_pd",   180u },
    { "tms/servreg",     "msm/modem/oem_pd",    180u },
    { "oempd/srv1",      "msm/modem/oem_pd",    180u },
    { "tms/servreg",     "msm/adsp/root_pd",     74u },
    { "tms/servreg",     "msm/adsp/sensor_pd",   74u },
    { "tms/servreg",     "msm/adsp/audio_pd",    74u },
    { "avs/audio",       "msm/adsp/audio_pd",    74u },
    { "tms/servreg",     "msm/adsp/charger_pd",  74u },
    { "tms/servreg",     "msm/cdsp/root_pd",     76u },
};

static ULONG gServregPort = 0;

static VOID
SvcServregRx(PVOID Ctx, ULONG FromNode, ULONG FromPort, const UCHAR *Data, ULONG Size)
{
    USHORT txnId, msgId, tlvLen;
    const UCHAR *tlvs;
    UCHAR resp[768];
    ULONG rpos = 0;

    UNREFERENCED_PARAMETER(Ctx);
    if (Size < 7u) return;
    txnId  = (USHORT)Data[1] | ((USHORT)Data[2] << 8);
    msgId  = (USHORT)Data[3] | ((USHORT)Data[4] << 8);
    tlvLen = (USHORT)Data[5] | ((USHORT)Data[6] << 8);
    if (7u + tlvLen > Size) return;
    tlvs = Data + 7;
    gModem.ServregReqs++;

    if (msgId == QMI_SERVREG_GET_DOMAIN_LIST) {
        USHORT slen = 0, olen = 0;
        const UCHAR *sv = BmQmiFindTlv(tlvs, tlvLen, 0x01u, &slen);
        const UCHAR *ov = BmQmiFindTlv(tlvs, tlvLen, 0x10u, &olen);
        CHAR svcName[65];
        ULONG domOff = 0;
        USHORT total = 0;
        UCHAR listBuf[512];
        ULONG lpos = 1u;
        UCHAR sentCnt = 0;

        if (!sv || slen == 0) { BmQmiTlvPutResult(resp, sizeof(resp), &rpos, 1, 2); goto send; }
        RtlZeroMemory(svcName, sizeof(svcName));
        RtlCopyMemory(svcName, sv, (slen < 64) ? slen : 64);
        if (ov && olen >= 4) RtlCopyMemory(&domOff, ov, 4);

        for (ULONG i = 0; i < RTL_NUMBER_OF(gServregTable); i++) {
            if (strcmp(gServregTable[i].Svc, svcName) != 0) continue;
            if (total >= domOff) {
                ULONG dlen = (ULONG)strlen(gServregTable[i].Dom);
                if (dlen < 65 && lpos + 1 + dlen + 4 + 1 + 4 <= sizeof(listBuf)) {
                    listBuf[lpos++] = (UCHAR)dlen;
                    RtlCopyMemory(listBuf + lpos, gServregTable[i].Dom, dlen);
                    lpos += dlen;
                    RtlCopyMemory(listBuf + lpos, &gServregTable[i].Inst, 4);
                    lpos += 4;
                    listBuf[lpos++] = 0u;
                    RtlZeroMemory(listBuf + lpos, 4);
                    lpos += 4;
                    sentCnt++;
                }
            }
            total++;
        }
        listBuf[0] = sentCnt;
        BmLog("SERVREG: GET_DOMAIN_LIST svc=%hs off=%u -> total=%u sent=%u", svcName, domOff, total, sentCnt);
        BmQmiTlvPutResult(resp, sizeof(resp), &rpos, 0, 0);
        BmQmiTlvPutU16(resp, sizeof(resp), &rpos, 0x10u, total);
        BmQmiTlvPutU16(resp, sizeof(resp), &rpos, 0x11u, 1u);
        if (sentCnt > 0) BmQmiTlvPut(resp, sizeof(resp), &rpos, 0x12u, listBuf, (USHORT)lpos);
    } else if (msgId == QMI_SERVREG_PFR) {
        BmLog("SERVREG: PFR from node=%u port=%u", FromNode, FromPort);
        BmQmiTlvPutResult(resp, sizeof(resp), &rpos, 0, 0);
    } else {
        BmQmiTlvPutResult(resp, sizeof(resp), &rpos, 1, 1);
    }

send:
    SvcSendQmiResp(gServregPort, FromNode, FromPort, txnId, msgId, resp, rpos);
}

/* ============================================================================
 * 4. TFTP / RFS Server (QRTR service 0x1000, v1, inst 0)
 * ============================================================================ */
#define TFTP_RRQ        1u
#define TFTP_WRQ        2u
#define TFTP_DATA       3u
#define TFTP_ACK        4u
#define TFTP_ERROR      5u
#define TFTP_OACK       6u
#define TFTP_BLOCK_MAX  7168u /* Matches verified bixi-ios annibale_tftp.inc (7204 B QRTR <= 8192 B) */
#define TFTP_MAX_FILES  64u
#define TFTP_MAX_SESS   8u
#define TFTP_NAME_MAX   160u
#define TFTP_FILE_CAP   (32u * 1024u * 1024u)

typedef struct _TFTP_FILE {
    BOOLEAN Used;
    BOOLEAN Writable;
    CHAR    Name[TFTP_NAME_MAX];
    PUCHAR  Data;
    ULONG   Size;
    ULONG   Room;
} TFTP_FILE;

typedef struct _TFTP_SESS {
    BOOLEAN    Active;
    BOOLEAN    Writing;
    BOOLEAN    SentLast;
    ULONG      Node, Port;
    TFTP_FILE *File;
    ULONG      Blksize, Wsize, Block;
    ULONG      Start, Limit;
    ULONG      Next, WindowEnd;
    ULONG      StallPolls;
} TFTP_SESS;

typedef struct _TFTP_OPTS {
    BOOLEAN Any, HasTsize, HasRsize, HasSeek, HasUnlink;
    ULONG   Blksize, TimeoutMs, Tsize, Wsize, Rsize, Seek, Unlink;
} TFTP_OPTS;

static ULONG     gTftpPort = 0;
static ULONG     gTftpFastPolls = 0;
static TFTP_FILE gTftpFiles[TFTP_MAX_FILES];
static TFTP_SESS gTftpSess[TFTP_MAX_SESS];
static UCHAR     gTftpPkt[4 + TFTP_BLOCK_MAX];

static ULONG
TftpClampBlksize(ULONG Req)
{
    if (Req == 0) return 512u;
    if (Req < 8u) return 8u;
    if (Req > TFTP_BLOCK_MAX) return TFTP_BLOCK_MAX;
    return Req;
}

static ULONG
TftpClampWsize(ULONG Req)
{
    if (Req == 0) return 1u;
    if (Req > 32u) return 32u;
    return Req;
}

static VOID
TftpSendError(ULONG Node, ULONG Port, USHORT Code, const CHAR *Text)
{
    UCHAR pkt[64];
    ULONG tlen = (ULONG)strlen(Text);
    if (tlen > sizeof(pkt) - 6) tlen = sizeof(pkt) - 6;
    pkt[0] = 0; pkt[1] = TFTP_ERROR;
    pkt[2] = (UCHAR)(Code >> 8); pkt[3] = (UCHAR)(Code & 0xFFu);
    RtlCopyMemory(pkt + 4, Text, tlen);
    pkt[4 + tlen] = 0;
    (VOID)BmQrtrSend(gTftpPort, Node, Port, pkt, 5 + tlen);
}

static VOID
TftpSendAck(const TFTP_SESS *S, ULONG Block)
{
    UCHAR pkt[4] = { 0, TFTP_ACK, (UCHAR)(Block >> 8), (UCHAR)(Block & 0xFFu) };
    (VOID)BmQrtrSend(gTftpPort, S->Node, S->Port, pkt, 4);
}

static VOID
TftpPump(TFTP_SESS *S)
{
    while (S->Active && !S->Writing && !S->SentLast && S->Next <= S->WindowEnd) {
        ULONGLONG at = (ULONGLONG)S->Start + (ULONGLONG)(S->Next - 1u) * S->Blksize;
        ULONG n = (at >= S->Limit) ? 0u : (ULONG)((S->Limit - at > S->Blksize) ? S->Blksize : (S->Limit - at));
        gTftpPkt[0] = 0; gTftpPkt[1] = TFTP_DATA;
        gTftpPkt[2] = (UCHAR)(S->Next >> 8); gTftpPkt[3] = (UCHAR)(S->Next & 0xFFu);
        if (n > 0 && S->File && S->File->Data) RtlCopyMemory(gTftpPkt + 4, S->File->Data + at, n);
        if (BmQrtrSend(gTftpPort, S->Node, S->Port, gTftpPkt, 4 + n) != 0) return;
        S->Next++;
        S->SentLast   = (n < S->Blksize);
        S->StallPolls = 0;
    }
}

static VOID
TftpParseOpts(const UCHAR *At, const UCHAR *End, TFTP_OPTS *O)
{
    RtlZeroMemory(O, sizeof(*O));
    while (At < End) {
        const CHAR *name = (const CHAR *)At;
        while (At < End && *At != 0) At++;
        if (At >= End) break;
        At++;
        const CHAR *val = (const CHAR *)At;
        ULONG num = 0;
        while (At < End && *At != 0) {
            if (*At >= '0' && *At <= '9') num = num * 10u + (ULONG)(*At - '0');
            At++;
        }
        if (At < End) At++;
        O->Any = TRUE;
        if (strcmp(name, "blksize") == 0)        O->Blksize = num;
        else if (strcmp(name, "timeoutms") == 0) O->TimeoutMs = num;
        else if (strcmp(name, "tsize") == 0)     { O->Tsize = num; O->HasTsize = TRUE; }
        else if (strcmp(name, "wsize") == 0)     O->Wsize = num;
        else if (strcmp(name, "rsize") == 0)     { O->Rsize = num; O->HasRsize = TRUE; }
        else if (strcmp(name, "seek") == 0)      { O->Seek = num; O->HasSeek = TRUE; }
        else if (strcmp(name, "unlink") == 0)    { O->Unlink = num; O->HasUnlink = TRUE; }
        (VOID)val;
    }
}

static VOID
TftpSendOack(const TFTP_SESS *S, const TFTP_OPTS *O, ULONG Tsize)
{
    UCHAR pkt[192];
    ULONG n = 2;
    pkt[0] = 0; pkt[1] = TFTP_OACK;
#define PUT_OPT(k, v) do { \
    CHAR _num[16]; ULONG _kl = (ULONG)strlen(k), _vl; \
    RtlStringCchPrintfA(_num, sizeof(_num), "%u", (ULONG)(v)); \
    _vl = (ULONG)strlen(_num); \
    if (n + _kl + 1 + _vl + 1 <= sizeof(pkt)) { \
        RtlCopyMemory(pkt + n, k, _kl + 1); n += _kl + 1; \
        RtlCopyMemory(pkt + n, _num, _vl + 1); n += _vl + 1; \
    } \
} while (0)
    if (O->Blksize)   PUT_OPT("blksize",   S->Blksize);
    if (O->TimeoutMs) PUT_OPT("timeoutms", O->TimeoutMs);
    if (O->HasTsize)  PUT_OPT("tsize",     Tsize);
    if (O->Wsize)     PUT_OPT("wsize",     S->Wsize);
    if (O->HasRsize)  PUT_OPT("rsize",     O->Rsize);
    if (O->HasSeek)   PUT_OPT("seek",      O->Seek);
    if (O->HasUnlink) PUT_OPT("unlink",    O->Unlink);
#undef PUT_OPT
    (VOID)BmQrtrSend(gTftpPort, S->Node, S->Port, pkt, n);
}

static BOOLEAN
TftpLoadDiskFile(const CHAR *ReqName, PUCHAR *BufOut, ULONG *SzOut)
{
    /* Map /readonly/firmware/image/X -> C:\BixiFw\modem\X,
     * /readonly/X, /readwrite/X, or /mnt/vendor/persist/... -> C:\BixiFw\modem\rfs\X */
    const CHAR *rel = ReqName;
    WCHAR wrel[160], full[256];
    ULONG wi = 0;
    BOOLEAN isFw = FALSE;

    if (strncmp(rel, "/readonly/firmware/image/", 25) == 0) {
        rel += 25; isFw = TRUE;
    } else if (strncmp(rel, "/readonly/firmware/", 19) == 0) {
        rel += 19; isFw = TRUE;
    } else if (strncmp(rel, "/mnt/vendor/persist/rfs/msm/mpss/", 33) == 0) {
        rel += 33;
    } else if (strncmp(rel, "/persist/rfs/msm/mpss/", 22) == 0) {
        rel += 22;
    } else if (strncmp(rel, "/mnt/vendor/persist/", 20) == 0) {
        rel += 20;
    } else if (strncmp(rel, "/persist/", 9) == 0) {
        rel += 9;
    } else if (strncmp(rel, "/readonly/", 10) == 0) {
        rel += 10;
    } else if (strncmp(rel, "/readwrite/", 11) == 0) {
        rel += 11;
    } else if (rel[0] == '/') {
        rel++;
    }
    if (!rel[0]) return FALSE;

    /* Reject traversal */
    if (strstr(rel, "..") != NULL) return FALSE;
    for (ULONG i = 0; rel[i] && wi + 1 < RTL_NUMBER_OF(wrel); i++) {
        wrel[wi++] = (rel[i] == '/') ? L'\\' : (WCHAR)(UCHAR)rel[i];
    }
    wrel[wi] = L'\0';

    if (isFw) {
        RtlStringCchPrintfW(full, RTL_NUMBER_OF(full), L"%ws\\%ws", BIXI_FW_ROOT, wrel);
        if (NT_SUCCESS(BmReadFileAlloc(full, BufOut, SzOut, TFTP_FILE_CAP))) return TRUE;
    }
    RtlStringCchPrintfW(full, RTL_NUMBER_OF(full), L"%ws\\rfs\\%ws", BIXI_FW_ROOT, wrel);
    if (NT_SUCCESS(BmReadFileAlloc(full, BufOut, SzOut, TFTP_FILE_CAP))) return TRUE;
    RtlStringCchPrintfW(full, RTL_NUMBER_OF(full), L"%ws\\%ws", BIXI_FW_ROOT, wrel);
    return NT_SUCCESS(BmReadFileAlloc(full, BufOut, SzOut, TFTP_FILE_CAP));
}

static TFTP_FILE *
TftpFindOrOpen(const CHAR *Name, BOOLEAN Create)
{
    TFTP_FILE *spare = NULL;
    for (ULONG i = 0; i < TFTP_MAX_FILES; i++) {
        if (gTftpFiles[i].Used && strcmp(gTftpFiles[i].Name, Name) == 0) return &gTftpFiles[i];
        if (!gTftpFiles[i].Used && !spare) spare = &gTftpFiles[i];
    }
    if (!spare) {
        /* Evict first read-only cache slot */
        for (ULONG i = 0; i < TFTP_MAX_FILES; i++) {
            if (gTftpFiles[i].Used && !gTftpFiles[i].Writable) {
                spare = &gTftpFiles[i];
                for (ULONG s = 0; s < TFTP_MAX_SESS; s++) {
                    if (gTftpSess[s].File == spare) gTftpSess[s].Active = FALSE;
                }
                if (spare->Data) ExFreePoolWithTag(spare->Data, BIXI_MODEM_TAG);
                RtlZeroMemory(spare, sizeof(*spare));
                break;
            }
        }
    }
    if (!spare) return NULL;

    if (!Create) {
        PUCHAR buf = NULL;
        ULONG sz = 0;
        if (!TftpLoadDiskFile(Name, &buf, &sz)) return NULL;
        spare->Used     = TRUE;
        spare->Writable = (strncmp(Name, "/readwrite/", 11) == 0);
        RtlStringCchCopyA(spare->Name, sizeof(spare->Name), Name);
        spare->Data = buf;
        spare->Size = sz;
        spare->Room = sz;
        return spare;
    }

    spare->Used     = TRUE;
    spare->Writable = TRUE;
    RtlStringCchCopyA(spare->Name, sizeof(spare->Name), Name);
    spare->Data = NULL;
    spare->Size = 0;
    spare->Room = 0;
    return spare;
}

static TFTP_SESS *
TftpSessionOf(ULONG Node, ULONG Port, BOOLEAN Make)
{
    TFTP_SESS *spare = NULL;
    for (ULONG i = 0; i < TFTP_MAX_SESS; i++) {
        if (gTftpSess[i].Active && gTftpSess[i].Node == Node && gTftpSess[i].Port == Port) {
            if (!Make) return &gTftpSess[i];
            /* Fresh RRQ/WRQ on the same client port must reset all prior session fields */
            spare = &gTftpSess[i];
            break;
        }
        if (!gTftpSess[i].Active && !spare) spare = &gTftpSess[i];
    }
    if (!Make) return NULL;
    if (!spare) spare = &gTftpSess[0];
    RtlZeroMemory(spare, sizeof(*spare));
    spare->Active = TRUE;
    spare->Node   = Node;
    spare->Port   = Port;
    return spare;
}

static VOID
SvcTftpRx(PVOID Ctx, ULONG FromNode, ULONG FromPort, const UCHAR *Data, ULONG Size)
{
    USHORT op;
    UNREFERENCED_PARAMETER(Ctx);
    if (Size < 4u) return;
    op = ((USHORT)Data[0] << 8) | Data[1];
    gTftpFastPolls = 128u;

    if (op == TFTP_RRQ || op == TFTP_WRQ) {
        const UCHAR *p = Data + 2, *end = Data + Size;
        const CHAR *name = (const CHAR *)p;
        TFTP_OPTS opts;
        TFTP_FILE *f;
        TFTP_SESS *s;

        while (p < end && *p != 0) p++;
        if (p >= end) return;
        p++; /* skip NUL after filename */
        while (p < end && *p != 0) p++; /* skip mode */
        if (p < end) p++;
        TftpParseOpts(p, end, &opts);

        gModem.TftpReqs++;

        if (opts.HasUnlink) {
            BOOLEAN found = FALSE;
            if (op != TFTP_WRQ || strncmp(name, "/readwrite/", 11) != 0) {
                TftpSendError(FromNode, FromPort, (op != TFTP_WRQ) ? 8u : 2u, "Access violation");
                return;
            }
            s = TftpSessionOf(FromNode, FromPort, FALSE);
            if (s) s->Active = FALSE;
            for (ULONG i = 0; i < TFTP_MAX_FILES; i++) {
                if (gTftpFiles[i].Used && gTftpFiles[i].Writable && strcmp(gTftpFiles[i].Name, name) == 0) {
                    if (gTftpFiles[i].Data) ExFreePoolWithTag(gTftpFiles[i].Data, BIXI_MODEM_TAG);
                    RtlZeroMemory(&gTftpFiles[i], sizeof(gTftpFiles[i]));
                    found = TRUE;
                }
            }
            if (!found) {
                TftpSendError(FromNode, FromPort, 1u, "File not found");
                return;
            }
            {
                TFTP_SESS reply;
                RtlZeroMemory(&reply, sizeof(reply));
                reply.Node    = FromNode;
                reply.Port    = FromPort;
                reply.Blksize = TftpClampBlksize(opts.Blksize);
                reply.Wsize   = TftpClampWsize(opts.Wsize);
                opts.HasTsize = opts.HasRsize = opts.HasSeek = FALSE;
                TftpSendOack(&reply, &opts, 0);
            }
            return;
        }

        if (op == TFTP_RRQ) {
            f = TftpFindOrOpen(name, FALSE);
            if (!f) {
                TftpSendError(FromNode, FromPort, 1u, "File not found");
                if (gModem.TftpReqs <= 128u) {
                    BmLog("TFTP: RRQ MISS %hs (blk=%u w=%u r=%u seek=%u to=%u)",
                          name, opts.Blksize, opts.Wsize, opts.Rsize, opts.Seek, opts.TimeoutMs);
                }
                return;
            }
            s = TftpSessionOf(FromNode, FromPort, TRUE);
            s->Writing    = FALSE;
            s->File       = f;
            s->Blksize    = TftpClampBlksize(opts.Blksize);
            s->Wsize      = TftpClampWsize(opts.Wsize);
            s->Start      = (opts.HasSeek && opts.Seek < f->Size) ? opts.Seek : (opts.HasSeek ? f->Size : 0u);
            s->Limit      = f->Size;
            if (opts.HasRsize && opts.Rsize < (s->Limit - s->Start)) s->Limit = s->Start + opts.Rsize;
            s->Next       = 1u;
            /*
             * RFC 2347: When options are negotiated, WindowEnd MUST remain 0 until the client
             * replies with ACK(0) (or ERROR 9 on rsize=0 stat() probes). Send OACK BEFORE BmLog
             * so NTFS file logging never delays the client's OACK timer.
             */
            s->WindowEnd  = 0u;
            s->SentLast   = FALSE;
            s->StallPolls = 0u;
            if (opts.Any) {
                TftpSendOack(s, &opts, f->Size);
            } else {
                s->WindowEnd = 1u;
                TftpPump(s);
            }
            if (gModem.TftpReqs <= 128u) {
                BmLog("TFTP: RRQ %hs -> %u B (blk=%u->%u w=%u r=%u seek=%u to=%u)",
                      name, f->Size, opts.Blksize, s->Blksize, opts.Wsize, opts.Rsize, opts.Seek, opts.TimeoutMs);
            }
        } else {
            if (strncmp(name, "/readwrite/", 11) != 0 &&
                strncmp(name, "/mnt/vendor/persist/", 20) != 0 &&
                strncmp(name, "/persist/", 9) != 0) {
                TftpSendError(FromNode, FromPort, 2u, "Access violation");
                return;
            }
            f = TftpFindOrOpen(name, TRUE);
            if (!f) {
                TftpSendError(FromNode, FromPort, 3u, "No space");
                return;
            }
            if (!opts.HasSeek) f->Size = 0;
            s = TftpSessionOf(FromNode, FromPort, TRUE);
            s->Writing    = TRUE;
            s->File       = f;
            s->Blksize    = TftpClampBlksize(opts.Blksize);
            s->Wsize      = TftpClampWsize(opts.Wsize);
            s->Start      = opts.HasSeek ? opts.Seek : 0u;
            s->Block      = 0u;
            s->Next       = 1u;
            s->StallPolls = 0u;
            if (opts.Any) TftpSendOack(s, &opts, opts.Tsize);
            else          TftpSendAck(s, 0);
            if (gModem.TftpReqs <= 128u) {
                BmLog("TFTP: WRQ %hs (blk=%u->%u w=%u tsz=%u seek=%u)",
                      name, opts.Blksize, s->Blksize, opts.Wsize, opts.Tsize, opts.Seek);
            }
        }
    } else if (op == TFTP_ACK) {
        ULONG blk = ((ULONG)Data[2] << 8) | Data[3];
        TFTP_SESS *s = TftpSessionOf(FromNode, FromPort, FALSE);
        if (!s || s->Writing) return;
        s->StallPolls = 0u;
        if (s->SentLast && blk + 1u == s->Next) {
            s->Active = FALSE;
            if (gModem.TftpReqs <= 128u && s->File) {
                BmLog("TFTP: RRQ DONE %hs (%u B, %u blks)",
                      s->File->Name, s->Limit - s->Start, blk);
            }
        } else if (blk == 0u && s->WindowEnd > 0u) {
            /* Ignore duplicate ACK(0) once window 1 is already in flight */
            return;
        } else if (blk > 0u && blk + s->Wsize <= s->WindowEnd) {
            /* Ignore stale duplicate ACK from an already-acknowledged window */
            return;
        } else {
            s->Next      = blk + 1u;
            s->SentLast  = FALSE;
            s->WindowEnd = blk + s->Wsize;
            TftpPump(s);
        }
    } else if (op == TFTP_DATA) {
        ULONG blk = ((ULONG)Data[2] << 8) | Data[3];
        ULONG dlen = Size - 4u;
        TFTP_SESS *s = TftpSessionOf(FromNode, FromPort, FALSE);
        if (!s || !s->Writing || !s->File) return;
        s->StallPolls = 0u;
        if (blk == s->Block + 1u) {
            ULONGLONG pos = (ULONGLONG)s->Start + (ULONGLONG)blk * s->Blksize - s->Blksize;
            ULONGLONG endPos = pos + dlen;
            if (endPos > TFTP_FILE_CAP) {
                TftpSendError(FromNode, FromPort, 3u, "No room");
                s->Active = FALSE;
                return;
            }
            if (endPos > s->File->Room) {
                ULONG newRoom = ((ULONG)endPos + 4095u) & ~4095u;
                PUCHAR nb = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, newRoom, BIXI_MODEM_TAG);
                if (!nb) {
                    TftpSendError(FromNode, FromPort, 3u, "No room");
                    s->Active = FALSE;
                    return;
                }
                RtlZeroMemory(nb, newRoom);
                if (s->File->Data && s->File->Size > 0) {
                    RtlCopyMemory(nb, s->File->Data, s->File->Size);
                }
                if (s->File->Data) ExFreePoolWithTag(s->File->Data, BIXI_MODEM_TAG);
                s->File->Data = nb;
                s->File->Room = newRoom;
            }
            if (dlen > 0 && s->File->Data) RtlCopyMemory(s->File->Data + pos, Data + 4, dlen);
            if (endPos > s->File->Size) s->File->Size = (ULONG)endPos;
            s->Block = blk;
        }
        if ((blk % s->Wsize) == 0 || dlen < s->Blksize) {
            TftpSendAck(s, s->Block);
        }
        if (dlen < s->Blksize && blk == s->Block) {
            s->Active = FALSE;
            if (gModem.TftpReqs <= 128u) {
                BmLog("TFTP: WRQ DONE %hs (%u B)", s->File->Name, s->File->Size);
            }
        }
    } else if (op == TFTP_ERROR) {
        ULONG code = ((ULONG)Data[2] << 8) | Data[3];
        TFTP_SESS *s = TftpSessionOf(FromNode, FromPort, FALSE);
        if (s) {
            s->Active = FALSE;
            if (gModem.TftpReqs <= 128u && s->File) {
                BmLog("TFTP: client ERROR %u on %hs", code, s->File->Name);
            }
        }
    }
}

/* ============================================================================
 * 5. QTEELS Smart Transmit Hold (QMI service 0x0423, v1, inst 0)
 * ============================================================================ */
static ULONG gQteelsPort = 0;

static VOID
SvcQteelsRx(PVOID Ctx, ULONG FromNode, ULONG FromPort, const UCHAR *Data, ULONG Size)
{
    USHORT txnId, msgId;
    UCHAR resp[64];
    ULONG rpos = 0;

    UNREFERENCED_PARAMETER(Ctx);
    if (Size < 7u) return;
    txnId = (USHORT)Data[1] | ((USHORT)Data[2] << 8);
    msgId = (USHORT)Data[3] | ((USHORT)Data[4] << 8);

    gModem.QteelsReqs++;
    /*
     * bixi Stage 4.7 verified fix:
     * Reply synchronously with QMI_RESULT_SUCCESS + TLV 0x10 status=0 (accepted),
     * and intentionally hold the async IND so MPSS Smart Transmit never hits
     * rtsar_framework.c:3546 Code (1,3,1) fatal on bixi.
     */
    BmQmiTlvPutResult(resp, sizeof(resp), &rpos, 0, 0);
    BmQmiTlvPutU32(resp, sizeof(resp), &rpos, 0x10u, 0u);
    SvcSendQmiResp(gQteelsPort, FromNode, FromPort, txnId, msgId, resp, rpos);
    BmLog("QTEELS: req #%u msg=0x%x txn=%u -> accepted (async IND held for bixi)",
          gModem.QteelsReqs, msgId, txnId);
}

/* ---- Service Lifecycle ---- */
BOOLEAN
BmServicesStart(VOID)
{
    gModem.QteelsHold = 1u;

    gRmtfsPort = BmQrtrOpenPort(SvcRmtfsRx, NULL, NULL);
    if (!gRmtfsPort || !BmQrtrPublish(gRmtfsPort, QMI_SVC_RMTFS, 1u, 0u)) return FALSE;

    gMemsharePort = BmQrtrOpenPort(SvcMemshareRx, NULL, NULL);
    if (!gMemsharePort || !BmQrtrPublish(gMemsharePort, QMI_SVC_MEMSHARE, 1u, 1u)) return FALSE;

    gServregPort = BmQrtrOpenPort(SvcServregRx, NULL, NULL);
    if (!gServregPort || !BmQrtrPublish(gServregPort, QMI_SVC_SERVREG_LOC, 1u, 1u)) return FALSE;

    gTftpPort = BmQrtrOpenPort(SvcTftpRx, NULL, NULL);
    if (!gTftpPort || !BmQrtrPublish(gTftpPort, QRTR_SVC_TFTP, 1u, 0u)) return FALSE;

    gQteelsPort = BmQrtrOpenPort(SvcQteelsRx, NULL, NULL);
    if (!gQteelsPort || !BmQrtrPublish(gQteelsPort, QMI_SVC_QTEELS, 1u, 0u)) return FALSE;

    BmLog("Services published: RMTFS(0x0E) MEMSHARE(0x34) SERVREG(0x40) TFTP(0x1000) QTEELS(0x423)");
    return TRUE;
}

BOOLEAN
BmServicesHasPendingTftp(VOID)
{
    if (gTftpFastPolls == 0) return FALSE;
    for (ULONG i = 0; i < TFTP_MAX_SESS; i++) {
        if (gTftpSess[i].Active) {
            gTftpFastPolls--;
            return TRUE;
        }
    }
    gTftpFastPolls = 0;
    return FALSE;
}

VOID
BmServicesPoll(VOID)
{
    static BOOLEAN sInFastPoll = FALSE;

    if (sInFastPoll) return;
    sInFastPoll = TRUE;

    /*
     * Windows KeDelayExecutionThread(1 ms) sleeps a full 15.625 ms clock quantum, whereas
     * MPSS pre-queues 0x80-byte GLINK intents and requires dynamic RX_INTENT_REQ round-trips
     * (~80 us over SMEM+IPCC) for each 7168-byte TFTP DATA block within MPSS's TFTP window
     * timeout. Micro-polling at 50 us intervals (bounded to 30 ms per worker turn) completes
     * an entire 59 KiB RF/MCFG file (9 blocks) end-to-end in ~1.5 ms without ever sending
     * DATA(1) before ACK(0) arrives (WindowEnd stays 0 until ACK(0)).
     */
    for (ULONG turn = 0; turn < 600u && !gModem.Stopping; turn++) {
        BOOLEAN anyActive = FALSE;
        for (ULONG i = 0; i < TFTP_MAX_SESS; i++) {
            TFTP_SESS *s = &gTftpSess[i];
            if (!s->Active) continue;
            if (!s->Writing && !s->SentLast && s->Next <= s->WindowEnd) {
                TftpPump(s);
            }
            if (!s->Active) continue;
            if (s->StallPolls >= 20000u) {
                s->Active = FALSE;
                continue;
            }
            if (s->StallPolls < 2000u) {
                s->StallPolls++;
                anyActive = TRUE;
            }
        }
        if (!anyActive) break;
        KeStallExecutionProcessor(50u);
        BmGlinkPollRx();
        BmQrtrFlushResumes();
    }

    sInFastPoll = FALSE;
}

VOID
BmServicesCleanup(VOID)
{
    ULONGLONG res1 = 0;

    for (ULONG i = 0; i < 4; i++) {
        if (gRmtfsParts[i].Shadow) {
            ExFreePoolWithTag(gRmtfsParts[i].Shadow, BIXI_MODEM_TAG);
            gRmtfsParts[i].Shadow = NULL;
            gRmtfsParts[i].ShadowLoaded = FALSE;
        }
    }
    if (gRmtfsAssigned && gRmtfsPa) {
        (VOID)BmTzUnassignMem(gRmtfsPa, RMTFS_SHARED_SIZE, BIXI_VMID_MSS_MSA, TRUE, &res1);
        gRmtfsAssigned = FALSE;
    }
    if (gRmtfsVa) {
        MmFreeContiguousMemory((PVOID)gRmtfsVa);
        gRmtfsVa = NULL;
        gRmtfsPa = 0;
    }

    for (ULONG i = 0; i < RTL_NUMBER_OF(gMemClients); i++) {
        if (gMemClients[i].Allocated) {
            (VOID)BmTzUnassignMem(gMemClients[i].Pa, gMemClients[i].AllocSz,
                                  BIXI_VMID_MSS_MSA, gMemClients[i].Shared, &res1);
            gMemClients[i].Allocated = FALSE;
        }
        if (gMemClients[i].SharedVa) {
            MmFreeContiguousMemory(gMemClients[i].SharedVa);
            gMemClients[i].SharedVa = NULL;
        }
        if (gMemClients[i].ExclMdl) {
            MmFreePagesFromMdl(gMemClients[i].ExclMdl);
            ExFreePool(gMemClients[i].ExclMdl);
            gMemClients[i].ExclMdl = NULL;
        }
    }

    for (ULONG i = 0; i < TFTP_MAX_FILES; i++) {
        if (gTftpFiles[i].Data) {
            ExFreePoolWithTag(gTftpFiles[i].Data, BIXI_MODEM_TAG);
            gTftpFiles[i].Data = NULL;
        }
        gTftpFiles[i].Used = FALSE;
    }
}
