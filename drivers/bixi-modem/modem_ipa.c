/*
 * modem_ipa.c — SM8750-AB (bixi) IPA v5.5 + GSI v5.5 Cellular Hardware Data Plane
 *
 * Clean-room Windows 11 ARM64 port of the real-phone-verified bixi-ios SM8750 IPA v5.5 stack:
 *   1. RPMh IPA SVS2 ICC batch vote + IP0 120 MHz BCM clock vote (BmRpmhAcquireIpaPower)
 *   2. Apps SMMU (0x15000000) Stage-1 bypass for IPA AP SID 0x4A0 & uC SID 0x4A2 (Gunyah-safe MMIO)
 *   3. TrustZone PAS 15 ipa_fws.mdt @ 0x9B090000 (0xA000) stage + auth_and_reset
 *   4. IPA v5.5 (0x03F40000) SRAM validation + GSI v5.5 EE0 (0x03E04000) preflight & stale-ch cleanup
 *   5. 128 KiB-aligned <4 GiB DMA arena, GSI EV0, core/resource-group/SRAM init, APPS_CMD_PROD (ep 14 / ch 12)
 *   6. 6 GSI immediate commands (HDR, PROC_CTX, V4/V6 RT, V4/V6 FLT), TCSR-locked Q6 SMEM item 497 (0xD800),
 *      and GSI WAN TX ch 11 + WAN RX ch 1 bring-up
 *   7. SMP2P "ipa" clock handshake + QMI_IPA (0x31) AP server (inst 1) & MPSS client (inst 2) handshake
 *      and runtime filter-rule responder (resolves nr5g_rrc_llc.c:8138 DS early bearer update assert)
 *   8. QMI_DPM (0x2F) OPEN_PORT (ep_type=4, iface=1, rx=2, tx=24) + APPS_WAN_PROD (ep 2) & APPS_WAN_CONS (ep 24)
 *   9. DISPATCH_LEVEL-safe QMAP v1/v5 TX ring + 32-byte ipa_gen_pkt_status_hw_v5_5 RX status/QMAP parser
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "bixi_modem.h"

/* ---- Apps SMMU (0x15000000) Constants ---- */
#define IPA_SMMU_CR0                            0x000u
#define IPA_SMMU_IDR0                           0x020u
#define IPA_SMMU_IDR1                           0x024u
#define IPA_SMMU_GFSR                           0x048u
#define IPA_SMMU_SMR(n)                         (0x800u + 4u * (n))
#define IPA_SMMU_S2CR(n)                        (0xC00u + 4u * (n))
#define IPA_SMMU_CBAR(gr1, n)                   ((gr1) + 4u * (n))
#define IPA_SMMU_CBA2R(gr1, n)                  ((gr1) + 0x800u + 4u * (n))
#define IPA_SMMU_SMR_VALID                      (1u << 31)
#define IPA_SMMU_S2CR_TYPE                      (3u << 16)
#define IPA_SMMU_CBAR_VMID                      0xFFu
#define IPA_SMMU_CBAR_S1_BYPASS                 0x10000u
#define IPA_SMMU_AP_SID                         0x4A0u
#define IPA_SMMU_UC_SID                         0x4A2u

/* ---- IPA v5.5 Register & Local SRAM Partition Constants ---- */
#define IPA_HW_REG_VERSION                      0x0044u
#define IPA_HW_REG_COMP_CFG                     0x0048u
#define IPA_HW_REG_ROUTE                        0x0054u
#define IPA_HW_REG_SHARED_MEM_SIZE              0x005Cu
#define IPA_HW_REG_QSB_MAX_WRITES               0x0070u
#define IPA_HW_REG_QSB_MAX_READS                0x0074u
#define IPA_HW_REG_STATE_FETCHER                0x00C4u
#define IPA_HW_REG_STATE                        0x00D4u
#define IPA_HW_REG_STATE_GSI_AOS                0x00D8u
#define IPA_HW_REG_LOCAL_PKT_PROC_CNTXT_BASE    0x0478u
#define IPA_HW_REG_IDLE_INDICATION_CFG          0x04A8u
#define IPA_HW_REG_QTIME_TIMESTAMP_CFG          0x04ACu
#define IPA_HW_REG_TIMERS_XO_CLK_DIV_CFG        0x04B0u
#define IPA_HW_REG_TIMERS_PULSE_GRAN_CFG        0x04B4u
#define IPA_HW_REG_SRC_RSRC_GRP_01(n)           (0x0500u + 0x20u * (n))
#define IPA_HW_REG_SRC_RSRC_GRP_23(n)           (0x0504u + 0x20u * (n))
#define IPA_HW_REG_SRC_RSRC_GRP_45(n)           (0x0508u + 0x20u * (n))
#define IPA_HW_REG_DST_RSRC_GRP_01(n)           (0x0600u + 0x20u * (n))
#define IPA_HW_REG_DST_RSRC_GRP_23(n)           (0x0604u + 0x20u * (n))
#define IPA_HW_REG_DST_RSRC_GRP_45(n)           (0x0608u + 0x20u * (n))
#define IPA_HW_REG_DST_RSRC_GRP_67(n)           (0x060Cu + 0x20u * (n))
#define IPA_HW_REG_RSRC_GRP_CFG                 0x06A0u
#define IPA_HW_REG_RSRC_GRP_CFG_EXT             0x06A4u
#define IPA_HW_REG_FILTER_CACHE_CFG(n)          (0x105Cu + 0x80u * (n))
#define IPA_HW_REG_ROUTER_CACHE_CFG(n)          (0x1070u + 0x80u * (n))
#define IPA_HW_REG_SRAM_BASE                    0x10000u

#define IPA_QSB_MAX_WRITES_V55                  0x0000008Cu
#define IPA_QTIME_TIMESTAMP_CFG_V55             0x00180E00u
#define IPA_TIMERS_PULSE_GRAN_CFG_V55           0x00000B63u
#define IPA_TIMERS_XO_CLK_DIV_EN_BIT            (1u << 31)
#define IPA_TIMERS_XO_CLK_DIV_MASK              0x000001FFu
#define IPA_IDLE_INDICATION_CFG_V55             0x00000100u
#define IPA_CACHE_CFG_TUPLE_MASK_V55            0x0000007Fu
#define IPA_COMP_CFG_GSI_MULTI_INORDER_RD_DIS   (1u << 7)
#define IPA_COMP_CFG_GSI_MULTI_INORDER_WR_DIS   (1u << 8)
#define IPA_ROUTE_DEF_RETAIN_HDR_BIT            (1u << 27)

/* Exact SM8750 ipa_5_5_mem_part offsets */
#define IPA_MEM55_EMPTY_RULE_OFST               0x1000u
#define IPA_MEM55_V4_FLT_HASH_OFST              0x1288u
#define IPA_MEM55_V4_FLT_NHASH_OFST             0x1308u
#define IPA_MEM55_V6_FLT_HASH_OFST              0x1388u
#define IPA_MEM55_V6_FLT_NHASH_OFST             0x1408u
#define IPA_MEM55_RT_NUM_INDEX                  19u
#define IPA_MEM55_MODEM_RT_INDEX_HI             10u
#define IPA_MEM55_V4_RT_HASH_OFST               0x1488u
#define IPA_MEM55_V4_RT_NHASH_OFST              0x1528u
#define IPA_MEM55_V6_RT_HASH_OFST               0x15C8u
#define IPA_MEM55_V6_RT_NHASH_OFST              0x1668u
#define IPA_MEM55_MODEM_HDR_OFST                0x1708u
#define IPA_MEM55_MODEM_HDR_SIZE                0x0240u
#define IPA_MEM55_APPS_HDR_OFST                 0x1948u
#define IPA_MEM55_APPS_HDR_SIZE                 0x01E0u
#define IPA_MEM55_MODEM_PROC_CTX_OFST           0x1B40u
#define IPA_MEM55_MODEM_PROC_CTX_SIZE           0x0B20u
#define IPA_MEM55_APPS_PROC_CTX_OFST            0x2660u
#define IPA_MEM55_APPS_PROC_CTX_SIZE            0x0200u
#define IPA_MEM55_STATS_QUOTA_Q6_OFST           0x2868u
#define IPA_MEM55_STATS_QUOTA_Q6_SIZE           0x0060u
#define IPA_MEM55_STATS_FNR_OFST                0x2CD0u
#define IPA_MEM55_STATS_FNR_Q6_START            128u
#define IPA_MEM55_STATS_FNR_Q6_COUNT            68u
#define IPA_MEM55_STATS_FNR_Q6_END              (IPA_MEM55_STATS_FNR_Q6_START + IPA_MEM55_STATS_FNR_Q6_COUNT - 1u)
#define IPA_MEM55_STATS_FNR_Q6_SIZE             (IPA_MEM55_STATS_FNR_Q6_COUNT * 16u)
#define IPA_MEM55_STATS_DROP_OFST               0x3910u
#define IPA_MEM55_STATS_DROP_SIZE               0x0020u
#define IPA_MEM55_MODEM_MEM_OFST                0x3938u
#define IPA_MEM55_MODEM_MEM_SIZE                0x0D48u
#define IPA_MEM55_PDN_CONFIG_OFST               0x4F88u
#define IPA_MEM55_PDN_CONFIG_SIZE               0x0050u
#define IPA_MEM55_END_OFST                      0x4FD8u

#define IPA_MEM55_EP_FLT_BITMAP                 0x000094E6ULL
#define IPA_MEM55_EP_FLT_NUM                    8u
#define IPA_MEM55_SRAM_CANARY                   0xDEADBEEFu
#define IPA_MEM55_EMPTY_LCL_TBL_ADDR            (((ULONGLONG)(IPA_MEM55_EMPTY_RULE_OFST >> 3) << 7) | 1ULL)

#define IPA_IMM_OP_IP_V4_FILTER_INIT            3u
#define IPA_IMM_OP_IP_V6_FILTER_INIT            4u
#define IPA_IMM_OP_IP_V4_ROUTING_INIT           7u
#define IPA_IMM_OP_IP_V6_ROUTING_INIT           8u
#define IPA_IMM_OP_HDR_INIT_LOCAL               9u
#define IPA_IMM_OP_DMA_SHARED_MEM               19u
#define IPA_GSI_RE_XFER                         0x2u
#define IPA_GSI_RE_IMMD_CMD                     0x3u
#define IPA_GSI_TRE_FLAGS_IMM                   0x200u
#define IPA_GSI_TRE_FLAGS_XFER                  0x300u

/* ---- IPA v5.5 Endpoint Registers ---- */
#define IPA_EP_CTRL(n)                          (0x1000u + 0x80u * (n))
#define IPA_EP_CFG(n)                           (0x1008u + 0x80u * (n))
#define IPA_EP_HDR(n)                           (0x1010u + 0x80u * (n))
#define IPA_EP_HDR_EXT(n)                       (0x1014u + 0x80u * (n))
#define IPA_EP_HDR_METADATA_MASK(n)             (0x1018u + 0x80u * (n))
#define IPA_EP_HDR_METADATA(n)                  (0x101Cu + 0x80u * (n))
#define IPA_EP_MODE(n)                          (0x1020u + 0x80u * (n))
#define IPA_EP_AGGR(n)                          (0x1024u + 0x80u * (n))
#define IPA_EP_HOL_BLOCK_EN(n)                  (0x102Cu + 0x80u * (n))
#define IPA_EP_HOL_BLOCK_TIMER(n)               (0x1030u + 0x80u * (n))
#define IPA_EP_RSRC_GRP(n)                      (0x1038u + 0x80u * (n))
#define IPA_EP_SEQ(n)                           (0x103Cu + 0x80u * (n))
#define IPA_EP_STATUS(n)                        (0x1040u + 0x80u * (n))
#define IPA_EP_PROD_CFG(n)                      (0x106Cu + 0x80u * (n))
#define IPA_EP_CONS_MIN                         16u

#define IPA_EP_WAN_TX                           2u   /* APPS_WAN_PROD, GSI ch 11 */
#define IPA_EP_CMD_TX                           14u  /* APPS_CMD_PROD, GSI ch 12 */
#define IPA_EP_LAN_RX                           17u  /* APPS_LAN_CONS, GSI ch 14 */
#define IPA_EP_Q6_WAN_CONS                      22u  /* Q6_WAN_CONS */
#define IPA_EP_WAN_RX                           24u  /* APPS_WAN_CONS, GSI ch 1 */

/* ---- GSI v5.5 EE0 Register Offsets (from 0x03E04000) ---- */
#define GSI_REG_STATUS                          0x25000u
#define GSI_REG_CH_CMD                          0x25008u
#define GSI_REG_EV_CH_CMD                       0x25010u
#define GSI_REG_HW_PARAM_2                      0x25040u
#define GSI_REG_HW_PARAM_4                      0x25050u
#define GSI_REG_CNTXT_TYPE_IRQ                  0x25080u
#define GSI_REG_SRC_GSI_CH_IRQ                  0x25090u
#define GSI_REG_SRC_EV_CH_IRQ                   0x2509Cu
#define GSI_REG_CNTXT_INTSET                    0x25220u
#define GSI_REG_CNTXT_MSI_BASE_LSB              0x25230u
#define GSI_REG_CNTXT_MSI_BASE_MSB              0x25234u
#define GSI_REG_ERROR_LOG                       0x25240u
#define GSI_REG_CH_CNTXT_0(k)                   (0x14000u + 0x80u * (k))
#define GSI_REG_CH_CNTXT_1(k)                   (0x14004u + 0x80u * (k))
#define GSI_REG_CH_CNTXT_2(k)                   (0x14008u + 0x80u * (k))
#define GSI_REG_CH_CNTXT_3(k)                   (0x1400Cu + 0x80u * (k))
#define GSI_REG_CH_CNTXT(k, w)                  (0x14000u + 0x80u * (k) + 4u * (w))
#define GSI_REG_CH_QOS(k)                       (0x14048u + 0x80u * (k))
#define GSI_REG_CH_SCRATCH(k, w)                (0x14060u + 0x80u * (k) + 4u * (w))
#define GSI_REG_EV_CNTXT_0(k)                   (0x1C000u + 0x80u * (k))
#define GSI_REG_EV_CNTXT_1(k)                   (0x1C004u + 0x80u * (k))
#define GSI_REG_EV_CNTXT_2(k)                   (0x1C008u + 0x80u * (k))
#define GSI_REG_EV_CNTXT_3(k)                   (0x1C00Cu + 0x80u * (k))
#define GSI_REG_EV_CNTXT_4(k)                   (0x1C010u + 0x80u * (k))
#define GSI_REG_EV_CNTXT_5(k)                   (0x1C014u + 0x80u * (k))
#define GSI_REG_EV_CNTXT(k, w)                  (0x1C000u + 0x80u * (k) + 4u * (w))
#define GSI_REG_CH_DOORBELL_0(k)                (0x24000u + 0x8u * (k))
#define GSI_REG_CH_DOORBELL_1(k)                (0x24004u + 0x8u * (k))
#define GSI_REG_EV_DOORBELL_0(k)                (0x24800u + 0x8u * (k))
#define GSI_REG_EV_DOORBELL_1(k)                (0x24804u + 0x8u * (k))

#define GSI_CMD_ALLOCATE                        0x00u
#define GSI_CMD_START                           0x01u
#define GSI_CMD_STOP                            0x02u
#define GSI_CMD_RESET                           0x09u
#define GSI_CMD_DE_ALLOC                        0x0Au
#define GSI_CMD(op, ch)                         (((ULONG)(op) << 24) | ((ch) & 0xFFu))

