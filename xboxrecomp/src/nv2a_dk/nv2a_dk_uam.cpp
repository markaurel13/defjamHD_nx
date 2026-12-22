/*
 * nv2a_dk_uam.cpp -- Dedicated-stack compile thread & persistent DKSH cache
 * wrapping vendored patched uam (19 patches from renut_nx_ultimate_base).
 *
 * Cache format (version 1):
 *   char magic[4] = "DJDK"
 *   uint32_t version = 1
 *   uint32_t flags   = banjo_flags (so a patch change invalidates safely)
 *   Repeated records:
 *     uint64_t key
 *     uint32_t stage
 *     uint32_t size
 *     uint8_t  dksh[size]
 */
#include "nv2a_dk_uam.h"

#include "uam_api.h"

#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#if defined(__SWITCH__)
#include <switch.h>
#include <malloc.h>
#else
#include <thread>
#endif

namespace {

constexpr char     kCacheMagic[4] = {'D', 'J', 'D', 'K'};
constexpr uint32_t kCacheVersion  = 2;
constexpr unsigned kDefaultBanjoFlags = 31u; /* PRMT + SSBO fold + shift dist + interp cache + per-FS heuristic */
constexpr size_t   kWorkerStackSize   = 8u * 1024u * 1024u;

struct CacheEntry {
    uint32_t stage = 0;
    std::vector<uint8_t> dksh;
};

struct CompileJob {
    uint64_t key = 0;
    int stage = 0;
    const char *glsl = nullptr;
    bool ok = false;
    bool done = false;
    std::vector<uint8_t> dksh;
    std::string log;
};

std::mutex g_mu;
std::condition_variable g_cv_job;
std::condition_variable g_cv_done;
bool g_initialized = false;
bool g_stop = false;
CompileJob *g_pending = nullptr;

std::string g_cache_path;
std::unordered_map<uint64_t, CacheEntry> g_cache;
FILE *g_cache_fp = nullptr;
size_t g_compiled_count = 0;
size_t g_cache_hits = 0;

#if defined(__SWITCH__)
Thread g_worker_thread;
void *g_worker_stack = nullptr;
#else
std::thread g_worker_thread;
#endif

void load_cache_locked(const char *path) {
    g_cache.clear();
    if (!path || !*path)
        return;
    FILE *fp = std::fopen(path, "rb");
    if (!fp)
        return;

    std::fseek(fp, 0, SEEK_END);
    long file_size = std::ftell(fp);
    std::fseek(fp, 0, SEEK_SET);

    char magic[4];
    uint32_t ver = 0, flags = 0;
    if (std::fread(magic, 1, 4, fp) != 4 ||
        std::memcmp(magic, kCacheMagic, 4) != 0 ||
        std::fread(&ver, 4, 1, fp) != 1 || ver != kCacheVersion ||
        std::fread(&flags, 4, 1, fp) != 1 || flags != kDefaultBanjoFlags) {
        std::fprintf(stderr, "[nv2a_dk] shader cache %s incompatible or corrupt (size=%ld ver=%u flags=%u); rebuilding\n",
                     path, file_size, ver, flags);
        std::fclose(fp);
        return;
    }

    size_t loaded = 0;
    size_t rec = 0;
    bool corrupt = false;
    long corrupt_off = file_size;
    while (true) {
        long off = std::ftell(fp);
        uint64_t key = 0;
        uint32_t stage = 0, size = 0;
        size_t rk = std::fread(&key, 8, 1, fp);
        if (rk != 1) {
            if (off != file_size) {
                std::fprintf(stderr, "[nv2a_dk] cache stop at rec=%zu off=%ld/%ld reason=key_short(%zu)\n",
                             rec, off, file_size, rk);
                corrupt = true;
                corrupt_off = off;
            }
            break;
        }
        size_t rst = std::fread(&stage, 4, 1, fp);
        size_t rsz = std::fread(&size, 4, 1, fp);
        if (rst != 1 || rsz != 1 || size < 64 || size > 16u * 1024u * 1024u) {
            std::fprintf(stderr, "[nv2a_dk] cache stop at rec=%zu off=%ld/%ld key=%016llx reason=bad_hdr(rst=%zu rsz=%zu stage=%u size=%u)\n",
                         rec, off, file_size, (unsigned long long)key, rst, rsz, stage, size);
            corrupt = true;
            corrupt_off = off;
            break;
        }
        std::vector<uint8_t> buf(size);
        size_t rb = std::fread(buf.data(), 1, size, fp);
        if (rb != size) {
            std::fprintf(stderr, "[nv2a_dk] cache stop at rec=%zu off=%ld/%ld key=%016llx reason=body_short(%zu/%u)\n",
                         rec, off, file_size, (unsigned long long)key, rb, size);
            corrupt = true;
            corrupt_off = off;
            break;
        }
        rec++;
        if (std::memcmp(buf.data(), "DKSH", 4) != 0) {
            std::fprintf(stderr, "[nv2a_dk] cache skip rec=%zu off=%ld key=%016llx reason=bad_magic(%02x%02x%02x%02x)\n",
                         rec - 1, off, (unsigned long long)key,
                         buf[0], buf[1], buf[2], buf[3]);
            corrupt = true;
            continue;
        }
        g_cache[key] = CacheEntry{stage, std::move(buf)};
        loaded++;
    }
    std::fclose(fp);
    std::fprintf(stderr, "[nv2a_dk] loaded %zu cached DKSH shaders from %s (file_size=%ld)\n",
                 loaded, path, file_size);

    if (corrupt) {
        FILE *out = std::fopen(path, "wb");
        if (out) {
            std::fwrite(kCacheMagic, 1, 4, out);
            std::fwrite(&kCacheVersion, 4, 1, out);
            std::fwrite(&kDefaultBanjoFlags, 4, 1, out);
            for (const auto &kv : g_cache) {
                uint64_t k = kv.first;
                uint32_t st = kv.second.stage;
                uint32_t sz = static_cast<uint32_t>(kv.second.dksh.size());
                std::fwrite(&k, 8, 1, out);
                std::fwrite(&st, 4, 1, out);
                std::fwrite(&sz, 4, 1, out);
                std::fwrite(kv.second.dksh.data(), 1, sz, out);
            }
            std::fflush(out);
            long new_size = std::ftell(out);
            std::fclose(out);
            std::fprintf(stderr, "[nv2a_dk] auto-repaired corrupt cache %s: kept %zu valid shaders (%ld -> %ld bytes, corrupt_off=%ld)\n",
                         path, g_cache.size(), file_size, new_size, corrupt_off);
        } else {
            std::fprintf(stderr, "[nv2a_dk] failed to rewrite corrupt cache %s errno=%d\n", path, errno);
        }
    }
}

void append_cache_locked(uint64_t key, uint32_t stage, const std::vector<uint8_t> &dksh) {
    if (g_cache_path.empty() || dksh.empty())
        return;
    if (!g_cache_fp) {
        FILE *test = std::fopen(g_cache_path.c_str(), "rb");
        bool need_header = true;
        if (test) {
            char magic[4];
            uint32_t ver = 0, flags = 0;
            if (std::fread(magic, 1, 4, test) == 4 &&
                std::memcmp(magic, kCacheMagic, 4) == 0 &&
                std::fread(&ver, 4, 1, test) == 1 && ver == kCacheVersion &&
                std::fread(&flags, 4, 1, test) == 1 && flags == kDefaultBanjoFlags) {
                need_header = false;
            }
            std::fclose(test);
        }
        g_cache_fp = std::fopen(g_cache_path.c_str(), need_header ? "wb" : "ab");
        if (!g_cache_fp) {
            std::fprintf(stderr, "[nv2a_dk] cache append fopen(%s, %s) failed errno=%d\n",
                         g_cache_path.c_str(), need_header ? "wb" : "ab", errno);
            return;
        }
        if (need_header) {
            size_t w1 = std::fwrite(kCacheMagic, 1, 4, g_cache_fp);
            size_t w2 = std::fwrite(&kCacheVersion, 4, 1, g_cache_fp);
            size_t w3 = std::fwrite(&kDefaultBanjoFlags, 4, 1, g_cache_fp);
            if (w1 != 4 || w2 != 1 || w3 != 1) {
                std::fprintf(stderr, "[nv2a_dk] cache header write failed errno=%d\n", errno);
                std::fclose(g_cache_fp);
                g_cache_fp = nullptr;
                return;
            }
        }
    }
    uint32_t size = static_cast<uint32_t>(dksh.size());
    size_t wk = std::fwrite(&key, 8, 1, g_cache_fp);
    size_t ws = std::fwrite(&stage, 4, 1, g_cache_fp);
    size_t wz = std::fwrite(&size, 4, 1, g_cache_fp);
    size_t wd = std::fwrite(dksh.data(), 1, size, g_cache_fp);
    int fl = std::fflush(g_cache_fp);
    long pos = std::ftell(g_cache_fp);
    int cl = std::fclose(g_cache_fp);
    g_cache_fp = nullptr;
    if (wk != 1 || ws != 1 || wz != 1 || wd != size || fl != 0 || cl != 0) {
        std::fprintf(stderr, "[nv2a_dk] cache append failed key=%016llx wk=%zu ws=%zu wz=%zu wd=%zu/%u fl=%d cl=%d errno=%d\n",
                     (unsigned long long)key, wk, ws, wz, wd, size, fl, cl, errno);
    } else if (g_compiled_count < 5 || (g_compiled_count % 10) == 0) {
        std::fprintf(stderr, "[nv2a_dk] cache append #%zu key=%016llx stage=%u size=%u pos=%ld\n",
                     g_compiled_count, (unsigned long long)key, stage, size, pos);
    }
}

void worker_main(void *) {
    uam::setBanjoFlags(kDefaultBanjoFlags);
    uam::setBanjoFlags2(0);
    uam::init(true); /* resident frontend: ~20% faster compiles */

    std::unique_lock<std::mutex> lk(g_mu);
    while (true) {
        g_cv_job.wait(lk, [] { return g_stop || g_pending != nullptr; });
        if (g_stop && !g_pending)
            break;
        CompileJob *job = g_pending;
        g_pending = nullptr;
        lk.unlock();

        uam::Stage st = (job->stage == NV2A_UAM_VERTEX) ? uam::Stage::Vertex : uam::Stage::Fragment;
        uam::Result res = uam::compile(st, job->glsl);

        lk.lock();
        job->ok = res.ok;
        job->dksh = std::move(res.dksh);
        job->log = std::move(res.log);
        job->done = true;
        g_cv_done.notify_all();
    }

    uam::shutdown();
}

} /* namespace */

