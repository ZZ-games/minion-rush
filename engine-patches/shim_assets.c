/* Lazy access to the APK's assets/ tree.
 *
 * Nothing is preloaded: a path is fetched the first time the engine asks for it (AAssetManager_*, fopen, open,
 * stat, access, opendir) and then lives in the worker's in-memory filesystem like any other file. The bytes come
 * from arc/runtime/web/assets.js, which talks to the dev server's /assets/ route.
 *
 * Two rules keep this quiet and honest:
 *   - write-mode opens never trigger a fetch (a save game must not be "restored" from the APK),
 *   - a missing path is remembered, so the engine's probing loop costs one request, and the 404s are logged:
 *     they are the list of files the engine expects and the APK does not contain.
 */
#include "arecomp_rt.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#ifdef __EMSCRIPTEN__
/* The bridge only moves bytes (a whole-file GET into guest memory, a directory listing). Files are written from C
 * with stdio: Emscripten's JS FS.mkdirTree/FS.writeFile are not usable from a pthread worker in this build
 * (mkdirTree walks a null parent node and throws), while the guest's own stdio path works fine. */
extern void *ar_asset_getall(const char *asset, int *out_len);
extern int ar_asset_list(const char *dir, char *out, int cap);
#else
static void *ar_asset_getall(const char *a, int *l) { (void)a; if (l) *l = 0; return 0; }
static int ar_asset_list(const char *d, char *o, int c) { (void)d; (void)o; (void)c; return 0; }
#endif

#define ASSET_MAX_FETCH (256 << 20)     /* a single asset bigger than this is reported, not silently truncated */
#define ASSET_MAX_MISSES 64             /* stop probing after this many 404s so a probe loop cannot flood */
/* The engine also probes device paths (/sys/class/devfreq/..., /proc/...) while profiling the SoC. They are not
 * assets, so they are answered from the (empty) guest FS without a request. */
static const char *const k_not_assets[] = {"sys/", "proc/", "dev/", "system/", "vendor/", "apex/", "data/",
                                             "mnt/", "storage/", NULL};

static int g_off = -1;                  /* ARECOMP_ASSETS=off disables every fetch */
/* Two independent resolvers, two independent switches, different defaults -- because they were measured
 * separately (PORT-STATUS §6.6):
 *   CASE     off by default, because the only configuration with an ARCHIVED steady-state run is the one without
 *            it (v28: 12,840 frames, 270 draws). With it on, one run reached 6,600 frames / 464 draws (v25,
 *            unarchived) but two later runs spent their whole window in init (v29: 120 frames, v30: 1,680), so the
 *            evidence does not yet justify making it the default. ARECOMP_ASSET_CI=1 (or a
 *            /persist/files/.asset-ci sentinel) turns it on; it serves the fonts/UI textures the engine asks for.
 *   OFFLINE  off by default. Serving assets/offline-data/ at the files root is correct in principle, but with it on
 *            the engine reads the DLC manifest and then stalls at a `profile` lookup it cannot finish without the
 *            pack index that is missing from the APK. ARECOMP_ASSET_OFFLINE=1 turns it on. */
static int case_enabled(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("ARECOMP_ASSET_CI");
        v = (e && *e && strcmp(e, "0")) || access("/persist/files/.asset-ci", F_OK) == 0;
        if (v) fprintf(stderr, "[asset] case-insensitive matching ON (ARECOMP_ASSET_CI)\n");
    }
    return v;
}
static int offline_enabled(void) {
    static int v = -1;
    if (v < 0) {
        /* ON by default since the full offline-data tree (all 195 packs, files.txt, config, drc*.bin) is shipped:
         * a device installer copies it into the files dir before first launch. ARECOMP_ASSET_OFFLINE=0 disables. */
        const char *e = getenv("ARECOMP_ASSET_OFFLINE");
        v = !(e && !strcmp(e, "0"));
        if (v) fprintf(stderr, "[asset] offline-data resolver ON (ARECOMP_ASSET_OFFLINE)\n");
    }
    return v;
}
static int g_hits, g_misses, g_requests;
static uint32_t g_seen[4096];           /* path hash -> "already tried" */

