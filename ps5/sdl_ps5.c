/* PS5 SDL3 compatibility layer for Affogato / Hotel-Luigi.
 * Implements DualSense controllers (scePad), audio output (sceAudioOut),
 * Vulkan display surface (VK_KHR_display), windowing, mutexes, threads, and stubs. */
#ifdef __PS5__
#include <ctype.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#include <SDL3/SDL.h>
#include <SDL3/SDL_hidapi.h>
#include <SDL3/SDL_vulkan.h>
#include <vulkan/vulkan.h>

/* ---- PS5 SDK imports ---- */
int sceUserServiceInitialize(const void *params);
int sceUserServiceGetInitialUser(int32_t *user_id);
struct ps5_user_list { int32_t user_id[4]; };
int sceUserServiceGetLoginUserIdList(struct ps5_user_list *list);
int scePadInit(void);
int scePadOpen(int32_t user_id, int32_t port_type, int32_t index, const void *params);
int scePadGetHandle(int32_t user_id, int32_t port_type, int32_t index);
int scePadRead(int32_t handle, void *samples, int32_t capacity);
int scePadClose(int32_t handle);
int scePadSetVibrationMode(int32_t handle, int32_t mode);
int scePadSetVibration(int32_t handle, const void *vibration);
int sceAudioOutInit(void);
int sceAudioOutOpen(int32_t user, int32_t type, int32_t index, uint32_t grain, uint32_t rate, uint32_t format);
int sceAudioOutOutput(int32_t port, const void *samples);
int sceAudioOutClose(int32_t port);
int sceKernelUsleep(unsigned microseconds);

PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance instance, const char *name);

/* ---- time & basics ---- */
uint64_t ps5_now_ns_fast(void);
static uint64_t ps5_now_ns(void) { return ps5_now_ns_fast(); }
static uint64_t g_boot_ns;
static uint64_t elapsed_ns(void) {
    uint64_t now = ps5_now_ns_fast();
    if (!g_boot_ns) g_boot_ns = now;
    return now >= g_boot_ns ? now - g_boot_ns : 0;
}

Uint64 SDL_GetTicksNS(void) { return elapsed_ns(); }
Uint64 SDL_GetTicks(void) { return elapsed_ns() / 1000000ULL; }
void SDL_Delay(Uint32 ms) { if (ms) sceKernelUsleep(ms * 1000u); }
void SDL_DelayPrecise(Uint64 ns) { if (ns >= 1000ULL) sceKernelUsleep((unsigned)(ns / 1000ULL)); }
int SDL_GetVersion(void) { return SDL_VERSION; }
const char *SDL_GetPlatform(void) { return "PS5"; }
const char *SDL_GetError(void) { return "ps5"; }
void *SDL_calloc(size_t nmemb, size_t size) { return calloc(nmemb, size); }
void SDL_free(void *mem) { free(mem); }
bool SDL_SetAppMetadata(const char *appname, const char *appversion, const char *appidentifier) {
    (void)appname; (void)appversion; (void)appidentifier;
    return true;
}

/* ---- atomics ---- */
int SDL_GetAtomicInt(SDL_AtomicInt *a) { return __atomic_load_n(&a->value, __ATOMIC_SEQ_CST); }
int SDL_SetAtomicInt(SDL_AtomicInt *a, int v) { return __atomic_exchange_n(&a->value, v, __ATOMIC_SEQ_CST); }

/* ---- mutex & threads ---- */
struct SDL_Mutex { pthread_mutex_t m; };
SDL_Mutex *SDL_CreateMutex(void) {
    SDL_Mutex *m = calloc(1, sizeof *m);
    if (!m) return NULL;
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&m->m, &a);
    pthread_mutexattr_destroy(&a);
    return m;
}
void SDL_LockMutex(SDL_Mutex *m) { if (m) pthread_mutex_lock(&m->m); }
void SDL_UnlockMutex(SDL_Mutex *m) { if (m) pthread_mutex_unlock(&m->m); }
void SDL_DestroyMutex(SDL_Mutex *m) { if (m) { pthread_mutex_destroy(&m->m); free(m); } }

struct SDL_Thread { pthread_t t; SDL_ThreadFunction fn; void *data; int status; };
static void *sdl_thread_tramp(void *p) {
    SDL_Thread *th = p;
    th->status = th->fn(th->data);
    return NULL;
}
SDL_Thread *SDL_CreateThreadRuntime(SDL_ThreadFunction fn, const char *name, void *data, SDL_FunctionPointer pfnBeginThread, SDL_FunctionPointer pfnEndThread) {
    (void)name; (void)pfnBeginThread; (void)pfnEndThread;
    SDL_Thread *th = calloc(1, sizeof *th);
    if (!th) return NULL;
    th->fn = fn;
    th->data = data;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 2u << 20);
    if (pthread_create(&th->t, &at, sdl_thread_tramp, th) != 0) {
        pthread_attr_destroy(&at);
        free(th);
        return NULL;
    }
    pthread_attr_destroy(&at);
    return th;
}
void SDL_WaitThread(SDL_Thread *th, int *status) {
    if (!th) return;
    pthread_join(th->t, NULL);
    if (status) *status = th->status;
    free(th);
}

