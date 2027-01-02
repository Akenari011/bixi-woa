/*
 * bixi_modem_link.h — Kernel Datapath & Control Link between BixiModem.sys and BixiCell.sys
 *
 * Connects the SM8750 Snapdragon X80 5G Modem / IPA v5.5 hardware driver (BixiModem.sys)
 * to the Windows 11 ARM64 NetAdapterCx 2.1 Cellular Adapter driver (BixiCell.sys) via
 * \Callback\BixiModemLink, independent of driver load order.
 *
 * IRQL contracts:
 *   - Provider->TxIpPacket: callable at <= DISPATCH_LEVEL (guarded by KSPIN_LOCK in BixiModem).
 *   - Client->OnRxIpPacket / OnTxSpace / OnConfigUpdate: callable at <= DISPATCH_LEVEL.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef BIXI_MODEM_LINK_H
#define BIXI_MODEM_LINK_H

#include <ntddk.h>

#define BIXI_MODEM_LINK_CALLBACK_NAME   L"\\Callback\\BixiModemLink"
#define BIXI_MODEM_LINK_VERSION         0x00010001UL

enum {
    BixiModemLinkClientHello   = 1,
    BixiModemLinkClientGoodbye = 2,
    BixiModemLinkProviderUp    = 3,
    BixiModemLinkProviderDown  = 4,
};

typedef struct _BIXI_MODEM_NET_CONFIG {
    BOOLEAN LinkUp;
    BOOLEAN V4Up;
    BOOLEAN V6Up;
    UCHAR   ActiveSim;      /* 0 or 1 */
    UCHAR   Rat;            /* 12=NR5G, 8=LTE, 5/9=UMTS, 4=GSM */
    UCHAR   Ipv6PrefixLen;
    UCHAR   Ipv6GwPrefixLen;
    UCHAR   Reserved0;
    ULONG   Bars;           /* 0..4 */
    ULONG   Mtu;            /* 1280..1500 */
    /* Host-order IPv4 (0xAABBCCDD == AA.BB.CC.DD) */
    ULONG   Ipv4Addr;
    ULONG   Ipv4Gw;
    ULONG   Ipv4Mask;
    ULONG   Ipv4Dns1;
    ULONG   Ipv4Dns2;
    /* Network-order IPv6 (16 bytes each) */
    UCHAR   Ipv6Addr[16];
    UCHAR   Ipv6Gw[16];
    UCHAR   Ipv6Dns1[16];
    UCHAR   Ipv6Dns2[16];
    CHAR    Operator[64];
} BIXI_MODEM_NET_CONFIG;

typedef struct _BIXI_MODEM_LINK_CLIENT {
    ULONG   Size;
    ULONG   Version;
    PVOID   Context;
    VOID  (*OnConfigUpdate)(PVOID Context, const BIXI_MODEM_NET_CONFIG *Cfg);
    VOID  (*OnRxIpPacket)(PVOID Context, const UCHAR *IpPkt, ULONG IpLen);
    VOID  (*OnTxSpace)(PVOID Context);
} BIXI_MODEM_LINK_CLIENT;

typedef struct _BIXI_MODEM_LINK_PROVIDER {
    ULONG   Size;
    ULONG   Version;
    PVOID   Context;
    VOID     (*BindClient)(PVOID Context, BIXI_MODEM_LINK_CLIENT *Client);
    /* Returns STATUS_SUCCESS, STATUS_DEVICE_BUSY (ring full -> wait OnTxSpace), or error */
    NTSTATUS (*TxIpPacket)(PVOID Context, const UCHAR *IpPkt, ULONG IpLen);
    VOID     (*QueryConfig)(PVOID Context, BIXI_MODEM_NET_CONFIG *CfgOut);
} BIXI_MODEM_LINK_PROVIDER;

#endif /* BIXI_MODEM_LINK_H */
