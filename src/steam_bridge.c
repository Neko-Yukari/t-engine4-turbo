/*
 * T-Engine4 Turbo - Dynamic Runtime Bridge for te4-steam.dll
 *
 * Dynamically loads game-shipped te4-steam.dll on Windows when present,
 * providing drop-in Steam launch, Steam Overlay, achievements, Steam Cloud,
 * and automatic Steam session ticket login without linking any closed-source SDK.
 *
 * Licensed under GNU GPL v3.0.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#ifdef SELFEXE_WINDOWS
#include <windows.h>
#endif

#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
#include "types.h"
#include "physfs.h"
#include "main.h"
#include "tSDL.h"
#include "steam-te4.h"
#include "luasteam.h"

typedef bool        (*fn_steam_init)(void);
typedef bool        (*fn_steam_isinit)(void);
typedef void        (*fn_steam_shutdown)(void);
typedef void        (*fn_steam_callbacks)(void);
typedef uint32_t    (*fn_steam_get_appid)(void);
typedef bool        (*fn_steam_overlay_url)(const char *url);
typedef void        (*fn_steam_screenshot)(const char *file, const char *desc, int w, int h);
typedef void        (*fn_steam_grant_achievement)(const char *name);
typedef bool        (*fn_steam_check_dlc)(uint32_t appid);
typedef bool        (*fn_steam_is_cloud_enabled)(bool for_account);
typedef void        (*fn_steam_cloud_enable)(bool enable);
typedef void        (*fn_steam_cloud_size)(int32_t *total, int32_t *avail);
typedef int32_t     (*fn_steam_time_file)(const char *file);
typedef bool        (*fn_steam_check_file)(const char *file);
typedef bool        (*fn_steam_delete_file)(const char *file);
typedef bool        (*fn_steam_forget_file)(const char *file);
typedef bool        (*fn_steam_write_file)(const char *file, const void *data, int32_t len);
typedef void*       (*fn_steam_read_file)(const char *file, int32_t *len_out);
typedef void        (*fn_steam_free_mem)(void *p);
typedef int32_t     (*fn_steam_count_files)(void);
typedef const char* (*fn_steam_list_file)(int32_t idx);
typedef void        (*fn_token_cb)(void *userdata, const void *ticket, uint32_t len);
typedef bool        (*fn_steam_create_token)(fn_token_cb cb, void *userdata);
typedef void        (*fn_steam_grab_cancel)(void);
typedef void        (*fn_mtx_cb)(void *userdata, uint64_t order_id, bool authorized);
typedef bool        (*fn_steam_wait_mtx)(fn_mtx_cb cb, void *userdata);

static struct {
    bool loaded;
    bool initialized;
#ifdef SELFEXE_WINDOWS
    HMODULE dll;
#endif
    fn_steam_init              init;
    fn_steam_isinit            isinit;
    fn_steam_shutdown          shutdown;
    fn_steam_callbacks         callbacks;
    fn_steam_get_appid         get_appid;
    fn_steam_overlay_url       overlay_url;
    fn_steam_screenshot        screenshot;
    fn_steam_grant_achievement grant_achievement;
    fn_steam_check_dlc         check_dlc;
    fn_steam_is_cloud_enabled  is_cloud_enabled;
    fn_steam_cloud_enable      cloud_enable;
    fn_steam_cloud_size        cloud_size;
    fn_steam_time_file         time_file;
    fn_steam_check_file        check_file;
    fn_steam_delete_file       delete_file;
    fn_steam_forget_file       forget_file;
    fn_steam_write_file        write_file;
    fn_steam_read_file         read_file;
    fn_steam_free_mem          free_mem;
    fn_steam_count_files       count_files;
    fn_steam_list_file         list_file;
    fn_steam_create_token      create_token;
    fn_steam_grab_cancel       grab_cancel;
    fn_steam_wait_mtx          wait_mtx;
} S;

static char g_steam_ns[256] = "";
static lua_State *g_steam_L = NULL;
static int g_ticket_cb_ref = LUA_NOREF;
static int g_mtx_cb_ref = LUA_NOREF;
static uint32_t g_steam_gen = 1;
static SDL_mutex *g_steam_q_mutex = NULL;

typedef enum {
    STEAM_EV_TOKEN = 1,
    STEAM_EV_MTX = 2
} steam_ev_kind_t;

typedef struct {
    steam_ev_kind_t kind;
    uint32_t gen;
    uint64_t order_id;
    bool authorized;
    uint8_t *ticket;
    uint32_t ticket_len;
} steam_ev_t;

#define STEAM_Q_CAP 16
static steam_ev_t g_steam_q[STEAM_Q_CAP];
static int g_steam_q_head = 0;
static int g_steam_q_tail = 0;
static int g_steam_q_count = 0;

static void steam_q_init(void) {
    if (!g_steam_q_mutex) g_steam_q_mutex = SDL_CreateMutex();
}

static void steam_q_push(const steam_ev_t *ev) {
    if (!g_steam_q_mutex) return;
    SDL_LockMutex(g_steam_q_mutex);
    if (g_steam_q_count < STEAM_Q_CAP) {
        g_steam_q[g_steam_q_tail] = *ev;
        g_steam_q_tail = (g_steam_q_tail + 1) % STEAM_Q_CAP;
        g_steam_q_count++;
    } else if (ev->ticket) {
        free(ev->ticket);
    }
    SDL_UnlockMutex(g_steam_q_mutex);
}

static void steam_q_drain(void) {
    if (!g_steam_q_mutex || !g_steam_L) return;
    for (;;) {
        steam_ev_t ev;
        SDL_LockMutex(g_steam_q_mutex);
        if (g_steam_q_count == 0) {
            SDL_UnlockMutex(g_steam_q_mutex);
            break;
        }
        ev = g_steam_q[g_steam_q_head];
        g_steam_q_head = (g_steam_q_head + 1) % STEAM_Q_CAP;
        g_steam_q_count--;
        SDL_UnlockMutex(g_steam_q_mutex);

        if (ev.gen != g_steam_gen) {
            if (ev.ticket) free(ev.ticket);
            continue;
        }
        if (ev.kind == STEAM_EV_TOKEN) {
            if (g_ticket_cb_ref != LUA_NOREF) {
                int ref = g_ticket_cb_ref;
                g_ticket_cb_ref = LUA_NOREF;
                lua_rawgeti(g_steam_L, LUA_REGISTRYINDEX, ref);
                luaL_unref(g_steam_L, LUA_REGISTRYINDEX, ref);
                if (ev.ticket && ev.ticket_len > 0) {
                    lua_pushlstring(g_steam_L, (const char *)ev.ticket, ev.ticket_len);
                } else {
                    lua_pushnil(g_steam_L);
                }
                docall(g_steam_L, 1, 0);
            }
            if (ev.ticket) free(ev.ticket);
        } else if (ev.kind == STEAM_EV_MTX) {
            if (g_mtx_cb_ref != LUA_NOREF) {
                int ref = g_mtx_cb_ref;
                g_mtx_cb_ref = LUA_NOREF;
                lua_rawgeti(g_steam_L, LUA_REGISTRYINDEX, ref);
                luaL_unref(g_steam_L, LUA_REGISTRYINDEX, ref);
                char idbuf[32];
                snprintf(idbuf, sizeof(idbuf), "%llu", (unsigned long long)ev.order_id);
                lua_pushstring(g_steam_L, idbuf);
                lua_pushboolean(g_steam_L, ev.authorized);
                docall(g_steam_L, 2, 0);
            }
        }
    }
}

static void make_cloud_name(const char *file, char *out, size_t outsz) {
    while (*file == '/') file++;
    if (g_steam_ns[0]) {
        snprintf(out, outsz, "%s/%s", g_steam_ns, file);
    } else {
        snprintf(out, outsz, "%s", file);
    }
}

static void load_steam_dll(void) {
    if (S.loaded) return;
    S.loaded = TRUE;
#ifdef SELFEXE_WINDOWS
    S.dll = LoadLibraryA("te4-steam.dll");
    if (!S.dll) {
        printf("[STEAM] te4-steam.dll not found; running without Steam bridge\n");
        return;
    }
#define LOAD_SYM(field, sym) S.field = (typeof(S.field))GetProcAddress(S.dll, sym)
    LOAD_SYM(init,              "te4_steam_init");
    LOAD_SYM(isinit,            "te4_steam_isinit");
    LOAD_SYM(shutdown,          "te4_steam_shutdown");
    LOAD_SYM(callbacks,         "te4_steam_callbacks");
    LOAD_SYM(get_appid,         "te4_steam_get_appid");
    LOAD_SYM(overlay_url,       "te4_steam_overlay_url");
    LOAD_SYM(screenshot,        "te4_steam_screenshot");
    LOAD_SYM(grant_achievement, "te4_steam_grant_achievement");
    LOAD_SYM(check_dlc,         "te4_steam_check_dlc");
    LOAD_SYM(is_cloud_enabled,  "te4_steam_is_cloud_enabled");
    LOAD_SYM(cloud_enable,      "te4_steam_cloud_enable");
    LOAD_SYM(cloud_size,        "te4_steam_cloud_size");
    LOAD_SYM(time_file,         "te4_steam_time_file");
    LOAD_SYM(check_file,        "te4_steam_check_file");
    LOAD_SYM(delete_file,       "te4_steam_delete_file");
    LOAD_SYM(forget_file,       "te4_steam_forget_file");
    LOAD_SYM(write_file,        "te4_steam_write_file");
    LOAD_SYM(read_file,         "te4_steam_read_file");
    LOAD_SYM(free_mem,          "te4_steam_free_mem");
    LOAD_SYM(count_files,       "te4_steam_count_files");
    LOAD_SYM(list_file,         "te4_steam_list_file");
    LOAD_SYM(create_token,      "te4_steam_create_token");
    LOAD_SYM(grab_cancel,       "te4_steam_grab_subscribed_addons_cancel");
    LOAD_SYM(wait_mtx,          "te4_steam_wait_for_mtx_result");
#undef LOAD_SYM
    printf("[STEAM] Dynamically loaded te4-steam.dll\n");
#endif
}

bool te4_steam_init(void) {
    load_steam_dll();
    if (!S.init) return FALSE;
    S.initialized = S.init();
    printf("[STEAM] SteamAPI init => %s (appid=%u)\n",
           S.initialized ? "OK" : "FAILED",
           (S.initialized && S.get_appid) ? S.get_appid() : 0u);
    return S.initialized;
}

bool te4_steam_isinit(void) {
    if (!S.isinit) return FALSE;
    return S.isinit();
}

void te4_steam_callbacks(void) {
    if (S.initialized && S.callbacks) S.callbacks();
    steam_q_drain();
}

void te4_steam_shutdown(void) {
    if (S.initialized && S.shutdown) {
        S.shutdown();
        S.initialized = FALSE;
    }
}

/* Called from serial.c background save thread after a zip save completes */
void steam_write_save(const char *zipname) {
    if (!S.initialized || !S.is_cloud_enabled || !S.write_file || !zipname) return;
    if (!S.is_cloud_enabled(TRUE) || !S.is_cloud_enabled(FALSE)) return;

    PHYSFS_File *f = PHYSFS_openRead(zipname);
    if (!f) return;
    PHYSFS_sint64 len = PHYSFS_fileLength(f);
    if (len <= 0 || len > 64 * 1024 * 1024) {
        PHYSFS_close(f);
        return;
    }
    void *buf = malloc((size_t)len);
    if (!buf) {
        PHYSFS_close(f);
        return;
    }
    PHYSFS_sint64 nr = PHYSFS_read(f, buf, 1, (PHYSFS_uint32)len);
    PHYSFS_close(f);
    if (nr == len) {
        char cname[512];
        make_cloud_name(zipname, cname, sizeof(cname));
        S.write_file(cname, buf, (int32_t)len);
    }
    free(buf);
}

