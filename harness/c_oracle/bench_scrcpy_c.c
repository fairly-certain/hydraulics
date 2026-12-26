#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "adb/adb_parser.h"
#include "control_msg.h"
#include "device_msg.h"
#include "options.h"
#include "util/audiobuf.h"
#include "util/binary.h"
#include "util/str.h"

/* Upstream demuxer.c framing constants (demuxer.c cannot compile without libavcodec). */
#define SC_PACKET_HEADER_SIZE 12
#define SC_PACKET_MAX_SIZE (64U * 1024U * 1024U)
#define SC_PACKET_FLAG_CONFIG    (UINT64_C(1) << 62)
#define SC_PACKET_FLAG_KEY_FRAME (UINT64_C(1) << 61)
#define SC_PACKET_PTS_MASK       (SC_PACKET_FLAG_KEY_FRAME - 1)

#define FNV1A_OFFSET UINT64_C(0xcbf29ce484222325)
#define FNV1A_PRIME  UINT64_C(0x100000001b3)

static inline uint64_t
fnv1a_byte(uint64_t h, uint8_t b) {
    h ^= (uint64_t) b;
    return h * FNV1A_PRIME;
}

static inline uint64_t
fnv1a_bytes(uint64_t h, const uint8_t *buf, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        h = fnv1a_byte(h, buf[i]);
    }
    return h;
}

static inline uint64_t
fnv1a_u64(uint64_t h, uint64_t v) {
    h ^= v;
    return h * FNV1A_PRIME;
}

static inline void
compiler_barrier_buf(uint8_t *buf) {
    __asm__ volatile("" : : "r"(buf) : "memory");
}

static uint64_t
now_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        perror("clock_gettime");
        exit(1);
    }
    return (uint64_t) ts.tv_sec * UINT64_C(1000000000) + (uint64_t) ts.tv_nsec;
}

static uint64_t
bench_packet_header(uint64_t iters) {
    uint64_t h = FNV1A_OFFSET;
    uint8_t hdr[SC_PACKET_HEADER_SIZE];

    for (uint64_t i = 0; i < iters; ++i) {
        uint64_t kind = i & 3U;
        if (kind == 0) {
            uint32_t client_resized = (uint32_t) ((i >> 2) & 1U);
            uint32_t width = 1080U + (uint32_t) ((i & 0x3cU) << 2);
            uint32_t height = 2400U - (uint32_t) ((i & 0x3cU) << 2);
            sc_write32be(&hdr[0], UINT32_C(0x80000000) | client_resized);
            sc_write32be(&hdr[4], width);
            sc_write32be(&hdr[8], height);
        } else if (kind == 1) {
            uint32_t size = 32U + (uint32_t) (i & 0xffU);
            sc_write64be(&hdr[0], SC_PACKET_FLAG_CONFIG);
            sc_write32be(&hdr[8], size);
        } else if (kind == 2) {
            uint64_t pts = (i * UINT64_C(16667)) & SC_PACKET_PTS_MASK;
            uint32_t size = 4096U + (uint32_t) ((i * 131U) & 0xffffU);
            sc_write64be(&hdr[0], SC_PACKET_FLAG_KEY_FRAME | pts);
            sc_write32be(&hdr[8], size);
        } else {
            uint64_t pts = (i * UINT64_C(16667)) & SC_PACKET_PTS_MASK;
            uint32_t size = 512U + (uint32_t) ((i * 97U) & 0x3fffU);
            sc_write64be(&hdr[0], pts);
            sc_write32be(&hdr[8], size);
        }

        compiler_barrier_buf(hdr);

        /* Exact upstream demuxer.c decode logic. */
        if (hdr[0] & 0x80U) {
            uint32_t w = sc_read32be(&hdr[4]);
            uint32_t ht = sc_read32be(&hdr[8]);
            uint32_t resized = hdr[3] & 1U;
            h = fnv1a_u64(h, ((uint64_t) resized << 63)
                                 | ((uint64_t) w << 32)
                                 | (uint64_t) ht);
        } else {
            uint64_t pts_flags = sc_read64be(&hdr[0]);
            uint32_t len = sc_read32be(&hdr[8]);
            if (len == 0 || len > SC_PACKET_MAX_SIZE) {
                fprintf(stderr, "invalid packet len: %" PRIu32 "\n", len);
                exit(1);
            }
            uint64_t is_config = (pts_flags & SC_PACKET_FLAG_CONFIG) ? 1U : 0U;
            uint64_t is_key = (!is_config && (pts_flags & SC_PACKET_FLAG_KEY_FRAME)) ? 1U : 0U;
            uint64_t pts = is_config ? 0U : (pts_flags & SC_PACKET_PTS_MASK);
            h = fnv1a_u64(h, (is_config << 62) | (is_key << 61) | pts);
            h = fnv1a_u64(h, (uint64_t) len);
        }
    }

    return h;
}

