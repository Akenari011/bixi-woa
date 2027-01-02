/*
 * modem_qmi_clients.c — QMI DMS (0x02), UIM (0x0B), and NAS (0x03) Radio Clients.
 *
 * Brings SM8750 MPSS online (DMS SetOperatingMode=0), monitors Dual-SIM card status
 * (UIM GetCardStatus), and reads 5G-A (NR5G) / LTE serving system, PLMN, operator,
 * RSRP, and signal bars for both SIM subscriptions.
 *
 * Privacy contract: never logs IMEI, IMSI, ICCID, or MSISDN.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "bixi_modem.h"

#define QMI_DMS_GET_OPERATING_MODE      0x002Du
#define QMI_DMS_SET_OPERATING_MODE      0x002Eu
#define QMI_UIM_EVENT_REG               0x002Eu
#define QMI_UIM_GET_CARD_STATUS         0x002Fu
#define QMI_UIM_GET_SLOTS_STATUS        0x0047u
#define QMI_NAS_GET_SIGNAL_STRENGTH     0x0020u
#define QMI_NAS_GET_SERVING_SYSTEM      0x0024u
#define QMI_NAS_BIND_SUBSCRIPTION       0x0045u
#define QMI_NAS_GET_SIG_INFO            0x004Fu

enum { SLOT_DMS = 0, SLOT_UIM = 1, SLOT_NAS0 = 2, SLOT_NAS1 = 3, SLOT_COUNT = 4 };

typedef struct _QMI_CLIENT_SLOT {
    ULONG   ServiceId;
    ULONG   LocalPort;
    ULONG   RemoteNode;
    ULONG   RemotePort;
    BOOLEAN Online;
    BOOLEAN Bound;
    USHORT  NextTxn;
    ULONG   SubId; /* 0=none, 1=primary, 2=secondary */
} QMI_CLIENT_SLOT;

static QMI_CLIENT_SLOT gSlots[SLOT_COUNT] = {
    { QMI_SVC_DMS, 0, 0, 0, FALSE, TRUE,  1, 0 },
    { QMI_SVC_UIM, 0, 0, 0, FALSE, TRUE,  1, 0 },
    { QMI_SVC_NAS, 0, 0, 0, FALSE, FALSE, 1, 1 },
    { QMI_SVC_NAS, 0, 0, 0, FALSE, FALSE, 1, 2 },
};

static BOOLEAN gUimRegSent = FALSE;
static ULONG   gLastLogTick = 0;

static __inline USHORT Rd16(const UCHAR *P) { return (USHORT)P[0] | ((USHORT)P[1] << 8); }

static LONG
QmiClientSend(ULONG Idx, USHORT MsgId, const VOID *Tlvs, USHORT TlvLen)
{
    QMI_CLIENT_SLOT *s = &gSlots[Idx];
    UCHAR pkt[256];
    ULONG n;
    USHORT txn;

    if (!s->Online || !s->LocalPort) return -107;
    txn = s->NextTxn++;
    if (s->NextTxn == 0) s->NextTxn = 1;
    n = BmQmiEncode(pkt, sizeof(pkt), 0x00u, txn, MsgId, Tlvs, TlvLen);
    if (n == 0) return -22;
    return BmQrtrSend(s->LocalPort, s->RemoteNode, s->RemotePort, pkt, n);
}

static BOOLEAN
QmiResultOk(const UCHAR *Tlvs, ULONG TlvLen, USHORT *ErrOut)
{
    USHORT len = 0;
    const UCHAR *v = BmQmiFindTlv(Tlvs, TlvLen, 0x02u, &len);
    if (!v || len < 4) {
        if (ErrOut) *ErrOut = 0xFFFFu;
        return FALSE;
    }
    if (ErrOut) *ErrOut = Rd16(v + 2);
    return (Rd16(v) == 0);
}

