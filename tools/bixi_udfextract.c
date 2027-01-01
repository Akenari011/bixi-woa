/*
 * bixi-udfextract: Zero-loop-mount >4 GiB UDF 1.02..2.60 Windows 11 ISO extractor
 * for Android / HyperOS ARM64 root shells (linked statically with libudfread 1.1.2).
 *
 * Background:
 *   - Official Microsoft Windows 11 ARM64 ISOs (>4 GiB, oscdimg -u2 -udfver102)
 *     are ISO-9660 + UDF 1.02 bridge images where the ISO-9660 tree contains only
 *     a 1-line README.TXT stub ("This disc contains a UDF file system..."), while
 *     the real >4 GiB multi-extent sources/install.wim (or install.esd) lives in
 *     the ECMA-167 / UDF filesystem.
 *   - libarchive (bsdtar) parses only the ISO-9660 bridge header and misses UDF.
 *   - Android /sdcard MediaProvider FUSE + cross-FS copy_file_range() can corrupt
 *     streams >2 GiB, and libudfread's block-granular udfread_file_lba() rounds
 *     every extent up to 2048 bytes.
 *   - This utility reads exact ECMA-167 byte-level extent descriptors via pure
 *     64-bit pread() + sequential write() (zero copy_file_range, zero loop mount,
 *     zero kernel UDF module, zero iconv/locale dependencies).
 *
 * Usage:
 *   bixi-udfextract extract-install <Win11_Arm64.iso> <dest_install.wim>
 *     Exit codes:
 *       0 : Successfully extracted sources/install.wim or sources/install.esd
 *       2 : Input file is not a UDF volume (caller may fall back to ISO-9660 bsdtar)
 *       1 : Fatal error (missing sources/install.{wim,esd}, insufficient space, I/O error)
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64

#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <unistd.h>

#include "udfread.h"

#define STREAM_BUF_BYTES (8U * 1024U * 1024U)

/* Exported by build_phone_tools.sh patch on libudfread udfread.c */
struct bixi_udf_extent {
    uint64_t phys_byte_off;
    uint32_t byte_len;
    uint8_t  extent_type;
};

extern int bixi_udfread_is_inline(UDFFILE *p);
extern uint32_t bixi_udfread_num_extents(UDFFILE *p);
extern int bixi_udfread_get_extent(UDFFILE *p, uint32_t idx, struct bixi_udf_extent *out);

enum {
    BIXI_UDF_EXTENT_NORMAL        = 0,
    BIXI_UDF_EXTENT_NOT_RECORDED  = 1,
    BIXI_UDF_EXTENT_NOT_ALLOCATED = 2,
};

static int write_all(int fd, const uint8_t *buf, size_t len) {
    while (len > 0) {
        ssize_t n = write(fd, buf, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) {
            errno = EIO;
            return -1;
        }
        buf += (size_t)n;
        len -= (size_t)n;
    }
    return 0;
}

