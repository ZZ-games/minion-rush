/* ETC1 textures in WebGL.
 *
 * About 250 of the game's textures (the Universal / Illumination splash logos among them) are ETC1, which every
 * Android GPU takes as is. Browsers on PC and iPad have no ETC1 support, so WebGL refused the upload and those
 * textures stayed empty (drawn black). Here an ETC1 upload is decoded to plain RGB on the way in. A 1024x1024
 * texture takes a few ms; the colour data then costs 6x the GPU memory of ETC1, still small for these sizes.
 * ?ar.etc1=0 turns the decoder off (uploads go to WebGL unchanged, as before). */
#include "arecomp_rt.h"
#include <GLES3/gl3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GL_ETC1_RGB8_OES 0x8D64

static const int k_mod[8][4] = {{2, 8, -2, -8}, {5, 17, -5, -17}, {9, 29, -9, -29}, {13, 42, -13, -42},
                                {18, 60, -18, -60}, {24, 80, -24, -80}, {33, 106, -33, -106}, {47, 183, -47, -183}};
static inline uint8_t clamp8(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }
static inline int ext4(int v) { return (v << 4) | v; }
static inline int ext5(int v) { return (v << 3) | (v >> 2); }
static inline int sx3(int v) { return v >= 4 ? v - 8 : v; }

/* one 4x4 block -> rgb at dst (row stride `stride` bytes), clipped to cw x ch */
static void etc1_block(const uint8_t *b, uint8_t *dst, int stride, int cw, int ch) {
    uint32_t hi = (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3];
    uint32_t lo = (uint32_t)b[4] << 24 | (uint32_t)b[5] << 16 | (uint32_t)b[6] << 8 | b[7];
    int c1[3], c2[3];
    if (hi & 2) {                                   /* differential mode */
        int r = (hi >> 27) & 31, g = (hi >> 19) & 31, bl = (hi >> 11) & 31;
        c1[0] = ext5(r); c1[1] = ext5(g); c1[2] = ext5(bl);
        c2[0] = ext5((r + sx3((hi >> 24) & 7)) & 31); c2[1] = ext5((g + sx3((hi >> 16) & 7)) & 31);
        c2[2] = ext5((bl + sx3((hi >> 8) & 7)) & 31);
    } else {                                        /* individual mode */
        c1[0] = ext4((hi >> 28) & 15); c2[0] = ext4((hi >> 24) & 15);
        c1[1] = ext4((hi >> 20) & 15); c2[1] = ext4((hi >> 16) & 15);
        c1[2] = ext4((hi >> 12) & 15); c2[2] = ext4((hi >> 8) & 15);
    }
    int t1 = (hi >> 5) & 7, t2 = (hi >> 2) & 7, flip = hi & 1;
    for (int x = 0; x < cw; x++)
        for (int y = 0; y < ch; y++) {
            int i = x * 4 + y, idx = (int)(((lo >> (16 + i)) & 1) << 1 | ((lo >> i) & 1));
            int second = flip ? (y >= 2) : (x >= 2);
            const int *base = second ? c2 : c1;
            int m = k_mod[second ? t2 : t1][idx];
            uint8_t *p = dst + y * stride + x * 3;
            p[0] = clamp8(base[0] + m); p[1] = clamp8(base[1] + m); p[2] = clamp8(base[2] + m);
        }
}
static uint8_t *etc1_decode(const uint8_t *src, int w, int h, size_t size) {
    int bw = (w + 3) / 4, bh = (h + 3) / 4;
    if (w <= 0 || h <= 0 || (size_t)bw * bh * 8 > size) return NULL;
    uint8_t *out = malloc((size_t)w * h * 3);
    if (!out) return NULL;
    for (int by = 0; by < bh; by++)
        for (int bx = 0; bx < bw; bx++) {
            int cw = w - bx * 4 < 4 ? w - bx * 4 : 4, ch = h - by * 4 < 4 ? h - by * 4 : 4;
            etc1_block(src + ((size_t)by * bw + bx) * 8, out + ((size_t)by * 4 * w + bx * 4) * 3, w * 3, cw, ch);
        }
    return out;
}
static int etc1_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("ARECOMP_ETC1"); on = !(e && e[0] == '0'); }
    return on;
}
static int g_logged;
static void upload_rgb(int sub, ARCtx *c, GLenum target, GLint level, GLint xo, GLint yo, GLsizei w, GLsizei h,
                       const uint8_t *src, size_t size) {
    uint8_t *rgb = etc1_decode(src, w, h, size);
    if (!rgb) { fprintf(stderr, "[etc1] %dx%d: bad size %zu, texture left empty\n", w, h, size); return; }
    GLint align = 4; glGetIntegerv(GL_UNPACK_ALIGNMENT, &align);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    if (sub) glTexSubImage2D(target, level, xo, yo, w, h, GL_RGB, GL_UNSIGNED_BYTE, rgb);
    else glTexImage2D(target, level, GL_RGB, w, h, 0, GL_RGB, GL_UNSIGNED_BYTE, rgb);
    glPixelStorei(GL_UNPACK_ALIGNMENT, align);
    free(rgb);
    if (g_logged++ < 2) fprintf(stderr, "[etc1] decoded a %dx%d ETC1 texture for WebGL\n", w, h);
    (void)c;
}
/* The loading screen. From the studio logos until the loading screen the game draws only the Play Healthy notice
 * (from about 12 s on a PC); the page covers that gap with its studio logo overlay and needs to know when to take it
 * away. The loading screen ("Quick tip") draws textures of its own, first drawn a couple of seconds after the notice.
 * So each draw notes its bound texture (a handful of draws a frame at that point), and the first texture drawn for
 * the first time at least 0.5 s after the first drawing at all is the loading screen. Logged for the page; after
 * that the draws pass straight through. */
