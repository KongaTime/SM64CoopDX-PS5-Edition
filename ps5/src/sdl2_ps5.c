/* The part of SDL2 sm64coopdx calls, on the PS5's own services (the game is built against the real SDL2 headers):
 *   audio      one SceAudioOut port, 48 kHz S16 stereo, fed from a ring by a thread; the game's 32 kHz is resampled
 *   pad        the initial user's DualSense through ScePad, as an SDL game controller; rumble through haptics
 *   the rest   time, the save folder (/app0/user), display mode, and empty keyboard/mouse answers
 * Audio and pad follow the God of War: Ascension PS5 port's SDL2 shim (ascension/ps5/shim/sdl2_shim_ps5.c). */
#include <SDL2/SDL.h>

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "gfx_vulkan.h"

int sceAudioOutInit(void);
int sceAudioOutOpen(int user, int type, int index, unsigned grain, unsigned rate, unsigned format);
int sceAudioOutOutput(int port, const void *samples);
int sceAudioOutClose(int port);
int sceUserServiceInitialize(const void *);
int sceUserServiceGetInitialUser(int32_t *);
int scePadInit(void);
int scePadOpen(int32_t user, int32_t type, int32_t index, const void *);
int scePadGetHandle(int32_t user, int32_t type, int32_t index);
int scePadRead(int32_t handle, void *samples, int32_t capacity);
int scePadSetVibrationMode(int32_t handle, int32_t mode);
int scePadSetVibration(int32_t handle, const void *motors);
int sceKernelUsleep(unsigned microseconds);

static Uint32 s_inited;
static char s_err[160] = "";
static void set_err(const char *m) { snprintf(s_err, sizeof s_err, "%s", m); }

int SDL_Init(Uint32 f) { s_inited |= f; return 0; }
int SDL_InitSubSystem(Uint32 f) { s_inited |= f; return 0; }
void SDL_QuitSubSystem(Uint32 f) { s_inited &= ~f; }
Uint32 SDL_WasInit(Uint32 f) { return f ? (s_inited & f) : s_inited; }
const char *SDL_GetError(void) { return s_err; }
SDL_bool SDL_SetHint(const char *n, const char *v) { (void)n; (void)v; return SDL_TRUE; }
void SDL_free(void *p) { free(p); }
void *SDL_memset(void *d, int c, size_t n) { return memset(d, c, n); }

static uint64_t now_ns(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec * 1000000000ull + ts.tv_nsec; }
Uint64 SDL_GetPerformanceCounter(void) { return now_ns(); }
Uint64 SDL_GetPerformanceFrequency(void) { return 1000000000ull; }

int SDL_ShowSimpleMessageBox(Uint32 flags, const char *title, const char *message, SDL_Window *window) {
    (void)flags; (void)window;
    fprintf(stderr, "[ps5] message box: %s: %s\n", title ? title : "", message ? message : "");
    fflush(stderr);
    return 0;
}

char *SDL_GetPrefPath(const char *org, const char *app) {
    (void)org; (void)app;
    mkdir("/app0/user", 0777);
    return strdup("/app0/user/");
}

int SDL_GetCurrentDisplayMode(int index, SDL_DisplayMode *mode) {
    (void)index;
    uint32_t w, h;
    gfx_vulkan_get_extent(&w, &h);
    memset(mode, 0, sizeof *mode);
    mode->format = SDL_PIXELFORMAT_ARGB8888;
    mode->w = (int)w;
    mode->h = (int)h;
    mode->refresh_rate = 60;
    return 0;
}

/* keyboard and mouse: none on the console */
Uint32 SDL_GetMouseState(int *x, int *y) { if (x) *x = 0; if (y) *y = 0; return 0; }
Uint32 SDL_GetRelativeMouseState(int *x, int *y) { if (x) *x = 0; if (y) *y = 0; return 0; }
int SDL_SetRelativeMouseMode(SDL_bool on) { (void)on; return 0; }
SDL_Keycode SDL_GetKeyFromScancode(SDL_Scancode sc) { (void)sc; return SDLK_UNKNOWN; }
const char *SDL_GetKeyName(SDL_Keycode k) { (void)k; return ""; }
const char *SDL_GetScancodeName(SDL_Scancode sc) { (void)sc; return ""; }

