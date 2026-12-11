/* bionic / POSIX shims for lifted Android (AArch64, LP64) code running on wasm32 (ILP32).
 *
 * Rules of thumb:
 *  - guest pointers == host pointers (identity), but anything the guest *stores* as a pointer or long is 8 bytes:
 *    out-params like char** / void** / size_t* / time_t* are written as 64-bit values here.
 *  - structs with longs/pointers (stat, dirent, tm, timespec, va_list) are converted field by field.
 *  - single-threaded guest: locks are no-ops, thread creation fails with EAGAIN (logged once).
 *  - variadic calls follow AAPCS64 (Linux/Android): ints in the next free x register, floats in the next v register,
 *    then 8-byte stack slots. */
#define _GNU_SOURCE 1
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>
#ifdef __EMSCRIPTEN__
#include <emscripten/heap.h>
#include <emscripten/em_asm.h>
#endif
#include <wchar.h>
#include "arecomp_rt.h"
#include "arnet.h"
#include "a64.h"

#define G64(p) (*(uint64_t *)(p))
uintptr_t g_fake_libc_base;   /* in-memory libc ELF image below the import stubs (back_import_range) */
static void put64(uint64_t g, uint64_t v) { if (g) memcpy(G2H(g), &v, 8); }
static void put32(uint64_t g, uint32_t v) { if (g) memcpy(G2H(g), &v, 4); }
static uint64_t get64(uint64_t g) { uint64_t v = 0; if (g) memcpy(&v, G2H(g), 8); return v; }

static int once_flag(const char *what) {           /* log a missing feature only once */
    static const char *seen[64];
    for (int i = 0; i < 64; i++) {
        if (seen[i] == what) return 0;
        if (!seen[i]) { seen[i] = what; return 1; }
    }
    return 0;
}

/* ------------------------------------------------------------------ varargs */
typedef struct {
    ARCtx *c;
    int gp, fp;          /* next x / v register for direct variadic calls */
    uint64_t stack;      /* next stack slot */
    int is_va;           /* reading from an AArch64 va_list instead */
    uint64_t va_stack, gr_top, vr_top;
    int32_t gr_offs, vr_offs;
} ar_args;

static void args_regs(ar_args *a, ARCtx *c, int first_gp) {
    memset(a, 0, sizeof *a);
    a->c = c; a->gp = first_gp; a->fp = 0; a->stack = c->sp;
}
static void args_va(ar_args *a, ARCtx *c, uint64_t va) {   /* struct { void *stack, *gr_top, *vr_top; int gr_offs, vr_offs; } */
    memset(a, 0, sizeof *a);
    a->c = c; a->is_va = 1;
    a->va_stack = get64(va); a->gr_top = get64(va + 8); a->vr_top = get64(va + 16);
    memcpy(&a->gr_offs, G2H(va + 24), 4); memcpy(&a->vr_offs, G2H(va + 28), 4);
}
static uint64_t next_int(ar_args *a) {
    uint64_t v;
    if (a->is_va) {
        if (a->gr_offs < 0) { v = get64(a->gr_top + (int64_t)a->gr_offs); a->gr_offs += 8; }
        else { v = get64(a->va_stack); a->va_stack += 8; }
        return v;
    }
    if (a->gp < 8) return a->c->x[a->gp++];
    v = get64(a->stack); a->stack += 8;
    return v;
}
static double next_dbl(ar_args *a) {
    double d; uint64_t b;
    if (a->is_va) {
        if (a->vr_offs < 0) { b = get64(a->vr_top + (int64_t)a->vr_offs); a->vr_offs += 16; }
        else { b = get64(a->va_stack); a->va_stack += 8; }
    } else if (a->fp < 8) {
        b = a->c->v[2 * a->fp++];
    } else { b = get64(a->stack); a->stack += 8; }
    memcpy(&d, &b, 8);
    return d;
}

/* printf-style formatting with guest arguments. Returns the length it would have written (like snprintf). */
static int ar_format(char *out, size_t cap, const char *f, ar_args *a) {
    size_t n = 0;
#define EMIT(str, len) do { size_t _l = (len); if (n < cap) memcpy(out + n, str, (n + _l < cap) ? _l : cap - n); n += _l; } while (0)
    while (*f) {
        if (*f != '%') { const char *s = f; while (*f && *f != '%') f++; EMIT(s, (size_t)(f - s)); continue; }
        const char *start = f++;
        if (*f == '%') { EMIT("%", 1); f++; continue; }
        char spec[32]; size_t sl = 0; spec[sl++] = '%';
        while (*f && strchr("-+ #0'", *f) && sl < 8) spec[sl++] = *f++;
        if (*f == '*') { int w = (int)next_int(a); f++; sl += (size_t)snprintf(spec + sl, sizeof spec - sl, "%d", w); }
        else while (isdigit((unsigned char)*f) && sl < 16) spec[sl++] = *f++;
        if (*f == '.') {
            spec[sl++] = *f++;
            if (*f == '*') { int p = (int)next_int(a); f++; sl += (size_t)snprintf(spec + sl, sizeof spec - sl, "%d", p); }
            else while (isdigit((unsigned char)*f) && sl < 24) spec[sl++] = *f++;
        }
        int len = 0;        /* 0 int, 1 char, 2 short, 3 long/longlong/size/ptrdiff/intmax (64-bit on arm64), 4 long double */
        for (;;) {
            if (*f == 'h') { len = (len == 2) ? 1 : 2; f++; }
            else if (*f == 'l' || *f == 'z' || *f == 'j' || *f == 't' || *f == 'q') { len = 3; f++; }
            else if (*f == 'L') { len = 4; f++; }
            else break;
        }
        char conv = *f ? *f++ : 0;
        char tmp[512];
        int k = 0;
        switch (conv) {
        case 'd': case 'i': {
            int64_t v = (int64_t)next_int(a);
            if (len == 0) v = (int32_t)v; else if (len == 1) v = (int8_t)v; else if (len == 2) v = (int16_t)v;
            spec[sl++] = 'l'; spec[sl++] = 'l'; spec[sl++] = conv; spec[sl] = 0;
            k = snprintf(tmp, sizeof tmp, spec, (long long)v); break;
        }
        case 'u': case 'o': case 'x': case 'X': {
            uint64_t v = next_int(a);
            if (len == 0) v = (uint32_t)v; else if (len == 1) v = (uint8_t)v; else if (len == 2) v = (uint16_t)v;
            spec[sl++] = 'l'; spec[sl++] = 'l'; spec[sl++] = conv; spec[sl] = 0;
            k = snprintf(tmp, sizeof tmp, spec, (unsigned long long)v); break;
        }
        case 'c': spec[sl++] = 'c'; spec[sl] = 0; k = snprintf(tmp, sizeof tmp, spec, (int)next_int(a)); break;
        case 'p': k = snprintf(tmp, sizeof tmp, "0x%llx", (unsigned long long)next_int(a)); break;
        case 's': {
            uint64_t p = next_int(a);
            spec[sl++] = 's'; spec[sl] = 0;
            const char *str = p ? (const char *)G2H(p) : "(null)";
            if (strlen(spec) == 2) { EMIT(str, strlen(str)); continue; }
            k = snprintf(tmp, sizeof tmp, spec, str); break;
        }
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A':
            spec[sl++] = conv; spec[sl] = 0; k = snprintf(tmp, sizeof tmp, spec, next_dbl(a)); break;
        case 'n': (void)next_int(a); continue;
        default: EMIT(start, (size_t)(f - start)); continue;
        }
        if (k > 0) EMIT(tmp, (size_t)k < sizeof tmp ? (size_t)k : sizeof tmp - 1);
    }
    if (cap) out[n < cap ? n : cap - 1] = 0;
#undef EMIT
    return (int)n;
}

/* ------------------------------------------------------------------ FILE* mapping (bionic __sF / stdin/stdout/stderr) */
#define AR_STD_HANDLE 0xEF000000u
static uint64_t g_sF;        /* guest address of bionic __sF[3] (each FILE is 152 bytes on arm64) */
static FILE *ar_file(uint64_t g) {
    if (g >= AR_STD_HANDLE && g < AR_STD_HANDLE + 3) { FILE *s[3] = {stdin, stdout, stderr}; return s[g - AR_STD_HANDLE]; }
    if (g_sF && g >= g_sF && g < g_sF + 3 * 152) { FILE *s[3] = {stdin, stdout, stderr}; return s[(g - g_sF) / 152]; }
    return (FILE *)G2H(g);
}

/* The /proc and /sys files engines read to size themselves (Unity reads all of these at startup).
 * One CPU: the guest runs on the browser's main thread and cannot start threads yet. */
static void fake_file(const char *path, const char *text) {
    char dir[256];
    snprintf(dir, sizeof dir, "%s", path);
    for (char *q = dir + 1; *q; q++)
        if (*q == '/') { *q = 0; mkdir(dir, 0755); *q = '/'; }
    FILE *f = fopen(path, "w");
    if (f) { fputs(text, f); fclose(f); }
}
static void fake_proc(void) {
    struct stat st;
    if (stat("/proc/cpuinfo", &st) == 0) return;         /* real Linux host (tests): leave it alone */
    fake_file("/proc/cpuinfo", "processor\t: 0\nBogoMIPS\t: 38.40\nFeatures\t: fp asimd evtstrm aes pmull sha1 sha2 "
              "crc32 atomics fphp asimdhp cpuid asimdrdm lrcpc dcpop asimddp\nCPU implementer\t: 0x41\n"
              "CPU architecture: 8\nCPU variant\t: 0x1\nCPU part\t: 0xd0b\nCPU revision\t: 0\n\n"
              "Hardware\t: androidrecomp (WebAssembly)\n");
    fake_file("/proc/meminfo", "MemTotal:        3670016 kB\nMemFree:         2097152 kB\n"
              "MemAvailable:    2621440 kB\nBuffers:               0 kB\nCached:                0 kB\n"
              "SwapTotal:             0 kB\nSwapFree:              0 kB\n");
    /* /proc/self/maps: the game's libraries segment by segment, under their real names (anti-tamper code looks
     * itself up by name, e.g. "libg.so") */
    static char maps[8192];
    size_t mo = 0;
    for (uint32_t li = 0; li < arecomp_n_libs && mo < sizeof maps - 300; li++) {
        const arecomp_lib_info *L = &arecomp_libs[li];
        for (uint32_t k = 0; k < L->phnum && mo < sizeof maps - 300; k++) {
            const arecomp_phdr64 *ph = &L->phdr[k];
            if (ph->p_type != 1) continue;                                   /* PT_LOAD */
            uint64_t lo = (L->bias + ph->p_vaddr) & ~0xFFFull, hi = (L->bias + ph->p_vaddr + ph->p_memsz + 0xFFF) & ~0xFFFull;
            mo += (size_t)snprintf(maps + mo, sizeof maps - mo, "%08llx-%08llx %c%c%cp %08llx fd:00 %u          %s\n",
                                   (unsigned long long)lo, (unsigned long long)hi, ph->p_flags & 4 ? 'r' : '-',
                                   ph->p_flags & 2 ? 'w' : '-', ph->p_flags & 1 ? 'x' : '-',
                                   (unsigned long long)(ph->p_offset & ~0xFFFull), 4242 + li, L->path);
        }
    }
    if (!mo)
        mo += (size_t)snprintf(maps, sizeof maps, "%08x-%08x r-xp 00000000 00:00 0          /data/app/%s/lib/arm64/libgame.so\n",
                               (unsigned)ARECOMP_BASE, (unsigned)(ARECOMP_BASE + ARECOMP_IMAGE_SIZE), ARECOMP_PACKAGE);
    /* the imported functions live at ARECOMP_IMPORT_BASE: show that range as the system libraries' code */
    snprintf(maps + mo, sizeof maps - mo,
             "%08x-%08x r-xp 00000000 fd:00 1024         /apex/com.android.runtime/lib64/bionic/libc.so\n",
             (unsigned)(g_fake_libc_base ? g_fake_libc_base : ARECOMP_IMPORT_BASE), (unsigned)ARECOMP_IMPORT_BASE + 0x100000u);
    fake_file("/proc/self/maps", maps);
    fake_file("/proc/self/status", "Name:\tgame\nState:\tR (running)\nTgid:\t1\nPid:\t1\nPPid:\t0\nThreads:\t1\n"
              "VmRSS:\t  262144 kB\n");
    fake_file("/proc/self/cmdline", ARECOMP_PACKAGE);
    fake_file("/proc/stat", "cpu  100 0 100 1000 0 0 0 0 0 0\ncpu0 100 0 100 1000 0 0 0 0 0 0\n");
    /* connectivity-check files: a header with no entries = "no active connections" (truthful here, and generic) */
    fake_file("/proc/net/tcp", "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n");
    fake_file("/proc/net/tcp6", "  sl  local_address                         remote_address                        st\n");
    fake_file("/proc/net/unix", "Num       RefCount Protocol Flags    Type St Inode Path\n");
    fake_file("/sys/devices/system/cpu/possible", "0\n");
    fake_file("/sys/devices/system/cpu/present", "0\n");
    fake_file("/sys/devices/system/cpu/online", "0\n");
    fake_file("/sys/devices/system/cpu/cpu0/cpu_capacity", "1024\n");
    fake_file("/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_max_freq", "2400000\n");
    fake_file("/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_min_freq", "300000\n");
    fake_file("/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq", "2400000\n");
}

/* int dl_iterate_phdr(int (*cb)(struct dl_phdr_info *, size_t, void *), void *data): libunwind uses it to find
 * the .eh_frame_hdr of the code it unwinds. bionic arm64 dl_phdr_info: addr, name, phdr, phnum (+ adds/subs/tls) */
typedef struct { uint64_t addr, name, phdr; uint16_t phnum, pad[3]; uint64_t adds, subs, tls_modid, tls_data; } guest_dl_phdr_info;
static void shim_dl_iterate_phdr(ARCtx *c) {
    uint64_t cb = ARG(0), data = ARG(1);
    uint64_t lr = c->x[30], sp = c->sp;
    int64_t r = 0;
    for (uint32_t i = 0; i < arecomp_n_libs && !r; i++) {
        guest_dl_phdr_info *info = calloc(1, sizeof *info);
        info->addr = arecomp_libs[i].bias; info->name = H2G(arecomp_libs[i].path);
        info->phdr = H2G(arecomp_libs[i].phdr); info->phnum = (uint16_t)arecomp_libs[i].phnum;
        info->adds = 1; info->tls_modid = 0;
        r = (int64_t)(int32_t)arecomp_invoke(c, (uint32_t)cb, H2G(info), sizeof *info, data, 0);
        free(info);
    }
    c->x[30] = lr; c->sp = sp;
    RET((uint64_t)r);
}

/* Import "functions" live at fake addresses (ARECOMP_IMPORT_BASE + 4*i). Anti-tamper code reads the first bytes
 * of libc functions to spot inline hooks: back that range with real memory holding an ordinary prologue. */
static void back_import_range(void);

