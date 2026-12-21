/*
    T-Engine4 Turbo — GLSL 1.10 -> Vulkan GLSL 450 / SPIR-V Transpiler & Atomic Disk Cache
    Targets Vulkan 1.1 / SPIR-V 1.3 using static glslang 14.3.0.
    Initializes glslang lazily on the first cache miss so warm launches pay zero compiler RAM.
*/
#include "glsl_transpile.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cctype>
#include <string>
#include <vector>
#include <algorithm>
#include <sstream>

#include "glslang/Public/ShaderLang.h"
#include "glslang/Public/ResourceLimits.h"
#include "SPIRV/GlslangToSpv.h"

#ifdef _WIN32
#include <windows.h>
#include <direct.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

static bool g_glslang_inited = false;
static std::string g_cache_dir;

static const uint32_t CACHE_MAGIC = 0x4B563454u; /* "T4VK" */

/* ---- Simple CRC32 ---- */
static uint32_t te4_crc32(const uint8_t *data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) {
            uint32_t mask = -(int32_t)(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

/* ---- 128-bit FNV-1a-style hash (two independent 64-bit lanes) ---- */
static void te4_hash128(const char *vs, const char *fs, uint32_t version, uint64_t out[2]) {
    uint64_t h1 = 14695981039346656037ull ^ (uint64_t)version;
    uint64_t h2 = 0x9E3779B97F4A7C15ull ^ ((uint64_t)version * 0xBF58476D1CE4E5B9ull);
    auto feed = [&](const char *s, uint8_t tag) {
        h1 ^= tag; h1 *= 1099511628211ull;
        h2 ^= tag; h2 *= 0x94D049BB133111EBull;
        if (!s) return;
        for (const uint8_t *p = (const uint8_t *)s; *p; p++) {
            h1 ^= *p; h1 *= 1099511628211ull;
            h2 ^= *p; h2 = (h2 << 13) | (h2 >> 51); h2 *= 0x94D049BB133111EBull;
        }
    };
    feed(vs, 0x11);
    feed(fs, 0x22);
    out[0] = h1;
    out[1] = h2;
}

static std::string get_default_cache_dir() {
#ifdef _WIN32
    const char *prof = std::getenv("USERPROFILE");
    if (prof && *prof) {
        return std::string(prof) + "\\T-Engine\\4.0\\shader_cache_vk";
    }
    const char *app = std::getenv("APPDATA");
    if (app && *app) {
        return std::string(app) + "\\T-Engine\\4.0\\shader_cache_vk";
    }
#else
    const char *home = std::getenv("HOME");
    if (home && *home) {
        return std::string(home) + "/.t-engine/4.0/shader_cache_vk";
    }
#endif
    return "shader_cache_vk";
}

static void mkdirs(const std::string &path) {
    if (path.empty()) return;
    std::string cur;
    for (size_t i = 0; i < path.size(); i++) {
        char c = path[i];
        cur.push_back(c);
        if (c == '/' || c == '\\' || i + 1 == path.size()) {
            if (cur.size() <= 2) continue;
            if (cur.size() == 3 && cur[1] == ':' && (cur[2] == '\\' || cur[2] == '/')) continue;
#ifdef _WIN32
            CreateDirectoryA(cur.c_str(), NULL);
#else
            mkdir(cur.c_str(), 0755);
#endif
        }
    }
}

void te4_glsl_init(void) {
    if (g_cache_dir.empty()) {
        g_cache_dir = get_default_cache_dir();
    }
    /* Deliberately lazy: do NOT call glslang::InitializeProcess() here! */
}

static void ensure_glslang_inited(void) {
    if (!g_glslang_inited) {
        glslang::InitializeProcess();
        g_glslang_inited = true;
    }
}

bool te4_glsl_was_compiler_inited(void) {
    return g_glslang_inited;
}

void te4_glsl_shutdown(void) {
    if (g_glslang_inited) {
        glslang::FinalizeProcess();
        g_glslang_inited = false;
    }
}

void te4_glsl_set_cache_dir(const char *dir) {
    if (dir && *dir) g_cache_dir = dir;
}

void te4_glsl_free_program(Te4TranspiledProgram *p) {
    if (!p) return;
    free(p->vs_spv);
    free(p->fs_spv);
    memset(p, 0, sizeof(*p));
}

/* ---- Disk cache read/write ---- */
#pragma pack(push, 1)
struct CacheHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t vs_words;
    uint32_t fs_words;
    uint32_t uniform_count;
    uint32_t vs_ubo_size;
    uint32_t fs_ubo_size;
    uint32_t sampler_mask;
    uint8_t  sampler_is_3d[TE4_MAX_SAMPLERS];
};
#pragma pack(pop)

static std::string make_cache_path(const char *vs, const char *fs) {
    if (g_cache_dir.empty()) g_cache_dir = get_default_cache_dir();
    uint64_t h[2];
    te4_hash128(vs, fs, TE4_TRANSPILER_VERSION, h);
    char name[64];
    snprintf(name, sizeof(name), "%016llx%016llx.spvcache",
             (unsigned long long)h[0], (unsigned long long)h[1]);
#ifdef _WIN32
    return g_cache_dir + "\\" + name;
#else
    return g_cache_dir + "/" + name;
#endif
}

static bool load_cache(const std::string &path, Te4TranspiledProgram *out) {
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long fsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsz < (long)(sizeof(CacheHeader) + sizeof(uint32_t))) { fclose(f); return false; }
    std::vector<uint8_t> buf((size_t)fsz);
    if (fread(buf.data(), 1, (size_t)fsz, f) != (size_t)fsz) { fclose(f); return false; }
    fclose(f);

    uint32_t stored_crc = 0;
    memcpy(&stored_crc, buf.data() + fsz - 4, 4);
    uint32_t calc_crc = te4_crc32(buf.data(), (size_t)fsz - 4);
    if (stored_crc != calc_crc) return false;

    CacheHeader hdr;
    memcpy(&hdr, buf.data(), sizeof(hdr));
    if (hdr.magic != CACHE_MAGIC || hdr.version != TE4_TRANSPILER_VERSION) return false;
    if (hdr.uniform_count > TE4_MAX_UNIFORMS) return false;

    size_t expected = sizeof(CacheHeader)
                    + (size_t)hdr.uniform_count * sizeof(Te4UniformInfo)
                    + (size_t)hdr.vs_words * 4
                    + (size_t)hdr.fs_words * 4
                    + 4;
    if (expected != (size_t)fsz) return false;

    const uint8_t *p = buf.data() + sizeof(CacheHeader);
    memset(out, 0, sizeof(*out));
    out->uniform_count = (int)hdr.uniform_count;
    out->vs_ubo_size = hdr.vs_ubo_size;
    out->fs_ubo_size = hdr.fs_ubo_size;
    out->sampler_mask = hdr.sampler_mask;
    memcpy(out->sampler_is_3d, hdr.sampler_is_3d, sizeof(out->sampler_is_3d));
    if (hdr.uniform_count > 0) {
        size_t ubytes = (size_t)hdr.uniform_count * sizeof(Te4UniformInfo);
        memcpy(out->uniforms, p, ubytes);
        p += ubytes;
    }
    if (hdr.vs_words > 0) {
        size_t bytes = (size_t)hdr.vs_words * 4;
        out->vs_spv = (uint32_t *)malloc(bytes);
        if (!out->vs_spv) return false;
        memcpy(out->vs_spv, p, bytes);
        out->vs_spv_words = hdr.vs_words;
        p += bytes;
    }
    if (hdr.fs_words > 0) {
        size_t bytes = (size_t)hdr.fs_words * 4;
        out->fs_spv = (uint32_t *)malloc(bytes);
        if (!out->fs_spv) { te4_glsl_free_program(out); return false; }
        memcpy(out->fs_spv, p, bytes);
        out->fs_spv_words = hdr.fs_words;
    }
    return true;
}

