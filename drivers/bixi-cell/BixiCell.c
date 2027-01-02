/*
 * BixiCell.c — Xiaomi MIX Flip 2 (bixi / SM8750-AB) Snapdragon X80 5G Mobile Broadband Driver
 *
 * Native Windows 11 ARM64 MBBCx 1.0 + NetAdapterCx 2.0 + MBIM 1.0 / MBIMEx 2.0 5G WWAN driver
 * (IfType = 243, NdisMediumWirelessWan, pure Raw-IP "ppip" datapath) paired with BixiModem.sys
 * (SM8750 MPSS + IPA v5.5 / GSI v5.5 + QMI DMS/UIM/NAS/WDA/WDS Dual-Stack) via \Callback\BixiModemLink.
 *
 * Features:
 *   - Native Windows 11 "手机网络" (Cellular) UX in Taskbar, Quick Settings, and Settings -> Network & Internet -> Cellular.
 *   - Real-time 0..5 5G SA / 4G LTE signal strength bars via MBIMEx 2.0 MBIM_SIGNAL_STATE_INFO_V2 (RSRP + SNR).
 *   - Localized carrier display ("中国联通", "中国移动", "中国电信", "中国广电", or PLMN name) + 5G / LTE data class badge.
 *   - Dual-SIM slot status & active SIM switching (UUID_MS_BASIC_CONNECT_EXT: SYS_CAPS, DEVICE_CAPS_V2,
 *     SLOT_INFO_STATUS, DEVICE_SLOT_MAPPINGS, VERSION).
 *   - Pure Raw-IPv4 / Raw-IPv6 TX/RX datapath preserving NetAdapterCx ppip fragment headroom + TCP SYN MSS clamping.
 *   - Privacy-safe telemetry: subscriber/device PII (IMEI/IMSI/ICCID) is served only in RAM to MBBCx and never logged.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#include <ntddk.h>
#include <wdf.h>
#include <ntstrsafe.h>
#include <netadaptercx.h>
#include <net/virtualaddress.h>
#include <mbbcx.h>
#include "bixi_modem_link.h"

#define BCELL_MTU_DEFAULT      1400u
#define BCELL_MTU_MAX          1500u
#define BCELL_FRAME_MAX        1536u
#define BCELL_RX_SLOTS         128u
#define BCELL_CMD_SLOTS        32u
#define BCELL_RESP_SLOTS       64u
#define BCELL_MBIM_CMD_MAX     4096u
#define BCELL_MBIM_RESP_MAX    1024u
#define BCELL_MAX_SESSIONS     4u
#define BCELL_POOL_TAG         'lCxB'

/* ---- MBIM 1.0 + MBIMEx 2.0 Wire Constants ---- */
#define MBIM_OPEN_MSG                       0x00000001u
#define MBIM_CLOSE_MSG                      0x00000002u
#define MBIM_COMMAND_MSG                    0x00000003u
#define MBIM_HOST_ERROR_MSG                 0x00000004u

#define MBIM_OPEN_DONE                      0x80000001u
#define MBIM_CLOSE_DONE                     0x80000002u
#define MBIM_COMMAND_DONE                   0x80000003u
#define MBIM_FUNCTION_ERROR_MSG             0x80000004u
#define MBIM_INDICATE_STATUS_MSG            0x80000007u

#define MBIM_STATUS_SUCCESS                 0u
#define MBIM_STATUS_FAILURE                 2u
#define MBIM_STATUS_SIM_NOT_INSERTED        3u
#define MBIM_STATUS_BAD_SIM                 4u
#define MBIM_STATUS_NOT_REGISTERED          7u
#define MBIM_STATUS_NO_DEVICE_SUPPORT       9u
#define MBIM_STATUS_PACKET_SERVICE_DETACHED 12u
#define MBIM_STATUS_NOT_INITIALIZED         14u
#define MBIM_STATUS_CONTEXT_NOT_ACTIVATED   16u
#define MBIM_STATUS_RADIO_POWER_OFF         20u
#define MBIM_STATUS_INVALID_PARAMETERS      21u

/* UUID_BASIC_CONNECT CIDs */
#define MBIM_CID_DEVICE_CAPS                        1u
#define MBIM_CID_SUBSCRIBER_READY_STATUS            2u
#define MBIM_CID_RADIO_STATE                        3u
#define MBIM_CID_PIN                                4u
#define MBIM_CID_PIN_LIST                           5u
#define MBIM_CID_HOME_PROVIDER                      6u
#define MBIM_CID_PREFERRED_PROVIDERS                7u
#define MBIM_CID_VISIBLE_PROVIDERS                  8u
#define MBIM_CID_REGISTER_STATE                     9u
#define MBIM_CID_PACKET_SERVICE                     10u
#define MBIM_CID_SIGNAL_STATE                       11u
#define MBIM_CID_CONNECT                            12u
#define MBIM_CID_PROVISIONED_CONTEXTS               13u
#define MBIM_CID_IP_CONFIGURATION                   15u
#define MBIM_CID_DEVICE_SERVICES                    16u
#define MBIM_CID_DEVICE_SERVICE_SUBSCRIBE_LIST      19u
#define MBIM_CID_PACKET_STATISTICS                  20u
#define MBIM_CID_NETWORK_IDLE_HINT                  21u
#define MBIM_CID_EMERGENCY_MODE                     22u
#define MBIM_CID_IP_PACKET_FILTERS                  23u

/* UUID_MS_BASIC_CONNECT_EXT CIDs */
#define MBIM_CID_MS_SYS_CAPS                        5u
#define MBIM_CID_MS_DEVICE_CAPS_V2                  6u
#define MBIM_CID_MS_DEVICE_SLOT_MAPPINGS            7u
#define MBIM_CID_MS_SLOT_INFO_STATUS                8u
#define MBIM_CID_MS_VERSION                         15u

/* MBIM Data Classes */
#define MBIM_DATA_CLASS_NONE                        0x00u
#define MBIM_DATA_CLASS_GPRS                        0x01u
#define MBIM_DATA_CLASS_EDGE                        0x02u
#define MBIM_DATA_CLASS_UMTS                        0x04u
#define MBIM_DATA_CLASS_HSDPA                       0x08u
#define MBIM_DATA_CLASS_HSUPA                       0x10u
#define MBIM_DATA_CLASS_LTE                         0x20u
#define MBIM_DATA_CLASS_5G_NSA                      0x40u
#define MBIM_DATA_CLASS_5G_SA                       0x80u

/* RFC 4122 Wire UUIDs */
static const UCHAR gUuidBasicConnect[16] = {
    0xA2, 0x89, 0xCC, 0x33, 0xBC, 0xBB, 0x8B, 0x4F,
    0xB6, 0xB0, 0x13, 0x3E, 0xC2, 0xAA, 0xE6, 0xDF
};
static const UCHAR gUuidMsBasicConnectExt[16] = {
    0x3D, 0x01, 0xDC, 0xC5, 0xFE, 0xF5, 0x4D, 0x05,
    0x0D, 0x3A, 0xBE, 0xF7, 0x05, 0x8E, 0x9A, 0xAF
};
static const UCHAR gUuidMsFirmwareId[16] = {
    0xE9, 0xF7, 0xDE, 0xA2, 0xFE, 0xAF, 0x40, 0x09,
    0x93, 0xCE, 0x90, 0xA3, 0x69, 0x41, 0x03, 0xB6
};
static const UCHAR gUuidMsHostShutdown[16] = {
    0x88, 0x3B, 0x7C, 0x26, 0x98, 0x5F, 0x43, 0xFA,
    0x98, 0x04, 0x27, 0xD7, 0xFB, 0x80, 0x95, 0x9C
};
static const UCHAR gUuidSms[16] = {
    0x53, 0x3F, 0xBE, 0xEB, 0x14, 0xFE, 0x44, 0x67,
    0x9F, 0x90, 0x33, 0xA2, 0x23, 0xE5, 0x6C, 0x3F
};
static const UCHAR gBixiFirmwareGuid[16] = {
    0x42, 0x49, 0x58, 0x49, 0x58, 0x38, 0x30, 0x35,
    0x47, 0x53, 0x4D, 0x38, 0x37, 0x35, 0x30, 0x01
};
static const UCHAR gUuidContextInternet[16] = {
    0x7E, 0x5E, 0x2A, 0x7E, 0x4E, 0x6F, 0x72, 0x72,
    0x73, 0x6B, 0x65, 0x6E, 0x7E, 0x5E, 0x2A, 0x7E
};

static const UCHAR gDefaultGwLinkLocal[16] = {
    0xFE, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x42, 0x49, 0xFF, 0xFE, 0x58, 0x49, 0x5E
};
static const UCHAR gFallbackDns6A[16] = {
    0x24, 0x00, 0x32, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01
};
static const UCHAR gFallbackDns6B[16] = {
    0x24, 0x0C, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x66, 0x66
};

typedef struct _BCELL_RX_SLOT {
    ULONG Bytes;
    UCHAR Data[BCELL_FRAME_MAX];
} BCELL_RX_SLOT;

typedef struct _BCELL_MBIM_CMD {
    ULONG Len;
    UCHAR Data[BCELL_MBIM_CMD_MAX];
} BCELL_MBIM_CMD;

typedef struct _BCELL_MBIM_RESP {
    ULONG Len;
    UCHAR Data[BCELL_MBIM_RESP_MAX];
} BCELL_MBIM_RESP;

typedef struct _MBIM_ARENA {
    UCHAR *Buf;
    ULONG  Cap;
    ULONG  End;
} MBIM_ARENA;

typedef struct _BCELL_DEVICE {
    WDFDEVICE                 Device;
    NETADAPTER                PrimaryAdapter;
    WDFSPINLOCK               CfgLock;
    WDFSPINLOCK               MbimLock;
    WDFSPINLOCK               RxLock;
    WDFSPINLOCK               TxLock;

    /* \Callback\BixiModemLink client */
    PCALLBACK_OBJECT          CbObj;
    PVOID                     CbReg;
    BIXI_MODEM_LINK_PROVIDER *Provider;
    BIXI_MODEM_LINK_CLIENT    Client;
    BIXI_MODEM_NET_CONFIG     Cfg;
    volatile LONG             CfgDirty;

    /* Dedicated PASSIVE_LEVEL MBIM control & indication thread */
    PKTHREAD                  WorkerThread;
    KEVENT                    WorkerEvent;
    volatile LONG             Stopping;
    volatile LONG             InD0;

    /* MBIM command / priority response / indication rings & fragment reassembly */
    BCELL_MBIM_CMD           *CmdRing;
    ULONG                     CmdHead;
    ULONG                     CmdTail;
    BCELL_MBIM_RESP          *RespRing; /* OPEN_DONE / CLOSE_DONE / COMMAND_DONE (priority) */
    ULONG                     RespHead;
    ULONG                     RespTail;
    BCELL_MBIM_RESP          *IndRing;  /* INDICATE_STATUS_MSG (unsolicited) */
    ULONG                     IndHead;
    ULONG                     IndTail;
    BOOLEAN                   RespInFlight;
    ULONG                     ReasmLen;
    ULONG                     ReasmExpectedFrags;
    ULONG                     ReasmNextFrag;
    UCHAR                    *ReasmBuf;

    /* MBIM protocol state */
    BOOLEAN                   MbimOpen;
    BOOLEAN                   Ex2;
    USHORT                    ExVerBcd;
    BOOLEAN                   NotifyReady;
    BOOLEAN                   SwRadioOn;
    BOOLEAN                   PsDetached;
    ULONG                     MaxFragmentSize;
    UCHAR                     SelectedSlot;
    ULONG                     IdleHint;

    /* Subscribe list filter (parsed from MBIM_CID_DEVICE_SERVICE_SUBSCRIBE_LIST) */
    ULONG                     SubListCount;
    BOOLEAN                   SubBasicAll;
    ULONG                     SubBasicMask;
    BOOLEAN                   SubExtAll;
    ULONG                     SubExtMask;

    /* Signal reporting parameters */
    ULONG                     SignalInterval;
    ULONG                     RssiThreshold;
    ULONG                     ErrorThreshold;
    ULONG                     RsrpThreshold;
    ULONG                     SnrThreshold;

    /* Provisioned APN & active session state */
    WCHAR                     CustomApn[64];
    BOOLEAN                   SessionActive[BCELL_MAX_SESSIONS];
    ULONG                     SessionIpType[BCELL_MAX_SESSIONS];
    UCHAR                     SessionCtxType[BCELL_MAX_SESSIONS][16];

    /* Subscribe list cache */
    ULONG                     SubListLen;
    UCHAR                     SubListBuf[512];

    /* Last pushed unsolicited indication state */
    ULONG                     IndSlotState[2];
    UCHAR                     IndActiveSlot;
    ULONG                     IndReadyState;
    CHAR                      IndIccid[24];
    CHAR                      IndImsi[20];
    ULONG                     IndRegState;
    ULONG                     IndRegDataClass;
    USHORT                    IndMcc;
    USHORT                    IndMnc;
    ULONG                     IndPktState;
    ULONG                     IndPktDataClass;
    ULONG                     IndSigSysType;
    SHORT                     IndRsrpDbm;
    UCHAR                     IndBars;
    ULONG                     IndIpv4Addr;
    UCHAR                     IndIpv6Addr[16];

    /* Primary session (SessionId = 0) Raw-IP datapath queues */
    NETPACKETQUEUE            TxQueue;
    BOOLEAN                   TxNotify;
    BOOLEAN                   TxRoom;

    NETPACKETQUEUE            RxQueue;
    LONG                      RxNotify;
    ULONG                     RxHead;
    ULONG                     RxTail;
    BCELL_RX_SLOT            *RxRing;

    /* Non-PII MBIM & datapath statistics */
    volatile LONG             CmdCount;
    volatile LONG             CmdDoneCount;
    volatile LONG             IndCount;
    volatile LONG             RecvCallbacks;
    volatile LONG             RespDrops;
    volatile LONG             ConnectCmds;
    volatile LONG             IpCfgCmds;
    WCHAR                     LastCids[240];

    volatile LONG             TxPkts;
    volatile LONG             RxPkts;
    volatile LONG             TxDrops;
    volatile LONG             RxDrops;
    volatile LONG             TxWaits;
    volatile LONGLONG         TxBytes;
    volatile LONGLONG         RxBytes;
} BCELL_DEVICE;

typedef struct _BCELL_ADAPTER_CTX {
    BCELL_DEVICE *Dev;
    ULONG         SessionId;
} BCELL_ADAPTER_CTX;

typedef struct _BCELL_QUEUE_CTX {
    BCELL_DEVICE *Dev;
    ULONG         SessionId;
    NET_EXTENSION VaExt;
} BCELL_QUEUE_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(BCELL_DEVICE,      CellGetDevice)
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(BCELL_ADAPTER_CTX, CellGetAdapter)
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(BCELL_QUEUE_CTX,   CellGetQueue)

DRIVER_INITIALIZE                               DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD                       CellDeviceAdd;
EVT_WDF_OBJECT_CONTEXT_CLEANUP                  CellDeviceCleanup;
EVT_WDF_DEVICE_PREPARE_HARDWARE                 CellPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE                 CellReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY                         CellD0Entry;
EVT_WDF_DEVICE_D0_EXIT                          CellD0Exit;
EVT_MBB_DEVICE_SEND_MBIM_FRAGMENT               CellSendMbimFragment;
EVT_MBB_DEVICE_RECEIVE_MBIM_FRAGMENT            CellReceiveMbimFragment;
EVT_MBB_DEVICE_SEND_DEVICE_SERVICE_SESSION_DATA CellSendDeviceServiceSessionData;
EVT_MBB_DEVICE_CREATE_ADAPTER                   CellCreateAdapter;
EVT_NET_ADAPTER_CREATE_TXQUEUE                  CellCreateTxQueue;
EVT_NET_ADAPTER_CREATE_RXQUEUE                  CellCreateRxQueue;
EVT_PACKET_QUEUE_ADVANCE                        CellTxAdvance;
EVT_PACKET_QUEUE_ADVANCE                        CellRxAdvance;
EVT_PACKET_QUEUE_CANCEL                         CellTxCancel;
EVT_PACKET_QUEUE_CANCEL                         CellRxCancel;
EVT_PACKET_QUEUE_SET_NOTIFICATION_ENABLED       CellTxSetNotification;
EVT_PACKET_QUEUE_SET_NOTIFICATION_ENABLED       CellRxSetNotification;
EVT_WDF_OBJECT_CONTEXT_DESTROY                  CellTxDestroy;
EVT_WDF_OBJECT_CONTEXT_DESTROY                  CellRxDestroy;

/* ---- Endian & Checksum Helpers ---- */
static __inline USHORT Rd16(const UCHAR *P)
{
    return (USHORT)((USHORT)P[0] | ((USHORT)P[1] << 8));
}

static __inline ULONG Rd32(const UCHAR *P)
{
    return (ULONG)P[0] | ((ULONG)P[1] << 8) | ((ULONG)P[2] << 16) | ((ULONG)P[3] << 24);
}

static __inline VOID Wr16(UCHAR *P, USHORT V)
{
    P[0] = (UCHAR)(V & 0xFFu);
    P[1] = (UCHAR)(V >> 8);
}

static __inline VOID Wr32(UCHAR *P, ULONG V)
{
    P[0] = (UCHAR)(V & 0xFFu);
    P[1] = (UCHAR)((V >> 8) & 0xFFu);
    P[2] = (UCHAR)((V >> 16) & 0xFFu);
    P[3] = (UCHAR)(V >> 24);
}

static __inline VOID Wr64(UCHAR *P, ULONGLONG V)
{
    Wr32(P, (ULONG)(V & 0xFFFFFFFFULL));
    Wr32(P + 4, (ULONG)(V >> 32));
}

static __inline USHORT GetBe16(const UCHAR *P)
{
    return (USHORT)(((USHORT)P[0] << 8) | P[1]);
}

static __inline VOID PutBe16(UCHAR *P, USHORT V)
{
    P[0] = (UCHAR)(V >> 8);
    P[1] = (UCHAR)(V & 0xFFu);
}

