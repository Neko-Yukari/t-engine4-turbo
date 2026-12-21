/*
    T-Engine4 Turbo — OpenGL 2.1+ RHI Backend
    Clean replacement for legacy src/tgl.h (fixes crossed pointer-cache bug and removes -lglu32).
*/
#include "rhi_internal.h"
#include "../glew.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static SDL_Window *s_win = NULL;
static SDL_GLContext s_ctx = NULL;
static int s_max_tex_size = 1024;
static bool s_has_shaders = false;
static bool s_has_fbo = false;
static bool s_has_multitex = false;
static bool s_has_npot = false;
static RhiFbo s_bound_fbo = 0;
static RhiProgram s_bound_prog = 0;
static GLuint s_scratch_fbo = 0;
static GLuint s_active_tex[4] = {0, 0, 0, 0};
static bool s_active_is3d[4] = {false, false, false, false};
static int s_active_unit = 0;
static int s_cur_blend_mode = -1;
static uint32_t s_cur_blend_raw_s = 0, s_cur_blend_raw_d = 0;
static int s_cur_depth_test = -1;
static uint32_t s_last_matrix_gen = 0;
static int s_vp_stack[16][4];
static int s_vp_top = 0;
static int s_cur_vp[4] = {0, 0, 800, 600};

static GLenum to_gl_fmt(RhiTexFormat f) {
    switch (f) {
        case RHI_TEX_FMT_BGRA8: return GL_BGRA;
        case RHI_TEX_FMT_RGB8:  return GL_RGB;
        default:                return GL_RGBA;
    }
}

static GLenum to_gl_internal(RhiTexFormat f) {
    return (f == RHI_TEX_FMT_RGB8) ? GL_RGB8 : GL_RGBA8;
}

static GLenum to_gl_prim(RhiPrimType p) {
    switch (p) {
        case RHI_PRIM_LINES:      return GL_LINES;
        case RHI_PRIM_LINE_STRIP: return GL_LINE_STRIP;
        case RHI_PRIM_POINTS:     return GL_POINTS;
        default:                  return GL_TRIANGLES;
    }
}

static bool gl_init(SDL_Window *window, bool vsync, bool vk_validation) {
    (void)vk_validation;
    s_win = window;
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    s_ctx = SDL_GL_CreateContext(window);
    if (!s_ctx) {
        printf("[RHI:GL] SDL_GL_CreateContext failed: %s\n", SDL_GetError());
        return false;
    }
    SDL_GL_MakeCurrent(window, s_ctx);
    SDL_GL_SetSwapInterval(vsync ? 1 : 0);
    glewInit();

    s_has_multitex = GLEW_ARB_multitexture ? true : false;
    s_has_shaders  = (GLEW_ARB_shader_objects && s_has_multitex) ? true : false;
    s_has_fbo      = (GLEW_EXT_framebuffer_object || GLEW_ARB_framebuffer_object) ? true : false;
    s_has_npot     = (GLEW_VERSION_2_0 || GLEW_ARB_texture_non_power_of_two) ? true : false;
    if (!GLEW_VERSION_2_1) {
        s_has_multitex = false;
        s_has_shaders = false;
        s_has_fbo = false;
    }

    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &s_max_tex_size);
    glEnable(GL_TEXTURE_2D);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClearDepth(1.0);
    glDepthFunc(GL_LEQUAL);
    glEnableClientState(GL_VERTEX_ARRAY);
    glEnableClientState(GL_TEXTURE_COORD_ARRAY);
    glEnableClientState(GL_COLOR_ARRAY);

    memset(s_active_tex, 0, sizeof(s_active_tex));
    memset(s_active_is3d, 0, sizeof(s_active_is3d));
    s_active_unit = 0;
    s_cur_blend_mode = (int)RHI_BLEND_ALPHA;
    s_cur_blend_raw_s = GL_SRC_ALPHA;
    s_cur_blend_raw_d = GL_ONE_MINUS_SRC_ALPHA;
    s_cur_depth_test = -1;
    s_last_matrix_gen = 0;
    s_bound_fbo = 0;
    s_bound_prog = 0;
    s_vp_top = 0;
    printf("[RHI:GL] Initialized (max_tex=%d, shaders=%d, fbo=%d, npot=%d)\n",
           s_max_tex_size, s_has_shaders, s_has_fbo, s_has_npot);
    return true;
}

