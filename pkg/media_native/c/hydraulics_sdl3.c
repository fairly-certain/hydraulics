#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#  define _DARWIN_C_SOURCE
#elif !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif

#include "hydraulics_sdl3.h"
#if defined(__linux__) || defined(__APPLE__)
#  include "hydraulics_vk_wl.h"
#endif

#include <dlfcn.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(__has_include)
#  if __has_include(<SDL3/SDL.h>)
#    define HYD_HAVE_SDL3_HEADER 1
#    include <SDL3/SDL.h>
#  else
#    define HYD_HAVE_SDL3_HEADER 0
#  endif
#else
#  define HYD_HAVE_SDL3_HEADER 0
#endif

#if !HYD_HAVE_SDL3_HEADER
/* Minimal SDL 3.2+ ABI fallback definitions when SDL3 headers are absent (e.g.
 * macOS cross/fallback builds without SDL3 dev headers staged). */
typedef uint32_t SDL_InitFlags;
typedef uint64_t SDL_WindowFlags;
typedef uint32_t SDL_WindowID;
typedef uint32_t SDL_KeyboardID;
typedef uint32_t SDL_MouseID;
typedef uint32_t SDL_MouseButtonFlags;
typedef uint32_t SDL_JoystickID;
typedef uint64_t SDL_TouchID;
typedef uint64_t SDL_FingerID;
typedef uint32_t SDL_Scancode;
typedef uint32_t SDL_Keycode;
typedef uint16_t SDL_Keymod;
typedef uint32_t SDL_PixelFormat;
typedef int SDL_TextureAccess;
typedef int SDL_ScaleMode;
typedef int SDL_MouseWheelDirection;
typedef uint32_t SDL_EventType;

typedef struct SDL_Window SDL_Window;
typedef struct SDL_Renderer SDL_Renderer;
typedef struct SDL_Texture SDL_Texture;
typedef struct SDL_Surface SDL_Surface;
typedef struct SDL_Gamepad SDL_Gamepad;

typedef struct SDL_Rect {
    int x, y;
    int w, h;
} SDL_Rect;

typedef struct SDL_FRect {
    float x, y;
    float w, h;
} SDL_FRect;

#define SDL_INIT_VIDEO   0x00000020u
#define SDL_INIT_GAMEPAD 0x00002000u

#define SDL_WINDOW_RESIZABLE          UINT64_C(0x0000000000000020)
#define SDL_WINDOW_HIGH_PIXEL_DENSITY UINT64_C(0x0000000000002000)

#define SDL_PIXELFORMAT_ARGB8888 0x16362004u
#define SDL_PIXELFORMAT_RGBA8888 0x16462004u
#define SDL_PIXELFORMAT_ABGR8888 0x16762004u
#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
#  define SDL_PIXELFORMAT_RGBA32 SDL_PIXELFORMAT_RGBA8888
#else
#  define SDL_PIXELFORMAT_RGBA32 SDL_PIXELFORMAT_ABGR8888
#endif

#define SDL_TEXTUREACCESS_STREAMING 1
#define SDL_SCALEMODE_LINEAR        1
#define SDL_MOUSEWHEEL_FLIPPED      1
#define SDL_TOUCH_MOUSEID           ((SDL_MouseID)-1)

#define SDL_KMOD_LSHIFT 0x0001u
#define SDL_KMOD_RSHIFT 0x0002u
#define SDL_KMOD_LCTRL  0x0040u
#define SDL_KMOD_RCTRL  0x0080u
#define SDL_KMOD_LALT   0x0100u
#define SDL_KMOD_RALT   0x0200u
#define SDL_KMOD_LGUI   0x0400u
#define SDL_KMOD_RGUI   0x0800u
#define SDL_KMOD_NUM    0x1000u
#define SDL_KMOD_CAPS   0x2000u
#define SDL_KMOD_MODE   0x4000u

#define SDL_BUTTON_LEFT    1
#define SDL_BUTTON_MIDDLE  2
#define SDL_BUTTON_RIGHT   3
#define SDL_BUTTON_X1      4
#define SDL_BUTTON_X2      5
#define SDL_BUTTON_MASK(X) (1u << ((X) - 1))
#define SDL_BUTTON_LMASK   SDL_BUTTON_MASK(SDL_BUTTON_LEFT)
#define SDL_BUTTON_MMASK   SDL_BUTTON_MASK(SDL_BUTTON_MIDDLE)
#define SDL_BUTTON_RMASK   SDL_BUTTON_MASK(SDL_BUTTON_RIGHT)
#define SDL_BUTTON_X1MASK  SDL_BUTTON_MASK(SDL_BUTTON_X1)
#define SDL_BUTTON_X2MASK  SDL_BUTTON_MASK(SDL_BUTTON_X2)

#define SDL_EVENT_QUIT                      0x100u
#define SDL_EVENT_WINDOW_RESIZED            0x206u
#define SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED 0x207u
#define SDL_EVENT_WINDOW_FOCUS_GAINED       0x20Eu
#define SDL_EVENT_WINDOW_FOCUS_LOST         0x20Fu
#define SDL_EVENT_WINDOW_CLOSE_REQUESTED    0x210u
#define SDL_EVENT_KEY_DOWN                  0x300u
#define SDL_EVENT_KEY_UP                    0x301u
#define SDL_EVENT_TEXT_INPUT                0x303u
#define SDL_EVENT_MOUSE_MOTION              0x400u
#define SDL_EVENT_MOUSE_BUTTON_DOWN         0x401u
#define SDL_EVENT_MOUSE_BUTTON_UP           0x402u
#define SDL_EVENT_MOUSE_WHEEL               0x403u
#define SDL_EVENT_GAMEPAD_AXIS_MOTION       0x650u
#define SDL_EVENT_GAMEPAD_BUTTON_DOWN       0x651u
#define SDL_EVENT_GAMEPAD_BUTTON_UP         0x652u
#define SDL_EVENT_GAMEPAD_ADDED             0x653u
#define SDL_EVENT_GAMEPAD_REMOVED           0x654u
#define SDL_EVENT_FINGER_DOWN               0x700u
#define SDL_EVENT_FINGER_UP                 0x701u
#define SDL_EVENT_FINGER_MOTION             0x702u
#define SDL_EVENT_CLIPBOARD_UPDATE          0x900u

typedef struct SDL_WindowEvent {
    SDL_EventType type;
    uint32_t reserved;
    uint64_t timestamp;
    SDL_WindowID windowID;
    int32_t data1;
    int32_t data2;
} SDL_WindowEvent;

typedef struct SDL_KeyboardEvent {
    SDL_EventType type;
    uint32_t reserved;
    uint64_t timestamp;
    SDL_WindowID windowID;
    SDL_KeyboardID which;
    SDL_Scancode scancode;
    SDL_Keycode key;
    SDL_Keymod mod;
    uint16_t raw;
    bool down;
    bool repeat;
} SDL_KeyboardEvent;

