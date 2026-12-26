#ifndef _GNU_SOURCE
#  define _GNU_SOURCE
#endif

#include "hyd_android_gl.h"
#include "hyd_android_sys.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#if defined(__ANDROID__)
#  include <EGL/egl.h>
#  include <EGL/eglext.h>
#  include <GLES2/gl2.h>
#  include <GLES2/gl2ext.h>
#  include <android/native_window.h>
#  include <dlfcn.h>

typedef EGLBoolean (*hyd_egl_pres_time_fn)(EGLDisplay, EGLSurface, EGLnsecsANDROID);

typedef struct HydGlApi {
    pthread_mutex_t mu;
    int tried;
    int ok;
    void *lib_egl;
    void *lib_gl;
    void *lib_android;

    EGLDisplay (*eglGetDisplay)(EGLNativeDisplayType);
    EGLBoolean (*eglInitialize)(EGLDisplay, EGLint *, EGLint *);
    EGLBoolean (*eglChooseConfig)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *);
    EGLContext (*eglCreateContext)(EGLDisplay, EGLConfig, EGLContext, const EGLint *);
    EGLSurface (*eglCreateWindowSurface)(EGLDisplay, EGLConfig, EGLNativeWindowType, const EGLint *);
    EGLBoolean (*eglMakeCurrent)(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
    EGLBoolean (*eglSwapBuffers)(EGLDisplay, EGLSurface);
    EGLBoolean (*eglDestroySurface)(EGLDisplay, EGLSurface);
    EGLBoolean (*eglDestroyContext)(EGLDisplay, EGLContext);
    EGLBoolean (*eglTerminate)(EGLDisplay);
    __eglMustCastToProperFunctionPointerType (*eglGetProcAddress)(const char *);
    hyd_egl_pres_time_fn eglPresentationTimeANDROID;

    GLuint (*glCreateShader)(GLenum);
    void (*glShaderSource)(GLuint, GLsizei, const GLchar *const *, const GLint *);
    void (*glCompileShader)(GLuint);
    void (*glGetShaderiv)(GLuint, GLenum, GLint *);
    void (*glDeleteShader)(GLuint);
    GLuint (*glCreateProgram)(void);
    void (*glAttachShader)(GLuint, GLuint);
    void (*glLinkProgram)(GLuint);
    void (*glGetProgramiv)(GLuint, GLenum, GLint *);
    void (*glDeleteProgram)(GLuint);
    void (*glUseProgram)(GLuint);
    GLint (*glGetAttribLocation)(GLuint, const GLchar *);
    GLint (*glGetUniformLocation)(GLuint, const GLchar *);
    void (*glEnableVertexAttribArray)(GLuint);
    void (*glVertexAttribPointer)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void *);
    void (*glGenTextures)(GLsizei, GLuint *);
    void (*glDeleteTextures)(GLsizei, const GLuint *);
    void (*glActiveTexture)(GLenum);
    void (*glBindTexture)(GLenum, GLuint);
    void (*glTexParameteri)(GLenum, GLenum, GLint);
    void (*glUniform1i)(GLint, GLint);
    void (*glUniformMatrix4fv)(GLint, GLsizei, GLboolean, const GLfloat *);
    void (*glViewport)(GLint, GLint, GLsizei, GLsizei);
    void (*glClear)(GLbitfield);
    void (*glDrawArrays)(GLenum, GLint, GLsizei);

    void (*ANativeWindow_release)(ANativeWindow *);
} HydGlApi;

static HydGlApi g_gl = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
};