static int enabled(void) {
    if (g_off < 0) {
        const char *e = getenv("ARECOMP_ASSETS");
        g_off = (e && (!strcmp(e, "off") || !strcmp(e, "0"))) ? 1 : 0;
        if (g_off) fprintf(stderr, "[asset] disabled by ARECOMP_ASSETS\n");
    }
    return !g_off;
}

/* Guest path -> the path under assets/. Returns 0 when the path cannot name an asset. */
static int map_path(const char *guest, char *out, size_t cap) {
    if (!guest || !*guest) return 0;
    if (strstr(guest, "..")) return 0;                       /* never walk out of the tree */
    const char *p = guest;
    while (*p == '/') p++;
    for (int i = 0; k_not_assets[i]; i++)
        if (!strncmp(p, k_not_assets[i], strlen(k_not_assets[i]))) return 0;
    static const char *prefixes[] = {"assets/", "persist/files/", "persist/", "sdcard/", "./"};
    for (size_t i = 0; i < sizeof prefixes / sizeof *prefixes; i++) {
        size_t l = strlen(prefixes[i]);
        if (!strncmp(p, prefixes[i], l)) { p += l; break; }
    }
    if (!*p) return 0;
    if (strlen(p) >= cap) return 0;
    snprintf(out, cap, "%s", p);
    return 1;
}

/* mkdir -p for the guest FS, in C. */
static int mkdir_p(const char *path) {
    char tmp[1024];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0; mkdir(tmp, 0755); *p = '/';
    }
    return 0;
}

/* Download one asset into `guest`. Returns bytes written, 0 = not in the APK, <0 = transport/size/write error. */
static int fetch_to_guest(const char *asset, const char *guest) {
    int n = 0;
    void *buf = ar_asset_getall(asset, &n);
    if (!buf) return 0;                                  /* 404: not in the APK */
    if (n < 0) return n == -1 ? -2 : -3;                 /* transport failure / out of memory, never a 404 */
    if (n > ASSET_MAX_FETCH) {
        fprintf(stderr, "[asset] %s is %d bytes, over the %d-byte cap\n", asset, n, ASSET_MAX_FETCH);
        free(buf);
        return -4;
    }
    if (access(guest, F_OK) == 0) { free(buf); return -1; }   /* a local file appeared meanwhile: never truncate it */
    mkdir_p(guest);
    FILE *f = fopen(guest, "wb");
    if (!f) { fprintf(stderr, "[asset] cannot create %s\n", guest); free(buf); return -1; }
    size_t w = n ? fwrite(buf, 1, (size_t)n, f) : 0;
    fclose(f);
    free(buf);
    if (w != (size_t)n) { fprintf(stderr, "[asset] short write %s (%zu of %d)\n", guest, w, n); return -1; }
    return n;
}

static int already_tried(const char *asset, int mark) {
    uint32_t h = 2166136261u;
    for (const char *s = asset; *s; s++) h = (h ^ (uint8_t)*s) * 16777619u;
    h |= 1;
    for (int i = 0; i < 4096; i++) {
        uint32_t k = (h + (uint32_t)i) & 4095;
        if (g_seen[k] == h) return 1;
        if (!g_seen[k]) { if (mark) g_seen[k] = h; return 0; }
    }
    return 0;
}