typedef struct SDL_TextInputEvent {
    SDL_EventType type;
    uint32_t reserved;
    uint64_t timestamp;
    SDL_WindowID windowID;
    const char *text;
} SDL_TextInputEvent;

typedef struct SDL_MouseMotionEvent {
    SDL_EventType type;
    uint32_t reserved;
    uint64_t timestamp;
    SDL_WindowID windowID;
    SDL_MouseID which;
    SDL_MouseButtonFlags state;
    float x;
    float y;
    float xrel;
    float yrel;
} SDL_MouseMotionEvent;

typedef struct SDL_MouseButtonEvent {
    SDL_EventType type;
    uint32_t reserved;
    uint64_t timestamp;
    SDL_WindowID windowID;
    SDL_MouseID which;
    uint8_t button;
    bool down;
    uint8_t clicks;
    uint8_t padding;
    float x;
    float y;
} SDL_MouseButtonEvent;

typedef struct SDL_MouseWheelEvent {
    SDL_EventType type;
    uint32_t reserved;
    uint64_t timestamp;
    SDL_WindowID windowID;
    SDL_MouseID which;
    float x;
    float y;
    SDL_MouseWheelDirection direction;
    float mouse_x;
    float mouse_y;
    int32_t integer_x;
    int32_t integer_y;
} SDL_MouseWheelEvent;

typedef struct SDL_GamepadAxisEvent {
    SDL_EventType type;
    uint32_t reserved;
    uint64_t timestamp;
    SDL_JoystickID which;
    uint8_t axis;
    uint8_t padding1;
    uint8_t padding2;
    uint8_t padding3;
    int16_t value;
    uint16_t padding4;
} SDL_GamepadAxisEvent;

typedef struct SDL_GamepadButtonEvent {
    SDL_EventType type;
    uint32_t reserved;
    uint64_t timestamp;
    SDL_JoystickID which;
    uint8_t button;
    bool down;
    uint8_t padding1;
    uint8_t padding2;
} SDL_GamepadButtonEvent;

typedef struct SDL_GamepadDeviceEvent {
    SDL_EventType type;
    uint32_t reserved;
    uint64_t timestamp;
    SDL_JoystickID which;
} SDL_GamepadDeviceEvent;

typedef struct SDL_TouchFingerEvent {
    SDL_EventType type;
    uint32_t reserved;
    uint64_t timestamp;
    SDL_TouchID touchID;
    SDL_FingerID fingerID;
    float x;
    float y;
    float dx;
    float dy;
    float pressure;
    SDL_WindowID windowID;
} SDL_TouchFingerEvent;

typedef struct SDL_ClipboardEvent {
    SDL_EventType type;
    uint32_t reserved;
    uint64_t timestamp;
    bool owner;
    int32_t num_mime_types;
    const char **mime_types;
} SDL_ClipboardEvent;

typedef union SDL_Event {
    uint32_t type;
    SDL_WindowEvent window;
    SDL_KeyboardEvent key;
    SDL_TextInputEvent text;
    SDL_MouseMotionEvent motion;
    SDL_MouseButtonEvent button;
    SDL_MouseWheelEvent wheel;
    SDL_GamepadDeviceEvent gdevice;
    SDL_GamepadButtonEvent gbutton;
    SDL_GamepadAxisEvent gaxis;
    SDL_TouchFingerEvent tfinger;
    SDL_ClipboardEvent clipboard;
    uint8_t padding[128];
} SDL_Event;

_Static_assert(sizeof(SDL_Event) == 128, "SDL_Event ABI size mismatch");
#endif

/* Host modifier bitmask matching HOST_MOD_* in pkg/core/input_state.blood. */
#define HYD_HOST_MOD_LSHIFT (1u << 0)
#define HYD_HOST_MOD_RSHIFT (1u << 1)
#define HYD_HOST_MOD_LCTRL  (1u << 2)
#define HYD_HOST_MOD_RCTRL  (1u << 3)
#define HYD_HOST_MOD_LALT   (1u << 4)
#define HYD_HOST_MOD_RALT   (1u << 5)
#define HYD_HOST_MOD_LSUPER (1u << 6)
#define HYD_HOST_MOD_RSUPER (1u << 7)
#define HYD_HOST_MOD_NUM    (1u << 8)
#define HYD_HOST_MOD_CAPS   (1u << 9)
#define HYD_HOST_MOD_MODE   (1u << 10)

/* Host mouse button bitmask matching HOST_MOUSE_BUTTON_* in pkg/core/input_state.blood. */
#define HYD_HOST_MOUSE_LEFT   (1u << 0)
#define HYD_HOST_MOUSE_RIGHT  (1u << 1)
#define HYD_HOST_MOUSE_MIDDLE (1u << 2)
#define HYD_HOST_MOUSE_X1     (1u << 3)
#define HYD_HOST_MOUSE_X2     (1u << 4)

#define HYD_SDL3_MAX_WINDOWS  64u
#define HYD_SDL3_MAX_GAMEPADS 16u
#define HYD_SDL3_MAX_DIM      16384u

/* Function pointers resolved dynamically from libSDL3 at runtime. */
typedef struct HydSdl3Api {
    void *lib;
    int loaded_version_ok;
    int loaded_full_ok;

    int (*get_version)(void);
    SDL_InitFlags (*was_init)(SDL_InitFlags flags);
    bool (*init_subsystem)(SDL_InitFlags flags);
    void (*quit_subsystem)(SDL_InitFlags flags);
    void (*quit)(void);

    SDL_Window *(*create_window)(const char *title, int w, int h, SDL_WindowFlags flags);
    void (*destroy_window)(SDL_Window *window);
    SDL_WindowID (*get_window_id)(SDL_Window *window);
    bool (*get_window_size)(SDL_Window *window, int *w, int *h);
    bool (*set_window_title)(SDL_Window *window, const char *title);
    bool (*set_window_fullscreen)(SDL_Window *window, bool fullscreen);
    bool (*set_window_icon)(SDL_Window *window, SDL_Surface *icon);
    bool (*raise_window)(SDL_Window *window);
    bool (*set_window_relative_mouse_mode)(SDL_Window *window, bool enabled);
    const char *(*get_error)(void);
    const char *(*get_current_video_driver)(void);

    SDL_Renderer *(*create_renderer)(SDL_Window *window, const char *name);
    void (*destroy_renderer)(SDL_Renderer *renderer);
    bool (*get_current_render_output_size)(SDL_Renderer *renderer, int *w, int *h);

    SDL_Texture *(*create_texture)(SDL_Renderer *renderer, SDL_PixelFormat format,
                                   SDL_TextureAccess access, int w, int h);
    void (*destroy_texture)(SDL_Texture *texture);
    bool (*set_texture_scale_mode)(SDL_Texture *texture, SDL_ScaleMode scale_mode);
    bool (*update_texture)(SDL_Texture *texture, const SDL_Rect *rect,
                           const void *pixels, int pitch);

    bool (*set_render_draw_color)(SDL_Renderer *renderer, uint8_t r, uint8_t g,
                                  uint8_t b, uint8_t a);
    bool (*render_clear)(SDL_Renderer *renderer);
    bool (*render_texture)(SDL_Renderer *renderer, SDL_Texture *texture,
                           const SDL_FRect *srcrect, const SDL_FRect *dstrect);
    bool (*render_present)(SDL_Renderer *renderer);

    bool (*start_text_input)(SDL_Window *window);
    bool (*stop_text_input)(SDL_Window *window);

    SDL_Surface *(*create_surface_from)(int width, int height, SDL_PixelFormat format,
                                        void *pixels, int pitch);
    void (*destroy_surface)(SDL_Surface *surface);

    bool (*poll_event)(SDL_Event *event);
    SDL_Keymod (*get_mod_state)(void);

    SDL_Gamepad *(*open_gamepad)(SDL_JoystickID instance_id);
    void (*close_gamepad)(SDL_Gamepad *gamepad);

    char *(*get_clipboard_text)(void);
    bool (*set_clipboard_text)(const char *text);
    void (*sdl_free)(void *mem);
} HydSdl3Api;