static uint64_t
bench_control_msg(uint64_t iters) {
    static const char *const TEXT_SHORT = "Hello, caf\xc3\xa9 \xe2\x82\xac \xf0\x9f\x98\x80";
    static const char *const TEXT_LONG =
        "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
        "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
        "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
        "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
        "0123456789abcdef0123456789abcdef0123456789\xf0\x9f\x9a\x80trailing";
    static const char *const CLIP_TEXT = "scrcpy-v5.2 clipboard payload \xc3\xa1\xc3\xa9\xc3\xad\xc3\xb3\xc3\xba";
    static const char *const UHID_NAME = "hydraulics-kb";
    static const uint8_t UHID_DESC[16] = {
        0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x05, 0x07,
        0x19, 0xe0, 0x29, 0xe7, 0x15, 0x00, 0x25, 0x01,
    };
    static const float PRESSURES[5] = { 0.0f, 0.25f, 0.5f, 0.75f, 1.0f };
    static const float SCROLLS[8] = { -20.0f, -16.0f, -8.0f, 0.0f, 4.0f, 8.0f, 16.0f, 20.0f };

    uint8_t buf[1024];
    uint64_t h = FNV1A_OFFSET;

    for (uint64_t i = 0; i < iters; ++i) {
        struct sc_control_msg msg;
        memset(&msg, 0, sizeof(msg));

        switch (i % 7U) {
            case 0:
                msg.type = SC_CONTROL_MSG_TYPE_INJECT_KEYCODE;
                msg.inject_keycode.action = (enum android_keyevent_action) (i & 1U);
                msg.inject_keycode.keycode = (enum android_keycode) (AKEYCODE_A + (i % 26U));
                msg.inject_keycode.repeat = (uint32_t) (i & 7U);
                msg.inject_keycode.metastate = (enum android_metastate) ((i & 1U) ? AMETA_SHIFT_ON : AMETA_NONE);
                break;
            case 1:
                msg.type = SC_CONTROL_MSG_TYPE_INJECT_TOUCH_EVENT;
                msg.inject_touch_event.action = (enum android_motionevent_action) (i % 3U);
                msg.inject_touch_event.pointer_id = (i & 1U) ? SC_POINTER_ID_MOUSE : (i & 0x0fU);
                msg.inject_touch_event.position.point.x = (int32_t) (i % 1080U);
                msg.inject_touch_event.position.point.y = (int32_t) ((i * 3U) % 2400U);
                msg.inject_touch_event.position.screen_size.width = 1080;
                msg.inject_touch_event.position.screen_size.height = 2400;
                msg.inject_touch_event.pressure = PRESSURES[i % 5U];
                msg.inject_touch_event.action_button = (enum android_motionevent_buttons) AMOTION_EVENT_BUTTON_PRIMARY;
                msg.inject_touch_event.buttons = (enum android_motionevent_buttons) AMOTION_EVENT_BUTTON_PRIMARY;
                break;
            case 2:
                msg.type = SC_CONTROL_MSG_TYPE_INJECT_SCROLL_EVENT;
                msg.inject_scroll_event.position.point.x = (int32_t) (i % 1080U);
                msg.inject_scroll_event.position.point.y = (int32_t) ((i * 5U) % 2400U);
                msg.inject_scroll_event.position.screen_size.width = 1080;
                msg.inject_scroll_event.position.screen_size.height = 2400;
                msg.inject_scroll_event.hscroll = SCROLLS[i & 7U];
                msg.inject_scroll_event.vscroll = SCROLLS[(i + 3U) & 7U];
                msg.inject_scroll_event.buttons = (enum android_motionevent_buttons) 0;
                break;
            case 3:
                msg.type = SC_CONTROL_MSG_TYPE_INJECT_TEXT;
                msg.inject_text.text = (char *) ((i & 1U) ? TEXT_LONG : TEXT_SHORT);
                break;
            case 4:
                msg.type = SC_CONTROL_MSG_TYPE_SET_CLIPBOARD;
                msg.set_clipboard.sequence = UINT64_C(0x1000) + i;
                msg.set_clipboard.paste = (i & 1U) != 0;
                msg.set_clipboard.text = (char *) CLIP_TEXT;
                break;
            case 5:
                msg.type = SC_CONTROL_MSG_TYPE_UHID_CREATE;
                msg.uhid_create.id = (uint16_t) (1U + (i & 7U));
                msg.uhid_create.vendor_id = 0x18d1;
                msg.uhid_create.product_id = 0x4ee7;
                msg.uhid_create.name = UHID_NAME;
                msg.uhid_create.report_desc_size = (uint16_t) sizeof(UHID_DESC);
                msg.uhid_create.report_desc = UHID_DESC;
                break;
            case 6:
                msg.type = SC_CONTROL_MSG_TYPE_UHID_INPUT;
                msg.uhid_input.id = (uint16_t) (1U + (i & 7U));
                msg.uhid_input.size = 8;
                msg.uhid_input.data[0] = (uint8_t) (i & 0xffU);
                msg.uhid_input.data[1] = 0x00;
                msg.uhid_input.data[2] = (uint8_t) (0x04U + (i % 26U));
                msg.uhid_input.data[3] = 0x00;
                msg.uhid_input.data[4] = 0x00;
                msg.uhid_input.data[5] = 0x00;
                msg.uhid_input.data[6] = 0x00;
                msg.uhid_input.data[7] = 0x00;
                break;
        }

        size_t n = sc_control_msg_serialize(&msg, buf);
        h = fnv1a_u64(h, (uint64_t) n);
        h = fnv1a_bytes(h, buf, n);
    }

    return h;
}

