/*
 * nv2a_hdtex.c -- XRTEX01 HD texture pack loader for Nintendo Switch / Deko3D.
 *
 * Compatible with DefJamFFNY-recomp / Thunderstore packs:
 *   <root>/<pack>/manifest.ini
 *   <root>/<pack>/textures/<64-hex-sha256>.(dds|png)
 *
 * Environment overrides:
 *   RECOMP_TEXTURE_ROOT / DEFJAM_TEXTURE_ROOT   (default: sdmc:/switch/defjamx/mods)
 *   RECOMP_TEXTURE_PACKS / DEFJAM_TEXTURE_PACKS (semicolon-separated; last wins)
 *   RECOMP_TEXTURE_ENABLED=0                    (disable all HD packs)
 */
#include "nv2a_hdtex.h"
#include "mod_sha256.h"
#include "lz4.h"

#include <ctype.h>
#include <dirent.h>
#include <png.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HDTEX_PACK_MAX 32u

typedef struct {
    uint64_t offset;
    uint32_t comp_size;
    uint32_t raw_size;
    uint32_t path_off;
    uint16_t flags;
    uint8_t  used;
} HdPackEntry;

typedef struct {
    char           *pack_dir;
    size_t          pack_dir_len;
    FILE           *fp;
    pthread_mutex_t mu;
    char           *str_pool;
    HdPackEntry    *ht;
    uint32_t        ht_cap;
    uint32_t        count;
} HdPackArchive;

static HdPackArchive s_archives[HDTEX_PACK_MAX];
static uint32_t      s_archive_count;

typedef struct {
    uint8_t hash[32];
    char   *path;
    int     used;
} HdEntry;

typedef struct {
    uint8_t         hash[32];
    Nv2aHdWideInfo  info;
    Nv2aHdWideSlab *slabs;
    int             used;
} WideEntry;

static HdEntry *s_table;
static uint32_t s_cap;
static uint32_t s_count;
static WideEntry *s_wtable;
static uint32_t   s_wcap;
static uint32_t   s_wcount;
static uint32_t s_hits;
static uint32_t s_misses;
static uint32_t s_hits_fighters;
static uint32_t s_hits_portraits;
static uint32_t s_hits_tex;
static uint32_t s_hits_ui;
static uint32_t s_hits_other;

static void record_pack_hit(const char *path)
{
    if (!path) { s_hits_other++; return; }
    if (strstr(path, "hd-fighters"))              s_hits_fighters++;
    else if (strstr(path, "hd-fighter-portraits")) s_hits_portraits++;
    else if (strstr(path, "hd-textures-"))        s_hits_tex++;
    else if (strstr(path, "menu-ui-hd-wide"))     s_hits_ui++;
    else                                          s_hits_other++;
}

static uint64_t hash_slot(const uint8_t h[32])
{
    uint64_t v = 0;
    memcpy(&v, h, sizeof v);
    return v ^ (v >> 33);
}

static void table_grow(void)
{
    uint32_t new_cap = s_cap ? s_cap * 2u : 4096u;
    HdEntry *nt = (HdEntry *)calloc(new_cap, sizeof(*nt));
    if (!nt)
        return;
    for (uint32_t i = 0; i < s_cap; i++) {
        if (!s_table[i].used)
            continue;
        uint32_t idx = (uint32_t)(hash_slot(s_table[i].hash) & (new_cap - 1u));
        while (nt[idx].used)
            idx = (idx + 1u) & (new_cap - 1u);
        nt[idx] = s_table[i];
    }
    free(s_table);
    s_table = nt;
    s_cap = new_cap;
}

static void table_put(const uint8_t h[32], const char *full_path)
{
    if (!s_cap || s_count * 2u >= s_cap)
        table_grow();
    if (!s_cap)
        return;
    uint32_t idx = (uint32_t)(hash_slot(h) & (s_cap - 1u));
    while (s_table[idx].used) {
        if (memcmp(s_table[idx].hash, h, 32) == 0) {
            /* Later pack in load order wins */
            free(s_table[idx].path);
            s_table[idx].path = strdup(full_path);
            return;
        }
        idx = (idx + 1u) & (s_cap - 1u);
    }
    memcpy(s_table[idx].hash, h, 32);
    s_table[idx].path = strdup(full_path);
    s_table[idx].used = 1;
    s_count++;
}