static void gl_shutdown(void) {
    if (s_scratch_fbo) {
        glDeleteFramebuffersEXT(1, &s_scratch_fbo);
        s_scratch_fbo = 0;
    }
    if (s_ctx) {
        SDL_GL_DeleteContext(s_ctx);
        s_ctx = NULL;
    }
    s_win = NULL;
}

static void gl_resize(int w, int h) {
    if (h <= 0) h = 1;
    if (w <= 0) w = 1;
    s_cur_vp[0] = 0; s_cur_vp[1] = 0; s_cur_vp[2] = w; s_cur_vp[3] = h;
    glViewport(0, 0, w, h);
}

static void gl_set_vsync(bool vsync) {
    if (s_ctx) SDL_GL_SetSwapInterval(vsync ? 1 : 0);
}

static int  gl_get_max_tex(void) { return s_max_tex_size; }
static bool gl_has_shaders(void) { return s_has_shaders; }
static bool gl_has_fbo(void) { return s_has_fbo; }
static bool gl_has_multitex(void) { return s_has_multitex; }
static bool gl_has_npot(void) { return s_has_npot; }

static void gl_begin_frame(void) {}
static void gl_end_frame(bool present) {
    if (present && s_win) SDL_GL_SwapWindow(s_win);
}
static void gl_flush(void) {}

static void gl_set_viewport(int x, int y, int w, int h) {
    s_cur_vp[0] = x; s_cur_vp[1] = y; s_cur_vp[2] = w; s_cur_vp[3] = h;
    glViewport(x, y, w, h);
}

static void gl_push_viewport(void) {
    if (s_vp_top < 16) {
        memcpy(s_vp_stack[s_vp_top], s_cur_vp, sizeof(s_cur_vp));
        s_vp_top++;
    }
}

static void gl_pop_viewport(void) {
    if (s_vp_top > 0) {
        s_vp_top--;
        memcpy(s_cur_vp, s_vp_stack[s_vp_top], sizeof(s_cur_vp));
        glViewport(s_cur_vp[0], s_cur_vp[1], s_cur_vp[2], s_cur_vp[3]);
    }
}

static void gl_set_scissor(bool enable, int x, int y, int w, int h) {
    if (enable) {
        glEnable(GL_SCISSOR_TEST);
        glScissor(x, y, w, h);
    } else {
        glDisable(GL_SCISSOR_TEST);
    }
}

static void gl_set_clear_color(float r, float g, float b, float a) { glClearColor(r, g, b, a); }
static void gl_clear(bool color, bool depth) {
    GLbitfield mask = 0;
    if (color) mask |= GL_COLOR_BUFFER_BIT;
    if (depth) mask |= GL_DEPTH_BUFFER_BIT;
    if (mask) glClear(mask);
}

static void gl_set_blend(RhiBlendMode mode) {
    if (s_cur_blend_mode == (int)mode) return;
    s_cur_blend_mode = (int)mode;
    switch (mode) {
        case RHI_BLEND_SHINY:    glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE); s_cur_blend_raw_s = GL_SRC_ALPHA; s_cur_blend_raw_d = GL_ONE; break;
        case RHI_BLEND_ADDITIVE: glEnable(GL_BLEND); glBlendFunc(GL_ONE, GL_ONE); s_cur_blend_raw_s = GL_ONE; s_cur_blend_raw_d = GL_ONE; break;
        case RHI_BLEND_MIXED:    glEnable(GL_BLEND); glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA); s_cur_blend_raw_s = GL_ONE; s_cur_blend_raw_d = GL_ONE_MINUS_SRC_ALPHA; break;
        case RHI_BLEND_NONE:     glDisable(GL_BLEND); break;
        default:                 glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA); s_cur_blend_raw_s = GL_SRC_ALPHA; s_cur_blend_raw_d = GL_ONE_MINUS_SRC_ALPHA; break;
    }
}

