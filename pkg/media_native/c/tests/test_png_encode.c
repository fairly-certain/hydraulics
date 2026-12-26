#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#  define _DARWIN_C_SOURCE
#elif !defined(_GNU_SOURCE)
#  define _GNU_SOURCE
#endif

#include <assert.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hydraulics_io.h"

#if defined(__linux__)
/* Stub for Linux-only V4L2 decoder path so hydraulics_io.c links standalone. */
int32_t hyd_vdec_get_bgra(uint64_t handle, uint8_t **out_ptr, uint32_t *out_w,
                          uint32_t *out_h, uint32_t *out_stride) {
    (void)handle;
    (void)out_ptr;
    (void)out_w;
    (void)out_h;
    (void)out_stride;
    return -1;
}
#endif

static uint32_t read_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) |
           (uint32_t)p[3];
}

typedef struct TestZlib {
    void *lib;
    unsigned long (*crc32)(unsigned long crc, const unsigned char *buf, unsigned int len);
    int (*uncompress)(unsigned char *dest, unsigned long *destLen,
                      const unsigned char *source, unsigned long sourceLen);
} TestZlib;

static int load_test_zlib(TestZlib *z) {
    memset(z, 0, sizeof(*z));
#if defined(__APPLE__)
    z->lib = dlopen("/usr/lib/libz.1.dylib", RTLD_LAZY | RTLD_LOCAL);
    if (!z->lib) {
        z->lib = dlopen("libz.dylib", RTLD_LAZY | RTLD_LOCAL);
    }
#else
    z->lib = dlopen("libz.so.1", RTLD_LAZY | RTLD_LOCAL);
#endif
    if (!z->lib) {
        return 0;
    }
    void *s_crc = dlsym(z->lib, "crc32");
    void *s_uncomp = dlsym(z->lib, "uncompress");
    if (!s_crc || !s_uncomp) {
        dlclose(z->lib);
        z->lib = NULL;
        return 0;
    }
    memcpy(&z->crc32, &s_crc, sizeof(s_crc));
    memcpy(&z->uncompress, &s_uncomp, sizeof(s_uncomp));
    return 1;
}

static void fill_ui_rgba(uint8_t *buf, uint32_t w, uint32_t h, int opaque) {
    for (uint32_t y = 0; y < h; y++) {
        int in_bar = (y < h / 8u) || (y >= (h * 7u) / 8u);
        for (uint32_t x = 0; x < w; x++) {
            uint64_t off = ((uint64_t)y * (uint64_t)w + (uint64_t)x) * 4u;
            int in_card = (x >= w / 6u) && (x < (w * 5u) / 6u) &&
                          (y >= h / 4u) && (y < (h * 3u) / 4u);
            if (in_bar) {
                buf[off + 0u] = 28u;
                buf[off + 1u] = 44u;
                buf[off + 2u] = 68u;
            } else if (in_card) {
                buf[off + 0u] = (uint8_t)((x * 13u + y * 5u) & 0xFFu);
                buf[off + 1u] = (uint8_t)((x * 17u + y * 11u) & 0xFFu);
                buf[off + 2u] = (uint8_t)((x * 23u + y * 19u) & 0xFFu);
            } else {
                buf[off + 0u] = (uint8_t)((x * 3u + y * 7u) & 0xFFu);
                buf[off + 1u] = (uint8_t)((x * 5u + y * 13u) & 0xFFu);
                buf[off + 2u] = (uint8_t)((x * 11u + y * 29u) & 0xFFu);
            }
            buf[off + 3u] = (!opaque && (((x + y) % 19u) == 0u)) ? 180u : 255u;
        }
    }
}