static void save_cache_atomic(const std::string &path, const Te4TranspiledProgram *p) {
    mkdirs(g_cache_dir);
    CacheHeader hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = CACHE_MAGIC;
    hdr.version = TE4_TRANSPILER_VERSION;
    hdr.vs_words = (uint32_t)p->vs_spv_words;
    hdr.fs_words = (uint32_t)p->fs_spv_words;
    hdr.uniform_count = (uint32_t)p->uniform_count;
    hdr.vs_ubo_size = p->vs_ubo_size;
    hdr.fs_ubo_size = p->fs_ubo_size;
    hdr.sampler_mask = p->sampler_mask;
    memcpy(hdr.sampler_is_3d, p->sampler_is_3d, sizeof(hdr.sampler_is_3d));

    std::vector<uint8_t> buf;
    buf.reserve(sizeof(hdr) + (size_t)p->uniform_count * sizeof(Te4UniformInfo) + (p->vs_spv_words + p->fs_spv_words) * 4 + 4);
    auto append = [&](const void *src, size_t n) {
        const uint8_t *b = (const uint8_t *)src;
        buf.insert(buf.end(), b, b + n);
    };
    append(&hdr, sizeof(hdr));
    if (p->uniform_count > 0) {
        append(p->uniforms, (size_t)p->uniform_count * sizeof(Te4UniformInfo));
    }
    if (p->vs_spv_words > 0) append(p->vs_spv, p->vs_spv_words * 4);
    if (p->fs_spv_words > 0) append(p->fs_spv, p->fs_spv_words * 4);
    uint32_t crc = te4_crc32(buf.data(), buf.size());
    append(&crc, 4);

#ifdef _WIN32
    unsigned long pid = (unsigned long)GetCurrentProcessId();
#else
    unsigned long pid = (unsigned long)getpid();
#endif
    std::string tmp = path + ".tmp." + std::to_string(pid);
    FILE *f = fopen(tmp.c_str(), "wb");
    if (!f) return;
    bool ok = (fwrite(buf.data(), 1, buf.size(), f) == buf.size());
    fflush(f);
    fclose(f);
    if (!ok) {
        std::remove(tmp.c_str());
        return;
    }
#ifdef _WIN32
    if (!MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::remove(tmp.c_str());
    }
#else
    if (rename(tmp.c_str(), path.c_str()) != 0) {
        std::remove(tmp.c_str());
    }
#endif
}

/* ---- Lexing & GLSL 1.10 -> 450 helpers ---- */
static inline bool is_ident_char(char c) {
    return std::isalnum((unsigned char)c) || c == '_';
}

static std::string trim_str(const std::string &s) {
    size_t a = 0;
    while (a < s.size() && std::isspace((unsigned char)s[a])) a++;
    size_t b = s.size();
    while (b > a && std::isspace((unsigned char)s[b - 1])) b--;
    return s.substr(a, b - a);
}