static __inline VOID PutBe32(UCHAR *P, ULONG V)
{
    P[0] = (UCHAR)(V >> 24);
    P[1] = (UCHAR)((V >> 16) & 0xFFu);
    P[2] = (UCHAR)((V >> 8) & 0xFFu);
    P[3] = (UCHAR)(V & 0xFFu);
}

static BOOLEAN
IsIpv6Zero(const UCHAR *A)
{
    UCHAR acc = 0;
    for (ULONG i = 0; i < 16u; i++) acc |= A[i];
    return (acc == 0u);
}

static ULONG
CsumAddBytes(ULONG Sum, const UCHAR *Buf, ULONG Len)
{
    ULONG i = 0;
    while (i + 1u < Len) {
        Sum += ((ULONG)Buf[i] << 8) | (ULONG)Buf[i + 1u];
        i += 2u;
    }
    if (i < Len) {
        Sum += ((ULONG)Buf[i] << 8);
    }
    return Sum;
}

static USHORT
CsumFinish(ULONG Sum)
{
    while (Sum >> 16) {
        Sum = (Sum & 0xFFFFu) + (Sum >> 16);
    }
    return (USHORT)(~Sum & 0xFFFFu);
}

/* ---- PASSIVE_LEVEL Non-PII Registry Telemetry ---- */
static VOID
RegDword(PCWSTR Name, ULONG Val)
{
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) return;
    (VOID)RtlWriteRegistryValue(RTL_REGISTRY_SERVICES, L"BixiCell\\Parameters",
                                Name, REG_DWORD, &Val, sizeof(Val));
}

static VOID
RegStr(PCWSTR Name, PCWSTR Val)
{
    SIZE_T cch = 0;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL || !Val) return;
    if (NT_SUCCESS(RtlStringCchLengthW(Val, 256, &cch))) {
        (VOID)RtlWriteRegistryValue(RTL_REGISTRY_SERVICES, L"BixiCell\\Parameters",
                                    Name, REG_SZ, (PVOID)Val, (ULONG)((cch + 1) * sizeof(WCHAR)));
    }
}

/* ---- Defensive TCP SYN MSS Clamping ---- */
static BOOLEAN
CellClampTcpSynOptions(UCHAR *Tcp, ULONG TcpLen, USHORT MaxMss)
{
    ULONG doff, off;
    if (TcpLen < 24u || (Tcp[13] & 0x02u) == 0u) return FALSE;
    doff = (ULONG)(Tcp[12] >> 4) * 4u;
    if (doff < 24u || doff > TcpLen) return FALSE;

    off = 20u;
    while (off < doff) {
        UCHAR kind = Tcp[off];
        UCHAR olen;
        if (kind == 0u) break;
        if (kind == 1u) { off++; continue; }
        if (off + 1u >= doff) break;
        olen = Tcp[off + 1u];
        if (olen < 2u || off + olen > doff) break;
        if (kind == 2u && olen == 4u) {
            USHORT oldMss = GetBe16(Tcp + off + 2u);
            if (oldMss > MaxMss) {
                PutBe16(Tcp + off + 2u, MaxMss);
                return TRUE;
            }
            return FALSE;
        }
        off += olen;
    }
    return FALSE;
}

static VOID
CellClampTcpMssIp4(UCHAR *Ip4, ULONG IpLen, ULONG Mtu)
{
    ULONG effMtu = (Mtu >= 1280u && Mtu <= BCELL_MTU_MAX) ? Mtu : BCELL_MTU_DEFAULT;
    ULONG ihl, totLen, tcpLen;
    UCHAR *tcp;
    if (IpLen < 44u || (Ip4[0] >> 4) != 4u || Ip4[9] != 6u) return;
    if ((GetBe16(Ip4 + 6) & 0x1FFFu) != 0u) return;
    ihl = (ULONG)(Ip4[0] & 0x0Fu) * 4u;
    if (ihl < 20u || ihl + 24u > IpLen) return;
    totLen = GetBe16(Ip4 + 2);
    if (totLen < ihl + 24u || totLen > IpLen) totLen = IpLen;
    tcp = Ip4 + ihl;
    tcpLen = totLen - ihl;
    if (CellClampTcpSynOptions(tcp, tcpLen, (USHORT)(effMtu - 40u))) {
        UCHAR ph[4];
        ULONG sum;
        PutBe16(tcp + 16, 0u);
        ph[0] = 0u; ph[1] = 6u; PutBe16(ph + 2, (USHORT)tcpLen);
        sum = CsumAddBytes(0, Ip4 + 12, 8u);
        sum = CsumAddBytes(sum, ph, 4u);
        sum = CsumAddBytes(sum, tcp, tcpLen);
        PutBe16(tcp + 16, CsumFinish(sum));
    }
}

static VOID
CellClampTcpMssIp6(UCHAR *Ip6, ULONG IpLen, ULONG Mtu)
{
    ULONG effMtu = (Mtu >= 1280u && Mtu <= BCELL_MTU_MAX) ? Mtu : BCELL_MTU_DEFAULT;
    ULONG payLen;
    UCHAR *tcp;
    if (IpLen < 64u || (Ip6[0] >> 4) != 6u || Ip6[6] != 6u) return;
    payLen = GetBe16(Ip6 + 4);
    if (payLen < 24u || 40u + payLen > IpLen) payLen = IpLen - 40u;
    tcp = Ip6 + 40u;
    if (CellClampTcpSynOptions(tcp, payLen, (USHORT)(effMtu - 60u))) {
        UCHAR ph[8];
        ULONG sum;
        PutBe16(tcp + 16, 0u);
        PutBe32(ph + 0, payLen);
        ph[4] = 0u; ph[5] = 0u; ph[6] = 0u; ph[7] = 6u;
        sum = CsumAddBytes(0, Ip6 + 8, 32u);
        sum = CsumAddBytes(sum, ph, 8u);
        sum = CsumAddBytes(sum, tcp, payLen);
        PutBe16(tcp + 16, CsumFinish(sum));
    }
}

/* ---- MBIM Arena & Carrier String Helpers ---- */
static VOID
MbimArenaInit(MBIM_ARENA *Ar, UCHAR *Buf, ULONG Cap, ULONG FixedSize)
{
    RtlZeroMemory(Buf, Cap);
    Ar->Buf = Buf;
    Ar->Cap = Cap;
    Ar->End = (FixedSize + 3u) & ~3u;
}

static VOID
MbimPutUtf16Max(MBIM_ARENA *Ar, ULONG PairOff, PCWSTR Str, ULONG MaxChars)
{
    ULONG chars = 0;
    ULONG bytes;

    if (!Str || !Str[0]) {
        Wr32(Ar->Buf + PairOff, 0u);
        Wr32(Ar->Buf + PairOff + 4u, 0u);
        return;
    }
    while (Str[chars] != L'\0' && chars < MaxChars) chars++;
    bytes = chars * sizeof(WCHAR);
    Ar->End = (Ar->End + 3u) & ~3u;
    if (bytes == 0 || Ar->End + bytes > Ar->Cap) {
        Wr32(Ar->Buf + PairOff, 0u);
        Wr32(Ar->Buf + PairOff + 4u, 0u);
        return;
    }
    Wr32(Ar->Buf + PairOff, Ar->End);
    Wr32(Ar->Buf + PairOff + 4u, bytes);
    for (ULONG i = 0; i < chars; i++) {
        Wr16(Ar->Buf + Ar->End + i * 2u, (USHORT)Str[i]);
    }
    Ar->End = (Ar->End + bytes + 3u) & ~3u;
}

static VOID
MbimPutAsciiMax(MBIM_ARENA *Ar, ULONG PairOff, const CHAR *Str, ULONG MaxChars)
{
    WCHAR wbuf[64];
    ULONG n = 0;
    ULONG lim = (MaxChars < RTL_NUMBER_OF(wbuf) - 1u) ? MaxChars : (RTL_NUMBER_OF(wbuf) - 1u);

    if (Str) {
        while (Str[n] != '\0' && n < lim) {
            wbuf[n] = (WCHAR)(UCHAR)Str[n];
            n++;
        }
    }
    wbuf[n] = L'\0';
    MbimPutUtf16Max(Ar, PairOff, wbuf, MaxChars);
}

static UCHAR
CellActiveSlot(const BCELL_DEVICE *Dev, const BIXI_MODEM_NET_CONFIG *Cfg)
{
    if (Dev->SelectedSlot <= 1u) return Dev->SelectedSlot;
    if (Cfg->PreferredSim <= 1u) return Cfg->PreferredSim;
    if (Cfg->ActiveSim <= 1u) return Cfg->ActiveSim;
    return 0u;
}

static VOID
CellFormatProviderStrings(const BIXI_MODEM_SIM_INFO *Sim, WCHAR *IdOut, SIZE_T IdCch, WCHAR *NameOut, SIZE_T NameCch)
{
    USHORT mcc = Sim->Mcc;
    USHORT mnc = Sim->Mnc;

    IdOut[0]   = L'\0';
    NameOut[0] = L'\0';
    if (mcc < 100u || mcc > 999u) {
        if (Sim->CardState == 1u) {
            mcc = 460u;
            mnc = 1u;
        } else {
            return;
        }
    }

    if (mnc >= 100u) {
        (VOID)RtlStringCchPrintfW(IdOut, IdCch, L"%03u%03u", (ULONG)mcc, (ULONG)(mnc % 1000u));
    } else {
        (VOID)RtlStringCchPrintfW(IdOut, IdCch, L"%03u%02u", (ULONG)mcc, (ULONG)mnc);
    }

    if (mcc == 460u) {
        if (mnc == 1u || mnc == 6u || mnc == 9u || mnc == 10u) {
            (VOID)RtlStringCchCopyW(NameOut, NameCch, L"\x4E2D\x56FD\x8054\x901A"); /* 中国联通 */
            return;
        }
        if (mnc == 0u || mnc == 2u || mnc == 4u || mnc == 7u || mnc == 8u || mnc == 13u) {
            (VOID)RtlStringCchCopyW(NameOut, NameCch, L"\x4E2D\x56FD\x79FB\x52A8"); /* 中国移动 */
            return;
        }
        if (mnc == 3u || mnc == 5u || mnc == 11u || mnc == 12u) {
            (VOID)RtlStringCchCopyW(NameOut, NameCch, L"\x4E2D\x56FD\x7535\x4FE1"); /* 中国电信 */
            return;
        }
        if (mnc == 15u) {
            (VOID)RtlStringCchCopyW(NameOut, NameCch, L"\x4E2D\x56FD\x5E7F\x7535"); /* 中国广电 */
            return;
        }
    }

    if (Sim->Operator[0] != '\0') {
        ULONG i = 0;
        while (Sim->Operator[i] != '\0' && i + 1u < NameCch && i < 20u) {
            NameOut[i] = (WCHAR)(UCHAR)Sim->Operator[i];
            i++;
        }
        NameOut[i] = L'\0';
        return;
    }
    (VOID)RtlStringCchPrintfW(NameOut, NameCch, L"PLMN %03u-%02u", (ULONG)mcc, (ULONG)mnc);
}

static PCWSTR
CellDefaultApn(const BCELL_DEVICE *Dev, const BIXI_MODEM_SIM_INFO *Sim)
{
    if (Dev->CustomApn[0] != L'\0') return Dev->CustomApn;
    if (Sim->Mcc == 460u) {
        if (Sim->Mnc == 1u || Sim->Mnc == 6u || Sim->Mnc == 9u || Sim->Mnc == 10u) return L"3gnet";
        if (Sim->Mnc == 0u || Sim->Mnc == 2u || Sim->Mnc == 4u || Sim->Mnc == 7u || Sim->Mnc == 8u) return L"cmnet";
        if (Sim->Mnc == 3u || Sim->Mnc == 5u || Sim->Mnc == 11u) return L"ctnet";
        if (Sim->Mnc == 15u) return L"cbnet";
    }
    return L"internet";
}

/* ---- Derived MBIM States ---- */
static ULONG
CellSlotState(const BIXI_MODEM_NET_CONFIG *Cfg, UCHAR SlotIdx)
{
    const BIXI_MODEM_SIM_INFO *sim;
    if (SlotIdx >= 2u || !Cfg->ModemReady) return 0u; /* UICCSlotStateUnknown */
    sim = &Cfg->Sim[SlotIdx];
    if (sim->CardState == 0u) return 3u; /* UICCSlotStateEmpty */
    if (sim->CardState == 2u) return 6u; /* UICCSlotStateError */
    if (sim->AppState == 7u || sim->RegState == 1u) return 5u; /* UICCSlotStateActive */
    return 4u; /* UICCSlotStateNotReady */
}

static ULONG
CellReadyState(const BCELL_DEVICE *Dev, const BIXI_MODEM_NET_CONFIG *Cfg, UCHAR SlotIdx)
{
    const BIXI_MODEM_SIM_INFO *sim;
    if (!Dev || !Dev->SwRadioOn || !Cfg->ModemReady || SlotIdx >= 2u) return 0u; /* NotInitialized */
    sim = &Cfg->Sim[SlotIdx];
    if (sim->CardState == 0u) return 2u; /* SimNotInserted */
    if (sim->CardState == 2u) return 3u; /* BadSim */
    if (sim->AppState == 7u || sim->RegState == 1u) return 1u; /* Initialized */
    return 0u;
}

static ULONG
CellDataClassForRat(UCHAR Rat, BOOLEAN Ex2)
{
    if (Rat == 12u) return Ex2 ? MBIM_DATA_CLASS_5G_SA : MBIM_DATA_CLASS_LTE;
    if (Rat == 8u)  return MBIM_DATA_CLASS_LTE;
    if (Rat == 5u || Rat == 9u) return (MBIM_DATA_CLASS_HSDPA | MBIM_DATA_CLASS_HSUPA);
    if (Rat == 4u)  return MBIM_DATA_CLASS_EDGE;
    return Ex2 ? MBIM_DATA_CLASS_5G_SA : MBIM_DATA_CLASS_LTE;
}

static ULONG
CellRegState(const BCELL_DEVICE *Dev, const BIXI_MODEM_NET_CONFIG *Cfg, UCHAR SlotIdx, ULONG *AvailDataClassOut)
{
    const BIXI_MODEM_SIM_INFO *sim = &Cfg->Sim[SlotIdx];
    ULONG reg = 1u; /* MBIMRegisterStateDeregistered */

    if (AvailDataClassOut) *AvailDataClassOut = MBIM_DATA_CLASS_NONE;
    if (!Dev->SwRadioOn || !Cfg->ModemReady || sim->CardState != 1u) return 1u;

    if (sim->RegState == 1u) {
        reg = sim->Roaming ? 4u : 3u; /* Roaming (4) or Home (3) */
        if (AvailDataClassOut) *AvailDataClassOut = CellDataClassForRat(sim->Rat, Dev->Ex2);
    } else if (sim->RegState == 3u) {
        reg = 6u; /* Denied */
    } else {
        reg = 2u; /* Searching */
    }
    return reg;
}

static ULONG
CellPacketServiceState(const BCELL_DEVICE *Dev, const BIXI_MODEM_NET_CONFIG *Cfg, UCHAR SlotIdx, ULONG *CurDataClassOut)
{
    const BIXI_MODEM_SIM_INFO *sim = &Cfg->Sim[SlotIdx];
    if (CurDataClassOut) *CurDataClassOut = MBIM_DATA_CLASS_NONE;
    if (!Dev->SwRadioOn || Dev->PsDetached || !Cfg->ModemReady || sim->CardState != 1u || sim->RegState != 1u) {
        return 4u; /* MBIMPacketServiceStateDetached */
    }
    if (!Cfg->LinkUp) {
        return 1u; /* MBIMPacketServiceStateAttaching (wait until WDS IPv4/IPv6 runtime settings are ready) */
    }
    if (CurDataClassOut) *CurDataClassOut = CellDataClassForRat(sim->Rat, Dev->Ex2);
    return 2u; /* MBIMPacketServiceStateAttached */
}

/* ---- MBIM Payload Builders ---- */
static ULONG
BuildDeviceCaps(const BCELL_DEVICE *Dev, const BIXI_MODEM_NET_CONFIG *Cfg, BOOLEAN IsV2, UCHAR *Out, ULONG Cap)
{
    MBIM_ARENA ar;
    ULONG fixed = IsV2 ? 68u : 64u;
    ULONG dataClasses = 0x3Fu | (Dev->Ex2 ? (MBIM_DATA_CLASS_5G_NSA | MBIM_DATA_CLASS_5G_SA) : 0u);
    const CHAR *imei = (Cfg->Imei[0] != '\0') ? Cfg->Imei : "862505070000015";
    const CHAR *fw   = (Cfg->FwRev[0] != '\0') ? Cfg->FwRev : "MPSS.DE.7.0-SM8750";

    MbimArenaInit(&ar, Out, Cap, fixed);
    Wr32(Out + 0,  1u);          /* MBIMDeviceTypeEmbedded */
    Wr32(Out + 4,  1u);          /* MBIMCellularClassGsm */
    Wr32(Out + 8,  1u);          /* MBIMVoiceClassNoVoice */
    Wr32(Out + 12, 2u);          /* MBIMSimClassSimRemovable */
    Wr32(Out + 16, dataClasses);
    Wr32(Out + 20, 0u);          /* MBIMSmsCapsNone */
    Wr32(Out + 24, 1u);          /* MBIMCtrlCapsRegManual */
    Wr32(Out + 28, BCELL_MAX_SESSIONS);
    Wr32(Out + 32, 0u);
    Wr32(Out + 36, 0u);
    MbimPutAsciiMax(&ar, 40u, imei, 15u);
    MbimPutAsciiMax(&ar, 48u, fw,   30u);
    MbimPutUtf16Max(&ar, 56u, L"Snapdragon X80 5G", 30u);
    if (IsV2) {
        Wr32(Out + 64, 0u);      /* ExecutorIndex = 0 */
    }
    return ar.End;
}

