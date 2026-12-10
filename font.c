// Text rendering for NexusFont (replaces android.graphics.Paint/Canvas) with stb_truetype.
#include "z4.h"
#include <math.h>
#include <stdlib.h>
#define STB_TRUETYPE_IMPLEMENTATION
#include "third_party/stb_truetype.h"

// face 0: the game's text; face 1: bold, for the controls screen (falls back to face 0)
static stbtt_fontinfo faces[2], fi;
static int metrics[2][2], have_bold;
static float px = 12, scale;
static int ascent, descent;

int font_init(const char *path, int bold) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    unsigned char *buf = malloc(n);
    if (fread(buf, 1, n, f) != (size_t)n) { fclose(f); free(buf); return -1; }
    fclose(f);
    if (!stbtt_InitFont(&faces[bold], buf, 0)) { free(buf); return -1; }
    stbtt_GetFontVMetrics(&faces[bold], &metrics[bold][0], &metrics[bold][1], NULL);
    if (bold) have_bold = 1; else font_bold(0);
    return 0;
}
// selects the face; returns 1 if a real bold face is in use
int font_bold(int on) {
    int i = on && have_bold;
    fi = faces[i]; ascent = metrics[i][0]; descent = metrics[i][1];
    font_set_size(px);
    return i;
}

// Android's text size is the em size in pixels.
void font_set_size(float s) { px = s > 0 ? s : 1; scale = stbtt_ScaleForMappingEmToPixels(&fi, px); }
float font_size(void) { return px; }
void font_ascent_descent(float *a, float *d) { *a = ascent * scale; *d = -descent * scale; }

static float advance(int c, int next) {
    int adv, lsb;
    stbtt_GetCodepointHMetrics(&fi, c, &adv, &lsb);
    return (adv + (next ? stbtt_GetCodepointKernAdvance(&fi, c, next) : 0)) * scale;
}

float font_measure(const uint16_t *s, int n) {
    float w = 0;
    for (int i = 0; i < n; i++) w += advance(s[i], i + 1 < n ? s[i + 1] : 0);
    return w;
}

int font_break(const uint16_t *s, int n, float maxw) {
    float w = 0;
    for (int i = 0; i < n; i++) {
        w += advance(s[i], 0);
        if (w > maxw) return i;
    }
    return n;
}

// Draws with the baseline at y; align 0 left, 1 center, 2 right (Paint.Align).
void font_draw(uint32_t *dst, int w, int h, const uint16_t *s, int n, float x, float y, uint32_t argb, int align, int aa) {
    if (align) x -= font_measure(s, n) / (align == 1 ? 2 : 1);
    uint32_t ca = argb >> 24, cr = argb >> 16 & 0xff, cg = argb >> 8 & 0xff, cb = argb & 0xff;
    for (int i = 0; i < n; i++) {
        int c = s[i], x0, y0, x1, y1;
        float fx = x - floorf(x);
        stbtt_GetCodepointBitmapBoxSubpixel(&fi, c, scale, scale, fx, 0, &x0, &y0, &x1, &y1);
        int gw = x1 - x0, gh = y1 - y0;
        if (gw > 0 && gh > 0 && gw < 256 && gh < 256) {
            static unsigned char g[256 * 256];
            stbtt_MakeCodepointBitmapSubpixel(&fi, g, gw, gh, gw, scale, scale, fx, 0, c);
            int ox = (int)floorf(x) + x0, oy = (int)floorf(y + 0.5f) + y0;
            for (int yy = 0; yy < gh; yy++) {
                int py = oy + yy;
                if (py < 0 || py >= h) continue;
                for (int xx = 0; xx < gw; xx++) {
                    int pxl = ox + xx;
                    if (pxl < 0 || pxl >= w) continue;
                    uint32_t cov = g[yy * gw + xx];
                    if (!aa) cov = cov >= 128 ? 255 : 0;
                    uint32_t a = cov * ca / 255;
                    if (!a) continue;
                    uint32_t d = dst[py * w + pxl], da = d >> 24;
                    uint32_t r = (cr * a + (d >> 16 & 0xff) * (255 - a)) / 255;
                    uint32_t gg = (cg * a + (d >> 8 & 0xff) * (255 - a)) / 255;
                    uint32_t b = (cb * a + (d & 0xff) * (255 - a)) / 255;
                    uint32_t oa = a + da * (255 - a) / 255;
                    dst[py * w + pxl] = oa << 24 | r << 16 | gg << 8 | b;
                }
            }
        }
        x += advance(c, i + 1 < n ? s[i + 1] : 0);
    }
}