/* ==================== Lua core.steam bindings ==================== */

static int l_steam_exit(lua_State *L) {
    te4_steam_shutdown();
    return 0;
}

static int l_steam_get_appid(lua_State *L) {
    lua_pushnumber(L, (S.initialized && S.get_appid) ? S.get_appid() : 0);
    return 1;
}

static int l_steam_overlay_url(lua_State *L) {
    const char *url = luaL_checkstring(L, 1);
    bool ok = (S.initialized && S.overlay_url) ? S.overlay_url(url) : FALSE;
    lua_pushboolean(L, ok);
    return 1;
}

static int l_steam_screenshot(lua_State *L) {
    const char *file = luaL_checkstring(L, 1);
    int w = (int)luaL_optnumber(L, 2, 0);
    int h = (int)luaL_optnumber(L, 3, 0);
    const char *desc = luaL_optstring(L, 4, "");
    if (S.initialized && S.screenshot) {
        char *rpath = PHYSFS_getDependentPath(file);
        if (rpath) {
            S.screenshot(rpath, desc, w, h);
            free(rpath);
        }
    }
    return 0;
}

static int l_steam_grant_achievement(lua_State *L) {
    const char *name = luaL_checkstring(L, 1);
    if (S.initialized && S.grant_achievement) S.grant_achievement(name);
    return 0;
}

