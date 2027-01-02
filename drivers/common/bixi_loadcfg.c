/* Minimal IMAGE_LOAD_CONFIG_DIRECTORY64 for Windows 11 ARM64 kernel drivers
 * cross-compiled with Clang + LLD. Adapted from devnotcc/nx789j-woa (MIT).
 * SPDX-License-Identifier: MIT
 */
typedef unsigned long long u64;
#ifdef GS_LIB
extern u64 __security_cookie;
#else
u64 __security_cookie = 0x00002B992DDFA232ULL;
#endif
const struct {
    unsigned int Size;
    unsigned int pad[21];
    u64 *SecurityCookie;
    unsigned char rest[0x148 - 0x60];
} _load_config_used = { 0x148, { 0 }, &__security_cookie, { 0 } };

_Static_assert(sizeof(_load_config_used) == 0x148, "load_config size");
_Static_assert(__builtin_offsetof(__typeof__(_load_config_used), SecurityCookie) == 0x58, "cookie offset");
