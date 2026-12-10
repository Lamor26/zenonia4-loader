// Sound: game sound id N is the APK's raw resource 0x7f090002 + N (Android: SoundPool for
// ids 1..30, MediaPlayer for music). The file name comes from the APK's resources.arsc.
#include "z4.h"
#include <SDL2/SDL.h>
#include <stdlib.h>
#include <string.h>
#define STB_VORBIS_HEADER_ONLY
#include "third_party/stb_vorbis.c"

#define RATE 44100
#define NSFX 8
static char raw_names[256][64];

// ---------- resources.arsc: names of the "raw" resources ----------
static uint16_t r16(const uint8_t *p) { return p[0] | p[1] << 8; }
static uint32_t r32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static void pool_string(const uint8_t *pool, uint32_t idx, char *out, int max) {
    uint32_t count = r32(pool + 8), flags = r32(pool + 16), start = r32(pool + 20);
    out[0] = 0;
    if (idx >= count) return;
    const uint8_t *s = pool + start + r32(pool + r16(pool + 2) + idx * 4);
    if (!(flags & 0x100)) {   // UTF-16 pool (ASCII names only)
        int len = r16(s) & 0x8000 ? ((r16(s) & 0x7fff) << 16 | r16(s + 2)) : r16(s);
        s += r16(s) & 0x8000 ? 4 : 2;
        int i;
        for (i = 0; i < len && i < max - 1; i++) out[i] = (char)r16(s + i * 2);
        out[i] = 0;
        return;
    }
    s += (*s & 0x80) ? 2 : 1;
    int len = *s & 0x80 ? ((s[0] & 0x7f) << 8 | s[1]) : s[0];
    s += (*s & 0x80) ? 2 : 1;
    if (len >= max) len = max - 1;
    memcpy(out, s, len); out[len] = 0;
}
static void load_raw_names(void) {
    size_t sz;
    uint8_t *a = apk_read("resources.arsc", &sz);
    if (!a) { LOGF("audio: no resources.arsc"); return; }
    const uint8_t *pool = a + r16(a + 2);
    const uint8_t *pkg = pool + r32(pool + 4);
    int raw_type = 0;
    const uint8_t *types = pkg + r32(pkg + 268);   // type name string pool
    for (int t = 0; t < 64; t++) { char n[16]; pool_string(types, t, n, sizeof n); if (!strcmp(n, "raw")) { raw_type = t + 1; break; } }
    for (const uint8_t *c = pkg + r16(pkg + 2); c < pkg + r32(pkg + 4); c += r32(c + 4)) {
        if (r16(c) != 0x0201 || c[8] != raw_type) continue;
        uint32_t n = r32(c + 12), entries = r32(c + 16);
        int sparse = c[9] & 1;
        for (uint32_t i = 0; i < n; i++) {
            const uint8_t *o = c + r16(c + 2) + i * 4;
            uint32_t idx = sparse ? r16(o) : i, off = sparse ? r16(o + 2) * 4u : r32(o);
            if (off == 0xffffffff || idx >= 256 || raw_names[idx][0]) continue;
            const uint8_t *e = c + entries + off;
            const uint8_t *v = e + r16(e);
            if (v[3] == 0x03) pool_string(pool, r32(v + 4), raw_names[idx], 64);
        }
    }
    free(a);
    int n = 0;
    for (int i = 0; i < 256; i++) n += raw_names[i][0] != 0;
    LOGF("audio: %d sounds in the APK", n);
}

// ---------- mixer ----------
typedef struct { int16_t *pcm; int frames, ch, rate; } clip;
static clip cache[256];
static struct { clip *c; double pos; float gain; } sfx[NSFX];
static struct { stb_vorbis *v; uint8_t *file; int loop, ch; float gain; float buf[4096]; int have, at; double frac; int rate; } music;
static SDL_AudioDeviceID dev;
static float master = 1.0f;