typedef struct HydGamepadSlot {
    SDL_JoystickID id;
    SDL_Gamepad *handle;
} HydGamepadSlot;

typedef struct HydSdl3Ctx {
    uint64_t id;
    SDL_Window *window;
    SDL_WindowID window_id;
    SDL_Renderer *renderer;
    SDL_Texture *texture;
    uint32_t tex_w;
    uint32_t tex_h;
    SDL_InitFlags init_flags;
    bool text_input_started;
    bool relative_mouse;
    uint32_t mouse_buttons;
    uint64_t frame_index;
    HydGamepadSlot gamepads[HYD_SDL3_MAX_GAMEPADS];
} HydSdl3Ctx;

static pthread_mutex_t g_sdl_mu = PTHREAD_MUTEX_INITIALIZER;
static HydSdl3Api g_sdl = {0};
static HydSdl3Ctx *g_windows[HYD_SDL3_MAX_WINDOWS] = {0};
static uint64_t g_next_handle_id = 1u;
static uint32_t g_open_windows = 0u;
static bool g_external_sdl_present = false;

static bool load_sym(void *lib, const char *name, void *out_fn_ptr) {
    void *sym = dlsym(lib, name);
    if (sym == NULL) {
        return false;
    }
    memcpy(out_fn_ptr, &sym, sizeof(sym));
    return true;
}

static void *dlopen_sdl3(void) {
#if defined(__APPLE__)
    static const char *const candidates[] = {
        "/opt/homebrew/lib/libSDL3.0.dylib",
        "/opt/homebrew/lib/libSDL3.dylib",
        "/usr/local/lib/libSDL3.0.dylib",
        "/usr/local/lib/libSDL3.dylib",
        "libSDL3.0.dylib",
        "libSDL3.dylib",
    };
#else
    static const char *const candidates[] = {
        "libSDL3.so.0",
    };
#endif
    size_t n = sizeof(candidates) / sizeof(candidates[0]);
    for (size_t i = 0; i < n; i++) {
        void *lib = dlopen(candidates[i], RTLD_NOW | RTLD_LOCAL);
        if (lib != NULL) {
            return lib;
        }
    }
    return NULL;
}

static bool ensure_sdl3_loaded_locked(bool require_full) {
    if (g_sdl.lib == NULL) {
        g_sdl.lib = dlopen_sdl3();
        if (g_sdl.lib == NULL) {
            return false;
        }
        g_sdl.loaded_version_ok = load_sym(g_sdl.lib, "SDL_GetVersion", &g_sdl.get_version) ? 1 : 0;

        bool ok = true;
        ok = load_sym(g_sdl.lib, "SDL_InitSubSystem", &g_sdl.init_subsystem) && ok;
        ok = load_sym(g_sdl.lib, "SDL_QuitSubSystem", &g_sdl.quit_subsystem) && ok;
        ok = load_sym(g_sdl.lib, "SDL_Quit", &g_sdl.quit) && ok;
        ok = load_sym(g_sdl.lib, "SDL_CreateWindow", &g_sdl.create_window) && ok;
        ok = load_sym(g_sdl.lib, "SDL_DestroyWindow", &g_sdl.destroy_window) && ok;
        ok = load_sym(g_sdl.lib, "SDL_GetWindowID", &g_sdl.get_window_id) && ok;
        ok = load_sym(g_sdl.lib, "SDL_GetWindowSize", &g_sdl.get_window_size) && ok;
        ok = load_sym(g_sdl.lib, "SDL_SetWindowTitle", &g_sdl.set_window_title) && ok;
        ok = load_sym(g_sdl.lib, "SDL_SetWindowFullscreen", &g_sdl.set_window_fullscreen) && ok;
        ok = load_sym(g_sdl.lib, "SDL_SetWindowIcon", &g_sdl.set_window_icon) && ok;
        ok = load_sym(g_sdl.lib, "SDL_SetWindowRelativeMouseMode", &g_sdl.set_window_relative_mouse_mode) && ok;
        ok = load_sym(g_sdl.lib, "SDL_CreateRenderer", &g_sdl.create_renderer) && ok;
        ok = load_sym(g_sdl.lib, "SDL_DestroyRenderer", &g_sdl.destroy_renderer) && ok;
        ok = load_sym(g_sdl.lib, "SDL_GetCurrentRenderOutputSize", &g_sdl.get_current_render_output_size) && ok;
        ok = load_sym(g_sdl.lib, "SDL_CreateTexture", &g_sdl.create_texture) && ok;
        ok = load_sym(g_sdl.lib, "SDL_DestroyTexture", &g_sdl.destroy_texture) && ok;
        ok = load_sym(g_sdl.lib, "SDL_UpdateTexture", &g_sdl.update_texture) && ok;
        ok = load_sym(g_sdl.lib, "SDL_SetRenderDrawColor", &g_sdl.set_render_draw_color) && ok;
        ok = load_sym(g_sdl.lib, "SDL_RenderClear", &g_sdl.render_clear) && ok;
        ok = load_sym(g_sdl.lib, "SDL_RenderTexture", &g_sdl.render_texture) && ok;
        ok = load_sym(g_sdl.lib, "SDL_RenderPresent", &g_sdl.render_present) && ok;
        ok = load_sym(g_sdl.lib, "SDL_StartTextInput", &g_sdl.start_text_input) && ok;
        ok = load_sym(g_sdl.lib, "SDL_StopTextInput", &g_sdl.stop_text_input) && ok;
        ok = load_sym(g_sdl.lib, "SDL_CreateSurfaceFrom", &g_sdl.create_surface_from) && ok;
        ok = load_sym(g_sdl.lib, "SDL_DestroySurface", &g_sdl.destroy_surface) && ok;
        ok = load_sym(g_sdl.lib, "SDL_PollEvent", &g_sdl.poll_event) && ok;
        ok = load_sym(g_sdl.lib, "SDL_GetModState", &g_sdl.get_mod_state) && ok;
        ok = load_sym(g_sdl.lib, "SDL_OpenGamepad", &g_sdl.open_gamepad) && ok;
        ok = load_sym(g_sdl.lib, "SDL_CloseGamepad", &g_sdl.close_gamepad) && ok;
        ok = load_sym(g_sdl.lib, "SDL_GetClipboardText", &g_sdl.get_clipboard_text) && ok;
        ok = load_sym(g_sdl.lib, "SDL_SetClipboardText", &g_sdl.set_clipboard_text) && ok;
        ok = load_sym(g_sdl.lib, "SDL_free", &g_sdl.sdl_free) && ok;

        /* Optional helpers. */
        (void)load_sym(g_sdl.lib, "SDL_WasInit", &g_sdl.was_init);
        (void)load_sym(g_sdl.lib, "SDL_SetTextureScaleMode", &g_sdl.set_texture_scale_mode);
        (void)load_sym(g_sdl.lib, "SDL_RaiseWindow", &g_sdl.raise_window);
        (void)load_sym(g_sdl.lib, "SDL_GetError", &g_sdl.get_error);
        (void)load_sym(g_sdl.lib, "SDL_GetCurrentVideoDriver", &g_sdl.get_current_video_driver);

        g_sdl.loaded_full_ok = ok ? 1 : 0;
    }

    if (require_full) {
        return g_sdl.loaded_full_ok != 0;
    }
    return g_sdl.loaded_version_ok != 0;
}

