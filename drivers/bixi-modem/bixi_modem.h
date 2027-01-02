/*
 * bixi_modem.h — Xiaomi MIX Flip 2 (bixi / SM8750-AB) Snapdragon X80 5G Modem Driver
 *
 * Clean-room Windows 11 ARM64 WDM driver for SM8750 MPSS bring-up, RPMh/AOSS voting,
 * TrustZone SCM PAS + HYP_ASSIGN, SMEM/SMP2P/IPCC/GLINK-SMEM, QRTR v1 router,
 * read-only RAM-shadow RMTFS, MEMSHARE/DHMS, SERVREG_LOC, TFTP/RFS, QTEELS hold,
 * and QMI DMS/UIM/NAS/WDS radio state machine.
 *
 * Safety contracts:
 *   - Physical UFS EFS partitions (modemst1/modemst2/fsg/fsc) are NEVER written;
 *     read-only snapshots from C:\BixiFw\modem\efs\ are served via RAM CoW shadow.
 *   - Subscriber/device PII (IMEI/IMSI/ICCID/MSISDN) is never logged.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef BIXI_MODEM_H
#define BIXI_MODEM_H

#include <ntddk.h>
#include <ntstrsafe.h>
#include "bixi_modem_link.h"

/* ---- SM8750-AB (bixi) Verified Physical Memory & MMIO Map ---- */
#define BIXI_CMD_DB_PHYS                0x81C60000ULL
#define BIXI_CMD_DB_SIZE                0x00020000UL
#define BIXI_RSC_DRV2_PHYS              0x16520000ULL
#define BIXI_RSC_DRV2_SIZE              0x00010000UL
#define BIXI_AOSS_QMP_PHYS              0x0C300000ULL
#define BIXI_AOSS_QMP_SIZE              0x00001000UL
#define BIXI_IPCC_MPROC_PHYS            0x00406000ULL
#define BIXI_IPCC_MPROC_SIZE            0x00001000UL
#define BIXI_TCSR_MUTEX3_PHYS           0x01F43000ULL
#define BIXI_TCSR_MUTEX3_SIZE           0x00001000UL
#define BIXI_APPS_SMMU_PHYS             0x15000000ULL
#define BIXI_APPS_SMMU_SIZE             0x00100000UL
#define BIXI_IPA_REG_PHYS               0x03F40000ULL
#define BIXI_IPA_REG_SIZE               0x00084000UL
#define BIXI_IPA_GSI_PHYS               0x03E04000ULL
#define BIXI_IPA_GSI_SIZE               0x000FC000UL
#define BIXI_SMEM_PHYS                  0x81D00000ULL
#define BIXI_SMEM_SIZE                  0x00200000UL

#define BIXI_MPSS_DSM1_PHYS             0x84A00000ULL
#define BIXI_MPSS_DSM1_SIZE             0x04900000ULL
#define BIXI_MPSS_DSM2_PHYS             0x89300000ULL
#define BIXI_MPSS_DSM2_SIZE             0x00A80000ULL
#define BIXI_MPSS_FW_PHYS               0x8BA00000ULL
#define BIXI_MPSS_FW_SIZE               0x0F600000ULL
#define BIXI_MPSS_DTB_PHYS              0x9B000000ULL
#define BIXI_MPSS_DTB_SIZE              0x00080000ULL
#define BIXI_IPA_GSI_MEM_PHYS           0x9B090000ULL
#define BIXI_IPA_GSI_MEM_SIZE           0x0000A000ULL

#define BIXI_MPSS_FW_PAS_ID             4u
#define BIXI_MPSS_DTB_PAS_ID            38u
#define BIXI_IPA_FW_PAS_ID              15u

#define BIXI_VMID_HLOS                  3u
#define BIXI_VMID_MSS_MSA               15u
#define BIXI_PERM_RW                    6u
#define BIXI_PERM_RWX                   7u

/* ---- SMEM / SMP2P / IPCC / GLINK Constants ---- */
#define SMEM_HOST_APPS                  0u
#define SMEM_HOST_MPSS                  1u
#define SMEM_HOST_GLOBAL                0xFFFEu
#define SMEM_CANARY                     0xA5A5u

#define ITEM_MPSS_CRASH_REASON          421u
#define ITEM_SMP2P_MPSS_OURS            428u
#define ITEM_SMP2P_MPSS_THEIRS          435u
#define ITEM_GLINK_DESCRIPTOR           478u
#define ITEM_GLINK_OUR_QUEUE            479u
#define ITEM_GLINK_THEIR_QUEUE          480u
#define ITEM_IPA_FILTER_TABLE           497u
#define IPA_Q6_SMEM_SIZE                0xD800u
#define IPA_PER_STATS_SMEM_SIZE         2048u
#define GLINK_QUEUE_SIZE                16384u

