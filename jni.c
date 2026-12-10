// A small stand-in for the Java side of the game: JNIEnv/JavaVM tables, objects and
// the Java methods the native code calls (com.gamevil.nexus2.Natives, NexusFont, ...).
#include "z4.h"
#include <fcntl.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum { K_CLASS = 1, K_STRING, K_BYTES, K_SHORTS, K_INTS, K_FLOATS, K_OBJS, K_OBJ };
#define MAGIC 0x4a4f424a
typedef struct jobj {
    uint32_t magic; int kind; bool keep; struct jobj *next;
    const char *cls;   // class name (K_CLASS, K_OBJ)
    int len;           // element count
    void *data;        // elements or UTF-16 chars
    char *utf;         // cached UTF-8 for strings
} jobj;
typedef union { uint8_t z; int8_t b; uint16_t c; int16_t s; int32_t i; int64_t j; float f; double d; void *l; } jvalue;
typedef struct { char cls[64], name[64], sig[160]; } jmeth;
typedef struct { char cls[64], name[64], sig[64]; } jfield;

static jobj *locals;
static int frame_depth;

static jobj *new_obj(int kind, const char *cls, int len, size_t esize) {
    jobj *o = calloc(1, sizeof(jobj));
    o->magic = MAGIC; o->kind = kind; o->cls = cls; o->len = len;
    if (esize) o->data = calloc(len ? len : 1, esize);
    if (frame_depth) { o->next = locals; locals = o; } else o->keep = true;
    return o;
}
static void free_obj(jobj *o) { free(o->data); free(o->utf); o->magic = 0; free(o); }

void jni_frame_begin(void) { frame_depth++; }
void jni_frame_end(void) {
    if (--frame_depth) return;
    jobj *o = locals; locals = NULL;
    while (o) { jobj *n = o->next; if (!o->keep) free_obj(o); o = n; }
}

static const char *ocls(jobj *o) { return o && o->magic == MAGIC ? o->cls : NULL; }

// ---------- strings ----------
static jobj *new_string16(const uint16_t *s, int n) {
    jobj *o = new_obj(K_STRING, "java/lang/String", n, 2);
    memcpy(o->data, s, n * 2);
    return o;
}
static jobj *new_string(const char *u) {
    int n = 0, cap = strlen(u) + 1;
    uint16_t *tmp = malloc(cap * 2);
    const uint8_t *p = (const uint8_t *)u;
    while (*p) {
        uint32_t c = *p++;
        if (c >= 0xe0 && p[0] && p[1]) { c = (c & 0x0f) << 12 | (p[0] & 0x3f) << 6 | (p[1] & 0x3f); p += 2; }
        else if (c >= 0xc0 && p[0]) { c = (c & 0x1f) << 6 | (p[0] & 0x3f); p++; }
        tmp[n++] = c;
    }
    jobj *o = new_string16(tmp, n);
    free(tmp);
    return o;
}
void *jni_new_string(const char *u) { return new_string(u); }
static const char *utf8(jobj *s) {
    if (!s) return "";
    if (s->utf) return s->utf;
    char *out = malloc(s->len * 3 + 1), *q = out;
    for (int i = 0; i < s->len; i++) {
        uint16_t c = ((uint16_t *)s->data)[i];
        if (c < 0x80) *q++ = c;
        else if (c < 0x800) { *q++ = 0xc0 | c >> 6; *q++ = 0x80 | (c & 0x3f); }
        else { *q++ = 0xe0 | c >> 12; *q++ = 0x80 | (c >> 6 & 0x3f); *q++ = 0x80 | (c & 0x3f); }
    }
    *q = 0;
    return s->utf = out;
}
static jobj *new_bytes(const void *p, int n) {
    jobj *o = new_obj(K_BYTES, "[B", n, 1);
    if (p) memcpy(o->data, p, n);
    return o;
}

// ---------- classes and well-known objects ----------
static jobj *classes[64]; static int nclasses;
void *jni_class(const char *name) {
    for (int i = 0; i < nclasses; i++) if (!strcmp(classes[i]->cls, name)) return classes[i];
    jobj *c = new_obj(K_CLASS, strdup(name), 0, 0);
    c->keep = true;
    return classes[nclasses++] = c;
}
static jobj *keep(jobj *o) { o->keep = true; return o; }
static jobj *activity, *pkg_manager, *pkg_info, *signature;

// ---------- the signing certificate of the player's APK ----------
// PackageInfo.signatures[0].hashCode() is Arrays.hashCode() over the DER certificate.
static int der_len(const uint8_t *p, size_t *hdr) {
    if (p[1] < 0x80) { *hdr = 2; return p[1]; }
    int n = p[1] & 0x7f, l = 0;
    for (int i = 0; i < n; i++) l = l << 8 | p[2 + i];
    *hdr = 2 + n; return l;
}
static int cert_hash(void) {
    size_t sz, h;
    uint8_t *p = apk_read("META-INF/CERT.RSA", &sz);
    if (!p) { LOGF("jni: no META-INF/CERT.RSA"); return 0; }
    // ContentInfo SEQ -> OID, [0] -> SignedData SEQ -> version, digestAlgs, contentInfo, [0] certificates
    const uint8_t *q = p; der_len(q, &h); q += h;             // ContentInfo
    q += 2 + q[1];                                             // contentType OID
    der_len(q, &h); q += h;                                    // [0] explicit
    der_len(q, &h); q += h;                                    // SignedData
    for (int i = 0; i < 3; i++) { int l = der_len(q, &h); q += h + l; }
    int hash = 0;
    if (*q == 0xa0) {
        der_len(q, &h); q += h;
        int l = der_len(q, &h); l += h;
        hash = 1;
        for (int i = 0; i < l; i++) hash = 31 * hash + (int8_t)q[i];
    }
    free(p);
    return hash;
}

