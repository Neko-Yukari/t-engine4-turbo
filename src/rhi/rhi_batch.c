/*
    T-Engine4 Turbo — RHI Geometry Batch & Conversion Helper
    Converts legacy QUADS / TRIANGLE_FAN / short UVs into backend-ready RhiVertex streams
    and provides procedural sphere rendering (retiring gluSphere / -lglu32).
*/
#include "rhi.h"
#include <stdlib.h>
#include <math.h>

int rhi_nb_draws = 0;

static RhiVertex *s_scratch = NULL;
static int s_scratch_cap = 0;

static RhiVertex *ensure_scratch(int need) {
    if (need > s_scratch_cap) {
        int ncap = s_scratch_cap ? s_scratch_cap * 2 : 1024;
        while (ncap < need) ncap *= 2;
        RhiVertex *p = (RhiVertex *)realloc(s_scratch, (size_t)ncap * sizeof(RhiVertex));
        if (!p) return NULL;
        s_scratch = p;
        s_scratch_cap = ncap;
    }
    return s_scratch;
}

void rhi_draw_arrays(RhiPrimType prim, int pos_comps, const float *pos,
                     const float *uv, const short *uv_s16, const float *col, int count) {
    if (!pos || count <= 0) return;

    float def_col[4];
    rhi_get_color(def_col);

    int tri_count = count;
    RhiPrimType out_prim = prim;

    if (prim == RHI_PRIM_QUADS) {
        int quads = count / 4;
        if (quads <= 0) return;
        tri_count = quads * 6;
        out_prim = RHI_PRIM_TRIANGLES;
    } else if (prim == RHI_PRIM_TRIANGLE_FAN) {
        if (count < 3) return;
        tri_count = (count - 2) * 3;
        out_prim = RHI_PRIM_TRIANGLES;
    }

    RhiVertex *dst = ensure_scratch(tri_count);
    if (!dst) return;

    #define FILL_V(outv, idx) do { \
        int _i = (idx); \
        (outv).x = pos[_i * pos_comps + 0]; \
        (outv).y = pos[_i * pos_comps + 1]; \
        (outv).z = (pos_comps >= 3) ? pos[_i * pos_comps + 2] : 0.0f; \
        if (uv) { \
            (outv).u = uv[_i * 2 + 0]; \
            (outv).v = uv[_i * 2 + 1]; \
        } else if (uv_s16) { \
            (outv).u = (float)uv_s16[_i * 2 + 0]; \
            (outv).v = (float)uv_s16[_i * 2 + 1]; \
        } else { \
            (outv).u = 0.0f; \
            (outv).v = 0.0f; \
        } \
        if (col) { \
            (outv).r = col[_i * 4 + 0]; \
            (outv).g = col[_i * 4 + 1]; \
            (outv).b = col[_i * 4 + 2]; \
            (outv).a = col[_i * 4 + 3]; \
        } else { \
            (outv).r = def_col[0]; \
            (outv).g = def_col[1]; \
            (outv).b = def_col[2]; \
            (outv).a = def_col[3]; \
        } \
    } while (0)

    if (prim == RHI_PRIM_QUADS) {
        int quads = count / 4;
        for (int q = 0; q < quads; q++) {
            int b = q * 4;
            int o = q * 6;
            FILL_V(dst[o + 0], b + 0);
            FILL_V(dst[o + 1], b + 1);
            FILL_V(dst[o + 2], b + 2);
            FILL_V(dst[o + 3], b + 0);
            FILL_V(dst[o + 4], b + 2);
            FILL_V(dst[o + 5], b + 3);
        }
    } else if (prim == RHI_PRIM_TRIANGLE_FAN) {
        for (int i = 1; i < count - 1; i++) {
            int o = (i - 1) * 3;
            FILL_V(dst[o + 0], 0);
            FILL_V(dst[o + 1], i);
            FILL_V(dst[o + 2], i + 1);
        }
    } else {
        for (int i = 0; i < count; i++) {
            FILL_V(dst[i], i);
        }
    }

    #undef FILL_V
    rhi_draw_vertices(out_prim, dst, tri_count);
}

void rhi_draw_sphere(float radius, int slices, int stacks) {
    if (slices < 4) slices = 4;
    if (stacks < 2) stacks = 2;
    int total = slices * stacks * 6;
    RhiVertex *verts = ensure_scratch(total);
    if (!verts) return;

    float col[4];
    rhi_get_color(col);

    const float pi = 3.14159265358979323846f;
    int k = 0;
    for (int st = 0; st < stacks; st++) {
        float v0 = (float)st / (float)stacks;
        float v1 = (float)(st + 1) / (float)stacks;
        float phi0 = v0 * pi;
        float phi1 = v1 * pi;
        float sinp0 = sinf(phi0), cosp0 = cosf(phi0);
        float sinp1 = sinf(phi1), cosp1 = cosf(phi1);

        for (int sl = 0; sl < slices; sl++) {
            float u0 = (float)sl / (float)slices;
            float u1 = (float)(sl + 1) / (float)slices;
            float th0 = u0 * 2.0f * pi;
            float th1 = u1 * 2.0f * pi;
            float sint0 = sinf(th0), cost0 = cosf(th0);
            float sint1 = sinf(th1), cost1 = cosf(th1);

            RhiVertex a = { radius * sinp0 * cost0, radius * sinp0 * sint0, radius * cosp0, u0, v0, col[0], col[1], col[2], col[3] };
            RhiVertex b = { radius * sinp1 * cost0, radius * sinp1 * sint0, radius * cosp1, u0, v1, col[0], col[1], col[2], col[3] };
            RhiVertex c = { radius * sinp1 * cost1, radius * sinp1 * sint1, radius * cosp1, u1, v1, col[0], col[1], col[2], col[3] };
            RhiVertex d = { radius * sinp0 * cost1, radius * sinp0 * sint1, radius * cosp0, u1, v0, col[0], col[1], col[2], col[3] };

            verts[k++] = a;
            verts[k++] = b;
            verts[k++] = c;
            verts[k++] = a;
            verts[k++] = c;
            verts[k++] = d;
        }
    }
    rhi_draw_vertices(RHI_PRIM_TRIANGLES, verts, k);
}
