/*
 * Xiaomi MIX Flip 2 (bixi / O8, Qualcomm SM8750-AB)
 * Clean-room Windows 11 ARM64 Zero-Disk-Write In-RAM ESP Type GUID Filter Driver
 *
 * Background:
 *   - On BL-locked (三绿伪回锁) bixi devices, the UFS LUN0 quad-boot EFI partition
 *     sda35 (win_esp) uses non-standard GPT Partition Type GUID
 *     C12A7328-F81F-11D2-BA4B-00A0C93BC93B (byte [13] = 0x3B instead of 0x3E),
 *     and the physical UFS GPT table must NEVER be modified on flash.
 *   - Windows ntoskrnl!SiGetSystemPartition / bcd.dll!BiGetSystemPartition
 *     (invoked by windeploy.exe, oobe\setup.exe, spbcd.dll, bcdedit, mountvol /s,
 *     reagentc, and Windows Update) checks that the firmware boot partition
 *     reports standard PARTITION_SYSTEM_GUID (C12A7328-F81F-11D2-BA4B-00A0C93EC93B),
 *     failing with STATUS_SYSTEM_DEVICE_NOT_FOUND (0xC0000452) otherwise.
 *   - Loaded at BOOT_START (Start=0) as a DiskDrive UpperFilter positioned
 *     immediately below partmgr.sys (UpperFilters = ["BixiEspFix", "partmgr"]),
 *     this driver virtualizes 0x3B -> 0x3E (with valid IEEE 802.3 GPT CRC-32s)
 *     purely in NonPaged RAM when partmgr reads GPT metadata, and absorbs any
 *     GPT metadata writes in RAM so 0 bytes ever touch physical UFS GPT LBAs.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#include "bixi_wdm_min.h"

#define BIXI_ESP_POOL_TAG                   0x46707345UL /* 'EspF' */

#define IOCTL_DISK_GET_DRIVE_GEOMETRY       0x00070000UL
#define IOCTL_DISK_SET_DRIVE_LAYOUT         0x0007C010UL
#define IOCTL_DISK_GET_PARTITION_INFO_EX    0x00070048UL
#define IOCTL_DISK_SET_PARTITION_INFO_EX    0x0007C04CUL
#define IOCTL_DISK_GET_DRIVE_LAYOUT_EX      0x00070050UL
#define IOCTL_DISK_SET_DRIVE_LAYOUT_EX      0x0007C054UL
#define IOCTL_DISK_CREATE_DISK              0x0007C058UL
#define IOCTL_DISK_DELETE_DRIVE_LAYOUT      0x0007C100UL

#define PARTITION_STYLE_GPT                 1UL

/* C12A7328-F81F-11D2-BA4B-00A0C93BC93B (bixi non-standard win_esp Type GUID) */
static const uint8_t kBixiNonStdEspGuid[16] = {
    0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11,
    0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3B, 0xC9, 0x3B
};

/* C12A7328-F81F-11D2-BA4B-00A0C93EC93B (UEFI Spec standard PARTITION_SYSTEM_GUID) */
static const uint8_t kStandardEspGuid[16] = {
    0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11,
    0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B
};

typedef struct _BIXI_DISK_GEOMETRY {
    LARGE_INTEGER Cylinders;            /* +0x00 */
    ULONG         MediaType;            /* +0x08 */
    ULONG         TracksPerCylinder;    /* +0x0C */
    ULONG         SectorsPerTrack;      /* +0x10 */
    ULONG         BytesPerSector;       /* +0x14 */
} BIXI_DISK_GEOMETRY;

typedef struct _BIXI_PART_INFO_GPT {
    uint8_t       PartitionType[16];    /* +0x00 */
    uint8_t       PartitionId[16];      /* +0x10 */
    uint64_t      Attributes;           /* +0x20 */
    WCHAR         Name[36];             /* +0x28..0x6F */
} BIXI_PART_INFO_GPT;

typedef struct _BIXI_PARTITION_INFORMATION_EX {
    ULONG         PartitionStyle;       /* +0x00 */
    ULONG         Pad0;                 /* +0x04 */
    LARGE_INTEGER StartingOffset;       /* +0x08 */
    LARGE_INTEGER PartitionLength;      /* +0x10 */
    ULONG         PartitionNumber;      /* +0x18 */
    BOOLEAN       RewritePartition;     /* +0x1C */
    BOOLEAN       IsServicePartition;   /* +0x1D */
    UCHAR         Pad1[2];              /* +0x1E */
    union {
        BIXI_PART_INFO_GPT Gpt;         /* +0x20..0x8F */
        UCHAR              RawUnion[0x70];
    };
} BIXI_PARTITION_INFORMATION_EX;

typedef struct _BIXI_DRIVE_LAYOUT_INFORMATION_EX {
    ULONG                         PartitionStyle; /* +0x00 */
    ULONG                         PartitionCount; /* +0x04 */
    UCHAR                         GptOrMbrHdr[0x28]; /* +0x08..0x2F */
    BIXI_PARTITION_INFORMATION_EX PartitionEntry[1]; /* +0x30 */
} BIXI_DRIVE_LAYOUT_INFORMATION_EX;