static ULONG
BuildSubscriberReady(const BCELL_DEVICE *Dev, const BIXI_MODEM_NET_CONFIG *Cfg, UCHAR *Out, ULONG Cap)
{
    MBIM_ARENA ar;
    UCHAR slot = CellActiveSlot(Dev, Cfg);
    ULONG ready = CellReadyState(Dev, Cfg, slot);
    const BIXI_MODEM_SIM_INFO *sim = &Cfg->Sim[slot];

    MbimArenaInit(&ar, Out, Cap, 28u);
    Wr32(Out + 0, ready);
    if (ready == 1u) {
        MbimPutAsciiMax(&ar, 4u,  sim->Imsi,  15u);
        MbimPutAsciiMax(&ar, 12u, sim->Iccid, 20u);
    } else if (sim->CardState == 1u && sim->Iccid[0] != '\0') {
        MbimPutAsciiMax(&ar, 12u, sim->Iccid, 20u);
    }
    Wr32(Out + 20, 0u); /* ReadyInfo = None */
    Wr32(Out + 24, 0u); /* ElementCount = 0 */
    return ar.End;
}

static ULONG
BuildRadioState(const BCELL_DEVICE *Dev, UCHAR *Out)
{
    Wr32(Out + 0, 1u); /* HwRadioState = On */
    Wr32(Out + 4, Dev->SwRadioOn ? 1u : 0u);
    return 8u;
}

static ULONG
BuildPinInfo(UCHAR *Out)
{
    Wr32(Out + 0, 0u);          /* MBIMPinTypeNone */
    Wr32(Out + 4, 0u);          /* MBIMPinStateUnlocked */
    Wr32(Out + 8, 0xFFFFFFFFu); /* RemainingAttempts */
    return 12u;
}

static ULONG
BuildPinList(UCHAR *Out)
{
    RtlZeroMemory(Out, 160u);
    for (ULONG i = 0; i < 10u; i++) {
        UCHAR *d = Out + i * 16u;
        if (i < 2u) {
            Wr32(d + 0,  2u); /* MBIMPinModeDisabled */
            Wr32(d + 4,  1u); /* MBIMPinFormatNumeric */
            Wr32(d + 8,  4u);
            Wr32(d + 12, 8u);
        } else {
            Wr32(d + 0,  0u); /* MBIMPinModeNotSupported */
            Wr32(d + 4,  0u); /* MBIMPinFormatUnknown */
            Wr32(d + 8,  0xFFFFFFFFu);
            Wr32(d + 12, 0xFFFFFFFFu);
        }
    }
    return 160u;
}

static ULONG
BuildSingleProvider(const BIXI_MODEM_SIM_INFO *Sim, UCHAR *Out, ULONG Cap)
{
    MBIM_ARENA ar;
    WCHAR pid[16], pname[32];
    ULONG pstate = (Sim->RegState == 1u) ? 0x13u : 0x03u; /* HOME | VISIBLE [| REGISTERED] */

    CellFormatProviderStrings(Sim, pid, RTL_NUMBER_OF(pid), pname, RTL_NUMBER_OF(pname));
    MbimArenaInit(&ar, Out, Cap, 32u);
    MbimPutUtf16Max(&ar, 0u,  pid,   6u);
    Wr32(Out + 8, pstate);
    MbimPutUtf16Max(&ar, 12u, pname, 20u);
    Wr32(Out + 20, 1u);          /* MBIMCellularClassGsm */
    Wr32(Out + 24, 0xFFFFFFFFu);
    Wr32(Out + 28, 0xFFFFFFFFu);
    return ar.End;
}

static ULONG
BuildProviderList(const BIXI_MODEM_SIM_INFO *Sim, UCHAR *Out, ULONG Cap)
{
    if (Sim->CardState != 1u || (Sim->Mcc < 100u && Sim->RegState != 1u)) {
        Wr32(Out, 0u);
        return 4u;
    }
    {
        ULONG elemLen = BuildSingleProvider(Sim, Out + 12u, Cap - 12u);
        Wr32(Out + 0, 1u);
        Wr32(Out + 4, 12u);
        Wr32(Out + 8, elemLen);
        return 12u + elemLen;
    }
}

static ULONG
BuildRegisterState(const BCELL_DEVICE *Dev, const BIXI_MODEM_NET_CONFIG *Cfg, UCHAR *Out, ULONG Cap)
{
    MBIM_ARENA ar;
    UCHAR slot = CellActiveSlot(Dev, Cfg);
    const BIXI_MODEM_SIM_INFO *sim = &Cfg->Sim[slot];
    ULONG availDc = 0;
    ULONG reg = CellRegState(Dev, Cfg, slot, &availDc);
    ULONG fixed = Dev->Ex2 ? 52u : 48u;
    WCHAR pid[16], pname[32];

    MbimArenaInit(&ar, Out, Cap, fixed);
    Wr32(Out + 0,  0u);  /* NwError */
    Wr32(Out + 4,  reg);
    Wr32(Out + 8,  1u);  /* MBIMRegisterModeAutomatic */
    Wr32(Out + 12, availDc);
    Wr32(Out + 16, 1u);  /* MBIMCellularClassGsm */
    if (reg == 3u || reg == 4u || (sim->CardState == 1u && sim->Mcc >= 100u)) {
        CellFormatProviderStrings(sim, pid, RTL_NUMBER_OF(pid), pname, RTL_NUMBER_OF(pname));
        MbimPutUtf16Max(&ar, 20u, pid,   6u);
        MbimPutUtf16Max(&ar, 28u, pname, 20u);
    }
    Wr32(Out + 44, 2u);  /* MBIM_REGISTRATION_PACKET_SERVICE_AUTOMATIC_ATTACH */
    if (Dev->Ex2) {
        Wr32(Out + 48, 0xFFu); /* PreferredDataClasses */
    }
    return ar.End;
}

static ULONG
BuildPacketService(const BCELL_DEVICE *Dev, const BIXI_MODEM_NET_CONFIG *Cfg, UCHAR *Out)
{
    UCHAR slot = CellActiveSlot(Dev, Cfg);
    const BIXI_MODEM_SIM_INFO *sim = &Cfg->Sim[slot];
    ULONG curDc = 0;
    ULONG state = CellPacketServiceState(Dev, Cfg, slot, &curDc);
    ULONGLONG ul = 0, dl = 0;

    if (state == 2u) {
        if (sim->Rat == 12u) {
            ul = 250000000ULL;
            dl = 2000000000ULL;
        } else if (sim->Rat == 8u) {
            ul = 50000000ULL;
            dl = 300000000ULL;
        } else {
            ul = 5760000ULL;
            dl = 42000000ULL;
        }
    }

    Wr32(Out + 0,  0u);
    Wr32(Out + 4,  state);
    Wr32(Out + 8,  curDc);
    Wr64(Out + 12, ul);
    Wr64(Out + 20, dl);
    if (Dev->Ex2) {
        Wr32(Out + 28, (state == 2u && sim->Rat == 12u) ? 1u : 0u); /* MBIMFrequencyRange1 (Sub-6GHz) */
        return 32u;
    }
    return 28u;
}

static ULONG
BuildSignalState(const BCELL_DEVICE *Dev, const BIXI_MODEM_NET_CONFIG *Cfg, UCHAR *Out)
{
    UCHAR slot = CellActiveSlot(Dev, Cfg);
    const BIXI_MODEM_SIM_INFO *sim = &Cfg->Sim[slot];
    BOOLEAN registered = (Dev->SwRadioOn && Cfg->ModemReady && sim->CardState == 1u && sim->RegState == 1u);
    LONG rsrpDbm = (LONG)sim->RsrpDbm;
    ULONG rssi = 99u;

    if (registered && rsrpDbm > -140 && rsrpDbm <= -30) {
        LONG mapped = (rsrpDbm + 140) * 31 / 65;
        if (mapped < 2) mapped = 2;
        if (mapped > 31) mapped = 31;
        rssi = (ULONG)mapped;
    }

    if (!Dev->Ex2) {
        Wr32(Out + 0,  rssi);
        Wr32(Out + 4,  99u);
        Wr32(Out + 8,  Dev->SignalInterval);
        Wr32(Out + 12, Dev->RssiThreshold);
        Wr32(Out + 16, Dev->ErrorThreshold);
        return 20u;
    }

    /* MBIMEx 2.0: MBIM_SIGNAL_STATE_INFO_V2 + MBIM_RSRP_SNR_INFO drives Windows 11 5G/LTE 0..5 signal bars */
    if (registered && (sim->Rat == 12u || sim->Rat == 8u)) {
        LONG codedRsrp = 127;
        LONG codedSnr  = 128;
        ULONG sysType  = (sim->Rat == 12u) ? MBIM_DATA_CLASS_5G_SA : MBIM_DATA_CLASS_LTE;

        if (rsrpDbm >= -156 && rsrpDbm <= -30) {
            codedRsrp = rsrpDbm + 157;
            if (codedRsrp < 0)   codedRsrp = 0;
            if (codedRsrp > 126) codedRsrp = 126;
        }
        if (sim->SnrTenths > -1000 && sim->SnrTenths <= 500) {
            codedSnr = ((LONG)sim->SnrTenths + 235) / 5;
            if (codedSnr < 0)   codedSnr = 0;
            if (codedSnr > 127) codedSnr = 127;
        }

        Wr32(Out + 0,  99u); /* Spec: RSSI MUST be 99 when reporting RSRP/SNR */
        Wr32(Out + 4,  99u);
        Wr32(Out + 8,  Dev->SignalInterval);
        Wr32(Out + 12, Dev->RssiThreshold);
        Wr32(Out + 16, Dev->ErrorThreshold);
        Wr32(Out + 20, 28u); /* RsrpSnrOffset */
        Wr32(Out + 24, 24u); /* RsrpSnrSize = 4 (ElementCount) + 20 (MBIM_RSRP_SNR_INFO) */
        Wr32(Out + 28, 1u);  /* ElementCount = 1 */
        Wr32(Out + 32, (ULONG)codedRsrp);
        Wr32(Out + 36, (ULONG)codedSnr);
        Wr32(Out + 40, Dev->RsrpThreshold);
        Wr32(Out + 44, Dev->SnrThreshold);
        Wr32(Out + 48, sysType);
        return 52u;
    }

    Wr32(Out + 0,  registered ? rssi : 99u);
    Wr32(Out + 4,  99u);
    Wr32(Out + 8,  Dev->SignalInterval);
    Wr32(Out + 12, Dev->RssiThreshold);
    Wr32(Out + 16, Dev->ErrorThreshold);
    Wr32(Out + 20, 0u);
    Wr32(Out + 24, 0u);
    return 28u;
}

static ULONG
ResolveEffectiveIpType(ULONG ReqIpType, const BIXI_MODEM_NET_CONFIG *Cfg)
{
    BOOLEAN v4 = (Cfg->V4Up && Cfg->Ipv4Addr != 0u);
    BOOLEAN v6 = (Cfg->V6Up && !IsIpv6Zero(Cfg->Ipv6Addr));

    if (ReqIpType == 1u) return v4 ? 1u : 0u;
    if (ReqIpType == 2u) return v6 ? 2u : 0u;
    if (v4 && v6) return (ReqIpType == 3u) ? 3u : 4u;
    if (v4) return 1u;
    if (v6) return 2u;
    return 0u;
}

static ULONG
BuildConnectInfo(const BCELL_DEVICE *Dev, const BIXI_MODEM_NET_CONFIG *Cfg, ULONG SessionId, UCHAR *Out)
{
    BOOLEAN active = (SessionId < BCELL_MAX_SESSIONS) ? Dev->SessionActive[SessionId] : FALSE;
    ULONG ipType = 0u;

    if (active) {
        ipType = ResolveEffectiveIpType(Dev->SessionIpType[SessionId], Cfg);
        if (ipType == 0u) active = FALSE;
    }

    Wr32(Out + 0,  SessionId);
    Wr32(Out + 4,  active ? 1u : 3u); /* 1=Activated, 3=Deactivated */
    Wr32(Out + 8,  0u);               /* VoiceCallState = None */
    Wr32(Out + 12, ipType);
    if (SessionId < BCELL_MAX_SESSIONS) {
        RtlCopyMemory(Out + 16, Dev->SessionCtxType[SessionId], 16u);
    } else {
        RtlCopyMemory(Out + 16, gUuidContextInternet, 16u);
    }
    Wr32(Out + 32, 0u);               /* NwError */
    return 36u;
}

static ULONG
BuildProvisionedContexts(const BCELL_DEVICE *Dev, const BIXI_MODEM_NET_CONFIG *Cfg, UCHAR *Out, ULONG Cap)
{
    UCHAR slot = CellActiveSlot(Dev, Cfg);
    PCWSTR apn = CellDefaultApn(Dev, &Cfg->Sim[slot]);
    MBIM_ARENA ctxAr;

    MbimArenaInit(&ctxAr, Out + 12u, Cap - 12u, 52u);
    Wr32(Out + 12u + 0u, 0u); /* ContextId = 0 */
    RtlCopyMemory(Out + 12u + 4u, gUuidContextInternet, 16u);
    MbimPutUtf16Max(&ctxAr, 20u, apn, 50u);
    Wr32(Out + 12u + 44u, 0u); /* Compression = None */
    Wr32(Out + 12u + 48u, 0u); /* AuthProtocol = None */

    Wr32(Out + 0, 1u);
    Wr32(Out + 4, 12u);
    Wr32(Out + 8, ctxAr.End);
    return 12u + ctxAr.End;
}

static VOID
DeriveIpv4SubnetAndGw(const BIXI_MODEM_NET_CONFIG *Cfg, ULONG *PrefixOut, ULONG *GwOut)
{
    ULONG ip = Cfg->Ipv4Addr;
    ULONG gw = Cfg->Ipv4Gw;
    ULONG mask = Cfg->Ipv4Mask ? Cfg->Ipv4Mask : 0xFFFFFF00u;
    ULONG prefix = 0;

    if (mask == 0xFFFFFFFFu) mask = 0xFFFFFFFCu;
    if (gw == 0u || gw == ip) {
        if ((ip & ~mask) == 0u || (ip & ~mask) == (~mask)) mask = 0xFFFFFF00u;
        gw = (ip & mask) | (((ip & 3u) == 1u) ? 2u : 1u);
        if (gw == ip) gw = (ip ^ 1u);
    }
    while (mask != 0u && ((ip & mask) != (gw & mask) || (ip & ~mask) == 0u || (ip & ~mask) == ~mask)) {
        mask <<= 1;
    }
    if (mask == 0u) mask = 0xFF000000u;

    for (ULONG b = 31u; b < 32u; b--) {
        if (mask & (1UL << b)) prefix++;
        else break;
    }
    if (prefix == 0u || prefix > 30u) prefix = 24u;
    *PrefixOut = prefix;
    *GwOut     = gw;
}

static ULONG
BuildIpConfiguration(const BCELL_DEVICE *Dev, const BIXI_MODEM_NET_CONFIG *Cfg, ULONG SessionId, UCHAR *Out, ULONG Cap)
{
    BOOLEAN active = (SessionId == 0u && Dev->SessionActive[0] && Cfg->LinkUp);
    ULONG reqType = (SessionId < BCELL_MAX_SESSIONS) ? Dev->SessionIpType[SessionId] : 0u;
    BOOLEAN wantV4 = (reqType != 2u);
    BOOLEAN wantV6 = (reqType != 1u);
    BOOLEAN hasV4 = (active && wantV4 && Cfg->V4Up && Cfg->Ipv4Addr != 0u);
    BOOLEAN hasV6 = (active && wantV6 && Cfg->V6Up && !IsIpv6Zero(Cfg->Ipv6Addr));
    ULONG mtu = (Cfg->Mtu >= 1280u && Cfg->Mtu <= BCELL_MTU_MAX) ? Cfg->Mtu : BCELL_MTU_DEFAULT;
    ULONG off = 60u;

    if (Cap < 256u) return 0u;
    RtlZeroMemory(Out, 256u);
    Wr32(Out + 0, SessionId);

    if (hasV4) {
        ULONG prefix = 24u, gw = 0u;
        ULONG dns1 = Cfg->Ipv4Dns1 ? Cfg->Ipv4Dns1 : 0xDF050505u; /* 223.5.5.5 */
        ULONG dns2 = Cfg->Ipv4Dns2 ? Cfg->Ipv4Dns2 : 0x771D1D1Du; /* 119.29.29.29 */
        ULONG dnsCnt = (dns2 != 0u && dns2 != dns1) ? 2u : 1u;

        DeriveIpv4SubnetAndGw(Cfg, &prefix, &gw);

        Wr32(Out + 4,  0x0Fu); /* Addr | Gw | Dns | Mtu */
        Wr32(Out + 12, 1u);
        Wr32(Out + 16, off);
        Wr32(Out + off, prefix);
        PutBe32(Out + off + 4u, Cfg->Ipv4Addr);
        off += 8u;

        Wr32(Out + 28, off);
        PutBe32(Out + off, gw);
        off += 4u;

        Wr32(Out + 36, dnsCnt);
        Wr32(Out + 40, off);
        PutBe32(Out + off, dns1);
        off += 4u;
        if (dnsCnt == 2u) {
            PutBe32(Out + off, dns2);
            off += 4u;
        }
        Wr32(Out + 52, mtu);
    }

    if (hasV6) {
        ULONG pfx6 = (Cfg->Ipv6PrefixLen >= 1u && Cfg->Ipv6PrefixLen <= 128u) ? Cfg->Ipv6PrefixLen : 64u;
        const UCHAR *gw6 = (!IsIpv6Zero(Cfg->Ipv6Gw) && !RtlEqualMemory(Cfg->Ipv6Gw, Cfg->Ipv6Addr, 16u))
                           ? Cfg->Ipv6Gw : gDefaultGwLinkLocal;
        const UCHAR *d6a = !IsIpv6Zero(Cfg->Ipv6Dns1) ? Cfg->Ipv6Dns1 : gFallbackDns6A;
        const UCHAR *d6b = !IsIpv6Zero(Cfg->Ipv6Dns2) ? Cfg->Ipv6Dns2 : gFallbackDns6B;
        ULONG dns6Cnt = !RtlEqualMemory(d6a, d6b, 16u) ? 2u : 1u;

        Wr32(Out + 8,  0x0Fu); /* Addr | Gw | Dns | Mtu */
        Wr32(Out + 20, 1u);
        Wr32(Out + 24, off);
        Wr32(Out + off, pfx6);
        RtlCopyMemory(Out + off + 4u, Cfg->Ipv6Addr, 16u);
        off += 20u;

        Wr32(Out + 32, off);
        RtlCopyMemory(Out + off, gw6, 16u);
        off += 16u;

        Wr32(Out + 44, dns6Cnt);
        Wr32(Out + 48, off);
        RtlCopyMemory(Out + off, d6a, 16u);
        off += 16u;
        if (dns6Cnt == 2u) {
            RtlCopyMemory(Out + off, d6b, 16u);
            off += 16u;
        }
        Wr32(Out + 56, mtu);
    }

    return off;
}

