#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#  define _DARWIN_C_SOURCE
#elif !defined(_GNU_SOURCE)
#  define _GNU_SOURCE
#endif

#include "hyd_android_sys.h"
#include "hyd_hyd1.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#if defined(__linux__)
#  include <linux/input.h>
#  include <linux/uhid.h>
#endif
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#  define MSG_NOSIGNAL 0
#endif

static void hyd_set_nosigpipe(int fd) {
#if defined(__APPLE__) && defined(SO_NOSIGPIPE)
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#else
    (void)fd;
#endif
}

#if defined(__linux__)
static int hyd_socket_stream_cloexec(void) {
#if defined(SOCK_CLOEXEC)
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
#else
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd >= 0) {
        int flags = fcntl(fd, F_GETFD, 0);
        if (flags >= 0) {
            (void)fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
        }
    }
#endif
    if (fd >= 0) {
        hyd_set_nosigpipe(fd);
    }
    return fd;
}
#endif

static int hyd_accept_cloexec(int listen_fd) {
#if defined(__linux__) && defined(SOCK_CLOEXEC)
    int fd = accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC);
#else
    int fd = accept(listen_fd, NULL, NULL);
    if (fd >= 0) {
        int flags = fcntl(fd, F_GETFD, 0);
        if (flags >= 0) {
            (void)fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
        }
    }
#endif
    if (fd >= 0) {
        hyd_set_nosigpipe(fd);
    }
    return fd;
}

static int hyd_socketpair_cloexec(int fds[2]) {
#if defined(SOCK_CLOEXEC)
    int rc = socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds);
#else
    int rc = socketpair(AF_UNIX, SOCK_STREAM, 0, fds);
    if (rc == 0) {
        for (int i = 0; i < 2; i++) {
            int flags = fcntl(fds[i], F_GETFD, 0);
            if (flags >= 0) {
                (void)fcntl(fds[i], F_SETFD, flags | FD_CLOEXEC);
            }
        }
    }
#endif
    if (rc == 0) {
        hyd_set_nosigpipe(fds[0]);
        hyd_set_nosigpipe(fds[1]);
    }
    return rc;
}

#if defined(__ANDROID__)
#  include <android/native_window.h>
#  include <media/NdkMediaCodec.h>
#  include <media/NdkMediaError.h>
#  include <media/NdkMediaFormat.h>
#endif

/* ==========================================================================
 * Logging (dlopen("liblog.so") on Android, stderr on host Linux)
 * ========================================================================== */

#if defined(__ANDROID__)
typedef int (*hyd_android_log_vprint_fn)(int prio, const char *tag, const char *fmt, va_list ap);
static pthread_mutex_t g_log_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_log_tried = 0;
static hyd_android_log_vprint_fn g_log_vprint = NULL;

static hyd_android_log_vprint_fn hyd_load_log_fn(void) {
    pthread_mutex_lock(&g_log_mu);
    if (!g_log_tried) {
        g_log_tried = 1;
        void *lib = dlopen("liblog.so", RTLD_LAZY | RTLD_LOCAL);
        if (lib) {
            void *sym = dlsym(lib, "__android_log_vprint");
            if (sym) {
                memcpy(&g_log_vprint, &sym, sizeof(sym));
            }
        }
    }
    hyd_android_log_vprint_fn fn = g_log_vprint;
    pthread_mutex_unlock(&g_log_mu);
    return fn;
}
#endif

void hyd_srv_log(int level, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
#if defined(__ANDROID__)
    hyd_android_log_vprint_fn fn = hyd_load_log_fn();
    if (fn) {
        fn(level, "hydraulics-srv", fmt, ap);
        va_end(ap);
        return;
    }
#else
    (void)level;
#endif
    fprintf(stderr, "[hydraulics-srv] ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
}

/* ==========================================================================
 * Big-endian & UTF-8 helpers
 * ========================================================================== */

static void hyd_put_u16_be(uint8_t *dst, uint16_t v) {
    dst[0] = (uint8_t)((v >> 8) & 0xFFu);
    dst[1] = (uint8_t)(v & 0xFFu);
}

static void hyd_put_u32_be(uint8_t *dst, uint32_t v) {
    dst[0] = (uint8_t)((v >> 24) & 0xFFu);
    dst[1] = (uint8_t)((v >> 16) & 0xFFu);
    dst[2] = (uint8_t)((v >> 8) & 0xFFu);
    dst[3] = (uint8_t)(v & 0xFFu);
}

static void hyd_put_u64_be(uint8_t *dst, uint64_t v) {
    dst[0] = (uint8_t)((v >> 56) & 0xFFu);
    dst[1] = (uint8_t)((v >> 48) & 0xFFu);
    dst[2] = (uint8_t)((v >> 40) & 0xFFu);
    dst[3] = (uint8_t)((v >> 32) & 0xFFu);
    dst[4] = (uint8_t)((v >> 24) & 0xFFu);
    dst[5] = (uint8_t)((v >> 16) & 0xFFu);
    dst[6] = (uint8_t)((v >> 8) & 0xFFu);
    dst[7] = (uint8_t)(v & 0xFFu);
}

static uint32_t hyd_get_u32_be(const uint8_t *src) {
    return ((uint32_t)src[0] << 24)
         | ((uint32_t)src[1] << 16)
         | ((uint32_t)src[2] << 8)
         | (uint32_t)src[3];
}

static uint64_t hyd_get_u64_le(const uint8_t *src) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) {
        v |= ((uint64_t)src[i]) << (i * 8);
    }
    return v;
}

int32_t hyd_srv_utf8_trunc_index(const uint8_t *data, size_t len, size_t max_len) {
    if (!data && len > 0) {
        return -EINVAL;
    }
    if (len <= max_len) {
        return len > (size_t)INT32_MAX ? -EOVERFLOW : (int32_t)len;
    }
    size_t idx = max_len;
    while (idx > 0 && (data[idx] & 0xC0u) == 0x80u) {
        idx--;
    }
    return idx > (size_t)INT32_MAX ? -EOVERFLOW : (int32_t)idx;
}

int32_t hyd_srv_file_exists(const uint8_t *path, size_t len) {
    if (!path || len == 0 || len >= PATH_MAX) {
        return 0;
    }
    char cpath[PATH_MAX];
    memcpy(cpath, path, len);
    cpath[len] = '\0';
    return access(cpath, F_OK) == 0 ? 1 : 0;
}

/* ==========================================================================
 * Abstract Unix socket transport
 * ========================================================================== */

typedef struct HydSrvTransport {
    int video_fd;
    int audio_fd;
    int control_fd;
    uint64_t hyd1_conn;
    pthread_mutex_t control_write_mu;
} HydSrvTransport;

uint64_t hyd_srv_transport_wrap_hyd1(uint64_t hyd1_conn_handle) {
    if (hyd1_conn_handle == 0u) {
        return 0u;
    }
    HydSrvTransport *t = calloc(1, sizeof(*t));
    if (!t) {
        return 0u;
    }
    t->video_fd = -1;
    t->audio_fd = -1;
    t->control_fd = -1;
    hyd_hyd1_conn_retain(hyd1_conn_handle);
    t->hyd1_conn = hyd1_conn_handle;
    pthread_mutex_init(&t->control_write_mu, NULL);
    return (uint64_t)(uintptr_t)t;
}

int32_t hyd_srv_format_socket_name(int32_t scid, char *out, size_t cap) {
    if (!out || cap < 16u) {
        return -EINVAL;
    }
    int n;
    if (scid == -1) {
        n = snprintf(out, cap, "scrcpy");
    } else if (scid < -1) {
        return -EINVAL;
    } else {
        n = snprintf(out, cap, "scrcpy_%08x", (unsigned int)scid);
    }
    if (n < 0 || (size_t)n >= cap) {
        return -ENAMETOOLONG;
    }
    return n;
}

int32_t hyd_srv_socket_set_sndtimeo(int32_t fd, int32_t timeout_ms) {
    if (fd < 0 || timeout_ms < 0) {
        return -EINVAL;
    }
    struct timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) != 0) {
        return -errno;
    }
    return 0;
}

#if defined(__linux__)
static int hyd_make_abstract_addr(int32_t scid, struct sockaddr_un *addr, socklen_t *out_len) {
    char name[32];
    int32_t name_len = hyd_srv_format_socket_name(scid, name, sizeof(name));
    if (name_len < 0) {
        return name_len;
    }
    if ((size_t)name_len + 2u > sizeof(addr->sun_path)) {
        return -ENAMETOOLONG;
    }
    memset(addr, 0, sizeof(*addr));
    addr->sun_family = AF_UNIX;
    addr->sun_path[0] = '\0';
    memcpy(addr->sun_path + 1, name, (size_t)name_len);
    *out_len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1u + (size_t)name_len);
    return 0;
}

int32_t hyd_srv_abstract_listen(int32_t scid) {
    struct sockaddr_un addr;
    socklen_t addr_len = 0;
    int rc = hyd_make_abstract_addr(scid, &addr, &addr_len);
    if (rc < 0) {
        return rc;
    }
    int fd = hyd_socket_stream_cloexec();
    if (fd < 0) {
        return -errno;
    }
    if (bind(fd, (const struct sockaddr *)&addr, addr_len) != 0) {
        int e = errno;
        close(fd);
        return -e;
    }
    if (listen(fd, 4) != 0) {
        int e = errno;
        close(fd);
        return -e;
    }
    return fd;
}

int32_t hyd_srv_abstract_accept(int32_t listen_fd) {
    if (listen_fd < 0) {
        return -EINVAL;
    }
    for (;;) {
        int fd = hyd_accept_cloexec(listen_fd);
        if (fd >= 0) {
            return fd;
        }
        if (errno == EINTR) {
            continue;
        }
        return -errno;
    }
}

int32_t hyd_srv_abstract_connect(int32_t scid) {
    struct sockaddr_un addr;
    socklen_t addr_len = 0;
    int rc = hyd_make_abstract_addr(scid, &addr, &addr_len);
    if (rc < 0) {
        return rc;
    }
    int fd = hyd_socket_stream_cloexec();
    if (fd < 0) {
        return -errno;
    }
    for (;;) {
        if (connect(fd, (const struct sockaddr *)&addr, addr_len) == 0) {
            return fd;
        }
        if (errno == EINTR) {
            continue;
        }
        int e = errno;
        close(fd);
        return -e;
    }
}
#else
int32_t hyd_srv_abstract_listen(int32_t scid) {
    (void)scid;
    return -EOPNOTSUPP;
}

int32_t hyd_srv_abstract_accept(int32_t listen_fd) {
    if (listen_fd < 0) {
        return -EINVAL;
    }
    for (;;) {
        int fd = hyd_accept_cloexec(listen_fd);
        if (fd >= 0) {
            return fd;
        }
        if (errno == EINTR) {
            continue;
        }
        return -errno;
    }
}

int32_t hyd_srv_abstract_connect(int32_t scid) {
    (void)scid;
    return -EOPNOTSUPP;
}
#endif

int32_t hyd_srv_socketpair(int32_t *out_fds) {
    if (!out_fds) {
        return -EINVAL;
    }
    int fds[2] = {-1, -1};
    if (hyd_socketpair_cloexec(fds) != 0) {
        return -errno;
    }
    out_fds[0] = fds[0];
    out_fds[1] = fds[1];
    return 0;
}

int32_t hyd_srv_fd_close(int32_t fd) {
    if (fd < 0) {
        return -EINVAL;
    }
    return close(fd) == 0 ? 0 : -errno;
}

int32_t hyd_srv_fd_shutdown(int32_t fd) {
    if (fd < 0) {
        return -EINVAL;
    }
    return shutdown(fd, SHUT_RDWR) == 0 ? 0 : -errno;
}

int64_t hyd_srv_fd_read(int32_t fd, uint8_t *buf, size_t len) {
    if (fd < 0 || (!buf && len > 0)) {
        return -EINVAL;
    }
    if (len == 0) {
        return 0;
    }
    for (;;) {
        ssize_t n = recv(fd, buf, len, 0);
        if (n >= 0) {
            return (int64_t)n;
        }
        if (errno == EINTR) {
            continue;
        }
        return -(int64_t)errno;
    }
}

