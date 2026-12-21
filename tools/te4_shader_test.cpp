/*
    T-Engine4 Turbo — Offline GLSL 1.10 -> Vulkan GLSL 450 / SPIR-V Shader Test Gate
    Tests all real extracted game/DLC/addon shaders + synthetic mod edge cases + disk cache roundtrip.
*/
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "../src/rhi/glsl_transpile.h"

namespace fs = std::filesystem;

static std::string read_file(const fs::path &p) {
    std::ifstream ifs(p, std::ios::binary);
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

int main(int argc, char **argv) {
    if (argc < 2) {
        printf("Usage: te4_shader_test <shader_dir> [cache_dir]\n");
        return 2;
    }
    fs::path shader_dir = argv[1];
    std::string cache_dir = (argc >= 3) ? argv[2] : (shader_dir / "_vk_cache_test").string();
    fs::remove_all(cache_dir);

    te4_glsl_set_cache_dir(cache_dir.c_str());
    te4_glsl_init();

    /* Collect all .vert and .frag files */
    std::vector<fs::path> verts, frags;
    for (auto &e : fs::directory_iterator(shader_dir)) {
        if (!e.is_regular_file()) continue;
        std::string ext = e.path().extension().string();
        if (ext == ".vert") verts.push_back(e.path());
        else if (ext == ".frag") frags.push_back(e.path());
    }
    std::sort(verts.begin(), verts.end());
    std::sort(frags.begin(), frags.end());

    const char *minimal_fs = "void main() { gl_FragColor = vec4(1.0); }\n";
    int pass = 0, fail = 0;

    printf("=== Testing %zu vertex shaders ===\n", verts.size());
    for (auto &vp : verts) {
        std::string vs = read_file(vp);
        Te4TranspiledProgram prog;
        bool hit = false;
        if (te4_glsl_transpile_program(vs.c_str(), minimal_fs, &prog, &hit)) {
            printf("  [PASS] VS %-60s (vs=%zuw fs=%zuw ubo=%u/%u)\n",
                   vp.filename().string().c_str(), prog.vs_spv_words, prog.fs_spv_words,
                   prog.vs_ubo_size, prog.fs_ubo_size);
            te4_glsl_free_program(&prog);
            pass++;
        } else {
            printf("  [FAIL] VS %s\n    %s\n", vp.filename().string().c_str(), prog.error_log);
            fail++;
        }
    }

    printf("=== Testing %zu fragment shaders ===\n", frags.size());
    std::vector<std::pair<std::string, size_t>> cold_sizes;
    for (auto &fp : frags) {
        std::string fs_src = read_file(fp);
        Te4TranspiledProgram prog;
        bool hit = false;
        if (te4_glsl_transpile_program(nullptr, fs_src.c_str(), &prog, &hit)) {
            cold_sizes.push_back({ fs_src, prog.fs_spv_words });
            te4_glsl_free_program(&prog);
            pass++;
        } else {
            printf("  [FAIL] FS %s\n    %s\n", fp.filename().string().c_str(), prog.error_log);
            fail++;
        }
    }

    /* Synthetic edge-case shaders */
    struct SynthCase { const char *name; const char *vs; const char *fs; };
    std::vector<SynthCase> synths = {
        {
            "default_program", nullptr,
            "uniform sampler2D tex;\nvoid main() { gl_FragColor = texture2D(tex, gl_TexCoord[0].xy) * gl_Color; }\n"
        },
        {
            "sample_keyword_and_default_init", nullptr,
            "uniform sampler2D tex;\nuniform float gain = 1.5, bias = -0.25;\nuniform vec3 tint = vec3(1.0, 0.5, 0.25);\n"
            "void main() { vec4 sample = texture2D(tex, gl_TexCoord[0].xy); gl_FragColor = vec4(sample.rgb * tint * gain + bias, sample.a); }\n"
        },
        {
            "sampler3D_and_gles_precision", nullptr,
            "#ifdef GL_ES\nprecision mediump float;\n#endif\n"
            "uniform sampler3D tex3;\nuniform float z = 0.5;\n"
            "void main() { gl_FragColor = texture3D(tex3, vec3(gl_TexCoord[0].xy, z)); }\n"
        },
        {
            "array_uniform_std140", nullptr,
            "uniform float weights[4];\nuniform vec2 offsets[2];\nuniform sampler2D tex;\n"
            "void main() { vec4 c = texture2D(tex, gl_TexCoord[0].xy + offsets[0]) * weights[0]; c += texture2D(tex, gl_TexCoord[0].xy + offsets[1]) * weights[1]; gl_FragColor = c; }\n"
        },
        {
            "vec4_plus_vec3_vert",
            "void main() { gl_Position = gl_ModelViewProjectionMatrix * gl_Vertex+vec3(10.0,10.0,0.0); }\n",
            "void main() { gl_FragColor = gl_Color; }\n"
        },
    };
    printf("=== Testing %zu synthetic edge cases ===\n", synths.size());
    for (auto &sc : synths) {
        Te4TranspiledProgram prog;
        bool hit = false;
        if (te4_glsl_transpile_program(sc.vs, sc.fs, &prog, &hit)) {
            printf("  [PASS] SYNTH %-34s (uniforms=%d vs_ubo=%u fs_ubo=%u smask=0x%x)\n",
                   sc.name, prog.uniform_count, prog.vs_ubo_size, prog.fs_ubo_size, prog.sampler_mask);
            te4_glsl_free_program(&prog);
            pass++;
        } else {
            printf("  [FAIL] SYNTH %s\n    %s\n", sc.name, prog.error_log);
            fail++;
        }
    }

    /* Warm cache roundtrip check (after shutdown, glslang MUST NOT re-initialize!) */
    te4_glsl_shutdown();
    te4_glsl_init();
    int warm_hits = 0, warm_mismatches = 0;
    for (auto &cs : cold_sizes) {
        Te4TranspiledProgram prog;
        bool hit = false;
        if (te4_glsl_transpile_program(nullptr, cs.first.c_str(), &prog, &hit)) {
            if (hit) warm_hits++;
            if (prog.fs_spv_words != cs.second) warm_mismatches++;
            te4_glsl_free_program(&prog);
        } else {
            warm_mismatches++;
        }
    }
    bool lazy_ok = !te4_glsl_was_compiler_inited();
    printf("=== Warm cache check: hits=%d/%zu mismatches=%d glslang_skipped=%s ===\n",
           warm_hits, cold_sizes.size(), warm_mismatches, lazy_ok ? "YES" : "NO");
    te4_glsl_shutdown();

    printf("=== TOTAL: %d PASS, %d FAIL ===\n", pass, fail);
    if (fail > 0 || warm_hits != (int)cold_sizes.size() || warm_mismatches > 0 || !lazy_ok) {
        return 1;
    }
    return 0;
}
