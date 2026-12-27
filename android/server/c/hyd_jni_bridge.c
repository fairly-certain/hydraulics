#if defined(__ANDROID__)

#ifndef _GNU_SOURCE
#  define _GNU_SOURCE
#endif

#include "hyd_android_gl.h"
#include "hyd_android_sys.h"
#include "hyd_hyd1.h"

#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <dlfcn.h>
#include <errno.h>
#include <jni.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern int32_t blood_thread_enter(void);
extern void blood_thread_leave(void);
extern int32_t blood_last_trap_code(void);
extern const char *blood_last_trap_msg(void);
extern int32_t blood_cdylib_last_trap(void);

static int32_t hyd_check_blood_trap(const char *fn_name) {
    int32_t trapped = blood_cdylib_last_trap();
    int32_t code = blood_last_trap_code();
    if (trapped != 0 || code != 0) {
        const char *msg = blood_last_trap_msg();
        hyd_srv_log(
            HYD_LOG_ERROR,
            "Blood trap in %s: code=%d msg=%s",
            fn_name,
            code,
            msg ? msg : "(null)");
        return -EFAULT;
    }
    return 0;
}

typedef struct HydWindowJniApi {
    pthread_mutex_t mu;
    int tried;
    int ok;
    ANativeWindow *(*from_surface)(JNIEnv *, jobject);
    jobject (*to_surface)(JNIEnv *, ANativeWindow *);
    void (*release_window)(ANativeWindow *);
} HydWindowJniApi;

static HydWindowJniApi g_win_jni = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
};

static int hyd_win_jni_load(void) {
    pthread_mutex_lock(&g_win_jni.mu);
    if (g_win_jni.tried) {
        int ok = g_win_jni.ok;
        pthread_mutex_unlock(&g_win_jni.mu);
        return ok;
    }
    g_win_jni.tried = 1;
    void *la = dlopen("libandroid.so", RTLD_LAZY | RTLD_LOCAL);
    if (la) {
        void *f1 = dlsym(la, "ANativeWindow_fromSurface");
        void *f2 = dlsym(la, "ANativeWindow_toSurface");
        void *f3 = dlsym(la, "ANativeWindow_release");
        if (f1 && f2 && f3) {
            memcpy(&g_win_jni.from_surface, &f1, sizeof(f1));
            memcpy(&g_win_jni.to_surface, &f2, sizeof(f2));
            memcpy(&g_win_jni.release_window, &f3, sizeof(f3));
            g_win_jni.ok = 1;
        }
    }
    pthread_mutex_unlock(&g_win_jni.mu);
    return g_win_jni.ok;
}

static uint16_t jni_get_u16_be(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static int16_t jni_get_i16_be(const uint8_t *p) {
    return (int16_t)jni_get_u16_be(p);
}

static uint32_t jni_get_u32_be(const uint8_t *p) {
    return ((uint32_t)p[0] << 24)
         | ((uint32_t)p[1] << 16)
         | ((uint32_t)p[2] << 8)
         | (uint32_t)p[3];
}

static int32_t jni_get_i32_be(const uint8_t *p) {
    return (int32_t)jni_get_u32_be(p);
}

static uint64_t jni_get_u64_be(const uint8_t *p) {
    return ((uint64_t)jni_get_u32_be(p) << 32) | (uint64_t)jni_get_u32_be(p + 4);
}

static void jni_put_u32_be(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)((v >> 24) & 0xFFu);
    p[1] = (uint8_t)((v >> 16) & 0xFFu);
    p[2] = (uint8_t)((v >> 8) & 0xFFu);
    p[3] = (uint8_t)(v & 0xFFu);
}

static int hyd_is_pure_ascii(const uint8_t *data, size_t len) {
    for (size_t i = 0; i < len; i++) {
        if (data[i] == 0 || data[i] >= 0x80u) {
            return 0;
        }
    }
    return 1;
}

/* Converts standard UTF-8 bytes into a Java String without Modified-UTF-8 bugs. */
static jstring hyd_jni_new_utf8_string(JNIEnv *env, const uint8_t *data, size_t len) {
    if (len == 0) {
        return (*env)->NewStringUTF(env, "");
    }
    if (hyd_is_pure_ascii(data, len)) {
        char stack_buf[512];
        char *buf = (len < sizeof(stack_buf)) ? stack_buf : malloc(len + 1u);
        if (!buf) {
            return NULL;
        }
        memcpy(buf, data, len);
        buf[len] = '\0';
        jstring s = (*env)->NewStringUTF(env, buf);
        if (buf != stack_buf) free(buf);
        return s;
    }
    jclass str_cls = (*env)->FindClass(env, "java/lang/String");
    if (!str_cls) return NULL;
    jmethodID ctor = (*env)->GetMethodID(env, str_cls, "<init>", "([BLjava/lang/String;)V");
    if (!ctor) {
        (*env)->DeleteLocalRef(env, str_cls);
        return NULL;
    }
    jbyteArray arr = (*env)->NewByteArray(env, (jsize)len);
    if (!arr) {
        (*env)->DeleteLocalRef(env, str_cls);
        return NULL;
    }
    (*env)->SetByteArrayRegion(env, arr, 0, (jsize)len, (const jbyte *)data);
    jstring charset = (*env)->NewStringUTF(env, "UTF-8");
    jstring res = charset ? (jstring)(*env)->NewObject(env, str_cls, ctor, arr, charset) : NULL;
    if (charset) (*env)->DeleteLocalRef(env, charset);
    (*env)->DeleteLocalRef(env, arr);
    (*env)->DeleteLocalRef(env, str_cls);
    return res;
}

/* Copies a Java String as standard UTF-8 bytes (via getBytes("UTF-8")) into a malloc'd buffer. */
static int hyd_jni_get_utf8_bytes(JNIEnv *env, jstring s, uint8_t **out_ptr, size_t *out_len) {
    *out_ptr = NULL;
    *out_len = 0;
    if (!s) {
        return 0;
    }
    jclass str_cls = (*env)->FindClass(env, "java/lang/String");
    if (!str_cls) return -EIO;
    jmethodID get_bytes = (*env)->GetMethodID(env, str_cls, "getBytes", "(Ljava/lang/String;)[B");
    if (!get_bytes) {
        (*env)->DeleteLocalRef(env, str_cls);
        return -EIO;
    }
    jstring charset = (*env)->NewStringUTF(env, "UTF-8");
    if (!charset) {
        (*env)->DeleteLocalRef(env, str_cls);
        return -ENOMEM;
    }
    jbyteArray arr = (jbyteArray)(*env)->CallObjectMethod(env, s, get_bytes, charset);
    (*env)->DeleteLocalRef(env, charset);
    (*env)->DeleteLocalRef(env, str_cls);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        return -EIO;
    }
    if (!arr) {
        return 0;
    }
    jsize len = (*env)->GetArrayLength(env, arr);
    if (len < 0) {
        (*env)->DeleteLocalRef(env, arr);
        return -EINVAL;
    }
    uint8_t *buf = malloc((size_t)len + 1u);
    if (!buf) {
        (*env)->DeleteLocalRef(env, arr);
        return -ENOMEM;
    }
    if (len > 0) {
        (*env)->GetByteArrayRegion(env, arr, 0, len, (jbyte *)buf);
    }
    buf[len] = '\0';
    (*env)->DeleteLocalRef(env, arr);
    *out_ptr = buf;
    *out_len = (size_t)len;
    return 0;
}

static int hyd_jni_clear_exc(JNIEnv *env, const char *ctx) {
    if ((*env)->ExceptionCheck(env)) {
        hyd_srv_log(HYD_LOG_ERROR, "Java exception during %s", ctx);
        (*env)->ExceptionDescribe(env);
        (*env)->ExceptionClear(env);
        return 1;
    }
    return 0;
}

/* ==========================================================================
 * 1. nativeParseAndValidate([Ljava/lang/String;[J[Ljava/lang/String;)I
 * ========================================================================== */

#define HYD_INT_PARAM_COUNT 45
#define HYD_STR_PARAM_COUNT 11