/* ---- logging ---- */
void SDL_Log(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); vprintf(fmt, ap); printf("\n"); va_end(ap);
}
void SDL_LogInfo(int cat, const char *fmt, ...) {
    (void)cat; va_list ap; va_start(ap, fmt); vprintf(fmt, ap); printf("\n"); va_end(ap);
}
void SDL_LogWarn(int cat, const char *fmt, ...) {
    (void)cat; va_list ap; va_start(ap, fmt); vprintf(fmt, ap); printf("\n"); va_end(ap);
}
void SDL_SetLogPriority(int cat, SDL_LogPriority prio) { (void)cat; (void)prio; }
void SDL_SetLogOutputFunction(SDL_LogOutputFunction cb, void *userdata) { (void)cb; (void)userdata; }

/* ---- hints & properties ---- */
bool SDL_SetHint(const char *name, const char *value) { (void)name; (void)value; return true; }
bool SDL_SetHintWithPriority(const char *name, const char *value, SDL_HintPriority prio) { (void)name; (void)value; (void)prio; return true; }
bool SDL_ResetHint(const char *name) { (void)name; return true; }
const char *SDL_GetHint(const char *name) { (void)name; return NULL; }
SDL_PropertiesID SDL_GetGlobalProperties(void) { return 0; }
void *SDL_GetPointerProperty(SDL_PropertiesID props, const char *name, void *def) { (void)props; (void)name; return def; }
const char *SDL_GetStringProperty(SDL_PropertiesID props, const char *name, const char *def) { (void)props; (void)name; return def; }
float SDL_GetFloatProperty(SDL_PropertiesID props, const char *name, float def) { (void)props; (void)name; return def; }
bool SDL_GetBooleanProperty(SDL_PropertiesID props, const char *name, bool def) {
    if (props == 1 && name && !strcmp(name, SDL_PROP_GAMEPAD_CAP_RUMBLE_BOOLEAN)) return true;
    return def;
}

/* ---- subsystems ---- */
static SDL_InitFlags g_inited_flags;
static void pads_ensure_init(void);

bool SDL_InitSubSystem(SDL_InitFlags flags) {
    if (flags & (SDL_INIT_GAMEPAD | SDL_INIT_JOYSTICK)) pads_ensure_init();
    g_inited_flags |= flags;
    return true;
}
bool SDL_Init(SDL_InitFlags flags) { return SDL_InitSubSystem(flags); }
SDL_InitFlags SDL_WasInit(SDL_InitFlags flags) { return flags ? (g_inited_flags & flags) : g_inited_flags; }
void SDL_QuitSubSystem(SDL_InitFlags flags) { g_inited_flags &= ~flags; }

/* ---- display & window (1920x1080 PS5 output via VK_KHR_display) ---- */
static int g_disp_w = 1920, g_disp_h = 1080, g_disp_mhz = 59940;
static char g_win_title[128] = "Hotel-Luigi";
static int g_dummy_window = 1;

SDL_DisplayID SDL_GetPrimaryDisplay(void) { return 1; }
SDL_DisplayID SDL_GetDisplayForWindow(SDL_Window *w) { (void)w; return 1; }
const SDL_DisplayMode *SDL_GetDesktopDisplayMode(SDL_DisplayID id) {
    static SDL_DisplayMode m;
    if (id != 1) return NULL;
    m = (SDL_DisplayMode){
        .displayID = 1, .format = SDL_PIXELFORMAT_XRGB8888,
        .w = g_disp_w, .h = g_disp_h, .pixel_density = 1.0f,
        .refresh_rate = g_disp_mhz / 1000.0f,
        .refresh_rate_numerator = 60000, .refresh_rate_denominator = 1001
    };
    return &m;
}
const SDL_DisplayMode *SDL_GetCurrentDisplayMode(SDL_DisplayID id) { return SDL_GetDesktopDisplayMode(id); }
bool SDL_GetDisplayUsableBounds(SDL_DisplayID id, SDL_Rect *rect) {
    (void)id;
    if (rect) { rect->x = 0; rect->y = 0; rect->w = g_disp_w; rect->h = g_disp_h; }
    return true;
}
const char *SDL_GetCurrentVideoDriver(void) { return "ps5_display"; }
SDL_Window *SDL_CreateWindow(const char *title, int w, int h, SDL_WindowFlags flags) {
    (void)flags;
    if (w >= 1280 && h >= 720) { g_disp_w = w; g_disp_h = h; }
    if (title) snprintf(g_win_title, sizeof g_win_title, "%s", title);
    return (SDL_Window *)&g_dummy_window;
}
SDL_WindowID SDL_GetWindowID(SDL_Window *w) { (void)w; return 1; }
SDL_WindowFlags SDL_GetWindowFlags(SDL_Window *w) { (void)w; return SDL_WINDOW_VULKAN | SDL_WINDOW_FULLSCREEN | SDL_WINDOW_INPUT_FOCUS; }
float SDL_GetWindowPixelDensity(SDL_Window *w) { (void)w; return 1.0f; }
SDL_PropertiesID SDL_GetWindowProperties(SDL_Window *w) { (void)w; return 0; }
bool SDL_GetWindowSizeInPixels(SDL_Window *w, int *pw, int *ph) {
    (void)w;
    if (pw) *pw = g_disp_w;
    if (ph) *ph = g_disp_h;
    return true;
}
const char *SDL_GetWindowTitle(SDL_Window *w) { (void)w; return g_win_title; }
bool SDL_SetWindowTitle(SDL_Window *w, const char *title) { (void)w; if (title) snprintf(g_win_title, sizeof g_win_title, "%s", title); return true; }
bool SDL_SetWindowFullscreen(SDL_Window *w, bool fs) { (void)w; (void)fs; return true; }
bool SDL_SetWindowSize(SDL_Window *w, int width, int height) { (void)w; (void)width; (void)height; return true; }
bool SDL_SetWindowRelativeMouseMode(SDL_Window *w, bool en) { (void)w; (void)en; return true; }
bool SDL_ShowWindow(SDL_Window *w) { (void)w; return true; }
bool SDL_SyncWindow(SDL_Window *w) { (void)w; return true; }
bool SDL_RunOnMainThread(SDL_MainThreadCallback cb, void *userdata, bool wait_complete) {
    (void)wait_complete;
    if (cb) cb(userdata);
    return true;
}

