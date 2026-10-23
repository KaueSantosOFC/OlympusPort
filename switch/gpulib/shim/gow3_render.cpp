// gow3 (Switch): OpenGL 4.3 renderer for the GNM command stream, modeled on shadPS4's Vulkan
// rasterizer (vk_rasterizer.cpp) at a much smaller scale:
//  - a program per (vertex shader, pixel shader, rect list) with bindings numbered pipeline
//    wide like shadPS4 (vertex stage first), GLSL from gow3_shader.cpp;
//  - render targets as GL textures keyed by guest address, attached to cached framebuffers;
//  - per draw: PushData in a uniform block, guest buffers copied into a streaming SSBO;
//  - rect lists through a generated geometry shader (shadPS4 uses a tessellation shader);
//  - clip control upper-left / zero-to-one, so coordinates follow the Vulkan convention.
//  - guest textures detiled on the CPU at a reduced mip (gow3_texture.cpp); render targets
//    sampled as their own GL texture.
// Not done yet: compute, memory write-back.
#include <chrono>
#include <glad/glad.h>
#include <EGL/egl.h>
#include <cstdio>
#include <cstdlib>
#include <malloc.h>
#include <unistd.h>
#include <sys/stat.h>
#include <cstring>
#include <cmath>
#include <algorithm>
#include <map>
#include <optional>
#include <vector>
#include <memory>
#include <string>
#include <tuple>
#include <initializer_list>
#include <unordered_map>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include "gow3_render.h"
#include "gow3_shader_internal.h"
#include "gow3_texture.h"
#include "gow3_render_common.h"
#include "shader_recompiler/frontend/fetch_shader.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/resource.h"
#include "video_core/amdgpu/regs.h"
#include "video_core/amdgpu/gow3_msaa.h"

const char* gow3_shader_last_message();
extern "C" char* fake_heap_end; /* libnx: end of the region the newlib heap grows into */

namespace {

using AmdGpu::Regs;
using Shader::HwStage;

void (*g_log)(const char*) = nullptr;
bool g_draw_enabled = true; /* sdmc:/switch/gow3/no_render: state tracking only */
bool g_draw_calls = true;   /* sdmc:/switch/gow3/no_draw_calls: programs built, nothing drawn (debug) */
bool g_gpu_draws = true;    /* sdmc:/switch/gow3/no_gpu_draws: everything but glDraw* (debug) */
/* Render targets at half the guest size (540p for 1080p): a quarter of the memory. Shaders turn
 * gl_FragCoord back into native coordinates through PushData::scene_size.
 * sdmc:/switch/gow3/full_res keeps the native size. */
float g_scale = 0.5f;
/* Only targets of at least ScaledMin guest pixels on a side are reduced: in the small ones
 * (luminance and bloom chains) a 1-pixel viewport would shrink below a pixel and draw nothing */
constexpr uint32_t ScaledMin = 960;
float g_draw_scale = 0.5f; /* the scale of the draw's targets */
bool g_no_depth = false;      /* sdmc:/switch/gow3/no_depth: depth test off (debug) */
bool g_test_quad = false;     /* sdmc:/switch/gow3/test_quad: a red triangle on the shown target (debug) */
bool g_magenta_ps = false;    /* sdmc:/switch/gow3/magenta_ps: every pixel shader replaced (debug) */
GLuint g_samples_query[2] = {};
int g_query_slot = 0;
bool g_query_active = false;
uint64_t g_samples_last = 0;  /* samples that passed in the last measured frame */
bool g_flip_winding = false; /* sdmc:/switch/gow3/flip_winding: the other front face (debug) */
const char* volatile g_stage = "init"; /* what the GPU thread is doing, for the watchdog */
bool g_textures = true;      /* sdmc:/switch/gow3/no_textures: placeholders only (debug) */
bool g_srgb_writes = false;   /* GL_FRAMEBUFFER_SRGB on for draws (turned off around blits) */
bool g_no_loop_guard = false; /* sdmc:/switch/gow3/no_loop_guard: shader loops unbounded (debug) */
bool g_show_busiest = false; /* sdmc:/switch/gow3/show_busiest: present the most drawn target (debug) */
std::unordered_map<uint64_t, uint32_t> g_frame_target_draws; /* color target 0 address -> draws */
uint32_t g_frame_draws = 0;  /* draws of the frame being built */
bool g_trace = false;        /* this frame's draws go to the log (dump_targets frames) */
std::string g_trace_buf;     /* shader buffers of the draw being traced */
std::string g_trace_tex;     /* texture bindings of the draw being traced */
int g_trace_draw = 0;
/* A traced frame logs its first TraceHead draws and the ones from g_trace_tail on: the post
 * processing (bloom, tone mapping, HUD) is at the end of a 5000-draw gameplay frame */
constexpr int TraceHead = 150, TraceTail = 500;
int g_trace_tail = TraceHead;
uint32_t g_frame_calls = 0; /* draws of the frame being built (counted like g_trace_draw) */
bool g_dump_targets = false; /* sdmc:/switch/gow3/dump_targets: every render target to PPM at a few frames */
std::unordered_map<uint64_t, uint32_t> g_frame_all_draws;   /* any attachment address -> draws */
Gow3RenderStats g_stats{};
int g_window_w = 1280, g_window_h = 720;

void Log(const std::string& message) {
    if (g_log) g_log(message.c_str());
}

void Trace(const std::string& message) {
    if (g_trace && (g_trace_draw < TraceHead || g_trace_draw >= g_trace_tail)) Log("  draw " + std::to_string(g_trace_draw) + ": " + message);
}

std::string Hex(uint64_t v) {
    char b[24];
    std::snprintf(b, sizeof(b), "0x%llx", (unsigned long long)v);
    return b;
}

/* --------------------------------------------------------------------------------------------
 * Render targets
 * ------------------------------------------------------------------------------------------ */

struct FormatMap {
    GLenum internal;
    bool depth;
};

FormatMap ColorFormat(AmdGpu::DataFormat d, AmdGpu::NumberFormat n) {
    using DF = AmdGpu::DataFormat;
    using NF = AmdGpu::NumberFormat;
    const bool flt = n == NF::Float;
    switch (d) {
    case DF::Format8: return {GL_R8, false};
    case DF::Format8_8: return {GL_RG8, false};
    case DF::Format8_8_8_8: return {n == NF::Srgb ? GLenum(GL_SRGB8_ALPHA8) : GLenum(GL_RGBA8), false};
    case DF::Format16: return {flt ? GLenum(GL_R16F) : GLenum(GL_R16), false};
    case DF::Format16_16: return {flt ? GLenum(GL_RG16F) : GLenum(GL_RG16), false};
    case DF::Format16_16_16_16: return {flt ? GLenum(GL_RGBA16F) : GLenum(GL_RGBA16), false};
    case DF::Format32: return {GL_R32F, false};
    case DF::Format32_32: return {GL_RG32F, false};
    case DF::Format32_32_32_32: return {GL_RGBA32F, false};
    case DF::Format2_10_10_10: return {GL_RGB10_A2, false};
    case DF::Format10_11_11:
    case DF::Format11_11_10: return {GL_R11F_G11F_B10F, false};
    default: return {GL_RGBA8, false};
    }
}

/* Storage of one guest surface; the PS4 reads and writes the same memory with different formats
 * of one size class (unorm/sRGB), which become texture views of that storage. */
struct Target {
    GLuint texture = 0;               /* storage, in `format` */
    uint32_t width = 0, height = 0;
    GLenum format = 0;
    float scale = 1.f;                /* storage size / guest size */
    std::map<GLenum, GLuint> views;   /* other formats of the same class */
};
std::unordered_map<uint64_t, Target> g_targets; /* by guest address */
uint64_t g_target_bytes = 0;                    /* GPU memory of the targets */

/* mallinfo walks the whole heap under the malloc lock: ~12 ms with Hades' heap (session 218: 2.3%
 * of the GPU thread's samples in __malloc_update_mallinfo, every thread that allocates stopped
 * meanwhile, twice a second from the texture budget alone). The value is kept for 5 s. */
size_t HeapFreeMB() {
    static std::atomic<int64_t> last_ms{-1000000};
    static std::atomic<size_t> last_mb{0};
    const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    int64_t then = last_ms.load(std::memory_order_relaxed);
    if (now - then < 5000) return last_mb.load(std::memory_order_relaxed);
    if (!last_ms.compare_exchange_strong(then, now)) return last_mb.load(std::memory_order_relaxed); /* another thread measures */
    const struct mallinfo mi = mallinfo();
    const char* top = static_cast<const char*>(sbrk(0));
    const size_t room = fake_heap_end > top ? size_t(fake_heap_end - top) : 0;
    const size_t mb = (size_t(mi.fordblks) + room) >> 20;
    last_mb.store(mb, std::memory_order_relaxed);
    return mb;
}

uint64_t TexelBytes(GLenum f) {
    switch (f) {
    case GL_RGBA16F: case GL_RGBA16: case GL_RG32F: return 8;
    case GL_RGBA32F: return 16;
    case GL_RG8: case GL_R16F: case GL_R16: return 2;
    case GL_R8: return 1;
    default: return 4;
    }
}

/* Framebuffers by attachment set */
std::map<std::tuple<GLuint, GLuint, GLuint, GLuint, GLuint>, GLuint> g_framebuffers;

/* GL view classes: formats a texture view may reinterpret (bits per texel must match) */
int ViewClass(GLenum f) {
    switch (f) {
    case GL_RGBA8: case GL_SRGB8_ALPHA8: case GL_RGB10_A2: case GL_R11F_G11F_B10F: case GL_RG16F: case GL_RG16:
    case GL_R32F: return 32;
    case GL_RGBA16F: case GL_RGBA16: case GL_RG32F: return 64;
    case GL_RGBA32F: return 128;
    case GL_RG8: case GL_R16F: case GL_R16: return 16;
    case GL_R8: return 8;
    default: return -int(f); /* depth and anything else: no views */
    }
}

/* Deletes GL objects of a storage and every framebuffer that used them */
void Release(Target& t) {
    std::vector<GLuint> names{t.texture};
    for (auto& [fmt, view] : t.views) names.push_back(view);
    for (auto it = g_framebuffers.begin(); it != g_framebuffers.end();) {
        const auto& k = it->first;
        bool uses = false;
        for (GLuint n : names)
            uses |= std::get<0>(k) == n || std::get<1>(k) == n || std::get<2>(k) == n || std::get<3>(k) == n ||
                    std::get<4>(k) == n;
        if (uses) {
            glDeleteFramebuffers(1, &it->second);
            it = g_framebuffers.erase(it);
        } else {
            ++it;
        }
    }
    glDeleteTextures(GLsizei(names.size()), names.data());
    g_target_bytes -= uint64_t(t.width) * t.height * TexelBytes(t.format);
    t = Target{};
}

/* Texture name to attach/sample for `address` in `format` */
GLuint GetTarget(uint64_t address, uint32_t width, uint32_t height, GLenum format) {
    const float scale = std::max(width, height) >= ScaledMin ? g_scale : 1.f;
    width = std::max<uint32_t>(1, uint32_t(width * scale + 0.5f));
    height = std::max<uint32_t>(1, uint32_t(height * scale + 0.5f));
    auto& t = g_targets[address];
    if (t.texture && (t.width != width || t.height != height || ViewClass(t.format) != ViewClass(format)))
        Release(t);
    if (!t.texture) {
        glGenTextures(1, &t.texture);
        glBindTexture(GL_TEXTURE_2D, t.texture);
        glTexStorage2D(GL_TEXTURE_2D, 1, format, width, height);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        t.width = width;
        t.height = height;
        t.format = format;
        t.scale = scale;
        g_stats.targets++;
        g_target_bytes += uint64_t(width) * height * TexelBytes(format);
        if (g_stats.targets <= 64) {
            char msg[128];
            std::snprintf(msg, sizeof(msg), "alvo %u: 0x%llx %ux%u formato 0x%x", g_stats.targets,
                          (unsigned long long)address, width, height, format);
            Log(msg);
        }
    }
    if (format == t.format) return t.texture;
    auto& view = t.views[format];
    if (!view) {
        glGenTextures(1, &view);
        glTextureView(view, GL_TEXTURE_2D, t.texture, format, 0, 1, 0, 1);
    }
    return view;
}

GLuint GetFramebuffer(const GLuint color[4], GLuint depth) {
    const auto key = std::make_tuple(color[0], color[1], color[2], color[3], depth);
    auto it = g_framebuffers.find(key);
    if (it != g_framebuffers.end()) return it->second;
    GLuint fbo;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    GLenum bufs[4];
    for (int i = 0; i < 4; i++) {
        if (color[i]) glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + i, GL_TEXTURE_2D, color[i], 0);
        bufs[i] = color[i] ? GL_COLOR_ATTACHMENT0 + i : GL_NONE;
    }
    if (depth) glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, depth, 0);
    glDrawBuffers(4, bufs);
    const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
        static int reports;
        if (reports++ < 16) {
            char msg[96];
            std::snprintf(msg, sizeof(msg), "framebuffer incompleto 0x%x (cor %u, profundidade %u)", status, color[0], depth);
            Log(msg);
        }
    }
    g_framebuffers[key] = fbo;
    return fbo;
}

/* --------------------------------------------------------------------------------------------
 * Programs
 * ------------------------------------------------------------------------------------------ */

/* Base type of a vertex shader input: vec4 (float conversion) or ivec4/uvec4 (integers) */
enum class InputKind : u8 { Float, Int, Uint };

/* GLSL compile and link on the compile thread (a shared GL context): ~0.8 s per program on the
 * console, which on the GPU thread stopped the game for minutes when a level loaded. Draws of a
 * program still being built are skipped. */
struct Program;

/* A program translated and built on the compile thread: the GPU thread leaves the Program alone
 * until `done` */
struct CompileJob {
    Program* p = nullptr;
    /* the draw's registers, for a translation on the compile thread; null when the GPU thread
     * translated it (a variant) and only the sources below are built */
    std::unique_ptr<AmdGpu::Regs> regs;
    std::string vs, gs, ps;
    bool rect = false;
    GLuint program = 0;
    std::string error, stage;
    std::chrono::steady_clock::time_point queued;
    int wait_ms = 0, translate_ms = 0, gl_ms = 0; /* in the queue, translating, compiling */
    bool cached = false;                          /* built ahead from the shader cache */
    bool binary = false;                          /* loaded from a program binary */
    std::atomic<bool> done{false};
};

struct Program {
    GLuint program = 0;
    bool failed = false;
    std::shared_ptr<CompileJob> job; /* being compiled on the compile thread */
    unsigned number = 0;
    std::chrono::steady_clock::time_point created;
    bool first_draw = true;
    Gow3::TranslatedStage vs, ps;
    GLint base_instance_loc = -1;
    GLint tex_scale_loc = -1; /* gow3_tex_scale[]: storage size / guest size per texture unit */
    std::optional<Shader::Gcn::FetchShaderData> fetch; /* vertex attributes */
    uint64_t spec = 0; /* Specialization() of the descriptors it was translated with */
    int variants = 0;  /* first translation: variants made for other descriptors */
    InputKind inputs[32] = {};
    /* texture units the program samples and the GL target of each (filled with placeholders until
     * guest textures are bound: an empty unit is undefined behaviour on the GPU) */
    std::vector<std::pair<int, GLenum>> sampler_units;
};