void arecomp_posix_init(void) {
    back_import_range();
    fake_proc();
    for (uint32_t i = 0; i < arecomp_n_imports; i++) {
        const arecomp_import_info *im = &arecomp_imports[i];
        if (!im->is_data) continue;
        if (!strcmp(im->name, "__sF")) g_sF = im->addr;
        else if (!strcmp(im->name, "stdin")) put64(im->addr, AR_STD_HANDLE + 0);
        else if (!strcmp(im->name, "stdout")) put64(im->addr, AR_STD_HANDLE + 1);
        else if (!strcmp(im->name, "stderr")) put64(im->addr, AR_STD_HANDLE + 2);
        else if (!strcmp(im->name, "environ")) { uint64_t *e = calloc(2, 8); put64(im->addr, H2G(e)); }
        else if (!strcmp(im->name, "__progname")) put64(im->addr, H2G("game"));
        else if (!strncmp(im->name, "AMEDIAFORMAT_KEY_", 17)) put64(im->addr, H2G(im->name + 17));   /* const char * keys */
    }
}

/* ------------------------------------------------------------------ printf family */
static void out_file(FILE *f, const char *s, int n) { if (n > 0) fwrite(s, 1, (size_t)n, f); fflush(f); }
#define FMT_TO_FILE(file, fmtreg, argsetup)                                                      \
    do { ar_args A; argsetup; char buf[4096]; int n = ar_format(buf, sizeof buf, (const char *)PTR(fmtreg), &A); \
         out_file(file, buf, n < (int)sizeof buf ? n : (int)sizeof buf - 1); RET(n); } while (0)

SHIM(printf)    { FMT_TO_FILE(stdout, 0, args_regs(&A, c, 1)); }
SHIM(vprintf)   { FMT_TO_FILE(stdout, 0, args_va(&A, c, ARG(1))); }
SHIM(fprintf)   { FMT_TO_FILE(ar_file(ARG(0)), 1, args_regs(&A, c, 2)); }
SHIM(vfprintf)  { FMT_TO_FILE(ar_file(ARG(0)), 1, args_va(&A, c, ARG(2))); }
SHIM(sprintf)   { ar_args A; args_regs(&A, c, 2); RET(ar_format(PTR(0), 1 << 20, PTR(1), &A)); }
SHIM(vsprintf)  { ar_args A; args_va(&A, c, ARG(2)); RET(ar_format(PTR(0), 1 << 20, PTR(1), &A)); }
SHIM(snprintf)  { ar_args A; args_regs(&A, c, 3); RET(ar_format(PTR(0), (size_t)ARG(1), PTR(2), &A)); }
SHIM(vsnprintf) { ar_args A; args_va(&A, c, ARG(3)); RET(ar_format(PTR(0), (size_t)ARG(1), PTR(2), &A)); }
SHIM(sprintf_chk)   { ar_args A; args_regs(&A, c, 4); RET(ar_format(PTR(0), (size_t)ARG(2), PTR(3), &A)); }
SHIM(snprintf_chk)  { ar_args A; args_regs(&A, c, 5); RET(ar_format(PTR(0), (size_t)ARG(1), PTR(4), &A)); }
SHIM(vsprintf_chk)  { ar_args A; args_va(&A, c, ARG(4)); RET(ar_format(PTR(0), (size_t)ARG(2), PTR(3), &A)); }
SHIM(vsnprintf_chk) { ar_args A; args_va(&A, c, ARG(5)); RET(ar_format(PTR(0), (size_t)ARG(1), PTR(4), &A)); }
SHIM(asprintf) {
    ar_args A, B; args_regs(&A, c, 2); B = A;
    int n = ar_format(NULL, 0, PTR(1), &A);
    char *p = malloc((size_t)n + 1); ar_format(p, (size_t)n + 1, PTR(1), &B);
    put64(ARG(0), H2G(p)); RET(n);
}
SHIM(vasprintf) {
    ar_args A, B; args_va(&A, c, ARG(2)); B = A;
    int n = ar_format(NULL, 0, PTR(1), &A);
    char *p = malloc((size_t)n + 1); ar_format(p, (size_t)n + 1, PTR(1), &B);
    put64(ARG(0), H2G(p)); RET(n);
}
static const char *prio(int p) { static const char *n[] = {"?", "?", "V", "D", "I", "W", "E", "F", "S"}; return (p >= 0 && p <= 8) ? n[p] : "?"; }
SHIM(alog_print) {
    ar_args A; args_regs(&A, c, 3); char buf[4096]; ar_format(buf, sizeof buf, PTR(2), &A);
    fprintf(stderr, "[%s/%s] %s\n", prio((int)ARG(0)), ARG(1) ? (const char *)PTR(1) : "", buf); RET(1);
}
SHIM(alog_vprint) {
    ar_args A; args_va(&A, c, ARG(3)); char buf[4096]; ar_format(buf, sizeof buf, PTR(2), &A);
    fprintf(stderr, "[%s/%s] %s\n", prio((int)ARG(0)), ARG(1) ? (const char *)PTR(1) : "", buf); RET(1);
}
SHIM(alog_buf_print) {
    ar_args A; args_regs(&A, c, 4); char buf[4096]; ar_format(buf, sizeof buf, PTR(3), &A);
    fprintf(stderr, "[%s/%s] %s\n", prio((int)ARG(1)), ARG(2) ? (const char *)PTR(2) : "", buf); RET(1);
}
SHIM(alog_assert) {
    ar_args A; args_regs(&A, c, 3); char buf[4096] = "";
    if (ARG(2)) ar_format(buf, sizeof buf, PTR(2), &A);
    fprintf(stderr, "[ASSERT/%s] %s %s\n", ARG(1) ? (const char *)PTR(1) : "", ARG(0) ? (const char *)PTR(0) : "", buf);
    abort();
}
SHIM(puts)    { RET(puts(PTR(0))); }
SHIM(putchar) { RET(putchar((int)ARG(0))); }

/* sscanf: one conversion at a time through the host sscanf, storing with guest (LP64) sizes */
static int ar_scan(const char *in, const char *f, ar_args *a) {
    int assigned = 0;
    const char *p = in;
    while (*f) {
        if (isspace((unsigned char)*f)) { while (isspace((unsigned char)*p)) p++; f++; continue; }
        if (*f != '%') { if (*p != *f) break; p++; f++; continue; }
        f++;
        if (*f == '%') { if (*p != '%') break; p++; f++; continue; }
        int skip = 0; if (*f == '*') { skip = 1; f++; }
        char spec[32] = "%"; size_t sl = 1;
        while (isdigit((unsigned char)*f) && sl < 10) spec[sl++] = *f++;
        int len = 0;
        while (*f == 'h' || *f == 'l' || *f == 'z' || *f == 'j' || *f == 't' || *f == 'L' || *f == 'q') {
            if (*f == 'h') len = len == 2 ? 1 : 2; else if (*f == 'L') len = 4; else len = 3;
            f++;
        }
        char conv = *f++;
        if (conv == '[') {                                   /* copy the scanset verbatim */
            spec[sl++] = '[';
            if (*f == '^') spec[sl++] = *f++;
            if (*f == ']') spec[sl++] = *f++;
            while (*f && *f != ']' && sl < 28) spec[sl++] = *f++;
            if (*f == ']') f++;
            spec[sl++] = ']';
        } else spec[sl++] = conv;
        int used = 0, ok;
        spec[sl] = 0; strcat(spec, "%n");
        if (conv == 'd' || conv == 'i' || conv == 'u' || conv == 'x' || conv == 'X' || conv == 'o') {
            long long v = 0; char s2[40]; snprintf(s2, sizeof s2, "%.*sll%c%%n", (int)(strchr(spec, conv) - spec), spec, conv);
            ok = sscanf(p, s2, &v, &used);
            if (ok != 1) break;
            if (!skip) { uint64_t dst = next_int(a); if (len == 3) put64(dst, (uint64_t)v);
                         else if (len == 2) { int16_t s16 = (int16_t)v; memcpy(G2H(dst), &s16, 2); }
                         else if (len == 1) { int8_t s8 = (int8_t)v; memcpy(G2H(dst), &s8, 1); }
                         else put32(dst, (uint32_t)v); assigned++; }
        } else if (conv == 'f' || conv == 'e' || conv == 'g' || conv == 'E' || conv == 'G' || conv == 'a') {
            double d = 0; char s2[40]; snprintf(s2, sizeof s2, "%.*sl%c%%n", (int)(strchr(spec, conv) - spec), spec, conv);
            ok = sscanf(p, s2, &d, &used);
            if (ok != 1) break;
            if (!skip) { uint64_t dst = next_int(a); if (len >= 3) memcpy(G2H(dst), &d, 8); else { float fl = (float)d; memcpy(G2H(dst), &fl, 4); } assigned++; }
        } else if (conv == 's' || conv == 'c' || conv == '[') {
            char *dst = skip ? NULL : (char *)G2H(next_int(a));
            char tmpbuf[4096];
            ok = sscanf(p, spec, dst ? dst : tmpbuf, &used);
            if (ok != 1) break;
            if (!skip) assigned++;
        } else if (conv == 'n') {
            if (!skip) put32(next_int(a), (uint32_t)(p - in));
            continue;
        } else break;
        p += used;
    }
    return assigned ? assigned : (*p ? 0 : -1);
}
SHIM(sscanf)  { ar_args A; args_regs(&A, c, 2); RET((int64_t)ar_scan(PTR(0), PTR(1), &A)); }
SHIM(vsscanf) { ar_args A; args_va(&A, c, ARG(2)); RET((int64_t)ar_scan(PTR(0), PTR(1), &A)); }

/* ------------------------------------------------------------------ stdio */
/* file access log: every distinct path once, with the result (where Unity looks for its data) */
void arecomp_note_path(const char *op, const char *path, long result) {
    static uint32_t seen[2048];
    static int n;
    if (!path || n >= 400) return;
    uint32_t h = 2166136261u;
    for (const char *s = op; *s; s++) h = (h ^ (uint8_t)*s) * 16777619u;
    for (const char *s = path; *s; s++) h = (h ^ (uint8_t)*s) * 16777619u;
    h |= 1;
    for (int i = 0; i < 2048; i++) {
        uint32_t k = (h + (uint32_t)i) & 2047;
        if (seen[k] == h) return;
        if (!seen[k]) { seen[k] = h; break; }
    }
    n++;
    if (result < 0) fprintf(stderr, "[file] %s %s -> FAILED (%s)\n", op, path, strerror(errno));
    else fprintf(stderr, "[file] %s %s -> ok\n", op, path);
    if (n == 400) fprintf(stderr, "[file] (further file accesses not logged)\n");
}
#define NOTE(op, p, r) do { int e_ = errno; arecomp_note_path(op, (const char *)(p), (long)(r)); errno = e_; } while (0)
/* reads of the Unity APK are traced (first few hundred) so a failing asset lookup can be diagnosed from the page log */
static int g_fdbg; static FILE *g_fdbg_f;
#define FDBG(f) (g_fdbg > 0 && (f) != stdin && g_fdbg--)
static void fdbg_hex(const void *p, size_t n) {
    const uint8_t *b = p; char t[100]; size_t k = n < 24 ? n : 24, o = 0;
    for (size_t i = 0; i < k; i++) o += (size_t)snprintf(t + o, sizeof t - o, "%02x", b[i]);
    t[o] = 0; fprintf(stderr, " [%s%s]\n", t, n > k ? ".." : "");
}
/* Saves: every path the game opens for writing is handed to the page, which mirrors it into IndexedDB
 * (main_web.c). The asset cache is written by host code, not through these shims, so it is never included. */
void arecomp_save_track(const char *path) {
#if defined(__EMSCRIPTEN__) && !defined(ARECOMP_HEADLESS)
    if (!path || !*path) return;
    char abs[1024];
    if (path[0] != '/') { char cwd[512]; if (!getcwd(cwd, sizeof cwd)) return; snprintf(abs, sizeof abs, "%s/%s", cwd, path); }
    else snprintf(abs, sizeof abs, "%s", path);
    if (!strncmp(abs, "/dev/", 5) || !strncmp(abs, "/proc/", 6) || !strncmp(abs, "/tmp/", 5) || !strncmp(abs, "/sys/", 5)) return;
    enum { N = 512 };
    static uint32_t seen[N]; static volatile int lock;
    uint32_t h = 2166136261u;
    for (const char *q = abs; *q; q++) h = (h ^ (uint8_t)*q) * 16777619u;
    h |= 1;
    while (__atomic_exchange_n(&lock, 1, __ATOMIC_ACQUIRE)) { }
    int known = 0;
    for (int i = 0; i < N; i++) { uint32_t k = (h + i) % N; if (seen[k] == h) { known = 1; break; } if (!seen[k]) { seen[k] = h; break; } }
    __atomic_store_n(&lock, 0, __ATOMIC_RELEASE);
    if (known) return;
    static int nlog;
    if (nlog++ < 40) fprintf(stderr, "[save] tracking %s\n", abs);
    MAIN_THREAD_ASYNC_EM_ASM({ if (Module.arSaveAdd) Module.arSaveAdd(UTF8ToString($0)); _free($0); }, strdup(abs));
#else
    (void)path;
#endif
}
extern void arecomp_lazy_dir(const char *dir);
extern int arecomp_lazy_size(const char *path, long long *size);
extern void arecomp_lazy_open(const char *path);
extern void arecomp_lazy_fd(const char *path, int fd, int flags);
extern int arecomp_rfd(int fd);
extern long long arecomp_rsize(int fd);
extern void arecomp_rclose(int fd);
extern long long arecomp_rseek(int fd, long long off, int whence);
extern long long arecomp_rread(int fd, void *buf, long long n, long long off);
static ssize_t ar_pread(int fd, void *b, size_t n, off_t o) { return arecomp_rfd(fd) ? (ssize_t)arecomp_rread(fd, b, (long long)n, (long long)o) : pread(fd, b, n, o); }
static void lazy_stat(const char *p, struct stat *s) { long long z; if (arecomp_lazy_size(p, &z)) s->st_size = (off_t)z; }
#define WRITE_MODE(m) ((m) && (strchr((m), 'w') || strchr((m), 'a') || strchr((m), '+')))
SHIM(fopen) {   /* a read-mode miss is served from the APK's assets on demand (shim_assets.c) */
    const char *p_ = PTR(0), *m_ = PTR(1);
    arecomp_lazy_open(p_);
    FILE *f = fopen(p_, m_);
    if (!f && !(m_ && (strchr(m_, 'w') || strchr(m_, 'a') || strchr(m_, '+')))) { arecomp_asset_probe(p_); f = fopen(p_, m_); }
    if (f && strstr(p_, "base.apk") && !g_fdbg_f) { g_fdbg = 300; g_fdbg_f = f; }
    if (f && WRITE_MODE(m_)) arecomp_save_track(p_);
    NOTE("fopen", p_, f ? 0 : -1); RET(H2G(f));
}
SHIM(fdopen)   { RET(H2G(fdopen((int)ARG(0), PTR(1)))); }
SHIM(freopen)  { RET(H2G(freopen(PTR(0), PTR(1), ar_file(ARG(2))))); }
SHIM(fclose)   { FILE *f = ar_file(ARG(0)); if (f == g_fdbg_f) g_fdbg_f = NULL; RET(f == stdin || f == stdout || f == stderr ? 0 : fclose(f)); }
SHIM(fread)    { FILE *f_ = ar_file(ARG(3)); size_t r_ = fread(PTR(0), (size_t)ARG(1), (size_t)ARG(2), f_); if (FDBG(f_)) { fprintf(stderr, "[read] %llu at %ld -> %zu", (unsigned long long)(ARG(1) * ARG(2)), ftell(f_) - (long)(r_ * ARG(1)), r_); fdbg_hex(PTR(0), r_ * (size_t)ARG(1)); } RET(r_); }
SHIM(fwrite)   { RET(fwrite(PTR(0), (size_t)ARG(1), (size_t)ARG(2), ar_file(ARG(3)))); }
SHIM(fseek)    { RET(fseek(ar_file(ARG(0)), (long)(int64_t)ARG(1), (int)ARG(2))); }
SHIM(fseeko)   { RET(fseeko(ar_file(ARG(0)), (off_t)(int64_t)ARG(1), (int)ARG(2))); }
SHIM(ftell)    { RET((int64_t)ftell(ar_file(ARG(0)))); }
SHIM(ftello)   { RET((int64_t)ftello(ar_file(ARG(0)))); }
SHIM(fflush)   { RET(fflush(ARG(0) ? ar_file(ARG(0)) : NULL)); }
SHIM(fgets)    { RET(H2G(fgets(PTR(0), (int)ARG(1), ar_file(ARG(2))))); }
SHIM(fputs)    { RET(fputs(PTR(0), ar_file(ARG(1)))); }
SHIM(fputc)    { RET(fputc((int)ARG(0), ar_file(ARG(1)))); }
SHIM(fgetc)    { RET((int64_t)fgetc(ar_file(ARG(0)))); }
SHIM(ungetc)   { RET((int64_t)ungetc((int)ARG(0), ar_file(ARG(1)))); }
SHIM(feof)     { RET(feof(ar_file(ARG(0)))); }
SHIM(ferror)   { RET(ferror(ar_file(ARG(0)))); }
SHIM(clearerr) { clearerr(ar_file(ARG(0))); }
SHIM(rewind)   { rewind(ar_file(ARG(0))); }
SHIM(fileno)   { RET(fileno(ar_file(ARG(0)))); }
SHIM(setvbuf)  { RET(0); }
SHIM(remove)   { RET(remove(PTR(0))); }
SHIM(rename)   { int r = rename(PTR(0), PTR(1)); if (!r) { arecomp_save_track(PTR(0)); arecomp_save_track(PTR(1)); } RET(r); }
SHIM(tmpfile)  { RET(H2G(tmpfile())); }

