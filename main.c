#define _GNU_SOURCE
// Zenonia 4 loader: runs the game's native code from the player's APK with SDL2.
// usage: zenonia4 <apk> <save dir> <font.ttf>
#include "z4.h"
#include <SDL2/SDL.h>
#include <dlfcn.h>
#include <signal.h>
#include <ucontext.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <zlib.h>

const char *g_save_dir;
const char *g_locale = "en_US";
int g_locale_id = 2;
static volatile sig_atomic_t quit;

// language.txt next to the binary: "en", "de" or "fr"; the launcher writes it.
static const struct { const char *code, *locale, *name; int id; } langs[] = {
    { "de", "de_DE", "Deutsch", 7 }, { "en", "en_US", "English", 2 }, { "fr", "fr_FR", "Français", 6 } };
static int lang = 1;
static void set_language(int i) { lang = i; g_locale = langs[i].locale; g_locale_id = langs[i].id; }
static void read_language(void) {
    char l[8] = "";
    FILE *f = fopen("language.txt", "r");
    if (f) { if (!fgets(l, sizeof l, f)) l[0] = 0; fclose(f); }
    for (int i = 0; i < 3; i++) if (!strncmp(l, langs[i].code, 2)) set_language(i);
}
int jni_timer_due(int *index, int *stamp, int *has_stamp);
extern int jni_frame_ms;