static uint64_t monotonic_us(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0u;
    }
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)(ts.tv_nsec / 1000);
}

static HydSdl3Ctx *lookup_ctx_locked(uint64_t handle) {
    if (handle == 0u) {
        return NULL;
    }
    for (uint32_t i = 0; i < HYD_SDL3_MAX_WINDOWS; i++) {
        if (g_windows[i] != NULL && g_windows[i]->id == handle) {
            return g_windows[i];
        }
    }
    return NULL;
}

static uint32_t translate_mods(SDL_Keymod mod) {
    uint32_t out = 0u;
    if ((mod & SDL_KMOD_LSHIFT) != 0u) out |= HYD_HOST_MOD_LSHIFT;
    if ((mod & SDL_KMOD_RSHIFT) != 0u) out |= HYD_HOST_MOD_RSHIFT;
    if ((mod & SDL_KMOD_LCTRL) != 0u)  out |= HYD_HOST_MOD_LCTRL;
    if ((mod & SDL_KMOD_RCTRL) != 0u)  out |= HYD_HOST_MOD_RCTRL;
    if ((mod & SDL_KMOD_LALT) != 0u)   out |= HYD_HOST_MOD_LALT;
    if ((mod & SDL_KMOD_RALT) != 0u)   out |= HYD_HOST_MOD_RALT;
    if ((mod & SDL_KMOD_LGUI) != 0u)   out |= HYD_HOST_MOD_LSUPER;
    if ((mod & SDL_KMOD_RGUI) != 0u)   out |= HYD_HOST_MOD_RSUPER;
    if ((mod & SDL_KMOD_NUM) != 0u)    out |= HYD_HOST_MOD_NUM;
    if ((mod & SDL_KMOD_CAPS) != 0u)   out |= HYD_HOST_MOD_CAPS;
    if ((mod & SDL_KMOD_MODE) != 0u)   out |= HYD_HOST_MOD_MODE;
    return out;
}

static uint32_t translate_mouse_button_bit(uint8_t button) {
    switch (button) {
        case SDL_BUTTON_LEFT:   return HYD_HOST_MOUSE_LEFT;
        case SDL_BUTTON_RIGHT:  return HYD_HOST_MOUSE_RIGHT;
        case SDL_BUTTON_MIDDLE: return HYD_HOST_MOUSE_MIDDLE;
        case SDL_BUTTON_X1:     return HYD_HOST_MOUSE_X1;
        case SDL_BUTTON_X2:     return HYD_HOST_MOUSE_X2;
        default:                return 0u;
    }
}

static uint32_t translate_mouse_state(SDL_MouseButtonFlags state) {
    uint32_t out = 0u;
    if ((state & SDL_BUTTON_LMASK) != 0u)  out |= HYD_HOST_MOUSE_LEFT;
    if ((state & SDL_BUTTON_RMASK) != 0u)  out |= HYD_HOST_MOUSE_RIGHT;
    if ((state & SDL_BUTTON_MMASK) != 0u)  out |= HYD_HOST_MOUSE_MIDDLE;
    if ((state & SDL_BUTTON_X1MASK) != 0u) out |= HYD_HOST_MOUSE_X1;
    if ((state & SDL_BUTTON_X2MASK) != 0u) out |= HYD_HOST_MOUSE_X2;
    return out;
}

static int32_t clamp_i32_double(double v) {
    if (!isfinite(v)) {
        return 0;
    }
    if (v >= (double)INT32_MAX) {
        return INT32_MAX;
    }
    if (v <= (double)INT32_MIN) {
        return INT32_MIN;
    }
    return (int32_t)llround(v);
}

/* Returns the largest byte count <= max_len that does not split a UTF-8 codepoint. */
static size_t utf8_safe_prefix_len(const char *s, size_t max_len) {
    size_t len = strlen(s);
    if (len <= max_len) {
        return len;
    }
    size_t end = max_len;
    while (end > 0u && (((unsigned char)s[end]) & 0xC0u) == 0x80u) {
        end--;
    }
    return end;
}

static bool matches_window(const HydSdl3Ctx *ctx, SDL_WindowID event_window_id) {
    return event_window_id == 0u || event_window_id == ctx->window_id;
}

static void track_gamepad_open(HydSdl3Ctx *ctx, SDL_JoystickID id) {
    for (uint32_t i = 0; i < HYD_SDL3_MAX_GAMEPADS; i++) {
        if (ctx->gamepads[i].handle != NULL && ctx->gamepads[i].id == id) {
            return;
        }
    }
    SDL_Gamepad *pad = g_sdl.open_gamepad(id);
    if (pad == NULL) {
        return;
    }
    for (uint32_t i = 0; i < HYD_SDL3_MAX_GAMEPADS; i++) {
        if (ctx->gamepads[i].handle == NULL) {
            ctx->gamepads[i].id = id;
            ctx->gamepads[i].handle = pad;
            return;
        }
    }
    g_sdl.close_gamepad(pad);
}

