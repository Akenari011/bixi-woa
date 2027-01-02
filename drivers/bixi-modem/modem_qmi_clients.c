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
#define QMI_UIM_STATUS_CHANGE_IND       0x0032u
#define QMI_UIM_CHANGE_PROV_SESSION     0x0038u
#define QMI_UIM_GET_SLOTS_STATUS        0x0047u
#define QMI_NAS_REGISTER_INDICATIONS    0x0003u
#define QMI_NAS_GET_SIGNAL_STRENGTH     0x0020u
#define QMI_NAS_GET_SERVING_SYSTEM      0x0024u
#define QMI_NAS_SET_SELECTION_PREF      0x0033u
#define QMI_NAS_BIND_SUBSCRIPTION       0x0045u
#define QMI_NAS_GET_SIG_INFO            0x004Fu
#define QMI_NAS_SIG_INFO_IND            0x0051u

enum { SLOT_DMS = 0, SLOT_UIM = 1, SLOT_NAS0 = 2, SLOT_NAS1 = 3, SLOT_COUNT = 4 };

typedef struct _QMI_CLIENT_SLOT {
    ULONG   ServiceId;
    ULONG   LocalPort;
    ULONG   RemoteNode;
    ULONG   RemotePort;
    BOOLEAN Online;
    BOOLEAN Bound;
    BOOLEAN BindInFlight;
    USHORT  LastBindErr;
    USHORT  NextTxn;
    UCHAR   Role; /* NAS_BIND_SUBSCRIPTION: 0=primary, 1=secondary */
} QMI_CLIENT_SLOT;

static QMI_CLIENT_SLOT gSlots[SLOT_COUNT] = {
    { QMI_SVC_DMS, 0, 0, 0, FALSE, TRUE,  FALSE, 0xFFFFu, 1, 0 },
    { QMI_SVC_UIM, 0, 0, 0, FALSE, TRUE,  FALSE, 0xFFFFu, 1, 0 },
    { QMI_SVC_NAS, 0, 0, 0, FALSE, FALSE, FALSE, 0xFFFFu, 1, 0 },
    { QMI_SVC_NAS, 0, 0, 0, FALSE, FALSE, FALSE, 0xFFFFu, 1, 1 },
};

typedef struct _UIM_PROV_CANDIDATE {
    BOOLEAN HasUsim;
    BOOLEAN ProvPending;
    UCHAR   ProvTries;
    UCHAR   EffPin;
    UCHAR   AidLen;
    UCHAR   Aid[32];
} UIM_PROV_CANDIDATE;

static BOOLEAN            gUimRegSent = FALSE;
static BOOLEAN            gNasUsageSent[2] = { FALSE, FALSE };
static ULONG              gLastLogTick = 0;
static USHORT             gGwPri = 0xFFFFu, gGwSec = 0xFFFFu;
static ULONG              gLastUimSnap = 0xFFFFFFFFu;
static ULONG              gLastDmsSnap = 0xFFFFFFFFu;
static ULONG              gLastDmsModeSeen = 0xFFu;
static UIM_PROV_CANDIDATE gUimCand[2];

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
MaybeProvisionGwSessions(VOID)
{
    if (!gSlots[SLOT_UIM].Online) return;

    for (ULONG s = 0; s < 2 && s < gModem.SlotCount; s++) {
        USHORT curGw = (s == 0) ? gGwPri : gGwSec;
        UIM_PROV_CANDIDATE *c = &gUimCand[s];
        if (curGw != 0xFFFFu) {
            c->ProvPending = FALSE;
            continue;
        }
        if (c->ProvPending || c->ProvTries >= 4u || !c->HasUsim || gModem.Sim[s].CardState != 1u) {
            continue;
        }
        /* Only auto-activate when PIN is disabled (3) or unset while DETECTED (app=1, pin=0) */
        if (c->EffPin != 3u && !(gModem.Sim[s].AppState == 1u && c->EffPin == 0u)) {
            continue;
        }
        {
            UCHAR tlvs[10 + 32];
            UCHAR sessType = (s == 0) ? 0u : 2u; /* 0=PRI_GW, 2=SEC_GW */
            tlvs[0] = 0x01u; tlvs[1] = 2u; tlvs[2] = 0u;
            tlvs[3] = sessType; tlvs[4] = 1u; /* activate = 1 */
            tlvs[5] = 0x10u; tlvs[6] = (UCHAR)(2u + c->AidLen); tlvs[7] = 0u;
            tlvs[8] = (UCHAR)(s + 1u); /* 1-based physical slot */
            tlvs[9] = c->AidLen;
            if (c->AidLen > 0) RtlCopyMemory(tlvs + 10, c->Aid, c->AidLen);
            if (QmiClientSend(SLOT_UIM, QMI_UIM_CHANGE_PROV_SESSION, tlvs, (USHORT)(10u + c->AidLen)) == 0) {
                c->ProvPending = TRUE;
                c->ProvTries++;
                BmLog("QMI UIM: sent CHANGE_PROV_SESSION(sess=%u slot=%u aid_len=%u try=%u)",
                      sessType, s + 1u, c->AidLen, c->ProvTries);
            }
        }
    }
}

