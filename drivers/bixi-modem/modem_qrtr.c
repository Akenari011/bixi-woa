/*
 * modem_qrtr.c — Standalone SM8750 QRTR v1 Router & QMI TLV Wire Helpers.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "bixi_modem.h"

enum {
    QRTR_TYPE_DATA       = 1u,
    QRTR_TYPE_HELLO      = 2u,
    QRTR_TYPE_BYE        = 3u,
    QRTR_TYPE_NEW_SERVER = 4u,
    QRTR_TYPE_DEL_SERVER = 5u,
    QRTR_TYPE_DEL_CLIENT = 6u,
    QRTR_TYPE_RESUME_TX  = 7u,
    QRTR_TYPE_NEW_LOOKUP = 10u,
    QRTR_TYPE_DEL_LOOKUP = 11u
};

#pragma pack(push, 1)
typedef struct _QRTR_HDR {
    ULONG Version;
    ULONG Type;
    ULONG FromNode;
    ULONG FromPort;
    ULONG Confirm;
    ULONG Size;
    ULONG ToNode;
    ULONG ToPort;
} QRTR_HDR;

typedef struct _QRTR_CTRL {
    ULONG Command;
    ULONG Words[4];
} QRTR_CTRL;
#pragma pack(pop)

#define QRTR_MAX_PORTS          32u
#define QRTR_MAX_SERVERS        96u
#define QRTR_MAX_LOCAL_SERVERS  16u
#define QRTR_MAX_PENDING_RESUME 32u

typedef struct _QRTR_PORT_ENTRY {
    ULONG          Number;
    BM_QRTR_RX_CB  RxCb;
    BM_QRTR_SVC_CB SvcCb;
    PVOID          Ctx;
    struct {
        ULONG   Service;
        ULONG   Instance;
        BOOLEAN Asked;
    } Lookups[4];
} QRTR_PORT_ENTRY;

static BM_LOCK    gQrtrLock;
static BOOLEAN    gQrtrInit = FALSE;
static ULONG      gNextPort = QRTR_FIRST_PORT;
static BOOLEAN    gHelloSent = FALSE;
static BOOLEAN    gHelloAnswered = FALSE;

static QRTR_PORT_ENTRY gPorts[QRTR_MAX_PORTS];

static struct {
    ULONG   Service, Instance, Node, Port;
    BOOLEAN Active;
} gServers[QRTR_MAX_SERVERS];

static struct {
    ULONG   Service, Instance, Port;
    BOOLEAN Active;
} gLocalServers[QRTR_MAX_LOCAL_SERVERS];

static struct {
    BOOLEAN Active;
    ULONG   FromPort, ToNode, ToPort, ClientNode, ClientPort;
} gPendingResumes[QRTR_MAX_PENDING_RESUME];

VOID
BmQrtrInit(VOID)
{
    if (!gQrtrInit) {
        BmLockInit(&gQrtrLock);
        gQrtrInit = TRUE;
    }
    BmLockAcquire(&gQrtrLock);
    RtlZeroMemory(gPorts, sizeof(gPorts));
    RtlZeroMemory(gServers, sizeof(gServers));
    RtlZeroMemory(gLocalServers, sizeof(gLocalServers));
    RtlZeroMemory(gPendingResumes, sizeof(gPendingResumes));
    gNextPort = QRTR_FIRST_PORT;
    gHelloSent = FALSE;
    gHelloAnswered = FALSE;
    BmLockRelease(&gQrtrLock);
}

static LONG
QrtrOutPacket(ULONG Type, ULONG FromPort, ULONG ToNode, ULONG ToPort, const VOID *Data, ULONG Len)
{
    ULONG padded = (Len + 3u) & ~3u;
    QRTR_HDR *pkt;
    LONG rc;

    if (Len == 0 || Len > QRTR_MAX_PACKET) return -90;
    pkt = (QRTR_HDR *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(QRTR_HDR) + padded, BIXI_MODEM_TAG);
    if (!pkt) return -12;
    RtlZeroMemory(pkt, sizeof(QRTR_HDR) + padded);
    pkt->Version  = 1u;
    pkt->Type     = Type;
    pkt->FromNode = QRTR_NODE_APPS;
    pkt->FromPort = FromPort;
    pkt->Confirm  = 0u;
    pkt->Size     = Len;
    pkt->ToNode   = ToNode;
    pkt->ToPort   = ToPort;
    RtlCopyMemory(pkt + 1, Data, Len);

    rc = BmGlinkSendQrtr(pkt, (ULONG)sizeof(QRTR_HDR) + padded);
    ExFreePoolWithTag(pkt, BIXI_MODEM_TAG);
    return rc;
}

static VOID
QrtrDeferResume(ULONG FromPort, ULONG ToNode, ULONG ToPort, ULONG ClientNode, ULONG ClientPort)
{
    LONG freeSlot = -1;
    BmLockAcquire(&gQrtrLock);
    for (ULONG i = 0; i < QRTR_MAX_PENDING_RESUME; i++) {
        if (gPendingResumes[i].Active) {
            if (gPendingResumes[i].ToNode == ToNode &&
                gPendingResumes[i].ToPort == ToPort &&
                gPendingResumes[i].ClientNode == ClientNode &&
                gPendingResumes[i].ClientPort == ClientPort) {
                BmLockRelease(&gQrtrLock);
                return;
            }
        } else if (freeSlot < 0) {
            freeSlot = (LONG)i;
        }
    }
    if (freeSlot >= 0) {
        gPendingResumes[freeSlot].Active     = TRUE;
        gPendingResumes[freeSlot].FromPort   = FromPort;
        gPendingResumes[freeSlot].ToNode     = ToNode;
        gPendingResumes[freeSlot].ToPort     = ToPort;
        gPendingResumes[freeSlot].ClientNode = ClientNode;
        gPendingResumes[freeSlot].ClientPort = ClientPort;
    }
    BmLockRelease(&gQrtrLock);
}

LONG
BmQrtrFlushResumes(VOID)
{
    LONG blockedErr = 0;

    for (ULONG i = 0; i < QRTR_MAX_PENDING_RESUME; i++) {
        ULONG fp = 0, tn = 0, tp = 0, cn = 0, cp = 0;
        BOOLEAN active = FALSE;
        BmLockAcquire(&gQrtrLock);
        if (gPendingResumes[i].Active) {
            active = TRUE;
            fp = gPendingResumes[i].FromPort;
            tn = gPendingResumes[i].ToNode;
            tp = gPendingResumes[i].ToPort;
            cn = gPendingResumes[i].ClientNode;
            cp = gPendingResumes[i].ClientPort;
        }
        BmLockRelease(&gQrtrLock);
        if (!active) continue;

        QRTR_CTRL ctrl;
        LONG err;
        RtlZeroMemory(&ctrl, sizeof(ctrl));
        ctrl.Command  = QRTR_TYPE_RESUME_TX;
        ctrl.Words[0] = cn;
        ctrl.Words[1] = cp;
        err = QrtrOutPacket(QRTR_TYPE_RESUME_TX, fp, tn, tp, &ctrl, sizeof(ctrl));
        if (err == 0 || err == -107) {
            BmLockAcquire(&gQrtrLock);
            if (gPendingResumes[i].Active &&
                gPendingResumes[i].ToNode == tn &&
                gPendingResumes[i].ToPort == tp &&
                gPendingResumes[i].ClientNode == cn &&
                gPendingResumes[i].ClientPort == cp) {
                gPendingResumes[i].Active = FALSE;
            }
            BmLockRelease(&gQrtrLock);
        } else {
            blockedErr = err;
            break;
        }
    }
    return blockedErr;
}

static VOID
QrtrAnnounceLocalTo(ULONG PeerNode)
{
    struct { ULONG Service, Instance, Port; } snap[QRTR_MAX_LOCAL_SERVERS];
    ULONG count = 0;

    BmLockAcquire(&gQrtrLock);
    for (ULONG i = 0; i < QRTR_MAX_LOCAL_SERVERS; i++) {
        if (gLocalServers[i].Active) {
            snap[count].Service  = gLocalServers[i].Service;
            snap[count].Instance = gLocalServers[i].Instance;
            snap[count].Port     = gLocalServers[i].Port;
            count++;
        }
    }
    BmLockRelease(&gQrtrLock);

    for (ULONG i = 0; i < count; i++) {
        QRTR_CTRL srv;
        LONG err;
        RtlZeroMemory(&srv, sizeof(srv));
        srv.Command  = QRTR_TYPE_NEW_SERVER;
        srv.Words[0] = snap[i].Service;
        srv.Words[1] = snap[i].Instance;
        srv.Words[2] = QRTR_NODE_APPS;
        srv.Words[3] = snap[i].Port;
        err = QrtrOutPacket(QRTR_TYPE_NEW_SERVER, QRTR_PORT_CTRL, PeerNode, QRTR_PORT_CTRL, &srv, sizeof(srv));
        BmLog("QRTR: announce local svc=0x%x inst=0x%x port=0x%x -> node=%u rc=%d",
              snap[i].Service, snap[i].Instance, snap[i].Port, PeerNode, err);
    }
}

VOID
BmQrtrSendHelloIfNeeded(VOID)
{
    QRTR_CTRL hello;
    if (!BmGlinkIsOpen() || gHelloSent) return;
    RtlZeroMemory(&hello, sizeof(hello));
    hello.Command = QRTR_TYPE_HELLO;
    if (QrtrOutPacket(QRTR_TYPE_HELLO, QRTR_PORT_CTRL, QRTR_NODE_MPSS, QRTR_PORT_CTRL, &hello, sizeof(hello)) == 0) {
        gHelloSent = TRUE;
        BmLog("QRTR: sent initial HELLO -> MPSS");
        QrtrAnnounceLocalTo(QRTR_NODE_MPSS);
    }
}

static VOID
QrtrTell(ULONG Service, ULONG Instance, ULONG Node, ULONG Port, BOOLEAN Arrived)
{
    for (ULONG p = 0; p < QRTR_MAX_PORTS; p++) {
        for (ULONG l = 0; l < 4; l++) {
            BM_QRTR_SVC_CB cb = NULL;
            PVOID ctx = NULL;
            BmLockAcquire(&gQrtrLock);
            if (gPorts[p].Number != 0 && gPorts[p].Lookups[l].Asked &&
                gPorts[p].Lookups[l].Service == Service &&
                (gPorts[p].Lookups[l].Instance == 0 || gPorts[p].Lookups[l].Instance == Instance)) {
                cb  = gPorts[p].SvcCb;
                ctx = gPorts[p].Ctx;
            }
            BmLockRelease(&gQrtrLock);
            if (cb) {
                cb(ctx, Arrived, Service, Instance & 0xFFu, Instance >> 8, Node, Port);
            }
        }
    }
}

static VOID
QrtrHandleControl(const QRTR_HDR *Hdr, const QRTR_CTRL *Ctrl)
{
    switch (Ctrl->Command) {
    case QRTR_TYPE_HELLO: {
        QRTR_CTRL hello;
        InterlockedExchange(&gModem.QrtrHello, 1);
        if (!gHelloAnswered) {
            RtlZeroMemory(&hello, sizeof(hello));
            hello.Command = QRTR_TYPE_HELLO;
            if (QrtrOutPacket(QRTR_TYPE_HELLO, QRTR_PORT_CTRL, Hdr->FromNode, QRTR_PORT_CTRL, &hello, sizeof(hello)) == 0) {
                gHelloAnswered = TRUE;
                gHelloSent = TRUE;
                BmLog("QRTR: HELLO from node %u -> replied + announcing local services", Hdr->FromNode);
                QrtrAnnounceLocalTo(Hdr->FromNode);
            }
        }
        break;
    }

    case QRTR_TYPE_NEW_SERVER: {
        LONG found = -1;
        ULONG svc = Ctrl->Words[0], inst = Ctrl->Words[1], node = Ctrl->Words[2], port = Ctrl->Words[3];
        if (svc == 0 && port == 0) break;

        BmLockAcquire(&gQrtrLock);
        for (ULONG i = 0; i < QRTR_MAX_SERVERS; i++) {
            if (gServers[i].Active && gServers[i].Node == node && gServers[i].Port == port) {
                found = (LONG)i;
                break;
            }
            if (!gServers[i].Active && found < 0) found = (LONG)i;
        }
        if (found >= 0) {
            if (!gServers[found].Active) gModem.QrtrServices++;
            gServers[found].Active   = TRUE;
            gServers[found].Service  = svc;
            gServers[found].Instance = inst;
            gServers[found].Node     = node;
            gServers[found].Port     = port;
        }
        BmLockRelease(&gQrtrLock);
        if (svc == QMI_SVC_DMS || svc == QMI_SVC_NAS || svc == QMI_SVC_UIM ||
            svc == QMI_SVC_WDS || svc == QMI_SVC_DPM || svc == QMI_SVC_IPA ||
            svc == 0x29u || gModem.QrtrServices <= 16u) {
            BmLog("QRTR: remote svc=0x%x v%u.%u at node=%u port=%u",
                  svc, inst & 0xFFu, inst >> 8, node, port);
        }
        QrtrTell(svc, inst, node, port, TRUE);
        break;
    }

    case QRTR_TYPE_DEL_SERVER:
    case QRTR_TYPE_BYE:
        for (ULONG i = 0; i < QRTR_MAX_SERVERS; i++) {
            BOOLEAN gone = FALSE;
            ULONG svc = 0, inst = 0, node = 0, port = 0;
            BmLockAcquire(&gQrtrLock);
            if (gServers[i].Active &&
                ((Ctrl->Command == QRTR_TYPE_BYE && gServers[i].Node == Hdr->FromNode) ||
                 (Ctrl->Command == QRTR_TYPE_DEL_SERVER && gServers[i].Node == Ctrl->Words[2] && gServers[i].Port == Ctrl->Words[3]))) {
                gone = TRUE;
                svc  = gServers[i].Service;
                inst = gServers[i].Instance;
                node = gServers[i].Node;
                port = gServers[i].Port;
                gServers[i].Active = FALSE;
            }
            BmLockRelease(&gQrtrLock);
            if (gone) QrtrTell(svc, inst, node, port, FALSE);
        }
        break;

    case QRTR_TYPE_NEW_LOOKUP: {
        static ULONG sLookupLogs = 0;
        struct { ULONG Service, Instance, Port; } m[QRTR_MAX_LOCAL_SERVERS];
        ULONG n = 0;
        QRTR_CTRL resp;
        BmLockAcquire(&gQrtrLock);
        for (ULONG i = 0; i < QRTR_MAX_LOCAL_SERVERS; i++) {
            if (gLocalServers[i].Active && gLocalServers[i].Service == Ctrl->Words[0] &&
                (Ctrl->Words[1] == 0 || gLocalServers[i].Instance == Ctrl->Words[1])) {
                m[n].Service  = gLocalServers[i].Service;
                m[n].Instance = gLocalServers[i].Instance;
                m[n].Port     = gLocalServers[i].Port;
                n++;
            }
        }
        BmLockRelease(&gQrtrLock);
        if (sLookupLogs < 24u) {
            sLookupLogs++;
            BmLog("QRTR: NEW_LOOKUP svc=0x%x inst=0x%x from %u:%u -> %u local",
                  Ctrl->Words[0], Ctrl->Words[1], Hdr->FromNode, Hdr->FromPort, n);
        }
        for (ULONG i = 0; i < n; i++) {
            RtlZeroMemory(&resp, sizeof(resp));
            resp.Command  = QRTR_TYPE_NEW_SERVER;
            resp.Words[0] = m[i].Service;
            resp.Words[1] = m[i].Instance;
            resp.Words[2] = QRTR_NODE_APPS;
            resp.Words[3] = m[i].Port;
            (VOID)QrtrOutPacket(QRTR_TYPE_DATA, QRTR_PORT_CTRL, Hdr->FromNode, Hdr->FromPort, &resp, sizeof(resp));
        }
        /* Terminating all-zero NEW_SERVER */
        RtlZeroMemory(&resp, sizeof(resp));
        resp.Command = QRTR_TYPE_NEW_SERVER;
        (VOID)QrtrOutPacket(QRTR_TYPE_DATA, QRTR_PORT_CTRL, Hdr->FromNode, Hdr->FromPort, &resp, sizeof(resp));
        break;
    }

    default:
        break;
    }
}