static void track_gamepad_close(HydSdl3Ctx *ctx, SDL_JoystickID id) {
    for (uint32_t i = 0; i < HYD_SDL3_MAX_GAMEPADS; i++) {
        if (ctx->gamepads[i].handle != NULL && ctx->gamepads[i].id == id) {
            g_sdl.close_gamepad(ctx->gamepads[i].handle);
            ctx->gamepads[i].id = 0u;
            ctx->gamepads[i].handle = NULL;
            return;
        }
    }
}

static void destroy_ctx_resources(HydSdl3Ctx *ctx, bool quit_sdl) {
    if (ctx == NULL) {
        return;
    }
    for (uint32_t i = 0; i < HYD_SDL3_MAX_GAMEPADS; i++) {
        if (ctx->gamepads[i].handle != NULL) {
            g_sdl.close_gamepad(ctx->gamepads[i].handle);
            ctx->gamepads[i].handle = NULL;
            ctx->gamepads[i].id = 0u;
        }
    }
    if (ctx->texture != NULL) {
        g_sdl.destroy_texture(ctx->texture);
        ctx->texture = NULL;
    }
    if (ctx->renderer != NULL) {
        g_sdl.destroy_renderer(ctx->renderer);
        ctx->renderer = NULL;
    }
    if (ctx->window != NULL) {
        if (ctx->text_input_started) {
            (void)g_sdl.stop_text_input(ctx->window);
            ctx->text_input_started = false;
        }
        g_sdl.destroy_window(ctx->window);
        ctx->window = NULL;
    }
    if (ctx->init_flags != 0u) {
        g_sdl.quit_subsystem(ctx->init_flags);
        ctx->init_flags = 0u;
    }
    if (quit_sdl && g_sdl.was_init != NULL && g_sdl.was_init(0u) == 0u) {
        g_sdl.quit();
    }
    free(ctx);
}

int32_t hyd_sdl3_probe_version(void) {
    pthread_mutex_lock(&g_sdl_mu);
    if (!ensure_sdl3_loaded_locked(false)) {
        pthread_mutex_unlock(&g_sdl_mu);
        return 0;
    }
    int ver = g_sdl.get_version();
    pthread_mutex_unlock(&g_sdl_mu);
    return (ver > 0) ? (int32_t)ver : 0;
}

uint64_t hyd_sdl3_open(const char *title, uint32_t width, uint32_t height,
                       uint32_t *out_present_backend) {
    if (out_present_backend != NULL) {
        *out_present_backend = HYD_PRESENT_NONE;
    }
    if (title == NULL || width == 0u || height == 0u ||
        width > HYD_SDL3_MAX_DIM || height > HYD_SDL3_MAX_DIM) {
        return 0u;
    }

    pthread_mutex_lock(&g_sdl_mu);
    if (!ensure_sdl3_loaded_locked(true)) {
        pthread_mutex_unlock(&g_sdl_mu);
        return 0u;
    }

    int32_t slot = -1;
    for (uint32_t i = 0; i < HYD_SDL3_MAX_WINDOWS; i++) {
        if (g_windows[i] == NULL) {
            slot = (int32_t)i;
            break;
        }
    }
    if (slot < 0) {
        pthread_mutex_unlock(&g_sdl_mu);
        return 0u;
    }

    if (g_open_windows == 0u) {
        g_external_sdl_present = (g_sdl.was_init != NULL && g_sdl.was_init(0u) != 0u);
    }

    HydSdl3Ctx *ctx = (HydSdl3Ctx *)calloc(1u, sizeof(HydSdl3Ctx));
    if (ctx == NULL) {
        pthread_mutex_unlock(&g_sdl_mu);
        return 0u;
    }

    if (!g_sdl.init_subsystem(SDL_INIT_VIDEO)) {
        free(ctx);
        pthread_mutex_unlock(&g_sdl_mu);
        return 0u;
    }
    ctx->init_flags |= SDL_INIT_VIDEO;

    if (g_sdl.init_subsystem(SDL_INIT_GAMEPAD)) {
        ctx->init_flags |= SDL_INIT_GAMEPAD;
    }

    SDL_WindowFlags win_flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    ctx->window = g_sdl.create_window(title, (int)width, (int)height, win_flags);
    if (ctx->window == NULL) {
        bool quit_sdl = (g_open_windows == 0u && !g_external_sdl_present);
        destroy_ctx_resources(ctx, quit_sdl);
        pthread_mutex_unlock(&g_sdl_mu);
        return 0u;
    }
    ctx->window_id = g_sdl.get_window_id(ctx->window);

    ctx->renderer = g_sdl.create_renderer(ctx->window, NULL);
    if (ctx->renderer == NULL) {
        bool quit_sdl = (g_open_windows == 0u && !g_external_sdl_present);
        destroy_ctx_resources(ctx, quit_sdl);
        pthread_mutex_unlock(&g_sdl_mu);
        return 0u;
    }

    ctx->text_input_started = g_sdl.start_text_input(ctx->window);

    uint64_t id = g_next_handle_id++;
    if (g_next_handle_id == 0u) {
        g_next_handle_id = 1u;
    }
    ctx->id = id;
    g_windows[slot] = ctx;
    g_open_windows++;

    if (out_present_backend != NULL) {
        *out_present_backend = HYD_PRESENT_SDL3;
    }

    pthread_mutex_unlock(&g_sdl_mu);
    return id;
}

