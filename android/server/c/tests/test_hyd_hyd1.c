#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#  define _DARWIN_C_SOURCE
#elif !defined(_GNU_SOURCE)
#  define _GNU_SOURCE
#endif

#include "../hyd_android_sys.h"
#include "../hyd_hyd1.h"

#include <assert.h>
#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#if defined(__linux__)
#  include <stddef.h>
#  include <sys/un.h>
#endif

static uint32_t get_u32_be(const uint8_t *p) {
    return ((uint32_t)p[0] << 24)
         | ((uint32_t)p[1] << 16)
         | ((uint32_t)p[2] << 8)
         | (uint32_t)p[3];
}

static uint64_t get_u64_be(const uint8_t *p) {
    return ((uint64_t)get_u32_be(p) << 32) | (uint64_t)get_u32_be(p + 4);
}

static void put_u16_be(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)((v >> 8) & 0xFFu);
    p[1] = (uint8_t)(v & 0xFFu);
}

static void put_u32_be(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)((v >> 24) & 0xFFu);
    p[1] = (uint8_t)((v >> 16) & 0xFFu);
    p[2] = (uint8_t)((v >> 8) & 0xFFu);
    p[3] = (uint8_t)(v & 0xFFu);
}

static void put_u64_be(uint8_t *p, uint64_t v) {
    put_u32_be(p, (uint32_t)(v >> 32));
    put_u32_be(p + 4, (uint32_t)(v & 0xFFFFFFFFu));
}

static void make_conn_pair(uint64_t *out_a, uint64_t *out_b) {
    int fds[2] = { -1, -1 };
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    *out_a = hyd_hyd1_conn_wrap(fds[0]);
    *out_b = hyd_hyd1_conn_wrap(fds[1]);
    assert(*out_a != 0u);
    assert(*out_b != 0u);
}

static void test_consttime_eq(void) {
    const uint8_t base[16] = {
        0x00u, 0x11u, 0x22u, 0x33u, 0x44u, 0x55u, 0x66u, 0x77u,
        0x88u, 0x99u, 0xAAu, 0xBBu, 0xCCu, 0xDDu, 0xEEu, 0xFFu
    };
    uint8_t copy[16];
    memcpy(copy, base, sizeof(base));

    /* Equal buffer. */
    assert(hyd_hyd1_consttime_eq(base, copy, sizeof(base)));

    /* Zero-length compares equal even with NULL pointers. */
    assert(hyd_hyd1_consttime_eq(base, copy, 0u));
    assert(hyd_hyd1_consttime_eq(NULL, NULL, 0u));
    assert(!hyd_hyd1_consttime_eq(NULL, copy, 1u));
    assert(!hyd_hyd1_consttime_eq(base, NULL, 1u));

    /* Differing first byte. */
    copy[0] ^= 0x01u;
    assert(!hyd_hyd1_consttime_eq(base, copy, sizeof(base)));
    copy[0] = base[0];

    /* Differing middle byte. */
    copy[sizeof(base) / 2u] ^= 0x80u;
    assert(!hyd_hyd1_consttime_eq(base, copy, sizeof(base)));
    copy[sizeof(base) / 2u] = base[sizeof(base) / 2u];

    /* Differing last byte. */
    copy[sizeof(base) - 1u] ^= 0x01u;
    assert(!hyd_hyd1_consttime_eq(base, copy, sizeof(base)));
}

static void test_random_bytes_and_helpers(void) {
    uint8_t a[16];
    uint8_t b[16];
    memset(a, 0, sizeof(a));
    memset(b, 0, sizeof(b));

    assert(hyd_hyd1_random_bytes(NULL, 0u) == 0);
    assert(hyd_hyd1_random_bytes(NULL, 4u) == -EINVAL);
    assert(hyd_hyd1_random_bytes(a, sizeof(a)) == 0);
    assert(hyd_hyd1_random_bytes(b, sizeof(b)) == 0);

    uint8_t zeros[16];
    memset(zeros, 0, sizeof(zeros));
    assert(!hyd_hyd1_consttime_eq(a, zeros, sizeof(a)));
    assert(!hyd_hyd1_consttime_eq(b, zeros, sizeof(b)));
    assert(!hyd_hyd1_consttime_eq(a, b, sizeof(a)));

    /* UID policy helper. */
    assert(hyd_hyd1_check_peer_uid(2000u, 0u, false));
    assert(hyd_hyd1_check_peer_uid(0u, 0u, false));
    assert(!hyd_hyd1_check_peer_uid(1000u, 0u, false));
    assert(!hyd_hyd1_check_peer_uid(1000u, 1000u, false));
    assert(hyd_hyd1_check_peer_uid(1000u, 1000u, true));
    assert(!hyd_hyd1_check_peer_uid(1001u, 1000u, true));

    /* Monotonic clock is non-zero and non-decreasing. */
    uint64_t t0 = hyd_hyd1_mono_us();
    uint64_t t1 = hyd_hyd1_mono_us();
    assert(t0 > 0u);
    assert(t1 >= t0);
}

