/*
 * Xiaomi MIX Flip 2 (bixi / O8, Qualcomm SM8750-AB)
 * Clean-room Windows 11 ARM64 WDM HID Minidriver for Inner Display Synaptics S3910
 *
 * Hardware verified from sm8750-xiaomi-bixi mainline DTS & SM8750 GCC/RPMh specs:
 *   - Bus        : QUPv3_1 SE2 (SPI2) @ 0x00A88000 (16 KiB)
 *   - SPI Pins   : TLMM GPIO 40..43 (func=1 qup1_se2, 6mA)
 *   - VDD 1.8V   : PM8550B LDO12 ("ldob12") via cmd-db @ 0x81C60000 + APPS RSC DRV2 @ 0x16520000
 *   - AVDD 3.3V  : TLMM GPIO 112 (Active High)
 *   - Reset      : TLMM GPIO 161 (Active Low, 15ms pulse + 100ms boot wait)
 *   - IRQ        : TLMM GPIO 162 (Level Low)
 *   - Protocol   : Synaptics TouchComm v1 over SPI Mode 0 (supports both 0x11 touch & 0xC0 raw frame)
 *   - HID Mode   : Absolute HID Mouse Pointer (Usage 0x01/0x02, 0..32767) for 100% WinPE click/drag UX
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#include "bixi_wdm_min.h"

/* =========================================================================
 * SM8750 / bixi Hardware Physical Addresses & Register Constants
 * ========================================================================= */
#define BIXI_CMD_DB_BASE            0x81C60000ULL
#define BIXI_CMD_DB_SIZE            0x00020000UL

#define BIXI_RSC_DRV2_BASE          0x16520000ULL
#define BIXI_RSC_DRV2_SIZE          0x00010000UL
#define BIXI_RSC_TCS_OFFSET         0x0D00U
#define BIXI_RSC_V3_TCS_STRIDE      672U
#define BIXI_RSC_V3_CMD_STRIDE      24U
#define BIXI_RSC_IRQ_STATUS         0x04U
#define BIXI_RSC_IRQ_CLEAR          0x08U
#define BIXI_RSC_WAIT_FOR_CMPL      0x20U
#define BIXI_RSC_CONTROL            0x24U
#define BIXI_RSC_STATUS             0x28U
#define BIXI_RSC_CMD_ENABLE         0x2CU
#define BIXI_RSC_CMD_MSGID          0x34U
#define BIXI_RSC_CMD_ADDR           0x38U
#define BIXI_RSC_CMD_DATA           0x3CU
#define BIXI_RSC_AMC_ENABLE         (1U << 16)
#define BIXI_RSC_AMC_TRIGGER        (1U << 24)
#define BIXI_RSC_MSGID_WRITE_RR     ((1U << 16) | (1U << 8) | 8U)

/* Precisely 3 non-overlapping 4 KiB GCC pages (avoids GPU0 @ 0x00171000) */
#define BIXI_GCC_P18_BASE           0x00118000ULL
#define BIXI_GCC_P23_BASE           0x00123000ULL
#define BIXI_GCC_P52_BASE           0x00152000ULL
#define BIXI_PAGE_SIZE              0x1000UL

#define GCC_OFF_S2_CBCR             0x27CU  /* 0x1827C */
#define GCC_OFF_S2_DIV              0x28CU  /* 0x1828C (RO div) */
#define GCC_OFF_QSPI_REF_CBCR       0x8BCU  /* 0x188BC */
#define GCC_OFF_QSPI_RCG_CMD        0x8C0U  /* 0x188C0 */
#define GCC_OFF_QSPI_RCG_CFG        0x8C4U  /* 0x188C4 */
#define GCC_OFF_QSPI_DFSR_CMD       0x8D4U  /* 0x188C0 + 0x14 */
#define GCC_OFF_QSPI_PERF0          0x8DCU  /* 0x188C0 + 0x1C */
#define GCC_OFF_QSPI_PERF1          0x8E0U  /* 0x188C0 + 0x20 */

#define GCC_OFF_M_AHB_CBCR          0x140U  /* 0x23140 */
#define GCC_OFF_S_AHB_CBCR          0x144U  /* 0x23144 */
#define GCC_OFF_CORE_CBCR           0x148U  /* 0x23148 */
#define GCC_OFF_CORE_2X_CBCR        0x15CU  /* 0x2315C */

#define GCC_OFF_VOTE1               0x008U  /* 0x52008 */
#define GCC_OFF_VOTE2               0x010U  /* 0x52010 */

#define BIXI_TLMM_BASE              0x0F100000ULL
#define BIXI_TLMM_SIZE              0x00102000UL
#define TLMM_GPIO_CFG(n)            ((uint32_t)(n) * 0x1000U + 0x0U)
#define TLMM_GPIO_IN_OUT(n)         ((uint32_t)(n) * 0x1000U + 0x4U)

#define BIXI_GPIO_SPI2_MISO         40U
#define BIXI_GPIO_SPI2_MOSI         41U
#define BIXI_GPIO_SPI2_SCLK         42U
#define BIXI_GPIO_SPI2_CS0          43U
#define BIXI_GPIO_TS_AVDD           112U
#define BIXI_GPIO_TS_RST            161U
#define BIXI_GPIO_TS_IRQ            162U

/* QUPv3_1 SE2 (SPI2) GENI registers */
#define BIXI_SPI2_BASE              0x00A88000ULL
#define BIXI_SPI2_SIZE              0x00004000UL

#define GENI_FORCE_DEFAULT_REG      0x020U
#define GENI_OUTPUT_CTRL            0x024U
#define SE_GENI_CGC_CTRL            0x028U
#define SE_GENI_STATUS              0x040U
#define GENI_SER_M_CLK_CFG          0x048U
#define GENI_CLK_CTRL_RO            0x060U
#define GENI_IF_DISABLE_RO          0x064U
#define GENI_FW_REVISION_RO         0x068U
#define SE_GENI_CLK_SEL             0x07CU
#define SE_GENI_IOS                 0x908U
#define SE_FIFO_IF_DISABLE          0x2008U

#define SE_SPI_CPHA                 0x224U
#define SE_SPI_LOOPBACK             0x22CU
#define SE_SPI_CPOL                 0x230U
#define SE_SPI_DEMUX_OUTPUT_INV     0x24CU
#define SE_SPI_DEMUX_SEL            0x250U
#define SE_GENI_BYTE_GRAN           0x254U
#define SE_GENI_DMA_MODE_EN         0x258U
#define SE_SPI_TRANS_CFG            0x25CU
#define SE_GENI_TX_PACKING_CFG0     0x260U
#define SE_GENI_TX_PACKING_CFG1     0x264U
#define SE_SPI_WORD_LEN             0x268U
#define SE_SPI_TX_TRANS_LEN         0x26CU
#define SE_SPI_RX_TRANS_LEN         0x270U
#define SE_SPI_PRE_POST_CMD_DLY     0x274U
#define SE_SPI_DELAY_COUNTERS       0x278U
#define SE_GENI_RX_PACKING_CFG0     0x284U
#define SE_GENI_RX_PACKING_CFG1     0x288U

#define SE_GENI_M_CMD0              0x600U
#define SE_GENI_M_CMD_CTRL_REG      0x604U
#define SE_GENI_M_IRQ_STATUS        0x610U
#define SE_GENI_M_IRQ_EN            0x614U
#define SE_GENI_M_IRQ_CLEAR         0x618U
#define SE_GENI_S_IRQ_CLEAR         0x648U
#define SE_GENI_TX_FIFOn            0x700U
#define SE_GENI_RX_FIFOn            0x780U
#define SE_GENI_TX_FIFO_STATUS      0x800U
#define SE_GENI_RX_FIFO_STATUS      0x804U
#define SE_GENI_TX_WATERMARK_REG    0x80CU
#define SE_GENI_RX_WATERMARK_REG    0x810U
#define SE_GENI_RX_RFR_WATERMARK    0x814U

#define SE_DMA_TX_IRQ_CLR           0xC44U
#define SE_DMA_RX_IRQ_CLR           0xD44U
#define SE_GSI_EVENT_EN             0xE18U
#define SE_IRQ_EN                   0xE1CU
#define SE_HW_PARAM_0               0xE24U
#define SE_DMA_GENERAL_CFG          0xE30U

#define M_GENI_CMD_ACTIVE           (1U << 0)
#define M_GENI_CMD_ABORT            (1U << 1)
#define M_CMD_DONE_EN               (1U << 0)
#define SPI_OP_TX_RX                7U
#define GENI_PACK_8X4_CFG0          0x0007F8FEU
#define GENI_PACK_8X4_CFG1          0x000FFEFEU

/* Synaptics TouchComm v1 protocol constants */
#define SYNA_MARKER                 0xA5U
#define SYNA_PADDING                0x5AU
#define SYNA_SPI_FILL               0xFFU
#define SYNA_HEADER_SIZE            4U
#define SYNA_MIN_READ_LEN           9U
#define SYNA_MAX_BUF                8192U

#define SYNA_CMD_CONTINUE_WRITE     0x01U
#define SYNA_CMD_RESET              0x04U
#define SYNA_CMD_RUN_APP_FW         0x14U
#define SYNA_CMD_GET_APP_INFO       0x20U
#define SYNA_CMD_SET_DYNAMIC_CFG    0x24U
#define SYNA_CMD_GET_TOUCH_CFG      0x25U
#define SYNA_CMD_SET_TOUCH_CFG      0x26U

#define SYNA_DC_GESTURE             0x09U
#define SYNA_DC_TOUCH_HOLD          0xD4U

#define SYNA_STATUS_IDLE            0x00U
#define SYNA_STATUS_OK              0x01U
#define SYNA_STATUS_BUSY            0x02U
#define SYNA_STATUS_CONTINUED_READ  0x03U
#define SYNA_STATUS_ERROR           0x0FU
#define SYNA_STATUS_INVALID         0xFFU

#define SYNA_REPORT_IDENTIFY        0x10U
#define SYNA_REPORT_TOUCH           0x11U
#define SYNA_REPORT_FRAME           0xC0U

#define SYNA_FRAME_HDR_SIZE         64U
#define SYNA_FRAME_COLS_OFF         48U
#define SYNA_FRAME_ROWS_OFF         49U
#define SYNA_FRAME_TOUCH_LEVEL      250
#define SYNA_FRAME_NOISE_LEVEL      35
#define SYNA_FRAME_REACH            2

#define SYNA_OBJ_FINGER             1U
#define SYNA_OBJ_GLOVED_FINGER      2U
#define SYNA_MAX_OBJECTS            10U

/* Verified bixi S3910VA0A0-15.20 geometry: 1224*16-1 x 2912*16-1 */
#define BIXI_S3910_DEFAULT_MAX_X    19583U
#define BIXI_S3910_DEFAULT_MAX_Y    46591U

/* ARM64 Generic Timer (19.2 MHz on SM8750 -> 1920 ticks = 100 us Scan Time unit) */
#define BIXI_TIMER_TICKS_PER_100US  1920ULL
#define BIXI_POOL_TAG               0x49584942UL /* 'BIXI' */

#define BIXI_HID_REPORT_ID_TOUCH    0x01U
#define BIXI_HID_REPORT_ID_MAXCNT   0x02U
#define BIXI_HID_REPORT_ID_THQA     0x03U

/*
 * Native Windows 11 10-Point Precision Multi-Touch Digitizer HID Descriptor
 *   - Physical dimensions verified from bixi_live.dts (xiaomi,bixi-prim-42-02-0a):
 *       Width  = 0x2A3 = 675  (67.5 mm, Unit=cm, Exp=-2)
 *       Height = 0x646 = 1606 (160.6 mm, Unit=cm, Exp=-2)
 *   - Report ID 1 (Input, 64 bytes): 10 parallel finger slots + Scan Time (100us) + Contact Count
 *   - Report ID 2 (Feature, 2 bytes): Contact Count Maximum = 10
 *   - Report ID 3 (Feature, 257 bytes): THQA Windows Touch Certification Blob (256B)
 */
#define BIXI_MT_FINGER_DESC                                               \
    0x05, 0x0D,              /* Usage Page (Digitizers) */                \
    0x09, 0x22,              /* Usage (Finger) */                         \
    0xA1, 0x02,              /* Collection (Logical) */                   \
    0x09, 0x42,              /*   Usage (Tip Switch) */                   \
    0x09, 0x47,              /*   Usage (Confidence) */                   \
    0x15, 0x00,              /*   Logical Minimum (0) */                  \
    0x25, 0x01,              /*   Logical Maximum (1) */                  \
    0x75, 0x01,              /*   Report Size (1) */                      \
    0x95, 0x02,              /*   Report Count (2) */                     \
    0x81, 0x02,              /*   Input (Data, Var, Abs) */               \
    0x75, 0x06,              /*   Report Size (6) - Padding */            \
    0x95, 0x01,              /*   Report Count (1) */                     \
    0x81, 0x03,              /*   Input (Const) */                        \
    0x09, 0x51,              /*   Usage (Contact Identifier) */           \
    0x75, 0x08,              /*   Report Size (8) */                      \
    0x95, 0x01,              /*   Report Count (1) */                     \
    0x26, 0xFF, 0x00,        /*   Logical Maximum (255) */                \
    0x81, 0x02,              /*   Input (Data, Var, Abs) */               \
    0x05, 0x01,              /*   Usage Page (Generic Desktop) */         \
    0x15, 0x00,              /*   Logical Minimum (0) */                  \
    0x26, 0xFF, 0x7F,        /*   Logical Maximum (32767) */              \
    0x75, 0x10,              /*   Report Size (16) */                     \
    0x95, 0x01,              /*   Report Count (1) */                     \
    0x55, 0x0E,              /*   Unit Exponent (-2 => 0.01 cm = 0.1 mm) */ \
    0x65, 0x11,              /*   Unit (Centimeter, SI Linear) */         \
    0x35, 0x00,              /*   Physical Minimum (0) */                 \
    0x46, 0xA3, 0x02,        /*   Physical Maximum (675 => 67.5 mm) */    \
    0x09, 0x30,              /*   Usage (X) */                            \
    0x81, 0x02,              /*   Input (Data, Var, Abs) */               \
    0x46, 0x46, 0x06,        /*   Physical Maximum (1606 => 160.6 mm) */  \
    0x09, 0x31,              /*   Usage (Y) */                            \
    0x81, 0x02,              /*   Input (Data, Var, Abs) */               \
    0x55, 0x00,              /*   Unit Exponent (0) */                    \
    0x65, 0x00,              /*   Unit (None) */                          \
    0x45, 0x00,              /*   Physical Maximum (0) */                 \
    0xC0                     /* End Collection (Logical) */

