/*
 * BixiCell.c — Xiaomi MIX Flip 2 (bixi / SM8750-AB) Snapdragon X80 5G Cellular Adapter
 *
 * Pure NetAdapterCx 2.1 L2-over-RawIP virtual cellular Ethernet adapter paired with
 * BixiModem.sys (SM8750 IPA v5.5 + QMAP + QMI WDA/WDS Dual-Stack) via \Callback\BixiModemLink.
 *
 * Features:
 *   - Instant plug-and-play Windows 11 IPv4 + IPv6 Internet without wwansvc MBIM quirks:
 *     * Synthetic DHCPv4 server (DISCOVER->OFFER, REQUEST->ACK/NAK, INFORM->ACK) handing out
 *       the live carrier IPv4 address, widened CIDR subnet mask, gateway, DNS, and MTU.
 *     * DAD-safe virtual gateway ARP responder (never replies to Windows's own IPv4 address).
 *     * Synthetic RFC 4861 + RFC 8106 IPv6 Router Advertisement (SLAAC /64 + RDNSS + MTU)
 *       and DAD-safe Neighbor Advertisement responder, plus live QMAP IPv4/IPv6 forwarding.
 *   - Arm boot-loop guard (Arm=2 persistent, Arm=1 single-boot, Arm=0 disabled).
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#include <ntddk.h>
#include <wdf.h>
#include <ntstrsafe.h>
#include <netadaptercx.h>
#include <net/virtualaddress.h>
#include "bixi_modem_link.h"

#define BCELL_MTU        1400u
#define BCELL_FRAME_MAX  1536u
#define BCELL_RX_SLOTS   128u
#define BCELL_POOL_TAG   'lCxB'

/* Adapter MAC 02:42:49:58:49:50 & Virtual Gateway MAC 02:42:49:58:49:5E (distinct from BT 01 / Wi-Fi 08) */
static const UCHAR gAdapterMac[6] = { 0x02, 0x42, 0x49, 0x58, 0x49, 0x50 };
static const UCHAR gGatewayMac[6] = { 0x02, 0x42, 0x49, 0x58, 0x49, 0x5E };
static const UCHAR gBcastMac[6]   = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
static const UCHAR gDefaultGwLinkLocal[16] = {
    0xFE, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x42, 0x49, 0xFF, 0xFE, 0x58, 0x49, 0x5E
};
static const UCHAR gAllNodesMulticast[16] = {
    0xFF, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01
};
/* Fallback IPv6 DNS: 2400:3200::1 (AliDNS IPv6) */
static const UCHAR gFallbackDns6[16] = {
    0x24, 0x00, 0x32, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01
};

typedef struct _BCELL_RX_SLOT {
    ULONG Bytes;
    UCHAR Data[BCELL_FRAME_MAX];
} BCELL_RX_SLOT;

typedef struct _BCELL_DEVICE {
    WDFDEVICE                 Device;
    NETADAPTER                Adapter;
    WDFTIMER                  Timer;
    WDFSPINLOCK               Lock;
    WDFSPINLOCK               CfgLock;
    WDFSPINLOCK               RxLock;
    WDFSPINLOCK               TxLock;

    PCALLBACK_OBJECT          CbObj;
    PVOID                     CbReg;
    BIXI_MODEM_LINK_PROVIDER *Provider;
    BIXI_MODEM_LINK_CLIENT    Client;
    BIXI_MODEM_NET_CONFIG     Cfg;
    BOOLEAN                   MediaConnected;
    BOOLEAN                   RaSentAfterQueue;
    ULONG64                   LastLinkSpeed;

    NETPACKETQUEUE            TxQueue;
    BOOLEAN                   TxNotify;
    BOOLEAN                   TxRoom;

    NETPACKETQUEUE            RxQueue;
    LONG                      RxNotify;
    ULONG                     RxHead;
    ULONG                     RxTail;
    BCELL_RX_SLOT            *RxRing;

    volatile LONG             TxPkts;
    volatile LONG             RxPkts;
    volatile LONG             TxDrops;
    volatile LONG             RxDrops;
    volatile LONG             TxWaits;
    volatile LONG             DhcpReplies;
    volatile LONG             ArpReplies;
    volatile LONG             RaReplies;
} BCELL_DEVICE;

typedef struct _BCELL_ADAPTER_CTX {
    BCELL_DEVICE *Dev;
} BCELL_ADAPTER_CTX;

typedef struct _BCELL_QUEUE_CTX {
    BCELL_DEVICE  *Dev;
    NET_EXTENSION  VaExt;
} BCELL_QUEUE_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(BCELL_DEVICE,      CellGetDevice)
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(BCELL_ADAPTER_CTX, CellGetAdapter)
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(BCELL_QUEUE_CTX,   CellGetQueue)

DRIVER_INITIALIZE                         DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD                 CellDeviceAdd;
EVT_WDF_OBJECT_CONTEXT_CLEANUP            CellDeviceCleanup;
EVT_WDF_TIMER                             CellWatchdogTimer;
EVT_NET_ADAPTER_SET_RECEIVE_FILTER        CellSetReceiveFilter;
EVT_NET_ADAPTER_CREATE_TXQUEUE            CellCreateTxQueue;
EVT_NET_ADAPTER_CREATE_RXQUEUE            CellCreateRxQueue;
EVT_PACKET_QUEUE_ADVANCE                  CellTxAdvance;
EVT_PACKET_QUEUE_ADVANCE                  CellRxAdvance;
EVT_PACKET_QUEUE_CANCEL                   CellTxCancel;
EVT_PACKET_QUEUE_CANCEL                   CellRxCancel;
EVT_PACKET_QUEUE_SET_NOTIFICATION_ENABLED CellTxSetNotification;
EVT_PACKET_QUEUE_SET_NOTIFICATION_ENABLED CellRxSetNotification;
EVT_WDF_OBJECT_CONTEXT_DESTROY            CellTxDestroy;
EVT_WDF_OBJECT_CONTEXT_DESTROY            CellRxDestroy;

/* ---- PASSIVE_LEVEL Safe Registry Telemetry ---- */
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
    if (NT_SUCCESS(RtlStringCchLengthW(Val, 128, &cch))) {
        (VOID)RtlWriteRegistryValue(RTL_REGISTRY_SERVICES, L"BixiCell\\Parameters",
                                    Name, REG_SZ, (PVOID)Val, (ULONG)((cch + 1) * sizeof(WCHAR)));
    }
}

/* ---- Big-Endian & RFC 1071 Checksum Helpers ---- */
static __inline USHORT GetBe16(const UCHAR *P)
{
    return (USHORT)(((USHORT)P[0] << 8) | P[1]);
}