/* the PC build's updater starts a program: not on the console */
int execl(const char *path, const char *arg, ...) { (void)path; (void)arg; return -1; }

/* ---------------------------------------------------------------- audio */
enum { A_RATE = 48000, A_GRAIN = 256, A_RING = A_RATE / 2 };   /* ring: 500 ms of 48 kHz stereo frames */
static struct {
    int port;
    int16_t ring[A_RING * 2];
    unsigned head, tail;
    int stop, paused;
    int src_rate, src_float;
    uint32_t phase;          /* 16.16 position between the last two source frames */
    int16_t prev[2];
    pthread_mutex_t mu;
    pthread_t thread;
} s_a = { .port = -1, .mu = PTHREAD_MUTEX_INITIALIZER };

/* Mod audio (custom character voices and sounds, smlua_audio_utils.c) is a miniaudio engine with no device of its own;
 * the audio thread mixes it into every grain. */
void (*gPs5ModAudioMix)(int16_t *stereo, unsigned frames);

static unsigned a_fill(void) { return (s_a.head + A_RING - s_a.tail) % A_RING; }

static void *a_run(void *arg) {
    (void)arg;
    static int16_t grain[A_GRAIN * 2];
    for (;;) {
        pthread_mutex_lock(&s_a.mu);
        if (s_a.stop) { pthread_mutex_unlock(&s_a.mu); break; }
        unsigned n = s_a.paused ? 0 : a_fill();
        if (n > A_GRAIN) n = A_GRAIN;
        for (unsigned i = 0; i < n; i++) {
            grain[i * 2] = s_a.ring[s_a.tail * 2];
            grain[i * 2 + 1] = s_a.ring[s_a.tail * 2 + 1];
            s_a.tail = (s_a.tail + 1) % A_RING;
        }
        pthread_mutex_unlock(&s_a.mu);
        if (n < A_GRAIN) memset(grain + n * 2, 0, (A_GRAIN - n) * 2 * sizeof(int16_t));
        if (gPs5ModAudioMix) gPs5ModAudioMix(grain, A_GRAIN);
        sceAudioOutOutput(s_a.port, grain);   /* blocks until the device takes the grain */
    }
    return NULL;
}

SDL_AudioDeviceID SDL_OpenAudioDevice(const char *d, int c, const SDL_AudioSpec *want, SDL_AudioSpec *have, int a) {
    (void)d; (void)c; (void)a;
    if (!want || want->channels != 2 || (want->format != AUDIO_S16SYS && want->format != AUDIO_F32SYS) || want->freq <= 0) {
        set_err("ps5 audio: only S16 or float stereo");
        return 0;
    }
    if (have) *have = *want;
    pthread_mutex_lock(&s_a.mu);
    s_a.src_rate = want->freq;
    s_a.src_float = want->format == AUDIO_F32SYS;
    s_a.phase = 0;
    s_a.prev[0] = s_a.prev[1] = 0;
    pthread_mutex_unlock(&s_a.mu);
    if (s_a.port >= 0) return 1;
    int r = sceAudioOutInit();
    if (r < 0 && r != (int)0x8026000e) { set_err("sceAudioOutInit failed"); return 0; }
    s_a.port = sceAudioOutOpen(0xff, 0, 0, A_GRAIN, A_RATE, 1);   /* system user, main port, S16 stereo */
    if (s_a.port < 0) { set_err("sceAudioOutOpen failed"); s_a.port = -1; return 0; }
    s_a.head = s_a.tail = 0; s_a.stop = 0; s_a.paused = 1;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 256 * 1024);
    pthread_create(&s_a.thread, &at, a_run, NULL);
    pthread_attr_destroy(&at);
    fprintf(stderr, "[ps5] audio: SceAudioOut port %d, 48 kHz stereo from %d Hz\n", s_a.port, want->freq);
    return 1;
}

void SDL_PauseAudioDevice(SDL_AudioDeviceID dev, int pause_on) {
    (void)dev;
    pthread_mutex_lock(&s_a.mu);
    s_a.paused = pause_on;
    pthread_mutex_unlock(&s_a.mu);
}