/* ------------------------------------------------------------------ unistd / fcntl / stat / dirent */
static int open_flags(int g) {
    int h = g & (O_ACCMODE | O_CREAT | O_EXCL | O_NOCTTY | O_TRUNC | O_APPEND | O_NONBLOCK | O_CLOEXEC);
    if (g & 040000) h |= O_DIRECTORY;      /* arm64 generic values */
    if (g & 0100000) h |= O_NOFOLLOW;
    return h;
}
SHIM(open) {    /* same on-demand rule: only a plain read open can be answered from the APK */
    int flags_ = (int)ARG(1);
    int r = open(PTR(0), open_flags(flags_), (mode_t)ARG(2));
    if (r < 0 && (flags_ & 3) == 0) { arecomp_asset_probe(PTR(0)); r = open(PTR(0), open_flags(flags_), (mode_t)ARG(2)); }
    if (r >= 0) arecomp_lazy_fd(PTR(0), r, flags_);
    if (r >= 0 && ((flags_ & 3) || (flags_ & 0100))) arecomp_save_track(PTR(0));   /* write access or O_CREAT */
    NOTE("open", PTR(0), r); RET((int64_t)r);
}
SHIM(open_2)  { int r = open(PTR(0), open_flags((int)ARG(1))); if (r >= 0) arecomp_lazy_fd(PTR(0), r, (int)ARG(1)); NOTE("open", PTR(0), r); RET((int64_t)r); }
SHIM(openat)  { int r = openat((int)ARG(0), PTR(1), open_flags((int)ARG(2)), (mode_t)ARG(3)); if (r >= 0 && ((const char *)PTR(1))[0] == '/') arecomp_lazy_fd(PTR(1), r, (int)ARG(2)); NOTE("openat", PTR(1), r);
                if (r >= 0 && (((int)ARG(2) & 3) || ((int)ARG(2) & 0100)) && ((const char *)PTR(1))[0] == '/') arecomp_save_track(PTR(1));
                RET((int64_t)r); }
/* ----------------------------------------------------------------- local channel fds (socketpair / pipe / eventfd)
 * A game-independent, in-process IPC layer: no data ever leaves the process. Engines use socketpair and pipes as
 * "self-pipes" to wake a thread that is blocked in poll()/select() (the common pattern for a GL/render or audio
 * thread). Emscripten's MEMFS has no pipe/socketpair, so the guest's calls returned ENOSYS and those wakeups were
 * lost. Channel fds live in a reserved high range so they never collide with real (MEMFS) fds; read/write/close/
 * poll/select/fcntl check for them first and fall through to the host otherwise. This has nothing to do with any
 * network host and carries no traffic off-device. */
#include <pthread.h>
#include <poll.h>
#include <sys/select.h>

#define AR_CH_BASE   0x40000000
#define AR_CH_MAX    256
#define AR_CH_CAP    (64 * 1024)

typedef struct {                 /* one direction: a byte ring with reference counts on each end */
    uint8_t *buf; uint32_t head, len; int writers, readers;
} ch_pipe;
typedef struct {
    int used, nonblock, is_event;
    ch_pipe *rd, *wr;            /* socketpair: rd/wr are two different pipes; pipe(): one has only rd, other only wr */
    uint64_t ev;                 /* eventfd counter */
} ch_ep;

static ch_ep g_ch[AR_CH_MAX];
static pthread_mutex_t g_ch_lock = PTHREAD_MUTEX_INITIALIZER;

static int ch_is(int fd) { return fd >= AR_CH_BASE && fd < AR_CH_BASE + AR_CH_MAX; }
static ch_ep *ch_ep_of(int fd) { return ch_is(fd) ? &g_ch[fd - AR_CH_BASE] : NULL; }

static int ch_new_ep(void) {
    for (int i = 0; i < AR_CH_MAX; i++)
        if (!g_ch[i].used) { memset(&g_ch[i], 0, sizeof g_ch[i]); g_ch[i].used = 1; return AR_CH_BASE + i; }
    return -1;
}
static ch_pipe *ch_new_pipe(void) {
    ch_pipe *p = calloc(1, sizeof *p); if (p) p->buf = malloc(AR_CH_CAP); return p;
}

/* readable/writable with the table already locked */
static int ch_can_read(ch_ep *e) { return e->is_event ? e->ev != 0 : (e->rd && (e->rd->len > 0 || e->rd->writers == 0)); }
static int ch_can_write(ch_ep *e) { return e->is_event ? 1 : (e->wr && (e->wr->len < AR_CH_CAP || e->wr->readers == 0)); }

static int64_t ch_read(ch_ep *e, void *dst, size_t n) {
    pthread_mutex_lock(&g_ch_lock);
    if (e->is_event) {
        int64_t r = -1;
        if (n >= 8) {
            while (e->ev == 0) {                         /* bounded wait so a worker thread isn't stuck forever */
                if (e->nonblock) { errno = EAGAIN; pthread_mutex_unlock(&g_ch_lock); return -1; }
                pthread_mutex_unlock(&g_ch_lock); sched_yield(); pthread_mutex_lock(&g_ch_lock);
            }
            memcpy(dst, &e->ev, 8); e->ev = 0; r = 8;
        } else errno = EINVAL;
        pthread_mutex_unlock(&g_ch_lock); return r;
    }
    ch_pipe *p = e->rd;
    if (!p) { pthread_mutex_unlock(&g_ch_lock); errno = EBADF; return -1; }
    while (p->len == 0) {
        if (p->writers == 0) { pthread_mutex_unlock(&g_ch_lock); return 0; }   /* all writers gone -> EOF */
        if (e->nonblock) { pthread_mutex_unlock(&g_ch_lock); errno = EAGAIN; return -1; }
        pthread_mutex_unlock(&g_ch_lock); sched_yield(); pthread_mutex_lock(&g_ch_lock);
    }
    size_t got = p->len < n ? p->len : n;
    for (size_t i = 0; i < got; i++) ((uint8_t *)dst)[i] = p->buf[(p->head + i) % AR_CH_CAP];
    p->head = (uint32_t)((p->head + got) % AR_CH_CAP); p->len -= (uint32_t)got;
    pthread_mutex_unlock(&g_ch_lock); return (int64_t)got;
}
static int64_t ch_write(ch_ep *e, const void *src, size_t n) {
    pthread_mutex_lock(&g_ch_lock);
    if (e->is_event) { uint64_t v = 0; if (n >= 8) memcpy(&v, src, 8); e->ev += v; pthread_mutex_unlock(&g_ch_lock); return n >= 8 ? 8 : -1; }
    ch_pipe *p = e->wr;
    if (!p) { pthread_mutex_unlock(&g_ch_lock); errno = EBADF; return -1; }
    if (p->readers == 0) { pthread_mutex_unlock(&g_ch_lock); errno = EPIPE; return -1; }
    size_t space;
    while ((space = AR_CH_CAP - p->len) == 0) {
        if (e->nonblock) { pthread_mutex_unlock(&g_ch_lock); errno = EAGAIN; return -1; }
        pthread_mutex_unlock(&g_ch_lock); sched_yield(); pthread_mutex_lock(&g_ch_lock);
        if (p->readers == 0) { pthread_mutex_unlock(&g_ch_lock); errno = EPIPE; return -1; }
    }
    size_t put = n < space ? n : space;
    for (size_t i = 0; i < put; i++) p->buf[(p->head + p->len + i) % AR_CH_CAP] = ((const uint8_t *)src)[i];
    p->len += (uint32_t)put;
    pthread_mutex_unlock(&g_ch_lock); return (int64_t)put;
}
static int ch_close(int fd) {
    ch_ep *e = ch_ep_of(fd); if (!e || !e->used) { errno = EBADF; return -1; }
    pthread_mutex_lock(&g_ch_lock);
    if (e->rd) { if (--e->rd->readers <= 0 && e->rd->writers <= 0) { free(e->rd->buf); free(e->rd); } }
    if (e->wr) { if (--e->wr->writers <= 0 && e->wr->readers <= 0) { free(e->wr->buf); free(e->wr); } }
    memset(e, 0, sizeof *e);
    pthread_mutex_unlock(&g_ch_lock); return 0;
}

SHIM(close)   { int fd = (int)ARG(0); if(arnet_is(fd)){RET(arnet_close(fd));return;} if (ch_is(fd)) { RET((int64_t)ch_close(fd)); return; } arecomp_rclose(fd); RET((int64_t)close(fd)); }
SHIM(read)    { int fd = (int)ARG(0); if(arnet_is(fd)){RET(arnet_read(fd,PTR(1),(size_t)ARG(2),0));return;} ch_ep *e = ch_ep_of(fd);
                if (e) { RET(e->used ? ch_read(e, PTR(1), (size_t)ARG(2)) : (errno = EBADF, -1)); return; }
                if (arecomp_rfd(fd)) { RET(arecomp_rread(fd, PTR(1), (long long)ARG(2), -1)); return; }
                RET((int64_t)read(fd, PTR(1), (size_t)ARG(2))); }
SHIM(write)   { int fd = (int)ARG(0); if(arnet_is(fd)){RET(arnet_write(fd,PTR(1),(size_t)ARG(2),0));return;} ch_ep *e = ch_ep_of(fd);
                if (e) { RET(e->used ? ch_write(e, PTR(1), (size_t)ARG(2)) : (errno = EBADF, -1)); return; }
                RET((int64_t)write(fd, PTR(1), (size_t)ARG(2))); }

/* socketpair(domain, type, protocol, int sv[2]): two endpoints, each reads one pipe and writes the other */
SHIM(socketpair) {
    pthread_mutex_lock(&g_ch_lock);
    int a = ch_new_ep(), b = a < 0 ? -1 : ch_new_ep();
    ch_pipe *p = ch_new_pipe(), *q = ch_new_pipe();
    if (a < 0 || b < 0 || !p || !q) { if (a >= 0) g_ch[a - AR_CH_BASE].used = 0; if (b >= 0) g_ch[b - AR_CH_BASE].used = 0;
        free(p ? p->buf : 0); free(p); free(q ? q->buf : 0); free(q); pthread_mutex_unlock(&g_ch_lock); errno = EMFILE; RET(-1); return; }
    p->readers = p->writers = 1; q->readers = q->writers = 1;
    g_ch[a - AR_CH_BASE].rd = p; g_ch[a - AR_CH_BASE].wr = q;
    g_ch[b - AR_CH_BASE].rd = q; g_ch[b - AR_CH_BASE].wr = p;
    if (((int)ARG(1)) & 0x800) g_ch[a - AR_CH_BASE].nonblock = g_ch[b - AR_CH_BASE].nonblock = 1;   /* SOCK_NONBLOCK */
    pthread_mutex_unlock(&g_ch_lock);
    int32_t sv[2] = {a, b}; memcpy(PTR(3), sv, 8);
    RET(0);
}
/* pipe/pipe2(int fds[2]): fds[0] read end, fds[1] write end, one shared buffer */
static void ch_do_pipe(ARCtx *c, int flags) {
    pthread_mutex_lock(&g_ch_lock);
    int r = ch_new_ep(), w = r < 0 ? -1 : ch_new_ep();
    ch_pipe *p = ch_new_pipe();
    if (r < 0 || w < 0 || !p) { if (r >= 0) g_ch[r - AR_CH_BASE].used = 0; if (w >= 0) g_ch[w - AR_CH_BASE].used = 0;
        free(p ? p->buf : 0); free(p); pthread_mutex_unlock(&g_ch_lock); errno = EMFILE; RET(-1); return; }
    p->readers = 1; p->writers = 1;
    g_ch[r - AR_CH_BASE].rd = p; g_ch[w - AR_CH_BASE].wr = p;
    if (flags & 0x800) g_ch[r - AR_CH_BASE].nonblock = g_ch[w - AR_CH_BASE].nonblock = 1;   /* O_NONBLOCK */
    pthread_mutex_unlock(&g_ch_lock);
    int32_t fds[2] = {r, w}; memcpy(PTR(0), fds, 8);
    RET(0);
}
/* eventfd(count, flags): a 64-bit counter fd, read drains it, write adds */
SHIM(eventfd) {
    pthread_mutex_lock(&g_ch_lock);
    int fd = ch_new_ep();
    if (fd < 0) { pthread_mutex_unlock(&g_ch_lock); errno = EMFILE; RET(-1); return; }
    ch_ep *e = ch_ep_of(fd); e->is_event = 1; e->ev = ARG(0);
    if (((int)ARG(1)) & 0x800) e->nonblock = 1;    /* EFD_NONBLOCK */
    pthread_mutex_unlock(&g_ch_lock);
    RET(fd);
}