/* Strip single-line and block comments while preserving newlines and normalizing CRLF -> LF */
static std::string strip_comments(const std::string &src) {
    std::string out;
    out.reserve(src.size());
    for (size_t i = 0; i < src.size(); ) {
        if (src[i] == '\r') {
            i++;
        } else if (src[i] == '/' && i + 1 < src.size() && src[i + 1] == '/') {
            while (i < src.size() && src[i] != '\n') i++;
        } else if (src[i] == '/' && i + 1 < src.size() && src[i + 1] == '*') {
            i += 2;
            while (i + 1 < src.size() && !(src[i] == '*' && src[i + 1] == '/')) {
                if (src[i] == '\n') out.push_back('\n');
                i++;
            }
            if (i + 1 < src.size()) i += 2;
        } else {
            out.push_back(src[i++]);
        }
    }
    return out;
}

/* Remove #version, #extension GL_EXT_gpu_shader4, and #ifdef GL_ES ... #endif blocks */
static std::string strip_legacy_directives(const std::string &src) {
    std::istringstream iss(src);
    std::string line, out;
    int skip_gles_depth = 0;
    while (std::getline(iss, line)) {
        std::string t = trim_str(line);
        if (skip_gles_depth > 0) {
            if (t.rfind("#if", 0) == 0) {
                skip_gles_depth++;
            } else if (t.rfind("#endif", 0) == 0) {
                skip_gles_depth--;
            } else if (t.rfind("#else", 0) == 0 && skip_gles_depth == 1) {
                skip_gles_depth = 0; /* Keep #else branch if any; handle closing #endif naturally */
            }
            out.push_back('\n');
            continue;
        }
        if (t.rfind("#version", 0) == 0 ||
            t.find("GL_EXT_gpu_shader4") != std::string::npos) {
            out.push_back('\n');
            continue;
        }
        if (t.rfind("#ifdef GL_ES", 0) == 0 || t.rfind("#ifdef  GL_ES", 0) == 0) {
            skip_gles_depth = 1;
            out.push_back('\n');
            continue;
        }
        if (t.rfind("precision ", 0) == 0 && t.find(';') != std::string::npos) {
            out.push_back('\n');
            continue;
        }
        out += line;
        out.push_back('\n');
    }
    return out;
}

static std::vector<std::string> split_top_commas(const std::string &s);

/* Word-boundary replacement, optionally skipping:
   - occurrences immediately preceded by '.' (member access)
   - struct member declarations (inside `struct Name { ... }`)
   - occurrences immediately followed by '(' (built-in function call)
   - `#define` macro names and matching macro parameter names inside the macro body
   - local variable shadowing inside function `{ ... }` bodies */