uint32_t now_ms(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

typedef void (*fn_v)(void *, void *);
typedef void (*fn_z)(void *, void *, uint8_t);
typedef void (*fn_i)(void *, void *, int);
typedef void (*fn_ii)(void *, void *, int, int);
typedef void (*fn_ev)(void *, void *, int, int64_t, int64_t, int64_t);
static void *env, *natives;
static so_module *game;

static void *need(const char *name) {
    char full[160]; snprintf(full, sizeof full, "Java_com_gamevil_nexus2_Natives_%s", name);
    void *f = so_sym(game, full);
    if (!f) { LOGF("missing %s", full); exit(1); }
    return f;
}
static fn_ev handle_event;
static void send_event(int type, int64_t a, int64_t b, int64_t c) {
    jni_frame_begin(); handle_event(env, natives, type, a, b, c); jni_frame_end();
}

// Gamevil key codes (Android key codes as mapped by the game's Java view).
enum { K_UP = -1, K_DOWN = -2, K_LEFT = -3, K_RIGHT = -4, K_OK = -5, K_BACK = -16, K_SCREEN = 1000 };

// Pad buttons: SDL game controller buttons 0..14, then the triggers.
enum { B_L2 = 15, B_R2, B_COUNT };
static const char *btn_id[B_COUNT] = { "a", "b", "x", "y", "select", "guide", "start", "l3", "r3", "l1", "r1",
    "up", "down", "left", "right", "l2", "r2" };

// Actions: a game key, a tap on the game's touch HUD, or the controls screen. Names: German, English, French.
static const struct { const char *id; int key, tx, ty; const char *name[3]; } actions[] = {
    { "none", 0, -1, -1, { "", "", "" } },
    { "up", K_UP, -1, -1, { "Hoch", "Up", "Haut" } }, { "down", K_DOWN, -1, -1, { "Runter", "Down", "Bas" } },
    { "left", K_LEFT, -1, -1, { "Links", "Left", "Gauche" } }, { "right", K_RIGHT, -1, -1, { "Rechts", "Right", "Droite" } },
    { "attack", K_OK, -1, -1, { "Angriff, bestätigen", "Attack, confirm", "Attaque, valider" } },
    { "back", K_BACK, -1, -1, { "Zurück, Spielmenü", "Back, game menu", "Retour, menu du jeu" } },
    { "menu", K_BACK, -1, -1, { "Spielmenü", "Game menu", "Menu du jeu" } },
    { "slot1", '1', -1, -1, { "Slot 1, Reiter zurück", "Slot 1, previous tab", "Raccourci 1, onglet préc." } },
    { "slot3", '3', -1, -1, { "Slot 2, Reiter vor", "Slot 2, next tab", "Raccourci 2, onglet suiv." } },
    { "slot7", '7', -1, -1, { "Schnellslot 3", "Quick slot 3", "Raccourci 3" } },
    { "slot9", '9', -1, -1, { "Schnellslot 4", "Quick slot 4", "Raccourci 4" } },
    { "swap", '#', -1, -1, { "Slotleiste wechseln", "Switch slot bar", "Changer de barre" } },
    { "shop", '*', -1, -1, { "Laden", "Shop", "Boutique" } },
    { "save", 0, 100, 25, { "Spiel speichern", "Save game", "Sauvegarder" } },
    { "controls", K_SCREEN, -1, -1, { "Dieses Bild", "This screen", "Cet écran" } },
};
#define N_ACTIONS (int)(sizeof actions / sizeof actions[0])
static int map[B_COUNT];   // index into actions

static int find_action(const char *id) {
    for (int i = 0; i < N_ACTIONS; i++) if (!strcmp(actions[i].id, id)) return i;
    return -1;
}
static void set_map(const char *b, const char *a) {
    for (int i = 0; i < B_COUNT; i++)
        if (!strcmp(btn_id[i], b)) {
            int k = find_action(a);
            if (k < 0) LOGF("controls.txt: unknown action '%s'", a); else map[i] = k;
            return;
        }
    LOGF("controls.txt: unknown button '%s'", b);
}
// controls.txt next to the binary: "<button> = <action>" per line, read at every start.
static void read_controls(void) {
    static const char *def[][2] = { { "up", "up" }, { "down", "down" }, { "left", "left" }, { "right", "right" },
        { "a", "attack" }, { "b", "back" }, { "x", "slot7" }, { "y", "slot9" }, { "l1", "slot1" }, { "r1", "slot3" },
        { "l2", "controls" }, { "r2", "swap" }, { "start", "menu" }, { "select", "save" }, { "l3", "shop" } };
    for (size_t i = 0; i < sizeof def / sizeof def[0]; i++) set_map(def[i][0], def[i][1]);
    FILE *f = fopen("controls.txt", "r");
    if (!f) return;
    char line[128], b[32], a[32];
    while (fgets(line, sizeof line, f))
        if (line[0] != '#' && sscanf(line, " %31[a-z0-9] = %31[a-z0-9]", b, a) == 2) set_map(b, a);
    fclose(f);
}
static int screen_on;
static unsigned swallow;   // buttons whose release must not reach the game
static void pad_button(int b, int down) {
    if (b < 0 || b >= B_COUNT) return;
    if (!down && swallow >> b & 1) { swallow &= ~(1u << b); return; }
    if (screen_on || actions[map[b]].key == K_SCREEN) {   // any button closes the controls screen
        if (down) { screen_on = !screen_on; swallow |= 1u << b; }
        return;
    }
    int k = map[b];
    if (actions[k].key) send_event(down ? 2 : 3, actions[k].key, 0, 0);
    else if (actions[k].tx >= 0) send_event(down ? 23 : 24, actions[k].tx, actions[k].ty, 0);
}
// Controls screen: drawn by the loader over the frozen game image, at 640x480 and shown 4:3 on the whole screen
// (not inside the 5:3 game picture, which a 640x480 display shrinks to 80 %).
#define SCR_W 640
#define SCR_H 480
static uint32_t screen_px[SCR_W * SCR_H];
static SDL_Rect sdst;   // where the controls screen goes on the display
static void text(const char *utf8, float x, float y, float size, uint32_t argb, int align) {
    uint16_t u[96]; int n = 0;
    for (const unsigned char *p = (const unsigned char *)utf8; *p && n < 96; p++)
        if (*p < 0x80) u[n++] = *p;
        else if ((*p & 0xe0) == 0xc0 && p[1]) { u[n++] = (*p & 0x1f) << 6 | (p[1] & 0x3f); p++; }
        else if ((*p & 0xf0) == 0xe0 && p[1] && p[2]) { u[n++] = (*p & 0x0f) << 12 | (p[1] & 0x3f) << 6 | (p[2] & 0x3f); p += 2; }
    font_set_size(size);
    font_draw(screen_px, SCR_W, SCR_H, u, n, x, y, argb, align, 1);
}
// Controls screen, same look as MiniDayZ: a line drawing of the R36S (controls_pic.h) with each button's action written
// at the end of its line: keys gold, actions white, separators grey on a slightly see-through near-black. All bold with a dark rim, 15 px.
#include "controls_pic.h"
#define KEY_COLOR 0xffe8c030
#define ACT_COLOR 0xffffffff
#define SEP_COLOR 0xff82807a
#define LINE_TINT 0xffffff
#define BG_COLOR 0xb40c0e0c   // see-through over the game (launcher: opaque)
static float width(const char *utf8, float size) {
    uint16_t u[96]; int n = 0;
    for (const unsigned char *p = (const unsigned char *)utf8; *p && n < 96; p++)
        if (*p < 0x80) u[n++] = *p;
        else if ((*p & 0xe0) == 0xc0 && p[1]) { u[n++] = (*p & 0x1f) << 6 | (p[1] & 0x3f); p++; }
        else if ((*p & 0xf0) == 0xe0 && p[1] && p[2]) { u[n++] = (*p & 0x0f) << 12 | (p[1] & 0x3f) << 6 | (p[2] & 0x3f); p += 2; }
    font_set_size(size);
    return font_measure(u, n) + 0.6f;
}
// bold text vertically centred on y; right = 1 aligns the end at x. Returns the width.
static int real_bold;   // a bold face is loaded: no doubled drawing
static float label(const char *s, float x, float y, float size, uint32_t argb, int right) {
    static const signed char rim[9][2] = { { -1, -1 }, { 0, -1 }, { 1, -1 }, { -1, 0 }, { 1, 0 }, { -1, 1 }, { 0, 1 }, { 1, 1 }, { 2, 2 } };
    float asc, desc, w = width(s, size);
    font_ascent_descent(&asc, &desc);
    if (right) x -= w;
    y += (asc - desc) / 2;
    for (int i = 0; i < 9; i++) for (int b = 0; b < 2 - real_bold; b++) text(s, x + rim[i][0] + b * 0.6f, y + rim[i][1], size, 0xff000000, 0);
    text(s, x, y, size, argb, 0);
    if (!real_bold) text(s, x + 0.6f, y, size, argb, 0);
    return w;
}
static const char *act_of(const char *id) {
    for (int b = 0; b < B_COUNT; b++) if (!strcmp(btn_id[b], id)) return map[b] ? actions[map[b]].name[lang] : "";
    return "";
}
static void draw_screen(int in_game) {
    static const char *walk[] = { "Laufen", "Walk", "Marcher" }, *quit_s[] = { "Beenden", "Quit", "Quitter" },
        *go[] = { "weiter", "continue", "continuer" };
    // label points in the 640x480 area (the line ends): side, x, y, button, button id in controls.txt
    static const struct { char side; short x, y; const char *key, *id; } L[] = {
        { 'l', 198, 15, "L2", "l2" }, { 'l', 198, 80, "L1", "l1" }, { 'l', 198, 244, "Y", "y" }, { 'l', 198, 273, "D-Pad", "up" },
        { 'l', 198, 308, "Menu", "guide" }, { 'l', 198, 356, "L-Stick", "" }, { 'l', 198, 404, "Select", "select" },
        { 'r', 442, 15, "R2", "r2" }, { 'r', 442, 80, "R1", "r1" }, { 'r', 442, 218, "X", "x" }, { 'r', 442, 248, "A", "a" },
        { 'r', 442, 300, "B", "b" }, { 'r', 442, 326, "R-Stick", "" }, { 'r', 442, 372, "R3", "r3" }, { 'r', 442, 404, "Start", "start" } };
    const int OX = (SCR_W - 640) / 2, sz = 15;
    float old = font_size();
    real_bold = font_bold(1);
    for (int i = 0; i < SCR_W * SCR_H; i++) screen_px[i] = BG_COLOR;
    static uint8_t pic[PIC_W * PIC_H * 4];
    uLongf n = sizeof pic;
    if (uncompress(pic, &n, pic_z, sizeof pic_z) == Z_OK)
        for (int y = 0; y < PIC_H; y++)
            for (int x = 0; x < PIC_W; x++) {
                const uint8_t *c = pic + (y * PIC_W + x) * 4;
                uint32_t *d = &screen_px[(14 + y) * SCR_W + OX + 200 + x], a = c[3], o = 0xff000000;
                for (int k = 0; k < 3; k++) {
                    uint32_t t = c[k] * (LINE_TINT >> (16 - 8 * k) & 0xff) / 255;   // white lines tinted silver
                    o |= ((t * a + (*d >> (16 - 8 * k) & 0xff) * (255 - a)) / 255) << (16 - 8 * k);
                }
                *d = o;
            }
    for (size_t i = 0; i < sizeof L / sizeof L[0]; i++) {
        char buf[96];
        const char *act = !strcmp(L[i].key, "D-Pad") ? walk[lang] : *L[i].id ? act_of(L[i].id) : "";
        if (!strcmp(L[i].key, "L-Stick")) {   // walking, plus L3 if it has an action
            const char *l3 = act_of("l3");
            snprintf(buf, sizeof buf, *l3 ? "%s | L3: %s" : "%s", walk[lang], l3);
            act = buf;
        }
        float kw = width(L[i].key, sz), x = OX + L[i].x;
        float room = (L[i].side == 'l' ? x - 4 : OX + 636 - x) - kw - 7;
        char one[96], two[96] = "";   // too long for the room: the rest goes on a second line, cut at the last space that fits
        snprintf(one, sizeof one, "%s", act);
        if (width(act, sz) > room) {
            int cut = -1;
            for (int k = 1; act[k] && k < 95; k++)
                if (act[k] == ' ') { memcpy(one, act, k); one[k] = 0; if (one[k - 1] == ',') one[k - 1] = 0; if (width(one, sz) <= room) cut = k; }
            snprintf(one, sizeof one, "%s", act);
            if (cut > 0) { one[cut] = 0; if (one[cut - 1] == ',') one[cut - 1] = 0; snprintf(two, sizeof two, "%s", act + cut + 1); }
        }
        float ax = L[i].side == 'l' ? x - kw - 7 : x + kw + 7;
        label(one, ax, L[i].y, sz, ACT_COLOR, L[i].side == 'l');
        if (*two) label(two, ax, L[i].y + 19, sz, ACT_COLOR, L[i].side == 'l');
        label(L[i].key, x, L[i].y, sz, KEY_COLOR, L[i].side == 'l');
    }
    // footer: "Select + Start  Beenden", in the launcher also "|  A  weiter"
    const char *part[] = { "Select + Start", quit_s[lang], "|", "A", go[lang] };
    uint32_t col[] = { KEY_COLOR, ACT_COLOR, SEP_COLOR, KEY_COLOR, ACT_COLOR };
    int np = in_game ? 2 : 5;
    float w = 0, gap = width("  ", sz);
    for (int i = 0; i < np; i++) w += width(part[i], sz) + (i ? gap : 0);
    float x = SCR_W / 2 - w / 2;
    for (int i = 0; i < np; i++) x += label(part[i], x, 458, sz, col[i], 0) + gap;
    font_bold(0);
    font_set_size(old);
}
static int kb_key(SDL_Keycode k) {
    switch (k) {
    case SDLK_UP: return K_UP; case SDLK_DOWN: return K_DOWN;
    case SDLK_LEFT: return K_LEFT; case SDLK_RIGHT: return K_RIGHT;
    case SDLK_RETURN: case SDLK_z: return K_OK; case SDLK_ESCAPE: case SDLK_x: return K_BACK;
    default: return (k >= '0' && k <= '9') || k == '#' || k == '*' ? (int)k : 0;
    }
}

static SDL_Rect dst;
static void to_game(int x, int y, int64_t *gx, int64_t *gy) {
    *gx = dst.w ? (int64_t)(x - dst.x) * GAME_W / dst.w : 0;
    *gy = dst.h ? (int64_t)(y - dst.y) * GAME_H / dst.h : 0;
}

// The game draws touch buttons; with a real pad they only cover the picture. Hide the types in HIDE_TOUCH in
// CZnTouchKeypad::DrawTouchKeypadPattern, in memory only and only if every original word matches (encoding: tools/padpatch.s).
#define HIDE_TOUCH 0x383f   // 0..4 D-pad, 5 attack ring, 11..13 pause/save/shop
static void hide_touch_buttons(void) {
    static const struct { uint32_t off, old, new; } p[] = {
        { 0x80, 0x51000780, 0x52800000 }, { 0x84, 0x71000c1f, 0x1adc2400 }, { 0x88, 0x54000d69, 0x37000d60 },
        { 0x284, 0x34fffd9c, 0x14000021 }, { 0x300, 0x54000080, 0x52800020 }, { 0x304, 0x52800020, 0x39000360 },
        { 0x308, 0x39000360, 0x52800000 }, { 0x30c, 0x17ffffde, 0x1adc2400 }, { 0x310, 0x52800020, 0x3707f920 },
        { 0x314, 0x39000360, 0x17ffffdd } };
    uint32_t mask = HIDE_TOUCH;
#ifdef Z4_TEST
    if (getenv("Z4_PADMASK")) mask = strtoul(getenv("Z4_PADMASK"), NULL, 0);
#endif
    uint8_t *f = so_sym(game, "_ZN14CZnTouchKeypad22DrawTouchKeypadPatternEv");
    if (!f) { LOGF("touch buttons: function not found, left visible"); return; }
    for (size_t i = 0; i < sizeof p / sizeof p[0]; i++)
        if (*(uint32_t *)(f + p[i].off) != p[i].old) { LOGF("touch buttons: unknown game version, left visible"); return; }
    uintptr_t a = (uintptr_t)f & ~(uintptr_t)4095, e = ((uintptr_t)f + 0x318 + 4095) & ~(uintptr_t)4095;
    if (mprotect((void *)a, e - a, PROT_READ | PROT_WRITE | PROT_EXEC)) { LOGF("touch buttons: mprotect failed"); return; }
    for (size_t i = 0; i < sizeof p / sizeof p[0]; i++) *(uint32_t *)(f + p[i].off) = p[i].new;
    *(uint32_t *)(f + 0x80) |= (mask & 0xffff) << 5;    // movz w0, #mask
    *(uint32_t *)(f + 0x308) |= (mask & 0xffff) << 5;
    mprotect((void *)a, e - a, PROT_READ | PROT_EXEC);
    __builtin___clear_cache((char *)f, (char *)f + 0x318);
    LOGF("touch buttons hidden: mask 0x%x", mask);
}

// Class selection (CZnCharaterSelectMenu, state 1) only opens its confirm popup on a touch of the select button;
// its key handler ignores the confirm key. Swap the handler's GOT slot for one that opens the popup on K_OK.
static uintptr_t game_base;
static int (*class_keyproc)(void *);
static void (*class_popup)(void *);
static void **input_key;
static int class_keyproc_pad(void *menu) {
    char *in = *input_key;
    // mode 1 = pressed; 16 = confirm (K_OK) after the game's GsKey2GxKey mapping
    if (in && *(int *)(in + 24) == 1 && *(int *)(in + 16) == 16 && *(int *)((char *)menu + 48) == 1) {
        LOGF("class select: confirm popup");
        class_popup(menu);
        return 0;
    }
    return class_keyproc(menu);
}
static void hook_class_select(void) {
    void **slot = (void **)(game_base + 0x311b80);   // GOT entry for KeyProc in libgameDSO.so 1.2.6
    class_keyproc = (int (*)(void *))so_sym(game, "_ZN21CZnCharaterSelectMenu7KeyProcEv");
    class_popup = (void (*)(void *))so_sym(game, "_ZN21CZnCharaterSelectMenu25CreateSelectCharaterPopupEv");
    input_key = so_sym(game, "_ZN12CGsSingletonI11CGsInputKeyE13ms_pSingletonE");
    if (!class_keyproc || !class_popup || !input_key || *slot != (void *)class_keyproc) {
        LOGF("class select: unknown game version, confirm key not hooked"); return;
    }
    *slot = (void *)class_keyproc_pad;
}

static void on_signal(int s) { (void)s; quit = 1; }

// Crash log: fault address, registers and frame-pointer chain; game addresses as offsets into libgameDSO.so.
extern const char *g_last_java;
static void crash_addr(const char *what, uintptr_t a) {
    if (game_base && a >= game_base && a < game_base + 0x400000) LOGF("  %s game+0x%lx", what, (unsigned long)(a - game_base));
    else { Dl_info di; if (dladdr((void *)a, &di) && di.dli_fbase) LOGF("  %s %s+0x%lx", what, di.dli_fname, (unsigned long)(a - (uintptr_t)di.dli_fbase));
           else LOGF("  %s 0x%lx", what, (unsigned long)a); }
}
static void on_crash(int sig, siginfo_t *si, void *ctx) {
    ucontext_t *uc = ctx; mcontext_t *mc = &uc->uc_mcontext;
    LOGF("crash: signal %d at address 0x%lx, last java call %s", sig, (unsigned long)si->si_addr, g_last_java);
    crash_addr("pc", mc->pc); crash_addr("lr", mc->regs[30]);
    uintptr_t *fp = (uintptr_t *)mc->regs[29];
    for (int i = 0; i < 16 && fp && !((uintptr_t)fp & 7); i++) {
        uintptr_t next = fp[0], ret = fp[1];
        if (!ret) break;
        crash_addr("from", ret);
        if (next <= (uintptr_t)fp) break;
        fp = (uintptr_t *)next;
    }
    signal(sig, SIG_DFL); raise(sig);
}

static void dump_frame(int n, const uint16_t *px, int w, int h, int stride, int over) {
    char p[256]; snprintf(p, sizeof p, "%s/frame%04d.ppm", getenv("Z4_DUMP_DIR"), n);
    FILE *f = fopen(p, "wb"); if (!f) return;
    if (over) {   // as a 640x480 display shows it: the game 640x384 in the middle, the controls screen over all of it
        fprintf(f, "P6\n%d %d\n255\n", SCR_W, SCR_H);
        for (int y = 0; y < SCR_H; y++) for (int x = 0; x < SCR_W; x++) {
            int gy = (y - 48) * h / 384; uint16_t c = px && gy >= 0 && gy < h ? px[gy * stride + x * w / SCR_W] : 0;
            uint8_t rgb[3] = { (c >> 11) << 3, (c >> 5 & 63) << 2, (c & 31) << 3 };
            uint32_t o = screen_px[y * SCR_W + x], a = o >> 24;
            for (int j = 0; j < 3; j++) rgb[j] = ((o >> (16 - 8 * j) & 0xff) * a + rgb[j] * (255 - a)) / 255;
            fwrite(rgb, 1, 3, f);
        }
        fclose(f); return;
    }
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int i = 0; i < w * h; i++) { uint16_t c = px ? px[i / w * stride + i % w] : 0; uint8_t rgb[3] = { (c >> 11) << 3, (c >> 5 & 63) << 2, (c & 31) << 3 };
        fwrite(rgb, 1, 3, f); }
    fclose(f);
}