static __inline ULONG GetBe32(const UCHAR *P)
{
    return ((ULONG)P[0] << 24) | ((ULONG)P[1] << 16) | ((ULONG)P[2] << 8) | P[3];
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

/* ---- RX Ring Enqueue ---- */
static VOID
CellEnqueueRxEth(BCELL_DEVICE *Dev, const UCHAR *Eth, ULONG Bytes)
{
    NETPACKETQUEUE rxq;
    if (Bytes < 14u || Bytes > BCELL_FRAME_MAX) {
        InterlockedIncrement(&Dev->RxDrops);
        return;
    }
    WdfSpinLockAcquire(Dev->RxLock);
    if (!Dev->RxRing || ((Dev->RxHead + 1u) % BCELL_RX_SLOTS == Dev->RxTail)) {
        InterlockedIncrement(&Dev->RxDrops);
    } else {
        BCELL_RX_SLOT *s = &Dev->RxRing[Dev->RxHead];
        RtlCopyMemory(s->Data, Eth, Bytes);
        s->Bytes = Bytes;
        Dev->RxHead = (Dev->RxHead + 1u) % BCELL_RX_SLOTS;
    }
    rxq = Dev->RxQueue;
    if (rxq && Dev->RxRing && InterlockedExchange(&Dev->RxNotify, 0) != 0) {
        NetRxQueueNotifyMoreReceivedPacketsAvailable(rxq);
    }
    WdfSpinLockRelease(Dev->RxLock);
}

/* ---- Defensive TCP SYN MSS Clamping (prevents PMTUD blackholes on sub-1400 carrier MTUs) ---- */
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
    ULONG effMtu = (Mtu >= 1280u && Mtu <= BCELL_MTU) ? Mtu : BCELL_MTU;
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
    ULONG effMtu = (Mtu >= 1280u && Mtu <= BCELL_MTU) ? Mtu : BCELL_MTU;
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

/* ---- Synthetic IPv6 Router Advertisement (SLAAC /64 + RDNSS + MTU) ---- */
static VOID
CellSendRouterAdv(BCELL_DEVICE *Dev, const BIXI_MODEM_NET_CONFIG *Cfg, const UCHAR *DstMac)
{
    UCHAR pkt[14 + 40 + 16 + 8 + 8 + 32 + 40];
    UCHAR *eth = pkt;
    UCHAR *ip6 = pkt + 14;
    UCHAR *ra  = ip6 + 40;
    ULONG optOff = 16u;
    ULONG mtu, numDns = 0, icmpLen;
    const UCHAR *dns1 = NULL, *dns2 = NULL;

    if (!Cfg->V6Up || IsIpv6Zero(Cfg->Ipv6Addr)) return;

    RtlZeroMemory(pkt, sizeof(pkt));
    /* Ethernet header */
    if (DstMac && (DstMac[0] & 0x01u) == 0u) {
        RtlCopyMemory(eth + 0, DstMac, 6u);
    } else {
        eth[0] = 0x33; eth[1] = 0x33;
        eth[2] = 0x00; eth[3] = 0x00; eth[4] = 0x00; eth[5] = 0x01;
    }
    RtlCopyMemory(eth + 6, gGatewayMac, 6u);
    PutBe16(eth + 12, 0x86DDu);

    /* IPv6 header (Hop Limit MUST be 255 per RFC 4861) */
    ip6[0] = 0x60;
    ip6[6] = 58u;   /* Next Header = ICMPv6 */
    ip6[7] = 255u;  /* Hop Limit = 255 */
    if (Cfg->Ipv6Gw[0] == 0xFEu && (Cfg->Ipv6Gw[1] & 0xC0u) == 0x80u) {
        RtlCopyMemory(ip6 + 8, Cfg->Ipv6Gw, 16u);
    } else {
        RtlCopyMemory(ip6 + 8, gDefaultGwLinkLocal, 16u);
    }
    RtlCopyMemory(ip6 + 24, gAllNodesMulticast, 16u);

    /* ICMPv6 Router Advertisement (type 134) */
    ra[0] = 134u;
    ra[1] = 0u;
    ra[4] = 64u;             /* Cur Hop Limit */
    ra[5] = 0x00u;           /* M=0, O=0 (pure SLAAC + RDNSS) */
    PutBe16(ra + 6, 1800u);  /* Router Lifetime = 1800s */

    /* Option 1: Source Link-Layer Address (8B) */
    ra[optOff + 0] = 1u;
    ra[optOff + 1] = 1u;
    RtlCopyMemory(ra + optOff + 2, gGatewayMac, 6u);
    optOff += 8u;

    /* Option 5: MTU (8B) */
    mtu = (Cfg->Mtu >= 1280u && Cfg->Mtu <= 1500u) ? Cfg->Mtu : 1400u;
    ra[optOff + 0] = 5u;
    ra[optOff + 1] = 1u;
    PutBe32(ra + optOff + 4, mtu);
    optOff += 8u;

    /* Option 3: Prefix Information (32B, /64, L=0 off-link per 3GPP, A=1 autonomous) */
    ra[optOff + 0] = 3u;
    ra[optOff + 1] = 4u;
    ra[optOff + 2] = 64u;
    ra[optOff + 3] = 0x40u;  /* A=1, L=0 */
    PutBe32(ra + optOff + 4, 7200u); /* Valid Lifetime */
    PutBe32(ra + optOff + 8, 3600u); /* Preferred Lifetime */
    RtlCopyMemory(ra + optOff + 16, Cfg->Ipv6Addr, 8u); /* /64 network prefix */
    optOff += 32u;

    /* Option 25: RFC 8106 Recursive DNS Server (RDNSS) */
    if (!IsIpv6Zero(Cfg->Ipv6Dns1)) {
        dns1 = Cfg->Ipv6Dns1;
        numDns = 1u;
        if (!IsIpv6Zero(Cfg->Ipv6Dns2)) {
            dns2 = Cfg->Ipv6Dns2;
            numDns = 2u;
        }
    } else {
        dns1 = gFallbackDns6;
        numDns = 1u;
    }
    ra[optOff + 0] = 25u;
    ra[optOff + 1] = (UCHAR)(1u + 2u * numDns);
    PutBe32(ra + optOff + 4, 3600u);
    RtlCopyMemory(ra + optOff + 8, dns1, 16u);
    if (numDns == 2u && dns2) {
        RtlCopyMemory(ra + optOff + 24, dns2, 16u);
    }
    optOff += 8u + 16u * numDns;

    icmpLen = optOff;
    PutBe16(ip6 + 4, (USHORT)icmpLen);
    {
        UCHAR ph[8];
        ULONG sum = CsumAddBytes(0, ip6 + 8, 32u);
        PutBe32(ph + 0, icmpLen);
        ph[4] = 0; ph[5] = 0; ph[6] = 0; ph[7] = 58u;
        sum = CsumAddBytes(sum, ph, 8u);
        sum = CsumAddBytes(sum, ra, icmpLen);
        PutBe16(ra + 2, CsumFinish(sum));
    }

    InterlockedIncrement(&Dev->RaReplies);
    CellEnqueueRxEth(Dev, pkt, 14u + 40u + icmpLen);
}

/* ---- Synthetic IPv6 Neighbor Advertisement (DAD-Safe) ---- */
static VOID
CellHandleNeighborSol(BCELL_DEVICE *Dev, const UCHAR *Eth, ULONG Total)
{
    const UCHAR *ip6 = Eth + 14;
    const UCHAR *ns  = ip6 + 40;
    UCHAR pkt[14 + 40 + 32];
    UCHAR *rEth = pkt;
    UCHAR *rIp6 = pkt + 14;
    UCHAR *na   = rIp6 + 40;

    if (Total < 14u + 40u + 24u) return;
    /* NEVER answer DAD Neighbor Solicitations (Source IPv6 == ::) */
    if (IsIpv6Zero(ip6 + 8)) return;
    /* Never claim Windows's own source IPv6 address */
    if (RtlCompareMemory(ns + 8, ip6 + 8, 16u) == 16u) return;

    RtlZeroMemory(pkt, sizeof(pkt));
    RtlCopyMemory(rEth + 0, Eth + 6, 6u);
    RtlCopyMemory(rEth + 6, gGatewayMac, 6u);
    PutBe16(rEth + 12, 0x86DDu);

    rIp6[0] = 0x60;
    PutBe16(rIp6 + 4, 32u);
    rIp6[6] = 58u;
    rIp6[7] = 255u; /* RFC 4861: Hop Limit MUST be 255 */
    RtlCopyMemory(rIp6 + 8,  ns + 8,  16u); /* Source = solicited target */
    RtlCopyMemory(rIp6 + 24, ip6 + 8, 16u); /* Dest   = requester */

    na[0] = 136u;   /* Neighbor Advertisement */
    na[1] = 0u;
    na[4] = 0xE0u;  /* Router | Solicited | Override */
    RtlCopyMemory(na + 8, ns + 8, 16u);
    na[24] = 2u;    /* Option 2: Target Link-Layer Address */
    na[25] = 1u;
    RtlCopyMemory(na + 26, gGatewayMac, 6u);

    {
        UCHAR ph[8];
        ULONG sum = CsumAddBytes(0, rIp6 + 8, 32u);
        PutBe32(ph + 0, 32u);
        ph[4] = 0; ph[5] = 0; ph[6] = 0; ph[7] = 58u;
        sum = CsumAddBytes(sum, ph, 8u);
        sum = CsumAddBytes(sum, na, 32u);
        PutBe16(na + 2, CsumFinish(sum));
    }

    CellEnqueueRxEth(Dev, pkt, sizeof(pkt));
}

/* ---- DAD-Safe ARP Responder ---- */
static VOID
CellHandleArp(BCELL_DEVICE *Dev, const BIXI_MODEM_NET_CONFIG *Cfg, const UCHAR *Eth, ULONG Total)
{
    const UCHAR *arp = Eth + 14;
    ULONG tpa;
    UCHAR pkt[42];
    UCHAR *rArp = pkt + 14;

    if (Total < 42u || !Cfg->V4Up || Cfg->Ipv4Addr == 0) return;
    if (GetBe16(arp + 0) != 0x0001u || GetBe16(arp + 2) != 0x0800u ||
        arp[4] != 6u || arp[5] != 4u || GetBe16(arp + 6) != 0x0001u) {
        return;
    }

    tpa = GetBe32(arp + 24);
    /* CRITICAL: Never answer ARP Probes/Announcements for Windows's own assigned IPv4! */
    if (tpa == 0u || tpa == Cfg->Ipv4Addr) return;

    RtlCopyMemory(pkt + 0, arp + 8, 6u);
    RtlCopyMemory(pkt + 6, gGatewayMac, 6u);
    PutBe16(pkt + 12, 0x0806u);

    PutBe16(rArp + 0, 0x0001u);
    PutBe16(rArp + 2, 0x0800u);
    rArp[4] = 6u;
    rArp[5] = 4u;
    PutBe16(rArp + 6, 0x0002u); /* ARP Reply */
    RtlCopyMemory(rArp + 8,  gGatewayMac, 6u);
    RtlCopyMemory(rArp + 14, arp + 24,    4u); /* spa = requested tpa */
    RtlCopyMemory(rArp + 18, arp + 8,     6u); /* tha = sender sha */
    RtlCopyMemory(rArp + 24, arp + 14,    4u); /* tpa = sender spa */

    InterlockedIncrement(&Dev->ArpReplies);
    CellEnqueueRxEth(Dev, pkt, sizeof(pkt));
}

/* ---- Synthetic DHCPv4 Server (DISCOVER / REQUEST / INFORM) ---- */
static BOOLEAN
CellTryHandleDhcpv4(BCELL_DEVICE *Dev, const BIXI_MODEM_NET_CONFIG *Cfg, const UCHAR *Eth, ULONG Total)
{
    const UCHAR *ip4 = Eth + 14;
    ULONG ihl, udpLen, bootpLen, optPos;
    const UCHAR *udp, *bootp;
    UCHAR dhcpType = 0, replyType = 0;
    ULONG reqIp = 0, ciaddr, myIp, effGw, effMask, dns1, dns2;
    USHORT flags, mtu;
    BOOLEAN bcast;
    UCHAR pkt[14 + 20 + 8 + 312];
    UCHAR *rEth, *rIp, *rUdp, *rBp;
    ULONG rOpt, rBootpLen, rUdpLen, rIpLen;

    if (Total < 14u + 20u + 8u + 240u) return FALSE;
    if ((ip4[0] >> 4) != 4u || ip4[9] != 17u) return FALSE;
    ihl = (ULONG)(ip4[0] & 0x0Fu) * 4u;
    if (ihl < 20u || Total < 14u + ihl + 8u + 240u) return FALSE;

    udp = ip4 + ihl;
    if (GetBe16(udp + 0) != 68u || GetBe16(udp + 2) != 67u) return FALSE;
    udpLen = GetBe16(udp + 4);
    if (udpLen < 8u + 240u || 14u + ihl + udpLen > Total) return TRUE; /* consume malformed DHCP */

    /* Always intercept DHCPv4 locally (never leak broadcast UDP 68->67 over cellular QMAP) */
    if (!Cfg->V4Up || Cfg->Ipv4Addr == 0) return TRUE;

    bootp    = udp + 8;
    bootpLen = udpLen - 8u;
    if (bootp[0] != 1u || bootp[1] != 1u || bootp[2] != 6u) return TRUE;
    if (bootp[236] != 0x63u || bootp[237] != 0x82u || bootp[238] != 0x53u || bootp[239] != 0x63u) {
        return TRUE;
    }

    ciaddr = GetBe32(bootp + 12);
    flags  = GetBe16(bootp + 10);
    optPos = 240u;
    while (optPos < bootpLen) {
        UCHAR code = bootp[optPos++];
        UCHAR olen;
        if (code == 0u) continue;
        if (code == 255u || optPos >= bootpLen) break;
        olen = bootp[optPos++];
        if (optPos + olen > bootpLen) break;
        if (code == 53u && olen >= 1u) dhcpType = bootp[optPos];
        else if (code == 50u && olen == 4u) reqIp = GetBe32(bootp + optPos);
        optPos += olen;
    }

    myIp = Cfg->Ipv4Addr;
    if (dhcpType == 1u) {
        replyType = 2u; /* DHCPOFFER */
    } else if (dhcpType == 3u) {
        ULONG ask = reqIp ? reqIp : ciaddr;
        replyType = (ask != 0u && ask != myIp) ? 6u /* DHCPNAK */ : 5u /* DHCPACK */;
    } else if (dhcpType == 8u) {
        replyType = 5u; /* DHCPACK for DHCPINFORM */
    } else {
        return TRUE;
    }

    effGw = Cfg->Ipv4Gw ? Cfg->Ipv4Gw : (myIp ^ 1u);
    if (effGw == myIp) effGw = (myIp ^ 1u);

    /* Widen CIDR mask so myIp and effGw share a valid subnet and neither is .0 / broadcast */
    effMask = Cfg->Ipv4Mask ? Cfg->Ipv4Mask : 0xFFFFFF00u;
    if (effMask >= 0xFFFFFFFCu) effMask = 0xFFFFFFFCu;
    while (((myIp ^ effGw) & effMask) != 0u && effMask > 0xFF000000u) {
        effMask <<= 1;
    }
    while (effMask > 0xFF000000u) {
        ULONG hostMask = ~effMask;
        ULONG hMy = myIp & hostMask;
        ULONG hGw = effGw & hostMask;
        if (hMy != 0u && hMy != hostMask && hGw != 0u && hGw != hostMask) break;
        effMask <<= 1;
    }
    if (effMask == 0u) effMask = 0xFF000000u;

    dns1 = Cfg->Ipv4Dns1 ? Cfg->Ipv4Dns1 : 0xDF050505u; /* 223.5.5.5 */
    dns2 = Cfg->Ipv4Dns2 ? Cfg->Ipv4Dns2 : 0x771D1D1Du; /* 119.29.29.29 */
    mtu  = (USHORT)((Cfg->Mtu >= 1280u && Cfg->Mtu <= 1500u) ? Cfg->Mtu : 1400u);

    RtlZeroMemory(pkt, sizeof(pkt));
    rEth = pkt;
    rIp  = pkt + 14;
    rUdp = rIp + 20;
    rBp  = rUdp + 8;

    bcast = ((flags & 0x8000u) != 0u) || (replyType == 6u);
    RtlCopyMemory(rEth + 0, bcast ? gBcastMac : (bootp + 28), 6u);
    RtlCopyMemory(rEth + 6, gGatewayMac, 6u);
    PutBe16(rEth + 12, 0x0800u);

    rBp[0] = 2u; /* BOOTREPLY */
    rBp[1] = 1u;
    rBp[2] = 6u;
    RtlCopyMemory(rBp + 4,  bootp + 4,  4u);  /* xid */
    RtlCopyMemory(rBp + 10, bootp + 10, 2u);  /* flags */
    if (dhcpType == 8u) PutBe32(rBp + 12, ciaddr);
    else if (replyType != 6u) PutBe32(rBp + 16, myIp); /* yiaddr */
    PutBe32(rBp + 20, effGw);                          /* siaddr */
    RtlCopyMemory(rBp + 28, bootp + 28, 16u);          /* chaddr */
    rBp[236] = 0x63u; rBp[237] = 0x82u; rBp[238] = 0x53u; rBp[239] = 0x63u;

    rOpt = 240u;
    rBp[rOpt++] = 53u; rBp[rOpt++] = 1u; rBp[rOpt++] = replyType;
    rBp[rOpt++] = 54u; rBp[rOpt++] = 4u; PutBe32(rBp + rOpt, effGw); rOpt += 4u;
    if (replyType != 6u) {
        if (dhcpType != 8u) {
            rBp[rOpt++] = 51u; rBp[rOpt++] = 4u; PutBe32(rBp + rOpt, 3600u); rOpt += 4u;
            rBp[rOpt++] = 58u; rBp[rOpt++] = 4u; PutBe32(rBp + rOpt, 1800u); rOpt += 4u;
            rBp[rOpt++] = 59u; rBp[rOpt++] = 4u; PutBe32(rBp + rOpt, 3150u); rOpt += 4u;
        }
        rBp[rOpt++] = 1u;  rBp[rOpt++] = 4u; PutBe32(rBp + rOpt, effMask); rOpt += 4u;
        rBp[rOpt++] = 3u;  rBp[rOpt++] = 4u; PutBe32(rBp + rOpt, effGw);   rOpt += 4u;
        rBp[rOpt++] = 6u;  rBp[rOpt++] = 8u;
        PutBe32(rBp + rOpt, dns1); rOpt += 4u;
        PutBe32(rBp + rOpt, dns2); rOpt += 4u;
        rBp[rOpt++] = 26u; rBp[rOpt++] = 2u; PutBe16(rBp + rOpt, mtu);     rOpt += 2u;
    }
    rBp[rOpt++] = 255u;
    if (rOpt < 300u) rOpt = 300u; /* RFC 1542 minimum BOOTP payload */

    rBootpLen = rOpt;
    rUdpLen   = 8u + rBootpLen;
    rIpLen    = 20u + rUdpLen;

    rIp[0] = 0x45u;
    PutBe16(rIp + 2, (USHORT)rIpLen);
    PutBe16(rIp + 4, (USHORT)InterlockedIncrement(&Dev->DhcpReplies));
    rIp[8] = 64u;
    rIp[9] = 17u;
    PutBe32(rIp + 12, effGw);
    PutBe32(rIp + 16, bcast ? 0xFFFFFFFFu : (dhcpType == 8u && ciaddr ? ciaddr : myIp));
    PutBe16(rIp + 10, CsumFinish(CsumAddBytes(0, rIp, 20u)));

    PutBe16(rUdp + 0, 67u);
    PutBe16(rUdp + 2, 68u);
    PutBe16(rUdp + 4, (USHORT)rUdpLen);
    {
        UCHAR ph[4];
        ULONG sum = CsumAddBytes(0, rIp + 12, 8u);
        USHORT ucs;
        ph[0] = 0u; ph[1] = 17u; PutBe16(ph + 2, (USHORT)rUdpLen);
        sum = CsumAddBytes(sum, ph, 4u);
        sum = CsumAddBytes(sum, rUdp, rUdpLen);
        ucs = CsumFinish(sum);
        PutBe16(rUdp + 6, ucs ? ucs : 0xFFFFu);
    }

    CellEnqueueRxEth(Dev, pkt, 14u + rIpLen);
    return TRUE;
}

/* ---- \Callback\BixiModemLink Callbacks ---- */
static VOID
CellApplyNetConfig(BCELL_DEVICE *Dev, const BIXI_MODEM_NET_CONFIG *Cfg)
{
    NET_ADAPTER_LINK_STATE linkState;
    BOOLEAN wasV6Up = FALSE;
    BOOLEAN nowV6Up;

    if (!Cfg) return;
    WdfSpinLockAcquire(Dev->CfgLock);
    wasV6Up  = Dev->Cfg.V6Up;
    Dev->Cfg = *Cfg;
    nowV6Up  = Dev->Cfg.V6Up;
    WdfSpinLockRelease(Dev->CfgLock);

    if (Dev->Adapter) {
        if (Cfg->LinkUp) {
            ULONG64 speed = (Cfg->Rat == 12u) ? 1000000000ULL : 300000000ULL;
            if (!Dev->MediaConnected || Dev->LastLinkSpeed != speed) {
                NET_ADAPTER_LINK_STATE_INIT(
                    &linkState,
                    speed,
                    MediaConnectStateConnected,
                    MediaDuplexStateFull,
                    NetAdapterPauseFunctionTypeUnsupported,
                    NetAdapterAutoNegotiationFlagNone);
                Dev->MediaConnected = TRUE;
                Dev->LastLinkSpeed  = speed;
                NetAdapterSetLinkState(Dev->Adapter, &linkState);
            }
        } else if (Dev->MediaConnected) {
            NET_ADAPTER_LINK_STATE_INIT_DISCONNECTED(&linkState);
            Dev->MediaConnected = FALSE;
            Dev->LastLinkSpeed  = 0;
            NetAdapterSetLinkState(Dev->Adapter, &linkState);
        }
    }

    if (Cfg->LinkUp && nowV6Up && !wasV6Up) {
        CellSendRouterAdv(Dev, Cfg, NULL);
    }

    RegDword(L"LinkUp",    (ULONG)Cfg->LinkUp);
    RegDword(L"V4Up",      (ULONG)Cfg->V4Up);
    RegDword(L"V6Up",      (ULONG)Cfg->V6Up);
    RegDword(L"ActiveSim", (ULONG)Cfg->ActiveSim);
    RegDword(L"Rat",       (ULONG)Cfg->Rat);
    RegDword(L"Mtu",       Cfg->Mtu);
}

static VOID
OnModemConfigUpdate(PVOID Context, const BIXI_MODEM_NET_CONFIG *Cfg)
{
    CellApplyNetConfig((BCELL_DEVICE *)Context, Cfg);
}

static VOID
OnModemRxIpPacket(PVOID Context, const UCHAR *IpPkt, ULONG IpLen)
{
    BCELL_DEVICE *dev = (BCELL_DEVICE *)Context;
    UCHAR eth[BCELL_FRAME_MAX];
    UCHAR ver;

    if (!IpPkt || IpLen < 20u || 14u + IpLen > BCELL_FRAME_MAX) {
        InterlockedIncrement(&dev->RxDrops);
        return;
    }
    ver = IpPkt[0] >> 4;
    if (ver == 4u) {
        if (IpPkt[16] == 255u && IpPkt[17] == 255u && IpPkt[18] == 255u && IpPkt[19] == 255u) {
            RtlCopyMemory(eth + 0, gBcastMac, 6u);
        } else if ((IpPkt[16] & 0xF0u) == 0xE0u) {
            eth[0] = 0x01; eth[1] = 0x00; eth[2] = 0x5E;
            eth[3] = IpPkt[17] & 0x7Fu; eth[4] = IpPkt[18]; eth[5] = IpPkt[19];
        } else {
            RtlCopyMemory(eth + 0, gAdapterMac, 6u);
        }
        PutBe16(eth + 12, 0x0800u);
    } else if (ver == 6u && IpLen >= 40u) {
        if (IpPkt[24] == 0xFFu) {
            eth[0] = 0x33; eth[1] = 0x33;
            eth[2] = IpPkt[36]; eth[3] = IpPkt[37]; eth[4] = IpPkt[38]; eth[5] = IpPkt[39];
        } else {
            RtlCopyMemory(eth + 0, gAdapterMac, 6u);
        }
        PutBe16(eth + 12, 0x86DDu);
    } else {
        InterlockedIncrement(&dev->RxDrops);
        return;
    }

    RtlCopyMemory(eth + 6, gGatewayMac, 6u);
    RtlCopyMemory(eth + 14, IpPkt, IpLen);
    CellEnqueueRxEth(dev, eth, 14u + IpLen);
}

static VOID
OnModemTxSpace(PVOID Context)
{
    BCELL_DEVICE *dev = (BCELL_DEVICE *)Context;
    WdfSpinLockAcquire(dev->TxLock);
    dev->TxRoom = TRUE;
    if (dev->TxQueue && dev->TxNotify) {
        dev->TxNotify = dev->TxRoom = FALSE;
        NetTxQueueNotifyMoreCompletedPacketsAvailable(dev->TxQueue);
    }
    WdfSpinLockRelease(dev->TxLock);
}

static VOID
CellLinkCallback(PVOID CallbackContext, PVOID Argument1, PVOID Argument2)
{
    BCELL_DEVICE *dev = (BCELL_DEVICE *)CallbackContext;
    ULONG_PTR code = (ULONG_PTR)Argument1;

    if (code == BixiModemLinkProviderUp) {
        BIXI_MODEM_LINK_PROVIDER *p = (BIXI_MODEM_LINK_PROVIDER *)Argument2;
        BIXI_MODEM_NET_CONFIG cfg;
        if (!p || p->Size < sizeof(*p) || p->Version != BIXI_MODEM_LINK_VERSION) return;
        WdfSpinLockAcquire(dev->Lock);
        dev->Provider = p;
        WdfSpinLockRelease(dev->Lock);
        if (p->BindClient) p->BindClient(p->Context, &dev->Client);
        RtlZeroMemory(&cfg, sizeof(cfg));
        if (p->QueryConfig) {
            p->QueryConfig(p->Context, &cfg);
            CellApplyNetConfig(dev, &cfg);
        }
        RegDword(L"ModemBound", 1u);
    } else if (code == BixiModemLinkProviderDown) {
        BIXI_MODEM_NET_CONFIG downCfg;
        WdfSpinLockAcquire(dev->Lock);
        dev->Provider = NULL;
        WdfSpinLockRelease(dev->Lock);
        RtlZeroMemory(&downCfg, sizeof(downCfg));
        CellApplyNetConfig(dev, &downCfg);
        OnModemTxSpace(dev);
        RegDword(L"ModemBound", 0u);
    }
}

/* ---- NetAdapterCx TX / RX Packet Queues ---- */
VOID
CellTxAdvance(NETPACKETQUEUE Queue)
{
    BCELL_QUEUE_CTX *q = CellGetQueue(Queue);
    BCELL_DEVICE *dev = q->Dev;
    const NET_RING_COLLECTION *rings = NetTxQueueGetRingCollection(Queue);
    NET_RING *pr = NetRingCollectionGetPacketRing(rings);
    NET_RING *fr = NetRingCollectionGetFragmentRing(rings);

    WdfSpinLockAcquire(dev->TxLock);
    dev->TxRoom = FALSE;
    WdfSpinLockRelease(dev->TxLock);

    while (pr->BeginIndex != pr->EndIndex) {
        NET_PACKET *pkt = NetRingGetPacketAtIndex(pr, pr->BeginIndex);
        if (!pkt->Ignore && pkt->FragmentCount > 0) {
            UCHAR frame[BCELL_FRAME_MAX];
            ULONG total = 0;

            for (UINT32 i = 0; i < pkt->FragmentCount; i++) {
                UINT32 fidx = (pkt->FragmentIndex + i) & fr->ElementIndexMask;
                const NET_FRAGMENT *frag = NetRingGetFragmentAtIndex(fr, fidx);
                const UCHAR *src = NetExtensionGetFragmentVirtualAddressOffset(frag, &q->VaExt, fidx);
                ULONG copy = (ULONG)frag->ValidLength;
                if (total + copy > sizeof(frame)) {
                    total = 0;
                    break;
                }
                RtlCopyMemory(frame + total, src, copy);
                total += copy;
            }

            if (total >= 14u) {
                USHORT ethType = GetBe16(frame + 12);
                BIXI_MODEM_NET_CONFIG cfg;
                WdfSpinLockAcquire(dev->CfgLock);
                cfg = dev->Cfg;
                WdfSpinLockRelease(dev->CfgLock);

                if (ethType == 0x0806u) {
                    CellHandleArp(dev, &cfg, frame, total);
                } else if (ethType == 0x0800u && total >= 14u + 20u) {
                    if (!CellTryHandleDhcpv4(dev, &cfg, frame, total)) {
                        BIXI_MODEM_LINK_PROVIDER *p;
                        WdfSpinLockAcquire(dev->Lock);
                        p = dev->Provider;
                        WdfSpinLockRelease(dev->Lock);
                        if (p && p->TxIpPacket && cfg.V4Up) {
                            CellClampTcpMssIp4(frame + 14, total - 14u, cfg.Mtu);
                            NTSTATUS st = p->TxIpPacket(p->Context, frame + 14, total - 14u);
                            if (NT_SUCCESS(st)) {
                                InterlockedIncrement(&dev->TxPkts);
                            } else if (st == STATUS_DEVICE_BUSY) {
                                InterlockedIncrement(&dev->TxWaits);
                                fr->BeginIndex = pkt->FragmentIndex;
                                return;
                            } else {
                                InterlockedIncrement(&dev->TxDrops);
                            }
                        } else {
                            InterlockedIncrement(&dev->TxDrops);
                        }
                    }
                } else if (ethType == 0x86DDu && total >= 14u + 40u) {
                    const UCHAR *ip6 = frame + 14;
                    BOOLEAN handled = FALSE;
                    if (ip6[6] == 58u && total >= 14u + 40u + 8u) {
                        UCHAR icmpType = ip6[40];
                        if (icmpType == 133u) { /* Router Solicitation */
                            CellSendRouterAdv(dev, &cfg, frame + 6);
                            handled = TRUE;
                        } else if (icmpType == 135u) { /* Neighbor Solicitation */
                            CellHandleNeighborSol(dev, frame, total);
                            handled = TRUE;
                        }
                    }
                    if (!handled) {
                        /* Drop link-local multicast chatter (mDNS/LLMNR/MLD) from cellular uplink */
                        if (ip6[24] == 0xFFu && (ip6[25] & 0x0Fu) <= 0x02u) {
                            handled = TRUE;
                        }
                    }
                    if (!handled) {
                        BIXI_MODEM_LINK_PROVIDER *p;
                        WdfSpinLockAcquire(dev->Lock);
                        p = dev->Provider;
                        WdfSpinLockRelease(dev->Lock);
                        if (p && p->TxIpPacket && cfg.V6Up) {
                            CellClampTcpMssIp6(frame + 14, total - 14u, cfg.Mtu);
                            NTSTATUS st = p->TxIpPacket(p->Context, frame + 14, total - 14u);
                            if (NT_SUCCESS(st)) {
                                InterlockedIncrement(&dev->TxPkts);
                            } else if (st == STATUS_DEVICE_BUSY) {
                                InterlockedIncrement(&dev->TxWaits);
                                fr->BeginIndex = pkt->FragmentIndex;
                                return;
                            } else {
                                InterlockedIncrement(&dev->TxDrops);
                            }
                        } else {
                            InterlockedIncrement(&dev->TxDrops);
                        }
                    }
                }
            }
            fr->BeginIndex = (pkt->FragmentIndex + pkt->FragmentCount) & fr->ElementIndexMask;
        }
        pr->BeginIndex = NetRingIncrementIndex(pr, pr->BeginIndex);
    }
    fr->BeginIndex = fr->EndIndex;
}

VOID
CellRxAdvance(NETPACKETQUEUE Queue)
{
    BCELL_QUEUE_CTX *q = CellGetQueue(Queue);
    BCELL_DEVICE *dev = q->Dev;
    const NET_RING_COLLECTION *rings = NetRxQueueGetRingCollection(Queue);
    NET_RING *pr = NetRingCollectionGetPacketRing(rings);
    NET_RING *fr = NetRingCollectionGetFragmentRing(rings);

    while (pr->BeginIndex != pr->EndIndex && fr->BeginIndex != fr->EndIndex) {
        UCHAR frame[BCELL_FRAME_MAX];
        ULONG bytes = 0;
        UINT32 fi = fr->BeginIndex;
        NET_PACKET *pkt;
        NET_FRAGMENT *frag;

        WdfSpinLockAcquire(dev->RxLock);
        if (dev->RxRing && dev->RxTail != dev->RxHead) {
            BCELL_RX_SLOT *s = &dev->RxRing[dev->RxTail];
            bytes = s->Bytes;
            RtlCopyMemory(frame, s->Data, bytes);
            dev->RxTail = (dev->RxTail + 1u) % BCELL_RX_SLOTS;
        }
        WdfSpinLockRelease(dev->RxLock);
        if (!bytes) break;

        pkt  = NetRingGetPacketAtIndex(pr, pr->BeginIndex);
        frag = NetRingGetFragmentAtIndex(fr, fi);
        if (frag->Capacity >= bytes) {
            frag->Offset = 0;
            RtlCopyMemory(NetExtensionGetFragmentVirtualAddress(&q->VaExt, fi)->VirtualAddress, frame, bytes);
            frag->ValidLength  = bytes;
            pkt->FragmentIndex = fi;
            pkt->FragmentCount = 1;
            pkt->Layout        = (NET_PACKET_LAYOUT){0};
            pkt->Ignore        = 0;
            fr->BeginIndex     = NetRingIncrementIndex(fr, fi);
            InterlockedIncrement(&dev->RxPkts);
        } else {
            pkt->Ignore = 1;
            InterlockedIncrement(&dev->RxDrops);
        }
        pr->BeginIndex = NetRingIncrementIndex(pr, pr->BeginIndex);
    }
}

VOID
CellTxCancel(NETPACKETQUEUE Queue)
{
    const NET_RING_COLLECTION *rings = NetTxQueueGetRingCollection(Queue);
    NET_RING *pr = NetRingCollectionGetPacketRing(rings);
    NET_RING *fr = NetRingCollectionGetFragmentRing(rings);
    pr->BeginIndex = pr->EndIndex;
    fr->BeginIndex = fr->EndIndex;
}

VOID
CellRxCancel(NETPACKETQUEUE Queue)
{
    const NET_RING_COLLECTION *rings = NetRxQueueGetRingCollection(Queue);
    NET_RING *pr = NetRingCollectionGetPacketRing(rings);
    NET_RING *fr = NetRingCollectionGetFragmentRing(rings);
    for (UINT32 i = pr->BeginIndex; i != pr->EndIndex; i = NetRingIncrementIndex(pr, i)) {
        NetRingGetPacketAtIndex(pr, i)->Ignore = 1;
    }
    pr->BeginIndex = pr->EndIndex;
    fr->BeginIndex = fr->EndIndex;
}

VOID
CellTxSetNotification(NETPACKETQUEUE Queue, BOOLEAN NotificationEnabled)
{
    BCELL_DEVICE *dev = CellGetQueue(Queue)->Dev;
    WdfSpinLockAcquire(dev->TxLock);
    dev->TxNotify = NotificationEnabled;
    if (NotificationEnabled && dev->TxRoom) {
        dev->TxNotify = dev->TxRoom = FALSE;
        NetTxQueueNotifyMoreCompletedPacketsAvailable(Queue);
    }
    WdfSpinLockRelease(dev->TxLock);
}

VOID
CellRxSetNotification(NETPACKETQUEUE Queue, BOOLEAN NotificationEnabled)
{
    BCELL_DEVICE *dev = CellGetQueue(Queue)->Dev;
    WdfSpinLockAcquire(dev->RxLock);
    if (!NotificationEnabled) {
        InterlockedExchange(&dev->RxNotify, 0);
    } else if (dev->RxRing && dev->RxTail != dev->RxHead) {
        InterlockedExchange(&dev->RxNotify, 0);
        NetRxQueueNotifyMoreReceivedPacketsAvailable(Queue);
    } else {
        InterlockedExchange(&dev->RxNotify, 1);
    }
    WdfSpinLockRelease(dev->RxLock);
}

VOID
CellTxDestroy(WDFOBJECT Object)
{
    BCELL_DEVICE *dev = CellGetQueue((NETPACKETQUEUE)Object)->Dev;
    if (!dev) return;
    WdfSpinLockAcquire(dev->TxLock);
    if (dev->TxQueue == (NETPACKETQUEUE)Object) dev->TxQueue = NULL;
    dev->TxNotify = FALSE;
    WdfSpinLockRelease(dev->TxLock);
}

VOID
CellRxDestroy(WDFOBJECT Object)
{
    BCELL_DEVICE *dev = CellGetQueue((NETPACKETQUEUE)Object)->Dev;
    if (!dev) return;
    WdfSpinLockAcquire(dev->RxLock);
    if (dev->RxQueue == (NETPACKETQUEUE)Object) dev->RxQueue = NULL;
    InterlockedExchange(&dev->RxNotify, 0);
    WdfSpinLockRelease(dev->RxLock);
}

NTSTATUS
CellCreateTxQueue(NETADAPTER Adapter, NETTXQUEUE_INIT *TxQueueInit)
{
    BCELL_DEVICE *dev = CellGetAdapter(Adapter)->Dev;
    NET_PACKET_QUEUE_CONFIG cfg;
    WDF_OBJECT_ATTRIBUTES attr;
    NETPACKETQUEUE q;
    NTSTATUS st;

    NET_PACKET_QUEUE_CONFIG_INIT(&cfg, CellTxAdvance, CellTxSetNotification, CellTxCancel);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, BCELL_QUEUE_CTX);
    attr.EvtDestroyCallback = CellTxDestroy;
    st = NetTxQueueCreate(TxQueueInit, &attr, &cfg, &q);
    if (NT_SUCCESS(st)) {
        BCELL_QUEUE_CTX *qc = CellGetQueue(q);
        NET_EXTENSION_QUERY ext;
        qc->Dev = dev;
        NET_EXTENSION_QUERY_INIT(&ext, NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_NAME,
                                 NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_VERSION_1, NetExtensionTypeFragment);
        NetTxQueueGetExtension(q, &ext, &qc->VaExt);
        WdfSpinLockAcquire(dev->TxLock);
        dev->TxQueue = q;
        dev->TxNotify = dev->TxRoom = FALSE;
        WdfSpinLockRelease(dev->TxLock);
    }
    return st;
}

