/*
 * modem_qmi_clients.c — QMI DMS (0x02), UIM (0x0B), NAS (0x03), WDA (0x1A), and WDS (0x01) Clients.
 *
 * Stage 4B responsibilities:
 *   1. Hold DMS SetOperatingMode(0=ONLINE) until IPA v5.5 (QMI_IPA 0x31 + QMI_DPM 0x2F) reaches
 *      READY so 5G-A SA attach never hits nr5g_rrc_llc.c:8138 DS early bearer update timeout.
 *   2. Monitor Dual-SIM card status (UIM) and 5G-A / LTE serving system + RSRP/bars (NAS).
 *   3. Negotiate WDA (0x1A) RAW_IP + QMAP framing on embedded endpoint (4, 1).
 *   4. Automatically establish Dual-Stack IPv4 + IPv6 WDS (0x01) cellular data sessions on mux 1,
 *      parse runtime IPv4/IPv6/Gateway/Mask/DNS/MTU settings, auto-reconnect on 0x0022 disconnect,
 *      and push live link state to BixiCell.sys via BmLinkPublishConfig().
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
#define QMI_NAS_REGISTER_INDICATIONS    0x0003u
#define QMI_NAS_GET_SIGNAL_STRENGTH     0x0020u
#define QMI_NAS_GET_SERVING_SYSTEM      0x0024u
#define QMI_NAS_SET_SELECTION_PREF      0x0033u
#define QMI_NAS_BIND_SUBSCRIPTION       0x0045u
#define QMI_NAS_GET_SIG_INFO            0x004Fu
#define QMI_NAS_SIG_INFO_IND            0x0051u

#define QMI_WDA_SET_DATA_FORMAT         0x0020u
#define QMI_WDA_GET_DATA_FORMAT         0x0021u

#define QMI_WDS_START_NET_IF            0x0020u
#define QMI_WDS_STOP_NET_IF             0x0021u
#define QMI_WDS_PKT_SRVC_STATUS_IND     0x0022u
#define QMI_WDS_GET_RUNTIME_SETTINGS    0x002Du
#define QMI_WDS_SET_CLIENT_IP_FAM_PREF  0x004Du
#define QMI_WDS_BIND_MUX_DATA_PORT      0x00A2u
#define QMI_WDS_BIND_SUBSCRIPTION       0x00AFu

enum {
    SLOT_DMS   = 0,
    SLOT_UIM   = 1,
    SLOT_NAS0  = 2,
    SLOT_NAS1  = 3,
    SLOT_WDA   = 4,
    SLOT_WDS4  = 5,
    SLOT_WDS6  = 6,
    SLOT_COUNT = 7
};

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
    UCHAR   Role; /* NAS: 0=pri, 1=sec; WDS: 4=IPv4, 6=IPv6 */
} QMI_CLIENT_SLOT;

static QMI_CLIENT_SLOT gSlots[SLOT_COUNT] = {
    { QMI_SVC_DMS, 0, 0, 0, FALSE, TRUE,  FALSE, 0xFFFFu, 1, 0 },
    { QMI_SVC_UIM, 0, 0, 0, FALSE, TRUE,  FALSE, 0xFFFFu, 1, 0 },
    { QMI_SVC_NAS, 0, 0, 0, FALSE, FALSE, FALSE, 0xFFFFu, 1, 0 },
    { QMI_SVC_NAS, 0, 0, 0, FALSE, FALSE, FALSE, 0xFFFFu, 1, 1 },
    { QMI_SVC_WDA, 0, 0, 0, FALSE, TRUE,  FALSE, 0xFFFFu, 1, 0 },
    { QMI_SVC_WDS, 0, 0, 0, FALSE, FALSE, FALSE, 0xFFFFu, 1, 4 },
    { QMI_SVC_WDS, 0, 0, 0, FALSE, FALSE, FALSE, 0xFFFFu, 1, 6 },
};

typedef struct _UIM_PROV_CANDIDATE {
    BOOLEAN HasUsim;
    BOOLEAN ProvPending;
    UCHAR   ProvTries;
    UCHAR   EffPin;
    UCHAR   AidLen;
    UCHAR   Aid[32];
} UIM_PROV_CANDIDATE;

enum {
    WDA_PHASE_IDLE = 0,
    WDA_PHASE_GET  = 1,
    WDA_PHASE_SET  = 2,
    WDA_PHASE_DONE = 3,
};

enum {
    WDS_STEP_BIND_SUB = 0,
    WDS_STEP_BIND_MUX = 1,
    WDS_STEP_SET_FAM  = 2,
    WDS_STEP_START    = 3,
    WDS_STEP_RUNTIME  = 4,
    WDS_STEP_UP       = 5,
};

