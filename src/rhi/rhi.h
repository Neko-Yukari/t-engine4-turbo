/*
    T-Engine4 Turbo — Rendering Hardware Interface (RHI)
    Unified abstraction supporting OpenGL 2.1+ and native Vulkan 1.1 backends.
    All resource handles are 1-based opaque uint32_t (0 = none/default).
*/
#ifndef TE4_RHI_H
#define TE4_RHI_H

#include <stdint.h>
#include <stdbool.h>
#include "tSDL.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef uint32_t RhiTex;
typedef uint32_t RhiFbo;
typedef uint32_t RhiShader;
typedef uint32_t RhiProgram;

typedef enum {
    RHI_BACKEND_AUTO = 0,
    RHI_BACKEND_OPENGL = 1,
    RHI_BACKEND_VULKAN = 2
} RhiBackendType;

typedef enum {
    RHI_MATRIX_MODELVIEW = 0,
    RHI_MATRIX_PROJECTION = 1
} RhiMatrixMode;

typedef enum {
    RHI_BLEND_ALPHA = 0,     /* SRC_ALPHA, ONE_MINUS_SRC_ALPHA */
    RHI_BLEND_SHINY,         /* SRC_ALPHA, ONE */
    RHI_BLEND_ADDITIVE,      /* ONE, ONE */
    RHI_BLEND_MIXED,         /* ONE, ONE_MINUS_SRC_ALPHA */
    RHI_BLEND_NONE
} RhiBlendMode;

typedef enum {
    RHI_TEX_FMT_RGBA8 = 0,
    RHI_TEX_FMT_BGRA8 = 1,
    RHI_TEX_FMT_RGB8  = 2
} RhiTexFormat;

typedef enum {
    RHI_FILTER_NEAREST = 0,
    RHI_FILTER_LINEAR  = 1
} RhiFilter;

typedef enum {
    RHI_WRAP_CLAMP  = 0,
    RHI_WRAP_REPEAT = 1
} RhiWrap;

typedef enum {
    RHI_PRIM_TRIANGLES = 0,
    RHI_PRIM_QUADS,
    RHI_PRIM_LINES,
    RHI_PRIM_LINE_STRIP,
    RHI_PRIM_POINTS,
    RHI_PRIM_TRIANGLE_FAN
} RhiPrimType;

typedef struct {
    float x, y, z;
    float u, v;
    float r, g, b, a;
} RhiVertex;

/* Draw counter (exposed to Lua core.display.nbDraws) */
extern int rhi_nb_draws;

/* Lifecycle & Backend */
bool rhi_init(SDL_Window *window, RhiBackendType requested, bool vsync, bool vk_validation);
void rhi_shutdown(void);
RhiBackendType rhi_get_backend(void);
const char *rhi_get_backend_name(void);
void rhi_resize(int drawable_w, int drawable_h);
void rhi_set_vsync(bool vsync);
int  rhi_get_max_texture_size(void);
bool rhi_has_shaders(void);
bool rhi_has_fbo(void);
bool rhi_has_multitexture(void);
bool rhi_has_npot(void);

/* Frame */
void rhi_begin_frame(void);
void rhi_end_frame(bool present);
void rhi_flush(void);

/* Viewport, Scissor, Clear, State */
void rhi_set_viewport(int x, int y, int w, int h);
void rhi_push_viewport(void);
void rhi_pop_viewport(void);
void rhi_set_scissor(bool enable, int x, int y, int w, int h);
void rhi_set_clear_color(float r, float g, float b, float a);
void rhi_clear(bool color, bool depth);
void rhi_set_blend(RhiBlendMode mode);
void rhi_set_blend_raw(uint32_t src_factor, uint32_t dst_factor);
void rhi_set_depth_test(bool enable);
void rhi_set_color(float r, float g, float b, float a);
void rhi_get_color(float out[4]);

