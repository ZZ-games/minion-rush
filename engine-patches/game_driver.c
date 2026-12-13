/* Gameloft in-house engine driver for Minion Rush (com.gameloft.android.ANMP.GloftDMHM).
 *
 * This file plays the part of the game's Java side (MainActivity + JNIBridge), written from the decompiled
 * bootstrap:
 *
 *   JNI_OnLoad        0x4e1f9c  GetEnv(vm, &env, JNI_VERSION_1_6), RegisterNatives, returns 0x10006.
 *   NativeInit        0x4e212c  NewGlobalRef's its argument, then starts the engine thread (0x5013e0).
 *   NativeSurfaceChanged 0x4e2164  (Surface, w, h): ANativeWindow_fromSurface -> engine window, then the size.
 *   NativeOnResume    0x4e2150  marks the engine resumed.
 *   NativeWindowFocusChanged 0x4e21bc  (bool).
 *   NativeOnTouch     0x4e21c8  (int action, int pointerId, float x, float y) -> lf_00501348 -> lf_0050137c, which
 *                               switches on the action: 0 = DOWN (lf_00529e68), 1 = MOVE (lf_00529eb0, forwards the
 *                               point), 2 = UP (lf_00529ecc). Gameloft's own codes, not Android's MotionEvent ones.
 *   NativeKeyAction   0x4e21d4  (int keycode, boolean down) with Android key codes (4 = BACK, 66 = ENTER).
 *
 * Input: the page (shell.html) queues pointer and key events in the runtime (game_hooks.c); every driver frame
 * drains them here. Touch goes straight to NativeOnTouch in canvas pixels, which is also the surface size the
 * engine is told, so taps land where they are drawn. The game is played with swipes, so keyboard arrows / WASD /
 * Space are turned into short synthetic swipes; Esc / Backspace / P is Android BACK (pause / back), Enter is ENTER. */
#include <stdio.h>
#include <stdlib.h>
#include <malloc.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include "arecomp_rt.h"
#include "a64.h"
#ifdef __EMSCRIPTEN__
#include <emscripten/html5.h>
#include <emscripten.h>
#else
#define EMSCRIPTEN_KEEPALIVE
#endif

uint64_t arecomp_jni_env(void);
uint64_t arecomp_jni_new_object(const char *cls);
uint64_t arecomp_invoke_n(ARCtx *c, uint32_t addr, const uint64_t *a, int n);
uint64_t arecomp_resolve_symbol(const char *name);
int arecomp_input_pop(int *kind, int *a, int *b, int *cc, int *d);
int arecomp_resize_take(int *w, int *h);

#define PKG    "com/gameloft/android/ANMP/GloftDMHM"
#define BRIDGE "Java_com_gameloft_android_ANMP_GloftDMHM_PackageUtils_JNIBridge_"

static uint64_t g_env, g_bridge, g_surface;
static uint64_t g_fn_touch, g_fn_key, g_fn_surface, g_fn_accel;
static unsigned long g_frames;
static int g_w = 1280, g_h = 720;

typedef struct {
    const char *label, *sym;
    int nargs;                 /* args after (env, thiz) */
    uint64_t args[3];
} step;

static void canvas_size(int *w, int *h) {
#ifdef __EMSCRIPTEN__
    int cw = 0, ch = 0;
    if (emscripten_get_canvas_element_size("#canvas", &cw, &ch) == 0 && cw > 16 && ch > 16) { *w = cw; *h = ch; }
#endif
}

