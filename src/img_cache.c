#include "img_cache.h"
#include "SDL_image.h"
#include "physfs.h"
#include "physfsrwops.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>

#define IMG_CACHE_DEFAULT_MB 192
#define IMG_CACHE_BUCKETS 1024

typedef struct ImgCacheEntry {
    char *path;
    uint64_t real_dir_hash;
    int64_t mod_time;
    int w, h;
    uint8_t *rgba;
    size_t bytes;
    struct ImgCacheEntry *hash_next;
    struct ImgCacheEntry *lru_prev;
    struct ImgCacheEntry *lru_next;
} ImgCacheEntry;

static SDL_mutex *s_lock = NULL;
static bool s_inited = false;
static size_t s_budget_bytes = 0;
static size_t s_used_bytes = 0;
static int s_entries = 0;
static ImgCacheEntry *s_buckets[IMG_CACHE_BUCKETS];
static ImgCacheEntry *s_lru_head = NULL; /* MRU */
static ImgCacheEntry *s_lru_tail = NULL; /* LRU */

static unsigned long long s_hits = 0;
static unsigned long long s_misses = 0;
static unsigned long long s_evictions = 0;
static unsigned long long s_prewarmed = 0;

static SDL_Thread *s_prewarm_thread = NULL;
static SDL_atomic_t s_stop_prewarm;
static bool s_prewarm_started = false;
static bool s_prewarm_enabled = true;

static uint64_t fnv1a_64(const char *s) {
    uint64_t h = 14695981039346656037ULL;
    if (!s) return h;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        h ^= (uint64_t)*p;
        h *= 1099511628211ULL;
    }
    return h;
}

static void img_cache_init_locked(void) {
    if (s_inited) return;
    s_inited = true;
    int mb = IMG_CACHE_DEFAULT_MB;
    const char *env_mb = getenv("TE4_IMG_CACHE_MB");
    if (env_mb && env_mb[0]) {
        int v = atoi(env_mb);
        if (v >= 0 && v <= 2048) mb = v;
    }
    s_budget_bytes = (size_t)mb * 1024u * 1024u;
    const char *env_pw = getenv("TE4_IMG_PREWARM");
    if (env_pw && strcmp(env_pw, "0") == 0) {
        s_prewarm_enabled = false;
    }
    SDL_AtomicSet(&s_stop_prewarm, 0);
}

static void ensure_lock(void) {
    if (!s_lock) {
        s_lock = SDL_CreateMutex();
    }
}

void te4_img_cache_init(void) {
    ensure_lock();
    SDL_mutexP(s_lock);
    img_cache_init_locked();
    SDL_mutexV(s_lock);
}

static bool is_cacheable_path(const char *path) {
    if (!path) return false;
    if (strncmp(path, "/data/", 6) == 0) return true;
    if (strncmp(path, "/data-", 6) == 0) return true;
    return false;
}

static void lru_remove(ImgCacheEntry *e) {
    if (e->lru_prev) e->lru_prev->lru_next = e->lru_next;
    else if (s_lru_head == e) s_lru_head = e->lru_next;
    if (e->lru_next) e->lru_next->lru_prev = e->lru_prev;
    else if (s_lru_tail == e) s_lru_tail = e->lru_prev;
    e->lru_prev = e->lru_next = NULL;
}

static void lru_push_front(ImgCacheEntry *e) {
    e->lru_prev = NULL;
    e->lru_next = s_lru_head;
    if (s_lru_head) s_lru_head->lru_prev = e;
    s_lru_head = e;
    if (!s_lru_tail) s_lru_tail = e;
}

static void hash_remove(ImgCacheEntry *e) {
    uint32_t idx = (uint32_t)(fnv1a_64(e->path) % IMG_CACHE_BUCKETS);
    ImgCacheEntry **pp = &s_buckets[idx];
    while (*pp) {
        if (*pp == e) {
            *pp = e->hash_next;
            e->hash_next = NULL;
            return;
        }
        pp = &(*pp)->hash_next;
    }
}

static void evict_one_locked(void) {
    ImgCacheEntry *v = s_lru_tail;
    if (!v) return;
    lru_remove(v);
    hash_remove(v);
    s_used_bytes -= v->bytes;
    s_entries--;
    s_evictions++;
    free(v->path);
    free(v->rgba);
    free(v);
}

static ImgCacheEntry *find_entry_locked(const char *path, uint64_t rdh, int64_t mtime) {
    uint32_t idx = (uint32_t)(fnv1a_64(path) % IMG_CACHE_BUCKETS);
    for (ImgCacheEntry *e = s_buckets[idx]; e; e = e->hash_next) {
        if (e->real_dir_hash == rdh && e->mod_time == mtime && strcmp(e->path, path) == 0) {
            return e;
        }
    }
    return NULL;
}

static bool get_file_key(const char *path, uint64_t *out_rdh, int64_t *out_mtime) {
    const char *rdir = PHYSFS_getRealDir(path);
    if (!rdir) return false;
    PHYSFS_sint64 mt = PHYSFS_getLastModTime(path);
    *out_rdh = fnv1a_64(rdir);
    *out_mtime = (int64_t)mt;
    return true;
}

