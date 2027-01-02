/*
 * bixi_modem_link.h — Kernel Datapath & Control Link between BixiModem.sys and BixiCell.sys
 *
 * Connects the SM8750 Snapdragon X80 5G Modem / IPA v5.5 hardware driver (BixiModem.sys)
 * to the Windows 11 ARM64 MBBCx 1.0 + NetAdapterCx 2.0 Mobile Broadband driver (BixiCell.sys)
 * via \Callback\BixiModemLink, independent of driver load order.
 *
 * IRQL contracts:
 *   - Provider->TxIpPacket / SetPreferredSim: callable at <= DISPATCH_LEVEL.
 *   - Client->OnRxIpPacket / OnTxSpace / OnConfigUpdate: callable at <= DISPATCH_LEVEL.
 *
 * Privacy contract:
 *   - Imei, Iccid, and Imsi exist solely in non-paged RAM for Windows MBBCx/WwanSvc and MUST
 *     NEVER be written to any log file or diagnostic registry key.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef BIXI_MODEM_LINK_H
#define BIXI_MODEM_LINK_H

#include <ntddk.h>

#define BIXI_MODEM_LINK_CALLBACK_NAME   L"\\Callback\\BixiModemLink"
#define BIXI_MODEM_LINK_VERSION         0x00010002UL

enum {
    BixiModemLinkClientHello   = 1,
    BixiModemLinkClientGoodbye = 2,
    BixiModemLinkProviderUp    = 3,
    BixiModemLinkProviderDown  = 4,
};

typedef struct _BIXI_MODEM_SIM_INFO {
    UCHAR   CardState;      /* 0=absent, 1=present, 2=error */
    UCHAR   AppState;       /* 7=ready */
    UCHAR   RegState;       /* 0=none, 1=registered, 2=searching, 3=denied */
    UCHAR   Roaming;        /* 0=home, 1=roaming */
    UCHAR   Rat;            /* 12=NR5G, 8=LTE, 5/9=UMTS, 4=GSM */
    UCHAR   Bars;           /* 0..5 */
    USHORT  Mcc;
    USHORT  Mnc;
    SHORT   RsrpDbm;        /* e.g. -86 dBm */
    SHORT   SnrTenths;      /* 0.1 dB units, or -32768 when unknown */
    CHAR    Iccid[24];      /* For Windows MBBCx only — never logged */
    CHAR    Imsi[20];       /* For Windows MBBCx only — never logged */
    CHAR    Operator[64];
} BIXI_MODEM_SIM_INFO;

typedef struct _BIXI_MODEM_NET_CONFIG {
    BOOLEAN LinkUp;
    BOOLEAN V4Up;
    BOOLEAN V6Up;
    BOOLEAN ModemReady;
    BOOLEAN RadioOnline;
    UCHAR   SlotCount;      /* 1 or 2 */
    UCHAR   ActiveSim;      /* 0 or 1 */
    UCHAR   PreferredSim;   /* 0, 1, or 0xFF (auto) */
    UCHAR   Rat;            /* 12=NR5G, 8=LTE, 5/9=UMTS, 4=GSM */
    UCHAR   Ipv6PrefixLen;
    UCHAR   Ipv6GwPrefixLen;
    UCHAR   Reserved0;
    ULONG   Bars;           /* 0..5 */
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
    /* Device & Dual-SIM metadata for Windows 11 MBBCx 1.0 / WwanSvc (never logged) */
    CHAR    Imei[20];
    CHAR    FwRev[32];
    ULONGLONG TxPackets;
    ULONGLONG RxPackets;
    ULONGLONG TxDrops;
    ULONGLONG RxDrops;
    BIXI_MODEM_SIM_INFO Sim[2];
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
    NTSTATUS (*SetPreferredSim)(PVOID Context, UCHAR SimIdx);
} BIXI_MODEM_LINK_PROVIDER;

#endif /* BIXI_MODEM_LINK_H */