/* 1x1 white placeholder textures per GL target (and a depth one for shadow samplers) */
GLuint Placeholder(GLenum target) {
    static std::map<GLenum, GLuint> made;
    auto& tex = made[target];
    if (tex) return tex;
    glGenTextures(1, &tex);
    const GLenum bind = target == 0x8DD0 ? GL_TEXTURE_2D : target; /* shadow: a depth 2D texture */
    glBindTexture(bind, tex);
    /* white until guest textures are bound: surfaces show their shading instead of black */
    static const uint32_t black = 0xffffffff;
    switch (target) {
    case GL_TEXTURE_2D_ARRAY:
    case GL_TEXTURE_3D:
        glTexStorage3D(bind, 1, GL_RGBA8, 1, 1, 1);
        glTexSubImage3D(bind, 0, 0, 0, 0, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, &black);
        break;
    case GL_TEXTURE_2D_MULTISAMPLE:
        glTexStorage2DMultisample(bind, 1, GL_RGBA8, 1, 1, GL_TRUE);
        break;
    case GL_TEXTURE_CUBE_MAP:
        glTexStorage2D(bind, 1, GL_RGBA8, 1, 1);
        for (int f = 0; f < 6; f++)
            glTexSubImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, 0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, &black);
        break;
    case 0x8DD0: /* shadow */
        glTexStorage2D(bind, 1, GL_DEPTH_COMPONENT32F, 1, 1);
        glTexParameteri(bind, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
        break;
    default:
        glTexStorage2D(bind, 1, GL_RGBA8, 1, 1);
        glTexSubImage2D(bind, 0, 0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, &black);
        break;
    }
    if (target != GL_TEXTURE_2D_MULTISAMPLE) {
        glTexParameteri(bind, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(bind, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    }
    return tex;
}

/* Texture units of a stage and the GL target of each */
void FindSamplerUnits(const std::string& glsl, std::vector<std::pair<int, GLenum>>& out) {
    using K = Gow3Common::SamplerKind;
    std::vector<std::pair<int, K>> kinds;
    Gow3Common::FindSamplerUnits(glsl, kinds);
    for (const auto& [unit, kind] : kinds) {
        if (kind == K::Tex1D) continue; /* never listed here before: GL leaves the unit at texture 0 */
        const GLenum target = kind == K::Tex2DArray ? GLenum(GL_TEXTURE_2D_ARRAY)
                              : kind == K::Tex2DMS  ? GLenum(GL_TEXTURE_2D_MULTISAMPLE)
                              : kind == K::Shadow   ? GLenum(0x8DD0)
                              : kind == K::Tex3D    ? GLenum(GL_TEXTURE_3D)
                              : kind == K::Cube     ? GLenum(GL_TEXTURE_CUBE_MAP)
                                                    : GLenum(GL_TEXTURE_2D);
        out.emplace_back(unit, target);
    }
}

struct ProgramKey {
    uint64_t vs_addr, ps_addr;
    bool rect;
    uint64_t ps_targets; /* color buffer formats the pixel shader exports to */
    uint64_t spec;       /* 0: the first translation; else a variant for other descriptors */
    bool operator<(const ProgramKey& o) const {
        return std::tie(vs_addr, ps_addr, rect, ps_targets, spec) < std::tie(o.vs_addr, o.ps_addr, o.rect, o.ps_targets, o.spec);
    }
};
std::map<ProgramKey, std::unique_ptr<Program>> g_programs;

GLuint Compile(GLenum kind, const std::string& src, std::string& error) {
    GLuint sh = glCreateShader(kind);
    const char* p = src.c_str();
    glShaderSource(sh, 1, &p, nullptr);
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512] = "";
        glGetShaderInfoLog(sh, sizeof(log), nullptr, log);
        error = log;
        glDeleteShader(sh);
        return 0;
    }
    return sh;
}

using Gow3Common::GuardLoops;
using Gow3Common::MatchInterpolation;
using Gow3Common::RectListGeometryShader;
using Gow3Common::ScaleTexelFetches;
constexpr int MaxTextureUnits = Gow3Common::MaxTextureUnits;

uint64_t Specialization(Program& p, const Regs& regs) {
    return Gow3Common::Specialization(p.vs, p.ps, p.fetch, regs);
}

/* Compiles and links a program (on the compile thread, or on the GPU thread without it) */
GLuint BuildGl(const std::string& vs_src, const std::string& gs_src, const std::string& ps_src, std::string& error,
               std::string& stage) {
    GLuint vs = 0, gs = 0, ps = 0, program = 0;
    stage = "GLSL VS";
    vs = Compile(GL_VERTEX_SHADER, vs_src, error);
    if (error.empty() && !gs_src.empty()) {
        stage = "GS rect list";
        gs = Compile(GL_GEOMETRY_SHADER, gs_src, error);
    }
    if (error.empty()) {
        stage = "GLSL PS";
        ps = Compile(GL_FRAGMENT_SHADER, ps_src, error);
    }
    if (error.empty()) {
        stage = "link";
        program = glCreateProgram();
        glAttachShader(program, vs);
        if (gs) glAttachShader(program, gs);
        glAttachShader(program, ps);
        glLinkProgram(program);
        GLint ok = 0;
        glGetProgramiv(program, GL_LINK_STATUS, &ok);
        if (!ok) {
            char log[512] = "";
            glGetProgramInfoLog(program, sizeof(log), nullptr, log);
            error = log;
            glDeleteProgram(program);
            program = 0;
        }
    }
    /* detached, the compiled shaders (their IR) are freed now instead of with the program */
    for (GLuint sh : {vs, gs, ps}) {
        if (!sh) continue;
        if (program) glDetachShader(program, sh);
        glDeleteShader(sh);
    }
    return program;
}

std::mutex g_jobs_lock;
std::condition_variable g_jobs_cv;
std::deque<std::shared_ptr<CompileJob>> g_jobs;
std::atomic<bool> g_async{false}, g_async_quit{false};
std::atomic<int> g_jobs_pending{0};

int MsSince(std::chrono::steady_clock::time_point t) {
    return int(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t).count());
}

/* After the link: GL state of the program, on the GPU thread */
Program* FinishProgram(Program& p, GLuint program, const std::string& error, const std::string& stage,
                       const std::string& timing) {
    p.program = program;
    if (!error.empty()) {
        p.failed = true;
        g_stats.program_failures++;
        if (g_stats.program_failures <= 32) {
            char head[96];
            std::snprintf(head, sizeof(head), "programa %u falhou (%s): ", p.number, stage.c_str());
            Log(head + error.substr(0, 300));
        }
        return nullptr;
    }
    /* PushData: uniform block at binding 0 in both stages */
    const GLuint block = glGetUniformBlockIndex(p.program, "AuxData");
    if (block != GL_INVALID_INDEX) glUniformBlockBinding(p.program, block, 0);
    p.base_instance_loc = glGetUniformLocation(p.program, "SPIRV_Cross_BaseInstance");
    p.tex_scale_loc = glGetUniformLocation(p.program, "gow3_tex_scale");
    g_stats.programs++;
    Log("programa " + std::to_string(p.number) + " pronto em " + std::to_string(MsSince(p.created)) + " ms (" + timing +
        "; heap livre: " + std::to_string(HeapFreeMB()) + " MB)");
    return &p;
}

/* Translation and everything the draws need from the sources (either thread). The GLSL to build
 * is left in vs/gs/ps. */
bool PrepareProgram(Program& p, const Regs& regs, bool rect, std::string& vs, std::string& gs, std::string& ps,
                    std::string& error, std::string& stage) {
    stage = "traducao VS";
    try {
        Shader::Backend::Bindings bindings{};
        int units = 0, images = 0;
        p.vs = Gow3::TranslateStage(regs, HwStage::Vertex, bindings, units, images, "vs_");
        stage = "traducao PS";
        p.ps = Gow3::TranslateStage(regs, HwStage::Fragment, bindings, units, images, "ps_");
    } catch (const std::exception& e) {
        error = e.what();
    } catch (...) {
        error = gow3_shader_last_message();
    }
    if (!error.empty()) return false;
    MatchInterpolation(p.vs.glsl, p.ps.glsl);
    ScaleTexelFetches(p.vs.glsl);
    ScaleTexelFetches(p.ps.glsl);
    if (!g_no_loop_guard) {
        GuardLoops(p.vs.glsl);
        GuardLoops(p.ps.glsl);
    }
    static const bool dump_glsl = [] { /* debug: every program's GLSL */
        FILE* flag = std::fopen("sdmc:/switch/gow3/dump_glsl", "r");
        if (flag) std::fclose(flag);
        return flag != nullptr;
    }();
    if (dump_glsl) {
        mkdir("sdmc:/switch/gow3/glsl", 0777);
        for (int i = 0; i < 2; i++) {
            char path[96];
            std::snprintf(path, sizeof(path), "sdmc:/switch/gow3/glsl/p%03u_%s.glsl", p.number, i ? "ps" : "vs");
            if (FILE* f = std::fopen(path, "w")) {
                std::fputs(i ? p.ps.glsl.c_str() : p.vs.glsl.c_str(), f);
                std::fclose(f);
            }
        }
    }
    /* what the draws need from the sources, before they go to the compiler */
    FindSamplerUnits(p.vs.glsl, p.sampler_units);
    FindSamplerUnits(p.ps.glsl, p.sampler_units);
    for (int loc = 0; loc < 32; loc++) {
        const std::string mark = "layout(location = " + std::to_string(loc) + ") in ";
        const size_t at = p.vs.glsl.find(mark);
        if (at == std::string::npos) continue;
        const char t = p.vs.glsl[at + mark.size()];
        p.inputs[loc] = t == 'i' ? InputKind::Int : t == 'u' ? InputKind::Uint : InputKind::Float;
    }
    /* Vertex attributes come from the fetch shader the vertex stage calls */
    try {
        p.fetch = Shader::Gcn::ParseFetchShader(*p.vs.info);
    } catch (...) {
        p.fetch.reset();
    }
    p.spec = Specialization(p, regs);
    static const std::string magenta =
        "#version 430\nlayout(location = 0) out vec4 c0;\nvoid main() { c0 = vec4(1.0, 0.0, 1.0, 1.0); }\n";
    gs = rect ? RectListGeometryShader(p.vs.outputs) : std::string();
    ps = g_magenta_ps ? magenta : std::move(p.ps.glsl);
    vs = std::move(p.vs.glsl);
    std::string().swap(p.vs.glsl); /* not needed after this point */
    std::string().swap(p.ps.glsl);
    /* the program being linked, for when the driver itself fails (dump_glsl: SD writes for every
     * program are slow) */
    for (int i = 0; i < 2 && dump_glsl; i++) {
        if (FILE* f = std::fopen(i ? "sdmc:/switch/gow3/last_ps.glsl" : "sdmc:/switch/gow3/last_vs.glsl", "w")) {
            std::fputs(i ? ps.c_str() : vs.c_str(), f);
            std::fclose(f);
        }
    }
    return true;
}

/* --------------------------------------------------------------------------------------------
 * Shader cache (sdmc:/switch/gow3/shader_cache.bin): the GLSL of every program built, in the
 * order the game first asked for them. switch-mesa has no disk cache (program binaries are
 * enabled by hand, below), so from the start the compile thread builds the cached
 * sources again whenever no draw waits on it (the boot leaves it ~40 s), and a translation that produces the same sources takes
 * the program instead of compiling. Records: 'S' (sources) and 'T' (used again in a run); at
 * start the file is rewritten without programs unused in the last CacheRuns runs.
 * ------------------------------------------------------------------------------------------ */
constexpr const char* CachePath = "sdmc:/switch/gow3/shader_cache.bin";
constexpr const char* CacheTemp = "sdmc:/switch/gow3/shader_cache.tmp";
constexpr uint32_t CacheMagic = 0x33435347; /* "GSC3" */
constexpr uint32_t CacheRuns = 3;
constexpr size_t CacheMaxSource = 1 << 20;

struct CachedSources {
    uint64_t hash = 0;
    uint32_t run = 0; /* the last run that used it */
    std::string vs, gs, ps;
};

/* compile thread only */
FILE* g_cache_file = nullptr;
uint32_t g_cache_run = 0;
std::vector<CachedSources> g_ahead;                  /* to build ahead, in order */
size_t g_ahead_next = 0;
std::unordered_map<uint64_t, GLuint> g_ahead_built;  /* built ahead, not asked for yet */
std::unordered_map<uint64_t, bool> g_cache_known;    /* every program in the file */
int g_ahead_count = 0, g_ahead_failed = 0, g_ahead_hits = 0;
std::chrono::steady_clock::time_point g_ahead_start;

uint64_t SourcesHash(const std::string& vs, const std::string& gs, const std::string& ps) {
    uint64_t h = 1469598103934665603ull;
    for (const std::string* s : {&vs, &gs, &ps}) {
        for (unsigned char c : *s) h = (h ^ c) * 1099511628211ull;
        h = (h ^ 0xff) * 1099511628211ull;
    }
    return h;
}

void CachePut(FILE* f, const CachedSources& c) {
    const uint32_t head[5] = {'S', c.run, uint32_t(c.vs.size()), uint32_t(c.gs.size()), uint32_t(c.ps.size())};
    std::fwrite(head, sizeof(head), 1, f);
    std::fwrite(&c.hash, sizeof(c.hash), 1, f);
    for (const std::string* s : {&c.vs, &c.gs, &c.ps}) std::fwrite(s->data(), 1, s->size(), f);
}

void CacheTouch(uint64_t hash) {
    if (!g_cache_file) return;
    const uint32_t head[2] = {'T', g_cache_run};
    std::fwrite(head, sizeof(head), 1, g_cache_file);
    std::fwrite(&hash, sizeof(hash), 1, g_cache_file);
    std::fflush(g_cache_file);
}

