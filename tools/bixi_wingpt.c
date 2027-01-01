/*
 * bixi-wingpt: Read-only GPT partition inspector for Xiaomi MIX Flip 2 (bixi).
 *
 * Verifies win_esp (EFI System Partition) and win_os (Microsoft Basic Data)
 * on UFS LUN0 (/dev/block/sda) without modifying a single byte on disk, and
 * emits raw 16-byte GUID hex values for UEFI BCD configuration.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const uint8_t kEspTypeGuid[16] = {
    0x28, 0x73, 0x2a, 0xc1, 0x1f, 0xf8, 0xd2, 0x11,
    0xba, 0x4b, 0x00, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b
};

/* bixi-ios bixi_gpt_carve.c GUID_EFI_SYSTEM (...00A0C93BC93B, byte 13 = 0x3b) */
static const uint8_t kBixiCarveEspTypeGuid[16] = {
    0x28, 0x73, 0x2a, 0xc1, 0x1f, 0xf8, 0xd2, 0x11,
    0xba, 0x4b, 0x00, 0xa0, 0xc9, 0x3b, 0xc9, 0x3b
};

static const uint8_t kBasicDataTypeGuid[16] = {
    0xa2, 0xa0, 0xd0, 0xeb, 0xe5, 0xb9, 0x33, 0x44,
    0x87, 0xc0, 0x68, 0xb6, 0xb7, 0x26, 0x99, 0xc7
};

static uint32_t rd32le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd64le(const uint8_t *p) {
    return (uint64_t)rd32le(p) | ((uint64_t)rd32le(p + 4) << 32);
}

static void hex16(const uint8_t g[16], char out[33]) {
    static const char kHex[] = "0123456789abcdef";
    for (int i = 0; i < 16; i++) {
        out[i * 2]     = kHex[(g[i] >> 4) & 0xF];
        out[i * 2 + 1] = kHex[g[i] & 0xF];
    }
    out[32] = '\0';
}

static void decode_utf16le_ascii(const uint8_t *raw, size_t max_chars, char *out) {
    size_t pos = 0;
    for (size_t i = 0; i < max_chars; i++) {
        uint16_t ch = (uint16_t)raw[i * 2] | ((uint16_t)raw[i * 2 + 1] << 8);
        if (ch == 0) break;
        out[pos++] = (ch < 0x80) ? (char)ch : '?';
    }
    out[pos] = '\0';
}