static VOID
SendNasBindIfReady(ULONG Idx)
{
    /* QMI_NAS_BIND_SUBSCRIPTION (0x0045) TLV 0x01 is 1 byte: 0=PRIMARY, 1=SECONDARY */
    UCHAR bindTlv[4];

    if (!gSlots[Idx].Online || gSlots[Idx].Bound || gSlots[Idx].BindInFlight) return;
    if (Idx == SLOT_NAS0) {
        if (!gSlots[SLOT_UIM].Online || (gGwPri == 0xFFFFu && gModem.DmsMode != 0)) return;
    } else if (Idx == SLOT_NAS1) {
        /* Wait until secondary GW session is provisioned (and primary is provisioned or DMS online) */
        if (!gSlots[SLOT_UIM].Online || gGwSec == 0xFFFFu || (gGwPri == 0xFFFFu && gModem.DmsMode != 0)) return;
    } else {
        return;
    }
    bindTlv[0] = 0x01u;
    bindTlv[1] = 0x01u;
    bindTlv[2] = 0x00u;
    bindTlv[3] = gSlots[Idx].Role;
    if (QmiClientSend(Idx, QMI_NAS_BIND_SUBSCRIPTION, bindTlv, sizeof(bindTlv)) == 0) {
        gSlots[Idx].BindInFlight = TRUE;
    }
}