static jint jni_parse_and_validate(
    JNIEnv *env,
    jclass cls,
    jobjectArray args,
    jlongArray out_ints,
    jobjectArray out_strs) {
    (void)cls;
    if (!args || !out_ints || !out_strs) {
        return -EINVAL;
    }
    jsize int_len = (*env)->GetArrayLength(env, out_ints);
    jsize str_len = (*env)->GetArrayLength(env, out_strs);
    if (int_len < HYD_INT_PARAM_COUNT || str_len < HYD_STR_PARAM_COUNT) {
        return -EINVAL;
    }
    jsize argc = (*env)->GetArrayLength(env, args);
    if (argc < 1) {
        return -EINVAL;
    }

    size_t packed_cap = 4096u;
    size_t packed_len = 0;
    uint8_t *packed = malloc(packed_cap);
    if (!packed) {
        return -ENOMEM;
    }
    for (jsize i = 0; i < argc; i++) {
        jstring item = (jstring)(*env)->GetObjectArrayElement(env, args, i);
        uint8_t *bytes = NULL;
        size_t blen = 0;
        int rc = hyd_jni_get_utf8_bytes(env, item, &bytes, &blen);
        if (item) (*env)->DeleteLocalRef(env, item);
        if (rc < 0) {
            free(packed);
            return rc;
        }
        if (packed_len + 4u + blen > packed_cap) {
            size_t next = packed_cap * 2u;
            while (next < packed_len + 4u + blen) {
                next *= 2u;
            }
            uint8_t *nb = realloc(packed, next);
            if (!nb) {
                free(bytes);
                free(packed);
                return -ENOMEM;
            }
            packed = nb;
            packed_cap = next;
        }
        jni_put_u32_be(packed + packed_len, (uint32_t)blen);
        packed_len += 4u;
        if (blen > 0) {
            memcpy(packed + packed_len, bytes, blen);
            packed_len += blen;
        }
        free(bytes);
    }

    int64_t ints_buf[HYD_INT_PARAM_COUNT];
    memset(ints_buf, 0, sizeof(ints_buf));
    uint8_t strs_buf[8192];
    memset(strs_buf, 0, sizeof(strs_buf));
    uint32_t str_offs[HYD_STR_PARAM_COUNT];
    uint32_t str_lens[HYD_STR_PARAM_COUNT];
    memset(str_offs, 0, sizeof(str_offs));
    memset(str_lens, 0, sizeof(str_lens));

    (void)blood_thread_enter();
    int32_t rc = hyd_srv_parse_options_flat(
        packed, packed_len,
        ints_buf, (size_t)HYD_INT_PARAM_COUNT,
        strs_buf, sizeof(strs_buf),
        str_offs, (size_t)HYD_STR_PARAM_COUNT,
        str_lens, (size_t)HYD_STR_PARAM_COUNT);
    if (hyd_check_blood_trap("hyd_srv_parse_options_flat") != 0) {
        rc = -EFAULT;
    }
    blood_thread_leave();
    free(packed);
    if (rc != 0) {
        return rc;
    }

    jlong jints[HYD_INT_PARAM_COUNT];
    for (int i = 0; i < HYD_INT_PARAM_COUNT; i++) {
        jints[i] = (jlong)ints_buf[i];
    }
    (*env)->SetLongArrayRegion(env, out_ints, 0, HYD_INT_PARAM_COUNT, jints);
    for (int i = 0; i < HYD_STR_PARAM_COUNT; i++) {
        if ((size_t)str_offs[i] + (size_t)str_lens[i] > sizeof(strs_buf)) {
            return -EPROTO;
        }
        jstring s = hyd_jni_new_utf8_string(env, strs_buf + str_offs[i], str_lens[i]);
        if (!s) {
            hyd_jni_clear_exc(env, "nativeParseAndValidate string alloc");
            return -ENOMEM;
        }
        (*env)->SetObjectArrayElement(env, out_strs, i, s);
        (*env)->DeleteLocalRef(env, s);
    }
    return 0;
}

/* ==========================================================================
 * 2-9. Transport & direct packet framing
 * ========================================================================== */

static jlong jni_open_transport(
    JNIEnv *env,
    jclass cls,
    jint scid,
    jboolean tunnel_forward,
    jboolean video,
    jboolean audio,
    jboolean control) {
    (void)env;
    (void)cls;
    return (jlong)hyd_srv_transport_open(
        scid,
        tunnel_forward == JNI_TRUE,
        video == JNI_TRUE,
        audio == JNI_TRUE,
        control == JNI_TRUE);
}

static jint jni_send_device_meta(JNIEnv *env, jclass cls, jlong handle, jstring device_name) {
    (void)cls;
    uint8_t *bytes = NULL;
    size_t blen = 0;
    int rc = hyd_jni_get_utf8_bytes(env, device_name, &bytes, &blen);
    if (rc < 0) return rc;
    int32_t wrc = hyd_srv_transport_send_device_meta((uint64_t)handle, bytes, blen);
    free(bytes);
    return wrc;
}

static jint jni_get_video_fd(JNIEnv *env, jclass cls, jlong handle) {
    (void)env; (void)cls;
    return hyd_srv_transport_get_video_fd((uint64_t)handle);
}

static jint jni_get_audio_fd(JNIEnv *env, jclass cls, jlong handle) {
    (void)env; (void)cls;
    return hyd_srv_transport_get_audio_fd((uint64_t)handle);
}

static jint jni_get_control_fd(JNIEnv *env, jclass cls, jlong handle) {
    (void)env; (void)cls;
    return hyd_srv_transport_get_control_fd((uint64_t)handle);
}

static jint jni_write_codec_header(JNIEnv *env, jclass cls, jint fd, jint codec_id) {
    (void)env; (void)cls;
    return hyd_srv_write_codec_header(fd, (uint32_t)codec_id);
}

static jint jni_write_session_header(
    JNIEnv *env, jclass cls, jint fd, jboolean client_resized, jint width, jint height) {
    (void)env; (void)cls;
    if (width < 0 || height < 0) return -EINVAL;
    return hyd_srv_write_session_header(
        fd, client_resized == JNI_TRUE, (uint32_t)width, (uint32_t)height);
}

static jint jni_write_packet_direct(
    JNIEnv *env,
    jclass cls,
    jint fd,
    jobject buf,
    jint offset,
    jint length,
    jlong pts_us,
    jboolean config,
    jboolean key_frame,
    jboolean send_frame_meta) {
    (void)cls;
    if (!buf || offset < 0 || length <= 0) {
        return -EINVAL;
    }
    uint8_t *direct = (uint8_t *)(*env)->GetDirectBufferAddress(env, buf);
    if (direct) {
        jlong cap = (*env)->GetDirectBufferCapacity(env, buf);
        if (cap < 0 || (int64_t)offset > cap || (int64_t)length > cap - (int64_t)offset) {
            return -EINVAL;
        }
        return hyd_srv_write_packet(
            fd,
            direct + offset,
            (size_t)length,
            (int64_t)pts_us,
            config == JNI_TRUE,
            key_frame == JNI_TRUE,
            send_frame_meta == JNI_TRUE);
    }
    /* Safe fallback for heap-backed ByteBuffers. */
    jclass bb_cls = (*env)->GetObjectClass(env, buf);
    if (!bb_cls) return -EINVAL;
    jmethodID has_arr = (*env)->GetMethodID(env, bb_cls, "hasArray", "()Z");
    if (!has_arr || (*env)->CallBooleanMethod(env, buf, has_arr) != JNI_TRUE) {
        (*env)->DeleteLocalRef(env, bb_cls);
        return -EINVAL;
    }
    jmethodID arr_mid = (*env)->GetMethodID(env, bb_cls, "array", "()[B");
    jmethodID off_mid = (*env)->GetMethodID(env, bb_cls, "arrayOffset", "()I");
    if (!arr_mid || !off_mid) {
        hyd_jni_clear_exc(env, "ByteBuffer.array/arrayOffset lookup");
        (*env)->DeleteLocalRef(env, bb_cls);
        return -EINVAL;
    }
    jbyteArray jarr = (jbyteArray)(*env)->CallObjectMethod(env, buf, arr_mid);
    if (hyd_jni_clear_exc(env, "ByteBuffer.array") || !jarr) {
        if (jarr) (*env)->DeleteLocalRef(env, jarr);
        (*env)->DeleteLocalRef(env, bb_cls);
        return -EINVAL;
    }
    jint arr_off = (*env)->CallIntMethod(env, buf, off_mid);
    (*env)->DeleteLocalRef(env, bb_cls);
    if (hyd_jni_clear_exc(env, "ByteBuffer.arrayOffset")) {
        (*env)->DeleteLocalRef(env, jarr);
        return -EINVAL;
    }
    jsize alen = (*env)->GetArrayLength(env, jarr);
    int64_t start = (int64_t)arr_off + (int64_t)offset;
    if (start < 0 || start > (int64_t)alen || (int64_t)length > (int64_t)alen - start) {
        (*env)->DeleteLocalRef(env, jarr);
        return -EINVAL;
    }
    jbyte *elems = (*env)->GetByteArrayElements(env, jarr, NULL);
    if (!elems) {
        (*env)->DeleteLocalRef(env, jarr);
        return -ENOMEM;
    }
    int32_t rc = hyd_srv_write_packet(
        fd,
        (const uint8_t *)(elems + start),
        (size_t)length,
        (int64_t)pts_us,
        config == JNI_TRUE,
        key_frame == JNI_TRUE,
        send_frame_meta == JNI_TRUE);
    (*env)->ReleaseByteArrayElements(env, jarr, elems, JNI_ABORT);
    (*env)->DeleteLocalRef(env, jarr);
    return rc;
}

/* ==========================================================================
 * 10-13. NDK AMediaCodec Video Encoder
 * ========================================================================== */

static jlong jni_venc_open(
    JNIEnv *env,
    jclass cls,
    jint codec_id,
    jint width,
    jint height,
    jint bit_rate,
    jfloat max_fps,
    jint i_frame_interval_sec,
    jlong repeat_prev_frame_us,
    jstring encoder_name,
    jstring codec_options,
    jobjectArray out_surface) {
    (void)cls;
    if (!out_surface || (*env)->GetArrayLength(env, out_surface) < 1) {
        return 0;
    }
    if (!hyd_win_jni_load()) {
        return 0;
    }
    uint8_t *enc_bytes = NULL;
    size_t enc_len = 0;
    uint8_t *opt_bytes = NULL;
    size_t opt_len = 0;
    if (hyd_jni_get_utf8_bytes(env, encoder_name, &enc_bytes, &enc_len) < 0) {
        return 0;
    }
    if (hyd_jni_get_utf8_bytes(env, codec_options, &opt_bytes, &opt_len) < 0) {
        free(enc_bytes);
        return 0;
    }
    uint64_t h = hyd_srv_venc_open(
        width,
        height,
        (uint32_t)codec_id,
        bit_rate,
        max_fps,
        i_frame_interval_sec,
        (int64_t)repeat_prev_frame_us,
        enc_bytes ? (const char *)enc_bytes : NULL,
        opt_bytes ? (const char *)opt_bytes : NULL);
    free(enc_bytes);
    free(opt_bytes);
    if (!h) {
        return 0;
    }
    ANativeWindow *win = (ANativeWindow *)hyd_srv_venc_get_native_window(h);
    jobject surf = win ? g_win_jni.to_surface(env, win) : NULL;
    if (hyd_jni_clear_exc(env, "ANativeWindow_toSurface") || !surf) {
        if (surf) {
            (*env)->DeleteLocalRef(env, surf);
        }
        hyd_srv_venc_close(h);
        return 0;
    }
    (*env)->SetObjectArrayElement(env, out_surface, 0, surf);
    (*env)->DeleteLocalRef(env, surf);
    return (jlong)h;
}