// ---------- saves (the Android build keeps them in SharedPreferences "gameSave") ----------
static char *save_path(const char *key) {
    static char buf[1024];
    snprintf(buf, sizeof buf, "%s/%s", g_save_dir, key);
    for (char *c = buf + strlen(g_save_dir) + 1; *c; c++) if (*c == '/') *c = '_';
    return buf;
}
static uint32_t crc32(const uint8_t *d, size_t n);
static int read_all(const char *path, uint8_t **out) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *d = malloc(n ? n : 1);
    if (fread(d, 1, n, f) != (size_t)n) { free(d); fclose(f); return -1; }
    fclose(f); *out = d; return (int)n;
}
// Each save has a "<file>.crc" with its length and CRC32, and the version before it stays as "<file>.bak".
// A file that no longer matches its .crc (cut off by switching the device off, say) is replaced by the backup.
static int crc_ok(const char *path, const uint8_t *d, int n) {
    char cp[1100]; snprintf(cp, sizeof cp, "%s.crc", path);
    FILE *f = fopen(cp, "r");
    if (!f) return 1;   // saves from older builds have no .crc
    int len = -1; unsigned c = 0; int ok = fscanf(f, "%d %x", &len, &c) == 2;
    fclose(f);
    return !ok || (len == n && c == crc32(d, n));
}
static int save_slot(const char *key) { int n; char c; return sscanf(key, "Save%d.da%c", &n, &c) == 2 && c == 't' ? n : -1; }
static int intact(const char *path) { uint8_t *d; int n = read_all(path, &d); if (n < 0) return 0; int ok = crc_ok(path, d, n); free(d); return ok; }
// The game only accepts a SaveN.dat together with the option.sav written right after it, so the backup is a pair:
// SaveN.dat.bak and option.sav.bakN. A damaged SaveN.dat switches both files to the backup pair.
static int backup_slot(void) {
    char p[1100], b[1100], o[1100];
    for (int i = 0; i < 10; i++) {
        snprintf(p, sizeof p, "%s/Save%d.dat", g_save_dir, i);
        snprintf(b, sizeof b, "%s.bak", p); snprintf(o, sizeof o, "%s/option.sav.bak%d", g_save_dir, i);
        if (access(p, F_OK) == 0 && !intact(p) && intact(b) && intact(o)) return i;
    }
    return -1;
}
static int load_checked(const char *key, uint8_t **out) {
    char p[1100]; snprintf(p, sizeof p, "%s", save_path(key));
    int slot = save_slot(key), bs = backup_slot();
    if (bs >= 0 && (slot == bs || !strcmp(key, "option.sav"))) {
        char b[1100];
        if (slot >= 0) snprintf(b, sizeof b, "%s.bak", p); else snprintf(b, sizeof b, "%s.bak%d", p, bs);
        LOGF("save: Save%d.dat is damaged, using the backup for %s", bs, key);
        return read_all(b, out);
    }
    return read_all(p, out);
}
static int file_size(const char *key) { uint8_t *d; int n = load_checked(key, &d); if (n < 0) return 0; free(d); return n; }
static jobj *load_file(const char *key) {
    uint8_t *d; int n = load_checked(key, &d);
    if (n < 0) return NULL;
    jobj *o = new_bytes(NULL, n);
    memcpy(o->data, d, n); free(d);
    return o;
}
static uint32_t crc32(const uint8_t *d, size_t n) {
    uint32_t c = ~0u;
    while (n--) { c ^= *d++; for (int k = 0; k < 8; k++) c = c >> 1 ^ (0xedb88320 & -(c & 1)); }
    return ~c;
}
// Save events also go to <save dir>/save_log.txt, which survives restarts (log.txt does not).
#define SAVELOG(...) do { LOGF(__VA_ARGS__); char lp_[1100]; snprintf(lp_, sizeof lp_, "%s/save_log.txt", g_save_dir); \
    FILE *lf_ = fopen(lp_, "a"); if (lf_) { time_t t_ = time(NULL); char ts_[32]; strftime(ts_, sizeof ts_, "%m-%d %H:%M:%S ", localtime(&t_)); \
    fputs(ts_, lf_); fprintf(lf_, __VA_ARGS__); fputc('\n', lf_); fclose(lf_); } } while (0)