static VOID
ParseUimCardStatus(const UCHAR *Tlvs, ULONG TlvLen)
{
    USHORT len = 0;
    const UCHAR *v = BmQmiFindTlv(Tlvs, TlvLen, 0x10u, &len);
    if (!v || len < 9) return;

    /* TLV 0x10 layout: 4 x u16 index_gw/1x_pri/sec (8 bytes), u8 num_slots, then per-slot entries */
    UCHAR numSlots = v[8];
    ULONG off = 9u;
    if (numSlots > 2) numSlots = 2;
    gModem.SlotCount = numSlots;

    for (UCHAR s = 0; s < numSlots; s++) {
        if (off + 6u > len) break;
        UCHAR cardState = v[off + 0]; /* 0=absent, 1=present, 2=error */
        UCHAR numApps   = v[off + 5];
        UCHAR bestApp   = 0;
        off += 6u;
        for (UCHAR a = 0; a < numApps; a++) {
            if (off + 4u > len) { off = len; break; }
            UCHAR appState = v[off + 1]; /* 7=ready */
            UCHAR aidLen   = v[off + 3];
            if (appState > bestApp) bestApp = appState;
            /* App entry: app_type(1) app_state(1) perso_state(1) perso_feat(1) perso_ret(1) perso_unb(1)
             * aid_len(1) aid[aid_len] upin_repl(1) pin1_st(1) pin1_ret(1) pin1_unb(1) pin2_st(1) pin2_ret(1) pin2_unb(1) */
            if (off + 7u > len) { off = len; break; }
            aidLen = v[off + 6];
            ULONG entrySz = 7u + aidLen + 7u;
            if (off + entrySz > len) { off = len; break; }
            off += entrySz;
        }
        gModem.Sim[s].CardState = cardState;
        gModem.Sim[s].AppState  = bestApp;
    }
}

static VOID
ParseNasServing(ULONG SimIdx, const UCHAR *Tlvs, ULONG TlvLen)
{
    USHORT len = 0;
    const UCHAR *v = BmQmiFindTlv(Tlvs, TlvLen, 0x01u, &len);
    BIXI_MODEM_RADIO_SLOT *sim = &gModem.Sim[SimIdx];

    if (!v || len < 5 || v[4] != len - 5) return;
    sim->RegState = v[0]; /* 0=none, 1=registered, 2=searching, 3=denied */

    /* Pick highest-priority RAT present */
    ULONG bestRat = 0, bestPrio = 0;
    for (UCHAR i = 0; i < v[4]; i++) {
        UCHAR r = v[5u + i];
        ULONG p = (r == 0x0C) ? 5 : (r == 0x08) ? 4 : (r == 0x05 || r == 0x09) ? 3 : (r == 0x04) ? 2 : (r != 0 ? 1 : 0);
        if (p > bestPrio) { bestPrio = p; bestRat = r; }
    }
    sim->Rat = bestRat;

    v = BmQmiFindTlv(Tlvs, TlvLen, 0x12u, &len);
    if (v && len >= 5) {
        UCHAR nlen = v[4];
        sim->Mcc = Rd16(v + 0);
        sim->Mnc = Rd16(v + 2);
        if (nlen > 0 && 5u + nlen <= len) {
            ULONG copy = (nlen < sizeof(sim->Operator) - 1) ? nlen : (ULONG)(sizeof(sim->Operator) - 1);
            RtlCopyMemory(sim->Operator, v + 5, copy);
            sim->Operator[copy] = '\0';
        }
    }
}

static VOID
ParseNasSignal(ULONG SimIdx, BOOLEAN Legacy, const UCHAR *Tlvs, ULONG TlvLen)
{
    USHORT len = 0;
    const UCHAR *v;
    LONG rsrp = -140;
    BIXI_MODEM_RADIO_SLOT *sim = &gModem.Sim[SimIdx];

    if (Legacy) {
        v = BmQmiFindTlv(Tlvs, TlvLen, 0x01u, &len);
        if (!v || len < 2) return;
        rsrp = (CHAR)v[0];
    } else {
        /* 0x17 = NR5G RSRP(s16)/SNR(s16); 0x14 = LTE RSSI/RSRQ/RSRP(s16)/SNR */
        v = BmQmiFindTlv(Tlvs, TlvLen, 0x17u, &len);
        if (v && len >= 4) {
            SHORT nr = (SHORT)Rd16(v);
            if (nr >= -140 && nr <= -40) rsrp = nr;
        }
        if (rsrp <= -140) {
            v = BmQmiFindTlv(Tlvs, TlvLen, 0x14u, &len);
            if (!v || len < 6) return;
            rsrp = (SHORT)Rd16(v + 2);
        }
    }
    sim->Rsrp = rsrp;
    sim->Bars = (rsrp >= -85) ? 4u : (rsrp >= -95) ? 3u : (rsrp >= -105) ? 2u : (rsrp >= -115) ? 1u : 0u;
}