static int l_steam_check_dlc(lua_State *L) {
    uint32_t appid = (uint32_t)luaL_checknumber(L, 1);
    bool ok = (S.initialized && S.check_dlc) ? S.check_dlc(appid) : FALSE;
    lua_pushboolean(L, ok);
    return 1;
}

static int l_steam_is_cloud_enabled(lua_State *L) {
    bool for_account = lua_toboolean(L, 1) ? TRUE : FALSE;
    bool ok = (S.initialized && S.is_cloud_enabled) ? S.is_cloud_enabled(for_account) : FALSE;
    lua_pushboolean(L, ok);
    return 1;
}

static int l_steam_cloud_enable(lua_State *L) {
    bool en = lua_toboolean(L, 1) ? TRUE : FALSE;
    if (S.initialized && S.cloud_enable) S.cloud_enable(en);
    return 0;
}

static int l_steam_get_cloud_size(lua_State *L) {
    int32_t total = 0, avail = 0;
    if (S.initialized && S.cloud_size) S.cloud_size(&total, &avail);
    lua_pushnumber(L, avail);
    lua_pushnumber(L, total);
    return 2;
}

static int l_steam_set_ns(lua_State *L) {
    const char *ns = luaL_optstring(L, 1, "");
    snprintf(g_steam_ns, sizeof(g_steam_ns), "%s", ns);
    return 0;
}