static uint64_t
bench_device_msg(uint64_t iters) {
    static const char *const CLIP = "Hydraulics clipboard: \xc3\xa1\xc3\xa9\xc3\xad\xc3\xb3\xc3\xba \xe2\x82\xac \xf0\x9f\x8e\xa7";
    const size_t clip_len = strlen(CLIP);

    uint8_t clip_pkt[128];
    clip_pkt[0] = DEVICE_MSG_TYPE_CLIPBOARD;
    sc_write32be(&clip_pkt[1], (uint32_t) clip_len);
    memcpy(&clip_pkt[5], CLIP, clip_len);
    const size_t clip_pkt_len = 5 + clip_len;

    uint8_t ack_pkt[9];
    ack_pkt[0] = DEVICE_MSG_TYPE_ACK_CLIPBOARD;
    sc_write64be(&ack_pkt[1], UINT64_C(0x0102030405060708));

    uint8_t uhid_pkt[17];
    uhid_pkt[0] = DEVICE_MSG_TYPE_UHID_OUTPUT;
    sc_write16be(&uhid_pkt[1], 0x1234);
    sc_write16be(&uhid_pkt[3], 12);
    for (size_t k = 0; k < 12; ++k) {
        uhid_pkt[5 + k] = (uint8_t) (0xa0U + k);
    }

    uint64_t h = FNV1A_OFFSET;
    struct sc_device_msg msg;

    for (uint64_t i = 0; i < iters; ++i) {
        const uint8_t *src;
        size_t src_len;
        switch (i % 3U) {
            case 0:
                src = clip_pkt;
                src_len = clip_pkt_len;
                break;
            case 1:
                src = ack_pkt;
                src_len = sizeof(ack_pkt);
                break;
            default:
                src = uhid_pkt;
                src_len = sizeof(uhid_pkt);
                break;
        }

        ssize_t r = sc_device_msg_deserialize(src, src_len, &msg);
        if (r <= 0) {
            fprintf(stderr, "sc_device_msg_deserialize failed: %zd\n", r);
            exit(1);
        }
        h = fnv1a_u64(h, (uint64_t) r);
        h = fnv1a_byte(h, (uint8_t) msg.type);
        if (msg.type == DEVICE_MSG_TYPE_CLIPBOARD) {
            h = fnv1a_bytes(h, (const uint8_t *) msg.clipboard.text,
                            strlen(msg.clipboard.text));
        } else if (msg.type == DEVICE_MSG_TYPE_ACK_CLIPBOARD) {
            h = fnv1a_u64(h, msg.ack_clipboard.sequence);
        } else if (msg.type == DEVICE_MSG_TYPE_UHID_OUTPUT) {
            h = fnv1a_u64(h, msg.uhid_output.id);
            h = fnv1a_u64(h, msg.uhid_output.size);
            h = fnv1a_bytes(h, msg.uhid_output.data, msg.uhid_output.size);
        }
        sc_device_msg_destroy(&msg);
    }

    return h;
}