static const UCHAR g_HidReportDescriptor[] = {
    0x05, 0x0D,              /* Usage Page (Digitizers) */
    0x09, 0x04,              /* Usage (Touch Screen) */
    0xA1, 0x01,              /* Collection (Application) */
    0x85, BIXI_HID_REPORT_ID_TOUCH, /* Report ID (1) */
    BIXI_MT_FINGER_DESC,     /* Contact 0 */
    BIXI_MT_FINGER_DESC,     /* Contact 1 */
    BIXI_MT_FINGER_DESC,     /* Contact 2 */
    BIXI_MT_FINGER_DESC,     /* Contact 3 */
    BIXI_MT_FINGER_DESC,     /* Contact 4 */
    BIXI_MT_FINGER_DESC,     /* Contact 5 */
    BIXI_MT_FINGER_DESC,     /* Contact 6 */
    BIXI_MT_FINGER_DESC,     /* Contact 7 */
    BIXI_MT_FINGER_DESC,     /* Contact 8 */
    BIXI_MT_FINGER_DESC,     /* Contact 9 */
    0x05, 0x0D,              /* Usage Page (Digitizers) */
    0x55, 0x0C,              /* Unit Exponent (-4 => 100 us) */
    0x66, 0x01, 0x10,        /* Unit (Seconds, SI Linear) */
    0x35, 0x00,              /* Physical Minimum (0) */
    0x47, 0xFF, 0xFF, 0x00, 0x00, /* Physical Maximum (65535) */
    0x15, 0x00,              /* Logical Minimum (0) */
    0x27, 0xFF, 0xFF, 0x00, 0x00, /* Logical Maximum (65535) */
    0x75, 0x10,              /* Report Size (16) */
    0x95, 0x01,              /* Report Count (1) */
    0x09, 0x56,              /* Usage (Scan Time) */
    0x81, 0x02,              /* Input (Data, Var, Abs) */
    0x55, 0x00,              /* Unit Exponent (0) */
    0x65, 0x00,              /* Unit (None) */
    0x45, 0x00,              /* Physical Maximum (0) */
    0x09, 0x54,              /* Usage (Contact Count) */
    0x15, 0x00,              /* Logical Minimum (0) */
    0x25, SYNA_MAX_OBJECTS,  /* Logical Maximum (10) */
    0x75, 0x08,              /* Report Size (8) */
    0x95, 0x01,              /* Report Count (1) */
    0x81, 0x02,              /* Input (Data, Var, Abs) */
    0x85, BIXI_HID_REPORT_ID_MAXCNT, /* Report ID (2) */
    0x09, 0x55,              /* Usage (Contact Count Maximum) */
    0x15, 0x00,              /* Logical Minimum (0) */
    0x25, SYNA_MAX_OBJECTS,  /* Logical Maximum (10) */
    0x75, 0x08,              /* Report Size (8) */
    0x95, 0x01,              /* Report Count (1) */
    0xB1, 0x02,              /* Feature (Data, Var, Abs) */
    0x85, BIXI_HID_REPORT_ID_THQA, /* Report ID (3) */
    0x06, 0x00, 0xFF,        /* Usage Page (Vendor Defined 0xFF00) */
    0x09, 0xC5,              /* Usage (Vendor Usage 0xC5 - THQA Cert Blob) */
    0x15, 0x00,              /* Logical Minimum (0) */
    0x26, 0xFF, 0x00,        /* Logical Maximum (255) */
    0x75, 0x08,              /* Report Size (8) */
    0x96, 0x00, 0x01,        /* Report Count (256) */
    0xB1, 0x02,              /* Feature (Data, Var, Abs) */
    0xC0                     /* End Collection (Application) */
};

/* Official Microsoft Learn default Windows Touchscreen THQA certification blob (256B) */
static const UCHAR g_HidThqaBlob[256] = {
    0xfc, 0x28, 0xfe, 0x84, 0x40, 0xcb, 0x9a, 0x87, 0x0d, 0xbe, 0x57, 0x3c, 0xb6, 0x70, 0x09, 0x88,
    0x07, 0x97, 0x2d, 0x2b, 0xe3, 0x38, 0x34, 0xb6, 0x6c, 0xed, 0xb0, 0xf7, 0xe5, 0x9c, 0xf6, 0xc2,
    0x2e, 0x84, 0x1b, 0xe8, 0xb4, 0x51, 0x78, 0x43, 0x1f, 0x28, 0x4b, 0x7c, 0x2d, 0x53, 0xaf, 0xfc,
    0x47, 0x70, 0x1b, 0x59, 0x6f, 0x74, 0x43, 0xc4, 0xf3, 0x47, 0x18, 0x53, 0x1a, 0xa2, 0xa1, 0x71,
    0xc7, 0x95, 0x0e, 0x31, 0x55, 0x21, 0xd3, 0xb5, 0x1e, 0xe9, 0x0c, 0xba, 0xec, 0xb8, 0x89, 0x19,
    0x3e, 0xb3, 0xaf, 0x75, 0x81, 0x9d, 0x53, 0xb9, 0x41, 0x57, 0xf4, 0x6d, 0x39, 0x25, 0x29, 0x7c,
    0x87, 0xd9, 0xb4, 0x98, 0x45, 0x7d, 0xa7, 0x26, 0x9c, 0x65, 0x3b, 0x85, 0x68, 0x89, 0xd7, 0x3b,
    0xbd, 0xff, 0x14, 0x67, 0xf2, 0x2b, 0xf0, 0x2a, 0x41, 0x54, 0xf0, 0xfd, 0x2c, 0x66, 0x7c, 0xf8,
    0xc0, 0x8f, 0x33, 0x13, 0x03, 0xf1, 0xd3, 0xc1, 0x0b, 0x89, 0xd9, 0x1b, 0x62, 0xcd, 0x51, 0xb7,
    0x80, 0xb8, 0xaf, 0x3a, 0x10, 0xc1, 0x8a, 0x5b, 0xe8, 0x8a, 0x56, 0xf0, 0x8c, 0xaa, 0xfa, 0x35,
    0xe9, 0x42, 0xc4, 0xd8, 0x55, 0xc3, 0x38, 0xcc, 0x2b, 0x53, 0x5c, 0x69, 0x52, 0xd5, 0xc8, 0x73,
    0x02, 0x38, 0x7c, 0x73, 0xb6, 0x41, 0xe7, 0xff, 0x05, 0xd8, 0x2b, 0x79, 0x9a, 0xe2, 0x34, 0x60,
    0x8f, 0xa3, 0x32, 0x1f, 0x09, 0x78, 0x62, 0xbc, 0x80, 0xe3, 0x0f, 0xbd, 0x65, 0x20, 0x08, 0x13,
    0xc1, 0xe2, 0xee, 0x53, 0x2d, 0x86, 0x7e, 0xa7, 0x5a, 0xc5, 0xd3, 0x7d, 0x98, 0xbe, 0x31, 0x48,
    0x1f, 0xfb, 0xda, 0xaf, 0xa2, 0xa8, 0x6a, 0x89, 0xd6, 0xbf, 0xf2, 0xd3, 0x32, 0x2a, 0x9a, 0xe4,
    0xcf, 0x17, 0xb7, 0xb8, 0xf4, 0xe1, 0x33, 0x08, 0x24, 0x8b, 0xc4, 0x43, 0xa5, 0xe5, 0x24, 0xc2
};

#pragma pack(push, 1)
typedef struct _BIXI_HID_CONTACT {
    UCHAR  Flags;      /* bit0=TipSwitch, bit1=Confidence */
    UCHAR  ContactId;  /* 0..9 stable hardware slot */
    USHORT X;          /* 0..32767 */
    USHORT Y;          /* 0..32767 */
} BIXI_HID_CONTACT;

typedef struct _BIXI_HID_TOUCH_REPORT {
    UCHAR            ReportId;                    /* 0x01 */
    BIXI_HID_CONTACT Contacts[SYNA_MAX_OBJECTS];  /* 10 * 6 = 60 B */
    USHORT           ScanTime;                    /* 100 us units */
    UCHAR            ContactCount;                /* 0..10 */
} BIXI_HID_TOUCH_REPORT;
#pragma pack(pop)

_Static_assert(sizeof(BIXI_HID_CONTACT) == 6, "HID contact must be 6 bytes");
_Static_assert(sizeof(BIXI_HID_TOUCH_REPORT) == 64, "HID touch report must be 64 bytes");

#define REPORT_QUEUE_CAP 32U

typedef struct _SYNA_FINGER {
    BOOLEAN Active;
    UCHAR   Id;
    ULONG   X;
    ULONG   Y;
} SYNA_FINGER;

typedef struct _BIXI_MT_SLOT {
    BOOLEAN Active;
    USHORT  X;
    USHORT  Y;
} BIXI_MT_SLOT;

typedef struct _BIXI_TOUCH_CTX {
    PDEVICE_OBJECT Fdo;
    PDEVICE_OBJECT NextDevice;

    /* Pending HID READ_REPORT IRP queue (Cancel-Safe) */
    IO_CSQ     ReadCsq;
    LIST_ENTRY ReadIrpList;
    KSPIN_LOCK QueueLock;

    /* Ring buffer of ready HID touch reports when no IRP was pending */
    BIXI_HID_TOUCH_REPORT ReportQueue[REPORT_QUEUE_CAP];
    ULONG ReportHead;
    ULONG ReportTail;

    /* Hardware MMIO mappings */
    volatile uint8_t *TlmmBase;
    volatile uint8_t *SpiBase;
    ULONG             TxFifoDepth;
    BOOLEAN           HwReady;

    /* Synaptics S3910 state */
    ULONG  MaxX;
    ULONG  MaxY;
    ULONG  MaxObjects;
    ULONG  WrChunkSize;
    ULONG  MaxTouchCfgSize;
    ULONG  ReadLen;
    UCHAR  TouchCfg[256];
    ULONG  TouchCfgLen;
    UCHAR *InBuf;
    UCHAR *TmpBuf;
    UCHAR *OutBuf;

    /* Native 10-point Multi-Touch contact lifecycle tracking */
    BIXI_MT_SLOT PrevSlots[SYNA_MAX_OBJECTS];
    ULONG        ActiveFingers;
    ULONG        TouchLogCount;
    volatile ULONG GotRepDescCount;
    volatile ULONG GotFeatMaxCount;
    volatile ULONG GotFeatThqaCount;
    volatile ULONG ReadIrpCount;
    volatile ULONG DeliveredCount;
    BOOLEAN      LoggedHidSummary;

    /* Worker thread control */
    volatile LONG StopRequested;
    PVOID         ThreadObj;
} BIXI_TOUCH_CTX;

/* =========================================================================
 * Helper Utilities (freestanding, zero CRT)
 * ========================================================================= */
static void BixiMemZero(void *dst, size_t n) {
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0; i < n; i++) p[i] = 0;
}

static void BixiMemCopy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; i++) d[i] = s[i];
}

static void BixiSleepMs(ULONG ms) {
    LARGE_INTEGER interval;
    interval.QuadPart = -(LONGLONG)ms * 10000LL;
    KeDelayExecutionThread(KernelMode, FALSE, &interval);
}

