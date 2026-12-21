/*
    T-Engine4 Turbo — RHI Column-Major Matrix Stack
    Matches OpenGL fixed-function matrix math (glOrtho, glTranslatef, glRotatef, glScalef).
    For Vulkan (remap_z_01 = true), remaps clip-space Z from [-1,1] to [0,1] with NO Y-flip.
*/
#include "rhi.h"
#include <math.h>
#include <string.h>

#define MV_STACK_DEPTH 64
#define PR_STACK_DEPTH 16

static float s_mv[MV_STACK_DEPTH][16];
static float s_pr[PR_STACK_DEPTH][16];
static int s_mv_top = 0;
static int s_pr_top = 0;
static RhiMatrixMode s_mode = RHI_MATRIX_MODELVIEW;
static bool s_inited = false;
static uint32_t s_matrix_gen = 1;

uint32_t rhi_get_matrix_gen(void) {
    return s_matrix_gen;
}

static void mat4_identity(float m[16]) {
    memset(m, 0, sizeof(float) * 16);
    m[0] = m[5] = m[10] = m[15] = 1.0f;
}

static void mat4_mul(float out[16], const float a[16], const float b[16]) {
    float r[16];
    for (int col = 0; col < 4; col++) {
        for (int row = 0; row < 4; row++) {
            r[col * 4 + row] =
                a[0 * 4 + row] * b[col * 4 + 0] +
                a[1 * 4 + row] * b[col * 4 + 1] +
                a[2 * 4 + row] * b[col * 4 + 2] +
                a[3 * 4 + row] * b[col * 4 + 3];
        }
    }
    memcpy(out, r, sizeof(r));
}

static void ensure_init(void) {
    if (!s_inited) {
        mat4_identity(s_mv[0]);
        mat4_identity(s_pr[0]);
        s_mv_top = 0;
        s_pr_top = 0;
        s_mode = RHI_MATRIX_MODELVIEW;
        s_inited = true;
    }
}

static float *cur_mat(void) {
    ensure_init();
    return (s_mode == RHI_MATRIX_PROJECTION) ? s_pr[s_pr_top] : s_mv[s_mv_top];
}

void rhi_matrix_mode(RhiMatrixMode mode) {
    ensure_init();
    s_mode = mode;
}

void rhi_load_identity(void) {
    mat4_identity(cur_mat());
    s_matrix_gen++;
}

void rhi_push_matrix(void) {
    ensure_init();
    if (s_mode == RHI_MATRIX_PROJECTION) {
        if (s_pr_top + 1 < PR_STACK_DEPTH) {
            memcpy(s_pr[s_pr_top + 1], s_pr[s_pr_top], sizeof(float) * 16);
            s_pr_top++;
        }
    } else {
        if (s_mv_top + 1 < MV_STACK_DEPTH) {
            memcpy(s_mv[s_mv_top + 1], s_mv[s_mv_top], sizeof(float) * 16);
            s_mv_top++;
        }
    }
}

void rhi_pop_matrix(void) {
    ensure_init();
    if (s_mode == RHI_MATRIX_PROJECTION) {
        if (s_pr_top > 0) { s_pr_top--; s_matrix_gen++; }
    } else {
        if (s_mv_top > 0) { s_mv_top--; s_matrix_gen++; }
    }
}

void rhi_ortho(double l, double r, double b, double t, double n, double f) {
    float o[16];
    mat4_identity(o);
    double rl = (r - l);
    double tb = (t - b);
    double fn = (f - n);
    if (rl == 0.0 || tb == 0.0 || fn == 0.0) return;
    o[0]  = (float)(2.0 / rl);
    o[5]  = (float)(2.0 / tb);
    o[10] = (float)(-2.0 / fn);
    o[12] = (float)(-(r + l) / rl);
    o[13] = (float)(-(t + b) / tb);
    o[14] = (float)(-(f + n) / fn);
    float *m = cur_mat();
    mat4_mul(m, m, o);
    s_matrix_gen++;
}

void rhi_translate(float x, float y, float z) {
    float t[16];
    mat4_identity(t);
    t[12] = x;
    t[13] = y;
    t[14] = z;
    float *m = cur_mat();
    mat4_mul(m, m, t);
    s_matrix_gen++;
}

void rhi_scale(float x, float y, float z) {
    float s[16];
    mat4_identity(s);
    s[0]  = x;
    s[5]  = y;
    s[10] = z;
    float *m = cur_mat();
    mat4_mul(m, m, s);
    s_matrix_gen++;
}

void rhi_rotate(float angle_deg, float x, float y, float z) {
    float len = sqrtf(x * x + y * y + z * z);
    if (len < 1e-6f) return;
    x /= len; y /= len; z /= len;
    float rad = angle_deg * (float)(3.14159265358979323846 / 180.0);
    float c = cosf(rad);
    float s = sinf(rad);
    float ic = 1.0f - c;

    float r[16];
    mat4_identity(r);
    r[0]  = x * x * ic + c;
    r[1]  = y * x * ic + z * s;
    r[2]  = x * z * ic - y * s;
    r[4]  = x * y * ic - z * s;
    r[5]  = y * y * ic + c;
    r[6]  = y * z * ic + x * s;
    r[8]  = x * z * ic + y * s;
    r[9]  = y * z * ic - x * s;
    r[10] = z * z * ic + c;

    float *m = cur_mat();
    mat4_mul(m, m, r);
    s_matrix_gen++;
}

void rhi_get_mvp(float out_mat4[16], bool remap_z_01) {
    ensure_init();
    mat4_mul(out_mat4, s_pr[s_pr_top], s_mv[s_mv_top]);
    if (remap_z_01) {
        /* Map GL clip Z [-1, 1] -> Vulkan clip Z [0, 1] without any Y flip */
        const float z_fix[16] = {
            1.0f, 0.0f, 0.0f, 0.0f,
            0.0f, 1.0f, 0.0f, 0.0f,
            0.0f, 0.0f, 0.5f, 0.0f,
            0.0f, 0.0f, 0.5f, 1.0f
        };
        mat4_mul(out_mat4, z_fix, out_mat4);
    }
}
