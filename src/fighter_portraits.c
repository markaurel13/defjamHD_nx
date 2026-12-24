/* HD created-fighter Story portraits (v1.3.3 #370: 384x384 and 96x96).
 * Pure C port of DefJamFFNY-recomp/src/hooks/fighter_portraits.cpp for Switch.
 *
 * Cache layout: <data_root>/cache/fighter-portraits-v1/<edge>-<slot>.bgra
 *   [indices: edge*edge bytes]
 *   [palette: 256*4 bytes]
 *   [bgra:    (edge*3)*(edge*3)*4 bytes] */
#include "fighter_portraits.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

extern ptrdiff_t xbox_GetMemoryOffset(void);

__attribute__((weak)) void nv2a_portrait_begin(uint32_t target_phys, uint32_t edge, int swizzled)
{
    (void)target_phys; (void)edge; (void)swizzled;
}
__attribute__((weak)) void nv2a_portrait_flush(void) {}
__attribute__((weak)) int  nv2a_portrait_take(uint32_t edge, uint8_t *out_bgra)
{
    (void)edge; (void)out_bgra; return 0;
}
__attribute__((weak)) void nv2a_portrait_notify_changed(void) {}

#define PORTRAIT_PALETTE_BYTES (256u * 4u)
#define PORTRAIT_CACHE_SLOTS   128u
#define PORTRAIT_RAM_BYTES     0x04000000u
#define PORTRAIT_CONTIG_ALIAS  0x80000000u

static char s_cache_dir[512];
static int  s_trace = 0;

static const uint8_t *guest_bytes(uint32_t va, uint32_t bytes)
{
    uint32_t phys = (va >= PORTRAIT_CONTIG_ALIAS) ? (va - PORTRAIT_CONTIG_ALIAS) : va;
    if (phys < 0x10000u || phys >= PORTRAIT_RAM_BYTES || bytes > PORTRAIT_RAM_BYTES - phys)
        return NULL;
    return (const uint8_t *)xbox_GetMemoryOffset() + va;
}

static uint32_t guest_word(uint32_t va)
{
    uint32_t v = 0;
    const uint8_t *b = guest_bytes(va, sizeof v);
    if (b) memcpy(&v, b, sizeof v);
    return v;
}

static uint32_t expanded_edge(uint32_t edge)
{
    return edge * NV2A_PORTRAIT_SCALE;
}

static size_t expanded_bytes(uint32_t edge)
{
    uint32_t e = expanded_edge(edge);
    return (size_t)e * (size_t)e * 4u;
}

static void mkdir_p(const char *path)
{
    char tmp[512];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        mkdir(tmp, 0755);
        *p = '/';
    }
    mkdir(tmp, 0755);
}

static void cache_path(uint32_t edge, const uint8_t *indices, const uint8_t *palette,
                       char *out, size_t out_sz)
{
    uint64_t hash = 14695981039346656037ull;
    uint32_t n = edge * edge;
    for (uint32_t i = 0; i < n; i++)
        hash = (hash ^ indices[i]) * 1099511628211ull;
    for (uint32_t i = 0; i < PORTRAIT_PALETTE_BYTES; i++)
        hash = (hash ^ palette[i]) * 1099511628211ull;
    hash ^= hash >> 32;
    hash ^= hash >> 16;
    hash ^= hash >> 8;
    snprintf(out, out_sz, "%s/%u-%u.bgra", s_cache_dir, edge, (unsigned)(hash % PORTRAIT_CACHE_SLOTS));
}

void defjam_portraits_init(const char *data_root)
{
    const char *e = getenv("RECOMP_PORTRAIT_TRACE");
    s_trace = (e && *e && *e != '0') ? 1 : 0;
    s_cache_dir[0] = '\0';
    if (!data_root || !data_root[0])
        return;
    snprintf(s_cache_dir, sizeof s_cache_dir, "%s/cache/fighter-portraits-v1", data_root);
    mkdir_p(s_cache_dir);
    fprintf(stderr, "[PORTRAITS] HD cache dir: %s (scale %ux -> 384x384 / 96x96)\n",
            s_cache_dir, (unsigned)NV2A_PORTRAIT_SCALE);
}

void defjam_portrait_begin(uint32_t context, uint32_t descriptor)
{
    if (s_trace)
        fprintf(stderr, "[PORTRAITS] snapshot descriptor %08X at context %08X\n", descriptor, context);
    if (!s_cache_dir[0] || (descriptor != 0x00286508u && descriptor != 0x00286538u))
        return;
    uint32_t edge = guest_word(descriptor + 0x28u);
    if ((edge != 32u && edge != 128u) || edge != guest_word(descriptor + 0x2Cu))
        return;
    if (!guest_bytes(context, 0x0Cu))
        return;
    uint32_t resource = guest_word(context + 0x08u);
    if (!guest_bytes(resource, 0x44u))
        return;
    uint32_t manager = guest_word(resource + 0x40u);
    if (!guest_bytes(manager, 0x1Cu))
        return;
    uint32_t bitmap = guest_word(manager + 0x18u);
    if (!guest_bytes(bitmap, 0x14u))
        return;
    uint32_t flags = guest_word(bitmap + 0x0Cu);
    uint32_t delta = (flags & 0x1000u) ? guest_word(bitmap + 0x10u) : 0x10u;
    int swizzled = (flags & 0x2000u) ? 1 : 0;
    uint32_t data = bitmap + delta;
    uint32_t target = (data >= PORTRAIT_CONTIG_ALIAS) ? (data - PORTRAIT_CONTIG_ALIAS) : data;
    if (s_trace)
        fprintf(stderr, "[PORTRAITS] snapshot %ux%u bitmap %08X target %08X swz=%d\n",
                edge, edge, bitmap, target, swizzled);
    if (target < PORTRAIT_RAM_BYTES && guest_bytes(target, edge * edge * 4u))
        nv2a_portrait_begin(target, edge, swizzled);
}