static VOID
QmiClientRx(PVOID Ctx, ULONG FromNode, ULONG FromPort, const UCHAR *Data, ULONG Size)
{
    ULONG idx = (ULONG)(ULONG_PTR)Ctx;
    UCHAR flags;
    USHORT msgId, tlvLen, qErr = 0;
    const UCHAR *tlvs;

    UNREFERENCED_PARAMETER(FromNode);
    UNREFERENCED_PARAMETER(FromPort);
    if (Size < 7u || idx >= SLOT_COUNT) return;
    flags  = Data[0];
    msgId  = Rd16(Data + 3);
    tlvLen = Rd16(Data + 5);
    if (7u + tlvLen > Size) return;
    tlvs = Data + 7;

    if (idx == SLOT_DMS && flags == 0x02u) {
        if (msgId == QMI_DMS_GET_OPERATING_MODE && QmiResultOk(tlvs, tlvLen, &qErr)) {
            USHORT mlen = 0;
            const UCHAR *mv = BmQmiFindTlv(tlvs, tlvLen, 0x01u, &mlen);
            if (mv && mlen >= 1) {
                gModem.DmsMode = mv[0];
                BmLog("QMI DMS: OperatingMode=%u (0=ONLINE 1=LPM 5=OFFLINE)", gModem.DmsMode);
                if (gModem.DmsMode != 0 && !gModem.DmsOnlineSent) {
                    UCHAR setTlv[4] = { 0x01, 0x01, 0x00, 0x00 }; /* mode = 0 (ONLINE) */
                    gModem.DmsOnlineSent = 1;
                    (VOID)QmiClientSend(SLOT_DMS, QMI_DMS_SET_OPERATING_MODE, setTlv, sizeof(setTlv));
                    BmLog("QMI DMS: sent SetOperatingMode(0=ONLINE)");
                }
            }
        } else if (msgId == QMI_DMS_SET_OPERATING_MODE) {
            BOOLEAN ok = QmiResultOk(tlvs, tlvLen, &qErr);
            BmLog("QMI DMS: SetOperatingMode(ONLINE) -> ok=%u err=%u", ok ? 1 : 0, qErr);
            if (ok) (VOID)QmiClientSend(SLOT_DMS, QMI_DMS_GET_OPERATING_MODE, NULL, 0);
        }
    } else if (idx == SLOT_UIM) {
        if (msgId == QMI_UIM_GET_CARD_STATUS && flags == 0x02u && QmiResultOk(tlvs, tlvLen, &qErr)) {
            ParseUimCardStatus(tlvs, tlvLen);
            BmLog("QMI UIM: slots=%u sim0=(card=%u app=%u) sim1=(card=%u app=%u)",
                  gModem.SlotCount,
                  gModem.Sim[0].CardState, gModem.Sim[0].AppState,
                  gModem.Sim[1].CardState, gModem.Sim[1].AppState);
            BmPublishStatus();
        }
    } else if (idx == SLOT_NAS0 || idx == SLOT_NAS1) {
        ULONG simIdx = (idx == SLOT_NAS0) ? 0u : 1u;
        if (msgId == QMI_NAS_BIND_SUBSCRIPTION && flags == 0x02u) {
            BOOLEAN ok = QmiResultOk(tlvs, tlvLen, &qErr);
            gSlots[idx].Bound = TRUE;
            BmLog("QMI NAS[%u]: BindSubscription(sub=%u) ok=%u err=%u", simIdx, gSlots[idx].SubId, ok ? 1 : 0, qErr);
        } else if (msgId == QMI_NAS_GET_SERVING_SYSTEM && flags == 0x02u && QmiResultOk(tlvs, tlvLen, &qErr)) {
            ParseNasServing(simIdx, tlvs, tlvLen);
        } else if (msgId == QMI_NAS_GET_SIG_INFO && flags == 0x02u && QmiResultOk(tlvs, tlvLen, &qErr)) {
            ParseNasSignal(simIdx, FALSE, tlvs, tlvLen);
        } else if (msgId == QMI_NAS_GET_SIGNAL_STRENGTH && flags == 0x02u && QmiResultOk(tlvs, tlvLen, &qErr)) {
            if (gModem.Sim[simIdx].Rsrp <= -140) ParseNasSignal(simIdx, TRUE, tlvs, tlvLen);
        }
    }
}

static VOID
QmiClientSvcCb(PVOID Ctx, BOOLEAN Arrived, ULONG Service, ULONG Version, ULONG Instance, ULONG Node, ULONG Port)
{
    ULONG idx = (ULONG)(ULONG_PTR)Ctx;
    UNREFERENCED_PARAMETER(Service);
    UNREFERENCED_PARAMETER(Version);
    UNREFERENCED_PARAMETER(Instance);
    if (idx >= SLOT_COUNT || Node != QRTR_NODE_MPSS) return;

    gSlots[idx].Online     = Arrived;
    gSlots[idx].RemoteNode = Node;
    gSlots[idx].RemotePort = Port;
    if (Arrived) {
        BmLog("QMI client[%u] svc=0x%x ONLINE at node=%u port=%u", idx, gSlots[idx].ServiceId, Node, Port);
        if (idx == SLOT_DMS) {
            (VOID)QmiClientSend(SLOT_DMS, QMI_DMS_GET_OPERATING_MODE, NULL, 0);
        } else if (idx == SLOT_NAS0 || idx == SLOT_NAS1) {
            UCHAR bindTlv[7] = { 0x01, 0x04, 0x00, (UCHAR)gSlots[idx].SubId, 0, 0, 0 };
            gSlots[idx].Bound = FALSE;
            (VOID)QmiClientSend(idx, QMI_NAS_BIND_SUBSCRIPTION, bindTlv, sizeof(bindTlv));
        }
    }
}

