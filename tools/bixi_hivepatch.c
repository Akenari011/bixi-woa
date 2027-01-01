/*
 * bixi-hivepatch: Offline Windows Registry Hive patcher for bixi-woa (Android ARM64).
 *
 * Linked against libhivex (LGPL-2.1) with zero external runtime dependencies.
 * Subcommands:
 *   1. bixi-hivepatch patch-bcd <path/to/BCD>
 *        Sets AllowPrereleaseSignatures (16000049 = 0x01) and
 *        DisableIntegrityChecks (16000048 = 0x01) on the WinPE OS loader
 *        {7619dcc9-fafe-11d9-b411-000476eba25f} and Boot Manager
 *        {9dea862c-5cdd-4e70-acc1-f32b344d4795} objects.
 *   2. bixi-hivepatch inject-cert <path/to/SOFTWARE> <SHA1_THUMB_HEX> <path/to/regblob>
 *        Writes Microsoft\SystemCertificates\{ROOT,TrustedPublisher}\Certificates\<THUMB>\Blob
 *        (REG_BINARY) into an offline WinPE SOFTWARE hive so drvload trusts the test-signed driver.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#include <errno.h>
#include <hivex.h>
#include <iconv.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/*
 * Self-contained iconv implementation for static Android ARM64 builds.
 *
 * glibc's static iconv_open() attempts to load /usr/lib/.../gconv/ modules at
 * runtime for LATIN1 and UTF-16LE, which fails on Android where /usr/lib/gconv
 * does not exist (causing libhivex node name decoding to return NULL).
 * Providing iconv_open/iconv/iconv_close directly in this translation unit
 * satisfies libhivex's four conversion pairs (UTF-8 <-> LATIN1, UTF-8 <-> UTF-16LE)
 * purely in memory with zero external gconv dependencies.
 */
enum {
    BIXI_IC_UTF8_TO_LATIN1  = 1,
    BIXI_IC_LATIN1_TO_UTF8  = 2,
    BIXI_IC_UTF8_TO_UTF16LE = 3,
    BIXI_IC_UTF16LE_TO_UTF8 = 4,
};

static int is_enc_utf8(const char *s) {
    return strcasecmp(s, "UTF-8") == 0 || strcasecmp(s, "UTF8") == 0;
}

static int is_enc_latin1(const char *s) {
    return strcasecmp(s, "LATIN1") == 0 || strcasecmp(s, "ISO-8859-1") == 0 ||
           strcasecmp(s, "ISO8859-1") == 0;
}

static int is_enc_utf16le(const char *s) {
    return strcasecmp(s, "UTF-16LE") == 0 || strcasecmp(s, "UTF16LE") == 0;
}

iconv_t iconv_open(const char *tocode, const char *fromcode) {
    if (!tocode || !fromcode) {
        errno = EINVAL;
        return (iconv_t)-1;
    }
    if (is_enc_latin1(tocode) && is_enc_utf8(fromcode))
        return (iconv_t)(uintptr_t)BIXI_IC_UTF8_TO_LATIN1;
    if (is_enc_utf8(tocode) && is_enc_latin1(fromcode))
        return (iconv_t)(uintptr_t)BIXI_IC_LATIN1_TO_UTF8;
    if (is_enc_utf16le(tocode) && is_enc_utf8(fromcode))
        return (iconv_t)(uintptr_t)BIXI_IC_UTF8_TO_UTF16LE;
    if (is_enc_utf8(tocode) && is_enc_utf16le(fromcode))
        return (iconv_t)(uintptr_t)BIXI_IC_UTF16LE_TO_UTF8;
    errno = EINVAL;
    return (iconv_t)-1;
}

int iconv_close(iconv_t cd) {
    (void)cd;
    return 0;
}

static int decode_utf8_one(const uint8_t *p, size_t avail, uint32_t *cp, size_t *consumed) {
    uint8_t b0 = p[0];
    if (b0 < 0x80) {
        *cp = b0;
        *consumed = 1;
        return 0;
    }
    if ((b0 & 0xE0) == 0xC0) {
        if (avail < 2) { errno = EINVAL; return -1; }
        if ((p[1] & 0xC0) != 0x80) { errno = EILSEQ; return -1; }
        uint32_t v = ((uint32_t)(b0 & 0x1F) << 6) | (uint32_t)(p[1] & 0x3F);
        if (v < 0x80) { errno = EILSEQ; return -1; }
        *cp = v;
        *consumed = 2;
        return 0;
    }
    if ((b0 & 0xF0) == 0xE0) {
        if (avail < 3) { errno = EINVAL; return -1; }
        if ((p[1] & 0xC0) != 0x80 || (p[2] & 0xC0) != 0x80) { errno = EILSEQ; return -1; }
        uint32_t v = ((uint32_t)(b0 & 0x0F) << 12) |
                     ((uint32_t)(p[1] & 0x3F) << 6) |
                     (uint32_t)(p[2] & 0x3F);
        if (v < 0x800 || (v >= 0xD800 && v <= 0xDFFF)) { errno = EILSEQ; return -1; }
        *cp = v;
        *consumed = 3;
        return 0;
    }
    if ((b0 & 0xF8) == 0xF0) {
        if (avail < 4) { errno = EINVAL; return -1; }
        if ((p[1] & 0xC0) != 0x80 || (p[2] & 0xC0) != 0x80 || (p[3] & 0xC0) != 0x80) {
            errno = EILSEQ;
            return -1;
        }
        uint32_t v = ((uint32_t)(b0 & 0x07) << 18) |
                     ((uint32_t)(p[1] & 0x3F) << 12) |
                     ((uint32_t)(p[2] & 0x3F) << 6) |
                     (uint32_t)(p[3] & 0x3F);
        if (v < 0x10000 || v > 0x10FFFF) { errno = EILSEQ; return -1; }
        *cp = v;
        *consumed = 4;
        return 0;
    }
    errno = EILSEQ;
    return -1;
}