static void test_conn_roundtrip_and_bounds(void) {
    uint64_t tx = 0u;
    uint64_t rx = 0u;
    make_conn_pair(&tx, &rx);

    uint8_t buf[512];
    uint8_t type = 0u;
    uint8_t flags = 0u;
    uint16_t stream_id = 0u;
    size_t len = 0u;

    /* Timeout when no data available. */
    assert(hyd_hyd1_read_frame(rx, &type, &flags, &stream_id, buf, sizeof(buf), &len, 20) == -EAGAIN);

    /* CLIENT_HELLO round-trip. */
    uint8_t ch[30];
    put_u32_be(ch, HYD1_MAGIC);
    put_u16_be(ch + 4, HYD1_PROTO_VERSION);
    ch[6] = HYD1_AUTH_TOKEN_LEN;
    ch[7] = 0u;
    for (size_t i = 0; i < HYD1_AUTH_TOKEN_LEN; i++) {
        ch[8 + i] = (uint8_t)(0xA0u + i);
    }
    put_u32_be(ch + 24, HYD1_CAP_VIDEO | HYD1_CAP_AUDIO | HYD1_CAP_CONTROL);
    put_u16_be(ch + 28, 0u);

    assert(hyd_hyd1_write_frame(tx, HYD1_FRAME_CLIENT_HELLO, 0u, HYD1_STREAM_CTRL, ch, sizeof(ch)) == 0);
    assert(hyd_hyd1_read_frame(rx, &type, &flags, &stream_id, buf, sizeof(buf), &len, 1000) == 0);
    assert(type == HYD1_FRAME_CLIENT_HELLO);
    assert(flags == 0u);
    assert(stream_id == HYD1_STREAM_CTRL);
    assert(len == sizeof(ch));
    assert(memcmp(buf, ch, sizeof(ch)) == 0);

    /* SERVER_HELLO round-trip. */
    uint8_t sh[34];
    memset(sh, 0, sizeof(sh));
    put_u32_be(sh, HYD1_MAGIC);
    put_u16_be(sh + 4, HYD1_PROTO_VERSION);
    put_u16_be(sh + 6, 0u);
    put_u32_be(sh + 8, HYD1_CAP_VIDEO | HYD1_CAP_CONTROL);
    put_u16_be(sh + 12, 35u);
    put_u32_be(sh + 14, 1080u);
    put_u32_be(sh + 18, 2400u);
    put_u32_be(sh + 22, 0x68323634u);
    put_u32_be(sh + 26, 0x6f707573u);
    assert(hyd_hyd1_write_frame(tx, HYD1_FRAME_SERVER_HELLO, 0u, HYD1_STREAM_CTRL, sh, sizeof(sh)) == 0);
    assert(hyd_hyd1_read_frame(rx, &type, &flags, &stream_id, buf, sizeof(buf), &len, 1000) == 0);
    assert(type == HYD1_FRAME_SERVER_HELLO);
    assert(stream_id == HYD1_STREAM_CTRL);
    assert(len == sizeof(sh));
    assert(memcmp(buf, sh, sizeof(sh)) == 0);

    /* VIDEO scatter-gather (hdr8 + ts24 + payload). */
    const uint8_t vpayload[] = { 0x00u, 0x00u, 0x00u, 0x01u, 0x65u, 0x88u, 0x84u, 0x21u };
    const uint64_t v_pts = 0x0102030405060708ULL;
    const uint64_t v_cap = 0x1112131415161718ULL;
    const uint64_t v_enc = 0x2122232425262728ULL;
    assert(hyd_hyd1_write_video_packet(
               tx, HYD1_FLAG_KEY_FRAME, v_pts, v_cap, v_enc, vpayload, sizeof(vpayload)) == 0);
    assert(hyd_hyd1_read_frame(rx, &type, &flags, &stream_id, buf, sizeof(buf), &len, 1000) == 0);
    assert(type == HYD1_FRAME_VIDEO);
    assert(flags == HYD1_FLAG_KEY_FRAME);
    assert(stream_id == HYD1_STREAM_VIDEO);
    assert(len == HYD1_VIDEO_TS_HEADER_LEN + sizeof(vpayload));
    assert(get_u64_be(buf) == v_pts);
    assert(get_u64_be(buf + 8) == v_cap);
    assert(get_u64_be(buf + 16) == v_enc);
    assert(memcmp(buf + HYD1_VIDEO_TS_HEADER_LEN, vpayload, sizeof(vpayload)) == 0);

    /* AUDIO scatter-gather (hdr8 + ts16 + payload). */
    const uint8_t apayload[] = { 0xFCu, 0x01u, 0x02u, 0x03u, 0x04u };
    const uint64_t a_pts = 0x3132333435363738ULL;
    const uint64_t a_cap = 0x4142434445464748ULL;
    assert(hyd_hyd1_write_audio_packet(
               tx, HYD1_FLAG_CONFIG, a_pts, a_cap, apayload, sizeof(apayload)) == 0);
    assert(hyd_hyd1_read_frame(rx, &type, &flags, &stream_id, buf, sizeof(buf), &len, 1000) == 0);
    assert(type == HYD1_FRAME_AUDIO);
    assert(flags == HYD1_FLAG_CONFIG);
    assert(stream_id == HYD1_STREAM_AUDIO);
    assert(len == HYD1_AUDIO_TS_HEADER_LEN + sizeof(apayload));
    assert(get_u64_be(buf) == a_pts);
    assert(get_u64_be(buf + 8) == a_cap);
    assert(memcmp(buf + HYD1_AUDIO_TS_HEADER_LEN, apayload, sizeof(apayload)) == 0);

    /* ERROR frame ([code:u32 BE, msg_len:u32 BE, utf8]). */
    const char *err_msg = "bad auth token";
    const size_t err_msg_len = strlen(err_msg);
    assert(hyd_hyd1_write_error(tx, HYD1_STREAM_CTRL, HYD1_ERR_AUTH_FAILED, err_msg, err_msg_len) == 0);
    assert(hyd_hyd1_read_frame(rx, &type, &flags, &stream_id, buf, sizeof(buf), &len, 1000) == 0);
    assert(type == HYD1_FRAME_ERROR);
    assert(flags == 0u);
    assert(stream_id == HYD1_STREAM_CTRL);
    assert(len == 8u + err_msg_len);
    assert(get_u32_be(buf) == HYD1_ERR_AUTH_FAILED);
    assert(get_u32_be(buf + 4) == (uint32_t)err_msg_len);
    assert(memcmp(buf + 8, err_msg, err_msg_len) == 0);

    /* ERROR frame on HYD1_STREAM_AUDIO + NULL message bounds. */
    const char *aud_msg = "audio unavailable";
    const size_t aud_msg_len = strlen(aud_msg);
    assert(hyd_hyd1_write_error(tx, HYD1_STREAM_AUDIO, HYD1_ERR_ENCODER_FAILED, aud_msg, aud_msg_len) == 0);
    assert(hyd_hyd1_read_frame(rx, &type, &flags, &stream_id, buf, sizeof(buf), &len, 1000) == 0);
    assert(type == HYD1_FRAME_ERROR);
    assert(stream_id == HYD1_STREAM_AUDIO);
    assert(len == 8u + aud_msg_len);
    assert(get_u32_be(buf) == HYD1_ERR_ENCODER_FAILED);
    assert(get_u32_be(buf + 4) == (uint32_t)aud_msg_len);
    assert(memcmp(buf + 8, aud_msg, aud_msg_len) == 0);
    assert(hyd_hyd1_write_error(tx, HYD1_STREAM_CTRL, HYD1_ERR_INTERNAL, NULL, 1u) == -EINVAL);
    assert(hyd_hyd1_write_error(tx, HYD1_STREAM_CTRL, HYD1_ERR_INTERNAL, NULL, 0u) == 0);
    assert(hyd_hyd1_read_frame(rx, &type, &flags, &stream_id, buf, sizeof(buf), &len, 1000) == 0);
    assert(type == HYD1_FRAME_ERROR && len == 8u && get_u32_be(buf + 4) == 0u);

    /* VIDEO reset frame ([width:u32 BE, height:u32 BE, flags:u32 BE]). */
    assert(hyd_hyd1_write_video_reset(tx, 1080u, 2400u, HYD_SRV_SESSION_CLIENT_RESIZED) == 0);
    assert(hyd_hyd1_read_frame(rx, &type, &flags, &stream_id, buf, sizeof(buf), &len, 1000) == 0);
    assert(type == HYD1_FRAME_VIDEO);
    assert(flags == HYD1_FLAG_SESSION_RESET);
    assert(stream_id == HYD1_STREAM_VIDEO);
    assert(len == HYD1_VIDEO_RESET_LEN);
    assert(get_u32_be(buf) == 1080u);
    assert(get_u32_be(buf + 4) == 2400u);
    assert(get_u32_be(buf + 8) == HYD_SRV_SESSION_CLIENT_RESIZED);

    /* PING / PONG round-trip. */
    uint8_t ping[8];
    put_u64_be(ping, 123456789ULL);
    assert(hyd_hyd1_write_frame(tx, HYD1_FRAME_PING, 0u, HYD1_STREAM_CTRL, ping, sizeof(ping)) == 0);
    assert(hyd_hyd1_read_frame(rx, &type, &flags, &stream_id, buf, sizeof(buf), &len, 1000) == 0);
    assert(type == HYD1_FRAME_PING);
    assert(len == 8u);
    assert(get_u64_be(buf) == 123456789ULL);

    uint8_t pong[16];
    put_u64_be(pong, 123456789ULL);
    put_u64_be(pong + 8, 987654321ULL);
    assert(hyd_hyd1_write_frame(rx, HYD1_FRAME_PONG, 0u, HYD1_STREAM_CTRL, pong, sizeof(pong)) == 0);
    assert(hyd_hyd1_read_frame(tx, &type, &flags, &stream_id, buf, sizeof(buf), &len, 1000) == 0);
    assert(type == HYD1_FRAME_PONG);
    assert(len == 16u);
    assert(get_u64_be(buf) == 123456789ULL);
    assert(get_u64_be(buf + 8) == 987654321ULL);

    /* TLV warm encoder tag numbering and round-trip. */
    assert(HYD1_TLV_WARM_ENCODER == 0x002Au);
    assert(HYD1_TLV_WARM_ENCODER_TTL_MS == 0x002Bu);
    uint8_t warm_tlvs[13];
    put_u16_be(warm_tlvs, HYD1_TLV_WARM_ENCODER);
    put_u16_be(warm_tlvs + 2, 1u);
    warm_tlvs[4] = 1u;
    put_u16_be(warm_tlvs + 5, HYD1_TLV_WARM_ENCODER_TTL_MS);
    put_u16_be(warm_tlvs + 7, 4u);
    put_u32_be(warm_tlvs + 9, 25000u);
    assert(hyd_hyd1_write_frame(tx, HYD1_FRAME_CLIENT_HELLO, 0u, HYD1_STREAM_CTRL, warm_tlvs, sizeof(warm_tlvs)) == 0);
    assert(hyd_hyd1_read_frame(rx, &type, &flags, &stream_id, buf, sizeof(buf), &len, 1000) == 0);
    assert(len == sizeof(warm_tlvs));
    assert(memcmp(buf, warm_tlvs, sizeof(warm_tlvs)) == 0);

    /* Host stub check for warm encoder detach contract. */
    assert(HYD_VENC_STATUS_DETACHED == 4);
    hyd_srv_venc_detach(0u);

    /* Write-side oversize rejection (-EMSGSIZE). */
    uint8_t dummy = 0u;
    assert(hyd_hyd1_write_frame(
               tx, HYD1_FRAME_CONTROL, 0u, HYD1_STREAM_CTRL, &dummy, (size_t)HYD1_MAX_CTRL_LEN + 1u)
           == -EMSGSIZE);
    assert(hyd_hyd1_write_frame(
               tx, HYD1_FRAME_VIDEO, 0u, HYD1_STREAM_VIDEO, &dummy, (size_t)HYD1_MAX_PAYLOAD_LEN + 1u)
           == -EMSGSIZE);
    assert(hyd_hyd1_write_video_packet(
               tx, 0u, 1u, 2u, 3u, &dummy, (size_t)HYD1_MAX_PAYLOAD_LEN - HYD1_VIDEO_TS_HEADER_LEN + 1u)
           == -EMSGSIZE);
    assert(hyd_hyd1_write_audio_packet(
               tx, 0u, 1u, 2u, &dummy, (size_t)HYD1_MAX_PAYLOAD_LEN - HYD1_AUDIO_TS_HEADER_LEN + 1u)
           == -EMSGSIZE);

    /* Read-side max_cap rejection (-EMSGSIZE) on a dedicated pair. */
    uint8_t payload32[32];
    memset(payload32, 0x5Au, sizeof(payload32));
    assert(hyd_hyd1_write_frame(tx, HYD1_FRAME_CONTROL, 0u, HYD1_STREAM_CTRL, payload32, sizeof(payload32)) == 0);
    uint8_t tiny[16];
    assert(hyd_hyd1_read_frame(rx, &type, &flags, &stream_id, tiny, sizeof(tiny), &len, 1000) == -EMSGSIZE);

    hyd_hyd1_conn_close(tx);
    hyd_hyd1_conn_close(rx);

    /* Clean EOF reports -EPIPE. */
    make_conn_pair(&tx, &rx);
    hyd_hyd1_conn_close(tx);
    assert(hyd_hyd1_read_frame(rx, &type, &flags, &stream_id, buf, sizeof(buf), &len, 1000) == -EPIPE);
    hyd_hyd1_conn_close(rx);
}