#define GSI_STATE_NOT_ALLOCATED                 0u
#define GSI_STATE_ALLOCATED                     1u
#define GSI_STATE_STARTED                       2u
#define GSI_STATE_STOPPED                       3u
#define GSI_STATE_FLOW_CONTROL                  5u

#define GSI_QOS_WAN_DEFAULT                     ((1u << 24) | (3u << 16) | (2u << 10) | 1u)
#define GSI_QOS_CMD_DEFAULT                     ((1u << 24) | (1u << 10) | 15u)

#define IPA_GSI_WAN_EVT_RING                    0u
#define IPA_GSI_WAN_RX_CH                       1u
#define IPA_GSI_WAN_TX_CH                       11u
#define IPA_GSI_CMD_TX_CH                       12u

/* ---- 128 KiB Contiguous <4 GiB DMA Arena Layout ---- */
#define IPA_GSI_ARENA_SIZE                      0x00020000UL
#define IPA_GSI_ARENA_ALLOC_SIZE                0x00040000UL /* Over-allocate 256 KiB -> align to 128 KiB */
#define IPA_GSI_RX_RING_OFF                     0x00000u
#define IPA_GSI_TX_RING_OFF                     0x04000u
#define IPA_GSI_XFER_RING_LEN                   0x04000u
#define IPA_GSI_EVT_RING_OFF                    0x08000u
#define IPA_GSI_EVT_RING_LEN                    0x01000u
#define IPA_GSI_RX_POOL_OFF                     0x09000u
#define IPA_RX_BUF_COUNT                        8u
#define IPA_RX_BUF_STRIDE                       0x0840u
#define IPA_GSI_CMD_RING_OFF                    0x0D400u
#define IPA_GSI_CMD_RING_LEN                    0x00100u
#define IPA_GSI_CMD_PYLD_OFF                    0x0D500u
#define IPA_GSI_CMD_PYLD_CAP                    0x00100u
#define IPA_GSI_CMD_IMG_OFF                     0x0D600u
#define IPA_GSI_CMD_IMG_CAP                     0x02800u
#define IPA_GSI_TX_POOL_OFF                     0x10000u
#define IPA_TX_BUF_COUNT                        30u
#define IPA_TX_BUF_STRIDE                       0x0840u

/* ---- QMAP & QMI Constants ---- */
#define IPA_FRAME_MAX                           2048u
#define IPA_WAN_STATUS_55_LEN                   32u
#define QMAP_HDR_LEN                            4u
#define QMAP_V5_CSUM_LEN                        4u
#define QMAP_V5_CSUM_TYPE                       2u
#define QMAP_NEXT_HEADER                        0x40u
#define QMAP_CONTROL                            0x80u

#define QMI_IPA_INDICATION_REGISTER_V01         0x0020u
#define QMI_IPA_INIT_MODEM_DRIVER_V01           0x0021u
#define QMI_IPA_MASTER_DRIVER_INIT_COMPLETE_V01 0x0022u
#define QMI_IPA_INSTALL_FILTER_RULE_V01         0x0023u
#define QMI_IPA_FILTER_INSTALLED_NOTIF_V01      0x0024u
#define QMI_IPA_CONFIG_V01                      0x0027u
#define QMI_IPA_INIT_MODEM_DRIVER_CMPLT_V01     0x0035u
#define QMI_DPM_OPEN_PORT_V01                   0x0020u

enum {
    IPA_STAGE_IDLE     = 0,
    IPA_STAGE_POWER    = 1,
    IPA_STAGE_SMMU     = 2,
    IPA_STAGE_PAS15    = 3,
    IPA_STAGE_MMIO     = 4,
    IPA_STAGE_GSI      = 5,
    IPA_STAGE_IMM      = 6,
    IPA_STAGE_QMI_IPA  = 7,
    IPA_STAGE_DPM      = 8,
    IPA_STAGE_READY    = 9,
    IPA_STAGE_FAILED   = 10,
};

/* ---- Module State ---- */
static volatile UCHAR *gSmmuVa = NULL;
static volatile UCHAR *gIpaVa  = NULL;
static volatile UCHAR *gGsiVa  = NULL;

static PUCHAR     gArenaRawVa = NULL;
static PUCHAR     gArenaVa    = NULL;
static ULONGLONG  gArenaPa    = 0;
static BOOLEAN    gDmaActive  = FALSE;
static BOOLEAN    gPas15Authed = FALSE;

static ULONG      gIpaVersion = 0;
static ULONG      gSramSize   = 0;
static ULONG      gSramRestr  = 0;
static ULONG      gPerStatsSmemPa = 0;
static UCHAR      gUlHdrLen   = 4u;
static UCHAR      gDlHdrLen   = 4u;

static ULONGLONG  gEvtRp = 0;
static ULONGLONG  gEvtWp = 0;
static ULONGLONG  gRxXferWp = 0;
static USHORT     gRxSlotBuf[IPA_GSI_XFER_RING_LEN / 16u];
static BOOLEAN    gRxBufBusy[IPA_RX_BUF_COUNT];
static ULONG      gRxPosted = 0;
static UCHAR      gRxReasmBuf[IPA_FRAME_MAX + 16u];
static ULONG      gRxReasmLen = 0;
static ULONG      gRxReasmUsed = 0;

static KSPIN_LOCK gTxSpinLock;
static BOOLEAN    gTxLockInit = FALSE;
static ULONGLONG  gTxXferWp = 0;
static USHORT     gTxSlotBuf[IPA_GSI_XFER_RING_LEN / 16u];
static BOOLEAN    gTxBufBusy[IPA_TX_BUF_COUNT];
static ULONG      gTxInflight = 0;
static BOOLEAN    gTxStopped = TRUE;
static BOOLEAN    gTxWantSpaceNotify = FALSE;
static volatile LONGLONG gLastTrafficQpc = 0;

/* QMI_IPA (0x31) + QMI_DPM (0x2F) state */
static BM_LOCK    gIpaQmiLock;
static BOOLEAN    gIpaQmiLockInit = FALSE;
static ULONG      gIpaSrvPort  = 0;
static ULONG      gIpaClntPort = 0;
static ULONG      gDpmClntPort = 0;

static struct {
    BOOLEAN ModemSrvPresent;
    ULONG   ModemSrvNode;
    ULONG   ModemSrvPort;
    BOOLEAN IndClientPresent;
    ULONG   IndClientNode;
    ULONG   IndClientPort;
    BOOLEAN WantMasterInd;
    BOOLEAN MasterIndSent;
    USHORT  NextTxn;
    USHORT  PendingInitTxn;
    BOOLEAN InitSent;
    BOOLEAN InitRespOk;
    BOOLEAN InitFailed;
    BOOLEAN ModemInitPending;
    BOOLEAN ModemInitCmplt;
    ULONG   WaitTicks;
    ULONG   FilterReqs;
} gQmiIpa;

static struct {
    BOOLEAN ServerPresent;
    ULONG   Node;
    ULONG   Port;
    USHORT  PendingTxn;
    BOOLEAN Sent;
    BOOLEAN Done;
    BOOLEAN Opened;
    USHORT  Result;
    USHORT  Error;
    ULONG   WaitTicks;
} gQmiDpm;

/* ---- Low-Level Barriers, Cache & Register Helpers ---- */
static __inline VOID IpaDsb(VOID)
{
    __asm__ volatile("dsb sy" ::: "memory");
}

static __inline VOID IpaCacheClean(const VOID *Va, SIZE_T Len)
{
    ULONG_PTR p = ((ULONG_PTR)Va) & ~(ULONG_PTR)63;
    ULONG_PTR end = (ULONG_PTR)Va + Len;
    IpaDsb();
    while (p < end) {
        __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
        p += 64;
    }
    IpaDsb();
}

static __inline VOID IpaCacheInvalidate(const VOID *Va, SIZE_T Len)
{
    ULONG_PTR p = ((ULONG_PTR)Va) & ~(ULONG_PTR)63;
    ULONG_PTR end = (ULONG_PTR)Va + Len;
    IpaDsb();
    while (p < end) {
        __asm__ volatile("dc ivac, %0" :: "r"(p) : "memory");
        p += 64;
    }
    IpaDsb();
}

static __inline VOID IpaCacheCleanInv(const VOID *Va, SIZE_T Len)
{
    ULONG_PTR p = ((ULONG_PTR)Va) & ~(ULONG_PTR)63;
    ULONG_PTR end = (ULONG_PTR)Va + Len;
    IpaDsb();
    while (p < end) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
        p += 64;
    }
    IpaDsb();
}

/* Gunyah Stage-2 MMIO trap-safe Apps SMMU accessors (never post-index/writeback) */
static __inline ULONG SmmuRd(ULONG Off)
{
    ULONG val = 0;
    const volatile UCHAR *addr = gSmmuVa + Off;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(val) : "r"(addr) : "memory");
    IpaDsb();
    return val;
}

static __inline VOID SmmuWr(ULONG Off, ULONG Val)
{
    volatile UCHAR *addr = gSmmuVa + Off;
    IpaDsb();
    __asm__ volatile("str %w0, [%1]" :: "r"(Val), "r"(addr) : "memory");
    IpaDsb();
}

static __inline ULONG IpaRd(ULONG Off)
{
    ULONG v = READ_REGISTER_ULONG((volatile ULONG *)(gIpaVa + Off));
    IpaDsb();
    return v;
}

static __inline VOID IpaWr(ULONG Off, ULONG Val)
{
    IpaDsb();
    WRITE_REGISTER_ULONG((volatile ULONG *)(gIpaVa + Off), Val);
    IpaDsb();
}

static __inline ULONG GsiRd(ULONG Off)
{
    ULONG v = READ_REGISTER_ULONG((volatile ULONG *)(gGsiVa + Off));
    IpaDsb();
    return v;
}

static __inline VOID GsiWr(ULONG Off, ULONG Val)
{
    IpaDsb();
    WRITE_REGISTER_ULONG((volatile ULONG *)(gGsiVa + Off), Val);
    IpaDsb();
}

static __inline USHORT Get16(const UCHAR *P) { return (USHORT)P[0] | ((USHORT)P[1] << 8); }
static __inline VOID Put16(UCHAR *P, USHORT V) { P[0] = (UCHAR)(V & 0xFFu); P[1] = (UCHAR)(V >> 8); }
static __inline VOID Put32(UCHAR *P, ULONG V)
{
    P[0] = (UCHAR)(V & 0xFFu);
    P[1] = (UCHAR)((V >> 8) & 0xFFu);
    P[2] = (UCHAR)((V >> 16) & 0xFFu);
    P[3] = (UCHAR)(V >> 24);
}

static VOID
NoteTrafficNow(VOID)
{
    LARGE_INTEGER qpc = KeQueryPerformanceCounter(NULL);
    InterlockedExchange64(&gLastTrafficQpc, qpc.QuadPart);
}

/* ---- Step 2: Apps SMMU (0x15000000) Stage-1 Bypass for SID 0x4A0 & 0x4A2 ---- */
static BOOLEAN
SmmuMapOneSid(USHORT Sid, ULONG *SlotOut, ULONG *BankOut, BOOLEAN *MatchedOut)
{
    ULONG idr0 = SmmuRd(IPA_SMMU_IDR0);
    ULONG idr1 = SmmuRd(IPA_SMMU_IDR1);
    ULONG count = idr0 & 0xFFu;
    ULONG banks = idr1 & 0xFFu;
    ULONG firstS1 = (idr1 >> 16) & 0xFFu;
    ULONG pages = 1u << (((idr1 >> 28) & 7u) + 1u);
    ULONG pgSize = (idr1 & (1u << 31)) ? 0x10000u : 0x1000u;
    ULONGLONG usedBanks[2] = { 0, 0 };
    ULONG freeSlot = 0xFFFFFFFFu;
    ULONG ufsS2cr = 0xFFFFFFFFu;

    if (count > 128u) count = 128u;
    if (count == 0 || banks < 2u || banks > 128u || firstS1 >= banks ||
        (pages + banks) * pgSize > BIXI_APPS_SMMU_SIZE) {
        BmLog("IPA SMMU: bad geometry idr0=0x%x idr1=0x%x", idr0, idr1);
        return FALSE;
    }

    for (ULONG i = 0; i < count; i++) {
        ULONG smr  = SmmuRd(IPA_SMMU_SMR(i));
        ULONG s2cr = SmmuRd(IPA_SMMU_S2CR(i));
        ULONG mask = (smr >> 16) & 0x7FFFu;
        if (!(smr & IPA_SMMU_SMR_VALID)) {
            if (freeSlot == 0xFFFFFFFFu) freeSlot = i;
            continue;
        }
        ULONG b = s2cr & 0xFFu;
        if (b < 128u) usedBanks[b >> 6] |= (1ULL << (b & 63u));
        if ((smr & 0xFFFFu) == 0x60u && mask == 0u && (s2cr & IPA_SMMU_S2CR_TYPE) == 0u) {
            ufsS2cr = s2cr;
        }
        if (((smr ^ Sid) & 0x7FFFu & ~mask) == 0u) {
            if (SlotOut)    *SlotOut    = i;
            if (BankOut)    *BankOut    = b;
            if (MatchedOut) *MatchedOut = TRUE;
            return TRUE;
        }
    }

    if (freeSlot == 0xFFFFFFFFu) {
        BmLog("IPA SMMU: no free SMR for sid=0x%x", Sid);
        return FALSE;
    }

    /* Primary path (bixi-ios): allocate unused top-down Stage-1 context bank in S1_BYPASS */
    for (LONG b = (LONG)banks - 1; b >= 2 && b >= (LONG)firstS1; b--) {
        ULONG ub = (ULONG)b;
        ULONG cbarOff, cba2rOff, cbOff, smrVal;
        if (usedBanks[ub >> 6] & (1ULL << (ub & 63u))) continue;
        cbarOff  = IPA_SMMU_CBAR(pgSize, ub);
        cba2rOff = IPA_SMMU_CBA2R(pgSize, ub);
        if (SmmuRd(cbarOff) != 0u || SmmuRd(cba2rOff) != 0u) continue;

        cbOff = (pages + ub) * pgSize;
        SmmuWr(cbarOff, IPA_SMMU_CBAR_S1_BYPASS);
        if ((SmmuRd(cbarOff) & ~IPA_SMMU_CBAR_VMID) != IPA_SMMU_CBAR_S1_BYPASS) continue;
        SmmuWr(cba2rOff, 1u);
        if (SmmuRd(cba2rOff) != 1u || (SmmuRd(cbOff) & 1u) != 0u) continue;

        smrVal = IPA_SMMU_SMR_VALID | (ULONG)Sid;
        SmmuWr(cbOff, 0u);
        SmmuWr(IPA_SMMU_S2CR(freeSlot), ub);
        SmmuWr(IPA_SMMU_SMR(freeSlot), smrVal);
        if (SmmuRd(IPA_SMMU_SMR(freeSlot)) == smrVal) {
            if (SlotOut)    *SlotOut    = freeSlot;
            if (BankOut)    *BankOut    = ub;
            if (MatchedOut) *MatchedOut = FALSE;
            return TRUE;
        }
    }

    /* Fallback (BixiPeach Windows pattern): share UFS CB0 identity Stage-1 context bank */
    if (ufsS2cr != 0xFFFFFFFFu) {
        ULONG smrVal = IPA_SMMU_SMR_VALID | (ULONG)Sid;
        SmmuWr(IPA_SMMU_S2CR(freeSlot), ufsS2cr);
        SmmuWr(IPA_SMMU_SMR(freeSlot), smrVal);
        if (SmmuRd(IPA_SMMU_SMR(freeSlot)) == smrVal) {
            if (SlotOut)    *SlotOut    = freeSlot;
            if (BankOut)    *BankOut    = ufsS2cr & 0xFFu;
            if (MatchedOut) *MatchedOut = FALSE;
            return TRUE;
        }
    }

    BmLog("IPA SMMU: failed to program S1 bypass for sid=0x%x", Sid);
    return FALSE;
}