/* Reads the cache, rewrites it compacted and leaves it open for appending */
void CacheOpen() {
    std::vector<CachedSources> all;
    std::unordered_map<uint64_t, size_t> index;
    uint32_t last_run = 0;
    bool valid = false;
    if (FILE* f = std::fopen(CachePath, "rb")) {
        uint32_t file_head[2] = {};
        valid = std::fread(file_head, sizeof(file_head), 1, f) == 1 && file_head[0] == CacheMagic;
        last_run = file_head[1];
        uint32_t kind = 0;
        while (valid && std::fread(&kind, sizeof(kind), 1, f) == 1) {
            if (kind == 'T') {
                uint32_t run = 0;
                uint64_t hash = 0;
                if (std::fread(&run, sizeof(run), 1, f) != 1 || std::fread(&hash, sizeof(hash), 1, f) != 1) break;
                auto it = index.find(hash);
                if (it != index.end()) all[it->second].run = std::max(all[it->second].run, run);
                last_run = std::max(last_run, run);
                continue;
            }
            uint32_t head[4] = {};
            CachedSources c;
            if (kind != 'S' || std::fread(head, sizeof(head), 1, f) != 1 || std::fread(&c.hash, sizeof(c.hash), 1, f) != 1 ||
                head[1] > CacheMaxSource || head[2] > CacheMaxSource || head[3] > CacheMaxSource)
                break; /* a record cut short (the game closed while writing): the rest is lost */
            c.run = head[0];
            c.vs.resize(head[1]);
            c.gs.resize(head[2]);
            c.ps.resize(head[3]);
            bool ok = true;
            for (std::string* s : {&c.vs, &c.gs, &c.ps})
                ok = ok && (s->empty() || std::fread(&(*s)[0], 1, s->size(), f) == s->size());
            if (!ok) break;
            last_run = std::max(last_run, c.run);
            if (index.count(c.hash)) continue;
            index[c.hash] = all.size();
            all.push_back(std::move(c));
        }
        std::fclose(f);
    }
    g_cache_run = last_run + 1;
    size_t dropped = 0;
    std::vector<CachedSources> kept;
    for (auto& c : all) {
        if (c.run + CacheRuns < g_cache_run) {
            dropped++;
            continue;
        }
        g_cache_known[c.hash] = true;
        kept.push_back(std::move(c));
    }
    std::vector<CachedSources>().swap(all);
    /* rewritten through a temporary file: a run closed halfway keeps the old one */
    if (FILE* f = std::fopen(CacheTemp, "wb")) {
        const uint32_t file_head[2] = {CacheMagic, g_cache_run};
        std::fwrite(file_head, sizeof(file_head), 1, f);
        for (const auto& c : kept) CachePut(f, c);
        std::fclose(f);
        std::remove(CachePath);
        std::rename(CacheTemp, CachePath);
    }
    g_cache_file = std::fopen(CachePath, "ab");
    /* built ahead: only what the last run used (log 47: 384 programs from three runs, minutes of
     * compiling); the others stay in the file for the runs that need them again */
    for (auto& c : kept)
        if (c.run == last_run) g_ahead.push_back(std::move(c));
    Log("cache de shaders: " + std::to_string(g_ahead.size()) + " de " + std::to_string(kept.size()) +
        " programas para compilar antes (execucao " +
        std::to_string(g_cache_run) + (dropped ? ", " + std::to_string(dropped) + " sem uso descartados" : std::string()) +
        (valid || all.empty() ? std::string() : ", arquivo invalido") + ")");
    g_ahead_start = std::chrono::steady_clock::now();
}

void CacheAdd(uint64_t hash, const std::string& vs, const std::string& gs, const std::string& ps) {
    if (!g_cache_file) return;
    if (g_cache_known.count(hash)) {
        CacheTouch(hash);
        return;
    }
    g_cache_known[hash] = true;
    CachedSources c;
    c.hash = hash;
    c.run = g_cache_run;
    c.vs = vs;
    c.gs = gs;
    c.ps = ps;
    CachePut(g_cache_file, c);
    std::fflush(g_cache_file);
}

/* Program binaries (compile thread; gpu_gl.c enables them in switch-mesa): the linked program
 * as Mesa serializes it, in sdmc:/switch/gow3/bin/<sources hash>.bin, written after each link and
 * loaded instead of compiling. Loading skips the GLSL front end, nearly all of the GL time. */
bool g_binaries = false;
int g_binary_loads = 0, g_binary_saves = 0, g_binary_rejected = 0;

std::string BinaryPath(uint64_t hash) {
    char path[64];
    std::snprintf(path, sizeof(path), "sdmc:/switch/gow3/bin/%016llx.bin", (unsigned long long)hash);
    return path;
}

GLuint LoadBinary(uint64_t hash) {
    const std::string path = BinaryPath(hash);
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return 0;
    uint32_t format = 0;
    std::vector<uint8_t> data;
    if (std::fread(&format, sizeof(format), 1, f) == 1) {
        std::fseek(f, 0, SEEK_END);
        const long size = std::ftell(f) - long(sizeof(format));
        std::fseek(f, sizeof(format), SEEK_SET);
        if (size > 0 && size < (16 << 20)) {
            data.resize(size_t(size));
            if (std::fread(data.data(), 1, data.size(), f) != data.size()) data.clear();
        }
    }
    std::fclose(f);
    GLuint program = 0;
    if (!data.empty()) {
        program = glCreateProgram();
        glProgramBinary(program, format, data.data(), GLsizei(data.size()));
        GLint ok = 0;
        glGetProgramiv(program, GL_LINK_STATUS, &ok);
        if (!ok) {
            glDeleteProgram(program);
            program = 0;
        }
    }
    if (!program) { /* cut short or from another driver: built again and replaced */
        glGetError();
        std::remove(path.c_str());
        g_binary_rejected++;
        return 0;
    }
    g_binary_loads++;
    return program;
}

void SaveBinary(uint64_t hash, GLuint program) {
    GLint length = 0;
    glGetProgramiv(program, GL_PROGRAM_BINARY_LENGTH, &length);
    if (length <= 0) {
        glGetError();
        return;
    }
    std::vector<uint8_t> data(static_cast<size_t>(length));
    GLenum format = 0;
    GLsizei written = 0;
    glGetProgramBinary(program, length, &written, &format, data.data());
    if (written <= 0) {
        glGetError();
        return;
    }
    const std::string path = BinaryPath(hash), temp = path + ".tmp";
    FILE* f = std::fopen(temp.c_str(), "wb");
    if (!f) return;
    const uint32_t head = format;
    const bool ok = std::fwrite(&head, sizeof(head), 1, f) == 1 &&
                    std::fwrite(data.data(), 1, size_t(written), f) == size_t(written);
    std::fclose(f);
    if (ok && std::rename(temp.c_str(), path.c_str()) == 0) g_binary_saves++;
    else std::remove(temp.c_str());
}

/* BuildGl through the binaries: from_binary tells whether it was loaded */
GLuint BuildCached(uint64_t hash, const std::string& vs, const std::string& gs, const std::string& ps,
                   std::string& error, std::string& stage, bool& from_binary) {
    from_binary = false;
    if (g_binaries) {
        if (const GLuint program = LoadBinary(hash)) {
            from_binary = true;
            return program;
        }
    }
    const GLuint program = BuildGl(vs, gs, ps, error, stage);
    if (program && g_binaries) SaveBinary(hash, program);
    return program;
}

/* One cached program built ahead (compile thread, while no draw waits on it) */
int BuildAhead(CachedSources& c) {
    if (g_ahead_built.count(c.hash)) return 0;
    const auto t0 = std::chrono::steady_clock::now();
    std::string error, stage;
    bool from_binary = false;
    const GLuint program = BuildCached(c.hash, c.vs, c.gs, c.ps, error, stage, from_binary);
    if (program) {
        g_ahead_built[c.hash] = program;
        g_ahead_count++;
    } else {
        g_ahead_failed++;
    }
    std::string().swap(c.vs);
    std::string().swap(c.gs);
    std::string().swap(c.ps);
    return MsSince(t0);
}

/* A program a draw asked for (compile thread) */
void RunJob(CompileJob& job) {
    const auto t0 = std::chrono::steady_clock::now();
    job.wait_ms = MsSince(job.queued);
    std::string vs = std::move(job.vs), gs = std::move(job.gs), ps = std::move(job.ps);
    bool prepared = !job.regs;
    try {
        if (job.regs) prepared = PrepareProgram(*job.p, *job.regs, job.rect, vs, gs, ps, job.error, job.stage);
    } catch (const std::exception& e) { /* an exception left on this thread would end the game */
        job.error = e.what();
    } catch (...) {
        job.error = gow3_shader_last_message();
    }
    if (job.error.empty() && !prepared) job.error = "?";
    if (prepared) {
        if (job.regs) job.translate_ms = MsSince(t0);
        const uint64_t hash = SourcesHash(vs, gs, ps);
        auto built = g_ahead_built.find(hash);
        if (built != g_ahead_built.end()) {
            job.program = built->second;
            job.cached = true;
            g_ahead_built.erase(built);
            g_ahead_hits++;
            CacheTouch(hash);
        } else {
            const auto t1 = std::chrono::steady_clock::now();
            job.program = BuildCached(hash, vs, gs, ps, job.error, job.stage, job.binary);
            job.gl_ms = MsSince(t1);
            if (job.program) CacheAdd(hash, vs, gs, ps);
            /* not built again ahead */
            for (size_t i = g_ahead_next; i < g_ahead.size(); i++)
                if (g_ahead[i].hash == hash) {
                    g_ahead[i].hash = 0;
                    std::string().swap(g_ahead[i].vs);
                    std::string().swap(g_ahead[i].gs);
                    std::string().swap(g_ahead[i].ps);
                }
        }
    }
    /* No glFinish/glFlush here: linking is synchronous, and a flush from this context runs
     * nouveau's fence list, which switch-mesa 20.1 does not lock against the GPU thread
     * (log 44 crashed in nouveau_fence_trigger_work). Nothing on this thread may submit. */
    job.regs.reset();
}

/* The info of a program translated on the compile thread pointed at its copy of the registers */
void Rebind(Program& p, const Regs& regs) {
    for (auto* st : {&p.vs, &p.ps}) {
        if (!st->info) continue;
        const auto params = AmdGpu::GetParams(st == &p.vs ? regs.vs_program : regs.ps_program);
        st->info->pgm_base = params.Base();
        st->info->user_data = params.user_data;
        st->info->RefreshFlatBuf();
    }
}

/* Whether the program is settled (built or failed): a job on the compile thread is picked up
 * once done */
bool Settled(Program& p, const Regs& regs) {
    if (!p.job) return true;
    if (!p.job->done.load(std::memory_order_acquire)) return false;
    const std::shared_ptr<CompileJob> job = p.job;
    p.job.reset();
    if (job->error.empty()) Rebind(p, regs);
    char timing[160];
    std::snprintf(timing, sizeof(timing), "traducao %d ms, %s, %d ms na fila; fila %d", job->translate_ms,
                  job->cached ? "do cache de shaders"
                              : ((job->binary ? "binario " : "GL ") + std::to_string(job->gl_ms) + " ms").c_str(),
                  job->wait_ms, g_jobs_pending.load());
    FinishProgram(p, job->program, job->error, job->stage, timing);
    return true;
}

Program* GetProgram(const Regs& regs, uint64_t vs_addr, uint64_t ps_addr, bool rect) {
    uint64_t ps_targets = 0;
    for (u32 cb = 0; cb < 8; cb++) {
        const auto& col = regs.color_buffers[cb];
        if (!col || !regs.color_target_mask.GetMask(cb)) continue;
        ps_targets ^= (uint64_t(col.GetDataFmt()) << 8 | uint64_t(col.GetNumberFmt()) << 4 |
                       uint64_t(regs.color_export_format.GetFormat(cb))) << (cb * 8);
    }
    ProgramKey key{vs_addr, ps_addr, rect, ps_targets, 0};
    auto it = g_programs.find(key);
    if (it != g_programs.end()) {
        Program& first = *it->second;
        if (!Settled(first, regs) || first.failed) return nullptr;
        const uint64_t spec = Specialization(first, regs);
        if (spec == first.spec) return &first;
        key.spec = spec;
        auto variant = g_programs.find(key);
        if (variant != g_programs.end()) {
            Program& v = *variant->second;
            return Settled(v, regs) && !v.failed ? &v : nullptr;
        }
        /* past the limit the draw is skipped: the first program read the other descriptors with
         * another layout (log 48: the color grading LUT sampled as 2D, colors made up) */
        if (first.variants >= 16) return nullptr;
        first.variants++;
        Log("variante do programa VS " + Hex(vs_addr) + " PS " + Hex(ps_addr) + " para outros descritores");
    }
    auto& slot = g_programs[key];
    slot = std::make_unique<Program>();
    Program& p = *slot;
    p.number = unsigned(g_programs.size());
    p.created = std::chrono::steady_clock::now();
    /* host heap left: free blocks inside the arena + room the arena can still grow into */
    const size_t lo = HeapFreeMB();
    char crumb[160];
    std::snprintf(crumb, sizeof(crumb), "criando programa %u: VS 0x%llx PS 0x%llx rect %d (heap livre: %zu MB, alvos: %zu MB)",
                  p.number, (unsigned long long)vs_addr, (unsigned long long)ps_addr, int(rect), lo,
                  size_t(g_target_bytes >> 20));
    Log(crumb);
    if (g_async.load() && g_draw_enabled) {
        /* translated and built on the compile thread; the draws skip it until then. The
         * translation reads descriptors from guest memory, which later draws rewrite: a
         * variant (made because the descriptors differ) is translated here, with this draw's,
         * or it would take whatever the memory holds by then and need another variant. */
        auto job = std::make_shared<CompileJob>();
        job->p = &p;
        if (key.spec) {
            std::string error, stage;
            bool prepared = false;
            try {
                prepared = PrepareProgram(p, regs, rect, job->vs, job->gs, job->ps, error, stage);
            } catch (...) {
                error = gow3_shader_last_message();
            }
            if (!prepared) return FinishProgram(p, 0, error.empty() ? "?" : error, stage, "");
            job->translate_ms = MsSince(p.created);
        } else {
            job->regs = std::make_unique<Regs>(regs);
        }
        job->rect = rect;
        job->queued = p.created;
        p.job = job;
        {
            std::lock_guard<std::mutex> lock(g_jobs_lock);
            g_jobs.push_back(job);
        }
        g_jobs_pending++;
        g_jobs_cv.notify_one();
        return nullptr;
    }
    std::string vs, gs, ps, error, stage;
    if (!PrepareProgram(p, regs, rect, vs, gs, ps, error, stage)) return FinishProgram(p, 0, error, stage, "");
    const int translate_ms = MsSince(p.created);
    if (!g_draw_enabled) {
        Log("traduzidos (sem GL: no_render)");
        return &p;
    }
    g_stage = "link";
    const auto t_gl = std::chrono::steady_clock::now();
    const GLuint program = BuildGl(vs, gs, ps, error, stage);
    return FinishProgram(p, program, error, stage,
                         "traducao " + std::to_string(translate_ms) + " ms, GL " + std::to_string(MsSince(t_gl)) + " ms");
}

} // namespace

extern "C" uint32_t svcGetCurrentProcessorNumber(void);