#define SMP2P_MAGIC                     0x504D5324u
#define SMP2P_VERSION                   1u
#define SMP2P_SSR_ACK                   (1u << 0)
#define SMP2P_FLAG_RESTART_DONE         (1u << 0)
#define SMP2P_FLAG_RESTART_ACK          (1u << 1)
#define SMP2P_MPSS_FATAL                (1u << 0)
#define SMP2P_MPSS_READY                (1u << 1)
#define SMP2P_MPSS_HANDOVER             (1u << 2)
#define SMP2P_MPSS_STOP_ACK             (1u << 3)

#define IPCC_REG_SEND                   0x0Cu
#define IPCC_CLIENT_AOP                 0u
#define IPCC_CLIENT_MPSS                2u
#define IPCC_SIG_GLINK                  0u
#define IPCC_SIG_SMP2P                  2u

/* ---- QRTR & QMI Constants ---- */
#define QRTR_MAX_PACKET                 8192u
#define QRTR_NODE_MPSS                  0u
#define QRTR_NODE_APPS                  1u
#define QRTR_PORT_CTRL                  0xFFFFFFFEu
#define QRTR_FIRST_PORT                 0x4000u

#define QMI_SVC_WDS                     0x0001u
#define QMI_SVC_DMS                     0x0002u
#define QMI_SVC_NAS                     0x0003u
#define QMI_SVC_WMS                     0x0005u
#define QMI_SVC_UIM                     0x000Bu
#define QMI_SVC_RMTFS                   0x000Eu
#define QMI_SVC_WDA                     0x001Au
#define QMI_SVC_DPM                     0x002Fu
#define QMI_SVC_IPA                     0x0031u
#define QMI_SVC_MEMSHARE                0x0034u
#define QMI_SVC_SERVREG_LOC             0x0040u
#define QMI_SVC_QTEELS                  0x0423u
#define QRTR_SVC_TFTP                   0x1000u

#define BIXI_MODEM_TAG                  'MxIB'
#define BIXI_FW_ROOT                    L"\\??\\C:\\BixiFw\\modem"
#define BIXI_LOG_PATH                   L"\\??\\C:\\BixiLogs\\bixi_modem.log"

/* ---- Shared Driver State ---- */
typedef struct _BIXI_MODEM_RADIO_SLOT {
    ULONG  CardState;   /* 0=absent, 1=present, 2=error */
    ULONG  AppState;    /* 7=ready */
    ULONG  RegState;    /* 0=none, 1=registered, 2=searching, 3=denied */
    ULONG  Roaming;     /* 0=home, 1=roaming */
    ULONG  Rat;         /* 4=GSM, 5=UMTS, 8=LTE, 12=NR5G */
    ULONG  Mcc;
    ULONG  Mnc;
    LONG   Rsrp;
    LONG   SnrTenths;   /* 0.1 dB units, or -32768 when unknown */
    ULONG  Bars;
    CHAR   Iccid[24];   /* RAM-only for Windows MBBCx — never logged */
    CHAR   Imsi[20];    /* RAM-only for Windows MBBCx — never logged */
    CHAR   Operator[64];
} BIXI_MODEM_RADIO_SLOT;

typedef struct _BIXI_MODEM_STATE {
    volatile LONG Stopping;
    volatile LONG Ready;
    volatile LONG Handover;
    volatile LONG Fatal;
    volatile LONG GlinkOpen;
    volatile LONG QrtrHello;
    volatile LONG IpaReady;
    volatile LONG IpaFailed;
    ULONG  Stage;
    ULONG  IpaStage;
    ULONG  ProxyMask;
    ULONG  AossOk;
    LONG   Dsm1Rc;
    LONG   Dsm2Rc;
    LONG   DtbRc;
    LONG   FwRc;
    LONG   IpaPasRc;
    ULONG  ReadyMs;
    ULONG  RmtfsReads;
    ULONG  RmtfsWrites;
    ULONG  TftpReqs;
    ULONG  MemshareAllocs;
    ULONG  ServregReqs;
    ULONG  QteelsReqs;
    ULONG  QteelsHold;
    ULONG  DmsMode;
    ULONG  DmsOnlineSent;
    ULONG  QrtrServices;
    ULONG  SlotCount;
    ULONG  WdaReady;
    ULONG  WdsV4Up;
    ULONG  WdsV6Up;
    volatile LONG TxPkts;
    volatile LONG RxPkts;
    volatile LONG TxDrops;
    volatile LONG RxDrops;
    BIXI_MODEM_RADIO_SLOT Sim[2];
    BIXI_MODEM_NET_CONFIG NetCfg;
    CHAR   CrashReason[256];
} BIXI_MODEM_STATE;