static int write_synced(const char *path, const void *d, size_t n) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) return 0;
    size_t done = 0;
    while (done < n) { ssize_t w = write(fd, (const char *)d + done, n - done); if (w <= 0) break; done += w; }
    int ok = done == n && fsync(fd) == 0;
    return close(fd) == 0 && ok;
}
static void sync_dir(void) { int fd = open(g_save_dir, O_RDONLY | O_DIRECTORY); if (fd >= 0) { fsync(fd); close(fd); } }
static int save_file(const char *key, jobj *b) {
    if (!b) return 0;
    char p[1100], tmp[1100], cp[1100], bak[1100];
    snprintf(p, sizeof p, "%s", save_path(key));
    snprintf(tmp, sizeof tmp, "%s.tmp", p); snprintf(cp, sizeof cp, "%s.crc", p);
    snprintf(bak, sizeof bak, "%s.bak", p);
    uint32_t c = crc32(b->data, b->len);
    int ok = 0;
    for (int tries = 0; tries < 3 && !ok; tries++) {   // write, then read back and compare
        uint8_t *r; int n;
        if (write_synced(tmp, b->data, b->len) && (n = read_all(tmp, &r)) >= 0) {
            ok = n == b->len && !memcmp(r, b->data, n);
            free(r);
        }
        if (!ok) LOGF("save: %s read back wrong (try %d)", key, tries + 1);
    }
    if (!ok) { unlink(tmp); return 0; }
    int slot = save_slot(key);
    if (slot >= 0 && intact(p)) {   // keep the current SaveN.dat and its option.sav as the backup pair
        char o[1100], ob[1100], x[1100], y[1100];
        snprintf(o, sizeof o, "%s/option.sav", g_save_dir); snprintf(ob, sizeof ob, "%s.bak%d", o, slot);
        uint8_t *d; int n = read_all(o, &d);
        if (n >= 0 && crc_ok(o, d, n)) {
            char line[32]; snprintf(line, sizeof line, "%d %08x\n", n, crc32(d, n));
            snprintf(x, sizeof x, "%s.crc", ob);
            if (write_synced(ob, d, n) && write_synced(x, line, strlen(line))) {
                rename(p, bak);
                snprintf(x, sizeof x, "%s.crc", p); snprintf(y, sizeof y, "%s.bak.crc", p);
                if (rename(x, y)) unlink(y);
            }
        }
        if (n >= 0) free(d);
    }
    rename(tmp, p);
    char line[32]; snprintf(line, sizeof line, "%d %08x\n", (int)b->len, c);
    snprintf(tmp, sizeof tmp, "%s.crc.tmp", p);
    if (write_synced(tmp, line, strlen(line))) rename(tmp, cp);
    sync_dir();
    return b->len;
}

// ---------- NexusFont: Android Canvas text rendering ----------
static struct {
    int w, h, bpp; uint32_t colorkey; bool aa; int align, cur_font;
    uint32_t *canvas; jobj *pixels; uint32_t color;
    uint16_t *str; int len;
    jobj *rect, *size;
} gfa = { .color = 0xff000000, .cur_font = -1, .aa = true };

static void gfa_set(const uint16_t *s, int n) {
    free(gfa.str);
    gfa.str = malloc((n + 1) * 2);
    memcpy(gfa.str, s, n * 2);
    gfa.len = n;
}
static int descent_i(void) { float a, d; font_ascent_descent(&a, &d); return (int)ceilf(d); }
static void gfa_clear(void) {
    uint32_t c = gfa.bpp == 16 ? gfa.colorkey : 0;
    for (int i = 0; i < gfa.w * gfa.h; i++) gfa.canvas[i] = c;
}
static void gfa_draw(const uint16_t *s, int n, float x, float y) {
    font_draw(gfa.canvas, gfa.w, gfa.h, s, n, x, y, gfa.color, gfa.align, gfa.aa);
}
static int is_word_char(uint16_t c) { return c > ' ' && c != '.' && c != ',' && c != '!' && c != '?'; }
// java.text.BreakIterator word boundaries, simplified: runs of word characters, every other char alone.
static int next_boundary(const uint16_t *s, int n, int i) {
    if (i >= n) return -1;
    if (!is_word_char(s[i])) return i + 1;
    while (i < n && is_word_char(s[i])) i++;
    return i;
}
// Characters of the next line: whole words that fit, or everything if no word fits.
static int line_take(const uint16_t *s, int n, float maxw, bool *last) {
    int fit = font_break(s, n, maxw), acc = 0;
    *last = true;
    if (fit >= n) return n;
    for (int b = next_boundary(s, n, 0); b != -1 && b <= fit; b = next_boundary(s, n, b)) acc = b;
    if (acc <= 0) return n;   // the Android code then draws the rest unbroken and stops
    *last = false;
    return acc;
}
// GFA_DrawText / GFA_MeasureText: returns the y after the last line, *w the widest line.
static float gfa_layout(float x, float y, float maxw, bool draw, float *w) {
    float line = (int)font_size();
    const uint16_t *s = gfa.str; int n = gfa.len;
    bool last;
    *w = 0;
    if (draw) y += line;
    for (;;) {
        int k = line_take(s, n, maxw, &last);
        bool wrapped = k < n || font_break(s, n, maxw) < n;
        if (draw) gfa_draw(s, k, x, y);
        float lw = font_measure(s, k);
        if (lw > *w) *w = lw;
        if (wrapped) y += line;   // wrapped lines advance, the final unwrapped one does not
        if (last) break;
        s += k; n -= k;
    }
    return y;
}

static jobj *float_arr(jobj **slot, int n) {
    if (!*slot) *slot = keep(new_obj(K_FLOATS, "[F", n, 4));
    return *slot;
}