static std::string replace_ident(const std::string &src, const std::string &from,
                                 const std::string &to, bool skip_member_dot,
                                 bool skip_struct_decls = false,
                                 bool skip_before_lparen = false,
                                 bool handle_pp_and_shadow = false) {
    std::string out;
    out.reserve(src.size() + 64);
    const size_t flen = from.size();
    bool in_struct_body = false;
    int struct_brace_depth = 0;
    bool pending_struct = false;

    bool at_line_start = true;
    bool in_pp_define = false;
    bool pp_shadowed = false;
    bool pp_header_done = false;

    /* Simple single-level shadow tracking for local declarations matching `from` */
    int brace_depth = 0;
    int shadow_depth = -1;

    for (size_t i = 0; i < src.size(); ) {
        char ch = src[i];
        if (handle_pp_and_shadow) {
            if (at_line_start && ch == '#') {
                size_t k = i + 1;
                while (k < src.size() && (src[k] == ' ' || src[k] == '\t')) k++;
                if (src.compare(k, 6, "define") == 0) {
                    in_pp_define = true;
                    pp_shadowed = false;
                    pp_header_done = false;
                    size_t m = k + 6;
                    while (m < src.size() && (src[m] == ' ' || src[m] == '\t')) m++;
                    /* Skip macro name itself */
                    size_t mn_end = m;
                    while (mn_end < src.size() && is_ident_char(src[mn_end])) mn_end++;
                    if (mn_end < src.size() && src[mn_end] == '(') {
                        /* Function-like macro: check parameter list */
                        size_t rp = src.find(')', mn_end);
                        if (rp != std::string::npos) {
                            std::string plist = src.substr(mn_end + 1, rp - mn_end - 1);
                            std::istringstream pss(plist);
                            std::string ptok;
                            while (std::getline(pss, ptok, ',')) {
                                if (trim_str(ptok) == from) { pp_shadowed = true; break; }
                            }
                            out.append(src, i, rp + 1 - i);
                            i = rp + 1;
                            at_line_start = false;
                            pp_header_done = true;
                            continue;
                        }
                    } else {
                        out.append(src, i, mn_end - i);
                        i = mn_end;
                        at_line_start = false;
                        pp_header_done = true;
                        continue;
                    }
                }
            }
            if (ch == '\n') {
                bool cont = false;
                size_t b = i;
                while (b > 0 && (src[b - 1] == ' ' || src[b - 1] == '\t')) b--;
                if (b > 0 && src[b - 1] == '\\') cont = true;
                if (!cont) { in_pp_define = false; pp_shadowed = false; pp_header_done = false; }
                at_line_start = true;
                out.push_back(src[i++]);
                continue;
            }
            if (!std::isspace((unsigned char)ch)) at_line_start = false;
            if (in_pp_define && pp_shadowed) {
                out.push_back(src[i++]);
                continue;
            }
            /* Track brace depth & detect local variable declaration shadowing `from` */
            if (!in_pp_define) {
                if (ch == '{') {
                    brace_depth++;
                } else if (ch == '}') {
                    if (shadow_depth == brace_depth) shadow_depth = -1;
                    if (brace_depth > 0) brace_depth--;
                } else if (ch == ';' && shadow_depth == brace_depth) {
                    /* Keep shadow active until closing brace of the declaring block! */
                }
                if (brace_depth > 0 && shadow_depth < 0) {
                    /* Check if a local declaration starts right here: `<type> <ident>` containing `from` */
                    for (const char *tn : { "float", "int", "bool", "vec2", "vec3", "vec4", "ivec2", "ivec3", "ivec4" }) {
                        size_t tl = strlen(tn);
                        if (((i == 0) || !is_ident_char(src[i - 1])) &&
                            src.compare(i, tl, tn) == 0 &&
                            i + tl < src.size() && std::isspace((unsigned char)src[i + tl])) {
                            size_t semi = src.find(';', i + tl);
                            if (semi != std::string::npos) {
                                std::string drest = src.substr(i + tl, semi - (i + tl));
                                for (const std::string &part : split_top_commas(drest)) {
                                    size_t eq = part.find('=');
                                    std::string vname = trim_str(eq == std::string::npos ? part : part.substr(0, eq));
                                    if (vname == from) {
                                        shadow_depth = brace_depth;
                                        break;
                                    }
                                }
                            }
                            break;
                        }
                    }
                }
                if (shadow_depth >= 0) {
                    out.push_back(src[i++]);
                    continue;
                }
            }
        }
        if (skip_struct_decls) {
            if (!in_struct_body && !pending_struct &&
                ((i == 0) || !is_ident_char(src[i - 1])) &&
                src.compare(i, 6, "struct") == 0 &&
                i + 6 < src.size() && std::isspace((unsigned char)src[i + 6])) {
                pending_struct = true;
            }
            if (pending_struct && src[i] == '{') {
                pending_struct = false;
                in_struct_body = true;
                struct_brace_depth = 1;
                out.push_back(src[i++]);
                continue;
            }
            if (in_struct_body) {
                if (src[i] == '{') struct_brace_depth++;
                else if (src[i] == '}') {
                    struct_brace_depth--;
                    if (struct_brace_depth == 0) in_struct_body = false;
                }
                out.push_back(src[i++]);
                continue;
            }
        }
        if (src.compare(i, flen, from) == 0) {
            bool left_ok = (i == 0) || !is_ident_char(src[i - 1]);
            if (left_ok && skip_member_dot && i > 0) {
                size_t k = i;
                while (k > 0 && std::isspace((unsigned char)src[k - 1])) k--;
                if (k > 0 && src[k - 1] == '.') left_ok = false;
            }
            bool right_ok = (i + flen >= src.size()) || !is_ident_char(src[i + flen]);
            if (right_ok && skip_before_lparen) {
                size_t k = i + flen;
                while (k < src.size() && std::isspace((unsigned char)src[k])) k++;
                if (k < src.size() && src[k] == '(') right_ok = false;
            }
            if (left_ok && right_ok) {
                out += to;
                i += flen;
                continue;
            }
        }
        out.push_back(src[i++]);
    }
    return out;
}

/* Simple substring replacement */
static std::string replace_all(const std::string &src, const std::string &from, const std::string &to) {
    std::string out;
    out.reserve(src.size());
    size_t pos = 0, found;
    while ((found = src.find(from, pos)) != std::string::npos) {
        out.append(src, pos, found - pos);
        out += to;
        pos = found + from.size();
    }
    out.append(src, pos, src.size() - pos);
    return out;
}

/* Fix `gl_Vertex + vec3(a, b, c)` typo found in cloud_anim.vert & resources.vert */
static std::string fix_vec4_plus_vec3(const std::string &src) {
    std::string out = src;
    size_t pos = 0;
    while ((pos = out.find("vec3(", pos)) != std::string::npos) {
        size_t back = pos;
        while (back > 0 && std::isspace((unsigned char)out[back - 1])) back--;
        if (back > 0 && (out[back - 1] == '+' || out[back - 1] == '-')) {
            size_t b2 = back - 1;
            while (b2 > 0 && std::isspace((unsigned char)out[b2 - 1])) b2--;
            const std::string gv = "gl_Vertex";
            if (b2 >= gv.size() && out.compare(b2 - gv.size(), gv.size(), gv) == 0) {
                /* Find matching ')' */
                int depth = 1;
                size_t j = pos + 5;
                while (j < out.size() && depth > 0) {
                    if (out[j] == '(') depth++;
                    else if (out[j] == ')') depth--;
                    j++;
                }
                if (depth == 0) {
                    std::string inner = out.substr(pos + 5, j - 1 - (pos + 5));
                    std::string repl = "vec4(" + inner + ", 0.0)";
                    out.replace(pos, j - pos, repl);
                    pos += repl.size();
                    continue;
                }
            }
        }
        pos += 5;
    }
    return out;
}

struct ParsedUniform {
    std::string type_str;
    std::string name;
    uint32_t array_len;
    bool has_default;
    float default_val[4];
    uint32_t te4_type;
};

static uint32_t type_from_str(const std::string &t) {
    if (t == "float")     return TE4_UNIFORM_FLOAT;
    if (t == "vec2")      return TE4_UNIFORM_VEC2;
    if (t == "vec3")      return TE4_UNIFORM_VEC3;
    if (t == "vec4")      return TE4_UNIFORM_VEC4;
    if (t == "int")       return TE4_UNIFORM_INT;
    if (t == "bool")      return TE4_UNIFORM_INT;
    if (t == "sampler2D") return TE4_UNIFORM_SAMPLER2D;
    if (t == "sampler3D") return TE4_UNIFORM_SAMPLER3D;
    return 0;
}