/* The compile thread's loop (gpu_gl.c, with the shared context current) until stopped */
extern "C" void gow3_render_compile_loop(void) {
    g_async = true;
    Log("compilacao de shaders em segundo plano ativa");
    static const bool no_cache = [] {
        FILE* flag = std::fopen("sdmc:/switch/gow3/no_shader_cache", "r");
        if (flag) std::fclose(flag);
        return flag != nullptr;
    }();
    if (!no_cache) {
        GLint formats = 0;
        glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &formats);
        g_binaries = formats > 0;
        if (g_binaries) mkdir("sdmc:/switch/gow3/bin", 0777);
        CacheOpen();
    }
    while (!g_async_quit.load()) {
        std::shared_ptr<CompileJob> job;
        {
            std::unique_lock<std::mutex> lock(g_jobs_lock);
            while (g_ahead_next < g_ahead.size() && !g_ahead[g_ahead_next].hash) g_ahead_next++;
            if (g_ahead_next >= g_ahead.size() && !g_ahead.empty()) {
                Log("cache de shaders: " + std::to_string(g_ahead_count) + " programas compilados antes em " +
                    std::to_string(MsSince(g_ahead_start) / 1000) + " s (" + std::to_string(g_ahead_failed) +
                    " falhas, " + std::to_string(g_ahead_hits) + " ja usados nesse tempo; binarios: " +
                    std::to_string(g_binary_loads) + " carregados, " + std::to_string(g_binary_saves) + " salvos, " +
                    std::to_string(g_binary_rejected) + " recusados)");
                std::vector<CachedSources>().swap(g_ahead);
                g_ahead_next = 0;
            }
            if (g_jobs.empty() && g_ahead_next >= g_ahead.size())
                g_jobs_cv.wait(lock, [] { return !g_jobs.empty() || g_async_quit.load(); });
            if (g_async_quit.load()) break;
            if (!g_jobs.empty()) {
                job = g_jobs.front();
                g_jobs.pop_front();
            }
        }
        if (!job) {
            /* On core 2 this thread shares the core with a guest thread and runs above it: a build ahead
             * stops that guest thread for its whole length (log 47: the boot waited for all of
             * them). Each one is followed by as long a pause, which a draw's program ends. */
            const int ms = BuildAhead(g_ahead[g_ahead_next++]);
            if (svcGetCurrentProcessorNumber() == 3) continue; /* a core of its own */
            std::unique_lock<std::mutex> lock(g_jobs_lock);
            g_jobs_cv.wait_for(lock, std::chrono::milliseconds(ms),
                               [] { return !g_jobs.empty() || g_async_quit.load(); });
            continue;
        }
        RunJob(*job);
        g_jobs_pending--;
        job->done.store(true, std::memory_order_release);
    }
    if (g_cache_file) std::fclose(g_cache_file);
    g_cache_file = nullptr;
    g_async = false;
}

extern "C" void gow3_render_compile_stop(void) {
    g_async_quit = true;
    g_jobs_cv.notify_all();
}

namespace {


/* --------------------------------------------------------------------------------------------
 * Streaming buffers: guest data is copied per draw (no tracking of guest writes yet)
 * ------------------------------------------------------------------------------------------ */

/* Upload ring: one persistently mapped buffer (ARB_buffer_storage) split into regions; a region
 * is reused only after the fence of its previous use signals. Guest data is copied in with
 * memcpy, so the driver's transfer path (glBufferSubData) is never involved. */
using BufferStorageFn = void (*)(GLenum, GLsizeiptr, const void*, GLbitfield);
constexpr GLbitfield MapWrite = 0x0002, MapPersistent = 0x0040, MapCoherent = 0x0080;

struct Stream {
    static constexpr int Regions = 4;
    GLuint buffer = 0;
    uint8_t* ptr = nullptr;
    uint32_t size = 0, offset = 0, align = 256, generation = 0;
    int region = 0;
    GLsync fences[Regions] = {};