static int hyd_gl_load(void) {
    pthread_mutex_lock(&g_gl.mu);
    if (g_gl.tried) {
        int ok = g_gl.ok;
        pthread_mutex_unlock(&g_gl.mu);
        return ok;
    }
    g_gl.tried = 1;
    void *le = dlopen("libEGL.so", RTLD_LAZY | RTLD_LOCAL);
    void *lg = dlopen("libGLESv2.so", RTLD_LAZY | RTLD_LOCAL);
    void *la = dlopen("libandroid.so", RTLD_LAZY | RTLD_LOCAL);
    if (!le || !lg || !la) {
        if (le) dlclose(le);
        if (lg) dlclose(lg);
        if (la) dlclose(la);
        pthread_mutex_unlock(&g_gl.mu);
        return 0;
    }
    g_gl.lib_egl = le;
    g_gl.lib_gl = lg;
    g_gl.lib_android = la;

#define HYD_LOAD_GL(lib, sym) \
    do { \
        void *p_ = dlsym((lib), #sym); \
        if (!p_) goto fail; \
        memcpy(&g_gl.sym, &p_, sizeof(p_)); \
    } while (0)

    HYD_LOAD_GL(le, eglGetDisplay);
    HYD_LOAD_GL(le, eglInitialize);
    HYD_LOAD_GL(le, eglChooseConfig);
    HYD_LOAD_GL(le, eglCreateContext);
    HYD_LOAD_GL(le, eglCreateWindowSurface);
    HYD_LOAD_GL(le, eglMakeCurrent);
    HYD_LOAD_GL(le, eglSwapBuffers);
    HYD_LOAD_GL(le, eglDestroySurface);
    HYD_LOAD_GL(le, eglDestroyContext);
    HYD_LOAD_GL(le, eglTerminate);
    HYD_LOAD_GL(le, eglGetProcAddress);

    HYD_LOAD_GL(lg, glCreateShader);
    HYD_LOAD_GL(lg, glShaderSource);
    HYD_LOAD_GL(lg, glCompileShader);
    HYD_LOAD_GL(lg, glGetShaderiv);
    HYD_LOAD_GL(lg, glDeleteShader);
    HYD_LOAD_GL(lg, glCreateProgram);
    HYD_LOAD_GL(lg, glAttachShader);
    HYD_LOAD_GL(lg, glLinkProgram);
    HYD_LOAD_GL(lg, glGetProgramiv);
    HYD_LOAD_GL(lg, glDeleteProgram);
    HYD_LOAD_GL(lg, glUseProgram);
    HYD_LOAD_GL(lg, glGetAttribLocation);
    HYD_LOAD_GL(lg, glGetUniformLocation);
    HYD_LOAD_GL(lg, glEnableVertexAttribArray);
    HYD_LOAD_GL(lg, glVertexAttribPointer);
    HYD_LOAD_GL(lg, glGenTextures);
    HYD_LOAD_GL(lg, glDeleteTextures);
    HYD_LOAD_GL(lg, glActiveTexture);
    HYD_LOAD_GL(lg, glBindTexture);
    HYD_LOAD_GL(lg, glTexParameteri);
    HYD_LOAD_GL(lg, glUniform1i);
    HYD_LOAD_GL(lg, glUniformMatrix4fv);
    HYD_LOAD_GL(lg, glViewport);
    HYD_LOAD_GL(lg, glClear);
    HYD_LOAD_GL(lg, glDrawArrays);

    HYD_LOAD_GL(la, ANativeWindow_release);
#undef HYD_LOAD_GL

    __eglMustCastToProperFunctionPointerType pt = g_gl.eglGetProcAddress("eglPresentationTimeANDROID");
    if (pt) {
        memcpy(&g_gl.eglPresentationTimeANDROID, &pt, sizeof(pt));
    }
    g_gl.ok = 1;
    pthread_mutex_unlock(&g_gl.mu);
    return 1;

fail:
    dlclose(la);
    dlclose(lg);
    dlclose(le);
    g_gl.lib_android = NULL;
    g_gl.lib_gl = NULL;
    g_gl.lib_egl = NULL;
    pthread_mutex_unlock(&g_gl.mu);
    return 0;
}

static GLuint hyd_compile_shader(GLenum type, const char *src) {
    GLuint s = g_gl.glCreateShader(type);
    if (!s) return 0;
    g_gl.glShaderSource(s, 1, &src, NULL);
    g_gl.glCompileShader(s);
    GLint ok = 0;
    g_gl.glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        g_gl.glDeleteShader(s);
        return 0;
    }
    return s;
}