static jint jni_venc_run_loop(
    JNIEnv *env,
    jclass cls,
    jlong handle,
    jint fd,
    jint codec_id,
    jboolean send_stream_meta,
    jboolean send_frame_meta,
    jint width,
    jint height,
    jboolean is_client_resize,
    jintArray out_status) {
    (void)cls;
    int32_t status_flags = 0;
    int32_t rc = hyd_srv_venc_run_loop(
        (uint64_t)handle,
        fd,
        (uint32_t)codec_id,
        send_stream_meta == JNI_TRUE,
        send_frame_meta == JNI_TRUE,
        width,
        height,
        is_client_resize == JNI_TRUE,
        &status_flags);
    if (out_status != NULL && (*env)->GetArrayLength(env, out_status) >= 1) {
        jint jstatus = (jint)status_flags;
        (*env)->SetIntArrayRegion(env, out_status, 0, 1, &jstatus);
        hyd_jni_clear_exc(env, "nativeVencRunLoop out_status write");
    }
    return rc;
}

static void jni_venc_detach(JNIEnv *env, jclass cls, jlong handle) {
    (void)env; (void)cls;
    hyd_srv_venc_detach((uint64_t)handle);
}

static void jni_venc_stop(JNIEnv *env, jclass cls, jlong handle) {
    (void)env; (void)cls;
    hyd_srv_venc_stop((uint64_t)handle);
}

static void jni_venc_close(JNIEnv *env, jclass cls, jlong handle) {
    (void)env; (void)cls;
    hyd_srv_venc_close((uint64_t)handle);
}

static jint jni_venc_run_loop_hyd1(
    JNIEnv *env,
    jclass cls,
    jlong handle,
    jlong hyd1_conn,
    jint codec_id,
    jint width,
    jint height,
    jboolean is_client_resize,
    jintArray out_status) {
    (void)cls;
    int32_t status_flags = 0;
    int32_t rc = hyd_srv_venc_run_loop_hyd1(
        (uint64_t)handle,
        (uint64_t)hyd1_conn,
        (uint32_t)codec_id,
        width,
        height,
        is_client_resize == JNI_TRUE,
        &status_flags);
    if (out_status != NULL && (*env)->GetArrayLength(env, out_status) >= 1) {
        jint jstatus = (jint)status_flags;
        (*env)->SetIntArrayRegion(env, out_status, 0, 1, &jstatus);
        hyd_jni_clear_exc(env, "nativeVencRunLoopHyd1 out_status write");
    }
    return rc;
}

static jint jni_venc_set_bitrate(JNIEnv *env, jclass cls, jlong handle, jint bps) {
    (void)env; (void)cls;
    return hyd_srv_venc_set_bitrate((uint64_t)handle, bps);
}

static jint jni_venc_request_keyframe(JNIEnv *env, jclass cls, jlong handle) {
    (void)env; (void)cls;
    return hyd_srv_venc_request_keyframe((uint64_t)handle);
}

static jint jni_venc_set_paused(JNIEnv *env, jclass cls, jlong handle, jboolean paused) {
    (void)env; (void)cls;
    return hyd_srv_venc_set_paused((uint64_t)handle, paused == JNI_TRUE);
}

/* ==========================================================================
 * 14-16. EGL / GLES2 Affine OES Filter
 * ========================================================================== */

static jlong jni_gl_filter_open(
    JNIEnv *env,
    jclass cls,
    jobject output_surface,
    jint input_w,
    jint input_h,
    jint output_w,
    jint output_h,
    jfloatArray user_matrix16) {
    (void)cls;
    if (!output_surface || !hyd_win_jni_load()) {
        return 0;
    }
    float mat[16];
    const float *mat_ptr = NULL;
    if (user_matrix16) {
        if ((*env)->GetArrayLength(env, user_matrix16) < 16) {
            return 0;
        }
        (*env)->GetFloatArrayRegion(env, user_matrix16, 0, 16, mat);
        mat_ptr = mat;
    }
    ANativeWindow *win = g_win_jni.from_surface(env, output_surface);
    if (!win) {
        return 0;
    }
    uint64_t h = hyd_srv_gl_open(win, input_w, input_h, output_w, output_h, mat_ptr);
    if (!h) {
        g_win_jni.release_window(win);
        return 0;
    }
    return (jlong)h;
}

static jint jni_gl_filter_get_texture_id(JNIEnv *env, jclass cls, jlong handle) {
    (void)env; (void)cls;
    return (jint)hyd_srv_gl_get_texture_id((uint64_t)handle);
}

static jint jni_gl_filter_set_tex_matrix(
    JNIEnv *env,
    jclass cls,
    jlong handle,
    jfloatArray tex_matrix16) {
    (void)cls;
    if (!tex_matrix16 || (*env)->GetArrayLength(env, tex_matrix16) < 16) {
        return -EINVAL;
    }
    float mat[16];
    (*env)->GetFloatArrayRegion(env, tex_matrix16, 0, 16, mat);
    if (hyd_jni_clear_exc(env, "nativeGlFilterSetTexMatrix GetFloatArrayRegion")) {
        return -EIO;
    }
    return hyd_srv_gl_set_tex_matrix((uint64_t)handle, mat);
}

static jint jni_gl_filter_draw_frame(JNIEnv *env, jclass cls, jlong handle, jlong timestamp_ns) {
    (void)env; (void)cls;
    return hyd_srv_gl_draw_frame((uint64_t)handle, (int64_t)timestamp_ns);
}

static void jni_gl_filter_close(JNIEnv *env, jclass cls, jlong handle) {
    (void)env; (void)cls;
    hyd_srv_gl_close((uint64_t)handle);
}

/* ==========================================================================
 * 17. nativeRunControlLoop(JLjava/lang/Object;II)I
 * ========================================================================== */

typedef struct HydBinderIds {
    jmethodID on_inject_key;
    jmethodID on_inject_text;
    jmethodID on_inject_touch;
    jmethodID on_inject_scroll;
    jmethodID on_back_or_screen_on;
    jmethodID on_panel_action;
    jmethodID on_get_clipboard;
    jmethodID on_set_clipboard;
    jmethodID on_set_display_power;
    jmethodID on_rotate_device;
    jmethodID on_start_app;
    jmethodID on_reset_video;
    jmethodID on_camera_torch;
    jmethodID on_camera_zoom;
    jmethodID on_resize_display;
    jmethodID on_scan_file;
} HydBinderIds;

typedef struct HydUhidSlot {
    int active;
    uint16_t id;
    int fd;
} HydUhidSlot;

static int hyd_load_binder_ids(JNIEnv *env, jobject callbacks, HydBinderIds *ids) {
    memset(ids, 0, sizeof(*ids));
    jclass c = (*env)->GetObjectClass(env, callbacks);
    if (!c) return -EINVAL;

#define HYD_MID(field, name, sig) \
    do { \
        ids->field = (*env)->GetMethodID(env, c, name, sig); \
        if (!ids->field) { \
            hyd_jni_clear_exc(env, "lookup " name); \
            (*env)->DeleteLocalRef(env, c); \
            return -ENOENT; \
        } \
    } while (0)

    HYD_MID(on_inject_key,        "onInjectKey",        "(IIII)V");
    HYD_MID(on_inject_text,       "onInjectText",       "(Ljava/lang/String;)V");
    HYD_MID(on_inject_touch,      "onInjectTouch",      "(IJIIIIIII)V");
    HYD_MID(on_inject_scroll,     "onInjectScroll",     "(IIIIIII)V");
    HYD_MID(on_back_or_screen_on, "onBackOrScreenOn",   "(I)V");
    HYD_MID(on_panel_action,      "onPanelAction",      "(I)V");
    HYD_MID(on_get_clipboard,     "onGetClipboard",     "(I)V");
    HYD_MID(on_set_clipboard,     "onSetClipboard",     "(JZLjava/lang/String;)V");
    HYD_MID(on_set_display_power, "onSetDisplayPower",  "(Z)V");
    HYD_MID(on_rotate_device,     "onRotateDevice",     "()V");
    HYD_MID(on_start_app,         "onStartApp",         "(Ljava/lang/String;)V");
    HYD_MID(on_reset_video,       "onResetVideo",       "()V");
    HYD_MID(on_camera_torch,      "onCameraTorch",      "(I)V");
    HYD_MID(on_camera_zoom,       "onCameraZoom",       "(Z)V");
    HYD_MID(on_resize_display,    "onResizeDisplay",    "(II)V");
    HYD_MID(on_scan_file,         "onScanFile",         "(Ljava/lang/String;)V");
#undef HYD_MID

    (*env)->DeleteLocalRef(env, c);
    return 0;
}

static void hyd_uhid_slots_close_all(HydUhidSlot slots[HYD_SRV_MAX_UHID_DEVICES]) {
    for (int i = 0; i < HYD_SRV_MAX_UHID_DEVICES; i++) {
        if (slots[i].active) {
            (void)hyd_srv_uhid_destroy(slots[i].fd);
            slots[i].active = 0;
            slots[i].fd = -1;
        }
    }
}

static int hyd_uhid_find_slot(HydUhidSlot slots[HYD_SRV_MAX_UHID_DEVICES], uint16_t id) {
    for (int i = 0; i < HYD_SRV_MAX_UHID_DEVICES; i++) {
        if (slots[i].active && slots[i].id == id) return i;
    }
    return -1;
}