static size_t encode_utf8_one(uint32_t cp, uint8_t out[4]) {
    if (cp < 0x80) {
        out[0] = (uint8_t)cp;
        return 1;
    }
    if (cp < 0x800) {
        out[0] = (uint8_t)(0xC0 | (cp >> 6));
        out[1] = (uint8_t)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (uint8_t)(0xE0 | (cp >> 12));
        out[1] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (uint8_t)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (uint8_t)(0xF0 | (cp >> 18));
    out[1] = (uint8_t)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (uint8_t)(0x80 | (cp & 0x3F));
    return 4;
}

size_t iconv(iconv_t cd, char **inbuf, size_t *inbytesleft,
             char **outbuf, size_t *outbytesleft)
{
    uintptr_t mode = (uintptr_t)cd;
    if (mode < BIXI_IC_UTF8_TO_LATIN1 || mode > BIXI_IC_UTF16LE_TO_UTF8) {
        errno = EBADF;
        return (size_t)-1;
    }
    if (!inbuf || !*inbuf) {
        return 0;
    }
    if (!inbytesleft || !outbuf || !*outbuf || !outbytesleft) {
        errno = EINVAL;
        return (size_t)-1;
    }

    while (*inbytesleft > 0) {
        const uint8_t *in = (const uint8_t *)*inbuf;
        uint8_t *out = (uint8_t *)*outbuf;

        if (mode == BIXI_IC_UTF8_TO_LATIN1) {
            uint32_t cp = 0;
            size_t used = 0;
            if (decode_utf8_one(in, *inbytesleft, &cp, &used) != 0)
                return (size_t)-1;
            if (cp > 0xFF) {
                errno = EILSEQ;
                return (size_t)-1;
            }
            if (*outbytesleft < 1) {
                errno = E2BIG;
                return (size_t)-1;
            }
            out[0] = (uint8_t)cp;
            *inbuf += used;
            *inbytesleft -= used;
            *outbuf += 1;
            *outbytesleft -= 1;
        } else if (mode == BIXI_IC_LATIN1_TO_UTF8) {
            uint8_t tmp[4];
            size_t need = encode_utf8_one(in[0], tmp);
            if (*outbytesleft < need) {
                errno = E2BIG;
                return (size_t)-1;
            }
            memcpy(out, tmp, need);
            *inbuf += 1;
            *inbytesleft -= 1;
            *outbuf += need;
            *outbytesleft -= need;
        } else if (mode == BIXI_IC_UTF8_TO_UTF16LE) {
            uint32_t cp = 0;
            size_t used = 0;
            if (decode_utf8_one(in, *inbytesleft, &cp, &used) != 0)
                return (size_t)-1;
            if (cp <= 0xFFFF) {
                if (*outbytesleft < 2) {
                    errno = E2BIG;
                    return (size_t)-1;
                }
                out[0] = (uint8_t)(cp & 0xFF);
                out[1] = (uint8_t)((cp >> 8) & 0xFF);
                *outbuf += 2;
                *outbytesleft -= 2;
            } else {
                if (*outbytesleft < 4) {
                    errno = E2BIG;
                    return (size_t)-1;
                }
                uint32_t u = cp - 0x10000U;
                uint16_t hi = (uint16_t)(0xD800U + (u >> 10));
                uint16_t lo = (uint16_t)(0xDC00U + (u & 0x3FFU));
                out[0] = (uint8_t)(hi & 0xFF);
                out[1] = (uint8_t)(hi >> 8);
                out[2] = (uint8_t)(lo & 0xFF);
                out[3] = (uint8_t)(lo >> 8);
                *outbuf += 4;
                *outbytesleft -= 4;
            }
            *inbuf += used;
            *inbytesleft -= used;
        } else { /* BIXI_IC_UTF16LE_TO_UTF8 */
            if (*inbytesleft < 2) {
                errno = EINVAL;
                return (size_t)-1;
            }
            uint16_t u1 = (uint16_t)in[0] | ((uint16_t)in[1] << 8);
            uint32_t cp = u1;
            size_t used = 2;
            if (u1 >= 0xD800U && u1 <= 0xDBFFU) {
                if (*inbytesleft < 4) {
                    errno = EINVAL;
                    return (size_t)-1;
                }
                uint16_t u2 = (uint16_t)in[2] | ((uint16_t)in[3] << 8);
                if (u2 < 0xDC00U || u2 > 0xDFFFU) {
                    errno = EILSEQ;
                    return (size_t)-1;
                }
                cp = 0x10000U + (((uint32_t)(u1 - 0xD800U) << 10) | (uint32_t)(u2 - 0xDC00U));
                used = 4;
            } else if (u1 >= 0xDC00U && u1 <= 0xDFFFU) {
                errno = EILSEQ;
                return (size_t)-1;
            }
            uint8_t tmp[4];
            size_t need = encode_utf8_one(cp, tmp);
            if (*outbytesleft < need) {
                errno = E2BIG;
                return (size_t)-1;
            }
            memcpy(out, tmp, need);
            *inbuf += used;
            *inbytesleft -= used;
            *outbuf += need;
            *outbytesleft -= need;
        }
    }
    return 0;
}

static hive_node_h ensure_child(hive_h *h, hive_node_h parent, const char *name) {
    hive_node_h c = hivex_node_get_child(h, parent, name);
    if (c != 0) return c;
    c = hivex_node_add_child(h, parent, name);
    if (c == 0) {
        fprintf(stderr, "[ERROR] hivex_node_add_child('%s') failed: %s\n", name, strerror(errno));
    }
    return c;
}

static int set_binary_value(hive_h *h, hive_node_h node, const char *key,
                            const uint8_t *data, size_t len)
{
    hive_set_value v;
    v.key = (char *)key;
    v.t = hive_t_binary;
    v.len = len;
    v.value = (char *)data;
    if (hivex_node_set_value(h, node, &v, 0) != 0) {
        fprintf(stderr, "[ERROR] hivex_node_set_value('%s') failed: %s\n", key, strerror(errno));
        return -1;
    }
    return 0;
}

static int set_bcd_bool(hive_h *h, hive_node_h objects, const char *guid, const char *elem) {
    hive_node_h obj = hivex_node_get_child(h, objects, guid);
    if (!obj) {
        fprintf(stderr, "[WARN] BCD object %s not found, skipping\n", guid);
        return 0;
    }
    hive_node_h elems = ensure_child(h, obj, "Elements");
    if (!elems) return -1;
    hive_node_h el = ensure_child(h, elems, elem);
    if (!el) return -1;
    const uint8_t one = 1;
    if (set_binary_value(h, el, "Element", &one, 1) != 0) return -1;
    printf("  [OK] BCD %s\\Elements\\%s = 01\n", guid, elem);
    return 0;
}

static int cmd_patch_bcd(const char *bcd_path) {
    hive_h *h = hivex_open(bcd_path, HIVEX_OPEN_WRITE);
    if (!h) {
        fprintf(stderr, "[ERROR] hivex_open('%s') failed: %s\n", bcd_path, strerror(errno));
        return 1;
    }

    hive_node_h root = hivex_root(h);
    hive_node_h objects = hivex_node_get_child(h, root, "Objects");
    if (!objects) {
        fprintf(stderr, "[ERROR] BCD has no 'Objects' node\n");
        hivex_close(h);
        return 1;
    }

    int rc = 0;
    /* WinPE OS Loader entry */
    rc |= set_bcd_bool(h, objects, "{7619dcc9-fafe-11d9-b411-000476eba25f}", "16000049"); /* testsigning */
    rc |= set_bcd_bool(h, objects, "{7619dcc9-fafe-11d9-b411-000476eba25f}", "16000048"); /* nointegritychecks */
    /* Boot Manager global entry */
    rc |= set_bcd_bool(h, objects, "{9dea862c-5cdd-4e70-acc1-f32b344d4795}", "16000049");
    rc |= set_bcd_bool(h, objects, "{9dea862c-5cdd-4e70-acc1-f32b344d4795}", "16000048");

    if (rc == 0 && hivex_commit(h, NULL, 0) != 0) {
        fprintf(stderr, "[ERROR] hivex_commit('%s') failed: %s\n", bcd_path, strerror(errno));
        rc = 1;
    }
    hivex_close(h);
    return rc ? 1 : 0;
}

static int inject_cert_into_store(hive_h *h, hive_node_h sys_certs, const char *store_name,
                                  const char *thumb, const uint8_t *blob, size_t blob_len)
{
    hive_node_h store = ensure_child(h, sys_certs, store_name);
    if (!store) return -1;
    hive_node_h certs = ensure_child(h, store, "Certificates");
    if (!certs) return -1;
    hive_node_h leaf = ensure_child(h, certs, thumb);
    if (!leaf) return -1;
    if (set_binary_value(h, leaf, "Blob", blob, blob_len) != 0) return -1;
    printf("  [OK] SOFTWARE\\Microsoft\\SystemCertificates\\%s\\Certificates\\%s\\Blob (%zu B)\n",
           store_name, thumb, blob_len);
    return 0;
}

static uint8_t *read_blob_file(const char *blob_path, size_t *out_len) {
    FILE *fp = fopen(blob_path, "rb");
    if (!fp) {
        fprintf(stderr, "[ERROR] Cannot open blob '%s': %s\n", blob_path, strerror(errno));
        return NULL;
    }
    fseek(fp, 0, SEEK_END);
    long fsz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (fsz <= 0 || fsz > 65536) {
        fprintf(stderr, "[ERROR] Invalid blob size %ld for '%s'\n", fsz, blob_path);
        fclose(fp);
        return NULL;
    }
    uint8_t *blob = (uint8_t *)malloc((size_t)fsz);
    if (!blob || fread(blob, 1, (size_t)fsz, fp) != (size_t)fsz) {
        fprintf(stderr, "[ERROR] Failed reading blob '%s'\n", blob_path);
        free(blob);
        fclose(fp);
        return NULL;
    }
    fclose(fp);
    *out_len = (size_t)fsz;
    return blob;
}

static int cmd_inject_cert(const char *sw_path,
                           const char *root_thumb, const char *root_blob_path,
                           const char *pub_thumb,  const char *pub_blob_path)
{
    size_t root_len = 0, pub_len = 0;
    uint8_t *root_blob = read_blob_file(root_blob_path, &root_len);
    if (!root_blob) return 1;

    uint8_t *pub_blob = NULL;
    if (pub_thumb && pub_blob_path) {
        pub_blob = read_blob_file(pub_blob_path, &pub_len);
        if (!pub_blob) {
            free(root_blob);
            return 1;
        }
    } else {
        pub_thumb = root_thumb;
        pub_blob  = root_blob;
        pub_len   = root_len;
    }

    hive_h *h = hivex_open(sw_path, HIVEX_OPEN_WRITE);
    if (!h) {
        fprintf(stderr, "[ERROR] hivex_open('%s') failed: %s\n", sw_path, strerror(errno));
        if (pub_blob != root_blob) free(pub_blob);
        free(root_blob);
        return 1;
    }

    hive_node_h root = hivex_root(h);
    hive_node_h ms = ensure_child(h, root, "Microsoft");
    hive_node_h sc = ms ? ensure_child(h, ms, "SystemCertificates") : 0;
    hive_node_h ec = ms ? ensure_child(h, ms, "EnterpriseCertificates") : 0;
    hive_node_h pol = ensure_child(h, root, "Policies");
    hive_node_h pol_ms = pol ? ensure_child(h, pol, "Microsoft") : 0;
    hive_node_h pol_sc = pol_ms ? ensure_child(h, pol_ms, "SystemCertificates") : 0;
    int rc = 0;
    if (!sc || !ec || !pol_sc) {
        rc = 1;
    } else {
        rc |= inject_cert_into_store(h, sc,     "ROOT",             root_thumb, root_blob, root_len);
        rc |= inject_cert_into_store(h, sc,     "TrustedPublisher", pub_thumb,  pub_blob,  pub_len);
        rc |= inject_cert_into_store(h, ec,     "ROOT",             root_thumb, root_blob, root_len);
        rc |= inject_cert_into_store(h, ec,     "TrustedPublisher", pub_thumb,  pub_blob,  pub_len);
        rc |= inject_cert_into_store(h, pol_sc, "ROOT",             root_thumb, root_blob, root_len);
        rc |= inject_cert_into_store(h, pol_sc, "TrustedPublisher", pub_thumb,  pub_blob,  pub_len);
    }

    if (rc == 0 && hivex_commit(h, NULL, 0) != 0) {
        fprintf(stderr, "[ERROR] hivex_commit('%s') failed: %s\n", sw_path, strerror(errno));
        rc = 1;
    }
    hivex_close(h);
    if (pub_blob != root_blob) free(pub_blob);
    free(root_blob);
    return rc ? 1 : 0;
}

static int parse_hex16(const char *s, uint8_t out[16]) {
    if (!s || strlen(s) != 32) return -1;
    for (int i = 0; i < 16; i++) {
        unsigned v = 0;
        if (sscanf(s + i * 2, "%2x", &v) != 1) return -1;
        out[i] = (uint8_t)v;
    }
    return 0;
}

static int set_utf16_str(hive_h *h, hive_node_h node, const char *key, hive_type t, const char *ascii) {
    size_t n = strlen(ascii);
    uint8_t *buf = (uint8_t *)calloc(n + 1, 2);
    if (!buf) return -1;
    for (size_t i = 0; i < n; i++) {
        buf[i * 2] = (uint8_t)ascii[i];
    }
    hive_set_value v;
    v.key = (char *)key;
    v.t = t;
    v.len = (n + 1) * 2;
    v.value = (char *)buf;
    int rc = hivex_node_set_value(h, node, &v, 0);
    free(buf);
    return rc == 0 ? 0 : -1;
}

static int set_dword(hive_h *h, hive_node_h node, const char *key, uint32_t val) {
    uint8_t le[4] = {
        (uint8_t)(val & 0xFFU),
        (uint8_t)((val >> 8) & 0xFFU),
        (uint8_t)((val >> 16) & 0xFFU),
        (uint8_t)((val >> 24) & 0xFFU)
    };
    hive_set_value v = { (char *)key, hive_t_REG_DWORD, 4, (char *)le };
    return hivex_node_set_value(h, node, &v, 0) == 0 ? 0 : -1;
}

static int set_bcd_elem_bin(hive_h *h, hive_node_h elems, const char *elem, const uint8_t *data, size_t len) {
    hive_node_h el = ensure_child(h, elems, elem);
    if (!el) return -1;
    return set_binary_value(h, el, "Element", data, len);
}

static int set_bcd_elem_sz(hive_h *h, hive_node_h elems, const char *elem, const char *ascii) {
    hive_node_h el = ensure_child(h, elems, elem);
    if (!el) return -1;
    return set_utf16_str(h, el, "Element", hive_t_REG_SZ, ascii);
}

static void delete_child_if_present(hive_h *h, hive_node_h parent, const char *name) {
    hive_node_h c = hivex_node_get_child(h, parent, name);
    if (c != 0) {
        (void)hivex_node_delete_child(h, c);
    }
}

static void build_gpt_part_dev(uint8_t out[88], const uint8_t disk_guid[16], const uint8_t part_guid[16]) {
    memset(out, 0, 88);
    out[0x10] = 0x06; /* QUALIFIED_PARTITION_DEVICE */
    out[0x18] = 0x48; /* Payload size = 72 bytes */
    memcpy(out + 0x20, part_guid, 16);
    /* +0x34 PartitionStyle = 0 (GPT) */
    memcpy(out + 0x38, disk_guid, 16);
}

static int cmd_make_os_bcd(const char *bcd_path, const char *disk_hex,
                           const char *os_hex, const char *esp_hex, const char *locale)
{
    uint8_t disk_g[16], os_g[16], esp_g[16];
    if (parse_hex16(disk_hex, disk_g) != 0 ||
        parse_hex16(os_hex, os_g) != 0 ||
        parse_hex16(esp_hex, esp_g) != 0) {
        fprintf(stderr, "[ERROR] GUID arguments must be 32-char raw hex\n");
        return 1;
    }

    uint8_t os_dev[88], esp_dev[88];
    build_gpt_part_dev(os_dev, disk_g, os_g);
    build_gpt_part_dev(esp_dev, disk_g, esp_g);

    hive_h *h = hivex_open(bcd_path, HIVEX_OPEN_WRITE);
    if (!h) {
        fprintf(stderr, "[ERROR] hivex_open('%s') failed: %s\n", bcd_path, strerror(errno));
        return 1;
    }

    hive_node_h root = hivex_root(h);
    hive_node_h objects = hivex_node_get_child(h, root, "Objects");
    if (!objects) {
        hivex_close(h);
        return 1;
    }

    const uint8_t one = 1, zero = 0;
    const uint8_t u64_zero[8] = {0};
    const uint8_t u64_one[8]  = {1, 0, 0, 0, 0, 0, 0, 0};
    const uint8_t u64_two[8]  = {2, 0, 0, 0, 0, 0, 0, 0};
    int rc = 0;

    /* 0. Mark store as UEFI System BCD store so BiIsSystemStore / BcdOpenSystemStore
     *    never rejects it with STATUS_FILE_INVALID (0xC0000098 / Win32 0x3EE). */
    hive_node_h desc = ensure_child(h, root, "Description");
    if (!desc) {
        rc = 1;
    } else {
        if (hivex_node_get_value(h, desc, "KeyName") == 0) {
            rc |= set_utf16_str(h, desc, "KeyName", hive_t_REG_SZ, "BCD00000000");
        }
        rc |= set_dword(h, desc, "System", 1);
        rc |= set_dword(h, desc, "TreatAsSystem", 1);
    }

    /* 1. Configure {bootmgr} */
    hive_node_h mgr = hivex_node_get_child(h, objects, "{9dea862c-5cdd-4e70-acc1-f32b344d4795}");
    hive_node_h mgr_el = mgr ? ensure_child(h, mgr, "Elements") : 0;
    if (!mgr_el) {
        rc = 1;
    } else {
        rc |= set_bcd_elem_bin(h, mgr_el, "11000001", esp_dev, sizeof(esp_dev));
        rc |= set_bcd_elem_sz(h, mgr_el, "12000002", "\\EFI\\Microsoft\\Boot\\bootmgfw.efi");
        rc |= set_bcd_elem_sz(h, mgr_el, "12000005", locale);
        rc |= set_bcd_elem_bin(h, mgr_el, "16000048", &one, 1);
        rc |= set_bcd_elem_bin(h, mgr_el, "16000049", &one, 1);
        rc |= set_bcd_elem_bin(h, mgr_el, "25000004", u64_two, 8);
    }

    /* 2. Configure default OS Loader {7619dcc9-fafe-11d9-b411-000476eba25f} for win_os */
    hive_node_h ldr = hivex_node_get_child(h, objects, "{7619dcc9-fafe-11d9-b411-000476eba25f}");
    hive_node_h ldr_el = ldr ? ensure_child(h, ldr, "Elements") : 0;
    if (!ldr_el) {
        rc = 1;
    } else {
        /* Remove WinPE-specific flags from template BCD */
        delete_child_if_present(h, ldr_el, "26000022"); /* WinPEMode */
        delete_child_if_present(h, ldr_el, "26000010"); /* DetectHal */
        delete_child_if_present(h, ldr_el, "250000c2");
        delete_child_if_present(h, ldr_el, "260000b0");

        rc |= set_bcd_elem_bin(h, ldr_el, "11000001", os_dev, sizeof(os_dev));
        rc |= set_bcd_elem_bin(h, ldr_el, "21000001", os_dev, sizeof(os_dev));
        rc |= set_bcd_elem_sz(h, ldr_el, "12000002", "\\Windows\\system32\\winload.efi");
        rc |= set_bcd_elem_sz(h, ldr_el, "12000004", "Windows 11 ARM64 (MIX Flip 2)");
        rc |= set_bcd_elem_sz(h, ldr_el, "12000005", locale);
        rc |= set_bcd_elem_sz(h, ldr_el, "22000002", "\\Windows");
        rc |= set_bcd_elem_bin(h, ldr_el, "16000048", &one, 1);
        rc |= set_bcd_elem_bin(h, ldr_el, "16000049", &one, 1);
        rc |= set_bcd_elem_bin(h, ldr_el, "16000009", &zero, 1);     /* recoveryenabled = No */
        rc |= set_bcd_elem_bin(h, ldr_el, "25000020", u64_zero, 8);  /* nx = OptIn */
        rc |= set_bcd_elem_bin(h, ldr_el, "250000e0", u64_one, 8);   /* bootstatuspolicy = IgnoreAllFailures */
        rc |= set_bcd_elem_bin(h, ldr_el, "250000f0", u64_zero, 8);  /* hypervisorlaunchtype = Off */
    }

    delete_child_if_present(h, objects, "{7619dcc8-fafe-11d9-b411-000476eba25f}");

    if (rc == 0 && hivex_commit(h, NULL, 0) != 0) {
        fprintf(stderr, "[ERROR] hivex_commit('%s') failed: %s\n", bcd_path, strerror(errno));
        rc = 1;
    }
    hivex_close(h);
    if (rc == 0) {
        printf("  [OK] Configured UEFI GPT OS BCD (%s, locale=%s)\n", bcd_path, locale);
    }
    return rc ? 1 : 0;
}

static int prepend_disk_upper_filter(hive_h *h, hive_node_h disk_cls) {
    const char *items[32];
    char *owned[32];
    size_t cnt = 0;
    size_t owned_cnt = 0;
    int has_partmgr = 0;

    items[cnt++] = "BixiEspFix";

    hive_value_h existing_val = hivex_node_get_value(h, disk_cls, "UpperFilters");
    if (existing_val != 0) {
        char **old = hivex_value_multiple_strings(h, existing_val);
        if (old) {
            for (size_t i = 0; old[i] != NULL; i++) {
                if (old[i][0] == '\0' || strcasecmp(old[i], "BixiEspFix") == 0) {
                    free(old[i]);
                    continue;
                }
                if (strcasecmp(old[i], "partmgr") == 0) {
                    has_partmgr = 1;
                }
                if (cnt < 30) {
                    items[cnt++] = old[i];
                    owned[owned_cnt++] = old[i];
                } else {
                    free(old[i]);
                }
            }
            free(old);
        }
    }

    if (!has_partmgr) {
        items[cnt++] = "partmgr";
    }

    size_t total_wchars = 1; /* final list-terminating NUL */
    for (size_t i = 0; i < cnt; i++) {
        total_wchars += strlen(items[i]) + 1;
    }

    uint8_t *buf = (uint8_t *)calloc(total_wchars, 2);
    if (!buf) {
        for (size_t i = 0; i < owned_cnt; i++) free(owned[i]);
        return -1;
    }

    size_t pos = 0;
    for (size_t i = 0; i < cnt; i++) {
        const char *s = items[i];
        size_t slen = strlen(s);
        for (size_t j = 0; j < slen; j++) {
            buf[pos * 2] = (uint8_t)s[j];
            pos++;
        }
        pos++; /* string-terminating NUL */
    }
    /* final list-terminating NUL is already zeroed by calloc */

    hive_set_value v;
    v.key = (char *)"UpperFilters";
    v.t = hive_t_REG_MULTI_SZ;
    v.len = total_wchars * 2;
    v.value = (char *)buf;
    int rc = hivex_node_set_value(h, disk_cls, &v, 0) == 0 ? 0 : -1;

    free(buf);
    for (size_t i = 0; i < owned_cnt; i++) free(owned[i]);
    return rc;
}

static int cmd_prep_system(const char *sys_path) {
    hive_h *h = hivex_open(sys_path, HIVEX_OPEN_WRITE);
    if (!h) {
        fprintf(stderr, "[ERROR] hivex_open('%s') failed: %s\n", sys_path, strerror(errno));
        return 1;
    }
    hive_node_h root = hivex_root(h);
    hive_node_h cs = hivex_node_get_child(h, root, "ControlSet001");
    if (!cs) cs = ensure_child(h, root, "ControlSet001");

    int rc = 0;
    hive_node_h ctrl     = cs ? ensure_child(h, cs, "Control") : 0;
    hive_node_h pwr      = ctrl ? ensure_child(h, ctrl, "Power") : 0;
    hive_node_h crsh     = ctrl ? ensure_child(h, ctrl, "CrashControl") : 0;
    hive_node_h bde      = ctrl ? ensure_child(h, ctrl, "BitLocker") : 0;
    hive_node_h cls_root = ctrl ? ensure_child(h, ctrl, "Class") : 0;
    hive_node_h disk_cls = cls_root ? ensure_child(h, cls_root, "{4d36e967-e325-11ce-bfc1-08002be10318}") : 0;
    hive_node_h svcs     = cs ? ensure_child(h, cs, "Services") : 0;
    hive_node_h ufs      = svcs ? ensure_child(h, svcs, "BixiUfsAdapt") : 0;
    hive_node_h espf     = svcs ? ensure_child(h, svcs, "BixiEspFix") : 0;

    if (!pwr || !crsh || !bde || !disk_cls || !ufs || !espf) {
        rc = 1;
    } else {
        rc |= set_dword(h, pwr, "HibernateEnabled", 0);
        rc |= set_dword(h, pwr, "HibernateEnabledDefault", 0);
        rc |= set_dword(h, crsh, "AutoReboot", 0);
        rc |= set_dword(h, crsh, "DisplayParameters", 1);
        rc |= set_dword(h, crsh, "CrashDumpEnabled", 3);
        /* Prevent Windows 11 24H2/25H2/26H2 automatic BitLocker pre-encryption on win_os */
        rc |= set_dword(h, bde, "PreventDeviceEncryption", 1);

        rc |= set_dword(h, ufs, "Type", 1);          /* SERVICE_KERNEL_DRIVER */
        rc |= set_dword(h, ufs, "Start", 1);         /* SERVICE_SYSTEM_START */
        rc |= set_dword(h, ufs, "ErrorControl", 0);  /* SERVICE_ERROR_IGNORE */
        rc |= set_utf16_str(h, ufs, "ImagePath", hive_t_REG_EXPAND_SZ, "System32\\drivers\\BixiUfsAdapt.sys");
        rc |= set_utf16_str(h, ufs, "DisplayName", hive_t_REG_SZ, "bixi-woa UFS 4.0 HS-Gear5 Link Equalization");

        /* BOOT_START zero-disk-write in-RAM win_esp GPT Type GUID filter positioned below partmgr.sys */
        rc |= set_dword(h, espf, "Type", 1);          /* SERVICE_KERNEL_DRIVER */
        rc |= set_dword(h, espf, "Start", 0);         /* SERVICE_BOOT_START */
        rc |= set_dword(h, espf, "ErrorControl", 0);  /* SERVICE_ERROR_IGNORE */
        rc |= set_utf16_str(h, espf, "Group", hive_t_REG_SZ, "System Bus Extender");
        rc |= set_utf16_str(h, espf, "ImagePath", hive_t_REG_EXPAND_SZ, "System32\\drivers\\BixiEspFix.sys");
        rc |= set_utf16_str(h, espf, "DisplayName", hive_t_REG_SZ, "bixi-woa Zero-Write In-RAM ESP Type GUID Filter");
        rc |= prepend_disk_upper_filter(h, disk_cls);
    }

    if (rc == 0 && hivex_commit(h, NULL, 0) != 0) {
        fprintf(stderr, "[ERROR] hivex_commit('%s') failed: %s\n", sys_path, strerror(errno));
        rc = 1;
    }
    hivex_close(h);
    if (rc == 0) {
        printf("  [OK] Configured SYSTEM hive (Hibernate=0, BitLockerOff=1, BixiEspFix=BOOT_START<partmgr, BixiUfsAdapt=SYSTEM_START)\n");
    }
    return rc ? 1 : 0;
}

static const char *find_ci_range(const char *hay, size_t hay_len, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0 || hay_len < nlen) return NULL;
    for (size_t i = 0; i <= hay_len - nlen; i++) {
        if (strncasecmp(hay + i, needle, nlen) == 0) {
            return hay + i;
        }
    }
    return NULL;
}

