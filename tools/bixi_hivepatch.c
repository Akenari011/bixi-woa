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
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

static int cmd_inject_cert(const char *sw_path, const char *thumb, const char *blob_path) {
    FILE *fp = fopen(blob_path, "rb");
    if (!fp) {
        fprintf(stderr, "[ERROR] Cannot open blob '%s': %s\n", blob_path, strerror(errno));
        return 1;
    }
    fseek(fp, 0, SEEK_END);
    long fsz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (fsz <= 0 || fsz > 65536) {
        fprintf(stderr, "[ERROR] Invalid blob size %ld\n", fsz);
        fclose(fp);
        return 1;
    }
    uint8_t *blob = (uint8_t *)malloc((size_t)fsz);
    if (!blob || fread(blob, 1, (size_t)fsz, fp) != (size_t)fsz) {
        fprintf(stderr, "[ERROR] Failed reading blob\n");
        free(blob);
        fclose(fp);
        return 1;
    }
    fclose(fp);

    hive_h *h = hivex_open(sw_path, HIVEX_OPEN_WRITE);
    if (!h) {
        fprintf(stderr, "[ERROR] hivex_open('%s') failed: %s\n", sw_path, strerror(errno));
        free(blob);
        return 1;
    }

    hive_node_h root = hivex_root(h);
    hive_node_h ms = ensure_child(h, root, "Microsoft");
    hive_node_h sc = ms ? ensure_child(h, ms, "SystemCertificates") : 0;
    int rc = 0;
    if (!sc) {
        rc = 1;
    } else {
        rc |= inject_cert_into_store(h, sc, "ROOT", thumb, blob, (size_t)fsz);
        rc |= inject_cert_into_store(h, sc, "TrustedPublisher", thumb, blob, (size_t)fsz);
    }

    if (rc == 0 && hivex_commit(h, NULL, 0) != 0) {
        fprintf(stderr, "[ERROR] hivex_commit('%s') failed: %s\n", sw_path, strerror(errno));
        rc = 1;
    }
    hivex_close(h);
    free(blob);
    return rc ? 1 : 0;
}

int main(int argc, char **argv) {
    if (argc == 3 && strcmp(argv[1], "patch-bcd") == 0) {
        return cmd_patch_bcd(argv[2]);
    }
    if (argc == 5 && strcmp(argv[1], "inject-cert") == 0) {
        return cmd_inject_cert(argv[2], argv[3], argv[4]);
    }
    fprintf(stderr,
            "Usage:\n"
            "  %s patch-bcd <BCD>\n"
            "  %s inject-cert <SOFTWARE> <SHA1_THUMB> <regblob>\n",
            argv[0], argv[0]);
    return 2;
}
