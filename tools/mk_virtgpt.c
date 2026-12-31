/*
 * bixi-mkvirtgpt: Minimal zero-dependency 512-byte-sector Protective MBR + GPT
 * writer/verifier for staging a virtual EFI System Partition inside an unused
 * raw block region (e.g. rawdump + 1 MiB) without modifying the physical UFS GPT.
 *
 * Layout inside the virtual disk region [offset, offset + disk_bytes):
 *   LBA 0         : Protective MBR (0xEE partition covering entire virtual disk)
 *   LBA 1         : Primary GPT Header ("EFI PART", 512-byte sector, CRC32)
 *   LBA 2..33     : Primary GPT Partition Entries (128 x 128 B = 16 KiB)
 *   LBA 34..255   : Zeroed alignment gap (128 KiB aligned for UFS 4K blocks)
 *   LBA 256..N-257: Partition 1 — EFI System Partition ("BIXI_WINPE", FAT32)
 *   LBA N-33..N-2 : Backup GPT Partition Entries
 *   LBA N-1       : Backup GPT Header
 *
 * All partition boundaries are 128 KiB (4096-byte UFS block) aligned so
 * BixiWoaLoader can pass large aligned reads straight through to UFS BlockIo.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#define _FILE_OFFSET_BITS 64
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SECTOR_SIZE   512U
#define PART1_FIRST   256ULL           /* 128 KiB offset (4K-aligned) */
#define PART1_TAIL    256ULL           /* 128 KiB tail guard */
#define GPT_ENTRIES   128U
#define GPT_ENT_SIZE  128U
#define GPT_ENT_BYTES (GPT_ENTRIES * GPT_ENT_SIZE) /* 16384 B = 32 sectors */
#define GPT_ENT_LBAS  (GPT_ENT_BYTES / SECTOR_SIZE)

/* C12A7328-F81F-11D2-BA4B-00A0C93EC93B (EFI System Partition) */
static const uint8_t kEspTypeGuid[16] = {
  0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11,
  0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B
};

/* B1C12610-2505-4B1C-8A50-57494E504500 (bixi virtual disk GUID) */
static const uint8_t kDiskGuid[16] = {
  0x10, 0x26, 0xC1, 0xB1, 0x05, 0x25, 0x1C, 0x4B,
  0x8A, 0x50, 0x57, 0x49, 0x4E, 0x50, 0x45, 0x00
};

/* B1C12610-2505-4B1C-8A50-57494E504501 (bixi virtual ESP partition GUID) */
static const uint8_t kPart1Guid[16] = {
  0x10, 0x26, 0xC1, 0xB1, 0x05, 0x25, 0x1C, 0x4B,
  0x8A, 0x50, 0x57, 0x49, 0x4E, 0x50, 0x45, 0x01
};

static uint32_t crc32_ieee(const uint8_t *buf, size_t len) {
  uint32_t crc = 0xFFFFFFFFU;
  for (size_t i = 0; i < len; i++) {
    crc ^= buf[i];
    for (int b = 0; b < 8; b++) {
      crc = (crc >> 1) ^ (0xEDB88320U & (-(int32_t)(crc & 1U)));
    }
  }
  return ~crc;
}

static void put_le32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xFF);
  p[1] = (uint8_t)((v >> 8) & 0xFF);
  p[2] = (uint8_t)((v >> 16) & 0xFF);
  p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static void put_le64(uint8_t *p, uint64_t v) {
  put_le32(p, (uint32_t)(v & 0xFFFFFFFFULL));
  put_le32(p + 4, (uint32_t)(v >> 32));
}

static uint32_t get_le32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int pwrite_all(int fd, const void *buf, size_t len, off_t off) {
  const uint8_t *p = (const uint8_t *)buf;
  while (len > 0) {
    ssize_t n = pwrite(fd, p, len, off);
    if (n <= 0) return -1;
    p += n;
    off += n;
    len -= (size_t)n;
  }
  return 0;
}

static int pread_all(int fd, void *buf, size_t len, off_t off) {
  uint8_t *p = (uint8_t *)buf;
  while (len > 0) {
    ssize_t n = pread(fd, p, len, off);
    if (n <= 0) return -1;
    p += n;
    off += n;
    len -= (size_t)n;
  }
  return 0;
}