/*
 * Strips <imaging ...>...</imaging> provider block(s) referencing spbcd.dll
 * ("Microsoft-Windows-Sysprep-SpBcd") from Sysprep ActionFiles\Specialize.xml.
 *
 * Rationale:
 *   On BL-locked bixi where win_esp (sda35) carries non-standard GPT Type GUID
 *   C12A7328-F81F-11D2-BA4B-00A0C93BC93B (0x3B instead of 0x3E) and the physical
 *   UFS GPT table must never be modified, spbcd.dll::Sysprep_Online_Specialize_Bcd
 *   calls BcdOpenSystemStore() -> BiGetSystemPartition() which fails with
 *   STATUS_SYSTEM_DEVICE_NOT_FOUND (0xC0000452). Because make-os-bcd already
 *   populates win_esp:\EFI\Microsoft\Boot\BCD with exact GPT Disk/Partition GUIDs,
 *   skipping SpBcd allows Specialize.xml to complete cleanly with zero GPT edits.
 */
static int cmd_strip_spbcd(const char *xml_path, int optional) {
    FILE *fp = fopen(xml_path, "rb");
    if (!fp) {
        fprintf(stderr, "[ERROR] Cannot open '%s': %s\n", xml_path, strerror(errno));
        return 1;
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return 1;
    }
    long fsz = ftell(fp);
    if (fsz <= 0 || fsz > 16 * 1024 * 1024L || fseek(fp, 0, SEEK_SET) != 0) {
        fprintf(stderr, "[ERROR] Invalid XML file size %ld for '%s'\n", fsz, xml_path);
        fclose(fp);
        return 1;
    }

    uint8_t *raw = (uint8_t *)malloc((size_t)fsz);
    if (!raw || fread(raw, 1, (size_t)fsz, fp) != (size_t)fsz) {
        free(raw);
        fclose(fp);
        return 1;
    }
    fclose(fp);

    int is_utf16le = 0;
    int has_utf8_bom = 0;
    size_t pay_off = 0;
    if (fsz >= 2 && raw[0] == 0xFF && raw[1] == 0xFE) {
        is_utf16le = 1;
        pay_off = 2;
    } else if (fsz >= 3 && raw[0] == 0xEF && raw[1] == 0xBB && raw[2] == 0xBF) {
        has_utf8_bom = 1;
        pay_off = 3;
    }

    char *utf8 = NULL;
    size_t utf8_len = 0;
    if (is_utf16le) {
        size_t in_left = (size_t)fsz - pay_off;
        size_t cap = in_left * 2 + 4;
        utf8 = (char *)malloc(cap);
        if (!utf8) {
            free(raw);
            return 1;
        }
        iconv_t cd = iconv_open("UTF-8", "UTF-16LE");
        char *in_p = (char *)(raw + pay_off);
        char *out_p = utf8;
        size_t out_left = cap - 1;
        if (iconv(cd, &in_p, &in_left, &out_p, &out_left) == (size_t)-1) {
            fprintf(stderr, "[ERROR] UTF-16LE decode failed on '%s'\n", xml_path);
            iconv_close(cd);
            free(utf8);
            free(raw);
            return 1;
        }
        iconv_close(cd);
        utf8_len = (size_t)(out_p - utf8);
        utf8[utf8_len] = '\0';
    } else {
        utf8_len = (size_t)fsz - pay_off;
        utf8 = (char *)malloc(utf8_len + 1);
        if (!utf8) {
            free(raw);
            return 1;
        }
        memcpy(utf8, raw + pay_off, utf8_len);
        utf8[utf8_len] = '\0';
    }
    free(raw);

    char *out = (char *)malloc(utf8_len + 1);
    if (!out) {
        free(utf8);
        return 1;
    }

    size_t cur = 0, out_len = 0;
    int removed = 0;
    while (cur < utf8_len) {
        const char *tag = find_ci_range(utf8 + cur, utf8_len - cur, "<imaging");
        if (!tag) {
            memcpy(out + out_len, utf8 + cur, utf8_len - cur);
            out_len += utf8_len - cur;
            break;
        }
        size_t tag_off = (size_t)(tag - utf8);
        char next_ch = (tag_off + 8 < utf8_len) ? utf8[tag_off + 8] : '\0';
        if (next_ch != ' ' && next_ch != '\t' && next_ch != '\r' && next_ch != '\n' && next_ch != '>') {
            size_t adv = (tag_off - cur) + 8;
            memcpy(out + out_len, utf8 + cur, adv);
            out_len += adv;
            cur += adv;
            continue;
        }

        const char *end_tag = find_ci_range(utf8 + tag_off, utf8_len - tag_off, "</imaging>");
        if (!end_tag) {
            memcpy(out + out_len, utf8 + cur, utf8_len - cur);
            out_len += utf8_len - cur;
            break;
        }
        size_t block_end = (size_t)(end_tag - utf8) + 10;
        size_t block_len = block_end - tag_off;

        if (find_ci_range(utf8 + tag_off, block_len, "spbcd.dll") != NULL ||
            find_ci_range(utf8 + tag_off, block_len, "Microsoft-Windows-Sysprep-SpBcd") != NULL) {
            /* Trim leading horizontal indent on the same line and trailing newline */
            size_t pre_end = tag_off;
            while (pre_end > cur && (utf8[pre_end - 1] == ' ' || utf8[pre_end - 1] == '\t')) {
                pre_end--;
            }
            if (pre_end > cur) {
                memcpy(out + out_len, utf8 + cur, pre_end - cur);
                out_len += pre_end - cur;
            }
            if (block_end < utf8_len && utf8[block_end] == '\r') block_end++;
            if (block_end < utf8_len && utf8[block_end] == '\n') block_end++;
            cur = block_end;
            removed++;
        } else {
            memcpy(out + out_len, utf8 + cur, block_end - cur);
            out_len += block_end - cur;
            cur = block_end;
        }
    }
    free(utf8);

    if (removed == 0 && !optional) {
        fprintf(stderr, "[ERROR] No spbcd.dll <imaging> block found in '%s'\n", xml_path);
        free(out);
        return 1;
    }

    FILE *wfp = fopen(xml_path, "wb");
    if (!wfp) {
        fprintf(stderr, "[ERROR] Cannot write '%s': %s\n", xml_path, strerror(errno));
        free(out);
        return 1;
    }

    int wrc = 0;
    if (is_utf16le) {
        const uint8_t bom16[2] = { 0xFF, 0xFE };
        size_t cap16 = out_len * 4 + 4;
        uint8_t *buf16 = (uint8_t *)malloc(cap16);
        if (!buf16) {
            wrc = 1;
        } else {
            iconv_t cd = iconv_open("UTF-16LE", "UTF-8");
            char *in_p = out;
            size_t in_left = out_len;
            char *out_p = (char *)buf16;
            size_t out_left = cap16;
            if (iconv(cd, &in_p, &in_left, &out_p, &out_left) == (size_t)-1) {
                wrc = 1;
            } else {
                size_t bytes16 = (size_t)(out_p - (char *)buf16);
                if (fwrite(bom16, 1, 2, wfp) != 2 || fwrite(buf16, 1, bytes16, wfp) != bytes16) {
                    wrc = 1;
                }
            }
            iconv_close(cd);
            free(buf16);
        }
    } else {
        if (has_utf8_bom) {
            const uint8_t bom8[3] = { 0xEF, 0xBB, 0xBF };
            if (fwrite(bom8, 1, 3, wfp) != 3) wrc = 1;
        }
        if (wrc == 0 && out_len > 0 && fwrite(out, 1, out_len, wfp) != out_len) {
            wrc = 1;
        }
    }
    if (fclose(wfp) != 0) wrc = 1;
    free(out);

    if (wrc != 0) {
        fprintf(stderr, "[ERROR] Failed writing patched XML '%s'\n", xml_path);
        return 1;
    }
    printf("  [OK] Stripped %d spbcd.dll <imaging> provider(s) from %s\n", removed, xml_path);
    return 0;
}

