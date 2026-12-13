/* Engine drivers: play the part of the engine's Java side. After JNI_OnLoad has registered the natives, call
 * them in the order the real Java code would (startup), then once per browser frame (render).
 *
 *  Unity (com/unity3d/player/UnityPlayer): initJni(context) -> nativeRecreateGfxState(0, surface)
 *      -> nativeResume() -> nativeFocusChanged(true); every frame: nativeRender().
 *  Cocos2d-x (org/cocos2dx/lib/Cocos2dxRenderer): nativeInit(w, h); every frame: nativeRender().
 *
 * Override arecomp_game_init / arecomp_game_frame (they are weak) for anything game-specific. */
#include <stdio.h>
#include <sys/stat.h>
#include "arecomp_rt.h"
#include "a64.h"

uint64_t arecomp_jni_native(const char *cls, const char *name);
uint64_t arecomp_jni_new_object(const char *cls);
uint64_t arecomp_jni_new_string(const char *s);
uint64_t arecomp_invoke_n(ARCtx *c, uint32_t addr, const uint64_t *a, int n);

#define UNITY "com/unity3d/player/UnityPlayer"
#define COCOS "org/cocos2dx/lib/Cocos2dxRenderer"
#define TITAN "com/supercell/titan/GameApp"
#define GAME_W 1280
#define GAME_H 720

static uint64_t g_env, g_thiz, g_render;
static int g_engine;     /* 0 none, 1 unity, 2 cocos */
static unsigned long g_frames;
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#else
#define EMSCRIPTEN_KEEPALIVE
#endif
static unsigned long g_arecomp_frames;
EMSCRIPTEN_KEEPALIVE unsigned long arecomp_frame_count(void) { return g_arecomp_frames; }
/* counted by the frame loop itself, so it also works when a mod replaces arecomp_game_frame */
void arecomp_frame_tick(void) { g_arecomp_frames++; }

/* ----------------------------------------------------------------- input + resize bridge (game-independent)
 * The page (shell.html) turns pointer/touch/mouse/key DOM events into calls to these exported functions. They run
 * on the page thread; the events queue into a small ring that the frame loop (a guest thread) drains and forwards
 * to whatever input natives the detected engine exposes. Nothing here is specific to one game — only the native
 * method names per engine are. Coordinates are already in surface (canvas) pixels. */
#include <pthread.h>
#include <string.h>
typedef struct { int kind, a, b, cc, d; } in_ev;     /* kind: 0 pointer, 1 key */
#define IN_RING 256
static in_ev g_in[IN_RING];
static volatile unsigned g_in_head, g_in_tail;       /* head = next write, tail = next read */
static pthread_mutex_t g_in_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int g_rz_w, g_rz_h, g_rz_pending;

static void in_push(int kind, int a, int b, int cc, int d) {
    pthread_mutex_lock(&g_in_lock);
    unsigned nh = (g_in_head + 1) % IN_RING;
    if (nh != g_in_tail) { g_in[g_in_head] = (in_ev){kind, a, b, cc, d}; g_in_head = nh; }  /* drop if full */
    pthread_mutex_unlock(&g_in_lock);
}
EMSCRIPTEN_KEEPALIVE void arecomp_input_pointer(int action, int x, int y, int id) { in_push(0, action, x, y, id); }
EMSCRIPTEN_KEEPALIVE void arecomp_input_key(int down, int keycode) { in_push(1, down, keycode, 0, 0); }
EMSCRIPTEN_KEEPALIVE void arecomp_resize(int w, int h) { g_rz_w = w; g_rz_h = h; g_rz_pending = 1; }
/* ---- Tilt. On Android, Gameloft's Java GameSensorMgr listens to the accelerometer once the engine calls
 * EnableMotion(true) and pushes every reading into the engine with the static native
 * GameSensorMgr.nativeAccelerator(x, y, z): raw SensorEvent.values in m/s^2, device axes, no swap or sign change
 * (the engine scales by 0.1 and mirrors x itself). The port has no Java, so the frame loop does that call
 * (arecomp_tilt_frame), with the reading the page sets from the A/D or arrow keys. Flat = 0, 0, 9.81. */