_Static_assert(sizeof(BIXI_DISK_GEOMETRY) == 0x18, "BIXI_DISK_GEOMETRY size");
_Static_assert(sizeof(BIXI_PARTITION_INFORMATION_EX) == 0x90, "PARTITION_INFORMATION_EX size");
_Static_assert(offsetof(BIXI_PARTITION_INFORMATION_EX, Gpt) == 0x20, "PARTITION_INFORMATION_EX.Gpt offset");
_Static_assert(offsetof(BIXI_DRIVE_LAYOUT_INFORMATION_EX, PartitionEntry) == 0x30, "DRIVE_LAYOUT_INFORMATION_EX.PartitionEntry offset");

typedef struct _BIXI_ESP_EXT {
    PDEVICE_OBJECT LowerDevice;
    KSPIN_LOCK     ShadowLock;
    BOOLEAN        Active;
    uint32_t       SectorSize;
    uint64_t       FirstUsableOff;
    uint64_t       LastUsableEnd;

    uint64_t       PrimaryHdrOff;
    uint64_t       PrimaryHdrLen;
    uint8_t       *PrimaryHdrBuf;

    uint64_t       PrimaryArrOff;
    uint64_t       PrimaryArrLen;
    uint8_t       *PrimaryArrBuf;

    uint64_t       BackupArrOff;
    uint64_t       BackupArrLen;
    uint8_t       *BackupArrBuf;

    uint64_t       BackupHdrOff;
    uint64_t       BackupHdrLen;
    uint8_t       *BackupHdrBuf;
} BIXI_ESP_EXT;

static inline void BixiMemZero(void *dst, size_t n) {
    volatile uint8_t *p = (volatile uint8_t *)dst;
    while (n--) {
        *p++ = 0;
    }
}

static inline void BixiMemCopy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) {
        *d++ = *s++;
    }
}

static inline BOOLEAN BixiMemEq16(const uint8_t a[16], const uint8_t b[16]) {
    uint8_t diff = 0;
    for (unsigned i = 0; i < 16; i++) {
        diff |= (uint8_t)(a[i] ^ b[i]);
    }
    return (BOOLEAN)(diff == 0);
}

static inline uint32_t BixiReadLe32(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static inline uint64_t BixiReadLe64(const uint8_t *p) {
    return (uint64_t)BixiReadLe32(p) | ((uint64_t)BixiReadLe32(p + 4) << 32);
}

static inline void BixiWriteLe32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

/* Standard IEEE 802.3 CRC-32 (reflected polynomial 0xEDB88320) per UEFI Spec 5.3 */
static uint32_t BixiCrc32(const uint8_t *data, size_t len) {
    uint32_t crc = 0xFFFFFFFFU;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint32_t)data[i];
        for (unsigned bit = 0; bit < 8; bit++) {
            uint32_t mask = (uint32_t)-(int32_t)(crc & 1U);
            crc = (crc >> 1) ^ (0xEDB88320U & mask);
        }
    }
    return ~crc;
}

static VOID BixiEspFreeShadow(BIXI_ESP_EXT *ext) {
    ext->Active = FALSE;
    if (ext->PrimaryHdrBuf != NULL) {
        ExFreePoolWithTag(ext->PrimaryHdrBuf, BIXI_ESP_POOL_TAG);
        ext->PrimaryHdrBuf = NULL;
    }
    if (ext->PrimaryArrBuf != NULL) {
        ExFreePoolWithTag(ext->PrimaryArrBuf, BIXI_ESP_POOL_TAG);
        ext->PrimaryArrBuf = NULL;
    }
    if (ext->BackupArrBuf != NULL) {
        ExFreePoolWithTag(ext->BackupArrBuf, BIXI_ESP_POOL_TAG);
        ext->BackupArrBuf = NULL;
    }
    if (ext->BackupHdrBuf != NULL) {
        ExFreePoolWithTag(ext->BackupHdrBuf, BIXI_ESP_POOL_TAG);
        ext->BackupHdrBuf = NULL;
    }
    ext->PrimaryHdrOff = ext->PrimaryHdrLen = 0;
    ext->PrimaryArrOff = ext->PrimaryArrLen = 0;
    ext->BackupArrOff  = ext->BackupArrLen  = 0;
    ext->BackupHdrOff  = ext->BackupHdrLen  = 0;
    ext->FirstUsableOff = ext->LastUsableEnd = 0;
}