static bool parse_default_expr(const std::string &expr, uint32_t type, float out[4]) {
    out[0] = out[1] = out[2] = out[3] = 0.0f;
    std::string e = trim_str(expr);
    if (e.empty()) return false;
    if (type == TE4_UNIFORM_FLOAT || type == TE4_UNIFORM_INT) {
        if (e == "true") { out[0] = 1.0f; return true; }
        if (e == "false") { out[0] = 0.0f; return true; }
        char *end = nullptr;
        float v = strtof(e.c_str(), &end);
        if (end != e.c_str()) { out[0] = v; return true; }
        return false;
    }
    size_t lp = e.find('(');
    size_t rp = e.rfind(')');
    if (lp == std::string::npos || rp == std::string::npos || rp <= lp) return false;
    std::string args = e.substr(lp + 1, rp - lp - 1);
    std::istringstream iss(args);
    std::string tok;
    int idx = 0;
    while (std::getline(iss, tok, ',') && idx < 4) {
        std::string tt = trim_str(tok);
        char *end = nullptr;
        float v = strtof(tt.c_str(), &end);
        if (end == tt.c_str()) return false;
        out[idx++] = v;
    }
    if (idx == 1) {
        /* vecN(x) broadcast */
        out[1] = out[2] = out[3] = out[0];
        return true;
    }
    return idx > 0;
}

/* Split comma-separated uniform declarators respecting parentheses */
static std::vector<std::string> split_top_commas(const std::string &s) {
    std::vector<std::string> parts;
    int depth = 0;
    size_t start = 0;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '(' || s[i] == '[') depth++;
        else if (s[i] == ')' || s[i] == ']') depth--;
        else if (s[i] == ',' && depth == 0) {
            parts.push_back(trim_str(s.substr(start, i - start)));
            start = i + 1;
        }
    }
    parts.push_back(trim_str(s.substr(start)));
    return parts;
}

/* Extract all top-level `uniform ...;` declarations and remove them from body */
static std::string extract_uniforms(const std::string &src, std::vector<ParsedUniform> &out_uniforms) {
    std::string out;
    out.reserve(src.size());
    size_t i = 0;
    while (i < src.size()) {
        bool left_ok = (i == 0) || !is_ident_char(src[i - 1]);
        if (left_ok && src.compare(i, 7, "uniform") == 0 &&
            (i + 7 >= src.size() || std::isspace((unsigned char)src[i + 7]))) {
            size_t semi = src.find(';', i);
            if (semi != std::string::npos) {
                std::string decl = trim_str(src.substr(i + 7, semi - (i + 7)));
                /* Skip optional precision qualifiers like mediump/highp/lowp */
                for (const char *pq : { "highp ", "mediump ", "lowp " }) {
                    if (decl.rfind(pq, 0) == 0) decl = trim_str(decl.substr(strlen(pq)));
                }
                size_t sp = 0;
                while (sp < decl.size() && !std::isspace((unsigned char)decl[sp])) sp++;
                std::string type_s = decl.substr(0, sp);
                std::string rest = trim_str(decl.substr(sp));
                uint32_t t = type_from_str(type_s);
                if (t != 0 && !rest.empty()) {
                    for (const std::string &item : split_top_commas(rest)) {
                        if (item.empty()) continue;
                        ParsedUniform u{};
                        u.type_str = type_s;
                        u.te4_type = t;
                        u.array_len = 1;
                        size_t eq = item.find('=');
                        std::string lhs = trim_str(eq == std::string::npos ? item : item.substr(0, eq));
                        std::string rhs = (eq == std::string::npos) ? "" : trim_str(item.substr(eq + 1));
                        size_t lb = lhs.find('[');
                        if (lb != std::string::npos) {
                            size_t rb = lhs.find(']', lb);
                            u.name = trim_str(lhs.substr(0, lb));
                            if (rb != std::string::npos) {
                                std::string len_s = trim_str(lhs.substr(lb + 1, rb - lb - 1));
                                int n = atoi(len_s.c_str());
                                if (n > 0) u.array_len = (uint32_t)n;
                            }
                        } else {
                            u.name = lhs;
                        }
                        if (!rhs.empty()) {
                            u.has_default = parse_default_expr(rhs, t, u.default_val);
                        }
                        out_uniforms.push_back(u);
                    }
                    /* Preserve newlines to keep diagnostics clean */
                    for (size_t k = i; k <= semi; k++) {
                        if (src[k] == '\n') out.push_back('\n');
                    }
                    i = semi + 1;
                    continue;
                }
            }
        }
        out.push_back(src[i++]);
    }
    return out;
}

static uint32_t align_up(uint32_t v, uint32_t a) {
    return (v + a - 1u) & ~(a - 1u);
}