static SDL_Surface *make_surface_from_rgba(int w, int h, const uint8_t *rgba) {
    SDL_Surface *surf = SDL_CreateRGBSurfaceWithFormat(0, w, h, 32, SDL_PIXELFORMAT_ABGR8888);
    if (!surf) return NULL;
    size_t row = (size_t)w * 4u;
    if (surf->pitch == (int)row) {
        memcpy(surf->pixels, rgba, row * (size_t)h);
    } else {
        for (int y = 0; y < h; y++) {
            memcpy((uint8_t *)surf->pixels + (size_t)y * (size_t)surf->pitch,
                   rgba + (size_t)y * row, row);
        }
    }
    return surf;
}

static void store_entry(const char *path, uint64_t rdh, int64_t mtime, SDL_Surface *rgba_surf, bool from_prewarm) {
    size_t row = (size_t)rgba_surf->w * 4u;
    size_t bytes = row * (size_t)rgba_surf->h;
    if (s_budget_bytes == 0 || bytes == 0 || bytes > s_budget_bytes / 4u) return;

    uint8_t *buf = (uint8_t *)malloc(bytes);
    if (!buf) return;
    if (rgba_surf->pitch == (int)row) {
        memcpy(buf, rgba_surf->pixels, bytes);
    } else {
        for (int y = 0; y < rgba_surf->h; y++) {
            memcpy(buf + (size_t)y * row,
                   (const uint8_t *)rgba_surf->pixels + (size_t)y * (size_t)rgba_surf->pitch,
                   row);
        }
    }

    char *pdup = strdup(path);
    if (!pdup) { free(buf); return; }

    ImgCacheEntry *e = (ImgCacheEntry *)calloc(1, sizeof(ImgCacheEntry));
    if (!e) { free(pdup); free(buf); return; }
    e->path = pdup;
    e->real_dir_hash = rdh;
    e->mod_time = mtime;
    e->w = rgba_surf->w;
    e->h = rgba_surf->h;
    e->rgba = buf;
    e->bytes = bytes;

    SDL_mutexP(s_lock);
    ImgCacheEntry *existing = find_entry_locked(path, rdh, mtime);
    if (existing) {
        SDL_mutexV(s_lock);
        free(e->path);
        free(e->rgba);
        free(e);
        return;
    }
    while (s_used_bytes + bytes > s_budget_bytes && s_lru_tail) {
        evict_one_locked();
    }
    uint32_t idx = (uint32_t)(fnv1a_64(e->path) % IMG_CACHE_BUCKETS);
    e->hash_next = s_buckets[idx];
    s_buckets[idx] = e;
    lru_push_front(e);
    s_used_bytes += bytes;
    s_entries++;
    if (from_prewarm) s_prewarmed++;
    SDL_mutexV(s_lock);
}

static bool has_png_ext(const char *name) {
    size_t len = strlen(name);
    if (len < 4) return false;
    const char *ext = name + len - 4;
    return (ext[0] == '.' &&
            (ext[1] == 'p' || ext[1] == 'P') &&
            (ext[2] == 'n' || ext[2] == 'N') &&
            (ext[3] == 'g' || ext[3] == 'G'));
}

static void prewarm_dir(const char *dir, int *decoded_counter, size_t limit_bytes) {
    if (SDL_AtomicGet(&s_stop_prewarm)) return;
    char **files = PHYSFS_enumerateFiles(dir);
    if (!files) return;

    for (char **i = files; *i != NULL; i++) {
        if (SDL_AtomicGet(&s_stop_prewarm)) break;
        SDL_mutexP(s_lock);
        size_t cur = s_used_bytes;
        SDL_mutexV(s_lock);
        if (cur >= limit_bytes) break;

        size_t plen = strlen(dir) + 1 + strlen(*i) + 1;
        char *full = (char *)malloc(plen);
        if (!full) break;
        snprintf(full, plen, "%s/%s", dir, *i);

        if (PHYSFS_isDirectory(full)) {
            prewarm_dir(full, decoded_counter, limit_bytes);
        } else if (has_png_ext(*i)) {
            uint64_t rdh = 0;
            int64_t flen = 0;
            if (get_file_key(full, &rdh, &flen)) {
                SDL_mutexP(s_lock);
                bool exists = (find_entry_locked(full, rdh, flen) != NULL);
                SDL_mutexV(s_lock);
                if (!exists) {
                    SDL_RWops *rw = PHYSFSRWOPS_openRead(full);
                    if (rw) {
                        SDL_Surface *raw = IMG_Load_RW(rw, 1);
                        if (raw) {
                            SDL_Surface *norm = raw;
                            if (raw->format->format != SDL_PIXELFORMAT_ABGR8888) {
                                norm = SDL_ConvertSurfaceFormat(raw, SDL_PIXELFORMAT_ABGR8888, 0);
                            }
                            if (norm) {
                                store_entry(full, rdh, flen, norm, true);
                                if (norm != raw) SDL_FreeSurface(norm);
                            }
                            SDL_FreeSurface(raw);
                        }
                    }
                    (*decoded_counter)++;
                    if ((*decoded_counter & 3) == 0) {
                        SDL_Delay(1);
                    }
                }
            }
        }
        free(full);
    }

    PHYSFS_freeList(files);
}

