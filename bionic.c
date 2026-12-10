// Maps the game's Android (bionic) imports onto glibc or our own replacements.
#define _GNU_SOURCE
#include "z4.h"
#include <dlfcn.h>
#include <errno.h>
#include <link.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int so_dl_iterate_phdr(int (*cb)(struct dl_phdr_info *, size_t, void *), void *data);

// bionic's FILE is 152 bytes on arm64; the game only uses __sF for stdout/stderr.
static uint8_t fake_sF[3 * 152];
static FILE *fp(void *f) {
    if (f == fake_sF) return stdin;
    if (f == fake_sF + 152) return stdout;
    if (f == fake_sF + 304) return stderr;
    return f;
}
static int b_fclose(void *f) { return fclose(fp(f)); }
static int b_feof(void *f) { return feof(fp(f)); }
static int b_fputc(int c, void *f) { return fputc(c, fp(f)); }
static int b_fputs(const char *s, void *f) { return fputs(s, fp(f)); }
static size_t b_fread(void *p, size_t s, size_t n, void *f) { return fread(p, s, n, fp(f)); }
static size_t b_fwrite(const void *p, size_t s, size_t n, void *f) { return fwrite(p, s, n, fp(f)); }
static int b_fseek(void *f, long o, int w) { return fseek(fp(f), o, w); }
static long b_ftell(void *f) { return ftell(fp(f)); }

static uintptr_t stack_guard = 0x5a3c9e17d2b84f61UL;
static void b_stack_chk_fail(void) { LOGF("stack smashing detected in game code"); abort(); }
static int *b_errno(void) { return &errno; }
static void b_abort(void) { LOGF("game called abort()"); abort(); }
static void noop(void) {}
static int b_stat(const char *p, struct stat *st) { return stat(p, st); }   // same layout on arm64

// bionic pthread_mutex_t is 40 bytes on arm64, glibc's is 48: keep real mutexes on the side.
typedef struct { void *key; pthread_mutex_t m; } side_mutex;
static side_mutex mtx[64]; static int nmtx;
static pthread_mutex_t mtx_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t *side(void *key) {
    pthread_mutex_lock(&mtx_lock);
    for (int i = 0; i < nmtx; i++) if (mtx[i].key == key) { pthread_mutex_unlock(&mtx_lock); return &mtx[i].m; }
    if (nmtx == 64) { LOGF("too many mutexes"); abort(); }
    side_mutex *s = &mtx[nmtx++];
    s->key = key;
    pthread_mutexattr_t a; pthread_mutexattr_init(&a);
    int kind = *(int *)key & 0xc000;   // bionic static initializers carry the type here
    if (kind == 0x4000) pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    if (kind == 0x8000) pthread_mutexattr_settype(&a, PTHREAD_MUTEX_ERRORCHECK);
    pthread_mutex_init(&s->m, &a);
    pthread_mutex_unlock(&mtx_lock);
    return &s->m;
}
static int b_mutex_lock(void *m) { return pthread_mutex_lock(side(m)); }
static int b_mutex_unlock(void *m) { return pthread_mutex_unlock(side(m)); }
static int b_pthread_create(pthread_t *t, const void *attr, void *(*fn)(void *), void *arg) {
    (void)attr;
    int r = pthread_create(t, NULL, fn, arg);
    if (!r) pthread_detach(*t);
    return r;
}

// Offline port: the game gets no network, like a phone in flight mode.
static int b_socket(int d, int t, int p) { (void)d; (void)t; (void)p; errno = ENETUNREACH; return -1; }
static int b_connect(int s, const void *a, unsigned l) { (void)s; (void)a; (void)l; errno = ENETUNREACH; return -1; }

static int b_cxa_atexit(void (*f)(void *), void *a, void *d) { (void)f; (void)a; (void)d; return 0; }

static const struct { const char *name; void *fn; } table[] = {
    { "__sF", fake_sF },
    { "__stack_chk_guard", &stack_guard }, { "__stack_chk_fail", b_stack_chk_fail },
    { "__errno", b_errno }, { "abort", b_abort },
    { "__cxa_atexit", b_cxa_atexit }, { "__cxa_finalize", noop },
    { "__google_potentially_blocking_region_begin", noop }, { "__google_potentially_blocking_region_end", noop },
    { "fclose", b_fclose }, { "feof", b_feof }, { "fputc", b_fputc }, { "fputs", b_fputs },
    { "fread", b_fread }, { "fwrite", b_fwrite }, { "fseek", b_fseek }, { "ftell", b_ftell },
    { "stat", b_stat },
    { "pthread_mutex_lock", b_mutex_lock }, { "pthread_mutex_unlock", b_mutex_unlock },
    { "pthread_create", b_pthread_create },
    { "socket", b_socket }, { "connect", b_connect },
    { "dl_iterate_phdr", so_dl_iterate_phdr },
};

void *so_resolve_import(const char *name) {
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++)
        if (!strcmp(table[i].name, name)) return table[i].fn;
    if (!strncmp(name, "gl", 2)) return gl_lookup(name);
    return dlsym(RTLD_DEFAULT, name);
}