/* Fetch `guest` from assets if it is not there yet. Returns 1 when the path exists afterwards. */
int arecomp_asset_probe(const char *guest) {
    if (!enabled() || !guest || !*guest) return 0;
    /* Resolve a relative path against the cwd before anything else: the guest's in-memory FS only accepts
     * absolute paths, and the engine asks for "GameOptions.json" relative to its data directory. */
    char abs[1024];
    if (guest[0] != '/') {
        char cwd[768];
        if (!getcwd(cwd, sizeof cwd) || !*cwd) snprintf(cwd, sizeof cwd, "/");
        snprintf(abs, sizeof abs, "%s%s%s", cwd, cwd[strlen(cwd) - 1] == '/' ? "" : "/", guest);
        guest = abs;
    }
    if (access(guest, F_OK) == 0) return 1;
    /* Seeded documents: on a device the engine downloads these from Iris before first use, but the APK already
     * ships the same document under configs/ (identical header/file_version + profiles schema). Seeding is
     * logged as SEED, never disguised as a normal asset hit. */
    static const struct { const char *guest, *asset; } seeds[] = {
        {"/persist/files/GameOptions.json", "configs/gameoptions.json"},
        {"/persist/files/3493/GameOptions.json", "configs/gameoptions.json"},
        {0, 0}
    };
    static int seed_tried[sizeof seeds / sizeof seeds[0]];
    for (int i = 0; seeds[i].guest; i++) {
        if (strcmp(guest, seeds[i].guest)) continue;
        if (seed_tried[i]) return access(guest, F_OK) == 0;   /* one attempt per seed, no re-fetch loop */
        seed_tried[i] = 1;
        int n = fetch_to_guest(seeds[i].asset, guest);
        fprintf(stderr, "[asset] %s %s -> %s (%d bytes)\n", n > 0 ? "SEED" : "SEED FAILED",
                seeds[i].asset, guest, n);
        return n > 0;
    }
    if (g_misses >= ASSET_MAX_MISSES) return 0;     /* misses, not transport errors: a 404 storm is the risk */
    char asset[768];
    if (!map_path(guest, asset, sizeof asset)) return 0;
    if (already_tried(asset, 0)) return access(guest, F_OK) == 0;
    g_requests++;
    int n = fetch_to_guest(asset, guest);
    if (n > 0) {
        g_hits++;
        already_tried(asset, 1);                         /* only a success or a real 404 is remembered */
        fprintf(stderr, "[asset] %s (%d bytes) -> %s\n", asset, n, guest);
        return 1;
    }
    if (n == 0) {
        /* Ask for a listing *before* saying anything: a directory is not a missing file, and the ordering is what
         * keeps a directory from printing "not in the APK" first. One request per path either way. */
        char *names = malloc(4096);
        int ln = names ? ar_asset_list(asset, names, 4096) : 0;
        free(names);
        already_tried(asset, 1);
        if (ln > 0) {
            fprintf(stderr, "[asset] DIR  %s (%d entries; listable through AAssetDir, not opendir)\n", asset, ln);
            return 0;
        }
        /* Three resolvers, tried in order, each with its own log tag so the log always says which one answered:
         *   CASE    the APK's asset names are lower-cased, the engine asks mixed case (`sprite_COMMON_MENU_01.tga`,
         *           `fonts_ttf/GothamBold.ttf`) -- retry with a lower-cased basename.
         *   OFFLINE assets/offline-data/ is the game's first-run data (dlcs/*.jpk, files.txt, config2145938400, ...);
         *           on a device the installer copies that tree into the app's files directory and the engine asks
         *           for it at the files root (./dlcs, ./OLU_NOTIFICATION_STATUS.txt). Same shipped bytes, same path.
         *   MISS    genuinely absent: report it and stop. */
        if (case_enabled()) {
            char alt[768];
            snprintf(alt, sizeof alt, "%s", asset);
            char *sl = strrchr(alt, '/');
            int changed = 0;
            if (sl) for (char *p = sl + 1; *p; p++) if (*p >= 'A' && *p <= 'Z') { *p = (char)(*p - 'A' + 'a'); changed = 1; }
            if (changed) {
                int m = fetch_to_guest(alt, guest);
                fprintf(stderr, "[asset] CASE %s -> %s (%d bytes) [case-insensitive match]\n", asset, alt, m);
                if (m > 0) { g_hits++; return 1; }
            }
        }
        if (offline_enabled()) {
            char off[800];
            snprintf(off, sizeof off, "offline-data/%s", asset);
            int m = fetch_to_guest(off, guest);
            if (m > 0) {
                g_hits++;
                fprintf(stderr, "[asset] OFFLINE %s -> %s (%d bytes) [first-run data unpacked to the files root]\n",
                        asset, off, m);
                return 1;
            }
        }
        g_misses++;
        fprintf(stderr, "[asset] MISS %s (not in the APK) <- %s\n", asset, guest);
    } else {
        fprintf(stderr, "[asset] ERROR %s (code %d) <- %s\n", asset, n, guest);
    }
    return 0;
}