void defjam_portrait_store(uint32_t edge, uint32_t indices_va, uint32_t palette_va)
{
    if (!s_cache_dir[0] || (edge != 32u && edge != 128u))
        return;
    uint32_t native_bytes = edge * edge;
    const uint8_t *indices = guest_bytes(indices_va, native_bytes);
    const uint8_t *palette = guest_bytes(palette_va, PORTRAIT_PALETTE_BYTES);
    if (!indices || !palette) {
        nv2a_portrait_take(edge, NULL);
        return;
    }

    size_t hd_bytes = expanded_bytes(edge);
    uint8_t *bgra = (uint8_t *)malloc(hd_bytes);
    if (!bgra) {
        nv2a_portrait_take(edge, NULL);
        return;
    }
    if (!nv2a_portrait_take(edge, bgra)) {
        if (s_trace)
            fprintf(stderr, "[PORTRAITS] no expanded raster for %ux%u copy\n", edge, edge);
        free(bgra);
        return;
    }

    mkdir_p(s_cache_dir);
    char path[560], tmp[600];
    cache_path(edge, indices, palette, path, sizeof path);
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    snprintf(tmp, sizeof tmp, "%s.%lld.tmp", path,
             (long long)ts.tv_sec * 1000000000LL + (long long)ts.tv_nsec);

    FILE *f = fopen(tmp, "wb");
    int ok = 0;
    if (f) {
        ok = (fwrite(indices, 1, native_bytes, f) == native_bytes) &&
             (fwrite(palette, 1, PORTRAIT_PALETTE_BYTES, f) == PORTRAIT_PALETTE_BYTES) &&
             (fwrite(bgra, 1, hd_bytes, f) == hd_bytes);
        if (fclose(f) != 0) ok = 0;
    }
    free(bgra);
    if (!ok) {
        fprintf(stderr, "[PORTRAITS] write FAILED -> %s (errno=%d)\n", tmp, errno);
        remove(tmp);
        return;
    }
    remove(path);
    if (rename(tmp, path) != 0) {
        fprintf(stderr, "[PORTRAITS] rename FAILED %s -> %s (errno=%d)\n", tmp, path, errno);
        remove(tmp);
        return;
    }
    nv2a_portrait_notify_changed();
    fprintf(stderr, "[PORTRAITS] saved %ux%u -> %s\n",
            expanded_edge(edge), expanded_edge(edge), path);
}

int defjam_portrait_lookup(uint32_t edge, const uint8_t *indices, const uint8_t *palette, uint8_t *out_rgba)
{
    static int s_trace_cnt = 0;
    if (!s_cache_dir[0] || (edge != 32u && edge != 128u) || !indices || !palette || !out_rgba)
        return 0;
    char path[560];
    cache_path(edge, indices, palette, path, sizeof path);
    FILE *f = fopen(path, "rb");
    if (!f) {
        if (s_trace && s_trace_cnt < 20) {
            s_trace_cnt++;
            fprintf(stderr, "[PORTRAITS] lookup MISS(nofile) %ux%u %s\n", edge, edge, path);
        }
        return 0;
    }
    uint32_t native_bytes = edge * edge;
    size_t hd_bytes = expanded_bytes(edge);
    size_t want = (size_t)native_bytes + PORTRAIT_PALETTE_BYTES + hd_bytes;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    if (sz != (long)want) {
        fclose(f);
        if (s_trace && s_trace_cnt < 20) {
            s_trace_cnt++;
            fprintf(stderr, "[PORTRAITS] lookup MISS(size %ld!=%zu) %ux%u %s\n", sz, want, edge, edge, path);
        }
        return 0;
    }
    fseek(f, 0, SEEK_SET);
    uint8_t key[128u * 128u + PORTRAIT_PALETTE_BYTES];
    size_t ksz = (size_t)native_bytes + PORTRAIT_PALETTE_BYTES;
    if (fread(key, 1, ksz, f) != ksz ||
        memcmp(key, indices, native_bytes) != 0 ||
        memcmp(key + native_bytes, palette, PORTRAIT_PALETTE_BYTES) != 0) {
        fclose(f);
        if (s_trace && s_trace_cnt < 20) {
            s_trace_cnt++;
            fprintf(stderr, "[PORTRAITS] lookup MISS(key) %ux%u %s\n", edge, edge, path);
        }
        return 0;
    }
    if (fread(out_rgba, 1, hd_bytes, f) != hd_bytes) {
        fclose(f);
        return 0;
    }
    fclose(f);
    /* Convert BGRA -> RGBA in place */
    uint32_t *px = (uint32_t *)out_rgba;
    size_t npx = hd_bytes / 4u;
    for (size_t i = 0; i < npx; i++) {
        uint32_t c = px[i];
        px[i] = (c & 0xFF00FF00u) | ((c >> 16) & 0xFFu) | ((c & 0xFFu) << 16);
    }
    if (s_trace && s_trace_cnt < 20) {
        s_trace_cnt++;
        fprintf(stderr, "[PORTRAITS] lookup HIT %ux%u -> %ux%u %s\n",
                edge, edge, expanded_edge(edge), expanded_edge(edge), path);
    }
    return 1;
}