static void gl_set_blend_raw(uint32_t s, uint32_t d) {
    if (s_cur_blend_mode == -2 && s_cur_blend_raw_s == s && s_cur_blend_raw_d == d) return;
    s_cur_blend_mode = -2;
    s_cur_blend_raw_s = s;
    s_cur_blend_raw_d = d;
    glEnable(GL_BLEND);
    glBlendFunc((GLenum)s, (GLenum)d);
}

static void gl_set_depth_test(bool enable) {
    int want = enable ? 1 : 0;
    if (s_cur_depth_test == want) return;
    s_cur_depth_test = want;
    if (enable) glEnable(GL_DEPTH_TEST);
    else glDisable(GL_DEPTH_TEST);
}

static void gl_bind_tex_raw(int unit, RhiTex tex, bool is_3d) {
    if (unit < 0 || unit >= 4) return;
    if (s_active_tex[unit] == (GLuint)tex && s_active_is3d[unit] == is_3d) return;
    if (s_has_multitex && s_active_unit != unit) {
        glActiveTexture((GLenum)(GL_TEXTURE0 + unit));
        s_active_unit = unit;
    }
    GLenum target = is_3d ? GL_TEXTURE_3D : GL_TEXTURE_2D;
    glBindTexture(target, (GLuint)tex);
    s_active_tex[unit] = (GLuint)tex;
    s_active_is3d[unit] = is_3d;
}

static void gl_upload_2d_pitched(bool is_sub, int x, int y, int w, int h,
                                 RhiTexFormat fmt, const void *pixels, int row_pitch) {
    GLenum gl_fmt = to_gl_fmt(fmt);
    int bpp = (fmt == RHI_TEX_FMT_RGB8) ? 3 : 4;
    int row_bytes = w * bpp;
    const void *upload_ptr = pixels;
    uint8_t *repack = NULL;

    if (!pixels || row_pitch <= 0 || row_pitch == row_bytes) {
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    } else if (row_pitch == ((row_bytes + 3) & ~3)) {
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    } else if (row_pitch == ((row_bytes + 7) & ~7)) {
        glPixelStorei(GL_UNPACK_ALIGNMENT, 8);
    } else if (row_pitch == ((row_bytes + 1) & ~1)) {
        glPixelStorei(GL_UNPACK_ALIGNMENT, 2);
    } else {
        repack = (uint8_t *)malloc((size_t)row_bytes * (size_t)h);
        if (repack) {
            const uint8_t *src = (const uint8_t *)pixels;
            for (int r = 0; r < h; r++) {
                memcpy(repack + (size_t)r * (size_t)row_bytes, src + (size_t)r * (size_t)row_pitch, (size_t)row_bytes);
            }
            upload_ptr = repack;
        }
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    }

    if (is_sub) {
        glTexSubImage2D(GL_TEXTURE_2D, 0, x, y, w, h, gl_fmt, GL_UNSIGNED_BYTE, upload_ptr);
    } else {
        glTexImage2D(GL_TEXTURE_2D, 0, to_gl_internal(fmt), w, h, 0, gl_fmt, GL_UNSIGNED_BYTE, upload_ptr);
    }
    if (repack) free(repack);
}

static RhiTex gl_tex_create_2d(int w, int h, RhiTexFormat fmt, const void *pixels, int row_pitch,
                               RhiFilter min_f, RhiFilter mag_f, RhiWrap wrap) {
    GLuint id = 0;
    glGenTextures(1, &id);
    gl_bind_tex_raw(0, (RhiTex)id, false);
    GLint gm = (wrap == RHI_WRAP_REPEAT) ? GL_REPEAT : GL_CLAMP_TO_EDGE;
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, gm);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, gm);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, (min_f == RHI_FILTER_NEAREST) ? GL_NEAREST : GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, (mag_f == RHI_FILTER_NEAREST) ? GL_NEAREST : GL_LINEAR);
    gl_upload_2d_pitched(false, 0, 0, w, h, fmt, pixels, row_pitch);
    return (RhiTex)id;
}