static void test_conn_refcount_and_cached_read(void) {
    uint64_t tx = 0u;
    uint64_t rx = 0u;
    make_conn_pair(&tx, &rx);

    /* Wrapping retains a ref so closing tx does not free/close under transport. */
    uint64_t transport = hyd_srv_transport_wrap_hyd1(tx);
    assert(transport != 0u);
    hyd_hyd1_conn_close(tx);

    uint8_t type = 0u;
    uint8_t flags = 0u;
    uint16_t stream_id = 0u;
    const uint8_t *cached = NULL;
    size_t len = 0u;

    /* Transport can still send while holding retained ref. */
    assert(hyd_srv_send_ack_clipboard(transport, 42ULL) == 0);
    assert(hyd_hyd1_read_frame_cached(rx, &type, &flags, &stream_id, &cached, HYD1_MAX_CTRL_LEN, &len, 1000) == 0);
    assert(type == HYD1_FRAME_DEVICE_MSG);
    assert(stream_id == HYD1_STREAM_CTRL);
    assert(len == 9u && cached != NULL && cached[0] == 1u);

    /* Grow cached scratch buffer with a larger control frame. */
    uint8_t big[1024];
    for (size_t i = 0; i < sizeof(big); i++) {
        big[i] = (uint8_t)(i & 0xFFu);
    }
    assert(hyd_hyd1_write_frame(tx, HYD1_FRAME_CONTROL, 0u, HYD1_STREAM_CTRL, big, sizeof(big)) == 0);
    assert(hyd_hyd1_read_frame_cached(rx, &type, &flags, &stream_id, &cached, HYD1_MAX_CTRL_LEN, &len, 1000) == 0);
    assert(type == HYD1_FRAME_CONTROL && len == sizeof(big) && memcmp(cached, big, sizeof(big)) == 0);

    /* Releasing transport drops final ref on tx, closing fd so peer sees -EPIPE. */
    hyd_srv_transport_close(transport);
    assert(hyd_hyd1_read_frame_cached(rx, &type, &flags, &stream_id, &cached, HYD1_MAX_CTRL_LEN, &len, 1000) == -EPIPE);

    /* Explicit retain/release keeps rx alive across close. */
    hyd_hyd1_conn_retain(rx);
    hyd_hyd1_conn_close(rx);
    assert(hyd_hyd1_conn_get_fd(rx) >= 0);
    hyd_hyd1_conn_release(rx);

    /* Cached read rejects payloads above max_cap on a dedicated pair. */
    make_conn_pair(&tx, &rx);
    assert(hyd_hyd1_write_frame(tx, HYD1_FRAME_CONTROL, 0u, HYD1_STREAM_CTRL, big, sizeof(big)) == 0);
    assert(hyd_hyd1_read_frame_cached(rx, &type, &flags, &stream_id, &cached, 64u, &len, 1000) == -EMSGSIZE);
    hyd_hyd1_conn_close(tx);
    hyd_hyd1_conn_close(rx);
}