static int l_steam_get_ns(lua_State *L) {
    lua_pushstring(L, g_steam_ns);
    return 1;
}

static int l_steam_check_file(lua_State *L) {
    const char *file = luaL_checkstring(L, 1);
    char cname[512];
    make_cloud_name(file, cname, sizeof(cname));
    bool ok = (S.initialized && S.check_file) ? S.check_file(cname) : FALSE;
    lua_pushboolean(L, ok);
    return 1;
}

static int l_steam_timestamp_file(lua_State *L) {
    const char *file = luaL_checkstring(L, 1);
    char cname[512];
    make_cloud_name(file, cname, sizeof(cname));
    int32_t ts = (S.initialized && S.time_file) ? S.time_file(cname) : 0;
    lua_pushnumber(L, ts);
    return 1;
}

static int l_steam_delete_file(lua_State *L) {
    const char *file = luaL_checkstring(L, 1);
    char cname[512];
    make_cloud_name(file, cname, sizeof(cname));
    bool ok = (S.initialized && S.delete_file) ? S.delete_file(cname) : FALSE;
    lua_pushboolean(L, ok);
    return 1;
}

static int l_steam_forget_file(lua_State *L) {
    const char *file = luaL_checkstring(L, 1);
    char cname[512];
    make_cloud_name(file, cname, sizeof(cname));
    bool ok = (S.initialized && S.forget_file) ? S.forget_file(cname) : FALSE;
    lua_pushboolean(L, ok);
    return 1;
}

static int l_steam_write_file(lua_State *L) {
    const char *file = luaL_checkstring(L, 1);
    if (!S.initialized || !S.write_file) {
        lua_pushboolean(L, FALSE);
        return 1;
    }
    PHYSFS_File *f = PHYSFS_openRead(file);
    if (!f) {
        lua_pushboolean(L, FALSE);
        return 1;
    }
    PHYSFS_sint64 len = PHYSFS_fileLength(f);
    bool ok = FALSE;
    if (len >= 0 && len <= 64 * 1024 * 1024) {
        void *buf = malloc((size_t)(len ? len : 1));
        if (buf) {
            PHYSFS_sint64 nr = (len > 0) ? PHYSFS_read(f, buf, 1, (PHYSFS_uint32)len) : 0;
            if (nr == len) {
                char cname[512];
                make_cloud_name(file, cname, sizeof(cname));
                ok = S.write_file(cname, buf, (int32_t)len);
            }
            free(buf);
        }
    }
    PHYSFS_close(f);
    lua_pushboolean(L, ok);
    return 1;
}

