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
 *   - This utility parses the UDF volume directly in userspace (zero loop device,
 *     zero kernel UDF module, zero iconv/locale dependencies) and streams
 *     sources/install.{wim,esd} using in-kernel copy_file_range() when supported.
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
#define MAX_RUN_BLOCKS   (STREAM_BUF_BYTES / UDF_BLOCK_SIZE)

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

static int pread_to_fd(int in_fd, off_t in_off, int out_fd, uint8_t *buf, size_t total) {
    while (total > 0) {
        size_t want = total > STREAM_BUF_BYTES ? STREAM_BUF_BYTES : total;
        ssize_t got = pread(in_fd, buf, want, in_off);
        if (got < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (got == 0) {
            errno = EIO;
            return -1;
        }
        if (write_all(out_fd, buf, (size_t)got) != 0) {
            return -1;
        }
        in_off += got;
        total  -= (size_t)got;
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
    printf("  [UDF] 已识别 UDF 卷 '%s' -> /%s/%s (%llu MiB)，开始高速流式提取...\n",
           vol_id ? vol_id : "UDF",
           sources_name,
           target_name,
           (unsigned long long)(fsz / (1024ULL * 1024ULL)));
    fflush(stdout);

    uint32_t total_blocks = (uint32_t)((fsz + UDF_BLOCK_SIZE - 1ULL) / UDF_BLOCK_SIZE);
    uint32_t cur_blk = 0;
    uint64_t written = 0;
    int use_cfr = 1;
    int next_pct = 20;
    int rc = 0;

    while (cur_blk < total_blocks) {
        uint32_t start_lba = udfread_file_lba(uf, cur_blk);
        if (start_lba != 0) {
            uint32_t run_blks = 1;
            while (run_blks < MAX_RUN_BLOCKS && (cur_blk + run_blks) < total_blocks) {
                uint32_t nlba = udfread_file_lba(uf, cur_blk + run_blks);
                if (nlba != start_lba + run_blks) break;
                run_blks++;
            }

            uint64_t remain = fsz - written;
            uint64_t run_bytes64 = (uint64_t)run_blks * UDF_BLOCK_SIZE;
            if (run_bytes64 > remain) run_bytes64 = remain;
            size_t run_bytes = (size_t)run_bytes64;
            off_t in_off = (off_t)start_lba * (off_t)UDF_BLOCK_SIZE;

            size_t copied = 0;
            while (use_cfr && copied < run_bytes) {
                off_t src_pos = in_off + (off_t)copied;
                off_t dst_pos = (off_t)(written + copied);
                ssize_t n = copy_file_range(in_fd, &src_pos, out_fd, &dst_pos, run_bytes - copied, 0);
                if (n <= 0) {
                    if (n < 0 && errno == EINTR) continue;
                    use_cfr = 0;
                    break;
                }
                copied += (size_t)n;
            }

            if (copied < run_bytes) {
                if (lseek(out_fd, (off_t)(written + copied), SEEK_SET) < 0 ||
                    pread_to_fd(in_fd, in_off + (off_t)copied, out_fd, buf, run_bytes - copied) != 0) {
                    fprintf(stderr, "[ERROR] 提取写入失败 @ +%llu B: %s\n",
                            (unsigned long long)(written + copied), strerror(errno));
                    rc = 1;
                    break;
                }
            }

            written += run_bytes;
            cur_blk += run_blks;
        } else {
            /* Inline or unrecorded sparse block fallback via libudfread stream API */
            uint64_t remain = fsz - written;
            size_t want = remain > UDF_BLOCK_SIZE ? UDF_BLOCK_SIZE : (size_t)remain;
            if (udfread_file_seek(uf, (int64_t)written, UDF_SEEK_SET) < 0) {
                fprintf(stderr, "[ERROR] udfread_file_seek failed @ %llu\n", (unsigned long long)written);
                rc = 1;
                break;
            }
            ssize_t got = udfread_file_read(uf, buf, want);
            if (got != (ssize_t)want) {
                fprintf(stderr, "[ERROR] udfread_file_read failed @ %llu (got %zd/%zu)\n",
                        (unsigned long long)written, got, want);
                rc = 1;
                break;
            }
            if (lseek(out_fd, (off_t)written, SEEK_SET) < 0 ||
                write_all(out_fd, buf, want) != 0) {
                fprintf(stderr, "[ERROR] write failed @ %llu: %s\n",
                        (unsigned long long)written, strerror(errno));
                rc = 1;
                break;
            }
            written += want;
            cur_blk += 1;
        }

        int pct = (int)((written * 100ULL) / fsz);
        if (pct >= next_pct) {
            printf("  [UDF] 已提取 %d%% (%llu / %llu MiB)\n",
                   pct,
                   (unsigned long long)(written / (1024ULL * 1024ULL)),
                   (unsigned long long)(fsz / (1024ULL * 1024ULL)));
            fflush(stdout);
            while (next_pct <= pct) next_pct += 20;
        }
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

    /* Sanity-check extracted WIM/ESD signature ("MSWIM\0\0\0" or "WLPWM\0\0\0") */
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