/*
 * Clean-room Windows Registry Transaction Log (HvLE / DIRT) Recovery Engine.
 *
 * When a user hard-powers-off Windows 11 at a Setup dialog, the primary hive
 * (SYSTEM or BCD) on disk may have Sequence1 != Sequence2 with dirty pages
 * stored in .LOG1 / .LOG2 (Windows 8.1/10/11 "HvLE" format protected by two
 * 64-bit Marvin32 hashes seeded with 0x82EF4D887A4E55C5, or legacy "DIRT").
 * Replaying valid consecutive log entries brings the hive back to a 100%
 * consistent, clean state before libhivex edits it.
 */
#define BIXI_MARVIN32_SEED 0x82EF4D887A4E55C5ULL
#define BIXI_REGF_HDR_SIZE 4096U
#define BIXI_HVLE_HDR_SIZE 40U
#define BIXI_MAX_HIVE_SIZE 0x40000000U

static uint32_t read_u32_le(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t read_u64_le(const uint8_t *p) {
    return (uint64_t)read_u32_le(p) | ((uint64_t)read_u32_le(p + 4) << 32);
}

static void write_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static uint32_t calc_regf_checksum(const uint8_t *hdr) {
    uint32_t csum = 0;
    for (size_t off = 0; off < 508; off += 4) {
        csum ^= read_u32_le(hdr + off);
    }
    if (csum == 0) return 1U;
    if (csum == 0xFFFFFFFFU) return 0xFFFFFFFEU;
    return csum;
}

static uint32_t rotl32(uint32_t x, unsigned n) {
    return (x << n) | (x >> (32U - n));
}

static void marvin32_mix(uint32_t *lo, uint32_t *hi, uint32_t val) {
    *lo += val;
    *hi ^= *lo;
    *lo = rotl32(*lo, 20) + *hi;
    *hi = rotl32(*hi, 9) ^ *lo;
    *lo = rotl32(*lo, 27) + *hi;
    *hi = rotl32(*hi, 19);
}

static uint64_t marvin32_hash(const uint8_t *buf, size_t len) {
    uint32_t lo = (uint32_t)(BIXI_MARVIN32_SEED & 0xFFFFFFFFULL);
    uint32_t hi = (uint32_t)(BIXI_MARVIN32_SEED >> 32);
    size_t pos = 0;
    while (len >= 4) {
        marvin32_mix(&lo, &hi, read_u32_le(buf + pos));
        pos += 4;
        len -= 4;
    }
    uint32_t final_w = 0x80U;
    if (len == 3) {
        final_w = (final_w << 8) | buf[pos + 2];
        final_w = (final_w << 8) | buf[pos + 1];
        final_w = (final_w << 8) | buf[pos];
    } else if (len == 2) {
        final_w = (final_w << 8) | buf[pos + 1];
        final_w = (final_w << 8) | buf[pos];
    } else if (len == 1) {
        final_w = (final_w << 8) | buf[pos];
    }
    marvin32_mix(&lo, &hi, final_w);
    marvin32_mix(&lo, &hi, 0);
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

static uint8_t *slurp_file_any(const char *path, size_t *out_len) {
    *out_len = 0;
    if (!path || !path[0]) return NULL;
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return NULL;
    }
    long fsz = ftell(fp);
    if (fsz <= 0 || (uint64_t)fsz > BIXI_MAX_HIVE_SIZE || fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return NULL;
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)fsz);
    if (!buf || fread(buf, 1, (size_t)fsz, fp) != (size_t)fsz) {
        free(buf);
        fclose(fp);
        return NULL;
    }
    fclose(fp);
    *out_len = (size_t)fsz;
    return buf;
}