    bool Init(uint32_t bytes, uint32_t alignment) {
        size = bytes;
        align = alignment ? alignment : 256;
        auto storage = reinterpret_cast<BufferStorageFn>(eglGetProcAddress("glBufferStorage"));
        if (!storage) return false;
        glGenBuffers(1, &buffer);
        glBindBuffer(GL_COPY_WRITE_BUFFER, buffer);
        storage(GL_COPY_WRITE_BUFFER, size, nullptr, MapWrite | MapPersistent | MapCoherent);
        ptr = static_cast<uint8_t*>(glMapBufferRange(GL_COPY_WRITE_BUFFER, 0, size, MapWrite | MapPersistent | MapCoherent));
        glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
        return ptr != nullptr;
    }
    static constexpr uint32_t Guard = 16u << 20;
    uint32_t RegionSize() const { return (size - Guard) / Regions; }
    void NextRegion() {
        fences[region] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        region = (region + 1) % Regions;
        if (fences[region]) {
            glClientWaitSync(fences[region], GL_SYNC_FLUSH_COMMANDS_BIT, 2000000000ull);
            glDeleteSync(fences[region]);
            fences[region] = nullptr;
        }
        offset = region * RegionSize();
        generation++; /* offsets from earlier regions are about to be overwritten */
    }
    /* Copies `bytes` and returns their offset in the buffer (bytes <= RegionSize()) */
    uint32_t Push(const void* data, uint32_t bytes) {
        uint32_t at = (offset + align - 1) & ~(align - 1);
        if (at + bytes > (region + 1) * RegionSize()) {
            NextRegion();
            at = offset;
        }
        std::memcpy(ptr + at, data, bytes);
        offset = at + bytes;
        return at;
    }
};
Stream g_storage; /* buffers, vertices, indices and PushData */
GLuint g_vao = 0;

constexpr uint32_t MaxBufferBytes = 1u << 20; /* per buffer binding */

/* Guest ranges already copied this frame (constant buffers are shared by many draws) */
struct RangeKey {
    uint64_t address;
    uint32_t bytes;
    bool operator==(const RangeKey& o) const { return address == o.address && bytes == o.bytes; }
};
struct RangeHash {
    size_t operator()(const RangeKey& k) const { return std::hash<uint64_t>()(k.address * 31 + k.bytes); }
};
std::unordered_map<RangeKey, uint32_t, RangeHash> g_frame_ranges;
uint32_t g_storage_generation = 0;

using Gow3Common::GuestReadable;
/* User data and buffers of one stage, as shadPS4's Rasterizer::BindBuffers (non-ring path) */
void BindStageBuffers(Gow3::TranslatedStage& st, const Shader::ShaderParams& params,
                      Shader::Backend::Bindings& bnd, Shader::PushData& push) {
    auto& info = *st.info;
    info.pgm_base = params.Base();
    info.user_data = params.user_data;
    info.RefreshFlatBuf();
    info.PushUd(bnd, push);
    for (u32 i = 0; i < info.buffers.size(); i++) {
        const auto& desc = info.buffers[i];
        const u32 binding = bnd.buffer++;
        push.AddOffset(binding, 0);
        static const uint32_t zero[4] = {};
        const void* data = zero;
        uint32_t bytes = sizeof(zero);
        if (desc.buffer_type == Shader::BufferType::Flatbuf) {
            data = info.FlatUserData().data();
            bytes = uint32_t(info.FlatUserData().size() * sizeof(u32));
        } else if (!desc.IsSpecial()) {
            const auto v = desc.GetSharp(info);
            const uint32_t size = std::min<uint32_t>(v.GetSize(), MaxBufferBytes);
            if (v.base_address && size && GuestReadable(v.base_address, size)) {
                data = reinterpret_cast<const void*>(uintptr_t(v.base_address));
                bytes = size;
            }
        }
        if (!bytes) bytes = sizeof(zero), data = zero;
        if (g_trace && desc.buffer_type != Shader::BufferType::Flatbuf && !desc.IsSpecial()) {
            const auto v = desc.GetSharp(info);
            const uint32_t* w = static_cast<const uint32_t*>(data);
            char b[160];
            std::snprintf(b, sizeof(b), " %sb%u=%s %uB%s [%08x %08x %08x %08x];", info.sw_stage == Shader::SwStage::Vertex ? "vs" : "ps",
                          i, Hex(v.base_address).c_str(), unsigned(v.GetSize()), data == zero ? " ZERADO" : "",
                          bytes > 0 ? w[0] : 0, bytes > 4 ? w[1] : 0, bytes > 8 ? w[2] : 0, bytes > 12 ? w[3] : 0);
            g_trace_buf += b;
        }
        /* written buffers and flattened user data change per draw: never shared */
        const bool shareable = data != zero && !desc.is_written && desc.buffer_type != Shader::BufferType::Flatbuf;
        uint32_t at;
        const RangeKey key{uint64_t(uintptr_t(data)), bytes};
        auto found = shareable ? g_frame_ranges.find(key) : g_frame_ranges.end();
        if (found != g_frame_ranges.end()) {
            at = found->second;
        } else {
            const uint32_t before = g_storage.generation;
            at = g_storage.Push(data, bytes);
            if (g_storage.generation != before) g_frame_ranges.clear(); /* buffer orphaned: offsets gone */
            if (shareable) g_frame_ranges[key] = at;
        }
        glBindBufferRange(GL_SHADER_STORAGE_BUFFER, binding, g_storage.buffer, at, bytes);
    }
    bnd.unified += u32(info.buffers.size() + info.images.size() + info.samplers.size());
}

/* --------------------------------------------------------------------------------------------
 * Fixed-function state
 * ------------------------------------------------------------------------------------------ */

GLenum BlendFactorGl(AmdGpu::BlendControl::BlendFactor f) {
    using F = AmdGpu::BlendControl::BlendFactor;
    switch (f) {
    case F::Zero: return GL_ZERO;
    case F::One: return GL_ONE;
    case F::SrcColor: return GL_SRC_COLOR;
    case F::OneMinusSrcColor: return GL_ONE_MINUS_SRC_COLOR;
    case F::SrcAlpha: return GL_SRC_ALPHA;
    case F::OneMinusSrcAlpha: return GL_ONE_MINUS_SRC_ALPHA;
    case F::DstAlpha: return GL_DST_ALPHA;
    case F::OneMinusDstAlpha: return GL_ONE_MINUS_DST_ALPHA;
    case F::DstColor: return GL_DST_COLOR;
    case F::OneMinusDstColor: return GL_ONE_MINUS_DST_COLOR;
    case F::SrcAlphaSaturate: return GL_SRC_ALPHA_SATURATE;
    case F::ConstantColor: return GL_CONSTANT_COLOR;
    case F::OneMinusConstantColor: return GL_ONE_MINUS_CONSTANT_COLOR;
    case F::Src1Color: return GL_SRC1_COLOR;
    case F::InvSrc1Color: return GL_ONE_MINUS_SRC1_COLOR;
    case F::Src1Alpha: return GL_SRC1_ALPHA;
    case F::InvSrc1Alpha: return GL_ONE_MINUS_SRC1_ALPHA;
    case F::ConstantAlpha: return GL_CONSTANT_ALPHA;
    case F::OneMinusConstantAlpha: return GL_ONE_MINUS_CONSTANT_ALPHA;
    default: return GL_ONE;
    }
}

GLenum BlendFuncGl(AmdGpu::BlendControl::BlendFunc f) {
    using F = AmdGpu::BlendControl::BlendFunc;
    switch (f) {
    case F::Subtract: return GL_FUNC_SUBTRACT;
    case F::Min: return GL_MIN;
    case F::Max: return GL_MAX;
    case F::ReverseSubtract: return GL_FUNC_REVERSE_SUBTRACT;
    default: return GL_FUNC_ADD;
    }
}

void ApplyState(const Regs& regs, const GLuint color[4], bool flipped) {
    for (u32 i = 0; i < 4; i++) {
        const u32 mask = color[i] ? regs.color_target_mask.GetMask(i) : 0;
        glColorMaski(i, mask & 1, mask & 2, mask & 4, mask & 8);
        const auto& b = regs.blend_control[i];
        if (color[i] && b.enable) {
            glEnablei(GL_BLEND, i);
            const auto asrc = b.separate_alpha_blend ? b.alpha_src_factor : b.color_src_factor;
            const auto adst = b.separate_alpha_blend ? b.alpha_dst_factor : b.color_dst_factor;
            const auto afn = b.separate_alpha_blend ? b.alpha_func : b.color_func;
            glBlendFuncSeparatei(i, BlendFactorGl(b.color_src_factor), BlendFactorGl(b.color_dst_factor),
                                 BlendFactorGl(asrc), BlendFactorGl(adst));
            glBlendEquationSeparatei(i, BlendFuncGl(b.color_func), BlendFuncGl(afn));
        } else {
            glDisablei(GL_BLEND, i);
        }
    }
    glBlendColor(regs.blend_constants[0], regs.blend_constants[1], regs.blend_constants[2],
                 regs.blend_constants[3]);
    const auto& dc = regs.depth_control;
    const bool has_depth = regs.depth_buffer.DepthValid();
    if (has_depth && dc.depth_enable && !g_no_depth) {
        glEnable(GL_DEPTH_TEST);
        /* EQUAL against a depth pre-pass (the material passes): another vertex shader's depth
         * may differ in the last bits here, and then nothing would be drawn. Without depth writes
         * LEQUAL draws the same surfaces. */
        const u32 func = u32(dc.depth_func) == 2 && !dc.depth_write_enable ? 3u : u32(dc.depth_func);
        glDepthFunc(GL_NEVER + func);
        glDepthMask(dc.depth_write_enable ? GL_TRUE : GL_FALSE);
    } else {
        glDisable(GL_DEPTH_TEST);
        glDepthMask(GL_FALSE);
    }
    const auto& pc = regs.polygon_control;
    if (regs.primitive_type != AmdGpu::PrimitiveType::RectList && (pc.cull_front || pc.cull_back)) {
        glEnable(GL_CULL_FACE);
        glCullFace(pc.cull_front && pc.cull_back ? GL_FRONT_AND_BACK : pc.cull_front ? GL_FRONT : GL_BACK);
    } else {
        glDisable(GL_CULL_FACE);
    }
    /* a flipped clip origin mirrors the winding too */
    const bool cw = (pc.front_face == AmdGpu::FrontFace::Clockwise) != flipped;
    glFrontFace(cw ? GL_CW : GL_CCW);
}

/* ARB_clip_control, loaded at init (outside the GL 4.3 glad loader) */
using ClipControlFn = void (*)(GLenum, GLenum);
ClipControlFn g_clip_control = nullptr;
constexpr GLenum UpperLeft = 0x8CA2, LowerLeft = 0x8CA1, ZeroToOne = 0x935F, NegativeOneToOne = 0x935E;
GLenum g_clip_origin = 0, g_clip_depth = 0;

/* depth: ZeroToOne, or NegativeOneToOne for the PS4's -w..w clip space (DX9 style), which the
 * shaders do not convert */
void SetClipOrigin(GLenum origin, GLenum depth = ZeroToOne) {
    if (g_clip_control && (origin != g_clip_origin || depth != g_clip_depth)) {
        g_clip_control(origin, depth);
        g_clip_origin = origin;
        g_clip_depth = depth;
    }
}

/* Shaders give Vulkan clip coordinates (y = -1 on the first row of memory), which is GL's
 * LOWER_LEFT origin; a negative viewport height (the usual PS4 transform) flips to UPPER_LEFT, as
 * GL has no negative viewports. Returns true when the winding seen by GL is mirrored relative to
 * the PS4 (LOWER_LEFT: GL measures facing with y up, the PS4 with y down). */
bool ApplyViewport(const Regs& regs) {
    if (regs.IsClipDisabled()) {
        /* positions are window coordinates: the shader maps the 16K hardware window to NDC */
        SetClipOrigin(LowerLeft);
        glViewport(0, 0, GLsizei(16384 * g_draw_scale), GLsizei(16384 * g_draw_scale));
        glDepthRangef(0.f, 1.f);
        return !g_flip_winding;
    }
    const auto& vp = regs.viewports[0];
    const auto& ctl = regs.viewport_control;
    const float xoffset = ctl.xoffset_enable ? vp.xoffset : 0.f, xscale = ctl.xscale_enable ? vp.xscale : 1.f;
    const float yoffset = ctl.yoffset_enable ? vp.yoffset : 0.f, yscale = ctl.yscale_enable ? vp.yscale : 1.f;
    const float zoffset = ctl.zoffset_enable ? vp.zoffset : 0.f, zscale = ctl.zscale_enable ? vp.zscale : 1.f;
    float x = xoffset - std::abs(xscale), w = std::abs(xscale) * 2.f;
    float y = yoffset - yscale, h = yscale * 2.f;
    const bool flip = h < 0.f;
    if (flip) {
        y += h;
        h = -h;
    }
    const bool minus_w = regs.clipper_control.clip_space == AmdGpu::ClipSpace::MinusWToW;
    SetClipOrigin(flip ? UpperLeft : LowerLeft, minus_w ? NegativeOneToOne : ZeroToOne);
    const float sc = g_draw_scale;
    glViewportIndexedf(0, x * sc, y * sc, w * sc, h * sc);
    /* geometry past the near/far planes is kept (clamped) when the game turns z clipping off,
     * as shadPS4's depthClampEnable */
    if (regs.clipper_control.ZclipEnable()) glDisable(GL_DEPTH_CLAMP);
    else glEnable(GL_DEPTH_CLAMP);
    if (minus_w)
        glDepthRangef(zoffset - zscale, zoffset + zscale);
    else
        glDepthRangef(zoffset, zoffset + zscale);
    return flip == g_flip_winding;
}

GLenum PrimitiveGl(AmdGpu::PrimitiveType t, bool& supported) {
    using P = AmdGpu::PrimitiveType;
    supported = true;
    switch (t) {
    case P::PointList: return GL_POINTS;
    case P::LineList: return GL_LINES;
    case P::LineStrip: return GL_LINE_STRIP;
    case P::TriangleList:
    case P::RectList: return GL_TRIANGLES;
    case P::TriangleFan: return GL_TRIANGLE_FAN;
    case P::TriangleStrip: return GL_TRIANGLE_STRIP;
    default: supported = false; return GL_TRIANGLES;
    }
}

/* GL vertex format of a V#: components, component type, normalization, packed layouts */
struct VertexFormat {
    GLint size = 0;
    GLenum type = GL_FLOAT;
    bool normalized = false, integer = false;
};

VertexFormat VertexFormatOf(AmdGpu::DataFormat d, AmdGpu::NumberFormat n) {
    using DF = AmdGpu::DataFormat;
    using NF = AmdGpu::NumberFormat;
    VertexFormat f;
    int bits = 32;
    switch (d) {
    case DF::Format8: f.size = 1; bits = 8; break;
    case DF::Format8_8: f.size = 2; bits = 8; break;
    case DF::Format8_8_8_8: f.size = 4; bits = 8; break;
    case DF::Format16: f.size = 1; bits = 16; break;
    case DF::Format16_16: f.size = 2; bits = 16; break;
    case DF::Format16_16_16_16: f.size = 4; bits = 16; break;
    case DF::Format32: f.size = 1; break;
    case DF::Format32_32: f.size = 2; break;
    case DF::Format32_32_32: f.size = 3; break;
    case DF::Format32_32_32_32: f.size = 4; break;
    case DF::Format2_10_10_10:
        f.size = 4;
        f.type = n == NF::Snorm || n == NF::Sscaled || n == NF::Sint ? GL_INT_2_10_10_10_REV : GL_UNSIGNED_INT_2_10_10_10_REV;
        f.normalized = n == NF::Unorm || n == NF::Snorm;
        return f;
    case DF::Format10_11_11:
    case DF::Format11_11_10:
        f.size = 3;
        f.type = GL_UNSIGNED_INT_10F_11F_11F_REV;
        return f;
    default: return f; /* size 0: unsupported, the attribute stays disabled */
    }
    const bool is_signed = n == NF::Snorm || n == NF::Sscaled || n == NF::Sint || n == NF::SnormNz;
    if (n == NF::Float) {
        f.type = bits == 16 ? GL_HALF_FLOAT : GL_FLOAT;
    } else if (bits == 8) {
        f.type = is_signed ? GL_BYTE : GL_UNSIGNED_BYTE;
    } else if (bits == 16) {
        f.type = is_signed ? GL_SHORT : GL_UNSIGNED_SHORT;
    } else {
        f.type = is_signed ? GL_INT : GL_UNSIGNED_INT;
    }
    f.normalized = n == NF::Unorm || n == NF::Snorm || n == NF::SnormNz;
    f.integer = n == NF::Uint || n == NF::Sint;
    return f;
}

/* Copies one guest range into the streaming buffer once per frame (shared by draws) */
uint32_t UploadShared(const void* data, uint32_t bytes) {
    const RangeKey key{uint64_t(uintptr_t(data)), bytes};
    auto found = g_frame_ranges.find(key);
    if (found != g_frame_ranges.end()) return found->second;
    const uint32_t before = g_storage.generation;
    const uint32_t at = g_storage.Push(data, bytes);
    if (g_storage.generation != before) g_frame_ranges.clear();
    g_frame_ranges[key] = at;
    return at;
}

constexpr uint32_t MaxVertexBytes = 4u << 20;
constexpr GLuint MaxAttribs = 16;

/* Vertex and index data kept on the GPU between frames. Log 56: copying every draw's vertex
 * ranges into the upload ring (and scanning its indices) took ~100 of ~200 ms of CPU per gameplay
 * frame, while the game's meshes rarely change (skinning runs in the vertex shader). A range is
 * keyed by guest address and size and checked each frame by a sum of its first 256 bytes and 64
 * words spread over the rest: unchanged, nothing is copied; rewritten (particles, CPU-written
 * buffers), it is marked dynamic and goes through the upload ring from then on. Everything lives
 * in ONE persistently mapped buffer object used as a ring (new ranges overwrite the oldest, never
 * ones used in the last CacheKeepFrames frames, which the GPU may still read): log 57 kept one
 * buffer object per range, and nouveau's per-buffer cost at every draw grew the GL calls from ~25
 * to ~280 ms per frame; log 58 filled it with glBufferSubData, which waits for the GPU on a busy
 * buffer (vertex phase back at ~110 ms). Ranges below CacheMinBytes go through the upload ring.
 * sdmc:/switch/gow3/no_vertex_cache disables it. */
constexpr uint32_t CacheMinBytes = 4096;
constexpr uint32_t CacheSize = 64u << 20;
constexpr uint64_t CacheKeepFrames = 3;
bool g_vertex_cache = true;
uint64_t g_render_frame = 0;
struct CachedRange {
    uint32_t offset = 0; /* in g_vcache_buffer */
    uint32_t bytes = 0;
    uint64_t sum = 0;
    uint32_t max_index = 0; /* index ranges: the largest index */
    uint64_t draw = 0;      /* the last draw that used it */
    uint64_t frame = 0;     /* and the last frame */
    bool dynamic = false;   /* rewritten by the game: not cached */
};
GLuint g_vcache_buffer = 0;
uint8_t* g_vcache_ptr = nullptr;
uint64_t g_draw_serial = 0;
uint32_t g_vcache_head = 0;
std::unordered_map<RangeKey, CachedRange, RangeHash> g_range_cache;
std::map<uint32_t, RangeKey> g_vcache_by_offset; /* what occupies the ring, by offset */
size_t g_range_cache_bytes = 0;
uint64_t g_cache_hits = 0, g_cache_uploads = 0, g_cache_bypass = 0;

using Gow3Common::SampleSum;

/* Room for `bytes` at the ring's head: the ranges there are dropped (uploaded again if asked
 * for). False when one of them is used by the draw being prepared. */
bool CacheAllocate(uint32_t bytes, uint32_t& at) {
    bytes = (bytes + 255) & ~255u;
    if (g_vcache_head + bytes > CacheSize) g_vcache_head = 0;
    at = g_vcache_head;
    const uint32_t end = at + bytes;
    auto it = g_vcache_by_offset.lower_bound(at);
    if (it != g_vcache_by_offset.begin()) {
        auto prev = std::prev(it);
        const auto found = g_range_cache.find(prev->second);
        if (found != g_range_cache.end() && prev->first + found->second.bytes > at) it = prev;
    }
    for (auto check = it; check != g_vcache_by_offset.end() && check->first < end; ++check) {
        const auto found = g_range_cache.find(check->second);
        if (found != g_range_cache.end() && found->second.frame + CacheKeepFrames > g_render_frame) {
            g_vcache_head = (check->first + found->second.bytes + 255) & ~255u; /* next time, past it */
            return false;
        }
    }
    while (it != g_vcache_by_offset.end() && it->first < end) {
        const auto found = g_range_cache.find(it->second);
        if (found != g_range_cache.end()) {
            g_range_cache_bytes -= found->second.bytes;
            g_range_cache.erase(found);
        }
        it = g_vcache_by_offset.erase(it);
    }
    g_vcache_head = end;
    return true;
}

/* The ring's copy of [data, data + bytes), uploaded when new or changed; null when caching is
 * off or the range is too small or too big. index_size: scan the largest index on upload. */
const CachedRange* CachedRangeFor(const void* data, uint32_t bytes, uint32_t index_size = 0) {
    if (!g_vertex_cache || bytes < CacheMinBytes || bytes > CacheSize / 8) return nullptr;
    if (!g_vcache_ptr) {
        auto storage = reinterpret_cast<BufferStorageFn>(eglGetProcAddress("glBufferStorage"));
        if (!storage) {
            g_vertex_cache = false;
            return nullptr;
        }
        glGenBuffers(1, &g_vcache_buffer);
        glBindBuffer(GL_COPY_WRITE_BUFFER, g_vcache_buffer);
        storage(GL_COPY_WRITE_BUFFER, CacheSize, nullptr, MapWrite | MapPersistent | MapCoherent);
        g_vcache_ptr = static_cast<uint8_t*>(
            glMapBufferRange(GL_COPY_WRITE_BUFFER, 0, CacheSize, MapWrite | MapPersistent | MapCoherent));
        glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
        if (!g_vcache_ptr) {
            g_vertex_cache = false;
            Log("cache de vertices sem mapeamento persistente: desativado");
            return nullptr;
        }
    }
    const RangeKey key{uint64_t(uintptr_t(data)), bytes};
    const uint8_t* src = static_cast<const uint8_t*>(data);
    const uint64_t sum = SampleSum(src, bytes);
    auto found = g_range_cache.find(key);
    if (found != g_range_cache.end() && found->second.dynamic) {
        g_cache_bypass++;
        return nullptr;
    }
    if (found != g_range_cache.end() && found->second.sum == sum) {
        found->second.draw = g_draw_serial;
        found->second.frame = g_render_frame;
        g_cache_hits++;
        return &found->second;
    }
    if (found != g_range_cache.end()) { /* rewritten: the GPU may still read the old copy */
        found->second.dynamic = true;
        g_cache_bypass++;
        return nullptr;
    }
    {
        uint32_t at = 0;
        if (!CacheAllocate(bytes, at)) {
            g_cache_bypass++;
            return nullptr;
        }
        found = g_range_cache.emplace(key, CachedRange{}).first;
        found->second.offset = at;
        found->second.bytes = bytes;
        g_vcache_by_offset[at] = key;
        g_range_cache_bytes += bytes;
    }
    CachedRange& e = found->second;
    std::memcpy(g_vcache_ptr + e.offset, data, bytes);
    e.sum = sum;
    e.draw = g_draw_serial;
    e.frame = g_render_frame;
    if (index_size == 4) {
        const uint32_t* ix = reinterpret_cast<const uint32_t*>(src);
        uint32_t m = 0;
        for (uint32_t i = 0; i < bytes / 4; i++) m = std::max(m, ix[i]);
        e.max_index = m;
    } else if (index_size == 2) {
        const uint16_t* ix = reinterpret_cast<const uint16_t*>(src);
        uint32_t m = 0;
        for (uint32_t i = 0; i < bytes / 2; i++) m = std::max<uint32_t>(m, ix[i]);
        e.max_index = m;
    }
    g_cache_uploads++;
    return &e;
}

/* Vertex buffers and attribute formats of the draw, as shadPS4's GetVertexInputs */
void BindVertexInputs(const Program& p, const Regs& regs, uint32_t vertices, uint32_t instances) {
    static bool enabled[MaxAttribs];
    bool want[MaxAttribs] = {};
    /* the attributes the draw reads; interleaved ones (same buffer and stride, bases less than a
     * stride apart) are uploaded once and bound at their offsets in it */
    struct Input {
        GLuint loc;
        uint64_t base;
        uint32_t stride, bytes, divisor;
        VertexFormat fmt;
    };
    Input inputs[MaxAttribs];
    int count = 0;
    if (p.fetch) {
        using Rate = Shader::Gcn::VertexAttribute::InstanceIdType;
        for (const auto& attrib : p.fetch->attributes) {
            const GLuint loc = attrib.semantic;
            if (loc >= MaxAttribs) continue;
            const auto v = attrib.GetSharp(*p.vs.info);
            const auto fmt = VertexFormatOf(v.GetDataFmt(), v.GetNumberFmt());
            if (g_trace) {
                char b[96];
                std::snprintf(b, sizeof(b), " a%u=f%u/%u st%u %s", loc, unsigned(v.GetDataFmt()), unsigned(v.GetNumberFmt()),
                              unsigned(v.GetStride()), Hex(v.base_address).c_str());
                g_trace_tex += b;
            }
            if (!fmt.size || !v.base_address) {
                if (g_trace) g_trace_tex += fmt.size ? " SEM-ENDERECO;" : " FORMATO;";
                continue;
            }
            const auto rate = attrib.GetStepRate();
            const u32 divisor = rate == Rate::None ? 0
                                : rate == Rate::OverStepRate0 ? regs.vgt_instance_step_rate_0
                                : rate == Rate::OverStepRate1 ? regs.vgt_instance_step_rate_1
                                                              : 1;
            /* only the elements the draw can reach, not the whole buffer */
            const uint64_t elements = rate == Rate::None ? vertices : instances / std::max<u32>(divisor, 1) + 1;
            const uint64_t reach = v.GetStride() ? elements * v.GetStride() + 16 : 16;
            const uint32_t bytes = uint32_t(std::min<uint64_t>({reach, std::max<uint32_t>(v.GetSize(), 16), MaxVertexBytes}));
            inputs[count++] = {loc, v.base_address, uint32_t(v.GetStride()), bytes, divisor, fmt};
        }
    }
    bool grouped[MaxAttribs] = {};
    for (int i = 0; i < count; i++) {
        if (grouped[i]) continue;
        /* the group of inputs[i]: the lowest base among those interleaved with it */
        uint64_t start = inputs[i].base, end = inputs[i].base + inputs[i].bytes;
        int members[MaxAttribs], n = 0;
        for (int j = i; j < count; j++) {
            const Input& a = inputs[j];
            const bool same = j == i || (!grouped[j] && a.stride && a.stride == inputs[i].stride &&
                                         a.divisor == inputs[i].divisor &&
                                         (a.base > inputs[i].base ? a.base - inputs[i].base : inputs[i].base - a.base) <
                                             a.stride);
            if (!same) continue;
            grouped[j] = true;
            members[n++] = j;
            start = std::min(start, a.base);
            end = std::max<uint64_t>(end, a.base + a.bytes);
        }
        const uint32_t bytes = uint32_t(std::min<uint64_t>(end - start, MaxVertexBytes + 4096));
        if (!GuestReadable(start, bytes)) {
            if (g_trace) g_trace_tex += " ILEGIVEL " + std::to_string(bytes) + "B;";
            continue;
        }
        if (g_trace) g_trace_tex += " " + std::to_string(bytes) + "B x" + std::to_string(n) + ";";
        const void* src = reinterpret_cast<const void*>(uintptr_t(start));
        GLuint buffer = g_storage.buffer;
        uint32_t at = 0;
        if (const CachedRange* cached = CachedRangeFor(src, bytes)) {
            buffer = g_vcache_buffer;
            at = cached->offset;
        } else {
            at = UploadShared(src, bytes);
        }
        for (int m = 0; m < n; m++) {
            const Input& a = inputs[members[m]];
            glBindVertexBuffer(a.loc, buffer, at + GLintptr(a.base - start), a.stride);
            if (a.fmt.integer || p.inputs[a.loc] != InputKind::Float)
                glVertexAttribIFormat(a.loc, a.fmt.size, a.fmt.type, 0);
            else
                glVertexAttribFormat(a.loc, a.fmt.size, a.fmt.type, a.fmt.normalized, 0);
            glVertexAttribBinding(a.loc, a.loc);
            glVertexBindingDivisor(a.loc, a.divisor);
            want[a.loc] = true;
        }
    }
    for (GLuint loc = 0; loc < MaxAttribs; loc++) {
        if (want[loc] == enabled[loc]) continue;
        if (want[loc]) glEnableVertexAttribArray(loc);
        else glDisableVertexAttribArray(loc);
        enabled[loc] = want[loc];
    }
}

/* Base vertex and instance of the draw (shadPS4's GetDrawOffsets) */
std::pair<u32, u32> DrawOffsets(const Program& p, const Regs& regs) {
    return Gow3Common::DrawOffsets(p.vs, p.fetch, regs);
}

} // namespace