static const char *table_find(const uint8_t h[32])
{
    if (!s_cap || !s_count)
        return NULL;
    uint32_t idx = (uint32_t)(hash_slot(h) & (s_cap - 1u));
    while (s_table[idx].used) {
        if (memcmp(s_table[idx].hash, h, 32) == 0)
            return s_table[idx].path;
        idx = (idx + 1u) & (s_cap - 1u);
    }
    return NULL;
}

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int parse_hex32(const char *s, uint8_t out[32])
{
    for (int i = 0; i < 32; i++) {
        int hi = hex_val(s[i * 2]);
        int lo = hex_val(s[i * 2 + 1]);
        if (hi < 0 || lo < 0)
            return 0;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return s[64] == '\0';
}

static int safe_rel_path(const char *p)
{
    if (!p || !*p || p[0] == '/' || p[0] == '\\')
        return 0;
    if (strstr(p, ".."))
        return 0;
    return 1;
}

static void trim(char *s)
{
    size_t len = strlen(s);
    while (len && (s[len - 1] == '\r' || s[len - 1] == '\n' ||
                   s[len - 1] == ' '  || s[len - 1] == '\t'))
        s[--len] = '\0';
}

static void wide_free_entry(WideEntry *e)
{
    if (!e) return;
    for (uint32_t i = 0; i < e->info.slab_count; i++)
        free(e->slabs[i].path);
    free(e->slabs);
    e->slabs = NULL;
    e->info.slabs = NULL;
    e->info.slab_count = 0;
    e->info.is_stretch = 0;
}

static void wtable_grow(void)
{
    uint32_t new_cap = s_wcap ? s_wcap * 2u : 256u;
    WideEntry *nt = (WideEntry *)calloc(new_cap, sizeof(*nt));
    if (!nt)
        return;
    for (uint32_t i = 0; i < s_wcap; i++) {
        if (!s_wtable[i].used)
            continue;
        uint32_t idx = (uint32_t)(hash_slot(s_wtable[i].hash) & (new_cap - 1u));
        while (nt[idx].used)
            idx = (idx + 1u) & (new_cap - 1u);
        nt[idx] = s_wtable[i];
    }
    free(s_wtable);
    s_wtable = nt;
    s_wcap = new_cap;
}

static void wtable_put(const uint8_t h[32], int is_stretch, Nv2aHdWideSlab *slabs, uint32_t slab_count)
{
    if (!s_wcap || s_wcount * 2u >= s_wcap)
        wtable_grow();
    if (!s_wcap) {
        for (uint32_t i = 0; i < slab_count; i++) free(slabs[i].path);
        free(slabs);
        return;
    }
    uint32_t idx = (uint32_t)(hash_slot(h) & (s_wcap - 1u));
    while (s_wtable[idx].used) {
        if (memcmp(s_wtable[idx].hash, h, 32) == 0) {
            wide_free_entry(&s_wtable[idx]);
            s_wtable[idx].info.is_stretch = is_stretch;
            s_wtable[idx].info.slab_count = slab_count;
            s_wtable[idx].info.slabs = slabs;
            s_wtable[idx].slabs = slabs;
            return;
        }
        idx = (idx + 1u) & (s_wcap - 1u);
    }
    memcpy(s_wtable[idx].hash, h, 32);
    s_wtable[idx].info.is_stretch = is_stretch;
    s_wtable[idx].info.slab_count = slab_count;
    s_wtable[idx].info.slabs = slabs;
    s_wtable[idx].slabs = slabs;
    s_wtable[idx].used = 1;
    s_wcount++;
}

const Nv2aHdWideInfo *nv2a_hdtex_get_wide(const uint8_t h[32])
{
    if (!s_wcap || !s_wcount)
        return NULL;
    uint32_t idx = (uint32_t)(hash_slot(h) & (s_wcap - 1u));
    while (s_wtable[idx].used) {
        if (memcmp(s_wtable[idx].hash, h, 32) == 0)
            return &s_wtable[idx].info;
        idx = (idx + 1u) & (s_wcap - 1u);
    }
    return NULL;
}

static uint32_t fnv1a_str(const char *s)
{
    uint32_t h = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        h ^= (uint32_t)*p;
        h *= 16777619u;
    }
    return h;
}

static uint16_t get_le16(const uint8_t *b)
{
    return (uint16_t)b[0] | ((uint16_t)b[1] << 8);
}