static RhiTex gl_tex_create_3d(int w, int h, int d, RhiTexFormat fmt, const void *pixels,
                               RhiFilter filter, RhiWrap wrap) {
    GLuint id = 0;
    glGenTextures(1, &id);
    gl_bind_tex_raw(0, (RhiTex)id, true);
    GLint gm = (wrap == RHI_WRAP_REPEAT) ? GL_REPEAT : GL_CLAMP_TO_EDGE;
    GLint gf = (filter == RHI_FILTER_NEAREST) ? GL_NEAREST : GL_LINEAR;
    glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_S, gm);
    glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_T, gm);
    glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_R, gm);
    glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, gf);
    glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, gf);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage3D(GL_TEXTURE_3D, 0, to_gl_internal(fmt), w, h, d, 0, to_gl_fmt(fmt), GL_UNSIGNED_BYTE, pixels);
    return (RhiTex)id;
}

static void gl_tex_update_2d(RhiTex tex, int x, int y, int w, int h, RhiTexFormat fmt, const void *pixels, int row_pitch) {
    gl_bind_tex_raw(0, tex, false);
    gl_upload_2d_pitched(true, x, y, w, h, fmt, pixels, row_pitch);
}

static void gl_tex_set_filter(RhiTex tex, RhiFilter min_f, RhiFilter mag_f) {
    gl_bind_tex_raw(0, tex, false);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, (min_f == RHI_FILTER_NEAREST) ? GL_NEAREST : GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, (mag_f == RHI_FILTER_NEAREST) ? GL_NEAREST : GL_LINEAR);
}

static void gl_tex_set_wrap(RhiTex tex, RhiWrap ws, RhiWrap wt) {
    gl_bind_tex_raw(0, tex, false);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, (ws == RHI_WRAP_REPEAT) ? GL_REPEAT : GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, (wt == RHI_WRAP_REPEAT) ? GL_REPEAT : GL_CLAMP_TO_EDGE);
}

static void gl_tex_destroy(RhiTex tex) {
    if (!tex) return;
    GLuint id = (GLuint)tex;
    glDeleteTextures(1, &id);
    for (int i = 0; i < 4; i++) {
        if (s_active_tex[i] == id) s_active_tex[i] = 0;
    }
}

static void gl_tex_get_size(RhiTex tex, int *w, int *h) {
    GLint gw = 0, gh = 0;
    gl_bind_tex_raw(0, tex, false);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &gw);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &gh);
    if (w) *w = gw;
    if (h) *h = gh;
}

static void gl_tex_read_pixels(RhiTex tex, RhiTexFormat fmt, void *out_pixels) {
    gl_bind_tex_raw(0, tex, false);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glGetTexImage(GL_TEXTURE_2D, 0, to_gl_fmt(fmt), GL_UNSIGNED_BYTE, out_pixels);
}

static RhiFbo gl_fbo_create(int w, int h, int num_textures, RhiTex *out_textures) {
    if (!s_has_fbo || num_textures < 1 || num_textures > 4) return 0;
    GLuint fbo = 0;
    GLenum bufs[4];
    glGenFramebuffersEXT(1, &fbo);
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, fbo);
    for (int i = 0; i < num_textures; i++) {
        RhiTex t = gl_tex_create_2d(w, h, RHI_TEX_FMT_RGBA8, NULL, 0, RHI_FILTER_LINEAR, RHI_FILTER_LINEAR, RHI_WRAP_REPEAT);
        out_textures[i] = t;
        bufs[i] = (GLenum)(GL_COLOR_ATTACHMENT0_EXT + i);
        glFramebufferTexture2DEXT(GL_FRAMEBUFFER_EXT, bufs[i], GL_TEXTURE_2D, (GLuint)t, 0);
    }
    if (num_textures > 1) {
        glDrawBuffers(num_textures, bufs);
    }
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, (GLuint)s_bound_fbo);
    return (RhiFbo)fbo;
}

static void gl_fbo_destroy(RhiFbo fbo) {
    if (!fbo) return;
    GLuint id = (GLuint)fbo;
    glDeleteFramebuffersEXT(1, &id);
    if (s_bound_fbo == fbo) s_bound_fbo = 0;
}

static void gl_fbo_bind(RhiFbo fbo) {
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, (GLuint)fbo);
    s_bound_fbo = fbo;
}

static RhiFbo gl_fbo_get_bound(void) { return s_bound_fbo; }