VOID
BmQrtrInput(const UCHAR *Buf, ULONG Len)
{
    static ULONG sResumeLogs = 0;
    static ULONG sDropLogs = 0;
    QRTR_HDR hdr;
    const UCHAR *payload;
    ULONG payLen, at;

    if (!Buf || Len < 16u) return;
    if (Len >= sizeof(QRTR_HDR) && Buf[0] == 1u) {
        RtlCopyMemory(&hdr, Buf, sizeof(hdr));
        at = (ULONG)sizeof(QRTR_HDR);
    } else if (Buf[0] == 3u) {
        /* QRTR v2 (wire version 3): 16-byte compact header + options */
        RtlZeroMemory(&hdr, sizeof(hdr));
        hdr.Version  = 3u;
        hdr.Type     = Buf[1];
        hdr.Confirm  = Buf[2] & 1u;
        RtlCopyMemory(&hdr.Size, Buf + 4, 4);
        hdr.FromNode = (ULONG)Buf[8]  | ((ULONG)Buf[9]  << 8);
        hdr.FromPort = (ULONG)Buf[10] | ((ULONG)Buf[11] << 8);
        hdr.ToNode   = (ULONG)Buf[12] | ((ULONG)Buf[13] << 8);
        hdr.ToPort   = (ULONG)Buf[14] | ((ULONG)Buf[15] << 8);
        if (hdr.FromPort == 0xFFFEu) hdr.FromPort = QRTR_PORT_CTRL;
        if (hdr.ToPort   == 0xFFFEu) hdr.ToPort   = QRTR_PORT_CTRL;
        at = 16u + Buf[3];
    } else {
        return;
    }
    if (hdr.Size == 0 || at + hdr.Size > Len) return;
    payload = Buf + at;
    payLen  = hdr.Size;

    if (hdr.Type == QRTR_TYPE_RESUME_TX) {
        return;
    }

    /*
     * Qualcomm IPC Router flow control (Linux net/qrtr/af_qrtr.c & bixi-ios annibale_qrtr.c):
     * Must answer Confirm=1 for BOTH control and data packets, naming the destination (ToNode, ToPort)
     * in RESUME_TX words[0..1] and replying from ToPort -> (FromNode, FromPort).
     */
    if (hdr.Confirm != 0) {
        QRTR_CTRL res;
        LONG rerr;
        RtlZeroMemory(&res, sizeof(res));
        res.Command  = QRTR_TYPE_RESUME_TX;
        res.Words[0] = hdr.ToNode;
        res.Words[1] = hdr.ToPort;
        rerr = QrtrOutPacket(QRTR_TYPE_RESUME_TX, hdr.ToPort, hdr.FromNode, hdr.FromPort, &res, sizeof(res));
        if (rerr != 0 && rerr != -107) {
            QrtrDeferResume(hdr.ToPort, hdr.FromNode, hdr.FromPort, hdr.ToNode, hdr.ToPort);
        }
        if (sResumeLogs < 6u) {
            sResumeLogs++;
            BmLog("QRTR: RESUME_TX #%u for %u:0x%x -> %u:%u rc=%d",
                  sResumeLogs, hdr.ToNode, hdr.ToPort, hdr.FromNode, hdr.FromPort, rerr);
        }
    }

    if (hdr.ToPort == QRTR_PORT_CTRL || hdr.Type != QRTR_TYPE_DATA) {
        QRTR_CTRL ctrl;
        RtlZeroMemory(&ctrl, sizeof(ctrl));
        RtlCopyMemory(&ctrl, payload, (payLen < sizeof(ctrl)) ? payLen : (ULONG)sizeof(ctrl));
        if (payLen < 4u && hdr.Type == QRTR_TYPE_HELLO) {
            ctrl.Command = QRTR_TYPE_HELLO;
        }
        QrtrHandleControl(&hdr, &ctrl);
        return;
    }

    {
        BM_QRTR_RX_CB cb = NULL;
        PVOID ctx = NULL;
        BmLockAcquire(&gQrtrLock);
        for (ULONG i = 0; i < QRTR_MAX_PORTS; i++) {
            if (gPorts[i].Number == hdr.ToPort) {
                cb  = gPorts[i].RxCb;
                ctx = gPorts[i].Ctx;
                break;
            }
        }
        BmLockRelease(&gQrtrLock);
        if (cb) {
            cb(ctx, hdr.FromNode, hdr.FromPort, payload, payLen);
        } else if (sDropLogs < 8u) {
            sDropLogs++;
            BmLog("QRTR: dropped type=%u %u B from %u:%u -> unknown port 0x%x",
                  hdr.Type, payLen, hdr.FromNode, hdr.FromPort, hdr.ToPort);
        }
    }
}