static uint32_t get_le32(const uint8_t *b)
{
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
           ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

static uint64_t get_le64(const uint8_t *b)
{
    return (uint64_t)get_le32(b) | ((uint64_t)get_le32(b + 4) << 32);
}

static void free_pack_archives(void)
{
    for (uint32_t i = 0; i < s_archive_count; i++) {
        HdPackArchive *a = &s_archives[i];
        if (a->fp)
            fclose(a->fp);
        pthread_mutex_destroy(&a->mu);
        free(a->pack_dir);
        free(a->str_pool);
        free(a->ht);
        memset(a, 0, sizeof(*a));
    }
    s_archive_count = 0;
}

static void load_pack_archive(const char *pack_dir)
{
    if (!pack_dir || !*pack_dir || s_archive_count >= HDTEX_PACK_MAX)
        return;

    /* Avoid mounting the same pack directory twice */
    for (uint32_t i = 0; i < s_archive_count; i++) {
        if (s_archives[i].pack_dir && strcmp(s_archives[i].pack_dir, pack_dir) == 0)
            return;
    }

    char apath[768];
    snprintf(apath, sizeof apath, "%s/textures.hdpack", pack_dir);
    FILE *fp = fopen(apath, "rb");
    if (!fp)
        return;
    setvbuf(fp, NULL, _IOFBF, 262144);

    uint8_t hdr[32];
    if (fread(hdr, 1, sizeof hdr, fp) != sizeof hdr || memcmp(hdr, "HDTEXPK1", 8) != 0) {
        fprintf(stderr, "[hdtex] invalid pack header: %s\n", apath);
        fclose(fp);
        return;
    }

    uint32_t version = get_le32(hdr + 8);
    uint32_t count = get_le32(hdr + 12);
    uint64_t index_offset = get_le64(hdr + 16);
    uint64_t index_size = get_le64(hdr + 24);
    if (version != 1u || count == 0u || count > 200000u ||
        index_offset < 32u || index_size == 0u || index_size > (64u * 1024u * 1024u)) {
        fprintf(stderr, "[hdtex] unsupported pack metadata in %s (ver=%u count=%u idx=%llu sz=%llu)\n",
                apath, version, count, (unsigned long long)index_offset, (unsigned long long)index_size);
        fclose(fp);
        return;
    }

    uint8_t *idx_buf = (uint8_t *)malloc((size_t)index_size);
    if (!idx_buf) {
        fclose(fp);
        return;
    }
    if (fseeko(fp, (off_t)index_offset, SEEK_SET) != 0 ||
        fread(idx_buf, 1, (size_t)index_size, fp) != (size_t)index_size) {
        fprintf(stderr, "[hdtex] failed reading index from %s\n", apath);
        free(idx_buf);
        fclose(fp);
        return;
    }

    /* Compute power-of-2 hash capacity >= 2 * count */
    uint32_t ht_cap = 64u;
    while (ht_cap < count * 2u) {
        if (ht_cap >= (1u << 22)) {
            free(idx_buf);
            fclose(fp);
            return;
        }
        ht_cap <<= 1;
    }

    HdPackEntry *ht = (HdPackEntry *)calloc(ht_cap, sizeof(*ht));
    char *str_pool = (char *)malloc((size_t)index_size);
    if (!ht || !str_pool) {
        free(ht);
        free(str_pool);
        free(idx_buf);
        fclose(fp);
        return;
    }

    size_t pos = 0;
    size_t str_pos = 0;
    uint32_t inserted = 0;
    for (uint32_t i = 0; i < count; i++) {
        if (pos + 20u > (size_t)index_size)
            break;
        uint64_t offset = get_le64(idx_buf + pos + 0);
        uint32_t comp_size = get_le32(idx_buf + pos + 8);
        uint32_t raw_size = get_le32(idx_buf + pos + 12);
        uint16_t flags = get_le16(idx_buf + pos + 16);
        uint16_t path_len = get_le16(idx_buf + pos + 18);
        pos += 20u;
        if (path_len == 0u || pos + path_len > (size_t)index_size ||
            str_pos + path_len + 1u > (size_t)index_size)
            break;
        if (offset < 32u || (flags != 0u && flags != 1u) || raw_size < 128u || comp_size == 0u)
            break;

        uint32_t path_off = (uint32_t)str_pos;
        memcpy(str_pool + str_pos, idx_buf + pos, path_len);
        str_pool[str_pos + path_len] = '\0';
        str_pos += path_len + 1u;
        pos += path_len;

        const char *rel = str_pool + path_off;
        uint32_t slot = fnv1a_str(rel) & (ht_cap - 1u);
        while (ht[slot].used) {
            if (strcmp(str_pool + ht[slot].path_off, rel) == 0)
                break;
            slot = (slot + 1u) & (ht_cap - 1u);
        }
        if (!ht[slot].used)
            inserted++;
        ht[slot].offset = offset;
        ht[slot].comp_size = comp_size;
        ht[slot].raw_size = raw_size;
        ht[slot].path_off = path_off;
        ht[slot].flags = flags;
        ht[slot].used = 1u;
    }

    free(idx_buf);
    if (inserted != count) {
        fprintf(stderr, "[hdtex] corrupt pack index in %s (parsed %u/%u)\n", apath, inserted, count);
        free(ht);
        free(str_pool);
        fclose(fp);
        return;
    }

    char *dir_dup = strdup(pack_dir);
    if (!dir_dup) {
        free(ht);
        free(str_pool);
        fclose(fp);
        return;
    }

    HdPackArchive *a = &s_archives[s_archive_count++];
    memset(a, 0, sizeof(*a));
    a->pack_dir = dir_dup;
    a->pack_dir_len = strlen(dir_dup);
    a->fp = fp;
    pthread_mutex_init(&a->mu, NULL);
    a->str_pool = str_pool;
    a->ht = ht;
    a->ht_cap = ht_cap;
    a->count = inserted;
    fprintf(stderr, "[hdtex] mounted %s/textures.hdpack (%u entries)\n", pack_dir, inserted);
}

static const HdPackEntry *pack_archive_find(const HdPackArchive *a, const char *rel_path)
{
    if (!a->ht || !a->ht_cap || !rel_path || !*rel_path)
        return NULL;
    uint32_t slot = fnv1a_str(rel_path) & (a->ht_cap - 1u);
    while (a->ht[slot].used) {
        if (strcmp(a->str_pool + a->ht[slot].path_off, rel_path) == 0)
            return &a->ht[slot];
        slot = (slot + 1u) & (a->ht_cap - 1u);
    }
    return NULL;
}

static void load_manifest(const char *pack_dir)
{
    load_pack_archive(pack_dir);

    char mpath[512];
    snprintf(mpath, sizeof mpath, "%s/manifest.ini", pack_dir);
    FILE *fp = fopen(mpath, "r");
    if (!fp)
        return;

    char line[2048];
    int section = 0; /* 0 = other, 1 = [textures], 2 = [wide] */
    uint32_t added = 0, wadded = 0;
    while (fgets(line, sizeof line, fp)) {
        trim(line);
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (!*p || *p == '#' || *p == ';')
            continue;
        if (*p == '[') {
            if (strcmp(p, "[textures]") == 0)  section = 1;
            else if (strcmp(p, "[wide]") == 0) section = 2;
            else                               section = 0;
            continue;
        }
        if (!section)
            continue;
        char *eq = strchr(p, '=');
        if (!eq)
            continue;
        *eq = '\0';
        char *val = eq + 1;
        trim(p);
        while (*val == ' ' || *val == '\t') val++;
        trim(val);

        uint8_t hash[32];
        if (strlen(p) != 64 || !parse_hex32(p, hash))
            continue;

        if (section == 1) {
            if (!safe_rel_path(val))
                continue;
            char full[768];
            snprintf(full, sizeof full, "%s/%s", pack_dir, val);
            /* Defer file existence checks until actual load time to avoid
             * tens of thousands of synchronous SD/FAT32 fopen() scans at boot. */
            table_put(hash, full);
            added++;
        } else if (section == 2) {
            if (strcasecmp(val, "stretch") == 0) {
                wtable_put(hash, 1, NULL, 0);
                wadded++;
            } else {
                Nv2aHdWideSlab tmp[32];
                uint32_t n = 0;
                char *wsave = NULL;
                char *tok = strtok_r(val, ";", &wsave);
                while (tok && n < 32u) {
                    while (*tok == ' ' || *tok == '\t') tok++;
                    trim(tok);
                    char *colon = strchr(tok, ':');
                    if (colon) {
                        *colon = '\0';
                        char *rp = colon + 1;
                        trim(tok);
                        while (*rp == ' ' || *rp == '\t') rp++;
                        trim(rp);
                        if (safe_rel_path(rp)) {
                            int is_inner = 0;
                            int32_t off = 0;
                            int valid = 0;
                            if (strcasecmp(tok, "inner") == 0) {
                                is_inner = 1;
                                valid = 1;
                            } else {
                                char *end = NULL;
                                long v = strtol(tok, &end, 10);
                                if (end && end != tok && *end == '\0') {
                                    off = (int32_t)v;
                                    valid = 1;
                                }
                            }
                            if (valid) {
                                char full[768];
                                snprintf(full, sizeof full, "%s/%s", pack_dir, rp);
                                tmp[n].offset = off;
                                tmp[n].is_inner = is_inner;
                                tmp[n].path = strdup(full);
                                if (tmp[n].path) n++;
                            }
                        }
                    }
                    tok = strtok_r(NULL, ";", &wsave);
                }
                if (n > 0) {
                    Nv2aHdWideSlab *slabs = (Nv2aHdWideSlab *)malloc(n * sizeof(*slabs));
                    if (slabs) {
                        memcpy(slabs, tmp, n * sizeof(*slabs));
                        wtable_put(hash, 0, slabs, n);
                        wadded++;
                    } else {
                        for (uint32_t i = 0; i < n; i++) free(tmp[i].path);
                    }
                }
            }
        }
    }
    fclose(fp);
    if (added || wadded)
        fprintf(stderr, "[hdtex] loaded %u entries (%u wide) from %s\n", added, wadded, mpath);
}

void nv2a_hdtex_init(const char *default_root)
{
    nv2a_hdtex_shutdown();

    const char *en = getenv("RECOMP_TEXTURE_ENABLED");
    if (en && strcmp(en, "0") == 0) {
        fprintf(stderr, "[hdtex] disabled by RECOMP_TEXTURE_ENABLED=0\n");
        return;
    }

    const char *root = getenv("RECOMP_TEXTURE_ROOT");
    if (!root || !*root) root = getenv("DEFJAM_TEXTURE_ROOT");
    if (!root || !*root) root = default_root;
    if (!root || !*root)
        return;

    const char *packs = getenv("RECOMP_TEXTURE_PACKS");
    if (!packs || !*packs) packs = getenv("DEFJAM_TEXTURE_PACKS");
    const char *lang_active = getenv("DEFJAM_LANG_ACTIVE");
    int lang_es = (lang_active && strcasecmp(lang_active, "es") == 0);

    if (packs && *packs) {
        char buf[1024];
        snprintf(buf, sizeof buf, "%s", packs);
        char *psave = NULL;
        char *tok = strtok_r(buf, ";", &psave);
        while (tok) {
            while (*tok == ' ' || *tok == '\t') tok++;
            trim(tok);
            if (*tok && safe_rel_path(tok)) {
                if (strcasecmp(tok, "es-zarf") == 0 && !lang_es) {
                    fprintf(stderr, "[hdtex] skipping language pack %s (lang=%s)\n",
                            tok, lang_active ? lang_active : "en");
                } else {
                    char dir[512];
                    snprintf(dir, sizeof dir, "%s/%s", root, tok);
                    load_manifest(dir);
                }
            }
            tok = strtok_r(NULL, ";", &psave);
        }
    } else {
        /* Auto-discover all packs with manifest.ini under root.
         * Load known base packs in deterministic order first, then any extra
         * packs, and finally es-zarf if Spanish is active. */
        static const char *const k_base_order[] = {
            "hd-textures-high-v1-1-0",
            "hd-fighters-v1-1-0",
            "hd-fighter-portraits-v1-0-1",
            "menu-ui-hd-wide-v1-7-1",
        };
        const size_t n_base = sizeof(k_base_order) / sizeof(k_base_order[0]);
        for (size_t i = 0; i < n_base; i++) {
            char dir[512];
            snprintf(dir, sizeof dir, "%s/%s", root, k_base_order[i]);
            load_manifest(dir);
        }
        int found_es = 0;
        DIR *d = opendir(root);
        if (d) {
            struct dirent *de;
            while ((de = readdir(d)) != NULL) {
                if (de->d_name[0] == '.')
                    continue;
                if (strcasecmp(de->d_name, "es-zarf") == 0) {
                    found_es = 1;
                    continue; /* Load language pack last if active */
                }
                int is_base = 0;
                for (size_t i = 0; i < n_base; i++) {
                    if (strcasecmp(de->d_name, k_base_order[i]) == 0) {
                        is_base = 1;
                        break;
                    }
                }
                if (is_base)
                    continue;
                char dir[512];
                snprintf(dir, sizeof dir, "%s/%s", root, de->d_name);
                load_manifest(dir);
            }
            closedir(d);
        }
        if (found_es && lang_es) {
            char dir[512];
            snprintf(dir, sizeof dir, "%s/es-zarf", root);
            load_manifest(dir);
        }
    }

    if (s_count || s_wcount)
        fprintf(stderr, "[hdtex] ready: %u unique HD textures (%u wide rules) indexed from %s\n",
                s_count, s_wcount, root);
}

void nv2a_hdtex_shutdown(void)
{
    if (s_count)
        fprintf(stderr, "[hdtex] stats: %u hits, %u misses\n", s_hits, s_misses);
    for (uint32_t i = 0; i < s_cap; i++)
        free(s_table[i].path);
    free(s_table);
    s_table = NULL;
    s_cap = 0;
    s_count = 0;
    for (uint32_t i = 0; i < s_wcap; i++)
        if (s_wtable[i].used)
            wide_free_entry(&s_wtable[i]);
    free(s_wtable);
    s_wtable = NULL;
    s_wcap = 0;
    s_wcount = 0;
    s_hits = 0;
    s_misses = 0;
    s_hits_fighters = s_hits_portraits = s_hits_tex = s_hits_ui = s_hits_other = 0;
    free_pack_archives();
}

int nv2a_hdtex_enabled(void) { return s_count != 0 || s_wcount != 0; }
uint32_t nv2a_hdtex_entry_count(void) { return s_count; }
uint32_t nv2a_hdtex_wide_count(void) { return s_wcount; }
void nv2a_hdtex_stats(uint32_t *out_fighters, uint32_t *out_portraits,
                      uint32_t *out_tex, uint32_t *out_ui,
                      uint32_t *out_other, uint32_t *out_misses)
{
    if (out_fighters)  *out_fighters  = s_hits_fighters;
    if (out_portraits) *out_portraits = s_hits_portraits;
    if (out_tex)       *out_tex       = s_hits_tex;
    if (out_ui)        *out_ui        = s_hits_ui;
    if (out_other)     *out_other     = s_hits_other;
    if (out_misses)    *out_misses    = s_misses;
}

static void put_le32(uint8_t b[4], uint32_t v)
{
    b[0] = (uint8_t)(v & 0xFFu);
    b[1] = (uint8_t)((v >> 8) & 0xFFu);
    b[2] = (uint8_t)((v >> 16) & 0xFFu);
    b[3] = (uint8_t)((v >> 24) & 0xFFu);
}

void nv2a_hdtex_hash(uint32_t format, uint32_t visible_w, uint32_t height,
                     uint32_t pal_count, uint32_t row_texels,
                     const uint8_t *base_bytes, size_t base_size,
                     const uint8_t *palette_bgra, size_t palette_size,
                     uint8_t out_hash[32])
{
    static const uint8_t tag[8] = {'X', 'R', 'T', 'E', 'X', '0', '1', '\0'};
    uint8_t hdr[20];
    put_le32(hdr + 0,  format);
    put_le32(hdr + 4,  visible_w);
    put_le32(hdr + 8,  height);
    put_le32(hdr + 12, pal_count);
    put_le32(hdr + 16, row_texels);

    Sha s;
    sha_init(&s);
    sha_update(&s, tag, sizeof tag);
    sha_update(&s, hdr, sizeof hdr);
    if (base_bytes && base_size)
        sha_update(&s, base_bytes, base_size);
    if (palette_bgra && palette_size)
        sha_update(&s, palette_bgra, palette_size);
    sha_final(&s, out_hash);
}

void nv2a_hdtex_hash_strided(uint32_t format, uint32_t visible_w, uint32_t height,
                             uint32_t pal_count, uint32_t row_texels,
                             const uint8_t *base_bytes, uint32_t row_bytes, uint32_t pitch,
                             const uint8_t *palette_bgra, size_t palette_size,
                             uint8_t out_hash[32])
{
    static const uint8_t tag[8] = {'X', 'R', 'T', 'E', 'X', '0', '1', '\0'};
    uint8_t hdr[20];
    put_le32(hdr + 0,  format);
    put_le32(hdr + 4,  visible_w);
    put_le32(hdr + 8,  height);
    put_le32(hdr + 12, pal_count);
    put_le32(hdr + 16, row_texels);

    Sha s;
    sha_init(&s);
    sha_update(&s, tag, sizeof tag);
    sha_update(&s, hdr, sizeof hdr);
    if (base_bytes && row_bytes && height) {
        if (!pitch || pitch <= row_bytes) {
            sha_update(&s, base_bytes, (size_t)row_bytes * height);
        } else {
            for (uint32_t y = 0; y < height; y++)
                sha_update(&s, base_bytes + (size_t)y * pitch, row_bytes);
        }
    }
    if (palette_bgra && palette_size)
        sha_update(&s, palette_bgra, palette_size);
    sha_final(&s, out_hash);
}

const char *nv2a_hdtex_find_path(const uint8_t hash[32])
{
    return table_find(hash);
}

void nv2a_hdtex_note_hit(const char *path)
{
    s_hits++;
    record_pack_hit(path);
}

void nv2a_hdtex_note_miss(void)
{
    s_misses++;
}

static int parse_dds_mem(uint8_t *buf, size_t buf_size, Nv2aHdTexImage *out)
{
    if (!buf || buf_size < 128u || memcmp(buf, "DDS ", 4) != 0)
        return 0;

    uint32_t dwSize, dwFlags, height, width, mips, pfFlags, fourcc;
    memcpy(&dwSize,  buf + 4,  4);
    memcpy(&dwFlags, buf + 8,  4);
    memcpy(&height,  buf + 12, 4);
    memcpy(&width,   buf + 16, 4);
    memcpy(&mips,    buf + 28, 4);
    memcpy(&pfFlags, buf + 80, 4);
    memcpy(&fourcc,  buf + 84, 4);

    if (dwSize != 124 || !width || !height || width > 4096 || height > 4096)
        return 0;
    if (!mips) mips = 1;
    if (mips > 12) mips = 12;

    Nv2aHdTexFormat fmt;
    uint32_t block_bytes = 0;
    if (fourcc == 0x31545844u)      { fmt = NV2A_HDTEX_FMT_BC1; block_bytes = 8;  } /* DXT1 */
    else if (fourcc == 0x33545844u) { fmt = NV2A_HDTEX_FMT_BC2; block_bytes = 16; } /* DXT3 */
    else if (fourcc == 0x35545844u) { fmt = NV2A_HDTEX_FMT_BC3; block_bytes = 16; } /* DXT5 */
    else return 0;
    (void)dwFlags; (void)pfFlags;

    size_t total = 0;
    uint32_t mw = width, mh = height;
    for (uint32_t i = 0; i < mips; i++) {
        uint32_t bw = (mw + 3u) / 4u;
        uint32_t bh = (mh + 3u) / 4u;
        total += (size_t)bw * bh * block_bytes;
        if (mw > 1) mw >>= 1;
        if (mh > 1) mh >>= 1;
    }

    if (buf_size < 128u + total)
        return 0;

    out->format = fmt;
    out->width = width;
    out->height = height;
    out->mip_count = mips;
    out->data = buf + 128u;
    out->data_size = total;
    out->alloc_ptr = buf;
    return 1;
}

static int load_dds_from_archives(const char *full_path, Nv2aHdTexImage *out)
{
    if (!s_archive_count || !full_path)
        return 0;

    for (uint32_t i = 0; i < s_archive_count; i++) {
        HdPackArchive *a = &s_archives[i];
        if (!a->fp || strncmp(full_path, a->pack_dir, a->pack_dir_len) != 0 ||
            full_path[a->pack_dir_len] != '/')
            continue;

        const char *rel = full_path + a->pack_dir_len + 1u;
        const HdPackEntry *e = pack_archive_find(a, rel);
        if (!e) {
            size_t rlen = strlen(rel);
            if (rlen > 4u && strcasecmp(rel + rlen - 4u, ".png") == 0 && rlen < 768u) {
                char alt[768];
                memcpy(alt, rel, rlen - 4u);
                strcpy(alt + rlen - 4u, ".dds");
                e = pack_archive_find(a, alt);
            }
        }
        if (!e)
            continue;

        uint8_t *raw_buf = (uint8_t *)malloc(e->raw_size);
        if (!raw_buf)
            return 0;

        if (e->flags == 0u) {
            if (e->comp_size != e->raw_size) {
                free(raw_buf);
                return 0;
            }
            pthread_mutex_lock(&a->mu);
            int ok = (fseeko(a->fp, (off_t)e->offset, SEEK_SET) == 0 &&
                      fread(raw_buf, 1, e->raw_size, a->fp) == e->raw_size);
            pthread_mutex_unlock(&a->mu);
            if (!ok) {
                free(raw_buf);
                return 0;
            }
        } else {
            static __thread uint8_t *t_comp_buf = NULL;
            static __thread size_t   t_comp_cap = 0;
            if (e->comp_size > t_comp_cap) {
                uint8_t *nb = (uint8_t *)realloc(t_comp_buf, e->comp_size);
                if (!nb) {
                    free(raw_buf);
                    return 0;
                }
                t_comp_buf = nb;
                t_comp_cap = e->comp_size;
            }
            uint8_t *comp_buf = t_comp_buf;
            pthread_mutex_lock(&a->mu);
            int ok = (fseeko(a->fp, (off_t)e->offset, SEEK_SET) == 0 &&
                      fread(comp_buf, 1, e->comp_size, a->fp) == e->comp_size);
            pthread_mutex_unlock(&a->mu);
            if (!ok) {
                free(raw_buf);
                return 0;
            }
            int dec = LZ4_decompress_safe((const char *)comp_buf, (char *)raw_buf,
                                          (int)e->comp_size, (int)e->raw_size);
            if (dec != (int)e->raw_size) {
                free(raw_buf);
                return 0;
            }
        }

        if (!parse_dds_mem(raw_buf, e->raw_size, out)) {
            free(raw_buf);
            return 0;
        }
        return 1;
    }
    return 0;
}

static int load_dds(const char *path, Nv2aHdTexImage *out)
{
    FILE *fp = fopen(path, "rb");
    if (!fp)
        return 0;

    uint8_t hdr[128];
    if (fread(hdr, 1, 128, fp) != 128 || memcmp(hdr, "DDS ", 4) != 0) {
        fclose(fp);
        return 0;
    }

    uint32_t dwSize, dwFlags, height, width, mips, pfFlags, fourcc;
    memcpy(&dwSize,  hdr + 4,  4);
    memcpy(&dwFlags, hdr + 8,  4);
    memcpy(&height,  hdr + 12, 4);
    memcpy(&width,   hdr + 16, 4);
    memcpy(&mips,    hdr + 28, 4);
    memcpy(&pfFlags, hdr + 80, 4);
    memcpy(&fourcc,  hdr + 84, 4);

    if (dwSize != 124 || !width || !height || width > 4096 || height > 4096) {
        fclose(fp);
        return 0;
    }
    if (!mips) mips = 1;
    if (mips > 12) mips = 12;

    Nv2aHdTexFormat fmt;
    uint32_t block_bytes = 0;
    if (fourcc == 0x31545844u)      { fmt = NV2A_HDTEX_FMT_BC1; block_bytes = 8;  } /* DXT1 */
    else if (fourcc == 0x33545844u) { fmt = NV2A_HDTEX_FMT_BC2; block_bytes = 16; } /* DXT3 */
    else if (fourcc == 0x35545844u) { fmt = NV2A_HDTEX_FMT_BC3; block_bytes = 16; } /* DXT5 */
    else { fclose(fp); return 0; }
    (void)dwFlags; (void)pfFlags;

    size_t total = 0;
    uint32_t mw = width, mh = height;
    for (uint32_t i = 0; i < mips; i++) {
        uint32_t bw = (mw + 3u) / 4u;
        uint32_t bh = (mh + 3u) / 4u;
        total += (size_t)bw * bh * block_bytes;
        if (mw > 1) mw >>= 1;
        if (mh > 1) mh >>= 1;
    }

    uint8_t *buf = (uint8_t *)malloc(total);
    if (!buf || fread(buf, 1, total, fp) != total) {
        free(buf);
        fclose(fp);
        return 0;
    }
    fclose(fp);

    out->format = fmt;
    out->width = width;
    out->height = height;
    out->mip_count = mips;
    out->data = buf;
    out->data_size = total;
    return 1;
}

static int load_png(const char *path, Nv2aHdTexImage *out)
{
    FILE *fp = fopen(path, "rb");
    if (!fp)
        return 0;

    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    if (!png) { fclose(fp); return 0; }
    png_infop info = png_create_info_struct(png);
    if (!info) { png_destroy_read_struct(&png, NULL, NULL); fclose(fp); return 0; }

    png_bytep *rows = NULL;
    uint8_t *buf = NULL;
    if (setjmp(png_jmpbuf(png))) {
        free(rows);
        free(buf);
        png_destroy_read_struct(&png, &info, NULL);
        fclose(fp);
        return 0;
    }

    png_init_io(png, fp);
    png_read_info(png, info);

    uint32_t w = png_get_image_width(png, info);
    uint32_t h = png_get_image_height(png, info);
    int color = png_get_color_type(png, info);
    int depth = png_get_bit_depth(png, info);
    if (!w || !h || w > 4096 || h > 4096) {
        png_destroy_read_struct(&png, &info, NULL);
        fclose(fp);
        return 0;
    }

    if (depth == 16) png_set_strip_16(png);
    if (color == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png);
    if (color == PNG_COLOR_TYPE_GRAY && depth < 8) png_set_expand_gray_1_2_4_to_8(png);
    if (png_get_valid(png, info, PNG_INFO_tRNS)) png_set_tRNS_to_alpha(png);
    if (color == PNG_COLOR_TYPE_RGB || color == PNG_COLOR_TYPE_GRAY || color == PNG_COLOR_TYPE_PALETTE)
        png_set_filler(png, 0xFF, PNG_FILLER_AFTER);
    if (color == PNG_COLOR_TYPE_GRAY || color == PNG_COLOR_TYPE_GRAY_ALPHA)
        png_set_gray_to_rgb(png);
    png_read_update_info(png, info);

    size_t sz = (size_t)w * h * 4u;
    buf = (uint8_t *)malloc(sz);
    rows = (png_bytep *)malloc(sizeof(png_bytep) * h);
    if (!buf || !rows) {
        free(rows);
        free(buf);
        png_destroy_read_struct(&png, &info, NULL);
        fclose(fp);
        return 0;
    }
    for (uint32_t y = 0; y < h; y++)
        rows[y] = buf + (size_t)y * w * 4u;

    png_read_image(png, rows);
    png_read_end(png, NULL);
    free(rows);
    png_destroy_read_struct(&png, &info, NULL);
    fclose(fp);

    out->format = NV2A_HDTEX_FMT_RGBA8;
    out->width = w;
    out->height = h;
    out->mip_count = 1;
    out->data = buf;
    out->data_size = sz;
    return 1;
}

int nv2a_hdtex_load_path(const char *path, Nv2aHdTexImage *out)
{
    memset(out, 0, sizeof *out);
    if (!path || !*path)
        return 0;
    size_t len = strlen(path);
    int ok = load_dds_from_archives(path, out);
    if (!ok) {
        if (len > 4 && strcasecmp(path + len - 4, ".dds") == 0) {
            ok = load_dds(path, out);
        } else if (len > 4 && strcasecmp(path + len - 4, ".png") == 0) {
            /* Prefer pre-converted .dds sibling lazily at load time */
            char dds_path[768];
            if (len < sizeof(dds_path)) {
                memcpy(dds_path, path, len - 4);
                strcpy(dds_path + len - 4, ".dds");
                ok = load_dds(dds_path, out);
            }
            if (!ok)
                ok = load_png(path, out);
        }
    }
    return ok;
}

int nv2a_hdtex_load(const uint8_t hash[32], Nv2aHdTexImage *out)
{
    memset(out, 0, sizeof *out);
    const char *path = table_find(hash);
    if (!path) {
        s_misses++;
        return 0;
    }
    int ok = nv2a_hdtex_load_path(path, out);
    if (ok) {
        s_hits++;
        record_pack_hit(path);
        if (strstr(path, "hd-fighters")) {
            static uint32_t s_flog = 0;
            if (s_flog < 16) {
                s_flog++;
                fprintf(stderr, "[hdtex] FIGHTER HIT #%u: %ux%u mips=%u fmt=%d (%s)\n",
                        s_flog, out->width, out->height, out->mip_count, (int)out->format, path);
            }
        }
    } else {
        s_misses++;
    }
    return ok;
}

void nv2a_hdtex_free_image(Nv2aHdTexImage *img)
{
    if (!img)
        return;
    free(img->alloc_ptr ? img->alloc_ptr : img->data);
    memset(img, 0, sizeof *img);
}