void SDL_CloseAudioDevice(SDL_AudioDeviceID dev) {
    (void)dev;
    if (s_a.port < 0) return;
    pthread_mutex_lock(&s_a.mu);
    s_a.stop = 1;
    pthread_mutex_unlock(&s_a.mu);
    pthread_join(s_a.thread, NULL);
    sceAudioOutOutput(s_a.port, NULL);
    sceAudioOutClose(s_a.port);
    s_a.port = -1;
}

static inline void a_push(int16_t l, int16_t r) {
    if (a_fill() >= A_RING - 1) return;
    s_a.ring[s_a.head * 2] = l;
    s_a.ring[s_a.head * 2 + 1] = r;
    s_a.head = (s_a.head + 1) % A_RING;
}

static inline int16_t f2s(float v) {
    v *= 32767.0f;
    if (v > 32767.0f) v = 32767.0f; else if (v < -32768.0f) v = -32768.0f;
    return (int16_t)v;
}

/* Linear resampling to 48 kHz: output frames sit at steps of src/48000 source frames. */
int SDL_QueueAudio(SDL_AudioDeviceID dev, const void *data, Uint32 len) {
    (void)dev;
    pthread_mutex_lock(&s_a.mu);
    const unsigned frames = len / (s_a.src_float ? 8 : 4);
    const uint32_t step = (uint32_t)(((uint64_t)s_a.src_rate << 16) / A_RATE);
    for (unsigned i = 0; i < frames; i++) {
        int16_t cur[2];
        if (s_a.src_float) { const float *f = (const float *)data + i * 2; cur[0] = f2s(f[0]); cur[1] = f2s(f[1]); }
        else { const int16_t *p = (const int16_t *)data + i * 2; cur[0] = p[0]; cur[1] = p[1]; }
        while (s_a.phase < 0x10000) {
            const int32_t t = (int32_t)s_a.phase;
            a_push((int16_t)(s_a.prev[0] + (((cur[0] - s_a.prev[0]) * t) >> 16)),
                   (int16_t)(s_a.prev[1] + (((cur[1] - s_a.prev[1]) * t) >> 16)));
            s_a.phase += step;
        }
        s_a.phase -= 0x10000;
        s_a.prev[0] = cur[0];
        s_a.prev[1] = cur[1];
    }
    pthread_mutex_unlock(&s_a.mu);
    return 0;
}

/* in the game's format: 48 kHz frames back at its rate */
Uint32 SDL_GetQueuedAudioSize(SDL_AudioDeviceID dev) {
    (void)dev;
    pthread_mutex_lock(&s_a.mu);
    const uint64_t n = a_fill();
    const int rate = s_a.src_rate ? s_a.src_rate : A_RATE;
    const int bpf = s_a.src_float ? 8 : 4;
    pthread_mutex_unlock(&s_a.mu);
    return (Uint32)(n * rate / A_RATE * bpf);
}

/* ---------------------------------------------------------------- pad */
typedef struct PadSample {
    uint32_t buttons;
    uint8_t lx, ly, rx, ry, l2, r2;
    uint8_t reserved[66];
    int32_t connected;
    uint64_t timestamp;
    uint8_t extension[16], connected_count, remaining[15];
} PadSample;
_Static_assert(sizeof(PadSample) == 120, "native pad sample size");

struct _SDL_GameController { int dummy; };
struct _SDL_Haptic { int dummy; };
static struct {
    int32_t handle;
    int tried;
    PadSample last;
    struct _SDL_GameController gc;
    struct _SDL_Haptic hap;
    uint64_t rumble_end;
} s_p = { .handle = -1 };

/* The controller of the user who started the game, else of any signed-in user. Tried again about once a second
 * until one opens: a DualSense switched on (or a user signed in) after the game started is picked up then. */
struct UserIdList { int32_t user[4]; };
int sceUserServiceGetLoginUserIdList(struct UserIdList *list);

static int pad_try_user(int32_t user) {
    if (user <= 0 || user == -1) return -1;
    int h = scePadOpen(user, 0, 0, NULL);
    if (h < 0) h = scePadGetHandle(user, 0, 0);
    return h;
}