/* Debug: every render target to sdmc:/switch/gow3/rt_<frame>_<n>.ppm at half size (depth as
 * gray, normalized to its range), with a log line per target: draws this frame, mean and max. */
void DumpTargets(uint64_t frame) {
    static GLuint fbo = 0;
    if (!fbo) glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
    int n = 0;
    std::vector<float> strip;
    std::vector<uint8_t> image;
    std::vector<float> values;
    for (const auto& [address, t] : g_targets) {
        if (!t.texture) continue;
        n++;
        const bool depth = t.format == GL_DEPTH_COMPONENT32F;
        glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, depth ? 0 : t.texture, 0);
        glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, depth ? t.texture : 0, 0);
        glReadBuffer(depth ? GL_NONE : GL_COLOR_ATTACHMENT0);
        const auto draws = g_frame_all_draws.count(address) ? g_frame_all_draws[address] : 0u;
        char msg[256];
        if (glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            std::snprintf(msg, sizeof(msg), "rt %d 0x%llx formato 0x%x: nao legivel", n, (unsigned long long)address, t.format);
            Log(msg);
            continue;
        }
        const uint32_t w = t.width / 2, h = t.height / 2, ch = depth ? 1 : 4;
        values.assign(size_t(w) * h * 3, 0.f);
        double sum[4] = {};
        float mx[4] = {-1e30f, -1e30f, -1e30f, -1e30f}, mn = 1e30f;
        constexpr uint32_t Rows = 16;
        strip.resize(size_t(t.width) * Rows * ch);
        for (uint32_t y0 = 0; y0 < t.height; y0 += Rows) {
            const uint32_t rows = std::min(Rows, t.height - y0);
            glReadPixels(0, y0, t.width, rows, depth ? GL_DEPTH_COMPONENT : GL_RGBA, GL_FLOAT, strip.data());
            for (uint32_t r = 0; r < rows; r += 2) {
                const uint32_t y = (y0 + r) / 2;
                if (y >= h) break;
                for (uint32_t x = 0; x < w; x++) {
                    const float* px = &strip[(size_t(r) * t.width + x * 2) * ch];
                    for (uint32_t c = 0; c < ch; c++) {
                        sum[c] += px[c];
                        mx[c] = std::max(mx[c], px[c]);
                    }
                    if (depth) mn = std::min(mn, px[0]);
                    for (uint32_t c = 0; c < 3; c++) values[(size_t(y) * w + x) * 3 + c] = px[depth ? 0 : c];
                }
            }
        }
        const double count = double(w) * h;
        if (depth) {
            std::snprintf(msg, sizeof(msg), "rt %d 0x%llx %ux%u profundidade: %u draws, min %.4f max %.4f media %.4f",
                          n, (unsigned long long)address, t.width, t.height, draws, mn, mx[0], sum[0] / count);
        } else {
            std::snprintf(msg, sizeof(msg), "rt %d 0x%llx %ux%u formato 0x%x: %u draws, media %.3f %.3f %.3f %.3f, max %.3f %.3f %.3f %.3f",
                          n, (unsigned long long)address, t.width, t.height, t.format, draws, sum[0] / count, sum[1] / count,
                          sum[2] / count, sum[3] / count, mx[0], mx[1], mx[2], mx[3]);
        }
        Log(msg);
        /* PPM, top row first (targets are stored that way) */
        image.resize(size_t(w) * h * 3);
        const float range = depth ? std::max(mx[0] - mn, 1e-6f) : 1.f, base = depth ? mn : 0.f;
        for (size_t i = 0; i < image.size(); i++)
            image[i] = uint8_t(std::clamp((values[i] - base) / range, 0.f, 1.f) * 255.f + 0.5f);
        char path[96];
        std::snprintf(path, sizeof(path), "sdmc:/switch/gow3/rt_%05llu_%02d.ppm", (unsigned long long)frame, n);
        if (FILE* f = std::fopen(path, "wb")) {
            std::fprintf(f, "P6\n%u %u\n255\n", w, h);
            std::fwrite(image.data(), 1, image.size(), f);
            std::fclose(f);
        }
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
}

extern "C" size_t gow3_heap_free_mb() {
    return HeapFreeMB();
}

extern "C" void gow3_render_note(const char* message) {
    Log(message);
}

extern "C" void gow3_render_set_log(void (*sink)(const char*)) {
    g_log = sink;
    Gow3Common::SetLog(sink);
}

extern "C" int gow3_render_init(int window_width, int window_height) {
    /* render targets are single-sampled here: multisampled guest images (the 2-sample depth
     * buffer, MSAA color) are translated and bound as plain 2D textures of those targets */
    AmdGpu::no_msaa = true;
    if (FILE* f = std::fopen("sdmc:/switch/gow3/no_render", "r")) {
        std::fclose(f);
        g_draw_enabled = false;
        Log("desenho desativado (no_render)");
    }
    if (FILE* f = std::fopen("sdmc:/switch/gow3/full_res", "r")) {
        std::fclose(f);
        g_scale = 1.0f;
        Log("render targets em resolucao nativa (full_res)");
    }
    /* sdmc:/switch/gow3/render_scale: the scale of the large targets as a number (0.5 default;
     * 0.33 renders the 1920x1080 scene at 640x360: fewer pixels for the GPU, log 59 at ~100-180
     * ms of GPU per gameplay frame) */
    if (FILE* f = std::fopen("sdmc:/switch/gow3/render_scale", "r")) {
        float scale = 0.f;
        if (std::fscanf(f, "%f", &scale) == 1 && scale >= 0.2f && scale <= 1.0f) {
            g_scale = scale;
            Log("escala dos render targets: " + std::to_string(scale) + " (render_scale)");
        }
        std::fclose(f);
    }
    if (FILE* f = std::fopen("sdmc:/switch/gow3/no_depth", "r")) {
        std::fclose(f);
        g_no_depth = true;
        Log("teste de profundidade desligado (no_depth)");
    }
    glGenQueries(2, g_samples_query);
    for (auto [file, flag, what] : {std::tuple{"sdmc:/switch/gow3/test_quad", &g_test_quad, "triangulo de teste (test_quad)"},
                                    std::tuple{"sdmc:/switch/gow3/magenta_ps", &g_magenta_ps, "pixel shaders magenta (magenta_ps)"}}) {
        if (FILE* f = std::fopen(file, "r")) {
            std::fclose(f);
            *flag = true;
            Log(what);
        }
    }
    if (FILE* f = std::fopen("sdmc:/switch/gow3/dump_targets", "r")) {
        std::fclose(f);
        g_dump_targets = true;
        Log("alvos de render salvos no primeiro frame com 300+ draws depois dos frames 1200, 2400 e 3600, e com 1500+ draws depois de 4800 e 5400 (dump_targets)");
    }
    if (FILE* f = std::fopen("sdmc:/switch/gow3/flip_winding", "r")) {
        std::fclose(f);
        g_flip_winding = true;
        Log("face frontal invertida (flip_winding)");
    }
    if (FILE* f = std::fopen("sdmc:/switch/gow3/no_textures", "r")) {
        std::fclose(f);
        g_textures = false;
        Log("texturas do jogo desligadas (no_textures)");
    }
    /* sdmc:/switch/gow3/tex_max_dim: largest side loaded (default 256) */
    uint32_t max_dim = 256;
    if (FILE* f = std::fopen("sdmc:/switch/gow3/tex_max_dim", "r")) {
        unsigned v = 0;
        if (std::fscanf(f, "%u", &v) == 1 && v >= 16 && v <= 2048) max_dim = v;
        std::fclose(f);
    }
    Gow3::TextureConfigure(max_dim, 32ull << 20);
    Gow3::TextureSetLog(g_log);
    Log("texturas: lado maximo " + std::to_string(max_dim) + ", orcamento 32 MB");
    if (FILE* f = std::fopen("sdmc:/switch/gow3/no_vertex_cache", "r")) {
        std::fclose(f);
        g_vertex_cache = false;
        Log("cache de vertices desativado (no_vertex_cache)");
    }
    if (FILE* f = std::fopen("sdmc:/switch/gow3/no_loop_guard", "r")) {
        std::fclose(f);
        g_no_loop_guard = true;
        Log("lacos dos shaders sem limite (no_loop_guard)");
    }
    if (FILE* f = std::fopen("sdmc:/switch/gow3/show_busiest", "r")) {
        std::fclose(f);
        g_show_busiest = true;
        Log("mostrando o alvo com mais draws (show_busiest)");
    }
    if (FILE* f = std::fopen("sdmc:/switch/gow3/no_gpu_draws", "r")) {
        std::fclose(f);
        g_gpu_draws = false;
        Log("sem glDraw (no_gpu_draws)");
    }
    if (FILE* f = std::fopen("sdmc:/switch/gow3/no_draw_calls", "r")) {
        std::fclose(f);
        g_draw_calls = false;
        Log("programas criados, sem draws (no_draw_calls)");
    }
    g_window_w = window_width;
    g_window_h = window_height;
    GLint ssbo_align = 256;
    glGetIntegerv(GL_SHADER_STORAGE_BUFFER_OFFSET_ALIGNMENT, &ssbo_align);
    GLint ubo_align = 256;
    glGetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &ubo_align);
    /* 32 MB in use + 16 MB never handed out: reads past the last binding stay inside the buffer */
    if (!g_storage.Init(48u << 20, std::max<uint32_t>(std::max(ssbo_align, ubo_align), 16)))
        Log("ARB_buffer_storage indisponivel: sem uploads");
    glGenVertexArrays(1, &g_vao);
    /* GCN's color blocks encode linear output into sRGB targets (number format Srgb) and blend in
     * linear, and sampling decodes them; GL does the encoding only with FRAMEBUFFER_SRGB. Without
     * it every write/read through an sRGB target darkened the image by the gamma curve (0.5 read
     * back as 0.21), pass after pass: the near-black scene of logs 49-57. Blits copy raw values
     * and turn it off around them. sdmc:/switch/gow3/no_srgb_writes: the old behavior (debug). */
    if (FILE* f = std::fopen("sdmc:/switch/gow3/no_srgb_writes", "r")) {
        std::fclose(f);
        Log("escrita sRGB desativada (no_srgb_writes)");
    } else {
        glEnable(GL_FRAMEBUFFER_SRGB);
        g_srgb_writes = true;
    }
    /* ARB_clip_control (GL 4.5) is outside the GL 4.3 glad loader: fetch it from EGL */
    g_clip_control = reinterpret_cast<ClipControlFn>(eglGetProcAddress("glClipControl"));
    if (!g_clip_control) Log("glClipControl indisponivel: a imagem pode sair invertida");
    SetClipOrigin(UpperLeft);
    return 1;
}

/* Texture units of the program: render targets by address, guest textures, placeholders for
 * the rest (an empty unit is undefined behaviour on the GPU) */
/* Guest addresses of the draw's attachments (color 0..3, depth) */
uint64_t g_attached[5] = {};

/* A copy of a target made now, for draws that sample the target they render to */
GLuint TargetCopy(const Target& t) {
    struct Copy {
        GLuint texture = 0;
        uint32_t width = 0, height = 0;
        GLenum format = 0;
    };
    static std::unordered_map<GLuint, Copy> copies; /* by the target's texture */
    Copy& c = copies[t.texture];
    if (c.texture && (c.width != t.width || c.height != t.height || c.format != t.format)) {
        glDeleteTextures(1, &c.texture);
        c.texture = 0;
    }
    if (!c.texture) {
        glGenTextures(1, &c.texture);
        glBindTexture(GL_TEXTURE_2D, c.texture);
        glTexStorage2D(GL_TEXTURE_2D, 1, t.format, t.width, t.height);
        c.width = t.width, c.height = t.height, c.format = t.format;
    }
    glCopyImageSubData(t.texture, GL_TEXTURE_2D, 0, 0, 0, 0, c.texture, GL_TEXTURE_2D, 0, 0, 0, 0, t.width, t.height, 1);
    g_stats.tex_target_binds++;
    return c.texture;
}

