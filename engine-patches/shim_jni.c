/* Fake Java world for JNI. JNIEnv / JavaVM are real function tables whose slots are pseudo-addresses in the JNI
 * window; calling one lands in arecomp_jni_dispatch(slot). Slot numbers follow JNINativeInterface / JNIInvokeInterface.
 *
 * Java objects are small host structs (jobj); the handle the guest sees is their address. Strings, arrays, classes,
 * direct buffers and "opaque" objects of any class are supported. Methods/fields are resolved by name: a table of
 * answers covers what engines typically ask Java for (package name, APK path, directories, display metrics,
 * Build.*); anything else returns a sensible default (0 / "" / a new object of the declared return class) and is
 * logged once, so the log doubles as a to-do list of Java calls the game makes. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include "arecomp_rt.h"
#include "a64.h"

#ifndef ARECOMP_PACKAGE
#define ARECOMP_PACKAGE "com.androidrecomp.game"
#endif
#ifndef ARECOMP_APK_PATH
#define ARECOMP_APK_PATH "/data/app/base.apk"
#endif
#define SCREEN_W 1280
#define SCREEN_H 720

#define JNI_SLOTS 240
#define VM_SLOTS 8
#define JOBJ_MAGIC 0x4A4F424Au
#define JMID_MAGIC 0x4A4D4944u

enum { K_OBJ, K_CLASS, K_STRING, K_ARRAY, K_BUFFER };
typedef struct jobj {
    uint32_t magic;
    int kind;
    char *cls;          /* class name, slash form ("java/lang/String") */
    char *str;          /* K_STRING: UTF-8 value; K_OBJ: optional payload (e.g. java/io/File path) */
    int len, esz;       /* K_ARRAY: element count / size; K_STRING: byte length */
    uint8_t *data;      /* K_ARRAY elements (object arrays hold 8-byte guest handles) */
    uint64_t addr, cap; /* K_BUFFER */
} jobj;
typedef struct { uint32_t magic; char *cls, *name, *sig; int is_static; } jmid;

static uint64_t g_env, g_vm;

static void wr_ptr(void *where, uint64_t v) {
    if (ARECOMP_IS64) memcpy(where, &v, 8); else { uint32_t t = (uint32_t)v; memcpy(where, &t, 4); }
}
static uint64_t make_table(uint32_t first_slot, uint32_t nslots) {
    size_t w = ARECOMP_IS64 ? 8 : 4;
    uint8_t *tab = calloc(nslots, w);
    for (uint32_t i = 0; i < nslots; i++) wr_ptr(tab + i * w, ARECOMP_JNI_BASE + (first_slot + i) * 4u);
    uint8_t *obj = calloc(1, w);
    wr_ptr(obj, H2G(tab));
    return H2G(obj);
}
uint64_t arecomp_jni_env(void) { if (!g_env) g_env = make_table(0, JNI_SLOTS); return g_env; }
uint64_t arecomp_jni_vm(void)  { if (!g_vm) g_vm = make_table(ARECOMP_JNI_VM_SLOT0, VM_SLOTS); return g_vm; }

/* ------------------------------------------------------------------ objects */
static jobj *J(uint64_t h) {
    jobj *o = (jobj *)G2H(h);
    return (h && o->magic == JOBJ_MAGIC) ? o : NULL;
}
static jmid *M(uint64_t h) {
    jmid *m = (jmid *)G2H(h);
    return (h && m->magic == JMID_MAGIC) ? m : NULL;
}
static uint64_t new_obj(int kind, const char *cls) {
    jobj *o = calloc(1, sizeof *o);
    o->magic = JOBJ_MAGIC; o->kind = kind; o->cls = strdup(cls ? cls : "java/lang/Object");
    return H2G(o);
}
uint64_t arecomp_jni_new_object(const char *cls) { return new_obj(K_OBJ, cls); }
static uint64_t new_string(const char *s);
uint64_t arecomp_jni_new_string(const char *s) { return new_string(s); }
static uint64_t new_string(const char *s) {
    uint64_t h = new_obj(K_STRING, "java/lang/String");
    jobj *o = J(h);
    o->str = strdup(s ? s : ""); o->len = (int)strlen(o->str);
    return h;
}
static uint64_t new_file(const char *path) {
    uint64_t h = new_obj(K_OBJ, "java/io/File");
    J(h)->str = strdup(path);
    return h;
}
static uint64_t new_array(const char *cls, int len, int esz) {
    uint64_t h = new_obj(K_ARRAY, cls);
    jobj *o = J(h);
    o->len = len < 0 ? 0 : len; o->esz = esz; o->data = calloc((size_t)(o->len ? o->len : 1), (size_t)esz);
    return h;
}
static uint64_t g_classes[256]; static int g_nclasses;
static uint64_t find_class(const char *name) {
    for (int i = 0; i < g_nclasses; i++) if (!strcmp(J(g_classes[i])->cls, name)) return g_classes[i];
    uint64_t h = new_obj(K_CLASS, name);
    if (g_nclasses < 256) g_classes[g_nclasses++] = h;
    return h;
}
static const char *str_of(uint64_t h) { jobj *o = J(h); return o && o->str ? o->str : NULL; }

/* ------------------------------------------------------------------ registered natives */
typedef struct { char *cls, *name, *sig; uint64_t fn; } jnative;
static jnative g_natives[1024]; static int g_nnatives;
uint64_t arecomp_jni_native(const char *cls, const char *name) {
    for (int i = 0; i < g_nnatives; i++)
        if (!strcmp(g_natives[i].name, name) && (!cls || !strcmp(g_natives[i].cls, cls))) return g_natives[i].fn;
    return 0;
}