static void pad_open(void) {
    if (s_p.handle >= 0) return;
    static uint64_t next_try;
    uint64_t now = now_ns();
    if (now < next_try) return;
    next_try = now + 1000000000ull;
    static int inited;
    if (!inited) {
        (void)sceUserServiceInitialize(NULL);
        if (scePadInit() < 0) { set_err("no PS5 controller service"); return; }
        inited = 1;
    }
    int32_t user = 0;
    if (sceUserServiceGetInitialUser(&user) >= 0) s_p.handle = pad_try_user(user);
    if (s_p.handle < 0) {
        struct UserIdList list;
        memset(&list, 0xff, sizeof list);
        if (sceUserServiceGetLoginUserIdList(&list) >= 0)
            for (int i = 0; i < 4 && s_p.handle < 0; i++) { user = list.user[i]; s_p.handle = pad_try_user(user); }
    }
    if (s_p.handle < 0) { if (!s_p.tried) fprintf(stderr, "[ps5] pad: no controller yet, will keep trying\n"); s_p.tried = 1; set_err("no controller for the PS5 user"); return; }
    (void)scePadSetVibrationMode(s_p.handle, 2);
    memset(&s_p.last, 0, sizeof s_p.last);
    s_p.last.lx = s_p.last.ly = s_p.last.rx = s_p.last.ry = 128;
    fprintf(stderr, "[ps5] pad: handle %d for user %d\n", s_p.handle, user);
}

static void pad_rumble(uint8_t low, uint8_t high) {
    if (s_p.handle < 0) return;
    const uint8_t motors[2] = { low, high };
    scePadSetVibration(s_p.handle, motors);
}

int SDL_NumJoysticks(void) { pad_open(); return s_p.handle >= 0 ? 1 : 0; }
const char *SDL_JoystickNameForIndex(int i) { (void)i; return "DualSense"; }
SDL_bool SDL_IsGameController(int i) { (void)i; pad_open(); return s_p.handle >= 0 ? SDL_TRUE : SDL_FALSE; }   /* any gamepad number: the DualSense */
SDL_GameController *SDL_GameControllerOpen(int i) { return SDL_IsGameController(i) ? &s_p.gc : NULL; }
void SDL_GameControllerClose(SDL_GameController *g) { (void)g; }
SDL_bool SDL_GameControllerGetAttached(SDL_GameController *g) { return (g && s_p.handle >= 0) ? SDL_TRUE : SDL_FALSE; }
SDL_RWops *SDL_RWFromConstMem(const void *mem, int size) { (void)mem; (void)size; return NULL; }
int SDL_GameControllerAddMappingsFromRW(SDL_RWops *rw, int freerw) { (void)rw; (void)freerw; return 0; }

void SDL_GameControllerUpdate(void) {
    if (s_p.handle < 0) return;
    PadSample samples[16];
    const int count = scePadRead(s_p.handle, samples, 16);
    if (count > 0 && count <= 16) s_p.last = samples[count - 1];
    if (s_p.rumble_end && now_ns() >= s_p.rumble_end) { s_p.rumble_end = 0; pad_rumble(0, 0); }
}

static uint32_t pad_bit(SDL_GameControllerButton b) {
    switch (b) {
    case SDL_CONTROLLER_BUTTON_A: return 0x4000;              /* cross */
    case SDL_CONTROLLER_BUTTON_B: return 0x2000;              /* circle */
    case SDL_CONTROLLER_BUTTON_X: return 0x8000;              /* square */
    case SDL_CONTROLLER_BUTTON_Y: return 0x1000;              /* triangle */
    case SDL_CONTROLLER_BUTTON_START: return 0x0008;          /* options */
    case SDL_CONTROLLER_BUTTON_BACK: return 0x100000;         /* touchpad click */
    case SDL_CONTROLLER_BUTTON_LEFTSTICK: return 0x0002;
    case SDL_CONTROLLER_BUTTON_RIGHTSTICK: return 0x0004;
    case SDL_CONTROLLER_BUTTON_LEFTSHOULDER: return 0x0400;
    case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER: return 0x0800;
    case SDL_CONTROLLER_BUTTON_DPAD_UP: return 0x0010;
    case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: return 0x0020;
    case SDL_CONTROLLER_BUTTON_DPAD_DOWN: return 0x0040;
    case SDL_CONTROLLER_BUTTON_DPAD_LEFT: return 0x0080;
    case SDL_CONTROLLER_BUTTON_TOUCHPAD: return 0x100000;
    default: return 0;
    }
}

