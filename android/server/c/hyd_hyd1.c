#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#  define _DARWIN_C_SOURCE
#elif !defined(_GNU_SOURCE)
#  define _GNU_SOURCE
#endif

#include "hyd_hyd1.h"
#include "hyd_android_sys.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#  define MSG_NOSIGNAL 0
#endif

#define HYD1_SHELL_UID 2000u
#define HYD1_ROOT_UID  0u

/* ==========================================================================
 * Endianness & encoding helpers
 * ========================================================================== */

static void hyd1_put_u16_be(uint8_t *dst, uint16_t v) {
    dst[0] = (uint8_t)((v >> 8) & 0xFFu);
    dst[1] = (uint8_t)(v & 0xFFu);
}

static void hyd1_put_u32_be(uint8_t *dst, uint32_t v) {
    dst[0] = (uint8_t)((v >> 24) & 0xFFu);
    dst[1] = (uint8_t)((v >> 16) & 0xFFu);
    dst[2] = (uint8_t)((v >> 8) & 0xFFu);
    dst[3] = (uint8_t)(v & 0xFFu);
}

static void hyd1_put_u64_be(uint8_t *dst, uint64_t v) {
    dst[0] = (uint8_t)((v >> 56) & 0xFFu);
    dst[1] = (uint8_t)((v >> 48) & 0xFFu);
    dst[2] = (uint8_t)((v >> 40) & 0xFFu);
    dst[3] = (uint8_t)((v >> 32) & 0xFFu);
    dst[4] = (uint8_t)((v >> 24) & 0xFFu);
    dst[5] = (uint8_t)((v >> 16) & 0xFFu);
    dst[6] = (uint8_t)((v >> 8) & 0xFFu);
    dst[7] = (uint8_t)(v & 0xFFu);
}

static uint16_t hyd1_get_u16_be(const uint8_t *src) {
    return (uint16_t)(((uint16_t)src[0] << 8) | (uint16_t)src[1]);
}

static uint32_t hyd1_get_u32_be(const uint8_t *src) {
    return ((uint32_t)src[0] << 24)
         | ((uint32_t)src[1] << 16)
         | ((uint32_t)src[2] << 8)
         | (uint32_t)src[3];
}

static void hyd1_encode_hex(const uint8_t *src, size_t len, char *out) {
    static const char k_hex[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        out[i * 2u] = k_hex[(src[i] >> 4) & 0x0Fu];
        out[i * 2u + 1u] = k_hex[src[i] & 0x0Fu];
    }
    out[len * 2u] = '\0';
}

static void hyd1_zero_volatile(uint8_t *buf, size_t len) {
    volatile uint8_t *p = (volatile uint8_t *)buf;
    for (size_t i = 0; i < len; i++) {
        p[i] = 0u;
    }
}

static bool hyd1_is_ctrl_frame_type(uint8_t type) {
    return type != HYD1_FRAME_VIDEO
        && type != HYD1_FRAME_AUDIO
        && type != HYD1_FRAME_RPC_REQ
        && type != HYD1_FRAME_RPC_RESP;
}

static bool hyd1_has_unsafe_line_char(const char *s) {
    if (!s) {
        return true;
    }
    for (const char *p = s; *p != '\0'; p++) {
        unsigned char c = (unsigned char)*p;
        if (c < 0x20u || c == 0x7Fu) {
            return true;
        }
    }
    return false;
}

/* ==========================================================================
 * Clock & crypto primitives
 * ========================================================================== */

uint64_t hyd_hyd1_mono_us(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0u;
    }
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000L);
}

bool hyd_hyd1_consttime_eq(const uint8_t *a, const uint8_t *b, size_t len) {
    if (len == 0u) {
        return true;
    }
    if (!a || !b) {
        return false;
    }
    volatile uint8_t diff = 0u;
    for (size_t i = 0; i < len; i++) {
        diff = (uint8_t)(diff | (uint8_t)(a[i] ^ b[i]));
    }
    return diff == 0u;
}

int32_t hyd_hyd1_random_bytes(uint8_t *out, size_t len) {
    if (len == 0u) {
        return 0;
    }
    if (!out) {
        return -EINVAL;
    }
    size_t off = 0u;
#if defined(__linux__) && defined(SYS_getrandom)
    bool use_urandom = false;
    while (off < len) {
        long n = syscall(SYS_getrandom, out + off, len - off, 0u);
        if (n > 0) {
            off += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && errno == ENOSYS) {
            use_urandom = true;
            break;
        } else {
            return -(n < 0 ? errno : EIO);
        }
    }
    if (!use_urandom) {
        return 0;
    }
#endif
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return -errno;
    }
    while (off < len) {
        ssize_t n = read(fd, out + off, len - off);
        if (n > 0) {
            off += (size_t)n;
        } else if (n == 0) {
            close(fd);
            return -EIO;
        } else if (errno == EINTR) {
            continue;
        } else {
            int e = errno;
            close(fd);
            return -e;
        }
    }
    close(fd);
    return 0;
}