static uint64_t
bench_orientation(uint64_t iters) {
    uint64_t h = FNV1A_OFFSET;

    for (uint64_t i = 0; i < iters; ++i) {
        enum sc_orientation src = (enum sc_orientation) (i & 7U);
        enum sc_orientation transform = (enum sc_orientation) ((i >> 3) & 7U);
        enum sc_orientation res = sc_orientation_apply(src, transform);
        h = fnv1a_byte(h, (uint8_t) res);
    }

    return h;
}

static uint64_t
bench_adb_parse(uint64_t iters) {
    static const char DEVICES_FIXTURE[] =
        "* daemon not running; starting now at tcp:5037\n"
        "* daemon started successfully\n"
        "adb server version (41) doesn't match this client (39); killing...\n"
        "List of devices attached\r\n"
        "0123456789abcdef\tdevice usb:2-1 product:komodo model:Pixel_9_Pro device:komodo transport_id:1\r\n"
        "192.168.1.42:5555\toffline transport_id:2\r\n"
        "emulator-5554\tdevice product:sdk_gphone64_x86_64 model:sdk_gphone64_x86_64 device:emu64xa transport_id:3\r\n"
        "my dev serial\tno permissions; see [http://developer.android.com/tools/device.html]\r\n";

    static const char IP_ROUTE_FIXTURE[] =
        "10.0.2.0/24 dev eth0 proto kernel scope link src 10.0.2.15\r\n"
        "192.168.1.0/24 dev wlan0  proto kernel  scope link  src 192.168.1.87\r\n";

    const size_t dev_len = sizeof(DEVICES_FIXTURE);
    const size_t ip_len = sizeof(IP_ROUTE_FIXTURE);
    char dev_buf[sizeof(DEVICES_FIXTURE)];
    char ip_buf[sizeof(IP_ROUTE_FIXTURE)];
    uint64_t h = FNV1A_OFFSET;

    for (uint64_t i = 0; i < iters; ++i) {
        memcpy(dev_buf, DEVICES_FIXTURE, dev_len);
        struct sc_vec_adb_devices vec = SC_VECTOR_INITIALIZER;
        bool ok = sc_adb_parse_devices(dev_buf, &vec);
        h = fnv1a_byte(h, (uint8_t) (ok ? 1 : 0));
        h = fnv1a_u64(h, (uint64_t) vec.size);
        for (size_t k = 0; k < vec.size; ++k) {
            const struct sc_adb_device *d = &vec.data[k];
            h = fnv1a_bytes(h, (const uint8_t *) d->serial, strlen(d->serial));
            h = fnv1a_bytes(h, (const uint8_t *) d->state, strlen(d->state));
            if (d->model) {
                h = fnv1a_bytes(h, (const uint8_t *) d->model, strlen(d->model));
            }
        }
        sc_adb_devices_destroy(&vec);

        memcpy(ip_buf, IP_ROUTE_FIXTURE, ip_len);
        char *ip = sc_adb_parse_device_ip(ip_buf);
        if (ip) {
            h = fnv1a_byte(h, 1);
            h = fnv1a_bytes(h, (const uint8_t *) ip, strlen(ip));
            free(ip);
        } else {
            h = fnv1a_byte(h, 0);
        }
    }

    return h;
}

static uint64_t
bench_utf8_trunc(uint64_t iters) {
    static const char *const STRINGS[6] = {
        "",
        "plain ascii device name 1234567890",
        "caf\xc3\xa9 r\xc3\xa9sum\xc3\xa9 \xc3\xa1\xc3\xa9\xc3\xad\xc3\xb3\xc3\xba",
        "\xe2\x82\xac\xe2\x82\xac\xe4\xb8\xad\xe6\x96\x87\xe3\x83\x86\xe3\x82\xb9\xe3\x83\x88",
        "\xf0\x9f\x9a\x80\xf0\x9f\x98\x80\xf0\x9f\x8e\xa7\xf0\x9f\x93\xb1",
        "Pixel 9 Pro \xe2\x80\x94 \xc3\xa1\xc3\xa9\xc3\xad\xc3\xb3\xc3\xba \xe4\xb8\xad\xe6\x96\x87 \xf0\x9f\x9a\x80 android-arm64 stream 0123456789abcdef",
    };
    static const size_t MAX_LENS[14] = {
        0, 1, 2, 3, 4, 5, 7, 10, 15, 23, 31, 63, 64, 300
    };

    uint64_t h = FNV1A_OFFSET;

    for (uint64_t i = 0; i < iters; ++i) {
        const char *s = STRINGS[i % 6U];
        size_t max_len = MAX_LENS[(i / 6U) % 14U];
        size_t idx = sc_str_utf8_truncation_index(s, max_len);
        h = fnv1a_u64(h, (uint64_t) idx);
    }

    return h;
}