static int pad_active(void) { return s_p.last.connected && !(s_p.last.buttons & 0x80000000u); }

Uint8 SDL_GameControllerGetButton(SDL_GameController *g, SDL_GameControllerButton b) {
    (void)g;
    if (!pad_active()) return 0;
    const uint32_t bit = pad_bit(b);
    return (bit && (s_p.last.buttons & bit)) ? 1 : 0;
}

static Sint16 pad_stick(unsigned v) { return (Sint16)(v < 128 ? ((int)v - 128) * 256 : ((int)v - 128) * 32767 / 127); }

Sint16 SDL_GameControllerGetAxis(SDL_GameController *g, SDL_GameControllerAxis a) {
    (void)g;
    const int on = pad_active();
    switch (a) {
    case SDL_CONTROLLER_AXIS_LEFTX: return on ? pad_stick(s_p.last.lx) : 0;
    case SDL_CONTROLLER_AXIS_LEFTY: return on ? pad_stick(s_p.last.ly) : 0;
    case SDL_CONTROLLER_AXIS_RIGHTX: return on ? pad_stick(s_p.last.rx) : 0;
    case SDL_CONTROLLER_AXIS_RIGHTY: return on ? pad_stick(s_p.last.ry) : 0;
    case SDL_CONTROLLER_AXIS_TRIGGERLEFT: return on ? (Sint16)(s_p.last.l2 * 32767 / 255) : 0;
    case SDL_CONTROLLER_AXIS_TRIGGERRIGHT: return on ? (Sint16)(s_p.last.r2 * 32767 / 255) : 0;
    default: return 0;
    }
}

SDL_bool SDL_GameControllerHasRumble(SDL_GameController *g) { (void)g; return s_p.handle >= 0 ? SDL_TRUE : SDL_FALSE; }
int SDL_GameControllerRumble(SDL_GameController *g, Uint16 low, Uint16 high, Uint32 ms) {
    (void)g;
    if (s_p.handle < 0) return -1;
    pad_rumble((uint8_t)(low >> 8), (uint8_t)(high >> 8));
    s_p.rumble_end = (low || high) ? now_ns() + (uint64_t)ms * 1000000ull : 0;
    return 0;
}

/* haptics: the same motors */
SDL_Haptic *SDL_HapticOpen(int i) { pad_open(); return (i == 0 && s_p.handle >= 0) ? &s_p.hap : NULL; }
void SDL_HapticClose(SDL_Haptic *h) { (void)h; }
int SDL_HapticRumbleSupported(SDL_Haptic *h) { return h ? SDL_TRUE : SDL_FALSE; }
int SDL_HapticRumbleInit(SDL_Haptic *h) { return h ? 0 : -1; }
int SDL_HapticRumblePlay(SDL_Haptic *h, float strength, Uint32 ms) {
    if (!h) return -1;
    if (strength < 0) strength = 0; else if (strength > 1) strength = 1;
    const uint8_t v = (uint8_t)(strength * 255.0f);
    return SDL_GameControllerRumble(&s_p.gc, (Uint16)(v << 8), (Uint16)(v << 8), ms);
}
int SDL_HapticRumbleStop(SDL_Haptic *h) { (void)h; s_p.rumble_end = 0; pad_rumble(0, 0); return 0; }

/* raw joysticks: unused (the pad is always a game controller) */
SDL_Joystick *SDL_JoystickOpen(int i) { (void)i; return NULL; }
void SDL_JoystickClose(SDL_Joystick *j) { (void)j; }
int SDL_JoystickNumAxes(SDL_Joystick *j) { (void)j; return 0; }
int SDL_JoystickNumButtons(SDL_Joystick *j) { (void)j; return 0; }
Sint16 SDL_JoystickGetAxis(SDL_Joystick *j, int a) { (void)j; (void)a; return 0; }
Uint8 SDL_JoystickGetButton(SDL_Joystick *j, int b) { (void)j; (void)b; return 0; }
