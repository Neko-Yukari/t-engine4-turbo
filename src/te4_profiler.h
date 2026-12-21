/*
    TE4 - T-Engine 4 Turbo
    Opt-in per-phase boot / load / save profiler (--profile-boot or TE4_PROFILE_BOOT=1).
*/
#ifndef TE4_PROFILER_H
#define TE4_PROFILER_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

extern int g_te4_profile_boot;

typedef enum {
    TE4_PROF_INIT_WEBCORE = 0,
    TE4_PROF_INIT_OPENAL,
    TE4_PROF_INIT_SDL_WINDOW_RHI,
    TE4_PROF_PHYSFS_IO,
    TE4_PROF_LUA_LOADFILE,
    TE4_PROF_IMG_DECODE,
    TE4_PROF_SHADER_COMPILE,
    TE4_PROF_BOOT_MODULE_WALL,
    TE4_PROF_TOME_LOAD_WALL,
    TE4_PROF_SAVE_WRITE,
    TE4_PROF_PNG_ENCODE,
    TE4_PROF_COUNT
} te4_prof_bucket_t;

void te4_prof_init(int enabled);
uint64_t te4_prof_now_us(void);
void te4_prof_add_us(te4_prof_bucket_t bucket, uint64_t elapsed_us, uint64_t bytes);
void te4_prof_dump(const char *tag);
void te4_prof_reset(void);

#define TE4_PROF_BEGIN(var) uint64_t var = g_te4_profile_boot ? te4_prof_now_us() : 0
#define TE4_PROF_END(bucket, var) do { \
    if (g_te4_profile_boot && (var)) { \
        te4_prof_add_us((bucket), te4_prof_now_us() - (var), 0); \
    } \
} while (0)
#define TE4_PROF_END_BYTES(bucket, var, nbytes) do { \
    if (g_te4_profile_boot && (var)) { \
        te4_prof_add_us((bucket), te4_prof_now_us() - (var), (uint64_t)(nbytes)); \
    } \
} while (0)

#ifdef __cplusplus
}
#endif

#endif /* TE4_PROFILER_H */