ULONG
BmQrtrOpenPort(BM_QRTR_RX_CB RxCb, BM_QRTR_SVC_CB SvcCb, PVOID Ctx)
{
    ULONG num = 0;
    BmLockAcquire(&gQrtrLock);
    for (ULONG i = 0; i < QRTR_MAX_PORTS; i++) {
        if (gPorts[i].Number == 0) {
            num = gNextPort++;
            gPorts[i].Number = num;
            gPorts[i].RxCb   = RxCb;
            gPorts[i].SvcCb  = SvcCb;
            gPorts[i].Ctx    = Ctx;
            break;
        }
    }
    BmLockRelease(&gQrtrLock);
    return num;
}

BOOLEAN
BmQrtrPublish(ULONG Port, ULONG Service, ULONG Version, ULONG Instance)
{
    ULONG wireInst = (Version & 0xFFu) | (Instance << 8);
    BOOLEAN added = FALSE;

    BmLockAcquire(&gQrtrLock);
    for (ULONG i = 0; i < QRTR_MAX_LOCAL_SERVERS; i++) {
        if (!gLocalServers[i].Active) {
            gLocalServers[i].Active   = TRUE;
            gLocalServers[i].Service  = Service;
            gLocalServers[i].Instance = wireInst;
            gLocalServers[i].Port     = Port;
            added = TRUE;
            break;
        }
    }
    BmLockRelease(&gQrtrLock);

    if (added && gHelloSent && BmGlinkIsOpen()) {
        QRTR_CTRL srv;
        RtlZeroMemory(&srv, sizeof(srv));
        srv.Command  = QRTR_TYPE_NEW_SERVER;
        srv.Words[0] = Service;
        srv.Words[1] = wireInst;
        srv.Words[2] = QRTR_NODE_APPS;
        srv.Words[3] = Port;
        (VOID)QrtrOutPacket(QRTR_TYPE_NEW_SERVER, QRTR_PORT_CTRL, QRTR_NODE_MPSS, QRTR_PORT_CTRL, &srv, sizeof(srv));
    }
    return added;
}

