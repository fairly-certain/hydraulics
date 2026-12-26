#ifndef HYD_ANDROID_GL_H
#define HYD_ANDROID_GL_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Opens an EGL 1.4 / GLES 2.0 external-OES affine texture filter targeting an
 * ANativeWindow* (obtained via ANativeWindow_fromSurface in JNI).
 * Returns 0 on failure or on non-Android host builds. */
uint64_t hyd_srv_gl_open(
    void *native_window,
    int32_t input_w,
    int32_t input_h,
    int32_t output_w,
    int32_t output_h,
    const float *user_matrix16);

/* Returns the allocated GL_TEXTURE_EXTERNAL_OES texture name (0 on invalid handle). */
uint32_t hyd_srv_gl_get_texture_id(uint64_t handle);

/* Updates the SurfaceTexture 4x4 column-major transform matrix. */
int32_t hyd_srv_gl_set_tex_matrix(uint64_t handle, const float *tex_matrix16);

/* Renders one affine-transformed frame and swaps buffers with presentation timestamp. */
int32_t hyd_srv_gl_draw_frame(uint64_t handle, int64_t timestamp_ns);

/* Releases GL objects, EGL context/surface/display, and native window reference. */
void hyd_srv_gl_close(uint64_t handle);

#ifdef __cplusplus
}
#endif

#endif