static void std140_layout_member(uint32_t te4_type, uint32_t array_len, uint32_t &cursor,
                                 uint32_t *out_offset, uint32_t *out_size, uint32_t *out_stride) {
    if (array_len > 1) {
        cursor = align_up(cursor, 16);
        *out_offset = cursor;
        *out_stride = 16;
        *out_size = array_len * 16;
        cursor += *out_size;
        return;
    }
    uint32_t align = 4, sz = 4;
    switch (te4_type) {
        case TE4_UNIFORM_FLOAT:
        case TE4_UNIFORM_INT:   align = 4;  sz = 4;  break;
        case TE4_UNIFORM_VEC2:  align = 8;  sz = 8;  break;
        case TE4_UNIFORM_VEC3:  align = 16; sz = 12; break;
        case TE4_UNIFORM_VEC4:  align = 16; sz = 16; break;
        default:                align = 16; sz = 16; break;
    }
    cursor = align_up(cursor, align);
    *out_offset = cursor;
    *out_size = sz;
    *out_stride = sz;
    cursor += sz;
}

static std::string transpile_stage(const char *raw_src, bool is_vs,
                                   const std::vector<ParsedUniform> &uniforms,
                                   const std::vector<int> &sampler_bindings,
                                   const std::string &ubo_block_name,
                                   const std::string &ubo_inst_name,
                                   int ubo_binding,
                                   bool include_mvp) {
    std::string body = strip_comments(raw_src);
    body = strip_legacy_directives(body);
    std::vector<ParsedUniform> dummy;
    body = extract_uniforms(body, dummy);

    /* Sanitize GLSL 450 reserved word `sample` used in 5 real ToME shaders */
    body = replace_ident(body, "sample", "_te4_sample", true);
    /* Sanitize struct field named `length` (e.g. firearcs.frag ArcSettings.length)
       without touching the built-in length(...) function call. */
    body = replace_ident(body, "length", "_te4_length", false, false, true);

    if (is_vs) {
        body = fix_vec4_plus_vec3(body);
        body = replace_ident(body, "gl_Vertex", "vec4(_te4_in_pos, 1.0)", false);
        body = replace_ident(body, "gl_MultiTexCoord0", "vec4(_te4_in_uv, 0.0, 1.0)", false);
        body = replace_ident(body, "gl_Color", "_te4_in_color", false);
        body = replace_all(body, "gl_TexCoord[0]", "_te4_v_texcoord0");
        body = replace_ident(body, "gl_FrontColor", "_te4_v_color", false);
        body = replace_ident(body, "gl_ModelViewProjectionMatrix", ubo_inst_name + ".u_mvp", false);
        body = replace_all(body, "ftransform()", "(" + ubo_inst_name + ".u_mvp * vec4(_te4_in_pos, 1.0))");
    } else {
        body = replace_all(body, "gl_TexCoord[0]", "_te4_v_texcoord0");
        body = replace_ident(body, "gl_Color", "_te4_v_color", false);
        body = replace_ident(body, "gl_FragColor", "_te4_frag_color", false);
        body = replace_ident(body, "texture2D", "texture", false);
        body = replace_ident(body, "texture3D", "texture", false);
        body = replace_ident(body, "texture2DLod", "textureLod", false);
        body = replace_ident(body, "texture2DProj", "textureProj", false);
    }

    /* Replace non-sampler uniform names with UBO instance accesses (skip .member, struct decls & #define lines) */
    for (size_t i = 0; i < uniforms.size(); i++) {
        const auto &u = uniforms[i];
        if (u.te4_type == TE4_UNIFORM_SAMPLER2D || u.te4_type == TE4_UNIFORM_SAMPLER3D) continue;
        body = replace_ident(body, u.name, ubo_inst_name + "." + u.name, true, true, false, true);
    }

    /* Build GLSL 450 header */
    std::ostringstream hdr;
    hdr << "#version 450\n";
    if (is_vs) {
        hdr << "layout(location = 0) in vec3 _te4_in_pos;\n";
        hdr << "layout(location = 1) in vec2 _te4_in_uv;\n";
        hdr << "layout(location = 2) in vec4 _te4_in_color;\n";
        hdr << "layout(location = 0) out vec4 _te4_v_texcoord0;\n";
        hdr << "layout(location = 1) out vec4 _te4_v_color;\n";
    } else {
        hdr << "layout(location = 0) in vec4 _te4_v_texcoord0;\n";
        hdr << "layout(location = 1) in vec4 _te4_v_color;\n";
        hdr << "layout(location = 0) out vec4 _te4_frag_color;\n";
    }

    /* Emit UBO if needed */
    bool has_ubo_member = include_mvp;
    for (const auto &u : uniforms) {
        if (u.te4_type != TE4_UNIFORM_SAMPLER2D && u.te4_type != TE4_UNIFORM_SAMPLER3D) {
            has_ubo_member = true;
            break;
        }
    }
    if (has_ubo_member) {
        hdr << "layout(set = 0, binding = " << ubo_binding << ", std140) uniform " << ubo_block_name << " {\n";
        if (include_mvp) {
            hdr << "    mat4 u_mvp;\n";
        }
        for (const auto &u : uniforms) {
            if (u.te4_type == TE4_UNIFORM_SAMPLER2D || u.te4_type == TE4_UNIFORM_SAMPLER3D) continue;
            std::string emit_t = (u.type_str == "bool") ? "int" : u.type_str;
            if (u.array_len > 1) {
                hdr << "    " << emit_t << " " << u.name << "[" << u.array_len << "];\n";
            } else {
                hdr << "    " << emit_t << " " << u.name << ";\n";
            }
        }
        hdr << "} " << ubo_inst_name << ";\n";
    }

    /* Emit samplers */
    for (size_t i = 0; i < uniforms.size(); i++) {
        const auto &u = uniforms[i];
        if (u.te4_type != TE4_UNIFORM_SAMPLER2D && u.te4_type != TE4_UNIFORM_SAMPLER3D) continue;
        hdr << "layout(set = 0, binding = " << sampler_bindings[i] << ") uniform "
            << u.type_str << " " << u.name << ";\n";
    }

    /* Ensure custom VS initializes _te4_v_texcoord0 and _te4_v_color even if it omits writing them */
    if (is_vs) {
        bool writes_tc = (body.find("_te4_v_texcoord0") != std::string::npos);
        bool writes_col = (body.find("_te4_v_color") != std::string::npos);
        if (!writes_tc || !writes_col) {
            size_t mp = body.find("main");
            if (mp != std::string::npos) {
                size_t brace = body.find('{', mp);
                if (brace != std::string::npos) {
                    std::string inject = "\n";
                    if (!writes_tc)  inject += "    _te4_v_texcoord0 = vec4(_te4_in_uv, 0.0, 1.0);\n";
                    if (!writes_col) inject += "    _te4_v_color = _te4_in_color;\n";
                    body.insert(brace + 1, inject);
                }
            }
        }
    }

    return hdr.str() + body;
}