/* NUL-separated directory listing (files then dirs) for AAssetDir; returns the count. */
int arecomp_asset_list(const char *dir, char *out, int cap) {
    if (!enabled()) return 0;
    int n = ar_asset_list(dir, out, cap);
    if (n == 0 && offline_enabled()) {  /* same first-run unpack as the file path, for directory listings */
        char off[800];
        snprintf(off, sizeof off, "offline-data/%s", dir);
        n = ar_asset_list(off, out, cap);
        if (n > 0) fprintf(stderr, "[asset] OFFLINE list %s -> %s (%d entries)\n", dir, off, n);
    }
    if (n > 0) fprintf(stderr, "[asset] list %s -> %d entries\n", dir, n);
    return n > 0 ? n : 0;
}



/* ---- Installed packs from the first-run data (offline-data/) ----
 * On a device the installer copies assets/offline-data/ (195 area/character packs, dlcs/*.jpk, ~590 MB) into the
 * files directory before first launch, and the game's pack manager finds them by listing ./dlcs. Copying all of
 * that into browser memory up front is not an option, so the listing is made real with empty placeholder files,
 * stat reports each pack's true size, and the bytes are fetched the first time a pack is opened. Without this the
 * manager sees an empty folder and tries Gameloft's servers ("no internet connection"). */
#ifdef __EMSCRIPTEN__
extern int ar_asset_sizes(const char *dir, double *out, int maxn);
#else
static int ar_asset_sizes(const char *d, double *o, int n) { (void)d; (void)o; (void)n; return 0; }
#endif
#include <pthread.h>
typedef struct { char *guest, *asset; long long size; } lazy_ent;
static lazy_ent *g_lazy; static int g_nlazy, g_caplazy;
static pthread_mutex_t g_lazy_mu = PTHREAD_MUTEX_INITIALIZER;

static void norm_path(const char *in, char *out, size_t cap) {
    char tmp[1024];
    if (in[0] != '/') {
        char cwd[768];
        if (!getcwd(cwd, sizeof cwd) || !*cwd) snprintf(cwd, sizeof cwd, "/");
        snprintf(tmp, sizeof tmp, "%s/%s", cwd, in);
    } else snprintf(tmp, sizeof tmp, "%s", in);
    size_t o = 0;
    for (const char *s = tmp; *s && o + 1 < cap; s++) {
        if (*s == '/' && o && out[o - 1] == '/') continue;
        if (*s == '.' && o && out[o - 1] == '/' && (s[1] == '/' || !s[1])) { if (s[1]) s++; continue; }
        out[o++] = *s;
    }
    while (o > 1 && out[o - 1] == '/') o--;
    out[o] = 0;
}

static lazy_ent *lazy_find(const char *abs) {
    for (int i = 0; i < g_nlazy; i++) if (!strcmp(g_lazy[i].guest, abs)) return &g_lazy[i];
    return 0;
}