BOOLEAN
BmQrtrLookup(ULONG Port, ULONG Service, ULONG Instance)
{
    BOOLEAN ok = FALSE;
    BmLockAcquire(&gQrtrLock);
    for (ULONG i = 0; i < QRTR_MAX_PORTS; i++) {
        if (gPorts[i].Number == Port) {
            for (ULONG l = 0; l < 4; l++) {
                if (!gPorts[i].Lookups[l].Asked) {
                    gPorts[i].Lookups[l].Asked    = TRUE;
                    gPorts[i].Lookups[l].Service  = Service;
                    gPorts[i].Lookups[l].Instance = Instance;
                    ok = TRUE;
                    break;
                }
            }
            break;
        }
    }
    BmLockRelease(&gQrtrLock);
    return ok;
}

LONG
BmQrtrSend(ULONG FromPort, ULONG ToNode, ULONG ToPort, const VOID *Data, ULONG Len)
{
    LONG rerr = BmQrtrFlushResumes();
    if (rerr != 0) return rerr;
    return QrtrOutPacket(QRTR_TYPE_DATA, FromPort, ToNode, ToPort, Data, Len);
}

BOOLEAN
BmQrtrFindServer(ULONG Service, ULONG *NodeOut, ULONG *PortOut)
{
    LONG found = -1;
    BmLockAcquire(&gQrtrLock);
    for (ULONG i = 0; i < QRTR_MAX_SERVERS; i++) {
        if (!gServers[i].Active || gServers[i].Service != Service || gServers[i].Node != QRTR_NODE_MPSS) {
            continue;
        }
        if (found < 0 || gServers[i].Instance < gServers[found].Instance) found = (LONG)i;
    }
    if (found >= 0) {
        if (NodeOut) *NodeOut = gServers[found].Node;
        if (PortOut) *PortOut = gServers[found].Port;
    }
    BmLockRelease(&gQrtrLock);
    return (found >= 0);
}