static void BixiLog(const char *fmt, ...) {
    char buf[384];
    va_list ap;
    va_start(ap, fmt);
    int n = _vsnprintf(buf, sizeof(buf) - 3, fmt, ap);
    va_end(ap);
    if (n < 0) n = (int)(sizeof(buf) - 3);
    if (n > (int)(sizeof(buf) - 3)) n = (int)(sizeof(buf) - 3);
    buf[n++] = '\r';
    buf[n++] = '\n';
    buf[n] = '\0';

    DbgPrint("[BixiTouch] %s", buf);

    /* Append to C:\Windows\Temp\bixi_touch.log (fallback to WinPE X:\bixi_touch.log) */
    static const WCHAR logPaths[2][48] = {
        {'\\','?','?','\\','C',':','\\','W','i','n','d','o','w','s','\\','T','e','m','p','\\','b','i','x','i','_','t','o','u','c','h','.','l','o','g', 0},
        {'\\','?','?','\\','X',':','\\','b','i','x','i','_','t','o','u','c','h','.','l','o','g', 0}
    };
    for (int i = 0; i < 2; i++) {
        UNICODE_STRING us;
        OBJECT_ATTRIBUTES oa;
        IO_STATUS_BLOCK iosb;
        HANDLE hFile = NULL;
        RtlInitUnicodeString(&us, logPaths[i]);
        InitializeObjectAttributes(&oa, &us, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
        NTSTATUS st = ZwCreateFile(
            &hFile,
            FILE_APPEND_DATA | SYNCHRONIZE,
            &oa,
            &iosb,
            NULL,
            FILE_ATTRIBUTE_NORMAL,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            FILE_OPEN_IF,
            FILE_SYNCHRONOUS_IO_NONALERT,
            NULL,
            0);
        if (NT_SUCCESS(st) && hFile) {
            ZwWriteFile(hFile, NULL, NULL, NULL, &iosb, buf, (ULONG)n, NULL, NULL);
            ZwClose(hFile);
            break;
        }
    }
}

/* =========================================================================
 * Cancel-Safe IRP Queue (CSQ) for IOCTL_HID_READ_REPORT
 * ========================================================================= */
static BIXI_TOUCH_CTX *CsqToCtx(PIO_CSQ Csq) {
    return (BIXI_TOUCH_CTX *)((uint8_t *)Csq - offsetof(BIXI_TOUCH_CTX, ReadCsq));
}

static VOID CsqInsertIrp(PIO_CSQ Csq, PIRP Irp) {
    BIXI_TOUCH_CTX *ctx = CsqToCtx(Csq);
    InsertTailList(&ctx->ReadIrpList, &Irp->Tail.Overlay.ListEntry);
}

static VOID CsqRemoveIrp(PIO_CSQ Csq, PIRP Irp) {
    UNREFERENCED_PARAMETER(Csq);
    RemoveEntryList(&Irp->Tail.Overlay.ListEntry);
}

static PIRP CsqPeekNextIrp(PIO_CSQ Csq, PIRP Irp, PVOID PeekContext) {
    BIXI_TOUCH_CTX *ctx = CsqToCtx(Csq);
    UNREFERENCED_PARAMETER(PeekContext);
    PLIST_ENTRY head = &ctx->ReadIrpList;
    PLIST_ENTRY next = (Irp == NULL) ? head->Flink : Irp->Tail.Overlay.ListEntry.Flink;
    if (next == head) return NULL;
    return (PIRP)((uint8_t *)next - offsetof(IRP, Tail.Overlay.ListEntry));
}

static VOID CsqAcquireLock(PIO_CSQ Csq, PKIRQL Irql) {
    BIXI_TOUCH_CTX *ctx = CsqToCtx(Csq);
    *Irql = KeAcquireSpinLockRaiseToDpc(&ctx->QueueLock);
}

static VOID CsqReleaseLock(PIO_CSQ Csq, KIRQL Irql) {
    BIXI_TOUCH_CTX *ctx = CsqToCtx(Csq);
    KeReleaseSpinLock(&ctx->QueueLock, Irql);
}

static VOID CsqCompleteCanceledIrp(PIO_CSQ Csq, PIRP Irp) {
    UNREFERENCED_PARAMETER(Csq);
    Irp->IoStatus.Status = STATUS_CANCELLED;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
}

static void BixiCompleteReadIrp(BIXI_TOUCH_CTX *ctx, PIRP irp, const BIXI_HID_TOUCH_REPORT *rep) {
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    ULONG outLen = sp->Parameters.DeviceIoControl.OutputBufferLength;
    if (irp->UserBuffer && outLen >= sizeof(*rep)) {
        BixiMemCopy(irp->UserBuffer, rep, sizeof(*rep));
        irp->IoStatus.Status = STATUS_SUCCESS;
        irp->IoStatus.Information = sizeof(*rep);
        ctx->DeliveredCount++;
    } else {
        irp->IoStatus.Status = STATUS_BUFFER_TOO_SMALL;
        irp->IoStatus.Information = 0;
    }
    IoCompleteRequest(irp, IO_NO_INCREMENT);
}

static void BixiDrainQueuedReports(BIXI_TOUCH_CTX *ctx) {
    for (;;) {
        BIXI_HID_TOUCH_REPORT rep;
        BOOLEAN haveRep = FALSE;

        /* Fast-path check before touching CSQ to avoid pop/reinsert churn while idle */
        KIRQL irql = KeAcquireSpinLockRaiseToDpc(&ctx->QueueLock);
        if (ctx->ReportHead != ctx->ReportTail) {
            haveRep = TRUE;
        }
        KeReleaseSpinLock(&ctx->QueueLock, irql);
        if (!haveRep) {
            return;
        }

        PIRP irp = IoCsqRemoveNextIrp(&ctx->ReadCsq, NULL);
        if (irp == NULL) {
            return;
        }

        haveRep = FALSE;
        irql = KeAcquireSpinLockRaiseToDpc(&ctx->QueueLock);
        if (ctx->ReportHead != ctx->ReportTail) {
            rep = ctx->ReportQueue[ctx->ReportHead];
            ctx->ReportHead = (ctx->ReportHead + 1U) % REPORT_QUEUE_CAP;
            haveRep = TRUE;
        }
        KeReleaseSpinLock(&ctx->QueueLock, irql);
        if (!haveRep) {
            IoCsqInsertIrp(&ctx->ReadCsq, irp, NULL);
            return;
        }
        BixiCompleteReadIrp(ctx, irp, &rep);
    }
}

static void BixiSubmitTouchReport(BIXI_TOUCH_CTX *ctx, const BIXI_HID_TOUCH_REPORT *rep) {
    PIRP irp = IoCsqRemoveNextIrp(&ctx->ReadCsq, NULL);
    if (irp != NULL) {
        BixiCompleteReadIrp(ctx, irp, rep);
        return;
    }

    /* No IRP currently pending -> keep latest reports in ring buffer */
    KIRQL irql = KeAcquireSpinLockRaiseToDpc(&ctx->QueueLock);
    ULONG nextTail = (ctx->ReportTail + 1U) % REPORT_QUEUE_CAP;
    if (nextTail == ctx->ReportHead) {
        ctx->ReportHead = (ctx->ReportHead + 1U) % REPORT_QUEUE_CAP;
    }
    ctx->ReportQueue[ctx->ReportTail] = *rep;
    ctx->ReportTail = nextTail;
    KeReleaseSpinLock(&ctx->QueueLock, irql);
}

/* =========================================================================
 * Step A: RPMh cmd-db Lookup & APPS RSC DRV2 Active Vote for ldob12 (1.8V)
 * ========================================================================= */
#pragma pack(push, 1)
typedef struct _CMD_DB_ENTRY {
    uint8_t  Id[8];
    uint32_t Priority[2];
    uint32_t Addr;
    uint16_t Len;
    uint16_t Offset;
} CMD_DB_ENTRY;

typedef struct _CMD_DB_RSC_HDR {
    uint16_t SlvId;
    uint16_t HeaderOffset;
    uint16_t DataOffset;
    uint16_t Cnt;
    uint16_t Version;
    uint16_t Reserved[3];
} CMD_DB_RSC_HDR;

typedef struct _CMD_DB_HEADER {
    uint32_t       Version;
    uint8_t        Magic[4];
    CMD_DB_RSC_HDR Header[8];
    uint32_t       Checksum;
    uint32_t       Reserved;
} CMD_DB_HEADER;
#pragma pack(pop)

_Static_assert(sizeof(CMD_DB_HEADER) == 144, "CMD_DB_HEADER size");
_Static_assert(sizeof(CMD_DB_ENTRY) == 24, "CMD_DB_ENTRY size");

static uint32_t BixiCmdDbLookup(const char *name) {
    PHYSICAL_ADDRESS pa;
    pa.QuadPart = (LONGLONG)BIXI_CMD_DB_BASE;
    volatile uint8_t *base = (volatile uint8_t *)MmMapIoSpace(pa, BIXI_CMD_DB_SIZE, MmCached);
    if (!base) {
        BixiLog("cmd-db: MmMapIoSpace(0x81C60000) failed");
        return 0;
    }

    CMD_DB_HEADER hdr;
    BixiMemCopy(&hdr, (const void *)base, sizeof(hdr));
    if (hdr.Magic[0] != 0xDB || hdr.Magic[1] != 0x30 || hdr.Magic[2] != 0x03 || hdr.Magic[3] != 0x0C) {
        BixiLog("cmd-db: bad magic %02x %02x %02x %02x",
                hdr.Magic[0], hdr.Magic[1], hdr.Magic[2], hdr.Magic[3]);
        MmUnmapIoSpace((PVOID)base, BIXI_CMD_DB_SIZE);
        return 0;
    }

    uint8_t query[8] = {0};
    for (int i = 0; i < 8 && name[i]; i++) query[i] = (uint8_t)name[i];

    uint32_t foundAddr = 0;
    for (int i = 0; i < 8 && !foundAddr; i++) {
        if (!hdr.Header[i].SlvId) break;
        uint32_t off = (uint32_t)sizeof(CMD_DB_HEADER) + hdr.Header[i].HeaderOffset;
        uint32_t cnt = hdr.Header[i].Cnt;
        if (off + cnt * sizeof(CMD_DB_ENTRY) > BIXI_CMD_DB_SIZE) continue;
        for (uint32_t j = 0; j < cnt; j++) {
            CMD_DB_ENTRY ent;
            BixiMemCopy(&ent, (const void *)(base + off + j * sizeof(CMD_DB_ENTRY)), sizeof(ent));
            BOOLEAN eq = TRUE;
            for (int k = 0; k < 8; k++) {
                if (ent.Id[k] != query[k]) { eq = FALSE; break; }
            }
            if (eq) {
                foundAddr = ent.Addr;
                break;
            }
        }
    }

    MmUnmapIoSpace((PVOID)base, BIXI_CMD_DB_SIZE);
    BixiLog("cmd-db: lookup('%s') -> 0x%08x", name, foundAddr);
    return foundAddr;
}

static BOOLEAN BixiRpmhSendActive(volatile uint8_t *tcsBase, const uint32_t *addrs,
                                  const uint32_t *datas, uint32_t count, int *usedTcs)
{
    int chosen = -1;
    for (int t = 0; t < 3; t++) {
        uint32_t st = BixiMmioRead32(tcsBase, (uint32_t)t * BIXI_RSC_V3_TCS_STRIDE + BIXI_RSC_STATUS);
        if (st & 1U) {
            chosen = t;
            break;
        }
    }
    if (chosen < 0) return FALSE;
    if (usedTcs) *usedTcs = chosen;

    uint32_t tOff = (uint32_t)chosen * BIXI_RSC_V3_TCS_STRIDE;
    uint32_t mask = (1U << count) - 1U;

    BixiMmioWrite32Barrier(tcsBase, tOff + BIXI_RSC_CONTROL, 0U);
    BixiMmioWrite32Barrier(tcsBase, tOff + BIXI_RSC_CMD_ENABLE, 0U);
    BixiMmioWrite32Barrier(tcsBase, BIXI_RSC_IRQ_CLEAR, (1U << chosen));

    for (uint32_t c = 0; c < count; c++) {
        uint32_t cOff = tOff + c * BIXI_RSC_V3_CMD_STRIDE;
        BixiMmioWrite32(tcsBase, cOff + BIXI_RSC_CMD_MSGID, BIXI_RSC_MSGID_WRITE_RR);
        BixiMmioWrite32(tcsBase, cOff + BIXI_RSC_CMD_ADDR, addrs[c]);
        BixiMmioWrite32(tcsBase, cOff + BIXI_RSC_CMD_DATA, datas[c]);
    }
    BixiMmioWrite32Barrier(tcsBase, tOff + BIXI_RSC_WAIT_FOR_CMPL, mask);
    BixiMmioWrite32Barrier(tcsBase, tOff + BIXI_RSC_CMD_ENABLE, mask);

    BixiMmioWrite32Barrier(tcsBase, tOff + BIXI_RSC_CONTROL, BIXI_RSC_AMC_ENABLE);
    for (int i = 0; i < 1000; i++) {
        if (BixiMmioRead32(tcsBase, tOff + BIXI_RSC_CONTROL) == BIXI_RSC_AMC_ENABLE) break;
        KeStallExecutionProcessor(1);
    }
    BixiMmioWrite32Barrier(tcsBase, tOff + BIXI_RSC_CONTROL, BIXI_RSC_AMC_ENABLE | BIXI_RSC_AMC_TRIGGER);

    BOOLEAN done = FALSE;
    for (int i = 0; i < 20000; i++) {
        uint32_t st = BixiMmioRead32(tcsBase, tOff + BIXI_RSC_STATUS);
        uint32_t irq = BixiMmioRead32(tcsBase, BIXI_RSC_IRQ_STATUS);
        if ((st & 1U) && (irq & (1U << chosen))) {
            done = TRUE;
            break;
        }
        KeStallExecutionProcessor(1);
    }

    BixiMmioWrite32Barrier(tcsBase, tOff + BIXI_RSC_CONTROL, 0U);
    BixiMmioWrite32Barrier(tcsBase, tOff + BIXI_RSC_CMD_ENABLE, 0U);
    BixiMmioWrite32Barrier(tcsBase, BIXI_RSC_IRQ_CLEAR, (1U << chosen));
    return done;
}

static void BixiEnableLdob12ViaRpmh(void) {
    uint32_t vrmAddr = BixiCmdDbLookup("ldob12");
    uint32_t qup1Addr = BixiCmdDbLookup("QUP1");
    if (!vrmAddr && !qup1Addr) {
        BixiLog("rpmh: cmd-db entries missing");
        return;
    }

    PHYSICAL_ADDRESS pa;
    pa.QuadPart = (LONGLONG)BIXI_RSC_DRV2_BASE;
    volatile uint8_t *rsc = (volatile uint8_t *)MmMapIoSpace(pa, BIXI_RSC_DRV2_SIZE, MmNonCached);
    if (!rsc) {
        BixiLog("rpmh: MmMapIoSpace(0x16520000) failed");
        return;
    }

    uint32_t rscId = BixiMmioRead32(rsc, 0x0);
    volatile uint8_t *tcsBase = rsc + BIXI_RSC_TCS_OFFSET;
    BixiLog("rpmh: APPS RSC DRV2 id=0x%08x (v%u.%u)",
            rscId, (rscId >> 16) & 0xFFU, (rscId >> 8) & 0xFFU);

    if (vrmAddr) {
        const uint32_t addrs[3] = { vrmAddr + 0x0U, vrmAddr + 0x4U, vrmAddr + 0x8U };
        const uint32_t datas[3] = { 1800U, 1U, 7U }; /* 1800 mV, Enable=1, PMIC5 HPM=7 */
        int tcs = -1;
        BOOLEAN ok = BixiRpmhSendActive(tcsBase, addrs, datas, 3U, &tcs);
        BixiLog("rpmh: ldob12 (1800mV/EN/HPM) on TCS%d -> %s", tcs, ok ? "OK" : "TIMEOUT");
    }

    if (qup1Addr) {
        /* BCM_TCS_CMD(commit=1, valid=1, vote_x=100, vote_y=100) -> brings up qup1_core clock */
        const uint32_t bcmVote = (1U << 30) | (1U << 29) | (100U << 14) | 100U;
        int tcs = -1;
        BOOLEAN ok = BixiRpmhSendActive(tcsBase, &qup1Addr, &bcmVote, 1U, &tcs);
        BixiLog("rpmh: QUP1 BCM (0x%08x=0x%08x) on TCS%d -> %s",
                qup1Addr, bcmVote, tcs, ok ? "OK" : "TIMEOUT");
    }

    MmUnmapIoSpace((PVOID)rsc, BIXI_RSC_DRV2_SIZE);
}

/* =========================================================================
 * Step B & C: GCC QUPv3_1 + SPI2 Clocks & TLMM GPIOs
 * ========================================================================= */
static BOOLEAN BixiEnableGccSpi2Clocks(void) {
    PHYSICAL_ADDRESS pa18, pa23, pa52;
    pa18.QuadPart = (LONGLONG)BIXI_GCC_P18_BASE;
    pa23.QuadPart = (LONGLONG)BIXI_GCC_P23_BASE;
    pa52.QuadPart = (LONGLONG)BIXI_GCC_P52_BASE;

    volatile uint8_t *p18 = (volatile uint8_t *)MmMapIoSpace(pa18, BIXI_PAGE_SIZE, MmNonCached);
    volatile uint8_t *p23 = (volatile uint8_t *)MmMapIoSpace(pa23, BIXI_PAGE_SIZE, MmNonCached);
    volatile uint8_t *p52 = (volatile uint8_t *)MmMapIoSpace(pa52, BIXI_PAGE_SIZE, MmNonCached);
    if (!p18 || !p23 || !p52) {
        BixiLog("gcc: MmMapIoSpace failed (%p %p %p)", p18, p23, p52);
        if (p18) MmUnmapIoSpace((PVOID)p18, BIXI_PAGE_SIZE);
        if (p23) MmUnmapIoSpace((PVOID)p23, BIXI_PAGE_SIZE);
        if (p52) MmUnmapIoSpace((PVOID)p52, BIXI_PAGE_SIZE);
        return FALSE;
    }

    uint32_t oldCmd = BixiMmioRead32(p18, GCC_OFF_QSPI_RCG_CMD);
    uint32_t oldCfg = BixiMmioRead32(p18, GCC_OFF_QSPI_RCG_CFG);
    uint32_t dfsr   = BixiMmioRead32(p18, GCC_OFF_QSPI_DFSR_CMD);
    uint32_t perf0  = BixiMmioRead32(p18, GCC_OFF_QSPI_PERF0);
    uint32_t perf1  = BixiMmioRead32(p18, GCC_OFF_QSPI_PERF1);
    uint32_t s2Div  = BixiMmioRead32(p18, GCC_OFF_S2_DIV);

    /* Vote on APPS clock branches */
    uint32_t v1 = BixiMmioRead32(p52, GCC_OFF_VOTE1);
    v1 |= (1U << 18) | (1U << 19) | (1U << 20) | (1U << 21) | (1U << 24);
    BixiMmioWrite32Barrier(p52, GCC_OFF_VOTE1, v1);

    uint32_t v2 = BixiMmioRead32(p52, GCC_OFF_VOTE2);
    v2 |= (1U << 29);
    BixiMmioWrite32Barrier(p52, GCC_OFF_VOTE2, v2);

    /* Clear HW_CTL auto-gating on wrap1 AHB branches */
    BixiMmioWrite32Barrier(p23, GCC_OFF_M_AHB_CBCR, BixiMmioRead32(p23, GCC_OFF_M_AHB_CBCR) & ~(1U << 1));
    BixiMmioWrite32Barrier(p23, GCC_OFF_S_AHB_CBCR, BixiMmioRead32(p23, GCC_OFF_S_AHB_CBCR) & ~(1U << 1));

    /*
     * Read-only DFS check (NEVER write SE_CMD_DFSR 0x188D4 - TZ/XPU protected!).
     * Only manually update RCG CFG/CMD if DFS is disabled (dfsr bit0 == 0).
     */
    KeStallExecutionProcessor(100);
    if ((dfsr & 1U) == 0U && (BixiMmioRead32(p18, GCC_OFF_QSPI_RCG_CMD) & (1U << 31))) {
        BixiMmioWrite32Barrier(p18, GCC_OFF_QSPI_RCG_CFG, 0U);
        BixiMmioWrite32Barrier(p18, GCC_OFF_QSPI_RCG_CMD, 1U);
        for (int i = 0; i < 2000; i++) {
            if ((BixiMmioRead32(p18, GCC_OFF_QSPI_RCG_CMD) & 1U) == 0U) break;
            KeStallExecutionProcessor(1);
        }
    }

    uint32_t mCbcr = 0, sCbcr = 0, cCbcr = 0, c2Cbcr = 0, s2Cbcr = 0, qrCbcr = 0;
    for (int i = 0; i < 5000; i++) {
        mCbcr  = BixiMmioRead32(p23, GCC_OFF_M_AHB_CBCR);
        sCbcr  = BixiMmioRead32(p23, GCC_OFF_S_AHB_CBCR);
        cCbcr  = BixiMmioRead32(p23, GCC_OFF_CORE_CBCR);
        c2Cbcr = BixiMmioRead32(p23, GCC_OFF_CORE_2X_CBCR);
        s2Cbcr = BixiMmioRead32(p18, GCC_OFF_S2_CBCR);
        qrCbcr = BixiMmioRead32(p18, GCC_OFF_QSPI_REF_CBCR);
        if (((mCbcr | sCbcr | cCbcr | c2Cbcr | s2Cbcr | qrCbcr) & (1U << 31)) == 0U) break;
        KeStallExecutionProcessor(2);
    }

    uint32_t newCmd = BixiMmioRead32(p18, GCC_OFF_QSPI_RCG_CMD);
    uint32_t newCfg = BixiMmioRead32(p18, GCC_OFF_QSPI_RCG_CFG);
    uint32_t perf2  = BixiMmioRead32(p18, GCC_OFF_QSPI_PERF1 + 4U);
    uint32_t perf3  = BixiMmioRead32(p18, GCC_OFF_QSPI_PERF1 + 8U);

    BixiLog("gcc: rcg old=(%08x/%08x) new=(%08x/%08x) dfsr=%08x div=%u",
            oldCmd, oldCfg, newCmd, newCfg, dfsr, s2Div & 0xFU);
    BixiLog("gcc: perf[0..3]=%08x %08x %08x %08x", perf0, perf1, perf2, perf3);
    BixiLog("gcc: cbcr[m=%08x s=%08x core=%08x 2x=%08x s2=%08x qref=%08x]",
            mCbcr, sCbcr, cCbcr, c2Cbcr, s2Cbcr, qrCbcr);

    MmUnmapIoSpace((PVOID)p18, BIXI_PAGE_SIZE);
    MmUnmapIoSpace((PVOID)p23, BIXI_PAGE_SIZE);
    MmUnmapIoSpace((PVOID)p52, BIXI_PAGE_SIZE);

    BOOLEAN clksOk = (((mCbcr | sCbcr | cCbcr | s2Cbcr) & (1U << 31)) == 0U);
    if (!clksOk) {
        BixiLog("gcc: WARNING core/s2 clocks still gated - skipping SPI2 MMIO!");
    }
    return clksOk;
}

static inline uint64_t BixiReadCntvct(void) {
    uint64_t val;
    __asm__ __volatile__("isb\n\tmrs %0, cntvct_el0" : "=r"(val) :: "memory");
    return val;
}

static inline void BixiWaitTicks(uint64_t ticks) {
    uint64_t start = BixiReadCntvct();
    while ((BixiReadCntvct() - start) < ticks) {
        __asm__ __volatile__("yield" ::: "memory");
    }
}

static void BixiConfigureTlmmGpioSpiAndReset(BIXI_TOUCH_CTX *ctx) {
    volatile uint8_t *t = ctx->TlmmBase;

    /* 1. AVDD 3.3V (GPIO 112) = Output HIGH, allow rail stabilization */
    BixiMmioWrite32Barrier(t, TLMM_GPIO_IN_OUT(BIXI_GPIO_TS_AVDD), 0x2U);
    BixiMmioWrite32Barrier(t, TLMM_GPIO_CFG(BIXI_GPIO_TS_AVDD), (1U << 9));
    BixiSleepMs(80);

    /*
     * 2. Configure SPI2 pins (verified from sm8750.dtsi qup_spi2_data_clk/cs) as pure GPIO (func=0)
     *    to bypass production TZ FIFO_IF_DISABLE=1 + apps_smmu SID 0xA3 without GPI DMA:
     *      GPIO 40 = MISO (Input, no-pull)
     *      GPIO 41 = MOSI (Output 6mA, idle HIGH)
     *      GPIO 42 = SCLK (Output 6mA, idle LOW for SPI Mode 0)
     *      GPIO 43 = CS0  (Output 6mA, active-low, idle HIGH)
     */
    const uint32_t outCfg6mA = (1U << 9) | (2U << 6); /* OE=1, drive=6mA, func=0, no-pull */
    BixiMmioWrite32Barrier(t, TLMM_GPIO_CFG(BIXI_GPIO_SPI2_MISO), 0x0U);
    BixiMmioWrite32Barrier(t, TLMM_GPIO_IN_OUT(BIXI_GPIO_SPI2_MOSI), 0x2U);
    BixiMmioWrite32Barrier(t, TLMM_GPIO_CFG(BIXI_GPIO_SPI2_MOSI), outCfg6mA);
    BixiMmioWrite32Barrier(t, TLMM_GPIO_IN_OUT(BIXI_GPIO_SPI2_SCLK), 0x0U);
    BixiMmioWrite32Barrier(t, TLMM_GPIO_CFG(BIXI_GPIO_SPI2_SCLK), outCfg6mA);
    BixiMmioWrite32Barrier(t, TLMM_GPIO_IN_OUT(BIXI_GPIO_SPI2_CS0),  0x2U);
    BixiMmioWrite32Barrier(t, TLMM_GPIO_CFG(BIXI_GPIO_SPI2_CS0),  outCfg6mA);

    /* 3. IRQ pin (GPIO 162): Input with pull-up (active low) */
    BixiMmioWrite32Barrier(t, TLMM_GPIO_CFG(BIXI_GPIO_TS_IRQ), 0x3U);

    /* 4. RST pin (GPIO 161, active low): LOW 15ms -> HIGH -> wait 120ms for S3910 boot */
    BixiMmioWrite32Barrier(t, TLMM_GPIO_IN_OUT(BIXI_GPIO_TS_RST), 0x0U);
    BixiMmioWrite32Barrier(t, TLMM_GPIO_CFG(BIXI_GPIO_TS_RST), (1U << 9));
    BixiSleepMs(15);
    BixiMmioWrite32Barrier(t, TLMM_GPIO_IN_OUT(BIXI_GPIO_TS_RST), 0x2U);
    BixiSleepMs(120);

    uint32_t irqLevel  = BixiMmioRead32(t, TLMM_GPIO_IN_OUT(BIXI_GPIO_TS_IRQ)) & 1U;
    uint32_t misoLevel = BixiMmioRead32(t, TLMM_GPIO_IN_OUT(BIXI_GPIO_SPI2_MISO)) & 1U;
    BixiLog("tlmm-gpio-spi: AVDD=H RST=pulsed GPIO40..43=func0 IRQ=%u MISO=%u", irqLevel, misoLevel);
}

static BOOLEAN BixiIrqAsserted(BIXI_TOUCH_CTX *ctx) {
    return (BixiMmioRead32(ctx->TlmmBase, TLMM_GPIO_IN_OUT(BIXI_GPIO_TS_IRQ)) & 1U) == 0U;
}

/* =========================================================================
 * Step D: Precision-Timed TLMM GPIO Bit-Bang SPI Mode 0 Engine (~960 kHz)
 * Uses ARM64 19.2 MHz cntvct_el0 (1 tick = 52.08 ns) for symmetrical 50% duty
 * cycle and generous MOSI setup/hold + MISO valid margins (zero bit-slip).
 * ========================================================================= */
static BOOLEAN BixiGeniSpiXfer(BIXI_TOUCH_CTX *ctx, const UCHAR *tx, UCHAR *rx, ULONG len) {
    if (len == 0 || len > SYNA_MAX_BUF) return FALSE;
    volatile uint32_t *misoReg = (volatile uint32_t *)(ctx->TlmmBase + TLMM_GPIO_IN_OUT(BIXI_GPIO_SPI2_MISO));
    volatile uint32_t *mosiReg = (volatile uint32_t *)(ctx->TlmmBase + TLMM_GPIO_IN_OUT(BIXI_GPIO_SPI2_MOSI));
    volatile uint32_t *sclkReg = (volatile uint32_t *)(ctx->TlmmBase + TLMM_GPIO_IN_OUT(BIXI_GPIO_SPI2_SCLK));
    volatile uint32_t *csReg   = (volatile uint32_t *)(ctx->TlmmBase + TLMM_GPIO_IN_OUT(BIXI_GPIO_SPI2_CS0));

    /* Assert CS0 (active low) with SCLK=LOW and wait ~3 us for S3910 SPI wakeup */
    *sclkReg = 0U;
    *mosiReg = 2U;
    __asm__ __volatile__("dsb sy" ::: "memory");
    *csReg   = 0U;
    __asm__ __volatile__("dsb sy" ::: "memory");
    BixiWaitTicks(58ULL); /* ~3.0 us */

    for (ULONG i = 0; i < len; i++) {
        UCHAR outByte = tx ? tx[i] : (UCHAR)SYNA_SPI_FILL;
        UCHAR inByte  = 0;

        for (int bit = 7; bit >= 0; bit--) {
            /* Drive MOSI while SCLK is LOW; wait ~312 ns setup time */
            *mosiReg = (outByte & (1U << bit)) ? 2U : 0U;
            __asm__ __volatile__("dsb sy" ::: "memory");
            BixiWaitTicks(6ULL);

            /* Rising edge: S3910 samples MOSI; wait ~520 ns high phase then sample MISO */
            *sclkReg = 2U;
            __asm__ __volatile__("dsb sy" ::: "memory");
            BixiWaitTicks(10ULL);
            if ((*misoReg) & 1U) {
                inByte |= (UCHAR)(1U << bit);
            }

            /* Falling edge: S3910 shifts next MISO bit; hold ~208 ns before changing MOSI */
            *sclkReg = 0U;
            __asm__ __volatile__("dsb sy" ::: "memory");
            BixiWaitTicks(4ULL);
        }

        if (rx) rx[i] = inByte;
    }

    /* Deassert CS0 (high) with generous inter-transaction quiet gap */
    *sclkReg = 0U;
    *mosiReg = 2U;
    __asm__ __volatile__("dsb sy" ::: "memory");
    BixiWaitTicks(58ULL);  /* ~3.0 us */
    *csReg = 2U;
    __asm__ __volatile__("dsb sy" ::: "memory");
    BixiWaitTicks(192ULL); /* ~10.0 us */
    return TRUE;
}

/* =========================================================================
 * Step E: Synaptics S3910 TouchComm v1 Protocol (0x11 Touch + 0xC0 Frame)
 * ========================================================================= */
static USHORT ReadLe16(const UCHAR *p) {
    return (USHORT)((USHORT)p[0] | ((USHORT)p[1] << 8));
}

static ULONG ReadLe32(const UCHAR *p) {
    return (ULONG)p[0] | ((ULONG)p[1] << 8) | ((ULONG)p[2] << 16) | ((ULONG)p[3] << 24);
}

static void BixiFormatHex(const UCHAR *buf, ULONG len, ULONG maxBytes, char *out, size_t outCap) {
    static const char hex[] = "0123456789abcdef";
    ULONG n = (len < maxBytes) ? len : maxBytes;
    size_t pos = 0;
    for (ULONG i = 0; i < n && pos + 3 < outCap; i++) {
        if (i > 0 && pos + 1 < outCap) out[pos++] = ' ';
        out[pos++] = hex[(buf[i] >> 4) & 0xFU];
        out[pos++] = hex[buf[i] & 0xFU];
    }
    out[pos] = '\0';
}

/* Standard TouchComm v1 minimal active-object touch layout (11 bytes) */
static const UCHAR g_SynaTouchCfg[] = {
    0x01U,       /* FOREACH_ACTIVE_OBJECT */
    0x06U, 4U,   /* OBJECT_N_INDEX (4 bits) */
    0x07U, 4U,   /* OBJECT_N_CLASSIFICATION (4 bits) */
    0x08U, 16U,  /* OBJECT_N_X_POSITION (16 bits) */
    0x09U, 16U,  /* OBJECT_N_Y_POSITION (16 bits) */
    0x03U,       /* FOREACH_END */
    0x00U        /* TOUCH_END */
};

/* Factory S3910 v2 prefix + active-object layout fallback (17 bytes) */
static const UCHAR g_SynaGestureCfg[] = {
    0x10U, 8U, 0xC6U, 48U, 0xC7U, 192U,
    0x01U,
    0x06U, 4U,
    0x07U, 4U,
    0x08U, 16U,
    0x09U, 16U,
    0x03U,
    0x00U
};

/* Returns: 0 = message ready in ctx->InBuf, 1 = idle/busy, -1 = error */
static int SynaReadMessage(BIXI_TOUCH_CTX *ctx, UCHAR *outCode, ULONG *outPayloadLen) {
    if (ctx->ReadLen < SYNA_MIN_READ_LEN) ctx->ReadLen = SYNA_MIN_READ_LEN;
    if (ctx->ReadLen > SYNA_MAX_BUF - 2U) ctx->ReadLen = SYNA_MAX_BUF - 2U;

    for (int attempt = 0; attempt < 2; attempt++) {
        if (!BixiGeniSpiXfer(ctx, NULL, ctx->InBuf, ctx->ReadLen)) {
            KeStallExecutionProcessor(5000);
            continue;
        }
        if (ctx->InBuf[0] != SYNA_MARKER) {
            KeStallExecutionProcessor(5000);
            continue;
        }

        UCHAR code = ctx->InBuf[1];
        ULONG plen = (ULONG)ReadLe16(&ctx->InBuf[2]);

        if (code == SYNA_STATUS_IDLE || code == SYNA_STATUS_BUSY || code == SYNA_STATUS_CONTINUED_READ) {
            *outCode = code;
            *outPayloadLen = 0;
            return 1;
        }
        if (code == SYNA_STATUS_INVALID) {
            if (attempt == 0) {
                KeStallExecutionProcessor(5000);
                continue;
            }
            return -1;
        }

        ULONG totalLen = SYNA_HEADER_SIZE + plen + 1U;
        if (totalLen > SYNA_MAX_BUF) {
            return -1;
        }

        if (totalLen - 1U == ctx->ReadLen) {
            ctx->InBuf[totalLen - 1U] = SYNA_PADDING;
        } else if (totalLen > ctx->ReadLen) {
            ULONG rem = totalLen - ctx->ReadLen;
            if (rem + 2U > SYNA_MAX_BUF) return -1;
            if (!BixiGeniSpiXfer(ctx, NULL, ctx->TmpBuf, rem + 2U)) return -1;
            if (ctx->TmpBuf[0] != SYNA_MARKER || ctx->TmpBuf[1] != SYNA_STATUS_CONTINUED_READ) {
                return -1;
            }
            BixiMemCopy(&ctx->InBuf[ctx->ReadLen], &ctx->TmpBuf[2], rem);
        }

        if (ctx->InBuf[totalLen - 1U] != SYNA_PADDING) {
            return -1;
        }

        ctx->ReadLen = (totalLen > SYNA_MIN_READ_LEN) ? totalLen : SYNA_MIN_READ_LEN;
        *outCode = code;
        *outPayloadLen = plen;
        return 0;
    }
    return -1;
}

static BOOLEAN SynaWriteCommandChunked(BIXI_TOUCH_CTX *ctx, UCHAR cmd, const UCHAR *payload, ULONG plen) {
    ULONG remaining = plen + 2U;
    ULONG chunkSpace = (ctx->WrChunkSize > 2U) ? (ctx->WrChunkSize - 1U) : remaining;
    if (chunkSpace > SYNA_MAX_BUF - 2U) chunkSpace = SYNA_MAX_BUF - 2U;

    ULONG idx = 0;
    while (remaining > 0U) {
        ULONG xferLen = (remaining < chunkSpace) ? remaining : chunkSpace;
        if (idx == 0U) {
            ctx->OutBuf[0] = cmd;
            ctx->OutBuf[1] = (UCHAR)(plen & 0xFFU);
            ctx->OutBuf[2] = (UCHAR)((plen >> 8) & 0xFFU);
            if (xferLen > 2U && payload) {
                BixiMemCopy(&ctx->OutBuf[3], payload, xferLen - 2U);
            }
        } else {
            ctx->OutBuf[0] = SYNA_CMD_CONTINUE_WRITE;
            ULONG srcOff = idx * chunkSpace - 2U;
            if (payload && srcOff < plen) {
                ULONG cp = ((srcOff + xferLen) <= plen) ? xferLen : (plen - srcOff);
                BixiMemCopy(&ctx->OutBuf[1], &payload[srcOff], cp);
            }
        }

        if (!BixiGeniSpiXfer(ctx, ctx->OutBuf, NULL, xferLen + 1U)) {
            return FALSE;
        }
        remaining -= xferLen;
        idx++;
        if (remaining > 0U) {
            KeStallExecutionProcessor(600);
        }
    }
    return TRUE;
}

static void SynaRecordIdentify(BIXI_TOUCH_CTX *ctx, ULONG plen, UCHAR *outMode) {
    if (plen < 22U) return;
    const UCHAR *p = &ctx->InBuf[SYNA_HEADER_SIZE];
    char part[17];
    BixiMemCopy(part, &p[2], 16);
    part[16] = '\0';
    UCHAR mode = p[1];
    ULONG buildId = ReadLe32(&p[18]);
    ULONG wrChunk = (plen >= 24U) ? (ULONG)ReadLe16(&p[22]) : 0U;
    if (wrChunk >= 16U && wrChunk <= SYNA_MAX_BUF) {
        ctx->WrChunkSize = wrChunk;
    }
    if (outMode) *outMode = mode;
    BixiLog("syna: IDENTIFY ver=%u mode=0x%02x part='%s' build=%u wr_chunk=%u",
            p[0], mode, part, buildId, wrChunk);
}

static BOOLEAN SynaSendCommand(BIXI_TOUCH_CTX *ctx, UCHAR cmd, const UCHAR *payload, ULONG plen,
                               UCHAR *respBuf, ULONG respCap, ULONG *respLen)
{
    if (plen + 3U > SYNA_MAX_BUF) return FALSE;
    if (!SynaWriteCommandChunked(ctx, cmd, payload, plen)) {
        return FALSE;
    }
    KeStallExecutionProcessor(600);

    BOOLEAN expectsReset = (cmd == SYNA_CMD_RESET || cmd == SYNA_CMD_RUN_APP_FW);

    for (int wait = 0; wait < 250; wait++) {
        /* Prefer reading once ATTN/IRQ asserts low; also poll periodically if missed */
        if (!BixiIrqAsserted(ctx) && (wait % 4) != 3) {
            BixiSleepMs(2);
            continue;
        }
        UCHAR code = 0;
        ULONG rlen = 0;
        int rc = SynaReadMessage(ctx, &code, &rlen);
        if (rc == 0) {
            if (code == SYNA_STATUS_OK) {
                ULONG cp = (rlen < respCap) ? rlen : respCap;
                if (cp && respBuf) BixiMemCopy(respBuf, &ctx->InBuf[SYNA_HEADER_SIZE], cp);
                if (respLen) *respLen = rlen;
                return TRUE;
            }
            if (code == SYNA_REPORT_IDENTIFY && expectsReset) {
                SynaRecordIdentify(ctx, rlen, NULL);
                if (respLen) *respLen = 0;
                return TRUE;
            }
            if (code > SYNA_STATUS_OK && code <= SYNA_STATUS_ERROR) {
                UCHAR errByte = (rlen > 0U) ? ctx->InBuf[SYNA_HEADER_SIZE] : 0U;
                BixiLog("syna: cmd 0x%02x failed status=0x%02x err=0x%02x rlen=%u", cmd, code, errByte, rlen);
                return FALSE;
            }
            /* Asynchronous report (e.g., 0x10 or 0x11) arrived before response -> keep draining */
        } else {
            BixiSleepMs(3);
        }
    }
    BixiLog("syna: cmd 0x%02x response timeout", cmd);
    return FALSE;
}

/*
 * Parse Synaptics 0x11 touch report using firmware's layout descriptor.
 * In TouchComm v1, opcodes 0x00..0x04 are control codes without a width operand;
 * ALL data/vendor opcodes >= 0x05 carry a 1-byte bit-width operand. Treating every
 * unknown >= 0x05 opcode as having a width prevents vendor fields (e.g. 0xC0..0xCF)
 * from desynchronizing the parser and misinterpreting width bytes as X/Y opcodes!
 */
static BOOLEAN SynaCodeHasWidth(UCHAR c) {
    return c >= 0x05U;
}

static ULONG SynaGetBits(const UCHAR *report, ULONG plen, ULONG bitOff, ULONG bits) {
    if (bits == 0 || bits > 32 || bitOff + bits > plen * 8U) return 0;
    ULONG byteOff = bitOff / 8U;
    ULONG shift = bitOff % 8U;
    ULONG rem = bits;
    ULONG out = 0;
    while (rem) {
        ULONG take = 8U - shift;
        if (take > rem) take = rem;
        UCHAR v = (UCHAR)((report[byteOff] >> shift) & (0xFFU >> (8U - take)));
        out |= ((ULONG)v << (bits - rem));
        shift = 0;
        byteOff++;
        rem -= take;
    }
    return out;
}

static ULONG SynaParseTouchReport(BIXI_TOUCH_CTX *ctx, ULONG plen, SYNA_FINGER *fingers, ULONG maxF) {
    if (ctx->TouchCfgLen == 0U || plen == 0U) return 0;

    const UCHAR *cfg = ctx->TouchCfg;
    ULONG cfgLen = ctx->TouchCfgLen;
    const UCHAR *rep = &ctx->InBuf[SYNA_HEADER_SIZE];
    ULONG repBits = plen * 8U;

    struct { UCHAR status; ULONG x; ULONG y; } objs[SYNA_MAX_OBJECTS];
    BixiMemZero(objs, sizeof(objs));

    ULONG idx = 0, next = 0, obj = 0, objects = 0, off = 0, loopOff = 0, activeObjs = 0;
    BOOLEAN activeOnly = FALSE, haveCount = FALSE;
    ULONG maxObj = (ctx->MaxObjects > 0 && ctx->MaxObjects <= SYNA_MAX_OBJECTS)
                 ? ctx->MaxObjects : SYNA_MAX_OBJECTS;

    while (idx < cfgLen) {
        UCHAR code = cfg[idx++];
        if (code == 0x00U) break; /* TOUCH_END */
        if (code == 0x01U || code == 0x02U) {
            activeOnly = (code == 0x01U);
            obj = 0;
            next = idx;
            loopOff = off;
            /* If no bits remain in payload for any object, skip foreach body cleanly */
            if (activeOnly && !haveCount && off >= repBits) {
                while (idx < cfgLen) {
                    UCHAR sc = cfg[idx++];
                    if (sc == 0x00U) { idx--; break; }
                    if (sc == 0x03U) break;
                    if (SynaCodeHasWidth(sc) && idx < cfgLen) idx++;
                }
            }
            continue;
        }
        if (code == 0x03U) { /* FOREACH_END */
            ULONG iterBits = off - loopOff;
            if (!activeOnly) {
                if (++obj < maxObj && off < repBits) idx = next;
            } else if (haveCount) {
                if (++objects < activeObjs && objects < maxObj && off < repBits) idx = next;
            } else if (iterBits > 0U && (off + iterBits) <= repBits && objects + 1U < maxObj) {
                /* Only continue loop if a full object's bits remain (prevents trailing 0-padding overwrite) */
                objects++;
                idx = next;
            }
            loopOff = off;
            continue;
        }
        if (code == 0x04U) { /* PAD_TO_NEXT_BYTE */
            off = (off + 7U) & ~7U;
            continue;
        }
        if (!SynaCodeHasWidth(code)) continue;
        if (idx >= cfgLen) break;
        ULONG bits = cfg[idx++];
        if (code >= 0x80U) {
            off += bits;
            continue;
        }
        if (off + bits > repBits) {
            off = repBits;
            break;
        }
        ULONG val = SynaGetBits(rep, plen, off, bits);
        off += bits;

        if (code == 0x06U) {
            obj = val;
        } else if (code == 0x07U && obj < maxObj) {
            objs[obj].status = (UCHAR)val;
        } else if (code == 0x08U && obj < maxObj) {
            objs[obj].x = val;
        } else if (code == 0x09U && obj < maxObj) {
            objs[obj].y = val;
        } else if (code == 0x18U) {
            activeObjs = val;
            haveCount = TRUE;
            if (!activeObjs) {
                while (idx < cfgLen) {
                    UCHAR sc = cfg[idx++];
                    if (sc == 0x00U) { idx--; break; }
                    if (sc == 0x03U) break;
                    if (SynaCodeHasWidth(sc) && idx < cfgLen) idx++;
                }
            }
        }
    }

    ULONG cnt = 0;
    for (ULONG i = 0; i < maxObj && cnt < maxF; i++) {
        if (objs[i].status == SYNA_OBJ_FINGER || objs[i].status == SYNA_OBJ_GLOVED_FINGER) {
            if (objs[i].x <= ctx->MaxX && objs[i].y <= ctx->MaxY) {
                fingers[cnt].Active = TRUE;
                fingers[cnt].Id = (UCHAR)i;
                fingers[cnt].X = objs[i].x;
                fingers[cnt].Y = objs[i].y;
                cnt++;
            }
        }
    }
    return cnt;
}

/* Parse Synaptics 0xC0 raw mutual-capacitance frame via peak + neighbor check + weighted centroid */
static LONG SynaFrameNode(const UCHAR *nodes, int rows, int cols, int r, int c) {
    if (r < 0 || r >= rows || c < 0 || c >= cols) return 0;
    int off = 2 * (r * cols + c);
    return (LONG)(SHORT)ReadLe16(&nodes[off]);
}

static ULONG SynaScaleCoord(LONG pos256, int nodes, ULONG maxVal) {
    if (nodes <= 0) return 0;
    LONG v = (pos256 + 128) * (LONG)(maxVal + 1U) / (nodes * 256);
    if (v < 0) return 0;
    if ((ULONG)v > maxVal) return maxVal;
    return (ULONG)v;
}

static ULONG SynaParseRawFrame(BIXI_TOUCH_CTX *ctx, ULONG plen, SYNA_FINGER *fingers, ULONG maxF) {
    if (plen < SYNA_FRAME_HDR_SIZE) return 0;
    const UCHAR *hdr = &ctx->InBuf[SYNA_HEADER_SIZE];
    int cols = (int)hdr[SYNA_FRAME_COLS_OFF];
    int rows = (int)hdr[SYNA_FRAME_ROWS_OFF];
    if (rows <= 0 || cols <= 0 || rows > 100 || cols > 100) return 0;
    if (plen < SYNA_FRAME_HDR_SIZE + (ULONG)(2 * rows * cols)) return 0;

    const UCHAR *nodes = hdr + SYNA_FRAME_HDR_SIZE;
    ULONG cnt = 0;

    for (int r = 0; r < rows && cnt < maxF; r++) {
        for (int c = 0; c < cols && cnt < maxF; c++) {
            LONG val = SynaFrameNode(nodes, rows, cols, r, c);
            if (val < SYNA_FRAME_TOUCH_LEVEL) continue;

            BOOLEAN peak = TRUE;
            int activeNeighbors = 0;
            for (int dr = -1; peak && dr <= 1; dr++) {
                for (int dc = -1; dc <= 1; dc++) {
                    if (dr == 0 && dc == 0) continue;
                    LONG nb = SynaFrameNode(nodes, rows, cols, r + dr, c + dc);
                    if (nb > val || (nb == val && (dr < 0 || (dr == 0 && dc < 0)))) {
                        peak = FALSE;
                        break;
                    }
                    if (nb > SYNA_FRAME_NOISE_LEVEL * 2) activeNeighbors++;
                }
            }
            /* Reject single-node SPI spike; a real finger lights >= 2 adjacent capacitance nodes */
            if (!peak || activeNeighbors < 2) continue;

            LONG sum = 0, sumR = 0, sumC = 0;
            for (int dr = -SYNA_FRAME_REACH; dr <= SYNA_FRAME_REACH; dr++) {
                for (int dc = -SYNA_FRAME_REACH; dc <= SYNA_FRAME_REACH; dc++) {
                    LONG n = SynaFrameNode(nodes, rows, cols, r + dr, c + dc) - SYNA_FRAME_NOISE_LEVEL;
                    if (n > 0) {
                        sum += n;
                        sumR += n * dr;
                        sumC += n * dc;
                    }
                }
            }
            if (sum <= 0) continue;

            fingers[cnt].Active = TRUE;
            fingers[cnt].Id = (UCHAR)cnt;
            fingers[cnt].X = SynaScaleCoord(r * 256 + (sumR * 256) / sum, rows, ctx->MaxX);
            fingers[cnt].Y = SynaScaleCoord(c * 256 + (sumC * 256) / sum, cols, ctx->MaxY);
            cnt++;
        }
    }
    return cnt;
}

static USHORT MapToHid32k(ULONG v, ULONG maxV) {
    if (maxV == 0) return 0;
    if (v > maxV) v = maxV;
    return (USHORT)((v * 32767ULL) / maxV);
}

static void BixiEmitMultiTouch(BIXI_TOUCH_CTX *ctx, const SYNA_FINGER *fingers, ULONG cnt,
                               UCHAR srcCode, ULONG plen)
{
    BIXI_MT_SLOT curr[SYNA_MAX_OBJECTS];
    BixiMemZero(curr, sizeof(curr));

    ULONG activeCnt = 0;
    for (ULONG i = 0; i < cnt && i < SYNA_MAX_OBJECTS; i++) {
        UCHAR id = fingers[i].Id;
        if (id >= SYNA_MAX_OBJECTS) continue;
        curr[id].Active = TRUE;
        curr[id].X = MapToHid32k(fingers[i].X, ctx->MaxX);
        curr[id].Y = MapToHid32k(fingers[i].Y, ctx->MaxY);
        activeCnt++;
    }

    if (activeCnt > 0U && ctx->TouchLogCount < 8U) {
        char hexBuf[64];
        BixiFormatHex(&ctx->InBuf[SYNA_HEADER_SIZE], plen, 12U, hexBuf, sizeof(hexBuf));
        ctx->TouchLogCount++;
        BixiLog("mt[%u]: src=0x%02x plen=%u cnt=%u id0=%u raw=(%u,%u) hid=(%u,%u) hex=[%s]",
                ctx->TouchLogCount, srcCode, plen, activeCnt, fingers[0].Id,
                fingers[0].X, fingers[0].Y,
                MapToHid32k(fingers[0].X, ctx->MaxX),
                MapToHid32k(fingers[0].Y, ctx->MaxY), hexBuf);
    }

    BIXI_HID_TOUCH_REPORT rep;
    BixiMemZero(&rep, sizeof(rep));
    rep.ReportId = BIXI_HID_REPORT_ID_TOUCH;
    rep.ScanTime = (USHORT)((BixiReadCntvct() / BIXI_TIMER_TICKS_PER_100US) & 0xFFFFU);

    UCHAR outCnt = 0;
    for (UCHAR id = 0; id < SYNA_MAX_OBJECTS; id++) {
        if (curr[id].Active) {
            rep.Contacts[outCnt].Flags     = 0x03U; /* TipSwitch=1 | Confidence=1 */
            rep.Contacts[outCnt].ContactId = id;
            rep.Contacts[outCnt].X         = curr[id].X;
            rep.Contacts[outCnt].Y         = curr[id].Y;
            outCnt++;
        } else if (ctx->PrevSlots[id].Active) {
            /* Per Microsoft Touchscreen spec: report lifted contact once with Tip=0 at last X,Y */
            rep.Contacts[outCnt].Flags     = 0x02U; /* TipSwitch=0 | Confidence=1 */
            rep.Contacts[outCnt].ContactId = id;
            rep.Contacts[outCnt].X         = ctx->PrevSlots[id].X;
            rep.Contacts[outCnt].Y         = ctx->PrevSlots[id].Y;
            outCnt++;
        }
    }

    rep.ContactCount = outCnt;
    if (outCnt > 0U) {
        BixiSubmitTouchReport(ctx, &rep);
    }

    BixiMemCopy(ctx->PrevSlots, curr, sizeof(curr));
    ctx->ActiveFingers = activeCnt;
}

static BOOLEAN SynaSetDynamicConfig(BIXI_TOUCH_CTX *ctx, UCHAR id, USHORT val) {
    UCHAR payload[3];
    payload[0] = id;
    payload[1] = (UCHAR)(val & 0xFFU);
    payload[2] = (UCHAR)((val >> 8) & 0xFFU);
    return SynaSendCommand(ctx, SYNA_CMD_SET_DYNAMIC_CFG, payload, sizeof(payload), NULL, 0, NULL);
}

static BOOLEAN BixiSynaHandshake(BIXI_TOUCH_CTX *ctx) {
    UCHAR code = 0;
    ULONG plen = 0;
    UCHAR mode = 0;
    BOOLEAN gotId = FALSE;

    /* 1. Drain initial IDENTIFY report emitted after hardware reset */
    for (int i = 0; i < 40; i++) {
        int rc = SynaReadMessage(ctx, &code, &plen);
        if (rc == 0 && code == SYNA_REPORT_IDENTIFY && plen >= 22U) {
            SynaRecordIdentify(ctx, plen, &mode);
            gotId = TRUE;
            break;
        }
        BixiSleepMs(10);
    }

    if (!gotId) {
        BixiLog("syna: no initial IDENTIFY (raw first 8B: %02x %02x %02x %02x %02x %02x %02x %02x)",
                ctx->InBuf[0], ctx->InBuf[1], ctx->InBuf[2], ctx->InBuf[3],
                ctx->InBuf[4], ctx->InBuf[5], ctx->InBuf[6], ctx->InBuf[7]);
    }

    /* 2. If not in Application mode, request RUN_APPLICATION_FIRMWARE (0x14) */
    if (!gotId || mode != 0x01U) {
        BixiLog("syna: sending RUN_APPLICATION_FIRMWARE (0x14)...");
        (void)SynaSendCommand(ctx, SYNA_CMD_RUN_APP_FW, NULL, 0, NULL, 0, NULL);
        BixiSleepMs(80);
    }

    /* 3. Query APPLICATION_INFO (0x20) until app_status == OK (0) */
    UCHAR appInfo[64];
    ULONG appLen = 0;
    BOOLEAN gotApp = FALSE;
    for (int tries = 0; tries < 10; tries++) {
        BixiMemZero(appInfo, sizeof(appInfo));
        appLen = 0;
        if (SynaSendCommand(ctx, SYNA_CMD_GET_APP_INFO, NULL, 0, appInfo, sizeof(appInfo), &appLen) && appLen >= 38U) {
            USHORT appVer = ReadLe16(&appInfo[0]);
            USHORT appSt  = ReadLe16(&appInfo[2]);
            USHORT cfgMax = ReadLe16(&appInfo[12]);
            USHORT payMax = ReadLe16(&appInfo[14]);
            USHORT maxX   = ReadLe16(&appInfo[32]);
            USHORT maxY   = ReadLe16(&appInfo[34]);
            USHORT maxObj = ReadLe16(&appInfo[36]);
            USHORT imgR   = (appLen >= 42U) ? ReadLe16(&appInfo[40]) : 0;
            USHORT imgC   = (appLen >= 44U) ? ReadLe16(&appInfo[42]) : 0;

            if (appSt == 1U || appSt == 2U) { /* BOOTING or UPDATING */
                BixiSleepMs(100);
                continue;
            }
            BixiLog("syna: APP_INFO ver=%u st=%u max=%ux%u obj=%u cfgMax=%u payMax=%u grid=%ux%u",
                    appVer, appSt, maxX, maxY, maxObj, cfgMax, payMax, imgR, imgC);
            if (maxX > 100 && maxY > 100) {
                ctx->MaxX = maxX;
                ctx->MaxY = maxY;
            }
            if (maxObj > 0 && maxObj <= SYNA_MAX_OBJECTS) {
                ctx->MaxObjects = maxObj;
            }
            if (cfgMax >= 128U && cfgMax <= sizeof(ctx->TouchCfg)) {
                ctx->MaxTouchCfgSize = cfgMax;
            }
            gotApp = TRUE;
            break;
        }
        BixiSleepMs(50);
    }
    if (!gotApp) {
        BixiLog("syna: GET_APP_INFO unavailable, using verified bixi geometry %ux%u", ctx->MaxX, ctx->MaxY);
    }

    /*
     * 4. Explicitly install clean TouchComm touch report layout via SET_TOUCH_REPORT_CONFIG (0x26)
     *    padded to max_touch_report_config_size (mainline requires >= 128 bytes).
     *    Fall back to Xiaomi's gesture-prefixed layout if minimal layout is rejected.
     */
    ULONG setLen = (ctx->MaxTouchCfgSize >= 128U && ctx->MaxTouchCfgSize <= sizeof(ctx->TouchCfg))
                 ? ctx->MaxTouchCfgSize : 128U;
    UCHAR cfgBuf[256];
    BixiMemZero(cfgBuf, sizeof(cfgBuf));
    BixiMemCopy(cfgBuf, g_SynaTouchCfg, sizeof(g_SynaTouchCfg));
    BOOLEAN setOk = SynaSendCommand(ctx, SYNA_CMD_SET_TOUCH_CFG, cfgBuf, setLen, NULL, 0, NULL);
    if (!setOk) {
        BixiMemZero(cfgBuf, sizeof(cfgBuf));
        BixiMemCopy(cfgBuf, g_SynaGestureCfg, sizeof(g_SynaGestureCfg));
        setOk = SynaSendCommand(ctx, SYNA_CMD_SET_TOUCH_CFG, cfgBuf, setLen, NULL, 0, NULL);
        BixiLog("syna: SET_TOUCH_CFG(gesture_fallback, len=%u) -> %s", setLen, setOk ? "OK" : "FAIL");
    } else {
        BixiLog("syna: SET_TOUCH_CFG(minimal, len=%u) -> OK", setLen);
    }

    /* 5. Read back active layout via GET_TOUCH_REPORT_CONFIG (0x25) and log hex */
    ULONG cfgLen = 0;
    if (SynaSendCommand(ctx, SYNA_CMD_GET_TOUCH_CFG, NULL, 0, ctx->TouchCfg, sizeof(ctx->TouchCfg), &cfgLen)) {
        ctx->TouchCfgLen = (cfgLen <= sizeof(ctx->TouchCfg)) ? cfgLen : sizeof(ctx->TouchCfg);
        char hexBuf[128];
        BixiFormatHex(ctx->TouchCfg, ctx->TouchCfgLen, 32U, hexBuf, sizeof(hexBuf));
        BixiLog("syna: GET_TOUCH_CFG (%uB): [%s]", ctx->TouchCfgLen, hexBuf);
    } else {
        /* Fallback to the minimal layout we requested if readback fails */
        BixiMemCopy(ctx->TouchCfg, g_SynaTouchCfg, sizeof(g_SynaTouchCfg));
        ctx->TouchCfgLen = sizeof(g_SynaTouchCfg);
        BixiLog("syna: GET_TOUCH_CFG failed, using built-in minimal layout");
    }

    /* 6. Force screen-on normal touch mode (disable AOD/gesture mode) */
    BOOLEAN dcGest = SynaSetDynamicConfig(ctx, SYNA_DC_GESTURE, 0U);
    BOOLEAN dcHold = SynaSetDynamicConfig(ctx, SYNA_DC_TOUCH_HOLD, 2U);
    BixiLog("syna: active-mode dc(gesture=0:%s hold=2:%s)", dcGest ? "OK" : "SKIP", dcHold ? "OK" : "SKIP");

    return gotId || gotApp;
}

/* =========================================================================
 * Worker Thread: Hardware Bring-Up + Continuous Multi-Touch Polling
 * ========================================================================= */
static VOID BixiTouchWorkerThread(PVOID StartContext) {
    BIXI_TOUCH_CTX *ctx = (BIXI_TOUCH_CTX *)StartContext;
    BixiLog("=== BixiTouchS3910 v0.4.0 (SM8750 Native 10-Point Multi-Touch Digitizer) Starting ===");

    ctx->MaxX = BIXI_S3910_DEFAULT_MAX_X;
    ctx->MaxY = BIXI_S3910_DEFAULT_MAX_Y;
    ctx->MaxObjects = 10U;
    ctx->WrChunkSize = 1024U;
    ctx->MaxTouchCfgSize = 128U;
    ctx->ReadLen = SYNA_MIN_READ_LEN;

    ctx->InBuf  = (UCHAR *)ExAllocatePoolWithTag(NonPagedPool, SYNA_MAX_BUF, BIXI_POOL_TAG);
    ctx->TmpBuf = (UCHAR *)ExAllocatePoolWithTag(NonPagedPool, SYNA_MAX_BUF, BIXI_POOL_TAG);
    ctx->OutBuf = (UCHAR *)ExAllocatePoolWithTag(NonPagedPool, SYNA_MAX_BUF, BIXI_POOL_TAG);
    if (!ctx->InBuf || !ctx->TmpBuf || !ctx->OutBuf) {
        BixiLog("FATAL: Failed to allocate SPI buffers");
        PsTerminateSystemThread(STATUS_INSUFFICIENT_RESOURCES);
        return;
    }

    PHYSICAL_ADDRESS paTlmm;
    paTlmm.QuadPart = (LONGLONG)BIXI_TLMM_BASE;
    ctx->TlmmBase = (volatile uint8_t *)MmMapIoSpace(paTlmm, BIXI_TLMM_SIZE, MmNonCached);
    if (!ctx->TlmmBase) {
        BixiLog("FATAL: MmMapIoSpace(TLMM 0x0F100000) failed");
        PsTerminateSystemThread(STATUS_INSUFFICIENT_RESOURCES);
        return;
    }

    /* Power + Precision-Timed TLMM GPIO Bit-Bang SPI Mode 0 (~960 kHz) */
    BixiEnableLdob12ViaRpmh();
    BixiConfigureTlmmGpioSpiAndReset(ctx);

    BOOLEAN synaOk = BixiSynaHandshake(ctx);
    ctx->HwReady = synaOk;
    BixiLog("=== Hardware Init Complete: S3910=%s (max=%ux%u, phys=67.5x160.6mm, 10-pt MT, cfg=%uB) ===",
            synaOk ? "ONLINE" : "PROBING", ctx->MaxX, ctx->MaxY, ctx->TouchCfgLen);

    ULONG reportCount = 0;
    ULONG idlePolls = 0;
    SYNA_FINGER fingers[SYNA_MAX_OBJECTS];

    while (!ctx->StopRequested) {
        BixiDrainQueuedReports(ctx);

        if (!ctx->LoggedHidSummary && (ctx->GotFeatThqaCount > 0U || ctx->DeliveredCount > 0U)) {
            ctx->LoggedHidSummary = TRUE;
            BixiLog("hid: handshake summary repDesc=%u featMax=%u featThqa=%u readIrp=%u delivered=%u",
                    ctx->GotRepDescCount, ctx->GotFeatMaxCount, ctx->GotFeatThqaCount,
                    ctx->ReadIrpCount, ctx->DeliveredCount);
        }

        BOOLEAN irqLow = BixiIrqAsserted(ctx);
        /* Read whenever IRQ is low, or periodically retry if handshake hasn't succeeded yet */
        if (irqLow || (!ctx->HwReady && (idlePolls % 100U) == 0U)) {
            UCHAR code = 0;
            ULONG plen = 0;
            int rc = SynaReadMessage(ctx, &code, &plen);
            if (rc == 0) {
                reportCount++;
                if (reportCount <= 4U) {
                    char hexBuf[64];
                    BixiFormatHex(&ctx->InBuf[SYNA_HEADER_SIZE], plen, 12U, hexBuf, sizeof(hexBuf));
                    BixiLog("syna: rx #%u code=0x%02x plen=%u hex=[%s]", reportCount, code, plen, hexBuf);
                }
                if (code == SYNA_REPORT_TOUCH) {
                    ctx->HwReady = TRUE;
                    ULONG cnt = SynaParseTouchReport(ctx, plen, fingers, SYNA_MAX_OBJECTS);
                    BixiEmitMultiTouch(ctx, fingers, cnt, code, plen);
                } else if (code == SYNA_REPORT_FRAME) {
                    ctx->HwReady = TRUE;
                    ULONG cnt = SynaParseRawFrame(ctx, plen, fingers, SYNA_MAX_OBJECTS);
                    BixiEmitMultiTouch(ctx, fingers, cnt, code, plen);
                } else if (code == SYNA_REPORT_IDENTIFY) {
                    /* Controller reset unexpectedly -> release all contacts and reinstall touch config */
                    BixiEmitMultiTouch(ctx, fingers, 0U, code, 0U);
                    BixiLog("syna: unexpected IDENTIFY received, re-running handshake");
                    ctx->HwReady = BixiSynaHandshake(ctx);
                }
                /* If IRQ is still low, drain next queued packet immediately */
                if (BixiIrqAsserted(ctx)) continue;
            }
        }
        idlePolls++;
        BixiSleepMs(ctx->ActiveFingers > 0U ? 2U : 4U);
    }

    BixiLog("=== BixiTouchS3910 Worker Stopping ===");
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* =========================================================================
 * WDM HID Minidriver Dispatch Routines
 * ========================================================================= */
static NTSTATUS BixiSyncCompletion(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID Context) {
    UNREFERENCED_PARAMETER(DeviceObject);
    UNREFERENCED_PARAMETER(Irp);
    KeSetEvent((PKEVENT)Context, IO_NO_INCREMENT, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

static NTSTATUS BixiForwardAndWait(PDEVICE_OBJECT NextDevice, PIRP Irp) {
    KEVENT evt;
    KeInitializeEvent(&evt, NotificationEvent, FALSE);
    IoCopyCurrentIrpStackLocationToNext(Irp);
    IoSetCompletionRoutine(Irp, BixiSyncCompletion, &evt, TRUE, TRUE, TRUE);
    NTSTATUS st = IoCallDriver(NextDevice, Irp);
    if (st == STATUS_PENDING) {
        KeWaitForSingleObject(&evt, Executive, KernelMode, FALSE, NULL);
        st = Irp->IoStatus.Status;
    }
    return st;
}

static NTSTATUS BixiAddDevice(PDRIVER_OBJECT DriverObject, PDEVICE_OBJECT FunctionalDeviceObject) {
    UNREFERENCED_PARAMETER(DriverObject);
    PHID_DEVICE_EXTENSION hidExt = (PHID_DEVICE_EXTENSION)FunctionalDeviceObject->DeviceExtension;
    BIXI_TOUCH_CTX *ctx = (BIXI_TOUCH_CTX *)hidExt->MiniDeviceExtension;

    BixiMemZero(ctx, sizeof(*ctx));
    ctx->Fdo = FunctionalDeviceObject;
    ctx->NextDevice = hidExt->NextDeviceObject;

    KeInitializeSpinLock(&ctx->QueueLock);
    InitializeListHead(&ctx->ReadIrpList);
    IoCsqInitialize(
        &ctx->ReadCsq,
        CsqInsertIrp,
        CsqRemoveIrp,
        CsqPeekNextIrp,
        CsqAcquireLock,
        CsqReleaseLock,
        CsqCompleteCanceledIrp);

    FunctionalDeviceObject->Flags &= ~DO_DEVICE_INITIALIZING;
    BixiLog("AddDevice: FDO=%p NextDevice=%p", FunctionalDeviceObject, ctx->NextDevice);
    return STATUS_SUCCESS;
}

static void BixiCleanupDevice(BIXI_TOUCH_CTX *ctx) {
    ctx->StopRequested = 1;
    if (ctx->ThreadObj) {
        KeWaitForSingleObject(ctx->ThreadObj, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(ctx->ThreadObj);
        ctx->ThreadObj = NULL;
    }
    /* Cancel any remaining pending READ_REPORT IRPs */
    PIRP irp;
    while ((irp = IoCsqRemoveNextIrp(&ctx->ReadCsq, NULL)) != NULL) {
        irp->IoStatus.Status = STATUS_CANCELLED;
        irp->IoStatus.Information = 0;
        IoCompleteRequest(irp, IO_NO_INCREMENT);
    }
    if (ctx->SpiBase)  { MmUnmapIoSpace((PVOID)ctx->SpiBase, BIXI_SPI2_SIZE); ctx->SpiBase = NULL; }
    if (ctx->TlmmBase) { MmUnmapIoSpace((PVOID)ctx->TlmmBase, BIXI_TLMM_SIZE); ctx->TlmmBase = NULL; }
    if (ctx->InBuf)    { ExFreePoolWithTag(ctx->InBuf, BIXI_POOL_TAG); ctx->InBuf = NULL; }
    if (ctx->TmpBuf)   { ExFreePoolWithTag(ctx->TmpBuf, BIXI_POOL_TAG); ctx->TmpBuf = NULL; }
    if (ctx->OutBuf)   { ExFreePoolWithTag(ctx->OutBuf, BIXI_POOL_TAG); ctx->OutBuf = NULL; }
}

static NTSTATUS BixiPnpDispatch(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
    PHID_DEVICE_EXTENSION hidExt = (PHID_DEVICE_EXTENSION)DeviceObject->DeviceExtension;
    BIXI_TOUCH_CTX *ctx = (BIXI_TOUCH_CTX *)hidExt->MiniDeviceExtension;
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    UCHAR minor = sp->MinorFunction;

    if (minor == IRP_MN_START_DEVICE) {
        NTSTATUS st = BixiForwardAndWait(hidExt->NextDeviceObject, Irp);
        if (NT_SUCCESS(st) && !ctx->ThreadObj) {
            HANDLE hThread = NULL;
            NTSTATUS tst = PsCreateSystemThread(
                &hThread, THREAD_ALL_ACCESS, NULL, NULL, NULL, BixiTouchWorkerThread, ctx);
            if (NT_SUCCESS(tst) && hThread) {
                ObReferenceObjectByHandle(hThread, THREAD_ALL_ACCESS, NULL, KernelMode, &ctx->ThreadObj, NULL);
                ZwClose(hThread);
            }
        }
        Irp->IoStatus.Status = st;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return st;
    }

    if (minor == IRP_MN_REMOVE_DEVICE || minor == IRP_MN_SURPRISE_REMOVAL || minor == IRP_MN_STOP_DEVICE) {
        BixiCleanupDevice(ctx);
    }

    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(hidExt->NextDeviceObject, Irp);
}

static NTSTATUS BixiPowerDispatch(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
    PHID_DEVICE_EXTENSION hidExt = (PHID_DEVICE_EXTENSION)DeviceObject->DeviceExtension;
    PoStartNextPowerIrp(Irp);
    IoSkipCurrentIrpStackLocation(Irp);
    return PoCallDriver(hidExt->NextDeviceObject, Irp);
}

static NTSTATUS BixiSystemControlDispatch(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
    PHID_DEVICE_EXTENSION hidExt = (PHID_DEVICE_EXTENSION)DeviceObject->DeviceExtension;
    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(hidExt->NextDeviceObject, Irp);
}

static NTSTATUS BixiInternalIoctlDispatch(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
    PHID_DEVICE_EXTENSION hidExt = (PHID_DEVICE_EXTENSION)DeviceObject->DeviceExtension;
    BIXI_TOUCH_CTX *ctx = (BIXI_TOUCH_CTX *)hidExt->MiniDeviceExtension;
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    ULONG code = sp->Parameters.DeviceIoControl.IoControlCode;
    ULONG outLen = sp->Parameters.DeviceIoControl.OutputBufferLength;
    NTSTATUS st = STATUS_SUCCESS;
    ULONG_PTR info = 0;

    switch (code) {
    case IOCTL_HID_GET_DEVICE_DESCRIPTOR:
        if (!Irp->UserBuffer || outLen < sizeof(HID_DESCRIPTOR)) {
            st = STATUS_BUFFER_TOO_SMALL;
        } else {
            HID_DESCRIPTOR desc;
            BixiMemZero(&desc, sizeof(desc));
            desc.bLength = sizeof(HID_DESCRIPTOR);
            desc.bDescriptorType = HID_HID_DESCRIPTOR_TYPE;
            desc.bcdHID = 0x0100;
            desc.bCountry = 0;
            desc.bNumDescriptors = 1;
            desc.DescriptorList[0].bReportType = HID_REPORT_DESCRIPTOR_TYPE;
            desc.DescriptorList[0].wReportLength = (USHORT)sizeof(g_HidReportDescriptor);
            BixiMemCopy(Irp->UserBuffer, &desc, sizeof(desc));
            info = sizeof(desc);
        }
        break;

    case IOCTL_HID_GET_REPORT_DESCRIPTOR:
        if (!Irp->UserBuffer || outLen < sizeof(g_HidReportDescriptor)) {
            st = STATUS_BUFFER_TOO_SMALL;
        } else {
            BixiMemCopy(Irp->UserBuffer, g_HidReportDescriptor, sizeof(g_HidReportDescriptor));
            info = sizeof(g_HidReportDescriptor);
            ctx->GotRepDescCount++;
        }
        break;

    case IOCTL_HID_GET_DEVICE_ATTRIBUTES:
        if (!Irp->UserBuffer || outLen < sizeof(HID_DEVICE_ATTRIBUTES)) {
            st = STATUS_BUFFER_TOO_SMALL;
        } else {
            HID_DEVICE_ATTRIBUTES attr;
            BixiMemZero(&attr, sizeof(attr));
            attr.Size = sizeof(HID_DEVICE_ATTRIBUTES);
            attr.VendorID = 0x06CB;      /* Synaptics */
            attr.ProductID = 0x3911;     /* S3910 10-pt Multi-Touch (distinct from v0.3 mouse PID 0x3910) */
            attr.VersionNumber = 0x0006; /* v0.4.5: Native 10-point multi-touch digitizer */
            BixiMemCopy(Irp->UserBuffer, &attr, sizeof(attr));
            info = sizeof(attr);
        }
        break;

    case IOCTL_HID_GET_STRING: {
        static const WCHAR sMfg[] = {'X','i','a','o','m','i','/','b','i','x','i','-','w','o','a',0};
        static const WCHAR sPrd[] = {'S','y','n','a','p','t','i','c','s',' ','S','3','9','1','0',' ','M','u','l','t','i','-','T','o','u','c','h',0};
        static const WCHAR sSer[] = {'B','I','X','I','3','9','1','1',0};
        ULONG strId = (ULONG)((ULONG_PTR)sp->Parameters.DeviceIoControl.Type3InputBuffer & 0xFFFFU);
        const WCHAR *src = NULL;
        ULONG bytes = 0;
        if (strId == HID_STRING_ID_IMANUFACTURER)      { src = sMfg; bytes = sizeof(sMfg); }
        else if (strId == HID_STRING_ID_IPRODUCT)      { src = sPrd; bytes = sizeof(sPrd); }
        else if (strId == HID_STRING_ID_ISERIALNUMBER) { src = sSer; bytes = sizeof(sSer); }
        if (!src) {
            st = STATUS_INVALID_PARAMETER;
        } else if (!Irp->UserBuffer || outLen < bytes) {
            st = STATUS_BUFFER_TOO_SMALL;
        } else {
            BixiMemCopy(Irp->UserBuffer, src, bytes);
            info = bytes;
        }
        break;
    }

    case IOCTL_HID_GET_FEATURE: {
        PHID_XFER_PACKET pkt = (PHID_XFER_PACKET)Irp->UserBuffer;
        if (!pkt || !pkt->reportBuffer) {
            st = STATUS_INVALID_PARAMETER;
        } else if (pkt->reportId == BIXI_HID_REPORT_ID_MAXCNT) {
            if (pkt->reportBufferLen < 2U) {
                st = STATUS_BUFFER_TOO_SMALL;
            } else {
                pkt->reportBuffer[0] = BIXI_HID_REPORT_ID_MAXCNT;
                pkt->reportBuffer[1] = (UCHAR)SYNA_MAX_OBJECTS;
                info = 2U;
                st = STATUS_SUCCESS;
                ctx->GotFeatMaxCount++;
            }
        } else if (pkt->reportId == BIXI_HID_REPORT_ID_THQA) {
            if (pkt->reportBufferLen < (1U + sizeof(g_HidThqaBlob))) {
                st = STATUS_BUFFER_TOO_SMALL;
            } else {
                pkt->reportBuffer[0] = BIXI_HID_REPORT_ID_THQA;
                BixiMemCopy(&pkt->reportBuffer[1], g_HidThqaBlob, sizeof(g_HidThqaBlob));
                info = 1U + sizeof(g_HidThqaBlob);
                st = STATUS_SUCCESS;
                ctx->GotFeatThqaCount++;
            }
        } else {
            st = STATUS_INVALID_PARAMETER;
        }
        break;
    }

    case IOCTL_HID_SET_FEATURE:
        st = STATUS_SUCCESS;
        info = 0;
        break;

    case IOCTL_HID_READ_REPORT: {
        ctx->ReadIrpCount++;
        if (!Irp->UserBuffer || outLen < sizeof(BIXI_HID_TOUCH_REPORT)) {
            st = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        /*
         * Always pend READ_REPORT IRPs into our Cancel-Safe Queue so completion
         * happens exclusively on BixiTouchWorkerThread's fresh PASSIVE_LEVEL stack,
         * preventing HidpInterruptReadComplete re-entrancy / PANIC_STACK_SWITCH.
         */
        IoMarkIrpPending(Irp);
        IoCsqInsertIrp(&ctx->ReadCsq, Irp, NULL);
        return STATUS_PENDING;
    }

    case IOCTL_HID_ACTIVATE_DEVICE:
    case IOCTL_HID_DEACTIVATE_DEVICE:
        st = STATUS_SUCCESS;
        info = 0;
        break;

    default:
        st = STATUS_NOT_SUPPORTED;
        info = 0;
        break;
    }

    Irp->IoStatus.Status = st;
    Irp->IoStatus.Information = info;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return st;
}

static VOID BixiDriverUnload(PDRIVER_OBJECT DriverObject) {
    UNREFERENCED_PARAMETER(DriverObject);
}

/* Force lld-link to emit a valid non-empty .reloc section for pure-PC-relative ARM64 code */
NTSTATUS NTAPI DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath);
static PVOID volatile g_BixiRelocAnchor = (PVOID)(ULONG_PTR)&DriverEntry;

NTSTATUS NTAPI DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath) {
    BixiLog("DriverEntry: registering native 10-point multi-touch HID minidriver (v0.4.5, anchor=%p)", g_BixiRelocAnchor);

    DriverObject->MajorFunction[IRP_MJ_INTERNAL_DEVICE_CONTROL] = BixiInternalIoctlDispatch;
    DriverObject->MajorFunction[IRP_MJ_PNP]                     = BixiPnpDispatch;
    DriverObject->MajorFunction[IRP_MJ_POWER]                   = BixiPowerDispatch;
    DriverObject->MajorFunction[IRP_MJ_SYSTEM_CONTROL]          = BixiSystemControlDispatch;
    DriverObject->DriverExtension->AddDevice                    = BixiAddDevice;
    DriverObject->DriverUnload                                  = BixiDriverUnload;

    HID_MINIDRIVER_REGISTRATION reg;
    BixiMemZero(&reg, sizeof(reg));
    reg.Revision            = HID_REVISION;
    reg.DriverObject        = DriverObject;
    reg.RegistryPath        = RegistryPath;
    reg.DeviceExtensionSize = sizeof(BIXI_TOUCH_CTX);
    reg.DevicesArePolled    = FALSE;

    NTSTATUS st = HidRegisterMinidriver(&reg);
    BixiLog("DriverEntry: HidRegisterMinidriver -> 0x%08x", (ULONG)st);
    return st;
}