NTSTATUS
CellCreateRxQueue(NETADAPTER Adapter, NETRXQUEUE_INIT *RxQueueInit)
{
    BCELL_DEVICE *dev = CellGetAdapter(Adapter)->Dev;
    NET_PACKET_QUEUE_CONFIG cfg;
    WDF_OBJECT_ATTRIBUTES attr;
    NETPACKETQUEUE q;
    NTSTATUS st;

    NET_PACKET_QUEUE_CONFIG_INIT(&cfg, CellRxAdvance, CellRxSetNotification, CellRxCancel);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, BCELL_QUEUE_CTX);
    attr.EvtDestroyCallback = CellRxDestroy;
    st = NetRxQueueCreate(RxQueueInit, &attr, &cfg, &q);
    if (NT_SUCCESS(st)) {
        BCELL_QUEUE_CTX *qc = CellGetQueue(q);
        NET_EXTENSION_QUERY ext;
        qc->Dev = dev;
        NET_EXTENSION_QUERY_INIT(&ext, NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_NAME,
                                 NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_VERSION_1, NetExtensionTypeFragment);
        NetRxQueueGetExtension(q, &ext, &qc->VaExt);
        WdfSpinLockAcquire(dev->RxLock);
        dev->RxQueue = q;
        InterlockedExchange(&dev->RxNotify, 0);
        WdfSpinLockRelease(dev->RxLock);
    }
    return st;
}