/* ---- QMI Message & TLV Helpers ---- */
ULONG
BmQmiEncode(UCHAR *Buf, ULONG Cap, UCHAR Flags, USHORT TxnId, USHORT MsgId, const VOID *Tlvs, USHORT TlvLen)
{
    if (!Buf || Cap < 7u + TlvLen) return 0;
    Buf[0] = Flags;
    Buf[1] = (UCHAR)(TxnId & 0xFFu);
    Buf[2] = (UCHAR)(TxnId >> 8);
    Buf[3] = (UCHAR)(MsgId & 0xFFu);
    Buf[4] = (UCHAR)(MsgId >> 8);
    Buf[5] = (UCHAR)(TlvLen & 0xFFu);
    Buf[6] = (UCHAR)(TlvLen >> 8);
    if (TlvLen > 0 && Tlvs) RtlCopyMemory(Buf + 7, Tlvs, TlvLen);
    return 7u + TlvLen;
}

const UCHAR *
BmQmiFindTlv(const UCHAR *Tlvs, ULONG TlvLen, UCHAR Type, USHORT *LenOut)
{
    ULONG off = 0;
    while (off + 3u <= TlvLen) {
        UCHAR  t = Tlvs[off];
        USHORT l = (USHORT)Tlvs[off + 1] | ((USHORT)Tlvs[off + 2] << 8);
        if (off + 3u + l > TlvLen) break;
        if (t == Type) {
            if (LenOut) *LenOut = l;
            return Tlvs + off + 3;
        }
        off += 3u + l;
    }
    if (LenOut) *LenOut = 0;
    return NULL;
}