#if defined(__linux__)
static int connect_abstract_socket(const char *socket_name) {
    struct sockaddr_un addr;
    size_t slen = strlen(socket_name);
    assert(slen + 1u <= sizeof(addr.sun_path));
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(fd >= 0);
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    addr.sun_path[0] = '\0';
    memcpy(addr.sun_path + 1, socket_name, slen);
    socklen_t alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1u + slen);
    assert(connect(fd, (const struct sockaddr *)&addr, alen) == 0);
    return fd;
}

static void encode_hex_lower(const uint8_t *src, size_t len, char *out) {
    static const char k_hex[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        out[i * 2u] = k_hex[(src[i] >> 4) & 0x0Fu];
        out[i * 2u + 1u] = k_hex[src[i] & 0x0Fu];
    }
    out[len * 2u] = '\0';
}

static void read_file_all(const char *path, char *out, size_t cap) {
    FILE *fp = fopen(path, "rb");
    assert(fp != NULL);
    size_t n = fread(out, 1u, cap - 1u, fp);
    assert(!ferror(fp));
    fclose(fp);
    out[n] = '\0';
}

static void test_linux_daemon_lifecycle(void) {
    char dir_tmpl[] = "/tmp/hyd_hyd1_test_XXXXXX";
    char *dir = mkdtemp(dir_tmpl);
    assert(dir != NULL);

    char state_path[512];
    int sn = snprintf(state_path, sizeof(state_path), "%s/daemon.state", dir);
    assert(sn > 0 && (size_t)sn < sizeof(state_path));

    uint8_t sock_rnd[4];
    assert(hyd_hyd1_random_bytes(sock_rnd, sizeof(sock_rnd)) == 0);
    char sock_hex[9];
    encode_hex_lower(sock_rnd, sizeof(sock_rnd), sock_hex);
    char socket_name[64];
    int sk = snprintf(socket_name, sizeof(socket_name), "hyd1_test_%ld_%s", (long)getpid(), sock_hex);
    assert(sk > 0 && (size_t)sk < sizeof(socket_name));

    const char *jar_hash = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    uint8_t token[HYD1_AUTH_TOKEN_LEN];
    memset(token, 0, sizeof(token));

    uint64_t daemon = hyd_hyd1_daemon_open(socket_name, state_path, jar_hash, token);
    assert(daemon != 0u);

    /* Verify 0600 permissions on state file. */
    struct stat st;
    assert(stat(state_path, &st) == 0);
    assert((st.st_mode & 0777) == 0600);

    /* Parse and verify exact state file fields. */
    char token_hex[HYD1_AUTH_TOKEN_LEN * 2u + 1u];
    encode_hex_lower(token, HYD1_AUTH_TOKEN_LEN, token_hex);

    char expected_state[1024];
    int elen = snprintf(
        expected_state,
        sizeof(expected_state),
        "version=%u\npid=%ld\njar_sha256=%s\ntoken=%s\nsocket=%s\n",
        (unsigned)HYD1_PROTO_VERSION,
        (long)getpid(),
        jar_hash,
        token_hex,
        socket_name);
    assert(elen > 0 && (size_t)elen < sizeof(expected_state));

    char actual_state[1024];
    read_file_all(state_path, actual_state, sizeof(actual_state));
    assert(strcmp(actual_state, expected_state) == 0);

    /* Verify token check accepts exact token and rejects 1-bit flips / wrong lengths. */
    assert(hyd_hyd1_daemon_verify_token(daemon, token, HYD1_AUTH_TOKEN_LEN));
    assert(!hyd_hyd1_daemon_verify_token(daemon, token, HYD1_AUTH_TOKEN_LEN - 1u));
    assert(!hyd_hyd1_daemon_verify_token(daemon, token, HYD1_AUTH_TOKEN_LEN + 1u));
    assert(!hyd_hyd1_daemon_verify_token(daemon, NULL, HYD1_AUTH_TOKEN_LEN));
    uint8_t flipped[HYD1_AUTH_TOKEN_LEN];
    memcpy(flipped, token, sizeof(flipped));
    flipped[0] ^= 0x01u;
    assert(!hyd_hyd1_daemon_verify_token(daemon, flipped, HYD1_AUTH_TOKEN_LEN));
    flipped[0] = token[0];
    flipped[7] ^= 0x10u;
    assert(!hyd_hyd1_daemon_verify_token(daemon, flipped, HYD1_AUTH_TOKEN_LEN));
    flipped[7] = token[7];
    flipped[HYD1_AUTH_TOKEN_LEN - 1u] ^= 0x80u;
    assert(!hyd_hyd1_daemon_verify_token(daemon, flipped, HYD1_AUTH_TOKEN_LEN));

    /* Live SO_PEERCRED test: default accept rejects non-2000/non-0 host UID. */
    uid_t my_uid = geteuid();
    if (my_uid != 2000u && my_uid != 0u) {
        int cfd_rej = connect_abstract_socket(socket_name);
        int32_t acc = hyd_hyd1_daemon_accept(daemon, 150);
        assert(acc == -EAGAIN);
        uint8_t b = 0u;
        ssize_t rn = recv(cfd_rej, &b, 1u, 0);
        assert(rn == 0);
        close(cfd_rej);
    }

    /* Live SO_PEERCRED test: accept_uid permits explicit host UID. */
    int cfd_ok = connect_abstract_socket(socket_name);
    int32_t accepted = hyd_hyd1_daemon_accept_uid(daemon, 1000, (uint32_t)my_uid, true);
    assert(accepted >= 0);
    close(accepted);
    close(cfd_ok);

    /* Close removes state file when self-owned. */
    hyd_hyd1_daemon_close(daemon);
    assert(access(state_path, F_OK) != 0 && errno == ENOENT);

    /* Re-open, overwrite state file with a newer PID/token, and confirm close preserves it. */
    uint8_t sock_rnd2[4];
    assert(hyd_hyd1_random_bytes(sock_rnd2, sizeof(sock_rnd2)) == 0);
    char sock_hex2[9];
    encode_hex_lower(sock_rnd2, sizeof(sock_rnd2), sock_hex2);
    char socket_name2[64];
    int sk2 = snprintf(socket_name2, sizeof(socket_name2), "hyd1_test2_%ld_%s", (long)getpid(), sock_hex2);
    assert(sk2 > 0 && (size_t)sk2 < sizeof(socket_name2));

    uint8_t token2[HYD1_AUTH_TOKEN_LEN];
    uint64_t daemon2 = hyd_hyd1_daemon_open(socket_name2, state_path, jar_hash, token2);
    assert(daemon2 != 0u);

    const char *replacement =
        "version=1\npid=999999\njar_sha256=deadbeef\n"
        "token=00112233445566778899aabbccddeeff\nsocket=newer_daemon\n";
    FILE *fp = fopen(state_path, "wb");
    assert(fp != NULL);
    assert(fwrite(replacement, 1u, strlen(replacement), fp) == strlen(replacement));
    assert(fclose(fp) == 0);

    hyd_hyd1_daemon_close(daemon2);
    assert(access(state_path, F_OK) == 0);
    read_file_all(state_path, actual_state, sizeof(actual_state));
    assert(strcmp(actual_state, replacement) == 0);

    assert(unlink(state_path) == 0);
    assert(rmdir(dir) == 0);
}
#endif /* __linux__ */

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