/* poll on local fds (channels ask the layer; real fds are treated as always ready, as before). A bounded wait lets
 * a self-pipe wake actually arrive instead of spinning the caller. */
SHIM(poll) {
    uint64_t pfds = ARG(0); uint32_t nfds = (uint32_t)ARG(1); int timeout = (int)ARG(2);
    double deadline = timeout < 0 ? 1e18 : (double)arecomp_counter() / 1e6 + timeout;
    for (;;) {
        int ready = 0;
        for (uint32_t i = 0; i < nfds; i++) {
            uint8_t *pf = (uint8_t *)G2H(pfds + i * 8u);
            int32_t fd; int16_t ev; memcpy(&fd, pf, 4); memcpy(&ev, pf + 4, 2);
            int16_t re = 0;
            ch_ep *e = ch_ep_of(fd);
            if (fd < 0) { memcpy(pf + 6, &re, 2); continue; }
            if (e) {
                if (!e->used) re = 0x20 /*POLLNVAL*/;
                else { pthread_mutex_lock(&g_ch_lock);
                    if ((ev & 0x1) && ch_can_read(e)) re |= 0x1;      /* POLLIN */
                    if ((ev & 0x4) && ch_can_write(e)) re |= 0x4;     /* POLLOUT */
                    pthread_mutex_unlock(&g_ch_lock); }
            } else if(arnet_is(fd)) re = arnet_poll(fd,ev);
            else { struct pollfd hp={fd,ev,0}; poll(&hp,1,0); re=hp.revents; } /* host descriptors */
            memcpy(pf + 6, &re, 2);
            if (re) ready++;
        }
        if (ready || timeout == 0 || (double)arecomp_counter() / 1e6 >= deadline) { RET(ready); return; }
        sched_yield();
    }
}
/* select implemented over the same readiness check for the fds the guest asks about */
SHIM(select) {
    int nfds=(int)ARG(0);
    if(nfds<0 || nfds>1024){errno=EINVAL;RET(-1);return;}
    uint8_t *sets[3]={ARG(1)?PTR(1):0,ARG(2)?PTR(2):0,ARG(3)?PTR(3):0};
    uint8_t result[3][128];int nbytes=(nfds+7)/8;
    double deadline=1e30;
    if(ARG(4)) {int64_t tv[2];memcpy(tv,PTR(4),16);
        if(tv[0]<0 || tv[1]<0 || tv[1]>=1000000){errno=EINVAL;RET(-1);return;}
        deadline=(double)arecomp_counter()/1e6+(double)tv[0]*1000+tv[1]/1000.0;}
    for(;;){
        int ready=0;memset(result,0,sizeof result);
        for(int fd=0;fd<nfds;fd++){
            int bit=1<<(fd&7),idx=fd>>3,ev=0;
            if(sets[0]&&(sets[0][idx]&bit))ev|=1;
            if(sets[1]&&(sets[1][idx]&bit))ev|=4;
            if(sets[2]&&(sets[2][idx]&bit))ev|=2;
            if(!ev)continue;
            int re;
            if(arnet_is(fd)) re=arnet_poll(fd,ev);
            else {struct pollfd p={fd,ev,0};poll(&p,1,0);re=p.revents;}
            if(re&32){errno=EBADF;RET(-1);return;}
            int masks[3]={1|8|16,4|8,2};
            for(int j=0;j<3;j++)if(sets[j]&&(sets[j][idx]&bit)&&(re&masks[j])){result[j][idx]|=bit;ready++;}
        }
        if(ready || (double)arecomp_counter()/1e6>=deadline){
            for(int j=0;j<3;j++)if(sets[j])memcpy(sets[j],result[j],nbytes);
            RET(ready);return;
        }
        usleep(1000);
    }
}
SHIM(pread)   { RET((int64_t)ar_pread((int)ARG(0), PTR(1), (size_t)ARG(2), (off_t)(int64_t)ARG(3))); }
SHIM(pwrite)  { RET((int64_t)pwrite((int)ARG(0), PTR(1), (size_t)ARG(2), (off_t)(int64_t)ARG(3))); }
SHIM(lseek)   { if (arecomp_rfd((int)ARG(0))) { long long p_ = arecomp_rseek((int)ARG(0), (long long)(int64_t)ARG(1), (int)ARG(2)); if (p_ < 0) errno = EINVAL; RET(p_); return; }
                RET((int64_t)lseek((int)ARG(0), (off_t)(int64_t)ARG(1), (int)ARG(2))); }
SHIM(fsync)   { RET(0); }
SHIM(ftruncate) { RET((int64_t)ftruncate((int)ARG(0), (off_t)(int64_t)ARG(1))); }
SHIM(unlink)  { RET((int64_t)unlink(PTR(0))); }
SHIM(rmdir)   { RET((int64_t)rmdir(PTR(0))); }
SHIM(mkdir)   { RET((int64_t)mkdir(PTR(0), (mode_t)ARG(1))); }
SHIM(access)  { int r = access(PTR(0), (int)ARG(1)); if (r) { arecomp_asset_probe(PTR(0)); r = access(PTR(0), (int)ARG(1)); } NOTE("access", PTR(0), r); RET((int64_t)r); }
SHIM(getcwd)  { RET(H2G(getcwd(PTR(0), (size_t)ARG(1)))); }
SHIM(chdir)   { RET((int64_t)chdir(PTR(0))); }
SHIM(realpath){ RET(H2G(realpath(PTR(0), PTR(1)))); }
SHIM(isatty)  { RET(0); }
SHIM(dup)     { RET((int64_t)dup((int)ARG(0))); }
SHIM(dup2)    { RET((int64_t)dup2((int)ARG(0), (int)ARG(1))); }
SHIM(pipe)    { ch_do_pipe(c, 0); }
SHIM(pipe2)   { ch_do_pipe(c, (int)ARG(1)); }
SHIM(fcntl)   {
    int fd = (int)ARG(0), cmd = (int)ARG(1);
    if(arnet_is(fd)){RET(arnet_fcntl(fd,cmd,(int)ARG(2)));return;}
    ch_ep *e = ch_ep_of(fd);
    if (e && e->used) {                          /* nonblocking flag on channel fds */
        if (cmd == 3) { RET(e->nonblock ? 0x800 : 0); return; }           /* F_GETFL */
        if (cmd == 4) { e->nonblock = (ARG(2) & 0x800) ? 1 : 0; RET(0); return; }  /* F_SETFL */
        if (cmd == 1) { RET(0); return; }                                 /* F_GETFD */
        RET(0); return;
    }
    RET(0);
}
SHIM(ioctl)   {
    int fd = (int)ARG(0); unsigned req = (unsigned)ARG(1);
    if(arnet_is(fd) && req==0x5421){if(!ARG(2)){errno=EFAULT;RET(-1);return;} int on;memcpy(&on,PTR(2),4);RET(arnet_fcntl(fd,4,on?0x800:0));return;}
    ch_ep *e = ch_ep_of(fd);
    if (e && e->used && req == 0x5421 /*FIONBIO*/) { int on = 0; if (ARG(2)) memcpy(&on, PTR(2), 4); e->nonblock = on ? 1 : 0; RET(0); return; }
    errno = ENOTTY; RET(-1);
}

static void stat_to_guest(uint64_t g, const struct stat *s) {   /* asm-generic struct stat, 128 bytes */
    uint8_t b[128] = {0};
    uint64_t v; uint32_t w; int64_t i;
    v = s->st_dev; memcpy(b + 0, &v, 8); v = s->st_ino; memcpy(b + 8, &v, 8);
    w = s->st_mode; memcpy(b + 16, &w, 4); w = (uint32_t)s->st_nlink; memcpy(b + 20, &w, 4);
    w = s->st_uid; memcpy(b + 24, &w, 4); w = s->st_gid; memcpy(b + 28, &w, 4);
    v = s->st_rdev; memcpy(b + 32, &v, 8); i = s->st_size; memcpy(b + 48, &i, 8);
    w = (uint32_t)s->st_blksize; memcpy(b + 56, &w, 4); i = s->st_blocks; memcpy(b + 64, &i, 8);
    i = s->st_atim.tv_sec; memcpy(b + 72, &i, 8); i = s->st_atim.tv_nsec; memcpy(b + 80, &i, 8);
    i = s->st_mtim.tv_sec; memcpy(b + 88, &i, 8); i = s->st_mtim.tv_nsec; memcpy(b + 96, &i, 8);
    i = s->st_ctim.tv_sec; memcpy(b + 104, &i, 8); i = s->st_ctim.tv_nsec; memcpy(b + 112, &i, 8);
    memcpy(G2H(g), b, sizeof b);
}
SHIM(stat)    { struct stat s; int r = stat(PTR(0), &s); if (r) { arecomp_asset_probe(PTR(0)); r = stat(PTR(0), &s); } NOTE("stat", PTR(0), r); if (!r) { lazy_stat(PTR(0), &s); stat_to_guest(ARG(1), &s); } RET((int64_t)r); }
SHIM(lstat)   { struct stat s; int r = lstat(PTR(0), &s); NOTE("stat", PTR(0), r); if (!r) lazy_stat(PTR(0), &s); if (!r) stat_to_guest(ARG(1), &s); RET((int64_t)r); }
SHIM(fstat)   { struct stat s; int r = fstat((int)ARG(0), &s); if (!r && arecomp_rfd((int)ARG(0))) s.st_size = (off_t)arecomp_rsize((int)ARG(0)); if (!r) stat_to_guest(ARG(1), &s); RET((int64_t)r); }
SHIM(fstatat) { struct stat s; int r = fstatat((int)ARG(0), PTR(1), &s, (int)ARG(3)); if (!r && ((const char *)PTR(1))[0] == '/') lazy_stat(PTR(1), &s); if (!r) stat_to_guest(ARG(2), &s); RET((int64_t)r); }

static uint8_t g_dirent[280];     /* arm64: d_ino u64, d_off i64, d_reclen u16, d_type u8, d_name[256] */
SHIM(opendir)  { arecomp_lazy_dir(PTR(0)); DIR *d = opendir(PTR(0)); if (!d) { arecomp_asset_probe(PTR(0)); d = opendir(PTR(0)); } NOTE("opendir", PTR(0), d ? 0 : -1); RET(H2G(d)); }
SHIM(closedir) { RET((int64_t)closedir(PTR(0))); }
SHIM(rewinddir){ rewinddir(PTR(0)); }
SHIM(readdir) {
    struct dirent *d = readdir(PTR(0));
    if (!d) { RET(0); return; }
    memset(g_dirent, 0, sizeof g_dirent);
    uint64_t ino = d->d_ino; uint16_t rl = 280; memcpy(g_dirent, &ino, 8); memcpy(g_dirent + 16, &rl, 2);
    g_dirent[18] = d->d_type; strncpy((char *)g_dirent + 19, d->d_name, 255);
    RET(H2G(g_dirent));
}

/* ------------------------------------------------------------------ memory mapping (single address space) */
/* ---- big anonymous maps: an address-space allocator on top of sbrk ----
 * WebAssembly has no virtual memory, but pages of linear memory the program never touches cost no RAM in the
 * browser; what runs out is ADDRESS SPACE (3.5 GB here). So:
 *  - big anonymous maps come straight from sbrk (fresh pages are already zero: no memset, no RAM touched);
 *  - munmap of such memory goes to a free list that later maps reuse (zeroed on reuse if it was handed out);
 *  - Unity / Baselib reserve 2*N-4096 bytes to carve an N-aligned block of N bytes and then unmap head and tail:
 *    for those we hand out an N-aligned address and only take N bytes of address space (half). */
typedef struct { uintptr_t lo, hi; int dirty; } frange;
static frange g_free[512];
static int g_nfree;
static uintptr_t g_big_lo = UINTPTR_MAX, g_big_hi;
static struct { uintptr_t lo, hi; } g_ghost[256];      /* never-backed tails of aligned reservations */
static int g_nghost;

static void free_add(uintptr_t lo, uintptr_t hi, int dirty) {
    if (hi <= lo) return;
    for (int i = 0; i < g_nfree; i++) {                       /* merge with a neighbour */
        if (g_free[i].hi == lo) { g_free[i].hi = hi; g_free[i].dirty |= dirty; return; }
        if (g_free[i].lo == hi) { g_free[i].lo = lo; g_free[i].dirty |= dirty; return; }
    }
    if (g_nfree < 512) { g_free[g_nfree].lo = lo; g_free[g_nfree].hi = hi; g_free[g_nfree].dirty = dirty; g_nfree++; }
}

static void *free_take(size_t len, size_t align) {
    int best = -1; uintptr_t best_a = 0; size_t best_sz = SIZE_MAX;
    for (int i = 0; i < g_nfree; i++) {
        uintptr_t a = (g_free[i].lo + align - 1) & ~(uintptr_t)(align - 1);
        if (a + len <= g_free[i].hi && g_free[i].hi - g_free[i].lo < best_sz) {
            best = i; best_a = a; best_sz = g_free[i].hi - g_free[i].lo;
        }
    }
    if (best < 0) return NULL;
    frange r = g_free[best];
    g_free[best] = g_free[--g_nfree];
    free_add(r.lo, best_a, r.dirty);
    free_add(best_a + len, r.hi, r.dirty);
    if (r.dirty) memset((void *)best_a, 0, len);
    return (void *)best_a;
}

/* Large-map arena: on the first big map, the address space between the heap and (maximum - 512 MB) is taken once
 * (sbrk; untouched wasm pages cost no RAM) and carved with a bump pointer, so aligned reservations are packed
 * back to back instead of each one wasting up to its alignment in padding. malloc keeps the top 512 MB. */
static uintptr_t g_arena_bump, g_arena_hi;
static int g_arena_state;      /* 0 = not tried, 1 = active, -1 = unavailable */
#define ARENA_ALIGN ((uintptr_t)256 << 20)
#define MALLOC_KEEP ((uintptr_t)512 << 20)
#define ARENA_CAP ((uintptr_t)256 << 20)
static int sbrk_to(uintptr_t target) {               /* grow the break to target in < 2 GB steps */
    for (;;) {
        uintptr_t cur = (uintptr_t)sbrk(0);
        if (cur >= target) return 1;
        uintptr_t step = target - cur;
        if (step > ((uintptr_t)1 << 30)) step = (uintptr_t)1 << 30;
        if ((uintptr_t)sbrk((intptr_t)step) == (uintptr_t)-1) return 0;
    }
}
static void arena_init(void) {
    g_arena_state = -1;
#ifdef __EMSCRIPTEN__
    uintptr_t max = (uintptr_t)emscripten_get_heap_max();
    uintptr_t cur = (uintptr_t)sbrk(0);
    uintptr_t lo = (cur + ARENA_ALIGN - 1) & ~(ARENA_ALIGN - 1);
    if (max < MALLOC_KEEP || max - MALLOC_KEEP <= lo + ARENA_ALIGN) return;
    uintptr_t hi = (max - MALLOC_KEEP) & ~(ARENA_ALIGN - 1);
    /* Cap the arena: the game maps ~140 MB of large blocks but mallocs well over 512 MB, and taking all the space
     * up front also grew wasm memory to ~4 GB at boot (too much for iPads). malloc grows past the arena on demand. */
    if (hi > lo + ARENA_CAP) hi = lo + ARENA_CAP;
    if (!sbrk_to(hi)) {
        uintptr_t got = (uintptr_t)sbrk(0) & ~(ARENA_ALIGN - 1);
        if (got <= lo) return;
        hi = got;
    }
    free_add(cur, lo, 0);
    if (cur < g_big_lo) g_big_lo = cur;
    if (hi > g_big_hi) g_big_hi = hi;
    g_arena_bump = lo; g_arena_hi = hi; g_arena_state = 1;
    fprintf(stderr, "[arecomp] large maps: %llu MB of address space at 0x%08llx (malloc keeps %u MB above)\n",
            (unsigned long long)((hi - lo) >> 20), (unsigned long long)lo, (unsigned)(MALLOC_KEEP >> 20));
#endif
}


