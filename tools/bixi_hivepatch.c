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

    hive_node_h objects = hivex_node_get_child(h, hivex_root(h), "Objects");
    if (!objects) {
        hivex_close(h);
        return 1;
    }

    const uint8_t one = 1, zero = 0;
    const uint8_t u64_zero[8] = {0};
    const uint8_t u64_one[8]  = {1, 0, 0, 0, 0, 0, 0, 0};
    const uint8_t u64_two[8]  = {2, 0, 0, 0, 0, 0, 0, 0};
    int rc = 0;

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
    hive_node_h ctrl = cs ? ensure_child(h, cs, "Control") : 0;
    hive_node_h pwr  = ctrl ? ensure_child(h, ctrl, "Power") : 0;
    hive_node_h crsh = ctrl ? ensure_child(h, ctrl, "CrashControl") : 0;
    hive_node_h svcs = cs ? ensure_child(h, cs, "Services") : 0;
    hive_node_h ufs  = svcs ? ensure_child(h, svcs, "BixiUfsAdapt") : 0;

    if (!pwr || !crsh || !ufs) {
        rc = 1;
    } else {
        rc |= set_dword(h, pwr, "HibernateEnabled", 0);
        rc |= set_dword(h, pwr, "HibernateEnabledDefault", 0);
        rc |= set_dword(h, crsh, "AutoReboot", 0);
        rc |= set_dword(h, crsh, "DisplayParameters", 1);
        rc |= set_dword(h, crsh, "CrashDumpEnabled", 3);

        rc |= set_dword(h, ufs, "Type", 1);          /* SERVICE_KERNEL_DRIVER */
        rc |= set_dword(h, ufs, "Start", 1);         /* SERVICE_SYSTEM_START */
        rc |= set_dword(h, ufs, "ErrorControl", 0);  /* SERVICE_ERROR_IGNORE */
        rc |= set_utf16_str(h, ufs, "ImagePath", hive_t_REG_EXPAND_SZ, "System32\\drivers\\BixiUfsAdapt.sys");
        rc |= set_utf16_str(h, ufs, "DisplayName", hive_t_REG_SZ, "bixi-woa UFS 4.0 HS-Gear5 Link Equalization");
    }

    if (rc == 0 && hivex_commit(h, NULL, 0) != 0) {
        fprintf(stderr, "[ERROR] hivex_commit('%s') failed: %s\n", sys_path, strerror(errno));
        rc = 1;
    }
    hivex_close(h);
    if (rc == 0) {
        printf("  [OK] Configured SYSTEM hive (Hibernate=0, CrashControl, BixiUfsAdapt=SYSTEM_START)\n");
    }
    return rc ? 1 : 0;
}

int main(int argc, char **argv) {
    if (argc == 3 && strcmp(argv[1], "patch-bcd") == 0) {
        return cmd_patch_bcd(argv[2]);
    }
    if (argc == 5 && strcmp(argv[1], "inject-cert") == 0) {
        return cmd_inject_cert(argv[2], argv[3], argv[4]);
    }
    if ((argc == 6 || argc == 7) && strcmp(argv[1], "make-os-bcd") == 0) {
        const char *loc = (argc == 7) ? argv[6] : "en-US";
        return cmd_make_os_bcd(argv[2], argv[3], argv[4], argv[5], loc);
    }
    if (argc == 3 && strcmp(argv[1], "prep-system") == 0) {
        return cmd_prep_system(argv[2]);
    }
    fprintf(stderr,
            "Usage:\n"
            "  %s patch-bcd <BCD>\n"
            "  %s make-os-bcd <BCD> <disk_hex32> <win_os_hex32> <win_esp_hex32> [locale]\n"
            "  %s inject-cert <SOFTWARE> <SHA1_THUMB> <regblob>\n"
            "  %s prep-system <SYSTEM>\n",
            argv[0], argv[0], argv[0], argv[0]);
    return 2;
}