bool hyd_hyd1_check_peer_uid(uint32_t peer_uid, uint32_t extra_allowed_uid, bool allow_extra) {
    if (peer_uid == HYD1_SHELL_UID || peer_uid == HYD1_ROOT_UID) {
        return true;
    }
    if (allow_extra && peer_uid == extra_allowed_uid) {
        return true;
    }
    return false;
}

/* ==========================================================================
 * Daemon state & atomic 0600 state file management
 * ========================================================================== */

typedef struct HydDaemon {
    int listen_fd;
    int wake_rfd;
    int wake_wfd;
    atomic_int shutdown_flag;
    uint8_t token[HYD1_AUTH_TOKEN_LEN];
    char token_hex[HYD1_AUTH_TOKEN_LEN * 2u + 1u];
    char state_path[PATH_MAX];
    pid_t pid;
} HydDaemon;

static int hyd1_make_pipe_cloexec_nonblock(int fds[2]) {
#if defined(__linux__) && defined(O_CLOEXEC) && defined(O_NONBLOCK)
    return pipe2(fds, O_CLOEXEC | O_NONBLOCK);
#else
    if (pipe(fds) != 0) {
        return -1;
    }
    for (int i = 0; i < 2; i++) {
        int fdf = fcntl(fds[i], F_GETFD, 0);
        if (fdf >= 0) {
            (void)fcntl(fds[i], F_SETFD, fdf | FD_CLOEXEC);
        }
        int fl = fcntl(fds[i], F_GETFL, 0);
        if (fl >= 0) {
            (void)fcntl(fds[i], F_SETFL, fl | O_NONBLOCK);
        }
    }
    return 0;
#endif
}

static int hyd1_write_all_fd(int fd, const char *buf, size_t len) {
    size_t off = 0u;
    while (off < len) {
        ssize_t w = write(fd, buf + off, len - off);
        if (w > 0) {
            off += (size_t)w;
        } else if (w == 0) {
            return -EIO;
        } else if (errno == EINTR) {
            continue;
        } else {
            return -errno;
        }
    }
    return 0;
}

static int hyd1_write_state_atomic(
    const char *state_path,
    pid_t pid,
    const char *jar_sha256,
    const char *token_hex,
    const char *socket_name) {
    char body[1024];
    int blen = snprintf(
        body,
        sizeof(body),
        "version=%u\npid=%ld\njar_sha256=%s\ntoken=%s\nsocket=%s\n",
        (unsigned)HYD1_PROTO_VERSION,
        (long)pid,
        jar_sha256,
        token_hex,
        socket_name);
    if (blen <= 0 || (size_t)blen >= sizeof(body)) {
        return -ENAMETOOLONG;
    }

    char tmp_path[PATH_MAX];
    int fd = -1;
    for (int attempt = 0; attempt < 8; attempt++) {
        int n;
        if (attempt == 0) {
            n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%ld", state_path, (long)pid);
        } else {
            uint8_t rnd[4];
            if (hyd_hyd1_random_bytes(rnd, sizeof(rnd)) != 0) {
                return -EIO;
            }
            char rhex[9];
            hyd1_encode_hex(rnd, sizeof(rnd), rhex);
            n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%ld.%s", state_path, (long)pid, rhex);
        }
        if (n <= 0 || (size_t)n >= sizeof(tmp_path)) {
            return -ENAMETOOLONG;
        }
        int flags = O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW;
#ifdef O_CLOEXEC
        flags |= O_CLOEXEC;
#endif
        fd = open(tmp_path, flags, 0600);
        if (fd >= 0) {
            break;
        }
        if (errno != EEXIST) {
            return -errno;
        }
    }
    if (fd < 0) {
        return -EEXIST;
    }

    int rc = hyd1_write_all_fd(fd, body, (size_t)blen);
    if (rc == 0 && fchmod(fd, 0600) != 0) {
        rc = -errno;
    }
    if (rc == 0 && fsync(fd) != 0) {
        rc = -errno;
    }
    if (close(fd) != 0 && rc == 0) {
        rc = -errno;
    }
    if (rc != 0) {
        (void)unlink(tmp_path);
        return rc;
    }
    if (rename(tmp_path, state_path) != 0) {
        rc = -errno;
        (void)unlink(tmp_path);
        return rc;
    }
    return 0;
}

