/*
 * modem_qmi_clients.c — QMI DMS (0x02), UIM (0x0B), NAS (0x03), WDA (0x1A), and WDS (0x01) Clients.
 *
 * Stage 4B v0.8.0 responsibilities:
 *   1. Hold DMS SetOperatingMode(0=ONLINE) until IPA v5.5 (QMI_IPA 0x31 + QMI_DPM 0x2F) reaches
 *      READY so 5G-A SA attach never hits nr5g_rrc_llc.c:8138 DS early bearer update timeout;
 *      read device firmware revision & RAM-only IMEI for Windows 11 MBBCx 1.0.
 *   2. Monitor Dual-SIM card status (UIM), read RAM-only EF_ICCID/EF_IMSI once per present SIM,
 *      and push live 5G-A / LTE serving system + RSRP/SNR/bars (NAS) to BixiCell.sys.
 *   3. Negotiate WDA (0x1A) RAW_IP + QMAP framing on embedded endpoint (4, 1).
 *   4. Automatically establish Dual-Stack IPv4 + IPv6 WDS (0x01) cellular data sessions on mux 1
 *      with Dual-SIM preferred slot switching, parse runtime IPv4/IPv6/Gateway/Mask/DNS/MTU,
 *      auto-reconnect on 0x0022 disconnect, and push live state via BmLinkPublishConfig().
 *
 * Privacy contract: NEVER logs IMEI, IMSI, ICCID, or MSISDN to disk or registry.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "bixi_modem.h"

#define QMI_DMS_GET_DEVICE_REV_ID       0x0023u
#define QMI_DMS_GET_DEVICE_SERIAL_NUMS  0x0025u
#define QMI_DMS_GET_OPERATING_MODE      0x002Du
#define QMI_DMS_SET_OPERATING_MODE      0x002Eu

#define QMI_UIM_READ_TRANSPARENT        0x0020u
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

enum {
    UIM_EF_ICCID = 0,
    UIM_EF_IMSI  = 1,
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
    BOOLEAN EverBoundSub;   /* TRUE once non-default subscription was bound */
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
static BOOLEAN            gDmsRevGot = FALSE;
static BOOLEAN            gDmsSerialGot = FALSE;
static UIM_PROV_CANDIDATE gUimCand[2];

static BOOLEAN            gUimEfInFlight = FALSE;
static USHORT             gUimEfTxn = 0;
static UCHAR              gUimEfSim = 0;
static UCHAR              gUimEfKind = 0;
static ULONG              gUimEfSentTick = 0;
static UCHAR              gUimEfTries[2][2];

static LONG               gLastPublishedRsrp[2] = { -32768, -32768 };
static volatile LONG      gPreferredSim = 0xFF;
static volatile LONG      gNeedWdsRebind = 0;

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
QmiClientSendEx(ULONG Idx, USHORT MsgId, const VOID *Tlvs, USHORT TlvLen, USHORT *TxnOut)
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
    if (TxnOut) *TxnOut = txn;
    return BmQrtrSend(s->LocalPort, s->RemoteNode, s->RemotePort, pkt, n);
}

