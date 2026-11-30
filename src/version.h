/*
 * version.h - Shared version constants and freestanding pack/unpack helpers
 *
 * Consumed by S3S2SCAL.DLL (`jlm_main.c`), the DOS `.COM` utilities, and the
 * `INT 2Fh AX=1684h BX=0x6668` (`AL=0x0A` `GET_VERSION`) V86 control handshake.
 */
#ifndef S3S2SCAL_VERSION_H
#define S3S2SCAL_VERSION_H

#include <stdint.h>

#ifndef S3_VER_MAJOR
#define S3_VER_MAJOR 0u
#endif
#ifndef S3_VER_MINOR
#define S3_VER_MINOR 1u
#endif
#ifndef S3_VER_PATCH
#define S3_VER_PATCH 0u
#endif
#ifndef S3_API_VERSION
#define S3_API_VERSION 1u
#endif
#ifndef S3_VER_STR
#define S3_VER_STR "0.1.0"
#endif

#define S3_VER_API_MAGIC 0x53320000u

static inline uint32_t s3_pack_ver_u32(uint32_t maj, uint32_t min, uint32_t pat) {
    return ((maj & 0xFFu) << 16) | ((min & 0xFFu) << 8) | (pat & 0xFFu);
}

/* Pack up to 16 NUL-terminated ASCII bytes little-endian into 4 scalar dwords (no memset). */
static inline void s3_ver_pack_str(const char *s, uint32_t *w0, uint32_t *w1,
                                   uint32_t *w2, uint32_t *w3) {
    uint32_t v0 = 0u, v1 = 0u, v2 = 0u, v3 = 0u;
    if (s) {
        for (uint32_t i = 0u; i < 16u && s[i] != '\0'; i++) {
            uint32_t ch = (uint32_t)(uint8_t)s[i];
            uint32_t sh = (i & 3u) * 8u;
            uint32_t w  = i >> 2;
            if (w == 0u)      v0 |= (ch << sh);
            else if (w == 1u) v1 |= (ch << sh);
            else if (w == 2u) v2 |= (ch << sh);
            else              v3 |= (ch << sh);
        }
    }
    *w0 = v0;
    *w1 = v1;
    *w2 = v2;
    *w3 = v3;
}

/* Unpack 4 scalar dwords into a NUL-terminated 17-byte buffer (no memcpy/memset). */
static inline void s3_ver_unpack_str(uint32_t w0, uint32_t w1, uint32_t w2, uint32_t w3,
                                     char out[17]) {
    for (uint32_t i = 0u; i < 4u; i++) {
        out[i]       = (char)((w0 >> (i * 8u)) & 0xFFu);
        out[4u + i]  = (char)((w1 >> (i * 8u)) & 0xFFu);
        out[8u + i]  = (char)((w2 >> (i * 8u)) & 0xFFu);
        out[12u + i] = (char)((w3 >> (i * 8u)) & 0xFFu);
    }
    out[16] = '\0';
}

static inline int s3_ver_str_eq(const char *a, const char *b) {
    if (!a || !b)
        return 0;
    uint32_t i = 0u;
    while (a[i] != '\0' && b[i] != '\0') {
        if (a[i] != b[i])
            return 0;
        i++;
    }
    return a[i] == b[i];
}

#endif /* S3S2SCAL_VERSION_H */