static ULONG
BuildDeviceServices(UCHAR *Out)
{
    static const ULONG basicCids[] = {
        MBIM_CID_DEVICE_CAPS,
        MBIM_CID_SUBSCRIBER_READY_STATUS,
        MBIM_CID_RADIO_STATE,
        MBIM_CID_PIN,
        MBIM_CID_PIN_LIST,
        MBIM_CID_HOME_PROVIDER,
        MBIM_CID_PREFERRED_PROVIDERS,
        MBIM_CID_VISIBLE_PROVIDERS,
        MBIM_CID_REGISTER_STATE,
        MBIM_CID_PACKET_SERVICE,
        MBIM_CID_SIGNAL_STATE,
        MBIM_CID_CONNECT,
        MBIM_CID_PROVISIONED_CONTEXTS,
        MBIM_CID_IP_CONFIGURATION,
        MBIM_CID_DEVICE_SERVICES,
        MBIM_CID_DEVICE_SERVICE_SUBSCRIBE_LIST,
        MBIM_CID_PACKET_STATISTICS,
        MBIM_CID_NETWORK_IDLE_HINT,
        MBIM_CID_EMERGENCY_MODE,
        MBIM_CID_IP_PACKET_FILTERS,
    };
    static const ULONG extCids[] = {
        MBIM_CID_MS_SYS_CAPS,
        MBIM_CID_MS_DEVICE_CAPS_V2,
        MBIM_CID_MS_DEVICE_SLOT_MAPPINGS,
        MBIM_CID_MS_SLOT_INFO_STATUS,
        MBIM_CID_MS_VERSION,
    };
    ULONG svc0Off = 24u;
    ULONG svc0Len = 28u + (ULONG)sizeof(basicCids);
    ULONG svc1Off = svc0Off + svc0Len;
    ULONG svc1Len = 28u + (ULONG)sizeof(extCids);
    UCHAR *s0 = Out + svc0Off;
    UCHAR *s1 = Out + svc1Off;

    RtlZeroMemory(Out, svc1Off + svc1Len);
    Wr32(Out + 0,  2u); /* DeviceServicesCount = 2 */
    Wr32(Out + 4,  0u); /* MaxDssSessions = 0 */
    Wr32(Out + 8,  svc0Off);
    Wr32(Out + 12, svc0Len);
    Wr32(Out + 16, svc1Off);
    Wr32(Out + 20, svc1Len);

    RtlCopyMemory(s0 + 0, gUuidBasicConnect, 16u);
    Wr32(s0 + 16, 0u);
    Wr32(s0 + 20, 0u);
    Wr32(s0 + 24, RTL_NUMBER_OF(basicCids));
    for (ULONG i = 0; i < RTL_NUMBER_OF(basicCids); i++) {
        Wr32(s0 + 28u + i * 4u, basicCids[i]);
    }

    RtlCopyMemory(s1 + 0, gUuidMsBasicConnectExt, 16u);
    Wr32(s1 + 16, 0u);
    Wr32(s1 + 20, 0u);
    Wr32(s1 + 24, RTL_NUMBER_OF(extCids));
    for (ULONG i = 0; i < RTL_NUMBER_OF(extCids); i++) {
        Wr32(s1 + 28u + i * 4u, extCids[i]);
    }

    return svc1Off + svc1Len;
}

static ULONG
BuildPacketStatistics(const BCELL_DEVICE *Dev, UCHAR *Out)
{
    Wr32(Out + 0,  (ULONG)Dev->RxDrops);
    Wr32(Out + 4,  0u);
    Wr64(Out + 8,  (ULONGLONG)Dev->RxBytes);
    Wr64(Out + 16, (ULONGLONG)(ULONG)Dev->RxPkts);
    Wr64(Out + 24, (ULONGLONG)Dev->TxBytes);
    Wr64(Out + 32, (ULONGLONG)(ULONG)Dev->TxPkts);
    Wr32(Out + 40, 0u);
    Wr32(Out + 44, (ULONG)Dev->TxDrops);
    return 48u;
}

static ULONG
BuildMsSysCaps(UCHAR *Out)
{
    Wr32(Out + 0,  1u); /* NumberOfExecutors = 1 */
    Wr32(Out + 4,  2u); /* NumberOfSlots = 2 (Dual Physical Nano-SIM) */
    Wr32(Out + 8,  1u); /* Concurrency = 1 (DSSA) */
    Wr64(Out + 12, 0x42495849534D3837ULL); /* Persistent ModemId ("BIXISM87") */
    return 20u;
}

static ULONG
BuildMsSlotMappings(const BCELL_DEVICE *Dev, const BIXI_MODEM_NET_CONFIG *Cfg, UCHAR *Out)
{
    ULONG slot = (ULONG)CellActiveSlot(Dev, Cfg);
    Wr32(Out + 0,  1u);  /* MapCount = 1 */
    Wr32(Out + 4,  12u); /* OL_PAIR[0].Offset = 12 */
    Wr32(Out + 8,  4u);  /* OL_PAIR[0].Size = 4 */
    Wr32(Out + 12, slot);
    return 16u;
}

static ULONG
BuildMsSlotInfo(const BIXI_MODEM_NET_CONFIG *Cfg, ULONG SlotIndex, UCHAR *Out)
{
    Wr32(Out + 0, SlotIndex);
    Wr32(Out + 4, CellSlotState(Cfg, (UCHAR)SlotIndex));
    return 8u;
}

/* ---- MBIM Non-PII CID Trace & Priority Response / Indication Enqueue ---- */
static VOID
CellTraceCid(BCELL_DEVICE *Dev, PCWSTR Tag)
{
    SIZE_T curLen = 0, tagLen = 0;
    if (!Dev || !Tag || !Tag[0]) return;
    if (!NT_SUCCESS(RtlStringCchLengthW(Dev->LastCids, RTL_NUMBER_OF(Dev->LastCids), &curLen))) curLen = 0;
    if (!NT_SUCCESS(RtlStringCchLengthW(Tag, 24, &tagLen))) return;
    if (curLen + tagLen + 2u >= RTL_NUMBER_OF(Dev->LastCids)) {
        /* Keep trailing half of trace ring so latest CIDs are always visible */
        SIZE_T cut = curLen / 2u;
        while (cut < curLen && Dev->LastCids[cut] != L',') cut++;
        if (cut < curLen && Dev->LastCids[cut] == L',') cut++;
        if (cut < curLen) {
            SIZE_T rem = curLen - cut;
            RtlMoveMemory(Dev->LastCids, Dev->LastCids + cut, (rem + 1u) * sizeof(WCHAR));
            curLen = rem;
        } else {
            Dev->LastCids[0] = L'\0';
            curLen = 0;
        }
    }
    if (curLen > 0u) {
        Dev->LastCids[curLen++] = L',';
    }
    RtlCopyMemory(Dev->LastCids + curLen, Tag, (tagLen + 1u) * sizeof(WCHAR));
}

static VOID
CellPumpResponseAvailable(BCELL_DEVICE *Dev)
{
    BOOLEAN needSignal = FALSE;

    if (!Dev || Dev->Stopping) return;
    WdfSpinLockAcquire(Dev->MbimLock);
    if (!Dev->Stopping && !Dev->RespInFlight &&
        ((Dev->RespRing && Dev->RespTail != Dev->RespHead) ||
         (Dev->InD0 && Dev->IndRing && Dev->IndTail != Dev->IndHead))) {
        Dev->RespInFlight = TRUE;
        needSignal = TRUE;
    }
    WdfSpinLockRelease(Dev->MbimLock);

    if (needSignal) {
        MbbDeviceResponseAvailable(Dev->Device);
    }
}

static VOID
CellQueueMbimResponse(BCELL_DEVICE *Dev, const UCHAR *Msg, ULONG Len)
{
    BOOLEAN isInd;
    BOOLEAN queued = FALSE;

    if (!Msg || Len < 12u || Len > BCELL_MBIM_RESP_MAX || Dev->Stopping) return;
    isInd = (Rd32(Msg) == MBIM_INDICATE_STATUS_MSG);

    WdfSpinLockAcquire(Dev->MbimLock);
    if (isInd) {
        if (Dev->IndRing) {
            ULONG nextHead = (Dev->IndHead + 1u) % BCELL_RESP_SLOTS;
            if (nextHead == Dev->IndTail) {
                /* Overwrite oldest stale indication rather than dropping fresh state */
                Dev->IndTail = (Dev->IndTail + 1u) % BCELL_RESP_SLOTS;
                InterlockedIncrement(&Dev->RespDrops);
            }
            RtlCopyMemory(Dev->IndRing[Dev->IndHead].Data, Msg, Len);
            Dev->IndRing[Dev->IndHead].Len = Len;
            Dev->IndHead = nextHead;
            queued = TRUE;
        }
    } else {
        if (Dev->RespRing) {
            ULONG nextHead = (Dev->RespHead + 1u) % BCELL_RESP_SLOTS;
            if (nextHead != Dev->RespTail) {
                RtlCopyMemory(Dev->RespRing[Dev->RespHead].Data, Msg, Len);
                Dev->RespRing[Dev->RespHead].Len = Len;
                Dev->RespHead = nextHead;
                queued = TRUE;
            } else {
                InterlockedIncrement(&Dev->RespDrops);
            }
        }
    }
    WdfSpinLockRelease(Dev->MbimLock);

    if (queued) {
        if (isInd) InterlockedIncrement(&Dev->IndCount);
        else InterlockedIncrement(&Dev->CmdDoneCount);
        CellPumpResponseAvailable(Dev);
    }
}

static BOOLEAN
CellIsCidSubscribed(const BCELL_DEVICE *Dev, const UCHAR *Uuid, ULONG Cid)
{
    if (!Dev || !Uuid || Cid == 0u || Cid >= 32u) return FALSE;
    if (RtlEqualMemory(Uuid, gUuidBasicConnect, 16u)) {
        return Dev->SubBasicAll || ((Dev->SubBasicMask & (1UL << Cid)) != 0u);
    }
    if (RtlEqualMemory(Uuid, gUuidMsBasicConnectExt, 16u)) {
        return Dev->SubExtAll || ((Dev->SubExtMask & (1UL << Cid)) != 0u);
    }
    return FALSE;
}

static VOID
CellParseSubscribeList(BCELL_DEVICE *Dev, const UCHAR *In, ULONG InLen)
{
    ULONG count;

    Dev->SubListCount = 0u;
    Dev->SubBasicAll  = FALSE;
    Dev->SubBasicMask = 0u;
    Dev->SubExtAll    = FALSE;
    Dev->SubExtMask   = 0u;

    if (!In || InLen < 4u) return;
    count = Rd32(In + 0);
    Dev->SubListCount = count;
    if (count == 0u || count > 32u || 4u + count * 8u > InLen) return;

    for (ULONG i = 0; i < count; i++) {
        ULONG off = Rd32(In + 4u + i * 8u);
        ULONG sz  = Rd32(In + 8u + i * 8u);
        if (sz < 20u || off + sz > InLen) continue;
        {
            const UCHAR *ent = In + off;
            ULONG cidCnt = Rd32(ent + 16u);
            BOOLEAN isBasic = RtlEqualMemory(ent, gUuidBasicConnect, 16u);
            BOOLEAN isExt   = RtlEqualMemory(ent, gUuidMsBasicConnectExt, 16u);
            if (!isBasic && !isExt) continue;

            if (cidCnt == 0u) {
                if (isBasic) Dev->SubBasicAll = TRUE;
                else         Dev->SubExtAll   = TRUE;
            } else {
                ULONG maxCnt = (sz - 20u) / 4u;
                if (cidCnt > maxCnt) cidCnt = maxCnt;
                for (ULONG j = 0; j < cidCnt; j++) {
                    ULONG cid = Rd32(ent + 20u + j * 4u);
                    if (cid > 0u && cid < 32u) {
                        if (isBasic) Dev->SubBasicMask |= (1UL << cid);
                        else         Dev->SubExtMask   |= (1UL << cid);
                    }
                }
            }
        }
    }
}

static VOID
CellSendCommandDone(BCELL_DEVICE *Dev, ULONG TxnId, const UCHAR *Uuid, ULONG Cid, ULONG Status, const UCHAR *Info, ULONG InfoLen)
{
    UCHAR msg[BCELL_MBIM_RESP_MAX];
    ULONG total;

    if (48u + InfoLen > sizeof(msg)) {
        InfoLen = 0u;
        Status  = MBIM_STATUS_FAILURE;
    }
    total = 48u + InfoLen;
    Wr32(msg + 0,  MBIM_COMMAND_DONE);
    Wr32(msg + 4,  total);
    Wr32(msg + 8,  TxnId);
    Wr32(msg + 12, 1u); /* TotalFragments */
    Wr32(msg + 16, 0u); /* CurrentFragment */
    RtlCopyMemory(msg + 20, Uuid, 16u);
    Wr32(msg + 36, Cid);
    Wr32(msg + 40, Status);
    Wr32(msg + 44, InfoLen);
    if (InfoLen > 0u && Info) {
        RtlCopyMemory(msg + 48, Info, InfoLen);
    }
    CellQueueMbimResponse(Dev, msg, total);
}

static VOID
CellSendIndication(BCELL_DEVICE *Dev, const UCHAR *Uuid, ULONG Cid, const UCHAR *Info, ULONG InfoLen)
{
    UCHAR msg[BCELL_MBIM_RESP_MAX];
    ULONG total = 44u + InfoLen;

    if (!Dev->MbimOpen || !Dev->NotifyReady || total > sizeof(msg)) return;
    if (!CellIsCidSubscribed(Dev, Uuid, Cid)) return;
    Wr32(msg + 0,  MBIM_INDICATE_STATUS_MSG);
    Wr32(msg + 4,  total);
    Wr32(msg + 8,  0u); /* TransactionId MUST be 0 for INDICATE_STATUS_MSG */
    Wr32(msg + 12, 1u);
    Wr32(msg + 16, 0u);
    RtlCopyMemory(msg + 20, Uuid, 16u);
    Wr32(msg + 36, Cid);
    Wr32(msg + 40, InfoLen);
    if (InfoLen > 0u && Info) {
        RtlCopyMemory(msg + 44, Info, InfoLen);
    }
    CellQueueMbimResponse(Dev, msg, total);
}

/* ---- MBIM Command Processor (PASSIVE_LEVEL Worker Thread) ---- */
static VOID
CellSnapshotConfig(BCELL_DEVICE *Dev, BIXI_MODEM_NET_CONFIG *Out)
{
    WdfSpinLockAcquire(Dev->CfgLock);
    *Out = Dev->Cfg;
    WdfSpinLockRelease(Dev->CfgLock);
}

static VOID
CellResetIndicationCache(BCELL_DEVICE *Dev)
{
    Dev->IndSlotState[0] = 0xFFFFFFFFu;
    Dev->IndSlotState[1] = 0xFFFFFFFFu;
    Dev->IndActiveSlot   = 0xFFu;
    Dev->IndReadyState   = 0xFFFFFFFFu;
    RtlZeroMemory(Dev->IndIccid, sizeof(Dev->IndIccid));
    RtlZeroMemory(Dev->IndImsi,  sizeof(Dev->IndImsi));
    Dev->IndRegState     = 0xFFFFFFFFu;
    Dev->IndRegDataClass = 0xFFFFFFFFu;
    Dev->IndMcc          = 0u;
    Dev->IndMnc          = 0u;
    Dev->IndPktState     = 0xFFFFFFFFu;
    Dev->IndPktDataClass = 0xFFFFFFFFu;
    Dev->IndSigSysType   = 0xFFFFFFFFu;
    Dev->IndRsrpDbm      = -32768;
    Dev->IndBars         = 0xFFu;
    Dev->IndIpv4Addr     = 0u;
    RtlZeroMemory(Dev->IndIpv6Addr, sizeof(Dev->IndIpv6Addr));
}

/* Snapshot current modem state into indication cache so subscribe-list Set does not flood MBBCx init */
static VOID
CellSyncIndicationCache(BCELL_DEVICE *Dev, const BIXI_MODEM_NET_CONFIG *Cfg)
{
    UCHAR slot = CellActiveSlot(Dev, Cfg);
    const BIXI_MODEM_SIM_INFO *sim = &Cfg->Sim[slot];
    ULONG availDc = 0, curDc = 0;

    Dev->IndSlotState[0] = CellSlotState(Cfg, 0u);
    Dev->IndSlotState[1] = CellSlotState(Cfg, 1u);
    Dev->IndActiveSlot   = slot;
    Dev->IndReadyState   = CellReadyState(Dev, Cfg, slot);
    RtlCopyMemory(Dev->IndIccid, sim->Iccid, sizeof(Dev->IndIccid));
    RtlCopyMemory(Dev->IndImsi,  sim->Imsi,  sizeof(Dev->IndImsi));
    Dev->IndRegState     = CellRegState(Dev, Cfg, slot, &availDc);
    Dev->IndRegDataClass = availDc;
    Dev->IndMcc          = sim->Mcc;
    Dev->IndMnc          = sim->Mnc;
    Dev->IndPktState     = CellPacketServiceState(Dev, Cfg, slot, &curDc);
    Dev->IndPktDataClass = curDc;
    Dev->IndSigSysType   = (Dev->SwRadioOn && Cfg->ModemReady && sim->CardState == 1u && sim->RegState == 1u)
                           ? CellDataClassForRat(sim->Rat, Dev->Ex2) : 0u;
    Dev->IndRsrpDbm      = sim->RsrpDbm;
    Dev->IndBars         = sim->Bars;
    Dev->IndIpv4Addr     = Cfg->Ipv4Addr;
    RtlCopyMemory(Dev->IndIpv6Addr, Cfg->Ipv6Addr, sizeof(Dev->IndIpv6Addr));
}