// Launcher: language selection, then the controls screen, then the game.
static void layout(SDL_Renderer *ren);
static void launcher(SDL_Renderer *ren, SDL_Texture *over) {
    static const char *hint[] = { "A: Starten   Hoch/Runter: Sprache", "A: Start   Up/Down: language", "A : Démarrer   Haut/Bas : langue" };
    int step = 0, sel = lang, frames = 0;
    Sint16 sy = 0;
    const char *keys = getenv("Z4_LAUNCH_KEYS");   // test input: one of u/d/a per 30 frames
    while (!quit && step < 2) {
        SDL_Event e; int in = 0;   // 1 up, 2 down, 3 confirm
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_QUIT) quit = 1;
            else if (e.type == SDL_WINDOWEVENT && e.window.event == SDL_WINDOWEVENT_SIZE_CHANGED) layout(ren);
            else if (e.type == SDL_CONTROLLERDEVICEADDED) SDL_GameControllerOpen(e.cdevice.which);
            else if (e.type == SDL_CONTROLLERBUTTONDOWN)
                in = e.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_UP ? 1 : e.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_DOWN ? 2
                   : e.cbutton.button == SDL_CONTROLLER_BUTTON_A || e.cbutton.button == SDL_CONTROLLER_BUTTON_START || step ? 3 : 0;
            else if (e.type == SDL_CONTROLLERAXISMOTION && e.caxis.axis == SDL_CONTROLLER_AXIS_LEFTY) {
                if (abs(e.caxis.value) > 16000 && abs(sy) <= 16000) in = e.caxis.value < 0 ? 1 : 2;
                sy = e.caxis.value;
            } else if (e.type == SDL_KEYDOWN && !e.key.repeat)
                in = e.key.keysym.sym == SDLK_UP ? 1 : e.key.keysym.sym == SDLK_DOWN ? 2 : e.key.keysym.sym == SDLK_RETURN || step ? 3 : 0;
        }
        if (keys && *keys && ++frames % 30 == 0) { in = *keys == 'u' ? 1 : *keys == 'd' ? 2 : 3; keys++; }
        if (step == 0) {
            if (in == 1) sel = (sel + 2) % 3;
            if (in == 2) sel = (sel + 1) % 3;
            if (in == 3) {
                set_language(sel);
                FILE *f = fopen("language.txt", "w");
                if (f) { fprintf(f, "%s\n", langs[sel].code); fclose(f); }
                step = 1;
                draw_screen(0);
            } else {
                float old = font_size();
                font_bold(1);
                for (int i = 0; i < SCR_W * SCR_H; i++) screen_px[i] = BG_COLOR | 0xff000000;
                text("ZENONIA 4", SCR_W / 2, 140, 64, 0xffe8e4d8, 1);
                for (int i = 0; i < 3; i++)
                    text(langs[i].name, SCR_W / 2, 265 + i * 40, 28, i == sel ? ACT_COLOR : 0xff808080, 1);
                text(">", SCR_W / 2 - 110, 265 + sel * 40, 28, KEY_COLOR, 1);
                text(hint[sel], SCR_W / 2, 440, 18, 0xffb0b0b0, 1);
                font_bold(0);
                font_set_size(old);
            }
        } else if (in == 3) step = 2;
        SDL_UpdateTexture(over, NULL, screen_px, SCR_W * 4);
        SDL_RenderClear(ren);
        SDL_RenderCopy(ren, over, NULL, &sdst);
        SDL_RenderPresent(ren);
        if (getenv("Z4_DUMP_DIR") && frames % 30 == 15) dump_frame(10000 + frames, NULL, GAME_W, GAME_H, GAME_W, 1);
        SDL_Delay(16);
    }
}