/* ---- the import range as an in-memory libc ELF image ----
 * On a device /proc/self/maps lists libc.so and its ELF image is mapped there: code that looks functions up
 * itself (walks the maps, reads the ELF header, PT_DYNAMIC, the symbol and hash tables) must find the same
 * here. The image starts FAKE_LIBC_HDR bytes below ARECOMP_IMPORT_BASE and exports every imported function
 * at its import stub address. */
#define FAKE_LIBC_HDR 0x40000u
static uint32_t gnu_hash_(const char *n) { uint32_t h = 5381; for (; *n; n++) h = h * 33 + (uint8_t)*n; return h; }
static uint32_t sysv_hash_(const char *n) {
    uint32_t h = 0, g;
    for (; *n; n++) { h = (h << 4) + (uint8_t)*n; g = h & 0xf0000000u; if (g) h ^= g >> 24; h &= ~g; }
    return h;
}
static int cmp_bucket_(const void *a, const void *b, void *nb) {
    uint32_t n = *(uint32_t *)nb, x = gnu_hash_(arecomp_imports[*(const uint32_t *)a].name) % n,
             y = gnu_hash_(arecomp_imports[*(const uint32_t *)b].name) % n;
    return x < y ? -1 : x > y;
}
static void build_fake_libc(uint8_t *img) {
    uint32_t nsym = 0, *ord = malloc((arecomp_n_imports + 1) * 4);
    size_t strsz = 1 + sizeof "libc.so";
    for (uint32_t i = 0; i < arecomp_n_imports; i++)
        if (!arecomp_imports[i].is_data) { ord[nsym++] = i; strsz += strlen(arecomp_imports[i].name) + 1; }
    uint32_t nb = nsym / 4 + 1;
    qsort_r(ord, nsym, 4, cmp_bucket_, &nb);
    /* layout */
    size_t o_dyn = 0x200, o_sym = 0x400, o_str = o_sym + (size_t)(nsym + 1) * 24;
    size_t o_hash = (o_str + strsz + 7) & ~(size_t)7;
    size_t o_gnu = o_hash + (size_t)(2 + nb + nsym + 1) * 4;
    size_t end = o_gnu + 16 + 8 + (size_t)nb * 4 + (size_t)nsym * 4;
    if (end > FAKE_LIBC_HDR) { free(ord); return; }
    memset(img, 0, FAKE_LIBC_HDR);
    uint64_t span = FAKE_LIBC_HDR + (1u << 20);
    /* Elf64_Ehdr */
    memcpy(img, "\x7f" "ELF\x02\x01\x01", 7);
    *(uint16_t *)(img + 16) = 3; *(uint16_t *)(img + 18) = 183; *(uint32_t *)(img + 20) = 1;
    *(uint64_t *)(img + 32) = 64; *(uint16_t *)(img + 52) = 64; *(uint16_t *)(img + 54) = 56; *(uint16_t *)(img + 56) = 3;
    /* Elf64_Phdr: PT_PHDR, PT_LOAD (r-x, whole range), PT_DYNAMIC */
    arecomp_phdr64 ph[3] = {{6, 4, 64, 64, 64, 3 * 56, 3 * 56, 8}, {1, 5, 0, 0, 0, span, span, 0x1000},
                            {2, 6, o_dyn, o_dyn, o_dyn, 9 * 16, 9 * 16, 8}};
    memcpy(img + 64, ph, sizeof ph);
    /* strings + symbols (symbol 0 is the null symbol) */
    char *str = (char *)img + o_str; size_t so = 1;
    uint32_t soname = (uint32_t)so; memcpy(str + so, "libc.so", 8); so += 8;
    uint8_t *sym = img + o_sym;
    for (uint32_t k = 0; k < nsym; k++) {
        const char *n = arecomp_imports[ord[k]].name; size_t l = strlen(n) + 1;
        memcpy(str + so, n, l);
        uint8_t *e = sym + (size_t)(k + 1) * 24;
        *(uint32_t *)e = (uint32_t)so; e[4] = 0x12; /* GLOBAL FUNC */ *(uint16_t *)(e + 6) = 9;
        *(uint64_t *)(e + 8) = FAKE_LIBC_HDR + ord[k] * 4u; *(uint64_t *)(e + 16) = 4;
        so += l;
    }
    /* DT_HASH (SysV) */
    uint32_t *h = (uint32_t *)(img + o_hash); h[0] = nb; h[1] = nsym + 1;
    for (uint32_t k = 1; k <= nsym; k++) {
        uint32_t b = sysv_hash_(arecomp_imports[ord[k - 1]].name) % nb;
        h[2 + nb + k] = h[2 + b]; h[2 + b] = k;
    }
    /* DT_GNU_HASH: one all-ones bloom word, symbols already sorted by bucket */
    uint32_t *g = (uint32_t *)(img + o_gnu); g[0] = nb; g[1] = 1; g[2] = 1; g[3] = 6;
    *(uint64_t *)(g + 4) = ~0ull;
    uint32_t *bk = g + 6, *ch = bk + nb;
    for (uint32_t k = 0; k < nsym; k++) {
        uint32_t hv = gnu_hash_(arecomp_imports[ord[k]].name), b = hv % nb;
        if (!bk[b]) bk[b] = k + 1;
        int last = k + 1 == nsym || gnu_hash_(arecomp_imports[ord[k + 1]].name) % nb != b;
        ch[k] = (hv & ~1u) | (uint32_t)last;
    }
    /* PT_DYNAMIC */
    uint64_t dyn[9][2] = {{14, soname}, {4, o_hash}, {0x6ffffef5, o_gnu}, {5, o_str}, {6, o_sym},
                          {10, so}, {11, 24}, {0x6ffffffb, 1}, {0, 0}};
    memcpy(img + o_dyn, dyn, sizeof dyn);
    g_fake_libc_base = (uintptr_t)img;
    free(ord);
}

#include "guest_heap.h"
static void back_import_range(void) {
#ifdef __EMSCRIPTEN__
    uintptr_t lo = ARECOMP_IMPORT_BASE, hi = lo + (1u << 20);
    if ((uintptr_t)emscripten_get_heap_max() < hi) return;
    uintptr_t cur = (uintptr_t)sbrk(0);
    if (hi <= cur) {                                    /* window just above the image, in static memory */
        for (uint32_t *w = (uint32_t *)lo; w < (uint32_t *)hi; w++) *w = 0xA9BF7BFDu;   /* stp x29, x30, [sp, #-16]! */
        build_fake_libc((uint8_t *)(lo - FAKE_LIBC_HDR));
        return;
    }
    if (!g_arena_state) arena_init();                   /* legacy high window: arena stops below the imports */
    cur = (uintptr_t)sbrk(0);
    if (cur > lo) return;                               /* already used by the heap: leave it */
    if (!sbrk_to(hi)) return;
    uintptr_t elf = lo - FAKE_LIBC_HDR;
    if (cur > elf) return;
    if (!ar_guest_heap_init((void *)cur, elf - cur)) {   /* the gap below the imports is the guest's heap */
        free_add(cur, elf, 0);
        if (cur < g_big_lo) g_big_lo = cur;
        if (lo > g_big_hi) g_big_hi = lo;
    }
    for (uint32_t *w = (uint32_t *)lo; w < (uint32_t *)hi; w++) *w = 0xA9BF7BFDu;   /* stp x29, x30, [sp, #-16]! */
    build_fake_libc((uint8_t *)elf);
#endif
}

static void *big_zero_alloc(size_t len, size_t align) {
    void *p = free_take(len, align);
    if (p) return p;
    if (!g_arena_state) arena_init();
    if (g_arena_state == 1) {
        uintptr_t a = (g_arena_bump + align - 1) & ~(uintptr_t)(align - 1);
        if (a + len <= g_arena_hi && a + len > a) {
            free_add(g_arena_bump, a, 0);
            g_arena_bump = a + len;
            return (void *)a;
        }
    }
    uintptr_t cur = (uintptr_t)sbrk(0);
    if (cur == (uintptr_t)-1) return NULL;
    uintptr_t a = (cur + align - 1) & ~(uintptr_t)(align - 1);
    if (!sbrk_to(a + len)) return NULL;
    free_add(cur, a, 0);                                       /* alignment padding stays usable */
    if (cur < g_big_lo) g_big_lo = cur;
    if (a + len > g_big_hi) g_big_hi = a + len;
    return (void *)a;
}

uint64_t ar_small_map_bytes, ar_small_map_count;   /* malloc-backed maps (small anon + file maps) */
/* Malloc-backed maps are remembered (start -> length) so munmap can give them back. Before this they leaked: the
 * engine maps and unmaps pieces of its level files all through a session, so memory filled up the longer you
 * played until mmap failed ("out of WebAssembly address space") and the game aborted. Open addressing on the
 * start address; a full table only means new maps stay unfreeable, as before. */
#define SMAP_N 65536
static struct { uintptr_t p; size_t len; } g_smap[SMAP_N];
static size_t smap_slot(uintptr_t p) { return (size_t)((p >> 12) * 2654435761u) & (SMAP_N - 1); }
static void smap_put(uintptr_t p, size_t len) {
    for (size_t i = smap_slot(p), k = 0; k < SMAP_N; k++, i = (i + 1) & (SMAP_N - 1))
        if (!g_smap[i].p || g_smap[i].p == 1) { g_smap[i].p = p; g_smap[i].len = len; return; }
}
static size_t smap_take(uintptr_t p) {          /* -> length, and forget it; 0 if not a small map */
    for (size_t i = smap_slot(p), k = 0; k < SMAP_N; k++, i = (i + 1) & (SMAP_N - 1)) {
        if (!g_smap[i].p) return 0;
        if (g_smap[i].p == p) { size_t l = g_smap[i].len; g_smap[i].p = 1; g_smap[i].len = 0; return l; }  /* 1 = tombstone */
    }
    return 0;
}
static volatile int g_map_lock;     /* guest threads may map/unmap concurrently */
static void map_lock(void) { while (__atomic_exchange_n(&g_map_lock, 1, __ATOMIC_ACQUIRE)) { } }
static void map_unlock(void) { __atomic_store_n(&g_map_lock, 0, __ATOMIC_RELEASE); }
static void mmap_locked(ARCtx *c);
SHIM(mmap) { map_lock(); mmap_locked(c); map_unlock(); }
static void mmap_locked(ARCtx *c) {   /* (addr, len, prot, flags, fd, off) */
    size_t len = ((size_t)ARG(1) + 4095) & ~(size_t)4095;
    int fd = (int)ARG(4);
    int anon = (ARG(3) & 0x20) || fd < 0;
    static uint64_t total;
    void *p;
    size_t take = len, align = 4096;
    if (anon && len >= (1u << 20)) {
        size_t n2 = len + 4096;
        if (!(n2 & (n2 - 1)) && n2 >= (4u << 20)) {             /* 2N-4096: wants an N-aligned block of N bytes */
            align = take = n2 / 2;
            p = NULL;
            static int said;
            if (!said++) fprintf(stderr, "[arecomp] mmap: aligned reservations (%zu MB blocks) use half the address "
                                         "space\n", take >> 20);
        }
        p = big_zero_alloc(take, align);
        if (p && take < len && g_nghost < 256) {
            g_ghost[g_nghost].lo = (uintptr_t)p + take; g_ghost[g_nghost].hi = (uintptr_t)p + len; g_nghost++;
        }
    } else {
        p = aligned_alloc(4096, len);
        if (p) { memset(p, 0, len); ar_small_map_bytes += len; ar_small_map_count++; smap_put((uintptr_t)p, len); }
    }
    if (len >= (16u << 20) || !p)
        fprintf(stderr, "[arecomp] mmap %zu MB (prot %llx flags %llx)%s; address space used by maps %llu MB\n",
                len >> 20, (unsigned long long)ARG(2), (unsigned long long)ARG(3),
                p ? "" : " FAILED: out of WebAssembly address space", (unsigned long long)((total + take) >> 20));
    if (!p) { errno = ENOMEM; RET((uint64_t)-1); return; }
    total += take;
    if (!anon) ar_pread(fd, p, len, (off_t)(int64_t)ARG(5));     /* file map: read it in */
    RET(H2G(p));
}
static void munmap_locked(ARCtx *c);
SHIM(munmap) { map_lock(); munmap_locked(c); map_unlock(); }
static void munmap_locked(ARCtx *c) {   /* big maps go back to the free list; small (malloc'd) ones are freed */
    uintptr_t lo = (uintptr_t)PTR(0), hi = lo + (((size_t)ARG(1) + 4095) & ~(size_t)4095);
    {   /* a whole small map: free it (a partial unmap keeps it, as Linux would keep the rest mapped) */
        size_t l = smap_take(lo);
        if (l) {
            if (hi - lo >= l) { free((void *)lo); ar_small_map_bytes -= l; ar_small_map_count--; RET(0); return; }
            smap_put(lo, l);
        }
    }
    for (int i = 0; i < g_nghost; i++)                       /* clip away ghost tails: that memory is not ours */
        if (lo < g_ghost[i].hi && hi > g_ghost[i].lo) {
            if (lo >= g_ghost[i].lo) lo = hi;                    /* whole range inside the ghost: nothing to free */
            else hi = g_ghost[i].lo;
        }
    if (lo >= g_big_lo && hi <= g_big_hi && hi > lo && hi - lo >= 4096) free_add(lo, hi, 1);
    RET(0);
}
SHIM(mprotect) { static int n; if (n++ < 32) fprintf(stderr, "[mm] mprotect(0x%llx, 0x%llx, %d)\n", (unsigned long long)ARG(0), (unsigned long long)ARG(1), (int)ARG(2)); RET(0); }
SHIM(madvise)  { RET(0); }
SHIM(mlock)    { RET(0); }
SHIM(posix_memalign) { void *p = ar_gmemalign(ARG(1) < 16 ? 16 : (size_t)ARG(1), ((size_t)ARG(2) + 15) & ~(size_t)15);
                       put64(ARG(0), H2G(p)); RET(p ? 0 : ENOMEM); }