int32_t hyd_sdl3_present_bgra(uint64_t handle, const uint8_t *bgra,
                              uint32_t width, uint32_t height, uint32_t stride,
                              HydFrameMetrics *out_metrics) {
    if (bgra == NULL || width == 0u || height == 0u ||
        width > HYD_SDL3_MAX_DIM || height > HYD_SDL3_MAX_DIM) {
        return -2;
    }
    uint64_t min_stride = (uint64_t)width * 4u;
    if ((uint64_t)stride < min_stride || stride > (uint32_t)INT_MAX) {
        return -2;
    }

    pthread_mutex_lock(&g_sdl_mu);
    HydSdl3Ctx *ctx = lookup_ctx_locked(handle);
    if (ctx == NULL) {
        pthread_mutex_unlock(&g_sdl_mu);
        return -1;
    }

    if (ctx->texture == NULL || ctx->tex_w != width || ctx->tex_h != height) {
        if (ctx->texture != NULL) {
            g_sdl.destroy_texture(ctx->texture);
            ctx->texture = NULL;
            ctx->tex_w = 0u;
            ctx->tex_h = 0u;
        }
        ctx->texture = g_sdl.create_texture(
            ctx->renderer,
            SDL_PIXELFORMAT_ARGB8888,
            SDL_TEXTUREACCESS_STREAMING,
            (int)width,
            (int)height);
        if (ctx->texture == NULL) {
            pthread_mutex_unlock(&g_sdl_mu);
            return -3;
        }
        if (g_sdl.set_texture_scale_mode != NULL) {
            (void)g_sdl.set_texture_scale_mode(ctx->texture, SDL_SCALEMODE_LINEAR);
        }
        ctx->tex_w = width;
        ctx->tex_h = height;
    }

    uint64_t start_us = monotonic_us();

    if (!g_sdl.update_texture(ctx->texture, NULL, bgra, (int)stride)) {
        pthread_mutex_unlock(&g_sdl_mu);
        return -4;
    }
    if (!g_sdl.set_render_draw_color(ctx->renderer, 0u, 0u, 0u, 255u) ||
        !g_sdl.render_clear(ctx->renderer)) {
        pthread_mutex_unlock(&g_sdl_mu);
        return -5;
    }

    int out_w = 0;
    int out_h = 0;
    SDL_FRect dst;
    const SDL_FRect *dst_ptr = NULL;
    if (g_sdl.get_current_render_output_size(ctx->renderer, &out_w, &out_h) &&
        out_w > 0 && out_h > 0) {
        double src_aspect = (double)width / (double)height;
        double dst_aspect = (double)out_w / (double)out_h;
        if (dst_aspect > src_aspect) {
            dst.h = (float)out_h;
            dst.w = (float)((double)out_h * src_aspect);
            dst.x = ((float)out_w - dst.w) * 0.5f;
            dst.y = 0.0f;
        } else {
            dst.w = (float)out_w;
            dst.h = (float)((double)out_w / src_aspect);
            dst.x = 0.0f;
            dst.y = ((float)out_h - dst.h) * 0.5f;
        }
        dst_ptr = &dst;
    }

    if (!g_sdl.render_texture(ctx->renderer, ctx->texture, NULL, dst_ptr) ||
        !g_sdl.render_present(ctx->renderer)) {
        pthread_mutex_unlock(&g_sdl_mu);
        return -6;
    }

    uint64_t end_us = monotonic_us();
    ctx->frame_index++;

    if (out_metrics != NULL) {
        out_metrics->width = width;
        out_metrics->height = height;
        out_metrics->dec_backend = HYD_DEC_NONE;
        out_metrics->present_backend = HYD_PRESENT_SDL3;
        out_metrics->decode_us = 0u;
        out_metrics->upload_present_us = (end_us >= start_us) ? (end_us - start_us) : 0u;
        out_metrics->frame_index = ctx->frame_index;
    }

    pthread_mutex_unlock(&g_sdl_mu);
    return 0;
}

int32_t hyd_sdl3_present_decoder_frame(uint64_t handle, uint64_t vdec_handle,
                                       HydFrameMetrics *out_metrics) {
#if defined(__linux__) || defined(__APPLE__)
    if (vdec_handle == 0u) {
        return -2;
    }
    uint8_t *bgra = NULL;
    uint32_t w = 0u;
    uint32_t h = 0u;
    uint32_t stride = 0u;
    if (hyd_vdec_get_bgra(vdec_handle, &bgra, &w, &h, &stride) < 0 ||
        bgra == NULL || w == 0u || h == 0u || stride == 0u) {
        return -2;
    }
    return hyd_sdl3_present_bgra(handle, bgra, w, h, stride, out_metrics);
#else
    (void)handle;
    (void)vdec_handle;
    (void)out_metrics;
    return -3;
#endif
}

static bool ascii_contains_ci(const char *haystack, const char *needle) {
    if (haystack == NULL || needle == NULL || needle[0] == '\0') {
        return false;
    }
    size_t nlen = strlen(needle);
    for (const char *p = haystack; *p != '\0'; p++) {
        size_t i = 0u;
        while (i < nlen && p[i] != '\0') {
            unsigned char ca = (unsigned char)p[i];
            unsigned char cb = (unsigned char)needle[i];
            if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca + ('a' - 'A'));
            if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb + ('a' - 'A'));
            if (ca != cb) break;
            i++;
        }
        if (i == nlen) {
            return true;
        }
    }
    return false;
}

int32_t hyd_sdl3_set_icon_rgba(uint64_t handle, const uint8_t *rgba,
                               uint32_t width, uint32_t height) {
    if (rgba == NULL || width == 0u || height == 0u ||
        width > HYD_SDL3_MAX_DIM || height > HYD_SDL3_MAX_DIM) {
        return -2;
    }
    uint64_t pitch64 = (uint64_t)width * 4u;
    uint64_t bytes64 = pitch64 * (uint64_t)height;
    if (pitch64 > (uint64_t)INT_MAX || bytes64 == 0u || bytes64 > (uint64_t)SIZE_MAX) {
        return -2;
    }

    pthread_mutex_lock(&g_sdl_mu);
    HydSdl3Ctx *ctx = lookup_ctx_locked(handle);
    if (ctx == NULL) {
        pthread_mutex_unlock(&g_sdl_mu);
        return -1;
    }

    size_t byte_len = (size_t)bytes64;
    uint8_t *copy = (uint8_t *)malloc(byte_len);
    if (copy == NULL) {
        pthread_mutex_unlock(&g_sdl_mu);
        return -3;
    }
    memcpy(copy, rgba, byte_len);

    SDL_Surface *surf = g_sdl.create_surface_from(
        (int)width, (int)height, SDL_PIXELFORMAT_RGBA32, copy, (int)pitch64);
    if (surf == NULL) {
        free(copy);
        pthread_mutex_unlock(&g_sdl_mu);
        return -4;
    }

    bool ok = g_sdl.set_window_icon(ctx->window, surf);
    if (!ok) {
        const char *err = (g_sdl.get_error != NULL) ? g_sdl.get_error() : NULL;
        const char *drv = (g_sdl.get_current_video_driver != NULL)
                              ? g_sdl.get_current_video_driver()
                              : NULL;
        /* Wayland compositors without xdg_toplevel_icon_v1 reject SDL_SetWindowIcon;
         * treat compositor-unsupported icons cleanly rather than failing with -5. */
        if ((drv != NULL && strcmp(drv, "wayland") == 0) ||
            ascii_contains_ci(err, "not supported") ||
            ascii_contains_ci(err, "unsupported") ||
            ascii_contains_ci(err, "not implemented")) {
            ok = true;
        }
    }
    g_sdl.destroy_surface(surf);
    free(copy);

    pthread_mutex_unlock(&g_sdl_mu);
    return ok ? 0 : -5;
}