volatile float g_arecomp_tilt[3] = {0.0f, 0.0f, 9.81f};
volatile int g_arecomp_motion = -1;               /* -1 not told yet, 0 off, 1 on: EnableMotion, see shim_jni.c */
static volatile int g_tilt_from_page;            /* set once a page sends readings; until then a game mod may feed tilt */
EMSCRIPTEN_KEEPALIVE void arecomp_set_tilt(float x, float y, float z) {
    g_arecomp_tilt[0] = x; g_arecomp_tilt[1] = y; g_arecomp_tilt[2] = z; g_tilt_from_page = 1;
}
uint64_t arecomp_resolve_symbol(const char *name);
void arecomp_tilt_frame(ARCtx *c) {
    static uint64_t fn; static int looked;
    if (!looked) {
        looked = 1;
        fn = arecomp_resolve_symbol("Java_com_gameloft_android_ANMP_GloftDMHM_GameSensorMgr_nativeAccelerator");
        fprintf(stderr, "[sensor] GameSensorMgr.nativeAccelerator %s\n",
                fn ? "found: tilt is fed every frame (keys A/D or arrows)" : "not in this game: no tilt");
    }
    if (!fn || g_arecomp_motion == 0 || !g_tilt_from_page) return;   /* the game driver mod feeds keys / iPad tilt */     /* like Java: no readings after EnableMotion(false) */
    ar_setS(c, 0, g_arecomp_tilt[0]); ar_setS(c, 1, g_arecomp_tilt[1]); ar_setS(c, 2, g_arecomp_tilt[2]);
    uint64_t a[2] = {g_env, 0};                    /* (JNIEnv *, jclass) then x, y, z in s0..s2 */
    arecomp_invoke_n(c, (uint32_t)fn, a, 2);
}

static int in_pop(in_ev *e) {
    int got = 0;
    pthread_mutex_lock(&g_in_lock);
    if (g_in_tail != g_in_head) { *e = g_in[g_in_tail]; g_in_tail = (g_in_tail + 1) % IN_RING; got = 1; }
    pthread_mutex_unlock(&g_in_lock);
    return got;
}

/* For game-specific drivers (mods that override arecomp_game_frame): read the same queue. kind 0 = pointer
 * (a = action 0 down / 1 up / 3 move, b = x, cc = y, d = pointer id), kind 1 = key (a = down, b = DOM keyCode).
 * Returns 1 when an event was taken. */
int arecomp_input_pop(int *kind, int *a, int *b, int *cc, int *d) {
    in_ev e;
    if (!in_pop(&e)) return 0;
    *kind = e.kind; *a = e.a; *b = e.b; *cc = e.cc; *d = e.d;
    return 1;
}
/* Latest canvas size the page reported (pixels); returns 1 once per change. */
int arecomp_resize_take(int *w, int *h) {
    if (!g_rz_pending) return 0;
    g_rz_pending = 0; *w = g_rz_w; *h = g_rz_h;
    return 1;
}

static uint64_t g_touch, g_key, g_surf_changed, g_surface;   /* engine input natives, resolved in the driver */
static void input_dispatch(ARCtx *c) {
    in_ev e;
    while (in_pop(&e)) {
        static int nlog;
        if (nlog++ < 12) fprintf(stderr, "[input] dispatch %s a=%d x=%d y=%d id=%d (touch native %s)\n",
                                 e.kind ? "key" : "pointer", e.a, e.b, e.cc, e.d, g_touch ? "ok" : "MISSING");
        if (e.kind == 0 && g_touch) {           /* nOnTouchEvent(env, cls, action, x, y, pointerId) */
            uint64_t a[6] = {g_env, g_thiz, (uint64_t)(uint32_t)e.a, (uint64_t)(uint32_t)e.b,
                             (uint64_t)(uint32_t)e.cc, (uint64_t)(uint32_t)e.d};
            arecomp_invoke_n(c, (uint32_t)g_touch, a, 6);
        } else if (e.kind == 1 && g_key) {      /* nKeyUp/nKeyDown(env, cls, keycode) */
            uint64_t a[3] = {g_env, g_thiz, (uint64_t)(uint32_t)e.b};
            arecomp_invoke_n(c, (uint32_t)g_key, a, 3);
        }
    }
    if (g_rz_pending) {                          /* forward a canvas resize as a surface-changed callback */
        g_rz_pending = 0;
        if (g_surf_changed) {
            uint64_t a[5] = {g_env, g_thiz, g_surface, (uint64_t)(uint32_t)g_rz_w, (uint64_t)(uint32_t)g_rz_h};
            arecomp_invoke_n(c, (uint32_t)g_surf_changed, a, 5);
        }
        fprintf(stderr, "[input] canvas resized to %dx%d\n", g_rz_w, g_rz_h);
    }
}