/* ------------------------------------------------------------------ logging Java calls once */
static int seen_once(const char *a, const char *b, const char *c3) {
    static uint32_t seen[4096];
    uint32_t h = 2166136261u;
    for (const char *s = a; s && *s; s++) h = (h ^ (uint8_t)*s) * 16777619u;
    for (const char *s = b; s && *s; s++) h = (h ^ (uint8_t)*s) * 16777619u;
    for (const char *s = c3; s && *s; s++) h = (h ^ (uint8_t)*s) * 16777619u;
    h |= 1;
    for (int i = 0; i < 4096; i++) {
        uint32_t k = (h + (uint32_t)i) & 4095;
        if (seen[k] == h) return 0;
        if (!seen[k]) { seen[k] = h; return 1; }
    }
    return 0;
}

/* ------------------------------------------------------------------ answers */
typedef struct { int is_float; uint64_t i; double d; } jval;
static jval JI(uint64_t v) { jval r = {0, v, 0}; return r; }
static jval JF(double d) { jval r = {1, 0, d}; return r; }

static const char *ret_class(const char *sig, char *buf, size_t n) {  /* "(..)Ljava/io/File;" -> "java/io/File" */
    const char *r = sig ? strchr(sig, ')') : NULL;
    if (!r) return "java/lang/Object";
    r++;
    if (*r == 'L') { const char *e = strchr(r, ';'); size_t l = e ? (size_t)(e - r - 1) : strlen(r + 1);
                     if (l >= n) l = n - 1; memcpy(buf, r + 1, l); buf[l] = 0; return buf; }
    return r;      /* "[..." array or primitive */
}
static char ret_kind(const char *sig) { const char *r = sig ? strchr(sig, ')') : NULL; return r ? r[1] : 'V'; }

/* manifest values; the build writes the real ones in generated/app_info.c */
__attribute__((weak)) const int arecomp_version_code = 1;
__attribute__((weak)) const char arecomp_version_name[] = "1.0";

static const char *dir_for(const char *name) {
    if (!strcmp(name, "getFilesDir")) return "/persist/files";
    if (!strcmp(name, "getCacheDir") || !strcmp(name, "getCodeCacheDir")) return "/persist/cache";
    if (!strcmp(name, "getNoBackupFilesDir") || !strcmp(name, "getDataDir")) return "/persist";
    if (!strcmp(name, "getExternalFilesDir")) return "/persist/external";
    if (!strcmp(name, "getExternalCacheDir")) return "/persist/external-cache";
    if (!strcmp(name, "getObbDir")) return "/sdcard/Android/obb/" ARECOMP_PACKAGE;
    if (!strcmp(name, "getExternalStorageDirectory")) return "/sdcard";
    return NULL;
}