static int prewarm_thread_fn(void *data) {
    (void)data;
    SDL_SetThreadPriority(SDL_THREAD_PRIORITY_LOW);
    static const char *dirs[] = {
        "/data/gfx/shockbolt/terrain",
        "/data/gfx/shockbolt/npc",
        "/data/gfx/shockbolt/object",
        "/data/gfx/shockbolt/talents",
        "/data/gfx/shockbolt/effects",
        NULL
    };
    SDL_mutexP(s_lock);
    size_t limit = (s_budget_bytes * 3u) / 4u;
    SDL_mutexV(s_lock);

    int decoded = 0;
    for (int d = 0; dirs[d] && !SDL_AtomicGet(&s_stop_prewarm); d++) {
        SDL_mutexP(s_lock);
        size_t cur = s_used_bytes;
        SDL_mutexV(s_lock);
        if (cur >= limit) break;
        if (PHYSFS_exists(dirs[d]) && PHYSFS_isDirectory(dirs[d])) {
            prewarm_dir(dirs[d], &decoded, limit);
        }
    }
    return 0;
}

static void maybe_start_prewarm(const char *path) {
    if (s_prewarm_started || !s_prewarm_enabled || s_budget_bytes == 0) return;
    if (strncmp(path, "/data/gfx/", 10) != 0) return;
    s_prewarm_started = true;
    SDL_AtomicSet(&s_stop_prewarm, 0);
    s_prewarm_thread = SDL_CreateThread(prewarm_thread_fn, "img_prewarm", NULL);
}

SDL_Surface *te4_img_cache_load(const char *path) {
    if (!path) return NULL;
    ensure_lock();
    SDL_mutexP(s_lock);
    img_cache_init_locked();
    size_t budget = s_budget_bytes;
    SDL_mutexV(s_lock);

    if (budget == 0 || !is_cacheable_path(path)) {
        SDL_RWops *rw = PHYSFSRWOPS_openRead(path);
        return rw ? IMG_Load_RW(rw, 1) : NULL;
    }

    maybe_start_prewarm(path);

    uint64_t rdh = 0;
    int64_t flen = 0;
    bool have_key = get_file_key(path, &rdh, &flen);
    if (have_key) {
        SDL_mutexP(s_lock);
        ImgCacheEntry *e = find_entry_locked(path, rdh, flen);
        if (e) {
            lru_remove(e);
            lru_push_front(e);
            s_hits++;
            SDL_Surface *out = make_surface_from_rgba(e->w, e->h, e->rgba);
            SDL_mutexV(s_lock);
            return out;
        }
        s_misses++;
        SDL_mutexV(s_lock);
    }

    SDL_RWops *rw = PHYSFSRWOPS_openRead(path);
    if (!rw) return NULL;
    SDL_Surface *raw = IMG_Load_RW(rw, 1);
    if (!raw) return NULL;

    if (have_key) {
        SDL_Surface *norm = raw;
        if (raw->format->format != SDL_PIXELFORMAT_ABGR8888) {
            norm = SDL_ConvertSurfaceFormat(raw, SDL_PIXELFORMAT_ABGR8888, 0);
        }
        if (norm) {
            store_entry(path, rdh, flen, norm, false);
            if (norm != raw) {
                SDL_FreeSurface(raw);
                return norm;
            }
        }
    }
    return raw;
}

void te4_img_cache_stop_prewarm(void) {
    if (!s_lock) return;
    SDL_AtomicSet(&s_stop_prewarm, 1);
    if (s_prewarm_thread) {
        int status = 0;
        SDL_WaitThread(s_prewarm_thread, &status);
        s_prewarm_thread = NULL;
    }
    s_prewarm_started = false;
}

void te4_img_cache_clear(void) {
    if (!s_lock) return;
    SDL_mutexP(s_lock);
    for (int i = 0; i < IMG_CACHE_BUCKETS; i++) {
        ImgCacheEntry *e = s_buckets[i];
        while (e) {
            ImgCacheEntry *n = e->hash_next;
            free(e->path);
            free(e->rgba);
            free(e);
            e = n;
        }
        s_buckets[i] = NULL;
    }
    s_lru_head = s_lru_tail = NULL;
    s_used_bytes = 0;
    s_entries = 0;
    SDL_mutexV(s_lock);
}

void te4_img_cache_dump_stats(void) {
    if (!s_lock) return;
    SDL_mutexP(s_lock);
    printf("[IMG_CACHE] hits=%llu misses=%llu evictions=%llu entries=%d used_mb=%.1f prewarmed=%llu\n",
           s_hits, s_misses, s_evictions, s_entries,
           (double)s_used_bytes / (1024.0 * 1024.0), s_prewarmed);
    SDL_mutexV(s_lock);
}