static GLuint hyd_create_affine_program(void) {
    static const char *k_vs =
        "#version 100\n"
        "attribute vec4 vertex_pos;\n"
        "attribute vec4 tex_coords_in;\n"
        "varying vec2 tex_coords;\n"
        "uniform mat4 tex_matrix;\n"
        "uniform mat4 user_matrix;\n"
        "void main() {\n"
        "    gl_Position = vertex_pos;\n"
        "    tex_coords = (tex_matrix * user_matrix * tex_coords_in).xy;\n"
        "}\n";
    static const char *k_fs =
        "#version 100\n"
        "#extension GL_OES_EGL_image_external : require\n"
        "precision highp float;\n"
        "uniform samplerExternalOES tex;\n"
        "varying vec2 tex_coords;\n"
        "void main() {\n"
        "    if (tex_coords.x >= 0.0 && tex_coords.x <= 1.0\n"
        "            && tex_coords.y >= 0.0 && tex_coords.y <= 1.0) {\n"
        "        gl_FragColor = texture2D(tex, tex_coords);\n"
        "    } else {\n"
        "        gl_FragColor = vec4(0.0);\n"
        "    }\n"
        "}\n";

    GLuint vs = hyd_compile_shader(GL_VERTEX_SHADER, k_vs);
    if (!vs) return 0;
    GLuint fs = hyd_compile_shader(GL_FRAGMENT_SHADER, k_fs);
    if (!fs) {
        g_gl.glDeleteShader(vs);
        return 0;
    }
    GLuint prog = g_gl.glCreateProgram();
    if (!prog) {
        g_gl.glDeleteShader(vs);
        g_gl.glDeleteShader(fs);
        return 0;
    }
    g_gl.glAttachShader(prog, vs);
    g_gl.glAttachShader(prog, fs);
    g_gl.glLinkProgram(prog);
    g_gl.glDeleteShader(vs);
    g_gl.glDeleteShader(fs);
    GLint linked = 0;
    g_gl.glGetProgramiv(prog, GL_LINK_STATUS, &linked);
    if (!linked) {
        g_gl.glDeleteProgram(prog);
        return 0;
    }
    return prog;
}

typedef struct HydGlFilter {
    ANativeWindow *window;
    EGLDisplay display;
    EGLContext context;
    EGLSurface surface;
    GLuint program;
    GLuint texture_id;
    GLint vertex_pos_loc;
    GLint tex_coords_loc;
    GLint tex_loc;
    GLint tex_matrix_loc;
    GLint user_matrix_loc;
    int32_t output_w;
    int32_t output_h;
    float user_matrix[16];
    float tex_matrix[16];
} HydGlFilter;

static void hyd_mat4_identity(float out[16]) {
    memset(out, 0, sizeof(float) * 16u);
    out[0] = 1.0f;
    out[5] = 1.0f;
    out[10] = 1.0f;
    out[15] = 1.0f;
}