extern BIXI_MODEM_STATE gModem;

/* ---- PASSIVE_LEVEL Mutex (KEVENT SynchronizationEvent — never raises IRQL to APC_LEVEL) ---- */
typedef struct _BM_LOCK {
    KEVENT Event;
} BM_LOCK;

static __inline VOID BmLockInit(BM_LOCK *L)
{
    KeInitializeEvent(&L->Event, SynchronizationEvent, TRUE);
}

static __inline VOID BmLockAcquire(BM_LOCK *L)
{
    (VOID)KeWaitForSingleObject(&L->Event, Executive, KernelMode, FALSE, NULL);
}

static __inline VOID BmLockRelease(BM_LOCK *L)
{
    KeSetEvent(&L->Event, IO_NO_INCREMENT, FALSE);
}

/* ---- Core Logging / Registry / File / Sleep / Link Helpers (BixiModem.c) ---- */
VOID  BmSleepMs(ULONG Ms);
VOID  BmLog(const CHAR *Fmt, ...);
VOID  BmRegSetDword(PCWSTR Name, ULONG Value);
VOID  BmRegSetSz(PCWSTR Name, const CHAR *Value);
ULONG BmRegGetDword(PCWSTR Name, ULONG DefaultValue);
VOID  BmPublishStatus(VOID);

NTSTATUS BmReadFileAlloc(PCWSTR FullPath, PUCHAR *BufOut, ULONG *SizeOut, ULONG MaxBytes);
NTSTATUS BmReadFileRange(PCWSTR FullPath, ULONGLONG Offset, PVOID Dst, ULONG Len, ULONG *BytesReadOut);
BOOLEAN  BmFileExists(PCWSTR FullPath);

VOID BmCacheCleanInvalidate(const VOID *Va, SIZE_T Len);

VOID BmLinkInit(VOID);
VOID BmLinkPoll(VOID);
VOID BmLinkCleanup(VOID);
VOID BmLinkPublishConfig(const BIXI_MODEM_NET_CONFIG *Cfg);
VOID BmLinkDeliverRxIp(const UCHAR *IpPkt, ULONG IpLen);
VOID BmLinkNotifyTxSpace(VOID);

/* ---- TrustZone SCM + AOSS + RPMh + MDT Loader (modem_tz_rpmh.c) ---- */
VOID     BmTzRpmhInit(VOID);
VOID     BmTzRpmhCleanup(VOID);
LONG     BmTzPasIsSupported(ULONG PasId, ULONGLONG *Res1Out);
LONG     BmTzPasInitImage(ULONG PasId, ULONGLONG HdrPa, ULONGLONG *Res1Out);
LONG     BmTzPasMemSetup(ULONG PasId, ULONGLONG Phys, ULONGLONG Size, ULONGLONG *Res1Out);
LONG     BmTzPasAuthReset(ULONG PasId, ULONGLONG *Res1Out);
LONG     BmTzPasShutdown(ULONG PasId, ULONGLONG *Res1Out);
LONG     BmTzAssignMem(ULONGLONG Phys, ULONGLONG Size, ULONG PeerVmid, BOOLEAN Shared, ULONGLONG *Res1Out);
LONG     BmTzUnassignMem(ULONGLONG Phys, ULONGLONG Size, ULONG PeerVmid, BOOLEAN Shared, ULONGLONG *Res1Out);
BOOLEAN  BmAossSendMsg(const CHAR *Msg);
ULONG    BmRpmhTakeMpssProxyVotes(VOID);
VOID     BmRpmhDropMpssProxyVotes(VOID);
BOOLEAN  BmRpmhAcquireIpaPower(VOID);
BOOLEAN  BmLoadMdtImage(const CHAR *Prefix, ULONG PasId, ULONGLONG MemPhys, ULONGLONG RegionSize, BOOLEAN FullSetup);

/* ---- SMEM + SMP2P + IPCC + GLINK-SMEM (modem_smem_glink.c) ---- */
BOOLEAN  BmSmemGlinkMap(VOID);
VOID     BmSmemGlinkUnmap(VOID);
VOID     BmSmp2pInitOurs(VOID);
VOID     BmSmp2pSetStop(VOID);
VOID     BmSmp2pSetIpaClk(BOOLEAN Valid, BOOLEAN Enabled);
BOOLEAN  BmSmp2pReadSlave(ULONG *ValOut, ULONG *FlagsOut);
VOID     BmReadCrashReason(CHAR *Out, SIZE_T Cap);
ULONG    BmSmemInitIpaFilterTable(const UCHAR *Stats2K);
VOID     BmGlinkInitPreboot(VOID);
VOID     BmGlinkPollRx(VOID);
BOOLEAN  BmGlinkIsOpen(VOID);
LONG     BmGlinkSendQrtr(const VOID *Data, ULONG Len);
VOID     BmGlinkLogDiag(ULONG Tick);