#include <emscripten.h>
static volatile int g_ls_done;
static double g_first_draw;
static unsigned char g_drawn[4096];
static int g_checks;
static void splash_check(void) {
    if (++g_checks > 20000) { g_ls_done = 1; return; }     /* missed it (no notice shown): stop asking; the page also
                                                            * ends the overlay when the main menu draws */
    GLint t = 0; glGetIntegerv(GL_TEXTURE_BINDING_2D, &t);
    if (t <= 0 || t >= 4096 || g_drawn[t]) return;
    g_drawn[t] = 1;
    double now = emscripten_get_now();
    if (!g_first_draw) { g_first_draw = now; return; }
    if (now - g_first_draw >= 500) { g_ls_done = 1; fprintf(stderr, "[studio] loading screen drawn\n"); }
}
static void splash_draw_elements(ARCtx *c) {
    if (!g_ls_done) splash_check();
    glDrawElements((GLenum)c->x[0], (GLsizei)c->x[1], (GLenum)c->x[2], G2H(c->x[3]));
}
static void splash_draw_arrays(ARCtx *c) {
    if (!g_ls_done) splash_check();
    glDrawArrays((GLenum)c->x[0], (GLint)c->x[1], (GLsizei)c->x[2]);
}
/* glCompressedTexImage2D(target, level, internalformat, w, h, border, imageSize, data) */
static void etc1_teximage(ARCtx *c) {
    GLenum fmt = (GLenum)c->x[2];
    const void *data = c->x[7] ? (const void *)G2H(c->x[7]) : NULL;
    if (fmt == GL_ETC1_RGB8_OES && etc1_on() && data) {
        upload_rgb(0, c, (GLenum)c->x[0], (GLint)c->x[1], 0, 0, (GLsizei)c->x[3], (GLsizei)c->x[4], data, (size_t)(uint32_t)c->x[6]);
        return;
    }
    glCompressedTexImage2D((GLenum)c->x[0], (GLint)c->x[1], fmt, (GLsizei)c->x[3], (GLsizei)c->x[4], (GLint)c->x[5],
                           (GLsizei)c->x[6], data);
}
/* glCompressedTexSubImage2D(target, level, x, y, w, h, format, imageSize, data[stack]) */
static void etc1_subimage(ARCtx *c) {
    GLenum fmt = (GLenum)c->x[6];
    uint64_t gp; memcpy(&gp, G2H(c->sp), 8);
    const void *data = gp ? (const void *)G2H(gp) : NULL;
    if (fmt == GL_ETC1_RGB8_OES && etc1_on() && data) {
        upload_rgb(1, c, (GLenum)c->x[0], (GLint)c->x[1], (GLint)c->x[2], (GLint)c->x[3], (GLsizei)c->x[4],
                   (GLsizei)c->x[5], data, (size_t)(uint32_t)c->x[7]);
        return;
    }
    glCompressedTexSubImage2D((GLenum)c->x[0], (GLint)c->x[1], (GLint)c->x[2], (GLint)c->x[3], (GLsizei)c->x[4],
                              (GLsizei)c->x[5], fmt, (GLsizei)c->x[7], data);
}
__attribute__((constructor)) static void etc1_reg(void) {
    arecomp_mod_shim("glCompressedTexImage2D", etc1_teximage);
    arecomp_mod_shim("glCompressedTexSubImage2D", etc1_subimage);
    arecomp_mod_shim("glDrawElements", splash_draw_elements); arecomp_mod_shim("glDrawArrays", splash_draw_arrays);
}

/* The engine picks its texture path from the GL_EXTENSIONS string: list ETC1 there (the uploads are decoded above). */
static void etc1_getstring(ARCtx *c) {
    GLenum name = (GLenum)c->x[0];
    const char *s = (const char *)glGetString(name);
    if (name == GL_EXTENSIONS && etc1_on() && s) {
        static char *ext;
        if (!ext) {
            size_t n = strlen(s);
            ext = malloc(n + 48);
            if (ext) { memcpy(ext, s, n); strcpy(ext + n, " GL_OES_compressed_ETC1_RGB8_texture"); }
        }
        if (ext) s = ext;
    }
    c->x[0] = H2G((const void *)s);
}
__attribute__((constructor)) static void etc1_reg2(void) { arecomp_mod_shim("glGetString", etc1_getstring); }