static void decode_and_verify_png(const TestZlib *z, const uint8_t *png, int32_t png_len,
                                  uint32_t w, uint32_t h, uint8_t expected_ct,
                                  const uint8_t *expected_rgba) {
    static const uint8_t k_sig[8] = {0x89u, 'P', 'N', 'G', 0x0Du, 0x0Au, 0x1Au, 0x0Au};
    assert(png_len > 57);
    assert(memcmp(png, k_sig, 8u) == 0);

    uint64_t bpp = (expected_ct == 2u) ? 3u : 4u;
    uint64_t src_row_bytes = (uint64_t)w * bpp;
    uint64_t row_bytes = (uint64_t)w * 4u;
    uint64_t rgba_len = row_bytes * (uint64_t)h;

    assert(get_u32_be(png + 8u) == 13u);
    assert(memcmp(png + 12u, "IHDR", 4u) == 0);
    assert(get_u32_be(png + 16u) == w);
    assert(get_u32_be(png + 20u) == h);
    assert(png[24] == 8u && png[25] == expected_ct && png[26] == 0u && png[27] == 0u && png[28] == 0u);
    unsigned long ihdr_crc = z->crc32(0UL, NULL, 0u);
    ihdr_crc = z->crc32(ihdr_crc, png + 12u, 4u + 13u);
    assert(get_u32_be(png + 29u) == (uint32_t)(ihdr_crc & 0xFFFFFFFFUL));

    uint32_t idat_len = get_u32_be(png + 33u);
    assert(memcmp(png + 37u, "IDAT", 4u) == 0);
    assert(57u + (uint64_t)idat_len == (uint64_t)png_len);
    unsigned long idat_crc = z->crc32(0UL, NULL, 0u);
    idat_crc = z->crc32(idat_crc, png + 37u, 4u + idat_len);
    assert(get_u32_be(png + 41u + (uint64_t)idat_len) == (uint32_t)(idat_crc & 0xFFFFFFFFUL));

    uint64_t iend_off = 45u + (uint64_t)idat_len;
    assert(get_u32_be(png + iend_off) == 0u);
    assert(memcmp(png + iend_off + 4u, "IEND", 4u) == 0);
    unsigned long iend_crc = z->crc32(0UL, NULL, 0u);
    iend_crc = z->crc32(iend_crc, png + iend_off + 4u, 4u);
    assert(get_u32_be(png + iend_off + 8u) == (uint32_t)(iend_crc & 0xFFFFFFFFUL));

    uint64_t raw_len = (1u + src_row_bytes) * (uint64_t)h;
    uint8_t *raw = malloc((size_t)raw_len);
    assert(raw != NULL);
    unsigned long dest_len = (unsigned long)raw_len;
    assert(z->uncompress(raw, &dest_len, png + 41u, (unsigned long)idat_len) == 0);
    assert((uint64_t)dest_len == raw_len);

    uint8_t *decoded = malloc((size_t)rgba_len);
    uint8_t *unfilt = malloc((size_t)src_row_bytes);
    assert(decoded != NULL && unfilt != NULL);
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *src = raw + (uint64_t)y * (1u + src_row_bytes);
        uint8_t *dst = decoded + (uint64_t)y * row_bytes;
        assert(src[0] == 1u);
        memcpy(unfilt, src + 1u, (size_t)bpp);
        for (uint64_t x = bpp; x < src_row_bytes; x++) {
            unfilt[x] = (uint8_t)(src[1u + x] + unfilt[x - bpp]);
        }
        if (expected_ct == 2u) {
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
    assert(memcmp(decoded, expected_rgba, (size_t)rgba_len) == 0);

    free(unfilt);
    free(decoded);
    free(raw);
}

static void verify_srv_png_roundtrip(const TestZlib *z, uint32_t w, uint32_t h, int opaque) {
    uint64_t row_bytes = (uint64_t)w * 4u;
    uint64_t rgba_len = row_bytes * (uint64_t)h;
    uint8_t *rgba = malloc((size_t)rgba_len);
    assert(rgba != NULL);
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            uint64_t off = ((uint64_t)y * (uint64_t)w + (uint64_t)x) * 4u;
            rgba[off + 0u] = (uint8_t)((x * 13u + y * 5u) & 0xFFu);
            rgba[off + 1u] = (uint8_t)((x * 17u + y * 11u) & 0xFFu);
            rgba[off + 2u] = (uint8_t)((x * 23u + y * 19u) & 0xFFu);
            rgba[off + 3u] = (!opaque && ((x + y) % 3u == 0u)) ? 140u : 255u;
        }
    }

    uint64_t bound = hyd_srv_png_encode_bound(w, h);
    assert(bound > 57u && bound <= (uint64_t)INT32_MAX);
    uint8_t *png = malloc((size_t)bound);
    assert(png != NULL);

    /* Reject undersized caps cleanly. */
    assert(hyd_srv_png_encode_rgba(rgba, w, h, png, (uint32_t)(bound - 1u)) == -EINVAL);
    assert(hyd_srv_png_encode_rgba(rgba, w, h, png, 56u) == -EINVAL);

    int32_t png_len = hyd_srv_png_encode_rgba(rgba, w, h, png, (uint32_t)bound);
    assert(png_len > 57 && (uint64_t)png_len <= bound);
    decode_and_verify_png(z, png, png_len, w, h, opaque ? 2u : 6u, rgba);

    free(png);
    free(rgba);
}