// Wider displays (720x480) show the 640x480 controls screen in the middle; dim the strips beside it the same way,
// so the game behind is darkened evenly across the whole display.
static void dim_outside(SDL_Renderer *ren) {
    int ww, wh; SDL_GetRendererOutputSize(ren, &ww, &wh);
    SDL_Rect r[4] = { { 0, 0, sdst.x, wh }, { sdst.x + sdst.w, 0, ww - sdst.x - sdst.w, wh },
                      { sdst.x, 0, sdst.w, sdst.y }, { sdst.x, sdst.y + sdst.h, sdst.w, wh - sdst.y - sdst.h } };
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(ren, BG_COLOR >> 16 & 0xff, BG_COLOR >> 8 & 0xff, BG_COLOR & 0xff, BG_COLOR >> 24);
    for (int i = 0; i < 4; i++) if (r[i].w > 0 && r[i].h > 0) SDL_RenderFillRect(ren, &r[i]);
    SDL_SetRenderDrawColor(ren, 0, 0, 0, 255);
}

// Letterbox rectangles for the game picture and the controls/launcher screen, from the current output size.
static void layout(SDL_Renderer *ren) {
    int ww, wh; SDL_GetRendererOutputSize(ren, &ww, &wh);
    if (ww * GAME_H > wh * GAME_W) { dst.h = wh; dst.w = wh * GAME_W / GAME_H; } else { dst.w = ww; dst.h = ww * GAME_H / GAME_W; }
    dst.x = (ww - dst.w) / 2; dst.y = (wh - dst.h) / 2;
    if (ww * SCR_H > wh * SCR_W) { sdst.h = wh; sdst.w = wh * SCR_W / SCR_H; } else { sdst.w = ww; sdst.h = ww * SCR_H / SCR_W; }
    sdst.x = (ww - sdst.w) / 2; sdst.y = (wh - sdst.h) / 2;
}