void arecomp_game_init(ARCtx *c) {
    /* On Android the process cwd is the app's files dir; the engine opens GameOptions.json & co relatively. */
    mkdir("/persist", 0755);
    mkdir("/persist/files", 0755);
    if (chdir("/persist/files") == 0) fprintf(stderr, "[glft] cwd -> /persist/files\n");
    else fprintf(stderr, "[glft] cwd -> /persist/files FAILED\n");

    g_env = arecomp_jni_env();
    g_bridge = arecomp_jni_new_object(PKG "/PackageUtils/JNIBridge");
    g_surface = arecomp_jni_new_object("android/view/Surface");
    canvas_size(&g_w, &g_h);
    int rw, rh;
    if (arecomp_resize_take(&rw, &rh) && rw > 16 && rh > 16) { g_w = rw; g_h = rh; }
    fprintf(stderr, "[glft] surface %dx%d\n", g_w, g_h);

    /* JNIBridge.SetConnectionType(int) is `adrp x8; str w2, [x8]` into this global; Java calls it at startup and on
     * every network change. Nothing on the web side does, so the engine stayed at "connection type not set" and
     * the first-run server step waited forever. 1 matches GetConnectionType's Wi-Fi answer. */
    { const char *e = getenv("ARECOMP_CONNTYPE"); int32_t ct = e ? atoi(e) : 1;
      memcpy(G2H(0x1d07000ull), &ct, 4);   /* .so 0x1c07000 + image base 0x100000 */ fprintf(stderr, "[glft] connection type %d\n", ct); }

    step seq[] = {
        {"NativeInit", BRIDGE "NativeInit", 1, {g_surface}},
        {"NativeSurfaceChanged", BRIDGE "NativeSurfaceChanged", 3, {g_surface, (uint64_t)g_w, (uint64_t)g_h}},
        {"NativeOnResume", BRIDGE "NativeOnResume", 0, {0}},
        {"NativeWindowFocusChanged", BRIDGE "NativeWindowFocusChanged", 1, {1}},
    };
    for (unsigned i = 0; i < sizeof seq / sizeof seq[0]; i++) {
        uint64_t fn = arecomp_resolve_symbol(seq[i].sym);
        if (!fn) { fprintf(stderr, "[glft] %s: no export named %s\n", seq[i].label, seq[i].sym); continue; }
        uint64_t a[5] = {g_env, g_bridge, seq[i].args[0], seq[i].args[1], seq[i].args[2]};
        fprintf(stderr, "[glft] -> %s(0x%llx, 0x%llx, 0x%llx)\n", seq[i].label,
                (unsigned long long)a[2], (unsigned long long)a[3], (unsigned long long)a[4]);
        uint64_t r = arecomp_invoke_n(c, (uint32_t)fn, a, 2 + seq[i].nargs);
        fprintf(stderr, "[glft] <- %s = 0x%llx\n", seq[i].label, (unsigned long long)r);
    }
    g_fn_touch = arecomp_resolve_symbol(BRIDGE "NativeOnTouch");
    g_fn_accel = arecomp_resolve_symbol("Java_" "com_gameloft_android_ANMP_GloftDMHM" "_GameSensorMgr_nativeAccelerator");
    g_fn_key = arecomp_resolve_symbol(BRIDGE "NativeKeyAction");
    g_fn_surface = arecomp_resolve_symbol(BRIDGE "NativeSurfaceChanged");
    fprintf(stderr, "[glft] input: touch %s, keys %s\n", g_fn_touch ? "ok" : "MISSING", g_fn_key ? "ok" : "MISSING");
}

/* ------------------------------------------------------------------ input */
static int g_down_count;                 /* fingers currently down (real touches) */
static int g_ids[10];                    /* DOM pointer id -> slot */
static int g_ids_used[10];

static int slot_for(int dom_id, int alloc) {
    for (int i = 0; i < 10; i++) if (g_ids_used[i] && g_ids[i] == dom_id) return i;
    if (!alloc) return -1;
    for (int i = 0; i < 10; i++) if (!g_ids_used[i]) { g_ids_used[i] = 1; g_ids[i] = dom_id; return i; }
    return -1;
}