static void verify_roundtrip(const TestZlib *z, uint32_t w, uint32_t h, int opaque) {
    uint64_t row_bytes = (uint64_t)w * 4u;
    uint64_t rgba_len = row_bytes * (uint64_t)h;
    uint8_t *rgba = (uint8_t *)malloc((size_t)rgba_len);
    assert(rgba != NULL);
    fill_ui_rgba(rgba, w, h, opaque);

    uint64_t bound = hyd_png_encode_bound(w, h);
    assert(bound > 57u && bound <= (uint64_t)INT32_MAX);

    uint8_t *png = (uint8_t *)malloc((size_t)bound);
    assert(png != NULL);

    /* Reject undersized output buffers cleanly. */
    assert(hyd_png_encode_rgba(rgba, rgba_len, w, h, png, (uint32_t)(bound - 1u)) == HYD_IO_ERR_INVALID_ARG);
    assert(hyd_png_encode_rgba(rgba, rgba_len, w, h, png, 56u) == HYD_IO_ERR_INVALID_ARG);

    int32_t png_len = hyd_png_encode_rgba(rgba, rgba_len, w, h, png, (uint32_t)bound);
    assert(png_len > 57 && (uint64_t)png_len <= bound);

    /* Verify PNG signature. */
    static const uint8_t k_sig[8] = {0x89u, 'P', 'N', 'G', 0x0Du, 0x0Au, 0x1Au, 0x0Au};
    assert(memcmp(png, k_sig, 8u) == 0);

    /* Walk IHDR, IDAT, IEND chunks and verify CRCs. */
    uint8_t expected_ct = opaque ? 2u : 6u;
    uint64_t bpp = opaque ? 3u : 4u;
    uint64_t src_row_bytes = (uint64_t)w * bpp;
    uint32_t ihdr_len = read_be32(png + 8u);
    assert(ihdr_len == 13u);
    assert(memcmp(png + 12u, "IHDR", 4u) == 0);
    assert(read_be32(png + 16u) == w);
    assert(read_be32(png + 20u) == h);
    assert(png[24] == 8u && png[25] == expected_ct && png[26] == 0u && png[27] == 0u && png[28] == 0u);
    unsigned long ihdr_crc = z->crc32(0UL, NULL, 0u);
    ihdr_crc = z->crc32(ihdr_crc, png + 12u, 4u + 13u);
    assert(read_be32(png + 29u) == (uint32_t)(ihdr_crc & 0xFFFFFFFFUL));

    uint32_t idat_len = read_be32(png + 33u);
    assert(memcmp(png + 37u, "IDAT", 4u) == 0);
    assert(57u + (uint64_t)idat_len == (uint64_t)png_len);
    unsigned long idat_crc = z->crc32(0UL, NULL, 0u);
    idat_crc = z->crc32(idat_crc, png + 37u, 4u + idat_len);
    assert(read_be32(png + 41u + (uint64_t)idat_len) == (uint32_t)(idat_crc & 0xFFFFFFFFUL));

    uint64_t iend_off = 45u + (uint64_t)idat_len;
    assert(read_be32(png + iend_off) == 0u);
    assert(memcmp(png + iend_off + 4u, "IEND", 4u) == 0);
    unsigned long iend_crc = z->crc32(0UL, NULL, 0u);
    iend_crc = z->crc32(iend_crc, png + iend_off + 4u, 4u);
    assert(read_be32(png + iend_off + 8u) == (uint32_t)(iend_crc & 0xFFFFFFFFUL));

    /* Inflate IDAT, reverse PNG Sub filter, and assert byte-exact RGBA8 equality. */
    uint64_t raw_len = (1u + src_row_bytes) * (uint64_t)h;
    uint8_t *raw = (uint8_t *)malloc((size_t)raw_len);
    assert(raw != NULL);
    unsigned long dest_len = (unsigned long)raw_len;
    int zrc = z->uncompress(raw, &dest_len, png + 41u, (unsigned long)idat_len);
    assert(zrc == 0);
    assert((uint64_t)dest_len == raw_len);

    uint8_t *decoded = (uint8_t *)malloc((size_t)rgba_len);
    assert(decoded != NULL);
    uint8_t *unfilt = (uint8_t *)malloc((size_t)src_row_bytes);
    assert(unfilt != NULL);
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *src = raw + (uint64_t)y * (1u + src_row_bytes);
        uint8_t *dst = decoded + (uint64_t)y * row_bytes;
        assert(src[0] == 1u);
        memcpy(unfilt, src + 1u, (size_t)bpp);
        for (uint64_t x = bpp; x < src_row_bytes; x++) {
            unfilt[x] = (uint8_t)(src[1u + x] + unfilt[x - bpp]);
        }
        if (opaque) {
            for (uint32_t x = 0; x < w; x++) {
                dst[(uint64_t)x * 4u + 0u] = unfilt[(uint64_t)x * 3u + 0u];
                dst[(uint64_t)x * 4u + 1u] = unfilt[(uint64_t)x * 3u + 1u];
                dst[(uint64_t)x * 4u + 2u] = unfilt[(uint64_t)x * 3u + 2u];
                dst[(uint64_t)x * 4u + 3u] = 255u;
            }
        } else {
            memcpy(dst, unfilt, (size_t)row_bytes);
        }
    }
    assert(memcmp(decoded, rgba, (size_t)rgba_len) == 0);

    free(unfilt);
    free(decoded);
    free(raw);
    free(png);
    free(rgba);
}

