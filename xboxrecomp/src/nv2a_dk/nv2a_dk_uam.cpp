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
constexpr uint32_t kCacheVersion  = 1;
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

    char magic[4];
    uint32_t ver = 0, flags = 0;
    if (std::fread(magic, 1, 4, fp) != 4 ||
        std::memcmp(magic, kCacheMagic, 4) != 0 ||
        std::fread(&ver, 4, 1, fp) != 1 || ver != kCacheVersion ||
        std::fread(&flags, 4, 1, fp) != 1 || flags != kDefaultBanjoFlags) {
        std::fprintf(stderr, "[nv2a_dk] shader cache %s incompatible or corrupt; rebuilding\n", path);
        std::fclose(fp);
        return;
    }

    size_t loaded = 0;
    while (true) {
        uint64_t key = 0;
        uint32_t stage = 0, size = 0;
        if (std::fread(&key, 8, 1, fp) != 1)
            break;
        if (std::fread(&stage, 4, 1, fp) != 1 ||
            std::fread(&size, 4, 1, fp) != 1 ||
            size < 64 || size > 16u * 1024u * 1024u) {
            break;
        }
        std::vector<uint8_t> buf(size);
        if (std::fread(buf.data(), 1, size, fp) != size)
            break;
        if (std::memcmp(buf.data(), "DKSH", 4) != 0)
            continue;
        g_cache[key] = CacheEntry{stage, std::move(buf)};
        loaded++;
    }
    std::fclose(fp);
    std::fprintf(stderr, "[nv2a_dk] loaded %zu cached DKSH shaders from %s\n", loaded, path);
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
        if (!g_cache_fp)
            return;
        if (need_header) {
            std::fwrite(kCacheMagic, 1, 4, g_cache_fp);
            std::fwrite(&kCacheVersion, 4, 1, g_cache_fp);
            std::fwrite(&kDefaultBanjoFlags, 4, 1, g_cache_fp);
        }
    }
    uint32_t size = static_cast<uint32_t>(dksh.size());
    std::fwrite(&key, 8, 1, g_cache_fp);
    std::fwrite(&stage, 4, 1, g_cache_fp);
    std::fwrite(&size, 4, 1, g_cache_fp);
    std::fwrite(dksh.data(), 1, size, g_cache_fp);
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
    if ((g_compiled_count & 31) == 0 && g_cache_fp)
        std::fflush(g_cache_fp);
    return 1;
}

extern "C" void nv2a_dk_uam_flush_cache(void) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_cache_fp)
        std::fflush(g_cache_fp);
}
