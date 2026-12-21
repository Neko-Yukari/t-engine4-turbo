/*
    T-Engine4 Turbo — RHI Dispatch Layer
    Selects OpenGL or Vulkan backend (with safe auto-fallback to OpenGL).
*/
#include "rhi_internal.h"
#include <stdio.h>

static const RhiBackendOps *s_ops = &g_rhi_gl_ops;
static float s_cur_color[4] = { 1.0f, 1.0f, 1.0f, 1.0f };

void rhi_set_color(float r, float g, float b, float a) {
    s_cur_color[0] = r;
    s_cur_color[1] = g;
    s_cur_color[2] = b;
    s_cur_color[3] = a;
}

void rhi_get_color(float out[4]) {
    out[0] = s_cur_color[0];
    out[1] = s_cur_color[1];
    out[2] = s_cur_color[2];
    out[3] = s_cur_color[3];
}

bool rhi_init(SDL_Window *window, RhiBackendType requested, bool vsync, bool vk_validation) {
#ifdef TE4_ENABLE_VULKAN
    if (requested == RHI_BACKEND_VULKAN || requested == RHI_BACKEND_AUTO) {
        if (g_rhi_vk_ops.init && g_rhi_vk_ops.init(window, vsync, vk_validation)) {
            s_ops = &g_rhi_vk_ops;
            printf("[RHI] Active backend: %s\n", s_ops->name);
            return true;
        }
        if (requested == RHI_BACKEND_VULKAN) {
            printf("[RHI] Requested Vulkan backend failed to initialize; falling back to OpenGL\n");
        }
    }
#else
    (void)requested;
    (void)vk_validation;
#endif
    if ((SDL_GetWindowFlags(window) & SDL_WINDOW_OPENGL) == 0) {
        return false;
    }
    if (g_rhi_gl_ops.init(window, vsync, false)) {
        s_ops = &g_rhi_gl_ops;
        printf("[RHI] Active backend: %s\n", s_ops->name);
        return true;
    }
    return false;
}

void rhi_shutdown(void) { if (s_ops && s_ops->shutdown) s_ops->shutdown(); }
RhiBackendType rhi_get_backend(void) { return s_ops ? s_ops->type : RHI_BACKEND_OPENGL; }
const char *rhi_get_backend_name(void) { return s_ops ? s_ops->name : "none"; }
void rhi_resize(int w, int h) { s_ops->resize(w, h); }
void rhi_set_vsync(bool vsync) { s_ops->set_vsync(vsync); }
int  rhi_get_max_texture_size(void) { return s_ops->get_max_texture_size(); }
bool rhi_has_shaders(void) { return s_ops->has_shaders(); }
bool rhi_has_fbo(void) { return s_ops->has_fbo(); }
bool rhi_has_multitexture(void) { return s_ops->has_multitexture(); }
bool rhi_has_npot(void) { return s_ops->has_npot ? s_ops->has_npot() : false; }

void rhi_begin_frame(void) { s_ops->begin_frame(); }
void rhi_end_frame(bool present) { s_ops->end_frame(present); }
void rhi_flush(void) { s_ops->flush(); }

void rhi_set_viewport(int x, int y, int w, int h) { s_ops->set_viewport(x, y, w, h); }
void rhi_push_viewport(void) { s_ops->push_viewport(); }
void rhi_pop_viewport(void) { s_ops->pop_viewport(); }
void rhi_set_scissor(bool enable, int x, int y, int w, int h) { s_ops->set_scissor(enable, x, y, w, h); }
void rhi_set_clear_color(float r, float g, float b, float a) { s_ops->set_clear_color(r, g, b, a); }
void rhi_clear(bool color, bool depth) { s_ops->clear(color, depth); }
void rhi_set_blend(RhiBlendMode mode) { s_ops->set_blend(mode); }
void rhi_set_blend_raw(uint32_t s, uint32_t d) { s_ops->set_blend_raw(s, d); }
void rhi_set_depth_test(bool enable) { s_ops->set_depth_test(enable); }