static jval java_call(uint64_t self, jmid *m, uint64_t arg0) {
    const char *name = m ? m->name : "?", *sig = m ? m->sig : "()V";
    jobj *o = J(self);
    char rk = ret_kind(sig);
    const char *d;
    /* Gameloft's own Activity API (the names come from the engine's JNI registration table at 0x12ea83f):
     * before these existed the engine got an empty string and resolved its data files against the cwd. */
    if (!strcmp(name, "RetrieveDataPath") || !strcmp(name, "RetrieveSavePath")) return JI(new_string("/persist/files"));
    if (!strcmp(name, "RetrieveTempPath")) return JI(new_string("/persist/cache"));
    if (!strcmp(name, "RetrieveSDCardPath")) return JI(new_string("/sdcard"));
    if (!strcmp(name, "RetrieveObbPath")) return JI(new_string("/sdcard/Android/obb/" ARECOMP_PACKAGE));
    if (!strcmp(name, "RetrieveNativeLibraryPath")) return JI(new_string("/data/app/" ARECOMP_PACKAGE "/lib/arm64"));
    if (!strcmp(name, "getPackageName")) return JI(new_string(ARECOMP_PACKAGE));
    if (!strcmp(name, "isSignatureValid") || !strcmp(name, "isNativeLibraryLoaded")) return JI(1);
    if (!strcmp(name, "getLongVersionCode")) return JI((uint64_t)(int64_t)arecomp_version_code);
    if (!strcmp(name, "getPackageCodePath") || !strcmp(name, "getPackageResourcePath")) return JI(new_string(ARECOMP_APK_PATH));
    if ((d = dir_for(name))) return JI(new_file(d));
    if (!strcmp(name, "getObbDirs") || !strcmp(name, "getExternalFilesDirs")) {
        uint64_t a = new_array("[Ljava/io/File;", 1, 8);
        uint64_t f = new_file(name[3] == 'O' ? "/sdcard/Android/obb/" ARECOMP_PACKAGE : "/persist/external");
        memcpy(J(a)->data, &f, 8); return JI(a);
    }
    if (o && o->str && rk == 'L' && (!strcmp(name, "getPath") || !strcmp(name, "getAbsolutePath") ||
                                     !strcmp(name, "getCanonicalPath") || !strcmp(name, "toString")))
        return JI(o->kind == K_STRING ? self : new_string(o->str));
    if (!strcmp(name, "exists") || !strcmp(name, "mkdirs") || !strcmp(name, "isDirectory") || !strcmp(name, "canRead") ||
        !strcmp(name, "hasWindowFocus") || !strcmp(name, "isHardwareAccelerated"))
        return JI(1);
    if (!strcmp(name, "equals")) { const char *a = str_of(self), *b = str_of(arg0); return JI(a && b ? !strcmp(a, b) : self == arg0); }
    if (!strcmp(name, "length") && o && o->kind == K_STRING) return JI((uint64_t)o->len);
    if (!strcmp(name, "getBytes") && o && o->kind == K_STRING) {
        uint64_t a = new_array("[B", o->len, 1); memcpy(J(a)->data, o->str, (size_t)o->len); return JI(a);
    }
    if (!strcmp(name, "getName") && o && o->kind == K_CLASS) {
        char buf[256]; snprintf(buf, sizeof buf, "%s", o->cls);
        for (char *p = buf; *p; p++) if (*p == '/') *p = '.';
        return JI(new_string(buf));
    }
    if (!strcmp(name, "getLanguage")) return JI(new_string("en"));
    if (!strcmp(name, "getCountry")) return JI(new_string("US"));
    if (!strcmp(name, "getDisplayLanguage")) return JI(new_string("English"));
    if (!strcmp(name, "getWidth") || !strcmp(name, "getMeasuredWidth")) return JI(SCREEN_W);
    if (!strcmp(name, "getHeight") || !strcmp(name, "getMeasuredHeight")) return JI(SCREEN_H);
    if (!strcmp(name, "getRefreshRate")) return JF(60.0);
    if (!strcmp(name, "getRotation") || !strcmp(name, "getRequestedOrientation")) return JI(0);
    if (!strcmp(name, "getProperty") || !strcmp(name, "getString")) return JI(new_string(""));
    if (!strcmp(name, "availableProcessors")) return JI(1);
    if (!strcmp(name, "maxMemory") || !strcmp(name, "totalMemory")) return JI(1ull << 31);
    if (!strcmp(name, "freeMemory")) return JI(1ull << 30);
    /* Storage queries: the default 0 made Gameloft's boot raise "Not enough free space" and stop before the menu.
     * The port's storage is browser memory/IndexedDB, so report a roomy 8 GB free (and total). */
    if (strstr(name, "DiskFreeSpace") || strstr(name, "FreeSpace") || !strcmp(name, "getFreeSpace") ||
        !strcmp(name, "getUsableSpace") || !strcmp(name, "getAvailableBytes") || !strcmp(name, "getFreeBytes"))
        return JI(8ull << 30);
    if (strstr(name, "DiskTotalSpace") || !strcmp(name, "getTotalSpace") || !strcmp(name, "getTotalBytes"))
        return JI(16ull << 30);
    /* Tilt: the engine turns Gameloft's GameSensorMgr on/off with EnableMotion(bool); the frame loop then feeds
     * nativeAccelerator (arecomp_tilt_frame in game_hooks.c). */
    if (!strcmp(name, "EnableMotion")) {
        extern volatile int g_arecomp_motion;
        g_arecomp_motion = (int)(arg0 & 0xff) ? 1 : 0;
        fprintf(stderr, "[sensor] EnableMotion(%s)\n", g_arecomp_motion ? "true" : "false");
        return JI(0);
    }
    /* Connectivity: with "offline" Gameloft's first-run consent step waits forever ("No Internet connection
     * available"); reporting a Wi-Fi connection lets it try the servers, fail, and take its offline path.
     * ARECOMP_OFFLINE=1 restores the old answer. */
    if (!strcmp(name, "HasConnectivity") || !strcmp(name, "isConnected") || !strcmp(name, "isNetworkAvailable")) {
        const char *e = getenv("ARECOMP_OFFLINE");
        return JI(e && !strcmp(e, "1") ? 0 : 1);
    }
    if (!strcmp(name, "GetConnectionType")) return JI(1);     /* 1 = Wi-Fi in Gameloft's AndroidUtils */
    if (!strcmp(name, "currentTimeMillis") || !strcmp(name, "nanoTime")) {
        uint64_t ns = arecomp_counter(); return JI(name[0] == 'c' ? (uint64_t)time(NULL) * 1000 : ns);
    }
    /* Class.forName(name): log what the game resolves by reflection, and fail the OPTIONAL telephony integration
     * so Unity skips it (its phone-call-pause code is wrapped in try/catch). Otherwise Unity builds a
     * PhoneStateListener on a HandlerThread and then blocks waiting for that thread's Looper to process a
     * message — a Looper we do not run, so it would hang forever. */
    if (!strcmp(name, "forName") && arg0) {
        const char *cn = str_of(arg0);
        static int nf; if (cn && nf++ < 40) fprintf(stderr, "[refl] forName(\"%s\")\n", cn);
        if (cn && (strstr(cn, "telephony") || strstr(cn, "PhoneState") || strstr(cn, "TelephonyManager")))
            return JI(0);   /* class "not found" -> Unity skips the phone-call listener */
        return JI(new_obj(K_CLASS, cn ? cn : "java/lang/Object"));
    }
    /* defaults */
    if (rk == 'L') {
        char buf[256]; const char *rc = ret_class(sig, buf, sizeof buf);
        if (!strcmp(rc, "java/lang/String")) return JI(new_string(""));
        return JI(new_obj(K_OBJ, rc));
    }
    if (rk == '[') { char buf[256]; return JI(new_array(ret_class(sig, buf, sizeof buf), 0, 8)); }
    if (rk == 'F' || rk == 'D') return JF(0);
    return JI(0);
}