/* ---- Vulkan surface over RADV VK_KHR_display ---- */
const char *const *SDL_Vulkan_GetInstanceExtensions(Uint32 *count) {
    static const char *const exts[2] = { VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_DISPLAY_EXTENSION_NAME };
    if (count) *count = 2;
    return exts;
}

bool SDL_Vulkan_CreateSurface(SDL_Window *w, VkInstance inst, const struct VkAllocationCallbacks *alloc, VkSurfaceKHR *out_surface) {
    (void)w;
    if (!inst || !out_surface) return false;
    *out_surface = VK_NULL_HANDLE;
    PFN_vkEnumeratePhysicalDevices pEnum = (PFN_vkEnumeratePhysicalDevices)vk_icdGetInstanceProcAddr(inst, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceDisplayPropertiesKHR pDisp = (PFN_vkGetPhysicalDeviceDisplayPropertiesKHR)vk_icdGetInstanceProcAddr(inst, "vkGetPhysicalDeviceDisplayPropertiesKHR");
    PFN_vkGetDisplayModePropertiesKHR pModes = (PFN_vkGetDisplayModePropertiesKHR)vk_icdGetInstanceProcAddr(inst, "vkGetDisplayModePropertiesKHR");
    PFN_vkCreateDisplayPlaneSurfaceKHR pCreate = (PFN_vkCreateDisplayPlaneSurfaceKHR)vk_icdGetInstanceProcAddr(inst, "vkCreateDisplayPlaneSurfaceKHR");
    if (!pEnum || !pDisp || !pModes || !pCreate) {
        printf("sdl_ps5: missing VK_KHR_display entry points\n");
        fflush(stdout);
        return false;
    }
    uint32_t n = 1;
    VkPhysicalDevice gpu = VK_NULL_HANDLE;
    if (pEnum(inst, &n, &gpu) < 0 || !n) return false;
    VkDisplayPropertiesKHR display;
    n = 1;
    if (pDisp(gpu, &n, &display) < 0 || !n) return false;
    VkDisplayModePropertiesKHR modes[16];
    n = 16;
    if (pModes(gpu, display.display, &n, modes) < 0 || !n) return false;
    int want_w = g_disp_w, want_h = g_disp_h;
    const char *env_disp = getenv("HL_PS5_DISPLAY");
    if (env_disp && sscanf(env_disp, "%dx%d", &want_w, &want_h) != 2) { want_w = 1920; want_h = 1080; }
    int pick = -1;
    for (uint32_t i = 0; i < n; i++) {
        const VkDisplayModeParametersKHR *p = &modes[i].parameters;
        printf("sdl_ps5: display mode %u: %ux%u @ %u mHz\n", i, p->visibleRegion.width, p->visibleRegion.height, p->refreshRate);
        if ((int)p->visibleRegion.width == want_w && (int)p->visibleRegion.height == want_h) {
            if (pick < 0 || (p->refreshRate < 61000 && modes[pick].parameters.refreshRate >= 61000)) pick = (int)i;
        }
    }
    if (pick < 0) pick = 0;
    const VkDisplayModeParametersKHR *p = &modes[pick].parameters;
    g_disp_w = (int)p->visibleRegion.width;
    g_disp_h = (int)p->visibleRegion.height;
    g_disp_mhz = (int)p->refreshRate;
    printf("sdl_ps5: selected display mode %dx%d @ %d mHz\n", g_disp_w, g_disp_h, g_disp_mhz);
    fflush(stdout);
    VkDisplaySurfaceCreateInfoKHR ci;
    memset(&ci, 0, sizeof ci);
    ci.sType = VK_STRUCTURE_TYPE_DISPLAY_SURFACE_CREATE_INFO_KHR;
    ci.displayMode = modes[pick].displayMode;
    ci.planeIndex = 0;
    ci.transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    ci.alphaMode = VK_DISPLAY_PLANE_ALPHA_OPAQUE_BIT_KHR;
    ci.globalAlpha = 1.0f;
    ci.imageExtent = p->visibleRegion;
    VkResult r = pCreate(inst, &ci, alloc, out_surface);
    if (r != VK_SUCCESS) {
        printf("sdl_ps5: vkCreateDisplayPlaneSurfaceKHR failed: %d\n", (int)r);
        fflush(stdout);
        return false;
    }
    return true;
}

/* ---- events & clipboard ---- */
static Uint32 g_next_user_ev = SDL_EVENT_USER;
Uint32 SDL_RegisterEvents(int numevents) { Uint32 base = g_next_user_ev; g_next_user_ev += (Uint32)numevents; return base; }
bool SDL_PushEvent(SDL_Event *event) { (void)event; return false; }
bool SDL_WaitEventTimeout(SDL_Event *event, Sint32 timeoutMS) {
    (void)event;
    if (timeoutMS > 0) sceKernelUsleep((unsigned)timeoutMS * 1000u);
    return false;
}
void SDL_PumpEvents(void) {}
void SDL_FlushEvents(Uint32 minType, Uint32 maxType) { (void)minType; (void)maxType; }
int SDL_PeepEvents(SDL_Event *events, int numevents, SDL_EventAction action, Uint32 minType, Uint32 maxType) {
    (void)events; (void)numevents; (void)action; (void)minType; (void)maxType;
    return 0;
}
void SDL_SetEventEnabled(Uint32 type, bool enabled) { (void)type; (void)enabled; }
void SDL_SetGamepadEventsEnabled(bool enabled) { (void)enabled; }
void SDL_SetJoystickEventsEnabled(bool enabled) { (void)enabled; }
bool SDL_SetClipboardText(const char *text) { (void)text; return false; }
char *SDL_GetClipboardText(void) { return NULL; }

/* ---- DualSense gamepads (scePad) ---- */
struct pad_sample {
    uint32_t buttons;
    uint8_t left_x, left_y, right_x, right_y, l2, r2;
    uint8_t reserved[66];
    int32_t connected;
    uint64_t timestamp_us;
    uint8_t extension[16];
    uint8_t connected_count;
    uint8_t remaining[15];
};
_Static_assert(sizeof(struct pad_sample) == 120, "PS5 pad_sample must be 120 bytes");

enum {
    PB_L3 = 0x000002, PB_R3 = 0x000004, PB_OPTIONS = 0x000008, PB_UP = 0x000010, PB_RIGHT = 0x000020,
    PB_DOWN = 0x000040, PB_LEFT = 0x000080, PB_L2 = 0x000100, PB_R2 = 0x000200, PB_L1 = 0x000400, PB_R1 = 0x000800,
    PB_TRIANGLE = 0x001000, PB_CIRCLE = 0x002000, PB_CROSS = 0x004000, PB_SQUARE = 0x008000,
    PB_TOUCH_PAD = 0x100000, PB_INTERCEPTED = 0x80000000u,
};
#define PAD_PLAYERS 4
#define PAD_VIBRATION_COMPATIBLE 2

struct SDL_Gamepad { int player; };
struct SDL_Joystick { int player; };
typedef struct { int32_t user, handle; int connected; struct pad_sample last; } Player;

static Player g_players[PAD_PLAYERS];
static struct SDL_Gamepad g_gamepads[PAD_PLAYERS] = {{0}, {1}, {2}, {3}};
static struct SDL_Joystick g_joysticks[PAD_PLAYERS] = {{0}, {1}, {2}, {3}};
static int g_pad_inited, g_pad_service;
static uint64_t g_next_scan_ns;
static pthread_mutex_t g_pad_lock = PTHREAD_MUTEX_INITIALIZER;

static void player_reset(Player *p) {
    memset(p, 0, sizeof *p);
    p->user = p->handle = -1;
    p->last.left_x = p->last.left_y = p->last.right_x = p->last.right_y = 128;
}
static int player_open(int i, int32_t user, int attempts) {
    Player *p = &g_players[i];
    player_reset(p);
    int32_t h = -1;
    for (int a = 0; a < attempts && h < 0; a++) {
        h = scePadOpen(user, 0, 0, NULL);
        if (h < 0 && a + 1 < attempts) sceKernelUsleep(100000);
    }
    if (h < 0) h = scePadGetHandle(user, 0, 0);
    if (h < 0) return 0;
    p->user = user;
    p->handle = h;
    p->connected = 1;
    scePadSetVibrationMode(h, PAD_VIBRATION_COMPATIBLE);
    printf("sdl_ps5: DualSense player %d opened (user %d, handle %d)\n", i + 1, (int)user, (int)h);
    fflush(stdout);
    return 1;
}
static void pads_scan_locked(void) {
    struct ps5_user_list list = {{-1, -1, -1, -1}};
    if (sceUserServiceGetLoginUserIdList(&list) < 0) return;
    for (int i = 1; i < PAD_PLAYERS; i++) {
        if (g_players[i].handle < 0) continue;
        int in = 0;
        for (int k = 0; k < 4; k++) in |= (list.user_id[k] >= 0 && list.user_id[k] == g_players[i].user);
        if (!in) { scePadClose(g_players[i].handle); player_reset(&g_players[i]); }
    }
    for (int k = 0; k < 4; k++) {
        int32_t user = list.user_id[k];
        if (user < 0) continue;
        int known = 0;
        for (int i = 0; i < PAD_PLAYERS && !known; i++) known = (g_players[i].handle >= 0 && g_players[i].user == user);
        for (int i = 0; i < PAD_PLAYERS && !known; i++)
            if (g_players[i].handle < 0) { player_open(i, user, 1); break; }
    }
}
static void pads_ensure_init(void) {
    pthread_mutex_lock(&g_pad_lock);
    if (!g_pad_inited) {
        g_pad_inited = 1;
        for (int i = 0; i < PAD_PLAYERS; i++) player_reset(&g_players[i]);
        sceUserServiceInitialize(NULL);
        int32_t user = -1;
        if (sceUserServiceGetInitialUser(&user) >= 0 && scePadInit() >= 0) {
            g_pad_service = 1;
            player_open(0, user, 10);
            pads_scan_locked();
            g_next_scan_ns = ps5_now_ns() + 1000000000ULL;
        } else {
            printf("sdl_ps5: sceUserService / scePadInit unavailable\n");
            fflush(stdout);
        }
    }
    pthread_mutex_unlock(&g_pad_lock);
}

void SDL_UpdateGamepads(void) {
    static struct pad_sample samples[64];
    pads_ensure_init();
    pthread_mutex_lock(&g_pad_lock);
    if (g_pad_service && ps5_now_ns() >= g_next_scan_ns) {
        pads_scan_locked();
        g_next_scan_ns = ps5_now_ns() + 1000000000ULL;
    }
    for (int i = 0; i < PAD_PLAYERS; i++) {
        Player *p = &g_players[i];
        if (p->handle < 0) continue;
        int n = scePadRead(p->handle, samples, 64);
        if (n < 0) p->connected = 0;
        for (int k = 0; k < n && k < 64; k++) {
            p->connected = samples[k].connected != 0;
            if (samples[k].connected && !(samples[k].buttons & PB_INTERCEPTED)) p->last = samples[k];
        }
    }
    pthread_mutex_unlock(&g_pad_lock);
}
void SDL_UpdateJoysticks(void) { SDL_UpdateGamepads(); }

SDL_JoystickID *SDL_GetJoysticks(int *count) {
    pads_ensure_init();
    SDL_JoystickID *ids = calloc(PAD_PLAYERS + 1, sizeof *ids);
    int n = 0;
    pthread_mutex_lock(&g_pad_lock);
    for (int i = 0; ids && i < PAD_PLAYERS; i++)
        if (g_players[i].handle >= 0 && g_players[i].connected) ids[n++] = (SDL_JoystickID)(i + 1);
    pthread_mutex_unlock(&g_pad_lock);
    if (count) *count = n;
    return ids;
}
SDL_JoystickID *SDL_GetGamepads(int *count) { return SDL_GetJoysticks(count); }
bool SDL_IsGamepad(SDL_JoystickID id) { return id >= 1 && id <= PAD_PLAYERS; }
bool SDL_IsJoystickVirtual(SDL_JoystickID id) { (void)id; return false; }

SDL_Gamepad *SDL_OpenGamepad(SDL_JoystickID id) { return (id >= 1 && id <= PAD_PLAYERS) ? &g_gamepads[id - 1] : NULL; }
void SDL_CloseGamepad(SDL_Gamepad *g) { (void)g; }
SDL_Joystick *SDL_OpenJoystick(SDL_JoystickID id) { return (id >= 1 && id <= PAD_PLAYERS) ? &g_joysticks[id - 1] : NULL; }
void SDL_CloseJoystick(SDL_Joystick *j) { (void)j; }
SDL_Joystick *SDL_GetGamepadJoystick(SDL_Gamepad *g) { return g ? &g_joysticks[g->player] : NULL; }

SDL_GamepadType SDL_GetGamepadType(SDL_Gamepad *g) { (void)g; return SDL_GAMEPAD_TYPE_PS5; }
Uint16 SDL_GetGamepadVendor(SDL_Gamepad *g) { (void)g; return 0x054Cu; }
Uint16 SDL_GetGamepadProduct(SDL_Gamepad *g) { (void)g; return 0x0CE6u; }
const char *SDL_GetGamepadPath(SDL_Gamepad *g) { (void)g; return "ps5://dualsense"; }
Uint64 SDL_GetGamepadSteamHandle(SDL_Gamepad *g) { (void)g; return 0; }
SDL_PropertiesID SDL_GetGamepadProperties(SDL_Gamepad *g) { return g ? 1 : 0; }
bool SDL_SetGamepadLED(SDL_Gamepad *g, Uint8 r, Uint8 gr, Uint8 b) { (void)g; (void)r; (void)gr; (void)b; return false; }
bool SDL_SetGamepadPlayerIndex(SDL_Gamepad *g, int idx) { (void)g; (void)idx; return true; }

Uint16 SDL_GetJoystickVendor(SDL_Joystick *j) { (void)j; return 0x054Cu; }
Uint16 SDL_GetJoystickProduct(SDL_Joystick *j) { (void)j; return 0x0CE6u; }
Uint16 SDL_GetJoystickVendorForID(SDL_JoystickID id) { (void)id; return 0x054Cu; }
Uint16 SDL_GetJoystickProductForID(SDL_JoystickID id) { (void)id; return 0x0CE6u; }
const char *SDL_GetJoystickNameForID(SDL_JoystickID id) {
    static const char *const names[4] = { "DualSense Controller 1", "DualSense Controller 2", "DualSense Controller 3", "DualSense Controller 4" };
    return (id >= 1 && id <= 4) ? names[id - 1] : "DualSense Controller";
}
const char *SDL_GetJoystickPath(SDL_Joystick *j) { (void)j; return "ps5://dualsense"; }
SDL_JoystickConnectionState SDL_GetJoystickConnectionState(SDL_Joystick *j) { (void)j; return SDL_JOYSTICK_CONNECTION_WIRELESS; }
SDL_GUID SDL_GetJoystickGUIDForID(SDL_JoystickID id) {
    SDL_GUID g;
    memset(&g, 0, sizeof g);
    g.data[0] = 0x05; g.data[1] = 0x4c; g.data[2] = 0x0c; g.data[3] = 0xe6;
    g.data[15] = (Uint8)id;
    return g;
}
void SDL_GUIDToString(SDL_GUID guid, char *out, int cap) {
    if (!out || cap <= 0) return;
    static const char hex[] = "0123456789abcdef";
    int pos = 0;
    for (int i = 0; i < 16 && pos + 2 < cap; i++) {
        out[pos++] = hex[guid.data[i] >> 4];
        out[pos++] = hex[guid.data[i] & 0xF];
    }
    out[pos] = 0;
}
int SDL_GetNumJoystickAxes(SDL_Joystick *j) { (void)j; return 6; }
int SDL_GetNumJoystickButtons(SDL_Joystick *j) { (void)j; return 16; }
int SDL_GetNumJoystickHats(SDL_Joystick *j) { (void)j; return 1; }
Sint16 SDL_GetJoystickAxis(SDL_Joystick *j, int axis) { return j ? SDL_GetGamepadAxis(&g_gamepads[j->player], (SDL_GamepadAxis)axis) : 0; }
bool SDL_GetJoystickButton(SDL_Joystick *j, int button) { return j ? SDL_GetGamepadButton(&g_gamepads[j->player], (SDL_GamepadButton)button) : false; }
Uint8 SDL_GetJoystickHat(SDL_Joystick *j, int hat) { (void)j; (void)hat; return SDL_HAT_CENTERED; }

static struct pad_sample last_of(SDL_Gamepad *g) {
    pthread_mutex_lock(&g_pad_lock);
    struct pad_sample s = g_players[g->player].last;
    pthread_mutex_unlock(&g_pad_lock);
    return s;
}

bool SDL_GetGamepadButton(SDL_Gamepad *g, SDL_GamepadButton b) {
    if (!g) return false;
    uint32_t bits = last_of(g).buttons, m = 0;
    switch (b) {
    case SDL_GAMEPAD_BUTTON_SOUTH: m = PB_CROSS; break;
    case SDL_GAMEPAD_BUTTON_EAST: m = PB_CIRCLE; break;
    case SDL_GAMEPAD_BUTTON_WEST: m = PB_SQUARE; break;
    case SDL_GAMEPAD_BUTTON_NORTH: m = PB_TRIANGLE; break;
    case SDL_GAMEPAD_BUTTON_BACK: m = PB_TOUCH_PAD; break;
    case SDL_GAMEPAD_BUTTON_START: m = PB_OPTIONS; break;
    case SDL_GAMEPAD_BUTTON_LEFT_STICK: m = PB_L3; break;
    case SDL_GAMEPAD_BUTTON_RIGHT_STICK: m = PB_R3; break;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: m = PB_L1; break;
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: m = PB_R1; break;
    case SDL_GAMEPAD_BUTTON_DPAD_UP: m = PB_UP; break;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: m = PB_DOWN; break;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: m = PB_LEFT; break;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: m = PB_RIGHT; break;
    default: break;
    }
    return (bits & m) != 0;
}

Sint16 SDL_GetGamepadAxis(SDL_Gamepad *g, SDL_GamepadAxis a) {
    if (!g) return 0;
    struct pad_sample s = last_of(g);
    int v;
    switch (a) {
    case SDL_GAMEPAD_AXIS_LEFTX: v = s.left_x; break;
    case SDL_GAMEPAD_AXIS_LEFTY: v = s.left_y; break;
    case SDL_GAMEPAD_AXIS_RIGHTX: v = s.right_x; break;
    case SDL_GAMEPAD_AXIS_RIGHTY: v = s.right_y; break;
    case SDL_GAMEPAD_AXIS_LEFT_TRIGGER: return (Sint16)(s.l2 * 32767 / 255);
    case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER: return (Sint16)(s.r2 * 32767 / 255);
    default: return 0;
    }
    v = (v - 128) * 256 + (v > 128 ? (v - 128) * 2 : 0);
    return (Sint16)(v > 32767 ? 32767 : v);
}

SDL_GamepadButtonLabel SDL_GetGamepadButtonLabel(SDL_Gamepad *g, SDL_GamepadButton b) {
    (void)g;
    switch (b) {
    case SDL_GAMEPAD_BUTTON_SOUTH: return SDL_GAMEPAD_BUTTON_LABEL_CROSS;
    case SDL_GAMEPAD_BUTTON_EAST: return SDL_GAMEPAD_BUTTON_LABEL_CIRCLE;
    case SDL_GAMEPAD_BUTTON_WEST: return SDL_GAMEPAD_BUTTON_LABEL_SQUARE;
    case SDL_GAMEPAD_BUTTON_NORTH: return SDL_GAMEPAD_BUTTON_LABEL_TRIANGLE;
    default: return SDL_GAMEPAD_BUTTON_LABEL_UNKNOWN;
    }
}

bool SDL_RumbleGamepad(SDL_Gamepad *g, Uint16 low, Uint16 high, Uint32 ms) {
    (void)ms;
    if (!g) return false;
    pthread_mutex_lock(&g_pad_lock);
    int32_t h = g_players[g->player].handle;
    pthread_mutex_unlock(&g_pad_lock);
    uint8_t motors[2] = { (uint8_t)(low >> 8), (uint8_t)(high >> 8) };
    return h >= 0 && scePadSetVibration(h, motors) >= 0;
}
bool SDL_RumbleJoystick(SDL_Joystick *j, Uint16 low, Uint16 high, Uint32 ms) {
    return j ? SDL_RumbleGamepad(&g_gamepads[j->player], low, high, ms) : false;
}

/* Motion sensors, virtual joysticks, HID: stubs */
bool SDL_GamepadHasSensor(SDL_Gamepad *g, SDL_SensorType type) { (void)g; (void)type; return false; }
bool SDL_GamepadSensorEnabled(SDL_Gamepad *g, SDL_SensorType type) { (void)g; (void)type; return false; }
bool SDL_SetGamepadSensorEnabled(SDL_Gamepad *g, SDL_SensorType type, bool en) { (void)g; (void)type; (void)en; return false; }
bool SDL_GetGamepadSensorData(SDL_Gamepad *g, SDL_SensorType type, float *data, int n) {
    (void)g; (void)type;
    for (int i = 0; data && i < n; i++) data[i] = 0.0f;
    return false;
}
bool SDL_SendGamepadEffect(SDL_Gamepad *g, const void *d, int s) { (void)g; (void)d; (void)s; return false; }
bool SDL_SendJoystickEffect(SDL_Joystick *j, const void *d, int s) { (void)j; (void)d; (void)s; return false; }
SDL_JoystickID SDL_AttachVirtualJoystick(const SDL_VirtualJoystickDesc *desc) { (void)desc; return 0; }
bool SDL_DetachVirtualJoystick(SDL_JoystickID id) { (void)id; return false; }
bool SDL_SetJoystickVirtualAxis(SDL_Joystick *j, int axis, Sint16 val) { (void)j; (void)axis; (void)val; return false; }
bool SDL_SetJoystickVirtualButton(SDL_Joystick *j, int btn, bool down) { (void)j; (void)btn; (void)down; return false; }
bool SDL_SetJoystickVirtualHat(SDL_Joystick *j, int hat, Uint8 val) { (void)j; (void)hat; (void)val; return false; }
bool SDL_SendJoystickVirtualSensorData(SDL_Joystick *j, SDL_SensorType type, Uint64 ts, const float *d, int n) { (void)j; (void)type; (void)ts; (void)d; (void)n; return false; }

struct SDL_hid_device_info *SDL_hid_enumerate(unsigned short v, unsigned short p) { (void)v; (void)p; return NULL; }
void SDL_hid_free_enumeration(struct SDL_hid_device_info *devs) { (void)devs; }
SDL_hid_device *SDL_hid_open_path(const char *path) { (void)path; return NULL; }
int SDL_hid_close(SDL_hid_device *dev) { (void)dev; return 0; }
int SDL_hid_set_nonblocking(SDL_hid_device *dev, int nonblock) { (void)dev; (void)nonblock; return 0; }
int SDL_hid_read(SDL_hid_device *dev, unsigned char *data, size_t len) { (void)dev; (void)data; (void)len; return 0; }
int SDL_hid_read_timeout(SDL_hid_device *dev, unsigned char *data, size_t len, int ms) { (void)dev; (void)data; (void)len; (void)ms; return 0; }
int SDL_hid_write(SDL_hid_device *dev, const unsigned char *data, size_t len) { (void)dev; (void)data; (void)len; return -1; }
int SDL_hid_send_feature_report(SDL_hid_device *dev, const unsigned char *data, size_t len) { (void)dev; (void)data; (void)len; return -1; }

/* ---- Audio output (sceAudioOut: 48 kHz 16-bit stereo, 256-frame grains) ---- */
#define AUDIO_GRAIN 256
#define AUDIO_RATE  48000
#define AUDIO_ALREADY_INITIALISED ((int)0x8026000e)

struct SDL_AudioStream {
    SDL_AudioStreamCallback pull;
    void *user;
    SDL_AudioFormat fmt;
    int channels;
    float gain;
    uint8_t buf[AUDIO_GRAIN * 8 * 8 * 4];
    int have; /* bytes currently in buf */
    int32_t port;
    volatile int running, paused;
    pthread_t thread;
    int has_thread;
};

static void *audio_thread_fn(void *arg) {
    SDL_AudioStream *s = arg;
    static int16_t grain[AUDIO_GRAIN * 2] __attribute__((aligned(64)));
    int bps = (s->fmt == SDL_AUDIO_F32) ? 4 : 2;
    int frame_bytes = bps * s->channels;
    int need_bytes = AUDIO_GRAIN * frame_bytes;
    while (__atomic_load_n(&s->running, __ATOMIC_ACQUIRE)) {
        if (__atomic_load_n(&s->paused, __ATOMIC_ACQUIRE)) {
            memset(grain, 0, sizeof grain);
            sceAudioOutOutput(s->port, grain);
            continue;
        }
        for (int tries = 0; s->have < need_bytes && tries < 4 && s->pull; tries++) {
            int missing = need_bytes - s->have;
            s->pull(s->user, s, missing, missing);
        }
        float g = s->gain;
        if (s->fmt == SDL_AUDIO_S16LE) {
            const int16_t *src = (const int16_t *)s->buf;
            int avail_frames = s->have / frame_bytes;
            for (int f = 0; f < AUDIO_GRAIN; f++) {
                int16_t l = 0, r = 0;
                if (f < avail_frames) {
                    l = src[f * s->channels];
                    r = (s->channels > 1) ? src[f * s->channels + 1] : l;
                }
                if (g != 1.0f) {
                    l = (int16_t)(l * g);
                    r = (int16_t)(r * g);
                }
                grain[2 * f] = l;
                grain[2 * f + 1] = r;
            }
        } else {
            const float *src = (const float *)s->buf;
            int avail_frames = s->have / frame_bytes;
            for (int f = 0; f < AUDIO_GRAIN; f++) {
                float l = 0.0f, r = 0.0f;
                if (f < avail_frames) {
                    l = src[f * s->channels] * g;
                    r = ((s->channels > 1) ? src[f * s->channels + 1] : l) * g;
                }
                grain[2 * f] = (int16_t)lrintf(fmaxf(-1.0f, fminf(1.0f, l)) * 32767.0f);
                grain[2 * f + 1] = (int16_t)lrintf(fmaxf(-1.0f, fminf(1.0f, r)) * 32767.0f);
            }
        }
        int used = need_bytes < s->have ? need_bytes : s->have;
        if (used < s->have) memmove(s->buf, s->buf + used, (size_t)(s->have - used));
        s->have -= used;
        if (sceAudioOutOutput(s->port, grain) < 0) sceKernelUsleep(5000);
    }
    sceAudioOutOutput(s->port, NULL);
    return NULL;
}

const char *SDL_GetCurrentAudioDriver(void) { return "ps5_audioout"; }
SDL_AudioDeviceID *SDL_GetAudioPlaybackDevices(int *count) {
    SDL_AudioDeviceID *devs = calloc(2, sizeof *devs);
    if (devs) devs[0] = 1;
    if (count) *count = devs ? 1 : 0;
    return devs;
}
const char *SDL_GetAudioDeviceName(SDL_AudioDeviceID dev) { return dev ? "PS5 Audio Out" : NULL; }
SDL_PropertiesID SDL_GetAudioDeviceProperties(SDL_AudioDeviceID dev) { (void)dev; return 0; }
bool SDL_GetAudioDeviceFormat(SDL_AudioDeviceID dev, SDL_AudioSpec *spec, int *sample_frames) {
    (void)dev;
    if (spec) *spec = (SDL_AudioSpec){ SDL_AUDIO_S16LE, 2, AUDIO_RATE };
    if (sample_frames) *sample_frames = AUDIO_GRAIN;
    return true;
}
SDL_AudioStream *SDL_OpenAudioDeviceStream(SDL_AudioDeviceID dev, const SDL_AudioSpec *spec, SDL_AudioStreamCallback callback, void *userdata) {
    (void)dev;
    if (!spec || spec->channels < 1 || spec->channels > 8) return NULL;
    int init = sceAudioOutInit();
    if (init < 0 && init != AUDIO_ALREADY_INITIALISED) {
        printf("sdl_ps5: sceAudioOutInit failed: %#x\n", (unsigned)init);
        return NULL;
    }
    SDL_AudioStream *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->pull = callback;
    s->user = userdata;
    s->fmt = spec->format;
    s->channels = spec->channels;
    s->gain = 1.0f;
    s->paused = 1;
    s->port = sceAudioOutOpen(0xff, 0, 0, AUDIO_GRAIN, AUDIO_RATE, 1);
    if (s->port < 0) {
        fprintf(stderr, "sdl_ps5: sceAudioOutOpen failed: %#x\n", (unsigned)s->port);
        free(s);
        return NULL;
    }
    fprintf(stderr, "sdl_ps5: sceAudioOutOpen ok (port=%d, fmt=0x%x, ch=%d, rate=%d)\n", (int)s->port, (unsigned)s->fmt, s->channels, spec->freq);
    return s;
}
bool SDL_ResumeAudioStreamDevice(SDL_AudioStream *s) {
    if (!s) return false;
    __atomic_store_n(&s->paused, 0, __ATOMIC_RELEASE);
    if (!s->has_thread) {
        __atomic_store_n(&s->running, 1, __ATOMIC_RELEASE);
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setstacksize(&at, 1u << 20);
        if (pthread_create(&s->thread, &at, audio_thread_fn, s) == 0) s->has_thread = 1;
        pthread_attr_destroy(&at);
    }
    return s->has_thread != 0;
}
bool SDL_PauseAudioStreamDevice(SDL_AudioStream *s) {
    if (!s) return false;
    __atomic_store_n(&s->paused, 1, __ATOMIC_RELEASE);
    return true;
}
bool SDL_PutAudioStreamData(SDL_AudioStream *s, const void *buf, int len) {
    if (!s || !buf || len <= 0) return true;
    int room = (int)sizeof s->buf - s->have;
    if (len > room) len = room;
    memcpy(s->buf + s->have, buf, (size_t)len);
    s->have += len;
    return true;
}
int SDL_GetAudioStreamQueued(SDL_AudioStream *s) { return s ? s->have : 0; }
bool SDL_ClearAudioStream(SDL_AudioStream *s) { if (s) s->have = 0; return true; }
bool SDL_SetAudioStreamGain(SDL_AudioStream *s, float gain) { if (s) s->gain = gain; return true; }
void SDL_DestroyAudioStream(SDL_AudioStream *s) {
    if (!s) return;
    __atomic_store_n(&s->running, 0, __ATOMIC_RELEASE);
    if (s->has_thread) pthread_join(s->thread, NULL);
    sceAudioOutClose(s->port);
    free(s);
}
#endif