uint64_t hyd_srv_gl_open(
    void *native_window,
    int32_t input_w,
    int32_t input_h,
    int32_t output_w,
    int32_t output_h,
    const float *user_matrix16) {
    (void)input_w;
    (void)input_h;
    ANativeWindow *win = (ANativeWindow *)native_window;
    if (!win || output_w <= 0 || output_h <= 0) {
        return 0;
    }
    if (!hyd_gl_load()) {
        hyd_srv_log(HYD_LOG_ERROR, "libEGL/libGLESv2 unavailable");
        return 0;
    }

    EGLDisplay display = g_gl.eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (display == EGL_NO_DISPLAY) {
        return 0;
    }
    EGLint major = 0, minor = 0;
    if (!g_gl.eglInitialize(display, &major, &minor)) {
        return 0;
    }
    const EGLint cfg_attrs[] = {
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_NONE,
    };
    EGLConfig cfg = NULL;
    EGLint num_cfg = 0;
    if (!g_gl.eglChooseConfig(display, cfg_attrs, &cfg, 1, &num_cfg) || num_cfg <= 0) {
        g_gl.eglTerminate(display);
        return 0;
    }
    const EGLint ctx_attrs[] = {
        EGL_CONTEXT_CLIENT_VERSION, 2,
        EGL_NONE,
    };
    EGLContext ctx = g_gl.eglCreateContext(display, cfg, EGL_NO_CONTEXT, ctx_attrs);
    if (ctx == EGL_NO_CONTEXT) {
        g_gl.eglTerminate(display);
        return 0;
    }
    const EGLint surf_attrs[] = { EGL_NONE };
    EGLSurface surf = g_gl.eglCreateWindowSurface(display, cfg, (EGLNativeWindowType)win, surf_attrs);
    if (surf == EGL_NO_SURFACE) {
        g_gl.eglDestroyContext(display, ctx);
        g_gl.eglTerminate(display);
        return 0;
    }
    if (!g_gl.eglMakeCurrent(display, surf, surf, ctx)) {
        g_gl.eglDestroySurface(display, surf);
        g_gl.eglDestroyContext(display, ctx);
        g_gl.eglTerminate(display);
        return 0;
    }

    GLuint tex = 0;
    g_gl.glGenTextures(1, &tex);
    g_gl.glBindTexture(GL_TEXTURE_EXTERNAL_OES, tex);
    g_gl.glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    g_gl.glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    g_gl.glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    g_gl.glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    GLuint prog = hyd_create_affine_program();
    if (!prog) {
        goto fail_current;
    }

    GLint vertex_pos_loc = g_gl.glGetAttribLocation(prog, "vertex_pos");
    GLint tex_coords_loc = g_gl.glGetAttribLocation(prog, "tex_coords_in");
    GLint tex_loc = g_gl.glGetUniformLocation(prog, "tex");
    GLint tex_matrix_loc = g_gl.glGetUniformLocation(prog, "tex_matrix");
    GLint user_matrix_loc = g_gl.glGetUniformLocation(prog, "user_matrix");
    if (vertex_pos_loc < 0 || tex_coords_loc < 0 || tex_loc < 0 ||
        tex_matrix_loc < 0 || user_matrix_loc < 0) {
        hyd_srv_log(HYD_LOG_ERROR, "GL shader location lookup failed");
        goto fail_current;
    }

    HydGlFilter *f = calloc(1, sizeof(*f));
    if (!f) {
        goto fail_current;
    }
    f->window = win;
    f->display = display;
    f->context = ctx;
    f->surface = surf;
    f->program = prog;
    f->texture_id = tex;
    f->vertex_pos_loc = vertex_pos_loc;
    f->tex_coords_loc = tex_coords_loc;
    f->tex_loc = tex_loc;
    f->tex_matrix_loc = tex_matrix_loc;
    f->user_matrix_loc = user_matrix_loc;
    f->output_w = output_w;
    f->output_h = output_h;
    if (user_matrix16) {
        memcpy(f->user_matrix, user_matrix16, sizeof(f->user_matrix));
    } else {
        hyd_mat4_identity(f->user_matrix);
    }
    hyd_mat4_identity(f->tex_matrix);
    return (uint64_t)(uintptr_t)f;

fail_current:
    if (prog) g_gl.glDeleteProgram(prog);
    g_gl.glDeleteTextures(1, &tex);
    (void)g_gl.eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    g_gl.eglDestroySurface(display, surf);
    g_gl.eglDestroyContext(display, ctx);
    g_gl.eglTerminate(display);
    return 0;
}

uint32_t hyd_srv_gl_get_texture_id(uint64_t handle) {
    const HydGlFilter *f = (const HydGlFilter *)(uintptr_t)handle;
    return f ? f->texture_id : 0u;
}

int32_t hyd_srv_gl_set_tex_matrix(uint64_t handle, const float *tex_matrix16) {
    HydGlFilter *f = (HydGlFilter *)(uintptr_t)handle;
    if (!f || !tex_matrix16) {
        return -EINVAL;
    }
    memcpy(f->tex_matrix, tex_matrix16, sizeof(f->tex_matrix));
    return 0;
}

