/* Browser entry point: load image -> resolve imports -> constructors -> JNI_OnLoad -> frame loop. */
#include <stdio.h>
#include <stdlib.h>
#include "arecomp_rt.h"
void arecomp_frame_tick(void);
void arecomp_tilt_frame(ARCtx *c);     /* game_hooks.c: hands the page's tilt to the engine */
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#include <emscripten/html5.h>
#ifndef ARECOMP_HEADLESS
#include <GLES3/gl3.h>                 /* context diagnostics: prove the browser gave us a real WebGL2 context */
#endif
#else
#define EMSCRIPTEN_KEEPALIVE
#endif

static ARCtx g_ctx;
#if defined(__EMSCRIPTEN__) && !defined(ARECOMP_HEADLESS)
EMSCRIPTEN_WEBGL_CONTEXT_HANDLE arecomp_gl_ctx;   /* made current on guest render threads by eglMakeCurrent */
#endif

#if defined(__EMSCRIPTEN__) && !defined(ARECOMP_HEADLESS) && !defined(ARECOMP_THREADS)
static void frame(void) { arecomp_frame_tick(); arecomp_game_frame(&g_ctx); arecomp_mods_run_frame(&g_ctx); arecomp_tilt_frame(&g_ctx); }
#endif

#if defined(__EMSCRIPTEN__) && !defined(ARECOMP_HEADLESS)
/* Create the WebGL context on the CALLING thread. With threads + OffscreenCanvas the canvas is transferred to
 * the guest's render thread, so the context is created there (lazily, from eglMakeCurrent) and its GL calls run
 * on that thread directly instead of hopping to the page thread. Without OffscreenCanvas the same call is proxied
 * to the page thread by Emscripten, which still works, just slower. */
EMSCRIPTEN_WEBGL_CONTEXT_HANDLE arecomp_gl_create(void) {
    if (arecomp_gl_ctx) return arecomp_gl_ctx;
    EmscriptenWebGLContextAttributes a;
    emscripten_webgl_init_context_attributes(&a);
    a.majorVersion = 2; a.alpha = 0; a.depth = 1; a.stencil = 1; a.antialias = 0;
#ifdef ARECOMP_THREADS
    a.explicitSwapControl = 1;                     /* present only at eglSwapBuffers (commit_frame) */
    /* the guest renders from its own threads; its GL calls reach this context through the page thread */
    a.proxyContextToMainThread = EMSCRIPTEN_WEBGL_CONTEXT_PROXY_ALWAYS;
#endif
    EMSCRIPTEN_WEBGL_CONTEXT_HANDLE ctx = emscripten_webgl_create_context("#canvas", &a);
    if (!ctx) { fprintf(stderr, "[gfx] WebGL2 context creation FAILED (no WebGL2 in this browser?)\n"); return 0; }
    arecomp_gl_ctx = ctx;
    if (emscripten_webgl_make_context_current(ctx) != EMSCRIPTEN_RESULT_SUCCESS)
        fprintf(stderr, "[gfx] WebGL2 context created but could not be made current\n");
    else {
        int dw = 0, dh = 0;
        emscripten_webgl_get_drawing_buffer_size(ctx, &dw, &dh);
        fprintf(stderr, "[gfx] WebGL2 context current: version \"%s\", renderer \"%s\", drawing buffer %dx%d%s\n",
                (const char *)glGetString(GL_VERSION), (const char *)glGetString(GL_RENDERER), dw, dh,
                a.proxyContextToMainThread != EMSCRIPTEN_WEBGL_CONTEXT_PROXY_DISALLOW
                    ? " (guest threads proxy here)" : "");
    }
    return ctx;
}
#endif
static void create_gl(void) {
#if defined(__EMSCRIPTEN__) && !defined(ARECOMP_HEADLESS)
    arecomp_gl_create();                           /* context on the page thread up front; guest threads proxy to it */
#endif
}

