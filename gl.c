// GLES1 stand-in: the game renders in software and only uploads its picture as a texture.
// We keep the texture on the CPU and copy the drawn quads into an RGB565 frame.
#include "z4.h"
#include <time.h>
#include <stdlib.h>
#include <string.h>

#define GL_FLOAT 0x1406
#define GL_SHORT 0x1402
#define GL_FIXED 0x140C
#define GL_BYTE 0x1400
#define GL_RGB 0x1907
#define GL_RGBA 0x1908
#define GL_UNSIGNED_BYTE 0x1401
#define GL_UNSIGNED_SHORT_5_6_5 0x8363
#define GL_TRIANGLES 4
#define GL_TRIANGLE_STRIP 5
#define GL_TRIANGLE_FAN 6

typedef struct { int w, h; uint16_t *px; } tex;
static tex texs[64];
static unsigned bound, next_tex = 1;
static uint16_t frame[1024 * 1024];
static int vp_w = GAME_W, vp_h = GAME_H;
static float ortho_l = 0, ortho_r = GAME_W, ortho_b = GAME_H, ortho_t = 0;
static uint16_t clear565;
// The game draws one full-screen 1:1 quad from its texture per frame. Such a quad is not copied: gl_frame then hands out
// the texture itself (direct). A pending glClear is only done when something else is drawn.
static const uint16_t *direct; static int direct_stride, clear_pending;
static void materialize(void) {
    if (clear_pending) { for (int i = 0; i < vp_w * vp_h; i++) frame[i] = clear565; clear_pending = 0; }
    if (direct) { for (int y = 0; y < vp_h; y++) memcpy(frame + y * vp_w, direct + y * direct_stride, vp_w * 2); direct = NULL; }
}
typedef struct { int size, type, stride; const void *p; } arr;
static arr va, ta;
static int verbose = 8;
double gl_ms;   // time spent in the copies below, read and reset by the timing log in main.c
static double gl_t(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6; }

static uint16_t to565(uint8_t r, uint8_t g, uint8_t b) { return (r >> 3) << 11 | (g >> 2) << 5 | b >> 3; }

static void convert(uint16_t *dst, int dstride, const void *src, int w, int h, int fmt, int type) {
    for (int y = 0; y < h; y++) {
        uint16_t *d = dst + y * dstride;
        if (type == GL_UNSIGNED_SHORT_5_6_5) memcpy(d, (const uint16_t *)src + y * w, w * 2);
        else if (fmt == GL_RGBA) { const uint8_t *s = (const uint8_t *)src + y * w * 4; for (int x = 0; x < w; x++, s += 4) d[x] = to565(s[0], s[1], s[2]); }
        else { const uint8_t *s = (const uint8_t *)src + y * w * 3; for (int x = 0; x < w; x++, s += 3) d[x] = to565(s[0], s[1], s[2]); }
    }
}

static void glGenTextures(int n, unsigned *ids) { for (int i = 0; i < n; i++) ids[i] = next_tex < 64 ? next_tex++ : 63; }
static void glBindTexture(unsigned target, unsigned id) { (void)target; bound = id < 64 ? id : 0; }
static void glTexImage2D(unsigned target, int level, int ifmt, int w, int h, int border, unsigned fmt, unsigned type, const void *px) {
    (void)target; (void)ifmt; (void)border;
    if (verbose > 0) { verbose--; LOGF("gl: TexImage2D tex=%u lvl=%d %dx%d fmt=%x type=%x", bound, level, w, h, fmt, type); }
    if (level) return;
    tex *t = &texs[bound];
    materialize();   // direct may point into this texture
    free(t->px);
    t->w = w; t->h = h; t->px = calloc((size_t)w * h, 2);
    if (px) convert(t->px, w, px, w, h, fmt, type);
}
static void glTexSubImage2D(unsigned target, int level, int x, int y, int w, int h, unsigned fmt, unsigned type, const void *px) {
    (void)target;
    tex *t = &texs[bound];
    if (level || !t->px || x < 0 || y < 0 || x + w > t->w || y + h > t->h) return;
    double t0 = gl_t();
    convert(t->px + y * t->w + x, t->w, px, w, h, fmt, type);
    gl_ms += gl_t() - t0;
}

static float fetch(const arr *a, int i, int c) {
    int es = a->type == GL_FLOAT || a->type == GL_FIXED ? 4 : a->type == GL_SHORT ? 2 : 1;
    const uint8_t *p = (const uint8_t *)a->p + i * (a->stride ? a->stride : a->size * es) + c * es;
    switch (a->type) {
    case GL_FLOAT: return *(const float *)p;
    case GL_FIXED: return *(const int32_t *)p / 65536.0f;
    case GL_SHORT: return *(const int16_t *)p;
    default: return *(const int8_t *)p;
    }
}