void BindTextures(const Program& p, const GLuint* color, GLuint depth) {
    float scales[MaxTextureUnits * 2];
    std::fill(std::begin(scales), std::end(scales), 1.f);
    for (const auto& [unit, target] : p.sampler_units) {
        float scale = 1.f;
        const GLenum bind = target == 0x8DD0 ? GL_TEXTURE_2D : target;
        const bool shadow = target == 0x8DD0;
        GLuint tex = 0, sampler = 0;
        const Gow3::TextureSlot* slot = nullptr;
        const Gow3::TranslatedStage* st = nullptr;
        for (const auto* stage : {&p.vs, &p.ps})
            for (const auto& s : stage->textures)
                if (s.unit == unit) slot = &s, st = stage;
        if (g_textures && slot && slot->image >= 0 && size_t(slot->image) < st->info->images.size()) {
            const auto& res = st->info->images[slot->image];
            const AmdGpu::Image image = res.GetSharp(*st->info);
            g_stage = "textura";
            bool integer = false;
            std::string what;
            if (image.Valid() && image.Address()) {
                if (auto t = g_targets.find(image.Address()); t != g_targets.end() && bind == GL_TEXTURE_2D) {
                    /* render to texture; never the target being drawn (a feedback loop) */
                    const uint64_t at = image.Address();
                    if (std::find(std::begin(g_attached), std::end(g_attached), at) == std::end(g_attached)) {
                        tex = t->second.texture;
                        scale = t->second.scale;
                        g_stats.tex_target_binds++;
                        what = "alvo";
                    } else {
                        /* the PS4 reads the target it draws (post-processing in place, each pixel
                         * its own texel); GL calls that a feedback loop: read a copy instead */
                        tex = TargetCopy(t->second);
                        scale = t->second.scale;
                        what = "copia-do-alvo";
                    }
                } else {
                    const auto g = Gow3::GetGuestTexture(image, bind, res.is_depth);
                    tex = g.texture;
                    integer = g.integer;
                    scale = g.scale;
                    what = tex ? "tex" : "FALHOU";
                }
            } else {
                what = "T#invalido";
            }
            if (g_trace) {
                char b[160];
                std::snprintf(b, sizeof(b), " u%d=%s %s %ux%u f%u/%u t%u tipo%u%s;", unit, what.c_str(), Hex(image.Address()).c_str(),
                              unsigned(image.width) + 1, unsigned(image.height) + 1, unsigned(image.GetDataFmt()),
                              unsigned(image.GetNumberFmt()), unsigned(image.tiling_index), unsigned(image.type),
                              res.is_depth ? " depth" : "");
                g_trace_tex += b;
            }
            if (tex && slot->sampler >= 0 && size_t(slot->sampler) < st->info->samplers.size())
                sampler = Gow3::GetSampler(st->info->samplers[slot->sampler].GetSharp(*st->info), shadow, integer);
        }
        if (g_trace && !slot) g_trace_tex += " u" + std::to_string(unit) + "=sem-slot;";
        glActiveTexture(GL_TEXTURE0 + unit);
        glBindTexture(bind, tex ? tex : Placeholder(target));
        glBindSampler(unit, sampler);
        if (unit < MaxTextureUnits && tex) scales[unit * 2] = scales[unit * 2 + 1] = scale;
    }
    glActiveTexture(GL_TEXTURE0);
    if (p.tex_scale_loc >= 0) glUniform2fv(p.tex_scale_loc, MaxTextureUnits, scales);
}

using Gow3Common::ClearColor;
using Gow3Common::MarkMetaCleared;
using Gow3Common::TakeMetaClear;

/* Clears due before drawing into the bound framebuffer. Returns false when the draw itself is
 * not to be rendered (fast clear elimination, FMASK decompression, a depth-only clear draw). */
bool ApplyClears(const Regs& regs, const GLuint color[4], GLuint depth) {
    using Mode = AmdGpu::ColorControl::OperationMode;
    const Mode mode = regs.color_control.mode;
    for (u32 cb = 0; cb < 4; cb++) {
        const auto& col = regs.color_buffers[cb];
        if (!color[cb] || !col.info.fast_clear || !col.CmaskAddress()) continue;
        if (!TakeMetaClear(col.CmaskAddress(), false)) continue;
        const auto value = ClearColor(col);
        glColorMaski(cb, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glClearBufferfv(GL_COLOR, GLint(cb), value.data());
        Gow3Common::CountMetaClearApplied();
    }
    bool depth_only_clear = false;
    if (depth) {
        const auto& dc = regs.depth_control;
        const uint64_t htile = regs.depth_buffer.z_info.tile_surface_enable ? regs.depth_htile_data_base.GetAddress() : 0;
        const bool by_meta = htile && TakeMetaClear(htile, true);
        const bool by_draw = regs.depth_render_control.depth_clear_enable && dc.depth_enable && dc.depth_write_enable;
        if (by_meta || by_draw) {
            glDepthMask(GL_TRUE);
            glClearBufferfv(GL_DEPTH, 0, &regs.depth_clear);
            Gow3Common::CountMetaClearApplied();
        }
        depth_only_clear = by_draw && !regs.color_target_mask.raw;
    }
    if (mode == Mode::EliminateFastClear || mode == Mode::FmaskDecompress) return false;
    return !depth_only_clear;
}

/* MSAA resolve pass: color buffer 0 into color buffer 1 (targets are single-sampled: a copy) */
void Resolve(const Regs& regs) {
    const auto& src = regs.color_buffers[0];
    const auto& dst = regs.color_buffers[1];
    auto it = g_targets.find(src.Address());
    if (!g_draw_enabled || !src || !dst || it == g_targets.end() || !it->second.texture) return;
    const auto fmt = ColorFormat(dst.GetDataFmt(), dst.GetNumberFmt());
    const GLuint to = GetTarget(dst.Address(), dst.Pitch(), dst.Height(), fmt.internal);
    static GLuint fbo[2];
    if (!fbo[0]) glGenFramebuffers(2, fbo);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo[0]);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, it->second.texture, 0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo[1]);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, to, 0);
    const Target& d = g_targets[dst.Address()];
    glDisable(GL_SCISSOR_TEST);
    glColorMaski(0, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    if (g_srgb_writes) glDisable(GL_FRAMEBUFFER_SRGB);
    glBlitFramebuffer(0, 0, it->second.width, it->second.height, 0, 0, d.width, d.height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    if (g_srgb_writes) glEnable(GL_FRAMEBUFFER_SRGB);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    static int reports;
    if (reports++ < 4) Log("resolve MSAA: alvo copiado");
}

extern "C" void gow3_render_fill(uint64_t address, uint32_t bytes, uint32_t value) {
    (void)value;
    MarkMetaCleared(address, bytes, 0);
}

/* Compute shaders that write metadata: without running them, a V# (or a table of V#s behind a
 * pointer) in the user data that starts at a metadata surface counts as a clear, as shadPS4
 * assumes for compute writes to metadata without address swizzling. */
extern "C" void gow3_render_dispatch(const uint32_t* raw) {
    const Regs& regs = *reinterpret_cast<const Regs*>(raw);
    const auto& ud = regs.cs_program.user_data;
    {
        /* each compute shader once, for the log: what dispatches there are */
        static std::unordered_map<uint64_t, int> seen;
        const uint64_t cs = uint64_t(regs.cs_program.address) << 8;
        if (seen.size() < 32 && !seen[cs]++) {
            char msg[320];
            int n = std::snprintf(msg, sizeof(msg), "dispatch CS 0x%llx %ux%ux%u ud:", (unsigned long long)cs,
                                  regs.cs_program.dim_x, regs.cs_program.dim_y, regs.cs_program.dim_z);
            for (size_t i = 0; i < 12 && n < int(sizeof(msg)) - 10; i++) n += std::snprintf(msg + n, sizeof(msg) - n, " %08x", ud[i]);
            Log(msg);
        }
    }
    Gow3Common::ScanDispatchForMetaClears(regs);
}

/* CPU time of each phase of the draws (system counter, 19.2 MHz), for the [GPU TEMPO] report */
enum Phase { PhaseTargets, PhaseProgram, PhaseState, PhaseBuffers, PhaseTextures, PhaseVertices, PhaseCall, PhaseCount };
uint64_t g_phase[PhaseCount];
inline uint64_t Ticks() {
    uint64_t t;
    asm volatile("mrs %0, cntpct_el0" : "=r"(t)); /* as libnx armGetSystemTick: cntvct_el0 traps on Horizon (log 55) */
    return t;
}
struct PhaseClock {
    uint64_t last = Ticks();
    void Mark(Phase phase) {
        const uint64_t now = Ticks();
        g_phase[phase] += now - last;
        last = now;
    }
};

extern "C" void gow3_render_phase_report(char* out, size_t size, double frames) {
    static const char* names[PhaseCount] = {"alvos", "programa", "estado", "buffers", "texturas", "vertices", "chamada"};
    int n = std::snprintf(out, size, "cache de vertices %zu MB, %llu reusos, %llu envios, %llu pelo ring; draws por fase:",
                          g_range_cache_bytes >> 20, (unsigned long long)g_cache_hits,
                          (unsigned long long)g_cache_uploads, (unsigned long long)g_cache_bypass);
    g_cache_hits = g_cache_uploads = g_cache_bypass = 0;
    for (int i = 0; i < PhaseCount && n > 0 && size_t(n) < size; i++) {
        n += std::snprintf(out + n, size - n, " %s %.1f ms", names[i], g_phase[i] / 19200.0 / frames);
        g_phase[i] = 0;
    }
}

extern "C" void gow3_render_draw(const uint32_t* raw, const Gow3Draw* d) {
    const Regs& regs = *reinterpret_cast<const Regs*>(raw);
    PhaseClock clock;
    g_stats.draws++;
    if (!d->count) return;
    if (d->count > (4u << 20)) { /* a misread packet: millions of vertices would hang the GPU */
        g_stats.skipped_unsupported++;
        static int reports;
        if (reports++ < 8) Log("draw com contagem absurda ignorado: " + std::to_string(d->count));
        return;
    }

    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Resolve) {
        Resolve(regs);
        return;
    }

    /* Color targets 0..3 and depth */
    GLuint color[4] = {};
    bool any = false;
    for (u32 cb = 0; cb < 4; cb++) {
        const auto& col = regs.color_buffers[cb];
        if (!col || !regs.color_target_mask.GetMask(cb) || !col.Address()) continue;
        const auto fmt = ColorFormat(col.GetDataFmt(), col.GetNumberFmt());
        color[cb] = GetTarget(col.Address(), col.Pitch(), col.Height(), fmt.internal);
        any = true;
    }
    GLuint depth = 0;
    if (regs.depth_buffer.DepthValid() && regs.depth_control.depth_enable) {
        const auto& db = regs.depth_buffer;
        depth = GetTarget(db.DepthAddress(), db.Pitch(), db.Height(), GL_DEPTH_COMPONENT32F);
        any = true;
    }
    if (g_trace) g_trace_draw++;
    g_frame_calls++;
    {
        uint64_t first = 0;
        for (u32 cb = 0; cb < 4 && !first; cb++)
            if (color[cb]) first = regs.color_buffers[cb].Address();
        if (!first && depth) first = regs.depth_buffer.DepthAddress();
        g_draw_scale = first ? g_targets[first].scale : g_scale;
    }
    if (!any) {
        g_stats.skipped_no_target++;
        Trace("sem alvo");
        return;
    }
    if (g_draw_enabled && g_draw_calls) {
        glBindFramebuffer(GL_FRAMEBUFFER, GetFramebuffer(color, depth));
        glDisable(GL_SCISSOR_TEST);
        if (!ApplyClears(regs, color, depth)) {
            Trace("so clear/passe especial, modo " + std::to_string(unsigned(regs.color_control.mode)) + " db " +
                  Hex(depth ? regs.depth_buffer.DepthAddress() : 0) + " valor " + std::to_string(regs.depth_clear));
            return;
        }
    }

    bool supported;
    const GLenum mode = PrimitiveGl(regs.primitive_type, supported);
    if (!supported || !regs.vs_program.address || !regs.ps_program.address) {
        Trace("nao suportado: primitiva " + std::to_string(unsigned(regs.primitive_type)) + " VS " +
              Hex(regs.vs_program.address << 8) + " PS " + Hex(regs.ps_program.address << 8));
        g_stats.skipped_unsupported++;
        return;
    }
    const bool rect = regs.primitive_type == AmdGpu::PrimitiveType::RectList;
    clock.Mark(PhaseTargets);
    Program* p = GetProgram(regs, regs.vs_program.address << 8, regs.ps_program.address << 8, rect);
    if (!p) {
        Trace("sem programa");
        g_stats.skipped_no_program++;
        return;
    }
    if (!g_draw_enabled || !g_draw_calls) return; /* programs are still translated (and built) */
    clock.Mark(PhaseProgram);

    if (color[0]) g_frame_target_draws[regs.color_buffers[0].Address()]++;
    g_frame_draws++;
    if (g_dump_targets) {
        for (u32 cb = 0; cb < 4; cb++)
            if (color[cb]) g_frame_all_draws[regs.color_buffers[cb].Address()]++;
        if (depth) g_frame_all_draws[regs.depth_buffer.DepthAddress()]++;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, GetFramebuffer(color, depth));
    const bool flipped = ApplyViewport(regs);
    glDisable(GL_SCISSOR_TEST);
    ApplyState(regs, color, flipped);
    glUseProgram(p->program);
    if (p->base_instance_loc >= 0) glUniform1i(p->base_instance_loc, 0);

    Shader::PushData push{};
    push.xoffset = regs.viewport_control.xoffset_enable ? regs.viewports[0].xoffset : 0.f;
    push.xscale = regs.viewport_control.xscale_enable ? regs.viewports[0].xscale : 1.f;
    push.yoffset = regs.viewport_control.yoffset_enable ? regs.viewports[0].yoffset : 0.f;
    push.yscale = regs.viewport_control.yscale_enable ? regs.viewports[0].yscale : 1.f;
    if (g_draw_scale != 1.0f) push.scene_size = u32(1920 * g_draw_scale) | (u32(1080 * g_draw_scale) << 16);
    clock.Mark(PhaseState);
    Shader::Backend::Bindings bnd{};
    g_trace_buf.clear();
    BindStageBuffers(p->vs, AmdGpu::GetParams(regs.vs_program), bnd, push);
    BindStageBuffers(p->ps, AmdGpu::GetParams(regs.ps_program), bnd, push);
    const uint32_t at = g_storage.Push(&push, sizeof(push));
    glBindBufferRange(GL_UNIFORM_BUFFER, 0, g_storage.buffer, at, sizeof(push));

    clock.Mark(PhaseBuffers);
    g_trace_tex.clear();
    for (u32 cb = 0; cb < 4; cb++) g_attached[cb] = color[cb] ? regs.color_buffers[cb].Address() : 0;
    g_attached[4] = depth ? regs.depth_buffer.DepthAddress() : 0;
    BindTextures(*p, color, depth);
    clock.Mark(PhaseTextures);
    g_stage = "draw";
    static GLuint trace_query = 0;
    if (g_trace) {
        if (!trace_query) glGenQueries(1, &trace_query);
        glBeginQuery(GL_SAMPLES_PASSED, trace_query);
    } else if (!g_query_active) {
        glBeginQuery(GL_SAMPLES_PASSED, g_samples_query[g_query_slot]);
        g_query_active = true;
    }
    glBindVertexArray(g_vao);
    const GLsizei instances = d->instances ? d->instances : 1;
    const auto [vertex_offset, instance_offset] = DrawOffsets(*p, regs);
    /* vertices the draw reaches: up to the largest index */
    uint32_t max_vertex = d->count;
    g_draw_serial++;
    /* copied out: the entry may move as the vertex ranges below take ring space */
    bool index_cached = false;
    uint32_t index_offset = 0;
    const CachedRange* cached_index = nullptr;
    if (d->indexed && GuestReadable(d->index_addr, uint64_t(d->count) * d->index_size) &&
        (cached_index = CachedRangeFor(reinterpret_cast<const void*>(uintptr_t(d->index_addr)), d->count * d->index_size,
                                       d->index_size))) {
        max_vertex = std::min<uint32_t>(cached_index->max_index, 0xffffff) + 1;
        index_cached = true;
        index_offset = cached_index->offset;
    } else if (d->indexed && GuestReadable(d->index_addr, uint64_t(d->count) * d->index_size)) {
        max_vertex = 0;
        if (d->index_size == 4) {
            const uint32_t* ix = reinterpret_cast<const uint32_t*>(uintptr_t(d->index_addr));
            for (uint32_t i = 0; i < d->count; i++) max_vertex = std::max(max_vertex, ix[i]);
        } else {
            const uint16_t* ix = reinterpret_cast<const uint16_t*>(uintptr_t(d->index_addr));
            for (uint32_t i = 0; i < d->count; i++) max_vertex = std::max<uint32_t>(max_vertex, ix[i]);
        }
        max_vertex = std::min<uint32_t>(max_vertex, 0xffffff) + 1;
    }
    BindVertexInputs(*p, regs, max_vertex + vertex_offset, uint32_t(instances) + instance_offset);
    if (!g_gpu_draws) return;
    clock.Mark(PhaseVertices);
    if (p->base_instance_loc >= 0) glUniform1i(p->base_instance_loc, GLint(instance_offset));
    /* the driver finishes some programs at their first draw: measured to see what it costs */
    const bool first_draw = p->first_draw;
    const auto t_draw = std::chrono::steady_clock::now();
    p->first_draw = false;
    if (index_cached) {
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g_vcache_buffer);
        glDrawElementsInstancedBaseVertexBaseInstance(mode, d->count, d->index_size == 4 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT,
                                                      reinterpret_cast<const void*>(uintptr_t(index_offset)),
                                                      instances, GLint(vertex_offset), instance_offset);
    } else if (d->indexed && GuestReadable(d->index_addr, uint64_t(d->count) * d->index_size)) {
        const uint32_t bytes = d->count * d->index_size;
        if (bytes > g_storage.RegionSize()) {
            g_stats.skipped_unsupported++;
            return;
        }
        const uint32_t offset = g_storage.Push(reinterpret_cast<const void*>(uintptr_t(d->index_addr)), bytes);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g_storage.buffer);
        glDrawElementsInstancedBaseVertexBaseInstance(
            mode, d->count, d->index_size == 4 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT,
            reinterpret_cast<const void*>(uintptr_t(offset)), instances, GLint(vertex_offset), instance_offset);
    } else {
        glDrawArraysInstancedBaseInstance(mode, GLint(vertex_offset), d->count, instances, instance_offset);
    }
    g_stats.drawn++;
    clock.Mark(PhaseCall);
    if (first_draw) {
        static int logged;
        const int ms = MsSince(t_draw);
        if (ms >= 20 && logged++ < 60) Log("primeiro draw do programa " + std::to_string(p->number) + ": " + std::to_string(ms) + " ms");
    }
    if (g_trace) {
        glEndQuery(GL_SAMPLES_PASSED);
        GLuint samples = 0;
        glGetQueryObjectuiv(trace_query, GL_QUERY_RESULT, &samples);
        const auto& dc = regs.depth_control;
        const auto& b0 = regs.blend_control[0];
        char head[320];
        std::snprintf(head, sizeof(head),
                      "cb0 %s m%x cb1 %s db %s z%u/%u/f%u blend%u(%u,%u) VS %s PS %s n%u x%u prim%u amostras %u;",
                      Hex(color[0] ? regs.color_buffers[0].Address() : 0).c_str(), regs.color_target_mask.raw & 0xffff,
                      Hex(color[1] ? regs.color_buffers[1].Address() : 0).c_str(),
                      Hex(depth ? regs.depth_buffer.DepthAddress() : 0).c_str(), unsigned(dc.depth_enable),
                      unsigned(dc.depth_write_enable), unsigned(dc.depth_func), unsigned(b0.enable),
                      unsigned(b0.color_src_factor), unsigned(b0.color_dst_factor),
                      Hex(regs.vs_program.address << 8).c_str(), Hex(regs.ps_program.address << 8).c_str(), d->count,
                      unsigned(instances), unsigned(regs.primitive_type), samples);
        const auto& vp = regs.viewports[0];
        const auto& ss = regs.screen_scissor;
        const auto& gs = regs.generic_scissor;
        const auto& vs0 = regs.viewport_scissors[0];
        char geo[256];
        std::snprintf(geo, sizeof(geo),
                      " vp x%.0f+-%.0f y%.0f+-%.0f clip%u esc%.2f; tesoura tela %d,%d-%d,%d gen %u,%u-%u,%u vp0 %u,%u-%u,%u ofs %d,%d;",
                      vp.xoffset, vp.xscale, vp.yoffset, vp.yscale, unsigned(regs.IsClipDisabled()), g_draw_scale,
                      ss.top_left_x, ss.top_left_y, ss.bottom_right_x, ss.bottom_right_y, unsigned(gs.top_left_x),
                      unsigned(gs.top_left_y), unsigned(gs.bottom_right_x), unsigned(gs.bottom_right_y),
                      unsigned(vs0.top_left_x), unsigned(vs0.top_left_y), unsigned(vs0.bottom_right_x),
                      unsigned(vs0.bottom_right_y), int(regs.window_offset.window_x_offset),
                      int(regs.window_offset.window_y_offset));
        const auto& pcl = regs.polygon_control;
        char cull[160];
        std::snprintf(cull, sizeof(cull), " cull f%u t%u face%u max_v %u ofs %u; z %.3f+%.3f zclip%u%u esp%u limpa %.3f;",
                      unsigned(pcl.cull_front), unsigned(pcl.cull_back), unsigned(pcl.front_face), max_vertex, vertex_offset,
                      vp.zoffset, vp.zscale, unsigned(regs.clipper_control.zclip_near_disable),
                      unsigned(regs.clipper_control.zclip_far_disable), unsigned(regs.clipper_control.clip_space), regs.depth_clear);
        if (regs.clipper_control.dx_rasterization_kill) std::strncat(cull, " RASTER-KILL;", sizeof(cull) - std::strlen(cull) - 1);
        Trace(head + std::string(geo) + cull + g_trace_tex + g_trace_buf);
    }
    if (g_stats.drawn <= 64) {
        const GLenum err = glGetError();
        if (err != GL_NO_ERROR) {
            char msg[96];
            std::snprintf(msg, sizeof(msg), "erro GL 0x%x no draw %llu", err, (unsigned long long)g_stats.drawn);
            Log(msg);
        }
    }
}

