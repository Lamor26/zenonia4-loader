// Zenonia 4 loader: shared declarations.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>

#define LOGF(...) do { fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } while (0)

#define GAME_W 800
#define GAME_H 480

// apk.c
int apk_open(const char *path);
int apk_exists(const char *name);
void *apk_read(const char *name, size_t *size);   // malloc'd, NULL if missing
int apk_find_prefix(const char *prefix, char names[][128], int max);

// elf.c
typedef struct so_module so_module;
so_module *so_load(const void *image, size_t size);
void so_run_init(so_module *m);
void *so_sym(so_module *m, const char *name);
void *so_resolve_import(const char *name);        // bionic bridge (bionic.c)
void so_set_phdr_info(so_module *m);

// gl.c
void *gl_lookup(const char *name);
const uint16_t *gl_frame(int *w, int *h, int *stride); // last presented RGB565 image

// jni.c
typedef struct JNIEnvImpl *JNIEnvPtr;
void jni_init(void);
void *jni_env(void);
void *jni_vm(void);
void *jni_class(const char *name);
void jni_frame_begin(void);
void jni_frame_end(void);
void *jni_new_string(const char *utf8);

// font.c
int font_init(const char *path, int bold);
int font_bold(int on);
void font_set_size(float px);
float font_size(void);
float font_measure(const uint16_t *s, int len);
int font_break(const uint16_t *s, int len, float maxw);   // count of chars that fit
void font_ascent_descent(float *asc, float *desc);
void font_draw(uint32_t *dst, int w, int h, const uint16_t *s, int len, float x, float y, uint32_t argb, int align, int aa);

// audio.c
void audio_init(void);
void audio_play(int id, int vol, int loop);
void audio_stop(void);
void audio_pause(int paused);

// main.c
extern const char *g_save_dir;
extern const char *g_locale;   // e.g. "de_DE"
extern int g_locale_id;        // game language: 2 English, 6 French, 7 German