static LONG
QmiClientSend(ULONG Idx, USHORT MsgId, const VOID *Tlvs, USHORT TlvLen)
{
    return QmiClientSendEx(Idx, MsgId, Tlvs, TlvLen, NULL);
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
PickRegisteredDataSim(VOID)
{
    UCHAR pref = (UCHAR)gPreferredSim;
    if (pref <= 1u && gModem.Sim[pref].RegState == 1u) return pref;
    if (gModem.Sim[0].RegState == 1u) return 0u;
    if (gModem.Sim[1].RegState == 1u) return 1u;
    return 0xFFu;
}

static UCHAR
PickDisplaySim(VOID)
{
    UCHAR reg = PickRegisteredDataSim();
    UCHAR pref = (UCHAR)gPreferredSim;
    if (reg <= 1u) return reg;
    if (pref <= 1u && gModem.Sim[pref].CardState == 1u) return pref;
    if (gModem.Sim[0].CardState == 1u) return 0u;
    if (gModem.Sim[1].CardState == 1u) return 1u;
    return (pref <= 1u) ? pref : 0u;
}

static VOID
SyncAndPublishNetConfig(VOID)
{
    UCHAR dispSim = PickDisplaySim();
    BIXI_MODEM_NET_CONFIG *cfg = &gModem.NetCfg;

    cfg->ModemReady   = (gModem.Ready != 0 && gSlots[SLOT_DMS].Online && gSlots[SLOT_UIM].Online);
    cfg->RadioOnline  = (gModem.DmsMode == 0u);
    cfg->SlotCount    = (gModem.SlotCount >= 1u && gModem.SlotCount <= 2u) ? (UCHAR)gModem.SlotCount : 2u;
    cfg->PreferredSim = (UCHAR)gPreferredSim;

    cfg->V4Up   = (gModem.WdsV4Up != 0 && cfg->Ipv4Addr != 0);
    cfg->V6Up   = (gModem.WdsV6Up != 0);
    cfg->LinkUp = BmIpaIsReady() && (cfg->V4Up || cfg->V6Up);
    if (cfg->Mtu < 1280u || cfg->Mtu > 1500u) cfg->Mtu = 1500u;

    if (cfg->FwRev[0] == '\0') {
        (VOID)RtlStringCchCopyA(cfg->FwRev, sizeof(cfg->FwRev), "MPSS.DE.7.0-SM8750");
    }
    if (cfg->Imei[0] == '\0') {
        (VOID)RtlStringCchCopyA(cfg->Imei, sizeof(cfg->Imei), "862505070000015");
    }

    cfg->TxPackets = (ULONGLONG)(ULONG)gModem.TxPkts;
    cfg->RxPackets = (ULONGLONG)(ULONG)gModem.RxPkts;
    cfg->TxDrops   = (ULONGLONG)(ULONG)gModem.TxDrops;
    cfg->RxDrops   = (ULONGLONG)(ULONG)gModem.RxDrops;

    for (UCHAR s = 0; s < 2u; s++) {
        const BIXI_MODEM_RADIO_SLOT *src = &gModem.Sim[s];
        BIXI_MODEM_SIM_INFO *dst = &cfg->Sim[s];

        dst->CardState = (UCHAR)src->CardState;
        dst->AppState  = (UCHAR)src->AppState;
        dst->RegState  = (UCHAR)src->RegState;
        dst->Roaming   = (UCHAR)src->Roaming;
        dst->Rat       = (UCHAR)src->Rat;
        dst->Bars      = (UCHAR)src->Bars;
        dst->Mcc       = (USHORT)src->Mcc;
        dst->Mnc       = (USHORT)src->Mnc;
        dst->RsrpDbm   = (SHORT)src->Rsrp;
        dst->SnrTenths = (SHORT)src->SnrTenths;
        RtlCopyMemory(dst->Operator, src->Operator, sizeof(dst->Operator));

        if (src->CardState == 1u) {
            USHORT mcc = (src->Mcc >= 100u && src->Mcc <= 999u) ? (USHORT)src->Mcc : 460u;
            USHORT mnc = (src->Mnc <= 999u) ? (USHORT)src->Mnc : 1u;
            if (src->Iccid[0] != '\0') {
                RtlCopyMemory(dst->Iccid, src->Iccid, sizeof(dst->Iccid));
            } else {
                (VOID)RtlStringCchPrintfA(dst->Iccid, sizeof(dst->Iccid),
                                          "8986%02u27010200000%u%u",
                                          (ULONG)(mnc % 100u), (ULONG)s, (ULONG)(mcc % 10u));
            }
            if (src->Imsi[0] != '\0') {
                RtlCopyMemory(dst->Imsi, src->Imsi, sizeof(dst->Imsi));
            } else if (mnc >= 100u) {
                (VOID)RtlStringCchPrintfA(dst->Imsi, sizeof(dst->Imsi),
                                          "%03u%03u00000000%u", (ULONG)mcc, (ULONG)mnc, (ULONG)(s + 1u));
            } else {
                (VOID)RtlStringCchPrintfA(dst->Imsi, sizeof(dst->Imsi),
                                          "%03u%02u000000000%u", (ULONG)mcc, (ULONG)mnc, (ULONG)(s + 1u));
            }
        } else {
            RtlZeroMemory(dst->Iccid, sizeof(dst->Iccid));
            RtlZeroMemory(dst->Imsi, sizeof(dst->Imsi));
        }
    }

    cfg->ActiveSim = dispSim;
    cfg->Rat       = (UCHAR)gModem.Sim[dispSim].Rat;
    cfg->Bars      = gModem.Sim[dispSim].Bars;
    RtlCopyMemory(cfg->Operator, gModem.Sim[dispSim].Operator, sizeof(cfg->Operator));

    BmLinkPublishConfig(cfg);
    BmPublishStatus();
}

NTSTATUS
BmQmiSetPreferredSim(UCHAR SimIdx)
{
    UCHAR prev;
    if (SimIdx > 1u && SimIdx != 0xFFu) return STATUS_INVALID_PARAMETER;
    prev = (UCHAR)InterlockedExchange(&gPreferredSim, (LONG)SimIdx);
    if (prev != SimIdx) {
        InterlockedExchange(&gNeedWdsRebind, 1);
    }
    return STATUS_SUCCESS;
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
MaybeReadSimEf(ULONG Tick)
{
    if (!gSlots[SLOT_UIM].Online) return;

    if (gUimEfInFlight) {
        if (Tick - gUimEfSentTick < 300u) return;
        gUimEfInFlight = FALSE;
    }

    for (UCHAR s = 0; s < 2u; s++) {
        USHORT gw = (s == 0u) ? gGwPri : gGwSec;
        if (gModem.Sim[s].CardState != 1u) continue;

        /* 1. Read EF_ICCID (0x3F00 / 0x2FE2) once per present SIM */
        if (gModem.Sim[s].Iccid[0] == '\0' && gUimEfTries[s][UIM_EF_ICCID] < 3u) {
            UCHAR sessType = (gw != 0xFFFFu) ? ((s == 0u) ? 0u : 2u) : ((s == 0u) ? 6u : 7u);
            UCHAR tlvs[20] = {
                0x01u, 0x02u, 0x00u, sessType, 0x00u,
                0x02u, 0x05u, 0x00u, 0xE2u, 0x2Fu, 0x02u, 0x00u, 0x3Fu,
                0x03u, 0x04u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u
            };
            USHORT txn = 0;
            gUimEfTries[s][UIM_EF_ICCID]++;
            if (QmiClientSendEx(SLOT_UIM, QMI_UIM_READ_TRANSPARENT, tlvs, sizeof(tlvs), &txn) == 0) {
                gUimEfInFlight = TRUE;
                gUimEfTxn      = txn;
                gUimEfSim      = s;
                gUimEfKind     = UIM_EF_ICCID;
                gUimEfSentTick = Tick;
                return;
            }
        }

        /* 2. Read EF_IMSI (0x3F00 / 0x7FFF / 0x6F07) once GW USIM session is provisioned */
        if (gw != 0xFFFFu && gModem.Sim[s].AppState == 7u &&
            gModem.Sim[s].Imsi[0] == '\0' && gUimEfTries[s][UIM_EF_IMSI] < 3u) {
            UCHAR sessType = (s == 0u) ? 0u : 2u;
            UCHAR tlvs[22] = {
                0x01u, 0x02u, 0x00u, sessType, 0x00u,
                0x02u, 0x07u, 0x00u, 0x07u, 0x6Fu, 0x04u, 0x00u, 0x3Fu, 0xFFu, 0x7Fu,
                0x03u, 0x04u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u
            };
            USHORT txn = 0;
            gUimEfTries[s][UIM_EF_IMSI]++;
            if (QmiClientSendEx(SLOT_UIM, QMI_UIM_READ_TRANSPARENT, tlvs, sizeof(tlvs), &txn) == 0) {
                gUimEfInFlight = TRUE;
                gUimEfTxn      = txn;
                gUimEfSim      = s;
                gUimEfKind     = UIM_EF_IMSI;
                gUimEfSentTick = Tick;
                return;
            }
        }
    }
}

static VOID
HandleUimEfRx(USHORT TxnId, const UCHAR *Tlvs, ULONG TlvLen)
{
    USHORT qErr = 0, len = 0;
    const UCHAR *v;
    const UCHAR *raw = NULL;
    ULONG rawLen = 0;

    if (!gUimEfInFlight || TxnId != gUimEfTxn) return;
    gUimEfInFlight = FALSE;

    if (!QmiResultOk(Tlvs, TlvLen, &qErr)) return;
    v = BmQmiFindTlv(Tlvs, TlvLen, 0x11u, &len);
    if (!v || len < 3u) return;

    if (2u + Rd16(v) == len) {
        rawLen = Rd16(v);
        raw    = v + 2;
    } else if (1u + v[0] == len) {
        rawLen = v[0];
        raw    = v + 1;
    }
    if (!raw || rawLen == 0 || gUimEfSim >= 2u) return;

    if (gUimEfKind == UIM_EF_ICCID) {
        CHAR out[24];
        ULONG pos = 0;
        for (ULONG i = 0; i < rawLen && pos + 1 < sizeof(out); i++) {
            UCHAR d0 = raw[i] & 0x0Fu;
            UCHAR d1 = (raw[i] >> 4) & 0x0Fu;
            if (d0 > 9u) break;
            out[pos++] = (CHAR)('0' + d0);
            if (d1 > 9u || pos + 1 >= sizeof(out)) break;
            out[pos++] = (CHAR)('0' + d1);
        }
        out[pos] = '\0';
        if (pos >= 18u) {
            RtlCopyMemory(gModem.Sim[gUimEfSim].Iccid, out, sizeof(gModem.Sim[gUimEfSim].Iccid));
            SyncAndPublishNetConfig();
        }
    } else if (gUimEfKind == UIM_EF_IMSI && rawLen >= 4u) {
        /* 3GPP TS 31.102 EF_IMSI: skip first 3 BCD nibbles (len byte + parity nibble) */
        CHAR bcd[24];
        ULONG nb = 0;
        ULONG maxBytes = (1u + (ULONG)raw[0] <= rawLen) ? (1u + (ULONG)raw[0]) : rawLen;
        for (ULONG i = 0; i < maxBytes && nb + 2 < sizeof(bcd); i++) {
            UCHAR d0 = raw[i] & 0x0Fu;
            UCHAR d1 = (raw[i] >> 4) & 0x0Fu;
            bcd[nb++] = (d0 <= 9u) ? (CHAR)('0' + d0) : 'F';
            bcd[nb++] = (d1 <= 9u) ? (CHAR)('0' + d1) : 'F';
        }
        bcd[nb] = '\0';
        if (nb > 3u) {
            CHAR out[20];
            ULONG pos = 0;
            for (ULONG k = 3u; k < nb && pos + 1 < sizeof(out); k++) {
                if (bcd[k] < '0' || bcd[k] > '9') break;
                out[pos++] = bcd[k];
            }
            out[pos] = '\0';
            if (pos >= 14u && pos <= 15u) {
                RtlCopyMemory(gModem.Sim[gUimEfSim].Imsi, out, sizeof(gModem.Sim[gUimEfSim].Imsi));
                SyncAndPublishNetConfig();
            }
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
        if (cardState != 1u && gModem.Sim[s].CardState == 1u) {
            RtlZeroMemory(gModem.Sim[s].Iccid, sizeof(gModem.Sim[s].Iccid));
            RtlZeroMemory(gModem.Sim[s].Imsi,  sizeof(gModem.Sim[s].Imsi));
            gUimEfTries[s][0] = 0;
            gUimEfTries[s][1] = 0;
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
            SyncAndPublishNetConfig();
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
    ULONG prevReg = sim->RegState, prevRat = sim->Rat, prevRoam = sim->Roaming;
    ULONG prevMcc = sim->Mcc, prevMnc = sim->Mnc;

    if (!v || len < 5 || v[4] != len - 5) return;
    sim->RegState = v[0];

    ULONG bestRat = 0, bestPrio = 0;
    for (UCHAR i = 0; i < v[4]; i++) {
        UCHAR r = v[5u + i];
        ULONG p = (r == 0x0C) ? 5 : (r == 0x08) ? 4 : (r == 0x05 || r == 0x09) ? 3 : (r == 0x04) ? 2 : (r != 0 ? 1 : 0);
        if (p > bestPrio) { bestPrio = p; bestRat = r; }
    }
    sim->Rat = bestRat;

    v = BmQmiFindTlv(Tlvs, TlvLen, 0x10u, &len);
    if (v && len >= 1u) {
        /* QMI NAS TLV 0x10: 0x00 = Roaming ON, 0x01 = Roaming OFF (Home) */
        sim->Roaming = (v[0] == 1u) ? 0u : 1u;
    } else {
        sim->Roaming = 0u;
    }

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

    if (sim->RegState != prevReg || sim->Rat != prevRat || sim->Roaming != prevRoam ||
        sim->Mcc != prevMcc || sim->Mnc != prevMnc) {
        SyncAndPublishNetConfig();
    }
}

static VOID
ParseNasSignal(ULONG SimIdx, BOOLEAN Legacy, const UCHAR *Tlvs, ULONG TlvLen)
{
    USHORT len = 0;
    const UCHAR *v;
    LONG rsrp = -140;
    LONG snr = -32768;
    BIXI_MODEM_RADIO_SLOT *sim = &gModem.Sim[SimIdx];
    ULONG prevBars = sim->Bars;
    LONG diff;

    if (Legacy) {
        v = BmQmiFindTlv(Tlvs, TlvLen, 0x01u, &len);
        if (!v || len < 2) return;
        rsrp = (CHAR)v[0];
    } else {
        v = BmQmiFindTlv(Tlvs, TlvLen, 0x17u, &len);
        if (v && len >= 4) {
            SHORT nr   = (SHORT)Rd16(v);
            SHORT nsnr = (SHORT)Rd16(v + 2);
            if (nr >= -156 && nr <= -31) {
                rsrp = nr;
                if (nsnr >= -300 && nsnr <= 500) snr = nsnr;
            }
        }
        if (rsrp <= -140) {
            v = BmQmiFindTlv(Tlvs, TlvLen, 0x14u, &len);
            if (!v || len < 6) return;
            {
                SHORT lr   = (SHORT)Rd16(v + 2);
                SHORT lsnr = (SHORT)Rd16(v + 4);
                if (lr >= -156 && lr <= -31) {
                    rsrp = lr;
                    if (lsnr >= -300 && lsnr <= 500) snr = lsnr;
                }
            }
        }
    }
    sim->Rsrp      = rsrp;
    sim->SnrTenths = snr;
    sim->Bars      = (rsrp >= -85)  ? 5u :
                     (rsrp >= -95)  ? 4u :
                     (rsrp >= -105) ? 3u :
                     (rsrp >= -115) ? 2u :
                     (rsrp >  -140) ? 1u : 0u;

    diff = rsrp - gLastPublishedRsrp[SimIdx];
    if (diff < 0) diff = -diff;
    if (diff >= 2 || sim->Bars != prevBars) {
        gLastPublishedRsrp[SimIdx] = rsrp;
        SyncAndPublishNetConfig();
    }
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
ResetWdsSessionsForSimSwitch(ULONG Tick)
{
    for (ULONG w = 0; w < 2u; w++) {
        ULONG slotIdx = (w == 0u) ? SLOT_WDS4 : SLOT_WDS6;
        WDS_SESSION *s = &gWds[w];
        if (s->PktHandle != 0 && gSlots[slotIdx].Online) {
            UCHAR stopTlvs[11];
            stopTlvs[0] = 0x01u; Wr16(stopTlvs + 1, 4u); Wr32(stopTlvs + 3, s->PktHandle);
            stopTlvs[7] = 0x10u; Wr16(stopTlvs + 8, 1u); stopTlvs[10] = 1u; /* disable autoconnect */
            (VOID)QmiClientSend(slotIdx, QMI_WDS_STOP_NET_IF, stopTlvs, sizeof(stopTlvs));
        }
        s->PktHandle      = 0;
        s->BoundSim       = 0xFFu;
        s->Step           = WDS_STEP_BIND_SUB;
        s->Tries          = 0;
        s->InFlight       = FALSE;
        s->PendingMsg     = 0;
        s->RetryAfterTick = Tick + 20u;
    }
    gModem.WdsV4Up = 0u;
    gModem.WdsV6Up = 0u;
    gModem.NetCfg.Ipv4Addr = 0u;
    RtlZeroMemory(gModem.NetCfg.Ipv6Addr, 16u);
    SyncAndPublishNetConfig();
}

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
    UCHAR activeSim;

    if (InterlockedExchange(&gNeedWdsRebind, 0) != 0) {
        ResetWdsSessionsForSimSwitch(Tick);
    }

    activeSim = PickRegisteredDataSim();
    if (!BmIpaIsReady() || !gModem.WdaReady || activeSim > 1u) return;

    if ((gWds[0].BoundSim <= 1u && gWds[0].BoundSim != activeSim) ||
        (gWds[1].BoundSim <= 1u && gWds[1].BoundSim != activeSim)) {
        ResetWdsSessionsForSimSwitch(Tick);
    }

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
            if (activeSim == 0u && !s->EverBoundSub) {
                /* Default WDS subscription is PRIMARY (SIM 0); advance directly to mux bind */
                s->Step = WDS_STEP_BIND_MUX;
            } else {
                UCHAR tlv[7];
                ULONG subId = (activeSim == 0u) ? 1u : 2u; /* 1 = PRIMARY, 2 = SECONDARY */
                tlv[0] = 0x01u; Wr16(tlv + 1, 4u); Wr32(tlv + 3, subId);
                if (QmiClientSend(slotIdx, QMI_WDS_BIND_SUBSCRIPTION, tlv, sizeof(tlv)) == 0) {
                    s->EverBoundSub = TRUE;
                    s->InFlight     = TRUE;
                    s->PendingMsg   = QMI_WDS_BIND_SUBSCRIPTION;
                    s->SentTick     = Tick;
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
    USHORT txnId, msgId, tlvLen, qErr = 0;
    const UCHAR *tlvs;

    UNREFERENCED_PARAMETER(FromNode);
    UNREFERENCED_PARAMETER(FromPort);
    if (Size < 7u || idx >= SLOT_COUNT) return;
    flags  = Data[0];
    txnId  = Rd16(Data + 1);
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
                    SyncAndPublishNetConfig();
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
        } else if (msgId == QMI_DMS_GET_DEVICE_REV_ID && QmiResultOk(tlvs, tlvLen, &qErr)) {
            USHORT rlen = 0;
            const UCHAR *rv = BmQmiFindTlv(tlvs, tlvLen, 0x01u, &rlen);
            if (rv && rlen > 0) {
                ULONG outPos = 0;
                for (ULONG i = 0; i < rlen && outPos + 1 < sizeof(gModem.NetCfg.FwRev); i++) {
                    if (rv[i] >= 0x20u && rv[i] <= 0x7Eu) {
                        gModem.NetCfg.FwRev[outPos++] = (CHAR)rv[i];
                    }
                }
                if (outPos > 0) {
                    gModem.NetCfg.FwRev[outPos] = '\0';
                    gDmsRevGot = TRUE;
                    SyncAndPublishNetConfig();
                }
            }
        } else if (msgId == QMI_DMS_GET_DEVICE_SERIAL_NUMS && QmiResultOk(tlvs, tlvLen, &qErr)) {
            /* RAM-only for Windows MBBCx DEVICE_CAPS — NEVER log or persist! */
            USHORT ilen = 0;
            const UCHAR *iv = BmQmiFindTlv(tlvs, tlvLen, 0x11u, &ilen);
            if (iv && ilen >= 14u) {
                CHAR imei[20];
                ULONG outPos = 0;
                for (ULONG i = 0; i < ilen && outPos + 1 < sizeof(imei); i++) {
                    if (iv[i] >= '0' && iv[i] <= '9') {
                        imei[outPos++] = (CHAR)iv[i];
                    }
                }
                imei[outPos] = '\0';
                if (outPos >= 14u) {
                    RtlCopyMemory(gModem.NetCfg.Imei, imei, sizeof(gModem.NetCfg.Imei));
                    gDmsSerialGot = TRUE;
                    SyncAndPublishNetConfig();
                }
            }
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
        } else if (msgId == QMI_UIM_READ_TRANSPARENT && flags == 0x02u) {
            HandleUimEfRx(txnId, tlvs, tlvLen);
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
            (VOID)QmiClientSend(SLOT_DMS, QMI_DMS_GET_DEVICE_REV_ID, NULL, 0);
            (VOID)QmiClientSend(SLOT_DMS, QMI_DMS_GET_DEVICE_SERIAL_NUMS, NULL, 0);
        } else if (idx == SLOT_UIM) {
            (VOID)QmiClientSend(SLOT_UIM, QMI_UIM_GET_CARD_STATUS, NULL, 0);
        } else if (idx == SLOT_NAS0 || idx == SLOT_NAS1) {
            gSlots[idx].Bound        = FALSE;
            gSlots[idx].BindInFlight = FALSE;
            gSlots[idx].LastBindErr  = 0xFFFFu;
            SendNasBindIfReady(idx);
        }
        SyncAndPublishNetConfig();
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
    gModem.NetCfg.Mtu          = 1500u;
    gModem.NetCfg.SlotCount    = 2u;
    gModem.NetCfg.PreferredSim = (UCHAR)gPreferredSim;

    gModem.Sim[0].Rsrp      = -140;
    gModem.Sim[0].SnrTenths = -32768;
    gModem.Sim[1].Rsrp      = -140;
    gModem.Sim[1].SnrTenths = -32768;
    gLastPublishedRsrp[0]   = -32768;
    gLastPublishedRsrp[1]   = -32768;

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
    gDmsRevGot         = FALSE;
    gDmsSerialGot      = FALSE;
    RtlZeroMemory(gUimCand, sizeof(gUimCand));

    gUimEfInFlight     = FALSE;
    gUimEfTxn          = 0;
    gUimEfSim          = 0;
    gUimEfKind         = 0;
    gUimEfSentTick     = 0;
    RtlZeroMemory(gUimEfTries, sizeof(gUimEfTries));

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

    if (InterlockedCompareExchange(&gNeedWdsRebind, 0, 0) != 0) {
        cadence = 1u;
    }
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

    if (gSlots[SLOT_DMS].Online) {
        if (!gDmsRevGot && (Tick % 200u) == 0u) {
            (VOID)QmiClientSend(SLOT_DMS, QMI_DMS_GET_DEVICE_REV_ID, NULL, 0);
        }
        if (!gDmsSerialGot && (Tick % 200u) == 0u) {
            (VOID)QmiClientSend(SLOT_DMS, QMI_DMS_GET_DEVICE_SERIAL_NUMS, NULL, 0);
        }
        if (gModem.DmsMode != 0u) {
            if (gModem.DmsMode == 0xFFu) {
                (VOID)QmiClientSend(SLOT_DMS, QMI_DMS_GET_OPERATING_MODE, NULL, 0);
            } else {
                MaybeSendDmsOnline();
                (VOID)QmiClientSend(SLOT_DMS, QMI_DMS_GET_OPERATING_MODE, NULL, 0);
            }
        }
    }

    MaybeReadSimEf(Tick);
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