static int l_steam_read_file(lua_State *L) {
    const char *file = luaL_checkstring(L, 1);
    if (!S.initialized || !S.read_file || !S.free_mem || !S.check_file) {
        lua_pushboolean(L, FALSE);
        return 1;
    }
    char cname[512];
    make_cloud_name(file, cname, sizeof(cname));
    if (!S.check_file(cname)) {
        lua_pushboolean(L, FALSE);
        return 1;
    }
    /* Only overwrite local file if local does not exist or cloud is newer */
    if (PHYSFS_exists(file) && S.time_file) {
        PHYSFS_sint64 local_ts = PHYSFS_getLastModTime(file);
        int32_t cloud_ts = S.time_file(cname);
        if (local_ts > 0 && cloud_ts > 0 && local_ts >= cloud_ts) {
            lua_pushboolean(L, TRUE);
            return 1;
        }
    }
    int32_t len = 0;
    void *data = S.read_file(cname, &len);
    if (!data || len < 0) {
        if (data) S.free_mem(data);
        lua_pushboolean(L, FALSE);
        return 1;
    }
    /* Ensure parent directory exists in PhysFS write dir */
    const char *slash = strrchr(file, '/');
    if (slash && slash > file) {
        char dir[512];
        size_t dlen = (size_t)(slash - file);
        if (dlen < sizeof(dir)) {
            memcpy(dir, file, dlen);
            dir[dlen] = '\0';
            PHYSFS_mkdir(dir);
        }
    }
    PHYSFS_File *out = PHYSFS_openWrite(file);
    bool ok = FALSE;
    if (out) {
        if (len == 0 || PHYSFS_write(out, data, 1, (PHYSFS_uint32)len) == len) ok = TRUE;
        PHYSFS_close(out);
    }
    S.free_mem(data);
    lua_pushboolean(L, ok);
    return 1;
}

static int l_steam_list_starting(lua_State *L) {
    const char *prefix = luaL_optstring(L, 1, "");
    size_t plen = strlen(prefix);
    lua_newtable(L);
    if (!S.initialized || !S.count_files || !S.list_file) return 1;
    int32_t n = S.count_files();
    int idx = 1;
    for (int32_t i = 0; i < n; i++) {
        const char *fn = S.list_file(i);
        if (fn && strncmp(fn, prefix, plen) == 0) {
            lua_pushstring(L, fn);
            lua_rawseti(L, -2, idx++);
        }
    }
    return 1;
}

static int l_steam_list_ending(lua_State *L) {
    const char *suffix = luaL_optstring(L, 1, "");
    size_t slen = strlen(suffix);
    lua_newtable(L);
    if (!S.initialized || !S.count_files || !S.list_file) return 1;
    int32_t n = S.count_files();
    int idx = 1;
    for (int32_t i = 0; i < n; i++) {
        const char *fn = S.list_file(i);
        if (fn) {
            size_t flen = strlen(fn);
            if (flen >= slen && strcmp(fn + flen - slen, suffix) == 0) {
                lua_pushstring(L, fn);
                lua_rawseti(L, -2, idx++);
            }
        }
    }
    return 1;
}

static void steam_token_trampoline(void *userdata, const void *ticket, uint32_t len) {
    uint32_t gen = (uint32_t)(uintptr_t)userdata;
    steam_ev_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.kind = STEAM_EV_TOKEN;
    ev.gen = gen;
    if (ticket && len > 0) {
        ev.ticket = (uint8_t *)malloc(len);
        if (ev.ticket) {
            memcpy(ev.ticket, ticket, len);
            ev.ticket_len = len;
        }
    }
    steam_q_push(&ev);
}