static void touch(ARCtx *c, int action, int id, float x, float y) {
    if (!g_fn_touch) return;
    if (x < 0) x = 0; if (y < 0) y = 0;
    if (x > g_w - 1) x = (float)(g_w - 1); if (y > g_h - 1) y = (float)(g_h - 1);
    uint64_t a[4] = {g_env, g_bridge, (uint64_t)(uint32_t)action, (uint64_t)(uint32_t)id};
    ar_setS(c, 0, x);
    ar_setS(c, 1, y);
    arecomp_invoke_n(c, (uint32_t)g_fn_touch, a, 4);
}

static void key(ARCtx *c, int android_code, int down) {
    if (!g_fn_key) return;
    uint64_t a[4] = {g_env, g_bridge, (uint64_t)(uint32_t)android_code, (uint64_t)(down ? 1 : 0)};
    arecomp_invoke_n(c, (uint32_t)g_fn_key, a, 4);
}

/* synthetic swipe from the keyboard: down, 3 moves, up -- one step per driver frame */
static struct { int active, step; float x0, y0, dx, dy; } g_sw;
#define SWIPE_ID 9
enum { T_DOWN = 0, T_MOVE = 1, T_UP = 2 };
static int g_sw_queue[8], g_sw_qn;
static int g_key_l, g_key_r;      /* 0 left, 1 right, 2 up, 3 down */

static void swipe_start(int dir) {
    float len = (g_w < g_h ? g_w : g_h) * 0.22f;
    g_sw.active = 1; g_sw.step = 0;
    g_sw.x0 = g_w * 0.5f; g_sw.y0 = g_h * 0.55f;
    g_sw.dx = dir == 0 ? -len : dir == 1 ? len : 0;
    g_sw.dy = dir == 2 ? -len : dir == 3 ? len : 0;
}

static void swipe_tick(ARCtx *c) {
    if (!g_sw.active) {
        if (!g_sw_qn || g_down_count) return;
        int d = g_sw_queue[0];
        memmove(g_sw_queue, g_sw_queue + 1, sizeof(int) * (size_t)--g_sw_qn);
        swipe_start(d);
    }
    int s = g_sw.step++;
    if (s == 0) touch(c, T_DOWN, SWIPE_ID, g_sw.x0, g_sw.y0);
    else if (s <= 3) touch(c, T_MOVE, SWIPE_ID, g_sw.x0 + g_sw.dx * s / 3.0f, g_sw.y0 + g_sw.dy * s / 3.0f);
    else { touch(c, T_UP, SWIPE_ID, g_sw.x0 + g_sw.dx, g_sw.y0 + g_sw.dy); g_sw.active = 0; }
}

static void on_key(ARCtx *c, int down, int dom) {
    int dir = -1;
    switch (dom) {
    case 37: case 65: dir = 0; break;               /* Left / A */
    case 39: case 68: dir = 1; break;               /* Right / D */
    case 38: case 87: case 32: dir = 2; break;      /* Up / W / Space: jump */
    case 40: case 83: dir = 3; break;               /* Down / S: slide */
    case 27: case 8: case 80: key(c, 4, down); return;     /* Esc / Backspace / P -> BACK */
    case 13: key(c, 66, down); return;                     /* Enter */
    default: return;
    }
    if (dir == 0) g_key_l = down; else if (dir == 1) g_key_r = down;
    if (down && g_sw_qn < 8) g_sw_queue[g_sw_qn++] = dir;
}

/* ------------------------------------------------------------------ tilt (accelerometer)
 * Some sections ("Tilt the device left and right") steer with the accelerometer. The game reads it through
 * GameSensorMgr.nativeAccelerator(x, y, z) (0x5007f8 -> lf_004fe56c, floats in s0..s2, m/s^2), which Java calls
 * from its sensor listener. Here the tilt comes from, in order: held Left/Right (A/D) keys, a finger dragged
 * sideways, or the iPad's own tilt (deviceorientation, sent by the page through arecomp_set_dev_tilt). -1 left .. 1 right.
 * The runtime's three-axis arecomp_set_tilt (game_hooks.c) stays for pages that send raw readings; it only feeds the
 * game once a page has called it, so it does not overwrite this. */