struct hvle_entry {
    const uint8_t *base;
    uint32_t entry_size;
    uint32_t flags;
    uint32_t seq;
    uint32_t bins_size;
    uint32_t npages;
};

struct parsed_hvle_log {
    const char *path;
    uint8_t *buf;
    size_t len;
    struct hvle_entry *entries;
    size_t nentries;
};

static void free_parsed_hvle_log(struct parsed_hvle_log *pl) {
    if (!pl) return;
    free(pl->entries);
    free(pl->buf);
    memset(pl, 0, sizeof(*pl));
}

static int parse_hvle_log_file(const char *path, struct parsed_hvle_log *out) {
    memset(out, 0, sizeof(*out));
    size_t len = 0;
    uint8_t *buf = slurp_file_any(path, &len);
    if (!buf) return -1;
    if (len < 512 + BIXI_HVLE_HDR_SIZE || memcmp(buf, "regf", 4) != 0) {
        free(buf);
        return -1;
    }

    size_t off = 512;
    if (memcmp(buf + off, "HvLE", 4) != 0) {
        uint32_t clus = read_u32_le(buf + 0x2C);
        size_t alt = (size_t)clus * 512U;
        if (clus >= 2 && clus <= 8 && alt + BIXI_HVLE_HDR_SIZE <= len &&
            memcmp(buf + alt, "HvLE", 4) == 0) {
            off = alt;
        } else if (4096U + BIXI_HVLE_HDR_SIZE <= len && memcmp(buf + 4096U, "HvLE", 4) == 0) {
            off = 4096U;
        } else {
            free(buf);
            return -1;
        }
    }

    size_t cap = 16, cnt = 0;
    struct hvle_entry *arr = (struct hvle_entry *)calloc(cap, sizeof(*arr));
    if (!arr) {
        free(buf);
        return -1;
    }

    while (off + BIXI_HVLE_HDR_SIZE <= len) {
        const uint8_t *e = buf + off;
        if (memcmp(e, "HvLE", 4) != 0) break;

        uint32_t esz    = read_u32_le(e + 4);
        uint32_t flags  = read_u32_le(e + 8);
        uint32_t seq    = read_u32_le(e + 12);
        uint32_t bins   = read_u32_le(e + 16);
        uint32_t npages = read_u32_le(e + 20);
        uint64_t h1     = read_u64_le(e + 24);
        uint64_t h2     = read_u64_le(e + 32);

        if (esz < BIXI_HVLE_HDR_SIZE || off + (size_t)esz > len) break;
        if (bins == 0 || (bins % 4096U) != 0 || bins > BIXI_MAX_HIVE_SIZE - BIXI_REGF_HDR_SIZE) break;
        if (marvin32_hash(e, 32) != h2) break;
        if (marvin32_hash(e + BIXI_HVLE_HDR_SIZE, esz - BIXI_HVLE_HDR_SIZE) != h1) break;
        if (npages > (esz - BIXI_HVLE_HDR_SIZE) / 8U) break;

        size_t refs_end = BIXI_HVLE_HDR_SIZE + (size_t)npages * 8U;
        size_t pages_bytes = 0;
        int bad_ref = 0;
        for (uint32_t i = 0; i < npages; i++) {
            uint32_t poff = read_u32_le(e + BIXI_HVLE_HDR_SIZE + (size_t)i * 8U);
            uint32_t psz  = read_u32_le(e + BIXI_HVLE_HDR_SIZE + (size_t)i * 8U + 4U);
            if (psz == 0 || (uint64_t)poff + (uint64_t)psz > (uint64_t)bins ||
                refs_end + pages_bytes + (size_t)psz > (size_t)esz) {
                bad_ref = 1;
                break;
            }
            pages_bytes += (size_t)psz;
        }
        if (bad_ref) break;
        if (cnt > 0 && seq != arr[cnt - 1].seq + 1U) break;

        if (cnt == cap) {
            cap *= 2;
            struct hvle_entry * tmp = (struct hvle_entry *)realloc(arr, cap * sizeof(*arr));
            if (!tmp) {
                free(arr);
                free(buf);
                return -1;
            }
            arr = tmp;
        }
        arr[cnt].base       = e;
        arr[cnt].entry_size = esz;
        arr[cnt].flags      = flags;
        arr[cnt].seq        = seq;
        arr[cnt].bins_size  = bins;
        arr[cnt].npages     = npages;
        cnt++;
        off += (size_t)esz;
    }

    if (cnt == 0) {
        free(arr);
        free(buf);
        return -1;
    }
    out->path     = path;
    out->buf      = buf;
    out->len      = len;
    out->entries  = arr;
    out->nentries = cnt;
    return 0;
}