static jvalue nexus_font(const char *m, jvalue *a) {
    jvalue r = {0};
    if (!strcmp(m, "GFA_Init")) {
        if (gfa.canvas) { r.z = 1; return r; }
        gfa.w = a[0].i; gfa.h = a[1].i; gfa.bpp = a[2].i; gfa.colorkey = a[3].i; gfa.aa = a[4].z;
        gfa.canvas = calloc(gfa.w * gfa.h, 4);
        gfa.pixels = keep(gfa.bpp == 16 ? new_obj(K_SHORTS, "[S", gfa.w * gfa.h, 2) : new_obj(K_INTS, "[I", gfa.w * gfa.h, 4));
        font_set_size(12);
        gfa.color = 0xff000000; gfa.align = 0; gfa.cur_font = -1;
        LOGF("font: init %dx%d bpp %d key %08x aa %d", gfa.w, gfa.h, gfa.bpp, gfa.colorkey, gfa.aa);
        r.z = 1;
    } else if (!strcmp(m, "GFA_IsInitialized")) r.z = gfa.canvas != NULL;
    else if (!strcmp(m, "GFA_Release")) { }
    else if (!strcmp(m, "GFA_CreateFont")) r.i = 0;
    else if (!strcmp(m, "GFA_SetFont")) { r.i = gfa.cur_font; gfa.cur_font = a[0].i; }
    else if (!strcmp(m, "GFA_GetCurrentFont")) r.i = gfa.cur_font;
    else if (!strcmp(m, "GFA_ReleaseFont")) { if (gfa.cur_font == a[0].i) gfa.cur_font = -1; }
    else if (!strcmp(m, "GFA_SetAntiAlias")) gfa.aa = a[0].z;
    else if (!strcmp(m, "GFA_SetColor")) gfa.color = a[0].i;
    else if (!strcmp(m, "GFA_GetColor")) r.i = gfa.color;
    else if (!strcmp(m, "GFA_SetTextSize")) font_set_size(a[0].f);
    else if (!strcmp(m, "GFA_GetTextSize")) r.f = font_size();
    else if (!strcmp(m, "GFA_CharHeight")) r.i = (int)font_size();
    else if (!strcmp(m, "GFA_CharWidth")) r.i = (int)font_size();   // width of a full-width glyph
    else if (!strcmp(m, "GFA_GetAscent")) { float as, d; font_ascent_descent(&as, &d); r.i = (int)ceilf(as); }
    else if (!strcmp(m, "GFA_GetDescent")) r.i = descent_i();
    else if (!strcmp(m, "GFA_SetTextAlign")) gfa.align = a[0].i == 0 ? 1 : a[0].i == 2 ? 2 : 0;
    else if (!strcmp(m, "GFA_SetLocale")) { }
    else if (!strcmp(m, "GFA_SetString")) {
        jobj *s = a[0].l; int n = s ? s->len : 0;
        if (a[1].i > 0 && a[1].i < n) n = a[1].i;
        gfa_set(s ? s->data : NULL, n);
    } else if (!strcmp(m, "GFA_SetStringFromUnicode")) {
        jobj *b = a[0].l; gfa_set(b->data, b->len / 2);
    } else if (!strcmp(m, "GFA_SetStringFromKSC5601")) {
        jobj *b = a[0].l; uint16_t *t = malloc(b->len * 2 + 2); int n = 0;
        for (int i = 0; i < b->len && ((uint8_t *)b->data)[i]; i++) { uint8_t c = ((uint8_t *)b->data)[i]; t[n++] = c < 0x80 ? c : '?'; if (c >= 0x80) i++; }
        gfa_set(t, n); free(t);
    } else if (!strcmp(m, "GFA_GetStringLength")) r.i = gfa.len;
    else if (!strcmp(m, "GFA_GetTextWidth")) {
        jobj *s = a[0].l; int n = s ? s->len : 0; if (a[1].i < n) n = a[1].i;
        r.f = s ? font_measure(s->data, n) : 0;
    } else if (!strcmp(m, "GFA_DrawText")) {
        float *rc = float_arr(&gfa.rect, 4)->data, w;
        gfa_clear();
        rc[0] = a[0].f; rc[1] = a[1].f; rc[2] = 0;
        float y = gfa_layout(a[0].f, a[1].f, a[3].f, true, &w);
        rc[2] = w; rc[3] = y - rc[1] + descent_i();
        r.l = gfa.rect;
    } else if (!strcmp(m, "GFA_DrawFont")) {
        float *rc = float_arr(&gfa.rect, 4)->data, ch = (int)font_size();
        gfa_clear();
        gfa_draw(gfa.str, gfa.len, 0, ch - descent_i() + 1);
        rc[0] = rc[1] = 0; rc[2] = font_measure(gfa.str, gfa.len); rc[3] = ch + 1;
        r.l = gfa.rect;
    } else if (!strcmp(m, "GFA_MeasureText")) {
        float *sz = float_arr(&gfa.size, 2)->data, w;
        float y = gfa_layout(0, 0, a[1].f, false, &w);
        sz[0] = w; sz[1] = y + descent_i();
        r.l = gfa.size;
    } else if (!strcmp(m, "GFA_GetWordwrapPosition")) {
        int want = a[0].i, cnt = 0;
        r.i = -1;
        if (font_break(gfa.str, gfa.len, a[1].f) >= gfa.len) return r;
        for (int p = 0, b; (b = next_boundary(gfa.str, gfa.len, p)) != -1; p = b) {
            if (b - p == 1) continue;
            if (want != -1 && cnt == want) { r.i = b; return r; }
            cnt++;
        }
        if (want == -1) r.i = cnt;
    } else if (!strcmp(m, "GFA_GetWordwrapPositionEx")) {
        jobj *out = a[1].l; int pos = 0, k = 0, n = gfa.len; const uint16_t *s = gfa.str;
        while (n > 0) {
            int fit = font_break(s, n, a[0].f);
            if (fit <= 0 || fit >= n) break;
            s += fit; n -= fit; pos += fit;
            if (out && k < out->len) ((int *)out->data)[k++] = pos; else break;
        }
        r.i = k;
    } else if (!strcmp(m, "GFA_GetPixels16") || !strcmp(m, "GFA_GetPixels32")) {
        int n = gfa.w * gfa.h;
        if (gfa.bpp == 16) {
            uint16_t *d = gfa.pixels->data;
            for (int i = 0; i < n; i++) { uint32_t c = gfa.canvas[i]; d[i] = (c >> 19 & 0x1f) << 11 | (c >> 10 & 0x3f) << 5 | (c >> 3 & 0x1f); }
        } else {
            uint32_t *d = gfa.pixels->data;   // Android ARGB_8888 memory order: R,G,B,A
            for (int i = 0; i < n; i++) { uint32_t c = gfa.canvas[i]; d[i] = (c & 0xff00ff00) | (c >> 16 & 0xff) | (c & 0xff) << 16; }
        }
        r.l = gfa.pixels;
    } else LOGF("jni: NexusFont.%s not handled", m);
    return r;
}

