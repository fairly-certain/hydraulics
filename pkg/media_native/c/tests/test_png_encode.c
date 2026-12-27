#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#  define _DARWIN_C_SOURCE
#elif !defined(_GNU_SOURCE)
#  define _GNU_SOURCE
#endif

#include <assert.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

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

static void test_ipc_helpers(void) {
    char dir_tmpl[] = "/tmp/hyd_ipc_c_XXXXXX";
    char *dir = mkdtemp(dir_tmpl);
    assert(dir != NULL);
    assert(chmod(dir, 0755) == 0);

    /* M1: verify_dir_no_symlink accepts 0755 without mutating mode. */
    assert(hyd_ipc_verify_dir_no_symlink(dir) == 0);
    struct stat dst;
    assert(stat(dir, &dst) == 0);
    assert((dst.st_mode & 07777u) == 0755u);

    /* Reject symlinked directory. */
    char link_dir[PATH_MAX];
    snprintf(link_dir, sizeof(link_dir), "%s/dir_link", dir);
    assert(symlink(dir, link_dir) == 0);
    assert(hyd_ipc_verify_dir_no_symlink(link_dir) == HYD_IO_ERR_FAILED);
    assert(unlink(link_dir) == 0);

    /* B2: probe_owned_socket rejects missing, regular file, FIFO, dir, symlink. */
    char missing_path[PATH_MAX];
    snprintf(missing_path, sizeof(missing_path), "%s/missing.sock", dir);
    uint64_t dev = 99u;
    uint64_t ino = 99u;
    assert(hyd_ipc_probe_owned_socket(missing_path, &dev, &ino) == HYD_IO_ERR_UNAVAILABLE);
    assert(dev == 0u && ino == 0u);

    char reg_path[PATH_MAX];
    snprintf(reg_path, sizeof(reg_path), "%s/reg", dir);
    int rfd = open(reg_path, O_CREAT | O_RDWR, 0600);
    assert(rfd >= 0);
    close(rfd);
    assert(hyd_ipc_probe_owned_socket(reg_path, &dev, &ino) == HYD_IO_ERR_FAILED);

    char fifo_path[PATH_MAX];
    snprintf(fifo_path, sizeof(fifo_path), "%s/fifo.sock", dir);
    assert(mkfifo(fifo_path, 0600) == 0);
    assert(hyd_ipc_probe_owned_socket(fifo_path, &dev, &ino) == HYD_IO_ERR_FAILED);
    struct stat fst;
    assert(lstat(fifo_path, &fst) == 0);
    /* unlink_if_same_socket refuses to unlink non-socket FIFO even with matching dev/ino. */
    assert(hyd_ipc_unlink_if_same_socket(fifo_path, (uint64_t)fst.st_dev, (uint64_t)fst.st_ino) == HYD_IO_ERR_FAILED);
    assert(lstat(fifo_path, &fst) == 0);

    /* Lockfile: acquire, contend (TIMEOUT), reject symlink, unlock, re-acquire. */
    char lock_path[PATH_MAX];
    snprintf(lock_path, sizeof(lock_path), "%s/mux.sock.lock", dir);
    int32_t lfd1 = hyd_ipc_lock_file_nb(lock_path);
    assert(lfd1 >= 0);
    assert(hyd_ipc_lock_file_nb(lock_path) == HYD_IO_ERR_TIMEOUT);
    hyd_ipc_unlock_file(lfd1);
    int32_t lfd2 = hyd_ipc_lock_file_nb(lock_path);
    assert(lfd2 >= 0);
    hyd_ipc_unlock_file(lfd2);

    char lock_sym[PATH_MAX];
    snprintf(lock_sym, sizeof(lock_sym), "%s/lock_sym", dir);
    assert(symlink(lock_path, lock_sym) == 0);
    assert(hyd_ipc_lock_file_nb(lock_sym) == HYD_IO_ERR_FAILED);
    assert(unlink(lock_sym) == 0);

    /* Real Unix socket: permissions, identity probe, mismatch unlink refusal, connect/send/recv. */
    char sock_path[PATH_MAX];
    snprintf(sock_path, sizeof(sock_path), "%s/test.sock", dir);
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    assert(strlen(sock_path) < sizeof(addr.sun_path));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, sock_path, strlen(sock_path) + 1u);

    int lsn = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(lsn >= 0);
    assert(bind(lsn, (const struct sockaddr *)&addr, (socklen_t)sizeof(addr)) == 0);
    assert(chmod(sock_path, 0600) == 0);
    assert(listen(lsn, 2) == 0);

    /* Parent is 0755: require_parent_0700=1 fails, require_parent_0700=0 succeeds. */
    assert(hyd_ipc_verify_private_socket_0600(sock_path, 1) == HYD_IO_ERR_FAILED);
    assert(hyd_ipc_verify_private_socket_0600(sock_path, 0) == 0);

    assert(hyd_ipc_probe_owned_socket(sock_path, &dev, &ino) == 0);
    assert(ino != 0u);

    /* Wrong inode must fail and leave socket intact. */
    assert(hyd_ipc_unlink_if_same_socket(sock_path, dev, ino + 1u) == HYD_IO_ERR_FAILED);
    assert(hyd_ipc_probe_owned_socket(sock_path, NULL, NULL) == 0);

    /* Connect timeout API: NOT_FOUND, OK + send/recv round-trip. */
    int32_t cerr = 0;
    assert(hyd_ipc_connect_unix_timeout(missing_path, 200u, &cerr) == -1);
    assert(cerr == HYD_IPC_CONNECT_NOT_FOUND);

    int32_t cfd = hyd_ipc_connect_unix_timeout(sock_path, 500u, &cerr);
    assert(cfd >= 0 && cerr == HYD_IPC_CONNECT_OK);
    int afd = accept(lsn, NULL, NULL);
    assert(afd >= 0);
    const uint8_t ping[] = "ping\n";
    size_t sent = 0u;
    assert(hyd_ipc_send_all_timeout(cfd, ping, sizeof(ping) - 1u, 500u, &sent) == 0);
    assert(sent == sizeof(ping) - 1u);
    uint8_t rbuf[16];
    size_t rlen = 0u;
    assert(hyd_ipc_recv_chunk_timeout((int32_t)afd, rbuf, sizeof(rbuf), 500u, &rlen) == 0);
    assert(rlen == sizeof(ping) - 1u && memcmp(rbuf, ping, rlen) == 0);
    close(afd);
    hyd_ipc_close_fd(cfd);

    /* Stale socket -> REFUSED, then unlink_if_same_socket succeeds on exact (dev, ino). */
    close(lsn);
    assert(hyd_ipc_connect_unix_timeout(sock_path, 200u, &cerr) == -1);
    assert(cerr == HYD_IPC_CONNECT_REFUSED);
    assert(hyd_ipc_unlink_if_same_socket(sock_path, dev, ino) == 0);
    assert(hyd_ipc_probe_owned_socket(sock_path, NULL, NULL) == HYD_IO_ERR_UNAVAILABLE);

    /* Full-backlog Unix socket connect bounds timeout cleanly (Linux/macOS). */
    int bl = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(bl >= 0);
    assert(bind(bl, (const struct sockaddr *)&addr, (socklen_t)sizeof(addr)) == 0);
    assert(chmod(sock_path, 0600) == 0);
    assert(listen(bl, 1) == 0);
    int32_t held[16];
    int n_held = 0;
    int saw_timeout = 0;
    for (int i = 0; i < 16; i++) {
        int32_t herr = 0;
        int32_t hfd = hyd_ipc_connect_unix_timeout(sock_path, 80u, &herr);
        if (hfd >= 0) {
            held[n_held++] = hfd;
        } else {
#if defined(__linux__)
            assert(herr == HYD_IPC_CONNECT_TIMED_OUT);
#else
            assert(herr == HYD_IPC_CONNECT_TIMED_OUT || herr == HYD_IPC_CONNECT_REFUSED);
#endif
            saw_timeout = 1;
            break;
        }
    }
    assert(saw_timeout == 1);
    for (int i = 0; i < n_held; i++) {
        hyd_ipc_close_fd(held[i]);
    }
    close(bl);
    assert(unlink(sock_path) == 0);

    assert(unlink(lock_path) == 0);
    assert(unlink(fifo_path) == 0);
    assert(unlink(reg_path) == 0);
    assert(rmdir(dir) == 0);
}

