#include "bc_cache.h"
#include "lauxlib.h"
#include "physfs.h"
#include "SDL.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>

#define BC_CACHE_DEFAULT_MB 32
#define BC_CACHE_BUCKETS 1024
#define BC_MIN_SRC_BYTES 256u
#define BC_MAX_SRC_BYTES (2u * 1024u * 1024u)

typedef struct BcCacheEntry {
    char *filename;
    size_t src_len;
    uint64_t src_hash;
    uint8_t *bc;
    size_t bc_len;
    struct BcCacheEntry *hash_next;
    struct BcCacheEntry *lru_prev;
    struct BcCacheEntry *lru_next;
} BcCacheEntry;

static SDL_mutex *s_lock = NULL;
static bool s_inited = false;
static size_t s_budget_bytes = 0;
static size_t s_used_bytes = 0;
static int s_entries = 0;
static BcCacheEntry *s_buckets[BC_CACHE_BUCKETS];
static BcCacheEntry *s_lru_head = NULL;
static BcCacheEntry *s_lru_tail = NULL;

static unsigned long long s_hits = 0;
static unsigned long long s_misses = 0;
static unsigned long long s_evictions = 0;

static uint64_t fnv1a_bytes(const void *data, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    const unsigned char *p = (const unsigned char *)data;
    for (size_t i = 0; i < len; i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static uint64_t fnv1a_str(const char *s) {
    return fnv1a_bytes(s, s ? strlen(s) : 0);
}

static void bc_init_locked(void) {
    if (s_inited) return;
    s_inited = true;
    int mb = BC_CACHE_DEFAULT_MB;
    const char *env_mb = getenv("TE4_BC_CACHE_MB");
    if (env_mb && env_mb[0]) {
        int v = atoi(env_mb);
        if (v >= 0 && v <= 512) mb = v;
    }
    s_budget_bytes = (size_t)mb * 1024u * 1024u;
}

static void ensure_lock(void) {
    if (!s_lock) s_lock = SDL_CreateMutex();
}

void te4_bc_cache_init(void) {
    ensure_lock();
    SDL_mutexP(s_lock);
    bc_init_locked();
    SDL_mutexV(s_lock);
}

static void lru_remove(BcCacheEntry *e) {
    if (e->lru_prev) e->lru_prev->lru_next = e->lru_next;
    else if (s_lru_head == e) s_lru_head = e->lru_next;
    if (e->lru_next) e->lru_next->lru_prev = e->lru_prev;
    else if (s_lru_tail == e) s_lru_tail = e->lru_prev;
    e->lru_prev = e->lru_next = NULL;
}

static void lru_push_front(BcCacheEntry *e) {
    e->lru_prev = NULL;
    e->lru_next = s_lru_head;
    if (s_lru_head) s_lru_head->lru_prev = e;
    s_lru_head = e;
    if (!s_lru_tail) s_lru_tail = e;
}

static void hash_remove(BcCacheEntry *e) {
    uint32_t idx = (uint32_t)(fnv1a_str(e->filename) % BC_CACHE_BUCKETS);
    BcCacheEntry **pp = &s_buckets[idx];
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
    BcCacheEntry *v = s_lru_tail;
    if (!v) return;
    lru_remove(v);
    hash_remove(v);
    s_used_bytes -= v->bc_len;
    s_entries--;
    s_evictions++;
    free(v->filename);
    free(v->bc);
    free(v);
}

static BcCacheEntry *find_entry_locked(const char *filename, size_t src_len, uint64_t src_hash) {
    uint32_t idx = (uint32_t)(fnv1a_str(filename) % BC_CACHE_BUCKETS);
    for (BcCacheEntry *e = s_buckets[idx]; e; e = e->hash_next) {
        if (e->src_len == src_len && e->src_hash == src_hash && strcmp(e->filename, filename) == 0) {
            return e;
        }
    }
    return NULL;
}

typedef struct {
    uint8_t *data;
    size_t len;
    size_t cap;
    bool oom;
} BcDumpBuf;

static int bc_dump_writer(lua_State *L, const void *p, size_t sz, void *ud) {
    (void)L;
    BcDumpBuf *b = (BcDumpBuf *)ud;
    if (b->oom) return 1;
    if (b->len + sz > b->cap) {
        size_t ncap = b->cap ? b->cap * 2 : 4096;
        while (ncap < b->len + sz) ncap *= 2;
        uint8_t *nd = (uint8_t *)realloc(b->data, ncap);
        if (!nd) { b->oom = true; return 1; }
        b->data = nd;
        b->cap = ncap;
    }
    memcpy(b->data + b->len, p, sz);
    b->len += sz;
    return 0;
}

static uint8_t *read_physfs_all(PHYSFS_File *fp, size_t *out_len) {
    PHYSFS_sint64 flen = PHYSFS_fileLength(fp);
    if (flen >= 0) {
        size_t cap = (size_t)flen;
        uint8_t *buf = (uint8_t *)malloc(cap > 0 ? cap : 1);
        if (!buf) return NULL;
        size_t got = 0;
        while (got < cap) {
            PHYSFS_sint64 r = PHYSFS_read(fp, buf + got, 1, (PHYSFS_uint32)(cap - got));
            if (r <= 0) break;
            got += (size_t)r;
        }
        *out_len = got;
        return buf;
    }
    size_t cap = 32768, len = 0;
    uint8_t *buf = (uint8_t *)malloc(cap);
    if (!buf) return NULL;
    while (!PHYSFS_eof(fp)) {
        if (len + 16384 > cap) {
            size_t ncap = cap * 2;
            uint8_t *nb = (uint8_t *)realloc(buf, ncap);
            if (!nb) { free(buf); return NULL; }
            buf = nb;
            cap = ncap;
        }
        PHYSFS_sint64 r = PHYSFS_read(fp, buf + len, 1, (PHYSFS_uint32)(cap - len));
        if (r <= 0) break;
        len += (size_t)r;
    }
    *out_len = len;
    return buf;
}

int te4_physfs_loadfilex(lua_State *L, const char *filename, const char *mode) {
    if (!filename) {
        lua_pushliteral(L, "stdin loading not supported");
        return LUA_ERRFILE;
    }
    PHYSFS_File *fp = PHYSFS_openRead(filename);
    if (!fp) {
        lua_pushfstring(L, "cannot open %s: %s", filename, PHYSFS_getLastError());
        return LUA_ERRFILE;
    }

    size_t src_len = 0;
    uint8_t *src = read_physfs_all(fp, &src_len);
    PHYSFS_close(fp);
    if (!src) {
        lua_pushfstring(L, "out of memory reading %s", filename);
        return LUA_ERRMEM;
    }

    const char *chunkname = lua_pushfstring(L, "@%s", filename);

    ensure_lock();
    SDL_mutexP(s_lock);
    bc_init_locked();
    size_t budget = s_budget_bytes;
    SDL_mutexV(s_lock);

    bool text_ok = (!mode || strchr(mode, 't') != NULL);
    bool cacheable = (budget > 0 &&
                      text_ok &&
                      src_len >= BC_MIN_SRC_BYTES &&
                      src_len <= BC_MAX_SRC_BYTES &&
                      src[0] != 0x1b);

    uint64_t src_hash = 0;
    if (cacheable) {
        src_hash = fnv1a_bytes(src, src_len);
        uint8_t *bc_copy = NULL;
        size_t bc_len = 0;

        SDL_mutexP(s_lock);
        BcCacheEntry *e = find_entry_locked(filename, src_len, src_hash);
        if (e) {
            lru_remove(e);
            lru_push_front(e);
            bc_len = e->bc_len;
            bc_copy = (uint8_t *)malloc(bc_len);
            if (bc_copy) {
                memcpy(bc_copy, e->bc, bc_len);
                s_hits++;
            }
        } else {
            s_misses++;
        }
        SDL_mutexV(s_lock);

        if (bc_copy) {
            free(src);
            int st = luaL_loadbufferx(L, (const char *)bc_copy, bc_len, chunkname, "b");
            free(bc_copy);
            lua_remove(L, -2); /* remove chunkname */
            return st;
        }
    }

    int status = luaL_loadbufferx(L, (const char *)src, src_len, chunkname, mode);
    free(src);

    if (status == 0 && cacheable) {
        BcDumpBuf db = {0};
        if (lua_dump(L, bc_dump_writer, &db) == 0 && !db.oom && db.len > 0 && db.len <= budget / 4u) {
            char *fdup = strdup(filename);
            BcCacheEntry *e = (BcCacheEntry *)calloc(1, sizeof(BcCacheEntry));
            if (fdup && e) {
                e->filename = fdup;
                e->src_len = src_len;
                e->src_hash = src_hash;
                e->bc = db.data;
                e->bc_len = db.len;
                db.data = NULL;

                SDL_mutexP(s_lock);
                if (!find_entry_locked(filename, src_len, src_hash)) {
                    while (s_used_bytes + e->bc_len > s_budget_bytes && s_lru_tail) {
                        evict_one_locked();
                    }
                    uint32_t idx = (uint32_t)(fnv1a_str(e->filename) % BC_CACHE_BUCKETS);
                    e->hash_next = s_buckets[idx];
                    s_buckets[idx] = e;
                    lru_push_front(e);
                    s_used_bytes += e->bc_len;
                    s_entries++;
                    e = NULL;
                }
                SDL_mutexV(s_lock);
                if (e) {
                    free(e->filename);
                    free(e->bc);
                    free(e);
                }
            } else {
                free(fdup);
                free(e);
            }
        }
        free(db.data);
    }

    lua_remove(L, -2); /* remove chunkname */
    return status;
}

void te4_bc_cache_clear(void) {
    if (!s_lock) return;
    SDL_mutexP(s_lock);
    for (int i = 0; i < BC_CACHE_BUCKETS; i++) {
        BcCacheEntry *e = s_buckets[i];
        while (e) {
            BcCacheEntry *n = e->hash_next;
            free(e->filename);
            free(e->bc);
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

void te4_bc_cache_dump_stats(void) {
    if (!s_lock) return;
    SDL_mutexP(s_lock);
    printf("[BC_CACHE] hits=%llu misses=%llu evictions=%llu entries=%d used_mb=%.2f\n",
           s_hits, s_misses, s_evictions, s_entries,
           (double)s_used_bytes / (1024.0 * 1024.0));
    SDL_mutexV(s_lock);
}