static int hyd_uhid_alloc_slot(HydUhidSlot slots[HYD_SRV_MAX_UHID_DEVICES], uint16_t id) {
    int existing = hyd_uhid_find_slot(slots, id);
    if (existing >= 0) {
        (void)hyd_srv_uhid_destroy(slots[existing].fd);
        slots[existing].active = 0;
        slots[existing].fd = -1;
        return existing;
    }
    for (int i = 0; i < HYD_SRV_MAX_UHID_DEVICES; i++) {
        if (!slots[i].active) return i;
    }
    return -1;
}

/* Returns >0 bytes consumed, 0 if more bytes needed, <0 on protocol/JNI error. */
static int64_t hyd_dispatch_one_control_msg(
    JNIEnv *env,
    jobject callbacks,
    const HydBinderIds *ids,
    HydUhidSlot slots[HYD_SRV_MAX_UHID_DEVICES],
    const uint8_t *raw,
    size_t avail) {
    if (avail == 0) return 0;
    uint8_t msg_type = raw[0];
    switch (msg_type) {
        case 0: { /* INJECT_KEYCODE */
            if (avail < 14u) return 0;
            jint action = raw[1];
            jint keycode = jni_get_i32_be(raw + 2);
            jint repeat = jni_get_i32_be(raw + 6);
            jint meta = jni_get_i32_be(raw + 10);
            (*env)->CallVoidMethod(env, callbacks, ids->on_inject_key, action, keycode, repeat, meta);
            if (hyd_jni_clear_exc(env, "onInjectKey")) return -EIO;
            return 14;
        }
        case 1: { /* INJECT_TEXT */
            if (avail < 5u) return 0;
            uint32_t len = jni_get_u32_be(raw + 1);
            if (len > 300u) return -EMSGSIZE;
            if (avail - 5u < len) return 0;
            jstring s = hyd_jni_new_utf8_string(env, raw + 5, len);
            if (!s) return -ENOMEM;
            (*env)->CallVoidMethod(env, callbacks, ids->on_inject_text, s);
            (*env)->DeleteLocalRef(env, s);
            if (hyd_jni_clear_exc(env, "onInjectText")) return -EIO;
            return (int64_t)(5u + len);
        }
        case 2: { /* INJECT_TOUCH_EVENT */
            if (avail < 32u) return 0;
            jint action = raw[1];
            jlong pointer_id = (jlong)jni_get_u64_be(raw + 2);
            jint x = jni_get_i32_be(raw + 10);
            jint y = jni_get_i32_be(raw + 14);
            jint sw = (jint)jni_get_u16_be(raw + 18);
            jint sh = (jint)jni_get_u16_be(raw + 20);
            jint pressure_u16 = (jint)jni_get_u16_be(raw + 22);
            jint action_btn = jni_get_i32_be(raw + 24);
            jint buttons = jni_get_i32_be(raw + 28);
            (*env)->CallVoidMethod(
                env, callbacks, ids->on_inject_touch,
                action, pointer_id, x, y, sw, sh, pressure_u16, action_btn, buttons);
            if (hyd_jni_clear_exc(env, "onInjectTouch")) return -EIO;
            return 32;
        }
        case 3: { /* INJECT_SCROLL_EVENT */
            if (avail < 21u) return 0;
            jint x = jni_get_i32_be(raw + 1);
            jint y = jni_get_i32_be(raw + 5);
            jint sw = (jint)jni_get_u16_be(raw + 9);
            jint sh = (jint)jni_get_u16_be(raw + 11);
            jint hscroll_i16 = (jint)jni_get_i16_be(raw + 13);
            jint vscroll_i16 = (jint)jni_get_i16_be(raw + 15);
            jint buttons = jni_get_i32_be(raw + 17);
            (*env)->CallVoidMethod(
                env, callbacks, ids->on_inject_scroll,
                x, y, sw, sh, hscroll_i16, vscroll_i16, buttons);
            if (hyd_jni_clear_exc(env, "onInjectScroll")) return -EIO;
            return 21;
        }
        case 4: { /* BACK_OR_SCREEN_ON */
            if (avail < 2u) return 0;
            (*env)->CallVoidMethod(env, callbacks, ids->on_back_or_screen_on, (jint)raw[1]);
            if (hyd_jni_clear_exc(env, "onBackOrScreenOn")) return -EIO;
            return 2;
        }
        case 5: /* EXPAND_NOTIFICATION_PANEL */
        case 6: /* EXPAND_SETTINGS_PANEL */
        case 7: { /* COLLAPSE_PANELS */
            (*env)->CallVoidMethod(env, callbacks, ids->on_panel_action, (jint)(msg_type - 5));
            if (hyd_jni_clear_exc(env, "onPanelAction")) return -EIO;
            return 1;
        }
        case 8: { /* GET_CLIPBOARD */
            if (avail < 2u) return 0;
            if (raw[1] > 2u) return -EPROTO;
            (*env)->CallVoidMethod(env, callbacks, ids->on_get_clipboard, (jint)raw[1]);
            if (hyd_jni_clear_exc(env, "onGetClipboard")) return -EIO;
            return 2;
        }
        case 9: { /* SET_CLIPBOARD */
            if (avail < 14u) return 0;
            jlong seq = (jlong)jni_get_u64_be(raw + 1);
            jboolean paste = raw[9] != 0u ? JNI_TRUE : JNI_FALSE;
            uint32_t len = jni_get_u32_be(raw + 10);
            if (len > HYD_SRV_MSG_MAX_SIZE - 14u) return -EMSGSIZE;
            if (avail - 14u < len) return 0;
            jstring s = hyd_jni_new_utf8_string(env, raw + 14, len);
            if (!s) return -ENOMEM;
            (*env)->CallVoidMethod(env, callbacks, ids->on_set_clipboard, seq, paste, s);
            (*env)->DeleteLocalRef(env, s);
            if (hyd_jni_clear_exc(env, "onSetClipboard")) return -EIO;
            return (int64_t)(14u + len);
        }
        case 10: { /* SET_DISPLAY_POWER */
            if (avail < 2u) return 0;
            (*env)->CallVoidMethod(env, callbacks, ids->on_set_display_power, raw[1] != 0u ? JNI_TRUE : JNI_FALSE);
            if (hyd_jni_clear_exc(env, "onSetDisplayPower")) return -EIO;
            return 2;
        }
        case 11: { /* ROTATE_DEVICE */
            (*env)->CallVoidMethod(env, callbacks, ids->on_rotate_device);
            if (hyd_jni_clear_exc(env, "onRotateDevice")) return -EIO;
            return 1;
        }
        case 12: { /* UHID_CREATE — pure native /dev/uhid, zero JNI calls */
            if (avail < 8u) return 0;
            uint16_t id = jni_get_u16_be(raw + 1);
            uint16_t vid = jni_get_u16_be(raw + 3);
            uint16_t pid = jni_get_u16_be(raw + 5);
            uint8_t name_len = raw[7];
            if (name_len > 127u) return -EMSGSIZE;
            size_t desc_len_off = 8u + (size_t)name_len;
            if (avail < desc_len_off + 2u) return 0;
            uint16_t desc_len = jni_get_u16_be(raw + desc_len_off);
            size_t total = desc_len_off + 2u + (size_t)desc_len;
            if (total > HYD_SRV_MSG_MAX_SIZE) return -EMSGSIZE;
            if (avail < total) return 0;
            int slot = hyd_uhid_alloc_slot(slots, id);
            if (slot < 0) {
                hyd_srv_log(HYD_LOG_WARN, "UHID device limit reached, ignoring id=%u", id);
                return (int64_t)total;
            }
            int32_t fd = hyd_srv_uhid_create(
                vid, pid, raw + 8, name_len, NULL, 0, raw + desc_len_off + 2u, desc_len);
            if (fd < 0) {
                hyd_srv_log(HYD_LOG_WARN, "UHID create id=%u failed: %d", id, fd);
            } else {
                slots[slot].active = 1;
                slots[slot].id = id;
                slots[slot].fd = fd;
            }
            return (int64_t)total;
        }
        case 13: { /* UHID_INPUT — pure native /dev/uhid, zero JNI calls */
            if (avail < 5u) return 0;
            uint16_t id = jni_get_u16_be(raw + 1);
            uint16_t len = jni_get_u16_be(raw + 3);
            size_t total = 5u + (size_t)len;
            if (total > HYD_SRV_MSG_MAX_SIZE) return -EMSGSIZE;
            if (avail < total) return 0;
            int slot = hyd_uhid_find_slot(slots, id);
            if (slot >= 0) {
                int32_t rc = hyd_srv_uhid_input(slots[slot].fd, raw + 5, len);
                if (rc < 0) {
                    hyd_srv_log(HYD_LOG_WARN, "UHID input id=%u failed: %d", id, rc);
                }
            }
            return (int64_t)total;
        }
        case 14: { /* UHID_DESTROY — pure native /dev/uhid, zero JNI calls */
            if (avail < 3u) return 0;
            uint16_t id = jni_get_u16_be(raw + 1);
            int slot = hyd_uhid_find_slot(slots, id);
            if (slot >= 0) {
                (void)hyd_srv_uhid_destroy(slots[slot].fd);
                slots[slot].active = 0;
                slots[slot].fd = -1;
            }
            return 3;
        }
        case 15: /* OPEN_HARD_KEYBOARD_SETTINGS (no callback slot in BinderCallbacks) */
            return 1;
        case 16: { /* START_APP */
            if (avail < 2u) return 0;
            uint8_t len = raw[1];
            if (avail - 2u < len) return 0;
            jstring s = hyd_jni_new_utf8_string(env, raw + 2, len);
            if (!s) return -ENOMEM;
            (*env)->CallVoidMethod(env, callbacks, ids->on_start_app, s);
            (*env)->DeleteLocalRef(env, s);
            if (hyd_jni_clear_exc(env, "onStartApp")) return -EIO;
            return (int64_t)(2u + len);
        }
        case 17: { /* RESET_VIDEO */
            (*env)->CallVoidMethod(env, callbacks, ids->on_reset_video);
            if (hyd_jni_clear_exc(env, "onResetVideo")) return -EIO;
            return 1;
        }
        case 18: { /* CAMERA_SET_TORCH */
            if (avail < 2u) return 0;
            (*env)->CallVoidMethod(env, callbacks, ids->on_camera_torch, (jint)(raw[1] != 0u ? 1 : 0));
            if (hyd_jni_clear_exc(env, "onCameraTorch")) return -EIO;
            return 2;
        }
        case 19: { /* CAMERA_ZOOM_IN */
            (*env)->CallVoidMethod(env, callbacks, ids->on_camera_zoom, JNI_TRUE);
            if (hyd_jni_clear_exc(env, "onCameraZoom(in)")) return -EIO;
            return 1;
        }
        case 20: { /* CAMERA_ZOOM_OUT */
            (*env)->CallVoidMethod(env, callbacks, ids->on_camera_zoom, JNI_FALSE);
            if (hyd_jni_clear_exc(env, "onCameraZoom(out)")) return -EIO;
            return 1;
        }
        case 21: { /* RESIZE_DISPLAY */
            if (avail < 5u) return 0;
            jint w = (jint)jni_get_u16_be(raw + 1);
            jint h = (jint)jni_get_u16_be(raw + 3);
            (*env)->CallVoidMethod(env, callbacks, ids->on_resize_display, w, h);
            if (hyd_jni_clear_exc(env, "onResizeDisplay")) return -EIO;
            return 5;
        }
        case 22: { /* SCAN_FILE */
            if (avail < 5u) return 0;
            uint32_t len = jni_get_u32_be(raw + 1);
            if (len > 256u) return -EMSGSIZE;
            if (avail - 5u < len) return 0;
            jstring s = hyd_jni_new_utf8_string(env, raw + 5, len);
            if (!s) return -ENOMEM;
            (*env)->CallVoidMethod(env, callbacks, ids->on_scan_file, s);
            (*env)->DeleteLocalRef(env, s);
            if (hyd_jni_clear_exc(env, "onScanFile")) return -EIO;
            return (int64_t)(5u + len);
        }
        default:
            return -EPROTO;
    }
}