int main(void) {
    /* Invalid dimension bounds checks. */
    assert(hyd_png_encode_bound(0u, 10u) == 0u);
    assert(hyd_png_encode_bound(10u, 0u) == 0u);
    assert(hyd_png_encode_bound(16385u, 1u) == 0u);
    assert(hyd_png_encode_bound(1u, 16385u) == 0u);

    uint8_t dummy_in[16] = {0};
    uint8_t dummy_out[256] = {0};
    assert(hyd_png_encode_rgba(NULL, 16u, 2u, 2u, dummy_out, 256u) == HYD_IO_ERR_INVALID_ARG);
    assert(hyd_png_encode_rgba(dummy_in, 16u, 2u, 2u, NULL, 256u) == HYD_IO_ERR_INVALID_ARG);
    assert(hyd_png_encode_rgba(dummy_in, 16u, 0u, 10u, dummy_out, 256u) == HYD_IO_ERR_INVALID_ARG);
    assert(hyd_png_encode_rgba(dummy_in, 16u, 10u, 0u, dummy_out, 256u) == HYD_IO_ERR_INVALID_ARG);
    assert(hyd_png_encode_rgba(dummy_in, 16u, 16385u, 1u, dummy_out, 256u) == HYD_IO_ERR_INVALID_ARG);
    assert(hyd_png_encode_rgba(dummy_in, 15u, 2u, 2u, dummy_out, 256u) == HYD_IO_ERR_INVALID_ARG);
    assert(hyd_png_encode_rgba(dummy_in, 16u, 2u, 2u, dummy_out, 0u) == HYD_IO_ERR_INVALID_ARG);
    assert(hyd_png_encode_rgba(dummy_in, 16u, 2u, 2u, dummy_out, UINT32_MAX) == HYD_IO_ERR_INVALID_ARG);

    TestZlib z;
    assert(load_test_zlib(&z));

    verify_roundtrip(&z, 1u, 1u, 1);
    verify_roundtrip(&z, 1u, 1u, 0);
    verify_roundtrip(&z, 13u, 7u, 1);
    verify_roundtrip(&z, 13u, 7u, 0);
    verify_roundtrip(&z, 320u, 240u, 1);
    verify_roundtrip(&z, 320u, 240u, 0);
    verify_roundtrip(&z, 1080u, 2340u, 1);
    verify_roundtrip(&z, 1080u, 2340u, 0);

    dlclose(z.lib);
    printf("[test_png_encode] all tests passed\n");
    return 0;
}