static float g_dev_tilt, g_kt, g_touch_tilt;
static int g_tp_slot = -1; static float g_tp_x0;
EMSCRIPTEN_KEEPALIVE void arecomp_set_dev_tilt(float t) { g_dev_tilt = t < -1 ? -1 : t > 1 ? 1 : t; }

static void tilt_frame(ARCtx *c) {
    if (!g_fn_accel) return;
    float want = (float)(g_key_r - g_key_l);
    g_kt += (want - g_kt) * 0.25f;                        /* keys ease in and out like a tilted device */
    float t = g_kt;
    if (want == 0 && g_touch_tilt != 0) t = g_touch_tilt;
    if (want == 0 && g_touch_tilt == 0 && g_dev_tilt != 0) t = g_dev_tilt;
    if (t < -1) t = -1; if (t > 1) t = 1;
    static int axis = -1, sign = 1;
    /* The game asks for the screen rotation when a tilt section starts (lf_00aafc1c); the port answers 0, which the
     * game takes as a phone turned sideways (90 degrees), so side-to-side tilt is read from the sensor's Y axis, and
     * for a landscape phone tilting right raises +Y. X (the old default) did nothing in tilt sections.
     * ?ar.tilt_axis=x / x- / y+ / y- overrides it. */
    if (axis < 0) { const char *e = getenv("ARECOMP_TILT_AXIS"); axis = e ? (e[0] != 'x') : 1;
                    sign = e ? ((strchr(e, '-') || e[0] == 'y' && !strchr(e, '+')) ? -1 : 1) : -1; }
    const float G = 9.81f, A = 0.6f;                      /* full tilt = about 37 degrees */
    float side = -sign * t * G * A, z = G * 0.8f;
    uint64_t a[2] = {g_env, 0};
    ar_setS(c, 0, axis ? 0.0f : side);
    ar_setS(c, 1, axis ? side : 0.0f);
    ar_setS(c, 2, z);
    arecomp_invoke_n(c, (uint32_t)g_fn_accel, a, 2);
    {   /* motion object (lf_00aaf7e4): +12/+13/+180 enable it, +182 makes it read a stored vector instead of the sensor */
        uint64_t mo = 0; memcpy(&mo, G2H(0x1d3afd0ull), 8);
        static uint32_t lastf = 0xffffffff;
        if (mo) { const uint8_t *m = (const uint8_t *)G2H(mo);
            uint32_t f = (uint32_t)m[12] | (uint32_t)m[13] << 8 | (uint32_t)m[180] << 16 | (uint32_t)m[182] << 24;
            if (f != lastf) { uint64_t fp = 0; memcpy(&fp, G2H(0x1d065a8ull), 8); float fv[3] = {0, 0, 0};
                if (fp) memcpy(fv, G2H(fp), 12);
                fprintf(stderr, "[tilt] motion flags 12=%d 13=%d 180=%d 182=%d obj=%llx stored=%llx (%.2f %.2f %.2f)\n",
                        m[12], m[13], m[180], m[182], (unsigned long long)mo, (unsigned long long)fp, fv[0], fv[1], fv[2]);
                lastf = f; } }
    }
    static float last; if ((t > 0.5f) != (last > 0.5f) || (t < -0.5f) != (last < -0.5f)) {
        float st[3]; memcpy(st, G2H(0x1d19dc4ull), 12);     /* guest address lf_004fe56c stores to */
        fprintf(stderr, "[tilt] %.2f -> game accel %.2f %.2f %.2f\n", t, st[0], st[1], st[2]); }
    last = t;
}

