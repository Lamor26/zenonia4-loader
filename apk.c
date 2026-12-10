// Minimal read-only zip reader for the player's APK (stored and deflate entries).
#include "z4.h"
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <zlib.h>

typedef struct { char *name; uint32_t off, csize, usize; uint16_t method; } entry;
static entry *ents; static int nents; static int apk_fd = -1;

static uint16_t rd16(const uint8_t *p) { return p[0] | p[1] << 8; }
static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static int cmp(const void *a, const void *b) { return strcmp(((const entry *)a)->name, ((const entry *)b)->name); }

int apk_open(const char *path) {
    apk_fd = open(path, O_RDONLY);
    if (apk_fd < 0) return -1;
    off_t len = lseek(apk_fd, 0, SEEK_END);
    size_t tail = len < 65557 ? (size_t)len : 65557;
    uint8_t *buf = malloc(tail);
    if (pread(apk_fd, buf, tail, len - tail) != (ssize_t)tail) return -1;
    long eocd = -1;
    for (long i = (long)tail - 22; i >= 0; i--)
        if (rd32(buf + i) == 0x06054b50) { eocd = i; break; }
    if (eocd < 0) return -1;
    nents = rd16(buf + eocd + 10);
    uint32_t cdsize = rd32(buf + eocd + 12), cdoff = rd32(buf + eocd + 16);
    free(buf);
    uint8_t *cd = malloc(cdsize);
    if (pread(apk_fd, cd, cdsize, cdoff) != (ssize_t)cdsize) return -1;
    ents = calloc(nents, sizeof(entry));
    uint8_t *p = cd;
    for (int i = 0; i < nents; i++) {
        if (rd32(p) != 0x02014b50) { nents = i; break; }
        uint16_t nlen = rd16(p + 28), xlen = rd16(p + 30), clen = rd16(p + 32);
        ents[i].method = rd16(p + 10);
        ents[i].csize = rd32(p + 20);
        ents[i].usize = rd32(p + 24);
        ents[i].off = rd32(p + 42);
        ents[i].name = strndup((char *)p + 46, nlen);
        p += 46 + nlen + xlen + clen;
    }
    free(cd);
    qsort(ents, nents, sizeof(entry), cmp);
    return 0;
}

static entry *find(const char *name) {
    entry key = { .name = (char *)name };
    return bsearch(&key, ents, nents, sizeof(entry), cmp);
}

int apk_exists(const char *name) { entry *e = find(name); return e ? (int)e->usize : 0; }

void *apk_read(const char *name, size_t *size) {
    entry *e = find(name);
    if (!e) return NULL;
    uint8_t lh[30];
    if (pread(apk_fd, lh, 30, e->off) != 30 || rd32(lh) != 0x04034b50) return NULL;
    off_t data = e->off + 30 + rd16(lh + 26) + rd16(lh + 28);
    uint8_t *out = malloc(e->usize + 1);
    if (e->method == 0) {
        if (pread(apk_fd, out, e->usize, data) != (ssize_t)e->usize) { free(out); return NULL; }
    } else {
        uint8_t *in = malloc(e->csize);
        if (pread(apk_fd, in, e->csize, data) != (ssize_t)e->csize) { free(in); free(out); return NULL; }
        z_stream zs = {0};
        inflateInit2(&zs, -MAX_WBITS);
        zs.next_in = in; zs.avail_in = e->csize;
        zs.next_out = out; zs.avail_out = e->usize;
        int r = inflate(&zs, Z_FINISH);
        inflateEnd(&zs);
        free(in);
        if (r != Z_STREAM_END) { free(out); return NULL; }
    }
    out[e->usize] = 0;
    if (size) *size = e->usize;
    return out;
}

int apk_find_prefix(const char *prefix, char names[][128], int max) {
    int n = 0, pl = strlen(prefix);
    for (int i = 0; i < nents && n < max; i++)
        if (!strncmp(ents[i].name, prefix, pl)) snprintf(names[n++], 128, "%s", ents[i].name);
    return n;
}