static void add_or_merge_uniform(Te4TranspiledProgram *out, const ParsedUniform &u,
                                 bool is_vs, uint32_t offset, uint32_t size, uint32_t stride,
                                 int32_t binding, int32_t default_unit) {
    /* If already exists from VS and now seen in FS, merge flags if sampler */
    for (int i = 0; i < out->uniform_count; i++) {
        if (strcmp(out->uniforms[i].name, u.name.c_str()) == 0) {
            if (is_vs) out->uniforms[i].in_vs = 1;
            else out->uniforms[i].in_fs = 1;
            return;
        }
    }
    if (out->uniform_count >= TE4_MAX_UNIFORMS) return;
    Te4UniformInfo &dst = out->uniforms[out->uniform_count++];
    memset(&dst, 0, sizeof(dst));
    strncpy(dst.name, u.name.c_str(), sizeof(dst.name) - 1);
    dst.type = u.te4_type;
    dst.offset = offset;
    dst.size = size;
    dst.array_len = u.array_len;
    dst.array_stride = stride;
    dst.binding = binding;
    dst.default_unit = default_unit;
    dst.in_vs = is_vs ? 1 : 0;
    dst.in_fs = is_vs ? 0 : 1;
    dst.has_default = u.has_default ? 1 : 0;
    memcpy(dst.default_val, u.default_val, sizeof(dst.default_val));
}

static const char *DEFAULT_VS_110 =
    "void main() {\n"
    "    gl_TexCoord[0] = gl_MultiTexCoord0;\n"
    "    gl_FrontColor = gl_Color;\n"
    "    gl_Position = gl_ModelViewProjectionMatrix * gl_Vertex;\n"
    "}\n";

static const char *DEFAULT_FS_110 =
    "uniform sampler2D tex;\n"
    "void main() {\n"
    "    gl_FragColor = texture2D(tex, gl_TexCoord[0].xy) * gl_Color;\n"
    "}\n";

