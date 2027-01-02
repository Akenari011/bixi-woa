/*
 * bixi_devgen.c — Idempotent Windows 11 ARM64 Root-Enumerated PnP Device Creator & Driver Binder
 *
 * Usage:
 *   bixi_devgen.exe <ClassName> <HardwareId> [InfPath]
 * Example:
 *   bixi_devgen.exe Net root\bixicell C:\Windows\Temp\BixiStage4B\BixiCell\BixiCell.inf
 *
 * Behavior:
 *   1. Scans all present PnP devnodes for <HardwareId> (case-insensitive MULTI_SZ match).
 *   2. If absent, creates and registers a single root-enumerated devnode via SetupAPI
 *      (DIF_REGISTERDEVICE) under <ClassName> (defaults to GUID_DEVCLASS_NET when "Net").
 *   3. If [InfPath] is supplied, binds/updates the driver immediately via
 *      UpdateDriverForPlugAndPlayDevicesW(..., INSTALLFLAG_FORCE, ...).
 *
 * Built freestanding without CRT or SHELL32/USER32 dependencies (only kernel32 + setupapi + newdev),
 * with an explicit relocation anchor so Windows 11 ARM64 ASLR loader (.reloc) always succeeds.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#define UNICODE
#define _UNICODE
#include <windows.h>
#include <setupapi.h>
#include <newdev.h>

/* {4d36e972-e325-11ce-bfc1-08002be10318} GUID_DEVCLASS_NET */
static const GUID kGuidDevClassNet = {
    0x4d36e972, 0xe325, 0x11ce, { 0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18 }
};

void WINAPI MainEntry(void);

/* Non-empty .reloc anchor required by Windows 11 ARM64 MiCreateImageFileMap when DYNAMIC_BASE is set */
void *BixiRelocAnchor = (void *)&MainEntry;
int __fltused = 0;

/* Static buffers keep every stack frame < 256 bytes (zero __chkstk probe needed) */
static WCHAR gPropBuf[2048];
static WCHAR gCmdBuf[2048];
static WCHAR gMultiSz[264];
static WCHAR gFullInf[MAX_PATH + 4];
static WCHAR gResolvedClass[64];

void *memset(void *dst, int c, size_t n)
{
    volatile unsigned char *p = (volatile unsigned char *)dst;
    while (n--) *p++ = (unsigned char)c;
    return dst;
}

void *memcpy(void *dst, const void *src, size_t n)
{
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    while (n--) *d++ = *s++;
    return dst;
}

static void
WriteMsgA(const char *s)
{
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD len = 0, written = 0;
    if (!s || out == INVALID_HANDLE_VALUE || !out) return;
    while (s[len]) len++;
    (void)WriteFile(out, s, len, &written, NULL);
    (void)FlushFileBuffers(out);
}

static void
WriteHexDword(DWORD v)
{
    static const char hex[] = "0123456789ABCDEF";
    char buf[11];
    buf[0] = '0';
    buf[1] = 'x';
    for (int i = 0; i < 8; i++) {
        buf[2 + i] = hex[(v >> ((7 - i) * 4)) & 0xFu];
    }
    buf[10] = '\0';
    WriteMsgA(buf);
}

static size_t
WLen(const WCHAR *s)
{
    size_t n = 0;
    while (s && s[n]) n++;
    return n;
}

static BOOL
WEqualI(const WCHAR *a, const WCHAR *b)
{
    return CompareStringOrdinal(a, -1, b, -1, TRUE) == CSTR_EQUAL;
}

static int
ParseCmdLineW(const WCHAR *src, WCHAR *dst, size_t dstCap, WCHAR **argv, int maxArgs)
{
    size_t si = 0, di = 0;
    int argc = 0;

    if (!src || !dst || dstCap < 2) return 0;
    while (src[si] && argc < maxArgs) {
        while (src[si] == L' ' || src[si] == L'\t') si++;
        if (!src[si]) break;

        argv[argc++] = &dst[di];
        BOOL inQuotes = FALSE;
        while (src[si]) {
            WCHAR c = src[si];
            if (c == L'"') {
                inQuotes = !inQuotes;
                si++;
                continue;
            }
            if (!inQuotes && (c == L' ' || c == L'\t')) {
                si++;
                break;
            }
            if (di + 2 < dstCap) dst[di++] = c;
            si++;
        }
        dst[di++] = L'\0';
        if (di + 2 >= dstCap) break;
    }
    return argc;
}