static void input_frame(ARCtx *c) {
    int w, h;
    if (arecomp_resize_take(&w, &h) && w > 16 && h > 16 && (w != g_w || h != g_h)) {
        g_w = w; g_h = h;
        if (g_fn_surface) {
            uint64_t a[5] = {g_env, g_bridge, g_surface, (uint64_t)w, (uint64_t)h};
            arecomp_invoke_n(c, (uint32_t)g_fn_surface, a, 5);
        }
        fprintf(stderr, "[input] surface resized to %dx%d\n", w, h);
    }
    int kind, a, b, cc, d, n = 0;
    while (n++ < 64 && arecomp_input_pop(&kind, &a, &b, &cc, &d)) {
        static int nlog;
        if (nlog++ < 16) fprintf(stderr, "[input] %s a=%d %d,%d id=%d\n", kind ? "key" : "pointer", a, b, cc, d);
        if (kind == 1) { on_key(c, a, b); continue; }
        if (a == 0) {                                   /* down */
            int s = slot_for(d, 1);
            if (s < 0) continue;
            touch(c, T_DOWN, s, (float)b, (float)cc);
            if (g_tp_slot < 0) { g_tp_slot = s; g_tp_x0 = (float)b; }
            g_down_count++;
        } else if (a == 1) {                            /* up / cancel */
            int s = slot_for(d, 0);
            if (s < 0) continue;
            g_down_count = g_down_count > 0 ? g_down_count - 1 : 0;
            touch(c, T_UP, s, (float)b, (float)cc);
            if (s == g_tp_slot) { g_tp_slot = -1; g_touch_tilt = 0; }
            g_ids_used[s] = 0;
        } else {                                        /* move */
            int s = slot_for(d, 0);
            if (s >= 0) touch(c, T_MOVE, s, (float)b, (float)cc);
            if (s >= 0 && s == g_tp_slot) { float t = ((float)b - g_tp_x0) / (g_w * 0.12f);
                                            g_touch_tilt = t < -1 ? -1 : t > 1 ? 1 : t; }
        }
    }
    swipe_tick(c);
    tilt_frame(c);
}

/* ------------------------------------------------------------------ offline first run
 * After the language screen the game sits in GS_Regulation (vtable 0x1c39078, Update lf_0079a914), which moves on
 * to GS_Loading once RegulationMgr::IsDone (lf_00726a0c) is true. RegulationMgr::Update (lf_00726ac0) runs a queue
 * of jobs that talk to Gameloft's compliancy servers (privacy/consent/ads config); offline each job waits forever
 * and keeps the "Please wait for the server to respond" popup on screen -- on a real phone too. The port plays
 * offline, so the manager never starts a job and always reports done: the game's path for a player whose consent
 * is already settled. */
void lf_00726ac0(ARCtx *c) {               /* RegulationMgr::Update */
    static int said;
    if (!said++) fprintf(stderr, "[glft] regulation (online consent) skipped: offline play\n");
    (void)c;
}
void lf_00726a0c(ARCtx *c) { c->x[0] = 1; }   /* RegulationMgr::IsDone */


void arecomp_game_frame(ARCtx *c) {
    input_frame(c);
    if (++g_frames % 600 == 0) {
        { struct mallinfo mi = mallinfo();
          extern size_t ar_guest_heap_used(void), ar_guest_heap_size(void);
          fprintf(stderr, "[glft] %lu driver frames | guest heap %u of %u MB, host heap %d MB (free %d)\n", g_frames,
                  (unsigned)(ar_guest_heap_used() >> 20), (unsigned)(ar_guest_heap_size() >> 20),
                  (int)(mi.uordblks >> 20), (int)(mi.fordblks >> 20));
          extern uint64_t ar_small_map_bytes, ar_small_map_count;
          fprintf(stderr, "[glft]   malloc-backed maps: %llu MB in %llu maps\n",
                  (unsigned long long)(ar_small_map_bytes >> 20), (unsigned long long)ar_small_map_count); }
        { void arecomp_print_threads(void);
          if (getenv("ARECOMP_THREADLOG") || g_frames == 3000 || g_frames == 6000) arecomp_print_threads(); }
        arecomp_glstat_report(g_frames);           /* prints only when the GL meter is enabled */
    }
}