RhiTex rhi_tex_create_2d(int w, int h, RhiTexFormat fmt, const void *px, int row_pitch, RhiFilter min_f, RhiFilter mag_f, RhiWrap wrap) {
    return s_ops->tex_create_2d(w, h, fmt, px, row_pitch, min_f, mag_f, wrap);
}
RhiTex rhi_tex_create_3d(int w, int h, int d, RhiTexFormat fmt, const void *px, RhiFilter f, RhiWrap wrap) {
    return s_ops->tex_create_3d(w, h, d, fmt, px, f, wrap);
}
void rhi_tex_update_2d(RhiTex t, int x, int y, int w, int h, RhiTexFormat fmt, const void *px, int row_pitch) {
    s_ops->tex_update_2d(t, x, y, w, h, fmt, px, row_pitch);
}
void rhi_tex_set_filter(RhiTex t, RhiFilter min_f, RhiFilter mag_f) { s_ops->tex_set_filter(t, min_f, mag_f); }
void rhi_tex_set_wrap(RhiTex t, RhiWrap ws, RhiWrap wt) { s_ops->tex_set_wrap(t, ws, wt); }
void rhi_tex_destroy(RhiTex t) { s_ops->tex_destroy(t); }
void rhi_bind_texture(int unit, RhiTex t, bool is_3d) { s_ops->bind_texture(unit, t, is_3d); }
void rhi_tex_get_size(RhiTex t, int *w, int *h) { s_ops->tex_get_size(t, w, h); }
void rhi_tex_read_pixels(RhiTex t, RhiTexFormat fmt, void *out_px) { s_ops->tex_read_pixels(t, fmt, out_px); }

RhiFbo rhi_fbo_create(int w, int h, int num_tex, RhiTex *out_tex) { return s_ops->fbo_create(w, h, num_tex, out_tex); }
void   rhi_fbo_destroy(RhiFbo fbo) { s_ops->fbo_destroy(fbo); }
void   rhi_fbo_bind(RhiFbo fbo) { s_ops->fbo_bind(fbo); }
RhiFbo rhi_fbo_get_bound(void) { return s_ops->fbo_get_bound(); }
void   rhi_fbo_begin_texture(RhiTex t, int w, int h) { s_ops->fbo_begin_texture(t, w, h); }
void   rhi_fbo_end_texture(RhiFbo restore_fbo) { s_ops->fbo_end_texture(restore_fbo); }

RhiShader  rhi_shader_create(const char *src, bool is_vs) { return s_ops->shader_create(src, is_vs); }
void       rhi_shader_destroy(RhiShader sh) { s_ops->shader_destroy(sh); }
RhiProgram rhi_program_create(void) { return s_ops->program_create(); }
void       rhi_program_attach(RhiProgram p, RhiShader sh) { s_ops->program_attach(p, sh); }
bool       rhi_program_link(RhiProgram p) { return s_ops->program_link(p); }
void       rhi_program_destroy(RhiProgram p) { s_ops->program_destroy(p); }
void       rhi_use_program(RhiProgram p) { s_ops->use_program(p); }
RhiProgram rhi_get_bound_program(void) { return s_ops->get_bound_program(); }
int        rhi_program_get_uniform_loc(RhiProgram p, const char *name) { return s_ops->program_get_uniform_loc(p, name); }
int        rhi_program_get_active_uniform_count(RhiProgram p) { return s_ops->program_get_active_uniform_count(p); }
bool       rhi_program_get_active_uniform_info(RhiProgram p, int idx, char *no, int nc, int *to, int *lo) {
    return s_ops->program_get_active_uniform_info(p, idx, no, nc, to, lo);
}
void rhi_program_set_uniform_1fv(RhiProgram p, int loc, int c, const float *v) { s_ops->program_set_uniform_1fv(p, loc, c, v); }
void rhi_program_set_uniform_2fv(RhiProgram p, int loc, int c, const float *v) { s_ops->program_set_uniform_2fv(p, loc, c, v); }
void rhi_program_set_uniform_3fv(RhiProgram p, int loc, int c, const float *v) { s_ops->program_set_uniform_3fv(p, loc, c, v); }
void rhi_program_set_uniform_4fv(RhiProgram p, int loc, int c, const float *v) { s_ops->program_set_uniform_4fv(p, loc, c, v); }
void rhi_program_set_uniform_1iv(RhiProgram p, int loc, int c, const int *v) { s_ops->program_set_uniform_1iv(p, loc, c, v); }

void rhi_draw_vertices(RhiPrimType prim, const RhiVertex *v, int count) { s_ops->draw_vertices(prim, v, count); }
void rhi_read_screen_rgb(int x, int y, int w, int h, void *out_rgb) { s_ops->read_screen_rgb(x, y, w, h, out_rgb); }
void rhi_copy_screen_to_tex(RhiTex dst_tex, int w, int h) { s_ops->copy_screen_to_tex(dst_tex, w, h); }