int64_t hyd_srv_fd_write_all(int32_t fd, const uint8_t *buf, size_t len) {
    if (fd < 0 || (!buf && len > 0)) {
        return -EINVAL;
    }
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, buf + sent, len - sent, MSG_NOSIGNAL);
        if (n > 0) {
            sent += (size_t)n;
        } else if (n == 0) {
            return -EPIPE;
        } else if (errno == EINTR) {
            continue;
        } else {
            return -(int64_t)errno;
        }
    }
    return (int64_t)sent;
}

/* Single-syscall scatter-gather write via sendmsg(..., MSG_NOSIGNAL).
 * Avoids SIGPIPE on Android and copies neither header nor payload into a staging buffer. */
int32_t hyd_srv_writev_packet(
    int32_t fd,
    const uint8_t *hdr12,
    const uint8_t *payload,
    size_t payload_len) {
    if (fd < 0) {
        return -EINVAL;
    }
    if (!payload && payload_len > 0) {
        return -EINVAL;
    }
    struct iovec iov[2];
    int iov_count = 0;
    if (hdr12) {
        iov[iov_count].iov_base = (void *)hdr12;
        iov[iov_count].iov_len = HYD_SRV_PACKET_HEADER_LEN;
        iov_count++;
    }
    if (payload_len > 0) {
        iov[iov_count].iov_base = (void *)payload;
        iov[iov_count].iov_len = payload_len;
        iov_count++;
    }
    if (iov_count == 0) {
        return 0;
    }

    int start = 0;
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
            return -EPIPE;
        } else if (errno == EINTR) {
            continue;
        } else {
            return -errno;
        }
    }
    return 0;
}

static int32_t hyd_send_iov2(
    int32_t fd,
    const uint8_t *hdr,
    size_t hdr_len,
    const uint8_t *payload,
    size_t payload_len) {
    if (fd < 0) {
        return -EINVAL;
    }
    if ((!hdr && hdr_len > 0) || (!payload && payload_len > 0)) {
        return -EINVAL;
    }
    struct iovec iov[2];
    int count = 0;
    if (hdr_len > 0) {
        iov[count].iov_base = (void *)hdr;
        iov[count].iov_len = hdr_len;
        count++;
    }
    if (payload_len > 0) {
        iov[count].iov_base = (void *)payload;
        iov[count].iov_len = payload_len;
        count++;
    }
    int start = 0;
    while (start < count) {
        struct msghdr msg;
        memset(&msg, 0, sizeof(msg));
        msg.msg_iov = &iov[start];
        msg.msg_iovlen = (size_t)(count - start);
        ssize_t n = sendmsg(fd, &msg, MSG_NOSIGNAL);
        if (n > 0) {
            size_t rem = (size_t)n;
            while (start < count && rem >= iov[start].iov_len) {
                rem -= iov[start].iov_len;
                start++;
            }
            if (start < count && rem > 0) {
                iov[start].iov_base = (uint8_t *)iov[start].iov_base + rem;
                iov[start].iov_len -= rem;
            }
        } else if (n == 0) {
            return -EPIPE;
        } else if (errno == EINTR) {
            continue;
        } else {
            return -errno;
        }
    }
    return 0;
}

uint64_t hyd_srv_transport_open(
    int32_t scid,
    bool tunnel_forward,
    bool video,
    bool audio,
    bool control) {
    if (!video && !audio && !control) {
        return 0;
    }
    if (scid < -1) {
        return 0;
    }
    int video_fd = -1;
    int audio_fd = -1;
    int control_fd = -1;
    int listen_fd = -1;

    if (tunnel_forward) {
        listen_fd = hyd_srv_abstract_listen(scid);
        if (listen_fd < 0) {
            hyd_srv_log(HYD_LOG_ERROR, "abstract listen failed: %s", strerror(-listen_fd));
            return 0;
        }
        if (video) {
            video_fd = hyd_srv_abstract_accept(listen_fd);
            if (video_fd < 0) {
                goto fail;
            }
        }
        if (audio) {
            audio_fd = hyd_srv_abstract_accept(listen_fd);
            if (audio_fd < 0) {
                goto fail;
            }
        }
        if (control) {
            control_fd = hyd_srv_abstract_accept(listen_fd);
            if (control_fd < 0) {
                goto fail;
            }
        }
        close(listen_fd);
        listen_fd = -1;
    } else {
        if (video) {
            video_fd = hyd_srv_abstract_connect(scid);
            if (video_fd < 0) {
                goto fail;
            }
        }
        if (audio) {
            audio_fd = hyd_srv_abstract_connect(scid);
            if (audio_fd < 0) {
                goto fail;
            }
        }
        if (control) {
            control_fd = hyd_srv_abstract_connect(scid);
            if (control_fd < 0) {
                goto fail;
            }
        }
    }

    if (video_fd >= 0) {
        (void)hyd_srv_socket_set_sndtimeo(video_fd, HYD_SRV_SEND_TIMEOUT_MS);
    }
    if (audio_fd >= 0) {
        (void)hyd_srv_socket_set_sndtimeo(audio_fd, HYD_SRV_SEND_TIMEOUT_MS);
    }

    HydSrvTransport *t = calloc(1, sizeof(*t));
    if (!t) {
        goto fail;
    }
    t->video_fd = video_fd;
    t->audio_fd = audio_fd;
    t->control_fd = control_fd;
    pthread_mutex_init(&t->control_write_mu, NULL);
    return (uint64_t)(uintptr_t)t;

fail:
    if (listen_fd >= 0) close(listen_fd);
    if (video_fd >= 0) close(video_fd);
    if (audio_fd >= 0) close(audio_fd);
    if (control_fd >= 0) close(control_fd);
    return 0;
}

static int hyd_transport_first_fd(const HydSrvTransport *t) {
    if (t->video_fd >= 0) return t->video_fd;
    if (t->audio_fd >= 0) return t->audio_fd;
    return t->control_fd;
}

int32_t hyd_srv_transport_get_video_fd(uint64_t handle) {
    const HydSrvTransport *t = (const HydSrvTransport *)(uintptr_t)handle;
    return t ? t->video_fd : -1;
}

int32_t hyd_srv_transport_get_audio_fd(uint64_t handle) {
    const HydSrvTransport *t = (const HydSrvTransport *)(uintptr_t)handle;
    return t ? t->audio_fd : -1;
}

int32_t hyd_srv_transport_get_control_fd(uint64_t handle) {
    const HydSrvTransport *t = (const HydSrvTransport *)(uintptr_t)handle;
    return t ? t->control_fd : -1;
}

int32_t hyd_srv_transport_send_device_meta(uint64_t handle, const uint8_t *name, size_t name_len) {
    HydSrvTransport *t = (HydSrvTransport *)(uintptr_t)handle;
    if (!t) {
        return -EINVAL;
    }
    int fd = hyd_transport_first_fd(t);
    if (fd < 0) {
        return -EBADF;
    }
    uint8_t meta[HYD_SRV_DEVICE_NAME_LEN];
    memset(meta, 0, sizeof(meta));
    int32_t n = hyd_srv_utf8_trunc_index(name, name_len, HYD_SRV_DEVICE_NAME_LEN - 1u);
    if (n < 0) {
        return n;
    }
    if (n > 0) {
        memcpy(meta, name, (size_t)n);
    }
    int64_t w = hyd_srv_fd_write_all(fd, meta, sizeof(meta));
    return w < 0 ? (int32_t)w : 0;
}

void hyd_srv_transport_shutdown(uint64_t handle) {
    HydSrvTransport *t = (HydSrvTransport *)(uintptr_t)handle;
    if (!t) {
        return;
    }
    if (t->video_fd >= 0) shutdown(t->video_fd, SHUT_RDWR);
    if (t->audio_fd >= 0) shutdown(t->audio_fd, SHUT_RDWR);
    if (t->control_fd >= 0) shutdown(t->control_fd, SHUT_RDWR);
}

void hyd_srv_transport_close(uint64_t handle) {
    HydSrvTransport *t = (HydSrvTransport *)(uintptr_t)handle;
    if (!t) {
        return;
    }
    if (t->video_fd >= 0) close(t->video_fd);
    if (t->audio_fd >= 0) close(t->audio_fd);
    if (t->control_fd >= 0) close(t->control_fd);
    if (t->hyd1_conn != 0u) {
        hyd_hyd1_conn_release(t->hyd1_conn);
        t->hyd1_conn = 0u;
    }
    pthread_mutex_destroy(&t->control_write_mu);
    free(t);
}

/* ==========================================================================
 * Stream metadata & packet framing
 * ========================================================================== */

int32_t hyd_srv_write_codec_header(int32_t fd, uint32_t codec_id) {
    if (fd < 0) {
        return -EINVAL;
    }
    uint8_t buf[4];
    hyd_put_u32_be(buf, codec_id);
    int64_t w = hyd_srv_fd_write_all(fd, buf, sizeof(buf));
    return w < 0 ? (int32_t)w : 0;
}

int32_t hyd_srv_write_session_header(int32_t fd, bool client_resized, uint32_t width, uint32_t height) {
    if (fd < 0) {
        return -EINVAL;
    }
    uint8_t hdr[HYD_SRV_PACKET_HEADER_LEN];
    uint32_t flags = HYD_SRV_PACKET_FLAG_SESSION | (client_resized ? HYD_SRV_SESSION_CLIENT_RESIZED : 0u);
    hyd_put_u32_be(hdr, flags);
    hyd_put_u32_be(hdr + 4, width);
    hyd_put_u32_be(hdr + 8, height);
    int64_t w = hyd_srv_fd_write_all(fd, hdr, sizeof(hdr));
    return w < 0 ? (int32_t)w : 0;
}

int32_t hyd_srv_strip_opus_csd(const uint8_t *data, size_t len, size_t *out_off, size_t *out_len) {
    if (!data || !out_off || !out_len) {
        return -EINVAL;
    }
    if (len < 16u) {
        return -EPROTO;
    }
    if (memcmp(data, "AOPUSHDR", 8) != 0) {
        return -EPROTO;
    }
    uint64_t sz = hyd_get_u64_le(data + 8);
    if (sz >= 0x7FFFFFFFULL || sz > (uint64_t)(len - 16u)) {
        return -EPROTO;
    }
    *out_off = 16u;
    *out_len = (size_t)sz;
    return 0;
}

int32_t hyd_srv_strip_flac_csd(const uint8_t *data, size_t len, size_t *out_off, size_t *out_len) {
    if (!data || !out_off || !out_len) {
        return -EINVAL;
    }
    if (len < 8u) {
        return -EPROTO;
    }
    if (memcmp(data, "fLaC", 4) != 0) {
        return -EPROTO;
    }
    uint32_t sz = hyd_get_u32_be(data + 4);
    if (sz >= 0x80000000u || (size_t)sz > len - 8u) {
        return -EPROTO;
    }
    *out_off = 8u;
    *out_len = (size_t)sz;
    return 0;
}

int32_t hyd_srv_write_packet(
    int32_t fd,
    const uint8_t *payload,
    size_t payload_len,
    int64_t pts_us,
    bool config,
    bool key_frame,
    bool send_frame_meta) {
    if (fd < 0 || (!payload && payload_len > 0)) {
        return -EINVAL;
    }
    /* Strip Android CSD envelopes when config packet carries AOPUSHDR or fLaC magic. */
    if (config && payload_len >= 16u && memcmp(payload, "AOPUSHDR", 8) == 0) {
        size_t off = 0, sz = 0;
        int32_t rc = hyd_srv_strip_opus_csd(payload, payload_len, &off, &sz);
        if (rc < 0) return rc;
        payload += off;
        payload_len = sz;
    } else if (config && payload_len >= 8u && memcmp(payload, "fLaC", 4) == 0) {
        size_t off = 0, sz = 0;
        int32_t rc = hyd_srv_strip_flac_csd(payload, payload_len, &off, &sz);
        if (rc < 0) return rc;
        payload += off;
        payload_len = sz;
    }

    if (payload_len == 0 || payload_len > 67108864u) {
        return -EINVAL;
    }

    if (!send_frame_meta) {
        return hyd_srv_writev_packet(fd, NULL, payload, payload_len);
    }
    uint8_t hdr[HYD_SRV_PACKET_HEADER_LEN];
    uint64_t pts_and_flags;
    if (config) {
        pts_and_flags = HYD_SRV_PACKET_FLAG_CONFIG;
    } else {
        uint64_t raw_pts = pts_us < 0 ? 0ULL : ((uint64_t)pts_us & HYD_SRV_PACKET_PTS_MASK);
        pts_and_flags = key_frame ? (raw_pts | HYD_SRV_PACKET_FLAG_KEY_FRAME) : raw_pts;
    }
    hyd_put_u64_be(hdr, pts_and_flags);
    hyd_put_u32_be(hdr + 8, (uint32_t)payload_len);
    return hyd_srv_writev_packet(fd, hdr, payload, payload_len);
}