bool te4_glsl_transpile_program(const char *vs_src_or_null, const char *fs_src,
                                Te4TranspiledProgram *out, bool *out_cache_hit) {
    if (!out || !fs_src) return false;
    memset(out, 0, sizeof(*out));
    if (out_cache_hit) *out_cache_hit = false;

    const char *vs_src = (vs_src_or_null && *vs_src_or_null) ? vs_src_or_null : DEFAULT_VS_110;
    std::string cache_path = make_cache_path(vs_src, fs_src);
    if (load_cache(cache_path, out)) {
        if (out_cache_hit) *out_cache_hit = true;
        return true;
    }

    ensure_glslang_inited();

    /* 1. Extract uniforms from both stages */
    std::vector<ParsedUniform> vs_uniforms, fs_uniforms;
    extract_uniforms(strip_legacy_directives(strip_comments(vs_src)), vs_uniforms);
    extract_uniforms(strip_legacy_directives(strip_comments(fs_src)), fs_uniforms);

    /* 2. Assign sampler bindings (shared across stages by name, bindings 2..5) */
    std::vector<std::string> sampler_names;
    std::vector<int> vs_sbindings(vs_uniforms.size(), -1);
    std::vector<int> fs_sbindings(fs_uniforms.size(), -1);
    auto assign_sampler = [&](const ParsedUniform &u) -> int {
        for (size_t k = 0; k < sampler_names.size(); k++) {
            if (sampler_names[k] == u.name) return 2 + (int)k;
        }
        int slot = (int)sampler_names.size();
        if (slot >= TE4_MAX_SAMPLERS) return 2 + (TE4_MAX_SAMPLERS - 1);
        sampler_names.push_back(u.name);
        out->sampler_mask |= (1u << slot);
        out->sampler_is_3d[slot] = (u.te4_type == TE4_UNIFORM_SAMPLER3D) ? 1 : 0;
        return 2 + slot;
    };

    /* 3. Compute std140 UBO layouts */
    uint32_t vs_cursor = 64; /* mat4 u_mvp at offset 0 */
    for (size_t i = 0; i < vs_uniforms.size(); i++) {
        const auto &u = vs_uniforms[i];
        if (u.te4_type == TE4_UNIFORM_SAMPLER2D || u.te4_type == TE4_UNIFORM_SAMPLER3D) {
            int b = assign_sampler(u);
            vs_sbindings[i] = b;
            add_or_merge_uniform(out, u, true, 0, 0, 0, b, b - 2);
        } else {
            uint32_t off = 0, sz = 0, str = 0;
            std140_layout_member(u.te4_type, u.array_len, vs_cursor, &off, &sz, &str);
            add_or_merge_uniform(out, u, true, off, sz, str, -1, -1);
        }
    }
    out->vs_ubo_size = align_up(vs_cursor, 16);

    uint32_t fs_cursor = 0;
    for (size_t i = 0; i < fs_uniforms.size(); i++) {
        const auto &u = fs_uniforms[i];
        if (u.te4_type == TE4_UNIFORM_SAMPLER2D || u.te4_type == TE4_UNIFORM_SAMPLER3D) {
            int b = assign_sampler(u);
            fs_sbindings[i] = b;
            add_or_merge_uniform(out, u, false, 0, 0, 0, b, b - 2);
        } else {
            uint32_t off = 0, sz = 0, str = 0;
            std140_layout_member(u.te4_type, u.array_len, fs_cursor, &off, &sz, &str);
            add_or_merge_uniform(out, u, false, off, sz, str, -1, -1);
        }
    }
    out->fs_ubo_size = fs_cursor > 0 ? align_up(fs_cursor, 16) : 0;

    /* 4. Transpile both stages to Vulkan GLSL 450 */
    std::string vs_450 = transpile_stage(vs_src, true,  vs_uniforms, vs_sbindings, "Te4VsUbo", "_te4_vs", 0, true);
    std::string fs_450 = transpile_stage(fs_src, false, fs_uniforms, fs_sbindings, "Te4FsUbo", "_te4_fs", 1, false);

    /* 5. Compile with glslang */
    EShMessages messages = (EShMessages)(EShMsgSpvRules | EShMsgVulkanRules);
    const TBuiltInResource *res = GetDefaultResources();

    glslang::TShader vs_shader(EShLangVertex);
    const char *vs_c = vs_450.c_str();
    vs_shader.setStrings(&vs_c, 1);
    vs_shader.setEnvInput(glslang::EShSourceGlsl, EShLangVertex, glslang::EShClientVulkan, 110);
    vs_shader.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_1);
    vs_shader.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_3);
    if (!vs_shader.parse(res, 450, false, messages)) {
        snprintf(out->error_log, sizeof(out->error_log), "VS parse error: %s", vs_shader.getInfoLog());
        return false;
    }

    glslang::TShader fs_shader(EShLangFragment);
    const char *fs_c = fs_450.c_str();
    fs_shader.setStrings(&fs_c, 1);
    fs_shader.setEnvInput(glslang::EShSourceGlsl, EShLangFragment, glslang::EShClientVulkan, 110);
    fs_shader.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_1);
    fs_shader.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_3);
    if (!fs_shader.parse(res, 450, false, messages)) {
        snprintf(out->error_log, sizeof(out->error_log), "FS parse error: %s", fs_shader.getInfoLog());
        return false;
    }

    glslang::TProgram program;
    program.addShader(&vs_shader);
    program.addShader(&fs_shader);
    if (!program.link(messages)) {
        snprintf(out->error_log, sizeof(out->error_log), "Link error: %s", program.getInfoLog());
        return false;
    }

    /* 6. Cross-check UBO offsets against glslang reflection */
    program.buildReflection();
    int num_u = program.getNumLiveUniformVariables();
    for (int i = 0; i < num_u; i++) {
        const char *rname = program.getUniformName(i);
        if (!rname) continue;
        int roff = program.getUniformBufferOffset(i);
        if (roff < 0) continue;
        const char *dot = strchr(rname, '.');
        const char *short_name = dot ? (dot + 1) : rname;
        /* Strip trailing [0] if array */
        std::string clean_name(short_name);
        size_t br = clean_name.find('[');
        if (br != std::string::npos) clean_name = clean_name.substr(0, br);
        for (int j = 0; j < out->uniform_count; j++) {
            if (clean_name == out->uniforms[j].name) {
                out->uniforms[j].offset = (uint32_t)roff;
                break;
            }
        }
    }

    /* 7. Emit SPIR-V */
    std::vector<uint32_t> vs_spv, fs_spv;
    spv::SpvBuildLogger logger;
    glslang::SpvOptions opts;
    opts.disableOptimizer = false;
    glslang::GlslangToSpv(*program.getIntermediate(EShLangVertex), vs_spv, &logger, &opts);
    glslang::GlslangToSpv(*program.getIntermediate(EShLangFragment), fs_spv, &logger, &opts);
    if (vs_spv.empty() || fs_spv.empty()) {
        snprintf(out->error_log, sizeof(out->error_log), "SPIR-V emit produced empty binary");
        return false;
    }

    out->vs_spv = (uint32_t *)malloc(vs_spv.size() * 4);
    out->fs_spv = (uint32_t *)malloc(fs_spv.size() * 4);
    if (!out->vs_spv || !out->fs_spv) {
        te4_glsl_free_program(out);
        snprintf(out->error_log, sizeof(out->error_log), "Out of memory allocating SPIR-V buffers");
        return false;
    }
    memcpy(out->vs_spv, vs_spv.data(), vs_spv.size() * 4);
    memcpy(out->fs_spv, fs_spv.data(), fs_spv.size() * 4);
    out->vs_spv_words = vs_spv.size();
    out->fs_spv_words = fs_spv.size();

    save_cache_atomic(cache_path, out);
    return true;
}

bool te4_glsl_transpile_default_program(Te4TranspiledProgram *out) {
    bool hit = false;
    return te4_glsl_transpile_program(DEFAULT_VS_110, DEFAULT_FS_110, out, &hit);
}