static uint64_t call(ARCtx *c, const char *what, uint64_t fn, uint64_t a2, uint64_t a3) {
    if (!fn) { fprintf(stderr, "[driver] %s: not registered, skipped\n", what); return 0; }
    fprintf(stderr, "[driver] -> %s\n", what);
    arecomp_watchdog_begin(what);
    uint64_t r = arecomp_invoke(c, (uint32_t)fn, g_env, g_thiz, a2, a3);
    arecomp_watchdog_end();
    fprintf(stderr, "[driver] <- %s = 0x%llx\n", what, (unsigned long long)r);
    return r;
}

__attribute__((weak)) void arecomp_game_init(ARCtx *c) {
    g_env = arecomp_jni_env();
    if (arecomp_jni_native(UNITY, "initJni")) {
        g_engine = 1;
        g_thiz = arecomp_jni_new_object(UNITY);
        uint64_t activity = arecomp_jni_new_object("com/unity3d/player/UnityPlayerActivity");
        uint64_t surface = arecomp_jni_new_object("android/view/Surface");
        fprintf(stderr, "[driver] Unity detected: emulating UnityPlayer\n");
        /* Newer Unity (6.x) registers the render/lifecycle natives under a different class than initJni
         * (e.g. UnityPlayerForActivityOrService), so look them up by method name only (NULL class = any). */
        call(c, "initJni", arecomp_jni_native(UNITY, "initJni"), activity, 0);
        call(c, "nativeRecreateGfxState", arecomp_jni_native(NULL, "nativeRecreateGfxState"), 0, surface);
        call(c, "nativeResume", arecomp_jni_native(NULL, "nativeResume"), 0, 0);
        call(c, "nativeFocusChanged", arecomp_jni_native(NULL, "nativeFocusChanged"), 1, 0);
        g_render = arecomp_jni_native(NULL, "nativeRender");
        fprintf(stderr, "[driver] startup done; nativeRender every frame\n");
        return;
    }
    if (arecomp_jni_native(COCOS, "nativeInit")) {
        g_engine = 2;
        g_thiz = arecomp_jni_new_object(COCOS);
        fprintf(stderr, "[driver] Cocos2d-x detected\n");
        call(c, "nativeInit", arecomp_jni_native(COCOS, "nativeInit"), 1280, 720);
        g_render = arecomp_jni_native(COCOS, "nativeRender");
        return;
    }
    if (arecomp_jni_native(TITAN, "createGameMain")) {
        /* Supercell Titan (Brawl Stars, Clash...): GameApp.onCreate -> createGameMain(...) -> nOnCreate;
         * onStart -> nOnStart; onResume -> nOnResume, start(deeplink); SurfaceView callbacks; focus */
        g_engine = 3;
        g_thiz = arecomp_jni_new_object(TITAN);
        uint64_t activity = arecomp_jni_new_object(TITAN);
        uint64_t surface = arecomp_jni_new_object("android/view/Surface");
        uint64_t am = arecomp_jni_new_object("android/content/res/AssetManager");
        char data[256], cache[256];
        snprintf(data, sizeof data, "/data/data/%s", ARECOMP_PACKAGE);
        snprintf(cache, sizeof cache, "/data/data/%s/cache", ARECOMP_PACKAGE);
        fprintf(stderr, "[driver] Supercell Titan detected: emulating GameApp\n");
        mkdir(data, 0777); mkdir(cache, 0777);
        /* the 4th/5th arguments are GameApp.b(): a writable cache directory with >= 1 GB free and its free
         * space (the game keeps downloaded content there) */
        uint64_t a[12] = {g_env, g_thiz, am, arecomp_jni_new_string(data), arecomp_jni_new_string(cache),
                          arecomp_jni_new_string(cache), 4ull << 30, GAME_W, GAME_H, 320, 2, activity};
        fprintf(stderr, "[driver] -> createGameMain\n");
        arecomp_watchdog_begin("createGameMain");
        uint64_t r = arecomp_invoke_n(c, (uint32_t)arecomp_jni_native(TITAN, "createGameMain"), a, 12);
        arecomp_watchdog_end();
        fprintf(stderr, "[driver] <- createGameMain = 0x%llx\n", (unsigned long long)r);
        call(c, "nOnCreate", arecomp_jni_native(TITAN, "nOnCreate"), 0, 0);
        call(c, "nOnStart", arecomp_jni_native(TITAN, "nOnStart"), 0, 0);
        call(c, "nOnResume", arecomp_jni_native(TITAN, "nOnResume"), 0, 0);
        call(c, "start", arecomp_jni_native(TITAN, "start"), arecomp_jni_new_string(""), 0);
        call(c, "nOnSurfaceCreated", arecomp_jni_native(TITAN, "nOnSurfaceCreated"), surface, 0);
        uint64_t b[5] = {g_env, g_thiz, surface, GAME_W, GAME_H};
        fprintf(stderr, "[driver] -> nOnSurfaceChanged\n");
        arecomp_invoke_n(c, (uint32_t)arecomp_jni_native(TITAN, "nOnSurfaceChanged"), b, 5);
        call(c, "nOnWindowFocusChanged", arecomp_jni_native(TITAN, "nOnWindowFocusChanged"), 1, 0);
        g_touch = arecomp_jni_native(TITAN, "nOnTouchEvent");    /* (action,x,y,pointerId): down=0 up=1 move=3 */
        g_key = arecomp_jni_native(TITAN, "nKeyUp");
        g_surf_changed = arecomp_jni_native(TITAN, "nOnSurfaceChanged");
        g_surface = surface;
        fprintf(stderr, "[driver] Titan startup done (the game runs its own threads); input bridge active\n");
        return;
    }
    fprintf(stderr, "[driver] no known engine Java side found; only constructors + JNI_OnLoad were run\n");
}