void arecomp_lazy_dir(const char *dir) {
    if (!enabled() || !offline_enabled() || !dir || !*dir) return;
    char abs[1024];
    norm_path(dir, abs, sizeof abs);
    static const char root[] = "/persist/files/";
    if (strncmp(abs, root, sizeof root - 1) || strstr(abs, "..")) return;
    const char *rel = abs + sizeof root - 1;
    static char done[64][128]; static int ndone;
    pthread_mutex_lock(&g_lazy_mu);
    for (int i = 0; i < ndone; i++) if (!strcmp(done[i], rel)) { pthread_mutex_unlock(&g_lazy_mu); return; }
    if (ndone < 64) snprintf(done[ndone++], 128, "%s", rel);
    pthread_mutex_unlock(&g_lazy_mu);
    char off[900];
    snprintf(off, sizeof off, "offline-data/%s", rel);
    enum { CAP = 1 << 16, MAXN = 2048 };
    char *names = malloc(CAP);
    double *sizes = malloc(MAXN * sizeof(double));
    int n = names && sizes ? ar_asset_list(off, names, CAP) : 0;
    int ns = n > 0 ? ar_asset_sizes(off, sizes, MAXN) : 0;
    if (n > 0 && ns == n) {
        mkdir_p(abs); mkdir(abs, 0755);
        int made = 0; long long bytes = 0;
        const char *p = names;
        pthread_mutex_lock(&g_lazy_mu);
        for (int i = 0; i < n; i++, p += strlen(p) + 1) {
            char g[1100], a[1100];
            snprintf(g, sizeof g, "%s/%s", abs, p);
            snprintf(a, sizeof a, "%s/%s", off, p);
            if (access(g, F_OK) == 0 || lazy_find(g)) continue;     /* a real file (or a save) wins */
            FILE *f = fopen(g, "wb");
            if (!f) continue;
            fclose(f);
            if (g_nlazy == g_caplazy) {
                g_caplazy = g_caplazy ? g_caplazy * 2 : 256;
                g_lazy = realloc(g_lazy, (size_t)g_caplazy * sizeof *g_lazy);
            }
            g_lazy[g_nlazy++] = (lazy_ent){strdup(g), strdup(a), (long long)sizes[i]};
            made++; bytes += (long long)sizes[i];
        }
        pthread_mutex_unlock(&g_lazy_mu);
        fprintf(stderr, "[asset] PACKS %s: %d installed from first-run data (%lld MB, fetched when opened)\n",
                abs, made, bytes >> 20);
    } else if (n > 0) {
        fprintf(stderr, "[asset] PACKS %s: listing has %d names but %d sizes, not installed\n", abs, n, ns);
    }
    free(names); free(sizes);
}

int arecomp_lazy_size(const char *path, long long *size) {
    if (!g_nlazy || !path) return 0;
    char abs[1024];
    norm_path(path, abs, sizeof abs);
    pthread_mutex_lock(&g_lazy_mu);
    lazy_ent *e = lazy_find(abs);
    if (e) *size = e->size;
    pthread_mutex_unlock(&g_lazy_mu);
    return e != 0;
}

#ifdef __EMSCRIPTEN__
extern int ar_asset_chunk(const char *asset, int index, void *dst, int cap);
extern int ar_asset_blocks(const char *asset, int index, void *dst, int cap, int *len);
#else
static int ar_asset_chunk(const char *a, int i, void *d, int c) { (void)a; (void)i; (void)d; (void)c; return -1; }
static int ar_asset_blocks(const char *a, int i, void *d, int c, int *l) { (void)a; (void)i; (void)d; (void)c; (void)l; return 0; }
#endif
#define RBLOCK (16 * 1024)                          /* startup blocks: a piece may hold only some 16 KB blocks */
#define RFULL 0xFFFFu
#define RCHUNK (256 * 1024)
/* the whole file, from its pieces, into the placeholder */
static int lazy_assemble(const char *asset, const char *guest, long long size) {
    FILE *f = fopen(guest, "wb");
    if (!f) return -1;
    char *buf = malloc(RCHUNK);
    long long got = 0;
    for (int i = 0; buf && got < size; i++) {
        int n = -1;
        for (int t = 0; t < 3 && n < 0; t++) n = ar_asset_chunk(asset, i, buf, RCHUNK);
        if (n <= 0) break;
        fwrite(buf, 1, (size_t)n, f);
        got += n;
    }
    free(buf);
    fclose(f);
    return (int)got;
}

/* Before an fopen: the placeholder gets its bytes (stdio cannot be served piece by piece). */
void arecomp_lazy_open(const char *path) {
    if (!g_nlazy || !path) return;
    char abs[1024];
    norm_path(path, abs, sizeof abs);
    pthread_mutex_lock(&g_lazy_mu);
    lazy_ent *e = lazy_find(abs);
    if (!e) { pthread_mutex_unlock(&g_lazy_mu); return; }
    lazy_ent copy = *e;
    *e = g_lazy[--g_nlazy];                         /* unmark first: a concurrent open sees a real file */
    int n = lazy_assemble(copy.asset, copy.guest, copy.size);
    pthread_mutex_unlock(&g_lazy_mu);
    fprintf(stderr, "[asset] PACK %s (%d bytes)%s\n", copy.asset, n, n == copy.size ? "" : " SIZE MISMATCH");
    free(copy.guest); free(copy.asset);
}