static int pread_exact_to_fd(int in_fd, uint64_t in_off, int out_fd, uint8_t *buf,
                             uint64_t total, uint64_t *written, uint64_t fsz, int *next_pct) {
    while (total > 0) {
        size_t want = total > (uint64_t)STREAM_BUF_BYTES ? (size_t)STREAM_BUF_BYTES : (size_t)total;
        ssize_t got = pread(in_fd, buf, want, (off_t)in_off);
        if (got < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (got == 0) {
            /* Unexpected EOF inside ISO before UDF extent completed */
            errno = EPIPE;
            return -1;
        }
        if (write_all(out_fd, buf, (size_t)got) != 0) {
            return -1;
        }
        in_off   += (uint64_t)got;
        total    -= (uint64_t)got;
        *written += (uint64_t)got;

        int pct = (int)(((*written) * 100ULL) / fsz);
        if (pct >= *next_pct) {
            printf("  [UDF] 已提取 %d%% (%llu / %llu MiB)\n",
                   pct,
                   (unsigned long long)((*written) / (1024ULL * 1024ULL)),
                   (unsigned long long)(fsz / (1024ULL * 1024ULL)));
            fflush(stdout);
            while (*next_pct <= pct) *next_pct += 20;
        }
    }
    return 0;
}

static int write_zeros_to_fd(int out_fd, uint8_t *buf, uint64_t total,
                             uint64_t *written, uint64_t fsz, int *next_pct) {
    size_t zcap = total > (uint64_t)STREAM_BUF_BYTES ? (size_t)STREAM_BUF_BYTES : (size_t)total;
    memset(buf, 0, zcap);
    while (total > 0) {
        size_t want = total > (uint64_t)zcap ? zcap : (size_t)total;
        if (write_all(out_fd, buf, want) != 0) {
            return -1;
        }
        total    -= (uint64_t)want;
        *written += (uint64_t)want;

        int pct = (int)(((*written) * 100ULL) / fsz);
        if (pct >= *next_pct) {
            printf("  [UDF] 已提取 %d%% (%llu / %llu MiB)\n",
                   pct,
                   (unsigned long long)((*written) / (1024ULL * 1024ULL)),
                   (unsigned long long)(fsz / (1024ULL * 1024ULL)));
            fflush(stdout);
            while (*next_pct <= pct) *next_pct += 20;
        }
    }
    return 0;
}

static int check_dest_free_space(const char *dest_path, uint64_t need_bytes) {
    char *dup = strdup(dest_path);
    if (!dup) return 0;
    const char *dir = dirname(dup);
    struct statvfs vfs;
    if (statvfs(dir, &vfs) == 0 && vfs.f_frsize > 0) {
        uint64_t avail = (uint64_t)vfs.f_bavail * (uint64_t)vfs.f_frsize;
        uint64_t reserve = 256ULL * 1024ULL * 1024ULL;
        if (avail < need_bytes + reserve) {
            fprintf(stderr,
                    "[ERROR] %s 剩余空间不足: 需要 %llu MiB (+256 MiB 余量)，当前可用 %llu MiB\n",
                    dir,
                    (unsigned long long)(need_bytes / (1024ULL * 1024ULL)),
                    (unsigned long long)(avail / (1024ULL * 1024ULL)));
            free(dup);
            return -1;
        }
    }
    free(dup);
    return 0;
}

static int extract_install_image(const char *iso_path, const char *dest_path) {
    udfread *udf = udfread_init();
    if (!udf) {
        fprintf(stderr, "[ERROR] udfread_init() failed\n");
        return 1;
    }

    if (udfread_open(udf, iso_path) < 0) {
        udfread_close(udf);
        return 2; /* Not a UDF volume -> allow ISO-9660 fallback */
    }

    UDFDIR *root = udfread_opendir(udf, "/");
    if (!root) {
        fprintf(stderr, "[ERROR] Failed to open UDF root directory in %s\n", iso_path);
        udfread_close(udf);
        return 1;
    }

    char sources_name[256] = {0};
    struct udfread_dirent ent;
    while (udfread_readdir(root, &ent) != NULL) {
        if (ent.d_type == UDF_DT_DIR && ent.d_name && strcasecmp(ent.d_name, "sources") == 0) {
            snprintf(sources_name, sizeof(sources_name), "%s", ent.d_name);
            break;
        }
    }

    if (sources_name[0] == '\0') {
        fprintf(stderr, "[ERROR] UDF ISO (%s) 中未找到 /sources 目录\n", iso_path);
        udfread_closedir(root);
        udfread_close(udf);
        return 1;
    }

    UDFDIR *sdir = udfread_opendir_at(root, sources_name);
    udfread_closedir(root);
    if (!sdir) {
        fprintf(stderr, "[ERROR] 无法打开 UDF 目录 /%s\n", sources_name);
        udfread_close(udf);
        return 1;
    }

    char target_name[256] = {0};
    int found_swm = 0;
    while (udfread_readdir(sdir, &ent) != NULL) {
        if (ent.d_type != UDF_DT_REG || !ent.d_name) continue;
        if (strcasecmp(ent.d_name, "install.wim") == 0) {
            snprintf(target_name, sizeof(target_name), "%s", ent.d_name);
            break; /* Prefer install.wim if present */
        }
        if (strcasecmp(ent.d_name, "install.esd") == 0 && target_name[0] == '\0') {
            snprintf(target_name, sizeof(target_name), "%s", ent.d_name);
        }
        if (strcasecmp(ent.d_name, "install.swm") == 0) {
            found_swm = 1;
        }
    }

    if (target_name[0] == '\0') {
        if (found_swm) {
            fprintf(stderr, "[ERROR] 检测到分卷镜像 /%s/install.swm，请提供标准单文件 Win11 ISO 或合并后的 install.wim\n",
                    sources_name);
        } else {
            fprintf(stderr, "[ERROR] UDF ISO (/%s) 中未找到 install.wim 或 install.esd\n", sources_name);
        }
        udfread_closedir(sdir);
        udfread_close(udf);
        return 1;
    }

    UDFFILE *uf = udfread_file_openat(sdir, target_name);
    udfread_closedir(sdir);
    if (!uf) {
        fprintf(stderr, "[ERROR] 无法打开 UDF 文件 /%s/%s\n", sources_name, target_name);
        udfread_close(udf);
        return 1;
    }

    int64_t fsz_signed = udfread_file_size(uf);
    if (fsz_signed <= 64) {
        fprintf(stderr, "[ERROR] UDF 文件 /%s/%s 大小异常 (%lld bytes)\n",
                sources_name, target_name, (long long)fsz_signed);
        udfread_file_close(uf);
        udfread_close(udf);
        return 1;
    }
    uint64_t fsz = (uint64_t)fsz_signed;

    /* Remove any stale partial extraction first so statvfs sees accurate free space */
    unlink(dest_path);

    if (check_dest_free_space(dest_path, fsz) != 0) {
        udfread_file_close(uf);
        udfread_close(udf);
        return 1;
    }

    int in_fd = open(iso_path, O_RDONLY);
    if (in_fd < 0) {
        fprintf(stderr, "[ERROR] open('%s') failed: %s\n", iso_path, strerror(errno));
        udfread_file_close(uf);
        udfread_close(udf);
        return 1;
    }

    struct stat iso_st;
    if (fstat(in_fd, &iso_st) != 0 || iso_st.st_size <= 0) {
        fprintf(stderr, "[ERROR] fstat('%s') failed\n", iso_path);
        close(in_fd);
        udfread_file_close(uf);
        udfread_close(udf);
        return 1;
    }
    uint64_t iso_bytes = (uint64_t)iso_st.st_size;

    int out_fd = open(dest_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out_fd < 0) {
        fprintf(stderr, "[ERROR] open('%s') failed: %s\n", dest_path, strerror(errno));
        close(in_fd);
        udfread_file_close(uf);
        udfread_close(udf);
        return 1;
    }

    uint8_t *buf = (uint8_t *)malloc(STREAM_BUF_BYTES);
    if (!buf) {
        fprintf(stderr, "[ERROR] Out of memory allocating 8 MiB stream buffer\n");
        close(out_fd);
        close(in_fd);
        udfread_file_close(uf);
        udfread_close(udf);
        return 1;
    }

    const char *vol_id = udfread_get_volume_id(udf);
    printf("  [UDF] 已识别 UDF 卷 '%s' -> /%s/%s (%llu MiB, ISO=%llu 字节)，开始精确流式提取...\n",
           vol_id ? vol_id : "UDF",
           sources_name,
           target_name,
           (unsigned long long)(fsz / (1024ULL * 1024ULL)),
           (unsigned long long)iso_bytes);
    fflush(stdout);

    uint64_t written = 0;
    int next_pct = 20;
    int rc = 0;
    int is_inline = bixi_udfread_is_inline(uf);

    if (is_inline == 1) {
        if (udfread_file_seek(uf, 0, UDF_SEEK_SET) < 0) {
            fprintf(stderr, "[ERROR] udfread_file_seek(0) failed on inline file\n");
            rc = 1;
        } else {
            while (written < fsz) {
                uint64_t rem = fsz - written;
                size_t want = rem > (uint64_t)STREAM_BUF_BYTES ? (size_t)STREAM_BUF_BYTES : (size_t)rem;
                ssize_t got = udfread_file_read(uf, buf, want);
                if (got <= 0 || write_all(out_fd, buf, (size_t)got) != 0) {
                    fprintf(stderr, "[ERROR] inline udfread_file_read/write failed @ +%llu\n",
                            (unsigned long long)written);
                    rc = 1;
                    break;
                }
                written += (uint64_t)got;
            }
        }
    } else if (is_inline == 0) {
        uint32_t num_ext = bixi_udfread_num_extents(uf);
        if (num_ext == 0) {
            fprintf(stderr, "[ERROR] UDF 文件 /%s/%s 没有任何 Allocation Descriptor!\n",
                    sources_name, target_name);
            rc = 1;
        } else {
            printf("  [UDF] Extent 映射表: 共 %u 段 (纯 pread64 字节级精确拼接，已禁用 copy_file_range)\n",
                   num_ext);
            for (uint32_t i = 0; i < num_ext && written < fsz; i++) {
                struct bixi_udf_extent ext;
                if (bixi_udfread_get_extent(uf, i, &ext) != 0) {
                    fprintf(stderr, "[ERROR] 读取 UDF Extent[%u] 元数据失败\n", i);
                    rc = 1;
                    break;
                }
                if (ext.byte_len == 0) {
                    continue;
                }
                uint64_t rem  = fsz - written;
                uint64_t take = (uint64_t)ext.byte_len > rem ? rem : (uint64_t)ext.byte_len;
                if (i < 16 || i + 1 == num_ext || (ext.byte_len % UDF_BLOCK_SIZE) != 0) {
                    printf("    Extent[%u]: off=0x%llx (+%llu MiB) len=%u B (type=%u%s)\n",
                           i,
                           (unsigned long long)ext.phys_byte_off,
                           (unsigned long long)(written / (1024ULL * 1024ULL)),
                           ext.byte_len,
                           (unsigned)ext.extent_type,
                           (ext.byte_len % UDF_BLOCK_SIZE) != 0 ? ", non-2K-aligned" : "");
                    fflush(stdout);
                }

                if (ext.extent_type == BIXI_UDF_EXTENT_NORMAL) {
                    if (ext.phys_byte_off + take > iso_bytes) {
                        fprintf(stderr,
                                "[ERROR] ISO 文件不完整/被截断: Extent[%u] 需要读取至 %llu 字节，但 ISO 仅有 %llu 字节！\n",
                                i,
                                (unsigned long long)(ext.phys_byte_off + take),
                                (unsigned long long)iso_bytes);
                        rc = 1;
                        break;
                    }
                    if (pread_exact_to_fd(in_fd, ext.phys_byte_off, out_fd, buf,
                                          take, &written, fsz, &next_pct) != 0) {
                        fprintf(stderr, "[ERROR] pread/write Extent[%u] 失败 @ +%llu B: %s\n",
                                i, (unsigned long long)written, strerror(errno));
                        rc = 1;
                        break;
                    }
                } else if (ext.extent_type == BIXI_UDF_EXTENT_NOT_RECORDED ||
                           ext.extent_type == BIXI_UDF_EXTENT_NOT_ALLOCATED) {
                    if (write_zeros_to_fd(out_fd, buf, take, &written, fsz, &next_pct) != 0) {
                        fprintf(stderr, "[ERROR] zero-fill Extent[%u] 失败 @ +%llu B: %s\n",
                                i, (unsigned long long)written, strerror(errno));
                        rc = 1;
                        break;
                    }
                } else {
                    fprintf(stderr, "[ERROR] 不支持的 UDF Extent[%u] 类型: extent_type=%u\n",
                            i, (unsigned)ext.extent_type);
                    rc = 1;
                    break;
                }
            }

            if (rc == 0 && written < fsz) {
                uint64_t tail_zeros = fsz - written;
                fprintf(stderr, "[WARN] UDF AD 总长度小于文件逻辑大小，末尾补零 %llu 字节\n",
                        (unsigned long long)tail_zeros);
                if (write_zeros_to_fd(out_fd, buf, tail_zeros, &written, fsz, &next_pct) != 0) {
                    rc = 1;
                }
            }
        }
    } else {
        fprintf(stderr, "[ERROR] bixi_udfread_is_inline() failed\n");
        rc = 1;
    }

    free(buf);
    if (rc == 0) {
        if (fsync(out_fd) != 0) {
            fprintf(stderr, "[ERROR] fsync('%s') failed: %s\n", dest_path, strerror(errno));
            rc = 1;
        }
    }
    close(out_fd);
    close(in_fd);
    udfread_file_close(uf);
    udfread_close(udf);

    if (rc != 0) {
        unlink(dest_path);
        return 1;
    }

    /* Sanity-check extracted WIM/ESD size and signature ("MSWIM\0\0\0" or "WLPWM\0\0\0") */
    struct stat out_st;
    if (stat(dest_path, &out_st) != 0 || (uint64_t)out_st.st_size != fsz) {
        fprintf(stderr, "[ERROR] 提取出的文件长度不匹配: 预期 %llu B，实际 %lld B\n",
                (unsigned long long)fsz,
                (long long)(stat(dest_path, &out_st) == 0 ? out_st.st_size : -1));
        unlink(dest_path);
        return 1;
    }

    int vfd = open(dest_path, O_RDONLY);
    uint8_t sig[8] = {0};
    if (vfd < 0 || read(vfd, sig, 8) != 8) {
        if (vfd >= 0) close(vfd);
        fprintf(stderr, "[ERROR] 无法回读提取出的镜像头部: %s\n", dest_path);
        unlink(dest_path);
        return 1;
    }
    close(vfd);

    if (memcmp(sig, "MSWIM\0\0\0", 8) != 0 && memcmp(sig, "WLPWM\0\0\0", 8) != 0) {
        fprintf(stderr, "[ERROR] 提取出的 /%s/%s 不是有效 WIM/ESD 镜像 (magic=%02x%02x%02x%02x%02x%02x%02x%02x)\n",
                sources_name, target_name,
                sig[0], sig[1], sig[2], sig[3], sig[4], sig[5], sig[6], sig[7]);
        unlink(dest_path);
        return 1;
    }

    printf("  [OK] UDF 提取完成: /%s/%s -> %s (%llu 字节)\n",
           sources_name, target_name, dest_path, (unsigned long long)fsz);
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 4 && strcmp(argv[1], "extract-install") == 0) {
        return extract_install_image(argv[2], argv[3]);
    }
    fprintf(stderr, "Usage: %s extract-install <Win11_Arm64.iso> <dest_install.wim>\n", argv[0]);
    return 1;
}