int main(int argc, char **argv) {
    if (argc != 3 || strcmp(argv[1], "inspect") != 0) {
        fprintf(stderr, "Usage: %s inspect <lun0_block_dev>\n", argv[0]);
        return 2;
    }

    int fd = open(argv[2], O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "[ERROR] open('%s') failed: %s\n", argv[2], strerror(errno));
        return 1;
    }

    uint8_t hdr[4096];
    uint32_t sec_sz = 0;
    const uint32_t candidates[2] = { 4096U, 512U };
    for (int i = 0; i < 2; i++) {
        if (pread(fd, hdr, candidates[i], (off_t)candidates[i]) == (ssize_t)candidates[i] &&
            memcmp(hdr, "EFI PART", 8) == 0) {
            sec_sz = candidates[i];
            break;
        }
    }
    if (sec_sz == 0) {
        fprintf(stderr, "[ERROR] No valid GPT header found at LBA 1 (4096B or 512B) on %s\n", argv[2]);
        close(fd);
        return 1;
    }

    uint8_t disk_guid[16];
    memcpy(disk_guid, hdr + 0x38, 16);
    uint64_t entry_lba = rd64le(hdr + 0x48);
    uint32_t entry_cnt = rd32le(hdr + 0x50);
    uint32_t entry_sz  = rd32le(hdr + 0x54);
    if (entry_cnt == 0 || entry_cnt > 256 || entry_sz < 128 || entry_sz > 512) {
        fprintf(stderr, "[ERROR] Unexpected GPT entry table (cnt=%u, sz=%u)\n", entry_cnt, entry_sz);
        close(fd);
        return 1;
    }

    size_t tbl_bytes = (size_t)entry_cnt * (size_t)entry_sz;
    uint8_t *tbl = (uint8_t *)malloc(tbl_bytes);
    if (!tbl || pread(fd, tbl, tbl_bytes, (off_t)(entry_lba * sec_sz)) != (ssize_t)tbl_bytes) {
        fprintf(stderr, "[ERROR] Failed reading GPT entry array\n");
        free(tbl);
        close(fd);
        return 1;
    }
    close(fd);

    int esp_idx = -1, os_idx = -1;
    uint8_t esp_guid[16] = {0}, os_guid[16] = {0};
    uint64_t esp_bytes = 0, os_bytes = 0;

    for (uint32_t i = 0; i < entry_cnt; i++) {
        const uint8_t *e = tbl + (size_t)i * entry_sz;
        int all_zero = 1;
        for (int z = 0; z < 16; z++) {
            if (e[z] != 0) { all_zero = 0; break; }
        }
        if (all_zero) continue;

        uint64_t first_lba = rd64le(e + 0x20);
        uint64_t last_lba  = rd64le(e + 0x28);
        if (last_lba < first_lba) continue;
        uint64_t p_bytes = (last_lba - first_lba + 1ULL) * (uint64_t)sec_sz;

        char name[40];
        decode_utf16le_ascii(e + 0x38, 36, name);

        if (strcmp(name, "win_esp") == 0) {
            if (memcmp(e, kEspTypeGuid, 16) != 0 &&
                memcmp(e, kBixiCarveEspTypeGuid, 16) != 0) {
                char bad_hex[33];
                hex16(e, bad_hex);
                fprintf(stderr, "[ERROR] win_esp has unexpected type GUID (raw=%s)!\n", bad_hex);
                free(tbl);
                return 1;
            }
            esp_idx = (int)(i + 1);
            memcpy(esp_guid, e + 0x10, 16);
            esp_bytes = p_bytes;
        } else if (strcmp(name, "win_os") == 0) {
            if (memcmp(e, kBasicDataTypeGuid, 16) != 0) {
                fprintf(stderr, "[ERROR] win_os type GUID is not Microsoft Basic Data!\n");
                free(tbl);
                return 1;
            }
            os_idx = (int)(i + 1);
            memcpy(os_guid, e + 0x10, 16);
            os_bytes = p_bytes;
        }
    }
    free(tbl);

    if (esp_idx < 0 || os_idx < 0) {
        fprintf(stderr, "[ERROR] Missing required partition(s): win_esp=%d win_os=%d\n", esp_idx, os_idx);
        return 1;
    }
    if (esp_bytes < (128ULL << 20) || esp_bytes > (2048ULL << 20)) {
        fprintf(stderr, "[ERROR] win_esp size out of expected range: %" PRIu64 " bytes\n", esp_bytes);
        return 1;
    }
    if (os_bytes < (20ULL << 30)) {
        fprintf(stderr, "[ERROR] win_os size too small (<20 GiB): %" PRIu64 " bytes\n", os_bytes);
        return 1;
    }

    char d_hex[33], e_hex[33], o_hex[33];
    hex16(disk_guid, d_hex);
    hex16(esp_guid, e_hex);
    hex16(os_guid, o_hex);

    printf("SECTOR_SIZE=%u\n", sec_sz);
    printf("DISK_GUID_RAW=%s\n", d_hex);
    printf("WIN_ESP_INDEX=%d\n", esp_idx);
    printf("WIN_ESP_GUID_RAW=%s\n", e_hex);
    printf("WIN_ESP_BYTES=%" PRIu64 "\n", esp_bytes);
    printf("WIN_ESP_MIB=%" PRIu64 "\n", esp_bytes >> 20);
    printf("WIN_OS_INDEX=%d\n", os_idx);
    printf("WIN_OS_GUID_RAW=%s\n", o_hex);
    printf("WIN_OS_BYTES=%" PRIu64 "\n", os_bytes);
    printf("WIN_OS_GIB=%" PRIu64 "\n", os_bytes >> 30);
    return 0;
}