// ---------- async timer (NexusGLActivity.OnAsyncTimerSet) ----------
static struct { int active, index, stamp, has_stamp; uint32_t due; } timer;
int jni_frame_ms;   // Natives.SetSpeed(fps): the Java GL thread waits 1000/fps ms per frame; 0 = not set
extern uint32_t now_ms(void);
int jni_timer_due(int *index, int *stamp, int *has_stamp) {
    if (!timer.active || (int32_t)(now_ms() - timer.due) < 0) return 0;
    timer.active = 0; *index = timer.index; *stamp = timer.stamp; *has_stamp = timer.has_stamp;
    return 1;
}

// ---------- method dispatch ----------
static int gl_linear = 1;
const char *g_last_java = "";   // last Java method the game called, for the crash log
static jvalue call_java(jmeth *m, jobj *self, jvalue *a) {
    jvalue r = {0};
    g_last_java = m->name;
    const char *n = m->name;
    const char *ret = strchr(m->sig, ')') + 1;
    (void)self;
    if (!strcmp(m->cls, "com/gamevil/nexus2/NexusFont")) return nexus_font(n, a);
    if (!strcmp(n, "isAssetExist")) { char p[300]; snprintf(p, sizeof p, "assets/%s", utf8(a[0].l)); r.i = apk_exists(p); }
    else if (!strcmp(n, "readAssete")) {
        char p[300]; size_t sz; snprintf(p, sizeof p, "assets/%s", utf8(a[0].l));
        void *d = apk_read(p, &sz);
        if (d) { jobj *o = new_obj(K_BYTES, "[B", 0, 0); o->data = d; o->len = sz; r.l = o; }
        else LOGF("jni: missing asset %s", p);
    }
    else if (!strcmp(n, "isFileExist")) { r.i = file_size(utf8(a[0].l)); LOGF("save: exist %s = %d", utf8(a[0].l), r.i); }
    else if (!strcmp(n, "loadFile")) { r.l = load_file(utf8(a[0].l)); jobj *o = r.l;
        SAVELOG("save: load %s = %d crc %08x", utf8(a[0].l), o ? o->len : -1, o ? crc32(o->data, o->len) : 0); }
    else if (!strcmp(n, "saveFile")) { r.i = save_file(utf8(a[0].l), a[1].l); jobj *o = a[1].l;
        SAVELOG("save: write %s = %d crc %08x", utf8(a[0].l), r.i, o ? crc32(o->data, o->len) : 0); }
    // The game deletes a save it finds damaged: keep it as <name>.bad so it can still be looked at.
    else if (!strcmp(n, "deleteFile")) {
        char p[1100], x[1100]; snprintf(p, sizeof p, "%s", save_path(utf8(a[0].l)));
        snprintf(x, sizeof x, "%s.bad", p); rename(p, x);
        snprintf(x, sizeof x, "%s.crc", p); unlink(x);
        snprintf(x, sizeof x, "%s.bak", p); unlink(x);   // a deleted save must not come back as backup
        snprintf(x, sizeof x, "%s.bak.crc", p); unlink(x);
        int sl = save_slot(utf8(a[0].l));
        if (sl >= 0) { snprintf(x, sizeof x, "%s/option.sav.bak%d", g_save_dir, sl); unlink(x); strcat(x, ".crc"); unlink(x); }
        sync_dir(); SAVELOG("save: delete %s", utf8(a[0].l));
    }
    // The app's files dir: at start the game moves saves of older versions found there into the
    // SharedPreferences store (saveFile) and deletes them, so it must not be the save dir itself.
    else if (!strcmp(n, "getAbsolueFilePath")) { char p[1024]; snprintf(p, sizeof p, "%s/files", g_save_dir); r.l = new_string(p); }
    else if (!strcmp(n, "OnSoundPlay")) audio_play(a[0].i, a[1].i, a[2].z);
    else if (!strcmp(n, "OnStopSound")) audio_stop();
    else if (!strcmp(n, "OnAsyncTimerSet")) {
        timer.active = 1; timer.due = now_ms() + a[0].i; timer.index = a[1].i;
        timer.has_stamp = m->sig[3] == 'I'; timer.stamp = timer.has_stamp ? a[2].i : 0;
    }
    else if (!strcmp(n, "SetSpeed")) { jni_frame_ms = a[0].i > 0 ? 1000 / a[0].i : 0; LOGF("jni: SetSpeed %d", a[0].i); }
    // Saves store this id and LoadBegin rejects a save when it is empty or differs ("damaged file"),
    // so it must be fixed and non-empty; the same value on every device keeps saves portable.
    else if (!strcmp(n, "getDeviceID")) r.l = new_bytes("000000000000000", 15);
    else if (!strcmp(n, "getLocaleID")) r.i = g_locale_id;
    else if (!strcmp(n, "getLanguage")) r.l = new_bytes(g_locale, strlen(g_locale));   // Locale.toString()
    else if (!strcmp(n, "isNetAvailable") || !strcmp(n, "netConnect")) r.i = -1;   // -1 = no network (Android: network type when connected)
    else if (!strcmp(n, "getGLOptionLinear")) r.i = gl_linear;
    else if (!strcmp(n, "saveGLOptionLinear")) gl_linear = a[0].i;
    else if (!strcmp(n, "getTotalMemory") || !strcmp(n, "getMaxMemory")) r.j = 512LL << 20;
    else if (!strcmp(n, "getFreeMemory")) r.j = 256LL << 20;
    else if (!strcmp(n, "getUsedMemory")) r.j = 64LL << 20;
    else if (!strcmp(n, "getPackageManager")) r.l = pkg_manager;
    else if (!strcmp(n, "getPackageName")) r.l = new_string("com.gamevil.zenonia4.global");
    else if (!strcmp(n, "getPackageInfo")) r.l = pkg_info;
    else if (!strcmp(n, "hashCode") && self == signature) { r.i = cert_hash(); LOGF("jni: signature hash %08x", r.i); }
    else {
        static char seen[4096];
        if (!strstr(seen, n) && strlen(seen) + strlen(n) + 2 < sizeof seen) { strcat(seen, n); strcat(seen, ","); LOGF("jni: %s.%s%s -> default", m->cls, n, m->sig); }
        if (*ret == 'L' && !strncmp(ret, "Ljava/lang/String;", 18)) r.l = new_string("");
        else if (!strcmp(ret, "[B")) r.l = new_bytes("", 0);
    }
    return r;
}