static VOID
CellHandleBasicConnect(BCELL_DEVICE *Dev, ULONG TxnId, ULONG Cid, ULONG CmdType, const UCHAR *In, ULONG InLen)
{
    BIXI_MODEM_NET_CONFIG cfg;
    UCHAR out[768];
    ULONG outLen = 0;
    ULONG st = MBIM_STATUS_SUCCESS;
    UCHAR slot;

    CellSnapshotConfig(Dev, &cfg);
    slot = CellActiveSlot(Dev, &cfg);

    switch (Cid) {
    case MBIM_CID_DEVICE_CAPS:
        outLen = BuildDeviceCaps(Dev, &cfg, FALSE, out, sizeof(out));
        break;

    case MBIM_CID_SUBSCRIBER_READY_STATUS:
        outLen = BuildSubscriberReady(Dev, &cfg, out, sizeof(out));
        break;

    case MBIM_CID_RADIO_STATE:
        if (CmdType == 1u && InLen >= 4u) {
            BOOLEAN newSw = (Rd32(In) != 0u);
            if (Dev->SwRadioOn != newSw) {
                Dev->SwRadioOn = newSw;
                if (!newSw) {
                    Dev->SessionActive[0] = FALSE;
                    WdfSpinLockAcquire(Dev->MbimLock);
                    Dev->IndTail = Dev->IndHead;
                    WdfSpinLockRelease(Dev->MbimLock);
                } else {
                    CellResetIndicationCache(Dev);
                }
                InterlockedExchange(&Dev->CfgDirty, 1);
                KeSetEvent(&Dev->WorkerEvent, IO_NO_INCREMENT, FALSE);
            }
        }
        outLen = BuildRadioState(Dev, out);
        break;

    case MBIM_CID_PIN:
        if (CmdType == 1u) {
            st = MBIM_STATUS_NO_DEVICE_SUPPORT;
        }
        outLen = BuildPinInfo(out);
        break;

    case MBIM_CID_PIN_LIST:
        outLen = BuildPinList(out);
        break;

    case MBIM_CID_HOME_PROVIDER:
        if (cfg.Sim[slot].CardState == 0u && cfg.ModemReady) {
            st = MBIM_STATUS_SIM_NOT_INSERTED;
        } else if (!cfg.ModemReady) {
            st = MBIM_STATUS_NOT_INITIALIZED;
        } else {
            outLen = BuildSingleProvider(&cfg.Sim[slot], out, sizeof(out));
        }
        break;

    case MBIM_CID_PREFERRED_PROVIDERS:
    case MBIM_CID_VISIBLE_PROVIDERS:
        outLen = BuildProviderList(&cfg.Sim[slot], out, sizeof(out));
        break;

    case MBIM_CID_REGISTER_STATE:
        outLen = BuildRegisterState(Dev, &cfg, out, sizeof(out));
        break;

    case MBIM_CID_PACKET_SERVICE:
        if (CmdType == 1u && InLen >= 4u) {
            ULONG act = Rd32(In + 0);
            if (act == 1u) {
                Dev->PsDetached       = TRUE;
                Dev->SessionActive[0] = FALSE;
            } else {
                Dev->PsDetached       = FALSE;
            }
        }
        outLen = BuildPacketService(Dev, &cfg, out);
        break;

    case MBIM_CID_SIGNAL_STATE:
        if (CmdType == 1u && InLen >= 12u) {
            ULONG iv = Rd32(In + 0);
            ULONG rt = Rd32(In + 4);
            ULONG et = Rd32(In + 8);
            Dev->SignalInterval = (iv > 0u && iv <= 300u) ? iv : 5u;
            Dev->RssiThreshold  = (rt == 0u) ? 2u : rt;
            Dev->ErrorThreshold = et;
        }
        outLen = BuildSignalState(Dev, &cfg, out);
        break;

    case MBIM_CID_CONNECT: {
        ULONG sid = (InLen >= 4u) ? Rd32(In + 0) : 0u;
        if (sid >= BCELL_MAX_SESSIONS) {
            st = MBIM_STATUS_INVALID_PARAMETERS;
            break;
        }
        if (CmdType == 1u && InLen >= 60u) {
            ULONG actCmd = Rd32(In + 4);
            ULONG reqIp  = Rd32(In + 40);
            InterlockedIncrement(&Dev->ConnectCmds);
            RtlCopyMemory(Dev->SessionCtxType[sid], In + 44, 16u);
            if (actCmd == 0u) {
                Dev->SessionActive[sid] = FALSE;
                outLen = BuildConnectInfo(Dev, &cfg, sid, out);
            } else if (sid != 0u) {
                /* Primary Internet PDN runs on SessionId 0 */
                st = MBIM_STATUS_NO_DEVICE_SUPPORT;
            } else if (!Dev->SwRadioOn) {
                st = MBIM_STATUS_RADIO_POWER_OFF;
            } else if (cfg.Sim[slot].RegState != 1u) {
                st = MBIM_STATUS_NOT_REGISTERED;
            } else if (!cfg.LinkUp || Dev->PsDetached) {
                st = MBIM_STATUS_PACKET_SERVICE_DETACHED;
            } else {
                Dev->SessionIpType[0] = (reqIp <= 4u) ? reqIp : 0u;
                if (ResolveEffectiveIpType(Dev->SessionIpType[0], &cfg) == 0u && Dev->SessionIpType[0] != 0u) {
                    /* Fallback to whichever IP family carrier granted if specific single-stack wasn't granted */
                    Dev->SessionIpType[0] = 0u;
                }
                Dev->SessionActive[0] = TRUE;
                Dev->IndIpv4Addr = cfg.Ipv4Addr;
                RtlCopyMemory(Dev->IndIpv6Addr, cfg.Ipv6Addr, 16u);
                outLen = BuildConnectInfo(Dev, &cfg, 0u, out);
            }
        } else {
            outLen = BuildConnectInfo(Dev, &cfg, sid, out);
        }
        break;
    }

    case MBIM_CID_PROVISIONED_CONTEXTS:
        if (CmdType == 1u && InLen >= 32u) {
            ULONG apnOff = Rd32(In + 20);
            ULONG apnSz  = Rd32(In + 24);
            if (apnSz >= 2u && apnOff + apnSz <= InLen) {
                ULONG cch = apnSz / 2u;
                if (cch >= RTL_NUMBER_OF(Dev->CustomApn)) cch = RTL_NUMBER_OF(Dev->CustomApn) - 1u;
                for (ULONG i = 0; i < cch; i++) {
                    Dev->CustomApn[i] = (WCHAR)Rd16(In + apnOff + i * 2u);
                }
                Dev->CustomApn[cch] = L'\0';
            }
        }
        outLen = BuildProvisionedContexts(Dev, &cfg, out, sizeof(out));
        break;

    case MBIM_CID_IP_CONFIGURATION: {
        ULONG sid = (InLen >= 4u) ? Rd32(In + 0) : 0u;
        InterlockedIncrement(&Dev->IpCfgCmds);
        if (sid >= BCELL_MAX_SESSIONS) {
            st = MBIM_STATUS_INVALID_PARAMETERS;
        } else if (!Dev->SessionActive[sid]) {
            st = MBIM_STATUS_CONTEXT_NOT_ACTIVATED;
        } else {
            outLen = BuildIpConfiguration(Dev, &cfg, sid, out, sizeof(out));
        }
        break;
    }

    case MBIM_CID_DEVICE_SERVICES:
        outLen = BuildDeviceServices(out);
        break;

    case MBIM_CID_DEVICE_SERVICE_SUBSCRIBE_LIST:
        if (CmdType == 1u) {
            if (InLen <= sizeof(Dev->SubListBuf)) {
                if (InLen > 0u && In) {
                    RtlCopyMemory(Dev->SubListBuf, In, InLen);
                }
                Dev->SubListLen = InLen;
            }
            CellParseSubscribeList(Dev, In, InLen);
            if (!Dev->NotifyReady) {
                /* Baseline indication cache cleanly so initial SUBSCRIBE_LIST does not storm MBBCx startup */
                CellSyncIndicationCache(Dev, &cfg);
            }
            Dev->NotifyReady = (Dev->SubBasicAll || Dev->SubBasicMask != 0u ||
                                Dev->SubExtAll   || Dev->SubExtMask   != 0u);
        }
        if (Dev->SubListLen > 0u && Dev->SubListLen <= sizeof(out)) {
            RtlCopyMemory(out, Dev->SubListBuf, Dev->SubListLen);
            outLen = Dev->SubListLen;
        } else {
            Wr32(out, 0u);
            outLen = 4u;
        }
        break;

    case MBIM_CID_PACKET_STATISTICS:
        outLen = BuildPacketStatistics(Dev, out);
        break;

    case MBIM_CID_NETWORK_IDLE_HINT:
        if (CmdType == 1u && InLen >= 4u) {
            Dev->IdleHint = Rd32(In);
        }
        Wr32(out, Dev->IdleHint);
        outLen = 4u;
        break;

    case MBIM_CID_EMERGENCY_MODE:
        Wr32(out, 0u);
        outLen = 4u;
        break;

    case MBIM_CID_IP_PACKET_FILTERS: {
        ULONG sid = (InLen >= 4u) ? Rd32(In + 0) : 0u;
        Wr32(out + 0, sid);
        Wr32(out + 4, 0u);
        outLen = 8u;
        break;
    }

    default:
        st = MBIM_STATUS_NO_DEVICE_SUPPORT;
        break;
    }

    CellSendCommandDone(Dev, TxnId, gUuidBasicConnect, Cid, st, out, outLen);
}

static VOID
CellHandleMsBasicConnectExt(BCELL_DEVICE *Dev, ULONG TxnId, ULONG Cid, ULONG CmdType, const UCHAR *In, ULONG InLen)
{
    BIXI_MODEM_NET_CONFIG cfg;
    UCHAR out[256];
    ULONG outLen = 0;
    ULONG st = MBIM_STATUS_SUCCESS;

    CellSnapshotConfig(Dev, &cfg);

    switch (Cid) {
    case MBIM_CID_MS_SYS_CAPS:
        outLen = BuildMsSysCaps(out);
        break;

    case MBIM_CID_MS_DEVICE_CAPS_V2:
        outLen = BuildDeviceCaps(Dev, &cfg, TRUE, out, sizeof(out));
        break;

    case MBIM_CID_MS_DEVICE_SLOT_MAPPINGS:
        if (CmdType == 1u) {
            ULONG newSlot = 0xFFFFFFFFu;
            if (InLen >= 16u && Rd32(In + 0) >= 1u) {
                ULONG off = Rd32(In + 4);
                ULONG sz  = Rd32(In + 8);
                if (sz >= 4u && off + 4u <= InLen) {
                    newSlot = Rd32(In + off);
                }
            } else if (InLen >= 8u && Rd32(In + 0) == 1u) {
                newSlot = Rd32(In + 4);
            }
            if (newSlot > 1u) {
                st = MBIM_STATUS_INVALID_PARAMETERS;
            } else if ((UCHAR)newSlot != Dev->SelectedSlot) {
                BIXI_MODEM_LINK_PROVIDER *prov;
                Dev->SelectedSlot = (UCHAR)newSlot;
                InterlockedExchange(&Dev->CfgDirty, 1);
                WdfSpinLockAcquire(Dev->CfgLock);
                prov = Dev->Provider;
                WdfSpinLockRelease(Dev->CfgLock);
                if (prov && prov->SetPreferredSim) {
                    (VOID)prov->SetPreferredSim(prov->Context, (UCHAR)newSlot);
                }
            }
        }
        outLen = BuildMsSlotMappings(Dev, &cfg, out);
        break;

    case MBIM_CID_MS_SLOT_INFO_STATUS: {
        ULONG slotIdx = (InLen >= 4u) ? Rd32(In + 0) : 0u;
        if (slotIdx >= 2u) {
            st = MBIM_STATUS_INVALID_PARAMETERS;
        } else {
            outLen = BuildMsSlotInfo(&cfg, slotIdx, out);
        }
        break;
    }

    case MBIM_CID_MS_VERSION: {
        USHORT hostEx = (InLen >= 4u) ? Rd16(In + 2) : 0x0200u;
        if (hostEx >= 0x0200u) {
            Dev->Ex2      = TRUE;
            Dev->ExVerBcd = 0x0200u;
        } else {
            Dev->Ex2      = FALSE;
            Dev->ExVerBcd = 0x0100u;
        }
        Wr16(out + 0, 0x0100u);
        Wr16(out + 2, Dev->ExVerBcd);
        outLen = 4u;
        break;
    }

    default:
        st = MBIM_STATUS_NO_DEVICE_SUPPORT;
        break;
    }

    CellSendCommandDone(Dev, TxnId, gUuidMsBasicConnectExt, Cid, st, out, outLen);
}

static VOID
CellProcessMbimMessage(BCELL_DEVICE *Dev, const UCHAR *Msg, ULONG Len)
{
    ULONG msgType, txnId;

    if (Len < 12u) return;
    InterlockedIncrement(&Dev->CmdCount);
    msgType = Rd32(Msg + 0);
    txnId   = Rd32(Msg + 8);

    if (msgType == MBIM_OPEN_MSG) {
        UCHAR done[16];
        ULONG maxCtrl = (Len >= 16u) ? Rd32(Msg + 12) : 4096u;
        Dev->MaxFragmentSize  = (maxCtrl >= 512u && maxCtrl <= 4096u) ? maxCtrl : 4096u;
        Dev->MbimOpen         = TRUE;
        Dev->SwRadioOn        = FALSE;
        Dev->Ex2              = FALSE;
        Dev->ExVerBcd         = 0x0100u;
        Dev->NotifyReady      = FALSE;
        Dev->SubListCount     = 0u;
        Dev->SubBasicAll      = FALSE;
        Dev->SubBasicMask     = 0u;
        Dev->SubExtAll        = FALSE;
        Dev->SubExtMask       = 0u;
        Dev->PsDetached       = FALSE;
        for (ULONG s = 0; s < BCELL_MAX_SESSIONS; s++) {
            Dev->SessionActive[s] = FALSE;
            Dev->SessionIpType[s] = 0u;
            RtlCopyMemory(Dev->SessionCtxType[s], gUuidContextInternet, 16u);
        }
        CellResetIndicationCache(Dev);
        WdfSpinLockAcquire(Dev->MbimLock);
        Dev->IndTail = Dev->IndHead;
        WdfSpinLockRelease(Dev->MbimLock);
        CellTraceCid(Dev, L"OPEN");

        Wr32(done + 0,  MBIM_OPEN_DONE);
        Wr32(done + 4,  16u);
        Wr32(done + 8,  txnId);
        Wr32(done + 12, MBIM_STATUS_SUCCESS);
        CellQueueMbimResponse(Dev, done, sizeof(done));
        return;
    }

    if (msgType == MBIM_CLOSE_MSG) {
        UCHAR done[16];
        Dev->MbimOpen    = FALSE;
        Dev->NotifyReady = FALSE;
        for (ULONG s = 0; s < BCELL_MAX_SESSIONS; s++) Dev->SessionActive[s] = FALSE;
        WdfSpinLockAcquire(Dev->MbimLock);
        Dev->IndTail = Dev->IndHead;
        WdfSpinLockRelease(Dev->MbimLock);
        CellTraceCid(Dev, L"CLOSE");

        Wr32(done + 0,  MBIM_CLOSE_DONE);
        Wr32(done + 4,  16u);
        Wr32(done + 8,  txnId);
        Wr32(done + 12, MBIM_STATUS_SUCCESS);
        CellQueueMbimResponse(Dev, done, sizeof(done));
        return;
    }

    if (msgType == MBIM_COMMAND_MSG && Len >= 48u) {
        const UCHAR *uuid = Msg + 20;
        ULONG cid     = Rd32(Msg + 36);
        ULONG cmdType = Rd32(Msg + 40);
        ULONG infoLen = Rd32(Msg + 44);
        const UCHAR *info = (infoLen > 0u && 48u + infoLen <= Len) ? (Msg + 48) : NULL;
        WCHAR tag[24];
        if (!info) infoLen = 0u;

        if (RtlEqualMemory(uuid, gUuidBasicConnect, 16u)) {
            if (cid == MBIM_CID_RADIO_STATE && cmdType == 1u && info && infoLen >= 4u) {
                (VOID)RtlStringCchPrintfW(tag, RTL_NUMBER_OF(tag), L"B3s=%u", (Rd32(info) != 0u) ? 1u : 0u);
            } else {
                (VOID)RtlStringCchPrintfW(tag, RTL_NUMBER_OF(tag), L"B%u%c", cid, (cmdType == 1u) ? L's' : L'q');
            }
            CellTraceCid(Dev, tag);
            CellHandleBasicConnect(Dev, txnId, cid, cmdType, info, infoLen);
        } else if (RtlEqualMemory(uuid, gUuidMsBasicConnectExt, 16u)) {
            (VOID)RtlStringCchPrintfW(tag, RTL_NUMBER_OF(tag), L"E%u%c", cid, (cmdType == 1u) ? L's' : L'q');
            CellTraceCid(Dev, tag);
            CellHandleMsBasicConnectExt(Dev, txnId, cid, cmdType, info, infoLen);
        } else if (RtlEqualMemory(uuid, gUuidSms, 16u) && cid == 1u) {
            UCHAR smsCfg[24];
            RtlZeroMemory(smsCfg, sizeof(smsCfg));
            Wr32(smsCfg + 0, 1u); /* MBIMSmsStorageInitialized */
            Wr32(smsCfg + 4, 0u); /* MBIMSmsFormatPdu */
            (VOID)RtlStringCchPrintfW(tag, RTL_NUMBER_OF(tag), L"S%u%c", cid, (cmdType == 1u) ? L's' : L'q');
            CellTraceCid(Dev, tag);
            CellSendCommandDone(Dev, txnId, uuid, cid, MBIM_STATUS_SUCCESS, smsCfg, sizeof(smsCfg));
        } else if (RtlEqualMemory(uuid, gUuidMsFirmwareId, 16u) && cid == 1u) {
            (VOID)RtlStringCchPrintfW(tag, RTL_NUMBER_OF(tag), L"F%u%c", cid, (cmdType == 1u) ? L's' : L'q');
            CellTraceCid(Dev, tag);
            CellSendCommandDone(Dev, txnId, uuid, cid, MBIM_STATUS_SUCCESS, gBixiFirmwareGuid, sizeof(gBixiFirmwareGuid));
        } else if (RtlEqualMemory(uuid, gUuidMsHostShutdown, 16u) && cid == 1u) {
            (VOID)RtlStringCchPrintfW(tag, RTL_NUMBER_OF(tag), L"H%u%c", cid, (cmdType == 1u) ? L's' : L'q');
            CellTraceCid(Dev, tag);
            CellSendCommandDone(Dev, txnId, uuid, cid, MBIM_STATUS_SUCCESS, NULL, 0u);
        } else {
            (VOID)RtlStringCchPrintfW(tag, RTL_NUMBER_OF(tag), L"U%02x%02x%02x%02x:%u%c",
                                      uuid[0], uuid[1], uuid[2], uuid[3], cid, (cmdType == 1u) ? L's' : L'q');
            CellTraceCid(Dev, tag);
            CellSendCommandDone(Dev, txnId, uuid, cid, MBIM_STATUS_NO_DEVICE_SUPPORT, NULL, 0u);
        }
    }
}