static void guest_boot(void) {
    if (arecomp_load_image() != 0) return;
    arecomp_resolve_imports();
    arecomp_ctx_init(&g_ctx);
#ifdef ARECOMP_THREADS
    arecomp_thread_register(&g_ctx);
#endif
    if (ARECOMP_DT_INIT) arecomp_invoke(&g_ctx, ARECOMP_DT_INIT, 0, 0, 0, 0);
    for (uint32_t i = 0; i < ARECOMP_N_INIT; i++)
        arecomp_invoke(&g_ctx, ARECOMP_INIT_ARRAY[i], 0, 0, 0, 0);
    if (ARECOMP_JNI_ONLOAD) {
        uint64_t ver = arecomp_invoke(&g_ctx, ARECOMP_JNI_ONLOAD, arecomp_jni_vm(), 0, 0, 0);
        fprintf(stderr, "[arecomp] JNI_OnLoad returned 0x%llx\n", (unsigned long long)ver);
    }
    arecomp_mods_run_init(&g_ctx);
    arecomp_game_init(&g_ctx);
}

#if defined(ARECOMP_THREADS) && defined(__EMSCRIPTEN__) && !defined(ARECOMP_HEADLESS)
#include <pthread.h>
#include <emscripten/threading.h>
/* The guest's "main" (Unity's UnityMain thread) is a pthread: it may block waiting for its own worker threads,
 * which the browser's main thread must never do. The browser thread only owns WebGL and the file system and
 * runs the GL calls the guest threads send it. */
static void *guest_main(void *u) {
    (void)u;
    guest_boot();
    arecomp_thread_register(&g_ctx);
    double next = emscripten_get_now();
    for (;;) {
        arecomp_frame_tick();
        arecomp_game_frame(&g_ctx);
        arecomp_mods_run_frame(&g_ctx);
        arecomp_tilt_frame(&g_ctx);
        next += 1000.0 / 60.0;
        double now = emscripten_get_now();
        if (next > now) emscripten_thread_sleep(next - now); else next = now;
    }
    return 0;
}
#endif

EMSCRIPTEN_KEEPALIVE void arecomp_start(void) {
    create_gl();
#if defined(ARECOMP_THREADS) && defined(__EMSCRIPTEN__) && !defined(ARECOMP_HEADLESS)
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 16u << 20);       /* host stack for deeply nested lifted calls */
    pthread_t t;
    if (pthread_create(&t, &a, guest_main, 0)) fprintf(stderr, "[arecomp] could not start the guest thread\n");
    fprintf(stderr, "[arecomp] threads enabled: the game runs in a worker, WebGL stays on the page\n");
    emscripten_runtime_keepalive_push();
#else
    guest_boot();
#if defined(__EMSCRIPTEN__) && !defined(ARECOMP_HEADLESS)
    emscripten_set_main_loop(frame, 0, 0);
#else
    /* headless (tests): ARECOMP_FRAMES=n runs n frames synchronously */
#ifdef __EMSCRIPTEN__
    int n = EM_ASM_INT({ return (typeof process !== 'undefined' && Number(process.env.ARECOMP_FRAMES)) || 0; });
#else
    const char *nf = getenv("ARECOMP_FRAMES"); int n = nf ? atoi(nf) : 0;
#endif
    for (int i = 0; i < n; i++) { arecomp_game_frame(&g_ctx); arecomp_mods_run_frame(&g_ctx); }
#endif
#endif
}

#if defined(__EMSCRIPTEN__) && !defined(ARECOMP_IDBFS) && !defined(ARECOMP_HEADLESS)
extern void ar_save_boot(void);
#endif
#ifndef ARECOMP_NO_MAIN
int main(void) {
#if defined(__EMSCRIPTEN__) && defined(ARECOMP_IDBFS)
    /* persistent save data under /persist (IndexedDB); start only after it has been loaded */
    EM_ASM({
        FS.mkdir('/persist'); FS.mount(IDBFS, {}, '/persist');
        FS.syncfs(true, function (err) { if (err) console.error(err); ccall('arecomp_start', 'void', [], []); });
    });
    emscripten_runtime_keepalive_push();
#elif defined(__EMSCRIPTEN__) && !defined(ARECOMP_HEADLESS)
    /* Saves: files the game writes (tracked by the open/fopen shims, see arecomp_save_track) are mirrored into an
     * IndexedDB-backed /save tree every few seconds and when the tab is hidden, and copied back before the game
     * starts. Only the game's own files go there, not the asset cache under /persist/files. */
    ar_save_boot();                                   /* web/saves.js: restore, then arecomp_start */
    emscripten_runtime_keepalive_push();
#else
    arecomp_start();
#endif
    return 0;
}
#endif