static VOID
ParseUimCardStatus(const UCHAR *Tlvs, ULONG TlvLen)
{
    USHORT len = 0;
    const UCHAR *v = BmQmiFindTlv(Tlvs, TlvLen, 0x10u, &len);
    if (!v || len < 9) return;

    /* TLV 0x10 layout: index_gw_pri(u16), index_1x_pri(u16), index_gw_sec(u16), index_1x_sec(u16), num_slots(u8) */
    gGwPri = Rd16(v + 0);
    gGwSec = Rd16(v + 4);
    UCHAR numSlots = v[8];
    ULONG off = 9u;
    if (numSlots > 2) numSlots = 2;
    gModem.SlotCount = numSlots;

    for (UCHAR s = 0; s < numSlots; s++) {
        if (off + 6u > len) break;
        UCHAR cardState = v[off + 0]; /* 0=absent, 1=present, 2=error */
        UCHAR upinState = v[off + 1];
        UCHAR numApps   = v[off + 5];
        UCHAR bestApp   = 0;
        off += 6u;
        gUimCand[s].HasUsim = FALSE;
        for (UCHAR a = 0; a < numApps; a++) {
            if (off + 7u > len) { off = len; break; }
            UCHAR appType  = v[off + 0]; /* 2=USIM */
            UCHAR appState = v[off + 1]; /* 7=ready */
            UCHAR aidLen   = v[off + 6];
            ULONG entrySz  = 7u + (ULONG)aidLen + 7u;
            if (aidLen > 32u || off + entrySz > len) { off = len; break; }
            if (appState > bestApp) bestApp = appState;
            if (cardState == 1u && (appType == 2u || (!gUimCand[s].HasUsim && appType == 1u))) {
                UCHAR upinRepl = v[off + 7u + aidLen];
                UCHAR pin1St   = v[off + 8u + aidLen];
                gUimCand[s].HasUsim = TRUE;
                gUimCand[s].AidLen  = aidLen;
                if (aidLen > 0) RtlCopyMemory(gUimCand[s].Aid, v + off + 7u, aidLen);
                gUimCand[s].EffPin  = (upinRepl == 0) ? pin1St : ((upinRepl == 1) ? upinState : 0xFFu);
            }
            off += entrySz;
        }
        gModem.Sim[s].CardState = cardState;
        gModem.Sim[s].AppState  = bestApp;
    }

    {
        ULONG snap = (((ULONG)gModem.Sim[0].CardState << 24) |
                      ((ULONG)gModem.Sim[0].AppState  << 16) |
                      ((ULONG)gModem.Sim[1].CardState << 8)  |
                      ((ULONG)gModem.Sim[1].AppState)) ^
                     (((ULONG)gGwPri << 16) | gGwSec);
        if (snap != gLastUimSnap) {
            gLastUimSnap = snap;
            BmLog("QMI UIM: slots=%u gw=(0x%x,0x%x) sim0=(card=%u app=%u) sim1=(card=%u app=%u)",
                  gModem.SlotCount, gGwPri, gGwSec,
                  gModem.Sim[0].CardState, gModem.Sim[0].AppState,
                  gModem.Sim[1].CardState, gModem.Sim[1].AppState);
            BmPublishStatus();
        }
    }
    MaybeProvisionGwSessions();
    SendNasBindIfReady(SLOT_NAS0);
    SendNasBindIfReady(SLOT_NAS1);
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

    if (sim->RegState != 1u) {
        gNasUsageSent[SimIdx] = FALSE;
    } else if (!gNasUsageSent[SimIdx]) {
        /*
         * Ported from bixi-ios AnnibaleBasebandPolicy.inc: set non-persistent (TLV 0x17=0)
         * data-centric usage preference (TLV 0x21=2) after registration so MPSS stays on 5G-A NR
         * without dropping after 90s due to absent IMS voice, with zero NV writes.
         */
        static const UCHAR usageTlvs[] = { 0x17u, 1u, 0u, 0u, 0x21u, 4u, 0u, 2u, 0u, 0u, 0u };
        ULONG slotIdx = (SimIdx == 0u) ? SLOT_NAS0 : SLOT_NAS1;
        if (QmiClientSend(slotIdx, QMI_NAS_SET_SELECTION_PREF, usageTlvs, sizeof(usageTlvs)) == 0) {
            gNasUsageSent[SimIdx] = TRUE;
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
            USHORT mlen = 0, rlen = 0, hlen = 0;
            const UCHAR *mv = BmQmiFindTlv(tlvs, tlvLen, 0x01u, &mlen);
            const UCHAR *rv = BmQmiFindTlv(tlvs, tlvLen, 0x10u, &rlen);
            const UCHAR *hv = BmQmiFindTlv(tlvs, tlvLen, 0x11u, &hlen);
            if (mv && mlen >= 1) {
                USHORT reason = (rv && rlen >= 2) ? Rd16(rv) : 0u;
                UCHAR  hwRest = (hv && hlen >= 1) ? hv[0] : 0u;
                ULONG  snap   = ((ULONG)mv[0] << 24) | ((ULONG)hwRest << 16) | reason;
                if (mv[0] != gLastDmsModeSeen) {
                    gLastDmsModeSeen = mv[0];
                    gModem.DmsOnlineSent = 0;
                }
                gModem.DmsMode = mv[0];
                if (snap != gLastDmsSnap) {
                    gLastDmsSnap = snap;
                    BmLog("QMI DMS: OperatingMode=%u offline_reason=0x%x hw_restr=%u (0=ONLINE 1=LPM 2=FTM 3=OFFLINE)",
                          gModem.DmsMode, reason, hwRest);
                    BmPublishStatus();
                }
                if (gModem.DmsMode == 0) {
                    gUimCand[0].ProvPending = FALSE;
                    gUimCand[1].ProvPending = FALSE;
                    MaybeProvisionGwSessions();
                    SendNasBindIfReady(SLOT_NAS0);
                    SendNasBindIfReady(SLOT_NAS1);
                } else if (gModem.DmsOnlineSent < 10u) {
                    UCHAR setTlv[4] = { 0x01, 0x01, 0x00, 0x00 }; /* mode = 0 (ONLINE) */
                    gModem.DmsOnlineSent++;
                    (VOID)QmiClientSend(SLOT_DMS, QMI_DMS_SET_OPERATING_MODE, setTlv, sizeof(setTlv));
                    BmLog("QMI DMS: sent SetOperatingMode(0=ONLINE) try #%u", gModem.DmsOnlineSent);
                }
            }
        } else if (msgId == QMI_DMS_SET_OPERATING_MODE) {
            BOOLEAN ok = QmiResultOk(tlvs, tlvLen, &qErr);
            BmLog("QMI DMS: SetOperatingMode(ONLINE) -> ok=%u err=%u", ok ? 1 : 0, qErr);
            if (ok) (VOID)QmiClientSend(SLOT_DMS, QMI_DMS_GET_OPERATING_MODE, NULL, 0);
        }
    } else if (idx == SLOT_UIM) {
        if ((msgId == QMI_UIM_GET_CARD_STATUS && flags == 0x02u && QmiResultOk(tlvs, tlvLen, &qErr)) ||
            (msgId == QMI_UIM_STATUS_CHANGE_IND && flags == 0x04u)) {
            ParseUimCardStatus(tlvs, tlvLen);
        } else if (msgId == QMI_UIM_CHANGE_PROV_SESSION && flags == 0x02u) {
            BOOLEAN ok = QmiResultOk(tlvs, tlvLen, &qErr);
            BmLog("QMI UIM: CHANGE_PROV_SESSION -> ok=%u err=%u", ok ? 1 : 0, qErr);
            if (!ok) {
                gUimCand[0].ProvPending = FALSE;
                gUimCand[1].ProvPending = FALSE;
            }
            (VOID)QmiClientSend(SLOT_UIM, QMI_UIM_GET_CARD_STATUS, NULL, 0);
        }
    } else if (idx == SLOT_NAS0 || idx == SLOT_NAS1) {
        ULONG simIdx = (idx == SLOT_NAS0) ? 0u : 1u;
        if (msgId == QMI_NAS_BIND_SUBSCRIPTION && flags == 0x02u) {
            BOOLEAN ok = QmiResultOk(tlvs, tlvLen, &qErr);
            USHORT errKey = ok ? 0u : (qErr ? qErr : 0xFFFEu);
            gSlots[idx].BindInFlight = FALSE;
            gSlots[idx].Bound        = ok;
            if (ok || gSlots[idx].LastBindErr != errKey) {
                gSlots[idx].LastBindErr = errKey;
                BmLog("QMI NAS[%u]: BindSubscription(role=%u) ok=%u err=%u",
                      simIdx, gSlots[idx].Role, ok ? 1 : 0, qErr);
            }
            if (ok) {
                static const UCHAR indTlvs[] = { 0x13u, 1u, 0u, 1u, 0x21u, 2u, 0u, 1u, 0u };
                (VOID)QmiClientSend(idx, QMI_NAS_REGISTER_INDICATIONS, indTlvs, sizeof(indTlvs));
                (VOID)QmiClientSend(idx, QMI_NAS_GET_SERVING_SYSTEM, NULL, 0);
                (VOID)QmiClientSend(idx, QMI_NAS_GET_SIG_INFO, NULL, 0);
            }
        } else if (!gSlots[idx].Bound) {
            /* Ignore default-subscription indications before BindSubscription succeeds */
            return;
        } else if (msgId == QMI_NAS_GET_SERVING_SYSTEM &&
                   ((flags == 0x02u && QmiResultOk(tlvs, tlvLen, &qErr)) || flags == 0x04u)) {
            ParseNasServing(simIdx, tlvs, tlvLen);
        } else if ((msgId == QMI_NAS_GET_SIG_INFO && flags == 0x02u && QmiResultOk(tlvs, tlvLen, &qErr)) ||
                   (msgId == QMI_NAS_SIG_INFO_IND && flags == 0x04u)) {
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
        } else if (idx == SLOT_UIM) {
            (VOID)QmiClientSend(SLOT_UIM, QMI_UIM_GET_CARD_STATUS, NULL, 0);
        } else if (idx == SLOT_NAS0 || idx == SLOT_NAS1) {
            gSlots[idx].Bound        = FALSE;
            gSlots[idx].BindInFlight = FALSE;
            gSlots[idx].LastBindErr  = 0xFFFFu;
            SendNasBindIfReady(idx);
        }
    }
}