/* ---- Packs read piece by piece ----
 * The game opens every pack at startup but reads only parts of each (headers first, the rest when an area loads).
 * An fd opened read-only on a placeholder is served from 256 KB pieces of the pack, each fetched on first read
 * (assets/__chunks/<pack>/<n>, written by make_site.py; the dev server slices them) and kept in a small cache.
 * Nothing else changes: the fd is a real fd on the placeholder, so dup/fcntl/close behave as usual. */
#define RFD_MAX 4096
#define RCACHE 256                                  /* 64 MB of recently read pieces (128 thrashed: 44% re-reads on the way to the menu) */
typedef struct { char *asset; long long size; long long pos; } rfd_t;
static rfd_t *g_rfd[RFD_MAX];
static struct { char *asset; int idx; int len; unsigned age; unsigned mask; char *data; } g_rc[RCACHE];
static unsigned g_rc_clock;
static pthread_mutex_t g_rfd_mu = PTHREAD_MUTEX_INITIALIZER;
static long long g_rbytes, g_rfetch;

void arecomp_lazy_fd(const char *path, int fd, int flags) {
    if (!g_nlazy || !path || fd < 0) return;
    char abs[1024];
    norm_path(path, abs, sizeof abs);
    pthread_mutex_lock(&g_lazy_mu);
    lazy_ent *e = lazy_find(abs);
    if (e && (flags & 3)) {                         /* opened for writing: it becomes an ordinary local file */
        free(e->guest); free(e->asset);
        *e = g_lazy[--g_nlazy];
        e = 0;
    }
    rfd_t *r = 0;
    if (e && fd < RFD_MAX) {
        r = calloc(1, sizeof *r);
        r->asset = strdup(e->asset); r->size = e->size;
    }
    pthread_mutex_unlock(&g_lazy_mu);
    if (!r) return;
    pthread_mutex_lock(&g_rfd_mu);
    if (g_rfd[fd]) { free(g_rfd[fd]->asset); free(g_rfd[fd]); }
    g_rfd[fd] = r;
    pthread_mutex_unlock(&g_rfd_mu);
}

int arecomp_rfd(int fd) { return fd >= 0 && fd < RFD_MAX && g_rfd[fd] != 0; }
long long arecomp_rsize(int fd) { return arecomp_rfd(fd) ? g_rfd[fd]->size : -1; }

void arecomp_rclose(int fd) {
    if (!arecomp_rfd(fd)) return;
    pthread_mutex_lock(&g_rfd_mu);
    rfd_t *r = g_rfd[fd]; g_rfd[fd] = 0;
    pthread_mutex_unlock(&g_rfd_mu);
    if (r) { free(r->asset); free(r); }
}

long long arecomp_rseek(int fd, long long off, int whence) {
    pthread_mutex_lock(&g_rfd_mu);
    rfd_t *r = arecomp_rfd(fd) ? g_rfd[fd] : 0;
    long long np = -1;
    if (r) {
        np = whence == 0 ? off : whence == 1 ? r->pos + off : r->size + off;
        if (np < 0) np = -1; else r->pos = np;
    }
    pthread_mutex_unlock(&g_rfd_mu);
    return np;
}

/* do the blocks of `mask` cover bytes [in, in + k) of a piece? */
static int rcovers(unsigned mask, long long in, long long k) {
    if (mask == RFULL) return 1;
    for (long long b = in / RBLOCK; b <= (in + (k > 0 ? k : 1) - 1) / RBLOCK; b++)
        if (b >= 16 || !(mask >> b & 1)) return 0;
    return 1;
}
/* one piece, from the cache or the network, holding at least bytes [in, in + k); called with g_rfd_mu held.
 * A piece first comes from the startup blocks when they have it (only the blocks the start-up reads); a read
 * outside those blocks then fetches the whole piece into the same slot. */
