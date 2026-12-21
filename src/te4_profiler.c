/*
    TE4 - T-Engine 4 Turbo
    Opt-in per-phase boot / load / save profiler (--profile-boot or TE4_PROFILE_BOOT=1).
*/
#include "te4_profiler.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
static LARGE_INTEGER s_qpc_freq;
#else
#include <time.h>
#endif

int g_te4_profile_boot = 0;

static struct {
    volatile LONG64 total_us;
    volatile LONG64 calls;
    volatile LONG64 bytes;
} s_buckets[TE4_PROF_COUNT];

static uint64_t s_start_us = 0;

static const char *const s_names[TE4_PROF_COUNT] = {
    "init_webcore",
    "init_openal",
    "init_sdl_window_rhi",
    "physfs_io_total",
    "lua_loadfile_total",
    "img_decode_total",
    "shader_compile_total",
    "boot_module_wall",
    "tome_load_wall",
    "save_write_total",
    "png_encode_total",
};

void te4_prof_init(int enabled)
{
    g_te4_profile_boot = enabled ? 1 : 0;
#ifdef _WIN32
    QueryPerformanceFrequency(&s_qpc_freq);
#endif
    te4_prof_reset();
    if (g_te4_profile_boot) {
        s_start_us = te4_prof_now_us();
    }
}

void te4_prof_reset(void)
{
    memset((void *)s_buckets, 0, sizeof(s_buckets));
    if (g_te4_profile_boot) {
        s_start_us = te4_prof_now_us();
    }
}

uint64_t te4_prof_now_us(void)
{
#ifdef _WIN32
    LARGE_INTEGER counter;
    if (s_qpc_freq.QuadPart == 0) QueryPerformanceFrequency(&s_qpc_freq);
    QueryPerformanceCounter(&counter);
    return (uint64_t)((counter.QuadPart * 1000000ULL) / (uint64_t)s_qpc_freq.QuadPart);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000ULL);
#endif
}

#ifndef _WIN32
#include <pthread.h>
typedef int64_t LONG64;
static pthread_mutex_t s_prof_mutex = PTHREAD_MUTEX_INITIALIZER;
#endif

void te4_prof_add_us(te4_prof_bucket_t bucket, uint64_t elapsed_us, uint64_t bytes)
{
    if (!g_te4_profile_boot || (unsigned)bucket >= TE4_PROF_COUNT) return;
#ifdef _WIN32
    InterlockedExchangeAdd64(&s_buckets[bucket].total_us, (LONG64)elapsed_us);
    InterlockedExchangeAdd64(&s_buckets[bucket].calls, 1);
    if (bytes) {
        InterlockedExchangeAdd64(&s_buckets[bucket].bytes, (LONG64)bytes);
    }
#else
    pthread_mutex_lock(&s_prof_mutex);
    s_buckets[bucket].total_us += (LONG64)elapsed_us;
    s_buckets[bucket].calls += 1;
    if (bytes) s_buckets[bucket].bytes += (LONG64)bytes;
    pthread_mutex_unlock(&s_prof_mutex);
#endif
}

void te4_prof_dump(const char *tag)
{
    if (!g_te4_profile_boot) return;
    uint64_t wall_us = te4_prof_now_us() - s_start_us;
    printf("[PROFILE:%s] wall=%.2f ms\n", tag ? tag : "dump", (double)wall_us / 1000.0);
    for (int i = 0; i < TE4_PROF_COUNT; i++) {
        uint64_t us = s_buckets[i].total_us;
        uint64_t calls = s_buckets[i].calls;
        uint64_t bytes = s_buckets[i].bytes;
        if (calls == 0 && us == 0) continue;
        if (bytes > 0) {
            printf("[PROFILE:%s]   %-22s %8.2f ms  (%llu calls, %.2f MB)\n",
                   tag ? tag : "dump", s_names[i], (double)us / 1000.0,
                   (unsigned long long)calls, (double)bytes / (1024.0 * 1024.0));
        } else {
            printf("[PROFILE:%s]   %-22s %8.2f ms  (%llu calls)\n",
                   tag ? tag : "dump", s_names[i], (double)us / 1000.0,
                   (unsigned long long)calls);
        }
    }
    fflush(stdout);
}