BOOLEAN
BmQmiTlvPut(UCHAR *Buf, ULONG Cap, ULONG *Pos, UCHAR Type, const VOID *Val, USHORT Len)
{
    if (*Pos + 3u + Len > Cap) return FALSE;
    Buf[*Pos + 0] = Type;
    Buf[*Pos + 1] = (UCHAR)(Len & 0xFFu);
    Buf[*Pos + 2] = (UCHAR)(Len >> 8);
    if (Len > 0 && Val) RtlCopyMemory(Buf + *Pos + 3, Val, Len);
    *Pos += 3u + Len;
    return TRUE;
}

BOOLEAN
BmQmiTlvPutResult(UCHAR *Buf, ULONG Cap, ULONG *Pos, USHORT Result, USHORT Error)
{
    UCHAR v[4] = {
        (UCHAR)(Result & 0xFFu), (UCHAR)(Result >> 8),
        (UCHAR)(Error  & 0xFFu), (UCHAR)(Error  >> 8)
    };
    return BmQmiTlvPut(Buf, Cap, Pos, 0x02u, v, 4u);
}

BOOLEAN BmQmiTlvPutU8(UCHAR *Buf, ULONG Cap, ULONG *Pos, UCHAR Type, UCHAR Val)
{
    return BmQmiTlvPut(Buf, Cap, Pos, Type, &Val, 1u);
}