static void test_som_and_visual_diff(void) {
    const uint32_t w = 64u;
    const uint32_t h = 48u;
    const uint64_t nbytes = (uint64_t)w * (uint64_t)h * 4u;
    uint8_t *img = (uint8_t *)calloc((size_t)nbytes, 1u);
    assert(img != NULL);

    /* Reject invalid arguments and oversized dimensions. */
    assert(hyd_som_draw_rgba(NULL, nbytes, w, h, 0u, NULL, NULL, NULL, 0u, NULL, NULL) == HYD_IO_ERR_INVALID_ARG);
    assert(hyd_som_draw_rgba(img, nbytes, 0u, h, 0u, NULL, NULL, NULL, 0u, NULL, NULL) == HYD_IO_ERR_INVALID_ARG);
    assert(hyd_som_draw_rgba(img, nbytes, 16385u, h, 0u, NULL, NULL, NULL, 0u, NULL, NULL) == HYD_IO_ERR_INVALID_ARG);
    assert(hyd_som_draw_rgba(img, nbytes - 1u, w, h, 0u, NULL, NULL, NULL, 0u, NULL, NULL) == HYD_IO_ERR_INVALID_ARG);
    assert(hyd_som_draw_rgba(img, nbytes, w, h, 1025u, NULL, NULL, NULL, 0u, NULL, NULL) == HYD_IO_ERR_INVALID_ARG);
    /* count == 0 is a safe no-op. */
    assert(hyd_som_draw_rgba(img, nbytes, w, h, 0u, NULL, NULL, NULL, 0u, NULL, NULL) == 0);

    /* Truncated labels_buf rejected cleanly before drawing. */
    const int32_t bad_rect[8] = {2, 2, 20, 20, 2, 2, 24, 11};
    const uint32_t bad_color[1] = {0xE69F00FFu};
    const uint32_t bad_off[1] = {2u};
    const uint32_t bad_len[1] = {4u};
    const uint8_t short_lbl[4] = {'@', 'e', '1', '0'};
    assert(hyd_som_draw_rgba(img, nbytes, w, h, 1u, bad_rect, bad_color, short_lbl, sizeof(short_lbl), bad_off, bad_len) == HYD_IO_ERR_INVALID_ARG);
    assert(img[0] == 0u && img[3] == 0u);

    /* Valid bright-yellow pill (dark ink) + dark-blue box (white ink) + overflow/clipping boxes. */
    const uint8_t labels[] = "@e1@e2";
    const int32_t rects[48] = {
        /* 0: clean box + pill with dark ink on bright yellow */
        10, 14, 24, 20, 10, 3, 24, 11,
        /* 1: dark blue box partially clipped at bottom-right */
        50, 36, 40, 40, 42, 38, 24, 11,
        /* 2: negative & INT32_MIN coords */
        INT32_MIN, INT32_MIN, 100, 100, -10, -5, 20, 11,
        /* 3: INT32_MAX overflow coords */
        INT32_MAX, INT32_MAX, INT32_MAX, INT32_MAX, INT32_MAX, 10, 30, 11,
        /* 4: zero-size box and empty label */
        5, 5, 0, 0, 5, 5, 0, 0,
        /* 5: completely outside image */
        200, 200, 30, 30, 200, 200, 20, 11,
    };
    const uint32_t colors[6] = {
        0xF0E442FFu, /* yellow (lum > 160 -> black text) */
        0x0072B2FFu, /* blue (lum <= 160 -> white text) */
        0x009E73FFu,
        0xD55E00FFu,
        0xCC79A7FFu,
        0xB2182BFFu,
    };
    const uint32_t offsets[6] = {0u, 3u, 0u, 0u, 0u, 0u};
    const uint32_t lens[6] = {3u, 3u, 0u, 0u, 0u, 0u};
    assert(hyd_som_draw_rgba(img, nbytes, w, h, 6u, rects, colors, labels, 6u, offsets, lens) == 0);

    /* Box 0 top border pixel at (10, 14) is yellow with alpha=255. */
    uint64_t b0 = ((uint64_t)14u * w + 10u) * 4u;
    assert(img[b0 + 0u] == 0xF0u && img[b0 + 1u] == 0xE4u && img[b0 + 2u] == 0x42u && img[b0 + 3u] == 255u);
    /* Box 0 interior pixel at (22, 24) remains untouched black/alpha=0. */
    uint64_t b0_in = ((uint64_t)24u * w + 22u) * 4u;
    assert(img[b0_in + 0u] == 0u && img[b0_in + 3u] == 0u);
    /* Pill 0 has at least one dark ink pixel (0,0,0,255) and yellow background pixel. */
    int saw_dark_ink = 0;
    int saw_pill_bg = 0;
    for (uint32_t y = 3u; y < 14u; y++) {
        for (uint32_t x = 10u; x < 34u; x++) {
            uint64_t off = ((uint64_t)y * w + x) * 4u;
            assert(img[off + 3u] == 255u);
            if (img[off] == 0u && img[off + 1u] == 0u && img[off + 2u] == 0u) saw_dark_ink = 1;
            if (img[off] == 0xF0u && img[off + 1u] == 0xE4u && img[off + 2u] == 0x42u) saw_pill_bg = 1;
        }
    }
    assert(saw_dark_ink == 1 && saw_pill_bg == 1);
    /* Pill 1 (blue bg) has white ink pixels (255,255,255,255). */
    int saw_white_ink = 0;
    for (uint32_t y = 38u; y < 48u; y++) {
        for (uint32_t x = 42u; x < 64u; x++) {
            uint64_t off = ((uint64_t)y * w + x) * 4u;
            assert(img[off + 3u] == 255u);
            if (img[off] == 255u && img[off + 1u] == 255u && img[off + 2u] == 255u) saw_white_ink = 1;
        }
    }
    assert(saw_white_ink == 1);

    /* Visual diff tests. */
    uint8_t *prev = (uint8_t *)calloc((size_t)nbytes, 1u);
    uint8_t *curr = (uint8_t *)calloc((size_t)nbytes, 1u);
    assert(prev != NULL && curr != NULL);
    uint64_t changed = 99u;
    uint32_t bbox[4] = {9u, 9u, 9u, 9u};

    assert(hyd_rgba_visual_diff(NULL, nbytes, curr, nbytes, w, h, 0u, &changed, bbox) == HYD_IO_ERR_INVALID_ARG);
    assert(hyd_rgba_visual_diff(prev, nbytes - 1u, curr, nbytes, w, h, 0u, &changed, bbox) == HYD_IO_ERR_INVALID_ARG);
    assert(hyd_rgba_visual_diff(prev, nbytes, curr, nbytes, 0u, h, 0u, &changed, bbox) == HYD_IO_ERR_INVALID_ARG);
    assert(hyd_rgba_visual_diff(prev, nbytes, curr, nbytes, 16385u, h, 0u, &changed, bbox) == HYD_IO_ERR_INVALID_ARG);

    /* Identical images -> changed=0, bbox=[0,0,0,0]. */
    assert(hyd_rgba_visual_diff(prev, nbytes, curr, nbytes, w, h, 0u, &changed, bbox) == 0);
    assert(changed == 0u && bbox[0] == 0u && bbox[1] == 0u && bbox[2] == 0u && bbox[3] == 0u);

    /* Change within tolerance ignored. */
    curr[((uint64_t)5u * w + 7u) * 4u + 1u] = 4u;
    assert(hyd_rgba_visual_diff(prev, nbytes, curr, nbytes, w, h, 4u, &changed, bbox) == 0);
    assert(changed == 0u && bbox[0] == 0u && bbox[2] == 0u);

    /* Single corner pixel at (0,0) and (w-1, h-1). */
    memset(curr, 0, (size_t)nbytes);
    curr[0] = 10u;
    assert(hyd_rgba_visual_diff(prev, nbytes, curr, nbytes, w, h, 0u, &changed, bbox) == 0);
    assert(changed == 1u && bbox[0] == 0u && bbox[1] == 0u && bbox[2] == 1u && bbox[3] == 1u);

    curr[((uint64_t)(h - 1u) * w + (w - 1u)) * 4u + 2u] = 200u;
    assert(hyd_rgba_visual_diff(prev, nbytes, curr, nbytes, w, h, 0u, &changed, bbox) == 0);
    assert(changed == 2u && bbox[0] == 0u && bbox[1] == 0u && bbox[2] == w && bbox[3] == h);

    /* Tight interior bbox. */
    memset(curr, 0, (size_t)nbytes);
    curr[((uint64_t)10u * w + 12u) * 4u + 0u] = 20u;
    curr[((uint64_t)15u * w + 20u) * 4u + 1u] = 25u;
    assert(hyd_rgba_visual_diff(prev, nbytes, curr, nbytes, w, h, 5u, &changed, bbox) == 0);
    assert(changed == 2u && bbox[0] == 12u && bbox[1] == 10u && bbox[2] == 9u && bbox[3] == 6u);

    free(curr);
    free(prev);
    free(img);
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
    test_ipc_helpers();
    test_som_and_visual_diff();

    /* No-clobber create & publish helpers. */
    {
        char dir_tmpl[] = "/tmp/hyd_pub_c_XXXXXX";
        char *dir = mkdtemp(dir_tmpl);
        assert(dir != NULL);
        char src_p[PATH_MAX];
        char dst_p[PATH_MAX];
        char sym_p[PATH_MAX];
        snprintf(src_p, sizeof(src_p), "%s/src.tmp", dir);
        snprintf(dst_p, sizeof(dst_p), "%s/dst.mp4", dir);
        snprintf(sym_p, sizeof(sym_p), "%s/sym.mp4", dir);
        assert(hyd_ipc_path_exists_nofollow(dst_p) == 0);
        assert(hyd_ipc_create_private_file_0600(src_p) == 0);
        assert(hyd_ipc_create_private_file_0600(src_p) == HYD_IO_ERR_EXISTS);
        assert(hyd_ipc_path_exists_nofollow(src_p) == 1);
        struct stat st;
        assert(lstat(src_p, &st) == 0 && (st.st_mode & 07777u) == 0600u);
        assert(hyd_ipc_publish_no_clobber(src_p, dst_p) == 0);
        assert(hyd_ipc_path_exists_nofollow(src_p) == 0);
        assert(hyd_ipc_path_exists_nofollow(dst_p) == 1);
        /* Publish refuses to overwrite existing file. */
        assert(hyd_ipc_create_private_file_0600(src_p) == 0);
        assert(hyd_ipc_publish_no_clobber(src_p, dst_p) == HYD_IO_ERR_EXISTS);
        /* Publish refuses to overwrite symlink (even dangling). */
        assert(symlink("/nonexistent-target", sym_p) == 0);
        assert(hyd_ipc_path_exists_nofollow(sym_p) == 1);
        assert(hyd_ipc_publish_no_clobber(src_p, sym_p) == HYD_IO_ERR_EXISTS);
        assert(unlink(sym_p) == 0);
        assert(unlink(src_p) == 0);
        assert(unlink(dst_p) == 0);
        assert(rmdir(dir) == 0);
    }

    /* File identity stat helper (M3): ENOENT, size, mtime_ns, and inode change on replace with identical mtime+size. */
    {
        char dir_tmpl[] = "/tmp/hyd_stat_id_XXXXXX";
        char *dir = mkdtemp(dir_tmpl);
        assert(dir != NULL);
        char path_a[PATH_MAX];
        char path_b[PATH_MAX];
        assert(snprintf(path_a, sizeof(path_a), "%s/jar-a.jar", dir) > 0);
        assert(snprintf(path_b, sizeof(path_b), "%s/jar-b.jar", dir) > 0);

        uint64_t dev1 = 0u, ino1 = 0u, size1 = 0u;
        int64_t mt1 = 0;
        assert(hyd_ipc_stat_file_id("", &dev1, &ino1, &size1, &mt1) == HYD_IO_ERR_INVALID_ARG);
        assert(hyd_ipc_stat_file_id(path_a, &dev1, &ino1, &size1, &mt1) == HYD_IO_ERR_UNAVAILABLE);

        int fd_a = open(path_a, O_CREAT | O_WRONLY | O_TRUNC, 0600);
        assert(fd_a >= 0);
        assert(write(fd_a, "abc", 3u) == 3);
        struct timespec ts[2] = {
            { .tv_sec = 1700000000, .tv_nsec = 123456789L },
            { .tv_sec = 1700000000, .tv_nsec = 123456789L },
        };
        assert(futimens(fd_a, ts) == 0);
        assert(close(fd_a) == 0);

        assert(hyd_ipc_stat_file_id(path_a, &dev1, &ino1, &size1, &mt1) == 0);
        assert(ino1 != 0u && size1 == 3u && mt1 == 1700000000123456789LL);

        int fd_b = open(path_b, O_CREAT | O_WRONLY | O_TRUNC, 0600);
        assert(fd_b >= 0);
        assert(write(fd_b, "xyz", 3u) == 3);
        assert(futimens(fd_b, ts) == 0);
        assert(close(fd_b) == 0);
        assert(rename(path_b, path_a) == 0);

        uint64_t dev2 = 0u, ino2 = 0u, size2 = 0u;
        int64_t mt2 = 0;
        assert(hyd_ipc_stat_file_id(path_a, &dev2, &ino2, &size2, &mt2) == 0);
        assert(dev2 == dev1 && size2 == size1 && mt2 == mt1);
        assert(ino2 != ino1);

        assert(unlink(path_a) == 0);
        assert(rmdir(dir) == 0);
    }

    /* Downscale tests: exact 2x2 average, 1x1, odd dims, invalid/overflow args. */
    {
        uint8_t src4x4[4 * 4 * 4];
        memset(src4x4, 0, sizeof(src4x4));
        /* Top-left 2x2: (10,20,30,255), (30,40,50,255), (50,60,70,255), (70,80,90,255) -> avg (40,50,60,255) */
        const uint8_t tl[4][4] = {
            {10u, 20u, 30u, 255u},
            {30u, 40u, 50u, 255u},
            {50u, 60u, 70u, 255u},
            {70u, 80u, 90u, 255u},
        };
        memcpy(src4x4 + (0u * 4u + 0u) * 4u, tl[0], 4u);
        memcpy(src4x4 + (0u * 4u + 1u) * 4u, tl[1], 4u);
        memcpy(src4x4 + (1u * 4u + 0u) * 4u, tl[2], 4u);
        memcpy(src4x4 + (1u * 4u + 1u) * 4u, tl[3], 4u);
        uint8_t dst2x2[2 * 2 * 4] = {0};
        assert(hyd_rgba_downscale(src4x4, sizeof(src4x4), 4u, 4u, dst2x2, sizeof(dst2x2), 2u, 2u) == 0);
        assert(dst2x2[0] == 40u && dst2x2[1] == 50u && dst2x2[2] == 60u && dst2x2[3] == 255u);
        assert(dst2x2[4] == 0u && dst2x2[8] == 0u && dst2x2[12] == 0u);

        /* 1x1 copy & invalid/upscale/truncated args. */
        uint8_t px[4] = {12u, 34u, 56u, 255u};
        uint8_t px_out[4] = {0};
        assert(hyd_rgba_downscale(px, 4u, 1u, 1u, px_out, 4u, 1u, 1u) == 0);
        assert(memcmp(px, px_out, 4u) == 0);

        /* Odd dimensions 7x5 -> 3x2 uniform colour preserved. */
        uint8_t odd_src[7u * 5u * 4u];
        uint8_t odd_dst[3u * 2u * 4u];
        for (size_t i = 0u; i < 7u * 5u; i++) {
            odd_src[i * 4u + 0u] = 101u;
            odd_src[i * 4u + 1u] = 152u;
            odd_src[i * 4u + 2u] = 203u;
            odd_src[i * 4u + 3u] = 255u;
        }
        assert(hyd_rgba_downscale(odd_src, sizeof(odd_src), 7u, 5u, odd_dst, sizeof(odd_dst), 3u, 2u) == 0);
        for (size_t i = 0u; i < 3u * 2u; i++) {
            assert(odd_dst[i * 4u + 0u] == 101u && odd_dst[i * 4u + 1u] == 152u &&
                   odd_dst[i * 4u + 2u] == 203u && odd_dst[i * 4u + 3u] == 255u);
        }

        assert(hyd_rgba_downscale(NULL, 4u, 1u, 1u, px_out, 4u, 1u, 1u) == HYD_IO_ERR_INVALID_ARG);
        assert(hyd_rgba_downscale(px, 4u, 1u, 1u, NULL, 4u, 1u, 1u) == HYD_IO_ERR_INVALID_ARG);
        assert(hyd_rgba_downscale(px, 4u, 0u, 1u, px_out, 4u, 0u, 1u) == HYD_IO_ERR_INVALID_ARG);
        assert(hyd_rgba_downscale(px, 4u, 16385u, 1u, px_out, 4u, 1u, 1u) == HYD_IO_ERR_INVALID_ARG);
        assert(hyd_rgba_downscale(px, 4u, 1u, 1u, dst2x2, sizeof(dst2x2), 2u, 2u) == HYD_IO_ERR_INVALID_ARG);
        assert(hyd_rgba_downscale(src4x4, sizeof(src4x4) - 1u, 4u, 4u, dst2x2, sizeof(dst2x2), 2u, 2u) == HYD_IO_ERR_INVALID_ARG);
        assert(hyd_rgba_downscale(src4x4, sizeof(src4x4), 4u, 4u, dst2x2, sizeof(dst2x2) - 1u, 2u, 2u) == HYD_IO_ERR_INVALID_ARG);
    }

    printf("[test_png_encode] all tests passed\n");
    return 0;
}