static jval java_field(uint64_t self, jmid *f) {
    const char *n = f ? f->name : "?";
    char k = f && f->sig ? f->sig[0] : 'I';
    if (!strcmp(n, "widthPixels")) return JI(SCREEN_W);
    if (!strcmp(n, "heightPixels")) return JI(SCREEN_H);
    if (!strcmp(n, "densityDpi")) return JI(320);
    if (!strcmp(n, "density") || !strcmp(n, "scaledDensity")) return JF(2.0);
    if (!strcmp(n, "xdpi") || !strcmp(n, "ydpi")) return JF(320.0);
    if (!strcmp(n, "SDK_INT")) return JI(30);
    if (!strcmp(n, "versionCode")) return JI((uint64_t)(int64_t)arecomp_version_code);
    if (!strcmp(n, "versionName")) return JI(new_string(arecomp_version_name));
    if (!strcmp(n, "orientation")) return JI(2);
    if (!strcmp(n, "sourceDir") || !strcmp(n, "publicSourceDir")) return JI(new_string(ARECOMP_APK_PATH));
    if (!strcmp(n, "nativeLibraryDir")) return JI(new_string("/data/app/lib"));
    if (!strcmp(n, "dataDir")) return JI(new_string("/persist"));
    if (!strcmp(n, "packageName")) return JI(new_string(ARECOMP_PACKAGE));
    if (!strcmp(n, "RELEASE")) return JI(new_string("11"));
    if (!strcmp(n, "MODEL") || !strcmp(n, "DEVICE") || !strcmp(n, "PRODUCT")) return JI(new_string("WebAssembly"));
    if (!strcmp(n, "MANUFACTURER") || !strcmp(n, "BRAND")) return JI(new_string("AndroidRecomp"));
    if (!strcmp(n, "HARDWARE") || !strcmp(n, "BOARD")) return JI(new_string("wasm32"));
    if (!strcmp(n, "FINGERPRINT")) return JI(new_string("androidrecomp/wasm/wasm:11/AR/1:user/release-keys"));
    if (k == 'L' && f && f->sig) {
        char buf[256]; const char *e = strchr(f->sig, ';'); size_t l = e ? (size_t)(e - f->sig - 1) : 0;
        if (l >= sizeof buf) l = sizeof buf - 1;
        memcpy(buf, f->sig + 1, l); buf[l] = 0;
        return JI(!strcmp(buf, "java/lang/String") ? new_string("") : new_obj(K_OBJ, buf));
    }
    if (k == 'F' || k == 'D') return JF(0);
    (void)self;
    return JI(0);
}

/* n-th integer/pointer argument of a Call* (all its arguments are objects/ints) */
static uint64_t nth_arg(ARCtx *c, int variant, int reg, int n) {
    if (variant == 0) return reg + n < 8 ? c->x[reg + n] : 0;
    uint64_t v = 0;
    if (variant == 2) { if (c->x[reg]) memcpy(&v, G2H(c->x[reg] + 8u * n), 8); return v; }
    uint64_t va = c->x[reg], top = 0, st = 0; int32_t offs = 0;
    if (!va) return 0;
    memcpy(&st, G2H(va), 8); memcpy(&top, G2H(va + 8), 8); memcpy(&offs, G2H(va + 24), 4);
    int64_t o = (int64_t)offs + 8 * n;
    if (o < 0) memcpy(&v, G2H(top + o), 8);
    else memcpy(&v, G2H(st + 8 * (offs < 0 ? o / 8 : n)), 8);
    return v;
}

/* first argument of a Call* (for e.g. equals(Object) / new File(String)) */
static uint64_t first_arg(ARCtx *c, int variant, int reg) {
    if (variant == 0) return c->x[reg];
    if (variant == 2) { uint64_t v = 0; if (c->x[reg]) memcpy(&v, G2H(c->x[reg]), 8); return v; }
    uint64_t va = c->x[reg], v = 0, top = 0; int32_t offs = 0;           /* AArch64 va_list */
    if (!va) return 0;
    memcpy(&top, G2H(va + 8), 8); memcpy(&offs, G2H(va + 24), 4);
    if (offs < 0) memcpy(&v, G2H(top + (int64_t)offs), 8);
    else { uint64_t st; memcpy(&st, G2H(va), 8); memcpy(&v, G2H(st), 8); }
    return v;
}

static void ret_val(ARCtx *c, char kind, jval v) {
    if (kind == 'F') ar_setS(c, 0, (float)(v.is_float ? v.d : (double)v.i));
    else if (kind == 'D') ar_setD(c, 0, v.is_float ? v.d : (double)v.i);
    else if (kind != 'V') c->x[0] = v.is_float ? (uint64_t)(int64_t)v.d : v.i;
}

/* ---- SharedPreferences ----
 * Gameloft keeps small settings (game version, chosen options, consent flags) in Android SharedPreferences through
 * AndroidUtils.{Read,Get,Save,Remove}*Preference*(key, prefsFile[, value/default]). They used to be answered with ""
 * and forgotten, so every visit looked like a first launch to those checks. Stored in /persist/files/.arprefs, which
 * the save mirror keeps across visits. */