static int apply_hvle_entry(uint8_t **hive_buf_p, size_t *hive_len_p, const struct hvle_entry *e,
                            size_t *total_pages_p)
{
    size_t need_total = (size_t)BIXI_REGF_HDR_SIZE + (size_t)e->bins_size;
    if (need_total > *hive_len_p) {
        uint8_t *grown = (uint8_t *)realloc(*hive_buf_p, need_total);
        if (!grown) return -1;
        memset(grown + *hive_len_p, 0, need_total - *hive_len_p);
        *hive_buf_p = grown;
        *hive_len_p = need_total;
    }

    size_t pos = BIXI_HVLE_HDR_SIZE + (size_t)e->npages * 8U;
    for (uint32_t i = 0; i < e->npages; i++) {
        uint32_t poff = read_u32_le(e->base + BIXI_HVLE_HDR_SIZE + (size_t)i * 8U);
        uint32_t psz  = read_u32_le(e->base + BIXI_HVLE_HDR_SIZE + (size_t)i * 8U + 4U);
        memcpy(*hive_buf_p + BIXI_REGF_HDR_SIZE + (size_t)poff, e->base + pos, (size_t)psz);
        pos += (size_t)psz;
        (*total_pages_p)++;
    }
    return 0;
}

static int apply_legacy_dirt_log(uint8_t *hive_buf, size_t hive_len, const uint8_t *log_buf, size_t log_len,
                                 uint32_t hive_seq2, uint32_t *out_last_seq, size_t *out_pages)
{
    if (log_len < 1024 || memcmp(log_buf, "regf", 4) != 0) return -1;
    uint32_t lseq1 = read_u32_le(log_buf + 4);
    uint32_t lseq2 = read_u32_le(log_buf + 8);
    if (lseq1 != lseq2 || (int32_t)(lseq1 - hive_seq2) < 0) return -1;

    size_t off = 512;
    if (memcmp(log_buf + off, "DIRT", 4) != 0) {
        if (log_len >= 4096 + 512 && memcmp(log_buf + 4096, "DIRT", 4) == 0) {
            off = 4096;
        } else {
            return -1;
        }
    }

    uint32_t hbins_sz = read_u32_le(hive_buf + 0x28);
    if (hbins_sz == 0 || (hbins_sz % 4096U) != 0 || BIXI_REGF_HDR_SIZE + (size_t)hbins_sz > hive_len) {
        return -1;
    }
    size_t vec_len = (size_t)(hbins_sz / 4096U); /* 1 byte (8 bits = 8 * 512B sectors) per 4096B block */
    if (off + 4U + vec_len > log_len) return -1;

    const uint8_t *bitmap = log_buf + off + 4U;
    size_t data_pos = ((off + 4U + vec_len + 511U) / 512U) * 512U;
    size_t pages = 0;

    for (size_t bit = 0; bit < vec_len * 8U; bit++) {
        if ((bitmap[bit / 8U] >> (bit % 8U)) & 1U) {
            size_t target = BIXI_REGF_HDR_SIZE + bit * 512U;
            if (target + 512U > hive_len || data_pos + 512U > log_len) return -1;
            memcpy(hive_buf + target, log_buf + data_pos, 512U);
            data_pos += 512U;
            pages++;
        }
    }
    *out_last_seq = lseq1;
    *out_pages = pages;
    return 0;
}

static void sync_committed_regf_header(const char *hive_path) {
    FILE *fp = fopen(hive_path, "r+b");
    if (!fp) return;
    uint8_t hdr[512];
    if (fread(hdr, 1, sizeof(hdr), fp) == sizeof(hdr) && memcmp(hdr, "regf", 4) == 0) {
        uint32_t s1 = read_u32_le(hdr + 4);
        uint32_t s2 = read_u32_le(hdr + 8);
        uint32_t cs = read_u32_le(hdr + 508);
        int dirty = 0;
        if (s1 != s2) {
            uint32_t ns = ((int32_t)(s1 - s2) >= 0 ? s1 : s2) + 1U;
            write_u32_le(hdr + 4, ns);
            write_u32_le(hdr + 8, ns);
            dirty = 1;
        }
        uint32_t want_cs = calc_regf_checksum(hdr);
        if (cs != want_cs || dirty) {
            write_u32_le(hdr + 508, want_cs);
            if (fseek(fp, 0, SEEK_SET) == 0) {
                (void)fwrite(hdr, 1, sizeof(hdr), fp);
            }
        }
    }
    fclose(fp);
}

static int recover_hive_if_dirty(const char *hive_path, const char *const *log_paths, size_t nlogs,
                                 uint32_t *out_seq, int *out_recovered)
{
    *out_recovered = 0;
    size_t hive_len = 0;
    uint8_t *hive_buf = slurp_file_any(hive_path, &hive_len);
    if (!hive_buf || hive_len < BIXI_REGF_HDR_SIZE || memcmp(hive_buf, "regf", 4) != 0) {
        fprintf(stderr, "[ERROR] '%s' is not a valid Windows regf hive\n", hive_path);
        free(hive_buf);
        return 1;
    }

    uint32_t seq1 = read_u32_le(hive_buf + 4);
    uint32_t seq2 = read_u32_le(hive_buf + 8);
    uint32_t csum = read_u32_le(hive_buf + 508);
    if (seq1 == seq2 && csum == calc_regf_checksum(hive_buf)) {
        *out_seq = seq1;
        free(hive_buf);
        return 0;
    }

    struct parsed_hvle_log hvlogs[4];
    size_t nhv = 0;
    for (size_t i = 0; i < nlogs && nhv < 4; i++) {
        if (!log_paths[i]) continue;
        struct parsed_hvle_log tmp;
        if (parse_hvle_log_file(log_paths[i], &tmp) == 0) {
            if ((int32_t)(tmp.entries[0].seq - seq2) >= 0) {
                hvlogs[nhv++] = tmp;
            } else {
                free_parsed_hvle_log(&tmp);
            }
        }
    }

    /* Sort eligible HvLE logs by their starting sequence number */
    for (size_t i = 0; i < nhv; i++) {
        for (size_t j = i + 1; j < nhv; j++) {
            if ((int32_t)(hvlogs[j].entries[0].seq - hvlogs[i].entries[0].seq) < 0) {
                struct parsed_hvle_log sw = hvlogs[i];
                hvlogs[i] = hvlogs[j];
                hvlogs[j] = sw;
            }
        }
    }

    size_t total_pages = 0;
    size_t applied_entries = 0;
    uint32_t last_seq = seq2;
    uint32_t last_bins_sz = read_u32_le(hive_buf + 0x28);
    uint32_t last_flags = read_u32_le(hive_buf + 0x90);
    int have_flags = 0;

    if (nhv > 0) {
        for (size_t li = 0; li < nhv; li++) {
            if (applied_entries > 0 && hvlogs[li].entries[0].seq != last_seq + 1U) {
                break;
            }
            for (size_t ei = 0; ei < hvlogs[li].nentries; ei++) {
                const struct hvle_entry *e = &hvlogs[li].entries[ei];
                if (applied_entries > 0 && e->seq != last_seq + 1U) {
                    break;
                }
                if (apply_hvle_entry(&hive_buf, &hive_len, e, &total_pages) != 0) {
                    for (size_t k = 0; k < nhv; k++) free_parsed_hvle_log(&hvlogs[k]);
                    free(hive_buf);
                    return 1;
                }
                last_seq = e->seq;
                last_bins_sz = e->bins_size;
                last_flags = e->flags;
                have_flags = 1;
                applied_entries++;
            }
        }
        for (size_t k = 0; k < nhv; k++) free_parsed_hvle_log(&hvlogs[k]);
    } else {
        /* Try legacy DIRT log format (often used on small BCD.LOG files) */
        for (size_t i = 0; i < nlogs; i++) {
            size_t llen = 0;
            uint8_t *lbuf = slurp_file_any(log_paths[i], &llen);
            if (!lbuf) continue;
            uint32_t dseq = 0;
            size_t dpages = 0;
            int drc = apply_legacy_dirt_log(hive_buf, hive_len, lbuf, llen, seq2, &dseq, &dpages);
            free(lbuf);
            if (drc == 0) {
                last_seq = dseq;
                total_pages = dpages;
                applied_entries = 1;
                break;
            }
        }
    }

    if (applied_entries == 0) {
        fprintf(stderr,
                "[DIRTY] Hive '%s' has Sequence1=0x%x != Sequence2=0x%x and no matching transaction logs\n",
                hive_path, seq1, seq2);
        free(hive_buf);
        return 10;
    }

    uint32_t newest = seq1;
    if ((int32_t)(seq2 - newest) > 0) newest = seq2;
    if ((int32_t)(last_seq - newest) > 0) newest = last_seq;
    uint32_t clean_seq = newest + 1U;

    write_u32_le(hive_buf + 4, clean_seq);
    write_u32_le(hive_buf + 8, clean_seq);
    write_u32_le(hive_buf + 0x28, last_bins_sz);
    if (have_flags) {
        uint32_t bf = read_u32_le(hive_buf + 0x90);
        bf = (bf & ~1U) | (last_flags & 1U);
        write_u32_le(hive_buf + 0x90, bf);
    }
    write_u32_le(hive_buf + 508, calc_regf_checksum(hive_buf));

    size_t write_len = (size_t)BIXI_REGF_HDR_SIZE + (size_t)last_bins_sz;
    if (write_len > hive_len) write_len = hive_len;

    FILE *wfp = fopen(hive_path, "wb");
    if (!wfp || fwrite(hive_buf, 1, write_len, wfp) != write_len) {
        if (wfp) fclose(wfp);
        free(hive_buf);
        fprintf(stderr, "[ERROR] Failed writing recovered hive '%s'\n", hive_path);
        return 1;
    }
    if (fclose(wfp) != 0) {
        free(hive_buf);
        return 1;
    }
    free(hive_buf);

    *out_seq = clean_seq;
    *out_recovered = 1;
    printf("  [RECOVER] Replayed %zu dirty page(s) across %zu log entry(s) on %s (seq 0x%x/0x%x -> 0x%x)\n",
           total_pages, applied_entries, hive_path, seq1, seq2, clean_seq);
    return 0;
}

