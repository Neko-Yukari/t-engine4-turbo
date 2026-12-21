/*
    T-Engine4 Turbo — Internal RHI backend vtable
*/
#ifndef TE4_RHI_INTERNAL_H
#define TE4_RHI_INTERNAL_H

#include "rhi.h"

typedef struct RhiBackendOps {
    const char *name;
    RhiBackendType type;

    bool (*init)(SDL_Window *window, bool vsync, bool vk_validation);
    void (*shutdown)(void);
    void (*resize)(int drawable_w, int drawable_h);
    void (*set_vsync)(bool vsync);
    int  (*get_max_texture_size)(void);
    bool (*has_shaders)(void);
    bool (*has_fbo)(void);
    bool (*has_multitexture)(void);
    bool (*has_npot)(void);

    void (*begin_frame)(void);
    void (*end_frame)(bool present);
    void (*flush)(void);

    void (*set_viewport)(int x, int y, int w, int h);
    void (*push_viewport)(void);
    void (*pop_viewport)(void);
    void (*set_scissor)(bool enable, int x, int y, int w, int h);
    void (*set_clear_color)(float r, float g, float b, float a);
    void (*clear)(bool color, bool depth);
    void (*set_blend)(RhiBlendMode mode);
    void (*set_blend_raw)(uint32_t src_factor, uint32_t dst_factor);
    void (*set_depth_test)(bool enable);

    RhiTex (*tex_create_2d)(int w, int h, RhiTexFormat fmt, const void *pixels, int row_pitch,
                            RhiFilter min_f, RhiFilter mag_f, RhiWrap wrap);
    RhiTex (*tex_create_3d)(int w, int h, int d, RhiTexFormat fmt, const void *pixels,
                            RhiFilter filter, RhiWrap wrap);
    void (*tex_update_2d)(RhiTex tex, int x, int y, int w, int h, RhiTexFormat fmt, const void *pixels, int row_pitch);
    void (*tex_set_filter)(RhiTex tex, RhiFilter min_f, RhiFilter mag_f);
    void (*tex_set_wrap)(RhiTex tex, RhiWrap wrap_s, RhiWrap wrap_t);
    void (*tex_destroy)(RhiTex tex);
    void (*bind_texture)(int unit, RhiTex tex, bool is_3d);
    void (*tex_get_size)(RhiTex tex, int *w, int *h);
    void (*tex_read_pixels)(RhiTex tex, RhiTexFormat fmt, void *out_pixels);

    RhiFbo (*fbo_create)(int w, int h, int num_textures, RhiTex *out_textures);
    void   (*fbo_destroy)(RhiFbo fbo);
    void   (*fbo_bind)(RhiFbo fbo);
    RhiFbo (*fbo_get_bound)(void);
    void   (*fbo_begin_texture)(RhiTex tex, int w, int h);
    void   (*fbo_end_texture)(RhiFbo restore_fbo);

    RhiShader  (*shader_create)(const char *glsl_src, bool is_vertex);
    void       (*shader_destroy)(RhiShader sh);
    RhiProgram (*program_create)(void);
    void       (*program_attach)(RhiProgram prog, RhiShader sh);
    bool       (*program_link)(RhiProgram prog);
    void       (*program_destroy)(RhiProgram prog);
    void       (*use_program)(RhiProgram prog);
    RhiProgram (*get_bound_program)(void);
    int        (*program_get_uniform_loc)(RhiProgram prog, const char *name);
    int        (*program_get_active_uniform_count)(RhiProgram prog);
    bool       (*program_get_active_uniform_info)(RhiProgram prog, int idx,
                                                  char *name_out, int name_cap,
                                                  int *type_out, int *loc_out);
    void       (*program_set_uniform_1fv)(RhiProgram prog, int loc, int count, const float *v);
    void       (*program_set_uniform_2fv)(RhiProgram prog, int loc, int count, const float *v);
    void       (*program_set_uniform_3fv)(RhiProgram prog, int loc, int count, const float *v);
    void       (*program_set_uniform_4fv)(RhiProgram prog, int loc, int count, const float *v);
    void       (*program_set_uniform_1iv)(RhiProgram prog, int loc, int count, const int *v);

    void (*draw_vertices)(RhiPrimType prim, const RhiVertex *verts, int count);
    void (*read_screen_rgb)(int x, int y, int w, int h, void *out_rgb);
    void (*copy_screen_to_tex)(RhiTex dst_tex, int w, int h);
} RhiBackendOps;

extern const RhiBackendOps g_rhi_gl_ops;
#ifdef TE4_ENABLE_VULKAN
extern const RhiBackendOps g_rhi_vk_ops;
#endif

#endif /* TE4_RHI_INTERNAL_H */