extern "C" int gow3_render_present(uint64_t address, uint32_t width, uint32_t height) {
    g_frame_ranges.clear();
    g_render_frame++;
    g_stage = "present";
    Gow3::TextureNewFrame();
    {
        static uint64_t frames;
        if (!(++frames % 600)) {
            Log(Gow3Common::MetaSummary());
        }
    }
    /* textures share the host heap with Mesa and the game's host side: keep 24 MB free, but
     * never below the 12 MB a frame uses (reloading textures every frame stalls the GPU thread).
     * mallinfo walks the whole heap under the malloc lock: once a second. */
    {
        static uint32_t frames;
        if (!(frames++ % 60)) {
            const Gow3::TextureStats t = Gow3::TextureGetStats();
            const int64_t free_mb = int64_t(HeapFreeMB());
            const int64_t budget = std::clamp<int64_t>(int64_t(t.bytes >> 20) + free_mb - 24, 12, 32);
            Gow3::TextureSetBudget(uint64_t(budget) << 20);
        }
    }
    if (g_query_active) {
        glEndQuery(GL_SAMPLES_PASSED);
        g_query_active = false;
        /* the previous frame's count, without waiting for this one */
        const GLuint other = g_samples_query[g_query_slot ^ 1];
        GLuint ready = 0;
        if (glIsQuery(other)) glGetQueryObjectuiv(other, GL_QUERY_RESULT_AVAILABLE, &ready);
        if (ready) {
            GLuint64 samples = 0;
            glGetQueryObjectui64v(other, GL_QUERY_RESULT, &samples);
            g_samples_last = samples;
        }
        g_query_slot ^= 1;
    }
    if (g_show_busiest && !g_frame_target_draws.empty()) {
        uint32_t most = 0;
        for (const auto& [addr, draws] : g_frame_target_draws)
            if (draws > most) most = draws, address = addr;
        width = height = 0;
        static uint64_t frames;
        if (!(frames++ % 300)) {
            const auto t = g_targets.find(address);
            char msg[160];
            std::snprintf(msg, sizeof(msg), "alvo mostrado 0x%llx: %u draws, %ux%u formato 0x%x; pixels aprovados no frame: %llu",
                          (unsigned long long)address, most, t != g_targets.end() ? t->second.width : 0,
                          t != g_targets.end() ? t->second.height : 0, t != g_targets.end() ? t->second.format : 0,
                          (unsigned long long)g_samples_last);
            Log(msg);
        }
    }
    g_frame_target_draws.clear();
    if (g_dump_targets) {
        static uint64_t frame;
        frame++;
        /* from each mark on, the first heavy frame (gameplay, not a loading screen or a video) is
         * traced and saved; a frame is traced when the one before it was heavy, and one is taken
         * anyway 1800 frames after the mark */
        /* the last two wait for gameplay (log 47: 3000-5000 draws from frame ~4600 on the console) */
        static const uint64_t marks[] = {1200, 2400, 3600, 4800, 5400};
        static const uint32_t heavy[] = {300, 300, 300, 1500, 1500};
        constexpr size_t Marks = sizeof(marks) / sizeof(marks[0]);
        static size_t mark;
        const uint32_t Heavy = heavy[mark < Marks ? mark : Marks - 1];
        /* the gameplay marks wait for a heavy frame however long it takes (the opening video
         * runs thousands of frames in the emulator) */
        const auto late = [&](uint64_t f) { return heavy[mark] < 1500 && f >= marks[mark] + 1800; };
        if (g_trace && mark < Marks && (g_frame_draws >= Heavy || late(frame))) {
            Log("alvos de render no frame " + std::to_string(frame) + " (" + std::to_string(g_frame_draws) + " draws):");
            DumpTargets(frame);
            mark++;
        } else if (g_trace) {
            Log("frame " + std::to_string(frame) + " leve (" + std::to_string(g_frame_draws) + " draws): nao salvo");
        }
        /* the draws of the next frame are traced (each with its own occlusion query) */
        g_trace = mark < Marks && frame + 1 >= marks[mark] &&
                  (g_frame_draws >= heavy[mark] || late(frame + 1));
        g_trace_draw = 0;
        g_trace_tail = std::max<int>(TraceHead, int(g_frame_calls) - TraceTail);
        g_frame_calls = 0;
        if (g_trace) Log("draws do frame " + std::to_string(frame + 1) + ":");
        g_frame_all_draws.clear();
    }
    g_frame_draws = 0;
    auto it = g_targets.find(address);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    glViewport(0, 0, g_window_w, g_window_h);
    glDisable(GL_SCISSOR_TEST);
    glColorMaski(0, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    if (it == g_targets.end() || !it->second.texture) {
        g_stats.presents_missing++;
        return 0;
    }
    const Target& t = it->second;
    SetClipOrigin(UpperLeft);
    if (g_test_quad) {
        static GLuint prog = 0, fbo = 0;
        if (!prog) {
            std::string err;
            const GLuint v = Compile(GL_VERTEX_SHADER, "#version 430\nvoid main(){ vec2 p = vec2(float(gl_VertexID & 1), float(gl_VertexID >> 1)); gl_Position = vec4(p - 0.5, 0.0, 1.0); }\n", err);
            const GLuint f = Compile(GL_FRAGMENT_SHADER, "#version 430\nlayout(location = 0) out vec4 c;\nvoid main(){ c = vec4(1.0, 0.0, 0.0, 1.0); }\n", err);
            prog = glCreateProgram();
            glAttachShader(prog, v);
            glAttachShader(prog, f);
            glLinkProgram(prog);
            glGenFramebuffers(1, &fbo);
        }
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t.texture, 0);
        glViewport(0, 0, t.width, t.height);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_CULL_FACE);
        glDisablei(GL_BLEND, 0);
        glColorMaski(0, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glUseProgram(prog);
        glBindVertexArray(g_vao);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glViewport(0, 0, g_window_w, g_window_h);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0); /* the window again */
    }
    static GLuint read_fbo = 0;
    if (!read_fbo) glGenFramebuffers(1, &read_fbo);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, read_fbo);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t.texture, 0);
    /* the whole target: the size sceVideoOutRegisterBuffers gives is not read right yet (32x14) */
    (void)width;
    (void)height;
    const uint32_t w = t.width, h = t.height;
    /* targets are stored top row first (upper-left clip control): flip vertically */
    if (g_srgb_writes) glDisable(GL_FRAMEBUFFER_SRGB);
    glBlitFramebuffer(0, 0, w, h, 0, g_window_h, g_window_w, 0, GL_COLOR_BUFFER_BIT, GL_LINEAR);
    if (g_srgb_writes) glEnable(GL_FRAMEBUFFER_SRGB);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    g_stats.presents_found++;
    return 1;
}

extern "C" const char* gow3_render_stage(void) {
    return g_stage;
}

extern "C" void gow3_render_stats(Gow3RenderStats* out) {
    const Gow3::TextureStats t = Gow3::TextureGetStats();
    g_stats.tex_loaded = t.loaded;
    g_stats.tex_unsupported = t.unsupported + t.too_large;
    g_stats.tex_resident = t.textures;
    g_stats.tex_mb = uint32_t(t.bytes >> 20);
    g_stats.tex_last_unsupported = t.last_unsupported;
    *out = g_stats;
}