static VOID
CellPushLiveIndications(BCELL_DEVICE *Dev)
{
    BIXI_MODEM_NET_CONFIG cfg;
    UCHAR out[512];
    ULONG outLen;
    UCHAR slot;
    const BIXI_MODEM_SIM_INFO *sim;

    if (!Dev->MbimOpen || !Dev->NotifyReady || !Dev->InD0 || !Dev->SwRadioOn) return;

    CellSnapshotConfig(Dev, &cfg);
    if (Dev->SelectedSlot > 1u && cfg.ActiveSim <= 1u && cfg.Sim[cfg.ActiveSim].CardState == 1u) {
        Dev->SelectedSlot = cfg.ActiveSim;
    }
    slot = CellActiveSlot(Dev, &cfg);
    sim  = &cfg.Sim[slot];

    /* 1. Dual-SIM Slot Status (Slot 0 & Slot 1) */
    for (UCHAR s = 0; s < 2u; s++) {
        ULONG st = CellSlotState(&cfg, s);
        if (st != Dev->IndSlotState[s]) {
            Dev->IndSlotState[s] = st;
            outLen = BuildMsSlotInfo(&cfg, s, out);
            CellSendIndication(Dev, gUuidMsBasicConnectExt, MBIM_CID_MS_SLOT_INFO_STATUS, out, outLen);
        }
    }

    /* 2. Subscriber Ready Status */
    {
        ULONG ready = CellReadyState(Dev, &cfg, slot);
        if (slot != Dev->IndActiveSlot || ready != Dev->IndReadyState ||
            !RtlEqualMemory(sim->Iccid, Dev->IndIccid, sizeof(Dev->IndIccid)) ||
            !RtlEqualMemory(sim->Imsi,  Dev->IndImsi,  sizeof(Dev->IndImsi))) {
            Dev->IndActiveSlot = slot;
            Dev->IndReadyState = ready;
            RtlCopyMemory(Dev->IndIccid, sim->Iccid, sizeof(Dev->IndIccid));
            RtlCopyMemory(Dev->IndImsi,  sim->Imsi,  sizeof(Dev->IndImsi));
            outLen = BuildSubscriberReady(Dev, &cfg, out, sizeof(out));
            CellSendIndication(Dev, gUuidBasicConnect, MBIM_CID_SUBSCRIBER_READY_STATUS, out, outLen);
        }
    }

    /* 3. Registration State (Carrier name + 5G_SA / LTE badge) */
    {
        ULONG availDc = 0;
        ULONG reg = CellRegState(Dev, &cfg, slot, &availDc);
        if (reg != Dev->IndRegState || availDc != Dev->IndRegDataClass ||
            sim->Mcc != Dev->IndMcc || sim->Mnc != Dev->IndMnc) {
            Dev->IndRegState     = reg;
            Dev->IndRegDataClass = availDc;
            Dev->IndMcc          = sim->Mcc;
            Dev->IndMnc          = sim->Mnc;
            outLen = BuildRegisterState(Dev, &cfg, out, sizeof(out));
            CellSendIndication(Dev, gUuidBasicConnect, MBIM_CID_REGISTER_STATE, out, outLen);
        }
    }

    /* 4. Live Signal Strength (RSRP/SNR 0..5 signal bars in Taskbar & Quick Settings) */
    {
        ULONG sysType = (Dev->SwRadioOn && cfg.ModemReady && sim->CardState == 1u && sim->RegState == 1u)
                        ? CellDataClassForRat(sim->Rat, Dev->Ex2) : 0u;
        LONG diff = (LONG)sim->RsrpDbm - (LONG)Dev->IndRsrpDbm;
        LONG thresh = (Dev->RsrpThreshold >= 1u && Dev->RsrpThreshold <= 10u) ? (LONG)Dev->RsrpThreshold : 2;
        if (diff < 0) diff = -diff;

        if (sysType != Dev->IndSigSysType || sim->Bars != Dev->IndBars || diff >= thresh) {
            Dev->IndSigSysType = sysType;
            Dev->IndRsrpDbm    = sim->RsrpDbm;
            Dev->IndBars       = sim->Bars;
            outLen = BuildSignalState(Dev, &cfg, out);
            CellSendIndication(Dev, gUuidBasicConnect, MBIM_CID_SIGNAL_STATE, out, outLen);
        }
    }

    /* 5. Connected Session Link Drop / IP Reconfig Notifications */
    if (Dev->SessionActive[0] && (!cfg.LinkUp || !Dev->SwRadioOn || sim->RegState != 1u)) {
        Dev->SessionActive[0] = FALSE;
        outLen = BuildConnectInfo(Dev, &cfg, 0u, out);
        CellSendIndication(Dev, gUuidBasicConnect, MBIM_CID_CONNECT, out, outLen);
    } else if (Dev->SessionActive[0] && cfg.LinkUp &&
               (cfg.Ipv4Addr != Dev->IndIpv4Addr || !RtlEqualMemory(cfg.Ipv6Addr, Dev->IndIpv6Addr, 16u))) {
        Dev->IndIpv4Addr = cfg.Ipv4Addr;
        RtlCopyMemory(Dev->IndIpv6Addr, cfg.Ipv6Addr, 16u);
        outLen = BuildIpConfiguration(Dev, &cfg, 0u, out, sizeof(out));
        if (outLen > 0u) {
            CellSendIndication(Dev, gUuidBasicConnect, MBIM_CID_IP_CONFIGURATION, out, outLen);
        }
    }

    /* 6. Packet Service State (triggers WwanSvc auto-CONNECT once Attached!) */
    {
        ULONG curDc = 0;
        ULONG pkt = CellPacketServiceState(Dev, &cfg, slot, &curDc);
        if (pkt != Dev->IndPktState || curDc != Dev->IndPktDataClass) {
            Dev->IndPktState     = pkt;
            Dev->IndPktDataClass = curDc;
            outLen = BuildPacketService(Dev, &cfg, out);
            CellSendIndication(Dev, gUuidBasicConnect, MBIM_CID_PACKET_SERVICE, out, outLen);
        }
    }
}

static VOID
CellPublishDiagTelemetry(BCELL_DEVICE *Dev)
{
    BIXI_MODEM_NET_CONFIG cfg;
    UCHAR slot;
    WCHAR summary[192];

    CellSnapshotConfig(Dev, &cfg);
    slot = CellActiveSlot(Dev, &cfg);

    RegDword(L"ProviderBound", Dev->Provider ? 1u : 0u);
    RegDword(L"MbimOpen",      Dev->MbimOpen ? 1u : 0u);
    RegDword(L"MbimEx2",       Dev->Ex2 ? 1u : 0u);
    RegDword(L"SwRadioOn",     Dev->SwRadioOn ? 1u : 0u);
    RegDword(L"SubListCount",  Dev->SubListCount);
    RegDword(L"SubBasicMask",  Dev->SubBasicAll ? 0xFFFFFFFFu : Dev->SubBasicMask);
    RegDword(L"SubExtMask",    Dev->SubExtAll ? 0xFFFFFFFFu : Dev->SubExtMask);
    RegDword(L"SessionActive", Dev->SessionActive[0] ? 1u : 0u);
    RegDword(L"ActiveSlot",    (ULONG)slot);
    RegDword(L"ModemLinkUp",   cfg.LinkUp ? 1u : 0u);
    RegDword(L"V4Up",          cfg.V4Up ? 1u : 0u);
    RegDword(L"V6Up",          cfg.V6Up ? 1u : 0u);
    RegDword(L"Mtu",           cfg.Mtu);
    RegDword(L"SignalBars",    (ULONG)cfg.Sim[slot].Bars);
    RegDword(L"Rat",           (ULONG)cfg.Sim[slot].Rat);
    RegDword(L"CmdCount",      (ULONG)Dev->CmdCount);
    RegDword(L"CmdDoneCount",  (ULONG)Dev->CmdDoneCount);
    RegDword(L"IndCount",      (ULONG)Dev->IndCount);
    RegDword(L"RecvCallbacks", (ULONG)Dev->RecvCallbacks);
    RegDword(L"RespDrops",     (ULONG)Dev->RespDrops);
    RegDword(L"ConnectCmds",   (ULONG)Dev->ConnectCmds);
    RegDword(L"IpCfgCmds",     (ULONG)Dev->IpCfgCmds);
    RegDword(L"TxPkts",        (ULONG)Dev->TxPkts);
    RegDword(L"RxPkts",        (ULONG)Dev->RxPkts);
    RegDword(L"TxDrops",       (ULONG)Dev->TxDrops);
    RegDword(L"RxDrops",       (ULONG)Dev->RxDrops);
    RegDword(L"TxWaits",       (ULONG)Dev->TxWaits);
    if (Dev->LastCids[0] != L'\0') {
        RegStr(L"LastCids", Dev->LastCids);
    }

    (VOID)RtlStringCchPrintfW(summary, RTL_NUMBER_OF(summary),
                              L"mbbcx=v0.8.4 open=%u ex2=%u sw=%u sess=%u link=%u(%u,%u) rat=%u bars=%u rsrp=%d cmd=%ld ind=%ld tx=%ld rx=%ld",
                              Dev->MbimOpen ? 1u : 0u, Dev->Ex2 ? 1u : 0u, Dev->SwRadioOn ? 1u : 0u,
                              Dev->SessionActive[0] ? 1u : 0u,
                              cfg.LinkUp ? 1u : 0u, cfg.V4Up ? 1u : 0u, cfg.V6Up ? 1u : 0u,
                              (ULONG)cfg.Sim[slot].Rat, (ULONG)cfg.Sim[slot].Bars, (INT)cfg.Sim[slot].RsrpDbm,
                              Dev->CmdCount, Dev->IndCount, Dev->TxPkts, Dev->RxPkts);
    RegStr(L"Summary", summary);
}

static VOID
CellMbimWorker(PVOID Context)
{
    BCELL_DEVICE *dev = (BCELL_DEVICE *)Context;
    BCELL_MBIM_CMD *cmdBuf;
    ULONG tick = 0;

    cmdBuf = (BCELL_MBIM_CMD *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*cmdBuf), BCELL_POOL_TAG);

    while (!dev->Stopping) {
        LARGE_INTEGER waitTo;
        BOOLEAN popped;

        /* 1. Drain all pending MBIM commands from MbbCx */
        for (;;) {
            popped = FALSE;
            WdfSpinLockAcquire(dev->MbimLock);
            if (cmdBuf && dev->CmdRing && dev->CmdTail != dev->CmdHead) {
                BCELL_MBIM_CMD *src = &dev->CmdRing[dev->CmdTail];
                cmdBuf->Len = src->Len;
                RtlCopyMemory(cmdBuf->Data, src->Data, src->Len);
                dev->CmdTail = (dev->CmdTail + 1u) % BCELL_CMD_SLOTS;
                popped = TRUE;
            }
            WdfSpinLockRelease(dev->MbimLock);

            if (!popped || dev->Stopping) break;
            CellProcessMbimMessage(dev, cmdBuf->Data, cmdBuf->Len);
        }

        if (dev->Stopping) break;

        /* 2. Push subscribed state transitions from BixiModem */
        if (InterlockedExchange(&dev->CfgDirty, 0) != 0 || (tick % 2u) == 0u) {
            CellPushLiveIndications(dev);
        }

        /* 3. Non-reentrantly kick MbbCx for any remaining queued response or indication */
        CellPumpResponseAvailable(dev);

        if ((tick % 2u) == 0u) {
            CellPublishDiagTelemetry(dev);
        }

        tick++;
        waitTo.QuadPart = -1000LL * 10000LL; /* 1 s periodic heartbeat */
        (VOID)KeWaitForSingleObject(&dev->WorkerEvent, Executive, KernelMode, FALSE, &waitTo);
    }

    if (cmdBuf) ExFreePoolWithTag(cmdBuf, BCELL_POOL_TAG);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* ---- MBBCx Control Callbacks ---- */
static VOID
CellEnqueueMbimCmdLocked(BCELL_DEVICE *Dev, const UCHAR *Data, ULONG Len)
{
    if (!Dev->CmdRing || Len < 12u || Len > BCELL_MBIM_CMD_MAX) return;
    if ((Dev->CmdHead + 1u) % BCELL_CMD_SLOTS == Dev->CmdTail) return;
    RtlCopyMemory(Dev->CmdRing[Dev->CmdHead].Data, Data, Len);
    Dev->CmdRing[Dev->CmdHead].Len = Len;
    Dev->CmdHead = (Dev->CmdHead + 1u) % BCELL_CMD_SLOTS;
}

VOID
CellSendMbimFragment(WDFDEVICE Device, MBBREQUEST SendRequest)
{
    BCELL_DEVICE *dev = CellGetDevice(Device);
    size_t bufSize = 0;
    const UCHAR *buf = (const UCHAR *)MbbRequestGetBuffer(SendRequest, &bufSize);
    BOOLEAN wake = FALSE;

    if (!buf || bufSize < 12u || bufSize > BCELL_MBIM_CMD_MAX) {
        MbbRequestComplete(SendRequest, STATUS_INVALID_PARAMETER);
        return;
    }

    WdfSpinLockAcquire(dev->MbimLock);
    {
        ULONG msgType = Rd32(buf + 0);
        if (msgType == MBIM_COMMAND_MSG && bufSize >= 20u) {
            ULONG totalFrags = Rd32(buf + 12);
            ULONG curFrag    = Rd32(buf + 16);

            if (totalFrags <= 1u) {
                dev->ReasmExpectedFrags = 0u;
                CellEnqueueMbimCmdLocked(dev, buf, (ULONG)bufSize);
                wake = TRUE;
            } else if (dev->ReasmBuf) {
                if (curFrag == 0u && bufSize >= 48u) {
                    RtlCopyMemory(dev->ReasmBuf, buf, bufSize);
                    dev->ReasmLen           = (ULONG)bufSize;
                    dev->ReasmExpectedFrags = totalFrags;
                    dev->ReasmNextFrag      = 1u;
                } else if (curFrag == dev->ReasmNextFrag && totalFrags == dev->ReasmExpectedFrags && bufSize > 20u) {
                    ULONG chunk = (ULONG)(bufSize - 20u);
                    if (dev->ReasmLen + chunk <= BCELL_MBIM_CMD_MAX) {
                        RtlCopyMemory(dev->ReasmBuf + dev->ReasmLen, buf + 20u, chunk);
                        dev->ReasmLen += chunk;
                        dev->ReasmNextFrag++;
                        if (dev->ReasmNextFrag == dev->ReasmExpectedFrags) {
                            Wr32(dev->ReasmBuf + 4,  dev->ReasmLen);
                            Wr32(dev->ReasmBuf + 12, 1u);
                            Wr32(dev->ReasmBuf + 16, 0u);
                            Wr32(dev->ReasmBuf + 44, dev->ReasmLen - 48u);
                            CellEnqueueMbimCmdLocked(dev, dev->ReasmBuf, dev->ReasmLen);
                            dev->ReasmExpectedFrags = 0u;
                            wake = TRUE;
                        }
                    } else {
                        dev->ReasmExpectedFrags = 0u;
                    }
                } else {
                    dev->ReasmExpectedFrags = 0u;
                }
            }
        } else {
            CellEnqueueMbimCmdLocked(dev, buf, (ULONG)bufSize);
            wake = TRUE;
        }
    }
    WdfSpinLockRelease(dev->MbimLock);

    MbbRequestComplete(SendRequest, STATUS_SUCCESS);
    if (wake) {
        KeSetEvent(&dev->WorkerEvent, IO_NO_INCREMENT, FALSE);
    }
}