int32_t hyd_sdl3_poll_events(uint64_t handle, HydInputEvent *out_events,
                             uint32_t max_events) {
    pthread_mutex_lock(&g_sdl_mu);
    HydSdl3Ctx *ctx = lookup_ctx_locked(handle);
    if (ctx == NULL) {
        pthread_mutex_unlock(&g_sdl_mu);
        return -1;
    }
    if (out_events == NULL || max_events == 0u) {
        pthread_mutex_unlock(&g_sdl_mu);
        return 0;
    }

    uint32_t cap = (max_events > (uint32_t)INT32_MAX) ? (uint32_t)INT32_MAX : max_events;
    uint32_t count = 0u;
    int win_w = 0;
    int win_h = 0;
    (void)g_sdl.get_window_size(ctx->window, &win_w, &win_h);
    double touch_w = (win_w > 0) ? (double)win_w : 10000.0;
    double touch_h = (win_h > 0) ? (double)win_h : 10000.0;

    SDL_Event ev;
    while (count < cap && g_sdl.poll_event(&ev)) {
        HydInputEvent out;
        memset(&out, 0, sizeof(out));
        bool emit = false;

        switch (ev.type) {
            case SDL_EVENT_QUIT:
                out.kind = HYD_EV_QUIT;
                emit = true;
                break;

            case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
                if (matches_window(ctx, ev.window.windowID)) {
                    out.kind = HYD_EV_QUIT;
                    emit = true;
                }
                break;

            case SDL_EVENT_WINDOW_RESIZED:
                if (matches_window(ctx, ev.window.windowID)) {
                    out.kind = HYD_EV_RESIZE;
                    out.x = ev.window.data1;
                    out.y = ev.window.data2;
                    if (ev.window.data1 > 0 && ev.window.data2 > 0) {
                        touch_w = (double)ev.window.data1;
                        touch_h = (double)ev.window.data2;
                    }
                    emit = true;
                }
                break;

            case SDL_EVENT_WINDOW_FOCUS_GAINED:
                if (matches_window(ctx, ev.window.windowID)) {
                    out.kind = HYD_EV_FOCUS_IN;
                    emit = true;
                }
                break;

            case SDL_EVENT_WINDOW_FOCUS_LOST:
                if (matches_window(ctx, ev.window.windowID)) {
                    out.kind = HYD_EV_FOCUS_OUT;
                    emit = true;
                }
                break;

            case SDL_EVENT_KEY_DOWN:
            case SDL_EVENT_KEY_UP:
                if (matches_window(ctx, ev.key.windowID)) {
                    out.kind = (ev.type == SDL_EVENT_KEY_DOWN) ? HYD_EV_KEY_DOWN : HYD_EV_KEY_UP;
                    out.code = (uint32_t)ev.key.scancode;
                    out.sym = (uint32_t)ev.key.key;
                    out.mods = translate_mods(ev.key.mod);
                    out.flags = ev.key.repeat ? 1u : 0u;
                    emit = true;
                }
                break;

            case SDL_EVENT_TEXT_INPUT:
                if (matches_window(ctx, ev.text.windowID) && ev.text.text != NULL) {
                    size_t copy_len = utf8_safe_prefix_len(ev.text.text, sizeof(out.text));
                    if (copy_len > 0u) {
                        out.kind = HYD_EV_TEXT;
                        out.mods = translate_mods(g_sdl.get_mod_state());
                        out.text_len = (uint32_t)copy_len;
                        memcpy(out.text, ev.text.text, copy_len);
                        emit = true;
                    }
                }
                break;

            case SDL_EVENT_MOUSE_BUTTON_DOWN:
            case SDL_EVENT_MOUSE_BUTTON_UP:
                if (matches_window(ctx, ev.button.windowID)) {
                    uint32_t bit = translate_mouse_button_bit(ev.button.button);
                    if (ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
                        ctx->mouse_buttons |= bit;
                        out.kind = HYD_EV_MOUSE_DOWN;
                    } else {
                        ctx->mouse_buttons &= ~bit;
                        out.kind = HYD_EV_MOUSE_UP;
                    }
                    out.code = (uint32_t)ev.button.button;
                    out.mods = translate_mods(g_sdl.get_mod_state());
                    out.x = clamp_i32_double((double)ev.button.x);
                    out.y = clamp_i32_double((double)ev.button.y);
                    out.buttons = ctx->mouse_buttons;
                    out.flags = ((uint32_t)ev.button.clicks & 0xFFu) << 8;
                    if (ev.button.which == SDL_TOUCH_MOUSEID) {
                        out.flags |= 4u;
                    }
                    emit = true;
                }
                break;

            case SDL_EVENT_MOUSE_MOTION:
                if (matches_window(ctx, ev.motion.windowID)) {
                    ctx->mouse_buttons = translate_mouse_state(ev.motion.state);
                    out.kind = HYD_EV_MOUSE_MOVE;
                    out.mods = translate_mods(g_sdl.get_mod_state());
                    out.x = clamp_i32_double((double)ev.motion.x);
                    out.y = clamp_i32_double((double)ev.motion.y);
                    out.dx = clamp_i32_double((double)ev.motion.xrel);
                    out.dy = clamp_i32_double((double)ev.motion.yrel);
                    out.buttons = ctx->mouse_buttons;
                    out.flags = ctx->relative_mouse ? 2u : 0u;
                    if (ev.motion.which == SDL_TOUCH_MOUSEID) {
                        out.flags |= 4u;
                    }
                    emit = true;
                }
                break;

            case SDL_EVENT_MOUSE_WHEEL:
                if (matches_window(ctx, ev.wheel.windowID)) {
                    double sign = (ev.wheel.direction == SDL_MOUSEWHEEL_FLIPPED) ? -1.0 : 1.0;
                    out.kind = HYD_EV_MOUSE_WHEEL;
                    out.mods = translate_mods(g_sdl.get_mod_state());
                    out.x = clamp_i32_double((double)ev.wheel.mouse_x);
                    out.y = clamp_i32_double((double)ev.wheel.mouse_y);
                    out.dx = clamp_i32_double((double)ev.wheel.x * sign * 120.0);
                    out.dy = clamp_i32_double((double)ev.wheel.y * sign * 120.0);
                    out.buttons = ctx->mouse_buttons;
                    emit = true;
                }
                break;

            case SDL_EVENT_FINGER_DOWN:
            case SDL_EVENT_FINGER_UP:
            case SDL_EVENT_FINGER_MOTION:
                if (matches_window(ctx, ev.tfinger.windowID)) {
                    if (ev.type == SDL_EVENT_FINGER_DOWN) {
                        out.kind = HYD_EV_TOUCH_DOWN;
                    } else if (ev.type == SDL_EVENT_FINGER_UP) {
                        out.kind = HYD_EV_TOUCH_UP;
                    } else {
                        out.kind = HYD_EV_TOUCH_MOVE;
                    }
                    out.x = clamp_i32_double((double)ev.tfinger.x * touch_w);
                    out.y = clamp_i32_double((double)ev.tfinger.y * touch_h);
                    out.dx = clamp_i32_double((double)ev.tfinger.dx * touch_w);
                    out.dy = clamp_i32_double((double)ev.tfinger.dy * touch_h);
                    out.pointer_id = (uint64_t)ev.tfinger.fingerID;
                    out.pressure = ev.tfinger.pressure;
                    emit = true;
                }
                break;

            case SDL_EVENT_GAMEPAD_ADDED:
                track_gamepad_open(ctx, ev.gdevice.which);
                out.kind = HYD_EV_GAMEPAD_ADDED;
                out.pointer_id = (uint64_t)ev.gdevice.which;
                emit = true;
                break;

            case SDL_EVENT_GAMEPAD_REMOVED:
                track_gamepad_close(ctx, ev.gdevice.which);
                out.kind = HYD_EV_GAMEPAD_REMOVED;
                out.pointer_id = (uint64_t)ev.gdevice.which;
                emit = true;
                break;

            case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
            case SDL_EVENT_GAMEPAD_BUTTON_UP:
                out.kind = HYD_EV_GAMEPAD_BUTTON;
                out.code = (uint32_t)ev.gbutton.button;
                out.pointer_id = (uint64_t)ev.gbutton.which;
                out.flags = ev.gbutton.down ? 1u : 0u;
                emit = true;
                break;

            case SDL_EVENT_GAMEPAD_AXIS_MOTION:
                out.kind = HYD_EV_GAMEPAD_AXIS;
                out.code = (uint32_t)ev.gaxis.axis;
                out.x = (int32_t)ev.gaxis.value;
                out.pointer_id = (uint64_t)ev.gaxis.which;
                emit = true;
                break;

            case SDL_EVENT_CLIPBOARD_UPDATE:
                out.kind = HYD_EV_CLIPBOARD_CHANGED;
                out.flags = ev.clipboard.owner ? 1u : 0u;
                emit = true;
                break;

            default:
                break;
        }

        if (emit) {
            out_events[count++] = out;
        }
    }

    pthread_mutex_unlock(&g_sdl_mu);
    return (int32_t)count;
}