static NTSTATUS BixiSyncReadDisk(
    PDEVICE_OBJECT LowerDev,
    uint64_t       ByteOffset,
    PVOID          Buffer,
    ULONG          Length)
{
    KEVENT ev;
    IO_STATUS_BLOCK iosb;
    LARGE_INTEGER off;

    BixiMemZero(&iosb, sizeof(iosb));
    off.QuadPart = (LONGLONG)ByteOffset;
    KeInitializeEvent(&ev, NotificationEvent, FALSE);

    PIRP irp = IoBuildSynchronousFsdRequest(
        IRP_MJ_READ, LowerDev, Buffer, Length, &off, &ev, &iosb);
    if (irp == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    IoGetNextIrpStackLocation(irp)->Flags |= SL_OVERRIDE_VERIFY_VOLUME;

    NTSTATUS st = IoCallDriver(LowerDev, irp);
    if (st == STATUS_PENDING) {
        KeWaitForSingleObject(&ev, Executive, KernelMode, FALSE, NULL);
        st = iosb.Status;
    }
    if (!NT_SUCCESS(st) || iosb.Information < (ULONG_PTR)Length) {
        return NT_SUCCESS(st) ? STATUS_UNSUCCESSFUL : st;
    }
    return STATUS_SUCCESS;
}

static uint32_t BixiQuerySectorSize(PDEVICE_OBJECT LowerDev) {
    KEVENT ev;
    IO_STATUS_BLOCK iosb;
    BIXI_DISK_GEOMETRY geom;

    BixiMemZero(&iosb, sizeof(iosb));
    BixiMemZero(&geom, sizeof(geom));
    KeInitializeEvent(&ev, NotificationEvent, FALSE);

    PIRP irp = IoBuildDeviceIoControlRequest(
        IOCTL_DISK_GET_DRIVE_GEOMETRY,
        LowerDev,
        NULL,
        0,
        &geom,
        sizeof(geom),
        FALSE,
        &ev,
        &iosb);
    if (irp == NULL) {
        return 0;
    }
    IoGetNextIrpStackLocation(irp)->Flags |= SL_OVERRIDE_VERIFY_VOLUME;

    NTSTATUS st = IoCallDriver(LowerDev, irp);
    if (st == STATUS_PENDING) {
        KeWaitForSingleObject(&ev, Executive, KernelMode, FALSE, NULL);
        st = iosb.Status;
    }
    if (NT_SUCCESS(st) && (geom.BytesPerSector == 4096U || geom.BytesPerSector == 512U)) {
        return geom.BytesPerSector;
    }
    return 0;
}

static BOOLEAN BixiIsEfiPartMagic(const uint8_t *p) {
    return (BOOLEAN)(p[0] == 'E' && p[1] == 'F' && p[2] == 'I' && p[3] == ' ' &&
                     p[4] == 'P' && p[5] == 'A' && p[6] == 'R' && p[7] == 'T');
}

static VOID BixiTryVirtualizeDiskWithSector(BIXI_ESP_EXT *ext, uint32_t sec_sz) {
    ULONG hdr_alloc = (sec_sz >= 4096U) ? sec_sz : 4096U;
    uint8_t *pri_hdr = (uint8_t *)ExAllocatePoolWithTag(NonPagedPoolNx, hdr_alloc, BIXI_ESP_POOL_TAG);
    if (pri_hdr == NULL) {
        return;
    }
    BixiMemZero(pri_hdr, hdr_alloc);

    if (!NT_SUCCESS(BixiSyncReadDisk(ext->LowerDevice, (uint64_t)sec_sz, pri_hdr, sec_sz)) ||
        !BixiIsEfiPartMagic(pri_hdr))
    {
        ExFreePoolWithTag(pri_hdr, BIXI_ESP_POOL_TAG);
        return;
    }

    uint32_t hdr_sz     = BixiReadLe32(pri_hdr + 12);
    uint64_t my_lba     = BixiReadLe64(pri_hdr + 24);
    uint64_t alt_lba    = BixiReadLe64(pri_hdr + 32);
    uint64_t first_use  = BixiReadLe64(pri_hdr + 40);
    uint64_t last_use   = BixiReadLe64(pri_hdr + 48);
    uint64_t entry_lba  = BixiReadLe64(pri_hdr + 72);
    uint32_t num_ent    = BixiReadLe32(pri_hdr + 80);
    uint32_t ent_sz     = BixiReadLe32(pri_hdr + 84);

    if (hdr_sz < 92U || hdr_sz > sec_sz || my_lba != 1ULL ||
        entry_lba < 2ULL || num_ent == 0U || num_ent > 1024U ||
        ent_sz < 128U || ent_sz > 1024U || (ent_sz & 7U) != 0U ||
        first_use <= entry_lba || last_use <= first_use)
    {
        ExFreePoolWithTag(pri_hdr, BIXI_ESP_POOL_TAG);
        return;
    }

    uint64_t raw_arr_bytes = (uint64_t)num_ent * (uint64_t)ent_sz;
    uint64_t arr_read_bytes = ((raw_arr_bytes + (uint64_t)sec_sz - 1ULL) / (uint64_t)sec_sz) * (uint64_t)sec_sz;
    if (arr_read_bytes == 0ULL || arr_read_bytes > (256ULL * 1024ULL)) {
        ExFreePoolWithTag(pri_hdr, BIXI_ESP_POOL_TAG);
        return;
    }

    ULONG arr_alloc = (arr_read_bytes >= 4096ULL) ? (ULONG)arr_read_bytes : 4096UL;
    uint8_t *pri_arr = (uint8_t *)ExAllocatePoolWithTag(NonPagedPoolNx, arr_alloc, BIXI_ESP_POOL_TAG);
    if (pri_arr == NULL) {
        ExFreePoolWithTag(pri_hdr, BIXI_ESP_POOL_TAG);
        return;
    }
    BixiMemZero(pri_arr, arr_alloc);

    if (!NT_SUCCESS(BixiSyncReadDisk(
            ext->LowerDevice, entry_lba * (uint64_t)sec_sz, pri_arr, (ULONG)arr_read_bytes)))
    {
        ExFreePoolWithTag(pri_arr, BIXI_ESP_POOL_TAG);
        ExFreePoolWithTag(pri_hdr, BIXI_ESP_POOL_TAG);
        return;
    }

    uint32_t patched = 0;
    for (uint32_t i = 0; i < num_ent; i++) {
        uint8_t *ent = pri_arr + ((size_t)i * (size_t)ent_sz);
        if (BixiMemEq16(ent, kBixiNonStdEspGuid)) {
            BixiMemCopy(ent, kStandardEspGuid, 16);
            patched++;
        }
    }

    if (patched == 0U) {
        /* Not UFS LUN0 (or no non-standard win_esp partition): zero-overhead passthrough */
        ExFreePoolWithTag(pri_arr, BIXI_ESP_POOL_TAG);
        ExFreePoolWithTag(pri_hdr, BIXI_ESP_POOL_TAG);
        return;
    }

    uint32_t new_arr_crc = BixiCrc32(pri_arr, (size_t)raw_arr_bytes);
    BixiWriteLe32(pri_hdr + 88, new_arr_crc);
    BixiWriteLe32(pri_hdr + 16, 0U);
    uint32_t new_pri_hdr_crc = BixiCrc32(pri_hdr, (size_t)hdr_sz);
    BixiWriteLe32(pri_hdr + 16, new_pri_hdr_crc);

    uint8_t *bak_arr = (uint8_t *)ExAllocatePoolWithTag(NonPagedPoolNx, arr_alloc, BIXI_ESP_POOL_TAG);
    if (bak_arr != NULL) {
        BixiMemCopy(bak_arr, pri_arr, arr_alloc);
    }

    uint8_t *bak_hdr = NULL;
    uint64_t bak_arr_off = 0;
    uint64_t bak_arr_len = 0;
    uint64_t bak_hdr_off = 0;
    uint64_t bak_hdr_len = 0;

    if (alt_lba > last_use && bak_arr != NULL) {
        bak_hdr = (uint8_t *)ExAllocatePoolWithTag(NonPagedPoolNx, hdr_alloc, BIXI_ESP_POOL_TAG);
        if (bak_hdr != NULL) {
            BixiMemZero(bak_hdr, hdr_alloc);
            if (NT_SUCCESS(BixiSyncReadDisk(
                    ext->LowerDevice, alt_lba * (uint64_t)sec_sz, bak_hdr, sec_sz)) &&
                BixiIsEfiPartMagic(bak_hdr))
            {
                uint32_t bhdr_sz    = BixiReadLe32(bak_hdr + 12);
                uint64_t bentry_lba = BixiReadLe64(bak_hdr + 72);
                if (bhdr_sz >= 92U && bhdr_sz <= sec_sz && bentry_lba > last_use && bentry_lba < alt_lba) {
                    BixiWriteLe32(bak_hdr + 88, new_arr_crc);
                    BixiWriteLe32(bak_hdr + 16, 0U);
                    uint32_t b_crc = BixiCrc32(bak_hdr, (size_t)bhdr_sz);
                    BixiWriteLe32(bak_hdr + 16, b_crc);

                    bak_arr_off = bentry_lba * (uint64_t)sec_sz;
                    bak_arr_len = arr_read_bytes;
                    bak_hdr_off = alt_lba * (uint64_t)sec_sz;
                    bak_hdr_len = (uint64_t)sec_sz;
                } else {
                    ExFreePoolWithTag(bak_hdr, BIXI_ESP_POOL_TAG);
                    bak_hdr = NULL;
                }
            } else {
                ExFreePoolWithTag(bak_hdr, BIXI_ESP_POOL_TAG);
                bak_hdr = NULL;
            }
        }
    }

    if (bak_hdr == NULL && bak_arr != NULL) {
        ExFreePoolWithTag(bak_arr, BIXI_ESP_POOL_TAG);
        bak_arr = NULL;
    }

    ext->SectorSize     = sec_sz;
    ext->FirstUsableOff = first_use * (uint64_t)sec_sz;
    ext->LastUsableEnd  = (last_use + 1ULL) * (uint64_t)sec_sz;

    ext->PrimaryHdrOff  = (uint64_t)sec_sz;
    ext->PrimaryHdrLen  = (uint64_t)sec_sz;
    ext->PrimaryHdrBuf  = pri_hdr;

    ext->PrimaryArrOff  = entry_lba * (uint64_t)sec_sz;
    ext->PrimaryArrLen  = arr_read_bytes;
    ext->PrimaryArrBuf  = pri_arr;

    ext->BackupArrOff   = bak_arr_off;
    ext->BackupArrLen   = bak_arr_len;
    ext->BackupArrBuf   = bak_arr;

    ext->BackupHdrOff   = bak_hdr_off;
    ext->BackupHdrLen   = bak_hdr_len;
    ext->BackupHdrBuf   = bak_hdr;

    ext->Active = TRUE;
    DbgPrint("[BixiEspFix] Virtualized %u win_esp GPT entry(s) in RAM (sec=%u first=0x%llx lastEnd=0x%llx)\n",
             patched, sec_sz, (unsigned long long)ext->FirstUsableOff, (unsigned long long)ext->LastUsableEnd);
}

static VOID BixiEspInspectAndVirtualizeGpt(BIXI_ESP_EXT *ext) {
    BixiEspFreeShadow(ext);

    uint32_t sec_sz = BixiQuerySectorSize(ext->LowerDevice);
    if (sec_sz != 0U) {
        BixiTryVirtualizeDiskWithSector(ext, sec_sz);
        return;
    }

    BixiTryVirtualizeDiskWithSector(ext, 4096U);
    if (!ext->Active) {
        BixiTryVirtualizeDiskWithSector(ext, 512U);
    }
}

static VOID BixiOverlayOneRegion(
    uint64_t       req_off,
    uint8_t       *buf_va,
    uint64_t       buf_len,
    uint64_t       reg_off,
    uint64_t       reg_len,
    const uint8_t *reg_buf)
{
    if (reg_buf == NULL || reg_len == 0ULL || buf_len == 0ULL) {
        return;
    }
    uint64_t req_end = req_off + buf_len;
    uint64_t reg_end = reg_off + reg_len;
    uint64_t lo = (req_off > reg_off) ? req_off : reg_off;
    uint64_t hi = (req_end < reg_end) ? req_end : reg_end;
    if (lo < hi) {
        BixiMemCopy(
            buf_va + (size_t)(lo - req_off),
            reg_buf + (size_t)(lo - reg_off),
            (size_t)(hi - lo));
    }
}

static VOID BixiAbsorbOneRegion(
    uint64_t       req_off,
    const uint8_t *buf_va,
    uint64_t       buf_len,
    uint64_t       reg_off,
    uint64_t       reg_len,
    uint8_t       *reg_buf)
{
    if (reg_buf == NULL || reg_len == 0ULL || buf_len == 0ULL) {
        return;
    }
    uint64_t req_end = req_off + buf_len;
    uint64_t reg_end = reg_off + reg_len;
    uint64_t lo = (req_off > reg_off) ? req_off : reg_off;
    uint64_t hi = (req_end < reg_end) ? req_end : reg_end;
    if (lo < hi) {
        BixiMemCopy(
            reg_buf + (size_t)(lo - reg_off),
            buf_va + (size_t)(lo - req_off),
            (size_t)(hi - lo));
    }
}

static VOID BixiOverlayShadowSlice(BIXI_ESP_EXT *ext, uint64_t disk_off, uint8_t *va, uint64_t len) {
    BixiOverlayOneRegion(disk_off, va, len, ext->PrimaryHdrOff, ext->PrimaryHdrLen, ext->PrimaryHdrBuf);
    BixiOverlayOneRegion(disk_off, va, len, ext->PrimaryArrOff, ext->PrimaryArrLen, ext->PrimaryArrBuf);
    BixiOverlayOneRegion(disk_off, va, len, ext->BackupArrOff,  ext->BackupArrLen,  ext->BackupArrBuf);
    BixiOverlayOneRegion(disk_off, va, len, ext->BackupHdrOff,  ext->BackupHdrLen,  ext->BackupHdrBuf);
}

static VOID BixiAbsorbShadowSlice(BIXI_ESP_EXT *ext, uint64_t disk_off, const uint8_t *va, uint64_t len) {
    BixiAbsorbOneRegion(disk_off, va, len, ext->PrimaryHdrOff, ext->PrimaryHdrLen, ext->PrimaryHdrBuf);
    BixiAbsorbOneRegion(disk_off, va, len, ext->PrimaryArrOff, ext->PrimaryArrLen, ext->PrimaryArrBuf);
    BixiAbsorbOneRegion(disk_off, va, len, ext->BackupArrOff,  ext->BackupArrLen,  ext->BackupArrBuf);
    BixiAbsorbOneRegion(disk_off, va, len, ext->BackupHdrOff,  ext->BackupHdrLen,  ext->BackupHdrBuf);
}

static NTSTATUS BixiEspReadComplete(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID Context) {
    UNREFERENCED_PARAMETER(DeviceObject);
    BIXI_ESP_EXT *ext = (BIXI_ESP_EXT *)Context;

    if (Irp->PendingReturned) {
        IoMarkIrpPending(Irp);
    }
    if (!NT_SUCCESS(Irp->IoStatus.Status) || Irp->IoStatus.Information == 0 || !ext->Active) {
        return STATUS_SUCCESS;
    }

    PIO_STACK_LOCATION cur = IoGetCurrentIrpStackLocation(Irp);
    if (cur->Parameters.Read.ByteOffset.QuadPart < 0) {
        return STATUS_SUCCESS;
    }
    uint64_t req_off = (uint64_t)cur->Parameters.Read.ByteOffset.QuadPart;
    uint64_t xfer    = (uint64_t)Irp->IoStatus.Information;

    KIRQL oldIrql = KeAcquireSpinLockRaiseToDpc(&ext->ShadowLock);
    if (Irp->MdlAddress != NULL) {
        uint64_t cur_off = 0;
        for (PMDL m = (PMDL)Irp->MdlAddress; m != NULL && cur_off < xfer; m = m->Next) {
            uint8_t *va = (uint8_t *)BixiGetSystemAddressForMdlSafe(m);
            if (va == NULL) {
                break;
            }
            uint64_t chunk = (uint64_t)m->ByteCount;
            if (cur_off + chunk > xfer) {
                chunk = xfer - cur_off;
            }
            BixiOverlayShadowSlice(ext, req_off + cur_off, va, chunk);
            cur_off += chunk;
        }
    } else if (Irp->AssociatedIrp.SystemBuffer != NULL) {
        BixiOverlayShadowSlice(ext, req_off, (uint8_t *)Irp->AssociatedIrp.SystemBuffer, xfer);
    }
    KeReleaseSpinLock(&ext->ShadowLock, oldIrql);

    return STATUS_SUCCESS;
}

static NTSTATUS BixiEspDispatchRead(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
    BIXI_ESP_EXT *ext = (BIXI_ESP_EXT *)DeviceObject->DeviceExtension;
    if (!ext->Active) {
        IoSkipCurrentIrpStackLocation(Irp);
        return IoCallDriver(ext->LowerDevice, Irp);
    }

    PIO_STACK_LOCATION cur = IoGetCurrentIrpStackLocation(Irp);
    ULONG len = cur->Parameters.Read.Length;
    LONGLONG signed_off = cur->Parameters.Read.ByteOffset.QuadPart;
    if (len == 0UL || signed_off < 0) {
        IoSkipCurrentIrpStackLocation(Irp);
        return IoCallDriver(ext->LowerDevice, Irp);
    }

    uint64_t off = (uint64_t)signed_off;
    uint64_t end = off + (uint64_t)len;

    /* Fast path: 100% of partition/filesystem I/O lies strictly inside [FirstUsableOff, LastUsableEnd) */
    if (end >= off && off >= ext->FirstUsableOff && end <= ext->LastUsableEnd) {
        IoSkipCurrentIrpStackLocation(Irp);
        return IoCallDriver(ext->LowerDevice, Irp);
    }

    IoCopyCurrentIrpStackLocationToNext(Irp);
    IoSetCompletionRoutine(Irp, BixiEspReadComplete, ext, TRUE, FALSE, FALSE);
    return IoCallDriver(ext->LowerDevice, Irp);
}

static NTSTATUS BixiEspDispatchWrite(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
    BIXI_ESP_EXT *ext = (BIXI_ESP_EXT *)DeviceObject->DeviceExtension;
    if (!ext->Active) {
        IoSkipCurrentIrpStackLocation(Irp);
        return IoCallDriver(ext->LowerDevice, Irp);
    }

    PIO_STACK_LOCATION cur = IoGetCurrentIrpStackLocation(Irp);
    ULONG len = cur->Parameters.Write.Length;
    LONGLONG signed_off = cur->Parameters.Write.ByteOffset.QuadPart;
    if (len == 0UL || signed_off < 0) {
        IoSkipCurrentIrpStackLocation(Irp);
        return IoCallDriver(ext->LowerDevice, Irp);
    }

    uint64_t off = (uint64_t)signed_off;
    uint64_t end = off + (uint64_t)len;

    /* Fast path: normal partition/filesystem writes inside [FirstUsableOff, LastUsableEnd) */
    if (end >= off && off >= ext->FirstUsableOff && end <= ext->LastUsableEnd) {
        IoSkipCurrentIrpStackLocation(Irp);
        return IoCallDriver(ext->LowerDevice, Irp);
    }

    /* Block malformed writes straddling across GPT metadata / usable partition boundary */
    if (end < off ||
        (off < ext->FirstUsableOff && end > ext->FirstUsableOff) ||
        (off < ext->LastUsableEnd  && end > ext->LastUsableEnd))
    {
        Irp->IoStatus.Status = STATUS_MEDIA_WRITE_PROTECTED;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_MEDIA_WRITE_PROTECTED;
    }

    /*
     * BL-Lock Physical GPT Protection:
     * Never write Protective MBR, Primary GPT, or Backup GPT sectors to physical UFS LUN0!
     * Absorb metadata updates (e.g. VDS/partmgr toggling GPT attribute flags) purely in RAM.
     */
    KIRQL oldIrql = KeAcquireSpinLockRaiseToDpc(&ext->ShadowLock);
    if (Irp->MdlAddress != NULL) {
        uint64_t cur_off = 0;
        uint64_t total = (uint64_t)len;
        for (PMDL m = (PMDL)Irp->MdlAddress; m != NULL && cur_off < total; m = m->Next) {
            const uint8_t *va = (const uint8_t *)BixiGetSystemAddressForMdlSafe(m);
            if (va == NULL) {
                break;
            }
            uint64_t chunk = (uint64_t)m->ByteCount;
            if (cur_off + chunk > total) {
                chunk = total - cur_off;
            }
            BixiAbsorbShadowSlice(ext, off + cur_off, va, chunk);
            cur_off += chunk;
        }
    } else if (Irp->AssociatedIrp.SystemBuffer != NULL) {
        BixiAbsorbShadowSlice(ext, off, (const uint8_t *)Irp->AssociatedIrp.SystemBuffer, (uint64_t)len);
    }
    KeReleaseSpinLock(&ext->ShadowLock, oldIrql);

    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = (ULONG_PTR)len;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS BixiEspIoCtlComplete(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID Context) {
    UNREFERENCED_PARAMETER(DeviceObject);
    UNREFERENCED_PARAMETER(Context);

    if (Irp->PendingReturned) {
        IoMarkIrpPending(Irp);
    }
    if (!NT_SUCCESS(Irp->IoStatus.Status) || Irp->AssociatedIrp.SystemBuffer == NULL) {
        return STATUS_SUCCESS;
    }

    PIO_STACK_LOCATION cur = IoGetCurrentIrpStackLocation(Irp);
    ULONG code = cur->Parameters.DeviceIoControl.IoControlCode;
    ULONG_PTR info = Irp->IoStatus.Information;

    if (code == IOCTL_DISK_GET_PARTITION_INFO_EX && info >= sizeof(BIXI_PARTITION_INFORMATION_EX)) {
        BIXI_PARTITION_INFORMATION_EX *pi = (BIXI_PARTITION_INFORMATION_EX *)Irp->AssociatedIrp.SystemBuffer;
        if (pi->PartitionStyle == PARTITION_STYLE_GPT &&
            BixiMemEq16(pi->Gpt.PartitionType, kBixiNonStdEspGuid))
        {
            BixiMemCopy(pi->Gpt.PartitionType, kStandardEspGuid, 16);
        }
    } else if (code == IOCTL_DISK_GET_DRIVE_LAYOUT_EX &&
               info >= offsetof(BIXI_DRIVE_LAYOUT_INFORMATION_EX, PartitionEntry))
    {
        BIXI_DRIVE_LAYOUT_INFORMATION_EX *dl = (BIXI_DRIVE_LAYOUT_INFORMATION_EX *)Irp->AssociatedIrp.SystemBuffer;
        if (dl->PartitionStyle == PARTITION_STYLE_GPT) {
            ULONG_PTR avail = (info - offsetof(BIXI_DRIVE_LAYOUT_INFORMATION_EX, PartitionEntry)) /
                              sizeof(BIXI_PARTITION_INFORMATION_EX);
            ULONG count = dl->PartitionCount;
            if ((ULONG_PTR)count > avail) {
                count = (ULONG)avail;
            }
            for (ULONG i = 0; i < count; i++) {
                if (dl->PartitionEntry[i].PartitionStyle == PARTITION_STYLE_GPT &&
                    BixiMemEq16(dl->PartitionEntry[i].Gpt.PartitionType, kBixiNonStdEspGuid))
                {
                    BixiMemCopy(dl->PartitionEntry[i].Gpt.PartitionType, kStandardEspGuid, 16);
                }
            }
        }
    }

    return STATUS_SUCCESS;
}

static NTSTATUS BixiEspDispatchIoCtl(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
    BIXI_ESP_EXT *ext = (BIXI_ESP_EXT *)DeviceObject->DeviceExtension;
    if (!ext->Active) {
        IoSkipCurrentIrpStackLocation(Irp);
        return IoCallDriver(ext->LowerDevice, Irp);
    }

    PIO_STACK_LOCATION cur = IoGetCurrentIrpStackLocation(Irp);
    ULONG code = cur->Parameters.DeviceIoControl.IoControlCode;

    if (code == IOCTL_DISK_GET_PARTITION_INFO_EX || code == IOCTL_DISK_GET_DRIVE_LAYOUT_EX) {
        IoCopyCurrentIrpStackLocationToNext(Irp);
        IoSetCompletionRoutine(Irp, BixiEspIoCtlComplete, ext, TRUE, FALSE, FALSE);
        return IoCallDriver(ext->LowerDevice, Irp);
    }

    if (code == IOCTL_DISK_SET_DRIVE_LAYOUT ||
        code == IOCTL_DISK_SET_DRIVE_LAYOUT_EX ||
        code == IOCTL_DISK_SET_PARTITION_INFO_EX)
    {
        /*
         * Absorb VDS/partmgr/Setup partition attribute updates (e.g. toggling
         * GPT_BASIC_DATA_ATTRIBUTE_NO_DRIVE_LETTER on win_esp) with STATUS_SUCCESS
         * without forwarding to disk.sys, ensuring 0 bytes ever touch physical UFS GPT.
         */
        Irp->IoStatus.Status = STATUS_SUCCESS;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_SUCCESS;
    }

    if (code == IOCTL_DISK_CREATE_DISK ||
        code == IOCTL_DISK_DELETE_DRIVE_LAYOUT)
    {
        Irp->IoStatus.Status = STATUS_MEDIA_WRITE_PROTECTED;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_MEDIA_WRITE_PROTECTED;
    }

    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(ext->LowerDevice, Irp);
}

static NTSTATUS BixiEspSyncCompleteSignal(PDEVICE_OBJECT DeviceObject, PIRP Irp, PVOID Context) {
    UNREFERENCED_PARAMETER(DeviceObject);
    UNREFERENCED_PARAMETER(Irp);
    KeSetEvent((PKEVENT)Context, IO_NO_INCREMENT, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

static NTSTATUS BixiEspForwardIrpSync(PDEVICE_OBJECT LowerDev, PIRP Irp) {
    KEVENT ev;
    KeInitializeEvent(&ev, NotificationEvent, FALSE);
    IoCopyCurrentIrpStackLocationToNext(Irp);
    IoSetCompletionRoutine(Irp, BixiEspSyncCompleteSignal, &ev, TRUE, TRUE, TRUE);
    NTSTATUS st = IoCallDriver(LowerDev, Irp);
    if (st == STATUS_PENDING) {
        KeWaitForSingleObject(&ev, Executive, KernelMode, FALSE, NULL);
        st = Irp->IoStatus.Status;
    }
    return st;
}

static NTSTATUS BixiEspDispatchPnp(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
    BIXI_ESP_EXT *ext = (BIXI_ESP_EXT *)DeviceObject->DeviceExtension;
    PIO_STACK_LOCATION cur = IoGetCurrentIrpStackLocation(Irp);
    UCHAR minor = cur->MinorFunction;

    if (minor == IRP_MN_START_DEVICE) {
        NTSTATUS st = BixiEspForwardIrpSync(ext->LowerDevice, Irp);
        if (NT_SUCCESS(st)) {
            BixiEspInspectAndVirtualizeGpt(ext);
        }
        Irp->IoStatus.Status = st;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return st;
    }

    if (minor == IRP_MN_DEVICE_USAGE_NOTIFICATION) {
        /* Mirror DO_POWER_PAGABLE changes when paging/crashdump files attach to Disk 0 */
        if (ext->LowerDevice == NULL || (ext->LowerDevice->Flags & DO_POWER_PAGABLE)) {
            DeviceObject->Flags |= DO_POWER_PAGABLE;
        }
        NTSTATUS st = BixiEspForwardIrpSync(ext->LowerDevice, Irp);
        if (!(ext->LowerDevice->Flags & DO_POWER_PAGABLE)) {
            DeviceObject->Flags &= ~DO_POWER_PAGABLE;
        } else {
            DeviceObject->Flags |= DO_POWER_PAGABLE;
        }
        Irp->IoStatus.Status = st;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return st;
    }

    if (minor == IRP_MN_REMOVE_DEVICE) {
        BixiEspFreeShadow(ext);
        IoSkipCurrentIrpStackLocation(Irp);
        NTSTATUS st = IoCallDriver(ext->LowerDevice, Irp);
        IoDetachDevice(ext->LowerDevice);
        IoDeleteDevice(DeviceObject);
        return st;
    }

    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(ext->LowerDevice, Irp);
}

static NTSTATUS BixiEspDispatchPower(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
    BIXI_ESP_EXT *ext = (BIXI_ESP_EXT *)DeviceObject->DeviceExtension;
    PoStartNextPowerIrp(Irp);
    IoSkipCurrentIrpStackLocation(Irp);
    return PoCallDriver(ext->LowerDevice, Irp);
}

static NTSTATUS BixiEspDispatchPassThrough(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
    BIXI_ESP_EXT *ext = (BIXI_ESP_EXT *)DeviceObject->DeviceExtension;
    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(ext->LowerDevice, Irp);
}

static NTSTATUS BixiEspAddDevice(PDRIVER_OBJECT DriverObject, PDEVICE_OBJECT PhysicalDeviceObject) {
    PDEVICE_OBJECT filterDev = NULL;
    NTSTATUS st = IoCreateDevice(
        DriverObject,
        sizeof(BIXI_ESP_EXT),
        NULL,
        FILE_DEVICE_DISK,
        FILE_DEVICE_SECURE_OPEN,
        FALSE,
        &filterDev);
    if (!NT_SUCCESS(st) || filterDev == NULL) {
        return NT_SUCCESS(st) ? STATUS_INSUFFICIENT_RESOURCES : st;
    }

    BIXI_ESP_EXT *ext = (BIXI_ESP_EXT *)filterDev->DeviceExtension;
    BixiMemZero(ext, sizeof(*ext));
    KeInitializeSpinLock(&ext->ShadowLock);

    ext->LowerDevice = IoAttachDeviceToDeviceStack(filterDev, PhysicalDeviceObject);
    if (ext->LowerDevice == NULL) {
        IoDeleteDevice(filterDev);
        return STATUS_NO_SUCH_DEVICE;
    }

    filterDev->Flags |= (ext->LowerDevice->Flags & (DO_DIRECT_IO | DO_BUFFERED_IO | DO_POWER_PAGABLE));
    filterDev->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath) {
    UNREFERENCED_PARAMETER(RegistryPath);

    for (unsigned i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; i++) {
        DriverObject->MajorFunction[i] = BixiEspDispatchPassThrough;
    }
    DriverObject->MajorFunction[IRP_MJ_READ]           = BixiEspDispatchRead;
    DriverObject->MajorFunction[IRP_MJ_WRITE]          = BixiEspDispatchWrite;
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = BixiEspDispatchIoCtl;
    DriverObject->MajorFunction[IRP_MJ_PNP]            = BixiEspDispatchPnp;
    DriverObject->MajorFunction[IRP_MJ_POWER]          = BixiEspDispatchPower;

    DriverObject->DriverExtension->AddDevice = BixiEspAddDevice;
    return STATUS_SUCCESS;
}

/* Force non-empty .reloc base relocation directory for Windows ARM64 loader */
void *volatile g_BixiEspFixRelocAnchor = (void *)&DriverEntry;