VOID
CellReceiveMbimFragment(WDFDEVICE Device, MBBREQUEST ReceiveRequest)
{
    BCELL_DEVICE *dev = CellGetDevice(Device);
    size_t cap = 0;
    UCHAR *dst = (UCHAR *)MbbRequestGetBuffer(ReceiveRequest, &cap);
    NTSTATUS st = STATUS_NO_MORE_FILES;
    ULONG copied = 0;
    BOOLEAN hasMore = FALSE;

    WdfSpinLockAcquire(dev->MbimLock);
    /* Always drain priority command responses (OPEN/CLOSE/COMMAND_DONE) before unsolicited indications */
    if (dev->RespRing && dev->RespTail != dev->RespHead) {
        BCELL_MBIM_RESP *slot = &dev->RespRing[dev->RespTail];
        if (!dst || cap < slot->Len) {
            st = STATUS_BUFFER_OVERFLOW;
        } else {
            RtlCopyMemory(dst, slot->Data, slot->Len);
            copied = slot->Len;
            dev->RespTail = (dev->RespTail + 1u) % BCELL_RESP_SLOTS;
            st = STATUS_SUCCESS;
        }
    } else if (dev->InD0 && dev->IndRing && dev->IndTail != dev->IndHead) {
        BCELL_MBIM_RESP *slot = &dev->IndRing[dev->IndTail];
        if (!dst || cap < slot->Len) {
            st = STATUS_BUFFER_OVERFLOW;
        } else {
            RtlCopyMemory(dst, slot->Data, slot->Len);
            copied = slot->Len;
            dev->IndTail = (dev->IndTail + 1u) % BCELL_RESP_SLOTS;
            st = STATUS_SUCCESS;
        }
    }
    dev->RespInFlight = TRUE;
    WdfSpinLockRelease(dev->MbimLock);

    InterlockedIncrement(&dev->RecvCallbacks);
    MbbRequestCompleteWithInformation(ReceiveRequest, st, copied);

    WdfSpinLockAcquire(dev->MbimLock);
    dev->RespInFlight = FALSE;
    hasMore = !dev->Stopping &&
              ((dev->RespRing && dev->RespTail != dev->RespHead) ||
               (dev->InD0 && dev->IndRing && dev->IndTail != dev->IndHead));
    WdfSpinLockRelease(dev->MbimLock);

    /* Wake PASSIVE_LEVEL worker to invoke MbbDeviceResponseAvailable without re-entering Receive callback */
    if (hasMore) {
        KeSetEvent(&dev->WorkerEvent, IO_NO_INCREMENT, FALSE);
    }
}

VOID
CellSendDeviceServiceSessionData(WDFDEVICE Device, DSS_SESSION_ID SessionId, WDFMEMORY Data)
{
    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(SessionId);
    MbbDeviceSendDeviceServiceSessionDataComplete(Data, STATUS_NOT_SUPPORTED);
}

/* ---- \Callback\BixiModemLink Client Callbacks (<= DISPATCH_LEVEL) ---- */
static VOID
CellOnConfigUpdate(PVOID Context, const BIXI_MODEM_NET_CONFIG *Cfg)
{
    BCELL_DEVICE *dev = (BCELL_DEVICE *)Context;
    if (!dev || !Cfg || dev->Stopping) return;

    WdfSpinLockAcquire(dev->CfgLock);
    dev->Cfg = *Cfg;
    WdfSpinLockRelease(dev->CfgLock);

    InterlockedExchange(&dev->CfgDirty, 1);
    KeSetEvent(&dev->WorkerEvent, IO_NO_INCREMENT, FALSE);
}

static VOID
CellOnRxIpPacket(PVOID Context, const UCHAR *IpPkt, ULONG IpLen)
{
    BCELL_DEVICE *dev = (BCELL_DEVICE *)Context;
    NETPACKETQUEUE rxq;
    UCHAR ver;

    if (!dev || !IpPkt || IpLen < 20u || IpLen > BCELL_FRAME_MAX || dev->Stopping) return;
    if (!dev->SessionActive[0]) return;

    ver = IpPkt[0] >> 4;
    if (ver != 4u && ver != 6u) {
        InterlockedIncrement(&dev->RxDrops);
        return;
    }

    WdfSpinLockAcquire(dev->RxLock);
    if (!dev->RxRing || ((dev->RxHead + 1u) % BCELL_RX_SLOTS == dev->RxTail)) {
        InterlockedIncrement(&dev->RxDrops);
    } else {
        BCELL_RX_SLOT *s = &dev->RxRing[dev->RxHead];
        RtlCopyMemory(s->Data, IpPkt, IpLen);
        s->Bytes = IpLen;
        dev->RxHead = (dev->RxHead + 1u) % BCELL_RX_SLOTS;
    }
    rxq = dev->RxQueue;
    if (rxq && dev->RxRing && InterlockedExchange(&dev->RxNotify, 0) != 0) {
        NetRxQueueNotifyMoreReceivedPacketsAvailable(rxq);
    }
    WdfSpinLockRelease(dev->RxLock);
}

static VOID
CellOnTxSpace(PVOID Context)
{
    BCELL_DEVICE *dev = (BCELL_DEVICE *)Context;
    NETPACKETQUEUE txq = NULL;
    BOOLEAN notify = FALSE;

    if (!dev || dev->Stopping) return;
    WdfSpinLockAcquire(dev->TxLock);
    dev->TxRoom = TRUE;
    if (dev->TxQueue && dev->TxNotify) {
        dev->TxNotify = FALSE;
        txq = dev->TxQueue;
        notify = TRUE;
    }
    WdfSpinLockRelease(dev->TxLock);

    if (notify && txq) {
        NetTxQueueNotifyMoreCompletedPacketsAvailable(txq);
    }
}

static VOID
CellLinkCallback(PVOID CallbackContext, PVOID Argument1, PVOID Argument2)
{
    BCELL_DEVICE *dev = (BCELL_DEVICE *)CallbackContext;
    ULONG_PTR code = (ULONG_PTR)Argument1;

    if (!dev || dev->Stopping) return;

    if (code == BixiModemLinkProviderUp) {
        BIXI_MODEM_LINK_PROVIDER *prov = (BIXI_MODEM_LINK_PROVIDER *)Argument2;
        BIXI_MODEM_NET_CONFIG snap;
        if (!prov || prov->Size < sizeof(*prov) || prov->Version != BIXI_MODEM_LINK_VERSION) return;

        RtlZeroMemory(&snap, sizeof(snap));
        if (prov->BindClient) prov->BindClient(prov->Context, &dev->Client);
        if (prov->QueryConfig) prov->QueryConfig(prov->Context, &snap);

        WdfSpinLockAcquire(dev->CfgLock);
        dev->Provider = prov;
        dev->Cfg      = snap;
        WdfSpinLockRelease(dev->CfgLock);

        InterlockedExchange(&dev->CfgDirty, 1);
        KeSetEvent(&dev->WorkerEvent, IO_NO_INCREMENT, FALSE);
    } else if (code == BixiModemLinkProviderDown) {
        WdfSpinLockAcquire(dev->CfgLock);
        dev->Provider      = NULL;
        dev->Cfg.LinkUp    = FALSE;
        dev->Cfg.V4Up      = FALSE;
        dev->Cfg.V6Up      = FALSE;
        WdfSpinLockRelease(dev->CfgLock);

        InterlockedExchange(&dev->CfgDirty, 1);
        KeSetEvent(&dev->WorkerEvent, IO_NO_INCREMENT, FALSE);
    }
}

static VOID
CellLinkInit(BCELL_DEVICE *Dev)
{
    UNICODE_STRING cbName;
    OBJECT_ATTRIBUTES oa;

    Dev->Client.Size           = sizeof(Dev->Client);
    Dev->Client.Version        = BIXI_MODEM_LINK_VERSION;
    Dev->Client.Context        = Dev;
    Dev->Client.OnConfigUpdate = CellOnConfigUpdate;
    Dev->Client.OnRxIpPacket   = CellOnRxIpPacket;
    Dev->Client.OnTxSpace      = CellOnTxSpace;

    RtlInitUnicodeString(&cbName, BIXI_MODEM_LINK_CALLBACK_NAME);
    InitializeObjectAttributes(&oa, &cbName, OBJ_CASE_INSENSITIVE | OBJ_PERMANENT | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (NT_SUCCESS(ExCreateCallback(&Dev->CbObj, &oa, TRUE, TRUE))) {
        Dev->CbReg = ExRegisterCallback(Dev->CbObj, CellLinkCallback, Dev);
        ExNotifyCallback(Dev->CbObj, (PVOID)(ULONG_PTR)BixiModemLinkClientHello, &Dev->Client);
    }
}

static VOID
CellLinkTeardown(BCELL_DEVICE *Dev)
{
    BIXI_MODEM_LINK_PROVIDER *prov = NULL;

    WdfSpinLockAcquire(Dev->CfgLock);
    prov = Dev->Provider;
    Dev->Provider = NULL;
    WdfSpinLockRelease(Dev->CfgLock);

    if (prov && prov->BindClient) {
        prov->BindClient(prov->Context, NULL);
    }
    if (Dev->CbObj) {
        ExNotifyCallback(Dev->CbObj, (PVOID)(ULONG_PTR)BixiModemLinkClientGoodbye, &Dev->Client);
    }
    if (Dev->CbReg) {
        ExUnregisterCallback(Dev->CbReg);
        Dev->CbReg = NULL;
    }
    if (Dev->CbObj) {
        ObDereferenceObject(Dev->CbObj);
        Dev->CbObj = NULL;
    }
}

/* ---- Pure Raw-IP ("ppip") NetAdapterCx 2.0 Datapath Callbacks ---- */
VOID
CellTxAdvance(NETPACKETQUEUE Queue)
{
    BCELL_QUEUE_CTX *q = CellGetQueue(Queue);
    BCELL_DEVICE *dev = q->Dev;
    NET_RING_COLLECTION const *rings = NetTxQueueGetRingCollection(Queue);
    NET_RING *pr = NetRingCollectionGetPacketRing(rings);
    NET_RING *fr = NetRingCollectionGetFragmentRing(rings);
    BIXI_MODEM_LINK_PROVIDER *prov;
    ULONG mtu;
    UINT32 pi = pr->BeginIndex;

    if (q->SessionId != 0u) {
        pr->BeginIndex = pr->NextIndex;
        fr->BeginIndex = fr->NextIndex;
        return;
    }

    WdfSpinLockAcquire(dev->CfgLock);
    prov = dev->Provider;
    mtu  = dev->Cfg.Mtu;
    WdfSpinLockRelease(dev->CfgLock);

    while (pi != pr->NextIndex) {
        NET_PACKET *pkt = NetRingGetPacketAtIndex(pr, pi);
        UINT32 fi = pkt->FragmentIndex;
        UCHAR ipPkt[BCELL_FRAME_MAX];
        ULONG total = 0;
        BOOLEAN oversize = FALSE;

        if (!pkt->Ignore && pkt->FragmentCount > 0u) {
            for (UINT32 c = 0; c < pkt->FragmentCount; c++) {
                NET_FRAGMENT *frag = NetRingGetFragmentAtIndex(fr, fi);
                const UCHAR *src = (const UCHAR *)NetExtensionGetFragmentVirtualAddressOffset(frag, &q->VaExt, fi);
                ULONG flen = (ULONG)frag->ValidLength;
                if (total + flen <= sizeof(ipPkt)) {
                    RtlCopyMemory(ipPkt + total, src, flen);
                    total += flen;
                } else {
                    oversize = TRUE;
                }
                fi = NetRingIncrementIndex(fr, fi);
            }

            if (oversize || total < 20u || !dev->SessionActive[0] || !prov || !prov->TxIpPacket) {
                InterlockedIncrement(&dev->TxDrops);
            } else {
                UCHAR ver = ipPkt[0] >> 4;
                if (ver == 4u) {
                    CellClampTcpMssIp4(ipPkt, total, mtu);
                } else if (ver == 6u) {
                    CellClampTcpMssIp6(ipPkt, total, mtu);
                }

                if (ver == 4u || ver == 6u) {
                    NTSTATUS st = prov->TxIpPacket(prov->Context, ipPkt, total);
                    if (st == STATUS_DEVICE_BUSY) {
                        WdfSpinLockAcquire(dev->TxLock);
                        dev->TxRoom = FALSE;
                        WdfSpinLockRelease(dev->TxLock);
                        InterlockedIncrement(&dev->TxWaits);
                        break;
                    }
                    if (NT_SUCCESS(st)) {
                        InterlockedIncrement(&dev->TxPkts);
                        InterlockedExchangeAdd64(&dev->TxBytes, (LONGLONG)total);
                    } else {
                        InterlockedIncrement(&dev->TxDrops);
                    }
                } else {
                    InterlockedIncrement(&dev->TxDrops);
                }
            }
        } else {
            for (UINT32 c = 0; c < pkt->FragmentCount; c++) {
                fi = NetRingIncrementIndex(fr, fi);
            }
        }

        fr->BeginIndex = fi;
        pi = NetRingIncrementIndex(pr, pi);
        pr->BeginIndex = pi;
    }
}

VOID
CellTxSetNotification(NETPACKETQUEUE Queue, BOOLEAN Enabled)
{
    BCELL_QUEUE_CTX *q = CellGetQueue(Queue);
    BCELL_DEVICE *dev = q->Dev;
    BOOLEAN notifyNow = FALSE;

    if (q->SessionId != 0u) return;

    WdfSpinLockAcquire(dev->TxLock);
    dev->TxNotify = Enabled;
    if (Enabled && dev->TxRoom) {
        dev->TxNotify = FALSE;
        notifyNow = TRUE;
    }
    WdfSpinLockRelease(dev->TxLock);

    if (notifyNow) {
        NetTxQueueNotifyMoreCompletedPacketsAvailable(Queue);
    }
}

VOID
CellTxCancel(NETPACKETQUEUE Queue)
{
    NET_RING_COLLECTION const *rings = NetTxQueueGetRingCollection(Queue);
    NET_RING *pr = NetRingCollectionGetPacketRing(rings);
    NET_RING *fr = NetRingCollectionGetFragmentRing(rings);
    pr->BeginIndex = pr->NextIndex;
    fr->BeginIndex = fr->NextIndex;
}

VOID
CellTxDestroy(WDFOBJECT Object)
{
    BCELL_QUEUE_CTX *q = CellGetQueue(Object);
    BCELL_DEVICE *dev = q->Dev;
    if (dev && q->SessionId == 0u) {
        WdfSpinLockAcquire(dev->TxLock);
        if (dev->TxQueue == (NETPACKETQUEUE)Object) {
            dev->TxQueue  = NULL;
            dev->TxNotify = FALSE;
        }
        WdfSpinLockRelease(dev->TxLock);
    }
}

VOID
CellRxAdvance(NETPACKETQUEUE Queue)
{
    BCELL_QUEUE_CTX *q = CellGetQueue(Queue);
    BCELL_DEVICE *dev = q->Dev;
    NET_RING_COLLECTION const *rings = NetRxQueueGetRingCollection(Queue);
    NET_RING *pr = NetRingCollectionGetPacketRing(rings);
    NET_RING *fr = NetRingCollectionGetFragmentRing(rings);

    if (q->SessionId != 0u) return;

    WdfSpinLockAcquire(dev->RxLock);
    while (dev->RxRing && dev->RxTail != dev->RxHead &&
           pr->BeginIndex != pr->NextIndex &&
           fr->BeginIndex != fr->NextIndex) {
        BCELL_RX_SLOT *s = &dev->RxRing[dev->RxTail];
        UINT32 pi = pr->BeginIndex;
        UINT32 fi = fr->BeginIndex;
        NET_PACKET *pkt = NetRingGetPacketAtIndex(pr, pi);
        NET_FRAGMENT *frag = NetRingGetFragmentAtIndex(fr, fi);

        dev->RxTail = (dev->RxTail + 1u) % BCELL_RX_SLOTS;

        /* CRITICAL ppip rule: preserve NetAdapterCx's pre-set frag->Offset headroom! */
        if (frag->Offset + s->Bytes > frag->Capacity) {
            InterlockedIncrement(&dev->RxDrops);
            continue;
        }

        {
            UCHAR *dst = (UCHAR *)NetExtensionGetFragmentVirtualAddressOffset(frag, &q->VaExt, fi);
            RtlCopyMemory(dst, s->Data, s->Bytes);
        }
        frag->ValidLength  = s->Bytes;
        pkt->FragmentIndex = fi;
        pkt->FragmentCount = 1u;
        RtlZeroMemory(&pkt->Layout, sizeof(pkt->Layout));

        fr->BeginIndex = NetRingIncrementIndex(fr, fi);
        pr->BeginIndex = NetRingIncrementIndex(pr, pi);

        InterlockedIncrement(&dev->RxPkts);
        InterlockedExchangeAdd64(&dev->RxBytes, (LONGLONG)s->Bytes);
    }
    WdfSpinLockRelease(dev->RxLock);
}

VOID
CellRxSetNotification(NETPACKETQUEUE Queue, BOOLEAN Enabled)
{
    BCELL_QUEUE_CTX *q = CellGetQueue(Queue);
    BCELL_DEVICE *dev = q->Dev;
    BOOLEAN hasData = FALSE;

    if (q->SessionId != 0u) return;

    WdfSpinLockAcquire(dev->RxLock);
    InterlockedExchange(&dev->RxNotify, Enabled ? 1 : 0);
    if (Enabled && dev->RxRing && dev->RxTail != dev->RxHead) {
        InterlockedExchange(&dev->RxNotify, 0);
        hasData = TRUE;
    }
    WdfSpinLockRelease(dev->RxLock);

    if (hasData) {
        NetRxQueueNotifyMoreReceivedPacketsAvailable(Queue);
    }
}

VOID
CellRxCancel(NETPACKETQUEUE Queue)
{
    BCELL_QUEUE_CTX *q = CellGetQueue(Queue);
    BCELL_DEVICE *dev = q->Dev;
    NET_RING_COLLECTION const *rings = NetRxQueueGetRingCollection(Queue);
    NET_RING *pr = NetRingCollectionGetPacketRing(rings);
    NET_RING *fr = NetRingCollectionGetFragmentRing(rings);

    if (dev && q->SessionId == 0u) {
        WdfSpinLockAcquire(dev->RxLock);
        dev->RxTail = dev->RxHead;
        WdfSpinLockRelease(dev->RxLock);
    }
    pr->BeginIndex = pr->NextIndex;
    fr->BeginIndex = fr->NextIndex;
}

VOID
CellRxDestroy(WDFOBJECT Object)
{
    BCELL_QUEUE_CTX *q = CellGetQueue(Object);
    BCELL_DEVICE *dev = q->Dev;
    if (dev && q->SessionId == 0u) {
        WdfSpinLockAcquire(dev->RxLock);
        if (dev->RxQueue == (NETPACKETQUEUE)Object) {
            dev->RxQueue = NULL;
            InterlockedExchange(&dev->RxNotify, 0);
        }
        WdfSpinLockRelease(dev->RxLock);
    }
}

NTSTATUS
CellCreateTxQueue(NETADAPTER Adapter, NETTXQUEUE_INIT *TxQueueInit)
{
    BCELL_ADAPTER_CTX *adpCtx = CellGetAdapter(Adapter);
    BCELL_DEVICE *dev = adpCtx->Dev;
    NET_PACKET_QUEUE_CONFIG cfg;
    WDF_OBJECT_ATTRIBUTES attr;
    NETPACKETQUEUE txq;
    BCELL_QUEUE_CTX *q;
    NET_EXTENSION_QUERY ext;
    NTSTATUS st;

    NET_PACKET_QUEUE_CONFIG_INIT(&cfg, CellTxAdvance, CellTxSetNotification, CellTxCancel);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, BCELL_QUEUE_CTX);
    attr.EvtDestroyCallback = CellTxDestroy;

    st = NetTxQueueCreate(TxQueueInit, &attr, &cfg, &txq);
    if (!NT_SUCCESS(st)) return st;

    q = CellGetQueue(txq);
    q->Dev       = dev;
    q->SessionId = adpCtx->SessionId;
    NET_EXTENSION_QUERY_INIT(&ext, NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_NAME,
                             NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_VERSION_1,
                             NetExtensionTypeFragment);
    NetTxQueueGetExtension(txq, &ext, &q->VaExt);

    if (adpCtx->SessionId == 0u) {
        WdfSpinLockAcquire(dev->TxLock);
        dev->TxQueue  = txq;
        dev->TxRoom   = TRUE;
        dev->TxNotify = FALSE;
        WdfSpinLockRelease(dev->TxLock);
    }
    return STATUS_SUCCESS;
}