static int l_steam_session_ticket(lua_State *L) {
    luaL_checktype(L, 1, LUA_TFUNCTION);
    if (!S.initialized || !S.create_token) {
        lua_pushvalue(L, 1);
        lua_pushnil(L);
        docall(L, 1, 0);
        return 0;
    }
    if (g_ticket_cb_ref != LUA_NOREF) {
        luaL_unref(L, LUA_REGISTRYINDEX, g_ticket_cb_ref);
    }
    lua_pushvalue(L, 1);
    g_ticket_cb_ref = luaL_ref(L, LUA_REGISTRYINDEX);
    /* te4-steam.dll ABI: bool te4_steam_create_token(fn_token_cb cb, void *userdata) */
    S.create_token(steam_token_trampoline, (void *)(uintptr_t)g_steam_gen);
    return 0;
}

static int l_steam_session_ticket_cancel(lua_State *L) {
    if (g_ticket_cb_ref != LUA_NOREF) {
        luaL_unref(L, LUA_REGISTRYINDEX, g_ticket_cb_ref);
        g_ticket_cb_ref = LUA_NOREF;
    }
    return 0;
}

static int l_steam_cancel_grab(lua_State *L) {
    if (S.initialized && S.grab_cancel) S.grab_cancel();
    return 0;
}

static int l_steam_grab_addons(lua_State *L) {
    /* Steam client automatically syncs subscribed workshop items; immediately signal "end" if cb passed */
    if (lua_isfunction(L, 1)) {
        lua_pushvalue(L, 1);
        lua_pushliteral(L, "end");
        docall(L, 1, 0);
    }
    lua_pushboolean(L, TRUE);
    return 1;
}

static void steam_mtx_trampoline(void *userdata, uint64_t order_id, bool authorized) {
    uint32_t gen = (uint32_t)(uintptr_t)userdata;
    steam_ev_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.kind = STEAM_EV_MTX;
    ev.gen = gen;
    ev.order_id = order_id;
    ev.authorized = authorized;
    steam_q_push(&ev);
}

static int l_steam_wait_mtx(lua_State *L) {
    luaL_checktype(L, 1, LUA_TFUNCTION);
    if (!S.initialized || !S.wait_mtx) return 0;
    if (g_mtx_cb_ref != LUA_NOREF) {
        luaL_unref(L, LUA_REGISTRYINDEX, g_mtx_cb_ref);
    }
    lua_pushvalue(L, 1);
    g_mtx_cb_ref = luaL_ref(L, LUA_REGISTRYINDEX);
    S.wait_mtx(steam_mtx_trampoline, (void *)(uintptr_t)g_steam_gen);
    return 0;
}

static const struct luaL_Reg steamlib[] = {
    {"exit",                       l_steam_exit},
    {"appid",                      l_steam_get_appid},
    {"getAppId",                   l_steam_get_appid},
    {"openOverlayUrl",             l_steam_overlay_url},
    {"screenshot",                 l_steam_screenshot},
    {"forwardAchievement",         l_steam_grant_achievement},
    {"grantAchievement",           l_steam_grant_achievement},
    {"checkDLC",                   l_steam_check_dlc},
    {"isCloudEnabled",             l_steam_is_cloud_enabled},
    {"cloudEnable",                l_steam_cloud_enable},
    {"getCloudSize",               l_steam_get_cloud_size},
    {"setFileNamespace",           l_steam_set_ns},
    {"getFileNamespace",           l_steam_get_ns},
    {"checkFile",                  l_steam_check_file},
    {"timestampFile",              l_steam_timestamp_file},
    {"deleteFile",                 l_steam_delete_file},
    {"forgetFile",                 l_steam_forget_file},
    {"writeFile",                  l_steam_write_file},
    {"readFile",                   l_steam_read_file},
    {"listFilesStartingWith",      l_steam_list_starting},
    {"listFilesEndingWith",        l_steam_list_ending},
    {"sessionTicket",              l_steam_session_ticket},
    {"sessionTicketCancel",        l_steam_session_ticket_cancel},
    {"cancelGrabSubscribedAddons", l_steam_cancel_grab},
    {"grabSubscribedAddons",       l_steam_grab_addons},
    {"waitMTXResult",              l_steam_wait_mtx},
    {NULL, NULL}
};

int te4_steam_lua_init(lua_State *L) {
    steam_q_init();
    g_steam_gen++;
    g_steam_L = L;
    g_ticket_cb_ref = LUA_NOREF;
    g_mtx_cb_ref = LUA_NOREF;
    if (!S.initialized) return 0;
    luaL_openlib(L, "core.steam", steamlib, 0);
    lua_pop(L, 1);
    return 1;
}