static void verify_srv_png_premultiplied(const TestZlib *z) {
    /* 3x2 translucent premultiplied image covering partial alpha, zero alpha
     * (including non-zero stale RGB), opaque alpha, and out-of-range c > a. */
    const uint32_t w = 3u, h = 2u;
    static const uint8_t premul_rgba[24] = {
         64u, 128u,  32u, 128u,
          0u,   0u,   0u,   0u,
        200u, 100u,  50u, 255u,
        250u, 128u,   1u, 100u,
         15u,  25u,  35u,   0u,
        128u,  64u,  32u, 255u,
    };
    static const uint8_t expected_straight[24] = {
        128u, 255u,  64u, 128u,
          0u,   0u,   0u,   0u,
        200u, 100u,  50u, 255u,
        255u, 255u,   3u, 100u,
          0u,   0u,   0u,   0u,
        128u,  64u,  32u, 255u,
    };

    uint64_t bound = hyd_srv_png_encode_bound(w, h);
    assert(bound > 57u && bound <= (uint64_t)INT32_MAX);
    uint8_t *png = malloc((size_t)bound);
    assert(png != NULL);

    int32_t png_len = hyd_srv_png_encode_rgba_ex(premul_rgba, w, h, 1, png, (uint32_t)bound);
    assert(png_len > 57 && (uint64_t)png_len <= bound);
    decode_and_verify_png(z, png, png_len, w, h, 6u, expected_straight);

    /* Confirm straight-alpha mode leaves bytes untouched. */
    png_len = hyd_srv_png_encode_rgba_ex(premul_rgba, w, h, 0, png, (uint32_t)bound);
    assert(png_len > 57 && (uint64_t)png_len <= bound);
    decode_and_verify_png(z, png, png_len, w, h, 6u, premul_rgba);

    /* Opaque premultiplied image must still emit color type 2 (RGB). */
    static const uint8_t opaque_rgba[16] = {
        200u, 100u,  50u, 255u,
         10u,  20u,  30u, 255u,
        255u,   0u, 128u, 255u,
          0u, 255u,  64u, 255u,
    };
    bound = hyd_srv_png_encode_bound(2u, 2u);
    assert(bound > 57u && bound <= (uint64_t)INT32_MAX);
    free(png);
    png = malloc((size_t)bound);
    assert(png != NULL);
    png_len = hyd_srv_png_encode_rgba_ex(opaque_rgba, 2u, 2u, 1, png, (uint32_t)bound);
    assert(png_len > 57 && (uint64_t)png_len <= bound);
    decode_and_verify_png(z, png, png_len, 2u, 2u, 2u, opaque_rgba);

    free(png);
}

static void test_png_encode(void) {
    assert(hyd_srv_png_encode_bound(0u, 10u) == 0u);
    assert(hyd_srv_png_encode_bound(10u, 0u) == 0u);
    assert(hyd_srv_png_encode_bound(16385u, 1u) == 0u);
    assert(hyd_srv_png_encode_bound(1u, 16385u) == 0u);

    uint8_t dummy_in[16] = {0};
    uint8_t dummy_out[256] = {0};
    assert(hyd_srv_png_encode_rgba(NULL, 2u, 2u, dummy_out, 256u) == -EINVAL);
    assert(hyd_srv_png_encode_rgba(dummy_in, 2u, 2u, NULL, 256u) == -EINVAL);
    assert(hyd_srv_png_encode_rgba(dummy_in, 0u, 10u, dummy_out, 256u) == -EINVAL);
    assert(hyd_srv_png_encode_rgba(dummy_in, 10u, 0u, dummy_out, 256u) == -EINVAL);
    assert(hyd_srv_png_encode_rgba(dummy_in, 16385u, 1u, dummy_out, 256u) == -EINVAL);
    assert(hyd_srv_png_encode_rgba(dummy_in, 1u, 16385u, dummy_out, 256u) == -EINVAL);
    assert(hyd_srv_png_encode_rgba(dummy_in, 2u, 2u, dummy_out, 0u) == -EINVAL);
    assert(hyd_srv_png_encode_rgba(dummy_in, 2u, 2u, dummy_out, UINT32_MAX) == -EINVAL);
    assert(hyd_srv_png_encode_rgba_ex(NULL, 2u, 2u, 1, dummy_out, 256u) == -EINVAL);
    assert(hyd_srv_png_encode_rgba_ex(dummy_in, 2u, 2u, 1, NULL, 256u) == -EINVAL);

    TestZlib z;
    assert(load_test_zlib(&z));
    verify_srv_png_roundtrip(&z, 1u, 1u, 1);
    verify_srv_png_roundtrip(&z, 1u, 1u, 0);
    verify_srv_png_roundtrip(&z, 13u, 7u, 1);
    verify_srv_png_roundtrip(&z, 13u, 7u, 0);
    verify_srv_png_premultiplied(&z);
    dlclose(z.lib);
}