static void gl_fbo_begin_texture(RhiTex tex, int w, int h) {
    if (!s_scratch_fbo) glGenFramebuffersEXT(1, &s_scratch_fbo);
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, s_scratch_fbo);
    glFramebufferTexture2DEXT(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT, GL_TEXTURE_2D, (GLuint)tex, 0);
    gl_push_viewport();
    gl_set_viewport(0, 0, w, h);
}

static void gl_fbo_end_texture(RhiFbo restore_fbo) {
    glFramebufferTexture2DEXT(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT, GL_TEXTURE_2D, 0, 0);
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, (GLuint)restore_fbo);
    s_bound_fbo = restore_fbo;
    gl_pop_viewport();
}

static RhiShader gl_shader_create(const char *glsl_src, bool is_vertex) {
    if (!s_has_shaders) return 0;
    GLuint sh = glCreateShaderObjectARB(is_vertex ? GL_VERTEX_SHADER : GL_FRAGMENT_SHADER);
    glShaderSourceARB(sh, 1, &glsl_src, 0);
    glCompileShaderARB(sh);
    GLint ok = 0;
    glGetObjectParameterivARB(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        GLint len = 0;
        glGetObjectParameterivARB(sh, GL_INFO_LOG_LENGTH, &len);
        if (len > 0) {
            char *log = (char *)malloc((size_t)len);
            if (log) {
                GLint written = 0;
                glGetInfoLogARB(sh, len, &written, log);
                printf("[RHI:GL] Shader compile error:\n%s\n", log);
                free(log);
            }
        }
        glDeleteObjectARB(sh);
        return 0;
    }
    return (RhiShader)sh;
}

static void gl_shader_destroy(RhiShader sh) {
    if (sh) glDeleteObjectARB((GLuint)sh);
}

static RhiProgram gl_program_create(void) {
    if (!s_has_shaders) return 0;
    return (RhiProgram)glCreateProgramObjectARB();
}

static void gl_program_attach(RhiProgram prog, RhiShader sh) {
    if (prog && sh) glAttachObjectARB((GLuint)prog, (GLuint)sh);
}

static bool gl_program_link(RhiProgram prog) {
    if (!prog) return false;
    glLinkProgramARB((GLuint)prog);
    GLint ok = 0;
    glGetObjectParameterivARB((GLuint)prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        GLint len = 0;
        glGetObjectParameterivARB((GLuint)prog, GL_INFO_LOG_LENGTH, &len);
        if (len > 0) {
            char *log = (char *)malloc((size_t)len);
            if (log) {
                GLint written = 0;
                glGetInfoLogARB((GLuint)prog, len, &written, log);
                printf("[RHI:GL] Program link error:\n%s\n", log);
                free(log);
            }
        }
        return false;
    }
    return true;
}

static void gl_program_destroy(RhiProgram prog) {
    if (prog) {
        if (s_bound_prog == prog) s_bound_prog = 0;
        glDeleteObjectARB((GLuint)prog);
    }
}

static void gl_use_program(RhiProgram prog) {
    if (s_bound_prog != prog) {
        glUseProgramObjectARB((GLuint)prog);
        s_bound_prog = prog;
    }
}

static RhiProgram gl_get_bound_program(void) { return s_bound_prog; }

static int gl_prog_uniform_loc(RhiProgram prog, const char *name) {
    return prog ? glGetUniformLocationARB((GLuint)prog, name) : -1;
}

static int gl_prog_active_uniform_count(RhiProgram prog) {
    if (!prog) return 0;
    GLint count = 0;
    glGetObjectParameterivARB((GLuint)prog, GL_ACTIVE_UNIFORMS, &count);
    return count;
}

static bool gl_prog_active_uniform_info(RhiProgram prog, int idx, char *name_out, int name_cap, int *type_out, int *loc_out) {
    if (!prog) return false;
    GLint size = 0;
    GLsizei len = 0;
    GLenum gtype = 0;
    glGetActiveUniformARB((GLuint)prog, (GLuint)idx, name_cap, &len, &size, &gtype, name_out);
    if (loc_out) *loc_out = glGetUniformLocationARB((GLuint)prog, name_out);
    if (type_out) {
        switch (gtype) {
            case GL_FLOAT:      *type_out = 1; break;
            case GL_FLOAT_VEC2: *type_out = 2; break;
            case GL_FLOAT_VEC3: *type_out = 3; break;
            case GL_FLOAT_VEC4: *type_out = 4; break;
            default:            *type_out = 5; break;
        }
    }
    return true;
}