static clip *get_clip(int id) {
    int idx = id + 2;
    if (idx < 0 || idx >= 256 || !raw_names[idx][0]) return NULL;
    clip *c = &cache[idx];
    if (!c->pcm) {
        size_t sz; uint8_t *d = apk_read(raw_names[idx], &sz);
        if (!d) return NULL;
        c->frames = stb_vorbis_decode_memory(d, (int)sz, &c->ch, &c->rate, &c->pcm);
        free(d);
        if (c->frames <= 0) { c->pcm = NULL; return NULL; }
    }
    return c;
}

static void mix(void *u, Uint8 *stream, int len) {
    (void)u;
    int16_t *out = (int16_t *)stream; int frames = len / 4;
    for (int f = 0; f < frames; f++) {
        float l = 0, r = 0;
        for (int i = 0; i < NSFX; i++) {
            clip *c = sfx[i].c; if (!c) continue;
            int p = (int)sfx[i].pos;
            if (p >= c->frames) { sfx[i].c = NULL; continue; }
            float sl = c->pcm[p * c->ch], sr = c->pcm[p * c->ch + (c->ch > 1)];
            l += sl * sfx[i].gain; r += sr * sfx[i].gain;
            sfx[i].pos += (double)c->rate / RATE;
        }
        if (music.v) {
            while (music.at >= music.have) {
                music.have = stb_vorbis_get_samples_float_interleaved(music.v, music.ch, music.buf, 4096) * music.ch;
                music.at = 0;
                if (!music.have) {
                    if (!music.loop) { stb_vorbis_close(music.v); music.v = NULL; break; }
                    stb_vorbis_seek_start(music.v);
                }
            }
            if (music.v) {
                l += music.buf[music.at] * 32767 * music.gain;
                r += music.buf[music.at + (music.ch > 1)] * 32767 * music.gain;
                music.frac += (double)music.rate / RATE;
                while (music.frac >= 1) { music.frac -= 1; music.at += music.ch; }
            }
        }
        l *= master; r *= master;
        out[f * 2] = l > 32767 ? 32767 : l < -32768 ? -32768 : (int16_t)l;
        out[f * 2 + 1] = r > 32767 ? 32767 : r < -32768 ? -32768 : (int16_t)r;
    }
}

void audio_init(void) {
    load_raw_names();
    SDL_AudioSpec want = { .freq = RATE, .format = AUDIO_S16SYS, .channels = 2, .samples = 1024, .callback = mix }, have;
    dev = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
    if (!dev) { LOGF("audio: %s", SDL_GetError()); return; }
    SDL_PauseAudioDevice(dev, 0);
}

static void stop_music(void) {
    if (music.v) stb_vorbis_close(music.v);
    free(music.file);
    music.v = NULL; music.file = NULL;
}

void audio_play(int id, int vol, int loop) {
    if (!dev) return;
    float gain = vol / 100.0f;
    if (gain > 1) gain = 1;
    SDL_LockAudioDevice(dev);
    if (id == 0 && vol == 0 && loop) stop_music();
    else if (id > 0 && id < 31) {
        clip *c = get_clip(id);
        int slot = 0;
        for (int i = 0; i < NSFX; i++) if (!sfx[i].c) { slot = i; break; }
        if (c) { sfx[slot].c = c; sfx[slot].pos = 0; sfx[slot].gain = gain; }
    } else {
        int idx = id + 2;
        stop_music();
        if (idx >= 0 && idx < 256 && raw_names[idx][0]) {
            size_t sz; music.file = apk_read(raw_names[idx], &sz);
            if (music.file) music.v = stb_vorbis_open_memory(music.file, (int)sz, NULL, NULL);
            if (music.v) {
                stb_vorbis_info in = stb_vorbis_get_info(music.v);
                music.ch = in.channels; music.rate = in.sample_rate; music.loop = loop;
                music.gain = gain; music.have = music.at = 0; music.frac = 0;
            }
        }
    }
    SDL_UnlockAudioDevice(dev);
}

void audio_stop(void) {
    if (!dev) return;
    SDL_LockAudioDevice(dev);
    stop_music();
    for (int i = 0; i < NSFX; i++) sfx[i].c = NULL;
    SDL_UnlockAudioDevice(dev);
}

void audio_pause(int paused) { if (dev) SDL_PauseAudioDevice(dev, paused); }
