/*
    T-Engine4 Turbo — GLSL 1.10 -> Vulkan GLSL 450 / SPIR-V Transpiler & Atomic Disk Cache
    Uses glslang 14.3.0 lazily (never initializes glslang on warm disk-cache hits).
*/
#ifndef TE4_GLSL_TRANSPILE_H
#define TE4_GLSL_TRANSPILE_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TE4_MAX_UNIFORMS 64
#define TE4_MAX_SAMPLERS 4
#define TE4_TRANSPILER_VERSION 1

typedef enum {
    TE4_UNIFORM_FLOAT     = 1,
    TE4_UNIFORM_VEC2      = 2,
    TE4_UNIFORM_VEC3      = 3,
    TE4_UNIFORM_VEC4      = 4,
    TE4_UNIFORM_SAMPLER2D = 5,
    TE4_UNIFORM_SAMPLER3D = 6,
    TE4_UNIFORM_INT       = 7
} Te4UniformType;

typedef struct {
    char name[64];
    uint32_t type;          /* Te4UniformType */
    uint32_t offset;        /* byte offset in UBO (std140); 0 for samplers */
    uint32_t size;          /* total byte size in UBO */
    uint32_t array_len;     /* 1 for non-array, N for arrays */
    uint32_t array_stride;  /* std140 stride (16 bytes for arrays) */
    int32_t  binding;       /* for samplers: binding index (2..5); -1 for UBO members */
    int32_t  default_unit;  /* default texture unit (0..3) */
    uint8_t  in_vs;
    uint8_t  in_fs;
    uint8_t  has_default;
    uint8_t  _pad;
    float    default_val[4];
} Te4UniformInfo;

typedef struct {
    uint32_t *vs_spv;
    size_t    vs_spv_words;
    uint32_t *fs_spv;
    size_t    fs_spv_words;
    Te4UniformInfo uniforms[TE4_MAX_UNIFORMS];
    int      uniform_count;
    uint32_t vs_ubo_size;   /* std140 UBO size at set=0, binding=0 (always includes mat4 u_mvp at offset 0) */
    uint32_t fs_ubo_size;   /* std140 UBO size at set=0, binding=1 */
    uint32_t sampler_mask;  /* bitmask of active bindings (bit 0 => binding 2, etc.) */
    uint8_t  sampler_is_3d[TE4_MAX_SAMPLERS];
    char     error_log[1024];
} Te4TranspiledProgram;

void te4_glsl_init(void);
void te4_glsl_shutdown(void);
void te4_glsl_set_cache_dir(const char *dir);
bool te4_glsl_was_compiler_inited(void);

/* Transpile a GLSL 1.10 VS (optional, NULL = default pass-through) + FS pair to SPIR-V.
   If out_cache_hit is non-NULL, set to true if loaded from disk cache without running glslang. */
bool te4_glsl_transpile_program(const char *vs_src_or_null, const char *fs_src,
                                Te4TranspiledProgram *out, bool *out_cache_hit);

/* Built-in default pass-through textured * vertex-color program (used when prog == 0). */
bool te4_glsl_transpile_default_program(Te4TranspiledProgram *out);

void te4_glsl_free_program(Te4TranspiledProgram *p);

#ifdef __cplusplus
}
#endif

#endif /* TE4_GLSL_TRANSPILE_H */