/* ---- QRTR v1 Router + QMI Helpers (modem_qrtr.c) ---- */
typedef VOID (*BM_QRTR_RX_CB)(PVOID Ctx, ULONG FromNode, ULONG FromPort, const UCHAR *Data, ULONG Len);
typedef VOID (*BM_QRTR_SVC_CB)(PVOID Ctx, BOOLEAN Arrived, ULONG Service, ULONG Version, ULONG Instance, ULONG Node, ULONG Port);

VOID     BmQrtrInit(VOID);
VOID     BmQrtrInput(const UCHAR *Buf, ULONG Len);
ULONG    BmQrtrOpenPort(BM_QRTR_RX_CB RxCb, BM_QRTR_SVC_CB SvcCb, PVOID Ctx);
BOOLEAN  BmQrtrPublish(ULONG Port, ULONG Service, ULONG Version, ULONG Instance);
BOOLEAN  BmQrtrLookup(ULONG Port, ULONG Service, ULONG Instance);
LONG     BmQrtrSend(ULONG FromPort, ULONG ToNode, ULONG ToPort, const VOID *Data, ULONG Len);
BOOLEAN  BmQrtrFindServer(ULONG Service, ULONG *NodeOut, ULONG *PortOut);
LONG     BmQrtrFlushResumes(VOID);
VOID     BmQrtrSendHelloIfNeeded(VOID);

ULONG    BmQmiEncode(UCHAR *Buf, ULONG Cap, UCHAR Flags, USHORT TxnId, USHORT MsgId, const VOID *Tlvs, USHORT TlvLen);
const UCHAR *BmQmiFindTlv(const UCHAR *Tlvs, ULONG TlvLen, UCHAR Type, USHORT *LenOut);
BOOLEAN  BmQmiTlvPut(UCHAR *Buf, ULONG Cap, ULONG *Pos, UCHAR Type, const VOID *Val, USHORT Len);
BOOLEAN  BmQmiTlvPutResult(UCHAR *Buf, ULONG Cap, ULONG *Pos, USHORT Result, USHORT Error);
BOOLEAN  BmQmiTlvPutU8(UCHAR *Buf, ULONG Cap, ULONG *Pos, UCHAR Type, UCHAR Val);
BOOLEAN  BmQmiTlvPutU16(UCHAR *Buf, ULONG Cap, ULONG *Pos, UCHAR Type, USHORT Val);
BOOLEAN  BmQmiTlvPutU32(UCHAR *Buf, ULONG Cap, ULONG *Pos, UCHAR Type, ULONG Val);
BOOLEAN  BmQmiTlvPutU64(UCHAR *Buf, ULONG Cap, ULONG *Pos, UCHAR Type, ULONGLONG Val);

/* ---- APPS-Side QRTR Services: RMTFS, MEMSHARE, SERVREG, TFTP, QTEELS (modem_services.c) ---- */
BOOLEAN  BmServicesStart(VOID);
VOID     BmServicesPoll(VOID);
BOOLEAN  BmServicesHasPendingTftp(VOID);
VOID     BmServicesCleanup(VOID);

/* ---- SM8750 IPA v5.5 + GSI v5.5 + QMI_IPA (0x31) + QMI_DPM (0x2F) Data Plane (modem_ipa.c) ---- */
VOID     BmIpaInit(VOID);
VOID     BmIpaPoll(VOID);
BOOLEAN  BmIpaIsReady(VOID);
BOOLEAN  BmIpaHasFailed(VOID);
BOOLEAN  BmIpaNeedsFastPoll(VOID);
BOOLEAN  BmIpaSetWanHdrLen(UCHAR UlHdrLen, UCHAR DlHdrLen);
NTSTATUS BmIpaTxIp(UCHAR MuxId, const UCHAR *IpPkt, ULONG IpLen);
VOID     BmIpaStop(VOID);

/* ---- QMI Clients: DMS, UIM, NAS, WDA, WDS (modem_qmi_clients.c) ---- */
VOID     BmQmiClientsStart(VOID);
VOID     BmQmiClientsPoll(ULONG Tick);
NTSTATUS BmQmiSetPreferredSim(UCHAR SimIdx);

#endif /* BIXI_MODEM_H */