/* ==========================================================================
 * Device-to-client message helpers
 * ========================================================================== */

int32_t hyd_srv_send_device_clipboard(uint64_t transport_handle, const uint8_t *text, size_t len) {
    HydSrvTransport *t = (HydSrvTransport *)(uintptr_t)transport_handle;
    if (!t) {
        return -EINVAL;
    }
    int32_t trunc = hyd_srv_utf8_trunc_index(text, len, HYD_SRV_MSG_MAX_SIZE - 5u);
    if (trunc < 0) {
        return trunc;
    }
    uint8_t hdr[5];
    hdr[0] = 0; /* DEVICE_MSG_TYPE_CLIPBOARD */
    hyd_put_u32_be(hdr + 1, (uint32_t)trunc);
    if (t->hyd1_conn != 0u) {
        size_t total = 5u + (size_t)trunc;
        uint8_t stack_buf[512];
        uint8_t *buf = total <= sizeof(stack_buf) ? stack_buf : malloc(total);
        if (!buf) {
            return -ENOMEM;
        }
        memcpy(buf, hdr, 5u);
        if (trunc > 0) {
            memcpy(buf + 5u, text, (size_t)trunc);
        }
        int32_t rc = hyd_hyd1_write_frame(
            t->hyd1_conn, HYD1_FRAME_DEVICE_MSG, 0u, (uint16_t)HYD1_STREAM_CTRL, buf, total);
        if (buf != stack_buf) {
            free(buf);
        }
        return rc;
    }
    if (t->control_fd < 0) {
        return -EINVAL;
    }
    pthread_mutex_lock(&t->control_write_mu);
    int32_t rc = hyd_send_iov2(t->control_fd, hdr, sizeof(hdr), text, (size_t)trunc);
    pthread_mutex_unlock(&t->control_write_mu);
    return rc;
}

int32_t hyd_srv_send_ack_clipboard(uint64_t transport_handle, uint64_t sequence) {
    HydSrvTransport *t = (HydSrvTransport *)(uintptr_t)transport_handle;
    if (!t) {
        return -EINVAL;
    }
    uint8_t msg[9];
    msg[0] = 1; /* DEVICE_MSG_TYPE_ACK_CLIPBOARD */
    hyd_put_u64_be(msg + 1, sequence);
    if (t->hyd1_conn != 0u) {
        return hyd_hyd1_write_frame(
            t->hyd1_conn, HYD1_FRAME_DEVICE_MSG, 0u, (uint16_t)HYD1_STREAM_CTRL, msg, sizeof(msg));
    }
    if (t->control_fd < 0) {
        return -EINVAL;
    }
    pthread_mutex_lock(&t->control_write_mu);
    int64_t w = hyd_srv_fd_write_all(t->control_fd, msg, sizeof(msg));
    pthread_mutex_unlock(&t->control_write_mu);
    return w < 0 ? (int32_t)w : 0;
}

int32_t hyd_srv_transport_send_uhid_output(
    uint64_t handle,
    uint16_t id,
    const uint8_t *data,
    size_t len) {
    HydSrvTransport *t = (HydSrvTransport *)(uintptr_t)handle;
    if (!t || (!data && len > 0) || len > 65535u) {
        return -EINVAL;
    }
    uint8_t hdr[5];
    hdr[0] = 2; /* DEVICE_MSG_TYPE_UHID_OUTPUT */
    hyd_put_u16_be(hdr + 1, id);
    hyd_put_u16_be(hdr + 3, (uint16_t)len);
    if (t->hyd1_conn != 0u) {
        size_t total = 5u + len;
        uint8_t stack_buf[256];
        uint8_t *buf = total <= sizeof(stack_buf) ? stack_buf : malloc(total);
        if (!buf) {
            return -ENOMEM;
        }
        memcpy(buf, hdr, 5u);
        if (len > 0u) {
            memcpy(buf + 5u, data, len);
        }
        int32_t rc = hyd_hyd1_write_frame(
            t->hyd1_conn, HYD1_FRAME_DEVICE_MSG, 0u, (uint16_t)HYD1_STREAM_CTRL, buf, total);
        if (buf != stack_buf) {
            free(buf);
        }
        return rc;
    }
    if (t->control_fd < 0) {
        return -EINVAL;
    }
    pthread_mutex_lock(&t->control_write_mu);
    int32_t rc = hyd_send_iov2(t->control_fd, hdr, sizeof(hdr), data, len);
    pthread_mutex_unlock(&t->control_write_mu);
    return rc;
}

int32_t hyd_srv_send_uhid_output(int32_t control_fd, uint16_t id, const uint8_t *data, size_t len) {
    if (control_fd < 0 || (!data && len > 0) || len > 65535u) {
        return -EINVAL;
    }
    uint8_t hdr[5];
    hdr[0] = 2; /* DEVICE_MSG_TYPE_UHID_OUTPUT */
    hyd_put_u16_be(hdr + 1, id);
    hyd_put_u16_be(hdr + 3, (uint16_t)len);
    return hyd_send_iov2(control_fd, hdr, sizeof(hdr), data, len);
}

/* ==========================================================================
 * Native Linux /dev/uhid controller
 * ========================================================================== */

#if defined(__linux__)

int32_t hyd_srv_uhid_build_create2(
    uint16_t vendor_id,
    uint16_t product_id,
    const uint8_t *name,
    size_t name_len,
    const uint8_t *phys,
    size_t phys_len,
    const uint8_t *report_desc,
    size_t desc_len,
    uint8_t *out_buf,
    size_t out_cap,
    size_t *out_len) {
    if (!out_buf || !out_len || (!report_desc && desc_len > 0)) {
        return -EINVAL;
    }
    if (desc_len > HID_MAX_DESCRIPTOR_SIZE) {
        return -EINVAL;
    }
    const size_t header_size = offsetof(struct uhid_event, u.create2.rd_data);
    const size_t total = header_size + desc_len;
    if (out_cap < total) {
        return -ENOMEM;
    }
    struct uhid_event ev;
    memset(&ev, 0, header_size);
    ev.type = UHID_CREATE2;

    if (name && name_len > 0) {
        int32_t n = hyd_srv_utf8_trunc_index(name, name_len, sizeof(ev.u.create2.name) - 1u);
        if (n < 0) return n;
        if (n > 0) memcpy(ev.u.create2.name, name, (size_t)n);
    } else {
        memcpy(ev.u.create2.name, "scrcpy", 6u);
    }
    if (phys && phys_len > 0) {
        size_t plen = phys_len < (sizeof(ev.u.create2.phys) - 1u)
                    ? phys_len
                    : (sizeof(ev.u.create2.phys) - 1u);
        memcpy(ev.u.create2.phys, phys, plen);
    }
    ev.u.create2.rd_size = (uint16_t)desc_len;
    ev.u.create2.bus = BUS_VIRTUAL;
    ev.u.create2.vendor = vendor_id;
    ev.u.create2.product = product_id;
    ev.u.create2.version = 0;
    ev.u.create2.country = 0;

    memcpy(out_buf, &ev, header_size);
    if (desc_len > 0) {
        memcpy(out_buf + header_size, report_desc, desc_len);
    }
    *out_len = total;
    return 0;
}

int32_t hyd_srv_uhid_build_input2(
    const uint8_t *data,
    size_t data_len,
    uint8_t *out_buf,
    size_t out_cap,
    size_t *out_len) {
    if (!out_buf || !out_len || (!data && data_len > 0)) {
        return -EINVAL;
    }
    if (data_len == 0 || data_len > UHID_DATA_MAX) {
        return -EINVAL;
    }
    const size_t header_size = offsetof(struct uhid_event, u.input2.data);
    const size_t total = header_size + data_len;
    if (out_cap < total) {
        return -ENOMEM;
    }
    struct uhid_event ev;
    memset(&ev, 0, header_size);
    ev.type = UHID_INPUT2;
    ev.u.input2.size = (uint16_t)data_len;
    memcpy(out_buf, &ev, header_size);
    memcpy(out_buf + header_size, data, data_len);
    *out_len = total;
    return 0;
}

int32_t hyd_srv_uhid_create(
    uint16_t vendor_id,
    uint16_t product_id,
    const uint8_t *name,
    size_t name_len,
    const uint8_t *phys,
    size_t phys_len,
    const uint8_t *report_desc,
    size_t desc_len) {
    if (desc_len > HID_MAX_DESCRIPTOR_SIZE || (!report_desc && desc_len > 0)) {
        return -EINVAL;
    }
    uint8_t ev_buf[sizeof(struct uhid_event)];
    size_t ev_len = 0;
    int32_t rc = hyd_srv_uhid_build_create2(
        vendor_id, product_id, name, name_len, phys, phys_len,
        report_desc, desc_len, ev_buf, sizeof(ev_buf), &ev_len);
    if (rc < 0) {
        return rc;
    }
    int fd = open("/dev/uhid", O_RDWR | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
        return -errno;
    }
    ssize_t w;
    do {
        w = write(fd, ev_buf, ev_len);
    } while (w < 0 && errno == EINTR);
    if (w < 0 || (size_t)w != ev_len) {
        int e = w < 0 ? errno : EIO;
        close(fd);
        return -e;
    }
    return fd;
}

int32_t hyd_srv_uhid_input(int32_t fd, const uint8_t *data, size_t data_len) {
    if (fd < 0) {
        return -EINVAL;
    }
    uint8_t ev_buf[sizeof(struct uhid_event)];
    size_t ev_len = 0;
    int32_t rc = hyd_srv_uhid_build_input2(data, data_len, ev_buf, sizeof(ev_buf), &ev_len);
    if (rc < 0) {
        return rc;
    }
    ssize_t w;
    do {
        w = write(fd, ev_buf, ev_len);
    } while (w < 0 && errno == EINTR);
    if (w < 0) {
        return -errno;
    }
    return (size_t)w == ev_len ? 0 : -EIO;
}

int32_t hyd_srv_uhid_read_output(int32_t fd, uint8_t *out_data, size_t out_cap, size_t *out_len) {
    if (fd < 0 || !out_data || !out_len) {
        return -EINVAL;
    }
    struct uhid_event ev;
    memset(&ev, 0, sizeof(ev));
    ssize_t n;
    do {
        n = read(fd, &ev, sizeof(ev));
    } while (n < 0 && errno == EINTR);
    if (n < 0) {
        return -errno;
    }
    if (n == 0) {
        return -EPIPE;
    }
    if ((size_t)n < offsetof(struct uhid_event, u.output.rtype) + 1u) {
        return 0;
    }
    if (ev.type != UHID_OUTPUT) {
        return 0;
    }
    uint16_t sz = ev.u.output.size;
    if (sz > UHID_DATA_MAX || sz > out_cap) {
        return -EMSGSIZE;
    }
    if (sz > 0) {
        memcpy(out_data, ev.u.output.data, sz);
    }
    *out_len = sz;
    return 1;
}

int32_t hyd_srv_uhid_destroy(int32_t fd) {
    if (fd < 0) {
        return -EINVAL;
    }
    return close(fd) == 0 ? 0 : -errno;
}

#else

int32_t hyd_srv_uhid_build_create2(
    uint16_t vendor_id,
    uint16_t product_id,
    const uint8_t *name,
    size_t name_len,
    const uint8_t *phys,
    size_t phys_len,
    const uint8_t *report_desc,
    size_t desc_len,
    uint8_t *out_buf,
    size_t out_cap,
    size_t *out_len) {
    (void)vendor_id; (void)product_id; (void)name; (void)name_len;
    (void)phys; (void)phys_len; (void)report_desc; (void)desc_len;
    (void)out_buf; (void)out_cap; (void)out_len;
    return -1;
}

int32_t hyd_srv_uhid_build_input2(
    const uint8_t *data,
    size_t data_len,
    uint8_t *out_buf,
    size_t out_cap,
    size_t *out_len) {
    (void)data; (void)data_len; (void)out_buf; (void)out_cap; (void)out_len;
    return -1;
}

int32_t hyd_srv_uhid_create(
    uint16_t vendor_id,
    uint16_t product_id,
    const uint8_t *name,
    size_t name_len,
    const uint8_t *phys,
    size_t phys_len,
    const uint8_t *report_desc,
    size_t desc_len) {
    (void)vendor_id; (void)product_id; (void)name; (void)name_len;
    (void)phys; (void)phys_len; (void)report_desc; (void)desc_len;
    return -1;
}