int32_t hyd_srv_gl_draw_frame(uint64_t handle, int64_t timestamp_ns) {
    static const GLfloat k_vertices[8] = {
        -1.0f, -1.0f,
         1.0f, -1.0f,
        -1.0f,  1.0f,
         1.0f,  1.0f,
    };
    static const GLfloat k_tex_coords[8] = {
        0.0f, 0.0f,
        1.0f, 0.0f,
        0.0f, 1.0f,
        1.0f, 1.0f,
    };
    HydGlFilter *f = (HydGlFilter *)(uintptr_t)handle;
    if (!f) {
        return -EINVAL;
    }
    if (!g_gl.eglMakeCurrent(f->display, f->surface, f->surface, f->context)) {
        return -EIO;
    }
    g_gl.glViewport(0, 0, f->output_w, f->output_h);
    g_gl.glUseProgram(f->program);
    g_gl.glEnableVertexAttribArray((GLuint)f->vertex_pos_loc);
    g_gl.glEnableVertexAttribArray((GLuint)f->tex_coords_loc);
    g_gl.glVertexAttribPointer((GLuint)f->vertex_pos_loc, 2, GL_FLOAT, GL_FALSE, 0, k_vertices);
    g_gl.glVertexAttribPointer((GLuint)f->tex_coords_loc, 2, GL_FLOAT, GL_FALSE, 0, k_tex_coords);
    g_gl.glActiveTexture(GL_TEXTURE0);
    g_gl.glBindTexture(GL_TEXTURE_EXTERNAL_OES, f->texture_id);
    g_gl.glUniform1i(f->tex_loc, 0);
    g_gl.glUniformMatrix4fv(f->tex_matrix_loc, 1, GL_FALSE, f->tex_matrix);
    g_gl.glUniformMatrix4fv(f->user_matrix_loc, 1, GL_FALSE, f->user_matrix);
    g_gl.glClear(GL_COLOR_BUFFER_BIT);
    g_gl.glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

    if (g_gl.eglPresentationTimeANDROID && timestamp_ns >= 0) {
        (void)g_gl.eglPresentationTimeANDROID(f->display, f->surface, (EGLnsecsANDROID)timestamp_ns);
    }
    if (!g_gl.eglSwapBuffers(f->display, f->surface)) {
        return -EIO;
    }
    return 0;
}

void hyd_srv_gl_close(uint64_t handle) {
    HydGlFilter *f = (HydGlFilter *)(uintptr_t)handle;
    if (!f) {
        return;
    }
    if (f->display != EGL_NO_DISPLAY) {
        (void)g_gl.eglMakeCurrent(f->display, f->surface, f->surface, f->context);
        if (f->program) g_gl.glDeleteProgram(f->program);
        if (f->texture_id) g_gl.glDeleteTextures(1, &f->texture_id);
        (void)g_gl.eglMakeCurrent(f->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (f->surface != EGL_NO_SURFACE) g_gl.eglDestroySurface(f->display, f->surface);
        if (f->context != EGL_NO_CONTEXT) g_gl.eglDestroyContext(f->display, f->context);
        g_gl.eglTerminate(f->display);
    }
    if (f->window) {
        g_gl.ANativeWindow_release(f->window);
    }
    free(f);
}

#else /* !__ANDROID__ */

uint64_t hyd_srv_gl_open(
    void *native_window,
    int32_t input_w,
    int32_t input_h,
    int32_t output_w,
    int32_t output_h,
    const float *user_matrix16) {
    (void)native_window;
    (void)input_w;
    (void)input_h;
    (void)output_w;
    (void)output_h;
    (void)user_matrix16;
    return 0;
}

uint32_t hyd_srv_gl_get_texture_id(uint64_t handle) {
    (void)handle;
    return 0u;
}

int32_t hyd_srv_gl_set_tex_matrix(uint64_t handle, const float *tex_matrix16) {
    (void)handle;
    (void)tex_matrix16;
    return -ENOSYS;
}

int32_t hyd_srv_gl_draw_frame(uint64_t handle, int64_t timestamp_ns) {
    (void)handle;
    (void)timestamp_ns;
    return -ENOSYS;
}

void hyd_srv_gl_close(uint64_t handle) {
    (void)handle;
}

#endif