typedef struct _WDS_SESSION {
    UCHAR   IpFamily;       /* 4 or 6 */
    UCHAR   BoundSim;       /* 0, 1, or 0xFF */
    UCHAR   Step;
    UCHAR   Tries;
    BOOLEAN InFlight;
    USHORT  PendingMsg;
    ULONG   SentTick;
    ULONG   RetryAfterTick;
    ULONG   PktHandle;
} WDS_SESSION;

static BOOLEAN            gUimRegSent = FALSE;
static BOOLEAN            gNasUsageSent[2] = { FALSE, FALSE };
static ULONG              gLastLogTick = 0;
static ULONG              gLastRadioPollTick = 0;
static USHORT             gGwPri = 0xFFFFu, gGwSec = 0xFFFFu;
static ULONG              gLastUimSnap = 0xFFFFFFFFu;
static ULONG              gLastDmsSnap = 0xFFFFFFFFu;
static ULONG              gLastDmsModeSeen = 0xFFu;
static BOOLEAN            gDmsHoldLogged = FALSE;
static UIM_PROV_CANDIDATE gUimCand[2];

static ULONG              gWdaPhase = WDA_PHASE_IDLE;
static BOOLEAN            gWdaInFlight = FALSE;
static ULONG              gWdaSentTick = 0;
static ULONG              gWdaTries = 0;
static WDS_SESSION        gWds[2]; /* [0]=IPv4, [1]=IPv6 */

static __inline USHORT Rd16(const UCHAR *P) { return (USHORT)P[0] | ((USHORT)P[1] << 8); }
static __inline ULONG  Rd32(const UCHAR *P)
{
    return (ULONG)P[0] | ((ULONG)P[1] << 8) | ((ULONG)P[2] << 16) | ((ULONG)P[3] << 24);
}
static __inline VOID Wr16(UCHAR *P, USHORT V) { P[0] = (UCHAR)(V & 0xFFu); P[1] = (UCHAR)(V >> 8); }
static __inline VOID Wr32(UCHAR *P, ULONG V)
{
    P[0] = (UCHAR)(V & 0xFFu);
    P[1] = (UCHAR)((V >> 8) & 0xFFu);
    P[2] = (UCHAR)((V >> 16) & 0xFFu);
    P[3] = (UCHAR)(V >> 24);
}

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

static UCHAR
PickActiveDataSim(VOID)
{
    if (gModem.Sim[0].RegState == 1u) return 0u;
    if (gModem.Sim[1].RegState == 1u) return 1u;
    return 0xFFu;
}

static VOID
SyncAndPublishNetConfig(VOID)
{
    UCHAR sim = PickActiveDataSim();
    BIXI_MODEM_NET_CONFIG *cfg = &gModem.NetCfg;

    cfg->V4Up = (gModem.WdsV4Up != 0 && cfg->Ipv4Addr != 0);
    cfg->V6Up = (gModem.WdsV6Up != 0);
    cfg->LinkUp = BmIpaIsReady() && (cfg->V4Up || cfg->V6Up);
    if (cfg->Mtu < 1280u || cfg->Mtu > 1500u) cfg->Mtu = 1500u;

    if (sim <= 1u) {
        cfg->ActiveSim = sim;
        cfg->Rat       = (UCHAR)gModem.Sim[sim].Rat;
        cfg->Bars      = gModem.Sim[sim].Bars;
        RtlCopyMemory(cfg->Operator, gModem.Sim[sim].Operator, sizeof(cfg->Operator));
    }

    BmLinkPublishConfig(cfg);
    BmPublishStatus();
}