static bool hyd1_state_matches_self(const char *state_path, pid_t self_pid, const char *self_token_hex) {
    int flags = O_RDONLY | O_NOFOLLOW;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
    int fd = open(state_path, flags);
    if (fd < 0) {
        return false;
    }
    char buf[1024];
    size_t total = 0u;
    while (total < sizeof(buf) - 1u) {
        ssize_t n = read(fd, buf + total, sizeof(buf) - 1u - total);
        if (n > 0) {
            total += (size_t)n;
        } else if (n == 0) {
            break;
        } else if (errno == EINTR) {
            continue;
        } else {
            close(fd);
            return false;
        }
    }
    close(fd);
    buf[total] = '\0';

    char expect_pid[64];
    int plen = snprintf(expect_pid, sizeof(expect_pid), "pid=%ld", (long)self_pid);
    if (plen <= 0 || (size_t)plen >= sizeof(expect_pid)) {
        return false;
    }
    char expect_tok[HYD1_AUTH_TOKEN_LEN * 2u + 16u];
    int tlen = snprintf(expect_tok, sizeof(expect_tok), "token=%s", self_token_hex);
    if (tlen <= 0 || (size_t)tlen >= sizeof(expect_tok)) {
        return false;
    }

    bool pid_ok = false;
    bool tok_ok = false;
    char *line = buf;
    while (*line != '\0') {
        char *nl = strchr(line, '\n');
        size_t llen = nl ? (size_t)(nl - line) : strlen(line);
        if (llen == (size_t)plen && memcmp(line, expect_pid, llen) == 0) {
            pid_ok = true;
        } else if (llen == (size_t)tlen &&
                   hyd_hyd1_consttime_eq((const uint8_t *)line, (const uint8_t *)expect_tok, llen)) {
            tok_ok = true;
        }
        if (!nl) {
            break;
        }
        line = nl + 1;
    }
    return pid_ok && tok_ok;
}

uint64_t hyd_hyd1_daemon_open(
    const char *socket_name,
    const char *state_path,
    const char *jar_sha256,
    uint8_t out_token[HYD1_AUTH_TOKEN_LEN]) {
    if (!socket_name || socket_name[0] == '\0' || !state_path || state_path[0] == '\0' ||
        !jar_sha256 || !out_token) {
        return 0u;
    }
    size_t sock_len = strlen(socket_name);
    size_t state_len = strlen(state_path);
    size_t hash_len = strlen(jar_sha256);
    struct sockaddr_un addr;
    if (sock_len + 1u > sizeof(addr.sun_path) || state_len >= PATH_MAX - 32u || hash_len > 128u) {
        return 0u;
    }
    if (hyd1_has_unsafe_line_char(socket_name) || hyd1_has_unsafe_line_char(jar_sha256)) {
        return 0u;
    }

    HydDaemon *d = calloc(1, sizeof(*d));
    if (!d) {
        return 0u;
    }
    d->listen_fd = -1;
    d->wake_rfd = -1;
    d->wake_wfd = -1;
    atomic_init(&d->shutdown_flag, 0);
    d->pid = getpid();
    memcpy(d->state_path, state_path, state_len + 1u);

    int wake[2] = {-1, -1};
    if (hyd1_make_pipe_cloexec_nonblock(wake) != 0) {
        hyd_srv_log(HYD_LOG_ERROR, "hyd1 wakeup pipe failed: %s", strerror(errno));
        free(d);
        return 0u;
    }
    d->wake_rfd = wake[0];
    d->wake_wfd = wake[1];

#if defined(__linux__)
    int lfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
#else
    int lfd = socket(AF_UNIX, SOCK_STREAM, 0);
#endif
    if (lfd < 0) {
        hyd_srv_log(HYD_LOG_ERROR, "hyd1 socket failed: %s", strerror(errno));
        goto fail;
    }
#if !defined(__linux__)
    {
        int fdf = fcntl(lfd, F_GETFD, 0);
        if (fdf >= 0) (void)fcntl(lfd, F_SETFD, fdf | FD_CLOEXEC);
    }
#endif
    d->listen_fd = lfd;

    int one = 1;
    (void)setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

#if defined(__linux__)
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    addr.sun_path[0] = '\0';
    memcpy(addr.sun_path + 1, socket_name, sock_len);
    socklen_t addr_len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1u + sock_len);
    if (bind(lfd, (const struct sockaddr *)&addr, addr_len) != 0) {
        hyd_srv_log(HYD_LOG_ERROR, "hyd1 bind abstract '%s' failed: %s", socket_name, strerror(errno));
        goto fail;
    }
#else
    hyd_srv_log(HYD_LOG_ERROR, "abstract Unix sockets require Linux/Android");
    goto fail;
#endif

    if (listen(lfd, 16) != 0) {
        hyd_srv_log(HYD_LOG_ERROR, "hyd1 listen failed: %s", strerror(errno));
        goto fail;
    }

    int32_t rrc = hyd_hyd1_random_bytes(d->token, HYD1_AUTH_TOKEN_LEN);
    if (rrc != 0) {
        hyd_srv_log(HYD_LOG_ERROR, "hyd1 CSPRNG failed: %s", strerror(-rrc));
        goto fail;
    }
    hyd1_encode_hex(d->token, HYD1_AUTH_TOKEN_LEN, d->token_hex);

    int wrc = hyd1_write_state_atomic(state_path, d->pid, jar_sha256, d->token_hex, socket_name);
    if (wrc != 0) {
        hyd_srv_log(HYD_LOG_ERROR, "hyd1 state write '%s' failed: %s", state_path, strerror(-wrc));
        goto fail;
    }

    memcpy(out_token, d->token, HYD1_AUTH_TOKEN_LEN);
    return (uint64_t)(uintptr_t)d;