static void build_gpt_header(
    uint8_t *hdr, uint64_t my_lba, uint64_t alt_lba,
    uint64_t first_usable, uint64_t last_usable,
    uint64_t entries_lba, uint32_t entries_crc) {
  memset(hdr, 0, SECTOR_SIZE);
  memcpy(hdr, "EFI PART", 8);
  put_le32(hdr + 8, 0x00010000U);   /* Revision 1.0 */
  put_le32(hdr + 12, 92U);          /* HeaderSize */
  put_le32(hdr + 16, 0U);           /* HeaderCRC32 placeholder */
  put_le32(hdr + 20, 0U);           /* Reserved */
  put_le64(hdr + 24, my_lba);
  put_le64(hdr + 32, alt_lba);
  put_le64(hdr + 40, first_usable);
  put_le64(hdr + 48, last_usable);
  memcpy(hdr + 56, kDiskGuid, 16);
  put_le64(hdr + 72, entries_lba);
  put_le32(hdr + 80, GPT_ENTRIES);
  put_le32(hdr + 84, GPT_ENT_SIZE);
  put_le32(hdr + 88, entries_crc);
  put_le32(hdr + 16, crc32_ieee(hdr, 92));
}

int main(int argc, char **argv) {
  if (argc != 5) {
    fprintf(stderr, "Usage: %s <write-hdr|verify> <path> <offset_bytes> <disk_bytes>\n", argv[0]);
    return 2;
  }

  const char *mode = argv[1];
  const char *path = argv[2];
  uint64_t offset = strtoull(argv[3], NULL, 0);
  uint64_t disk_bytes = strtoull(argv[4], NULL, 0);

  if ((offset % 4096ULL) != 0 || (disk_bytes % 4096ULL) != 0) {
    fprintf(stderr, "ERROR: offset and disk_bytes must be multiples of 4096\n");
    return 2;
  }

  uint64_t total_lbas = disk_bytes / SECTOR_SIZE;
  if (total_lbas < 4096ULL) {
    fprintf(stderr, "ERROR: disk_bytes too small (%llu LBAs)\n", (unsigned long long)total_lbas);
    return 2;
  }

  uint64_t first_usable   = 34ULL;
  uint64_t last_usable    = total_lbas - 34ULL;
  uint64_t part1_first    = PART1_FIRST;
  uint64_t part1_last     = total_lbas - PART1_TAIL - 1ULL;
  uint64_t backup_hdr_lba = total_lbas - 1ULL;
  uint64_t backup_ent_lba = total_lbas - 1ULL - GPT_ENT_LBAS;

  if (strcmp(mode, "write-hdr") == 0) {
    int fd = open(path, O_RDWR);
    if (fd < 0) {
      perror("open");
      return 1;
    }

    uint8_t mbr[SECTOR_SIZE];
    memset(mbr, 0, sizeof(mbr));
    mbr[0x1BE + 0] = 0x00;
    mbr[0x1BE + 1] = 0x00;
    mbr[0x1BE + 2] = 0x02;
    mbr[0x1BE + 3] = 0x00;
    mbr[0x1BE + 4] = 0xEE; /* GPT Protective */
    mbr[0x1BE + 5] = 0xFF;
    mbr[0x1BE + 6] = 0xFF;
    mbr[0x1BE + 7] = 0xFF;
    put_le32(mbr + 0x1BE + 8, 1U);
    uint32_t mbr_sz = (total_lbas - 1ULL > 0xFFFFFFFFULL) ? 0xFFFFFFFFU : (uint32_t)(total_lbas - 1ULL);
    put_le32(mbr + 0x1BE + 12, mbr_sz);
    mbr[0x1FE] = 0x55;
    mbr[0x1FF] = 0xAA;

    uint8_t ents[GPT_ENT_BYTES];
    memset(ents, 0, sizeof(ents));
    memcpy(ents + 0, kEspTypeGuid, 16);
    memcpy(ents + 16, kPart1Guid, 16);
    put_le64(ents + 32, part1_first);
    put_le64(ents + 40, part1_last);
    put_le64(ents + 48, 0ULL);
    const char *label = "BIXI_WINPE";
    for (size_t i = 0; label[i] != '\0'; i++) {
      ents[56 + i * 2] = (uint8_t)label[i];
      ents[56 + i * 2 + 1] = 0;
    }
    uint32_t ent_crc = crc32_ieee(ents, sizeof(ents));

    uint8_t pri_hdr[SECTOR_SIZE];
    uint8_t bak_hdr[SECTOR_SIZE];
    build_gpt_header(pri_hdr, 1ULL, backup_hdr_lba, first_usable, last_usable, 2ULL, ent_crc);
    build_gpt_header(bak_hdr, backup_hdr_lba, 1ULL, first_usable, last_usable, backup_ent_lba, ent_crc);

    uint8_t zero4k[4096];
    memset(zero4k, 0, sizeof(zero4k));
    /* Clear head 128 KiB and tail 128 KiB before writing GPT structures */
    for (uint64_t off = 0; off < PART1_FIRST * SECTOR_SIZE; off += 4096ULL) {
      if (pwrite_all(fd, zero4k, sizeof(zero4k), (off_t)(offset + off)) != 0) {
        perror("pwrite head zero");
        close(fd);
        return 1;
      }
    }
    uint64_t tail_start = (total_lbas - PART1_TAIL) * SECTOR_SIZE;
    for (uint64_t off = tail_start; off < disk_bytes; off += 4096ULL) {
      if (pwrite_all(fd, zero4k, sizeof(zero4k), (off_t)(offset + off)) != 0) {
        perror("pwrite tail zero");
        close(fd);
        return 1;
      }
    }

    if (pwrite_all(fd, mbr, SECTOR_SIZE, (off_t)(offset + 0ULL * SECTOR_SIZE)) != 0 ||
        pwrite_all(fd, pri_hdr, SECTOR_SIZE, (off_t)(offset + 1ULL * SECTOR_SIZE)) != 0 ||
        pwrite_all(fd, ents, sizeof(ents), (off_t)(offset + 2ULL * SECTOR_SIZE)) != 0 ||
        pwrite_all(fd, ents, sizeof(ents), (off_t)(offset + backup_ent_lba * SECTOR_SIZE)) != 0 ||
        pwrite_all(fd, bak_hdr, SECTOR_SIZE, (off_t)(offset + backup_hdr_lba * SECTOR_SIZE)) != 0) {
      perror("pwrite gpt");
      close(fd);
      return 1;
    }

    fsync(fd);
    close(fd);
    printf("[OK] Wrote 512B-sector Virtual GPT @ offset=%llu total_lbas=%llu part1=[%llu..%llu] (%llu sectors / %llu bytes)\n",
           (unsigned long long)offset, (unsigned long long)total_lbas,
           (unsigned long long)part1_first, (unsigned long long)part1_last,
           (unsigned long long)(part1_last - part1_first + 1ULL),
           (unsigned long long)((part1_last - part1_first + 1ULL) * SECTOR_SIZE));
    return 0;
  }

  if (strcmp(mode, "verify") == 0) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
      perror("open");
      return 1;
    }
    uint8_t hdr[SECTOR_SIZE], bak[SECTOR_SIZE], ents[GPT_ENT_BYTES], vbr[SECTOR_SIZE];
    if (pread_all(fd, hdr, SECTOR_SIZE, (off_t)(offset + 1ULL * SECTOR_SIZE)) != 0 ||
        pread_all(fd, ents, sizeof(ents), (off_t)(offset + 2ULL * SECTOR_SIZE)) != 0 ||
        pread_all(fd, bak, SECTOR_SIZE, (off_t)(offset + backup_hdr_lba * SECTOR_SIZE)) != 0 ||
        pread_all(fd, vbr, SECTOR_SIZE, (off_t)(offset + part1_first * SECTOR_SIZE)) != 0) {
      perror("pread");
      close(fd);
      return 1;
    }
    close(fd);

    if (memcmp(hdr, "EFI PART", 8) != 0 || memcmp(bak, "EFI PART", 8) != 0) {
      fprintf(stderr, "FAIL: Missing EFI PART signature\n");
      return 1;
    }
    uint32_t saved_crc = get_le32(hdr + 16);
    put_le32(hdr + 16, 0);
    uint32_t calc_crc = crc32_ieee(hdr, 92);
    uint32_t ent_crc = crc32_ieee(ents, sizeof(ents));
    if (saved_crc != calc_crc || ent_crc != get_le32(hdr + 88)) {
      fprintf(stderr, "FAIL: GPT CRC32 mismatch\n");
      return 1;
    }
    if (vbr[510] != 0x55 || vbr[511] != 0xAA || memcmp(vbr + 82, "FAT32   ", 8) != 0) {
      fprintf(stderr, "FAIL: Partition 1 is not valid FAT32 (sig=%02x%02x, fs=%.8s)\n",
              vbr[510], vbr[511], (const char *)(vbr + 82));
      return 1;
    }
    printf("[VERIFIED] Primary+Backup GPT CRC32 OK | Part1 FAT32 label='%.11s'\n",
           (const char *)(vbr + 71));
    return 0;
  }

  fprintf(stderr, "Unknown mode: %s\n", mode);
  return 2;
}