int main(int argc, char **argv) {
    if (argc < 4) { LOGF("usage: %s <apk> <save dir> <font.ttf>", argv[0]); return 1; }
    g_save_dir = argv[2];
    mkdir(g_save_dir, 0755);
    read_language();
    read_controls();
    signal(SIGTERM, on_signal); signal(SIGINT, on_signal);
    if (apk_open(argv[1])) { LOGF("cannot open %s", argv[1]); return 1; }
    if (font_init(argv[3], 0)) { LOGF("cannot load font %s", argv[3]); return 1; }
    {   // the bold face next to it is only for the controls screen
        char b[1024]; snprintf(b, sizeof b, "%s", argv[3]);
        char *d = strrchr(b, '.'); if (d) snprintf(d, sizeof b - (d - b), "-Bold.ttf");
        if (font_init(b, 1)) LOGF("no bold font %s", b);
    }

    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "1");
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER)) { LOGF("SDL: %s", SDL_GetError()); return 1; }
    SDL_Window *win = SDL_CreateWindow("Zenonia 4", 0, 0, GAME_W, GAME_H, getenv("Z4_WINDOWED") ? 0 : SDL_WINDOW_FULLSCREEN_DESKTOP);
    // two textures used in turn, so the upload never waits for the GPU to finish drawing the previous frame
    SDL_Texture *texs[2] = { NULL, NULL };
    SDL_Renderer *ren = NULL;
    static const Uint32 ren_flags[] = { SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC, SDL_RENDERER_ACCELERATED, SDL_RENDERER_SOFTWARE };
    for (int f = 0; f < 3 && !texs[1]; f++) {   // fall back to the software renderer if the GPU one fails
        if (ren) SDL_DestroyRenderer(ren);
        if (!(ren = SDL_CreateRenderer(win, -1, ren_flags[f]))) continue;
        for (int i = 0; i < 2; i++) texs[i] = SDL_CreateTexture(ren, SDL_PIXELFORMAT_RGB565, SDL_TEXTUREACCESS_STREAMING, GAME_W, GAME_H);
        if (!texs[0] || !texs[1]) { LOGF("renderer %d: %s", f, SDL_GetError()); texs[0] = texs[1] = NULL; }
    }
    if (!texs[1]) { LOGF("no usable renderer: %s", SDL_GetError()); return 1; }
    layout(ren);
    SDL_DisplayMode dm; SDL_RendererInfo ri;
    if (!SDL_GetCurrentDisplayMode(0, &dm) && !SDL_GetRendererInfo(ren, &ri))
        LOGF("video: %dx%d %d Hz, renderer %s%s, picture %dx%d", dm.w, dm.h, dm.refresh_rate, ri.name,
             ri.flags & SDL_RENDERER_PRESENTVSYNC ? " vsync" : "", dst.w, dst.h);
    SDL_ShowCursor(getenv("Z4_WINDOWED") ? 1 : 0);
    for (int i = 0; i < SDL_NumJoysticks(); i++) if (SDL_IsGameController(i)) SDL_GameControllerOpen(i);
    SDL_Texture *over = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, SCR_W, SCR_H);
    SDL_SetTextureBlendMode(over, SDL_BLENDMODE_BLEND);
    if (!getenv("Z4_NO_LAUNCHER")) launcher(ren, over);
    if (quit) { SDL_Quit(); return 0; }

    size_t sosz;
    void *so = apk_read("lib/arm64-v8a/libgameDSO.so", &sosz);
    if (!so) { LOGF("APK has no lib/arm64-v8a/libgameDSO.so"); return 1; }
    jni_init();
    game = so_load(so, sosz);
    if (!game) { LOGF("cannot load libgameDSO.so"); return 1; }
    free(so);
    game_base = (uintptr_t)so_sym(game, "JNI_OnLoad") - 0xc5ba0;   // JNI_OnLoad offset in libgameDSO.so 1.2.6
    struct sigaction sa = { .sa_sigaction = on_crash, .sa_flags = SA_SIGINFO | SA_ONSTACK };
    static char altstack[65536]; stack_t ss = { .ss_sp = altstack, .ss_size = sizeof altstack };
    sigaltstack(&ss, NULL);
    sigaction(SIGSEGV, &sa, NULL); sigaction(SIGBUS, &sa, NULL); sigaction(SIGILL, &sa, NULL); sigaction(SIGABRT, &sa, NULL);
    hide_touch_buttons();
    so_run_init(game);
    hook_class_select();
    audio_init();
    env = jni_env();
    natives = jni_class("com/gamevil/nexus2/Natives");
    handle_event = (fn_ev)need("handleCletEvent");
    fn_v render = (fn_v)need("NativeRender");
    int (*onload)(void *, void *) = (int (*)(void *, void *))so_sym(game, "JNI_OnLoad");

    jni_frame_begin();
    if (onload) onload(jni_vm(), NULL);
    ((fn_v)need("InitializeJNIGlobalRef"))(env, natives);
    ((fn_z)need("NativeIsNexusOne"))(env, natives, 0);
    ((fn_ii)need("NativeInitWithBufferSize"))(env, natives, GAME_W, GAME_H);
    ((fn_ii)need("NativeInitDeviceInfo"))(env, natives, GAME_W, GAME_H);
    ((fn_ii)need("NativeResize"))(env, natives, GAME_W, GAME_H);
    jni_frame_end();
    LOGF("game initialized");

    int frames = 0, dump_every = getenv("Z4_DUMP_DIR") ? atoi(getenv("Z4_DUMP_EVERY") ? getenv("Z4_DUMP_EVERY") : "60") : 0;
    int max_frames = getenv("Z4_FRAMES") ? atoi(getenv("Z4_FRAMES")) : 0;
    int touching = 0;
    Sint16 ax = 0, ay = 0; int stick_key = 0, trig[2] = { 0, 0 }, shown = 0;
    uint32_t next = now_ms();
    // Timing log every 230 frames (~10 s): game time per frame (timer + render + upload) and present-to-present interval.
    extern double gl_ms;
    double freq = SDL_GetPerformanceFrequency(), game_sum = 0, up_sum = 0, up_only = 0, work_sum = 0, work_max = 0, gap_max = 0; int nstat = 0, slow = 0, hist[4] = { 0 };
    Uint64 last_present = 0;
    while (!quit) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            int64_t gx, gy; int k;
            switch (e.type) {
            case SDL_QUIT: quit = 1; break;
            case SDL_WINDOWEVENT:
                if (e.window.event == SDL_WINDOWEVENT_SIZE_CHANGED) layout(ren);
                break;
            case SDL_CONTROLLERDEVICEADDED: SDL_GameControllerOpen(e.cdevice.which); break;
            case SDL_CONTROLLERBUTTONDOWN: case SDL_CONTROLLERBUTTONUP:
                pad_button(e.cbutton.button, e.type == SDL_CONTROLLERBUTTONDOWN);
                break;
            case SDL_CONTROLLERAXISMOTION:
                if (e.caxis.axis == SDL_CONTROLLER_AXIS_LEFTX) ax = e.caxis.value;
                else if (e.caxis.axis == SDL_CONTROLLER_AXIS_LEFTY) ay = e.caxis.value;
                else {
                    int t = e.caxis.axis == SDL_CONTROLLER_AXIS_TRIGGERLEFT ? 0 : e.caxis.axis == SDL_CONTROLLER_AXIS_TRIGGERRIGHT ? 1 : -1;
                    int on = e.caxis.value > 16000;
                    if (t >= 0 && on != trig[t]) { trig[t] = on; pad_button(B_L2 + t, on); }
                    break;
                }
                k = abs(ax) < 16000 && abs(ay) < 16000 ? 0 : abs(ax) > abs(ay) ? (ax < 0 ? K_LEFT : K_RIGHT) : (ay < 0 ? K_UP : K_DOWN);
                if (k != stick_key) { if (stick_key) send_event(3, stick_key, 0, 0); if (k) send_event(2, k, 0, 0); stick_key = k; }
                break;
            case SDL_KEYDOWN: case SDL_KEYUP:
                if (!e.key.repeat && (k = kb_key(e.key.keysym.sym))) send_event(e.type == SDL_KEYDOWN ? 2 : 3, k, 0, 0);
                break;
            case SDL_MOUSEBUTTONDOWN:
                to_game(e.button.x, e.button.y, &gx, &gy); touching = 1; send_event(23, gx, gy, 0); break;
            case SDL_MOUSEMOTION:
                if (touching) { to_game(e.motion.x, e.motion.y, &gx, &gy); send_event(25, gx, gy, 0); }
                break;
            case SDL_MOUSEBUTTONUP:
                to_game(e.button.x, e.button.y, &gx, &gy); touching = 0; send_event(24, gx, gy, 0); break;
            }
        }