fail:
    if (d->listen_fd >= 0) close(d->listen_fd);
    if (d->wake_rfd >= 0) close(d->wake_rfd);
    if (d->wake_wfd >= 0) close(d->wake_wfd);
    hyd1_zero_volatile(d->token, sizeof(d->token));
    hyd1_zero_volatile((uint8_t *)d->token_hex, sizeof(d->token_hex));
    free(d);
    return 0u;
}

int32_t hyd_hyd1_daemon_accept_uid(
    uint64_t daemon_handle,
    int32_t timeout_ms,
    uint32_t extra_allowed_uid,
    bool allow_extra) {
    HydDaemon *d = (HydDaemon *)(uintptr_t)daemon_handle;
    if (!d || d->listen_fd < 0) {
        return -EINVAL;
    }
    uint64_t deadline_us = 0u;
    bool has_deadline = timeout_ms >= 0;
    if (has_deadline) {
        deadline_us = hyd_hyd1_mono_us() + (uint64_t)timeout_ms * 1000ULL;
    }

    for (;;) {
        if (atomic_load_explicit(&d->shutdown_flag, memory_order_acquire) != 0) {
            return -ECANCELED;
        }
        int wait_ms = -1;
        if (has_deadline) {
            uint64_t now = hyd_hyd1_mono_us();
            if (now >= deadline_us) {
                wait_ms = 0;
            } else {
                uint64_t rem_ms = (deadline_us - now + 999ULL) / 1000ULL;
                wait_ms = rem_ms > (uint64_t)INT_MAX ? INT_MAX : (int)rem_ms;
            }
        }

        struct pollfd pfds[2];
        pfds[0].fd = d->listen_fd;
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;
        pfds[1].fd = d->wake_rfd;
        pfds[1].events = POLLIN;
        pfds[1].revents = 0;

        int pr = poll(pfds, 2u, wait_ms);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -errno;
        }
        if (pr == 0) {
            return -EAGAIN;
        }
        if (atomic_load_explicit(&d->shutdown_flag, memory_order_acquire) != 0 ||
            (pfds[1].revents & POLLIN) != 0) {
            return -ECANCELED;
        }
        if ((pfds[0].revents & (POLLERR | POLLNVAL | POLLHUP)) != 0) {
            return -EPIPE;
        }
        if ((pfds[0].revents & POLLIN) == 0) {
            continue;
        }

#if defined(__linux__) && defined(SOCK_CLOEXEC)
        int cfd = accept4(d->listen_fd, NULL, NULL, SOCK_CLOEXEC);
#else
        int cfd = accept(d->listen_fd, NULL, NULL);
        if (cfd >= 0) {
            int fdf = fcntl(cfd, F_GETFD, 0);
            if (fdf >= 0) (void)fcntl(cfd, F_SETFD, fdf | FD_CLOEXEC);
        }
#endif
        if (cfd < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
            return -errno;
        }

#if defined(__linux__) && defined(SO_PEERCRED)
        struct ucred cred;
        socklen_t clen = sizeof(cred);
        if (getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &cred, &clen) != 0 || clen != sizeof(cred)) {
            hyd_srv_log(HYD_LOG_WARN, "hyd1 rejected peer: SO_PEERCRED unavailable (%s)", strerror(errno));
            close(cfd);
            continue;
        }
        if (!hyd_hyd1_check_peer_uid((uint32_t)cred.uid, extra_allowed_uid, allow_extra)) {
            hyd_srv_log(
                HYD_LOG_WARN,
                "hyd1 rejected unauthorized peer uid=%u pid=%ld",
                (unsigned)cred.uid,
                (long)cred.pid);
            close(cfd);
            continue;
        }
#else
        (void)extra_allowed_uid;
        (void)allow_extra;
#endif
        return cfd;
    }
}

int32_t hyd_hyd1_daemon_accept(uint64_t daemon_handle, int32_t timeout_ms) {
    return hyd_hyd1_daemon_accept_uid(daemon_handle, timeout_ms, 0u, false);
}

bool hyd_hyd1_daemon_verify_token(uint64_t daemon_handle, const uint8_t *token, size_t token_len) {
    HydDaemon *d = (HydDaemon *)(uintptr_t)daemon_handle;
    if (!d || !token || token_len != HYD1_AUTH_TOKEN_LEN) {
        return false;
    }
    return hyd_hyd1_consttime_eq(d->token, token, HYD1_AUTH_TOKEN_LEN);
}

void hyd_hyd1_daemon_shutdown(uint64_t daemon_handle) {
    HydDaemon *d = (HydDaemon *)(uintptr_t)daemon_handle;
    if (!d) {
        return;
    }
    atomic_store_explicit(&d->shutdown_flag, 1, memory_order_release);
    if (d->wake_wfd >= 0) {
        uint8_t b = 1u;
        ssize_t w;
        do {
            w = write(d->wake_wfd, &b, 1u);
        } while (w < 0 && errno == EINTR);
    }
}