int32_t hyd_srv_uhid_input(int32_t fd, const uint8_t *data, size_t data_len) {
    (void)fd; (void)data; (void)data_len;
    return -1;
}

int32_t hyd_srv_uhid_read_output(int32_t fd, uint8_t *out_data, size_t out_cap, size_t *out_len) {
    (void)fd; (void)out_data; (void)out_cap; (void)out_len;
    return -1;
}

int32_t hyd_srv_uhid_destroy(int32_t fd) {
    (void)fd;
    return -1;
}

#endif

/* ==========================================================================
 * Native POSIX cleanup watchdog (async-signal-safe post-fork child)
 * ========================================================================== */

typedef struct HydWatchdog {
    int pipe_wfd;
    pid_t pid;
} HydWatchdog;

#if defined(__ANDROID__)
extern char **environ;
static int hyd_watchdog_exec_wait(char *const argv[], char *const envp[]) {
#else
int hyd_watchdog_exec_wait(char *const argv[], char *const envp[]) {
#endif
    if (!argv || !argv[0]) {
        return -EINVAL;
    }
    pid_t p = fork();
    if (p < 0) {
        return -errno;
    }
    if (p == 0) {
        int devnull = open("/dev/null", O_WRONLY | O_CLOEXEC);
        if (devnull >= 0) {
            (void)dup2(devnull, STDOUT_FILENO);
            (void)dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) {
                close(devnull);
            }
        }
        execve(argv[0], argv, envp);
        _exit(127);
    }
    int status = 0;
    pid_t w;
    do {
        w = waitpid(p, &status, 0);
    } while (w < 0 && errno == EINTR);
    if (w < 0) {
        return -errno;
    }
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status) == 0 ? 0 : WEXITSTATUS(status);
    }
    if (WIFSIGNALED(status)) {
        return 128 + WTERMSIG(status);
    }
    return -1;
}

static void hyd_fmt_i32_safe(int32_t v, char *buf, size_t cap) {
    if (cap < 16u) {
        buf[0] = '\0';
        return;
    }
    char tmp[16];
    int n = 0;
    uint32_t mag;
    int neg = 0;
    if (v < 0) {
        neg = 1;
        mag = (uint32_t)(-(int64_t)v);
    } else {
        mag = (uint32_t)v;
    }
    if (mag == 0) {
        tmp[n++] = '0';
    } else {
        while (mag > 0 && n < 15) {
            tmp[n++] = (char)('0' + (mag % 10u));
            mag /= 10u;
        }
    }
    size_t pos = 0;
    if (neg) {
        buf[pos++] = '-';
    }
    while (n > 0) {
        buf[pos++] = tmp[--n];
    }
    buf[pos] = '\0';
}

uint64_t hyd_srv_watchdog_start_ex(
    bool stay_awake,
    int32_t restore_stay_on,
    bool disable_show_touches,
    int32_t restore_screen_off_timeout,
    bool power_off_on_close,
    int32_t restore_ime_display_id,
    int32_t restore_ime_policy,
    const uint8_t *ime_classpath,
    size_t ime_classpath_len) {
    if (ime_classpath_len >= PATH_MAX || (!ime_classpath && ime_classpath_len > 0)) {
        return 0;
    }
    bool needs_ime_restore = restore_ime_display_id > 0
                          && restore_ime_policy >= 0
                          && restore_ime_policy <= 2
                          && ime_classpath_len > 0;
    bool needs_restore = (stay_awake && restore_stay_on >= 0)
                      || disable_show_touches
                      || restore_screen_off_timeout >= 0
                      || power_off_on_close
                      || needs_ime_restore;
    if (!needs_restore) {
        HydWatchdog *wd = calloc(1, sizeof(*wd));
        if (!wd) {
            return 0;
        }
        wd->pipe_wfd = -1;
        wd->pid = 0;
        return (uint64_t)(uintptr_t)wd;
    }

    char stay_buf[16];
    char timeout_buf[16];
    char ime_display_buf[16];
    char ime_policy_buf[16];
    hyd_fmt_i32_safe(restore_stay_on, stay_buf, sizeof(stay_buf));
    hyd_fmt_i32_safe(restore_screen_off_timeout, timeout_buf, sizeof(timeout_buf));
    hyd_fmt_i32_safe(restore_ime_display_id, ime_display_buf, sizeof(ime_display_buf));
    hyd_fmt_i32_safe(restore_ime_policy, ime_policy_buf, sizeof(ime_policy_buf));

#if defined(__ANDROID__)
    char ime_cp_env[10 + PATH_MAX];
    char *ime_envp_stack[512];
    char **ime_envp = ime_envp_stack;
    char **ime_envp_heap = NULL;
    if (needs_ime_restore) {
        memcpy(ime_cp_env, "CLASSPATH=", 10u);
        memcpy(ime_cp_env + 10u, ime_classpath, ime_classpath_len);
        ime_cp_env[10u + ime_classpath_len] = '\0';

        size_t env_count = 0;
        if (environ) {
            for (size_t i = 0; environ[i] != NULL; i++) {
                if (strncmp(environ[i], "CLASSPATH=", 10u) != 0) {
                    env_count++;
                }
            }
        }
        size_t needed = env_count + 2u;
        if (needed > sizeof(ime_envp_stack) / sizeof(ime_envp_stack[0])) {
            ime_envp_heap = malloc(needed * sizeof(char *));
            if (!ime_envp_heap) {
                return 0;
            }
            ime_envp = ime_envp_heap;
        }
        size_t dst = 0;
        if (environ) {
            for (size_t i = 0; environ[i] != NULL; i++) {
                if (strncmp(environ[i], "CLASSPATH=", 10u) != 0) {
                    ime_envp[dst++] = environ[i];
                }
            }
        }
        ime_envp[dst++] = ime_cp_env;
        ime_envp[dst] = NULL;
    }
#endif

    int fds[2] = {-1, -1};
    if (hyd_socketpair_cloexec(fds) != 0) {
#if defined(__ANDROID__)
        free(ime_envp_heap);
#endif
        return 0;
    }

    long max_fd = sysconf(_SC_OPEN_MAX);
    if (max_fd < 64) {
        max_fd = 64;
    } else if (max_fd > 4096) {
        max_fd = 4096;
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
#if defined(__ANDROID__)
        free(ime_envp_heap);
#endif
        return 0;
    }
    if (pid == 0) {
        /* Async-signal-safe child: no malloc, no stdio, no locks. */
        (void)setsid();
        close(fds[1]);
        int devnull = open("/dev/null", O_RDWR | O_CLOEXEC);
        if (devnull >= 0) {
            (void)dup2(devnull, STDIN_FILENO);
            (void)dup2(devnull, STDOUT_FILENO);
            (void)dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) {
                close(devnull);
            }
        } else {
            close(STDIN_FILENO);
            close(STDOUT_FILENO);
            close(STDERR_FILENO);
        }
        for (int fd = 3; fd < (int)max_fd; fd++) {
            if (fd != fds[0]) {
                close(fd);
            }
        }
        (void)signal(SIGHUP, SIG_IGN);
        (void)signal(SIGPIPE, SIG_IGN);

        uint8_t cmd = 0;
        int skip_all = 0;
        int skip_ime = 0;
        for (;;) {
            ssize_t r = read(fds[0], &cmd, 1);
            if (r > 0) {
                if (cmd == 1u) {
                    skip_all = 1;
                    skip_ime = 1;
                } else if (cmd == 2u) {
                    skip_ime = 1;
                } else if (cmd != 0u) {
                    skip_all = 1;
                    skip_ime = 1;
                }
                break;
            }
            if (r == 0) {
                break;
            }
            if (errno != EINTR) {
                break;
            }
        }
        close(fds[0]);

        int failed = 0;
#if defined(__ANDROID__)
        if (!skip_all) {
            if (disable_show_touches) {
                char *argv[] = {"/system/bin/settings", "put", "system", "show_touches", "0", NULL};
                if (hyd_watchdog_exec_wait(argv, environ) != 0) failed = 1;
            }
            if (stay_awake && restore_stay_on >= 0) {
                char *argv[] = {"/system/bin/settings", "put", "global", "stay_on_while_plugged_in", stay_buf, NULL};
                if (hyd_watchdog_exec_wait(argv, environ) != 0) failed = 1;
            }
            if (restore_screen_off_timeout >= 0) {
                char *argv[] = {"/system/bin/settings", "put", "system", "screen_off_timeout", timeout_buf, NULL};
                if (hyd_watchdog_exec_wait(argv, environ) != 0) failed = 1;
            }
            if (!skip_ime && needs_ime_restore) {
                char *argv[] = {
                    "/system/bin/app_process",
                    "/",
                    "com.hydraulics.server.ImeCleanup",
                    ime_display_buf,
                    ime_policy_buf,
                    NULL
                };
                if (hyd_watchdog_exec_wait(argv, ime_envp) != 0) failed = 1;
            }
            if (power_off_on_close) {
                char *argv[] = {"/system/bin/input", "keyevent", "223", NULL};
                if (hyd_watchdog_exec_wait(argv, environ) != 0) failed = 1;
            }
        }
#else
        (void)skip_all;
        (void)skip_ime;
        (void)stay_awake;
        (void)restore_stay_on;
        (void)disable_show_touches;
        (void)restore_screen_off_timeout;
        (void)power_off_on_close;
        (void)needs_ime_restore;
        (void)stay_buf;
        (void)timeout_buf;
        (void)ime_display_buf;
        (void)ime_policy_buf;
#endif
        _exit(failed ? 1 : 0);
    }

    close(fds[0]);
#if defined(__ANDROID__)
    free(ime_envp_heap);
#endif
    HydWatchdog *wd = calloc(1, sizeof(*wd));
    if (!wd) {
        uint8_t skip = 1u;
        ssize_t w;
        do {
            w = send(fds[1], &skip, 1, MSG_NOSIGNAL);
        } while (w < 0 && errno == EINTR);
        close(fds[1]);
        int status = 0;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        return 0;
    }
    wd->pipe_wfd = fds[1];
    wd->pid = pid;
    return (uint64_t)(uintptr_t)wd;
}

uint64_t hyd_srv_watchdog_start(
    bool stay_awake,
    int32_t restore_stay_on,
    bool disable_show_touches,
    int32_t restore_screen_off_timeout,
    bool power_off_on_close) {
    return hyd_srv_watchdog_start_ex(
        stay_awake, restore_stay_on,
        disable_show_touches, restore_screen_off_timeout,
        power_off_on_close,
        -1, -1, NULL, 0);
}

int32_t hyd_srv_watchdog_stop_mode(uint64_t handle, int32_t mode) {
    HydWatchdog *wd = (HydWatchdog *)(uintptr_t)handle;
    if (!wd) {
        return -EINVAL;
    }
    uint8_t b = 0u;
    if (mode == 2) {
        b = 2u;
    } else if (mode != 0) {
        b = 1u;
    }
    if (wd->pipe_wfd >= 0) {
        ssize_t w;
        do {
            w = send(wd->pipe_wfd, &b, 1, MSG_NOSIGNAL);
        } while (w < 0 && errno == EINTR);
        close(wd->pipe_wfd);
        wd->pipe_wfd = -1;
    }
    int status = 0;
    int32_t rc = 0;
    if (wd->pid > 0) {
        pid_t w;
        do {
            w = waitpid(wd->pid, &status, 0);
        } while (w < 0 && errno == EINTR);
        if (w < 0) {
            rc = -errno;
        } else if (WIFEXITED(status)) {
            rc = WEXITSTATUS(status) == 0 ? 0 : WEXITSTATUS(status);
        } else if (WIFSIGNALED(status)) {
            rc = 128 + WTERMSIG(status);
        } else {
            rc = -1;
        }
    }
    free(wd);
    return rc;
}

int32_t hyd_srv_watchdog_stop(uint64_t handle, bool skip_restore) {
    return hyd_srv_watchdog_stop_mode(handle, skip_restore ? 1 : 0);
}

/* ==========================================================================
 * Native Android NDK AMediaCodec Video Encoder (dlopen("libmediandk.so"))
 * ========================================================================== */

#if defined(__ANDROID__)

