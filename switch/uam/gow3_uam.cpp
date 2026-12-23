/* gow3_uam_compile: UAM's DekoCompiler (third_party/uam/source/compiler_iface.*) driven in memory.
 * DekoCompiler only writes DKSH modules to files and keeps its results private; the members are
 * reached through explicit template instantiations (which may name private members) and the
 * module is laid out exactly as DekoCompiler::OutputDksh does. */
#include "compiler_iface.h"
#include "uam_log.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include "gow3_uam.h"

namespace {

template <typename Tag, typename Tag::type Member>
struct Expose {
    friend typename Tag::type MemberOf(Tag) { return Member; }
};
#define GOW3_UAM_MEMBER(Name, Type, Field)                     \
    struct Name {                                             \
        typedef Type DekoCompiler::*type;                     \
        friend type MemberOf(Name);                           \
    };                                                        \
    template struct Expose<Name, &DekoCompiler::Field>;
GOW3_UAM_MEMBER(CodePtr, void*, m_code)
GOW3_UAM_MEMBER(CodeSize, uint32_t, m_codeSize)
GOW3_UAM_MEMBER(DataPtr, void*, m_data)
GOW3_UAM_MEMBER(DataSize, uint32_t, m_dataSize)
GOW3_UAM_MEMBER(ShaderHeader, NvShaderHeader, m_nvsh)
GOW3_UAM_MEMBER(ProgramHeader, DkshProgramHeader, m_dkph)

constexpr uint32_t Align256(uint32_t x) { return (x + 0xff) & ~0xffu; }
constexpr unsigned ShaderStartOffset = 0x80 - sizeof(NvShaderHeader);

void Put(std::vector<uint8_t>& out, const void* data, size_t size) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    out.insert(out.end(), p, p + size);
}

void Pad256(std::vector<uint8_t>& out) { out.resize(Align256(uint32_t(out.size())), 0); }

} // namespace

extern "C" void* gow3_uam_compile(int stage, const char* glsl, size_t* size, char* log, size_t log_size) {
    if (size) *size = 0;
    if (log && log_size) log[0] = 0;
    if (stage < Gow3UamVertex || stage > Gow3UamCompute || !glsl) return nullptr;
    /* the compiler's report: into `log` for the time of the call, on this thread only. UAM's own messages through
     * uam_set_log_file (A352: compiles on several threads at once); on the Switch also this thread's stderr (newlib keeps
     * stdout/stderr per thread, _REENT): Mesa writes some messages to stderr directly, and they must not reach the
     * screen's console from a worker thread (A352b: the [Y] crashed writing to the console, 2026-12-21) */
    FILE* mem = log && log_size > 1 ? fmemopen(log, log_size, "w") : nullptr;
    if (mem) uam_set_log_file(mem);
#ifdef __NEWLIB__
    FILE* old_err = stderr;
    if (mem) stderr = mem;
#endif
    std::vector<uint8_t> out;
    {
        DekoCompiler compiler{pipeline_stage(stage)};
        if (compiler.CompileGlsl(glsl)) {
            const bool compute = stage == Gow3UamCompute;
            DkshHeader hdr = {};
            hdr.magic = DKSH_MAGIC;
            hdr.header_sz = sizeof(DkshHeader);
            hdr.control_sz = Align256(sizeof(DkshHeader) + sizeof(DkshProgramHeader));
            const uint32_t code_size = compiler.*MemberOf(CodeSize{}), data_size = compiler.*MemberOf(DataSize{});
            hdr.code_sz = Align256((compute ? 0x00 : 0x80) + code_size) + Align256(data_size);
            hdr.programs_off = sizeof(DkshHeader);
            hdr.num_programs = 1;
            Put(out, &hdr, sizeof(hdr));
            Put(out, &(compiler.*MemberOf(ProgramHeader{})), sizeof(DkshProgramHeader));
            Pad256(out);
            if (!compute) {
                /* the filler OutputDksh writes there (byte-identical modules) */
                static const char padding[ShaderStartOffset] = "lol nvidia why did you make us waste space here";
                Put(out, padding, sizeof(padding));
                Put(out, &(compiler.*MemberOf(ShaderHeader{})), sizeof(NvShaderHeader));
            }
            Put(out, compiler.*MemberOf(CodePtr{}), code_size);
            Pad256(out);
            if (data_size) {
                Put(out, compiler.*MemberOf(DataPtr{}), data_size);
                Pad256(out);
            }
        }
    }
    if (mem) {
        uam_set_log_file(nullptr);
#ifdef __NEWLIB__
        stderr = old_err;
#endif
        fclose(mem);
    }
    if (out.empty()) return nullptr;
    void* module = std::malloc(out.size());
    if (!module) return nullptr;
    std::memcpy(module, out.data(), out.size());
    if (size) *size = out.size();
    return module;
}

extern "C" int gow3_uam_safe_sched;
extern "C" int gow3_uam_ldg;
extern "C" void gow3_uam_set_ldg(int enabled) {
    gow3_uam_ldg = enabled ? 1 : 0;
}

extern "C" void gow3_uam_set_safe_sched(int enabled) {
    gow3_uam_safe_sched = enabled; /* 0 off, 1 everything, 2 memory/texture, 3 interpolation */
}