static VOID
MaybeSendDmsOnline(VOID)
{
    if (gModem.DmsMode == 0u || gModem.DmsMode == 0xFFu) return;
    if (!BmIpaIsReady() && !BmIpaHasFailed()) {
        if (!gDmsHoldLogged) {
            gDmsHoldLogged = TRUE;
            BmLog("QMI DMS: holding SetOperatingMode(0=ONLINE) until IPA v5.5 reaches READY");
        }
        return;
    }
    if (gModem.DmsOnlineSent < 10u) {
        UCHAR setTlv[4] = { 0x01, 0x01, 0x00, 0x00 }; /* mode = 0 (ONLINE) */
        gModem.DmsOnlineSent++;
        if (QmiClientSend(SLOT_DMS, QMI_DMS_SET_OPERATING_MODE, setTlv, sizeof(setTlv)) == 0) {
            BmLog("QMI DMS: sent SetOperatingMode(0=ONLINE) try #%u (ipa_ready=%d)",
                  gModem.DmsOnlineSent, gModem.IpaReady);
        }
    }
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
        if (c->EffPin != 3u && !(gModem.Sim[s].AppState == 1u && c->EffPin == 0u)) {
            continue;
        }
        {
            UCHAR tlvs[10 + 32];
            UCHAR sessType = (s == 0) ? 0u : 2u; /* 0=PRI_GW, 2=SEC_GW */
            tlvs[0] = 0x01u; tlvs[1] = 2u; tlvs[2] = 0u;
            tlvs[3] = sessType; tlvs[4] = 1u;
            tlvs[5] = 0x10u; tlvs[6] = (UCHAR)(2u + c->AidLen); tlvs[7] = 0u;
            tlvs[8] = (UCHAR)(s + 1u);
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
    UCHAR bindTlv[4];

    if (!gSlots[Idx].Online || gSlots[Idx].Bound || gSlots[Idx].BindInFlight) return;
    if (Idx == SLOT_NAS0) {
        if (!gSlots[SLOT_UIM].Online || (gGwPri == 0xFFFFu && gModem.DmsMode != 0)) return;
    } else if (Idx == SLOT_NAS1) {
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

    gGwPri = Rd16(v + 0);
    gGwSec = Rd16(v + 4);
    UCHAR numSlots = v[8];
    ULONG off = 9u;
    if (numSlots > 2) numSlots = 2;
    gModem.SlotCount = numSlots;

    for (UCHAR s = 0; s < numSlots; s++) {
        if (off + 6u > len) break;
        UCHAR cardState = v[off + 0];
        UCHAR upinState = v[off + 1];
        UCHAR numApps   = v[off + 5];
        UCHAR bestApp   = 0;
        off += 6u;
        gUimCand[s].HasUsim = FALSE;
        for (UCHAR a = 0; a < numApps; a++) {
            if (off + 7u > len) { off = len; break; }
            UCHAR appType  = v[off + 0];
            UCHAR appState = v[off + 1];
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
    ULONG prevReg = sim->RegState, prevRat = sim->Rat;

    if (!v || len < 5 || v[4] != len - 5) return;
    sim->RegState = v[0];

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
        BOOLEAN asciiOk = TRUE;
        sim->Mcc = Rd16(v + 0);
        sim->Mnc = Rd16(v + 2);
        if (nlen > 0 && 5u + nlen <= len) {
            ULONG copy = (nlen < sizeof(sim->Operator) - 1) ? nlen : (ULONG)(sizeof(sim->Operator) - 1);
            for (ULONG i = 0; i < copy; i++) {
                if (v[5u + i] < 0x20u || v[5u + i] > 0x7Eu) { asciiOk = FALSE; break; }
            }
            if (asciiOk) {
                RtlCopyMemory(sim->Operator, v + 5, copy);
                sim->Operator[copy] = '\0';
            }
        } else {
            asciiOk = FALSE;
        }
        if (!asciiOk) {
            const CHAR *fallback = NULL;
            if (sim->Mcc == 460u) {
                if (sim->Mnc == 1u || sim->Mnc == 6u || sim->Mnc == 9u) fallback = "China Unicom";
                else if (sim->Mnc == 0u || sim->Mnc == 2u || sim->Mnc == 4u || sim->Mnc == 7u || sim->Mnc == 8u) fallback = "China Mobile";
                else if (sim->Mnc == 3u || sim->Mnc == 5u || sim->Mnc == 11u) fallback = "China Telecom";
                else if (sim->Mnc == 15u) fallback = "China Broadnet";
            }
            if (fallback) {
                (VOID)RtlStringCchCopyA(sim->Operator, sizeof(sim->Operator), fallback);
            } else {
                (VOID)RtlStringCchPrintfA(sim->Operator, sizeof(sim->Operator), "PLMN-%u-%u", sim->Mcc, sim->Mnc);
            }
        }
    }

    if (sim->RegState != 1u) {
        gNasUsageSent[SimIdx] = FALSE;
    } else if (!gNasUsageSent[SimIdx]) {
        static const UCHAR usageTlvs[] = { 0x17u, 1u, 0u, 0u, 0x21u, 4u, 0u, 2u, 0u, 0u, 0u };
        ULONG slotIdx = (SimIdx == 0u) ? SLOT_NAS0 : SLOT_NAS1;
        if (QmiClientSend(slotIdx, QMI_NAS_SET_SELECTION_PREF, usageTlvs, sizeof(usageTlvs)) == 0) {
            gNasUsageSent[SimIdx] = TRUE;
        }
    }

    if ((sim->RegState != prevReg || sim->Rat != prevRat) && (gModem.WdsV4Up || gModem.WdsV6Up)) {
        SyncAndPublishNetConfig();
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

/* ---- WDA (0x1A) Data Format Negotiation ---- */
static VOID
WdaStepPoll(ULONG Tick)
{
    if (!BmIpaIsReady() || gWdaPhase == WDA_PHASE_DONE || !gSlots[SLOT_WDA].Online) return;

    if (gWdaInFlight) {
        if (Tick - gWdaSentTick < 300u) return;
        gWdaInFlight = FALSE;
        if (++gWdaTries >= 4u) {
            BmLog("QMI WDA: timed out after %u tries -> proceeding with default QMAP v1 (4B)", gWdaTries);
            gWdaPhase = WDA_PHASE_DONE;
            gModem.WdaReady = 1u;
            return;
        }
    }

    if (gWdaPhase == WDA_PHASE_IDLE) gWdaPhase = WDA_PHASE_GET;

    if (gWdaPhase == WDA_PHASE_GET) {
        UCHAR tlv10[11];
        tlv10[0] = 0x10u; Wr16(tlv10 + 1, 8u);
        Wr32(tlv10 + 3, 4u); /* EMBEDDED */
        Wr32(tlv10 + 7, 1u); /* iface 1 */
        if (QmiClientSend(SLOT_WDA, QMI_WDA_GET_DATA_FORMAT, tlv10, sizeof(tlv10)) == 0) {
            gWdaInFlight = TRUE;
            gWdaSentTick = Tick;
        }
    } else if (gWdaPhase == WDA_PHASE_SET) {
        /* Exact bb_wds_encode_set_format from bixi-ios AnnibaleBasebandWds.inc */
        UCHAR t[64];
        ULONG tl = 0;
        t[tl++] = 0x11u; Wr16(t + tl, 4u); tl += 2; Wr32(t + tl, 2u);    tl += 4; /* RAW_IP */
        t[tl++] = 0x12u; Wr16(t + tl, 4u); tl += 2; Wr32(t + tl, 5u);    tl += 4; /* UL QMAP v1 */
        t[tl++] = 0x13u; Wr16(t + tl, 4u); tl += 2; Wr32(t + tl, 5u);    tl += 4; /* DL QMAP v1 */
        t[tl++] = 0x15u; Wr16(t + tl, 4u); tl += 2; Wr32(t + tl, 32u);   tl += 4; /* DL max dgrams */
        t[tl++] = 0x16u; Wr16(t + tl, 4u); tl += 2; Wr32(t + tl, 2048u); tl += 4; /* DL max size */
        t[tl++] = 0x17u; Wr16(t + tl, 8u); tl += 2; Wr32(t + tl, 4u);    tl += 4; /* ep_type=4 */
                                                    Wr32(t + tl, 1u);    tl += 4; /* iface_id=1 */
        t[tl++] = 0x1Bu; Wr16(t + tl, 4u); tl += 2; Wr32(t + tl, 1u);    tl += 4; /* UL max dgrams */
        t[tl++] = 0x1Cu; Wr16(t + tl, 4u); tl += 2; Wr32(t + tl, 2048u); tl += 4; /* UL max size */
        if (QmiClientSend(SLOT_WDA, QMI_WDA_SET_DATA_FORMAT, t, (USHORT)tl) == 0) {
            gWdaInFlight = TRUE;
            gWdaSentTick = Tick;
            BmLog("QMI WDA: sent SET_DATA_FORMAT(RAW_IP, QMAP=5, dl_max=2048, ep=4:1)");
        }
    }
}

static VOID
HandleWdaRx(USHORT MsgId, const UCHAR *Tlvs, ULONG TlvLen)
{
    USHORT qErr = 0, l11 = 0, l12 = 0, l13 = 0;
    BOOLEAN ok = QmiResultOk(Tlvs, TlvLen, &qErr);
    const UCHAR *v11 = BmQmiFindTlv(Tlvs, TlvLen, 0x11u, &l11);
    const UCHAR *v12 = BmQmiFindTlv(Tlvs, TlvLen, 0x12u, &l12);
    const UCHAR *v13 = BmQmiFindTlv(Tlvs, TlvLen, 0x13u, &l13);
    ULONG llp   = (v11 && l11 >= 4u) ? Rd32(v11) : 0u;
    ULONG ulAgg = (v12 && l12 >= 4u) ? Rd32(v12) : 0u;
    ULONG dlAgg = (v13 && l13 >= 4u) ? Rd32(v13) : 0u;

    gWdaInFlight = FALSE;
    BmLog("QMI WDA: msg=0x%x ok=%u err=%u llp=%u ul_agg=%u dl_agg=%u",
          MsgId, ok ? 1u : 0u, qErr, llp, ulAgg, dlAgg);

    if (MsgId == QMI_WDA_GET_DATA_FORMAT && gWdaPhase == WDA_PHASE_GET) {
        if (ok && llp == 2u && (ulAgg == 5u || ulAgg == 9u) && (dlAgg == 5u || dlAgg == 9u)) {
            (VOID)BmIpaSetWanHdrLen((ulAgg == 9u) ? 8u : 4u, (dlAgg == 9u) ? 8u : 4u);
            gWdaPhase = WDA_PHASE_DONE;
            gModem.WdaReady = 1u;
        } else {
            gWdaPhase = WDA_PHASE_SET;
        }
    } else if (MsgId == QMI_WDA_SET_DATA_FORMAT) {
        if (ok && (ulAgg == 5u || ulAgg == 9u) && (dlAgg == 5u || dlAgg == 9u)) {
            (VOID)BmIpaSetWanHdrLen((ulAgg == 9u) ? 8u : 4u, (dlAgg == 9u) ? 8u : 4u);
        }
        gWdaPhase = WDA_PHASE_DONE;
        gModem.WdaReady = 1u;
    }
}

/* ---- WDS (0x01) Dual-Stack Data Call State Machine ---- */
static VOID
ParseWdsRuntime(ULONG WdsIdx, const UCHAR *Tlvs, ULONG TlvLen)
{
    USHORT len = 0;
    const UCHAR *v;
    BIXI_MODEM_NET_CONFIG *cfg = &gModem.NetCfg;

    if (WdsIdx == 0u) {
        v = BmQmiFindTlv(Tlvs, TlvLen, 0x1Eu, &len);
        if (v && len == 4u && Rd32(v) != 0u) {
            cfg->Ipv4Addr = Rd32(v);
            v = BmQmiFindTlv(Tlvs, TlvLen, 0x20u, &len);
            cfg->Ipv4Gw = (v && len >= 4u) ? Rd32(v) : 0u;
            v = BmQmiFindTlv(Tlvs, TlvLen, 0x21u, &len);
            cfg->Ipv4Mask = (v && len >= 4u && Rd32(v) != 0u) ? Rd32(v) : 0xFFFFFFFCu;
            v = BmQmiFindTlv(Tlvs, TlvLen, 0x15u, &len);
            cfg->Ipv4Dns1 = (v && len >= 4u) ? Rd32(v) : 0u;
            v = BmQmiFindTlv(Tlvs, TlvLen, 0x16u, &len);
            cfg->Ipv4Dns2 = (v && len >= 4u) ? Rd32(v) : 0u;
            v = BmQmiFindTlv(Tlvs, TlvLen, 0x29u, &len);
            if (v && len >= 4u && Rd32(v) >= 1280u && Rd32(v) <= 1500u) cfg->Mtu = Rd32(v);
            gModem.WdsV4Up = 1u;
            BmLog("QMI WDS[v4]: PDN UP mtu=%u mask=0x%x dns1_set=%u dns2_set=%u",
                  cfg->Mtu, cfg->Ipv4Mask, cfg->Ipv4Dns1 != 0 ? 1u : 0u, cfg->Ipv4Dns2 != 0 ? 1u : 0u);
        }
    } else {
        v = BmQmiFindTlv(Tlvs, TlvLen, 0x25u, &len);
        if (v && len == 17u && v[16] <= 128u) {
            BOOLEAN nonZero = FALSE;
            for (ULONG i = 0; i < 16u; i++) if (v[i] != 0) { nonZero = TRUE; break; }
            if (nonZero) {
                RtlCopyMemory(cfg->Ipv6Addr, v, 16u);
                cfg->Ipv6PrefixLen = v[16];
                v = BmQmiFindTlv(Tlvs, TlvLen, 0x26u, &len);
                if (v && len == 17u) {
                    RtlCopyMemory(cfg->Ipv6Gw, v, 16u);
                    cfg->Ipv6GwPrefixLen = v[16];
                }
                v = BmQmiFindTlv(Tlvs, TlvLen, 0x27u, &len);
                if (v && len == 16u) RtlCopyMemory(cfg->Ipv6Dns1, v, 16u);
                v = BmQmiFindTlv(Tlvs, TlvLen, 0x28u, &len);
                if (v && len == 16u) RtlCopyMemory(cfg->Ipv6Dns2, v, 16u);
                v = BmQmiFindTlv(Tlvs, TlvLen, 0x29u, &len);
                if (v && len >= 4u && Rd32(v) >= 1280u && Rd32(v) <= 1500u && !gModem.WdsV4Up)
                    cfg->Mtu = Rd32(v);
                gModem.WdsV6Up = 1u;
                BmLog("QMI WDS[v6]: PDN UP prefix=/%u mtu=%u", cfg->Ipv6PrefixLen, cfg->Mtu);
            }
        }
    }
    SyncAndPublishNetConfig();
}

static VOID
HandleWdsRx(ULONG SlotIdx, UCHAR Flags, USHORT MsgId, const UCHAR *Tlvs, ULONG TlvLen)
{
    ULONG w = (SlotIdx == SLOT_WDS4) ? 0u : 1u;
    WDS_SESSION *s = &gWds[w];
    USHORT qErr = 0, len = 0;

    if (Flags == 0x04u && MsgId == QMI_WDS_PKT_SRVC_STATUS_IND) {
        const UCHAR *v = BmQmiFindTlv(Tlvs, TlvLen, 0x01u, &len);
        if (v && len >= 2u) {
            UCHAR status = v[0], reconfig = v[1];
            BmLog("QMI WDS[v%u]: PKT_SRVC_STATUS_IND status=%u reconfig=%u", s->IpFamily, status, reconfig);
            if (status == 1u) { /* DISCONNECTED */
                s->PktHandle = 0;
                s->InFlight  = FALSE;
                s->Step      = WDS_STEP_START;
                s->RetryAfterTick = gLastRadioPollTick + 200u;
                if (w == 0u) {
                    gModem.WdsV4Up = 0u;
                    gModem.NetCfg.Ipv4Addr = 0u;
                } else {
                    gModem.WdsV6Up = 0u;
                    RtlZeroMemory(gModem.NetCfg.Ipv6Addr, 16u);
                }
                SyncAndPublishNetConfig();
            } else if (status == 2u && reconfig != 0u && s->Step == WDS_STEP_UP) {
                s->Step = WDS_STEP_RUNTIME;
                s->InFlight = FALSE;
            }
        }
        return;
    }

    if (Flags != 0x02u || !s->InFlight || MsgId != s->PendingMsg) return;
    s->InFlight = FALSE;

    {
        BOOLEAN ok = QmiResultOk(Tlvs, TlvLen, &qErr);
        if (MsgId == QMI_WDS_BIND_SUBSCRIPTION) {
            BmLog("QMI WDS[v%u]: BIND_SUBSCRIPTION(sim=%u) ok=%u err=%u", s->IpFamily, s->BoundSim, ok ? 1u : 0u, qErr);
            s->Step = WDS_STEP_BIND_MUX;
        } else if (MsgId == QMI_WDS_BIND_MUX_DATA_PORT) {
            BmLog("QMI WDS[v%u]: BIND_MUX_DATA_PORT(4:1, mux=1) ok=%u err=%u", s->IpFamily, ok ? 1u : 0u, qErr);
            s->Step = WDS_STEP_SET_FAM;
        } else if (MsgId == QMI_WDS_SET_CLIENT_IP_FAM_PREF) {
            BmLog("QMI WDS[v%u]: SET_CLIENT_IP_FAM_PREF ok=%u err=%u", s->IpFamily, ok ? 1u : 0u, qErr);
            s->Step = WDS_STEP_START;
        } else if (MsgId == QMI_WDS_START_NET_IF) {
            const UCHAR *hv = BmQmiFindTlv(Tlvs, TlvLen, 0x01u, &len);
            if (ok || qErr == 0x1Au) { /* 0x1A = NO_EFFECT (already connected) */
                s->PktHandle = (hv && len >= 4u) ? Rd32(hv) : 1u;
                s->Tries     = 0;
                s->Step      = WDS_STEP_RUNTIME;
                BmLog("QMI WDS[v%u]: START_NET_IF ok handle=0x%x", s->IpFamily, s->PktHandle);
            } else {
                const UCHAR *vcer = BmQmiFindTlv(Tlvs, TlvLen, 0x11u, &len);
                USHORT vt = (vcer && len == 4u) ? Rd16(vcer) : 0u;
                USHORT vr = (vcer && len == 4u) ? Rd16(vcer + 2) : 0u;
                s->Tries++;
                s->RetryAfterTick = gLastRadioPollTick + 500u; /* retry after 5s */
                BmLog("QMI WDS[v%u]: START_NET_IF err=%u vcer=%u:%u try=%u",
                      s->IpFamily, qErr, vt, vr, s->Tries);
            }
        } else if (MsgId == QMI_WDS_GET_RUNTIME_SETTINGS) {
            if (ok) {
                ParseWdsRuntime(w, Tlvs, TlvLen);
                s->Step = WDS_STEP_UP;
            } else {
                s->RetryAfterTick = gLastRadioPollTick + 200u;
            }
        }
    }
}

static VOID
WdsStepPoll(ULONG Tick)
{
    UCHAR activeSim = PickActiveDataSim();

    if (!BmIpaIsReady() || !gModem.WdaReady || activeSim > 1u) return;

    for (ULONG w = 0; w < 2u; w++) {
        ULONG slotIdx = (w == 0u) ? SLOT_WDS4 : SLOT_WDS6;
        WDS_SESSION *s = &gWds[w];

        if (!gSlots[slotIdx].Online) continue;

        /* Re-bind if active registered SIM switched */
        if (s->BoundSim != activeSim && s->Step == WDS_STEP_BIND_SUB && !s->InFlight) {
            s->BoundSim = activeSim;
            s->Tries    = 0;
        }
        if (s->InFlight) {
            if (Tick - s->SentTick < 1500u) continue; /* 15s WDS command timeout */
            BmLog("QMI WDS[v%u]: msg=0x%x timed out", s->IpFamily, s->PendingMsg);
            s->InFlight = FALSE;
            s->RetryAfterTick = Tick + 300u;
            continue;
        }
        if (Tick < s->RetryAfterTick || s->Tries >= 8u || s->Step == WDS_STEP_UP) continue;

        if (s->Step == WDS_STEP_BIND_SUB) {
            s->BoundSim = activeSim;
            if (activeSim == 0u) {
                /* Default WDS subscription is PRIMARY (SIM 0); advance directly to mux bind */
                s->Step = WDS_STEP_BIND_MUX;
            } else {
                UCHAR tlv[7];
                tlv[0] = 0x01u; Wr16(tlv + 1, 4u); Wr32(tlv + 3, 2u); /* 2 = SECONDARY */
                if (QmiClientSend(slotIdx, QMI_WDS_BIND_SUBSCRIPTION, tlv, sizeof(tlv)) == 0) {
                    s->InFlight   = TRUE;
                    s->PendingMsg = QMI_WDS_BIND_SUBSCRIPTION;
                    s->SentTick   = Tick;
                }
                continue;
            }
        }
        if (s->Step == WDS_STEP_BIND_MUX) {
            UCHAR tlvs[15];
            tlvs[0] = 0x10u; Wr16(tlvs + 1, 8u); Wr32(tlvs + 3, 4u); Wr32(tlvs + 7, 1u);
            tlvs[11] = 0x11u; Wr16(tlvs + 12, 1u); tlvs[14] = 1u; /* mux_id = 1 */
            if (QmiClientSend(slotIdx, QMI_WDS_BIND_MUX_DATA_PORT, tlvs, sizeof(tlvs)) == 0) {
                s->InFlight   = TRUE;
                s->PendingMsg = QMI_WDS_BIND_MUX_DATA_PORT;
                s->SentTick   = Tick;
            }
            continue;
        }
        if (s->Step == WDS_STEP_SET_FAM) {
            UCHAR tlv[4] = { 0x01u, 1u, 0u, s->IpFamily };
            if (QmiClientSend(slotIdx, QMI_WDS_SET_CLIENT_IP_FAM_PREF, tlv, sizeof(tlv)) == 0) {
                s->InFlight   = TRUE;
                s->PendingMsg = QMI_WDS_SET_CLIENT_IP_FAM_PREF;
                s->SentTick   = Tick;
            }
            continue;
        }
        if (s->Step == WDS_STEP_START) {
            UCHAR tlv[4] = { 0x19u, 1u, 0u, s->IpFamily };
            if (QmiClientSend(slotIdx, QMI_WDS_START_NET_IF, tlv, sizeof(tlv)) == 0) {
                s->InFlight   = TRUE;
                s->PendingMsg = QMI_WDS_START_NET_IF;
                s->SentTick   = Tick;
                BmLog("QMI WDS[v%u]: sent START_NET_IF (sim=%u mux=1)", s->IpFamily, s->BoundSim);
            }
            continue;
        }
        if (s->Step == WDS_STEP_RUNTIME) {
            UCHAR tlv[7];
            tlv[0] = 0x10u; Wr16(tlv + 1, 4u); Wr32(tlv + 3, 0x00032310u);
            if (QmiClientSend(slotIdx, QMI_WDS_GET_RUNTIME_SETTINGS, tlv, sizeof(tlv)) == 0) {
                s->InFlight   = TRUE;
                s->PendingMsg = QMI_WDS_GET_RUNTIME_SETTINGS;
                s->SentTick   = Tick;
            }
            continue;
        }
    }
}

/* ---- QRTR Dispatch & Polling ---- */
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
                } else {
                    MaybeSendDmsOnline();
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
    } else if (idx == SLOT_WDA && flags == 0x02u) {
        HandleWdaRx(msgId, tlvs, tlvLen);
    } else if (idx == SLOT_WDS4 || idx == SLOT_WDS6) {
        HandleWdsRx(idx, flags, msgId, tlvs, tlvLen);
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
    gModem.DmsMode    = 0xFFu;
    gModem.WdaReady   = 0u;
    gModem.WdsV4Up    = 0u;
    gModem.WdsV6Up    = 0u;
    RtlZeroMemory(&gModem.NetCfg, sizeof(gModem.NetCfg));
    gModem.NetCfg.Mtu = 1500u;

    gModem.Sim[0].Rsrp = -140;
    gModem.Sim[1].Rsrp = -140;
    gUimRegSent        = FALSE;
    gNasUsageSent[0]   = FALSE;
    gNasUsageSent[1]   = FALSE;
    gLastLogTick       = 0;
    gLastRadioPollTick = 0;
    gGwPri             = 0xFFFFu;
    gGwSec             = 0xFFFFu;
    gLastUimSnap       = 0xFFFFFFFFu;
    gLastDmsSnap       = 0xFFFFFFFFu;
    gLastDmsModeSeen   = 0xFFu;
    gDmsHoldLogged     = FALSE;
    RtlZeroMemory(gUimCand, sizeof(gUimCand));

    gWdaPhase    = WDA_PHASE_IDLE;
    gWdaInFlight = FALSE;
    gWdaSentTick = 0;
    gWdaTries    = 0;

    RtlZeroMemory(gWds, sizeof(gWds));
    gWds[0].IpFamily = 4u;
    gWds[0].BoundSim = 0xFFu;
    gWds[1].IpFamily = 6u;
    gWds[1].BoundSim = 0xFFu;

    for (ULONG i = 0; i < SLOT_COUNT; i++) {
        gSlots[i].Online       = FALSE;
        gSlots[i].BindInFlight = FALSE;
        gSlots[i].LastBindErr  = 0xFFFFu;
        if (i == SLOT_NAS0 || i == SLOT_NAS1) gSlots[i].Bound = FALSE;
        gSlots[i].LocalPort = BmQrtrOpenPort(QmiClientRx, QmiClientSvcCb, (PVOID)(ULONG_PTR)i);
        if (gSlots[i].LocalPort) {
            (VOID)BmQrtrLookup(gSlots[i].LocalPort, gSlots[i].ServiceId, 0u);
        }
    }
}

VOID
BmQmiClientsPoll(ULONG Tick)
{
    BOOLEAN settled = (gModem.DmsMode == 0u) && (gModem.WdsV4Up != 0u || gModem.WdsV6Up != 0u);
    ULONG cadence   = settled ? 200u : 20u; /* 200 ms fast bootstrap, 2 s steady state */

    if (Tick != 0u && (Tick - gLastRadioPollTick) < cadence) return;
    gLastRadioPollTick = Tick;

    for (ULONG i = 0; i < SLOT_COUNT; i++) {
        if (!gSlots[i].Online) {
            ULONG n = 0, p = 0;
            if (BmQrtrFindServer(gSlots[i].ServiceId, &n, &p)) {
                QmiClientSvcCb((PVOID)(ULONG_PTR)i, TRUE, gSlots[i].ServiceId, 1, 0, n, p);
            }
        }
    }

    if (gSlots[SLOT_DMS].Online && gModem.DmsMode != 0u) {
        if (gModem.DmsMode == 0xFFu) {
            (VOID)QmiClientSend(SLOT_DMS, QMI_DMS_GET_OPERATING_MODE, NULL, 0);
        } else {
            MaybeSendDmsOnline();
            (VOID)QmiClientSend(SLOT_DMS, QMI_DMS_GET_OPERATING_MODE, NULL, 0);
        }
    }

    WdaStepPoll(Tick);
    WdsStepPoll(Tick);

    /* Periodic UIM + NAS poll every ~2s */
    if (Tick == 0u || (Tick % 200u) == 0u) {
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
    }

    if (Tick - gLastLogTick >= 600u) {
        gLastLogTick = Tick;
        BmLog("RADIO: dms=%u ipa=%u/%d wda=%u wds=(v4=%u v6=%u) pkts=(tx=%ld rx=%ld) "
              "rmtfs=(r=%u w=%u) tftp=%u "
              "sim0=(card=%u app=%u reg=%u rat=%u rsrp=%d bars=%u plmn=%u-%u op=%hs) "
              "sim1=(card=%u app=%u reg=%u rat=%u rsrp=%d bars=%u plmn=%u-%u op=%hs)",
              gModem.DmsMode, gModem.IpaStage, gModem.IpaReady, gModem.WdaReady,
              gModem.WdsV4Up, gModem.WdsV6Up, gModem.TxPkts, gModem.RxPkts,
              gModem.RmtfsReads, gModem.RmtfsWrites, gModem.TftpReqs,
              gModem.Sim[0].CardState, gModem.Sim[0].AppState, gModem.Sim[0].RegState, gModem.Sim[0].Rat,
              gModem.Sim[0].Rsrp, gModem.Sim[0].Bars, gModem.Sim[0].Mcc, gModem.Sim[0].Mnc, gModem.Sim[0].Operator,
              gModem.Sim[1].CardState, gModem.Sim[1].AppState, gModem.Sim[1].RegState, gModem.Sim[1].Rat,
              gModem.Sim[1].Rsrp, gModem.Sim[1].Bars, gModem.Sim[1].Mcc, gModem.Sim[1].Mnc, gModem.Sim[1].Operator);
        BmPublishStatus();
    }
}