VOID
BmQmiClientsStart(VOID)
{
    gModem.DmsMode = 0xFFu;
    gModem.Sim[0].Rsrp = -140;
    gModem.Sim[1].Rsrp = -140;
    gUimRegSent      = FALSE;
    gNasUsageSent[0] = FALSE;
    gNasUsageSent[1] = FALSE;
    gLastLogTick     = 0;
    gGwPri           = 0xFFFFu;
    gGwSec           = 0xFFFFu;
    gLastUimSnap     = 0xFFFFFFFFu;
    gLastDmsSnap     = 0xFFFFFFFFu;
    gLastDmsModeSeen = 0xFFu;
    RtlZeroMemory(gUimCand, sizeof(gUimCand));

    for (ULONG i = 0; i < SLOT_COUNT; i++) {
        gSlots[i].Online       = FALSE;
        gSlots[i].BindInFlight = FALSE;
        gSlots[i].LastBindErr  = 0xFFFFu;
        if (i >= SLOT_NAS0) gSlots[i].Bound = FALSE;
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
        if (gSlots[i].Online) {
            if (!gSlots[i].Bound) {
                gSlots[i].BindInFlight = FALSE;
                SendNasBindIfReady(i);
            } else {
                (VOID)QmiClientSend(i, QMI_NAS_GET_SERVING_SYSTEM, NULL, 0);
                (VOID)QmiClientSend(i, QMI_NAS_GET_SIG_INFO, NULL, 0);
                (VOID)QmiClientSend(i, QMI_NAS_GET_SIGNAL_STRENGTH, NULL, 0);
            }
        }
    }

    if (Tick - gLastLogTick >= 600u) {
        gLastLogTick = Tick;
        BmLog("RADIO: dms=%u rmtfs=(r=%u w=%u) tftp=%u mem=%u qteels=%u "
              "sim0=(card=%u app=%u reg=%u rat=%u rsrp=%d bars=%u plmn=%u-%u op=%hs) "
              "sim1=(card=%u app=%u reg=%u rat=%u rsrp=%d bars=%u plmn=%u-%u op=%hs)",
              gModem.DmsMode, gModem.RmtfsReads, gModem.RmtfsWrites,
              gModem.TftpReqs, gModem.MemshareAllocs, gModem.QteelsReqs,
              gModem.Sim[0].CardState, gModem.Sim[0].AppState, gModem.Sim[0].RegState, gModem.Sim[0].Rat,
              gModem.Sim[0].Rsrp, gModem.Sim[0].Bars, gModem.Sim[0].Mcc, gModem.Sim[0].Mnc, gModem.Sim[0].Operator,
              gModem.Sim[1].CardState, gModem.Sim[1].AppState, gModem.Sim[1].RegState, gModem.Sim[1].Rat,
              gModem.Sim[1].Rsrp, gModem.Sim[1].Bars, gModem.Sim[1].Mcc, gModem.Sim[1].Mnc, gModem.Sim[1].Operator);
        BmPublishStatus();
    }
}