static jint jni_run_control_loop(
    JNIEnv *env,
    jclass cls,
    jlong transport_handle,
    jobject callbacks,
    jint display_id,
    jint virtual_display_id) {
    (void)cls;
    (void)display_id;
    (void)virtual_display_id;
    int control_fd = hyd_srv_transport_get_control_fd((uint64_t)transport_handle);
    if (control_fd < 0 || !callbacks) {
        return -EINVAL;
    }
    HydBinderIds ids;
    int id_rc = hyd_load_binder_ids(env, callbacks, &ids);
    if (id_rc < 0) {
        return id_rc;
    }
    uint8_t *rx = malloc(HYD_SRV_MSG_MAX_SIZE);
    uint8_t *uhid_out = malloc(4096u);
    if (!rx || !uhid_out) {
        free(rx);
        free(uhid_out);
        return -ENOMEM;
    }
    size_t rx_len = 0;
    HydUhidSlot slots[HYD_SRV_MAX_UHID_DEVICES];
    memset(slots, 0, sizeof(slots));
    int rc = 0;

    for (;;) {
        struct pollfd pfds[1 + HYD_SRV_MAX_UHID_DEVICES];
        int slot_for_pfd[1 + HYD_SRV_MAX_UHID_DEVICES];
        nfds_t nfds = 0;
        pfds[nfds].fd = control_fd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        slot_for_pfd[nfds] = -1;
        nfds++;

        for (int i = 0; i < HYD_SRV_MAX_UHID_DEVICES; i++) {
            if (slots[i].active) {
                pfds[nfds].fd = slots[i].fd;
                pfds[nfds].events = POLLIN;
                pfds[nfds].revents = 0;
                slot_for_pfd[nfds] = i;
                nfds++;
            }
        }

        int pr = poll(pfds, nfds, -1);
        if (pr < 0) {
            if (errno == EINTR) continue;
            rc = -errno;
            break;
        }

        /* Service readable UHID output reports natively with zero JNI calls. */
        for (nfds_t k = 1; k < nfds; k++) {
            int sidx = slot_for_pfd[k];
            if ((pfds[k].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
                (void)hyd_srv_uhid_destroy(slots[sidx].fd);
                slots[sidx].active = 0;
                slots[sidx].fd = -1;
                continue;
            }
            if ((pfds[k].revents & POLLIN) != 0) {
                size_t out_len = 0;
                int32_t ur = hyd_srv_uhid_read_output(slots[sidx].fd, uhid_out, 4096u, &out_len);
                if (ur > 0) {
                    int32_t sr = hyd_srv_transport_send_uhid_output(
                        (uint64_t)transport_handle, slots[sidx].id, uhid_out, out_len);
                    if (sr < 0) {
                        rc = sr;
                        goto done;
                    }
                } else if (ur < 0 && ur != -EAGAIN && ur != -EWOULDBLOCK) {
                    (void)hyd_srv_uhid_destroy(slots[sidx].fd);
                    slots[sidx].active = 0;
                    slots[sidx].fd = -1;
                }
            }
        }

        if ((pfds[0].revents & (POLLERR | POLLNVAL)) != 0) {
            rc = -EPIPE;
            break;
        }
        if ((pfds[0].revents & (POLLIN | POLLHUP)) != 0) {
            size_t space = HYD_SRV_MSG_MAX_SIZE - rx_len;
            if (space == 0) {
                rc = -EMSGSIZE;
                break;
            }
            int64_t nr = hyd_srv_fd_read(control_fd, rx + rx_len, space);
            if (nr == 0) {
                rc = 0;
                break;
            }
            if (nr < 0) {
                rc = (int)nr;
                break;
            }
            rx_len += (size_t)nr;
            size_t off = 0;
            while (off < rx_len) {
                int64_t consumed = hyd_dispatch_one_control_msg(
                    env, callbacks, &ids, slots, rx + off, rx_len - off);
                if (consumed == 0) {
                    break;
                }
                if (consumed < 0) {
                    rc = (int)consumed;
                    goto done;
                }
                off += (size_t)consumed;
            }
            if (off > 0) {
                size_t rem = rx_len - off;
                if (rem > 0) {
                    memmove(rx, rx + off, rem);
                }
                rx_len = rem;
            }
        }
    }

done:
    hyd_uhid_slots_close_all(slots);
    free(uhid_out);
    free(rx);
    return rc;
}

/* ==========================================================================
 * 18-24. Clipboard, watchdog, transport teardown, affine matrix
 * ========================================================================== */

static jint jni_send_device_clipboard(JNIEnv *env, jclass cls, jlong handle, jstring text) {
    (void)cls;
    uint8_t *bytes = NULL;
    size_t blen = 0;
    int rc = hyd_jni_get_utf8_bytes(env, text, &bytes, &blen);
    if (rc < 0) return rc;
    int32_t sr = hyd_srv_send_device_clipboard((uint64_t)handle, bytes, blen);
    free(bytes);
    return sr;
}

static jint jni_send_ack_clipboard(JNIEnv *env, jclass cls, jlong handle, jlong sequence) {
    (void)env; (void)cls;
    return hyd_srv_send_ack_clipboard((uint64_t)handle, (uint64_t)sequence);
}

static jlong jni_start_cleanup_watchdog(
    JNIEnv *env,
    jclass cls,
    jboolean stay_awake,
    jint restore_stay_on,
    jboolean disable_show_touches,
    jint restore_screen_off_timeout,
    jboolean power_off_on_close,
    jint restore_ime_display_id,
    jint restore_ime_policy,
    jstring ime_classpath) {
    (void)cls;
    uint8_t *cp_bytes = NULL;
    size_t cp_len = 0;
    if (hyd_jni_get_utf8_bytes(env, ime_classpath, &cp_bytes, &cp_len) < 0) {
        return 0;
    }
    uint64_t h = hyd_srv_watchdog_start_ex(
        stay_awake == JNI_TRUE,
        restore_stay_on,
        disable_show_touches == JNI_TRUE,
        restore_screen_off_timeout,
        power_off_on_close == JNI_TRUE,
        restore_ime_display_id,
        restore_ime_policy,
        cp_bytes, cp_len);
    free(cp_bytes);
    return (jlong)h;
}

static void jni_stop_cleanup_watchdog(
    JNIEnv *env,
    jclass cls,
    jlong handle,
    jboolean skip_restore,
    jboolean skip_ime_restore) {
    (void)env; (void)cls;
    int32_t mode = 0;
    if (skip_restore == JNI_TRUE) {
        mode = 1;
    } else if (skip_ime_restore == JNI_TRUE) {
        mode = 2;
    }
    int32_t rc = hyd_srv_watchdog_stop_mode((uint64_t)handle, mode);
    if (rc != 0) {
        hyd_srv_log(HYD_LOG_WARN, "cleanup watchdog exited with status %d", rc);
    }
}

static void jni_shutdown_transport(JNIEnv *env, jclass cls, jlong handle) {
    (void)env; (void)cls;
    hyd_srv_transport_shutdown((uint64_t)handle);
}

static void jni_close_transport(JNIEnv *env, jclass cls, jlong handle) {
    (void)env; (void)cls;
    hyd_srv_transport_close((uint64_t)handle);
}

static jint jni_compute_affine_matrix(
    JNIEnv *env,
    jclass cls,
    jint display_w,
    jint display_h,
    jint orient_ord,
    jboolean flip,
    jfloat angle_deg,
    jint crop_x,
    jint crop_y,
    jint crop_w,
    jint crop_h,
    jfloatArray out_matrix16) {
    (void)cls;
    if (!out_matrix16 || (*env)->GetArrayLength(env, out_matrix16) < 16) {
        return -EINVAL;
    }
    float mat[16];
    memset(mat, 0, sizeof(mat));
    (void)blood_thread_enter();
    int32_t rc = hyd_srv_compute_affine_matrix(
        display_w, display_h, orient_ord,
        flip == JNI_TRUE, angle_deg,
        crop_x, crop_y, crop_w, crop_h,
        mat, 16u);
    if (hyd_check_blood_trap("hyd_srv_compute_affine_matrix") != 0) {
        rc = -EFAULT;
    }
    blood_thread_leave();
    if (rc != 0) {
        return rc;
    }
    (*env)->SetFloatArrayRegion(env, out_matrix16, 0, 16, mat);
    return 0;
}

/* ==========================================================================
 * 27+. HYD1 Resident Daemon & Multiplexed Transport
 * ========================================================================== */

static jlong jni_daemon_open(
    JNIEnv *env,
    jclass cls,
    jstring socket_name,
    jstring state_path,
    jstring jar_sha256,
    jbyteArray out_token16) {
    (void)cls;
    if (!socket_name || !state_path || !jar_sha256 || !out_token16 ||
        (*env)->GetArrayLength(env, out_token16) < (jsize)HYD1_AUTH_TOKEN_LEN) {
        return 0;
    }
    uint8_t *sock_b = NULL, *state_b = NULL, *hash_b = NULL;
    size_t sock_l = 0, state_l = 0, hash_l = 0;
    if (hyd_jni_get_utf8_bytes(env, socket_name, &sock_b, &sock_l) < 0) return 0;
    if (hyd_jni_get_utf8_bytes(env, state_path, &state_b, &state_l) < 0) {
        free(sock_b);
        return 0;
    }
    if (hyd_jni_get_utf8_bytes(env, jar_sha256, &hash_b, &hash_l) < 0) {
        free(sock_b);
        free(state_b);
        return 0;
    }
    uint8_t token[HYD1_AUTH_TOKEN_LEN];
    memset(token, 0, sizeof(token));
    uint64_t h = hyd_hyd1_daemon_open(
        sock_b ? (const char *)sock_b : "",
        state_b ? (const char *)state_b : "",
        hash_b ? (const char *)hash_b : "",
        token);
    free(sock_b);
    free(state_b);
    free(hash_b);
    if (h != 0u) {
        (*env)->SetByteArrayRegion(env, out_token16, 0, (jsize)HYD1_AUTH_TOKEN_LEN, (const jbyte *)token);
    }
    volatile uint8_t *vp = (volatile uint8_t *)token;
    for (size_t i = 0; i < sizeof(token); i++) vp[i] = 0u;
    return (jlong)h;
}

static jint jni_daemon_accept(JNIEnv *env, jclass cls, jlong daemon_handle, jint timeout_ms) {
    (void)env; (void)cls;
    return hyd_hyd1_daemon_accept((uint64_t)daemon_handle, timeout_ms);
}

static jboolean jni_daemon_verify_token(
    JNIEnv *env,
    jclass cls,
    jlong daemon_handle,
    jbyteArray token,
    jint offset,
    jint len) {
    (void)cls;
    if (!token || offset < 0 || len < 0) {
        return JNI_FALSE;
    }
    jsize alen = (*env)->GetArrayLength(env, token);
    if ((int64_t)offset > (int64_t)alen || (int64_t)len > (int64_t)alen - (int64_t)offset) {
        return JNI_FALSE;
    }
    if (len != (jint)HYD1_AUTH_TOKEN_LEN) {
        return JNI_FALSE;
    }
    uint8_t buf[HYD1_AUTH_TOKEN_LEN];
    (*env)->GetByteArrayRegion(env, token, offset, len, (jbyte *)buf);
    bool ok = hyd_hyd1_daemon_verify_token((uint64_t)daemon_handle, buf, (size_t)len);
    volatile uint8_t *vp = (volatile uint8_t *)buf;
    for (size_t i = 0; i < sizeof(buf); i++) vp[i] = 0u;
    return ok ? JNI_TRUE : JNI_FALSE;
}

static void jni_daemon_shutdown(JNIEnv *env, jclass cls, jlong daemon_handle) {
    (void)env; (void)cls;
    hyd_hyd1_daemon_shutdown((uint64_t)daemon_handle);
}

static void jni_daemon_close(JNIEnv *env, jclass cls, jlong daemon_handle) {
    (void)env; (void)cls;
    hyd_hyd1_daemon_close((uint64_t)daemon_handle);
}

static jlong jni_hyd1_conn_wrap(JNIEnv *env, jclass cls, jint fd) {
    (void)env; (void)cls;
    return (jlong)hyd_hyd1_conn_wrap(fd);
}

static jlong jni_hyd1_retain_conn(JNIEnv *env, jclass cls, jlong conn_handle) {
    (void)env; (void)cls;
    return (jlong)hyd_hyd1_conn_try_retain((uint64_t)conn_handle);
}

static jboolean jni_hyd1_peer_disconnected(JNIEnv *env, jclass cls, jlong conn_handle) {
    (void)env; (void)cls;
    return hyd_hyd1_peer_disconnected((uint64_t)conn_handle) != 0 ? JNI_TRUE : JNI_FALSE;
}

static void jni_hyd1_conn_shutdown(JNIEnv *env, jclass cls, jlong conn_handle) {
    (void)env; (void)cls;
    hyd_hyd1_conn_shutdown((uint64_t)conn_handle);
}

static void jni_hyd1_conn_close(JNIEnv *env, jclass cls, jlong conn_handle) {
    (void)env; (void)cls;
    hyd_hyd1_conn_close((uint64_t)conn_handle);
}

static jint jni_hyd1_write_frame(
    JNIEnv *env,
    jclass cls,
    jlong conn_handle,
    jint type,
    jint flags,
    jint stream_id,
    jbyteArray payload,
    jint offset,
    jint len) {
    (void)cls;
    if (type < 0 || type > 255 || flags < 0 || flags > 255 || stream_id < 0 || stream_id > 65535 ||
        offset < 0 || len < 0) {
        return -EINVAL;
    }
    if (len == 0) {
        return hyd_hyd1_write_frame(
            (uint64_t)conn_handle, (uint8_t)type, (uint8_t)flags, (uint16_t)stream_id, NULL, 0u);
    }
    if (!payload) {
        return -EINVAL;
    }
    jsize alen = (*env)->GetArrayLength(env, payload);
    if ((int64_t)offset > (int64_t)alen || (int64_t)len > (int64_t)alen - (int64_t)offset) {
        return -EINVAL;
    }
    jbyte *elems = (*env)->GetByteArrayElements(env, payload, NULL);
    if (!elems) {
        return -ENOMEM;
    }
    int32_t rc = hyd_hyd1_write_frame(
        (uint64_t)conn_handle,
        (uint8_t)type,
        (uint8_t)flags,
        (uint16_t)stream_id,
        (const uint8_t *)(elems + offset),
        (size_t)len);
    (*env)->ReleaseByteArrayElements(env, payload, elems, JNI_ABORT);
    return rc;
}

static jint hyd_jni_write_hyd1_media_direct(
    JNIEnv *env,
    jlong conn_handle,
    bool is_video,
    jint flags,
    jlong pts_us,
    jlong capture_us,
    jlong encode_done_us,
    jobject buf,
    jint offset,
    jint len) {
    if (!buf || flags < 0 || flags > 255 || offset < 0 || len <= 0) {
        return -EINVAL;
    }
    uint8_t *direct = (uint8_t *)(*env)->GetDirectBufferAddress(env, buf);
    if (direct) {
        jlong cap = (*env)->GetDirectBufferCapacity(env, buf);
        if (cap < 0 || (int64_t)offset > cap || (int64_t)len > cap - (int64_t)offset) {
            return -EINVAL;
        }
        return is_video
            ? hyd_hyd1_write_video_packet(
                (uint64_t)conn_handle, (uint8_t)flags,
                (uint64_t)pts_us, (uint64_t)capture_us, (uint64_t)encode_done_us,
                direct + offset, (size_t)len)
            : hyd_hyd1_write_audio_packet(
                (uint64_t)conn_handle, (uint8_t)flags,
                (uint64_t)pts_us, (uint64_t)capture_us,
                direct + offset, (size_t)len);
    }
    jclass bb_cls = (*env)->GetObjectClass(env, buf);
    if (!bb_cls) return -EINVAL;
    jmethodID has_arr = (*env)->GetMethodID(env, bb_cls, "hasArray", "()Z");
    if (!has_arr || (*env)->CallBooleanMethod(env, buf, has_arr) != JNI_TRUE) {
        (*env)->DeleteLocalRef(env, bb_cls);
        return -EINVAL;
    }
    jmethodID arr_mid = (*env)->GetMethodID(env, bb_cls, "array", "()[B");
    jmethodID off_mid = (*env)->GetMethodID(env, bb_cls, "arrayOffset", "()I");
    if (!arr_mid || !off_mid) {
        hyd_jni_clear_exc(env, "ByteBuffer.array/arrayOffset lookup");
        (*env)->DeleteLocalRef(env, bb_cls);
        return -EINVAL;
    }
    jbyteArray jarr = (jbyteArray)(*env)->CallObjectMethod(env, buf, arr_mid);
    if (hyd_jni_clear_exc(env, "ByteBuffer.array") || !jarr) {
        if (jarr) (*env)->DeleteLocalRef(env, jarr);
        (*env)->DeleteLocalRef(env, bb_cls);
        return -EINVAL;
    }
    jint arr_off = (*env)->CallIntMethod(env, buf, off_mid);
    (*env)->DeleteLocalRef(env, bb_cls);
    if (hyd_jni_clear_exc(env, "ByteBuffer.arrayOffset")) {
        (*env)->DeleteLocalRef(env, jarr);
        return -EINVAL;
    }
    jsize alen = (*env)->GetArrayLength(env, jarr);
    int64_t start = (int64_t)arr_off + (int64_t)offset;
    if (start < 0 || start > (int64_t)alen || (int64_t)len > (int64_t)alen - start) {
        (*env)->DeleteLocalRef(env, jarr);
        return -EINVAL;
    }
    jbyte *elems = (*env)->GetByteArrayElements(env, jarr, NULL);
    if (!elems) {
        (*env)->DeleteLocalRef(env, jarr);
        return -ENOMEM;
    }
    int32_t rc = is_video
        ? hyd_hyd1_write_video_packet(
            (uint64_t)conn_handle, (uint8_t)flags,
            (uint64_t)pts_us, (uint64_t)capture_us, (uint64_t)encode_done_us,
            (const uint8_t *)(elems + start), (size_t)len)
        : hyd_hyd1_write_audio_packet(
            (uint64_t)conn_handle, (uint8_t)flags,
            (uint64_t)pts_us, (uint64_t)capture_us,
            (const uint8_t *)(elems + start), (size_t)len);
    (*env)->ReleaseByteArrayElements(env, jarr, elems, JNI_ABORT);
    (*env)->DeleteLocalRef(env, jarr);
    return rc;
}

static jint jni_hyd1_write_video_packet_direct(
    JNIEnv *env,
    jclass cls,
    jlong conn_handle,
    jint flags,
    jlong pts_us,
    jlong capture_us,
    jlong encode_done_us,
    jobject buf,
    jint offset,
    jint len) {
    (void)cls;
    return hyd_jni_write_hyd1_media_direct(
        env, conn_handle, true, flags, pts_us, capture_us, encode_done_us, buf, offset, len);
}

static jint jni_hyd1_write_audio_packet_direct(
    JNIEnv *env,
    jclass cls,
    jlong conn_handle,
    jint flags,
    jlong pts_us,
    jlong capture_us,
    jobject buf,
    jint offset,
    jint len) {
    (void)cls;
    return hyd_jni_write_hyd1_media_direct(
        env, conn_handle, false, flags, pts_us, capture_us, 0, buf, offset, len);
}

static jint jni_hyd1_write_video_reset(
    JNIEnv *env,
    jclass cls,
    jlong conn_handle,
    jint width,
    jint height,
    jint flags) {
    (void)env;
    (void)cls;
    if (width < 0 || height < 0) {
        return -EINVAL;
    }
    return hyd_hyd1_write_video_reset(
        (uint64_t)conn_handle,
        (uint32_t)width,
        (uint32_t)height,
        (uint32_t)flags);
}

static jint jni_hyd1_write_error(
    JNIEnv *env,
    jclass cls,
    jlong conn_handle,
    jint stream_id,
    jint code,
    jstring msg) {
    (void)cls;
    if (stream_id < 0 || stream_id > 65535 || code < 0) {
        return -EINVAL;
    }
    uint8_t *bytes = NULL;
    size_t blen = 0;
    if (msg && hyd_jni_get_utf8_bytes(env, msg, &bytes, &blen) < 0) {
        return -ENOMEM;
    }
    int32_t rc = hyd_hyd1_write_error(
        (uint64_t)conn_handle,
        (uint16_t)stream_id,
        (uint32_t)code,
        bytes ? (const char *)bytes : "",
        blen);
    free(bytes);
    return rc;
}

static jint jni_hyd1_read_frame(
    JNIEnv *env,
    jclass cls,
    jlong conn_handle,
    jintArray out_meta4,
    jbyteArray out_buf,
    jint timeout_ms) {
    (void)cls;
    if (!out_meta4 || (*env)->GetArrayLength(env, out_meta4) < 4 || !out_buf) {
        return -EINVAL;
    }
    jsize cap = (*env)->GetArrayLength(env, out_buf);
    if (cap < 0) {
        return -EINVAL;
    }
    const uint8_t *payload = NULL;
    uint8_t type = 0u, flags = 0u;
    uint16_t stream_id = 0u;
    size_t payload_len = 0u;
    int32_t rc = hyd_hyd1_read_frame_cached(
        (uint64_t)conn_handle,
        &type,
        &flags,
        &stream_id,
        &payload,
        (size_t)cap,
        &payload_len,
        timeout_ms);
    if (rc == 0) {
        if (payload_len > 0u) {
            (*env)->SetByteArrayRegion(env, out_buf, 0, (jsize)payload_len, (const jbyte *)payload);
        }
        jint meta[4];
        meta[0] = (jint)type;
        meta[1] = (jint)flags;
        meta[2] = (jint)stream_id;
        meta[3] = (jint)payload_len;
        (*env)->SetIntArrayRegion(env, out_meta4, 0, 4, meta);
    }
    return rc;
}

static jlong jni_hyd1_mono_us(JNIEnv *env, jclass cls) {
    (void)env; (void)cls;
    return (jlong)hyd_hyd1_mono_us();
}

static jlong jni_wrap_hyd1_transport(JNIEnv *env, jclass cls, jlong conn_handle) {
    (void)env; (void)cls;
    return (jlong)hyd_srv_transport_wrap_hyd1((uint64_t)conn_handle);
}

typedef struct HydControlCtx {
    uint64_t transport_handle;
    jobject callbacks;
    HydBinderIds ids;
    HydUhidSlot slots[HYD_SRV_MAX_UHID_DEVICES];
} HydControlCtx;

static jlong jni_hyd1_create_control_ctx(JNIEnv *env, jclass cls, jlong transport_handle, jobject callbacks) {
    (void)cls;
    if (!callbacks) {
        return 0;
    }
    HydControlCtx *ctx = calloc(1, sizeof(*ctx));
    if (!ctx) {
        return 0;
    }
    if (hyd_load_binder_ids(env, callbacks, &ctx->ids) < 0) {
        free(ctx);
        return 0;
    }
    ctx->callbacks = (*env)->NewGlobalRef(env, callbacks);
    if (!ctx->callbacks) {
        free(ctx);
        return 0;
    }
    ctx->transport_handle = (uint64_t)transport_handle;
    return (jlong)(uintptr_t)ctx;
}

static jint jni_hyd1_dispatch_control(
    JNIEnv *env,
    jclass cls,
    jlong ctx_handle,
    jbyteArray data,
    jint offset,
    jint len) {
    (void)cls;
    HydControlCtx *ctx = (HydControlCtx *)(uintptr_t)ctx_handle;
    if (!ctx || !data || offset < 0 || len < 0) {
        return -EINVAL;
    }
    jsize alen = (*env)->GetArrayLength(env, data);
    if ((int64_t)offset > (int64_t)alen || (int64_t)len > (int64_t)alen - (int64_t)offset) {
        return -EINVAL;
    }
    if (len == 0) {
        return 0;
    }
    uint8_t *buf = malloc((size_t)len);
    if (!buf) {
        return -ENOMEM;
    }
    (*env)->GetByteArrayRegion(env, data, offset, len, (jbyte *)buf);
    size_t off = 0u;
    int32_t rc = 0;
    while (off < (size_t)len) {
        int64_t consumed = hyd_dispatch_one_control_msg(
            env, ctx->callbacks, &ctx->ids, ctx->slots, buf + off, (size_t)len - off);
        if (consumed <= 0) {
            rc = consumed == 0 ? -EPROTO : (int32_t)consumed;
            break;
        }
        off += (size_t)consumed;
    }
    free(buf);
    /* Non-blockingly forward any pending UHID output reports over HYD1_FRAME_DEVICE_MSG. */
    if (rc == 0 && ctx->transport_handle != 0u) {
        uint8_t uhid_out[4096];
        for (int i = 0; i < HYD_SRV_MAX_UHID_DEVICES; i++) {
            if (!ctx->slots[i].active) {
                continue;
            }
            struct pollfd pfd;
            pfd.fd = ctx->slots[i].fd;
            pfd.events = POLLIN;
            pfd.revents = 0;
            if (poll(&pfd, 1u, 0) > 0 && (pfd.revents & POLLIN) != 0) {
                size_t out_len = 0u;
                int32_t ur = hyd_srv_uhid_read_output(ctx->slots[i].fd, uhid_out, sizeof(uhid_out), &out_len);
                if (ur > 0) {
                    (void)hyd_srv_transport_send_uhid_output(
                        ctx->transport_handle, ctx->slots[i].id, uhid_out, out_len);
                }
            }
        }
    }
    return rc;
}

static void jni_hyd1_close_control_ctx(JNIEnv *env, jclass cls, jlong ctx_handle) {
    (void)cls;
    HydControlCtx *ctx = (HydControlCtx *)(uintptr_t)ctx_handle;
    if (!ctx) {
        return;
    }
    hyd_uhid_slots_close_all(ctx->slots);
    if (ctx->callbacks) {
        (*env)->DeleteGlobalRef(env, ctx->callbacks);
        ctx->callbacks = NULL;
    }
    free(ctx);
}

static jbyteArray jni_encode_png_rgba(
    JNIEnv *env,
    jclass cls,
    jbyteArray rgba,
    jint width,
    jint height,
    jboolean premultiplied) {
    (void)cls;
    if (!rgba || width <= 0 || height <= 0) {
        return NULL;
    }
    uint32_t w = (uint32_t)width;
    uint32_t h = (uint32_t)height;
    if (w > 16384u || h > 16384u) {
        return NULL;
    }
    jsize arr_len = (*env)->GetArrayLength(env, rgba);
    if (arr_len < 0) {
        return NULL;
    }
    uint64_t expected_len = (uint64_t)w * (uint64_t)h * 4u;
    if ((uint64_t)arr_len != expected_len) {
        return NULL;
    }
    uint64_t bound = hyd_srv_png_encode_bound(w, h);
    /* Reserve 4-byte RPC status prefix + 12-byte snapshot response header. */
    if (bound == 0u || bound > (uint64_t)HYD1_MAX_PAYLOAD_LEN - 16u || bound > (uint64_t)INT32_MAX) {
        return NULL;
    }
    uint8_t *out_buf = malloc((size_t)bound);
    if (!out_buf) {
        return NULL;
    }
    jbyte *elems = (*env)->GetByteArrayElements(env, rgba, NULL);
    if (!elems) {
        hyd_jni_clear_exc(env, "nativeEncodePngRgba GetByteArrayElements");
        free(out_buf);
        return NULL;
    }
    int32_t n = hyd_srv_png_encode_rgba_ex(
        (const uint8_t *)elems, w, h, premultiplied == JNI_TRUE ? 1 : 0, out_buf, (uint32_t)bound);
    (*env)->ReleaseByteArrayElements(env, rgba, elems, JNI_ABORT);
    if (n <= 0) {
        free(out_buf);
        return NULL;
    }
    jbyteArray ret = (*env)->NewByteArray(env, (jsize)n);
    if (hyd_jni_clear_exc(env, "nativeEncodePngRgba NewByteArray") || !ret) {
        if (ret) (*env)->DeleteLocalRef(env, ret);
        free(out_buf);
        return NULL;
    }
    (*env)->SetByteArrayRegion(env, ret, 0, (jsize)n, (const jbyte *)out_buf);
    free(out_buf);
    if (hyd_jni_clear_exc(env, "nativeEncodePngRgba SetByteArrayRegion")) {
        (*env)->DeleteLocalRef(env, ret);
        return NULL;
    }
    return ret;
}

/* ==========================================================================
 * JNI_OnLoad — Register all com/hydraulics/server/NativeBridge methods
 * ========================================================================== */

static const JNINativeMethod k_native_methods[] = {
    { "nativeParseAndValidate",     "([Ljava/lang/String;[J[Ljava/lang/String;)I",                   (void *)jni_parse_and_validate },
    { "nativeOpenTransport",        "(IZZZZ)J",                                                       (void *)jni_open_transport },
    { "nativeSendDeviceMeta",       "(JLjava/lang/String;)I",                                         (void *)jni_send_device_meta },
    { "nativeGetVideoFd",           "(J)I",                                                           (void *)jni_get_video_fd },
    { "nativeGetAudioFd",           "(J)I",                                                           (void *)jni_get_audio_fd },
    { "nativeGetControlFd",         "(J)I",                                                           (void *)jni_get_control_fd },
    { "nativeWriteCodecHeader",     "(II)I",                                                          (void *)jni_write_codec_header },
    { "nativeWriteSessionHeader",   "(IZII)I",                                                        (void *)jni_write_session_header },
    { "nativeWritePacketDirect",    "(ILjava/nio/ByteBuffer;IIJZZZ)I",                                (void *)jni_write_packet_direct },
    { "nativeVencOpen",             "(IIIIFIJLjava/lang/String;Ljava/lang/String;[Ljava/lang/Object;)J", (void *)jni_venc_open },
    { "nativeVencRunLoop",          "(JIIZZIIZ[I)I",                                                  (void *)jni_venc_run_loop },
    { "nativeVencDetach",           "(J)V",                                                           (void *)jni_venc_detach },
    { "nativeVencStop",             "(J)V",                                                           (void *)jni_venc_stop },
    { "nativeVencClose",            "(J)V",                                                           (void *)jni_venc_close },
    { "nativeVencRunLoopHyd1",      "(JJIIIZ[I)I",                                                    (void *)jni_venc_run_loop_hyd1 },
    { "nativeVencSetBitrate",       "(JI)I",                                                          (void *)jni_venc_set_bitrate },
    { "nativeVencRequestKeyframe",  "(J)I",                                                           (void *)jni_venc_request_keyframe },
    { "nativeVencSetPaused",        "(JZ)I",                                                          (void *)jni_venc_set_paused },
    { "nativeGlFilterOpen",         "(Ljava/lang/Object;IIII[F)J",                                    (void *)jni_gl_filter_open },
    { "nativeGlFilterGetTextureId", "(J)I",                                                           (void *)jni_gl_filter_get_texture_id },
    { "nativeGlFilterSetTexMatrix", "(J[F)I",                                                         (void *)jni_gl_filter_set_tex_matrix },
    { "nativeGlFilterDrawFrame",    "(JJ)I",                                                          (void *)jni_gl_filter_draw_frame },
    { "nativeGlFilterClose",        "(J)V",                                                           (void *)jni_gl_filter_close },
    { "nativeRunControlLoop",       "(JLjava/lang/Object;II)I",                                       (void *)jni_run_control_loop },
    { "nativeSendDeviceClipboard",  "(JLjava/lang/String;)I",                                         (void *)jni_send_device_clipboard },
    { "nativeSendAckClipboard",     "(JJ)I",                                                          (void *)jni_send_ack_clipboard },
    { "nativeStartCleanupWatchdog", "(ZIZIZIILjava/lang/String;)J",                                     (void *)jni_start_cleanup_watchdog },
    { "nativeStopCleanupWatchdog",  "(JZZ)V",                                                         (void *)jni_stop_cleanup_watchdog },
    { "nativeShutdownTransport",    "(J)V",                                                           (void *)jni_shutdown_transport },
    { "nativeCloseTransport",       "(J)V",                                                           (void *)jni_close_transport },
    { "nativeComputeAffineMatrix",       "(IIIZFIIII[F)I",                                            (void *)jni_compute_affine_matrix },
    { "nativeDaemonOpen",                "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;[B)J", (void *)jni_daemon_open },
    { "nativeDaemonAccept",              "(JI)I",                                                     (void *)jni_daemon_accept },
    { "nativeDaemonVerifyToken",         "(J[BII)Z",                                                  (void *)jni_daemon_verify_token },
    { "nativeDaemonShutdown",            "(J)V",                                                      (void *)jni_daemon_shutdown },
    { "nativeDaemonClose",               "(J)V",                                                      (void *)jni_daemon_close },
    { "nativeHyd1ConnWrap",              "(I)J",                                                      (void *)jni_hyd1_conn_wrap },
    { "nativeHyd1RetainConn",            "(J)J",                                                      (void *)jni_hyd1_retain_conn },
    { "nativeHyd1PeerDisconnected",      "(J)Z",                                                      (void *)jni_hyd1_peer_disconnected },
    { "nativeHyd1ConnShutdown",          "(J)V",                                                      (void *)jni_hyd1_conn_shutdown },
    { "nativeHyd1ConnClose",             "(J)V",                                                      (void *)jni_hyd1_conn_close },
    { "nativeHyd1WriteFrame",            "(JIII[BII)I",                                               (void *)jni_hyd1_write_frame },
    { "nativeHyd1WriteVideoPacketDirect","(JIJJJLjava/nio/ByteBuffer;II)I",                           (void *)jni_hyd1_write_video_packet_direct },
    { "nativeHyd1WriteAudioPacketDirect","(JIJJLjava/nio/ByteBuffer;II)I",                            (void *)jni_hyd1_write_audio_packet_direct },
    { "nativeHyd1WriteVideoReset",       "(JIII)I",                                                   (void *)jni_hyd1_write_video_reset },
    { "nativeHyd1WriteError",            "(JIILjava/lang/String;)I",                                  (void *)jni_hyd1_write_error },
    { "nativeHyd1ReadFrame",             "(J[I[BI)I",                                                 (void *)jni_hyd1_read_frame },
    { "nativeHyd1MonoUs",                "()J",                                                       (void *)jni_hyd1_mono_us },
    { "nativeWrapHyd1Transport",         "(J)J",                                                      (void *)jni_wrap_hyd1_transport },
    { "nativeHyd1CreateControlCtx",      "(JLjava/lang/Object;)J",                                    (void *)jni_hyd1_create_control_ctx },
    { "nativeHyd1DispatchControl",       "(J[BII)I",                                                  (void *)jni_hyd1_dispatch_control },
    { "nativeHyd1CloseControlCtx",       "(J)V",                                                      (void *)jni_hyd1_close_control_ctx },
    { "nativeEncodePngRgba",             "([BIIZ)[B",                                                 (void *)jni_encode_png_rgba },
};

__attribute__((visibility("default")))
jint JNI_OnLoad(JavaVM *vm, void *reserved) {
    (void)reserved;
    if (!vm) {
        return JNI_ERR;
    }
    JNIEnv *env = NULL;
    if ((*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6) != JNI_OK || !env) {
        return JNI_ERR;
    }
    jclass cls = (*env)->FindClass(env, "com/hydraulics/server/NativeBridge");
    if (!cls) {
        hyd_srv_log(HYD_LOG_ERROR, "FindClass com/hydraulics/server/NativeBridge failed");
        return JNI_ERR;
    }
    jint n = (jint)(sizeof(k_native_methods) / sizeof(k_native_methods[0]));
    if ((*env)->RegisterNatives(env, cls, k_native_methods, n) != JNI_OK) {
        (*env)->DeleteLocalRef(env, cls);
        hyd_srv_log(HYD_LOG_ERROR, "RegisterNatives failed");
        return JNI_ERR;
    }
    (*env)->DeleteLocalRef(env, cls);
    return JNI_VERSION_1_6;
}

__attribute__((visibility("default")))
void JNI_OnUnload(JavaVM *vm, void *reserved) {
    (void)vm;
    (void)reserved;
}

#else /* !__ANDROID__ */

typedef int hyd_jni_bridge_host_placeholder;

#endif