SHIM(memalign)       { RET(H2G(ar_gmemalign(ARG(0) < 16 ? 16 : (size_t)ARG(0), ((size_t)ARG(1) + 15) & ~(size_t)15))); }
SHIM(aligned_alloc)  { RET(H2G(ar_gmemalign(ARG(0) < 16 ? 16 : (size_t)ARG(0), ((size_t)ARG(1) + 15) & ~(size_t)15))); }
SHIM(malloc_usable_size) { RET(0); }

/* ------------------------------------------------------------------ string / ctype / stdlib */
SHIM(strcat)  { RET(H2G(strcat(PTR(0), PTR(1)))); }
SHIM(strncat) { RET(H2G(strncat(PTR(0), PTR(1), (size_t)ARG(2)))); }
SHIM(strrchr) { RET(H2G(strrchr(PTR(0), (int)ARG(1)))); }
SHIM(strstr)  { RET(H2G(strstr(PTR(0), PTR(1)))); }
SHIM(strspn)  { RET(strspn(PTR(0), PTR(1))); }
SHIM(strcspn) { RET(strcspn(PTR(0), PTR(1))); }
SHIM(strpbrk) { RET(H2G(strpbrk(PTR(0), PTR(1)))); }
SHIM(strcasecmp)  { RET((int64_t)strcasecmp(PTR(0), PTR(1))); }
SHIM(strncasecmp) { RET((int64_t)strncasecmp(PTR(0), PTR(1), (size_t)ARG(2))); }
SHIM(strnlen) { RET(strnlen(PTR(0), (size_t)ARG(1))); }
SHIM(strcoll) { RET((int64_t)strcmp(PTR(0), PTR(1))); }
SHIM(strerror){ RET(H2G(strerror((int)ARG(0)))); }
SHIM(strtok)  { RET(H2G(strtok(PTR(0), PTR(1)))); }
SHIM(strtok_r){ char *save = (char *)G2H(get64(ARG(2))); char *r = strtok_r(PTR(0), PTR(1), &save); put64(ARG(2), H2G(save)); RET(H2G(r)); }
SHIM(strndup) { RET(H2G(strndup(PTR(0), (size_t)ARG(1)))); }
SHIM(strlcpy) { RET(strlcpy(PTR(0), PTR(1), (size_t)ARG(2))); }
SHIM(strlcat) { RET(strlcat(PTR(0), PTR(1), (size_t)ARG(2))); }
SHIM(stpcpy)  { RET(H2G(stpcpy(PTR(0), PTR(1)))); }
SHIM(memchr)  { RET(H2G(memchr(PTR(0), (int)ARG(1), (size_t)ARG(2)))); }
SHIM(memrchr) { RET(H2G(memrchr(PTR(0), (int)ARG(1), (size_t)ARG(2)))); }
SHIM(wcslen)  { RET(wcslen(PTR(0))); }
SHIM(memcpy_chk)  { memcpy(PTR(0), PTR(1), (size_t)ARG(2)); RET(ARG(0)); }
SHIM(memmove_chk) { memmove(PTR(0), PTR(1), (size_t)ARG(2)); RET(ARG(0)); }
SHIM(memset_chk)  { memset(PTR(0), (int)ARG(1), (size_t)ARG(2)); RET(ARG(0)); }
SHIM(strlen_chk)  { RET(strlen(PTR(0))); }
SHIM(strcpy_chk)  { RET(H2G(strcpy(PTR(0), PTR(1)))); }
SHIM(strncpy_chk) { RET(H2G(strncpy(PTR(0), PTR(1), (size_t)ARG(2)))); }
SHIM(strcat_chk)  { RET(H2G(strcat(PTR(0), PTR(1)))); }
SHIM(strncat_chk) { RET(H2G(strncat(PTR(0), PTR(1), (size_t)ARG(2)))); }
SHIM(strchr_chk)  { RET(H2G(strchr(PTR(0), (int)ARG(1)))); }
SHIM(strrchr_chk) { RET(H2G(strrchr(PTR(0), (int)ARG(1)))); }
SHIM(read_chk)    { if (arecomp_rfd((int)ARG(0))) { RET(arecomp_rread((int)ARG(0), PTR(1), (long long)ARG(2), -1)); return; } RET((int64_t)read((int)ARG(0), PTR(1), (size_t)ARG(2))); }
SHIM(fgets_chk)   { RET(H2G(fgets(PTR(0), (int)ARG(2), ar_file(ARG(3))))); }

#define CTYPE(f) SHIM(f) { RET((int64_t)f((int)ARG(0))); }
CTYPE(isalpha) CTYPE(isdigit) CTYPE(isspace) CTYPE(isupper) CTYPE(islower) CTYPE(isalnum) CTYPE(isprint)
CTYPE(ispunct) CTYPE(isxdigit) CTYPE(iscntrl) CTYPE(isgraph) CTYPE(toupper) CTYPE(tolower)

SHIM(abs)    { RET((int64_t)abs((int)ARG(0))); }
SHIM(labs)   { RET((uint64_t)llabs((long long)ARG(0))); }
SHIM(atoi)   { RET((int64_t)atoi(PTR(0))); }
SHIM(atol)   { RET((uint64_t)atoll(PTR(0))); }
SHIM(atof)   { ar_setD(c, 0, atof(PTR(0))); }
SHIM(strtol) { char *e; long long v = strtoll(PTR(0), &e, (int)ARG(2)); put64(ARG(1), H2G(e)); RET((uint64_t)v); }
SHIM(strtoul){ char *e; unsigned long long v = strtoull(PTR(0), &e, (int)ARG(2)); put64(ARG(1), H2G(e)); RET(v); }
SHIM(strtod) { char *e; double v = strtod(PTR(0), &e); put64(ARG(1), H2G(e)); ar_setD(c, 0, v); }
SHIM(strtof) { char *e; float v = strtof(PTR(0), &e); put64(ARG(1), H2G(e)); ar_setS(c, 0, v); }
SHIM(getenv) { RET(H2G(getenv(PTR(0)))); }
SHIM(setenv) { RET((int64_t)setenv(PTR(0), PTR(1), (int)ARG(2))); }
SHIM(unsetenv){ RET((int64_t)unsetenv(PTR(0))); }
SHIM(rand)   { RET((int64_t)rand()); }
SHIM(srand)  { srand((unsigned)ARG(0)); }
SHIM(random) { RET((int64_t)random()); }
SHIM(srandom){ srandom((unsigned)ARG(0)); }
SHIM(lrand48){ RET((int64_t)(random() & 0x7fffffff)); }
SHIM(exit)   { fprintf(stderr, "[arecomp] guest exit(%d)\n", (int)ARG(0)); exit((int)ARG(0)); }

static ARCtx *g_cmp_ctx; static uint64_t g_cmp_fn;
static int cmp_tramp(const void *a, const void *b) {
    return (int)(int32_t)arecomp_invoke(g_cmp_ctx, (uint32_t)g_cmp_fn, H2G(a), H2G(b), 0, 0);
}
SHIM(qsort) {   /* (base, n, size, cmp) -- comparator is guest code */
    ARCtx *pc = g_cmp_ctx; uint64_t pf = g_cmp_fn;
    g_cmp_ctx = c; g_cmp_fn = ARG(3);
    uint64_t save[4] = {c->x[0], c->x[1], c->x[2], c->x[3]};
    qsort(PTR(0), (size_t)ARG(1), (size_t)ARG(2), cmp_tramp);
    memcpy(c->x, save, sizeof save);
    g_cmp_ctx = pc; g_cmp_fn = pf;
}
SHIM(bsearch) {  /* (key, base, n, size, cmp) */
    ARCtx *pc = g_cmp_ctx; uint64_t pf = g_cmp_fn;
    g_cmp_ctx = c; g_cmp_fn = ARG(4);
    void *r = bsearch(PTR(0), PTR(1), (size_t)ARG(2), (size_t)ARG(3), cmp_tramp);
    g_cmp_ctx = pc; g_cmp_fn = pf;
    RET(H2G(r));
}

/* ------------------------------------------------------------------ libm (double in d0/d1, float in s0/s1) */
#define M1(f)  SHIM(f) { ar_setD(c, 0, f(ar_getD(c, 0))); }
#define M2(f)  SHIM(f) { ar_setD(c, 0, f(ar_getD(c, 0), ar_getD(c, 1))); }
#define M1F(f) SHIM(f) { ar_setS(c, 0, f(ar_getS(c, 0))); }
#define M2F(f) SHIM(f) { ar_setS(c, 0, f(ar_getS(c, 0), ar_getS(c, 1))); }
M1(sin) M1(cos) M1(tan) M1(asin) M1(acos) M1(atan) M1(sinh) M1(cosh) M1(tanh) M1(exp) M1(exp2) M1(expm1)
M1(log) M1(log2) M1(log10) M1(log1p) M1(sqrt) M1(cbrt) M1(floor) M1(ceil) M1(round) M1(trunc) M1(rint) M1(fabs)
M2(pow) M2(atan2) M2(fmod) M2(hypot) M2(fmin) M2(fmax) M2(copysign) M2(remainder)
M1F(sinf) M1F(cosf) M1F(tanf) M1F(asinf) M1F(acosf) M1F(atanf) M1F(sinhf) M1F(coshf) M1F(tanhf) M1F(expf) M1F(exp2f)
M1F(logf) M1F(log2f) M1F(log10f) M1F(sqrtf) M1F(cbrtf) M1F(floorf) M1F(ceilf) M1F(roundf) M1F(truncf) M1F(rintf) M1F(fabsf)
M2F(powf) M2F(atan2f) M2F(fmodf) M2F(hypotf) M2F(fminf) M2F(fmaxf) M2F(copysignf)
SHIM(ldexp)   { ar_setD(c, 0, ldexp(ar_getD(c, 0), (int)ARG(0))); }
SHIM(ldexpf)  { ar_setS(c, 0, ldexpf(ar_getS(c, 0), (int)ARG(0))); }
SHIM(frexp)   { ar_setD(c, 0, frexp(ar_getD(c, 0), PTR(0))); }
SHIM(frexpf)  { ar_setS(c, 0, frexpf(ar_getS(c, 0), PTR(0))); }
SHIM(modf)    { ar_setD(c, 0, modf(ar_getD(c, 0), PTR(0))); }
SHIM(modff)   { ar_setS(c, 0, modff(ar_getS(c, 0), PTR(0))); }
SHIM(lround)  { RET((uint64_t)llround(ar_getD(c, 0))); }
SHIM(lroundf) { RET((uint64_t)llroundf(ar_getS(c, 0))); }
SHIM(lrint)   { RET((uint64_t)llrint(ar_getD(c, 0))); }
SHIM(lrintf)  { RET((uint64_t)llrintf(ar_getS(c, 0))); }
SHIM(sincos)  { double s = sin(ar_getD(c, 0)), co = cos(ar_getD(c, 0)); memcpy(PTR(0), &s, 8); memcpy(PTR(1), &co, 8); }
SHIM(sincosf) { float s = sinf(ar_getS(c, 0)), co = cosf(ar_getS(c, 0)); memcpy(PTR(0), &s, 4); memcpy(PTR(1), &co, 4); }

/* ------------------------------------------------------------------ time */
static void tm_to_guest(uint64_t g, const struct tm *t) {   /* 9 ints, pad, long tm_gmtoff, char *tm_zone = 56 bytes */
    uint8_t b[56] = {0};
    int v[9] = {t->tm_sec, t->tm_min, t->tm_hour, t->tm_mday, t->tm_mon, t->tm_year, t->tm_wday, t->tm_yday, t->tm_isdst};
    memcpy(b, v, sizeof v);
    int64_t off = 0; memcpy(b + 40, &off, 8);
    uint64_t z = H2G("UTC"); memcpy(b + 48, &z, 8);
    memcpy(G2H(g), b, sizeof b);
}
static void tm_from_guest(struct tm *t, uint64_t g) {
    int v[9]; memcpy(v, G2H(g), sizeof v); memset(t, 0, sizeof *t);
    t->tm_sec = v[0]; t->tm_min = v[1]; t->tm_hour = v[2]; t->tm_mday = v[3]; t->tm_mon = v[4]; t->tm_year = v[5];
    t->tm_wday = v[6]; t->tm_yday = v[7]; t->tm_isdst = v[8];
}
static uint8_t g_tm[56];
SHIM(time)       { time_t t = time(NULL); put64(ARG(0), (uint64_t)(int64_t)t); RET((uint64_t)(int64_t)t); }
SHIM(clock)      { RET((uint64_t)(int64_t)clock()); }
SHIM(localtime)  { time_t t = (time_t)(int64_t)get64(ARG(0)); struct tm *r = localtime(&t); tm_to_guest(H2G(g_tm), r); RET(H2G(g_tm)); }
SHIM(gmtime)     { time_t t = (time_t)(int64_t)get64(ARG(0)); struct tm *r = gmtime(&t); tm_to_guest(H2G(g_tm), r); RET(H2G(g_tm)); }
SHIM(localtime_r){ time_t t = (time_t)(int64_t)get64(ARG(0)); struct tm r; localtime_r(&t, &r); tm_to_guest(ARG(1), &r); RET(ARG(1)); }
SHIM(gmtime_r)   { time_t t = (time_t)(int64_t)get64(ARG(0)); struct tm r; gmtime_r(&t, &r); tm_to_guest(ARG(1), &r); RET(ARG(1)); }
SHIM(mktime)     { struct tm t; tm_from_guest(&t, ARG(0)); RET((uint64_t)(int64_t)mktime(&t)); }
SHIM(strftime)   { struct tm t; tm_from_guest(&t, ARG(3)); RET(strftime(PTR(0), (size_t)ARG(1), PTR(2), &t)); }
SHIM(nanosleep)  { RET(0); }
SHIM(sleep)      { RET(0); }

/* ------------------------------------------------------------------ process / system */
SHIM(getpid)  { RET(1000); }
SHIM(getppid) { RET(1); }
SHIM(gettid)  { RET(1000); }
SHIM(getuid)  { RET(10123); }
SHIM(sysconf) {
    switch ((int)ARG(0)) {
    case 0x0027: case 0x0028: RET(4096); return;                 /* _SC_PAGESIZE / _SC_PAGE_SIZE */
    case 0x0060: case 0x0061: RET(1); return;                    /* _SC_NPROCESSORS_CONF / _ONLN */
    case 0x0062: RET((2u << 30) / 4096); return;                 /* _SC_PHYS_PAGES: pretend 2 GB */
    case 0x0063: RET((1u << 30) / 4096); return;                 /* _SC_AVPHYS_PAGES */
    case 0x0006: RET(100); return;                               /* _SC_CLK_TCK */
    }
    RET((uint64_t)-1);
}
SHIM(getpagesize) { RET(4096); }
SHIM(uname)   { RET((int64_t)uname(PTR(0))); }
/* errno as the guest sees it: a per-thread int in Linux numbering. A new host error (errno != 0) is translated
 * into it when the guest looks; then host errno is cleared, so later guest writes (errno = 0) are kept. */