/* Matrix stack (rhi_matrix.c) */
void rhi_matrix_mode(RhiMatrixMode mode);
void rhi_load_identity(void);
void rhi_push_matrix(void);
void rhi_pop_matrix(void);
void rhi_ortho(double l, double r, double b, double t, double n, double f);
void rhi_translate(float x, float y, float z);
void rhi_rotate(float angle_deg, float x, float y, float z);
void rhi_scale(float x, float y, float z);
void rhi_get_mvp(float out_mat4[16], bool remap_z_01);
uint32_t rhi_get_matrix_gen(void);

/* Textures (2D & 3D, units 0..3). row_pitch=0 means tightly packed rows. */
RhiTex rhi_tex_create_2d(int w, int h, RhiTexFormat fmt, const void *pixels, int row_pitch,
                         RhiFilter min_f, RhiFilter mag_f, RhiWrap wrap);
RhiTex rhi_tex_create_3d(int w, int h, int d, RhiTexFormat fmt, const void *pixels,
                         RhiFilter filter, RhiWrap wrap);
void rhi_tex_update_2d(RhiTex tex, int x, int y, int w, int h, RhiTexFormat fmt, const void *pixels, int row_pitch);
void rhi_tex_set_filter(RhiTex tex, RhiFilter min_f, RhiFilter mag_f);
void rhi_tex_set_wrap(RhiTex tex, RhiWrap wrap_s, RhiWrap wrap_t);
void rhi_tex_destroy(RhiTex tex);
void rhi_bind_texture(int unit, RhiTex tex, bool is_3d);
void rhi_tex_get_size(RhiTex tex, int *w, int *h);
void rhi_tex_read_pixels(RhiTex tex, RhiTexFormat fmt, void *out_pixels);

/* FBOs */
RhiFbo rhi_fbo_create(int w, int h, int num_textures, RhiTex *out_textures);
void   rhi_fbo_destroy(RhiFbo fbo);
void   rhi_fbo_bind(RhiFbo fbo);
RhiFbo rhi_fbo_get_bound(void);
void   rhi_fbo_begin_texture(RhiTex tex, int w, int h);
void   rhi_fbo_end_texture(RhiFbo restore_fbo);

/* Shaders & Programs */
RhiShader  rhi_shader_create(const char *glsl_src, bool is_vertex);
void       rhi_shader_destroy(RhiShader sh);
RhiProgram rhi_program_create(void);
void       rhi_program_attach(RhiProgram prog, RhiShader sh);
bool       rhi_program_link(RhiProgram prog);
void       rhi_program_destroy(RhiProgram prog);
void       rhi_use_program(RhiProgram prog);
RhiProgram rhi_get_bound_program(void);
int        rhi_program_get_uniform_loc(RhiProgram prog, const char *name);
int        rhi_program_get_active_uniform_count(RhiProgram prog);
/* type_out: 1=float, 2=vec2, 3=vec3, 4=vec4, 5=sampler/int */
bool       rhi_program_get_active_uniform_info(RhiProgram prog, int idx,
                                               char *name_out, int name_cap,
                                               int *type_out, int *loc_out);
void       rhi_program_set_uniform_1fv(RhiProgram prog, int loc, int count, const float *v);
void       rhi_program_set_uniform_2fv(RhiProgram prog, int loc, int count, const float *v);
void       rhi_program_set_uniform_3fv(RhiProgram prog, int loc, int count, const float *v);
void       rhi_program_set_uniform_4fv(RhiProgram prog, int loc, int count, const float *v);
void       rhi_program_set_uniform_1iv(RhiProgram prog, int loc, int count, const int *v);

/* Drawing & Readback (rhi_batch.c + backend) */
void rhi_draw_vertices(RhiPrimType prim, const RhiVertex *verts, int count);
void rhi_draw_arrays(RhiPrimType prim, int pos_comps, const float *pos,
                     const float *uv, const short *uv_s16, const float *col, int count);
void rhi_draw_sphere(float radius, int slices, int stacks);
void rhi_read_screen_rgb(int x, int y, int w, int h, void *out_rgb);
void rhi_copy_screen_to_tex(RhiTex dst_tex, int w, int h);

#ifdef __cplusplus
}
#endif

#endif /* TE4_RHI_H */