VOID
CellSetReceiveFilter(NETADAPTER Adapter, NETRECEIVEFILTER Filter)
{
    UNREFERENCED_PARAMETER(Adapter);
    UNREFERENCED_PARAMETER(Filter);
}

/* ---- WDF Device Lifecycle & Passive Watchdog ---- */
VOID
CellWatchdogTimer(WDFTIMER Timer)
{
    WDFDEVICE device = (WDFDEVICE)WdfTimerGetParentObject(Timer);
    BCELL_DEVICE *dev = CellGetDevice(device);
    BIXI_MODEM_LINK_PROVIDER *p;
    BIXI_MODEM_NET_CONFIG curCfg;

    WdfSpinLockAcquire(dev->Lock);
    p = dev->Provider;
    WdfSpinLockRelease(dev->Lock);

    if (p && p->QueryConfig) {
        BIXI_MODEM_NET_CONFIG polled;
        BOOLEAN changed;
        RtlZeroMemory(&polled, sizeof(polled));
        p->QueryConfig(p->Context, &polled);
        WdfSpinLockAcquire(dev->CfgLock);
        changed = (RtlCompareMemory(&polled, &dev->Cfg, sizeof(polled)) != sizeof(polled)) ||
                  (polled.LinkUp != dev->MediaConnected);
        WdfSpinLockRelease(dev->CfgLock);
        if (changed) {
            CellApplyNetConfig(dev, &polled);
        }
    }

    WdfSpinLockAcquire(dev->CfgLock);
    curCfg = dev->Cfg;
    WdfSpinLockRelease(dev->CfgLock);

    if (!curCfg.V6Up || !curCfg.LinkUp) {
        dev->RaSentAfterQueue = FALSE;
    } else if (dev->RxQueue != NULL && !dev->RaSentAfterQueue) {
        dev->RaSentAfterQueue = TRUE;
        CellSendRouterAdv(dev, &curCfg, NULL);
    }

    RegDword(L"MediaConnected", (ULONG)dev->MediaConnected);
    RegDword(L"TxPkts",         (ULONG)dev->TxPkts);
    RegDword(L"RxPkts",         (ULONG)dev->RxPkts);
    RegDword(L"TxDrops",        (ULONG)dev->TxDrops);
    RegDword(L"RxDrops",        (ULONG)dev->RxDrops);
    RegDword(L"DhcpReplies",    (ULONG)dev->DhcpReplies);
    RegDword(L"ArpReplies",     (ULONG)dev->ArpReplies);
    RegDword(L"RaReplies",      (ULONG)dev->RaReplies);
}