void hyd_hyd1_daemon_close(uint64_t daemon_handle) {
    HydDaemon *d = (HydDaemon *)(uintptr_t)daemon_handle;
    if (!d) {
        return;
    }
    hyd_hyd1_daemon_shutdown(daemon_handle);
    if (d->state_path[0] != '\0' && hyd1_state_matches_self(d->state_path, d->pid, d->token_hex)) {
        (void)unlink(d->state_path);
    }
    if (d->listen_fd >= 0) {
        close(d->listen_fd);
        d->listen_fd = -1;
    }
    if (d->wake_rfd >= 0) {
        close(d->wake_rfd);
        d->wake_rfd = -1;
    }
    if (d->wake_wfd >= 0) {
        close(d->wake_wfd);
        d->wake_wfd = -1;
    }
    hyd1_zero_volatile(d->token, sizeof(d->token));
    hyd1_zero_volatile((uint8_t *)d->token_hex, sizeof(d->token_hex));
    free(d);
}

/* ==========================================================================
 * Multiplexed Hyd1Conn (scatter-gather sendmsg + deadline-bounded read)
 * ========================================================================== */

typedef struct Hyd1Conn {
    atomic_int fd;
    pthread_mutex_t fd_mu;
    pthread_mutex_t write_mu;
    atomic_int closed;
    atomic_int refcount;
    uint8_t *rx_scratch;
    size_t rx_scratch_cap;
} Hyd1Conn;

uint64_t hyd_hyd1_conn_wrap(int fd) {
    if (fd < 0) {
        return 0u;
    }
#if defined(__APPLE__) && defined(SO_NOSIGPIPE)
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    (void)hyd_srv_socket_set_sndtimeo(fd, HYD_SRV_SEND_TIMEOUT_MS);
    Hyd1Conn *c = calloc(1, sizeof(*c));
    if (!c) {
        return 0u;
    }
    atomic_init(&c->fd, fd);
    pthread_mutex_init(&c->fd_mu, NULL);
    pthread_mutex_init(&c->write_mu, NULL);
    atomic_init(&c->closed, 0);
    atomic_init(&c->refcount, 1);
    c->rx_scratch = NULL;
    c->rx_scratch_cap = 0u;
    return (uint64_t)(uintptr_t)c;
}

uint64_t hyd_hyd1_conn_try_retain(uint64_t conn_handle) {
    Hyd1Conn *c = (Hyd1Conn *)(uintptr_t)conn_handle;
    if (!c) {
        return 0u;
    }
    int cur = atomic_load_explicit(&c->refcount, memory_order_acquire);
    while (cur > 0) {
        if (atomic_compare_exchange_weak_explicit(
                &c->refcount, &cur, cur + 1, memory_order_acq_rel, memory_order_acquire)) {
            return conn_handle;
        }
    }
    return 0u;
}

void hyd_hyd1_conn_retain(uint64_t conn_handle) {
    (void)hyd_hyd1_conn_try_retain(conn_handle);
}

void hyd_hyd1_conn_release(uint64_t conn_handle) {
    Hyd1Conn *c = (Hyd1Conn *)(uintptr_t)conn_handle;
    if (!c) {
        return;
    }
    int prev = atomic_fetch_sub_explicit(&c->refcount, 1, memory_order_acq_rel);
    if (prev != 1) {
        return;
    }
    atomic_store_explicit(&c->closed, 1, memory_order_release);
    pthread_mutex_lock(&c->fd_mu);
    int fd = atomic_exchange_explicit(&c->fd, -1, memory_order_acq_rel);
    pthread_mutex_unlock(&c->fd_mu);
    if (fd >= 0) {
        close(fd);
    }
    free(c->rx_scratch);
    c->rx_scratch = NULL;
    c->rx_scratch_cap = 0u;
    pthread_mutex_destroy(&c->fd_mu);
    pthread_mutex_destroy(&c->write_mu);
    free(c);
}

int32_t hyd_hyd1_conn_get_fd(uint64_t conn_handle) {
    Hyd1Conn *c = (Hyd1Conn *)(uintptr_t)conn_handle;
    return c ? atomic_load_explicit(&c->fd, memory_order_acquire) : -1;
}

int32_t hyd_hyd1_peer_disconnected(uint64_t conn_handle) {
    Hyd1Conn *c = (Hyd1Conn *)(uintptr_t)conn_handle;
    if (!c) {
        return 1;
    }
    int fd = atomic_load_explicit(&c->fd, memory_order_acquire);
    if (fd < 0) {
        return 1;
    }
    if (atomic_load_explicit(&c->closed, memory_order_acquire) != 0) {
        return 1;
    }
    short events = POLLHUP | POLLERR;
#ifdef POLLRDHUP
    events |= POLLRDHUP;
#endif
    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = events;
    pfd.revents = 0;
    int pr = poll(&pfd, 1u, 0);
    if (pr < 0) {
        if (errno == EINTR) {
            return 0;
        }
        return 1;
    }
    if (pr > 0) {
        short mask = POLLHUP | POLLERR | POLLNVAL;
#ifdef POLLRDHUP
        mask |= POLLRDHUP;
#endif
        if ((pfd.revents & mask) != 0) {
            return 1;
        }
    }
    uint8_t tmp = 0u;
    ssize_t rn = recv(fd, &tmp, 1u, MSG_PEEK | MSG_DONTWAIT);
    if (rn == 0) {
        return 1;
    }
    if (rn < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            return 0;
        }
        return 1;
    }
    return 0;
}