static uint64_t
bench_audiobuf(uint64_t iters) {
    struct sc_audiobuf rb;
    if (!sc_audiobuf_init(&rb, 4, 256)) {
        fprintf(stderr, "sc_audiobuf_init failed\n");
        exit(1);
    }

    uint8_t src[128 * 4];
    uint8_t dst[128 * 4];
    for (size_t k = 0; k < sizeof(src); ++k) {
        src[k] = (uint8_t) ((k * 37U + 13U) & 0xffU);
    }

    /* Seed half-full so steady-state read/write immediately wraps around slot 257. */
    uint32_t seed = sc_audiobuf_write(&rb, src, 128);
    if (seed != 128) {
        fprintf(stderr, "initial sc_audiobuf_write failed: %" PRIu32 "\n", seed);
        exit(1);
    }

    uint64_t h = FNV1A_OFFSET;

    for (uint64_t i = 0; i < iters; ++i) {
        uint32_t write_n = (uint32_t) (19U + (i % 37U));
        uint32_t read_n = (uint32_t) (19U + ((i * 11U) % 37U));
        uint32_t src_off = (uint32_t) ((i & 31U) * 4U);

        uint32_t w = sc_audiobuf_write(&rb, src + src_off, write_n);
        uint32_t r = sc_audiobuf_read(&rb, dst, read_n);
        h = fnv1a_u64(h, (uint64_t) w);
        h = fnv1a_u64(h, (uint64_t) r);
        if (r > 0) {
            h = fnv1a_byte(h, dst[0]);
            h = fnv1a_byte(h, dst[(r >> 1) * 4U]);
            h = fnv1a_byte(h, dst[r * 4U - 1U]);
        }
    }

    sc_audiobuf_destroy(&rb);
    return h;
}

static uint64_t
parse_iters(const char *s) {
    if (!s || *s == '\0' || *s == '-' || *s == '+') {
        fprintf(stderr, "invalid iters: %s\n", s ? s : "(null)");
        exit(2);
    }
    errno = 0;
    char *end = NULL;
    unsigned long long val = strtoull(s, &end, 10);
    if (errno != 0 || !end || *end != '\0') {
        fprintf(stderr, "invalid iters: %s\n", s);
        exit(2);
    }
    return (uint64_t) val;
}

static void
usage(const char *prog) {
    fprintf(stderr,
            "usage: %s <packet-header|control-msg|device-msg|orientation|adb-parse|utf8-trunc|audiobuf> <iters> [--time]\n",
            prog);
}

int
main(int argc, char **argv) {
    if (argc < 3 || argc > 4) {
        usage(argv[0]);
        return 2;
    }

    bool report_time = false;
    if (argc == 4) {
        if (strcmp(argv[3], "--time") == 0) {
            report_time = true;
        } else {
            usage(argv[0]);
            return 2;
        }
    }

    const char *cmd = argv[1];
    uint64_t iters = parse_iters(argv[2]);

    uint64_t t0 = report_time ? now_ns() : 0;
    uint64_t checksum = 0;

    if (strcmp(cmd, "packet-header") == 0) {
        checksum = bench_packet_header(iters);
    } else if (strcmp(cmd, "control-msg") == 0) {
        checksum = bench_control_msg(iters);
    } else if (strcmp(cmd, "device-msg") == 0) {
        checksum = bench_device_msg(iters);
    } else if (strcmp(cmd, "orientation") == 0) {
        checksum = bench_orientation(iters);
    } else if (strcmp(cmd, "adb-parse") == 0) {
        checksum = bench_adb_parse(iters);
    } else if (strcmp(cmd, "utf8-trunc") == 0) {
        checksum = bench_utf8_trunc(iters);
    } else if (strcmp(cmd, "audiobuf") == 0) {
        checksum = bench_audiobuf(iters);
    } else {
        fprintf(stderr, "unknown subcommand: %s\n", cmd);
        usage(argv[0]);
        return 2;
    }

    if (report_time) {
        uint64_t elapsed = now_ns() - t0;
        double ns_per_iter = iters ? ((double) elapsed / (double) iters) : 0.0;
        fprintf(stderr, "%s iters=%" PRIu64 " elapsed_ns=%" PRIu64 " ns_per_iter=%.2f\n",
                cmd, iters, elapsed, ns_per_iter);
    }

    printf("%" PRIu64 "\n", checksum);
    return 0;
}