void arecomp_save_track(const char *path);
#define PREFS_PATH "/persist/files/.arprefs"
typedef struct { char *k, *v; } pref_t;
static pref_t *g_prefs; static int g_nprefs, g_capprefs, g_prefs_loaded;
static pthread_mutex_t g_prefs_mu = PTHREAD_MUTEX_INITIALIZER;
static void pref_unesc(char *s) {
    char *o = s;
    for (; *s; s++) {
        if (*s == '\\' && s[1]) { s++; *o++ = *s == 'n' ? '\n' : *s == 't' ? '\t' : *s; }
        else *o++ = *s;
    }
    *o = 0;
}
static void pref_esc(FILE *f, const char *s) {
    for (; *s; s++) {
        if (*s == '\n') fputs("\\n", f); else if (*s == '\t') fputs("\\t", f);
        else if (*s == '\\') fputs("\\\\", f); else fputc(*s, f);
    }
}
static pref_t *pref_find(const char *k) {
    for (int i = 0; i < g_nprefs; i++) if (!strcmp(g_prefs[i].k, k)) return &g_prefs[i];
    return 0;
}
static void pref_load(void) {
    if (g_prefs_loaded) return;
    g_prefs_loaded = 1;
    FILE *f = fopen(PREFS_PATH, "rb");
    if (!f) return;
    static char line[65536];
    while (fgets(line, sizeof line, f)) {
        size_t l = strlen(line);
        if (l && line[l - 1] == '\n') line[--l] = 0;
        char *tab = strchr(line, '\t');
        if (!tab) continue;
        *tab = 0;
        pref_unesc(line); pref_unesc(tab + 1);
        if (g_nprefs == g_capprefs) { g_capprefs = g_capprefs ? g_capprefs * 2 : 64; g_prefs = realloc(g_prefs, (size_t)g_capprefs * sizeof *g_prefs); }
        g_prefs[g_nprefs++] = (pref_t){strdup(line), strdup(tab + 1)};
    }
    fclose(f);
    fprintf(stderr, "[prefs] %d saved settings restored\n", g_nprefs);
}
static void pref_store(void) {
    FILE *f = fopen(PREFS_PATH, "wb");
    if (!f) return;
    for (int i = 0; i < g_nprefs; i++) { pref_esc(f, g_prefs[i].k); fputc('\t', f); pref_esc(f, g_prefs[i].v); fputc('\n', f); }
    fclose(f);
    arecomp_save_track(PREFS_PATH);
}
/* Returns 1 when the call was a preference call (and answered). */
static int prefs_call(ARCtx *c, jmid *m, int v, char kind) {
    const char *n = m->name;
    int get = !strcmp(n, "ReadSharedPreference") || !strncmp(n, "GetPreference", 13);
    int put = !strncmp(n, "SavePreference", 14);
    int del = !strcmp(n, "RemoveSharedPreference") || !strcmp(n, "RemovePreference");
    if (!get && !put && !del) return 0;
    const char *key = str_of(nth_arg(c, v, 3, 0)), *file = str_of(nth_arg(c, v, 3, 1));
    if (!key) return 0;
    char k[1024];
    snprintf(k, sizeof k, "%s/%s", file ? file : "", key);
    const char *sig = m->sig ? m->sig : "";
    const char *close = strrchr(sig, ')');
    char argk = close && close > sig ? close[-1] : 'L';     /* the kind of the third argument: ...;) or Z) or I) */
    char rk = close ? close[1] : 'V';
    char num[64];
    pthread_mutex_lock(&g_prefs_mu);
    pref_load();
    pref_t *p = pref_find(k);
    const char *out = "";
    if (put) {
        uint64_t a = nth_arg(c, v, 3, 2);
        const char *val;
        if (argk == ';') val = str_of(a) ? str_of(a) : "";
        else { snprintf(num, sizeof num, "%lld", argk == 'J' ? (long long)a : (long long)(int32_t)a); val = num; }
        if (!p || strcmp(p->v, val)) {
            if (p) { free(p->v); p->v = strdup(val); }
            else {
                if (g_nprefs == g_capprefs) { g_capprefs = g_capprefs ? g_capprefs * 2 : 64; g_prefs = realloc(g_prefs, (size_t)g_capprefs * sizeof *g_prefs); }
                g_prefs[g_nprefs++] = (pref_t){strdup(k), strdup(val)};
            }
            pref_store();
        }
        out = val;
    } else if (del) {
        if (p) { free(p->k); free(p->v); *p = g_prefs[--g_nprefs]; pref_store(); }
    } else {
        uint64_t d = nth_arg(c, v, 3, 2);
        if (p) out = p->v;
        else if (argk == ';') out = str_of(d) ? str_of(d) : "";
        else { snprintf(num, sizeof num, "%lld", argk == 'J' ? (long long)d : (long long)(int32_t)d); out = num; }
    }
    jval r;
    if (rk == 'L') r = JI(new_string(out));
    else if (rk == 'F' || rk == 'D') r = JF(atof(out));
    else if (rk == 'Z') r = JI(!strcmp(out, "true") || (atoll(out) != 0));
    else r = JI((uint64_t)atoll(out));
    pthread_mutex_unlock(&g_prefs_mu);
    ret_val(c, kind, r);
    return 1;
}

/* Default ON. The evidence: the only build with this answering true and no resolvers (v28) ran to 12,840 frames /
 * 270 draws, while the same code with it off (v31) stopped at 1,680 frames / 0 draws during sprite-shader load.
 * The port owns its sandbox, so "granted" is the honest answer anyway. ARECOMP_JNI_PERMISSIONS=0 turns it off. */