void hyd_hyd1_conn_shutdown(uint64_t conn_handle) {
    Hyd1Conn *c = (Hyd1Conn *)(uintptr_t)conn_handle;
    if (!c) {
        return;
    }
    atomic_store_explicit(&c->closed, 1, memory_order_release);
    pthread_mutex_lock(&c->fd_mu);
    int fd = atomic_load_explicit(&c->fd, memory_order_acquire);
    if (fd >= 0) {
        (void)shutdown(fd, SHUT_RDWR);
    }
    pthread_mutex_unlock(&c->fd_mu);
}

void hyd_hyd1_conn_close(uint64_t conn_handle) {
    hyd_hyd1_conn_release(conn_handle);
}

static int32_t hyd1_send_iov(Hyd1Conn *c, struct iovec *iov, int iov_count) {
    if (!c) {
        return -EINVAL;
    }
    int fd = atomic_load_explicit(&c->fd, memory_order_acquire);
    if (fd < 0) {
        return -EINVAL;
    }
    pthread_mutex_lock(&c->write_mu);
    fd = atomic_load_explicit(&c->fd, memory_order_acquire);
    if (fd < 0 || atomic_load_explicit(&c->closed, memory_order_acquire) != 0) {
        pthread_mutex_unlock(&c->write_mu);
        return -EPIPE;
    }
    int start = 0;
    int32_t rc = 0;
    while (start < iov_count) {
        struct msghdr msg;
        memset(&msg, 0, sizeof(msg));
        msg.msg_iov = &iov[start];
        msg.msg_iovlen = (size_t)(iov_count - start);
        ssize_t n = sendmsg(fd, &msg, MSG_NOSIGNAL);
        if (n > 0) {
            size_t rem = (size_t)n;
            while (start < iov_count && rem >= iov[start].iov_len) {
                rem -= iov[start].iov_len;
                start++;
            }
            if (start < iov_count && rem > 0) {
                iov[start].iov_base = (uint8_t *)iov[start].iov_base + rem;
                iov[start].iov_len -= rem;
            }
        } else if (n == 0) {
            rc = -EPIPE;
            break;
        } else if (errno == EINTR) {
            continue;
        } else {
            rc = -errno;
            break;
        }
    }
    pthread_mutex_unlock(&c->write_mu);
    return rc;
}

int32_t hyd_hyd1_write_frame(
    uint64_t conn_handle,
    uint8_t type,
    uint8_t flags,
    uint16_t stream_id,
    const uint8_t *payload,
    size_t len) {
    Hyd1Conn *c = (Hyd1Conn *)(uintptr_t)conn_handle;
    if (!c || (!payload && len > 0u)) {
        return -EINVAL;
    }
    if (len > HYD1_MAX_PAYLOAD_LEN || (hyd1_is_ctrl_frame_type(type) && len > HYD1_MAX_CTRL_LEN)) {
        return -EMSGSIZE;
    }
    uint8_t hdr[HYD1_FRAME_HEADER_LEN];
    hdr[0] = type;
    hdr[1] = flags;
    hyd1_put_u16_be(hdr + 2, stream_id);
    hyd1_put_u32_be(hdr + 4, (uint32_t)len);

    struct iovec iov[2];
    iov[0].iov_base = hdr;
    iov[0].iov_len = sizeof(hdr);
    int count = 1;
    if (len > 0u) {
        iov[1].iov_base = (void *)payload;
        iov[1].iov_len = len;
        count = 2;
    }
    return hyd1_send_iov(c, iov, count);
}

int32_t hyd_hyd1_write_video_packet(
    uint64_t conn_handle,
    uint8_t flags,
    uint64_t pts_us,
    uint64_t capture_us,
    uint64_t encode_done_us,
    const uint8_t *data,
    size_t len) {
    Hyd1Conn *c = (Hyd1Conn *)(uintptr_t)conn_handle;
    if (!c || (!data && len > 0u)) {
        return -EINVAL;
    }
    if (len > HYD1_MAX_PAYLOAD_LEN - HYD1_VIDEO_TS_HEADER_LEN) {
        return -EMSGSIZE;
    }
    uint8_t hdr[HYD1_FRAME_HEADER_LEN];
    hdr[0] = HYD1_FRAME_VIDEO;
    hdr[1] = flags;
    hyd1_put_u16_be(hdr + 2, (uint16_t)HYD1_STREAM_VIDEO);
    hyd1_put_u32_be(hdr + 4, (uint32_t)(HYD1_VIDEO_TS_HEADER_LEN + len));

    uint8_t ts[HYD1_VIDEO_TS_HEADER_LEN];
    hyd1_put_u64_be(ts, pts_us);
    hyd1_put_u64_be(ts + 8, capture_us);
    hyd1_put_u64_be(ts + 16, encode_done_us);

    struct iovec iov[3];
    iov[0].iov_base = hdr;
    iov[0].iov_len = sizeof(hdr);
    iov[1].iov_base = ts;
    iov[1].iov_len = sizeof(ts);
    int count = 2;
    if (len > 0u) {
        iov[2].iov_base = (void *)data;
        iov[2].iov_len = len;
        count = 3;
    }
    return hyd1_send_iov(c, iov, count);
}