static void read_args(const char *sig, va_list ap, jvalue *a) {
    int i = 0;
    for (const char *p = sig + 1; *p && *p != ')'; p++, i++) {
        switch (*p) {
        case 'J': a[i].j = va_arg(ap, int64_t); break;
        case 'F': a[i].f = (float)va_arg(ap, double); break;
        case 'D': a[i].d = va_arg(ap, double); break;
        case 'L': a[i].l = va_arg(ap, void *); while (*p != ';') p++; break;
        case '[': a[i].l = va_arg(ap, void *); while (*p == '[') p++; if (*p == 'L') while (*p != ';') p++; break;
        default: a[i].i = va_arg(ap, int); break;
        }
    }
}

// ---------- JNIEnv functions ----------
typedef void *E;
static jmeth *meth(void *cls, const char *name, const char *sig) {
    jmeth *m = calloc(1, sizeof(jmeth));
    snprintf(m->cls, sizeof m->cls, "%s", ocls(cls) ? ocls(cls) : "?");
    snprintf(m->name, sizeof m->name, "%s", name);
    snprintf(m->sig, sizeof m->sig, "%s", sig);
    return m;
}
static int GetVersion(E e) { (void)e; return 0x10006; }
static void *FindClass(E e, const char *n) { (void)e; return jni_class(n); }
static void *GetSuperclass(E e, void *c) { (void)e; (void)c; return jni_class("java/lang/Object"); }
static int ExceptionCheck(E e) { (void)e; return 0; }
static void *ExceptionOccurred(E e) { (void)e; return NULL; }
static void Nop1(E e) { (void)e; }
static void *NewGlobalRef(E e, jobj *o) { (void)e; if (o) o->keep = true; return o; }
static void DeleteGlobalRef(E e, jobj *o) { (void)e; (void)o; }
static void DeleteLocalRef(E e, jobj *o) { (void)e; (void)o; }   // freed at the end of the native call
static int IsSameObject(E e, void *a, void *b) { (void)e; return a == b; }
static void *NewLocalRef(E e, void *o) { (void)e; return o; }
static int EnsureLocalCapacity(E e, int n) { (void)e; (void)n; return 0; }
static int PushLocalFrame(E e, int n) { (void)e; (void)n; return 0; }
static void *PopLocalFrame(E e, void *r) { (void)e; return r; }
static void *GetObjectClass(E e, jobj *o) { (void)e; return jni_class(o && o->cls ? o->cls : "java/lang/Object"); }
static int IsInstanceOf(E e, jobj *o, jobj *c) { (void)e; return o && c && o->cls && !strcmp(o->cls, c->cls); }
static void *GetMethodID(E e, void *c, const char *n, const char *s) { (void)e; return meth(c, n, s); }
static int ThrowNew(E e, void *c, const char *msg) { (void)e; (void)c; LOGF("jni: ThrowNew %s", msg); return 0; }

#define CALLS(Name, T, field) \
    static T Call##Name##MethodV(E e, jobj *o, jmeth *m, va_list ap) { (void)e; jvalue a[16]; read_args(m->sig, ap, a); return (T)call_java(m, o, a).field; } \
    static T Call##Name##Method(E e, jobj *o, jmeth *m, ...) { va_list ap; va_start(ap, m); T r = Call##Name##MethodV(e, o, m, ap); va_end(ap); return r; } \
    static T Call##Name##MethodA(E e, jobj *o, jmeth *m, jvalue *a) { (void)e; return (T)call_java(m, o, a).field; }
CALLS(Object, void *, l) CALLS(Boolean, uint8_t, z) CALLS(Byte, int8_t, b) CALLS(Char, uint16_t, c)
CALLS(Short, int16_t, s) CALLS(Int, int32_t, i) CALLS(Long, int64_t, j) CALLS(Float, float, f) CALLS(Double, double, d)
static void CallVoidMethodV(E e, jobj *o, jmeth *m, va_list ap) { (void)e; jvalue a[16]; read_args(m->sig, ap, a); call_java(m, o, a); }
static void CallVoidMethod(E e, jobj *o, jmeth *m, ...) { va_list ap; va_start(ap, m); CallVoidMethodV(e, o, m, ap); va_end(ap); }
static void CallVoidMethodA(E e, jobj *o, jmeth *m, jvalue *a) { (void)e; call_java(m, o, a); }