#ifdef Z4_TEST
        if (getenv("Z4_CRASH") && frames == atoi(getenv("Z4_CRASH"))) *(volatile int *)8 = 0;   // tests the crash log
        // Z4_SCRIPT="frame:key,frame:tX/Y,..." presses a key (released 6 frames later) or taps game coords.
        static int release_at, release_key, release_btn = -1;
        if (release_at == frames) {
            if (release_btn >= 0) pad_button(release_btn, 0);
            else if (release_key == -100) ;   // test open: nothing to release
            else if (release_key) send_event(3, release_key, 0, 0); else send_event(24, ax, ay, 0);
        }
        for (const char *s = getenv("Z4_SCRIPT"); s && *s; s = strchr(s, ',') ? strchr(s, ',') + 1 : "") {
            int f = atoi(s); const char *c = strchr(s, ':');
            if (f != frames || !c) continue;
            release_btn = -1;
            if (c[1] == 't') { ax = atoi(c + 2); ay = atoi(strchr(c, '/') + 1); send_event(23, ax, ay, 0); release_key = 0; }
            else if (c[1] == 'o') {   // opens the class selection like the game does
                void **ui = so_sym(game, "_ZN12CGsSingletonI9CMvGameUIE13ms_pSingletonE");
                ((void (*)(void *))so_sym(game, "_ZN9CMvGameUI22OpenCharaterSelectMenuEv"))(*ui); release_key = -100;
            }
            else if (c[1] == 'b') { release_btn = atoi(c + 2); pad_button(release_btn, 1); }
            else { release_key = atoi(c + 1); send_event(2, release_key, 0, 0); }
            const char *d = strchr(c, '*'), *end = strchr(c, ',');
            release_at = frames + (d && (!end || d < end) ? atoi(d + 1) : 6);
        }