int32_t hyd_hyd1_write_video_reset(
    uint64_t conn_handle,
    uint32_t width,
    uint32_t height,
    uint32_t flags) {
    /* Wire layout matching pkg/proto/hyd1.blood Hyd1VideoReset: [width: u32 BE, height: u32 BE, flags: u32 BE]. */
    uint8_t buf[HYD1_VIDEO_RESET_LEN];
    hyd1_put_u32_be(buf, width);
    hyd1_put_u32_be(buf + 4, height);
    hyd1_put_u32_be(buf + 8, flags);
    return hyd_hyd1_write_frame(
        conn_handle,
        HYD1_FRAME_VIDEO,
        (uint8_t)HYD1_FLAG_SESSION_RESET,
        (uint16_t)HYD1_STREAM_VIDEO,
        buf,
        sizeof(buf));
}

int32_t hyd_hyd1_write_audio_packet(
    uint64_t conn_handle,
    uint8_t flags,
    uint64_t pts_us,
    uint64_t capture_us,
    const uint8_t *data,
    size_t len) {
    Hyd1Conn *c = (Hyd1Conn *)(uintptr_t)conn_handle;
    if (!c || (!data && len > 0u)) {
        return -EINVAL;
    }
    if (len > HYD1_MAX_PAYLOAD_LEN - HYD1_AUDIO_TS_HEADER_LEN) {
        return -EMSGSIZE;
    }
    uint8_t hdr[HYD1_FRAME_HEADER_LEN];
    hdr[0] = HYD1_FRAME_AUDIO;
    hdr[1] = flags;
    hyd1_put_u16_be(hdr + 2, (uint16_t)HYD1_STREAM_AUDIO);
    hyd1_put_u32_be(hdr + 4, (uint32_t)(HYD1_AUDIO_TS_HEADER_LEN + len));

    uint8_t ts[HYD1_AUDIO_TS_HEADER_LEN];
    hyd1_put_u64_be(ts, pts_us);
    hyd1_put_u64_be(ts + 8, capture_us);

    struct iovec iov[3];
    iov[0].iov_base = hdr;
    iov[0].iov_len = sizeof(hdr);
    iov[1].iov_base = ts;
    iov[1].iov_len = sizeof(ts);
    int count = 2;
    if (len > 0u) {
        iov[2].iov_base = (void *)data;
        iov[2].iov_len = len;
        count = 3;
    }
    return hyd1_send_iov(c, iov, count);
}

int32_t hyd_hyd1_write_error(
    uint64_t conn_handle,
    uint16_t stream_id,
    uint32_t error_code,
    const char *msg,
    size_t msg_len) {
    if (!msg && msg_len > 0u) {
        return -EINVAL;
    }
    size_t mlen = msg_len;
    if (mlen > 4096u) {
        mlen = 4096u;
    }
    /* Wire layout matching pkg/proto/hyd1.blood Hyd1ErrorFrame: [code: u32 BE, msg_len: u32 BE, utf8]. */
    uint8_t buf[8 + 4096];
    hyd1_put_u32_be(buf, error_code);
    hyd1_put_u32_be(buf + 4, (uint32_t)mlen);
    if (mlen > 0u) {
        memcpy(buf + 8, msg, mlen);
    }
    return hyd_hyd1_write_frame(conn_handle, HYD1_FRAME_ERROR, 0u, stream_id, buf, 8u + mlen);
}

static int32_t hyd1_read_exact(
    Hyd1Conn *c,
    uint8_t *dst,
    size_t len,
    bool has_deadline,
    uint64_t deadline_us) {
    size_t got = 0u;
    while (got < len) {
        if (atomic_load_explicit(&c->closed, memory_order_acquire) != 0) {
            return -EPIPE;
        }
        int fd = atomic_load_explicit(&c->fd, memory_order_acquire);
        if (fd < 0) {
            return -EPIPE;
        }
        int wait_ms = -1;
        if (has_deadline) {
            uint64_t now = hyd_hyd1_mono_us();
            if (now >= deadline_us) {
                return -EAGAIN;
            }
            uint64_t rem_ms = (deadline_us - now + 999ULL) / 1000ULL;
            wait_ms = rem_ms > (uint64_t)INT_MAX ? INT_MAX : (int)rem_ms;
        }
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1u, wait_ms);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -errno;
        }
        if (pr == 0) {
            return -EAGAIN;
        }
        if ((pfd.revents & (POLLERR | POLLNVAL)) != 0) {
            return -EPIPE;
        }
        ssize_t n = recv(fd, dst + got, len - got, 0);
        if (n > 0) {
            got += (size_t)n;
        } else if (n == 0) {
            return -EPIPE;
        } else if (errno == EINTR) {
            continue;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            continue;
        } else {
            return -errno;
        }
    }
    return 0;
}