static int permissions_enabled(void) {
    static int v = -1;
    if (v < 0) { const char *e = getenv("ARECOMP_JNI_PERMISSIONS"); v = !(e && !strcmp(e, "0")); }
    return v;
}

static void log_call(const char *what, uint64_t self, jmid *m) {
    jobj *o = J(self);
    const char *cls = m && m->cls ? m->cls : (o ? o->cls : "?");
    if (seen_once(what, cls, m ? m->name : "?"))
        fprintf(stderr, "[java] %s %s.%s %s\n", what, cls, m ? m->name : "?", m ? m->sig : "");
}

/* Diagnostic only: when the game calls its network/HTTP Java classes, print the method and its string args (the
 * URLs/payloads it is waiting on). This reads what the client wants; it does not answer it. */
static void log_net(ARCtx *c, jmid *m, int v, int reg) {
    if (!m || !m->cls || !m->name) return;
    const char *cl = m->cls;
    int net = strstr(cl, "HTTP") || strstr(cl, "Http") || strstr(cl, "Socket") || strstr(cl, "Connection") ||
              strstr(cl, "WebView") || strstr(cl, "Download") || strstr(cl, "SupercellId") || strstr(cl, "Nova");
    if (!net) return;
    fprintf(stderr, "[net] %s.%s %s\n", cl, m->name, m->sig ? m->sig : "");
    for (int k = 0; k < 6; k++) {
        jobj *so = J(nth_arg(c, v, reg, k));
        if (so && so->kind == K_STRING && so->str) fprintf(stderr, "[net]     arg%d = \"%s\"\n", k, so->str);
    }
}

static const char TYPE_CH[] = "LZBCSIJFDV";   /* Object Boolean Byte Char Short Int Long Float Double Void */
static const char FIELD_CH[] = "LZBCSIJFD";
static const char ARRAY_CH[] = "ZBCSIJFD";
static const int ARRAY_SZ[] = {1, 1, 2, 2, 4, 8, 4, 8};

static uint64_t make_mid(uint64_t cls, uint64_t name, uint64_t sig, int is_static) {
    jmid *m = calloc(1, sizeof *m);
    jobj *k = J(cls);
    m->magic = JMID_MAGIC; m->cls = strdup(k ? k->cls : "?");
    m->name = strdup(name ? (const char *)G2H(name) : "?"); m->sig = strdup(sig ? (const char *)G2H(sig) : "()V");
    m->is_static = is_static;
    return H2G(m);
}