VOID
CellDeviceCleanup(WDFOBJECT Object)
{
    BCELL_DEVICE *dev = CellGetDevice(Object);
    BCELL_RX_SLOT *ring = NULL;

    if (dev->Timer) {
        WdfTimerStop(dev->Timer, TRUE);
    }
    if (dev->CbObj) {
        ExNotifyCallback(dev->CbObj, (PVOID)(ULONG_PTR)BixiModemLinkClientGoodbye, &dev->Client);
        if (dev->CbReg) {
            ExUnregisterCallback(dev->CbReg);
            dev->CbReg = NULL;
        }
        ObDereferenceObject(dev->CbObj);
        dev->CbObj = NULL;
    }
    if (dev->RxLock) {
        WdfSpinLockAcquire(dev->RxLock);
        ring = dev->RxRing;
        dev->RxRing = NULL;
        WdfSpinLockRelease(dev->RxLock);
    } else {
        ring = dev->RxRing;
        dev->RxRing = NULL;
    }
    if (ring) {
        ExFreePoolWithTag(ring, BCELL_POOL_TAG);
    }
}

NTSTATUS
CellDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit)
{
    WDF_OBJECT_ATTRIBUTES devAttr, adpAttr, timerAttr;
    WDF_TIMER_CONFIG timerCfg;
    WDFDEVICE device;
    BCELL_DEVICE *dev;
    NETADAPTER_INIT *adapterInit = NULL;
    NETADAPTER adapter = WDF_NO_HANDLE;
    NET_ADAPTER_DATAPATH_CALLBACKS dp;
    NET_ADAPTER_LINK_LAYER_CAPABILITIES linkCaps;
    NET_ADAPTER_LINK_LAYER_ADDRESS macAddr;
    NET_ADAPTER_RECEIVE_FILTER_CAPABILITIES rxFilterCaps;
    NET_ADAPTER_TX_CAPABILITIES txCaps;
    NET_ADAPTER_RX_CAPABILITIES rxCaps;
    NET_ADAPTER_LINK_STATE initLink;
    UNICODE_STRING cbName;
    OBJECT_ATTRIBUTES oa;
    NTSTATUS st;

    UNREFERENCED_PARAMETER(Driver);
    RegStr(L"Phase", L"device-add");

    st = NetDeviceInitConfig(DeviceInit);
    if (!NT_SUCCESS(st)) goto fail;
    RegStr(L"Phase", L"net-init");

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&devAttr, BCELL_DEVICE);
    devAttr.EvtCleanupCallback = CellDeviceCleanup;
    st = WdfDeviceCreate(&DeviceInit, &devAttr, &device);
    if (!NT_SUCCESS(st)) goto fail;
    RegStr(L"Phase", L"wdf-dev");

    dev = CellGetDevice(device);
    RtlZeroMemory(dev, sizeof(*dev));
    dev->Device = device;

    st = WdfSpinLockCreate(WDF_NO_OBJECT_ATTRIBUTES, &dev->Lock);
    if (NT_SUCCESS(st)) st = WdfSpinLockCreate(WDF_NO_OBJECT_ATTRIBUTES, &dev->CfgLock);
    if (NT_SUCCESS(st)) st = WdfSpinLockCreate(WDF_NO_OBJECT_ATTRIBUTES, &dev->RxLock);
    if (NT_SUCCESS(st)) st = WdfSpinLockCreate(WDF_NO_OBJECT_ATTRIBUTES, &dev->TxLock);
    if (!NT_SUCCESS(st)) goto fail;

    dev->RxRing = (BCELL_RX_SLOT *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        sizeof(BCELL_RX_SLOT) * BCELL_RX_SLOTS,
        BCELL_POOL_TAG);
    if (!dev->RxRing) {
        st = STATUS_INSUFFICIENT_RESOURCES;
        goto fail;
    }

    adapterInit = NetAdapterInitAllocate(device);
    if (!adapterInit) {
        st = STATUS_INSUFFICIENT_RESOURCES;
        goto fail;
    }

    NET_ADAPTER_DATAPATH_CALLBACKS_INIT(&dp, CellCreateTxQueue, CellCreateRxQueue);
    NetAdapterInitSetDatapathCallbacks(adapterInit, &dp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&adpAttr, BCELL_ADAPTER_CTX);
    st = NetAdapterCreate(adapterInit, &adpAttr, &adapter);
    NetAdapterInitFree(adapterInit);
    adapterInit = NULL;
    if (!NT_SUCCESS(st)) goto fail;
    RegStr(L"Phase", L"net-adapter");

    CellGetAdapter(adapter)->Dev = dev;
    dev->Adapter = adapter;

    NET_ADAPTER_LINK_LAYER_CAPABILITIES_INIT(&linkCaps, 2000000000ULL, 2000000000ULL);
    NetAdapterSetLinkLayerCapabilities(adapter, &linkCaps);
    NetAdapterSetLinkLayerMtuSize(adapter, BCELL_MTU);

    NET_ADAPTER_LINK_LAYER_ADDRESS_INIT(&macAddr, 6, gAdapterMac);
    NetAdapterSetPermanentLinkLayerAddress(adapter, &macAddr);
    NetAdapterSetCurrentLinkLayerAddress(adapter, &macAddr);

    NET_ADAPTER_RECEIVE_FILTER_CAPABILITIES_INIT(&rxFilterCaps, CellSetReceiveFilter);
    rxFilterCaps.SupportedPacketFilters =
        NetPacketFilterFlagDirected |
        NetPacketFilterFlagMulticast |
        NetPacketFilterFlagAllMulticast |
        NetPacketFilterFlagBroadcast |
        NetPacketFilterFlagPromiscuous;
    rxFilterCaps.MaximumMulticastAddresses = 32;
    NetAdapterSetReceiveFilterCapabilities(adapter, &rxFilterCaps);

    NET_ADAPTER_TX_CAPABILITIES_INIT(&txCaps, 1);
    NET_ADAPTER_RX_CAPABILITIES_INIT_SYSTEM_MANAGED(&rxCaps, BCELL_FRAME_MAX, 1);
    NetAdapterSetDataPathCapabilities(adapter, &txCaps, &rxCaps);

    NET_ADAPTER_LINK_STATE_INIT_DISCONNECTED(&initLink);
    NetAdapterSetLinkState(adapter, &initLink);

    st = NetAdapterStart(adapter);
    if (!NT_SUCCESS(st)) goto fail;

    /* Connect to BixiModem.sys after adapter is live so immediate OnConfigUpdate updates link state */
    dev->Client.Size           = sizeof(dev->Client);
    dev->Client.Version        = BIXI_MODEM_LINK_VERSION;
    dev->Client.Context        = dev;
    dev->Client.OnConfigUpdate = OnModemConfigUpdate;
    dev->Client.OnRxIpPacket   = OnModemRxIpPacket;
    dev->Client.OnTxSpace      = OnModemTxSpace;

    RtlInitUnicodeString(&cbName, BIXI_MODEM_LINK_CALLBACK_NAME);
    InitializeObjectAttributes(&oa, &cbName, OBJ_CASE_INSENSITIVE | OBJ_PERMANENT | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (NT_SUCCESS(ExCreateCallback(&dev->CbObj, &oa, TRUE, TRUE))) {
        dev->CbReg = ExRegisterCallback(dev->CbObj, CellLinkCallback, dev);
        if (dev->CbReg) {
            ExNotifyCallback(dev->CbObj, (PVOID)(ULONG_PTR)BixiModemLinkClientHello, &dev->Client);
        }
    }

    WDF_TIMER_CONFIG_INIT_PERIODIC(&timerCfg, CellWatchdogTimer, 2000);
    WDF_OBJECT_ATTRIBUTES_INIT(&timerAttr);
    timerAttr.ParentObject   = device;
    timerAttr.ExecutionLevel = WdfExecutionLevelPassive;
    if (NT_SUCCESS(WdfTimerCreate(&timerCfg, &timerAttr, &dev->Timer))) {
        (VOID)WdfTimerStart(dev->Timer, WDF_REL_TIMEOUT_IN_MS(1000));
    }

    RegStr(L"Phase", L"adapter-started");
    return STATUS_SUCCESS;

fail:
    if (adapterInit) NetAdapterInitFree(adapterInit);
    RegDword(L"LastError", (ULONG)st);
    RegStr(L"Phase", L"device-add-failed");
    return st;
}

NTSTATUS
DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG cfg;
    ULONG arm = 0;
    RTL_QUERY_REGISTRY_TABLE q[2];

    (VOID)RtlCreateRegistryKey(RTL_REGISTRY_SERVICES, L"BixiCell\\Parameters");
    RtlZeroMemory(q, sizeof(q));
    q[0].Flags        = RTL_QUERY_REGISTRY_DIRECT | RTL_QUERY_REGISTRY_TYPECHECK;
    q[0].Name         = L"Arm";
    q[0].EntryContext = &arm;
    q[0].DefaultType  = (REG_DWORD << RTL_QUERY_REGISTRY_TYPECHECK_SHIFT) | REG_NONE;
    (VOID)RtlQueryRegistryValues(RTL_REGISTRY_SERVICES, L"BixiCell\\Parameters", q, NULL, NULL);

    if (arm == 1u) RegDword(L"Arm", 0u);
    if (arm != 1u && arm != 2u) {
        RegStr(L"Phase", L"not-armed");
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    RegStr(L"Phase", L"driver-entry");
    WDF_DRIVER_CONFIG_INIT(&cfg, CellDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}