static void draw_quad(int first, int count) {
    tex *t = &texs[bound];
    if (!t->px || !va.p || !ta.p) return;
    float x0 = 1e9, y0 = 1e9, x1 = -1e9, y1 = -1e9, u0 = 0, v0 = 0, u1 = 0, v1 = 0;
    for (int i = first; i < first + count; i++) {
        float x = (fetch(&va, i, 0) - ortho_l) / (ortho_r - ortho_l) * vp_w;
        float y = (ortho_t - fetch(&va, i, 1)) / (ortho_t - ortho_b) * vp_h;
        float u = fetch(&ta, i, 0), v = fetch(&ta, i, 1);
        if (ta.type != GL_FLOAT && ta.type != GL_FIXED) { u /= t->w; v /= t->h; }
        if (x < x0) { x0 = x; u0 = u; } if (x > x1) { x1 = x; u1 = u; }
        if (y < y0) { y0 = y; v0 = v; } if (y > y1) { y1 = y; v1 = v; }
    }
    if (verbose > 0) { verbose--; LOGF("gl: quad (%.0f,%.0f)-(%.0f,%.0f) uv (%.3f,%.3f)-(%.3f,%.3f) tex %dx%d", x0, y0, x1, y1, u0, v0, u1, v1, t->w, t->h); }
    int ix0 = x0 < 0 ? 0 : (int)(x0 + 0.5f), iy0 = y0 < 0 ? 0 : (int)(y0 + 0.5f);
    int ix1 = x1 > vp_w ? vp_w : (int)(x1 + 0.5f), iy1 = y1 > vp_h ? vp_h : (int)(y1 + 0.5f);
    if (ix1 <= ix0 || iy1 <= iy0) return;
    double t0 = gl_t();
    float du = (u1 - u0) * t->w / (x1 - x0), dv = (v1 - v0) * t->h / (y1 - y0);
    int tx0 = (int)(u0 * t->w + (ix0 + 0.5f - x0) * du), ty0 = (int)(v0 * t->h + (iy0 + 0.5f - y0) * dv);
    int one = du > 0.9999f && du < 1.0001f && dv > 0.9999f && dv < 1.0001f && tx0 >= 0 && ty0 >= 0
              && tx0 + (ix1 - ix0) <= t->w && ty0 + (iy1 - iy0) <= t->h;
    if (one && ix0 == 0 && iy0 == 0 && ix1 == vp_w && iy1 == vp_h) {
        direct = t->px + ty0 * t->w + tx0; direct_stride = t->w; clear_pending = 0;
        gl_ms += gl_t() - t0;
        return;
    }
    materialize();
    if (one) {
        for (int y = iy0; y < iy1; y++) memcpy(frame + y * vp_w + ix0, t->px + (ty0 + y - iy0) * t->w + tx0, (ix1 - ix0) * 2);
        gl_ms += gl_t() - t0;
        return;
    }
    for (int y = iy0; y < iy1; y++) {
        int ty = (int)(v0 * t->h + (y + 0.5f - y0) * dv);
        if (ty < 0) ty = 0; if (ty >= t->h) ty = t->h - 1;
        const uint16_t *src = t->px + ty * t->w;
        uint16_t *dst = frame + y * vp_w;
        float fu = u0 * t->w + (ix0 + 0.5f - x0) * du;
        for (int x = ix0; x < ix1; x++, fu += du) {
            int tx = (int)fu;
            dst[x] = src[tx < 0 ? 0 : tx >= t->w ? t->w - 1 : tx];
        }
    }
    gl_ms += gl_t() - t0;
}

static void glDrawArrays(unsigned mode, int first, int count) {
    if (mode == GL_TRIANGLES) for (int i = 0; i + 6 <= count; i += 6) draw_quad(first + i, 6);
    else draw_quad(first, count);
}
static void glVertexPointer(int s, unsigned t, int st, const void *p) { va = (arr){ s, (int)t, st, p }; }
static void glTexCoordPointer(int s, unsigned t, int st, const void *p) { ta = (arr){ s, (int)t, st, p }; }
static void glViewport(int x, int y, int w, int h) {
    (void)x; (void)y;
    LOGF("gl: viewport %dx%d", w, h);
    if (w > 0 && h > 0 && w * h <= 1024 * 1024) { vp_w = w; vp_h = h; }
}
static void glOrthof(float l, float r, float b, float t, float n, float f) {
    (void)n; (void)f;
    LOGF("gl: ortho %.0f %.0f %.0f %.0f", l, r, b, t);
    ortho_l = l; ortho_r = r; ortho_b = b; ortho_t = t;
}
static void glClearColorx(int r, int g, int b, int a) {
    (void)a;
    clear565 = to565(r * 255 / 65536, g * 255 / 65536, b * 255 / 65536);
}
static void glClear(unsigned mask) {
    (void)mask;
    direct = NULL; clear_pending = 1;
}
static void gl_ignore(void) {}

const uint16_t *gl_frame(int *w, int *h, int *stride) {
    *w = vp_w; *h = vp_h;
    if (direct) { *stride = direct_stride; return direct; }
    materialize(); *stride = vp_w; return frame;
}

void *gl_lookup(const char *name) {
    static const struct { const char *n; void *f; } t[] = {
        { "glGenTextures", glGenTextures }, { "glBindTexture", glBindTexture },
        { "glTexImage2D", glTexImage2D }, { "glTexSubImage2D", glTexSubImage2D },
        { "glDrawArrays", glDrawArrays }, { "glVertexPointer", glVertexPointer },
        { "glTexCoordPointer", glTexCoordPointer }, { "glViewport", glViewport },
        { "glOrthof", glOrthof }, { "glClearColorx", glClearColorx }, { "glClear", glClear },
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) if (!strcmp(t[i].n, name)) return t[i].f;
    return gl_ignore;   // state calls (glEnable, glHint, glTexParameterx, ...) do not matter here
}