static BOOLEAN
IpaStepSmmu(VOID)
{
    ULONG s0 = 0, b0 = 0, s1 = 0, b1 = 0;
    BOOLEAN m0 = FALSE, m1 = FALSE;

    if (!gSmmuVa) {
        PHYSICAL_ADDRESS pa;
        pa.QuadPart = (LONGLONG)BIXI_APPS_SMMU_PHYS;
        gSmmuVa = (volatile UCHAR *)MmMapIoSpaceEx(
            pa, BIXI_APPS_SMMU_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
        if (!gSmmuVa) {
            BmLog("IPA SMMU: failed to map 0x15000000");
            return FALSE;
        }
    }
    if (!SmmuMapOneSid(IPA_SMMU_AP_SID, &s0, &b0, &m0) ||
        !SmmuMapOneSid(IPA_SMMU_UC_SID, &s1, &b1, &m1)) {
        return FALSE;
    }
    BmLog("IPA SMMU: S1 bypass ap=0x%x(slot=%u bank=%u m=%u) uc=0x%x(slot=%u bank=%u m=%u) gfsr=0x%x",
          IPA_SMMU_AP_SID, s0, b0, m0 ? 1u : 0u,
          IPA_SMMU_UC_SID, s1, b1, m1 ? 1u : 0u,
          SmmuRd(IPA_SMMU_GFSR));
    return TRUE;
}

/* ---- Step 3: TrustZone PAS 15 (ipa_fws.mdt @ 0x9B090000) ---- */
static BOOLEAN
IpaStepPas15(VOID)
{
    ULONGLONG res1 = 0;
    LONG rc;

    if (gPas15Authed) return TRUE;
    if (!BmFileExists(BIXI_FW_ROOT L"\\ipa_fws.mdt")) {
        BmLog("IPA PAS15: ipa_fws.mdt missing in C:\\BixiFw\\modem\\");
        return FALSE;
    }
    if (!BmLoadMdtImage("ipa_fws", BIXI_IPA_FW_PAS_ID, BIXI_IPA_GSI_MEM_PHYS, BIXI_IPA_GSI_MEM_SIZE, FALSE)) {
        BmLog("IPA PAS15: staging ipa_fws failed");
        return FALSE;
    }
    rc = BmTzPasAuthReset(BIXI_IPA_FW_PAS_ID, &res1);
    gModem.IpaPasRc = (rc != 0) ? rc : (LONG)res1;
    BmLog("PAS_AUTH_AND_RESET(ipa_fws, 15) -> rc=%d res1=0x%llx", rc, res1);
    if (rc != 0 || res1 != 0) return FALSE;
    gPas15Authed = TRUE;
    return TRUE;
}

/* ---- GSI v5.5 Channel & Event Ring Helpers ---- */
static __inline ULONG GsiChState(ULONG Off)
{
    return (GsiRd(Off) >> 20) & 0xFu;
}

static BOOLEAN
GsiRingValid(ULONGLONG Base, ULONG Len)
{
    ULONG align = 16u;
    if (Len == 0 || (Len & 15u) != 0 || (Len / 16u) >= 65536u) return FALSE;
    while (align < Len) align <<= 1;
    return ((Base & ((ULONGLONG)align - 1ULL)) == 0);
}

static VOID
GsiChDoorbell(ULONG Ch, ULONGLONG Wp)
{
    GsiWr(GSI_REG_CH_DOORBELL_1(Ch), (ULONG)(Wp >> 32));
    GsiWr(GSI_REG_CH_DOORBELL_0(Ch), (ULONG)(Wp & 0xFFFFFFFFu));
}

static VOID
GsiEvDoorbell(ULONG Ring, ULONGLONG Wp)
{
    GsiWr(GSI_REG_EV_DOORBELL_1(Ring), (ULONG)(Wp >> 32));
    GsiWr(GSI_REG_EV_DOORBELL_0(Ring), (ULONG)(Wp & 0xFFFFFFFFu));
}

static BOOLEAN
GsiChannelStop(ULONG Ch)
{
    ULONG c0 = GSI_REG_CH_CNTXT_0(Ch);
    for (ULONG attempt = 0; attempt < 8u; attempt++) {
        ULONG st = GsiChState(c0);
        if (st == GSI_STATE_NOT_ALLOCATED || st == GSI_STATE_ALLOCATED || st == GSI_STATE_STOPPED) {
            return TRUE;
        }
        GsiWr(GSI_REG_CH_CMD, GSI_CMD(GSI_CMD_STOP, Ch));
        for (ULONG i = 0; i < 2000u; i++) {
            st = GsiChState(c0);
            if (st == GSI_STATE_STOPPED || st == GSI_STATE_NOT_ALLOCATED || st == GSI_STATE_ALLOCATED) {
                return TRUE;
            }
            KeStallExecutionProcessor(5);
        }
    }
    return FALSE;
}

static BOOLEAN
GsiChannelTeardown(ULONG Ch)
{
    ULONG c0 = GSI_REG_CH_CNTXT_0(Ch), st;
    if (!GsiChannelStop(Ch)) return FALSE;
    st = GsiChState(c0);
    if (st == GSI_STATE_NOT_ALLOCATED) return TRUE;
    if (st != GSI_STATE_ALLOCATED) {
        GsiWr(GSI_REG_CH_CMD, GSI_CMD(GSI_CMD_RESET, Ch));
        for (ULONG i = 0; i < 2000u; i++) {
            if (GsiChState(c0) == GSI_STATE_ALLOCATED) break;
            if (i + 1u == 2000u) return FALSE;
            KeStallExecutionProcessor(5);
        }
    }
    GsiWr(GSI_REG_CH_CMD, GSI_CMD(GSI_CMD_DE_ALLOC, Ch));
    for (ULONG i = 0; i < 2000u; i++) {
        if (GsiChState(c0) == GSI_STATE_NOT_ALLOCATED) return TRUE;
        KeStallExecutionProcessor(5);
    }
    return FALSE;
}

static BOOLEAN
GsiEvtRingTeardown(ULONG Ring)
{
    ULONG c0 = GSI_REG_EV_CNTXT_0(Ring);
    ULONG st = GsiChState(c0);
    if (st == GSI_STATE_NOT_ALLOCATED) return TRUE;
    GsiWr(GSI_REG_EV_CH_CMD, GSI_CMD(GSI_CMD_RESET, Ring));
    for (ULONG i = 0; i < 2000u; i++) {
        if (GsiChState(c0) == GSI_STATE_ALLOCATED) break;
        if (i + 1u == 2000u) return FALSE;
        KeStallExecutionProcessor(5);
    }
    GsiWr(GSI_REG_EV_CH_CMD, GSI_CMD(GSI_CMD_DE_ALLOC, Ring));
    for (ULONG i = 0; i < 2000u; i++) {
        if (GsiChState(c0) == GSI_STATE_NOT_ALLOCATED) return TRUE;
        KeStallExecutionProcessor(5);
    }
    return FALSE;
}

static BOOLEAN
GsiEvtRingAlloc(ULONG Ring, ULONGLONG BasePa, ULONG RingLen)
{
    ULONG c0 = GSI_REG_EV_CNTXT_0(Ring);
    ULONGLONG wp;

    if (!GsiRingValid(BasePa, RingLen)) return FALSE;
    GsiWr(GSI_REG_EV_CH_CMD, GSI_CMD(GSI_CMD_ALLOCATE, Ring));
    for (ULONG i = 0; i < 2000u; i++) {
        if (GsiChState(c0) == GSI_STATE_ALLOCATED) break;
        if (i + 1u == 2000u) return FALSE;
        KeStallExecutionProcessor(5);
    }
    GsiWr(c0, 0x2u | (1u << 7) | (16u << 24)); /* GPI_EV | IRQ | 16B */
    GsiWr(GSI_REG_EV_CNTXT_1(Ring), RingLen);
    GsiWr(GSI_REG_EV_CNTXT_2(Ring), (ULONG)(BasePa & 0xFFFFFFFFu));
    GsiWr(GSI_REG_EV_CNTXT_3(Ring), (ULONG)(BasePa >> 32));
    for (ULONG w = 8u; w <= 13u; w++) GsiWr(GSI_REG_EV_CNTXT(Ring, w), 0u);
    wp = BasePa + (RingLen - 16u);
    GsiEvDoorbell(Ring, wp);
    return TRUE;
}

static BOOLEAN
GsiChannelAlloc(ULONG Ch, BOOLEAN DirToGsi, ULONG EvtRing, ULONGLONG BasePa, ULONG RingLen)
{
    ULONG c0 = GSI_REG_CH_CNTXT_0(Ch);
    if (!GsiRingValid(BasePa, RingLen)) return FALSE;
    GsiWr(GSI_REG_CH_CMD, GSI_CMD(GSI_CMD_ALLOCATE, Ch));
    for (ULONG i = 0; i < 2000u; i++) {
        if (GsiChState(c0) == GSI_STATE_ALLOCATED) break;
        if (i + 1u == 2000u) return FALSE;
        KeStallExecutionProcessor(5);
    }
    GsiWr(c0, 0x2u | (16u << 24) | (DirToGsi ? (1u << 7) : 0u));
    GsiWr(GSI_REG_CH_CNTXT_1(Ch), (RingLen & 0xFFFFFFu) | (EvtRing << 24));
    GsiWr(GSI_REG_CH_CNTXT_2(Ch), (ULONG)(BasePa & 0xFFFFFFFFu));
    GsiWr(GSI_REG_CH_CNTXT_3(Ch), (ULONG)(BasePa >> 32));
    GsiWr(GSI_REG_CH_QOS(Ch), (Ch == IPA_GSI_CMD_TX_CH) ? GSI_QOS_CMD_DEFAULT : GSI_QOS_WAN_DEFAULT);
    for (ULONG w = 0; w < 4u; w++) GsiWr(GSI_REG_CH_SCRATCH(Ch, w), 0u);
    return TRUE;
}

static BOOLEAN
GsiChannelStart(ULONG Ch, ULONGLONG BasePa)
{
    ULONG c0 = GSI_REG_CH_CNTXT_0(Ch);
    GsiWr(GSI_REG_CH_CMD, GSI_CMD(GSI_CMD_START, Ch));
    for (ULONG i = 0; i < 2000u; i++) {
        ULONG st = GsiChState(c0);
        if (st == GSI_STATE_STARTED || st == GSI_STATE_FLOW_CONTROL) {
            GsiWr(GSI_REG_CH_DOORBELL_1(Ch), (ULONG)(BasePa >> 32));
            return TRUE;
        }
        KeStallExecutionProcessor(5);
    }
    return FALSE;
}

/* ---- Step 4: IPA MMIO + GSI EE0 Preflight ---- */
static BOOLEAN
IpaStepMmio(VOID)
{
    ULONG ver, raw, smemSz, restr, status, hw2, hw4, maxCh, maxEv;

    if (!gIpaVa) {
        PHYSICAL_ADDRESS pa;
        pa.QuadPart = (LONGLONG)BIXI_IPA_REG_PHYS;
        gIpaVa = (volatile UCHAR *)MmMapIoSpaceEx(pa, BIXI_IPA_REG_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
        if (!gIpaVa) return FALSE;
    }
    if (!gGsiVa) {
        PHYSICAL_ADDRESS pa;
        pa.QuadPart = (LONGLONG)BIXI_IPA_GSI_PHYS;
        gGsiVa = (volatile UCHAR *)MmMapIoSpaceEx(pa, BIXI_IPA_GSI_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
        if (!gGsiVa) return FALSE;
    }

    ver = IpaRd(IPA_HW_REG_VERSION);
    raw = IpaRd(IPA_HW_REG_SHARED_MEM_SIZE);
    if (ver == 0 || ver == 0xFFFFFFFFu || raw == 0 || raw == 0xFFFFFFFFu) {
        BmLog("IPA MMIO: bad ver=0x%x raw=0x%x", ver, raw);
        return FALSE;
    }
    smemSz = (raw & 0xFFFFu) * 8u;
    restr  = (raw >> 16) * 8u;
    if (smemSz < IPA_MEM55_END_OFST || (ULONGLONG)IPA_HW_REG_SRAM_BASE + restr + smemSz > BIXI_IPA_REG_SIZE) {
        BmLog("IPA MMIO: SRAM too small sz=0x%x restr=0x%x", smemSz, restr);
        return FALSE;
    }
    gIpaVersion = ver;
    gSramSize   = smemSz;
    gSramRestr  = restr;

    status = GsiRd(GSI_REG_STATUS);
    hw2    = GsiRd(GSI_REG_HW_PARAM_2);
    hw4    = GsiRd(GSI_REG_HW_PARAM_4);
    maxCh  = hw2 & 0xFFu;
    maxEv  = hw4 & 0xFFu;
    if (status == 0xFFFFFFFFu || (status & 1u) == 0 || maxCh <= IPA_GSI_CMD_TX_CH || maxEv <= 11u) {
        BmLog("IPA GSI: EE0 not enabled status=0x%x hw2=0x%x hw4=0x%x", status, hw2, hw4);
        return FALSE;
    }
    GsiWr(GSI_REG_CNTXT_INTSET, 1u);
    GsiWr(GSI_REG_CNTXT_MSI_BASE_LSB, 0u);
    GsiWr(GSI_REG_CNTXT_MSI_BASE_MSB, 0u);
    GsiWr(GSI_REG_ERROR_LOG, 0u);

    /* Clean up any warm-reboot leftover GSI WAN/CMD channels before allocating */
    if (GsiChState(GSI_REG_CH_CNTXT_0(IPA_GSI_WAN_TX_CH)) != GSI_STATE_NOT_ALLOCATED)
        (VOID)GsiChannelTeardown(IPA_GSI_WAN_TX_CH);
    if (GsiChState(GSI_REG_CH_CNTXT_0(IPA_GSI_WAN_RX_CH)) != GSI_STATE_NOT_ALLOCATED)
        (VOID)GsiChannelTeardown(IPA_GSI_WAN_RX_CH);
    if (GsiChState(GSI_REG_CH_CNTXT_0(IPA_GSI_CMD_TX_CH)) != GSI_STATE_NOT_ALLOCATED)
        (VOID)GsiChannelTeardown(IPA_GSI_CMD_TX_CH);
    if (GsiChState(GSI_REG_EV_CNTXT_0(IPA_GSI_WAN_EVT_RING)) != GSI_STATE_NOT_ALLOCATED)
        (VOID)GsiEvtRingTeardown(IPA_GSI_WAN_EVT_RING);

    if (GsiChState(GSI_REG_EV_CNTXT_0(IPA_GSI_WAN_EVT_RING)) != GSI_STATE_NOT_ALLOCATED ||
        GsiChState(GSI_REG_CH_CNTXT_0(IPA_GSI_WAN_TX_CH)) != GSI_STATE_NOT_ALLOCATED ||
        GsiChState(GSI_REG_CH_CNTXT_0(IPA_GSI_WAN_RX_CH)) != GSI_STATE_NOT_ALLOCATED ||
        GsiChState(GSI_REG_CH_CNTXT_0(IPA_GSI_CMD_TX_CH)) != GSI_STATE_NOT_ALLOCATED) {
        BmLog("IPA GSI: channels still busy after warm cleanup");
        return FALSE;
    }

    BmLog("IPA MMIO: ver=0x%x sram=0x%x restr=0x%x gsi=(ch=%u ev=%u st=0x%x)",
          gIpaVersion, gSramSize, gSramRestr, maxCh, maxEv, status);
    return TRUE;
}

/* ---- IPA Endpoint Programming (annibale_ipa_ep.inc) ---- */
static VOID
IpaEpHold(ULONG Ep)
{
    if (gIpaVa && Ep < 31u) IpaWr(IPA_EP_CTRL(Ep), 2u);
}

static VOID
IpaProgramCmdProdEp(VOID)
{
    IpaWr(IPA_EP_RSRC_GRP(IPA_EP_LAN_RX), 0u);
    IpaWr(IPA_EP_CTRL(IPA_EP_CMD_TX), 2u);
    IpaWr(IPA_EP_MODE(IPA_EP_CMD_TX), 3u | (IPA_EP_LAN_RX << 4)); /* DMA -> APPS_LAN_CONS */
    IpaWr(IPA_EP_HDR(IPA_EP_CMD_TX), 0u);
    IpaWr(IPA_EP_HDR_EXT(IPA_EP_CMD_TX), 1u); /* big-endian default (!little_endian) */
    IpaWr(IPA_EP_HDR_METADATA(IPA_EP_CMD_TX), 0u);
    IpaWr(IPA_EP_AGGR(IPA_EP_CMD_TX), 0u);
    IpaWr(IPA_EP_RSRC_GRP(IPA_EP_CMD_TX), 0u);
    IpaWr(IPA_EP_STATUS(IPA_EP_CMD_TX), 0u);
    IpaWr(IPA_EP_CTRL(IPA_EP_CMD_TX), 0u);
}

static VOID
IpaProgramWanEndpoints(UCHAR UlHdrLen, UCHAR DlHdrLen)
{
    BOOLEAN ulCsum = (UlHdrLen == 8u);
    BOOLEAN dlCsum = (DlHdrLen == 8u);

    /* APPS_WAN_PROD (ep 2): BASIC mode, QMAP header, status_en=1 -> Q6_WAN_CONS (22) + pkt_suppress */
    IpaWr(IPA_EP_CTRL(IPA_EP_WAN_TX), 2u);
    IpaWr(IPA_EP_CFG(IPA_EP_WAN_TX),
          (ulCsum ? (1u << 1) : 0u) | (ulCsum ? (1u << 3) : 0u));
    IpaWr(IPA_EP_MODE(IPA_EP_WAN_TX), 0u | (IPA_EP_WAN_TX << 4));
    IpaWr(IPA_EP_HDR(IPA_EP_WAN_TX),
          ((ULONG)(UlHdrLen & 0x3Fu)) | (1u << 6)); /* hdr_len + metadata_valid @ 0 */
    IpaWr(IPA_EP_HDR_EXT(IPA_EP_WAN_TX), 1u);       /* big-endian */
    IpaWr(IPA_EP_HDR_METADATA(IPA_EP_WAN_TX), 0u);
    IpaWr(IPA_EP_AGGR(IPA_EP_WAN_TX), 0u);
    IpaWr(IPA_EP_RSRC_GRP(IPA_EP_WAN_TX), 0u);
    IpaWr(IPA_EP_SEQ(IPA_EP_WAN_TX), 0x4u);         /* 2ND_PKT_NO_DEC_UCP */
    IpaWr(IPA_EP_STATUS(IPA_EP_WAN_TX),
          1u | (IPA_EP_Q6_WAN_CONS << 1) | 0x200u); /* EN | ep=22 | PKT_SUPPRESS */
    IpaWr(IPA_EP_CTRL(IPA_EP_WAN_TX), 0u);

    /* APPS_WAN_CONS (ep 24): QMAP header, metadata@1, pkt_size@2, status_en=1 (32B v5.5 status), HOLB=0 */
    IpaWr(IPA_EP_CTRL(IPA_EP_WAN_RX), 2u);
    IpaWr(IPA_EP_CFG(IPA_EP_WAN_RX), (dlCsum ? (3u << 1) : 0u));
    IpaWr(IPA_EP_HDR(IPA_EP_WAN_RX),
          ((ULONG)(DlHdrLen & 0x3Fu)) |
          (1u << 6) | (1u << 7) |                   /* metadata_valid + metadata@1 */
          (1u << 19) | (2u << 20));                 /* pkt_size_valid + pkt_size@2 */
    IpaWr(IPA_EP_HDR_EXT(IPA_EP_WAN_RX),
          1u | (1u << 1) | (1u << 3));              /* big-endian | len_or_pad_valid | payload_len_inc_padding */
    IpaWr(IPA_EP_HDR_METADATA_MASK(IPA_EP_WAN_RX), 0xFF000000u);
    IpaWr(IPA_EP_AGGR(IPA_EP_WAN_RX), 0u);
    IpaWr(IPA_EP_HOL_BLOCK_EN(IPA_EP_WAN_RX), 0u);
    IpaWr(IPA_EP_RSRC_GRP(IPA_EP_WAN_RX), 1u);
    IpaWr(IPA_EP_PROD_CFG(IPA_EP_WAN_RX), 1u);      /* TX_SEL_DL */
    IpaWr(IPA_EP_STATUS(IPA_EP_WAN_RX), 1u);        /* status_en=1, status_ep=0 */
    IpaWr(IPA_EP_CTRL(IPA_EP_WAN_RX), 0u);
}

/* ---- Step 5: Core/SRAM Init + 128 KiB-Aligned DMA Arena + EV0 + CMD Ch 12 ---- */
static VOID
SramZero(ULONG Restr, ULONG Off, ULONG Len)
{
    for (ULONG i = 0; i < Len; i += 4u) {
        IpaWr(IPA_HW_REG_SRAM_BASE + Restr + Off + i, 0u);
    }
}

static VOID
IpaInitCoreAndSram(VOID)
{
    static const ULONG srcRsrc[5][3] = {
        { 0x0A040903u, 0x00000000u, 0x3F003F01u },
        { 0x0C0C0909u, 0x00000000u, 0x00000A0Au },
        { 0x18180909u, 0x00000000u, 0x00001414u },
        { 0x3F003F00u, 0x3F003F00u, 0x3F003F01u },
        { 0x10101616u, 0x00000000u, 0x00001010u },
    };
    static const ULONG dstRsrc[3][4] = {
        { 0x05050606u, 0x00000000u, 0x00000000u, 0x00002727u },
        { 0x03000300u, 0x00000000u, 0x00000000u, 0x00000000u },
        { 0x3F003F00u, 0x00000000u, 0x00000000u, 0x00000000u },
    };
    static const ULONG canaries[] = {
        IPA_MEM55_V4_FLT_HASH_OFST - 4u,  IPA_MEM55_V4_FLT_HASH_OFST,
        IPA_MEM55_V4_FLT_NHASH_OFST - 4u, IPA_MEM55_V4_FLT_NHASH_OFST,
        IPA_MEM55_V6_FLT_HASH_OFST - 4u,  IPA_MEM55_V6_FLT_HASH_OFST,
        IPA_MEM55_V6_FLT_NHASH_OFST - 4u, IPA_MEM55_V6_FLT_NHASH_OFST,
        IPA_MEM55_V4_RT_HASH_OFST - 4u,   IPA_MEM55_V4_RT_HASH_OFST,
        IPA_MEM55_V4_RT_NHASH_OFST - 4u,  IPA_MEM55_V4_RT_NHASH_OFST,
        IPA_MEM55_V6_RT_HASH_OFST - 4u,   IPA_MEM55_V6_RT_HASH_OFST,
        IPA_MEM55_V6_RT_NHASH_OFST - 4u,  IPA_MEM55_V6_RT_NHASH_OFST,
        IPA_MEM55_MODEM_HDR_OFST - 4u,    IPA_MEM55_MODEM_HDR_OFST,
        IPA_MEM55_MODEM_PROC_CTX_OFST - 4u, IPA_MEM55_MODEM_PROC_CTX_OFST,
        IPA_MEM55_STATS_QUOTA_Q6_OFST - 4u, IPA_MEM55_STATS_QUOTA_Q6_OFST,
        IPA_MEM55_MODEM_MEM_OFST - 4u,    IPA_MEM55_MODEM_MEM_OFST,
        IPA_MEM55_PDN_CONFIG_OFST - 4u,   IPA_MEM55_PDN_CONFIG_OFST,
    };
    static const UCHAR fltEps[4] = { 2u, 10u, 12u, 15u };
    ULONG xo, comp, r = gSramRestr;

    IpaWr(IPA_HW_REG_QSB_MAX_WRITES, IPA_QSB_MAX_WRITES_V55);
    IpaWr(IPA_HW_REG_QSB_MAX_READS, IpaRd(IPA_HW_REG_QSB_MAX_READS) & 0xFF000000u);
    IpaWr(IPA_HW_REG_QTIME_TIMESTAMP_CFG, IPA_QTIME_TIMESTAMP_CFG_V55);
    IpaWr(IPA_HW_REG_TIMERS_PULSE_GRAN_CFG, IPA_TIMERS_PULSE_GRAN_CFG_V55);
    xo = IpaRd(IPA_HW_REG_TIMERS_XO_CLK_DIV_CFG);
    if (xo & IPA_TIMERS_XO_CLK_DIV_EN_BIT) {
        IpaWr(IPA_HW_REG_TIMERS_XO_CLK_DIV_CFG, xo & IPA_TIMERS_XO_CLK_DIV_MASK);
    }
    IpaWr(IPA_HW_REG_TIMERS_XO_CLK_DIV_CFG, (xo & IPA_TIMERS_XO_CLK_DIV_MASK) | IPA_TIMERS_XO_CLK_DIV_EN_BIT);

    comp = IpaRd(IPA_HW_REG_COMP_CFG);
    comp |= IPA_COMP_CFG_GSI_MULTI_INORDER_RD_DIS | IPA_COMP_CFG_GSI_MULTI_INORDER_WR_DIS;
    IpaWr(IPA_HW_REG_COMP_CFG, comp);
    IpaWr(IPA_HW_REG_IDLE_INDICATION_CFG, IPA_IDLE_INDICATION_CFG_V55);

    for (ULONG n = 0; n < 5u; n++) {
        IpaWr(IPA_HW_REG_SRC_RSRC_GRP_01(n), srcRsrc[n][0]);
        IpaWr(IPA_HW_REG_SRC_RSRC_GRP_23(n), srcRsrc[n][1]);
        IpaWr(IPA_HW_REG_SRC_RSRC_GRP_45(n), srcRsrc[n][2]);
    }
    for (ULONG n = 0; n < 3u; n++) {
        IpaWr(IPA_HW_REG_DST_RSRC_GRP_01(n), dstRsrc[n][0]);
        IpaWr(IPA_HW_REG_DST_RSRC_GRP_23(n), dstRsrc[n][1]);
        IpaWr(IPA_HW_REG_DST_RSRC_GRP_45(n), dstRsrc[n][2]);
        IpaWr(IPA_HW_REG_DST_RSRC_GRP_67(n), dstRsrc[n][3]);
    }
    IpaWr(IPA_HW_REG_RSRC_GRP_CFG, 0u);
    IpaWr(IPA_HW_REG_RSRC_GRP_CFG_EXT, 0u);

    for (ULONG i = 0; i < 4u; i++) {
        ULONG reg = IPA_HW_REG_FILTER_CACHE_CFG(fltEps[i]);
        IpaWr(reg, IpaRd(reg) & ~IPA_CACHE_CFG_TUPLE_MASK_V55);
    }
    IpaWr(IPA_HW_REG_ROUTER_CACHE_CFG(0u),
          IpaRd(IPA_HW_REG_ROUTER_CACHE_CFG(0u)) & ~IPA_CACHE_CFG_TUPLE_MASK_V55);
    for (ULONG k = IPA_MEM55_MODEM_RT_INDEX_HI + 1u; k < IPA_MEM55_RT_NUM_INDEX; k++) {
        ULONG reg = IPA_HW_REG_ROUTER_CACHE_CFG(k);
        IpaWr(reg, IpaRd(reg) & ~IPA_CACHE_CFG_TUPLE_MASK_V55);
    }

    IpaWr(IPA_HW_REG_ROUTE,
          IPA_EP_WAN_RX | (IPA_EP_WAN_RX << 8) | IPA_ROUTE_DEF_RETAIN_HDR_BIT);

    if (r >= 0x1000u) {
        IpaWr(IPA_HW_REG_SRAM_BASE + IPA_MEM55_EMPTY_RULE_OFST, 0u);
        IpaWr(IPA_HW_REG_SRAM_BASE + IPA_MEM55_EMPTY_RULE_OFST + 4u, 0u);
    }
    SramZero(r, IPA_MEM55_EMPTY_RULE_OFST, 16u);
    for (ULONG i = 0; i < RTL_NUMBER_OF(canaries); i++) {
        IpaWr(IPA_HW_REG_SRAM_BASE + r + canaries[i], IPA_MEM55_SRAM_CANARY);
    }
    SramZero(r, IPA_MEM55_MODEM_HDR_OFST, IPA_MEM55_MODEM_HDR_SIZE + IPA_MEM55_APPS_HDR_SIZE);
    SramZero(r, IPA_MEM55_MODEM_PROC_CTX_OFST, IPA_MEM55_MODEM_PROC_CTX_SIZE + IPA_MEM55_APPS_PROC_CTX_SIZE);
    SramZero(r, IPA_MEM55_STATS_QUOTA_Q6_OFST, IPA_MEM55_STATS_QUOTA_Q6_SIZE);
    SramZero(r, IPA_MEM55_STATS_DROP_OFST, IPA_MEM55_STATS_DROP_SIZE);
    SramZero(r, IPA_MEM55_MODEM_MEM_OFST, IPA_MEM55_MODEM_MEM_SIZE);
    SramZero(r, IPA_MEM55_PDN_CONFIG_OFST, IPA_MEM55_PDN_CONFIG_SIZE);
    if (IPA_HW_REG_SRAM_BASE + IPA_MEM55_STATS_FNR_OFST + IPA_MEM55_STATS_FNR_Q6_SIZE <= BIXI_IPA_REG_SIZE) {
        for (ULONG i = 0; i < IPA_MEM55_STATS_FNR_Q6_SIZE; i += 4u) {
            IpaWr(IPA_HW_REG_SRAM_BASE + IPA_MEM55_STATS_FNR_OFST + i, 0u);
        }
    }
    IpaWr(IPA_HW_REG_LOCAL_PKT_PROC_CNTXT_BASE, r + IPA_MEM55_MODEM_PROC_CTX_OFST);
}

static BOOLEAN
IpaStepGsiPrep(VOID)
{
    if (!gArenaRawVa) {
        PHYSICAL_ADDRESS low, high, boundary;
        ULONGLONG rawPa, alignedPa;
        low.QuadPart      = 0;
        high.QuadPart     = 0xFFFFFFFFULL; /* IPA v5.5 S1 bypass uses 32-bit DMA mask */
        boundary.QuadPart = 0;
        gArenaRawVa = (PUCHAR)MmAllocateContiguousNodeMemory(
            IPA_GSI_ARENA_ALLOC_SIZE, low, high, boundary, PAGE_READWRITE, MM_ANY_NODE_OK);
        if (!gArenaRawVa) {
            BmLog("IPA GSI: failed to allocate <4GiB DMA arena");
            return FALSE;
        }
        rawPa     = (ULONGLONG)MmGetPhysicalAddress(gArenaRawVa).QuadPart;
        alignedPa = (rawPa + (IPA_GSI_ARENA_SIZE - 1ULL)) & ~(ULONGLONG)(IPA_GSI_ARENA_SIZE - 1ULL);
        gArenaVa  = gArenaRawVa + (alignedPa - rawPa);
        gArenaPa  = alignedPa;
    }

    RtlZeroMemory(gArenaVa, IPA_GSI_ARENA_SIZE);
    IpaCacheCleanInv(gArenaVa, IPA_GSI_ARENA_SIZE);
    gDmaActive = TRUE;

    if (!GsiEvtRingAlloc(IPA_GSI_WAN_EVT_RING, gArenaPa + IPA_GSI_EVT_RING_OFF, IPA_GSI_EVT_RING_LEN)) {
        BmLog("IPA GSI: EV0 alloc failed");
        return FALSE;
    }

    gEvtRp    = gArenaPa + IPA_GSI_EVT_RING_OFF;
    gEvtWp    = gArenaPa + IPA_GSI_EVT_RING_OFF + IPA_GSI_EVT_RING_LEN - 16u;
    gRxXferWp = gArenaPa + IPA_GSI_RX_RING_OFF;
    gRxPosted = 0;
    gRxReasmLen = gRxReasmUsed = 0;
    for (ULONG i = 0; i < RTL_NUMBER_OF(gRxSlotBuf); i++) gRxSlotBuf[i] = 0xFFFFu;
    for (ULONG i = 0; i < IPA_RX_BUF_COUNT; i++) gRxBufBusy[i] = FALSE;

    IpaInitCoreAndSram();
    IpaProgramCmdProdEp();
    if (!GsiChannelAlloc(IPA_GSI_CMD_TX_CH, TRUE, IPA_GSI_WAN_EVT_RING,
                         gArenaPa + IPA_GSI_CMD_RING_OFF, IPA_GSI_CMD_RING_LEN)) {
        IpaEpHold(IPA_EP_CMD_TX);
        BmLog("IPA GSI: CMD ch 12 alloc failed");
        return FALSE;
    }

    BmLog("IPA GSI: prep ok arena_pa=0x%llx", gArenaPa);
    return TRUE;
}

/* ---- Step 6: Immediate SRAM Table Init + Q6 SMEM 497 + WAN GSI Channels ---- */
static BOOLEAN
IpaExecImmCmd(ULONG *SlotIo, USHORT Opcode, const UCHAR *Pyld, ULONG PyldLen, PUCHAR ImgVa, ULONG ImgLen)
{
    ULONG slot = *SlotIo;
    PUCHAR ringVa = gArenaVa + IPA_GSI_CMD_RING_OFF;
    ULONGLONG ringPa = gArenaPa + IPA_GSI_CMD_RING_OFF;
    PUCHAR pyldVa = gArenaVa + IPA_GSI_CMD_PYLD_OFF;
    ULONGLONG pyldPa = gArenaPa + IPA_GSI_CMD_PYLD_OFF;
    PUCHAR treVa = ringVa + slot * 16u;
    ULONGLONG trePa = ringPa + (ULONGLONG)slot * 16u;
    USHORT flags = IPA_GSI_TRE_FLAGS_IMM;

    if (ImgVa && ImgLen) IpaCacheCleanInv(ImgVa, ImgLen);
    RtlCopyMemory(pyldVa, Pyld, PyldLen);
    IpaCacheCleanInv(pyldVa, PyldLen);

    RtlZeroMemory(treVa, 16u);
    RtlCopyMemory(treVa + 0, &pyldPa, 8u);
    RtlCopyMemory(treVa + 8, &Opcode, 2u);
    RtlCopyMemory(treVa + 12, &flags, 2u);
    treVa[14] = IPA_GSI_RE_IMMD_CMD;
    IpaCacheCleanInv(treVa, 16u);

    slot = (slot + 1u) % (IPA_GSI_CMD_RING_LEN / 16u);
    *SlotIo = slot;
    GsiChDoorbell(IPA_GSI_CMD_TX_CH, ringPa + (ULONGLONG)slot * 16u);

    for (ULONG poll = 0; poll < 2000u; poll++) {
        ULONGLONG boundary = (ULONGLONG)GsiRd(GSI_REG_EV_CNTXT_4(IPA_GSI_WAN_EVT_RING)) |
                             ((ULONGLONG)GsiRd(GSI_REG_EV_CNTXT_5(IPA_GSI_WAN_EVT_RING)) << 32);
        BOOLEAN recycled = FALSE, done = FALSE, failed = FALSE;

        while (boundary >= gArenaPa + IPA_GSI_EVT_RING_OFF &&
               boundary <  gArenaPa + IPA_GSI_EVT_RING_OFF + IPA_GSI_EVT_RING_LEN &&
               (boundary & 15ULL) == 0 && gEvtRp != boundary) {
            PUCHAR evt = gArenaVa + IPA_GSI_EVT_RING_OFF + (ULONG)(gEvtRp - (gArenaPa + IPA_GSI_EVT_RING_OFF));
            ULONGLONG xferPtr = 0;
            UCHAR code, chid;

            IpaCacheInvalidate(evt, 16u);
            RtlCopyMemory(&xferPtr, evt, 8u);
            code = evt[11];
            chid = evt[15];

            gEvtRp += 16u;
            if (gEvtRp == gArenaPa + IPA_GSI_EVT_RING_OFF + IPA_GSI_EVT_RING_LEN)
                gEvtRp = gArenaPa + IPA_GSI_EVT_RING_OFF;
            gEvtWp += 16u;
            if (gEvtWp == gArenaPa + IPA_GSI_EVT_RING_OFF + IPA_GSI_EVT_RING_LEN)
                gEvtWp = gArenaPa + IPA_GSI_EVT_RING_OFF;
            recycled = TRUE;

            if (chid == IPA_GSI_CMD_TX_CH) {
                if (code != 1u && code != 2u) failed = TRUE;
                else if (xferPtr == trePa)    done   = TRUE;
            }
        }
        if (recycled) GsiEvDoorbell(IPA_GSI_WAN_EVT_RING, gEvtWp);
        if (failed) return FALSE;
        if (done)   return TRUE;
        KeStallExecutionProcessor(100);
    }
    BmLog("IPA IMM: opcode=%u timed out state=0x%x err=0x%x gfsr=0x%x",
          Opcode, IpaRd(IPA_HW_REG_STATE), GsiRd(GSI_REG_ERROR_LOG),
          gSmmuVa ? SmmuRd(IPA_SMMU_GFSR) : 0u);
    return FALSE;
}

static VOID
PackFltrtInit(UCHAR Out[24], ULONGLONG HashPa, USHORT HashSz, USHORT HashLcl,
              ULONGLONG NhashPa, USHORT NhashSz, USHORT NhashLcl)
{
    ULONGLONG w1 = ((ULONGLONG)HashSz & 0xFFFULL) |
                   ((ULONGLONG)HashLcl << 12) |
                   (((ULONGLONG)NhashSz & 0xFFFULL) << 28) |
                   ((ULONGLONG)NhashLcl << 40);
    RtlCopyMemory(Out + 0,  &HashPa, 8u);
    RtlCopyMemory(Out + 8,  &w1,     8u);
    RtlCopyMemory(Out + 16, &NhashPa, 8u);
}

static BOOLEAN
IpaRxPostOne(ULONG BufIdx)
{
    ULONG slot;
    PUCHAR tre;
    ULONGLONG bufPa;
    USHORT cap = IPA_RX_BUF_STRIDE;
    USHORT flags = IPA_GSI_TRE_FLAGS_XFER;

    if (BufIdx >= IPA_RX_BUF_COUNT || gRxBufBusy[BufIdx] || gRxPosted >= IPA_RX_BUF_COUNT)
        return FALSE;
    slot = (ULONG)((gRxXferWp - (gArenaPa + IPA_GSI_RX_RING_OFF)) / 16u);
    if (gRxSlotBuf[slot] != 0xFFFFu) return FALSE;

    tre   = gArenaVa + IPA_GSI_RX_RING_OFF + slot * 16u;
    bufPa = gArenaPa + IPA_GSI_RX_POOL_OFF + (ULONGLONG)BufIdx * IPA_RX_BUF_STRIDE;
    RtlZeroMemory(tre, 16u);
    RtlCopyMemory(tre + 0,  &bufPa, 8u);
    RtlCopyMemory(tre + 8,  &cap,   2u);
    RtlCopyMemory(tre + 12, &flags, 2u);
    tre[14] = IPA_GSI_RE_XFER;
    IpaCacheClean(tre, 16u);

    gRxSlotBuf[slot]   = (USHORT)BufIdx;
    gRxBufBusy[BufIdx] = TRUE;
    gRxPosted++;
    gRxXferWp += 16u;
    if (gRxXferWp == gArenaPa + IPA_GSI_RX_RING_OFF + IPA_GSI_XFER_RING_LEN)
        gRxXferWp = gArenaPa + IPA_GSI_RX_RING_OFF;
    return TRUE;
}

static BOOLEAN
IpaStepImmAndWan(VOID)
{
    UCHAR pyld[32];
    ULONG cmdSlot = 0;
    PUCHAR imgVa = gArenaVa + IPA_GSI_CMD_IMG_OFF;
    ULONGLONG imgPa = gArenaPa + IPA_GSI_CMD_IMG_OFF;
    ULONG r = gSramRestr;
    BOOLEAN ok;

    if (!GsiChannelStart(IPA_GSI_CMD_TX_CH, gArenaPa + IPA_GSI_CMD_RING_OFF)) {
        BmLog("IPA IMM: CMD ch 12 start failed");
        return FALSE;
    }

    /* 1. HDR_INIT_LOCAL */
    {
        USHORT hdrSz = (USHORT)(IPA_MEM55_MODEM_HDR_SIZE + IPA_MEM55_APPS_HDR_SIZE);
        ULONGLONG w1 = ((ULONGLONG)hdrSz & 0xFFFULL) | ((ULONGLONG)(USHORT)(r + IPA_MEM55_MODEM_HDR_OFST) << 12);
        RtlZeroMemory(imgVa, hdrSz);
        RtlCopyMemory(pyld + 0, &imgPa, 8u);
        RtlCopyMemory(pyld + 8, &w1,    8u);
        ok = IpaExecImmCmd(&cmdSlot, IPA_IMM_OP_HDR_INIT_LOCAL, pyld, 16u, imgVa, hdrSz);
    }
    /* 2. DMA_SHARED_MEM (PROC_CTX) */
    if (ok) {
        USHORT pctxSz = (USHORT)(IPA_MEM55_MODEM_PROC_CTX_SIZE + IPA_MEM55_APPS_PROC_CTX_SIZE);
        ULONGLONG w0 = ((ULONGLONG)pctxSz << 16) | ((ULONGLONG)(USHORT)(r + IPA_MEM55_MODEM_PROC_CTX_OFST) << 32);
        RtlZeroMemory(imgVa, pctxSz);
        RtlCopyMemory(pyld + 0, &w0,    8u);
        RtlCopyMemory(pyld + 8, &imgPa, 8u);
        ok = IpaExecImmCmd(&cmdSlot, IPA_IMM_OP_DMA_SHARED_MEM, pyld, 16u, imgVa, pctxSz);
    }
    /* 3 & 4. IP_V4 / IP_V6 ROUTING_INIT */
    if (ok) {
        ULONGLONG entry = IPA_MEM55_EMPTY_LCL_TBL_ADDR;
        USHORT rtSz = (USHORT)(IPA_MEM55_RT_NUM_INDEX * 8u);
        for (ULONG i = 0; i < IPA_MEM55_RT_NUM_INDEX; i++) RtlCopyMemory(imgVa + i * 8u, &entry, 8u);
        PackFltrtInit(pyld, imgPa, rtSz, (USHORT)(r + IPA_MEM55_V4_RT_HASH_OFST),
                      imgPa, rtSz, (USHORT)(r + IPA_MEM55_V4_RT_NHASH_OFST));
        ok = IpaExecImmCmd(&cmdSlot, IPA_IMM_OP_IP_V4_ROUTING_INIT, pyld, 24u, imgVa, rtSz);
        if (ok) {
            PackFltrtInit(pyld, imgPa, rtSz, (USHORT)(r + IPA_MEM55_V6_RT_HASH_OFST),
                          imgPa, rtSz, (USHORT)(r + IPA_MEM55_V6_RT_NHASH_OFST));
            ok = IpaExecImmCmd(&cmdSlot, IPA_IMM_OP_IP_V6_ROUTING_INIT, pyld, 24u, imgVa, rtSz);
        }
    }
    /* 5 & 6. IP_V4 / IP_V6 FILTER_INIT */
    if (ok) {
        ULONGLONG bmap  = IPA_MEM55_EP_FLT_BITMAP;
        ULONGLONG entry = IPA_MEM55_EMPTY_LCL_TBL_ADDR;
        USHORT fltSz = (USHORT)((1u + IPA_MEM55_EP_FLT_NUM) * 8u);
        RtlCopyMemory(imgVa, &bmap, 8u);
        for (ULONG i = 0; i < IPA_MEM55_EP_FLT_NUM; i++) RtlCopyMemory(imgVa + (1u + i) * 8u, &entry, 8u);
        PackFltrtInit(pyld, imgPa, fltSz, (USHORT)(r + IPA_MEM55_V4_FLT_HASH_OFST),
                      imgPa, fltSz, (USHORT)(r + IPA_MEM55_V4_FLT_NHASH_OFST));
        ok = IpaExecImmCmd(&cmdSlot, IPA_IMM_OP_IP_V4_FILTER_INIT, pyld, 24u, imgVa, fltSz);
        if (ok) {
            PackFltrtInit(pyld, imgPa, fltSz, (USHORT)(r + IPA_MEM55_V6_FLT_HASH_OFST),
                          imgPa, fltSz, (USHORT)(r + IPA_MEM55_V6_FLT_NHASH_OFST));
            ok = IpaExecImmCmd(&cmdSlot, IPA_IMM_OP_IP_V6_FILTER_INIT, pyld, 24u, imgVa, fltSz);
        }
    }

    {
        BOOLEAN tdOk = GsiChannelTeardown(IPA_GSI_CMD_TX_CH);
        IpaEpHold(IPA_EP_CMD_TX);
        if (!ok || !tdOk) {
            BmLog("IPA IMM: failed ok=%u td=%u", ok ? 1u : 0u, tdOk ? 1u : 0u);
            return FALSE;
        }
    }

    /* Allocate/initialize Q6 SMEM item 497 (0xD800) with 2 KiB MSM peripheral stats header */
    {
        static const USHORT tlvs[][2] = {
            { 1u, 4u }, { 2u, 4u }, { 7u, 4u }, { 8u, 4u },
            { 9u, 4u }, { 10u, 4u }, { 11u, 4u }, { 12u, 4u },
            { 13u, 4u }, { 17u, 4u }, { 19u, 4u },
        };
        UCHAR stats[IPA_PER_STATS_SMEM_SIZE];
        USHORT cnt = 12u;
        ULONG headVer = 0x00040000u, off = 0x10u;
        RtlZeroMemory(stats, sizeof(stats));
        RtlCopyMemory(stats + 0x04u, &cnt, 2u);
        RtlCopyMemory(stats + 0x08u, &headVer, 4u);
        for (ULONG i = 0; i < RTL_NUMBER_OF(tlvs); i++) {
            ULONG hdr = (ULONG)tlvs[i][0] | ((ULONG)tlvs[i][1] << 16);
            RtlCopyMemory(stats + off, &hdr, 4u);
            off += 4u + tlvs[i][1];
        }
        gPerStatsSmemPa = BmSmemInitIpaFilterTable(stats);
    }

    /* Allocate & start WAN TX Ch 11 + WAN RX Ch 1 */
    if (!GsiChannelAlloc(IPA_GSI_WAN_TX_CH, TRUE, IPA_GSI_WAN_EVT_RING,
                         gArenaPa + IPA_GSI_TX_RING_OFF, IPA_GSI_XFER_RING_LEN) ||
        !GsiChannelAlloc(IPA_GSI_WAN_RX_CH, FALSE, IPA_GSI_WAN_EVT_RING,
                         gArenaPa + IPA_GSI_RX_RING_OFF, IPA_GSI_XFER_RING_LEN) ||
        !GsiChannelStart(IPA_GSI_WAN_TX_CH, gArenaPa + IPA_GSI_TX_RING_OFF) ||
        !GsiChannelStart(IPA_GSI_WAN_RX_CH, gArenaPa + IPA_GSI_RX_RING_OFF)) {
        BmLog("IPA GSI: WAN ch 11/1 alloc or start failed");
        return FALSE;
    }

    for (ULONG i = 0; i < IPA_RX_BUF_COUNT; i++) (VOID)IpaRxPostOne(i);
    if (gRxPosted > 0) GsiChDoorbell(IPA_GSI_WAN_RX_CH, gRxXferWp);

    {
        KIRQL irql;
        KeAcquireSpinLock(&gTxSpinLock, &irql);
        gTxXferWp   = gArenaPa + IPA_GSI_TX_RING_OFF;
        gTxInflight = 0;
        gTxStopped  = FALSE;
        gTxWantSpaceNotify = FALSE;
        for (ULONG i = 0; i < RTL_NUMBER_OF(gTxSlotBuf); i++) gTxSlotBuf[i] = 0xFFFFu;
        for (ULONG i = 0; i < IPA_TX_BUF_COUNT; i++) gTxBufBusy[i] = FALSE;
        KeReleaseSpinLock(&gTxSpinLock, irql);
    }

    BmLog("IPA IMM: 6 SRAM tables + SMEM497(stats_pa=0x%x) + WAN ch11/ch1 STARTED", gPerStatsSmemPa);
    return TRUE;
}

/* ---- Step 7: QMI_IPA (0x31) AP Server (inst 1) + Client (MPSS inst 2) ---- */
static VOID
QmiIpaMaybeSendMasterIndLocked(VOID)
{
    UCHAR tlvs[8], pkt[32];
    ULONG pos = 0, n;
    USHORT txn;

    if (!gQmiIpa.InitRespOk || !gQmiIpa.IndClientPresent ||
        !gQmiIpa.WantMasterInd || gQmiIpa.MasterIndSent) {
        return;
    }
    txn = gQmiIpa.NextTxn++;
    if (gQmiIpa.NextTxn == 0) gQmiIpa.NextTxn = 1u;
    (VOID)BmQmiTlvPutResult(tlvs, sizeof(tlvs), &pos, 0u, 0u);
    n = BmQmiEncode(pkt, sizeof(pkt), 0x04u, txn, QMI_IPA_MASTER_DRIVER_INIT_COMPLETE_V01, tlvs, (USHORT)pos);
    if (n > 0 && BmQrtrSend(gIpaSrvPort, gQmiIpa.IndClientNode, gQmiIpa.IndClientPort, pkt, n) == 0) {
        gQmiIpa.MasterIndSent = TRUE;
        BmLog("IPA QMI(0x31): sent MASTER_DRIVER_INIT_COMPLETE ind -> %u:%u",
              gQmiIpa.IndClientNode, gQmiIpa.IndClientPort);
    }
}

static VOID
QmiIpaSrvRx(PVOID Ctx, ULONG FromNode, ULONG FromPort, const UCHAR *Data, ULONG Len)
{
    USHORT txn, msgId, bodyLen;
    const UCHAR *tlvs;
    UCHAR respTlvs[300], pkt[320];
    ULONG pos = 0, n;

    UNREFERENCED_PARAMETER(Ctx);
    if (FromNode != QRTR_NODE_MPSS || !Data || Len < 7u || Data[0] != 0x00u) return;
    txn     = Get16(Data + 1);
    msgId   = Get16(Data + 3);
    bodyLen = Get16(Data + 5);
    if (7u + bodyLen > Len) return;
    tlvs = Data + 7;

    BmLockAcquire(&gIpaQmiLock);
    switch (msgId) {
    case QMI_IPA_INDICATION_REGISTER_V01: {
        USHORT l10 = 0;
        const UCHAR *v10 = BmQmiFindTlv(tlvs, bodyLen, 0x10u, &l10);
        gQmiIpa.IndClientPresent = TRUE;
        gQmiIpa.IndClientNode    = FromNode;
        gQmiIpa.IndClientPort    = FromPort;
        if (v10 && l10 >= 1u) gQmiIpa.WantMasterInd = (v10[0] != 0u);
        (VOID)BmQmiTlvPutResult(respTlvs, sizeof(respTlvs), &pos, 0u, 0u);
        n = BmQmiEncode(pkt, sizeof(pkt), 0x02u, txn, msgId, respTlvs, (USHORT)pos);
        if (n > 0) (VOID)BmQrtrSend(gIpaSrvPort, FromNode, FromPort, pkt, n);
        QmiIpaMaybeSendMasterIndLocked();
        break;
    }

    case QMI_IPA_INSTALL_FILTER_RULE_V01: {
        USHORT l15 = 0;
        const UCHAR *v15 = BmQmiFindTlv(tlvs, bodyLen, 0x15u, &l15);
        gQmiIpa.FilterReqs++;
        (VOID)BmQmiTlvPutResult(respTlvs, sizeof(respTlvs), &pos, 0u, 0u);
        if (v15 && l15 >= 1u) {
            UCHAR cnt = v15[0];
            USHORT rem = (USHORT)(l15 - 1u);
            if (cnt > 0u && cnt <= 64u && (rem % cnt) == 0u && (rem / cnt) >= 23u) {
                USHORT stride = rem / cnt;
                UCHAR ids[1u + 64u * 4u];
                ids[0] = cnt;
                for (UCHAR i = 0; i < cnt; i++) {
                    const UCHAR *elemEnd = v15 + 1u + (ULONG)(i + 1u) * stride;
                    RtlCopyMemory(ids + 1u + (ULONG)i * 4u, elemEnd - 5u, 4u);
                }
                (VOID)BmQmiTlvPut(respTlvs, sizeof(respTlvs), &pos, 0x11u, ids, (USHORT)(1u + (USHORT)cnt * 4u));
            }
        }
        n = BmQmiEncode(pkt, sizeof(pkt), 0x02u, txn, msgId, respTlvs, (USHORT)pos);
        if (n > 0) (VOID)BmQrtrSend(gIpaSrvPort, FromNode, FromPort, pkt, n);
        if (gQmiIpa.FilterReqs <= 4u) {
            BmLog("IPA QMI(0x31): INSTALL_FILTER_RULE #%u answered", gQmiIpa.FilterReqs);
        }
        break;
    }

    case QMI_IPA_FILTER_INSTALLED_NOTIF_V01:
    case QMI_IPA_CONFIG_V01:
        (VOID)BmQmiTlvPutResult(respTlvs, sizeof(respTlvs), &pos, 0u, 0u);
        n = BmQmiEncode(pkt, sizeof(pkt), 0x02u, txn, msgId, respTlvs, (USHORT)pos);
        if (n > 0) (VOID)BmQrtrSend(gIpaSrvPort, FromNode, FromPort, pkt, n);
        break;

    case QMI_IPA_INIT_MODEM_DRIVER_CMPLT_V01:
        gQmiIpa.ModemInitCmplt = TRUE;
        (VOID)BmQmiTlvPutResult(respTlvs, sizeof(respTlvs), &pos, 0u, 0u);
        n = BmQmiEncode(pkt, sizeof(pkt), 0x02u, txn, msgId, respTlvs, (USHORT)pos);
        if (n > 0) (VOID)BmQrtrSend(gIpaSrvPort, FromNode, FromPort, pkt, n);
        BmLog("IPA QMI(0x31): MODEM_DRIVER_CMPLT received");
        break;

    default:
        (VOID)BmQmiTlvPutResult(respTlvs, sizeof(respTlvs), &pos, 1u, 25u); /* ERR_NOT_SUPPORTED */
        n = BmQmiEncode(pkt, sizeof(pkt), 0x02u, txn, msgId, respTlvs, (USHORT)pos);
        if (n > 0) (VOID)BmQrtrSend(gIpaSrvPort, FromNode, FromPort, pkt, n);
        break;
    }
    BmLockRelease(&gIpaQmiLock);
}

static VOID
QmiIpaClntSvcCb(PVOID Ctx, BOOLEAN Arrived, ULONG Service, ULONG Version, ULONG Instance, ULONG Node, ULONG Port)
{
    UNREFERENCED_PARAMETER(Ctx);
    UNREFERENCED_PARAMETER(Version);
    UNREFERENCED_PARAMETER(Instance);
    if (Service != QMI_SVC_IPA || Node != QRTR_NODE_MPSS) return;

    BmLockAcquire(&gIpaQmiLock);
    if (Arrived) {
        gQmiIpa.ModemSrvPresent = TRUE;
        gQmiIpa.ModemSrvNode    = Node;
        gQmiIpa.ModemSrvPort    = Port;
    } else if (gQmiIpa.ModemSrvPort == Port) {
        gQmiIpa.ModemSrvPresent = FALSE;
    }
    BmLockRelease(&gIpaQmiLock);
}

static VOID
QmiIpaClntRx(PVOID Ctx, ULONG FromNode, ULONG FromPort, const UCHAR *Data, ULONG Len)
{
    USHORT txn, msgId, bodyLen, resLen = 0, pendLen = 0;
    const UCHAR *tlvs, *resTlv, *pendTlv;

    UNREFERENCED_PARAMETER(Ctx);
    if (FromNode != QRTR_NODE_MPSS || !Data || Len < 7u || Data[0] != 0x02u) return;
    txn     = Get16(Data + 1);
    msgId   = Get16(Data + 3);
    bodyLen = Get16(Data + 5);
    if (7u + bodyLen > Len || msgId != QMI_IPA_INIT_MODEM_DRIVER_V01) return;
    tlvs = Data + 7;

    BmLockAcquire(&gIpaQmiLock);
    if (gQmiIpa.ModemSrvPresent && FromPort == gQmiIpa.ModemSrvPort && txn == gQmiIpa.PendingInitTxn) {
        resTlv  = BmQmiFindTlv(tlvs, bodyLen, 0x02u, &resLen);
        pendTlv = BmQmiFindTlv(tlvs, bodyLen, 0x12u, &pendLen);
        if (resTlv && resLen >= 4u) {
            USHORT result = Get16(resTlv);
            USHORT err    = Get16(resTlv + 2);
            gQmiIpa.PendingInitTxn = 0;
            if (result == 0u) {
                gQmiIpa.InitRespOk       = TRUE;
                gQmiIpa.ModemInitPending = (pendTlv && pendLen >= 1u && pendTlv[0] != 0u);
                BmLog("IPA QMI(0x31): INIT_MODEM_DRIVER ok (init_pending=%u)", gQmiIpa.ModemInitPending ? 1u : 0u);
                QmiIpaMaybeSendMasterIndLocked();
            } else {
                gQmiIpa.InitFailed = TRUE;
                BmLog("IPA QMI(0x31): INIT_MODEM_DRIVER rejected res=%u err=%u", result, err);
            }
        }
    }
    BmLockRelease(&gIpaQmiLock);
}

static BOOLEAN
PutTlvU32x2(UCHAR *Buf, ULONG Cap, ULONG *Pos, UCHAR Type, ULONG A, ULONG B)
{
    UCHAR raw[8];
    Put32(raw + 0, A);
    Put32(raw + 4, B);
    return BmQmiTlvPut(Buf, Cap, Pos, Type, raw, 8u);
}

static LONG
IpaStepQmiHandshake(VOID)
{
    BOOLEAN ready = FALSE, failed = FALSE;

    if (!gIpaSrvPort) {
        ULONG mNode = 0, mPort = 0;
        BmSmp2pSetIpaClk(TRUE, TRUE);
        RtlZeroMemory(&gQmiIpa, sizeof(gQmiIpa));
        gQmiIpa.NextTxn = 1u;

        gIpaSrvPort = BmQrtrOpenPort(QmiIpaSrvRx, NULL, NULL);
        if (!gIpaSrvPort || !BmQrtrPublish(gIpaSrvPort, QMI_SVC_IPA, 1u, 1u)) {
            BmLog("IPA QMI(0x31): failed to publish AP server");
            return -1;
        }
        gIpaClntPort = BmQrtrOpenPort(QmiIpaClntRx, QmiIpaClntSvcCb, NULL);
        if (!gIpaClntPort || !BmQrtrLookup(gIpaClntPort, QMI_SVC_IPA, 0u)) {
            BmLog("IPA QMI(0x31): failed to open client");
            return -1;
        }
        if (BmQrtrFindServer(QMI_SVC_IPA, &mNode, &mPort)) {
            QmiIpaClntSvcCb(NULL, TRUE, QMI_SVC_IPA, 1u, 2u, mNode, mPort);
        }
    }

    BmLockAcquire(&gIpaQmiLock);
    if (!gQmiIpa.ModemSrvPresent) {
        ULONG mNode = 0, mPort = 0;
        if (BmQrtrFindServer(QMI_SVC_IPA, &mNode, &mPort)) {
            gQmiIpa.ModemSrvPresent = TRUE;
            gQmiIpa.ModemSrvNode    = mNode;
            gQmiIpa.ModemSrvPort    = mPort;
        }
    }
    if (gQmiIpa.ModemSrvPresent && !gQmiIpa.InitSent && gQmiIpa.PendingInitTxn == 0) {
        UCHAR tlvs[256], pkt[280], fnr[10];
        ULONG pos = 0, n, r = gSramRestr;
        USHORT txn = gQmiIpa.NextTxn++;
        if (gQmiIpa.NextTxn == 0) gQmiIpa.NextTxn = 1u;

        Put32(fnr + 0, IPA_MEM55_STATS_FNR_OFST);
        Put32(fnr + 4, IPA_MEM55_STATS_FNR_Q6_SIZE);
        fnr[8] = (UCHAR)IPA_MEM55_STATS_FNR_Q6_START;
        fnr[9] = (UCHAR)IPA_MEM55_STATS_FNR_Q6_END;

        (VOID)BmQmiTlvPutU32(tlvs, sizeof(tlvs), &pos, 0x10u, 2u); /* MSM_ANDROID */
        (VOID)PutTlvU32x2(tlvs, sizeof(tlvs), &pos, 0x11u, r + IPA_MEM55_MODEM_HDR_OFST,
                          r + IPA_MEM55_MODEM_HDR_OFST + IPA_MEM55_MODEM_HDR_SIZE - 1u);
        (VOID)PutTlvU32x2(tlvs, sizeof(tlvs), &pos, 0x12u, r + IPA_MEM55_V4_RT_NHASH_OFST, IPA_MEM55_MODEM_RT_INDEX_HI);
        (VOID)PutTlvU32x2(tlvs, sizeof(tlvs), &pos, 0x13u, r + IPA_MEM55_V6_RT_NHASH_OFST, IPA_MEM55_MODEM_RT_INDEX_HI);
        (VOID)BmQmiTlvPutU32(tlvs, sizeof(tlvs), &pos, 0x14u, r + IPA_MEM55_V4_FLT_NHASH_OFST);
        (VOID)BmQmiTlvPutU32(tlvs, sizeof(tlvs), &pos, 0x15u, r + IPA_MEM55_V6_FLT_NHASH_OFST);
        (VOID)PutTlvU32x2(tlvs, sizeof(tlvs), &pos, 0x16u, r + IPA_MEM55_MODEM_MEM_OFST, IPA_MEM55_MODEM_MEM_SIZE);
        (VOID)BmQmiTlvPutU32(tlvs, sizeof(tlvs), &pos, 0x17u, IPA_EP_WAN_RX);
        (VOID)PutTlvU32x2(tlvs, sizeof(tlvs), &pos, 0x19u, r + IPA_MEM55_MODEM_PROC_CTX_OFST,
                          r + IPA_MEM55_MODEM_PROC_CTX_OFST + IPA_MEM55_MODEM_PROC_CTX_SIZE - 1u);
        (VOID)PutTlvU32x2(tlvs, sizeof(tlvs), &pos, 0x1Bu, r + IPA_MEM55_V4_RT_HASH_OFST, IPA_MEM55_MODEM_RT_INDEX_HI);
        (VOID)PutTlvU32x2(tlvs, sizeof(tlvs), &pos, 0x1Cu, r + IPA_MEM55_V6_RT_HASH_OFST, IPA_MEM55_MODEM_RT_INDEX_HI);
        (VOID)BmQmiTlvPutU32(tlvs, sizeof(tlvs), &pos, 0x1Du, r + IPA_MEM55_V4_FLT_HASH_OFST);
        (VOID)BmQmiTlvPutU32(tlvs, sizeof(tlvs), &pos, 0x1Eu, r + IPA_MEM55_V6_FLT_HASH_OFST);
        (VOID)BmQmiTlvPutU32(tlvs, sizeof(tlvs), &pos, 0x1Fu, r + IPA_MEM55_STATS_QUOTA_Q6_OFST);
        (VOID)BmQmiTlvPutU32(tlvs, sizeof(tlvs), &pos, 0x20u, IPA_MEM55_STATS_QUOTA_Q6_SIZE);
        (VOID)BmQmiTlvPutU32(tlvs, sizeof(tlvs), &pos, 0x21u, r + IPA_MEM55_STATS_DROP_OFST);
        (VOID)BmQmiTlvPutU32(tlvs, sizeof(tlvs), &pos, 0x22u, IPA_MEM55_STATS_DROP_SIZE);
        (VOID)BmQmiTlvPut(tlvs, sizeof(tlvs), &pos, 0x23u, fnr, sizeof(fnr));
        (VOID)PutTlvU32x2(tlvs, sizeof(tlvs), &pos, 0x24u, 0u, IPA_Q6_SMEM_SIZE);
        if (gPerStatsSmemPa != 0) {
            (VOID)PutTlvU32x2(tlvs, sizeof(tlvs), &pos, 0x25u, gPerStatsSmemPa, IPA_PER_STATS_SMEM_SIZE);
        }

        n = BmQmiEncode(pkt, sizeof(pkt), 0x00u, txn, QMI_IPA_INIT_MODEM_DRIVER_V01, tlvs, (USHORT)pos);
        if (n > 0 && BmQrtrSend(gIpaClntPort, gQmiIpa.ModemSrvNode, gQmiIpa.ModemSrvPort, pkt, n) == 0) {
            gQmiIpa.PendingInitTxn = txn;
            gQmiIpa.InitSent       = TRUE;
            gQmiIpa.WaitTicks      = 0;
            BmLog("IPA QMI(0x31): sent INIT_MODEM_DRIVER txn=%u -> %u:%u restr=0x%x stats=0x%x",
                  txn, gQmiIpa.ModemSrvNode, gQmiIpa.ModemSrvPort, r, gPerStatsSmemPa);
        }
    }

    QmiIpaMaybeSendMasterIndLocked();
    failed = gQmiIpa.InitFailed;
    ready  = gQmiIpa.InitRespOk && !gQmiIpa.InitFailed &&
             (!gQmiIpa.ModemInitPending || gQmiIpa.ModemInitCmplt) &&
             (!gQmiIpa.IndClientPresent || !gQmiIpa.WantMasterInd || gQmiIpa.MasterIndSent);
    gQmiIpa.WaitTicks++;
    BmLockRelease(&gIpaQmiLock);

    if (failed) return -1;
    if (ready) {
        BmLog("IPA QMI(0x31): handshake READY");
        return 0;
    }
    if (gQmiIpa.WaitTicks > 8000u) {
        BmLog("IPA QMI(0x31): timed out");
        return -1;
    }
    return 1; /* in progress */
}

/* ---- Step 8: QMI_DPM (0x2F) OPEN_PORT + WAN Endpoints ---- */
static VOID
QmiDpmSvcCb(PVOID Ctx, BOOLEAN Arrived, ULONG Service, ULONG Version, ULONG Instance, ULONG Node, ULONG Port)
{
    UNREFERENCED_PARAMETER(Ctx);
    UNREFERENCED_PARAMETER(Version);
    UNREFERENCED_PARAMETER(Instance);
    if (Service != QMI_SVC_DPM || Node != QRTR_NODE_MPSS) return;
    BmLockAcquire(&gIpaQmiLock);
    gQmiDpm.ServerPresent = Arrived;
    gQmiDpm.Node = Node;
    gQmiDpm.Port = Port;
    BmLockRelease(&gIpaQmiLock);
}

static VOID
QmiDpmRx(PVOID Ctx, ULONG FromNode, ULONG FromPort, const UCHAR *Data, ULONG Len)
{
    USHORT txn, msgId, bodyLen, resLen = 0;
    const UCHAR *resTlv;

    UNREFERENCED_PARAMETER(Ctx);
    UNREFERENCED_PARAMETER(FromPort);
    if (FromNode != QRTR_NODE_MPSS || !Data || Len < 7u || Data[0] != 0x02u) return;
    txn     = Get16(Data + 1);
    msgId   = Get16(Data + 3);
    bodyLen = Get16(Data + 5);
    if (7u + bodyLen > Len || msgId != QMI_DPM_OPEN_PORT_V01) return;

    BmLockAcquire(&gIpaQmiLock);
    if (txn == gQmiDpm.PendingTxn) {
        resTlv = BmQmiFindTlv(Data + 7, bodyLen, 0x02u, &resLen);
        if (resTlv && resLen >= 4u) {
            gQmiDpm.Result     = Get16(resTlv);
            gQmiDpm.Error      = Get16(resTlv + 2);
            gQmiDpm.PendingTxn = 0;
            gQmiDpm.Done       = TRUE;
            gQmiDpm.Opened     = (gQmiDpm.Result == 0u || (gQmiDpm.Result == 1u && gQmiDpm.Error == 0x1Au));
        }
    }
    BmLockRelease(&gIpaQmiLock);
}

static LONG
IpaStepDpmAndEndpoints(VOID)
{
    BOOLEAN done = FALSE, opened = FALSE;
    USHORT res = 0, err = 0;

    if (!gDpmClntPort) {
        ULONG mNode = 0, mPort = 0;
        RtlZeroMemory(&gQmiDpm, sizeof(gQmiDpm));
        gDpmClntPort = BmQrtrOpenPort(QmiDpmRx, QmiDpmSvcCb, NULL);
        if (!gDpmClntPort || !BmQrtrLookup(gDpmClntPort, QMI_SVC_DPM, 0u)) return -1;
        if (BmQrtrFindServer(QMI_SVC_DPM, &mNode, &mPort)) {
            QmiDpmSvcCb(NULL, TRUE, QMI_SVC_DPM, 1u, 0u, mNode, mPort);
        }
    }

    BmLockAcquire(&gIpaQmiLock);
    if (!gQmiDpm.ServerPresent) {
        ULONG mNode = 0, mPort = 0;
        if (BmQrtrFindServer(QMI_SVC_DPM, &mNode, &mPort)) {
            gQmiDpm.ServerPresent = TRUE;
            gQmiDpm.Node = mNode;
            gQmiDpm.Port = mPort;
        }
    }
    if (gQmiDpm.ServerPresent && !gQmiDpm.Sent && !gQmiDpm.Done) {
        UCHAR tlv11[17], tlvs[24], pkt[40];
        ULONG pos = 0, n;
        tlv11[0] = 1u;
        Put32(tlv11 + 1,  4u);            /* ep_type = EMBEDDED */
        Put32(tlv11 + 5,  1u);            /* iface_id = 1 */
        Put32(tlv11 + 9,  IPA_EP_WAN_TX); /* rx_ep = 2 (MPSS view of APPS_WAN_PROD) */
        Put32(tlv11 + 13, IPA_EP_WAN_RX); /* tx_ep = 24 (MPSS view of APPS_WAN_CONS) */
        (VOID)BmQmiTlvPut(tlvs, sizeof(tlvs), &pos, 0x11u, tlv11, sizeof(tlv11));
        n = BmQmiEncode(pkt, sizeof(pkt), 0x00u, 1u, QMI_DPM_OPEN_PORT_V01, tlvs, (USHORT)pos);
        if (n > 0 && BmQrtrSend(gDpmClntPort, gQmiDpm.Node, gQmiDpm.Port, pkt, n) == 0) {
            gQmiDpm.PendingTxn = 1u;
            gQmiDpm.Sent       = TRUE;
            gQmiDpm.WaitTicks  = 0;
            BmLog("IPA DPM(0x2F): sent OPEN_PORT(ep=4:1 rx=2 tx=24) -> %u:%u", gQmiDpm.Node, gQmiDpm.Port);
        }
    }
    done   = gQmiDpm.Done;
    opened = gQmiDpm.Opened;
    res    = gQmiDpm.Result;
    err    = gQmiDpm.Error;
    gQmiDpm.WaitTicks++;
    BmLockRelease(&gIpaQmiLock);

    if (done) {
        BmLog("IPA DPM(0x2F): OPEN_PORT done opened=%u res=%u err=%u", opened ? 1u : 0u, res, err);
        if (!opened) return -1;
        IpaProgramWanEndpoints(gUlHdrLen, gDlHdrLen);
        BmLog("IPA v5.5 DATA PLANE READY (ul_hdr=%u dl_hdr=%u)", gUlHdrLen, gDlHdrLen);
        return 0;
    }
    if (gQmiDpm.WaitTicks > 6000u) {
        BmLog("IPA DPM(0x2F): OPEN_PORT timed out");
        return -1;
    }
    return 1; /* in progress */
}

/* ---- Step 9: Runtime QMAP Deframing, GSI Event-Ring Polling & QMAP TX ---- */
static VOID
IpaDeliverQmapBatch(const UCHAR *Data, ULONG Len)
{
    ULONG off = 0;
    while (Len - off >= QMAP_HDR_LEN) {
        UCHAR padCd = Data[off + 0];
        UCHAR muxId = Data[off + 1];
        USHORT pktLen = ((USHORT)Data[off + 2] << 8) | Data[off + 3];
        UCHAR pad = padCd & 0x3Fu;
        BOOLEAN ctrl = (padCd & QMAP_CONTROL) != 0;

        off += QMAP_HDR_LEN;
        if (padCd & QMAP_NEXT_HEADER) {
            if (ctrl || Len - off < QMAP_V5_CSUM_LEN || pktLen <= pad ||
                Data[off] != (QMAP_V5_CSUM_TYPE << 1)) {
                break;
            }
            off += QMAP_V5_CSUM_LEN;
        }
        if (pktLen == 0 || pktLen > Len - off) break;
        if (!ctrl && pktLen > pad && (muxId == 1u || muxId == 0u)) {
            const UCHAR *ip = Data + off;
            ULONG ipLen = (ULONG)pktLen - pad;
            UCHAR ver = (ipLen >= 20u) ? (ip[0] >> 4) : 0u;
            if ((ver == 4u || ver == 6u) && ipLen <= IPA_FRAME_MAX) {
                InterlockedIncrement(&gModem.RxPkts);
                NoteTrafficNow();
                BmLinkDeliverRxIp(ip, ipLen);
            } else {
                InterlockedIncrement(&gModem.RxDrops);
            }
        }
        off += pktLen;
    }
}

static VOID
IpaWanRxFeed(const UCHAR *Data, ULONG Len)
{
    while (Len > 0) {
        if (gRxReasmLen == 0) {
            const UCHAR *st;
            ULONG hdrLen, framed;
            if (Len < IPA_WAN_STATUS_55_LEN) {
                InterlockedIncrement(&gModem.RxDrops);
                return;
            }
            st = Data;
            Data += IPA_WAN_STATUS_55_LEN;
            Len  -= IPA_WAN_STATUS_55_LEN;
            if (st[0] != 0x01u && st[0] != 0x04u && st[0] != 0x40u) {
                InterlockedIncrement(&gModem.RxDrops);
                return;
            }
            if (st[4] == 0u && st[5] == 0u) continue;
            if (st[30] != IPA_EP_WAN_RX || Len < QMAP_HDR_LEN) {
                InterlockedIncrement(&gModem.RxDrops);
                return;
            }
            hdrLen = QMAP_HDR_LEN + ((Data[0] & QMAP_NEXT_HEADER) ? QMAP_V5_CSUM_LEN : 0u);
            if (Len < hdrLen) {
                InterlockedIncrement(&gModem.RxDrops);
                return;
            }
            framed = hdrLen + (((ULONG)Data[2] << 8) | Data[3]);
            if (framed > sizeof(gRxReasmBuf)) {
                InterlockedIncrement(&gModem.RxDrops);
                return;
            }
            gRxReasmLen  = framed;
            gRxReasmUsed = 0;
        }
        {
            ULONG left = gRxReasmLen - gRxReasmUsed;
            ULONG take = (Len < left) ? Len : left;
            RtlCopyMemory(gRxReasmBuf + gRxReasmUsed, Data, take);
            gRxReasmUsed += take;
            Data += take;
            Len  -= take;
            if (gRxReasmUsed == gRxReasmLen) {
                IpaDeliverQmapBatch(gRxReasmBuf, gRxReasmLen);
                gRxReasmLen = gRxReasmUsed = 0;
            }
        }
    }
}

static VOID
IpaTxCompleteOne(ULONGLONG XferPtr)
{
    BOOLEAN notify = FALSE;
    KIRQL irql;
    ULONGLONG txBase = gArenaPa + IPA_GSI_TX_RING_OFF;

    if (XferPtr < txBase || XferPtr >= txBase + IPA_GSI_XFER_RING_LEN || (XferPtr & 15ULL) != 0)
        return;

    KeAcquireSpinLock(&gTxSpinLock, &irql);
    {
        ULONG slot = (ULONG)((XferPtr - txBase) / 16u);
        USHORT buf = gTxSlotBuf[slot];
        if (buf < IPA_TX_BUF_COUNT && gTxBufBusy[buf]) {
            gTxSlotBuf[slot] = 0xFFFFu;
            gTxBufBusy[buf]  = FALSE;
            if (gTxInflight > 0) gTxInflight--;
            if (gTxWantSpaceNotify) {
                gTxWantSpaceNotify = FALSE;
                notify = TRUE;
            }
        }
    }
    KeReleaseSpinLock(&gTxSpinLock, irql);

    if (notify) BmLinkNotifyTxSpace();
}

static VOID
IpaPollGsiRings(BOOLEAN ReplenishRx)
{
    ULONGLONG evtBase, boundary;
    ULONG consumed = 0;
    BOOLEAN recycled = FALSE, reposted = FALSE;

    if (!gGsiVa || !gArenaVa) return;
    evtBase  = gArenaPa + IPA_GSI_EVT_RING_OFF;
    boundary = (ULONGLONG)GsiRd(GSI_REG_EV_CNTXT_4(IPA_GSI_WAN_EVT_RING)) |
               ((ULONGLONG)GsiRd(GSI_REG_EV_CNTXT_5(IPA_GSI_WAN_EVT_RING)) << 32);
    if (boundary < evtBase || boundary >= evtBase + IPA_GSI_EVT_RING_LEN || (boundary & 15ULL) != 0)
        return;

    while (gEvtRp != boundary && consumed < 256u) {
        PUCHAR evt = gArenaVa + IPA_GSI_EVT_RING_OFF + (ULONG)(gEvtRp - evtBase);
        ULONGLONG xferPtr = 0;
        USHORT len = 0;
        UCHAR code, type, chid;

        IpaCacheInvalidate(evt, 16u);
        RtlCopyMemory(&xferPtr, evt + 0, 8u);
        RtlCopyMemory(&len,     evt + 8, 2u);
        code = evt[11];
        type = evt[14];
        chid = evt[15];

        gEvtRp += 16u;
        if (gEvtRp == evtBase + IPA_GSI_EVT_RING_LEN) gEvtRp = evtBase;
        gEvtWp += 16u;
        if (gEvtWp == evtBase + IPA_GSI_EVT_RING_LEN) gEvtWp = evtBase;
        recycled = TRUE;
        consumed++;

        if (type == 0x28u) continue; /* GCI */
        if (chid == IPA_GSI_WAN_TX_CH) {
            IpaTxCompleteOne(xferPtr);
            continue;
        }
        if (chid != IPA_GSI_WAN_RX_CH) continue;
        {
            ULONGLONG rxBase = gArenaPa + IPA_GSI_RX_RING_OFF;
            ULONG slot;
            USHORT bufIdx;
            BOOLEAN valid;
            if (xferPtr < rxBase || xferPtr >= rxBase + IPA_GSI_XFER_RING_LEN || (xferPtr & 15ULL) != 0)
                continue;
            slot   = (ULONG)((xferPtr - rxBase) / 16u);
            bufIdx = gRxSlotBuf[slot];
            if (bufIdx >= IPA_RX_BUF_COUNT || !gRxBufBusy[bufIdx]) continue;

            valid = (code == 1u || code == 2u || code == 4u) && len != 0 && len <= IPA_RX_BUF_STRIDE;
            gRxSlotBuf[slot] = 0xFFFFu;
            if (ReplenishRx) {
                if (valid) {
                    PUCHAR buf = gArenaVa + IPA_GSI_RX_POOL_OFF + (ULONG)bufIdx * IPA_RX_BUF_STRIDE;
                    IpaCacheInvalidate(buf, len);
                    IpaWanRxFeed(buf, len);
                } else {
                    gRxReasmLen = gRxReasmUsed = 0;
                    InterlockedIncrement(&gModem.RxDrops);
                }
            }
            gRxBufBusy[bufIdx] = FALSE;
            if (gRxPosted > 0) gRxPosted--;
            if (ReplenishRx && IpaRxPostOne(bufIdx)) reposted = TRUE;
        }
    }
    if (reposted) GsiChDoorbell(IPA_GSI_WAN_RX_CH, gRxXferWp);
    if (recycled) GsiEvDoorbell(IPA_GSI_WAN_EVT_RING, gEvtWp);
}

/* ---- Public Entry Points ---- */
VOID
BmIpaInit(VOID)
{
    if (!gTxLockInit) {
        KeInitializeSpinLock(&gTxSpinLock);
        gTxLockInit = TRUE;
    }
    if (!gIpaQmiLockInit) {
        BmLockInit(&gIpaQmiLock);
        gIpaQmiLockInit = TRUE;
    }
    gModem.IpaStage = IPA_STAGE_IDLE;
    InterlockedExchange(&gModem.IpaReady, 0);
    InterlockedExchange(&gModem.IpaFailed, 0);
    gTxStopped = TRUE;
    gUlHdrLen = 4u;
    gDlHdrLen = 4u;
    gIpaSrvPort = gIpaClntPort = gDpmClntPort = 0;
}

BOOLEAN
BmIpaIsReady(VOID)
{
    return (gModem.IpaReady != 0);
}

BOOLEAN
BmIpaHasFailed(VOID)
{
    return (gModem.IpaFailed != 0);
}

BOOLEAN
BmIpaNeedsFastPoll(VOID)
{
    if (gModem.IpaStage > IPA_STAGE_IDLE && gModem.IpaStage < IPA_STAGE_READY) {
        return TRUE;
    }
    if (gModem.IpaReady) {
        LARGE_INTEGER freq, now = KeQueryPerformanceCounter(&freq);
        LONGLONG last = InterlockedCompareExchange64(&gLastTrafficQpc, 0, 0);
        if (gTxInflight > 0) return TRUE;
        if (last > 0 && freq.QuadPart > 0 &&
            (now.QuadPart - last) < (freq.QuadPart / 2)) { /* 500 ms post-packet fast poll */
            return TRUE;
        }
    }
    return FALSE;
}

BOOLEAN
BmIpaSetWanHdrLen(UCHAR UlHdrLen, UCHAR DlHdrLen)
{
    if ((UlHdrLen != 4u && UlHdrLen != 8u) || (DlHdrLen != 4u && DlHdrLen != 8u)) return FALSE;
    if (gUlHdrLen == UlHdrLen && gDlHdrLen == DlHdrLen) return TRUE;
    gUlHdrLen = UlHdrLen;
    gDlHdrLen = DlHdrLen;
    if (gModem.IpaReady && gIpaVa) {
        IpaProgramWanEndpoints(gUlHdrLen, gDlHdrLen);
        BmLog("IPA: updated WAN endpoint header lengths ul=%u dl=%u", gUlHdrLen, gDlHdrLen);
    }
    return TRUE;
}

NTSTATUS
BmIpaTxIp(UCHAR MuxId, const UCHAR *IpPkt, ULONG IpLen)
{
    KIRQL irql;
    ULONG hdrLen, pad, totalLen, slot, bufIdx = IPA_TX_BUF_COUNT;
    PUCHAR dst, tre;
    ULONGLONG bufPa;
    USHORT tlen, flags = IPA_GSI_TRE_FLAGS_XFER;

    if (!gModem.IpaReady || !IpPkt || IpLen < 20u || IpLen > 1500u) {
        InterlockedIncrement(&gModem.TxDrops);
        return STATUS_INVALID_PARAMETER;
    }

    KeAcquireSpinLock(&gTxSpinLock, &irql);
    if (gTxStopped || !gArenaVa || !gGsiVa) {
        KeReleaseSpinLock(&gTxSpinLock, irql);
        InterlockedIncrement(&gModem.TxDrops);
        return STATUS_DEVICE_NOT_READY;
    }

    hdrLen   = gUlHdrLen;
    pad      = (4u - (IpLen & 3u)) & 3u;
    totalLen = hdrLen + IpLen + pad;
    if (totalLen > IPA_TX_BUF_STRIDE) {
        KeReleaseSpinLock(&gTxSpinLock, irql);
        InterlockedIncrement(&gModem.TxDrops);
        return STATUS_INVALID_BUFFER_SIZE;
    }

    slot = (ULONG)((gTxXferWp - (gArenaPa + IPA_GSI_TX_RING_OFF)) / 16u);
    if (gTxSlotBuf[slot] == 0xFFFFu) {
        for (ULONG i = 0; i < IPA_TX_BUF_COUNT; i++) {
            if (!gTxBufBusy[i]) { bufIdx = i; break; }
        }
    }
    if (bufIdx == IPA_TX_BUF_COUNT) {
        gTxWantSpaceNotify = TRUE;
        KeReleaseSpinLock(&gTxSpinLock, irql);
        return STATUS_DEVICE_BUSY;
    }

    dst = gArenaVa + IPA_GSI_TX_POOL_OFF + bufIdx * IPA_TX_BUF_STRIDE;
    {
        USHORT plen = (USHORT)(IpLen + pad);
        dst[0] = (UCHAR)((pad & 0x3Fu) | ((hdrLen == 8u) ? QMAP_NEXT_HEADER : 0u));
        dst[1] = (MuxId != 0) ? MuxId : 1u;
        dst[2] = (UCHAR)(plen >> 8);
        dst[3] = (UCHAR)(plen & 0xFFu);
        if (hdrLen == 8u) {
            dst[4] = (QMAP_V5_CSUM_TYPE << 1);
            dst[5] = 0u;
            dst[6] = 0u;
            dst[7] = 0u;
        }
        RtlCopyMemory(dst + hdrLen, IpPkt, IpLen);
        if (pad > 0) RtlZeroMemory(dst + hdrLen + IpLen, pad);
    }
    IpaCacheClean(dst, totalLen);

    tre   = gArenaVa + IPA_GSI_TX_RING_OFF + slot * 16u;
    bufPa = gArenaPa + IPA_GSI_TX_POOL_OFF + (ULONGLONG)bufIdx * IPA_TX_BUF_STRIDE;
    tlen  = (USHORT)totalLen;
    RtlZeroMemory(tre, 16u);
    RtlCopyMemory(tre + 0,  &bufPa, 8u);
    RtlCopyMemory(tre + 8,  &tlen,  2u);
    RtlCopyMemory(tre + 12, &flags, 2u);
    tre[14] = IPA_GSI_RE_XFER;
    IpaCacheClean(tre, 16u);

    gTxSlotBuf[slot]   = (USHORT)bufIdx;
    gTxBufBusy[bufIdx] = TRUE;
    gTxInflight++;
    gTxXferWp += 16u;
    if (gTxXferWp == gArenaPa + IPA_GSI_TX_RING_OFF + IPA_GSI_XFER_RING_LEN)
        gTxXferWp = gArenaPa + IPA_GSI_TX_RING_OFF;

    GsiChDoorbell(IPA_GSI_WAN_TX_CH, gTxXferWp);
    KeReleaseSpinLock(&gTxSpinLock, irql);

    InterlockedIncrement(&gModem.TxPkts);
    NoteTrafficNow();
    return STATUS_SUCCESS;
}

VOID
BmIpaPoll(VOID)
{
    LONG rc;

    if (!gModem.Ready || !gModem.GlinkOpen || gModem.Fatal || gModem.Stopping) return;

    if (gModem.IpaStage == IPA_STAGE_FAILED) return;
    if (gModem.IpaStage == IPA_STAGE_READY) {
        IpaPollGsiRings(TRUE);
        return;
    }

    if (gModem.IpaStage == IPA_STAGE_IDLE) {
        gModem.IpaStage = IPA_STAGE_POWER;
    }

    /* Run synchronous hardware bring-up stages in a single pass once GLINK is open */
    if (gModem.IpaStage == IPA_STAGE_POWER) {
        if (!BmRpmhAcquireIpaPower()) goto fail;
        gModem.IpaStage = IPA_STAGE_SMMU;
    }
    if (gModem.IpaStage == IPA_STAGE_SMMU) {
        if (!IpaStepSmmu()) goto fail;
        gModem.IpaStage = IPA_STAGE_PAS15;
    }
    if (gModem.IpaStage == IPA_STAGE_PAS15) {
        if (!IpaStepPas15()) goto fail;
        gModem.IpaStage = IPA_STAGE_MMIO;
    }
    if (gModem.IpaStage == IPA_STAGE_MMIO) {
        if (!IpaStepMmio()) goto fail;
        gModem.IpaStage = IPA_STAGE_GSI;
    }
    if (gModem.IpaStage == IPA_STAGE_GSI) {
        if (!IpaStepGsiPrep()) goto fail;
        gModem.IpaStage = IPA_STAGE_IMM;
    }
    if (gModem.IpaStage == IPA_STAGE_IMM) {
        if (!IpaStepImmAndWan()) goto fail;
        gModem.IpaStage = IPA_STAGE_QMI_IPA;
        BmPublishStatus();
    }
    if (gModem.IpaStage == IPA_STAGE_QMI_IPA) {
        rc = IpaStepQmiHandshake();
        if (rc < 0) goto fail;
        if (rc > 0) return;
        gModem.IpaStage = IPA_STAGE_DPM;
    }
    if (gModem.IpaStage == IPA_STAGE_DPM) {
        rc = IpaStepDpmAndEndpoints();
        if (rc < 0) goto fail;
        if (rc > 0) return;
        gModem.IpaStage = IPA_STAGE_READY;
        InterlockedExchange(&gModem.IpaReady, 1);
        BmPublishStatus();
    }
    return;

fail:
    BmLog("IPA ERROR: bring-up failed at IpaStage=%u", gModem.IpaStage);
    gModem.IpaStage = IPA_STAGE_FAILED;
    InterlockedExchange(&gModem.IpaFailed, 1);
    BmPublishStatus();
}

VOID
BmIpaStop(VOID)
{
    KIRQL irql;
    BOOLEAN stopped = TRUE;

    InterlockedExchange(&gModem.IpaReady, 0);
    if (gTxLockInit) {
        KeAcquireSpinLock(&gTxSpinLock, &irql);
        gTxStopped = TRUE;
        KeReleaseSpinLock(&gTxSpinLock, irql);
    }
    BmSmp2pSetIpaClk(TRUE, FALSE);

    if (gDmaActive && gGsiVa) {
        for (ULONG i = 0; i < 500u && gTxInflight > 0; i++) {
            IpaPollGsiRings(FALSE);
            if (gTxInflight > 0) BmSleepMs(1);
        }
        if (gIpaVa) {
            IpaWr(IPA_EP_HOL_BLOCK_EN(IPA_EP_WAN_RX), 0u);
            IpaWr(IPA_EP_HOL_BLOCK_TIMER(IPA_EP_WAN_RX), 0u);
            IpaWr(IPA_EP_HOL_BLOCK_EN(IPA_EP_WAN_RX), 1u);
            IpaWr(IPA_EP_HOL_BLOCK_EN(IPA_EP_WAN_RX), 1u);
        }
        {
            BOOLEAN okTx  = GsiChannelTeardown(IPA_GSI_WAN_TX_CH);
            BOOLEAN okRx  = GsiChannelTeardown(IPA_GSI_WAN_RX_CH);
            BOOLEAN okCmd = GsiChannelTeardown(IPA_GSI_CMD_TX_CH);
            BOOLEAN okEv  = (okTx && okRx && okCmd) ? GsiEvtRingTeardown(IPA_GSI_WAN_EVT_RING) : FALSE;
            stopped = (okTx && okRx && okCmd && okEv);
        }
        if (gIpaVa) {
            IpaEpHold(IPA_EP_WAN_TX);
            IpaEpHold(IPA_EP_WAN_RX);
            IpaEpHold(IPA_EP_CMD_TX);
        }
        if (stopped) gDmaActive = FALSE;
    }

    /* Retain DMA memory if hardware stop was not confirmed (prevents SMMU fault on shutdown) */
    if (!gDmaActive && gArenaRawVa) {
        MmFreeContiguousMemory(gArenaRawVa);
        gArenaRawVa = gArenaVa = NULL;
        gArenaPa = 0;
    }
    if (gGsiVa) {
        MmUnmapIoSpace((PVOID)gGsiVa, BIXI_IPA_GSI_SIZE);
        gGsiVa = NULL;
    }
    if (gIpaVa) {
        MmUnmapIoSpace((PVOID)gIpaVa, BIXI_IPA_REG_SIZE);
        gIpaVa = NULL;
    }
    if (gSmmuVa) {
        MmUnmapIoSpace((PVOID)gSmmuVa, BIXI_APPS_SMMU_SIZE);
        gSmmuVa = NULL;
    }
}