static _Thread_local int g_guest_errno;
SHIM(errno_fn) {
    if (errno) { g_guest_errno = arecomp_errno_linux(errno); errno = 0; }
    RET(H2G(&g_guest_errno));
}
SHIM(zero)    { RET(0); }
SHIM(minus1)  { RET((uint64_t)-1); }
SHIM(sigrtmin){ RET(34); }
SHIM(sigrtmax){ RET(64); }
SHIM(setlocale) { RET(H2G("C")); }
SHIM(property_get) { if (ARG(1)) *(char *)PTR(1) = 0; RET(0); }
SHIM(abort_message) { fprintf(stderr, "[abort message] %s\n", ARG(0) ? (const char *)PTR(0) : ""); }
SHIM(syscall) {
    switch ((int)ARG(0)) {                       /* arm64 syscall numbers; x1.. are the arguments */
    case 178: case 172: RET(1000); return;       /* gettid / getpid */
    case 98:  RET(0); return;                    /* futex: single-threaded, nothing to wait for */
    case 124: RET(0); return;                    /* sched_yield */
    case 113: { struct timespec ts; clock_gettime((clockid_t)ARG(1), &ts);
                int64_t v[2] = {ts.tv_sec, ts.tv_nsec}; if (ARG(2)) memcpy(PTR(2), v, 16); RET(0); return; }
    case 278: { uint8_t *b = PTR(1); for (size_t i = 0; i < (size_t)ARG(2); i++) b[i] = (uint8_t)rand(); RET(ARG(2)); return; }
    case 64:  RET((int64_t)write((int)ARG(1), PTR(2), (size_t)ARG(3))); return;
    case 63:  RET((int64_t)read((int)ARG(1), PTR(2), (size_t)ARG(3))); return;
    case 167: case 140: case 141: case 122: case 123: case 131: case 129: RET(0); return; /* prctl, prio, affinity, kill */
    }
    if (once_flag("syscall")) fprintf(stderr, "[arecomp] syscall %d not emulated (returns -ENOSYS)\n", (int)ARG(0));
    errno = ENOSYS; RET((uint64_t)-1);
}

/* ------------------------------------------------------------------ pthread (single-threaded guest) */
_Thread_local uint64_t g_arecomp_stack_lo, g_arecomp_stack_size;
SHIM(pthread_create) {
    if (once_flag("pthread_create"))
        fprintf(stderr, "[arecomp] pthread_create: the guest wants threads (not supported yet) -> EAGAIN\n");
    RET(11);
}
SHIM(pthread_equal) { RET(ARG(0) == ARG(1)); }
SHIM(cond_timedwait){ RET(110); }               /* ETIMEDOUT */
SHIM(attr_getstack) { put64(ARG(1), g_arecomp_stack_lo); put64(ARG(2), g_arecomp_stack_size); RET(0); }
SHIM(attr_getstacksize) { put64(ARG(1), g_arecomp_stack_size); RET(0); }
SHIM(mutex_trylock) { RET(0); }

/* ------------------------------------------------------------------ C++ runtime pieces */
SHIM(cxa_guard_acquire) { RET(*(uint8_t *)PTR(0) == 0); }
SHIM(cxa_guard_release) { *(uint8_t *)PTR(0) = 1; }
SHIM(cxa_pure_virtual)  { fprintf(stderr, "[arecomp] pure virtual function called\n"); abort(); }
SHIM(cxa_alloc_exc)     { RET(H2G(calloc(1, (size_t)ARG(0) + 128))); }
SHIM(cxa_throw) {
    fprintf(stderr, "[arecomp] C++ exception thrown (tinfo 0x%llx): exceptions are not supported yet\n",
            (unsigned long long)ARG(1));
    abort();
}
SHIM(op_new)    { RET(H2G(ar_gmalloc(ARG(0) ? (size_t)ARG(0) : 1))); }
SHIM(op_delete) { if (ARG(0)) ar_gfree(PTR(0)); }

/* ------------------------------------------------------------------ dlopen / dlsym / eglGetProcAddress */
extern const arecomp_export_info arecomp_exports[];
uint64_t arecomp_resolve_symbol(const char *name);
/* dlopen: like the device linker, only libraries that exist load. The game's own libraries and the usual
 * system libraries (by bare name or under the system / bionic directories) succeed; anything else returns
 * NULL with a dlerror() message, as on a phone where that file is missing. */
static const char *g_dlerror;
static int dl_known_system(const char *base) {
    static const char *const k[] = {"libc.so", "libm.so", "libdl.so", "liblog.so", "libz.so", "libandroid.so",
        "libEGL.so", "libGLESv1_CM.so", "libGLESv2.so", "libGLESv3.so", "libOpenSLES.so", "libjnigraphics.so",
        "libmediandk.so", "libaaudio.so", "libvulkan.so", "libstdc++.so", "libc++.so", "libnativewindow.so",
        "libOpenMAXAL.so", "libcamera2ndk.so", "libneuralnetworks.so", "libsync.so", "libbinder_ndk.so", 0};
    for (int i = 0; k[i]; i++) if (!strcmp(base, k[i])) return 1;
    return 0;
}
static uint64_t dl_handle_for(const char *p) {
    if (!p) return 1;                                            /* dlopen(NULL): the main program */
    const char *b = strrchr(p, '/'); b = b ? b + 1 : p;
    for (uint32_t li = 0; li < arecomp_n_libs; li++) {
        const char *lb = strrchr(arecomp_libs[li].path, '/'); lb = lb ? lb + 1 : arecomp_libs[li].path;
        if (!strcmp(b, lb)) return 0x100 + li;
    }
    if (!dl_known_system(b)) return 0;
    if (b == p) return 2;
    static const char *const dirs[] = {"/system/lib64/", "/apex/com.android.runtime/lib64/bionic/", "/bionic/lib64/",
                                       "/apex/com.android.runtime/lib64/", "/system/lib/", "/vendor/lib64/", 0};
    for (int i = 0; dirs[i]; i++) {
        size_t n = strlen(dirs[i]);
        if (!strncmp(p, dirs[i], n) && !strchr(p + n, '/')) {
            /* the bionic directories only hold libc, libm and libdl */
            if (i == 1 || i == 2) return (!strcmp(b, "libc.so") || !strcmp(b, "libm.so") || !strcmp(b, "libdl.so")) ? 2 : 0;
            return 2;
        }
    }
    return 0;
}
SHIM(dlopen)  {
    const char *p = ARG(0) ? (const char *)PTR(0) : NULL;
    uint64_t h = dl_handle_for(p);
    static char msg[300];
    if (!h) { snprintf(msg, sizeof msg, "dlopen failed: library \"%s\" not found", p); g_dlerror = msg; }
    static int n; if (n++ < 64) fprintf(stderr, "[dl] dlopen(%s, %d) -> %s\n", p ? p : "NULL", (int)ARG(1), h ? "ok" : "not found");
    RET(h);
}
SHIM(dlclose) { RET(0); }
SHIM(dlerror) { const char *e = g_dlerror; g_dlerror = 0; RET(e ? H2G(e) : 0); }
SHIM(dlsym)   {
    uint64_t r = arecomp_resolve_symbol((const char *)PTR(1));
    static int n; if (n++ < 200) fprintf(stderr, "[dl] dlsym(%s) -> 0x%llx\n", (const char *)PTR(1), (unsigned long long)r);
    RET(r);
}
SHIM(egl_proc){ RET(arecomp_resolve_symbol((const char *)PTR(0))); }
/* dladdr: answer like the bionic linker for the addresses the guest can hold: the game's own libraries
 * (nearest exported symbol) and the import stubs, which /proc/self/maps shows as libc.so */
const char *arecomp_import_name_at(uint32_t a);
static const char k_libc_path[] = "/apex/com.android.runtime/lib64/bionic/libc.so";
SHIM(dladdr) {
    uint64_t a = ARG(0), info = ARG(1);
    static int nlog; if (nlog++ < 64) fprintf(stderr, "[dl] dladdr(0x%llx)\n", (unsigned long long)a);
    if (!info) { RET(0); return; }
    if (a >= ARECOMP_IMPORT_BASE && a < ARECOMP_IMPORT_BASE + (1u << 20)) {
        uint64_t sa = a & ~3ull;
        const char *n = arecomp_import_name_at((uint32_t)sa);
        put64(info, H2G(k_libc_path));
        put64(info + 8, g_fake_libc_base ? g_fake_libc_base : ARECOMP_IMPORT_BASE);
        put64(info + 16, n && *n != '?' ? H2G(n) : 0);
        put64(info + 24, n && *n != '?' ? sa : 0);
        RET(1); return;
    }
    for (uint32_t li = 0; li < arecomp_n_libs; li++) {
        const arecomp_lib_info *L = &arecomp_libs[li];
        uint64_t lo = ~0ull, hi = 0;
        for (uint32_t k = 0; k < L->phnum; k++)
            if (L->phdr[k].p_type == 1) {
                uint64_t s0 = L->bias + L->phdr[k].p_vaddr, e0 = s0 + L->phdr[k].p_memsz;
                if (s0 < lo) lo = s0;
                if (e0 > hi) hi = e0;
            }
        if (a < lo || a >= hi) continue;
        uint64_t best = 0; const char *bn = 0;
        for (const arecomp_export_info *e = arecomp_exports; e->name; e++)
            if (e->addr <= a && e->addr >= lo && e->addr > best) { best = e->addr; bn = e->name; }
        put64(info, H2G(L->path));
        put64(info + 8, L->bias);
        put64(info + 16, bn ? H2G(bn) : 0);
        put64(info + 24, best);
        RET(1); return;
    }
    RET(0);
}