typedef struct HydMediaApi {
    pthread_mutex_t mu;
    int tried;
    int ok;
    void *lib_media;
    void *lib_android;

    AMediaFormat *(*AMediaFormat_new)(void);
    media_status_t (*AMediaFormat_delete)(AMediaFormat *);
    void (*AMediaFormat_setString)(AMediaFormat *, const char *, const char *);
    void (*AMediaFormat_setInt32)(AMediaFormat *, const char *, int32_t);
    void (*AMediaFormat_setInt64)(AMediaFormat *, const char *, int64_t);
    void (*AMediaFormat_setFloat)(AMediaFormat *, const char *, float);

    AMediaCodec *(*AMediaCodec_createEncoderByType)(const char *);
    AMediaCodec *(*AMediaCodec_createCodecByName)(const char *);
    media_status_t (*AMediaCodec_delete)(AMediaCodec *);
    media_status_t (*AMediaCodec_configure)(
        AMediaCodec *, const AMediaFormat *, ANativeWindow *, AMediaCrypto *, uint32_t);
    media_status_t (*AMediaCodec_createInputSurface)(AMediaCodec *, ANativeWindow **);
    media_status_t (*AMediaCodec_start)(AMediaCodec *);
    media_status_t (*AMediaCodec_stop)(AMediaCodec *);
    media_status_t (*AMediaCodec_signalEndOfInputStream)(AMediaCodec *);
    ssize_t (*AMediaCodec_dequeueOutputBuffer)(AMediaCodec *, AMediaCodecBufferInfo *, int64_t);
    uint8_t *(*AMediaCodec_getOutputBuffer)(AMediaCodec *, size_t, size_t *);
    media_status_t (*AMediaCodec_releaseOutputBuffer)(AMediaCodec *, size_t, bool);
    media_status_t (*AMediaCodec_setParameters)(AMediaCodec *, const AMediaFormat *);

    void (*ANativeWindow_release)(ANativeWindow *);
} HydMediaApi;

static HydMediaApi g_media = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
};