int32_t hyd_hyd1_read_frame(
    uint64_t conn_handle,
    uint8_t *out_type,
    uint8_t *out_flags,
    uint16_t *out_stream_id,
    uint8_t *out_buf,
    size_t max_cap,
    size_t *out_len,
    int32_t timeout_ms) {
    Hyd1Conn *c = (Hyd1Conn *)(uintptr_t)conn_handle;
    if (!c || atomic_load_explicit(&c->fd, memory_order_acquire) < 0 || !out_type || !out_flags ||
        !out_stream_id || !out_len || (!out_buf && max_cap > 0u)) {
        return -EINVAL;
    }
    bool has_deadline = timeout_ms >= 0;
    uint64_t deadline_us = has_deadline
        ? hyd_hyd1_mono_us() + (uint64_t)timeout_ms * 1000ULL
        : 0u;

    uint8_t hdr[HYD1_FRAME_HEADER_LEN];
    int32_t rc = hyd1_read_exact(c, hdr, sizeof(hdr), has_deadline, deadline_us);
    if (rc != 0) {
        return rc;
    }
    uint8_t type = hdr[0];
    uint8_t flags = hdr[1];
    uint16_t stream_id = hyd1_get_u16_be(hdr + 2);
    uint32_t payload_len = hyd1_get_u32_be(hdr + 4);

    if (payload_len > HYD1_MAX_PAYLOAD_LEN ||
        (hyd1_is_ctrl_frame_type(type) && payload_len > HYD1_MAX_CTRL_LEN) ||
        (size_t)payload_len > max_cap) {
        return -EMSGSIZE;
    }
    if (payload_len > 0u) {
        rc = hyd1_read_exact(c, out_buf, (size_t)payload_len, has_deadline, deadline_us);
        if (rc != 0) {
            return rc;
        }
    }
    *out_type = type;
    *out_flags = flags;
    *out_stream_id = stream_id;
    *out_len = (size_t)payload_len;
    return 0;
}

int32_t hyd_hyd1_read_frame_cached(
    uint64_t conn_handle,
    uint8_t *out_type,
    uint8_t *out_flags,
    uint16_t *out_stream_id,
    const uint8_t **out_payload,
    size_t max_cap,
    size_t *out_len,
    int32_t timeout_ms) {
    Hyd1Conn *c = (Hyd1Conn *)(uintptr_t)conn_handle;
    if (!c || atomic_load_explicit(&c->fd, memory_order_acquire) < 0 || !out_type || !out_flags ||
        !out_stream_id || !out_payload || !out_len) {
        return -EINVAL;
    }
    *out_payload = NULL;
    *out_len = 0u;

    bool has_deadline = timeout_ms >= 0;
    uint64_t deadline_us = has_deadline
        ? hyd_hyd1_mono_us() + (uint64_t)timeout_ms * 1000ULL
        : 0u;

    uint8_t hdr[HYD1_FRAME_HEADER_LEN];
    int32_t rc = hyd1_read_exact(c, hdr, sizeof(hdr), has_deadline, deadline_us);
    if (rc != 0) {
        return rc;
    }
    uint8_t type = hdr[0];
    uint8_t flags = hdr[1];
    uint16_t stream_id = hyd1_get_u16_be(hdr + 2);
    uint32_t payload_len = hyd1_get_u32_be(hdr + 4);

    if (payload_len > HYD1_MAX_PAYLOAD_LEN ||
        (hyd1_is_ctrl_frame_type(type) && payload_len > HYD1_MAX_CTRL_LEN) ||
        (size_t)payload_len > max_cap) {
        return -EMSGSIZE;
    }
    if (payload_len > 0u) {
        if ((size_t)payload_len > c->rx_scratch_cap) {
            size_t new_cap = (size_t)payload_len;
            uint8_t *nb = realloc(c->rx_scratch, new_cap);
            if (!nb) {
                return -ENOMEM;
            }
            c->rx_scratch = nb;
            c->rx_scratch_cap = new_cap;
        }
        rc = hyd1_read_exact(c, c->rx_scratch, (size_t)payload_len, has_deadline, deadline_us);
        if (rc != 0) {
            return rc;
        }
        *out_payload = c->rx_scratch;
    }
    *out_type = type;
    *out_flags = flags;
    *out_stream_id = stream_id;
    *out_len = (size_t)payload_len;
    return 0;
}