static void test_peer_disconnected(void) {
    /* Null handle reports disconnected. */
    assert(hyd_hyd1_peer_disconnected(0u) == 1);

    /* Connected socketpair reports still connected (both idle and with buffered data). */
    uint64_t a = 0u;
    uint64_t b = 0u;
    make_conn_pair(&a, &b);
    assert(hyd_hyd1_peer_disconnected(a) == 0);
    assert(hyd_hyd1_peer_disconnected(b) == 0);

    uint8_t ping_byte = 0x42u;
    assert(send(hyd_hyd1_conn_get_fd(b), &ping_byte, 1u, 0) == 1);
    assert(hyd_hyd1_peer_disconnected(a) == 0);

    /* Consume buffered byte, confirm still connected. */
    uint8_t sink = 0u;
    assert(recv(hyd_hyd1_conn_get_fd(a), &sink, 1u, 0) == 1);
    assert(sink == 0x42u);
    assert(hyd_hyd1_peer_disconnected(a) == 0);

    /* Closing peer fd reports disconnected on remaining handle. */
    hyd_hyd1_conn_close(b);
    assert(hyd_hyd1_peer_disconnected(a) == 1);
    hyd_hyd1_conn_close(a);

    /* Peer sending a byte and immediately closing still reports disconnected (POLLRDHUP/POLLHUP on Linux). */
    make_conn_pair(&a, &b);
    assert(send(hyd_hyd1_conn_get_fd(b), &ping_byte, 1u, 0) == 1);
    hyd_hyd1_conn_close(b);
#if defined(__linux__) && defined(POLLRDHUP)
    assert(hyd_hyd1_peer_disconnected(a) == 1);
#endif
    hyd_hyd1_conn_shutdown(a);
    assert(hyd_hyd1_peer_disconnected(a) == 1);
    hyd_hyd1_conn_close(a);
}

static void test_venc_warm_reattach_early_eos(void) {
    HydVencOutputStep step;

    /* 1. Empty EOS before first reattached keyframe -> returns -EPIPE (cold-open recovery). */
    bool waiting = true;
    hyd_srv_venc_eval_output(&waiting, false, false, false, true, false, false, false, &step);
    assert(waiting == true);
    assert(step.emit_payload == false);
    assert(step.end_loop == true);
    assert(step.exit_rc == -EPIPE);

    /* 2. CSD config + EOS before first reattached keyframe -> returns -EPIPE without emitting. */
    waiting = true;
    hyd_srv_venc_eval_output(&waiting, true, true, false, true, false, false, false, &step);
    assert(waiting == true);
    assert(step.emit_payload == false);
    assert(step.end_loop == true);
    assert(step.exit_rc == -EPIPE);

    /* 3. Non-key P-frame + EOS before first reattached keyframe -> returns -EPIPE (cold-open recovery). */
    waiting = true;
    hyd_srv_venc_eval_output(&waiting, true, false, false, true, false, false, false, &step);
    assert(waiting == true);
    assert(step.emit_payload == false);
    assert(step.retry_sync == true);
    assert(step.end_loop == true);
    assert(step.exit_rc == -EPIPE);

    /* 4. Paused keyframe + EOS before first keyframe emitted -> returns -EPIPE. */
    waiting = true;
    hyd_srv_venc_eval_output(&waiting, true, false, true, true, true, false, false, &step);
    assert(waiting == true);
    assert(step.emit_payload == false);
    assert(step.end_loop == true);
    assert(step.exit_rc == -EPIPE);

    /* 5. Normal reattach sequence: CSD -> dropped P-frame -> keyframe -> later EOS exits 0. */
    waiting = true;
    hyd_srv_venc_eval_output(&waiting, true, true, false, false, false, false, false, &step);
    assert(waiting == true && step.emit_payload == true && step.end_loop == false);

    hyd_srv_venc_eval_output(&waiting, true, false, false, false, false, false, false, &step);
    assert(waiting == true && step.emit_payload == false && step.retry_sync == true && step.end_loop == false);

    hyd_srv_venc_eval_output(&waiting, true, false, true, false, false, false, false, &step);
    assert(waiting == false && step.emit_payload == true && step.end_loop == false);

    hyd_srv_venc_eval_output(&waiting, false, false, false, true, false, false, false, &step);
    assert(waiting == false && step.emit_payload == false && step.end_loop == true && step.exit_rc == 0);

    /* 6. Keyframe + EOS in the same buffer emits keyframe and exits 0. */
    waiting = true;
    hyd_srv_venc_eval_output(&waiting, true, false, true, true, false, false, false, &step);
    assert(waiting == false && step.emit_payload == true && step.end_loop == true && step.exit_rc == 0);

    /* 7. Intentional stop or warm-detach EOS while waiting for keyframe exits 0 (not error). */
    waiting = true;
    hyd_srv_venc_eval_output(&waiting, false, false, false, true, false, true, false, &step);
    assert(step.end_loop == true && step.exit_rc == 0);

    waiting = true;
    hyd_srv_venc_eval_output(&waiting, false, false, false, true, false, false, true, &step);
    assert(step.end_loop == true && step.exit_rc == 0);

    /* 8. Cold open (waiting == false) empty EOS exits 0. */
    waiting = false;
    hyd_srv_venc_eval_output(&waiting, false, false, false, true, false, false, false, &step);
    assert(step.end_loop == true && step.exit_rc == 0);
}