static int hyd_media_load(void) {
    pthread_mutex_lock(&g_media.mu);
    if (g_media.tried) {
        int ok = g_media.ok;
        pthread_mutex_unlock(&g_media.mu);
        return ok;
    }
    g_media.tried = 1;
    void *lm = dlopen("libmediandk.so", RTLD_LAZY | RTLD_LOCAL);
    void *la = dlopen("libandroid.so", RTLD_LAZY | RTLD_LOCAL);
    if (!lm || !la) {
        if (lm) dlclose(lm);
        if (la) dlclose(la);
        pthread_mutex_unlock(&g_media.mu);
        return 0;
    }
    g_media.lib_media = lm;
    g_media.lib_android = la;

#define HYD_LOAD_M(lib, name) \
    do { \
        void *s_ = dlsym((lib), #name); \
        if (!s_) goto fail; \
        memcpy(&g_media.name, &s_, sizeof(s_)); \
    } while (0)

    HYD_LOAD_M(lm, AMediaFormat_new);
    HYD_LOAD_M(lm, AMediaFormat_delete);
    HYD_LOAD_M(lm, AMediaFormat_setString);
    HYD_LOAD_M(lm, AMediaFormat_setInt32);
    HYD_LOAD_M(lm, AMediaFormat_setInt64);
    HYD_LOAD_M(lm, AMediaFormat_setFloat);
    HYD_LOAD_M(lm, AMediaCodec_createEncoderByType);
    HYD_LOAD_M(lm, AMediaCodec_createCodecByName);
    HYD_LOAD_M(lm, AMediaCodec_delete);
    HYD_LOAD_M(lm, AMediaCodec_configure);
    HYD_LOAD_M(lm, AMediaCodec_createInputSurface);
    HYD_LOAD_M(lm, AMediaCodec_start);
    HYD_LOAD_M(lm, AMediaCodec_stop);
    HYD_LOAD_M(lm, AMediaCodec_signalEndOfInputStream);
    HYD_LOAD_M(lm, AMediaCodec_dequeueOutputBuffer);
    HYD_LOAD_M(lm, AMediaCodec_getOutputBuffer);
    HYD_LOAD_M(lm, AMediaCodec_releaseOutputBuffer);
    HYD_LOAD_M(la, ANativeWindow_release);
#undef HYD_LOAD_M

    /* Optional API (API 26+, missing on very old vendor builds). */
    {
        void *s_params = dlsym(lm, "AMediaCodec_setParameters");
        if (s_params) {
            memcpy(&g_media.AMediaCodec_setParameters, &s_params, sizeof(s_params));
        }
    }

    g_media.ok = 1;
    pthread_mutex_unlock(&g_media.mu);
    return 1;

fail:
    dlclose(la);
    dlclose(lm);
    g_media.lib_android = NULL;
    g_media.lib_media = NULL;
    pthread_mutex_unlock(&g_media.mu);
    return 0;
}

static const char *hyd_video_codec_mime(uint32_t codec_id) {
    switch (codec_id) {
        case HYD_SRV_VIDEO_CODEC_H264: return "video/avc";
        case HYD_SRV_VIDEO_CODEC_H265: return "video/hevc";
        case HYD_SRV_VIDEO_CODEC_AV1:  return "video/av01";
        case HYD_SRV_VIDEO_CODEC_VP8:  return "video/x-vnd.on2.vp8";
        case HYD_SRV_VIDEO_CODEC_VP9:  return "video/x-vnd.on2.vp9";
        default: return NULL;
    }
}

static void hyd_apply_codec_option_one(AMediaFormat *fmt, const char *opt) {
    const char *eq = strchr(opt, '=');
    if (!eq || eq == opt) {
        return;
    }
    char key[128];
    char type[16];
    const char *colon = memchr(opt, ':', (size_t)(eq - opt));
    size_t klen = colon ? (size_t)(colon - opt) : (size_t)(eq - opt);
    if (klen == 0 || klen >= sizeof(key)) {
        return;
    }
    memcpy(key, opt, klen);
    key[klen] = '\0';
    if (colon) {
        size_t tlen = (size_t)(eq - (colon + 1));
        if (tlen >= sizeof(type)) {
            return;
        }
        memcpy(type, colon + 1, tlen);
        type[tlen] = '\0';
    } else {
        memcpy(type, "int", 4u);
    }
    const char *val = eq + 1;
    char *end = NULL;
    if (strcmp(type, "int") == 0) {
        errno = 0;
        long v = strtol(val, &end, 10);
        if (errno == 0 && end && *end == '\0' && v >= INT32_MIN && v <= INT32_MAX) {
            g_media.AMediaFormat_setInt32(fmt, key, (int32_t)v);
        }
    } else if (strcmp(type, "long") == 0) {
        errno = 0;
        long long v = strtoll(val, &end, 10);
        if (errno == 0 && end && *end == '\0') {
            g_media.AMediaFormat_setInt64(fmt, key, (int64_t)v);
        }
    } else if (strcmp(type, "float") == 0) {
        errno = 0;
        float v = strtof(val, &end);
        if (errno == 0 && end && *end == '\0') {
            g_media.AMediaFormat_setFloat(fmt, key, v);
        }
    } else if (strcmp(type, "string") == 0) {
        g_media.AMediaFormat_setString(fmt, key, val);
    } else {
        hyd_srv_log(HYD_LOG_WARN, "ignoring unknown codec option type: %s", type);
    }
}

static void hyd_apply_codec_options(AMediaFormat *fmt, const char *opts) {
    if (!opts || opts[0] == '\0') {
        return;
    }
    char buf[512];
    size_t pos = 0;
    int escape = 0;
    for (const char *p = opts; *p != '\0'; p++) {
        char c = *p;
        if (escape) {
            if (pos + 1u < sizeof(buf)) {
                buf[pos++] = c;
            }
            escape = 0;
        } else if (c == '\\') {
            escape = 1;
        } else if (c == ',') {
            buf[pos] = '\0';
            if (pos > 0) {
                hyd_apply_codec_option_one(fmt, buf);
            }
            pos = 0;
        } else if (pos + 1u < sizeof(buf)) {
            buf[pos++] = c;
        }
    }
    if (pos > 0) {
        buf[pos] = '\0';
        hyd_apply_codec_option_one(fmt, buf);
    }
}

#define HYD_VENC_MAX_CSD_LEN 262144u
#define HYD_VENC_DEQUEUE_TIMEOUT_US 5000LL
#define HYD_VENC_REATTACH_DRAIN_LIMIT 64
#define HYD_VENC_REATTACH_SYNC_RETRIES 8
#define HYD_VENC_REATTACH_KEYFRAME_TIMEOUT_US 500000ULL

typedef struct HydVenc {
    pthread_mutex_t codec_mu;
    AMediaCodec *codec;
    ANativeWindow *window;
    uint8_t *csd_buf;
    size_t csd_len;
    size_t csd_cap;
    atomic_int stopped;
    atomic_int detach_requested;
    atomic_int started;
    atomic_int paused;
    atomic_int keyframe_pending;
} HydVenc;

static void hyd_venc_cache_csd_locked(HydVenc *enc, const uint8_t *data, size_t len) {
    if (!enc || !data || len == 0u || len > HYD_VENC_MAX_CSD_LEN) {
        return;
    }
    if (len > enc->csd_cap) {
        uint8_t *next = realloc(enc->csd_buf, len);
        if (!next) {
            hyd_srv_log(HYD_LOG_WARN, "failed to allocate %zu bytes for encoder CSD cache", len);
            return;
        }
        enc->csd_buf = next;
        enc->csd_cap = len;
    }
    memcpy(enc->csd_buf, data, len);
    enc->csd_len = len;
}

static bool hyd_venc_is_disconnect_err(int32_t rc) {
    return rc == -EPIPE || rc == -ECONNRESET || rc == -ESHUTDOWN || rc == -EBADF;
}

uint64_t hyd_srv_venc_open(
    int32_t width,
    int32_t height,
    uint32_t codec_id,
    int32_t bit_rate,
    float max_fps,
    int32_t i_frame_interval_sec,
    int64_t repeat_prev_frame_us,
    const char *encoder_name,
    const char *codec_options) {
    if (width <= 0 || height <= 0 || bit_rate <= 0) {
        return 0;
    }
    const char *mime = hyd_video_codec_mime(codec_id);
    if (!mime) {
        return 0;
    }
    if (!hyd_media_load()) {
        hyd_srv_log(HYD_LOG_ERROR, "libmediandk.so unavailable");
        return 0;
    }

    AMediaCodec *codec = NULL;
    if (encoder_name && encoder_name[0] != '\0') {
        codec = g_media.AMediaCodec_createCodecByName(encoder_name);
    } else {
        codec = g_media.AMediaCodec_createEncoderByType(mime);
    }
    if (!codec) {
        hyd_srv_log(HYD_LOG_ERROR, "failed to create AMediaCodec for %s", mime);
        return 0;
    }

    AMediaFormat *fmt = g_media.AMediaFormat_new();
    if (!fmt) {
        g_media.AMediaCodec_delete(codec);
        return 0;
    }
    g_media.AMediaFormat_setString(fmt, "mime", mime);
    g_media.AMediaFormat_setInt32(fmt, "width", width);
    g_media.AMediaFormat_setInt32(fmt, "height", height);
    g_media.AMediaFormat_setInt32(fmt, "bitrate", bit_rate);
    g_media.AMediaFormat_setInt32(fmt, "frame-rate", 60);
    g_media.AMediaFormat_setInt32(fmt, "color-format", 0x7F000789); /* COLOR_FormatSurface */
    g_media.AMediaFormat_setInt32(fmt, "color-range", 2);           /* COLOR_RANGE_LIMITED */
    g_media.AMediaFormat_setInt32(fmt, "i-frame-interval", i_frame_interval_sec > 0 ? i_frame_interval_sec : 10);
    g_media.AMediaFormat_setInt64(
        fmt, "repeat-previous-frame-after", repeat_prev_frame_us > 0 ? repeat_prev_frame_us : 100000LL);
    g_media.AMediaFormat_setInt32(fmt, "priority", 0);
    g_media.AMediaFormat_setInt32(fmt, "latency", 1);
    if (max_fps > 0.0f) {
        g_media.AMediaFormat_setFloat(fmt, "max-fps-to-encoder", max_fps);
    }
    hyd_apply_codec_options(fmt, codec_options);

    media_status_t st = g_media.AMediaCodec_configure(codec, fmt, NULL, NULL, AMEDIACODEC_CONFIGURE_FLAG_ENCODE);
    g_media.AMediaFormat_delete(fmt);
    if (st != AMEDIA_OK) {
        hyd_srv_log(HYD_LOG_ERROR, "AMediaCodec_configure failed: %d", (int)st);
        g_media.AMediaCodec_delete(codec);
        return 0;
    }

    ANativeWindow *win = NULL;
    st = g_media.AMediaCodec_createInputSurface(codec, &win);
    if (st != AMEDIA_OK || !win) {
        hyd_srv_log(HYD_LOG_ERROR, "AMediaCodec_createInputSurface failed: %d", (int)st);
        g_media.AMediaCodec_delete(codec);
        return 0;
    }

    HydVenc *enc = calloc(1, sizeof(*enc));
    if (!enc) {
        g_media.ANativeWindow_release(win);
        g_media.AMediaCodec_delete(codec);
        return 0;
    }
    pthread_mutex_init(&enc->codec_mu, NULL);
    enc->codec = codec;
    enc->window = win;
    atomic_init(&enc->stopped, 0);
    atomic_init(&enc->detach_requested, 0);
    atomic_init(&enc->started, 0);
    atomic_init(&enc->paused, 0);
    atomic_init(&enc->keyframe_pending, 0);
    return (uint64_t)(uintptr_t)enc;
}

void *hyd_srv_venc_get_native_window(uint64_t handle) {
    HydVenc *enc = (HydVenc *)(uintptr_t)handle;
    return enc ? (void *)enc->window : NULL;
}

int32_t hyd_srv_venc_run_loop(
    uint64_t handle,
    int32_t fd,
    uint32_t codec_id,
    bool send_stream_meta,
    bool send_frame_meta,
    int32_t width,
    int32_t height,
    bool is_client_resize,
    int32_t *out_status_flags) {
    if (out_status_flags) {
        *out_status_flags = 0;
    }
    HydVenc *enc = (HydVenc *)(uintptr_t)handle;
    if (!enc || !enc->codec || fd < 0) {
        return -EINVAL;
    }
    if (atomic_load_explicit(&enc->stopped, memory_order_acquire) != 0) {
        return 0;
    }
    if (atomic_load_explicit(&enc->started, memory_order_acquire) == 0) {
        media_status_t st = g_media.AMediaCodec_start(enc->codec);
        if (st != AMEDIA_OK) {
            hyd_srv_log(HYD_LOG_ERROR, "AMediaCodec_start failed: %d", (int)st);
            return -ENODEV;
        }
        atomic_store_explicit(&enc->started, 1, memory_order_release);
    }
    if (send_stream_meta && codec_id != 0u) {
        int32_t rc = hyd_srv_write_codec_header(fd, codec_id);
        if (rc < 0) return rc;
        if (out_status_flags) {
            *out_status_flags |= HYD_VENC_STATUS_HEADER_SENT;
        }
    }
    if (send_stream_meta && width > 0 && height > 0) {
        int32_t rc = hyd_srv_write_session_header(fd, is_client_resize, (uint32_t)width, (uint32_t)height);
        if (rc < 0) return rc;
        if (out_status_flags) {
            *out_status_flags |= HYD_VENC_STATUS_HEADER_SENT;
        }
    }

    AMediaCodecBufferInfo info;
    while (!atomic_load_explicit(&enc->stopped, memory_order_acquire)) {
        memset(&info, 0, sizeof(info));
        ssize_t idx = g_media.AMediaCodec_dequeueOutputBuffer(enc->codec, &info, HYD_VENC_DEQUEUE_TIMEOUT_US);
        if (idx == AMEDIACODEC_INFO_TRY_AGAIN_LATER ||
            idx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED ||
            idx == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) {
            continue;
        }
        if (idx < 0) {
            return -EIO;
        }
        int32_t write_rc = 0;
        if (info.size > 0 && info.offset >= 0) {
            size_t out_size = 0;
            uint8_t *buf = g_media.AMediaCodec_getOutputBuffer(enc->codec, (size_t)idx, &out_size);
            if (!buf || (size_t)info.offset > out_size || (size_t)info.size > out_size - (size_t)info.offset) {
                g_media.AMediaCodec_releaseOutputBuffer(enc->codec, (size_t)idx, false);
                return -EPROTO;
            }
            bool is_config = (info.flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG) != 0u;
            bool is_key = (info.flags & AMEDIACODEC_BUFFER_FLAG_KEY_FRAME) != 0u;
            if (is_config) {
                pthread_mutex_lock(&enc->codec_mu);
                hyd_venc_cache_csd_locked(enc, buf + info.offset, (size_t)info.size);
                pthread_mutex_unlock(&enc->codec_mu);
            }
            write_rc = hyd_srv_write_packet(
                fd,
                buf + info.offset,
                (size_t)info.size,
                info.presentationTimeUs,
                is_config,
                is_key,
                send_frame_meta);
            if (write_rc == 0 && !is_config && out_status_flags) {
                *out_status_flags |= HYD_VENC_STATUS_FRAME_SENT;
            }
        }
        g_media.AMediaCodec_releaseOutputBuffer(enc->codec, (size_t)idx, false);
        if (write_rc < 0) {
            return write_rc;
        }
        if ((info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0u) {
            break;
        }
    }
    return 0;
}

static int32_t hyd_venc_set_param_int32_locked(HydVenc *enc, const char *key, int32_t value) {
    if (!enc || !key) {
        return -EINVAL;
    }
    if (!g_media.AMediaCodec_setParameters) {
        return -ENOSYS;
    }
    if (!enc->codec || atomic_load_explicit(&enc->started, memory_order_acquire) == 0 ||
        atomic_load_explicit(&enc->stopped, memory_order_acquire) != 0) {
        return -EAGAIN;
    }
    AMediaFormat *fmt = g_media.AMediaFormat_new();
    if (!fmt) {
        return -ENOMEM;
    }
    g_media.AMediaFormat_setInt32(fmt, key, value);
    media_status_t st = g_media.AMediaCodec_setParameters(enc->codec, fmt);
    g_media.AMediaFormat_delete(fmt);
    return st == AMEDIA_OK ? 0 : -EIO;
}

static int32_t hyd_venc_set_param_int32(HydVenc *enc, const char *key, int32_t value) {
    if (!enc || !key) {
        return -EINVAL;
    }
    if (!g_media.AMediaCodec_setParameters) {
        return -ENOSYS;
    }
    pthread_mutex_lock(&enc->codec_mu);
    int32_t rc = hyd_venc_set_param_int32_locked(enc, key, value);
    pthread_mutex_unlock(&enc->codec_mu);
    return rc;
}

int32_t hyd_srv_venc_set_bitrate(uint64_t handle, int32_t bps) {
    HydVenc *enc = (HydVenc *)(uintptr_t)handle;
    if (!enc || bps <= 0) {
        return -EINVAL;
    }
    return hyd_venc_set_param_int32(enc, "video-bitrate", bps);
}

int32_t hyd_srv_venc_request_keyframe(uint64_t handle) {
    HydVenc *enc = (HydVenc *)(uintptr_t)handle;
    if (!enc) {
        return -EINVAL;
    }
    return hyd_venc_set_param_int32(enc, "request-sync", 0);
}

int32_t hyd_srv_venc_set_paused(uint64_t handle, bool paused) {
    HydVenc *enc = (HydVenc *)(uintptr_t)handle;
    if (!enc) {
        return -EINVAL;
    }
    pthread_mutex_lock(&enc->codec_mu);
    int prev = atomic_exchange_explicit(&enc->paused, paused ? 1 : 0, memory_order_acq_rel);
    if (paused) {
        if (g_media.AMediaCodec_setParameters) {
            (void)hyd_venc_set_param_int32_locked(enc, "drop-input-frames", 1);
        }
    } else if (prev != 0) {
        atomic_store_explicit(&enc->keyframe_pending, 1, memory_order_release);
        if (g_media.AMediaCodec_setParameters) {
            (void)hyd_venc_set_param_int32_locked(enc, "drop-input-frames", 0);
            (void)hyd_venc_set_param_int32_locked(enc, "request-sync", 0);
        }
    }
    pthread_mutex_unlock(&enc->codec_mu);
    return 0;
}

int32_t hyd_srv_venc_run_loop_hyd1(
    uint64_t handle,
    uint64_t hyd1_conn,
    uint32_t codec_id,
    int32_t width,
    int32_t height,
    bool is_client_resize,
    int32_t *out_status_flags) {
    (void)codec_id;
    if (out_status_flags) {
        *out_status_flags = 0;
    }
    HydVenc *enc = (HydVenc *)(uintptr_t)handle;
    if (!enc || !enc->codec || hyd1_conn == 0u) {
        return -EINVAL;
    }
    bool is_reattach = false;
    bool wait_for_keyframe = false;
    int sync_retries = 0;
    uint64_t reattach_deadline_us = 0u;

    pthread_mutex_lock(&enc->codec_mu);
    if (atomic_load_explicit(&enc->stopped, memory_order_acquire) != 0) {
        pthread_mutex_unlock(&enc->codec_mu);
        return 0;
    }
    if (atomic_load_explicit(&enc->started, memory_order_acquire) == 0) {
        media_status_t st = g_media.AMediaCodec_start(enc->codec);
        if (st != AMEDIA_OK) {
            pthread_mutex_unlock(&enc->codec_mu);
            hyd_srv_log(HYD_LOG_ERROR, "AMediaCodec_start failed: %d", (int)st);
            return -ENODEV;
        }
        atomic_store_explicit(&enc->started, 1, memory_order_release);
    } else {
        is_reattach = true;
        atomic_store_explicit(&enc->detach_requested, 0, memory_order_release);
        atomic_store_explicit(&enc->paused, 0, memory_order_release);
    }
    if (atomic_load_explicit(&enc->paused, memory_order_acquire) != 0 &&
        g_media.AMediaCodec_setParameters) {
        (void)hyd_venc_set_param_int32_locked(enc, "drop-input-frames", 1);
    }
    pthread_mutex_unlock(&enc->codec_mu);

    if (is_reattach) {
        for (int drain_i = 0; drain_i < HYD_VENC_REATTACH_DRAIN_LIMIT; drain_i++) {
            AMediaCodecBufferInfo dinfo;
            memset(&dinfo, 0, sizeof(dinfo));
            ssize_t didx = g_media.AMediaCodec_dequeueOutputBuffer(enc->codec, &dinfo, 0);
            if (didx == AMEDIACODEC_INFO_TRY_AGAIN_LATER) {
                break;
            }
            if (didx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED ||
                didx == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) {
                continue;
            }
            if (didx < 0) {
                return -EIO;
            }
            if (dinfo.size > 0 && dinfo.offset >= 0 &&
                (dinfo.flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG) != 0u) {
                size_t out_size = 0;
                uint8_t *buf = g_media.AMediaCodec_getOutputBuffer(enc->codec, (size_t)didx, &out_size);
                if (buf && (size_t)dinfo.offset <= out_size && (size_t)dinfo.size <= out_size - (size_t)dinfo.offset) {
                    pthread_mutex_lock(&enc->codec_mu);
                    hyd_venc_cache_csd_locked(enc, buf + dinfo.offset, (size_t)dinfo.size);
                    pthread_mutex_unlock(&enc->codec_mu);
                }
            }
            bool saw_eos = (dinfo.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0u;
            g_media.AMediaCodec_releaseOutputBuffer(enc->codec, (size_t)didx, false);
            if (saw_eos) {
                return -EPIPE;
            }
        }
    }

    if (width > 0 && height > 0) {
        uint32_t rflags = is_client_resize ? HYD_SRV_SESSION_CLIENT_RESIZED : 0u;
        int32_t rrc = hyd_hyd1_write_video_reset(hyd1_conn, (uint32_t)width, (uint32_t)height, rflags);
        if (rrc < 0) {
            return rrc;
        }
        if (out_status_flags) {
            *out_status_flags |= HYD_VENC_STATUS_HEADER_SENT;
        }
    }

    if (is_reattach) {
        uint8_t *csd_copy = NULL;
        size_t csd_copy_len = 0u;
        pthread_mutex_lock(&enc->codec_mu);
        if (enc->csd_buf && enc->csd_len > 0u) {
            csd_copy = malloc(enc->csd_len);
            if (csd_copy) {
                memcpy(csd_copy, enc->csd_buf, enc->csd_len);
                csd_copy_len = enc->csd_len;
            }
        }
        pthread_mutex_unlock(&enc->codec_mu);
        if (csd_copy && csd_copy_len > 0u) {
            uint64_t now_us = hyd_hyd1_mono_us();
            int32_t crc = hyd_hyd1_write_video_packet(
                hyd1_conn,
                HYD1_FLAG_CONFIG,
                0u,
                now_us,
                now_us,
                csd_copy,
                csd_copy_len);
            free(csd_copy);
            if (crc < 0) {
                return crc;
            }
        } else {
            free(csd_copy);
        }
        if (g_media.AMediaCodec_setParameters) {
            pthread_mutex_lock(&enc->codec_mu);
            (void)hyd_venc_set_param_int32_locked(enc, "drop-input-frames", 0);
            (void)hyd_venc_set_param_int32_locked(enc, "request-sync", 0);
            pthread_mutex_unlock(&enc->codec_mu);
        }
        atomic_store_explicit(&enc->keyframe_pending, 0, memory_order_release);
        wait_for_keyframe = true;
        reattach_deadline_us = hyd_hyd1_mono_us() + HYD_VENC_REATTACH_KEYFRAME_TIMEOUT_US;
    }

    AMediaCodecBufferInfo info;
    while (!atomic_load_explicit(&enc->stopped, memory_order_acquire) &&
           !atomic_load_explicit(&enc->detach_requested, memory_order_acquire)) {
        if (wait_for_keyframe && reattach_deadline_us > 0u &&
            hyd_hyd1_mono_us() >= reattach_deadline_us) {
            hyd_srv_log(HYD_LOG_WARN, "warm_encoder reattach timed out waiting for sync frame");
            return -ETIMEDOUT;
        }
        if (atomic_exchange_explicit(&enc->keyframe_pending, 0, memory_order_acq_rel) != 0) {
            (void)hyd_venc_set_param_int32(enc, "request-sync", 0);
        }
        memset(&info, 0, sizeof(info));
        ssize_t idx = g_media.AMediaCodec_dequeueOutputBuffer(enc->codec, &info, HYD_VENC_DEQUEUE_TIMEOUT_US);
        if (idx == AMEDIACODEC_INFO_TRY_AGAIN_LATER ||
            idx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED ||
            idx == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) {
            continue;
        }
        if (idx < 0) {
            return -EIO;
        }
        int32_t write_rc = 0;
        bool has_payload = (info.size > 0 && info.offset >= 0);
        bool is_config = has_payload && ((info.flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG) != 0u);
        bool is_key = has_payload && ((info.flags & AMEDIACODEC_BUFFER_FLAG_KEY_FRAME) != 0u);
        bool is_eos = (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0u;
        bool is_paused = atomic_load_explicit(&enc->paused, memory_order_acquire) != 0;
        bool is_stopped = atomic_load_explicit(&enc->stopped, memory_order_acquire) != 0;
        bool is_detached = atomic_load_explicit(&enc->detach_requested, memory_order_acquire) != 0;

        HydVencOutputStep step;
        hyd_srv_venc_eval_output(
            &wait_for_keyframe,
            has_payload,
            is_config,
            is_key,
            is_eos,
            is_paused,
            is_stopped,
            is_detached,
            &step);

        if (step.retry_sync && sync_retries < HYD_VENC_REATTACH_SYNC_RETRIES && g_media.AMediaCodec_setParameters) {
            sync_retries++;
            (void)hyd_venc_set_param_int32(enc, "request-sync", 0);
        }
        if (step.emit_payload) {
            size_t out_size = 0;
            uint8_t *buf = g_media.AMediaCodec_getOutputBuffer(enc->codec, (size_t)idx, &out_size);
            if (!buf || (size_t)info.offset > out_size || (size_t)info.size > out_size - (size_t)info.offset) {
                g_media.AMediaCodec_releaseOutputBuffer(enc->codec, (size_t)idx, false);
                return -EPROTO;
            }
            if (is_config) {
                pthread_mutex_lock(&enc->codec_mu);
                hyd_venc_cache_csd_locked(enc, buf + info.offset, (size_t)info.size);
                pthread_mutex_unlock(&enc->codec_mu);
            }
            uint8_t hflags = 0u;
            if (is_config) hflags |= HYD1_FLAG_CONFIG;
            if (is_key) hflags |= HYD1_FLAG_KEY_FRAME;
            uint64_t encode_done_us = hyd_hyd1_mono_us();
            uint64_t pts_us = info.presentationTimeUs > 0 ? (uint64_t)info.presentationTimeUs : 0u;
            uint64_t capture_us = (pts_us > 0u && pts_us <= encode_done_us) ? pts_us : encode_done_us;
            write_rc = hyd_hyd1_write_video_packet(
                hyd1_conn,
                hflags,
                pts_us,
                capture_us,
                encode_done_us,
                buf + info.offset,
                (size_t)info.size);
            if (write_rc == 0 && !is_config && out_status_flags) {
                *out_status_flags |= HYD_VENC_STATUS_FRAME_SENT;
            }
        }
        g_media.AMediaCodec_releaseOutputBuffer(enc->codec, (size_t)idx, false);
        if (write_rc < 0) {
            if (atomic_load_explicit(&enc->detach_requested, memory_order_acquire) != 0 &&
                atomic_load_explicit(&enc->stopped, memory_order_acquire) == 0 &&
                hyd_venc_is_disconnect_err(write_rc)) {
                if (out_status_flags) {
                    *out_status_flags |= HYD_VENC_STATUS_DETACHED;
                }
                return 0;
            }
            return write_rc;
        }
        if (step.end_loop) {
            if (step.exit_rc < 0) {
                hyd_srv_log(HYD_LOG_WARN,
                            "warm_encoder reattach hit unexpected early EOS before first keyframe");
            }
            return step.exit_rc;
        }
    }
    if (atomic_load_explicit(&enc->detach_requested, memory_order_acquire) != 0 &&
        atomic_load_explicit(&enc->stopped, memory_order_acquire) == 0) {
        if (out_status_flags) {
            *out_status_flags |= HYD_VENC_STATUS_DETACHED;
        }
    }
    return 0;
}

void hyd_srv_venc_detach(uint64_t handle) {
    HydVenc *enc = (HydVenc *)(uintptr_t)handle;
    if (!enc) {
        return;
    }
    atomic_store_explicit(&enc->detach_requested, 1, memory_order_release);
    pthread_mutex_lock(&enc->codec_mu);
    if (enc->codec && atomic_load_explicit(&enc->started, memory_order_acquire) != 0 &&
        atomic_load_explicit(&enc->stopped, memory_order_acquire) == 0 &&
        g_media.AMediaCodec_setParameters) {
        atomic_store_explicit(&enc->paused, 1, memory_order_release);
        (void)hyd_venc_set_param_int32_locked(enc, "drop-input-frames", 1);
    }
    pthread_mutex_unlock(&enc->codec_mu);
}

void hyd_srv_venc_stop(uint64_t handle) {
    HydVenc *enc = (HydVenc *)(uintptr_t)handle;
    if (!enc) {
        return;
    }
    atomic_store_explicit(&enc->stopped, 1, memory_order_release);
    pthread_mutex_lock(&enc->codec_mu);
    if (enc->codec && atomic_load_explicit(&enc->started, memory_order_acquire) != 0) {
        (void)g_media.AMediaCodec_signalEndOfInputStream(enc->codec);
    }
    pthread_mutex_unlock(&enc->codec_mu);
}

void hyd_srv_venc_close(uint64_t handle) {
    HydVenc *enc = (HydVenc *)(uintptr_t)handle;
    if (!enc) {
        return;
    }
    atomic_store_explicit(&enc->stopped, 1, memory_order_release);
    pthread_mutex_lock(&enc->codec_mu);
    if (enc->codec) {
        if (atomic_load_explicit(&enc->started, memory_order_acquire) != 0) {
            (void)g_media.AMediaCodec_stop(enc->codec);
            atomic_store_explicit(&enc->started, 0, memory_order_release);
        }
        (void)g_media.AMediaCodec_delete(enc->codec);
        enc->codec = NULL;
    }
    free(enc->csd_buf);
    enc->csd_buf = NULL;
    enc->csd_len = 0u;
    enc->csd_cap = 0u;
    pthread_mutex_unlock(&enc->codec_mu);
    if (enc->window) {
        g_media.ANativeWindow_release(enc->window);
        enc->window = NULL;
    }
    pthread_mutex_destroy(&enc->codec_mu);
    free(enc);
}

#else /* !__ANDROID__ */

uint64_t hyd_srv_venc_open(
    int32_t width,
    int32_t height,
    uint32_t codec_id,
    int32_t bit_rate,
    float max_fps,
    int32_t i_frame_interval_sec,
    int64_t repeat_prev_frame_us,
    const char *encoder_name,
    const char *codec_options) {
    (void)width;
    (void)height;
    (void)codec_id;
    (void)bit_rate;
    (void)max_fps;
    (void)i_frame_interval_sec;
    (void)repeat_prev_frame_us;
    (void)encoder_name;
    (void)codec_options;
    return 0;
}

void *hyd_srv_venc_get_native_window(uint64_t handle) {
    (void)handle;
    return NULL;
}

int32_t hyd_srv_venc_run_loop(
    uint64_t handle,
    int32_t fd,
    uint32_t codec_id,
    bool send_stream_meta,
    bool send_frame_meta,
    int32_t width,
    int32_t height,
    bool is_client_resize,
    int32_t *out_status_flags) {
    if (out_status_flags) {
        *out_status_flags = 0;
    }
    (void)handle;
    (void)fd;
    (void)codec_id;
    (void)send_stream_meta;
    (void)send_frame_meta;
    (void)width;
    (void)height;
    (void)is_client_resize;
    return -ENOSYS;
}

int32_t hyd_srv_venc_run_loop_hyd1(
    uint64_t handle,
    uint64_t hyd1_conn,
    uint32_t codec_id,
    int32_t width,
    int32_t height,
    bool is_client_resize,
    int32_t *out_status_flags) {
    if (out_status_flags) {
        *out_status_flags = 0;
    }
    (void)handle;
    (void)hyd1_conn;
    (void)codec_id;
    (void)width;
    (void)height;
    (void)is_client_resize;
    return -ENOSYS;
}

int32_t hyd_srv_venc_set_bitrate(uint64_t handle, int32_t bps) {
    (void)handle;
    (void)bps;
    return -ENOSYS;
}

int32_t hyd_srv_venc_request_keyframe(uint64_t handle) {
    (void)handle;
    return -ENOSYS;
}

int32_t hyd_srv_venc_set_paused(uint64_t handle, bool paused) {
    (void)handle;
    (void)paused;
    return -ENOSYS;
}

void hyd_srv_venc_detach(uint64_t handle) {
    (void)handle;
}

void hyd_srv_venc_stop(uint64_t handle) {
    (void)handle;
}

void hyd_srv_venc_close(uint64_t handle) {
    (void)handle;
}

#endif

void hyd_srv_venc_eval_output(
    bool *wait_for_keyframe,
    bool has_payload,
    bool is_config,
    bool is_key,
    bool is_eos,
    bool is_paused,
    bool stopped,
    bool detach_requested,
    HydVencOutputStep *out_step) {
    if (!out_step) {
        return;
    }
    memset(out_step, 0, sizeof(*out_step));
    bool waiting = wait_for_keyframe ? *wait_for_keyframe : false;
    bool early_reattach_eos = is_eos && waiting && !stopped && !detach_requested;
    if (has_payload && (!is_paused || is_config)) {
        if (waiting && !is_config) {
            if (!is_key) {
                out_step->retry_sync = true;
            } else {
                waiting = false;
                early_reattach_eos = false;
                out_step->emit_payload = true;
            }
        } else if (!early_reattach_eos) {
            out_step->emit_payload = true;
        }
    }
    if (wait_for_keyframe) {
        *wait_for_keyframe = waiting;
    }
    if (is_eos) {
        out_step->end_loop = true;
        out_step->exit_rc = (waiting && !stopped && !detach_requested) ? -EPIPE : 0;
    }
}

/* ==========================================================================
 * Fast PNG RGBA8 encoder (libz via dlopen, zero link-time -lz dependency)
 * ========================================================================== */

#define HYD_SRV_PNG_MAX_DIM        16384u
#define HYD_SRV_PNG_FIXED_OVERHEAD 57u /* 8 sig + 25 IHDR + 12 IDAT hdr/crc + 12 IEND */
#define HYD_SRV_ZLIB_OK            0
#define HYD_SRV_ZLIB_BEST_SPEED    1

typedef struct HydSrvZlibApi {
    pthread_mutex_t mu;
    int tried;
    int ok;
    void *lib;
    unsigned long (*crc32)(unsigned long crc, const unsigned char *buf, unsigned int len);
    unsigned long (*compressBound)(unsigned long sourceLen);
    int (*compress2)(unsigned char *dest, unsigned long *destLen,
                     const unsigned char *source, unsigned long sourceLen, int level);
} HydSrvZlibApi;

static HydSrvZlibApi g_srv_zlib = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
};

static int hyd_srv_zlib_load(void) {
    pthread_mutex_lock(&g_srv_zlib.mu);
    if (g_srv_zlib.tried) {
        int ok = g_srv_zlib.ok;
        pthread_mutex_unlock(&g_srv_zlib.mu);
        return ok;
    }
    g_srv_zlib.tried = 1;

#if defined(__ANDROID__)
    void *lib = dlopen("libz.so", RTLD_LAZY | RTLD_LOCAL);
#elif defined(__APPLE__)
    void *lib = dlopen("/usr/lib/libz.1.dylib", RTLD_LAZY | RTLD_LOCAL);
    if (!lib) {
        lib = dlopen("libz.dylib", RTLD_LAZY | RTLD_LOCAL);
    }
#elif defined(__linux__)
    void *lib = dlopen("libz.so.1", RTLD_LAZY | RTLD_LOCAL);
#else
    void *lib = NULL;
#endif
    if (!lib) {
        pthread_mutex_unlock(&g_srv_zlib.mu);
        return 0;
    }

    void *s_crc = dlsym(lib, "crc32");
    void *s_bound = dlsym(lib, "compressBound");
    void *s_comp2 = dlsym(lib, "compress2");
    if (!s_crc || !s_bound || !s_comp2) {
        dlclose(lib);
        pthread_mutex_unlock(&g_srv_zlib.mu);
        return 0;
    }

    g_srv_zlib.lib = lib;
    memcpy(&g_srv_zlib.crc32, &s_crc, sizeof(s_crc));
    memcpy(&g_srv_zlib.compressBound, &s_bound, sizeof(s_bound));
    memcpy(&g_srv_zlib.compress2, &s_comp2, sizeof(s_comp2));
    g_srv_zlib.ok = 1;
    pthread_mutex_unlock(&g_srv_zlib.mu);
    return 1;
}

static uint32_t hyd_srv_png_chunk_crc(const uint8_t type[4], const uint8_t *data, uint32_t len) {
    unsigned long crc = g_srv_zlib.crc32(0UL, NULL, 0u);
    crc = g_srv_zlib.crc32(crc, type, 4u);
    if (len > 0u) {
        crc = g_srv_zlib.crc32(crc, data, (unsigned int)len);
    }
    return (uint32_t)(crc & 0xFFFFFFFFUL);
}

uint64_t hyd_srv_png_encode_bound(uint32_t width, uint32_t height) {
    if (width == 0u || height == 0u || width > HYD_SRV_PNG_MAX_DIM || height > HYD_SRV_PNG_MAX_DIM) {
        return 0u;
    }
    uint64_t row_bytes = (uint64_t)width * 4u;
    uint64_t filtered_len = (1u + row_bytes) * (uint64_t)height;
    if (filtered_len == 0u || filtered_len > (uint64_t)ULONG_MAX || filtered_len > (uint64_t)SIZE_MAX) {
        return 0u;
    }
    if (!hyd_srv_zlib_load()) {
        return 0u;
    }
    unsigned long bound = g_srv_zlib.compressBound((unsigned long)filtered_len);
    if ((uint64_t)bound > (uint64_t)UINT_MAX - 4u ||
        (uint64_t)bound > (uint64_t)INT32_MAX - HYD_SRV_PNG_FIXED_OVERHEAD) {
        return 0u;
    }
    return (uint64_t)HYD_SRV_PNG_FIXED_OVERHEAD + (uint64_t)bound;
}

static inline void hyd_srv_unpremul_rgba(const uint8_t *src, uint8_t out[4]) {
    uint32_t a = src[3];
    if (a == 0u) {
        out[0] = 0u;
        out[1] = 0u;
        out[2] = 0u;
        out[3] = 0u;
    } else if (a == 255u) {
        out[0] = src[0];
        out[1] = src[1];
        out[2] = src[2];
        out[3] = 255u;
    } else {
        uint32_t half = a >> 1;
        for (int c = 0; c < 3; c++) {
            uint32_t v = src[c];
            if (v >= a) {
                out[c] = 255u;
            } else {
                uint32_t u = (v * 255u + half) / a;
                out[c] = (uint8_t)(u > 255u ? 255u : u);
            }
        }
        out[3] = (uint8_t)a;
    }
}

int32_t hyd_srv_png_encode_rgba_ex(const uint8_t *rgba, uint32_t width, uint32_t height,
                                   int32_t premultiplied, uint8_t *out_buf, uint32_t out_cap) {
    if (!rgba || !out_buf) {
        return -EINVAL;
    }
    if (width == 0u || height == 0u || width > HYD_SRV_PNG_MAX_DIM || height > HYD_SRV_PNG_MAX_DIM) {
        return -EINVAL;
    }
    if (out_cap > (uint32_t)INT32_MAX) {
        return -EINVAL;
    }
    uint64_t row_bytes = (uint64_t)width * 4u;
    uint64_t rgba_filtered_len = (1u + row_bytes) * (uint64_t)height;
    if (rgba_filtered_len == 0u || rgba_filtered_len > (uint64_t)ULONG_MAX || rgba_filtered_len > (uint64_t)SIZE_MAX) {
        return -EINVAL;
    }
    if (!hyd_srv_zlib_load()) {
        return -ENOSYS;
    }
    unsigned long comp_bound = g_srv_zlib.compressBound((unsigned long)rgba_filtered_len);
    if ((uint64_t)comp_bound > (uint64_t)UINT_MAX - 4u ||
        (uint64_t)comp_bound > (uint64_t)INT32_MAX - HYD_SRV_PNG_FIXED_OVERHEAD) {
        return -EINVAL;
    }
    if ((uint64_t)out_cap < (uint64_t)HYD_SRV_PNG_FIXED_OVERHEAD + (uint64_t)comp_bound) {
        return -EINVAL;
    }

    /* Emit 3-byte RGB (color type 2) when every pixel is opaque; cuts scanline
     * volume by 25% while decoding to identical RGBA8 (A=255) and avoids any
     * unpremultiplication work when premultiplied != 0. */
    int is_opaque = 1;
    uint64_t pixel_count = (uint64_t)width * (uint64_t)height;
    for (uint64_t i = 0u; i < pixel_count; i++) {
        if (rgba[i * 4u + 3u] != 0xFFu) {
            is_opaque = 0;
            break;
        }
    }

    uint64_t dst_row_bytes = is_opaque ? ((uint64_t)width * 3u) : row_bytes;
    uint64_t filtered_len = (1u + dst_row_bytes) * (uint64_t)height;
    uint8_t *filtered = (uint8_t *)malloc((size_t)filtered_len);
    if (!filtered) {
        return -ENOMEM;
    }

    /* Apply PNG Sub filter (type 1) per scanline. */
    uint8_t *dst_row = filtered;
    const uint8_t *src_row = rgba;
    if (is_opaque) {
        for (uint32_t y = 0u; y < height; y++) {
            dst_row[0] = 1u;
            dst_row[1] = src_row[0];
            dst_row[2] = src_row[1];
            dst_row[3] = src_row[2];
            for (uint32_t x = 1u; x < width; x++) {
                const uint8_t *cur = src_row + (uint64_t)x * 4u;
                const uint8_t *prev = cur - 4u;
                uint8_t *out_px = dst_row + 1u + (uint64_t)x * 3u;
                out_px[0] = (uint8_t)(cur[0] - prev[0]);
                out_px[1] = (uint8_t)(cur[1] - prev[1]);
                out_px[2] = (uint8_t)(cur[2] - prev[2]);
            }
            dst_row += 1u + dst_row_bytes;
            src_row += row_bytes;
        }
    } else if (premultiplied != 0) {
        for (uint32_t y = 0u; y < height; y++) {
            uint8_t prev[4];
            uint8_t cur[4];
            dst_row[0] = 1u;
            hyd_srv_unpremul_rgba(src_row, prev);
            memcpy(dst_row + 1u, prev, 4u);
            for (uint32_t x = 1u; x < width; x++) {
                hyd_srv_unpremul_rgba(src_row + (uint64_t)x * 4u, cur);
                uint8_t *out_px = dst_row + 1u + (uint64_t)x * 4u;
                out_px[0] = (uint8_t)(cur[0] - prev[0]);
                out_px[1] = (uint8_t)(cur[1] - prev[1]);
                out_px[2] = (uint8_t)(cur[2] - prev[2]);
                out_px[3] = (uint8_t)(cur[3] - prev[3]);
                memcpy(prev, cur, 4u);
            }
            dst_row += 1u + dst_row_bytes;
            src_row += row_bytes;
        }
    } else {
        for (uint32_t y = 0u; y < height; y++) {
            dst_row[0] = 1u;
            memcpy(dst_row + 1u, src_row, 4u);
            for (uint64_t x = 4u; x < row_bytes; x++) {
                dst_row[1u + x] = (uint8_t)(src_row[x] - src_row[x - 4u]);
            }
            dst_row += 1u + dst_row_bytes;
            src_row += row_bytes;
        }
    }

    unsigned long comp_len = (unsigned long)(out_cap - HYD_SRV_PNG_FIXED_OVERHEAD);
    int zrc = g_srv_zlib.compress2(out_buf + 41u, &comp_len,
                                   filtered, (unsigned long)filtered_len,
                                   HYD_SRV_ZLIB_BEST_SPEED);
    free(filtered);
    if (zrc != HYD_SRV_ZLIB_OK ||
        (uint64_t)comp_len > (uint64_t)UINT_MAX - 4u ||
        (uint64_t)comp_len > (uint64_t)out_cap - HYD_SRV_PNG_FIXED_OVERHEAD) {
        return -EIO;
    }

    static const uint8_t k_png_sig[8] = {
        0x89u, 0x50u, 0x4Eu, 0x47u, 0x0Du, 0x0Au, 0x1Au, 0x0Au,
    };
    static const uint8_t k_ihdr[4] = {'I', 'H', 'D', 'R'};
    static const uint8_t k_idat[4] = {'I', 'D', 'A', 'T'};
    static const uint8_t k_iend[4] = {'I', 'E', 'N', 'D'};

    memcpy(out_buf, k_png_sig, sizeof(k_png_sig));

    hyd_put_u32_be(out_buf + 8u, 13u);
    memcpy(out_buf + 12u, k_ihdr, 4u);
    hyd_put_u32_be(out_buf + 16u, width);
    hyd_put_u32_be(out_buf + 20u, height);
    out_buf[24] = 8u; /* bit depth */
    out_buf[25] = is_opaque ? 2u : 6u; /* color type: RGB if opaque else RGBA */
    out_buf[26] = 0u; /* compression method: deflate */
    out_buf[27] = 0u; /* filter method: adaptive 0 */
    out_buf[28] = 0u; /* interlace method: none */
    hyd_put_u32_be(out_buf + 29u, hyd_srv_png_chunk_crc(k_ihdr, out_buf + 16u, 13u));

    uint32_t idat_len = (uint32_t)comp_len;
    hyd_put_u32_be(out_buf + 33u, idat_len);
    memcpy(out_buf + 37u, k_idat, 4u);
    hyd_put_u32_be(out_buf + 41u + (uint64_t)idat_len,
                   hyd_srv_png_chunk_crc(k_idat, out_buf + 41u, idat_len));

    uint64_t iend_off = 45u + (uint64_t)idat_len;
    hyd_put_u32_be(out_buf + iend_off, 0u);
    memcpy(out_buf + iend_off + 4u, k_iend, 4u);
    hyd_put_u32_be(out_buf + iend_off + 8u, hyd_srv_png_chunk_crc(k_iend, NULL, 0u));

    return (int32_t)(iend_off + 12u);
}

int32_t hyd_srv_png_encode_rgba(const uint8_t *rgba, uint32_t width, uint32_t height,
                                uint8_t *out_buf, uint32_t out_cap) {
    return hyd_srv_png_encode_rgba_ex(rgba, width, height, 0, out_buf, out_cap);
}