int32_t hyd_sdl3_set_title(uint64_t handle, const char *title) {
    if (title == NULL) {
        return -2;
    }
    pthread_mutex_lock(&g_sdl_mu);
    HydSdl3Ctx *ctx = lookup_ctx_locked(handle);
    if (ctx == NULL) {
        pthread_mutex_unlock(&g_sdl_mu);
        return -1;
    }
    bool ok = g_sdl.set_window_title(ctx->window, title);
    pthread_mutex_unlock(&g_sdl_mu);
    return ok ? 0 : -3;
}

int32_t hyd_sdl3_raise_window(uint64_t handle) {
    pthread_mutex_lock(&g_sdl_mu);
    HydSdl3Ctx *ctx = lookup_ctx_locked(handle);
    if (ctx == NULL) {
        pthread_mutex_unlock(&g_sdl_mu);
        return -1;
    }
    if (g_sdl.raise_window == NULL) {
        pthread_mutex_unlock(&g_sdl_mu);
        return -3;
    }
    bool ok = g_sdl.raise_window(ctx->window);
    pthread_mutex_unlock(&g_sdl_mu);
    return ok ? 0 : -3;
}

int32_t hyd_sdl3_set_fullscreen(uint64_t handle, int32_t fullscreen) {
    pthread_mutex_lock(&g_sdl_mu);
    HydSdl3Ctx *ctx = lookup_ctx_locked(handle);
    if (ctx == NULL) {
        pthread_mutex_unlock(&g_sdl_mu);
        return -1;
    }
    bool ok = g_sdl.set_window_fullscreen(ctx->window, fullscreen != 0);
    pthread_mutex_unlock(&g_sdl_mu);
    return ok ? 0 : -3;
}

int32_t hyd_sdl3_set_relative_mouse(uint64_t handle, int32_t enabled) {
    pthread_mutex_lock(&g_sdl_mu);
    HydSdl3Ctx *ctx = lookup_ctx_locked(handle);
    if (ctx == NULL) {
        pthread_mutex_unlock(&g_sdl_mu);
        return -1;
    }
    bool want = (enabled != 0);
    bool ok = g_sdl.set_window_relative_mouse_mode(ctx->window, want);
    if (ok) {
        ctx->relative_mouse = want;
    }
    pthread_mutex_unlock(&g_sdl_mu);
    return ok ? 0 : -3;
}

int32_t hyd_sdl3_get_clipboard(uint64_t handle, uint8_t *out_buf, uint32_t cap) {
    if (out_buf == NULL || cap == 0u) {
        return -2;
    }
    pthread_mutex_lock(&g_sdl_mu);
    HydSdl3Ctx *ctx = lookup_ctx_locked(handle);
    if (ctx == NULL) {
        pthread_mutex_unlock(&g_sdl_mu);
        return -1;
    }
    char *text = g_sdl.get_clipboard_text();
    if (text == NULL) {
        pthread_mutex_unlock(&g_sdl_mu);
        return -3;
    }
    size_t max_copy = (size_t)(cap - 1u);
    if (max_copy > (size_t)INT32_MAX) {
        max_copy = (size_t)INT32_MAX;
    }
    size_t copy_len = utf8_safe_prefix_len(text, max_copy);
    if (copy_len > 0u) {
        memcpy(out_buf, text, copy_len);
    }
    out_buf[copy_len] = 0u;
    g_sdl.sdl_free(text);
    pthread_mutex_unlock(&g_sdl_mu);
    return (int32_t)copy_len;
}

int32_t hyd_sdl3_set_clipboard(uint64_t handle, const char *text) {
    if (text == NULL) {
        return -2;
    }
    pthread_mutex_lock(&g_sdl_mu);
    HydSdl3Ctx *ctx = lookup_ctx_locked(handle);
    if (ctx == NULL) {
        pthread_mutex_unlock(&g_sdl_mu);
        return -1;
    }
    bool ok = g_sdl.set_clipboard_text(text);
    pthread_mutex_unlock(&g_sdl_mu);
    return ok ? 0 : -3;
}

void hyd_sdl3_close(uint64_t handle) {
    if (handle == 0u) {
        return;
    }
    pthread_mutex_lock(&g_sdl_mu);
    HydSdl3Ctx *ctx = NULL;
    for (uint32_t i = 0; i < HYD_SDL3_MAX_WINDOWS; i++) {
        if (g_windows[i] != NULL && g_windows[i]->id == handle) {
            ctx = g_windows[i];
            g_windows[i] = NULL;
            break;
        }
    }
    if (ctx == NULL) {
        pthread_mutex_unlock(&g_sdl_mu);
        return;
    }
    if (g_open_windows > 0u) {
        g_open_windows--;
    }
    bool quit_sdl = (g_open_windows == 0u && !g_external_sdl_present);
    destroy_ctx_resources(ctx, quit_sdl);
    pthread_mutex_unlock(&g_sdl_mu);
}