static void *GetFieldID(E e, jobj *c, const char *n, const char *s) {
    (void)e; jfield *f = calloc(1, sizeof(jfield));
    snprintf(f->cls, sizeof f->cls, "%s", ocls(c) ? ocls(c) : "?");
    snprintf(f->name, sizeof f->name, "%s", n); snprintf(f->sig, sizeof f->sig, "%s", s);
    return f;
}
static void *GetObjectField(E e, jobj *o, jfield *f) {
    (void)e; (void)o;
    if (!strcmp(f->name, "signatures")) { jobj *arr = new_obj(K_OBJS, "[Landroid/content/pm/Signature;", 1, 8); ((jobj **)arr->data)[0] = signature; return arr; }
    if (!strcmp(f->name, "myActivity")) return activity;
    LOGF("jni: field %s.%s", f->cls, f->name);
    return NULL;
}
static int GetIntField(E e, jobj *o, jfield *f) { (void)e; (void)o; LOGF("jni: int field %s.%s", f->cls, f->name); return 0; }
static void SetIntField(E e, jobj *o, jfield *f, int v) { (void)e; (void)o; (void)f; (void)v; }

static void *NewStringUTF(E e, const char *s) { (void)e; return s ? new_string(s) : NULL; }
static void *NewString(E e, const uint16_t *s, int n) { (void)e; return new_string16(s, n); }
static int GetStringLength(E e, jobj *s) { (void)e; return s ? s->len : 0; }
static const uint16_t *GetStringChars(E e, jobj *s, uint8_t *c) { (void)e; if (c) *c = 0; return s->data; }
static void ReleaseStringChars(E e, jobj *s, const uint16_t *p) { (void)e; (void)s; (void)p; }
static int GetStringUTFLength(E e, jobj *s) { (void)e; return strlen(utf8(s)); }
static const char *GetStringUTFChars(E e, jobj *s, uint8_t *c) { (void)e; if (c) *c = 0; return utf8(s); }
static void ReleaseStringUTFChars(E e, jobj *s, const char *p) { (void)e; (void)s; (void)p; }
static void GetStringRegion(E e, jobj *s, int st, int n, uint16_t *buf) { (void)e; memcpy(buf, (uint16_t *)s->data + st, n * 2); }
static void GetStringUTFRegion(E e, jobj *s, int st, int n, char *buf) {
    (void)e; jobj tmp = *s; tmp.data = (uint16_t *)s->data + st; tmp.len = n; tmp.utf = NULL;
    const char *u = utf8(&tmp); strcpy(buf, u); free(tmp.utf);
}

static int GetArrayLength(E e, jobj *a) { (void)e; return a ? a->len : 0; }
static void *NewObjectArray(E e, int n, jobj *c, void *init) {
    (void)e; jobj *a = new_obj(K_OBJS, c ? c->cls : "[L", n, 8);
    for (int i = 0; i < n; i++) ((void **)a->data)[i] = init;
    return a;
}
static void *GetObjectArrayElement(E e, jobj *a, int i) { (void)e; return ((void **)a->data)[i]; }
static void SetObjectArrayElement(E e, jobj *a, int i, void *v) { (void)e; ((void **)a->data)[i] = v; }
static void *NewByteArray(E e, int n) { (void)e; return new_obj(K_BYTES, "[B", n, 1); }
static void *NewShortArray(E e, int n) { (void)e; return new_obj(K_SHORTS, "[S", n, 2); }
static void *NewIntArray(E e, int n) { (void)e; return new_obj(K_INTS, "[I", n, 4); }
static void *NewFloatArray(E e, int n) { (void)e; return new_obj(K_FLOATS, "[F", n, 4); }
static void *GetArrayElements(E e, jobj *a, uint8_t *c) { (void)e; if (c) *c = 0; return a ? a->data : NULL; }
static void ReleaseArrayElements(E e, jobj *a, void *p, int mode) { (void)e; (void)a; (void)p; (void)mode; }
static int esize(jobj *a) { return a->kind == K_BYTES ? 1 : a->kind == K_SHORTS ? 2 : 4; }
static void GetArrayRegion(E e, jobj *a, int st, int n, void *buf) { (void)e; memcpy(buf, (uint8_t *)a->data + st * esize(a), n * esize(a)); }
static void SetArrayRegion(E e, jobj *a, int st, int n, const void *buf) { (void)e; memcpy((uint8_t *)a->data + st * esize(a), buf, n * esize(a)); }
static void *GetPrimitiveArrayCritical(E e, jobj *a, uint8_t *c) { return GetArrayElements(e, a, c); }
static int RegisterNatives(E e, void *c, const void *m, int n) { (void)e; (void)c; (void)m; LOGF("jni: RegisterNatives %d", n); return 0; }
static int MonitorEnter(E e, void *o) { (void)e; (void)o; return 0; }
static int GetJavaVM(E e, void **vm) { (void)e; *vm = jni_vm(); return 0; }

static void *env_table[233], *env_ptr = env_table;
static void *vm_table[8], *vm_ptr = vm_table;
void *jni_env(void) { return &env_ptr; }
void *jni_vm(void) { return &vm_ptr; }
static int vm_GetEnv(void *vm, void **env, int v) { (void)vm; (void)v; *env = jni_env(); return 0; }
static int vm_Attach(void *vm, void **env, void *a) { (void)vm; (void)a; *env = jni_env(); return 0; }
static int vm_Detach(void *vm) { (void)vm; return 0; }