static const char *rpiece(const char *asset, int idx, long long in, long long k, int *len) {
    int victim = 0, slot = -1;
    for (int i = 0; i < RCACHE; i++) {
        if (g_rc[i].data && g_rc[i].idx == idx && !strcmp(g_rc[i].asset, asset)) { slot = i; break; }
        if (!g_rc[i].data || g_rc[i].age < g_rc[victim].age) victim = i;
    }
    if (slot >= 0) {
        g_rc[slot].age = ++g_rc_clock;
        if (rcovers(g_rc[slot].mask, in, k)) { *len = g_rc[slot].len; return g_rc[slot].data; }
    } else {
        slot = victim;
        if (!g_rc[slot].data) g_rc[slot].data = malloc(RCHUNK);
        else { free(g_rc[slot].asset); g_rc[slot].asset = 0; }
        if (!g_rc[slot].data) return 0;
        int bl = 0, m = ar_asset_blocks(asset, idx, g_rc[slot].data, RCHUNK, &bl);
        if (m && bl > 0) {
            g_rc[slot].asset = strdup(asset); g_rc[slot].idx = idx; g_rc[slot].len = bl;
            g_rc[slot].age = ++g_rc_clock;
            g_rc[slot].mask = (bl + RBLOCK - 1) / RBLOCK >= 16 && (unsigned)m == RFULL ? RFULL : (unsigned)m;
            if (rcovers(g_rc[slot].mask, in, k)) { *len = bl; return g_rc[slot].data; }
            free(g_rc[slot].asset); g_rc[slot].asset = 0;       /* not enough: fetch the whole piece below */
        }
    }
    int n = -1;
    for (int tries = 0; tries < 3 && n < 0; tries++) n = ar_asset_chunk(asset, idx, g_rc[slot].data, RCHUNK);
    if (n < 0) {
        fprintf(stderr, "[asset] piece %d of %s failed\n", idx, asset);
        free(g_rc[slot].asset); g_rc[slot].asset = 0; g_rc[slot].mask = 0; g_rc[slot].idx = -1;
        return 0;
    }
    if (!g_rc[slot].asset) g_rc[slot].asset = strdup(asset);
    g_rc[slot].idx = idx; g_rc[slot].len = n; g_rc[slot].mask = RFULL;
    g_rc[slot].age = ++g_rc_clock;
    g_rfetch += n;
    *len = n;
    return g_rc[slot].data;
}

/* read (off < 0: at and advancing the fd position) */
long long arecomp_rread(int fd, void *buf, long long n, long long off) {
    pthread_mutex_lock(&g_rfd_mu);
    rfd_t *r = arecomp_rfd(fd) ? g_rfd[fd] : 0;
    if (!r) { pthread_mutex_unlock(&g_rfd_mu); return -1; }
    long long at = off < 0 ? r->pos : off, done = 0;
    if (at < r->size && n > r->size - at) n = r->size - at;
    while (done < n && at + done < r->size) {
        long long p = at + done;
        int idx = (int)(p / RCHUNK), len = 0;
        long long in = p - (long long)idx * RCHUNK, want = RCHUNK - in;
        if (want > n - done) want = n - done;
        const char *d = rpiece(r->asset, idx, in, want, &len);
        if (!d) break;
        if (in >= len) break;
        long long k = len - in; if (k > n - done) k = n - done;
        memcpy((char *)buf + done, d + in, (size_t)k);
        done += k;
    }
    if (off < 0) r->pos = at + done;
    g_rbytes += done;
    static long long last_mb;
    if ((g_rfetch >> 23) != last_mb) {
        last_mb = g_rfetch >> 23;
        fprintf(stderr, "[asset] packs: %lld MB fetched in pieces, %lld MB read\n", g_rfetch >> 20, g_rbytes >> 20);
    }
    pthread_mutex_unlock(&g_rfd_mu);
    return done;
}