/* ------------------------------------------------------------------ leftovers this engine imports */
SHIM(asctime) {  /* bionic struct tm: nine ints at offsets 0..32; the ABI-dependent tail is not trusted here */
    static const char *const wd[7] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char *const mo[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                       "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    static char b[32];
    const int32_t *t = PTR(0);
    if (!t) { RET(0); return; }
    int w = (t[6] >= 0 && t[6] <= 6) ? t[6] : 0;
    int m = (t[4] >= 0 && t[4] <= 11) ? t[4] : 0;
    snprintf(b, sizeof b, "%s %s %2d %02d:%02d:%02d %d\n", wd[w], mo[m], t[3], t[2], t[1], t[0], t[5] + 1900);
    RET(H2G(b));
}
SHIM(strptime) {  /* struct tm is 44 bytes on wasm32 musl and 52 on bionic arm64: parse into a host copy and move
                    * only the nine leading ints every ABI agrees on, preserving the fields strptime leaves alone */
    int32_t *g = ARG(2) ? PTR(2) : NULL;
    struct tm h;
    memset(&h, 0, sizeof h);
    if (g) { h.tm_sec = g[0]; h.tm_min = g[1]; h.tm_hour = g[2]; h.tm_mday = g[3]; h.tm_mon = g[4];
             h.tm_year = g[5]; h.tm_wday = g[6]; h.tm_yday = g[7]; h.tm_isdst = g[8]; }
    const char *s = strptime(PTR(0), PTR(1), &h);
    if (g) { g[0] = h.tm_sec; g[1] = h.tm_min; g[2] = h.tm_hour; g[3] = h.tm_mday; g[4] = h.tm_mon;
             g[5] = h.tm_year; g[6] = h.tm_wday; g[7] = h.tm_yday; g[8] = h.tm_isdst; }
    RET(H2G(s));
}
SHIM(mkstemp) { RET(mkstemp(PTR(0))); }
SHIM(tmpnam) {  /* name only, never created (the real one is deprecated/racy anyway) */
    static char b[64];
    static uint32_t n;
    snprintf(b, sizeof b, "/tmp/tmp%06u", (unsigned)((++n * 7919u) % 1000000u));
    if (ARG(0)) { strcpy(PTR(0), b); RET(ARG(0)); }
    RET(H2G(b));
}
SHIM(umask) { RET(umask((mode_t)ARG(0))); }
SHIM(inet_ntoa) {  /* struct in_addr (4 bytes) arrives in w0 */
    static char b[16];
    uint32_t a = (uint32_t)ARG(0);
    snprintf(b, sizeof b, "%u.%u.%u.%u", a & 255u, (a >> 8) & 255u, (a >> 16) & 255u, (a >> 24) & 255u);
    RET(H2G(b));
}
SHIM(getentropy) {  /* not cryptographic (wasm cannot reach /dev/urandom): enough for nonces and salts */
    static uint64_t s;
    uint8_t *o = PTR(0);
    uint32_t n = (uint32_t)ARG(1);
    if (n > 256) { RET((uint64_t)-1); return; }
    if (!s) {
        struct timeval tv;
        gettimeofday(&tv, NULL);
        s = (uint64_t)tv.tv_usec * 6364136223846793005ull ^ (uint64_t)(uintptr_t)o ^ 0x9E3779B97F4A7C15ull;
    }
    for (uint32_t i = 0; i < n; i++) { s ^= s << 13; s ^= s >> 7; s ^= s << 17; o[i] = (uint8_t)(s >> 24); }
    RET(0);
}

const arecomp_shim_entry arecomp_shim_posix[] = {
    {"asctime", shim_asctime}, {"strptime", shim_strptime}, {"mkstemp", shim_mkstemp},
    {"tmpnam", shim_tmpnam}, {"umask", shim_umask}, {"inet_ntoa", shim_inet_ntoa},
    {"getentropy", shim_getentropy},
    {"printf", shim_printf}, {"vprintf", shim_vprintf}, {"fprintf", shim_fprintf}, {"vfprintf", shim_vfprintf},
    {"sprintf", shim_sprintf}, {"vsprintf", shim_vsprintf}, {"snprintf", shim_snprintf}, {"vsnprintf", shim_vsnprintf},
    {"__sprintf_chk", shim_sprintf_chk}, {"__snprintf_chk", shim_snprintf_chk}, {"__vsprintf_chk", shim_vsprintf_chk},
    {"__vsnprintf_chk", shim_vsnprintf_chk}, {"asprintf", shim_asprintf}, {"vasprintf", shim_vasprintf},
    {"__android_log_print", shim_alog_print}, {"__android_log_vprint", shim_alog_vprint},
    {"__android_log_buf_print", shim_alog_buf_print}, {"__android_log_assert", shim_alog_assert},
    {"puts", shim_puts}, {"putchar", shim_putchar}, {"sscanf", shim_sscanf}, {"vsscanf", shim_vsscanf},
    {"fopen", shim_fopen}, {"fdopen", shim_fdopen}, {"freopen", shim_freopen}, {"fclose", shim_fclose},
    {"fread", shim_fread}, {"fwrite", shim_fwrite}, {"fseek", shim_fseek}, {"fseeko", shim_fseeko},
    {"ftell", shim_ftell}, {"ftello", shim_ftello}, {"fflush", shim_fflush}, {"fgets", shim_fgets},
    {"fputs", shim_fputs}, {"fputc", shim_fputc}, {"putc", shim_fputc}, {"fgetc", shim_fgetc}, {"getc", shim_fgetc},
    {"ungetc", shim_ungetc}, {"feof", shim_feof}, {"ferror", shim_ferror}, {"clearerr", shim_clearerr},
    {"rewind", shim_rewind}, {"fileno", shim_fileno}, {"setvbuf", shim_setvbuf}, {"remove", shim_remove},
    {"rename", shim_rename}, {"tmpfile", shim_tmpfile},
    {"open", shim_open}, {"__open_2", shim_open_2}, {"openat", shim_openat}, {"close", shim_close},
    {"read", shim_read}, {"write", shim_write}, {"pread", shim_pread}, {"pread64", shim_pread},
    {"pwrite", shim_pwrite}, {"pwrite64", shim_pwrite}, {"lseek", shim_lseek}, {"lseek64", shim_lseek},
    {"fsync", shim_fsync}, {"fdatasync", shim_fsync}, {"ftruncate", shim_ftruncate}, {"ftruncate64", shim_ftruncate},
    {"unlink", shim_unlink}, {"rmdir", shim_rmdir}, {"mkdir", shim_mkdir}, {"access", shim_access},
    {"getcwd", shim_getcwd}, {"chdir", shim_chdir}, {"realpath", shim_realpath}, {"isatty", shim_isatty},
    {"dup", shim_dup}, {"dup2", shim_dup2}, {"pipe", shim_pipe}, {"pipe2", shim_pipe2}, {"fcntl", shim_fcntl},
    {"socketpair", shim_socketpair}, {"eventfd", shim_eventfd}, {"poll", shim_poll}, {"select", shim_select},
    {"ioctl", shim_ioctl}, {"stat", shim_stat}, {"stat64", shim_stat}, {"lstat", shim_lstat},
    {"lstat64", shim_lstat}, {"fstat", shim_fstat}, {"fstat64", shim_fstat}, {"fstatat", shim_fstatat},
    {"fstatat64", shim_fstatat}, {"opendir", shim_opendir}, {"closedir", shim_closedir},
    {"rewinddir", shim_rewinddir}, {"readdir", shim_readdir}, {"readdir64", shim_readdir},
    {"mmap", shim_mmap}, {"mmap64", shim_mmap}, {"munmap", shim_munmap}, {"mprotect", shim_mprotect},
    {"madvise", shim_madvise}, {"mlock", shim_mlock}, {"munlock", shim_mlock},
    {"posix_memalign", shim_posix_memalign}, {"memalign", shim_memalign}, {"aligned_alloc", shim_aligned_alloc},
    {"malloc_usable_size", shim_malloc_usable_size},
    {"strcat", shim_strcat}, {"strncat", shim_strncat}, {"strrchr", shim_strrchr}, {"strstr", shim_strstr},
    {"strspn", shim_strspn}, {"strcspn", shim_strcspn}, {"strpbrk", shim_strpbrk}, {"strcasecmp", shim_strcasecmp},
    {"strncasecmp", shim_strncasecmp}, {"strnlen", shim_strnlen}, {"strcoll", shim_strcoll},
    {"strerror", shim_strerror}, {"strtok", shim_strtok}, {"strtok_r", shim_strtok_r}, {"strndup", shim_strndup},
    {"strlcpy", shim_strlcpy}, {"strlcat", shim_strlcat}, {"stpcpy", shim_stpcpy}, {"memchr", shim_memchr},
    {"memrchr", shim_memrchr}, {"wcslen", shim_wcslen},
    {"__memcpy_chk", shim_memcpy_chk}, {"__memmove_chk", shim_memmove_chk}, {"__memset_chk", shim_memset_chk},
    {"__strlen_chk", shim_strlen_chk}, {"__strcpy_chk", shim_strcpy_chk}, {"__strncpy_chk", shim_strncpy_chk},
    {"__strncpy_chk2", shim_strncpy_chk}, {"__strcat_chk", shim_strcat_chk}, {"__strncat_chk", shim_strncat_chk},
    {"__strchr_chk", shim_strchr_chk}, {"__strrchr_chk", shim_strrchr_chk}, {"__read_chk", shim_read_chk},
    {"__fgets_chk", shim_fgets_chk},
    {"isalpha", shim_isalpha}, {"isdigit", shim_isdigit}, {"isspace", shim_isspace}, {"isupper", shim_isupper},
    {"islower", shim_islower}, {"isalnum", shim_isalnum}, {"isprint", shim_isprint}, {"ispunct", shim_ispunct},
    {"isxdigit", shim_isxdigit}, {"iscntrl", shim_iscntrl}, {"isgraph", shim_isgraph}, {"toupper", shim_toupper},
    {"tolower", shim_tolower},
    {"abs", shim_abs}, {"labs", shim_labs}, {"llabs", shim_labs}, {"atoi", shim_atoi}, {"atol", shim_atol},
    {"atoll", shim_atol}, {"atof", shim_atof}, {"strtol", shim_strtol}, {"strtoll", shim_strtol},
    {"strtoimax", shim_strtol}, {"strtoul", shim_strtoul}, {"strtoull", shim_strtoul}, {"strtoumax", shim_strtoul},
    {"strtod", shim_strtod}, {"strtof", shim_strtof}, {"getenv", shim_getenv}, {"setenv", shim_setenv},
    {"unsetenv", shim_unsetenv}, {"rand", shim_rand}, {"srand", shim_srand}, {"random", shim_random},
    {"srandom", shim_srandom}, {"lrand48", shim_lrand48}, {"exit", shim_exit}, {"_exit", shim_exit},
    {"qsort", shim_qsort}, {"bsearch", shim_bsearch},
    {"sin", shim_sin}, {"cos", shim_cos}, {"tan", shim_tan}, {"asin", shim_asin}, {"acos", shim_acos},
    {"atan", shim_atan}, {"sinh", shim_sinh}, {"cosh", shim_cosh}, {"tanh", shim_tanh}, {"exp", shim_exp},
    {"exp2", shim_exp2}, {"expm1", shim_expm1}, {"log", shim_log}, {"log2", shim_log2}, {"log10", shim_log10},
    {"log1p", shim_log1p}, {"sqrt", shim_sqrt}, {"cbrt", shim_cbrt}, {"floor", shim_floor}, {"ceil", shim_ceil},
    {"round", shim_round}, {"trunc", shim_trunc}, {"rint", shim_rint}, {"fabs", shim_fabs}, {"pow", shim_pow},
    {"atan2", shim_atan2}, {"fmod", shim_fmod}, {"hypot", shim_hypot}, {"fmin", shim_fmin}, {"fmax", shim_fmax},
    {"copysign", shim_copysign}, {"remainder", shim_remainder},
    {"sinf", shim_sinf}, {"cosf", shim_cosf}, {"tanf", shim_tanf}, {"asinf", shim_asinf}, {"acosf", shim_acosf},
    {"atanf", shim_atanf}, {"sinhf", shim_sinhf}, {"coshf", shim_coshf}, {"tanhf", shim_tanhf}, {"expf", shim_expf},
    {"exp2f", shim_exp2f}, {"logf", shim_logf}, {"log2f", shim_log2f}, {"log10f", shim_log10f},
    {"sqrtf", shim_sqrtf}, {"cbrtf", shim_cbrtf}, {"floorf", shim_floorf}, {"ceilf", shim_ceilf},
    {"roundf", shim_roundf}, {"truncf", shim_truncf}, {"rintf", shim_rintf}, {"fabsf", shim_fabsf},
    {"powf", shim_powf}, {"atan2f", shim_atan2f}, {"fmodf", shim_fmodf}, {"hypotf", shim_hypotf},
    {"fminf", shim_fminf}, {"fmaxf", shim_fmaxf}, {"copysignf", shim_copysignf}, {"ldexp", shim_ldexp},
    {"ldexpf", shim_ldexpf}, {"scalbn", shim_ldexp}, {"scalbnf", shim_ldexpf}, {"frexp", shim_frexp},
    {"frexpf", shim_frexpf}, {"modf", shim_modf}, {"modff", shim_modff}, {"lround", shim_lround},
    {"llround", shim_lround}, {"lroundf", shim_lroundf}, {"llroundf", shim_lroundf}, {"lrint", shim_lrint},
    {"llrint", shim_lrint}, {"lrintf", shim_lrintf}, {"llrintf", shim_lrintf}, {"sincos", shim_sincos},
    {"sincosf", shim_sincosf},
    {"time", shim_time}, {"clock", shim_clock}, {"localtime", shim_localtime}, {"gmtime", shim_gmtime},
    {"localtime_r", shim_localtime_r}, {"gmtime_r", shim_gmtime_r}, {"mktime", shim_mktime},
    {"strftime", shim_strftime}, {"strftime_l", shim_strftime}, {"nanosleep", shim_nanosleep}, {"sleep", shim_sleep},
    {"getpid", shim_getpid}, {"getppid", shim_getppid}, {"gettid", shim_gettid}, {"getuid", shim_getuid},
    {"geteuid", shim_getuid}, {"getgid", shim_getuid}, {"getegid", shim_getuid}, {"sysconf", shim_sysconf},
    {"getpagesize", shim_getpagesize}, {"uname", shim_uname}, {"__errno", shim_errno_fn},
    {"__libc_current_sigrtmin", shim_sigrtmin}, {"__libc_current_sigrtmax", shim_sigrtmax},
    {"setlocale", shim_setlocale}, {"__system_property_get", shim_property_get},
    {"__system_property_find", shim_zero}, {"android_set_abort_message", shim_abort_message},
    {"syscall", shim_syscall}, {"signal", shim_zero}, {"bsd_signal", shim_zero}, {"sigaction", shim_zero},
    {"sigemptyset", shim_zero}, {"sigfillset", shim_zero}, {"sigaddset", shim_zero}, {"sigdelset", shim_zero},
    {"sigprocmask", shim_zero}, {"sigaltstack", shim_zero}, {"raise", shim_zero}, {"kill", shim_zero},
    {"tgkill", shim_zero}, {"prctl", shim_zero}, {"setpriority", shim_zero}, {"getpriority", shim_zero},
    {"sched_setaffinity", shim_zero}, {"sched_getaffinity", shim_minus1}, {"sched_setscheduler", shim_zero},
    {"sched_getscheduler", shim_zero}, {"sched_get_priority_max", shim_zero}, {"sched_get_priority_min", shim_zero},
    {"getrlimit", shim_zero}, {"setrlimit", shim_zero}, {"getrusage", shim_zero}, {"getauxval", shim_zero},
    {"dl_iterate_phdr", shim_dl_iterate_phdr}, {"atexit", shim_zero}, {"__register_atfork", shim_zero},
    {"pthread_atfork", shim_zero}, {"gethostname", shim_minus1}, {"fork", shim_minus1}, {"execv", shim_minus1},
    {"execvp", shim_minus1}, {"waitpid", shim_minus1}, {"system", shim_minus1}, {"popen", shim_zero},
    {"pthread_create", shim_pthread_create}, {"pthread_join", shim_zero}, {"pthread_detach", shim_zero},
    {"pthread_exit", shim_zero}, {"pthread_kill", shim_zero}, {"pthread_sigmask", shim_zero},
    {"pthread_equal", shim_pthread_equal}, {"pthread_setname_np", shim_zero}, {"pthread_getname_np", shim_zero},
    {"pthread_getattr_np", shim_zero}, {"pthread_getschedparam", shim_zero}, {"pthread_setschedparam", shim_zero},
    {"pthread_attr_init", shim_zero}, {"pthread_attr_destroy", shim_zero}, {"pthread_attr_setstacksize", shim_zero},
    {"pthread_attr_getstacksize", shim_attr_getstacksize}, {"pthread_attr_getstack", shim_attr_getstack},
    {"pthread_attr_setdetachstate", shim_zero}, {"pthread_attr_setschedparam", shim_zero},
    {"pthread_attr_setschedpolicy", shim_zero}, {"pthread_attr_getguardsize", shim_zero},
    {"pthread_attr_setstack", shim_zero}, {"pthread_attr_setguardsize", shim_zero},
    {"pthread_mutex_trylock", shim_mutex_trylock}, {"pthread_mutex_timedlock", shim_zero},
    {"pthread_mutexattr_setpshared", shim_zero},
    {"pthread_cond_init", shim_zero}, {"pthread_cond_destroy", shim_zero}, {"pthread_cond_signal", shim_zero},
    {"pthread_cond_broadcast", shim_zero}, {"pthread_cond_wait", shim_zero},
    {"pthread_cond_timedwait", shim_cond_timedwait}, {"pthread_cond_timedwait_monotonic_np", shim_cond_timedwait},
    {"pthread_cond_clockwait", shim_cond_timedwait},
    {"pthread_condattr_init", shim_zero}, {"pthread_condattr_destroy", shim_zero},
    {"pthread_condattr_setclock", shim_zero}, {"pthread_condattr_setpshared", shim_zero},
    {"pthread_rwlock_init", shim_zero}, {"pthread_rwlock_destroy", shim_zero}, {"pthread_rwlock_rdlock", shim_zero},
    {"pthread_rwlock_wrlock", shim_zero}, {"pthread_rwlock_unlock", shim_zero}, {"pthread_rwlock_tryrdlock", shim_zero},
    {"pthread_rwlock_trywrlock", shim_zero}, {"pthread_rwlockattr_init", shim_zero},
    {"pthread_rwlockattr_destroy", shim_zero}, {"pthread_rwlockattr_setkind_np", shim_zero},
    {"pthread_key_delete", shim_zero}, {"pthread_spin_init", shim_zero}, {"pthread_spin_lock", shim_zero},
    {"pthread_spin_unlock", shim_zero}, {"pthread_spin_destroy", shim_zero},
    {"sem_init", shim_zero}, {"sem_destroy", shim_zero}, {"sem_post", shim_zero}, {"sem_wait", shim_zero},
    {"sem_trywait", shim_zero}, {"sem_timedwait", shim_zero}, {"sem_getvalue", shim_zero},
    {"__cxa_guard_acquire", shim_cxa_guard_acquire}, {"__cxa_guard_release", shim_cxa_guard_release},
    {"__cxa_guard_abort", shim_zero}, {"__cxa_pure_virtual", shim_cxa_pure_virtual},
    {"__cxa_allocate_exception", shim_cxa_alloc_exc}, {"__cxa_free_exception", shim_op_delete},
    {"__cxa_throw", shim_cxa_throw}, {"__cxa_begin_catch", shim_zero}, {"__cxa_end_catch", shim_zero},
    {"__cxa_rethrow", shim_cxa_throw}, {"_Unwind_Resume", shim_cxa_throw},
    {"_Znwm", shim_op_new}, {"_Znam", shim_op_new}, {"_ZnwmRKSt9nothrow_t", shim_op_new},
    {"_ZnamRKSt9nothrow_t", shim_op_new}, {"_ZdlPv", shim_op_delete}, {"_ZdaPv", shim_op_delete},
    {"_ZdlPvm", shim_op_delete}, {"_ZdaPvm", shim_op_delete}, {"_ZdlPvRKSt9nothrow_t", shim_op_delete},
    {"_ZdaPvRKSt9nothrow_t", shim_op_delete},
    {"dlopen", shim_dlopen}, {"android_dlopen_ext", shim_dlopen}, {"dlclose", shim_dlclose},
    {"dlerror", shim_dlerror}, {"dlsym", shim_dlsym}, {"dlvsym", shim_dlsym}, {"dladdr", shim_dladdr},
    {"eglGetProcAddress", shim_egl_proc},
    {0, 0}};
