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
typedef uint32_t SDL_PropertiesID;
typedef uint32_t SDL_Colorspace;
typedef int SDL_FlipMode;

typedef struct SDL_Window SDL_Window;
typedef struct SDL_Renderer SDL_Renderer;
typedef struct SDL_Texture SDL_Texture;
typedef struct SDL_Surface SDL_Surface;
typedef struct SDL_Gamepad SDL_Gamepad;

typedef struct SDL_FPoint {
    float x, y;
} SDL_FPoint;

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

#define SDL_WINDOW_HIDDEN             UINT64_C(0x0000000000000008)
#define SDL_WINDOW_BORDERLESS         UINT64_C(0x0000000000000010)
#define SDL_WINDOW_RESIZABLE          UINT64_C(0x0000000000000020)
#define SDL_WINDOW_HIGH_PIXEL_DENSITY UINT64_C(0x0000000000002000)

#define SDL_PIXELFORMAT_ARGB8888 0x16362004u
#define SDL_PIXELFORMAT_RGBA8888 0x16462004u
#define SDL_PIXELFORMAT_ABGR8888 0x16762004u
#define SDL_PIXELFORMAT_IYUV     0x56555949u
#define SDL_PIXELFORMAT_NV12     0x3231564eu
#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
#  define SDL_PIXELFORMAT_RGBA32 SDL_PIXELFORMAT_RGBA8888
#else
#  define SDL_PIXELFORMAT_RGBA32 SDL_PIXELFORMAT_ABGR8888
#endif

#define SDL_COLORSPACE_JPEG          0x220004c6u
#define SDL_COLORSPACE_BT601_LIMITED 0x211018c6u
#define SDL_COLORSPACE_BT601_FULL    0x221018c6u
#define SDL_COLORSPACE_BT709_LIMITED 0x21100421u
#define SDL_COLORSPACE_BT709_FULL    0x22100421u

#define SDL_TEXTUREACCESS_STATIC    0
#define SDL_TEXTUREACCESS_STREAMING 1
#define SDL_SCALEMODE_LINEAR        1
#define SDL_MOUSEWHEEL_FLIPPED      1
#define SDL_TOUCH_MOUSEID           ((SDL_MouseID)-1)

#define SDL_FLIP_NONE       0
#define SDL_FLIP_HORIZONTAL 1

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
#define SDL_EVENT_WINDOW_SHOWN              0x202u
#define SDL_EVENT_WINDOW_HIDDEN             0x203u
#define SDL_EVENT_WINDOW_EXPOSED            0x204u
#define SDL_EVENT_WINDOW_RESIZED            0x206u
#define SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED 0x207u
#define SDL_EVENT_WINDOW_MINIMIZED          0x209u
#define SDL_EVENT_WINDOW_RESTORED           0x20Bu
#define SDL_EVENT_WINDOW_FOCUS_GAINED       0x20Eu
#define SDL_EVENT_WINDOW_FOCUS_LOST         0x20Fu
#define SDL_EVENT_WINDOW_CLOSE_REQUESTED    0x210u
#define SDL_EVENT_WINDOW_OCCLUDED           0x216u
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
#define SDL_EVENT_DROP_FILE                 0x1000u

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

typedef struct SDL_DropEvent {
    SDL_EventType type;
    uint32_t reserved;
    uint64_t timestamp;
    SDL_WindowID windowID;
    float x;
    float y;
    const char *source;
    const char *data;
} SDL_DropEvent;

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
    SDL_DropEvent drop;
    uint8_t padding[128];
} SDL_Event;

_Static_assert(sizeof(SDL_Event) == 128, "SDL_Event ABI size mismatch");
#endif

#ifndef SDL_PROP_TEXTURE_CREATE_COLORSPACE_NUMBER
#  define SDL_PROP_TEXTURE_CREATE_COLORSPACE_NUMBER "SDL.texture.create.colorspace"
#endif
#ifndef SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER
#  define SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER "SDL.texture.create.format"
#endif
#ifndef SDL_PROP_TEXTURE_CREATE_ACCESS_NUMBER
#  define SDL_PROP_TEXTURE_CREATE_ACCESS_NUMBER "SDL.texture.create.access"
#endif
#ifndef SDL_PROP_TEXTURE_CREATE_WIDTH_NUMBER
#  define SDL_PROP_TEXTURE_CREATE_WIDTH_NUMBER "SDL.texture.create.width"
#endif
#ifndef SDL_PROP_TEXTURE_CREATE_HEIGHT_NUMBER
#  define SDL_PROP_TEXTURE_CREATE_HEIGHT_NUMBER "SDL.texture.create.height"
#endif
#ifndef SDL_PROP_TEXTURE_CREATE_METAL_PIXELBUFFER_POINTER
#  define SDL_PROP_TEXTURE_CREATE_METAL_PIXELBUFFER_POINTER "SDL.texture.create.metal.pixelbuffer"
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
#define HYD_DROP_QUEUE_CAP    64u
#define HYD_DROP_PATH_MAX     4096u