static BOOL
HardwareIdExists(const WCHAR *targetHwid)
{
    HDEVINFO devs = SetupDiGetClassDevsW(NULL, NULL, NULL, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    SP_DEVINFO_DATA devInfo;

    if (devs == INVALID_HANDLE_VALUE) return FALSE;
    devInfo.cbSize = sizeof(devInfo);

    for (DWORD idx = 0; SetupDiEnumDeviceInfo(devs, idx, &devInfo); idx++) {
        DWORD regType = 0, reqSz = 0;
        for (int pass = 0; pass < 2; pass++) {
            DWORD prop = (pass == 0) ? SPDRP_HARDWAREID : SPDRP_COMPATIBLEIDS;
            RtlZeroMemory(gPropBuf, sizeof(gPropBuf));
            if (SetupDiGetDeviceRegistryPropertyW(devs, &devInfo, prop, &regType,
                                                  (PBYTE)gPropBuf, sizeof(gPropBuf) - 8, &reqSz)) {
                const WCHAR *p = gPropBuf;
                while (*p) {
                    if (WEqualI(p, targetHwid)) {
                        SetupDiDestroyDeviceInfoList(devs);
                        return TRUE;
                    }
                    p += WLen(p) + 1;
                }
            }
        }
    }

    SetupDiDestroyDeviceInfoList(devs);
    return FALSE;
}

static BOOL
CreateRootDevice(const WCHAR *className, const GUID *classGuid, const WCHAR *hwid)
{
    HDEVINFO devs;
    SP_DEVINFO_DATA devInfo;
    size_t len = WLen(hwid);

    if (len == 0 || len + 2 >= 260) return FALSE;
    RtlZeroMemory(gMultiSz, sizeof(gMultiSz));
    for (size_t i = 0; i < len; i++) gMultiSz[i] = hwid[i];

    devs = SetupDiCreateDeviceInfoList(classGuid, NULL);
    if (devs == INVALID_HANDLE_VALUE) {
        WriteMsgA("[ERR] SetupDiCreateDeviceInfoList failed: ");
        WriteHexDword(GetLastError());
        WriteMsgA("\r\n");
        return FALSE;
    }

    devInfo.cbSize = sizeof(devInfo);
    if (!SetupDiCreateDeviceInfoW(devs, className, classGuid, NULL, NULL,
                                  DICD_GENERATE_ID, &devInfo)) {
        WriteMsgA("[ERR] SetupDiCreateDeviceInfoW failed: ");
        WriteHexDword(GetLastError());
        WriteMsgA("\r\n");
        SetupDiDestroyDeviceInfoList(devs);
        return FALSE;
    }

    if (!SetupDiSetDeviceRegistryPropertyW(devs, &devInfo, SPDRP_HARDWAREID,
                                           (const BYTE *)gMultiSz,
                                           (DWORD)((len + 2) * sizeof(WCHAR)))) {
        WriteMsgA("[ERR] SetupDiSetDeviceRegistryPropertyW failed: ");
        WriteHexDword(GetLastError());
        WriteMsgA("\r\n");
        SetupDiDestroyDeviceInfoList(devs);
        return FALSE;
    }

    if (!SetupDiCallClassInstaller(DIF_REGISTERDEVICE, devs, &devInfo)) {
        WriteMsgA("[ERR] DIF_REGISTERDEVICE failed: ");
        WriteHexDword(GetLastError());
        WriteMsgA("\r\n");
        SetupDiDestroyDeviceInfoList(devs);
        return FALSE;
    }

    SetupDiDestroyDeviceInfoList(devs);
    return TRUE;
}

void WINAPI
MainEntry(void)
{
    WCHAR *argv[8];
    int argc;
    GUID classGuid = kGuidDevClassNet;
    const WCHAR *className;
    const WCHAR *hwid;
    const WCHAR *infArg = NULL;
    UINT exitCode = 0;

    RtlZeroMemory(gCmdBuf, sizeof(gCmdBuf));
    argc = ParseCmdLineW(GetCommandLineW(), gCmdBuf, 2048, argv, 8);
    if (argc < 3) {
        WriteMsgA("Usage: bixi_devgen.exe <ClassName> <HardwareId> [InfPath]\r\n");
        ExitProcess(2);
    }

    className = argv[1];
    hwid      = argv[2];
    if (argc >= 4) infArg = argv[3];

    if (infArg && infArg[0]) {
        RtlZeroMemory(gFullInf, sizeof(gFullInf));
        DWORD n = GetFullPathNameW(infArg, MAX_PATH, gFullInf, NULL);
        if (n > 0 && n < MAX_PATH) {
            RtlZeroMemory(gResolvedClass, sizeof(gResolvedClass));
            if (SetupDiGetINFClassW(gFullInf, &classGuid, gResolvedClass, 64, NULL) &&
                gResolvedClass[0]) {
                className = gResolvedClass;
            }
        }
    } else if (!WEqualI(className, L"Net")) {
        DWORD req = 0;
        (void)SetupDiClassGuidsFromNameW(className, &classGuid, 1, &req);
    }

    if (HardwareIdExists(hwid)) {
        WriteMsgA("[DEVGEN] PnP root device already present\r\n");
    } else {
        if (!CreateRootDevice(className, &classGuid, hwid)) {
            ExitProcess(1);
        }
        WriteMsgA("[DEVGEN] Created and registered PnP root device\r\n");
    }

    if (infArg && infArg[0]) {
        BOOL rebootReq = FALSE;
        RtlZeroMemory(gFullInf, sizeof(gFullInf));
        DWORD n = GetFullPathNameW(infArg, MAX_PATH, gFullInf, NULL);
        if (n == 0 || n >= MAX_PATH) {
            WriteMsgA("[DEVGEN] Invalid INF path\r\n");
            exitCode = 3;
        } else if (!UpdateDriverForPlugAndPlayDevicesW(NULL, hwid, gFullInf,
                                                       INSTALLFLAG_FORCE, &rebootReq)) {
            DWORD err = GetLastError();
            WriteMsgA("[DEVGEN] UpdateDriverForPlugAndPlayDevicesW warn=");
            WriteHexDword(err);
            WriteMsgA("\r\n");
        } else {
            WriteMsgA(rebootReq
                ? "[DEVGEN] Driver bound (reboot flagged)\r\n"
                : "[DEVGEN] Driver bound and started live\r\n");
        }
    }

    ExitProcess(exitCode);
}