extern "C" int nv2a_dk_uam_init(const char *cache_path) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_initialized)
        return 1;
    g_cache_path = cache_path ? cache_path : "";
    g_stop = false;
    g_pending = nullptr;
    load_cache_locked(cache_path);

#if defined(__SWITCH__)
    g_worker_stack = memalign(0x1000, kWorkerStackSize);
    if (!g_worker_stack) {
        std::fprintf(stderr, "[nv2a_dk] failed to allocate 8 MB uam stack\n");
        return 0;
    }
    Result rc = threadCreate(&g_worker_thread, worker_main, nullptr, g_worker_stack, kWorkerStackSize, 0x2C, -2);
    if (R_FAILED(rc)) {
        std::fprintf(stderr, "[nv2a_dk] threadCreate for uam failed: 0x%x\n", rc);
        std::free(g_worker_stack);
        g_worker_stack = nullptr;
        return 0;
    }
    threadStart(&g_worker_thread);
#else
    g_worker_thread = std::thread(worker_main, nullptr);
#endif
    g_initialized = true;
    return 1;
}

extern "C" void nv2a_dk_uam_shutdown(void) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_initialized)
            return;
        g_stop = true;
        if (g_cache_fp) {
            std::fflush(g_cache_fp);
            std::fclose(g_cache_fp);
            g_cache_fp = nullptr;
        }
        g_cv_job.notify_all();
    }