NTSTATUS
CellCreateRxQueue(NETADAPTER Adapter, NETRXQUEUE_INIT *RxQueueInit)
{
    BCELL_ADAPTER_CTX *adpCtx = CellGetAdapter(Adapter);
    BCELL_DEVICE *dev = adpCtx->Dev;
    NET_PACKET_QUEUE_CONFIG cfg;
    WDF_OBJECT_ATTRIBUTES attr;
    NETPACKETQUEUE rxq;
    BCELL_QUEUE_CTX *q;
    NET_EXTENSION_QUERY ext;
    NTSTATUS st;

    NET_PACKET_QUEUE_CONFIG_INIT(&cfg, CellRxAdvance, CellRxSetNotification, CellRxCancel);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, BCELL_QUEUE_CTX);
    attr.EvtDestroyCallback = CellRxDestroy;

    st = NetRxQueueCreate(RxQueueInit, &attr, &cfg, &rxq);
    if (!NT_SUCCESS(st)) return st;

    q = CellGetQueue(rxq);
    q->Dev       = dev;
    q->SessionId = adpCtx->SessionId;
    NET_EXTENSION_QUERY_INIT(&ext, NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_NAME,
                             NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_VERSION_1,
                             NetExtensionTypeFragment);
    NetRxQueueGetExtension(rxq, &ext, &q->VaExt);

    if (adpCtx->SessionId == 0u) {
        WdfSpinLockAcquire(dev->RxLock);
        dev->RxQueue = rxq;
        InterlockedExchange(&dev->RxNotify, 0);
        WdfSpinLockRelease(dev->RxLock);
    }
    return STATUS_SUCCESS;
}

/* ---- MBBCx Adapter Creation & WDF PnP/Power Lifecycle ---- */
NTSTATUS
CellCreateAdapter(WDFDEVICE Device, NETADAPTER_INIT *AdapterInit)
{
    BCELL_DEVICE *dev = CellGetDevice(Device);
    NET_ADAPTER_DATAPATH_CALLBACKS dp;
    WDF_OBJECT_ATTRIBUTES adpAttr;
    NETADAPTER adapter;
    BCELL_ADAPTER_CTX *adpCtx;
    NET_ADAPTER_LINK_LAYER_CAPABILITIES llCaps;
    NET_ADAPTER_TX_CAPABILITIES txCaps;
    NET_ADAPTER_RX_CAPABILITIES rxCaps;
    NTSTATUS st;

    NET_ADAPTER_DATAPATH_CALLBACKS_INIT(&dp, CellCreateTxQueue, CellCreateRxQueue);
    NetAdapterInitSetDatapathCallbacks(AdapterInit, &dp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&adpAttr, BCELL_ADAPTER_CTX);
    st = NetAdapterCreate(AdapterInit, &adpAttr, &adapter);
    if (!NT_SUCCESS(st)) return st;

    st = MbbAdapterInitialize(adapter);
    if (!NT_SUCCESS(st)) return st;

    adpCtx            = CellGetAdapter(adapter);
    adpCtx->Dev       = dev;
    adpCtx->SessionId = MbbAdapterGetSessionId(adapter);
    if (adpCtx->SessionId == 0u) {
        dev->PrimaryAdapter = adapter;
    }

    NET_ADAPTER_LINK_LAYER_CAPABILITIES_INIT(&llCaps, 2000000000ULL, 2000000000ULL);
    NetAdapterSetLinkLayerCapabilities(adapter, &llCaps);
    NetAdapterSetLinkLayerMtuSize(adapter, BCELL_MTU_MAX);

    NET_ADAPTER_TX_CAPABILITIES_INIT(&txCaps, 1u);
    NET_ADAPTER_RX_CAPABILITIES_INIT_SYSTEM_MANAGED(&rxCaps, BCELL_FRAME_MAX, 1u);
    NetAdapterSetDataPathCapabilities(adapter, &txCaps, &rxCaps);

    /*
     * MBBCx 1.0 + NetAdapterCx 2.0 contract: client driver MUST call NetAdapterStart(adapter)
     * inside EvtMbbDeviceCreateAdapter so NetAdapterCx binds NDIS and publishes GUID_NDIS_LAN_CLASS
     * ({ad498944-762f-11d0-8dcb-00c04fc3358c}) for NdisUio / WwanSvc enumeration.
     */
    return NetAdapterStart(adapter);
}

static NTSTATUS
CellStartWorker(BCELL_DEVICE *Dev)
{
    HANDLE hThread = NULL;
    NTSTATUS st;

    if (!Dev) return STATUS_INVALID_PARAMETER;
    if (Dev->WorkerThread) return STATUS_SUCCESS;

    InterlockedExchange(&Dev->Stopping, 0);
    st = PsCreateSystemThread(&hThread, THREAD_ALL_ACCESS, NULL, NULL, NULL, CellMbimWorker, Dev);
    if (!NT_SUCCESS(st)) return st;

    (VOID)ObReferenceObjectByHandle(hThread, THREAD_ALL_ACCESS, *PsThreadType, KernelMode,
                                    (PVOID *)&Dev->WorkerThread, NULL);
    ZwClose(hThread);
    return STATUS_SUCCESS;
}

static VOID
CellStopWorker(BCELL_DEVICE *Dev)
{
    if (!Dev) return;

    InterlockedExchange(&Dev->InD0, 0);
    InterlockedExchange(&Dev->Stopping, 1);
    KeSetEvent(&Dev->WorkerEvent, IO_NO_INCREMENT, FALSE);

    if (Dev->WorkerThread) {
        (VOID)KeWaitForSingleObject(Dev->WorkerThread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(Dev->WorkerThread);
        Dev->WorkerThread = NULL;
    }
}

NTSTATUS
CellPrepareHardware(WDFDEVICE Device, WDFCMRESLIST ResourcesRaw, WDFCMRESLIST ResourcesTranslated)
{
    BCELL_DEVICE *dev = CellGetDevice(Device);
    MBB_DEVICE_MBIM_PARAMETERS mbimParams;
    NTSTATUS st;
    UNREFERENCED_PARAMETER(ResourcesRaw);
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    InterlockedExchange(&dev->InD0, 1);
    st = CellStartWorker(dev);
    if (!NT_SUCCESS(st)) return st;

    MBB_DEVICE_MBIM_PARAMETERS_INIT(&mbimParams,
                                    MbbMbimVersion1Dot0Errata,
                                    BCELL_MBIM_CMD_MAX,
                                    MbbMbimExtendedVersion1Dot0);
    MbbDeviceSetMbimParameters(Device, &mbimParams);
    return STATUS_SUCCESS;
}

NTSTATUS
CellReleaseHardware(WDFDEVICE Device, WDFCMRESLIST ResourcesTranslated)
{
    BCELL_DEVICE *dev = CellGetDevice(Device);
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    CellStopWorker(dev);
    return STATUS_SUCCESS;
}

NTSTATUS
CellD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState)
{
    BCELL_DEVICE *dev = CellGetDevice(Device);
    UNREFERENCED_PARAMETER(PreviousState);

    InterlockedExchange(&dev->InD0, 1);
    InterlockedExchange(&dev->CfgDirty, 1);
    KeSetEvent(&dev->WorkerEvent, IO_NO_INCREMENT, FALSE);
    return STATUS_SUCCESS;
}

NTSTATUS
CellD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE TargetState)
{
    BCELL_DEVICE *dev = CellGetDevice(Device);
    UNREFERENCED_PARAMETER(TargetState);

    InterlockedExchange(&dev->InD0, 0);
    if (dev->MbimLock) {
        WdfSpinLockAcquire(dev->MbimLock);
        dev->IndTail = dev->IndHead;
        WdfSpinLockRelease(dev->MbimLock);
    }
    KeSetEvent(&dev->WorkerEvent, IO_NO_INCREMENT, FALSE);
    return STATUS_SUCCESS;
}

static VOID
CellTeardownResources(BCELL_DEVICE *Dev)
{
    if (!Dev) return;

    CellStopWorker(Dev);
    CellLinkTeardown(Dev);

    if (Dev->RxLock) {
        BCELL_RX_SLOT *rxRing = NULL;
        WdfSpinLockAcquire(Dev->RxLock);
        rxRing = Dev->RxRing;
        Dev->RxRing = NULL;
        WdfSpinLockRelease(Dev->RxLock);
        if (rxRing) ExFreePoolWithTag(rxRing, BCELL_POOL_TAG);
    }

    if (Dev->MbimLock) {
        BCELL_MBIM_CMD  *cmdRing  = NULL;
        BCELL_MBIM_RESP *respRing = NULL;
        BCELL_MBIM_RESP *indRing  = NULL;
        UCHAR           *reasm    = NULL;
        WdfSpinLockAcquire(Dev->MbimLock);
        cmdRing       = Dev->CmdRing;
        respRing      = Dev->RespRing;
        indRing       = Dev->IndRing;
        reasm         = Dev->ReasmBuf;
        Dev->CmdRing  = NULL;
        Dev->RespRing = NULL;
        Dev->IndRing  = NULL;
        Dev->ReasmBuf = NULL;
        WdfSpinLockRelease(Dev->MbimLock);
        if (cmdRing)  ExFreePoolWithTag(cmdRing,  BCELL_POOL_TAG);
        if (respRing) ExFreePoolWithTag(respRing, BCELL_POOL_TAG);
        if (indRing)  ExFreePoolWithTag(indRing,  BCELL_POOL_TAG);
        if (reasm)    ExFreePoolWithTag(reasm,    BCELL_POOL_TAG);
    }
}

VOID
CellDeviceCleanup(WDFOBJECT Object)
{
    CellTeardownResources(CellGetDevice((WDFDEVICE)Object));
}

static ULONG
CellQueryArmGuard(VOID)
{
    UNICODE_STRING keyPath, valName;
    OBJECT_ATTRIBUTES oa;
    HANDLE hKey = NULL;
    UCHAR buf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + 16];
    ULONG resLen = 0, arm = 2u;

    RtlInitUnicodeString(&keyPath, L"\\Registry\\Machine\\System\\CurrentControlSet\\Services\\BixiCell\\Parameters");
    InitializeObjectAttributes(&oa, &keyPath, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (!NT_SUCCESS(ZwOpenKey(&hKey, KEY_READ | KEY_WRITE, &oa))) return 2u;

    RtlInitUnicodeString(&valName, L"Arm");
    if (NT_SUCCESS(ZwQueryValueKey(hKey, &valName, KeyValuePartialInformation, buf, sizeof(buf), &resLen))) {
        PKEY_VALUE_PARTIAL_INFORMATION info = (PKEY_VALUE_PARTIAL_INFORMATION)buf;
        if (info->Type == REG_DWORD && info->DataLength == sizeof(ULONG)) {
            RtlCopyMemory(&arm, info->Data, sizeof(ULONG));
        }
    }
    if (arm == 1u) {
        ULONG zero = 0u;
        (VOID)ZwSetValueKey(hKey, &valName, 0, REG_DWORD, &zero, sizeof(zero));
    }
    ZwClose(hKey);
    return arm;
}

NTSTATUS
CellDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnpCbs;
    WDF_OBJECT_ATTRIBUTES devAttr, lockAttr;
    WDFDEVICE device;
    BCELL_DEVICE *dev;
    MBB_DEVICE_CONFIG mbbCfg;
    NTSTATUS st;

    UNREFERENCED_PARAMETER(Driver);

    if (CellQueryArmGuard() == 0u) {
        RegStr(L"Summary", L"Arm=0 -> BixiCell disabled by boot guard");
        return STATUS_DEVICE_NOT_READY;
    }

    st = NetDeviceInitConfig(DeviceInit);
    if (!NT_SUCCESS(st)) return st;

    st = MbbDeviceInitConfig(DeviceInit);
    if (!NT_SUCCESS(st)) return st;

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnpCbs);
    pnpCbs.EvtDevicePrepareHardware = CellPrepareHardware;
    pnpCbs.EvtDeviceReleaseHardware = CellReleaseHardware;
    pnpCbs.EvtDeviceD0Entry         = CellD0Entry;
    pnpCbs.EvtDeviceD0Exit          = CellD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnpCbs);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&devAttr, BCELL_DEVICE);
    devAttr.EvtCleanupCallback = CellDeviceCleanup;
    st = WdfDeviceCreate(&DeviceInit, &devAttr, &device);
    if (!NT_SUCCESS(st)) return st;

    dev = CellGetDevice(device);
    RtlZeroMemory(dev, sizeof(*dev));
    dev->Device          = device;
    dev->InD0            = 1;
    dev->SwRadioOn       = FALSE;
    dev->MaxFragmentSize = BCELL_MBIM_CMD_MAX;
    dev->SelectedSlot    = 0xFFu;
    dev->SignalInterval  = 5u;
    dev->RssiThreshold   = 2u;
    dev->ErrorThreshold  = 0xFFFFFFFFu;
    dev->RsrpThreshold   = 3u;
    dev->SnrThreshold    = 0xFFFFFFFFu;
    dev->TxRoom          = TRUE;
    dev->Cfg.Mtu         = BCELL_MTU_MAX;
    dev->Cfg.SlotCount   = 2u;
    for (ULONG s = 0; s < BCELL_MAX_SESSIONS; s++) {
        RtlCopyMemory(dev->SessionCtxType[s], gUuidContextInternet, 16u);
    }
    CellResetIndicationCache(dev);
    KeInitializeEvent(&dev->WorkerEvent, SynchronizationEvent, FALSE);

    WDF_OBJECT_ATTRIBUTES_INIT(&lockAttr);
    lockAttr.ParentObject = device;
    st = WdfSpinLockCreate(&lockAttr, &dev->CfgLock);
    if (!NT_SUCCESS(st)) return st;
    st = WdfSpinLockCreate(&lockAttr, &dev->MbimLock);
    if (!NT_SUCCESS(st)) return st;
    st = WdfSpinLockCreate(&lockAttr, &dev->RxLock);
    if (!NT_SUCCESS(st)) return st;
    st = WdfSpinLockCreate(&lockAttr, &dev->TxLock);
    if (!NT_SUCCESS(st)) return st;

    dev->RxRing   = (BCELL_RX_SLOT *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                                     sizeof(BCELL_RX_SLOT) * BCELL_RX_SLOTS, BCELL_POOL_TAG);
    dev->CmdRing  = (BCELL_MBIM_CMD *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                                      sizeof(BCELL_MBIM_CMD) * BCELL_CMD_SLOTS, BCELL_POOL_TAG);
    dev->RespRing = (BCELL_MBIM_RESP *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                                       sizeof(BCELL_MBIM_RESP) * BCELL_RESP_SLOTS, BCELL_POOL_TAG);
    dev->IndRing  = (BCELL_MBIM_RESP *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                                       sizeof(BCELL_MBIM_RESP) * BCELL_RESP_SLOTS, BCELL_POOL_TAG);
    dev->ReasmBuf = (UCHAR *)ExAllocatePool2(POOL_FLAG_NON_PAGED, BCELL_MBIM_CMD_MAX, BCELL_POOL_TAG);
    if (!dev->RxRing || !dev->CmdRing || !dev->RespRing || !dev->IndRing || !dev->ReasmBuf) {
        CellTeardownResources(dev);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    MBB_DEVICE_CONFIG_INIT(&mbbCfg,
                           CellSendMbimFragment,
                           CellReceiveMbimFragment,
                           CellSendDeviceServiceSessionData,
                           CellCreateAdapter);
    st = MbbDeviceInitialize(device, &mbbCfg);
    if (!NT_SUCCESS(st)) {
        CellTeardownResources(dev);
        return st;
    }

    CellLinkInit(dev);

    st = CellStartWorker(dev);
    if (!NT_SUCCESS(st)) {
        CellTeardownResources(dev);
        return st;
    }

    RegStr(L"Summary", L"BixiCell v0.8.4 MBBCx 1.0 + MBIMEx 2.0 5G WWAN driver initialized");
    return STATUS_SUCCESS;
}

NTSTATUS
DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG cfg;
    WDF_DRIVER_CONFIG_INIT(&cfg, CellDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}