typedef struct HydDropQueue {
    uint8_t slots[HYD_DROP_QUEUE_CAP][HYD_DROP_PATH_MAX];
    uint32_t lens[HYD_DROP_QUEUE_CAP];
    uint32_t head;
    uint32_t tail;
} HydDropQueue;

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
    bool (*set_window_size)(SDL_Window *window, int w, int h);
    bool (*show_window)(SDL_Window *window);
    bool (*set_window_title)(SDL_Window *window, const char *title);
    bool (*set_window_fullscreen)(SDL_Window *window, bool fullscreen);
    bool (*set_window_icon)(SDL_Window *window, SDL_Surface *icon);
    bool (*raise_window)(SDL_Window *window);
    bool (*set_window_relative_mouse_mode)(SDL_Window *window, bool enabled);
    const char *(*get_error)(void);
    const char *(*get_current_video_driver)(void);

    SDL_Renderer *(*create_renderer)(SDL_Window *window, const char *name);
    void (*destroy_renderer)(SDL_Renderer *renderer);
    const char *(*get_renderer_name)(SDL_Renderer *renderer);
    bool (*get_current_render_output_size)(SDL_Renderer *renderer, int *w, int *h);

    SDL_PropertiesID (*create_properties)(void);
    bool (*set_pointer_property)(SDL_PropertiesID props, const char *name, void *value);
    bool (*set_number_property)(SDL_PropertiesID props, const char *name, int64_t value);
    void (*destroy_properties)(SDL_PropertiesID props);

    SDL_Texture *(*create_texture)(SDL_Renderer *renderer, SDL_PixelFormat format,
                                   SDL_TextureAccess access, int w, int h);
    SDL_Texture *(*create_texture_with_properties)(SDL_Renderer *renderer, SDL_PropertiesID props);
    void (*destroy_texture)(SDL_Texture *texture);
    bool (*set_texture_scale_mode)(SDL_Texture *texture, SDL_ScaleMode scale_mode);
    bool (*update_texture)(SDL_Texture *texture, const SDL_Rect *rect,
                           const void *pixels, int pitch);
    bool (*update_nv_texture)(SDL_Texture *texture, const SDL_Rect *rect,
                              const uint8_t *y_plane, int y_pitch,
                              const uint8_t *uv_plane, int uv_pitch);
    bool (*update_yuv_texture)(SDL_Texture *texture, const SDL_Rect *rect,
                               const uint8_t *y_plane, int y_pitch,
                               const uint8_t *u_plane, int u_pitch,
                               const uint8_t *v_plane, int v_pitch);

    bool (*set_render_draw_color)(SDL_Renderer *renderer, uint8_t r, uint8_t g,
                                  uint8_t b, uint8_t a);
    bool (*render_clear)(SDL_Renderer *renderer);
    bool (*render_texture)(SDL_Renderer *renderer, SDL_Texture *texture,
                           const SDL_FRect *srcrect, const SDL_FRect *dstrect);
    bool (*render_texture_rotated)(SDL_Renderer *renderer, SDL_Texture *texture,
                                   const SDL_FRect *srcrect, const SDL_FRect *dstrect,
                                   double angle, const SDL_FPoint *center, SDL_FlipMode flip);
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
    SDL_PixelFormat tex_fmt;
    uint32_t tex_cs;
    uint32_t tex_w;
    uint32_t tex_h;
    uint32_t init_w;
    uint32_t init_h;
    uint32_t orientation;
    SDL_InitFlags init_flags;
    bool mapped;
    bool text_input_started;
    bool relative_mouse;
    bool minimized;
    bool occluded;
    bool is_metal_renderer;
    SDL_PropertiesID vt_props;
    uint32_t vt_props_w;
    uint32_t vt_props_h;
    uint32_t vt_props_cs;
    uint32_t mouse_buttons;
    uint64_t frame_index;
    HydGamepadSlot gamepads[HYD_SDL3_MAX_GAMEPADS];
    HydDropQueue drop_queue;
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
        ok = load_sym(g_sdl.lib, "SDL_SetWindowSize", &g_sdl.set_window_size) && ok;
        ok = load_sym(g_sdl.lib, "SDL_ShowWindow", &g_sdl.show_window) && ok;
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
        (void)load_sym(g_sdl.lib, "SDL_GetRendererName", &g_sdl.get_renderer_name);
        (void)load_sym(g_sdl.lib, "SDL_CreateProperties", &g_sdl.create_properties);
        (void)load_sym(g_sdl.lib, "SDL_SetPointerProperty", &g_sdl.set_pointer_property);
        (void)load_sym(g_sdl.lib, "SDL_SetNumberProperty", &g_sdl.set_number_property);
        (void)load_sym(g_sdl.lib, "SDL_DestroyProperties", &g_sdl.destroy_properties);
        (void)load_sym(g_sdl.lib, "SDL_CreateTextureWithProperties", &g_sdl.create_texture_with_properties);
        (void)load_sym(g_sdl.lib, "SDL_UpdateNVTexture", &g_sdl.update_nv_texture);
        (void)load_sym(g_sdl.lib, "SDL_UpdateYUVTexture", &g_sdl.update_yuv_texture);
        (void)load_sym(g_sdl.lib, "SDL_RenderTextureRotated", &g_sdl.render_texture_rotated);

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
    if (ctx->vt_props != 0u) {
        if (g_sdl.destroy_properties != NULL) {
            g_sdl.destroy_properties(ctx->vt_props);
        }
        ctx->vt_props = 0u;
        ctx->vt_props_w = 0u;
        ctx->vt_props_h = 0u;
        ctx->vt_props_cs = 0u;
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

int32_t hyd_sdl3_is_loaded(void) {
    pthread_mutex_lock(&g_sdl_mu);
    int32_t loaded = (g_sdl.lib != NULL) ? 1 : 0;
    pthread_mutex_unlock(&g_sdl_mu);
    return loaded;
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

static uint64_t open_ctx_locked(const char *title, uint32_t width, uint32_t height,
                                SDL_WindowFlags extra_flags, bool map_now,
                                uint32_t *out_present_backend) {
    if (!ensure_sdl3_loaded_locked(true)) {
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
        return 0u;
    }

    if (g_open_windows == 0u) {
        g_external_sdl_present = (g_sdl.was_init != NULL && g_sdl.was_init(0u) != 0u);
    }

    HydSdl3Ctx *ctx = (HydSdl3Ctx *)calloc(1u, sizeof(HydSdl3Ctx));
    if (ctx == NULL) {
        return 0u;
    }

    if (!g_sdl.init_subsystem(SDL_INIT_VIDEO)) {
        free(ctx);
        return 0u;
    }
    ctx->init_flags |= SDL_INIT_VIDEO;

    if (g_sdl.init_subsystem(SDL_INIT_GAMEPAD)) {
        ctx->init_flags |= SDL_INIT_GAMEPAD;
    }

    SDL_WindowFlags win_flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY | extra_flags;
    ctx->window = g_sdl.create_window(title, (int)width, (int)height, win_flags);
    if (ctx->window == NULL) {
        bool quit_sdl = (g_open_windows == 0u && !g_external_sdl_present);
        destroy_ctx_resources(ctx, quit_sdl);
        return 0u;
    }
    ctx->window_id = g_sdl.get_window_id(ctx->window);

    ctx->renderer = g_sdl.create_renderer(ctx->window, NULL);
    if (ctx->renderer == NULL) {
        bool quit_sdl = (g_open_windows == 0u && !g_external_sdl_present);
        destroy_ctx_resources(ctx, quit_sdl);
        return 0u;
    }
    const char *rname = (g_sdl.get_renderer_name != NULL)
                            ? g_sdl.get_renderer_name(ctx->renderer)
                            : NULL;
    ctx->is_metal_renderer = (rname != NULL && strcmp(rname, "metal") == 0);

    if (map_now) {
        ctx->text_input_started = g_sdl.start_text_input(ctx->window);
        ctx->mapped = true;
    } else {
        ctx->mapped = false;
    }

    uint64_t id = g_next_handle_id++;
    if (g_next_handle_id == 0u) {
        g_next_handle_id = 1u;
    }
    ctx->id = id;
    ctx->init_w = width;
    ctx->init_h = height;
    g_windows[slot] = ctx;
    g_open_windows++;

    if (out_present_backend != NULL) {
        *out_present_backend = HYD_PRESENT_SDL3;
    }
    return id;
}

uint64_t hyd_sdl3_open_ex(const char *title, uint32_t width, uint32_t height,
                          uint32_t borderless, uint32_t *out_present_backend) {
    if (out_present_backend != NULL) {
        *out_present_backend = HYD_PRESENT_NONE;
    }
    if (title == NULL || width == 0u || height == 0u ||
        width > HYD_SDL3_MAX_DIM || height > HYD_SDL3_MAX_DIM) {
        return 0u;
    }

    SDL_WindowFlags extra_flags = (borderless != 0u) ? SDL_WINDOW_BORDERLESS : 0u;
    pthread_mutex_lock(&g_sdl_mu);
    uint64_t id = open_ctx_locked(title, width, height, extra_flags, true, out_present_backend);
    pthread_mutex_unlock(&g_sdl_mu);
    return id;
}

uint64_t hyd_sdl3_open(const char *title, uint32_t width, uint32_t height,
                       uint32_t *out_present_backend) {
    return hyd_sdl3_open_ex(title, width, height, 0u, out_present_backend);
}

uint64_t hyd_sdl3_prepare_sized(uint32_t width, uint32_t height,
                                uint32_t borderless,
                                uint32_t *out_present_backend) {
    if (out_present_backend != NULL) {
        *out_present_backend = HYD_PRESENT_NONE;
    }
    uint32_t w = (width > 0u && width <= HYD_SDL3_MAX_DIM) ? width : 480u;
    uint32_t h = (height > 0u && height <= HYD_SDL3_MAX_DIM) ? height : 854u;
    SDL_WindowFlags extra_flags = SDL_WINDOW_HIDDEN;
    if (borderless != 0u) {
        extra_flags |= SDL_WINDOW_BORDERLESS;
    }

    pthread_mutex_lock(&g_sdl_mu);
    uint64_t id = open_ctx_locked("hydraulics", w, h, extra_flags, false, out_present_backend);
    pthread_mutex_unlock(&g_sdl_mu);
    return id;
}

uint64_t hyd_sdl3_prepare(uint32_t borderless, uint32_t *out_present_backend) {
    return hyd_sdl3_prepare_sized(480u, 854u, borderless, out_present_backend);
}

int32_t hyd_sdl3_map(uint64_t handle, const char *title, uint32_t width, uint32_t height) {
    if (title == NULL || width == 0u || height == 0u ||
        width > HYD_SDL3_MAX_DIM || height > HYD_SDL3_MAX_DIM) {
        return -2;
    }

    pthread_mutex_lock(&g_sdl_mu);
    HydSdl3Ctx *ctx = lookup_ctx_locked(handle);
    if (ctx == NULL || ctx->window == NULL) {
        pthread_mutex_unlock(&g_sdl_mu);
        return -1;
    }
    if (ctx->mapped) {
        pthread_mutex_unlock(&g_sdl_mu);
        return -2;
    }
    bool need_resize = (ctx->init_w != width || ctx->init_h != height);
    if (!g_sdl.set_window_title(ctx->window, title) ||
        (need_resize && !g_sdl.set_window_size(ctx->window, (int)width, (int)height)) ||
        !g_sdl.show_window(ctx->window)) {
        pthread_mutex_unlock(&g_sdl_mu);
        return -3;
    }
    ctx->init_w = width;
    ctx->init_h = height;
    if (g_sdl.raise_window != NULL) {
        (void)g_sdl.raise_window(ctx->window);
    }
    ctx->text_input_started = g_sdl.start_text_input(ctx->window);
    ctx->mapped = true;
    pthread_mutex_unlock(&g_sdl_mu);
    return 0;
}

#if defined(__APPLE__)
typedef void *HydCVPixelBufferRef;
typedef uint32_t HydOSType;
typedef int32_t HydCVReturn;
typedef uint64_t HydCVOptionFlags;

#define HYD_CV_FMT_420V 0x34323076u /* kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange */
#define HYD_CV_FMT_420F 0x34323066u /* kCVPixelFormatType_420YpCbCr8BiPlanarFullRange */
#define HYD_CV_LOCK_READ_ONLY UINT64_C(1)

typedef struct HydCoreVideoApi {
    int tried;
    int ok;
    void *lib;
    HydCVPixelBufferRef (*retain)(HydCVPixelBufferRef pb);
    void (*release)(HydCVPixelBufferRef pb);
    HydCVReturn (*lock_base)(HydCVPixelBufferRef pb, HydCVOptionFlags flags);
    HydCVReturn (*unlock_base)(HydCVPixelBufferRef pb, HydCVOptionFlags flags);
    HydOSType (*get_pix_fmt)(HydCVPixelBufferRef pb);
    size_t (*get_plane_count)(HydCVPixelBufferRef pb);
    void *(*get_plane_base)(HydCVPixelBufferRef pb, size_t plane_index);
    size_t (*get_plane_bpr)(HydCVPixelBufferRef pb, size_t plane_index);
} HydCoreVideoApi;

static HydCoreVideoApi g_cv = {0};

static bool ensure_corevideo_loaded_locked(void) {
    if (g_cv.tried) {
        return g_cv.ok != 0;
    }
    g_cv.tried = 1;
    g_cv.lib = dlopen("/System/Library/Frameworks/CoreVideo.framework/CoreVideo",
                      RTLD_LAZY | RTLD_LOCAL);
    if (g_cv.lib == NULL) {
        return false;
    }
    bool ok = true;
    ok = load_sym(g_cv.lib, "CVPixelBufferRetain", &g_cv.retain) && ok;
    ok = load_sym(g_cv.lib, "CVPixelBufferRelease", &g_cv.release) && ok;
    ok = load_sym(g_cv.lib, "CVPixelBufferLockBaseAddress", &g_cv.lock_base) && ok;
    ok = load_sym(g_cv.lib, "CVPixelBufferUnlockBaseAddress", &g_cv.unlock_base) && ok;
    ok = load_sym(g_cv.lib, "CVPixelBufferGetPixelFormatType", &g_cv.get_pix_fmt) && ok;
    ok = load_sym(g_cv.lib, "CVPixelBufferGetPlaneCount", &g_cv.get_plane_count) && ok;
    ok = load_sym(g_cv.lib, "CVPixelBufferGetBaseAddressOfPlane", &g_cv.get_plane_base) && ok;
    ok = load_sym(g_cv.lib, "CVPixelBufferGetBytesPerRowOfPlane", &g_cv.get_plane_bpr) && ok;
    if (!ok) {
        dlclose(g_cv.lib);
        g_cv.lib = NULL;
        return false;
    }
    g_cv.ok = 1;
    return true;
}
#endif

static size_t utf8_safe_buf_len(const uint8_t *buf, size_t len) {
    if (len == 0u) {
        return 0u;
    }
    if ((buf[len - 1u] & 0x80u) == 0u) {
        return len;
    }
    size_t i = len;
    while (i > 0u && (buf[i - 1u] & 0xC0u) == 0x80u) {
        i--;
    }
    if (i == 0u) {
        return 0u;
    }
    uint8_t lead = buf[i - 1u];
    size_t need = 0u;
    if ((lead & 0xE0u) == 0xC0u) need = 2u;
    else if ((lead & 0xF0u) == 0xE0u) need = 3u;
    else if ((lead & 0xF8u) == 0xF0u) need = 4u;
    else return i - 1u;
    return ((len - (i - 1u)) < need) ? (i - 1u) : len;
}

static bool drop_queue_push(HydDropQueue *q, const uint8_t *data, size_t len) {
    if (len == 0u) {
        return false;
    }
    size_t n = len;
    if (n > HYD_DROP_PATH_MAX - 1u) {
        n = HYD_DROP_PATH_MAX - 1u;
    }
    n = utf8_safe_buf_len(data, n);
    if (n == 0u) {
        return false;
    }
    uint32_t next = (q->head + 1u) % HYD_DROP_QUEUE_CAP;
    if (next == q->tail) {
        /* Queue full: reject excess item rather than silently clobbering unread entries. */
        return false;
    }
    memcpy(q->slots[q->head], data, n);
    q->slots[q->head][n] = 0u;
    q->lens[q->head] = (uint32_t)n;
    q->head = next;
    return true;
}

static int32_t drop_queue_pop(HydDropQueue *q, uint8_t *out_buf, uint32_t cap) {
    if (q->tail == q->head) {
        out_buf[0] = 0u;
        return 0;
    }
    uint32_t src_len = q->lens[q->tail];
    size_t max_copy = (size_t)(cap - 1u);
    if (max_copy > (size_t)INT32_MAX) {
        max_copy = (size_t)INT32_MAX;
    }
    size_t n = (src_len <= max_copy) ? (size_t)src_len : max_copy;
    n = utf8_safe_buf_len(q->slots[q->tail], n);
    if (n > 0u) {
        memcpy(out_buf, q->slots[q->tail], n);
    }
    out_buf[n] = 0u;
    q->lens[q->tail] = 0u;
    q->tail = (q->tail + 1u) % HYD_DROP_QUEUE_CAP;
    return (int32_t)n;
}

static SDL_Colorspace yuv_to_sdl_colorspace(int32_t full_range, int32_t bt709) {
    if (bt709) {
        return full_range ? SDL_COLORSPACE_BT709_FULL : SDL_COLORSPACE_BT709_LIMITED;
    }
    return full_range ? SDL_COLORSPACE_BT601_FULL : SDL_COLORSPACE_BT601_LIMITED;
}

static bool has_texture_props_api(void) {
    return g_sdl.create_properties != NULL &&
           g_sdl.set_number_property != NULL &&
           g_sdl.set_pointer_property != NULL &&
           g_sdl.destroy_properties != NULL &&
           g_sdl.create_texture_with_properties != NULL;
}

static bool ensure_streaming_texture_locked(HydSdl3Ctx *ctx, SDL_PixelFormat fmt,
                                            SDL_Colorspace cs, uint32_t width,
                                            uint32_t height) {
    if (ctx->texture != NULL && ctx->tex_w == width && ctx->tex_h == height &&
        ctx->tex_fmt == fmt && ctx->tex_cs == cs) {
        return true;
    }
    if (ctx->texture != NULL) {
        g_sdl.destroy_texture(ctx->texture);
        ctx->texture = NULL;
        ctx->tex_w = 0u;
        ctx->tex_h = 0u;
        ctx->tex_fmt = 0u;
        ctx->tex_cs = 0u;
    }
    SDL_Texture *tex = NULL;
    if (cs != 0u && has_texture_props_api()) {
        SDL_PropertiesID props = g_sdl.create_properties();
        if (props != 0u) {
            bool ok = true;
            ok = g_sdl.set_number_property(props, SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER, (int64_t)fmt) && ok;
            ok = g_sdl.set_number_property(props, SDL_PROP_TEXTURE_CREATE_ACCESS_NUMBER, (int64_t)SDL_TEXTUREACCESS_STREAMING) && ok;
            ok = g_sdl.set_number_property(props, SDL_PROP_TEXTURE_CREATE_WIDTH_NUMBER, (int64_t)width) && ok;
            ok = g_sdl.set_number_property(props, SDL_PROP_TEXTURE_CREATE_HEIGHT_NUMBER, (int64_t)height) && ok;
            ok = g_sdl.set_number_property(props, SDL_PROP_TEXTURE_CREATE_COLORSPACE_NUMBER, (int64_t)cs) && ok;
            if (ok) {
                tex = g_sdl.create_texture_with_properties(ctx->renderer, props);
            }
            g_sdl.destroy_properties(props);
        }
    }
    if (tex == NULL) {
        tex = g_sdl.create_texture(
            ctx->renderer, fmt, SDL_TEXTUREACCESS_STREAMING, (int)width, (int)height);
    }
    if (tex == NULL) {
        return false;
    }
    if (g_sdl.set_texture_scale_mode != NULL) {
        (void)g_sdl.set_texture_scale_mode(tex, SDL_SCALEMODE_LINEAR);
    }
    ctx->texture = tex;
    ctx->tex_fmt = fmt;
    ctx->tex_cs = cs;
    ctx->tex_w = width;
    ctx->tex_h = height;
    return true;
}

static int32_t render_and_present_locked(HydSdl3Ctx *ctx, SDL_Texture *tex,
                                         uint32_t width, uint32_t height,
                                         uint64_t start_us, uint32_t dec_backend,
                                         uint64_t frame_index,
                                         HydFrameMetrics *out_metrics) {
    uint32_t orient = ctx->orientation;
    bool is_swap = (orient & 1u) != 0u;
    uint32_t disp_w = is_swap ? height : width;
    uint32_t disp_h = is_swap ? width : height;

    int out_w = 0;
    int out_h = 0;
    uint32_t rw = 0u;
    uint32_t rh = 0u;
    int32_t fx = 0;
    int32_t fy = 0;
    SDL_FRect geometry;
    SDL_FRect rot_rect;
    SDL_FRect *dst_ptr = NULL;
    if (g_sdl.get_current_render_output_size(ctx->renderer, &out_w, &out_h) &&
        out_w > 0 && out_h > 0 && disp_w > 0u && disp_h > 0u) {
        uint64_t lhs = (uint64_t)(uint32_t)out_w * (uint64_t)disp_h;
        uint64_t rhs = (uint64_t)(uint32_t)out_h * (uint64_t)disp_w;
        if (lhs > rhs) {
            uint64_t w64 = rhs / (uint64_t)disp_h;
            rw = (w64 >= 1u) ? (uint32_t)w64 : 1u;
            rh = (uint32_t)out_h;
        } else {
            rw = (uint32_t)out_w;
            uint64_t h64 = lhs / (uint64_t)disp_w;
            rh = (h64 >= 1u) ? (uint32_t)h64 : 1u;
        }
        fx = (int32_t)(((int64_t)out_w - (int64_t)rw) / 2);
        fy = (int32_t)(((int64_t)out_h - (int64_t)rh) / 2);
        geometry.x = (float)fx;
        geometry.y = (float)fy;
        geometry.w = (float)rw;
        geometry.h = (float)rh;
        dst_ptr = &geometry;
    }

    bool fills_output = (orient == 0u) &&
                        (dst_ptr == NULL ||
                         (fx == 0 && fy == 0 &&
                          rw == (uint32_t)out_w && rh == (uint32_t)out_h));
    if (!fills_output) {
        if (!g_sdl.set_render_draw_color(ctx->renderer, 0u, 0u, 0u, 255u) ||
            !g_sdl.render_clear(ctx->renderer)) {
            return -5;
        }
    }

    bool ok = false;
    if (orient == 0u) {
        ok = g_sdl.render_texture(ctx->renderer, tex, NULL, dst_ptr);
    } else if (g_sdl.render_texture_rotated != NULL) {
        double angle = 90.0 * (double)(orient & 3u);
        SDL_FRect *dstrect = dst_ptr;
        if (dst_ptr != NULL && is_swap) {
            rot_rect.x = geometry.x + (geometry.w - geometry.h) * 0.5f;
            rot_rect.y = geometry.y + (geometry.h - geometry.w) * 0.5f;
            rot_rect.w = geometry.h;
            rot_rect.h = geometry.w;
            dstrect = &rot_rect;
        }
        SDL_FlipMode flip = ((orient & 4u) != 0u) ? SDL_FLIP_HORIZONTAL : SDL_FLIP_NONE;
        ok = g_sdl.render_texture_rotated(ctx->renderer, tex, NULL, dstrect, angle, NULL, flip);
    } else {
        ok = g_sdl.render_texture(ctx->renderer, tex, NULL, dst_ptr);
    }

    if (!ok || !g_sdl.render_present(ctx->renderer)) {
        return -6;
    }

    uint64_t end_us = monotonic_us();
    ctx->frame_index++;

    if (out_metrics != NULL) {
        out_metrics->width = width;
        out_metrics->height = height;
        out_metrics->dec_backend = dec_backend;
        out_metrics->present_backend = HYD_PRESENT_SDL3;
        out_metrics->decode_us = 0u;
        out_metrics->upload_present_us = (end_us >= start_us) ? (end_us - start_us) : 0u;
        out_metrics->frame_index = (frame_index != 0u) ? frame_index : ctx->frame_index;
    }
    return 0;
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

    if (!ensure_streaming_texture_locked(ctx, SDL_PIXELFORMAT_ARGB8888, 0u, width, height)) {
        pthread_mutex_unlock(&g_sdl_mu);
        return -3;
    }

    uint64_t start_us = monotonic_us();
    if (!g_sdl.update_texture(ctx->texture, NULL, bgra, (int)stride)) {
        pthread_mutex_unlock(&g_sdl_mu);
        return -4;
    }

    int32_t rc = render_and_present_locked(
        ctx, ctx->texture, width, height, start_us, HYD_DEC_NONE, 0u, out_metrics);
    pthread_mutex_unlock(&g_sdl_mu);
    return rc;
}

int32_t hyd_sdl3_present_decoder_frame(uint64_t handle, uint64_t vdec_handle,
                                       HydFrameMetrics *out_metrics) {
#if defined(__linux__) || defined(__APPLE__)
    if (vdec_handle == 0u) {
        return -2;
    }
    HydRawFrame raw;
    memset(&raw, 0, sizeof(raw));
    if (hyd_vdec_get_raw_frame(vdec_handle, &raw) < 0) {
        return -2;
    }

    bool even_dims = (raw.width > 0u && raw.height > 0u &&
                      raw.width <= HYD_SDL3_MAX_DIM && raw.height <= HYD_SDL3_MAX_DIM &&
                      (raw.width & 1u) == 0u && (raw.height & 1u) == 0u);

#if defined(__APPLE__)
    if (raw.kind == 3u && raw.cv_pixel_buffer != NULL && even_dims) {
        pthread_mutex_lock(&g_sdl_mu);
        HydSdl3Ctx *ctx = lookup_ctx_locked(handle);
        if (ctx == NULL) {
            pthread_mutex_unlock(&g_sdl_mu);
            return -1;
        }
        bool have_cv = ensure_corevideo_loaded_locked();
        if (have_cv) {
            HydCVPixelBufferRef pb = g_cv.retain((HydCVPixelBufferRef)raw.cv_pixel_buffer);
            HydOSType pb_fmt = g_cv.get_pix_fmt(pb);
            if (pb_fmt == HYD_CV_FMT_420V || pb_fmt == HYD_CV_FMT_420F) {
                /* Only 8-bit NV12 ('420v'/'420f') matches SDL_PIXELFORMAT_NV12;
                 * 10-bit or other formats fall through to hyd_vdec_get_bgra below. */
                int32_t full_range = (pb_fmt == HYD_CV_FMT_420F) ? 1 : 0;
                SDL_Colorspace cs = yuv_to_sdl_colorspace(full_range, raw.bt709);
                uint64_t start_us = monotonic_us();

                /* Zero-copy Metal IOSurface wrap: reuse persistent vt_props across steady-state
                 * frames and destroy vt_tex right after SDL_RenderPresent while pb is retained
                 * so VideoToolbox's buffer pool never starves or races. */
                if (ctx->is_metal_renderer && has_texture_props_api()) {
                    SDL_Texture *vt_tex = NULL;
                    if (ctx->vt_props == 0u) {
                        ctx->vt_props = g_sdl.create_properties();
                        ctx->vt_props_w = 0u;
                        ctx->vt_props_h = 0u;
                        ctx->vt_props_cs = 0u;
                    }
                    if (ctx->vt_props != 0u) {
                        bool ok = true;
                        if (ctx->vt_props_w != raw.width || ctx->vt_props_h != raw.height ||
                            ctx->vt_props_cs != (uint32_t)cs) {
                            ok = g_sdl.set_number_property(ctx->vt_props, SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER, (int64_t)SDL_PIXELFORMAT_NV12) && ok;
                            ok = g_sdl.set_number_property(ctx->vt_props, SDL_PROP_TEXTURE_CREATE_ACCESS_NUMBER, (int64_t)SDL_TEXTUREACCESS_STATIC) && ok;
                            ok = g_sdl.set_number_property(ctx->vt_props, SDL_PROP_TEXTURE_CREATE_WIDTH_NUMBER, (int64_t)raw.width) && ok;
                            ok = g_sdl.set_number_property(ctx->vt_props, SDL_PROP_TEXTURE_CREATE_HEIGHT_NUMBER, (int64_t)raw.height) && ok;
                            ok = g_sdl.set_number_property(ctx->vt_props, SDL_PROP_TEXTURE_CREATE_COLORSPACE_NUMBER, (int64_t)cs) && ok;
                            if (ok) {
                                ctx->vt_props_w = raw.width;
                                ctx->vt_props_h = raw.height;
                                ctx->vt_props_cs = (uint32_t)cs;
                            } else {
                                ctx->vt_props_w = 0u;
                                ctx->vt_props_h = 0u;
                                ctx->vt_props_cs = 0u;
                            }
                        }
                        if (ok) {
                            ok = g_sdl.set_pointer_property(ctx->vt_props, SDL_PROP_TEXTURE_CREATE_METAL_PIXELBUFFER_POINTER, pb);
                        }
                        if (ok) {
                            vt_tex = g_sdl.create_texture_with_properties(ctx->renderer, ctx->vt_props);
                        }
                    }
                    if (vt_tex != NULL) {
                        if (g_sdl.set_texture_scale_mode != NULL) {
                            (void)g_sdl.set_texture_scale_mode(vt_tex, SDL_SCALEMODE_LINEAR);
                        }
                        int32_t rc = render_and_present_locked(
                            ctx, vt_tex, raw.width, raw.height, start_us,
                            raw.dec_backend, raw.frame_index, out_metrics);
                        g_sdl.destroy_texture(vt_tex);
                        g_cv.release(pb);
                        pthread_mutex_unlock(&g_sdl_mu);
                        return rc;
                    }
                }

                /* Fallback: lock CVPixelBuffer read-only and feed persistent NV12 texture. */
                if (g_sdl.update_nv_texture != NULL &&
                    g_cv.lock_base(pb, HYD_CV_LOCK_READ_ONLY) == 0) {
                    bool presented = false;
                    int32_t rc = -4;
                    if (g_cv.get_plane_count(pb) >= 2u) {
                        const uint8_t *y_ptr = (const uint8_t *)g_cv.get_plane_base(pb, 0u);
                        const uint8_t *uv_ptr = (const uint8_t *)g_cv.get_plane_base(pb, 1u);
                        size_t y_bpr = g_cv.get_plane_bpr(pb, 0u);
                        size_t uv_bpr = g_cv.get_plane_bpr(pb, 1u);
                        if (y_ptr != NULL && uv_ptr != NULL &&
                            y_bpr > 0u && y_bpr <= (size_t)INT_MAX &&
                            uv_bpr > 0u && uv_bpr <= (size_t)INT_MAX &&
                            ensure_streaming_texture_locked(ctx, SDL_PIXELFORMAT_NV12, cs, raw.width, raw.height) &&
                            g_sdl.update_nv_texture(ctx->texture, NULL, y_ptr, (int)y_bpr, uv_ptr, (int)uv_bpr)) {
                            rc = render_and_present_locked(
                                ctx, ctx->texture, raw.width, raw.height, start_us,
                                raw.dec_backend, raw.frame_index, out_metrics);
                            presented = true;
                        }
                    }
                    (void)g_cv.unlock_base(pb, HYD_CV_LOCK_READ_ONLY);
                    g_cv.release(pb);
                    if (presented) {
                        pthread_mutex_unlock(&g_sdl_mu);
                        return rc;
                    }
                } else {
                    g_cv.release(pb);
                }
            } else {
                g_cv.release(pb);
            }
        }
        pthread_mutex_unlock(&g_sdl_mu);
    }
#endif

    if (raw.kind == 1u && even_dims &&
        raw.planes[0] != NULL && raw.planes[1] != NULL &&
        raw.linesize[0] > 0 && raw.linesize[1] > 0) {
        pthread_mutex_lock(&g_sdl_mu);
        HydSdl3Ctx *ctx = lookup_ctx_locked(handle);
        if (ctx == NULL) {
            pthread_mutex_unlock(&g_sdl_mu);
            return -1;
        }
        if (g_sdl.update_nv_texture != NULL) {
            SDL_Colorspace cs = yuv_to_sdl_colorspace(raw.full_range, raw.bt709);
            uint64_t start_us = monotonic_us();
            if (ensure_streaming_texture_locked(ctx, SDL_PIXELFORMAT_NV12, cs, raw.width, raw.height) &&
                g_sdl.update_nv_texture(ctx->texture, NULL,
                                        raw.planes[0], raw.linesize[0],
                                        raw.planes[1], raw.linesize[1])) {
                int32_t rc = render_and_present_locked(
                    ctx, ctx->texture, raw.width, raw.height, start_us,
                    raw.dec_backend, raw.frame_index, out_metrics);
                pthread_mutex_unlock(&g_sdl_mu);
                return rc;
            }
        }
        pthread_mutex_unlock(&g_sdl_mu);
    }

    if (raw.kind == 2u && even_dims &&
        raw.planes[0] != NULL && raw.planes[1] != NULL && raw.planes[2] != NULL &&
        raw.linesize[0] > 0 && raw.linesize[1] > 0 && raw.linesize[2] > 0) {
        pthread_mutex_lock(&g_sdl_mu);
        HydSdl3Ctx *ctx = lookup_ctx_locked(handle);
        if (ctx == NULL) {
            pthread_mutex_unlock(&g_sdl_mu);
            return -1;
        }
        if (g_sdl.update_yuv_texture != NULL) {
            SDL_Colorspace cs = yuv_to_sdl_colorspace(raw.full_range, raw.bt709);
            uint64_t start_us = monotonic_us();
            if (ensure_streaming_texture_locked(ctx, SDL_PIXELFORMAT_IYUV, cs, raw.width, raw.height) &&
                g_sdl.update_yuv_texture(ctx->texture, NULL,
                                         raw.planes[0], raw.linesize[0],
                                         raw.planes[1], raw.linesize[1],
                                         raw.planes[2], raw.linesize[2])) {
                int32_t rc = render_and_present_locked(
                    ctx, ctx->texture, raw.width, raw.height, start_us,
                    raw.dec_backend, raw.frame_index, out_metrics);
                pthread_mutex_unlock(&g_sdl_mu);
                return rc;
            }
        }
        pthread_mutex_unlock(&g_sdl_mu);
    }

    {
        uint8_t *bgra = NULL;
        uint32_t w = 0u;
        uint32_t h = 0u;
        uint32_t stride = 0u;
        if (hyd_vdec_get_bgra(vdec_handle, &bgra, &w, &h, &stride) < 0 ||
            bgra == NULL || w == 0u || h == 0u || stride == 0u) {
            return -2;
        }
        int32_t rc = hyd_sdl3_present_bgra(handle, bgra, w, h, stride, out_metrics);
        if (rc == 0 && out_metrics != NULL) {
            out_metrics->dec_backend = raw.dec_backend;
            out_metrics->frame_index = raw.frame_index;
        }
        return rc;
    }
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
    if (!ctx->mapped || out_events == NULL || max_events == 0u) {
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

            case SDL_EVENT_WINDOW_MINIMIZED:
            case SDL_EVENT_WINDOW_HIDDEN:
                if (matches_window(ctx, ev.window.windowID)) {
                    ctx->minimized = true;
                }
                break;

            case SDL_EVENT_WINDOW_RESTORED:
            case SDL_EVENT_WINDOW_SHOWN:
                if (matches_window(ctx, ev.window.windowID)) {
                    ctx->minimized = false;
                    ctx->occluded = false;
                }
                break;

            case SDL_EVENT_WINDOW_OCCLUDED:
                if (matches_window(ctx, ev.window.windowID)) {
                    ctx->occluded = true;
                }
                break;

            case SDL_EVENT_WINDOW_EXPOSED:
                if (matches_window(ctx, ev.window.windowID)) {
                    ctx->occluded = false;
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

            case SDL_EVENT_DROP_FILE:
                if (matches_window(ctx, ev.drop.windowID) && ev.drop.data != NULL) {
                    size_t dlen = strlen(ev.drop.data);
                    if (dlen > 0u &&
                        drop_queue_push(&ctx->drop_queue, (const uint8_t *)ev.drop.data, dlen)) {
                        out.kind = HYD_EV_DROP_FILE;
                        out.x = clamp_i32_double((double)ev.drop.x);
                        out.y = clamp_i32_double((double)ev.drop.y);
                        emit = true;
                    }
                }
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

int32_t hyd_sdl3_is_suspended(uint64_t handle) {
    pthread_mutex_lock(&g_sdl_mu);
    HydSdl3Ctx *ctx = lookup_ctx_locked(handle);
    int32_t suspended = (ctx != NULL && (ctx->minimized || ctx->occluded)) ? 1 : 0;
    pthread_mutex_unlock(&g_sdl_mu);
    return suspended;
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

int32_t hyd_sdl3_set_orientation(uint64_t handle, uint32_t orientation) {
    if (orientation >= 8u) {
        return -2;
    }
    pthread_mutex_lock(&g_sdl_mu);
    HydSdl3Ctx *ctx = lookup_ctx_locked(handle);
    if (ctx == NULL) {
        pthread_mutex_unlock(&g_sdl_mu);
        return -1;
    }
    ctx->orientation = orientation;
    pthread_mutex_unlock(&g_sdl_mu);
    return 0;
}

int32_t hyd_sdl3_pop_drop_path(uint64_t handle, uint8_t *out_buf, uint32_t cap) {
    if (out_buf == NULL || cap == 0u) {
        return -2;
    }
    pthread_mutex_lock(&g_sdl_mu);
    HydSdl3Ctx *ctx = lookup_ctx_locked(handle);
    if (ctx == NULL) {
        pthread_mutex_unlock(&g_sdl_mu);
        return -1;
    }
    int32_t n = drop_queue_pop(&ctx->drop_queue, out_buf, cap);
    pthread_mutex_unlock(&g_sdl_mu);
    return n;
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