VOID
BmQmiClientsStart(VOID)
{
    gModem.DmsMode = 0xFFu;
    gModem.Sim[0].Rsrp = -140;
    gModem.Sim[1].Rsrp = -140;
    gUimRegSent = FALSE;
    gLastLogTick = 0;

    for (ULONG i = 0; i < SLOT_COUNT; i++) {
        gSlots[i].Online = FALSE;
        gSlots[i].LocalPort = BmQrtrOpenPort(QmiClientRx, QmiClientSvcCb, (PVOID)(ULONG_PTR)i);
        if (gSlots[i].LocalPort) {
            (VOID)BmQrtrLookup(gSlots[i].LocalPort, gSlots[i].ServiceId, 0u);
        }
    }
}

VOID
BmQmiClientsPoll(ULONG Tick)
{
    /* Poll every ~2 seconds (200 ticks @ 10 ms) */
    if ((Tick % 200u) != 0) return;

    /* Catch any service that announced before lookup registered */
    for (ULONG i = 0; i < SLOT_COUNT; i++) {
        if (!gSlots[i].Online) {
            ULONG n = 0, p = 0;
            if (BmQrtrFindServer(gSlots[i].ServiceId, &n, &p)) {
                QmiClientSvcCb((PVOID)(ULONG_PTR)i, TRUE, gSlots[i].ServiceId, 1, 0, n, p);
            }
        }
    }

    if (gSlots[SLOT_DMS].Online && gModem.DmsMode != 0) {
        (VOID)QmiClientSend(SLOT_DMS, QMI_DMS_GET_OPERATING_MODE, NULL, 0);
    }

    if (gSlots[SLOT_UIM].Online) {
        if (!gUimRegSent) {
            UCHAR mask[7] = { 0x01, 0x04, 0x00, 0x11, 0x00, 0x00, 0x00 };
            if (QmiClientSend(SLOT_UIM, QMI_UIM_EVENT_REG, mask, sizeof(mask)) == 0) gUimRegSent = TRUE;
        }
        (VOID)QmiClientSend(SLOT_UIM, QMI_UIM_GET_CARD_STATUS, NULL, 0);
    }

    for (ULONG i = SLOT_NAS0; i <= SLOT_NAS1; i++) {
        if (gSlots[i].Online && gSlots[i].Bound) {
            (VOID)QmiClientSend(i, QMI_NAS_GET_SERVING_SYSTEM, NULL, 0);
            (VOID)QmiClientSend(i, QMI_NAS_GET_SIG_INFO, NULL, 0);
            (VOID)QmiClientSend(i, QMI_NAS_GET_SIGNAL_STRENGTH, NULL, 0);
        }
    }

    if (Tick - gLastLogTick >= 600u) {
        gLastLogTick = Tick;
        BmLog("RADIO: dms=%u rmtfs=(r=%u w=%u) tftp=%u mem=%u qteels=%u "
              "sim0=(card=%u reg=%u rat=%u rsrp=%d bars=%u plmn=%u-%u op=%hs) "
              "sim1=(card=%u reg=%u rat=%u rsrp=%d bars=%u plmn=%u-%u op=%hs)",
              gModem.DmsMode, gModem.RmtfsReads, gModem.RmtfsWrites,
              gModem.TftpReqs, gModem.MemshareAllocs, gModem.QteelsReqs,
              gModem.Sim[0].CardState, gModem.Sim[0].RegState, gModem.Sim[0].Rat,
              gModem.Sim[0].Rsrp, gModem.Sim[0].Bars, gModem.Sim[0].Mcc, gModem.Sim[0].Mnc, gModem.Sim[0].Operator,
              gModem.Sim[1].CardState, gModem.Sim[1].RegState, gModem.Sim[1].Rat,
              gModem.Sim[1].Rsrp, gModem.Sim[1].Bars, gModem.Sim[1].Mcc, gModem.Sim[1].Mnc, gModem.Sim[1].Operator);
        BmPublishStatus();
    }
}