#endif
        Uint64 t0 = SDL_GetPerformanceCounter();
        int ti, ts, th;
        if (!screen_on && jni_timer_due(&ti, &ts, &th)) {
            jni_frame_begin();
            if (th) ((fn_ii)need("NativeAsyncTimerCallBackTimeStemp"))(env, natives, ti, ts);
            else ((fn_i)need("NativeAsyncTimerCallBack"))(env, natives, ti);
            jni_frame_end();
        }
        if (!screen_on) { jni_frame_begin(); render(env, natives); jni_frame_end(); }
        Uint64 t_game = SDL_GetPerformanceCounter();
        if (screen_on && !shown) { draw_screen(1); SDL_UpdateTexture(over, NULL, screen_px, SCR_W * 4); }
        shown = screen_on;

        int w, h, stride;
        const uint16_t *px = gl_frame(&w, &h, &stride);
        SDL_Texture *tex = texs[frames & 1];
        void *dp; int dpitch;   // lock + row copy: SDL would otherwise malloc a temp buffer for the 1024-pixel stride
        if (!SDL_LockTexture(tex, NULL, &dp, &dpitch)) {
            for (int y = 0; y < h; y++) memcpy((char *)dp + y * dpitch, px + y * stride, w * 2);
            SDL_UnlockTexture(tex);
        }
        double up_ms = (SDL_GetPerformanceCounter() - t_game) * 1000 / freq;
        SDL_RenderClear(ren);
        SDL_RenderCopy(ren, tex, NULL, &dst);
        if (screen_on) { dim_outside(ren); SDL_RenderCopy(ren, over, NULL, &sdst); }
        double work = (SDL_GetPerformanceCounter() - t0) * 1000 / freq;
        SDL_RenderPresent(ren);
        Uint64 t1 = SDL_GetPerformanceCounter();
        if (last_present && !screen_on) {
            double gap = (t1 - last_present) * 1000 / freq;
            double game_ms = (t_game - t0) * 1000 / freq; game_sum += game_ms; up_sum += work - game_ms; up_only += up_ms;
            work_sum += work; if (work > work_max) work_max = work; if (gap > gap_max) gap_max = gap;
            if (gap > (jni_frame_ms ? jni_frame_ms : 16) + 8) slow++;
            hist[gap < 37 ? 0 : gap < 47 ? 1 : gap < 57 ? 2 : 3]++;
            if (++nstat == 230) {
                LOGF("timing: work avg %.1f max %.1f ms (game %.1f incl. gl copy %.1f, upload %.1f + copy %.1f), gap max %.1f ms, %d late, gaps <37/37-46/47-56/57+ ms: %d %d %d %d (target %d ms)",
                     work_sum / nstat, work_max, game_sum / nstat, gl_ms / nstat, up_only / nstat, up_sum / nstat - up_only / nstat, gap_max, slow, hist[0], hist[1], hist[2], hist[3], jni_frame_ms);
                work_sum = work_max = gap_max = game_sum = up_sum = gl_ms = up_only = 0; nstat = slow = 0; memset(hist, 0, sizeof hist);
            }
        }
        last_present = t1;
        frames++;
        if (dump_every && frames % dump_every == 0) dump_frame(frames, px, w, h, stride, screen_on);
        if (max_frames && frames >= max_frames) quit = 1;
        next += jni_frame_ms ? jni_frame_ms : 16;
        uint32_t t = now_ms();
        if ((int32_t)(next - t) > 0) SDL_Delay(next - t); else next = t;
    }
    jni_frame_begin();
    ((fn_v)need("NativePauseClet"))(env, natives);
    jni_frame_end();
    LOGF("quit after %d frames", frames);
    SDL_Quit();
    return 0;
}