/*
 * Marks an existing UEFI ESP BCD store with Description\System = 1 and
 * Description\TreatAsSystem = 1 (replaying BCD.LOG/.LOG1/.LOG2 first if dirty)
 * so BiIsSystemStore / BcdOpenSystemStore never fails with 0xC0000098 (0x3EE).
 */
static int cmd_mark_system_bcd(const char *bcd_path, const char *const *logs, size_t nlogs) {
    uint32_t seq = 0;
    int recovered = 0;
    int rrc = recover_hive_if_dirty(bcd_path, logs, nlogs, &seq, &recovered);
    if (rrc != 0) return rrc;

    hive_h *h = hivex_open(bcd_path, HIVEX_OPEN_WRITE);
    if (!h) {
        fprintf(stderr, "[ERROR] hivex_open('%s') failed: %s\n", bcd_path, strerror(errno));
        return 1;
    }
    hive_node_h root = hivex_root(h);
    hive_node_h desc = ensure_child(h, root, "Description");
    int rc = 0;
    if (!desc) {
        rc = 1;
    } else {
        if (hivex_node_get_value(h, desc, "KeyName") == 0) {
            rc |= set_utf16_str(h, desc, "KeyName", hive_t_REG_SZ, "BCD00000000");
        }
        rc |= set_dword(h, desc, "System", 1);
        rc |= set_dword(h, desc, "TreatAsSystem", 1);
    }
    if (rc == 0 && hivex_commit(h, NULL, 0) != 0) {
        fprintf(stderr, "[ERROR] hivex_commit('%s') failed: %s\n", bcd_path, strerror(errno));
        rc = 1;
    }
    hivex_close(h);
    if (rc == 0) {
        sync_committed_regf_header(bcd_path);
        printf("  [OK] Marked BCD Description\\System=1, TreatAsSystem=1 (%s, recovered=%d)\n",
               bcd_path, recovered);
    }
    return rc ? 1 : 0;
}

/*
 * Marks HKLM\SYSTEM\Setup\Status\ChildCompletion\setup.exe = 3 on a SYSTEM hive,
 * automatically replaying .LOG1/.LOG2 via Marvin32-verified HvLE recovery when
 * the hive was left dirty by a hard power-off.
 */
static int cmd_finish_specialize(const char *sys_path, const char *const *logs, size_t nlogs) {
    uint32_t seq = 0;
    int recovered = 0;
    int rrc = recover_hive_if_dirty(sys_path, logs, nlogs, &seq, &recovered);
    if (rrc != 0) return rrc;

    hive_h *h = hivex_open(sys_path, HIVEX_OPEN_WRITE);
    if (!h) {
        fprintf(stderr, "[ERROR] hivex_open('%s') failed: %s\n", sys_path, strerror(errno));
        return 1;
    }
    hive_node_h root   = hivex_root(h);
    hive_node_h setup  = ensure_child(h, root, "Setup");
    hive_node_h status = setup ? ensure_child(h, setup, "Status") : 0;
    hive_node_h child  = status ? ensure_child(h, status, "ChildCompletion") : 0;
    int rc = 0;
    if (!child) {
        rc = 1;
    } else {
        rc |= set_dword(h, child, "setup.exe", 3);
    }

    if (rc == 0 && hivex_commit(h, NULL, 0) != 0) {
        fprintf(stderr, "[ERROR] hivex_commit('%s') failed: %s\n", sys_path, strerror(errno));
        rc = 1;
    }
    hivex_close(h);
    if (rc == 0) {
        sync_committed_regf_header(sys_path);
        printf("  [OK] Marked SYSTEM\\Setup\\Status\\ChildCompletion\\setup.exe = 3 (seq=0x%x, recovered=%d)\n",
               seq, recovered);
    }
    return rc ? 1 : 0;
}

/*
 * Configures HKLM\SYSTEM\Setup to execute C:\Windows\Temp\BixiFinishOobe.cmd
 * as elevated SYSTEM under SETUPTYPE_NOREBOOT (SetupType=2) so Windows 11 26H2
 * bypasses the broken msoobe.exe PrepareUserOOBE (hr=0x80070015) reboot loop,
 * creates/activates local admin 'bixi', marks IMAGE_STATE_COMPLETE, clears
 * SystemSetupInProgress=0, and transitions directly to the Windows 11 Desktop.
 */
static int cmd_finish_oobe(const char *sys_path, const char *const *logs, size_t nlogs) {
    uint32_t seq = 0;
    int recovered = 0;
    int rrc = recover_hive_if_dirty(sys_path, logs, nlogs, &seq, &recovered);
    if (rrc != 0) return rrc;

    hive_h *h = hivex_open(sys_path, HIVEX_OPEN_WRITE);
    if (!h) {
        fprintf(stderr, "[ERROR] hivex_open('%s') failed: %s\n", sys_path, strerror(errno));
        return 1;
    }
    hive_node_h root   = hivex_root(h);
    hive_node_h setup  = ensure_child(h, root, "Setup");
    hive_node_h status = setup ? ensure_child(h, setup, "Status") : 0;
    hive_node_h child  = status ? ensure_child(h, status, "ChildCompletion") : 0;
    int rc = 0;
    if (!setup || !child) {
        rc = 1;
    } else {
        rc |= set_dword(h, child, "setup.exe", 3);
        rc |= set_dword(h, setup, "SetupType", 2);              /* SETUPTYPE_NOREBOOT */
        rc |= set_dword(h, setup, "SystemSetupInProgress", 1);  /* Invoke CmdLine via winlogon */
        rc |= set_dword(h, setup, "OOBEInProgress", 0);
        rc |= set_dword(h, setup, "SetupPhase", 0);
        rc |= set_dword(h, setup, "RestartSetup", 0);
        rc |= set_dword(h, setup, "SetupShutdownRequired", 0);
        rc |= set_utf16_str(h, setup, "CmdLine", hive_t_REG_SZ,
                            "cmd.exe /c C:\\Windows\\Temp\\BixiFinishOobe.cmd");
    }

    if (rc == 0 && hivex_commit(h, NULL, 0) != 0) {
        fprintf(stderr, "[ERROR] hivex_commit('%s') failed: %s\n", sys_path, strerror(errno));
        rc = 1;
    }
    hivex_close(h);
    if (rc == 0) {
        sync_committed_regf_header(sys_path);
        printf("  [OK] Armed direct-to-Desktop OOBE finalizer (SetupType=2, CmdLine=BixiFinishOobe.cmd, seq=0x%x, recovered=%d)\n",
               seq, recovered);
    }
    return rc ? 1 : 0;
}

/*
 * Registers a one-shot LocalSystem auto-start service under ControlSet001 (and
 * the active Select\Current ControlSet if different) so an existing Windows 11
 * installation can silently execute an elevated maintenance/driver-install
 * batch script on the next boot with zero UAC prompts.
 */
static int cmd_add_oneshot_svc(const char *sys_path,
                               const char *svc_name,
                               const char *cmd_line,
                               const char *const *logs,
                               size_t nlogs)
{
    uint32_t seq = 0;
    int recovered = 0;
    int rrc = recover_hive_if_dirty(sys_path, logs, nlogs, &seq, &recovered);
    if (rrc != 0) return rrc;

    hive_h *h = hivex_open(sys_path, HIVEX_OPEN_WRITE);
    if (!h) {
        fprintf(stderr, "[ERROR] hivex_open('%s') failed: %s\n", sys_path, strerror(errno));
        return 1;
    }

    hive_node_h root = hivex_root(h);
    uint32_t cur_cs = 1;
    hive_node_h sel = hivex_node_get_child(h, root, "Select");
    if (sel) {
        hive_value_h cv = hivex_node_get_value(h, sel, "Current");
        if (cv) {
            int32_t dv = hivex_value_dword(h, cv);
            if (dv >= 1 && dv <= 9) cur_cs = (uint32_t)dv;
        }
    }

    int rc = 0;
    const uint32_t targets[2] = { 1U, cur_cs };
    for (size_t i = 0; i < 2; i++) {
        if (i == 1 && targets[1] == targets[0]) continue;
        char cs_name[32];
        snprintf(cs_name, sizeof(cs_name), "ControlSet%03u", targets[i]);
        hive_node_h cs   = ensure_child(h, root, cs_name);
        hive_node_h svcs = cs ? ensure_child(h, cs, "Services") : 0;
        hive_node_h svc  = svcs ? ensure_child(h, svcs, svc_name) : 0;
        if (!svc) {
            rc = 1;
            break;
        }
        rc |= set_dword(h, svc, "Type", 0x10);         /* SERVICE_WIN32_OWN_PROCESS */
        rc |= set_dword(h, svc, "Start", 2);           /* SERVICE_AUTO_START */
        rc |= set_dword(h, svc, "ErrorControl", 0);    /* SERVICE_ERROR_IGNORE */
        rc |= set_utf16_str(h, svc, "ObjectName", hive_t_REG_SZ, "LocalSystem");
        rc |= set_utf16_str(h, svc, "DisplayName", hive_t_REG_SZ, svc_name);
        rc |= set_utf16_str(h, svc, "ImagePath", hive_t_REG_EXPAND_SZ, cmd_line);
    }

    if (rc == 0 && hivex_commit(h, NULL, 0) != 0) {
        fprintf(stderr, "[ERROR] hivex_commit('%s') failed: %s\n", sys_path, strerror(errno));
        rc = 1;
    }
    hivex_close(h);
    if (rc == 0) {
        sync_committed_regf_header(sys_path);
        printf("  [OK] Registered one-shot LocalSystem service '%s' (ControlSet%03u, seq=0x%x, recovered=%d)\n",
               svc_name, cur_cs, seq, recovered);
    }
    return rc ? 1 : 0;
}