__attribute__((weak)) void arecomp_game_frame(ARCtx *c) {
    input_dispatch(c);            /* deliver queued touch/key/resize to the engine, every engine (incl. Titan) */
    if (!g_render) return;
    if (g_frames == 0) {
        fprintf(stderr, "[driver] first frame (tracing the first call of every import until frame 5)\n");
        arecomp_trace_set(1);
    }
    uint64_t t0 = arecomp_counter();
    arecomp_watchdog_begin(g_frames ? "nativeRender" : "the first nativeRender");
    uint64_t r = arecomp_invoke(c, (uint32_t)g_render, g_env, g_thiz, 0, 0);
    arecomp_watchdog_end();
    g_frames++;
    if (g_frames <= 5 || g_frames == 60 || g_frames % 600 == 0)
        fprintf(stderr, "[driver] frame %lu done in %llu ms (nativeRender=%llu)\n", g_frames,
                (unsigned long long)((arecomp_counter() - t0) / 1000000), (unsigned long long)(r & 0xff));
    if (g_frames == 5) arecomp_trace_set(0);
    if (g_engine == 1 && !(r & 0xff) && g_frames > 1) {
        fprintf(stderr, "[driver] nativeRender returned false: Unity wants to quit\n");
        g_render = 0;
    }
}