#if defined(__SWITCH__)
    threadWaitForExit(&g_worker_thread);
    threadClose(&g_worker_thread);
    std::free(g_worker_stack);
    g_worker_stack = nullptr;
#else
    if (g_worker_thread.joinable())
        g_worker_thread.join();
#endif

    std::lock_guard<std::mutex> lk(g_mu);
    std::fprintf(stderr, "[nv2a_dk] uam shutdown: %zu cache hits, %zu compiled\n",
                 g_cache_hits, g_compiled_count);
    g_cache.clear();
    g_initialized = false;
}

extern "C" int nv2a_dk_uam_get_or_compile(uint64_t key, int stage, const char *glsl,
                                          uint8_t **out_dksh, size_t *out_size) {
    if (!out_dksh || !out_size || !glsl)
        return 0;
    *out_dksh = nullptr;
    *out_size = 0;

    std::unique_lock<std::mutex> lk(g_mu);
    if (!g_initialized)
        return 0;

    auto it = g_cache.find(key);
    if (it != g_cache.end() && !it->second.dksh.empty()) {
        size_t sz = it->second.dksh.size();
        uint8_t *copy = static_cast<uint8_t *>(std::malloc(sz));
        if (!copy)
            return 0;
        std::memcpy(copy, it->second.dksh.data(), sz);
        *out_dksh = copy;
        *out_size = sz;
        g_cache_hits++;
        return 1;
    }

    /* Serialize onto the single 8 MB uam worker thread */
    while (g_pending != nullptr)
        g_cv_done.wait(lk);

    CompileJob job;
    job.key = key;
    job.stage = stage;
    job.glsl = glsl;
    g_pending = &job;
    g_cv_job.notify_one();
    g_cv_done.wait(lk, [&job] { return job.done; });

    if (!job.ok || job.dksh.empty()) {
        std::fprintf(stderr, "[nv2a_dk] uam compile failed (stage=%d key=%016llx): %s\n",
                     stage, (unsigned long long)key, job.log.c_str());
        return 0;
    }

    size_t sz = job.dksh.size();
    uint8_t *copy = static_cast<uint8_t *>(std::malloc(sz));
    if (!copy)
        return 0;
    std::memcpy(copy, job.dksh.data(), sz);
    *out_dksh = copy;
    *out_size = sz;

    append_cache_locked(key, static_cast<uint32_t>(stage), job.dksh);
    g_cache[key] = CacheEntry{static_cast<uint32_t>(stage), std::move(job.dksh)};
    g_compiled_count++;
    return 1;
}

extern "C" void nv2a_dk_uam_flush_cache(void) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_cache_fp)
        std::fflush(g_cache_fp);
}

extern "C" int nv2a_dk_uam_has_cached(uint64_t key) {
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_cache.find(key);
    return (it != g_cache.end() && !it->second.dksh.empty()) ? 1 : 0;
}

extern "C" void nv2a_dk_uam_foreach_cached(nv2a_uam_cache_cb cb, void *ctx) {
    if (!cb)
        return;
    struct Item {
        uint64_t key;
        int stage;
        std::vector<uint8_t> dksh;
    };
    std::vector<Item> items;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        items.reserve(g_cache.size());
        for (const auto &kv : g_cache) {
            if (!kv.second.dksh.empty()) {
                items.push_back(Item{kv.first, static_cast<int>(kv.second.stage), kv.second.dksh});
            }
        }
    }
    for (const auto &it : items) {
        cb(it.key, it.stage, it.dksh.data(), it.dksh.size(), ctx);
    }
}