static void gl_prog_set_1fv(RhiProgram p, int loc, int c, const float *v) { if (p && loc >= 0) glUniform1fvARB(loc, c, v); }
static void gl_prog_set_2fv(RhiProgram p, int loc, int c, const float *v) { if (p && loc >= 0) glUniform2fvARB(loc, c, v); }
static void gl_prog_set_3fv(RhiProgram p, int loc, int c, const float *v) { if (p && loc >= 0) glUniform3fvARB(loc, c, v); }
static void gl_prog_set_4fv(RhiProgram p, int loc, int c, const float *v) { if (p && loc >= 0) glUniform4fvARB(loc, c, v); }
static void gl_prog_set_1iv(RhiProgram p, int loc, int c, const int *v)   { if (p && loc >= 0) glUniform1ivARB(loc, c, v); }

static void gl_draw_vertices(RhiPrimType prim, const RhiVertex *verts, int count) {
    if (!verts || count <= 0) return;
    /* Only sync RHI matrix stack into OpenGL fixed-function matrices when dirty */
    uint32_t mgen = rhi_get_matrix_gen();
    if (mgen != s_last_matrix_gen) {
        float mvp[16];
        rhi_get_mvp(mvp, false);
        glMatrixMode(GL_PROJECTION);
        glLoadMatrixf(mvp);
        glMatrixMode(GL_MODELVIEW);
        glLoadIdentity();
        s_last_matrix_gen = mgen;
    }

    glVertexPointer(3, GL_FLOAT, sizeof(RhiVertex), &verts[0].x);
    glTexCoordPointer(2, GL_FLOAT, sizeof(RhiVertex), &verts[0].u);
    glColorPointer(4, GL_FLOAT, sizeof(RhiVertex), &verts[0].r);
    glDrawArrays(to_gl_prim(prim), 0, count);
    rhi_nb_draws++;
}

static void gl_read_screen_rgb(int x, int y, int w, int h, void *out_rgb) {
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(x, y, w, h, GL_RGB, GL_UNSIGNED_BYTE, out_rgb);
}

static void gl_copy_screen_to_tex(RhiTex dst_tex, int w, int h) {
    gl_bind_tex_raw(0, dst_tex, false);
    glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, w, h);
}

const RhiBackendOps g_rhi_gl_ops = {
    "OpenGL 2.1",
    RHI_BACKEND_OPENGL,
    gl_init,
    gl_shutdown,
    gl_resize,
    gl_set_vsync,
    gl_get_max_tex,
    gl_has_shaders,
    gl_has_fbo,
    gl_has_multitex,
    gl_has_npot,
    gl_begin_frame,
    gl_end_frame,
    gl_flush,
    gl_set_viewport,
    gl_push_viewport,
    gl_pop_viewport,
    gl_set_scissor,
    gl_set_clear_color,
    gl_clear,
    gl_set_blend,
    gl_set_blend_raw,
    gl_set_depth_test,
    gl_tex_create_2d,
    gl_tex_create_3d,
    gl_tex_update_2d,
    gl_tex_set_filter,
    gl_tex_set_wrap,
    gl_tex_destroy,
    gl_bind_tex_raw,
    gl_tex_get_size,
    gl_tex_read_pixels,
    gl_fbo_create,
    gl_fbo_destroy,
    gl_fbo_bind,
    gl_fbo_get_bound,
    gl_fbo_begin_texture,
    gl_fbo_end_texture,
    gl_shader_create,
    gl_shader_destroy,
    gl_program_create,
    gl_program_attach,
    gl_program_link,
    gl_program_destroy,
    gl_use_program,
    gl_get_bound_program,
    gl_prog_uniform_loc,
    gl_prog_active_uniform_count,
    gl_prog_active_uniform_info,
    gl_prog_set_1fv,
    gl_prog_set_2fv,
    gl_prog_set_3fv,
    gl_prog_set_4fv,
    gl_prog_set_1iv,
    gl_draw_vertices,
    gl_read_screen_rgb,
    gl_copy_screen_to_tex
};