#define STUB(n) static void stub##n(void) { LOGF("jni: unimplemented JNIEnv slot %d", n); abort(); }
#define S10(n) STUB(n##0) STUB(n##1) STUB(n##2) STUB(n##3) STUB(n##4) STUB(n##5) STUB(n##6) STUB(n##7) STUB(n##8) STUB(n##9)
S10() S10(1) S10(2) S10(3) S10(4) S10(5) S10(6) S10(7) S10(8) S10(9) S10(10) S10(11) S10(12) S10(13) S10(14) S10(15)
S10(16) S10(17) S10(18) S10(19) S10(20) S10(21) S10(22) STUB(230) STUB(231) STUB(232)
#define R10(n) stub##n##0, stub##n##1, stub##n##2, stub##n##3, stub##n##4, stub##n##5, stub##n##6, stub##n##7, stub##n##8, stub##n##9
static void *const stubs[233] = { R10(), R10(1), R10(2), R10(3), R10(4), R10(5), R10(6), R10(7), R10(8), R10(9), R10(10), R10(11),
    R10(12), R10(13), R10(14), R10(15), R10(16), R10(17), R10(18), R10(19), R10(20), R10(21), R10(22), stub230, stub231, stub232 };

void jni_init(void) {
    memcpy(env_table, stubs, sizeof stubs);
    void **t = env_table;
    t[4] = GetVersion; t[6] = FindClass; t[10] = GetSuperclass;
    t[14] = ThrowNew; t[15] = ExceptionOccurred; t[16] = Nop1; t[17] = Nop1;
    t[19] = PushLocalFrame; t[20] = PopLocalFrame;
    t[21] = NewGlobalRef; t[22] = DeleteGlobalRef; t[23] = DeleteLocalRef; t[24] = IsSameObject;
    t[25] = NewLocalRef; t[26] = EnsureLocalCapacity; t[31] = GetObjectClass; t[32] = IsInstanceOf;
    t[33] = GetMethodID; t[113] = GetMethodID;
    void *calls[10][3] = {
        { CallObjectMethod, CallObjectMethodV, CallObjectMethodA }, { CallBooleanMethod, CallBooleanMethodV, CallBooleanMethodA },
        { CallByteMethod, CallByteMethodV, CallByteMethodA }, { CallCharMethod, CallCharMethodV, CallCharMethodA },
        { CallShortMethod, CallShortMethodV, CallShortMethodA }, { CallIntMethod, CallIntMethodV, CallIntMethodA },
        { CallLongMethod, CallLongMethodV, CallLongMethodA }, { CallFloatMethod, CallFloatMethodV, CallFloatMethodA },
        { CallDoubleMethod, CallDoubleMethodV, CallDoubleMethodA }, { CallVoidMethod, CallVoidMethodV, CallVoidMethodA } };
    for (int k = 0; k < 10; k++) for (int j = 0; j < 3; j++) {
        t[34 + k * 3 + j] = calls[k][j];    // Call<T>Method
        t[114 + k * 3 + j] = calls[k][j];   // CallStatic<T>Method: the class takes the object's place
    }
    t[94] = GetFieldID; t[144] = GetFieldID;
    t[95] = GetObjectField; t[145] = GetObjectField;
    t[100] = GetIntField; t[150] = GetIntField; t[109] = SetIntField; t[159] = SetIntField;
    t[163] = NewString; t[164] = GetStringLength; t[165] = GetStringChars; t[166] = ReleaseStringChars;
    t[167] = NewStringUTF; t[168] = GetStringUTFLength; t[169] = GetStringUTFChars; t[170] = ReleaseStringUTFChars;
    t[171] = GetArrayLength; t[172] = NewObjectArray; t[173] = GetObjectArrayElement; t[174] = SetObjectArrayElement;
    t[176] = NewByteArray; t[178] = NewShortArray; t[179] = NewIntArray; t[181] = NewFloatArray;
    for (int i = 183; i <= 190; i++) t[i] = GetArrayElements;
    for (int i = 191; i <= 198; i++) t[i] = ReleaseArrayElements;
    for (int i = 199; i <= 206; i++) t[i] = GetArrayRegion;
    for (int i = 207; i <= 214; i++) t[i] = SetArrayRegion;
    t[215] = RegisterNatives; t[217] = MonitorEnter; t[218] = MonitorEnter; t[219] = GetJavaVM;
    t[220] = GetStringRegion; t[221] = GetStringUTFRegion;
    t[222] = GetPrimitiveArrayCritical; t[223] = ReleaseArrayElements;
    t[224] = GetStringChars; t[225] = ReleaseStringChars;
    t[226] = NewGlobalRef; t[227] = DeleteGlobalRef; t[228] = ExceptionCheck;
    vm_table[3] = vm_Detach; vm_table[4] = vm_Attach; vm_table[5] = vm_Detach; vm_table[6] = vm_GetEnv; vm_table[7] = vm_Attach;

    activity = new_obj(K_OBJ, "com/gamevil/nexus2/NexusGLActivity", 0, 0);
    pkg_manager = new_obj(K_OBJ, "android/content/pm/PackageManager", 0, 0);
    pkg_info = new_obj(K_OBJ, "android/content/pm/PackageInfo", 0, 0);
    signature = new_obj(K_OBJ, "android/content/pm/Signature", 0, 0);
}