static int cmd_inject_cert_recover(const char *sw_path,
                                   const char *root_thumb, const char *root_blob_path,
                                   const char *pub_thumb,  const char *pub_blob_path,
                                   const char *const *logs, size_t nlogs)
{
    uint32_t seq = 0;
    int recovered = 0;
    int rrc = recover_hive_if_dirty(sw_path, logs, nlogs, &seq, &recovered);
    if (rrc != 0) return rrc;

    int rc = cmd_inject_cert(sw_path, root_thumb, root_blob_path, pub_thumb, pub_blob_path);
    if (rc == 0) {
        sync_committed_regf_header(sw_path);
        printf("  [OK] Injected Root CA + TrustedPublisher into SOFTWARE (seq=0x%x, recovered=%d)\n",
               seq, recovered);
    }
    return rc;
}

/*
 * Arms a one-shot SetupType=2 (SETUPTYPE_NOREBOOT) command in HKLM\SYSTEM\Setup
 * executed by winlogon.exe as NT AUTHORITY\SYSTEM BEFORE Explorer starts, with
 * zero SCM startup lock deadlock and zero UAC prompts.
 * Also removes any legacy BixiStage3B SCM service and stale mouse-bound
 * Enum\HID\BIXI3910 / VID_06CB&PID_3910 child PDO entries so Windows cleanly
 * binds the native 10-point multi-touch HID class driver on boot.
 */
static int cmd_arm_setup_cmd(const char *sys_path,
                             const char *cmd_line,
                             const char *const *logs,
                             size_t nlogs)
{
    uint32_t seq = 0;
    int recovered = 0;
    int rrc = recover_hive_if_dirty(sys_path, logs, nlogs, &seq, &recovered);
    if (rrc != 0) return rrc;

    hive_h *h = hivex_open(sys_path, HIVEX_OPEN_WRITE);
    if (!h) {
        fprintf(stderr, "[ERROR] hivex_open('%s') failed: %s\n", sys_path, strerror(errno));
        return 1;
    }

    hive_node_h root = hivex_root(h);
    uint32_t cur_cs = 1;
    hive_node_h sel = hivex_node_get_child(h, root, "Select");
    if (sel) {
        hive_value_h cv = hivex_node_get_value(h, sel, "Current");
        if (cv) {
            int32_t dv = hivex_value_dword(h, cv);
            if (dv >= 1 && dv <= 9) cur_cs = (uint32_t)dv;
        }
    }

    /* Clean up legacy SCM service and stale mouse-mode HID child PDO entries */
    const uint32_t targets[2] = { 1U, cur_cs };
    for (size_t i = 0; i < 2; i++) {
        if (i == 1 && targets[1] == targets[0]) continue;
        char cs_name[32];
        snprintf(cs_name, sizeof(cs_name), "ControlSet%03u", targets[i]);
        hive_node_h cs = hivex_node_get_child(h, root, cs_name);
        if (!cs) continue;
        hive_node_h svcs = hivex_node_get_child(h, cs, "Services");
        if (svcs) {
            delete_child_if_present(h, svcs, "BixiStage3B");
        }
        hive_node_h en = hivex_node_get_child(h, cs, "Enum");
        hive_node_h hid = en ? hivex_node_get_child(h, en, "HID") : 0;
        if (hid) {
            delete_child_if_present(h, hid, "BIXI3910");
            delete_child_if_present(h, hid, "VID_06CB&PID_3910");
        }
    }

    hive_node_h setup = ensure_child(h, root, "Setup");
    int rc = 0;
    if (!setup) {
        rc = 1;
    } else {
        rc |= set_dword(h, setup, "SetupType", 2);              /* SETUPTYPE_NOREBOOT */
        rc |= set_dword(h, setup, "SystemSetupInProgress", 1);  /* Invoke CmdLine as SYSTEM */
        rc |= set_dword(h, setup, "OOBEInProgress", 0);
        rc |= set_dword(h, setup, "SetupPhase", 0);
        rc |= set_dword(h, setup, "RestartSetup", 0);
        rc |= set_dword(h, setup, "SetupShutdownRequired", 0);
        rc |= set_utf16_str(h, setup, "CmdLine", hive_t_REG_SZ, cmd_line);
    }

    if (rc == 0 && hivex_commit(h, NULL, 0) != 0) {
        fprintf(stderr, "[ERROR] hivex_commit('%s') failed: %s\n", sys_path, strerror(errno));
        rc = 1;
    }
    hivex_close(h);
    if (rc == 0) {
        sync_committed_regf_header(sys_path);
        printf("  [OK] Armed SetupType=2 CmdLine='%s' & purged stale HID/BIXI3910 cache (seq=0x%x, recovered=%d)\n",
               cmd_line, seq, recovered);
    }
    return rc ? 1 : 0;
}

int main(int argc, char **argv) {
    if (argc == 3 && strcmp(argv[1], "patch-bcd") == 0) {
        return cmd_patch_bcd(argv[2]);
    }
    if (argc == 5 && strcmp(argv[1], "inject-cert") == 0) {
        return cmd_inject_cert(argv[2], argv[3], argv[4], NULL, NULL);
    }
    if (argc == 7 && strcmp(argv[1], "inject-cert") == 0) {
        return cmd_inject_cert(argv[2], argv[3], argv[4], argv[5], argv[6]);
    }
    if (argc >= 7 && argc <= 10 && strcmp(argv[1], "inject-cert-recover") == 0) {
        return cmd_inject_cert_recover(argv[2], argv[3], argv[4], argv[5], argv[6],
                                       (const char *const *)(argv + 7), (size_t)(argc - 7));
    }
    if ((argc == 6 || argc == 7) && strcmp(argv[1], "make-os-bcd") == 0) {
        const char *loc = (argc == 7) ? argv[6] : "en-US";
        return cmd_make_os_bcd(argv[2], argv[3], argv[4], argv[5], loc);
    }
    if (argc >= 3 && argc <= 6 && strcmp(argv[1], "mark-system-bcd") == 0) {
        return cmd_mark_system_bcd(argv[2], (const char *const *)(argv + 3), (size_t)(argc - 3));
    }
    if (argc == 3 && strcmp(argv[1], "prep-system") == 0) {
        return cmd_prep_system(argv[2]);
    }
    if (argc >= 3 && argc <= 6 && strcmp(argv[1], "finish-specialize") == 0) {
        return cmd_finish_specialize(argv[2], (const char *const *)(argv + 3), (size_t)(argc - 3));
    }
    if (argc >= 3 && argc <= 6 && strcmp(argv[1], "finish-oobe") == 0) {
        return cmd_finish_oobe(argv[2], (const char *const *)(argv + 3), (size_t)(argc - 3));
    }
    if (argc >= 5 && argc <= 8 && strcmp(argv[1], "add-oneshot-svc") == 0) {
        return cmd_add_oneshot_svc(argv[2], argv[3], argv[4],
                                   (const char *const *)(argv + 5), (size_t)(argc - 5));
    }
    if (argc >= 4 && argc <= 7 && strcmp(argv[1], "arm-setup-cmd") == 0) {
        return cmd_arm_setup_cmd(argv[2], argv[3],
                                 (const char *const *)(argv + 4), (size_t)(argc - 4));
    }
    if ((argc == 3 || argc == 4) && strcmp(argv[1], "strip-spbcd") == 0) {
        int opt = (argc == 4 && strcmp(argv[3], "--optional") == 0) ? 1 : 0;
        return cmd_strip_spbcd(argv[2], opt);
    }
    fprintf(stderr,
            "Usage:\n"
            "  %s patch-bcd <BCD>\n"
            "  %s make-os-bcd <BCD> <disk_hex32> <win_os_hex32> <win_esp_hex32> [locale]\n"
            "  %s mark-system-bcd <BCD> [<BCD.LOG> <BCD.LOG1> <BCD.LOG2>]\n"
            "  %s inject-cert <SOFTWARE> <ROOT_SHA1> <root_regblob> [<PUB_SHA1> <pub_regblob>]\n"
            "  %s inject-cert-recover <SOFTWARE> <ROOT_SHA1> <root_regblob> <PUB_SHA1> <pub_regblob> [<LOG1> <LOG2>]\n"
            "  %s prep-system <SYSTEM>\n"
            "  %s finish-specialize <SYSTEM> [<SYSTEM.LOG1> <SYSTEM.LOG2>]\n"
            "  %s finish-oobe <SYSTEM> [<SYSTEM.LOG1> <SYSTEM.LOG2>]\n"
            "  %s add-oneshot-svc <SYSTEM> <SvcName> <CmdLine> [<SYSTEM.LOG1> <SYSTEM.LOG2>]\n"
            "  %s arm-setup-cmd <SYSTEM> <CmdLine> [<SYSTEM.LOG1> <SYSTEM.LOG2>]\n"
            "  %s strip-spbcd <Specialize.xml> [--optional]\n",
            argv[0], argv[0], argv[0], argv[0], argv[0], argv[0],
            argv[0], argv[0], argv[0], argv[0], argv[0]);
    return 2;
}