BOOLEAN BmQmiTlvPutU16(UCHAR *Buf, ULONG Cap, ULONG *Pos, UCHAR Type, USHORT Val)
{
    UCHAR v[2] = { (UCHAR)(Val & 0xFFu), (UCHAR)(Val >> 8) };
    return BmQmiTlvPut(Buf, Cap, Pos, Type, v, 2u);
}

BOOLEAN BmQmiTlvPutU32(UCHAR *Buf, ULONG Cap, ULONG *Pos, UCHAR Type, ULONG Val)
{
    UCHAR v[4] = {
        (UCHAR)(Val & 0xFFu), (UCHAR)((Val >> 8) & 0xFFu),
        (UCHAR)((Val >> 16) & 0xFFu), (UCHAR)(Val >> 24)
    };
    return BmQmiTlvPut(Buf, Cap, Pos, Type, v, 4u);
}

BOOLEAN BmQmiTlvPutU64(UCHAR *Buf, ULONG Cap, ULONG *Pos, UCHAR Type, ULONGLONG Val)
{
    UCHAR v[8];
    for (ULONG i = 0; i < 8; i++) v[i] = (UCHAR)((Val >> (i * 8)) & 0xFFu);
    return BmQmiTlvPut(Buf, Cap, Pos, Type, v, 8u);
}