void arecomp_jni_dispatch(ARCtx *c, uint32_t slot) {
    if (slot >= ARECOMP_JNI_VM_SLOT0) {  /* JavaVM invoke interface */
        switch (slot - ARECOMP_JNI_VM_SLOT0) {
        case 4: case 7: case 6: wr_ptr(PTR(1), arecomp_jni_env()); RET(0); return;   /* Attach / GetEnv */
        case 5: case 3: RET(0); return;
        }
        RET(-1);
        return;
    }
    /* ---- method call families */
    if (slot >= 34 && slot <= 63) {                    /* Call<T>Method{,V,A}(env, obj, mid, ...) */
        int t = (int)(slot - 34) / 3, v = (int)(slot - 34) % 3;
        jmid *m = M(ARG(2));
        log_call("call", ARG(1), m);
        log_net(c, m, v, 3);
        uint64_t a0_ = first_arg(c, v, 3);
        if (m && m->sig && !strncmp(m->sig, "(Ljava/lang/CharSequence;", 25)) {   /* dialog titles / messages */
            jobj *so = J(a0_);
            if (so && so->kind == K_STRING && so->str) fprintf(stderr, "[java] %s(\"%s\")\n", m->name, so->str);
        }
        ret_val(c, TYPE_CH[t], java_call(ARG(1), m, a0_));
        return;
    }
    if (slot >= 64 && slot <= 93) {                    /* CallNonvirtual<T>Method(env, obj, clazz, mid, ...) */
        int t = (int)(slot - 64) / 3, v = (int)(slot - 64) % 3;
        jmid *m = M(ARG(3));
        log_call("call", ARG(1), m);
        ret_val(c, TYPE_CH[t], java_call(ARG(1), m, first_arg(c, v, 4)));
        return;
    }
    if (slot >= 114 && slot <= 143) {                  /* CallStatic<T>Method(env, clazz, mid, ...) */
        int t = (int)(slot - 114) / 3, v = (int)(slot - 114) % 3;
        jmid *m = M(ARG(2));
        log_call("static", ARG(1), m);
        log_net(c, m, v, 3);
        /* Runtime permission dialogs do not exist in the port, and the app owns its own sandbox, so the permission
         * queries the engine gates content/IO on are answered true -- logged once each, never silently. */
        /* The port owns its sandbox: runtime permission dialogs do not exist, so the storage queries the engine gates
         * content/IO on are answered true. Logged once per method, never silently. */
        if (m && m->name && permissions_enabled() &&
            (strstr(m->name, "PermissionRW") || strstr(m->name, "isStoragePermissionEnabled") ||
             strstr(m->name, "isExternalStoragePermission") || strstr(m->name, "isWritePermission"))) {
            if (seen_once("perm", "", m->name)) fprintf(stderr, "[java] %s -> true (the port owns its sandbox)\n", m->name);
            ret_val(c, TYPE_CH[t], (jval){0, 1, 0});   /* JNI_TRUE */
            return;
        }
        if (m && m->name && prefs_call(c, m, v, TYPE_CH[t])) return;
        if (m && m->name && (strstr(m->name, "Dialog") || strstr(m->name, "Alert") || strstr(m->name, "Preference") || strstr(m->name, "ShowMessage")))   /* show what native dialogs say */
            for (int k = 0; k < 5; k++) {
                jobj *so = J(nth_arg(c, v, 3, k));
                if (so && so->kind == K_STRING && so->str) fprintf(stderr, "[java]   %s arg: \"%s\"\n", m->name, so->str);
            }
        ret_val(c, TYPE_CH[t], java_call(ARG(1), m, first_arg(c, v, 3)));
        return;
    }
    if ((slot >= 95 && slot <= 103) || (slot >= 145 && slot <= 153)) {   /* Get<T>Field / GetStatic<T>Field */
        int t = (int)(slot >= 145 ? slot - 145 : slot - 95);
        jmid *f = M(ARG(2));
        log_call(slot >= 145 ? "sfield" : "field", ARG(1), f);
        ret_val(c, FIELD_CH[t], java_field(ARG(1), f));
        return;
    }
    if ((slot >= 104 && slot <= 112) || (slot >= 154 && slot <= 162)) return;   /* Set*Field: ignored */
    if (slot >= 175 && slot <= 182) { RET(new_array("[?", (int)ARG(1), ARRAY_SZ[slot - 175])); return; }
    if (slot >= 183 && slot <= 190) {                  /* Get<T>ArrayElements(env, arr, isCopy) */
        jobj *a = J(ARG(1));
        if (ARG(2)) *(uint8_t *)PTR(2) = 0;
        RET(a ? H2G(a->data) : 0);
        return;
    }
    if (slot >= 191 && slot <= 198) return;            /* Release<T>ArrayElements */
    if (slot >= 199 && slot <= 214) {                  /* Get/Set<T>ArrayRegion(env, arr, start, len, buf) */
        jobj *a = J(ARG(1));
        int k = (int)((slot - 199) % 8);
        if (!a) return;
        size_t esz = (size_t)ARRAY_SZ[k], st = (size_t)ARG(2), n = (size_t)ARG(3);
        if (st + n > (size_t)a->len) return;
        if (slot <= 206) memcpy(PTR(4), a->data + st * esz, n * esz);
        else memcpy(a->data + st * esz, PTR(4), n * esz);
        return;
    }
    (void)ARRAY_CH;
    switch (slot) {
    case 4:   RET(0x00010006); return;                                            /* GetVersion */
    case 6: {                                                                     /* FindClass */
        const char *n = (const char *)PTR(1);
        if (seen_once("FindClass", n, "")) fprintf(stderr, "[jni] FindClass(%s)\n", n);
        RET(find_class(n)); return;
    }
    case 10:  RET(find_class("java/lang/Object")); return;                        /* GetSuperclass */
    case 11:  RET(1); return;                                                     /* IsAssignableFrom */
    case 13: case 14:                                                             /* Throw / ThrowNew */
        fprintf(stderr, "[jni] guest threw a Java exception%s%s\n", slot == 14 ? ": " : "",
                slot == 14 && ARG(2) ? (const char *)PTR(2) : "");
        RET(0); return;
    case 15:  RET(0); return;                                                     /* ExceptionOccurred */
    case 16: case 17: return;                                                     /* ExceptionDescribe / Clear */
    case 18:  fprintf(stderr, "[jni] FatalError: %s\n", ARG(1) ? (const char *)PTR(1) : ""); abort();
    case 19:  RET(0); return;                                                     /* PushLocalFrame */
    case 20:  RET(ARG(1)); return;                                                /* PopLocalFrame */
    case 21: case 25: case 226: RET(ARG(1)); return;                              /* New*Ref */
    case 22: case 23: case 227: return;                                           /* Delete*Ref */
    case 24:  RET(ARG(1) == ARG(2) || (str_of(ARG(1)) && str_of(ARG(2)) && !strcmp(str_of(ARG(1)), str_of(ARG(2))))); return;
    case 26:  RET(0); return;                                                     /* EnsureLocalCapacity */
    case 27: { jobj *k = J(ARG(1)); RET(new_obj(K_OBJ, k ? k->cls : "?")); return; }      /* AllocObject */
    case 28: case 29: case 30: {                                                  /* NewObject{,V,A}(env, clazz, ctor, ...) */
        jobj *k = J(ARG(1));
        uint64_t h = new_obj(K_OBJ, k ? k->cls : "?");
        uint64_t a0 = first_arg(c, (int)(slot - 28), 3);
        if (str_of(a0)) J(h)->str = strdup(str_of(a0));
        if (k && seen_once("new", k->cls, "")) fprintf(stderr, "[java] new %s\n", k->cls);
        RET(h); return;
    }
    case 31: { jobj *o = J(ARG(1)); RET(find_class(o ? o->cls : "java/lang/Object")); return; }   /* GetObjectClass */
    case 32: { jobj *o = J(ARG(1)), *k = J(ARG(2));                                         /* IsInstanceOf */
               RET(o && k && (!strcmp(o->cls, k->cls) || !strcmp(k->cls, "java/lang/Object"))); return; }
    case 33: case 94: RET(make_mid(ARG(1), ARG(2), ARG(3), 0)); return;           /* GetMethodID / GetFieldID */
    case 113: case 144: RET(make_mid(ARG(1), ARG(2), ARG(3), 1)); return;         /* GetStatic{Method,Field}ID */
    case 163: {                                                                   /* NewString(jchar*, len) */
        int n = (int)ARG(2); char *b = malloc((size_t)n + 1); const uint16_t *u = PTR(1);
        for (int i = 0; i < n; i++) b[i] = u[i] < 128 ? (char)u[i] : '?';
        b[n] = 0; RET(new_string(b)); free(b); return;
    }
    case 164: case 168: { jobj *s = J(ARG(1)); RET(s ? s->len : 0); return; }    /* GetString{,UTF}Length */
    case 165: case 224: {                                                         /* GetStringChars / Critical */
        jobj *s = J(ARG(1)); int n = s ? s->len : 0;
        uint16_t *u = calloc((size_t)n + 1, 2);
        for (int i = 0; i < n; i++) u[i] = (uint8_t)s->str[i];
        if (ARG(2)) *(uint8_t *)PTR(2) = 1;
        RET(H2G(u)); return;
    }
    case 166: case 225: free(PTR(2)); return;
    case 167: RET(new_string(ARG(1) ? (const char *)PTR(1) : "")); return;        /* NewStringUTF */
    case 169: {                                                                   /* GetStringUTFChars */
        if (ARG(2)) *(uint8_t *)PTR(2) = 0;
        const char *s = str_of(ARG(1));
        RET(H2G(s ? s : "")); return;
    }
    case 170: return;
    case 171: { jobj *a = J(ARG(1)); RET(a ? a->len : 0); return; }               /* GetArrayLength */
    case 172: {                                                                   /* NewObjectArray(len, cls, init) */
        uint64_t h = new_array("[Ljava/lang/Object;", (int)ARG(1), 8);
        jobj *a = J(h);
        for (int i = 0; i < a->len; i++) memcpy(a->data + 8 * i, &c->x[3], 8);
        RET(h); return;
    }
    case 173: { jobj *a = J(ARG(1)); uint64_t v = 0;                              /* GetObjectArrayElement */
                if (a && (int)ARG(2) < a->len) memcpy(&v, a->data + 8 * ARG(2), 8); RET(v); return; }
    case 174: { jobj *a = J(ARG(1)); if (a && (int)ARG(2) < a->len) memcpy(a->data + 8 * ARG(2), &c->x[3], 8); return; }
    case 215: {                                                                   /* RegisterNatives(env, cls, methods, n) */
        jobj *k = J(ARG(1));
        size_t w = ARECOMP_IS64 ? 8 : 4;
        uint8_t *mm = PTR(2);
        for (uint32_t i = 0; i < (uint32_t)ARG(3); i++) {
            uint64_t nm = 0, sg = 0, fn = 0;
            memcpy(&nm, mm + i * 3 * w, w); memcpy(&sg, mm + i * 3 * w + w, w); memcpy(&fn, mm + i * 3 * w + 2 * w, w);
            fprintf(stderr, "[jni] RegisterNatives %s%s -> 0x%llx\n", (const char *)G2H(nm), (const char *)G2H(sg),
                    (unsigned long long)fn);
            if (g_nnatives < 1024) {
                jnative *n = &g_natives[g_nnatives++];
                n->cls = strdup(k ? k->cls : "?"); n->name = strdup((const char *)G2H(nm));
                n->sig = strdup((const char *)G2H(sg)); n->fn = fn;
            }
        }
        RET(0); return;
    }
    case 216: RET(0); return;                                                     /* UnregisterNatives */
    case 217: case 218: RET(0); return;                                           /* MonitorEnter/Exit */
    case 219: wr_ptr(PTR(1), arecomp_jni_vm()); RET(0); return;                   /* GetJavaVM */
    case 220: { jobj *s = J(ARG(1)); uint16_t *u = PTR(4);                        /* GetStringRegion */
                for (int i = 0; s && i < (int)ARG(3); i++) u[i] = (uint8_t)s->str[ARG(2) + i]; return; }
    case 221: { jobj *s = J(ARG(1)); if (s) memcpy(PTR(4), s->str + ARG(2), (size_t)ARG(3));   /* GetStringUTFRegion */
                ((char *)PTR(4))[ARG(3)] = 0; return; }
    case 222: { jobj *a = J(ARG(1)); if (ARG(2)) *(uint8_t *)PTR(2) = 0; RET(a ? H2G(a->data) : 0); return; }
    case 223: return;
    case 228: RET(0); return;                                                     /* ExceptionCheck */
    case 229: { uint64_t h = new_obj(K_BUFFER, "java/nio/DirectByteBuffer");     /* NewDirectByteBuffer */
                J(h)->addr = ARG(1); J(h)->cap = ARG(2); RET(h); return; }
    case 230: { jobj *b = J(ARG(1)); RET(b ? b->addr : 0); return; }
    case 231: { jobj *b = J(ARG(1)); RET(b ? b->cap : (uint64_t)-1); return; }
    case 232: RET(1); return;                                                     /* GetObjectRefType: local */
    }
    if (seen_once("slot", "", (const char[]){(char)('A' + slot % 26), (char)('A' + slot / 26), 0}))
        fprintf(stderr, "[jni] unimplemented JNIEnv slot %u (x1=%llx)\n", slot, (unsigned long long)ARG(1));
    RET(0);
}

const arecomp_shim_entry arecomp_shim_jni[] = {{0, 0}};