static void test_event_frame_roundtrip_and_bounds(void) {
    assert(HYD1_FRAME_EVENT == 0x22u);
    assert(HYD1_RPC_STREAM_EVENTS == 21u);

    uint64_t tx = 0u;
    uint64_t rx = 0u;
    make_conn_pair(&tx, &rx);

    const char *ev_json =
        "{\"seq\":1,\"ts_ms\":1735300000000,\"kind\":\"activity\","
        "\"package\":\"com.example.app\",\"activity\":\".MainActivity\","
        "\"summary\":\"launched\",\"dropped\":0}";
    const size_t ev_len = strlen(ev_json);

    uint8_t buf[512];
    uint8_t type = 0u;
    uint8_t flags = 0xFFu;
    uint16_t stream_id = 0u;
    size_t len = 0u;

    assert(hyd_hyd1_write_frame(
               tx, HYD1_FRAME_EVENT, 0u, (uint16_t)HYD1_STREAM_RPC_MIN,
               (const uint8_t *)ev_json, ev_len) == 0);
    assert(hyd_hyd1_read_frame(rx, &type, &flags, &stream_id, buf, sizeof(buf), &len, 1000) == 0);
    assert(type == HYD1_FRAME_EVENT);
    assert(flags == 0u);
    assert(stream_id == (uint16_t)HYD1_STREAM_RPC_MIN);
    assert(len == ev_len);
    assert(memcmp(buf, ev_json, ev_len) == 0);

    /* Cached read round-trip. */
    const uint8_t *cached = NULL;
    assert(hyd_hyd1_write_frame(
               tx, HYD1_FRAME_EVENT, 0u, (uint16_t)(HYD1_STREAM_RPC_MIN + 2u),
               (const uint8_t *)ev_json, ev_len) == 0);
    assert(hyd_hyd1_read_frame_cached(
               rx, &type, &flags, &stream_id, &cached, HYD1_MAX_CTRL_LEN, &len, 1000) == 0);
    assert(type == HYD1_FRAME_EVENT);
    assert(flags == 0u);
    assert(stream_id == (uint16_t)(HYD1_STREAM_RPC_MIN + 2u));
    assert(len == ev_len);
    assert(cached != NULL && memcmp(cached, ev_json, ev_len) == 0);

    /* Write-side oversize rejection (> HYD1_MAX_CTRL_LEN) returns -EMSGSIZE. */
    uint8_t dummy = 0u;
    assert(hyd_hyd1_write_frame(
               tx, HYD1_FRAME_EVENT, 0u, (uint16_t)HYD1_STREAM_RPC_MIN,
               &dummy, (size_t)HYD1_MAX_CTRL_LEN + 1u) == -EMSGSIZE);

    hyd_hyd1_conn_close(tx);
    hyd_hyd1_conn_close(rx);

    /* Read-side oversize rejection (> HYD1_MAX_CTRL_LEN) returns -EMSGSIZE. */
    uint8_t over_hdr[HYD1_FRAME_HEADER_LEN];
    over_hdr[0] = (uint8_t)HYD1_FRAME_EVENT;
    over_hdr[1] = 0u;
    put_u16_be(over_hdr + 2, (uint16_t)HYD1_STREAM_RPC_MIN);
    put_u32_be(over_hdr + 4, (uint32_t)(HYD1_MAX_CTRL_LEN + 1u));

    make_conn_pair(&tx, &rx);
    assert(send(hyd_hyd1_conn_get_fd(tx), over_hdr, sizeof(over_hdr), 0) == (ssize_t)sizeof(over_hdr));
    assert(hyd_hyd1_read_frame(rx, &type, &flags, &stream_id, buf, sizeof(buf), &len, 1000) == -EMSGSIZE);
    hyd_hyd1_conn_close(tx);
    hyd_hyd1_conn_close(rx);

    make_conn_pair(&tx, &rx);
    assert(send(hyd_hyd1_conn_get_fd(tx), over_hdr, sizeof(over_hdr), 0) == (ssize_t)sizeof(over_hdr));
    assert(hyd_hyd1_read_frame_cached(
               rx, &type, &flags, &stream_id, &cached, HYD1_MAX_PAYLOAD_LEN, &len, 1000) == -EMSGSIZE);
    hyd_hyd1_conn_close(tx);
    hyd_hyd1_conn_close(rx);
}

typedef struct RetainWriterCtx {
    uint64_t conn;
    atomic_int started;
    atomic_int stop_owner;
    atomic_int saw_closed_rc;
    atomic_int write_count;
} RetainWriterCtx;

static void *retain_writer_thread(void *arg) {
    RetainWriterCtx *ctx = (RetainWriterCtx *)arg;
    uint8_t msg[32];
    memset(msg, 0x33, sizeof(msg));
    atomic_store_explicit(&ctx->started, 1, memory_order_release);
    for (int i = 0; i < 2000; i++) {
        int32_t rc = hyd_hyd1_write_frame(
            ctx->conn, HYD1_FRAME_EVENT, 0u, (uint16_t)HYD1_STREAM_RPC_MIN, msg, sizeof(msg));
        if (rc == 0) {
            atomic_fetch_add_explicit(&ctx->write_count, 1, memory_order_relaxed);
        } else {
            assert(rc == -EPIPE || rc == -ECONNRESET);
            atomic_store_explicit(&ctx->saw_closed_rc, 1, memory_order_release);
            break;
        }
        if (i == 10) {
            atomic_store_explicit(&ctx->stop_owner, 1, memory_order_release);
            while (atomic_load_explicit(&ctx->stop_owner, memory_order_acquire) != 2) {
                usleep(100);
            }
        }
        if (atomic_load_explicit(&ctx->stop_owner, memory_order_acquire) == 2 && i > 40) {
            break;
        }
    }
    hyd_hyd1_conn_close(ctx->conn);
    return NULL;
}

static void test_conn_retain_concurrent_shutdown_close(void) {
    assert(hyd_hyd1_conn_try_retain(0u) == 0u);

    uint64_t tx = 0u;
    uint64_t rx = 0u;
    make_conn_pair(&tx, &rx);

    uint64_t retained = hyd_hyd1_conn_try_retain(tx);
    assert(retained == tx);

    RetainWriterCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.conn = retained;
    atomic_init(&ctx.started, 0);
    atomic_init(&ctx.stop_owner, 0);
    atomic_init(&ctx.saw_closed_rc, 0);
    atomic_init(&ctx.write_count, 0);

    pthread_t th;
    assert(pthread_create(&th, NULL, retain_writer_thread, &ctx) == 0);

    while (atomic_load_explicit(&ctx.stop_owner, memory_order_acquire) == 0) {
        usleep(100);
    }

    /* Owner shuts down and releases its ref while writer still holds retained handle. */
    hyd_hyd1_conn_shutdown(tx);
    hyd_hyd1_conn_close(tx);
    atomic_store_explicit(&ctx.stop_owner, 2, memory_order_release);

    assert(pthread_join(th, NULL) == 0);
    assert(atomic_load_explicit(&ctx.write_count, memory_order_acquire) > 0);
    assert(atomic_load_explicit(&ctx.saw_closed_rc, memory_order_acquire) == 1);

    /* Drain any frames written before shutdown; once writer released final ref, rx sees EOF. */
    uint8_t buf[128];
    uint8_t type = 0u;
    uint8_t flags = 0u;
    uint16_t stream_id = 0u;
    size_t len = 0u;
    int32_t rc = 0;
    do {
        rc = hyd_hyd1_read_frame(rx, &type, &flags, &stream_id, buf, sizeof(buf), &len, 1000);
    } while (rc == 0);
    assert(rc == -EPIPE);
    hyd_hyd1_conn_close(rx);
}

int main(void) {
    test_consttime_eq();
    test_random_bytes_and_helpers();
    test_conn_roundtrip_and_bounds();
    test_conn_refcount_and_cached_read();
    test_conn_retain_concurrent_shutdown_close();
    test_event_frame_roundtrip_and_bounds();
    test_peer_disconnected();
    test_png_encode();
    test_venc_warm_reattach_early_eos();
#if defined(__linux__)
    test_linux_daemon_lifecycle();
#endif
    printf("PASS: test_hyd_hyd1\n");
    return 0;
}
