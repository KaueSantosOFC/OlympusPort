// gow3: runs SRT walker programs recorded by the AArch64 stand-in for Xbyak (xbyak/xbyak.h) with
// the x86-64 semantics the generator assumes: System V arguments (rdi = user data, rsi =
// flattened buffer), 32-bit writes zero the upper half, CF/ZF from cmp for cmova/cmovb.
// Loads from unmapped low addresses read 0, as the x86 walker's fault handler patches them.
#include <cstdint>
#include <algorithm>
#include <climits>
#include <cstring>
#include <atomic>
#include <mutex>
#include <unordered_map>
#include <vector>
#include "xbyak/xbyak.h"

extern "C" int gow3_guest_readable(uint64_t address, uint64_t size); /* lazy_mem.c */

namespace Shader {

using namespace Xbyak;

static uint64_t mask(uint8_t bits) { return bits >= 64 ? ~0ull : ((1ull << bits) - 1); }

/* Captured frames: the guest address each flattened dword was copied from (0: not from memory) */
void SrtWalkerRun(const uint8_t* code, const uint32_t* user_data, uint32_t* flat_dst);
/* not thread_local (it did not reach the interpreter on the console, log 149): the run being
 * traced is the one writing into t_trace_flat, other threads' walkers write elsewhere */
static uint64_t* volatile t_trace;
static uint32_t* volatile t_trace_flat;
static volatile size_t t_trace_n;

void SrtWalkerTrace(const uint8_t* code, const uint32_t* user_data, uint32_t* flat_dst, uint64_t* src, size_t n) {
    for (size_t i = 0; i < n; i++) src[i] = 0;
    t_trace_n = n, t_trace_flat = flat_dst, t_trace = src;
    SrtWalkerRun(code, user_data, flat_dst);
    t_trace = nullptr, t_trace_flat = nullptr, t_trace_n = 0;
}

/* The walker programs as plans (log 201: the interpreter took ~9 ms a frame in Hades, two runs a
 * draw). shadPS4's generator (flatten_extended_userdata_pass.cpp) emits, for constant offsets,
 * only: push rdi; mov rdi,[rdi+K]; mov r10,0xffffffffffff; and rdi,r10 (a pointer read at K of
 * the current level, the user data first), mov r10d,[rdi+K]; mov [rsi+D],r10d (a dword of the
 * current level to the flat buffer), pop rdi, ret. A program of only those becomes a list of
 * pointers (parent, offset) and of copies (pointer, source, destination), run straight: one
 * readability check per pointer and level span instead of one per dword, no decoding. Programs
 * with computed offsets keep the interpreter. A plan's first runs are checked against the
 * interpreter; a difference sends that program back to it for good. */
struct WalkerPlan {
    bool ok = false;
    struct Node {
        int32_t parent; /* -1: the user data */
        int32_t off;    /* bytes */
        int32_t lo = INT32_MAX, hi = INT32_MIN; /* bytes its copies read */
    };
    std::vector<Node> nodes;
    struct Copy {
        int32_t node, src, dst; /* source bytes in the node, destination dword */
    };
    std::vector<Copy> copies;
    uint32_t checks = 0; /* runs checked against the interpreter */
    uint32_t passed = 0; /* (A285) checks finished and agreeing */
    /* A285: its walker, and set (once) when its checks are over with the plan kept: from then on it is read
     * through g_plan_front without the lock (it never changes again) */
    const uint8_t* code = nullptr;
    std::atomic<bool> settled{false};
    WalkerPlan() = default;
    WalkerPlan& operator=(WalkerPlan&& o) noexcept {
        ok = o.ok, nodes = std::move(o.nodes), copies = std::move(o.copies), checks = o.checks, passed = o.passed, code = o.code;
        settled.store(o.settled.load());
        return *this;
    }
};

static bool BuildPlan(const uint8_t* code, WalkerPlan& plan) {
    enum { R10_NONE, R10_MASK, R10_DWORD } r10 = R10_NONE;
    int32_t r10_node = 0, r10_off = 0;
    int32_t cur = -1;
    std::vector<int32_t> stack;
    const Insn* in = reinterpret_cast<const Insn*>(code);
    for (int n = 0; n < 1 << 16; n++, in++) {
        const Operand &d = in->dst, &s = in->src;
        const bool mem_ok = s.kind == K_MEM ? s.index == NUM_REGS : true;
        switch (in->op) {
        case OP_RET:
            plan.ok = stack.empty();
            return plan.ok;
        case OP_PUSH:
            if (d.kind != K_REG || d.reg != RDI) return false;
            stack.push_back(cur);
            break;
        case OP_POP:
            if (d.kind != K_REG || d.reg != RDI || stack.empty()) return false;
            cur = stack.back();
            stack.pop_back();
            break;
        case OP_AND:
            if (d.kind != K_REG || d.reg != RDI || d.bits != 64 || s.kind != K_REG || s.reg != R10 || r10 != R10_MASK || cur < 0) return false;
            break;
        case OP_MOV:
            if (d.kind == K_REG && d.reg == RDI && d.bits == 64 && s.kind == K_MEM && mem_ok && s.base == RDI && s.bits == 64) {
                if (s.value < 0 || s.value > INT32_MAX) return false;
                plan.nodes.push_back({cur, int32_t(s.value)});
                cur = int32_t(plan.nodes.size()) - 1;
            } else if (d.kind == K_REG && d.reg == R10 && d.bits == 64 && s.kind == K_IMM && uint64_t(s.value) == 0xFFFFFFFFFFFFull) {
                r10 = R10_MASK;
            } else if (d.kind == K_REG && d.reg == R10 && d.bits == 32 && s.kind == K_MEM && mem_ok && s.base == RDI && s.bits == 32) {
                if (cur < 0 || s.value < 0 || s.value > INT32_MAX - 4) return false;
                r10 = R10_DWORD, r10_node = cur, r10_off = int32_t(s.value);
            } else if (d.kind == K_MEM && d.base == RSI && d.index == NUM_REGS && d.bits == 32 && s.kind == K_REG && s.reg == R10 && s.bits == 32) {
                if (r10 != R10_DWORD || d.value < 0 || (d.value & 3)) return false;
                plan.copies.push_back({r10_node, r10_off, int32_t(d.value >> 2)});
                WalkerPlan::Node& node = plan.nodes[size_t(r10_node)];
                node.lo = std::min(node.lo, r10_off), node.hi = std::max(node.hi, r10_off + 4);
            } else {
                return false;
            }
            break;
        default:
            return false;
        }
    }
    return false;
}

static inline bool GuestAddr(uint64_t a) { return a >= 0x10000 && a < (1ull << 40); }
/* A274: the pre-loading tool lays its descriptors out in its own memory (tools/aot LayOut: the host heap, above 2^40 on
 * the PC, outside the guest's mappings on the console) and reads the flattened words back for their slot marks; set
 * by the tool alone (the PC, and the console's [Y] before the game runs) */
bool gow3_walker_tool_memory = false;
static inline bool Readable(uint64_t a, uint64_t n) {
    if (gow3_walker_tool_memory) return a >= 0x10000;
    return GuestAddr(a) && gow3_guest_readable(a, n);
}

static void RunPlan(const WalkerPlan& plan, const uint32_t* user_data, uint32_t* flat_dst) {
    uint64_t stack_ptrs[64];
    bool stack_span[64];
    std::vector<uint64_t> heap_ptrs;
    std::vector<uint8_t> heap_span;
    uint64_t* ptrs = stack_ptrs;
    bool* span = stack_span;
    if (plan.nodes.size() > 64) {
        heap_ptrs.resize(plan.nodes.size());
        heap_span.resize(plan.nodes.size());
        ptrs = heap_ptrs.data();
        span = reinterpret_cast<bool*>(heap_span.data());
    }
    for (size_t i = 0; i < plan.nodes.size(); i++) {
        const WalkerPlan::Node& n = plan.nodes[i];
        uint64_t v = 0;
        /* the interpreter's rules: an address outside the guest range or unreadable reads 0 */
        const uint64_t a = (n.parent < 0 ? (uint64_t)(uintptr_t)user_data : ptrs[n.parent]) + uint64_t(n.off);
        if (Readable(a, 8)) std::memcpy(&v, (const void*)(uintptr_t)a, 8);
        ptrs[i] = v & 0xFFFFFFFFFFFFull;
        /* every dword the program copies from this level readable at once */
        span[i] = n.lo < n.hi && (gow3_walker_tool_memory || GuestAddr(ptrs[i] + uint64_t(n.hi) - 1)) &&
                  Readable(ptrs[i] + uint64_t(n.lo), uint64_t(n.hi - n.lo));
    }
    for (const WalkerPlan::Copy& c : plan.copies) {
        const uint64_t a = ptrs[c.node] + uint64_t(c.src);
        uint32_t v = 0;
        if (span[c.node] || Readable(a, 4)) std::memcpy(&v, (const void*)(uintptr_t)a, 4);
        flat_dst[c.dst] = v;
    }
}

void SrtWalkerInterpret(const uint8_t* code, const uint32_t* user_data, uint32_t* flat_dst);

/* shared by the GPU thread and the compile threads (thread_local storage is not to be trusted
 * here: log 149); plans never move once made (unordered_map keeps its elements in place) */
static std::mutex g_plans_lock;
static std::unordered_map<const uint8_t*, WalkerPlan> g_plans;
uint64_t g_walker_plan_runs = 0, g_walker_interp_runs = 0, g_walker_plan_rejects = 0;
/* A285: settled plans by walker, direct mapped, read without the lock. 2026-12-07 (Bas510): ~3800 runs a frame on the
 * GPU thread, each one the lock and a hash lookup (SrtWalkerRun ~3.5% of its samples, its mutex ~0.5%) */
constexpr unsigned PlanFrontBits = 14;
static std::atomic<WalkerPlan*> g_plan_front[1u << PlanFrontBits];
static inline std::atomic<WalkerPlan*>& PlanFront(const uint8_t* code) {
    return g_plan_front[size_t((uint64_t(uintptr_t(code)) * 0x9E3779B97F4A7C15ull) >> (64 - PlanFrontBits))];
}

/* A274c, the pre-loading tool: blocks the walker generator holds, and every walker and plan forgotten (plans are kept
 * by the walker's address: after the rewind the same addresses hold other walkers). Only while no thread translates or
 * runs a walker (tools/aot WalkerHold). */
size_t gow3_walker_code_blocks() {
    const auto* c = CodeGenerator::gow3_instance;
    return c ? c->blockCount() : 0;
}
void gow3_walker_rewind() {
    std::lock_guard<std::mutex> lock(g_plans_lock);
    for (auto& f : g_plan_front) f.store(nullptr, std::memory_order_relaxed); /* A285 */
    g_plans.clear();
    g_plans.rehash(0);
    if (auto* c = CodeGenerator::gow3_instance) c->rewind();
}
volatile bool g_walker_plans = true; /* live_cmd.txt "walker 0|1" */

void SrtWalkerRun(const uint8_t* code, const uint32_t* user_data, uint32_t* flat_dst) {
    if (!t_trace && g_walker_plans) {
        /* A285: a settled plan, no lock */
        if (WalkerPlan* front = PlanFront(code).load(std::memory_order_acquire); front && front->code == code) {
            RunPlan(*front, user_data, flat_dst);
            g_walker_plan_runs++;
            return;
        }
        WalkerPlan* plan = nullptr;
        bool check = false;
        {
            std::lock_guard<std::mutex> lock(g_plans_lock);
            auto [it, fresh] = g_plans.try_emplace(code);
            if (fresh && !BuildPlan(code, it->second)) it->second = WalkerPlan{};
            it->second.code = code;
            if (it->second.ok) {
                plan = &it->second;
                check = plan->checks < 4;
                if (check) {
                    plan->checks++;
                } else if (plan->passed >= 4) {
                    /* every check over and agreeing: the plan never changes again (again after a collision took the slot) */
                    plan->settled.store(true, std::memory_order_relaxed);
                    PlanFront(code).store(plan, std::memory_order_release);
                }
            }
        }
        if (plan) {
            RunPlan(*plan, user_data, flat_dst);
            if (check) {
                /* the interpreter's result for the same input must agree word for word (it may
                 * differ when the game rewrites the descriptors in between: then the program just
                 * keeps the interpreter) */
                uint32_t max_dst = 0;
                for (const auto& c : plan->copies) max_dst = std::max<uint32_t>(max_dst, uint32_t(c.dst) + 1);
                std::vector<uint32_t> again(flat_dst, flat_dst + max_dst);
                SrtWalkerInterpret(code, user_data, again.data());
                if (std::memcmp(again.data(), flat_dst, max_dst * 4)) {
                    std::memcpy(flat_dst, again.data(), max_dst * 4);
                    std::lock_guard<std::mutex> lock(g_plans_lock);
                    plan->ok = false;
                    g_walker_plan_rejects++;
                } else {
                    std::lock_guard<std::mutex> lock(g_plans_lock);
                    plan->passed++;
                }
            }
            g_walker_plan_runs++;
            return;
        }
    }
    g_walker_interp_runs++;
    SrtWalkerInterpret(code, user_data, flat_dst);
}

void SrtWalkerInterpret(const uint8_t* code, const uint32_t* user_data, uint32_t* flat_dst) {
    uint64_t stack[256];
    uint64_t from[NUM_REGS] = {}; /* tracing: where each register was last loaded from */
    uint64_t* const trace = t_trace_flat == flat_dst ? t_trace : nullptr;
    const size_t trace_n = trace ? t_trace_n : 0;
    uint64_t r[NUM_REGS] = {};
    r[RDI] = (uint64_t)(uintptr_t)user_data;
    r[RSI] = (uint64_t)(uintptr_t)flat_dst;
    r[RSP] = (uint64_t)(uintptr_t)(stack + 256);
    bool cf = false, zf = false;

    auto addr_of = [&](const Operand& o) {
        uint64_t a = (o.base < NUM_REGS ? r[o.base] : 0) + (uint64_t)o.value;
        if (o.index < NUM_REGS) a += r[o.index];
        return a;
    };
    auto read = [&](const Operand& o) -> uint64_t {
        switch (o.kind) {
        case K_REG: return r[o.reg] & mask(o.bits);
        case K_IMM: return (uint64_t)o.value;
        case K_MEM: {
            uint64_t a = addr_of(o);
            /* user data pointing at memory the game already freed or reused (log 153: a load
             * from 0xfac01ffc7ff while POS300 was loading took the process down): read as 0 */
            if (!Readable(a, o.bits == 64 ? 8 : 4)) return 0;
            if (o.bits == 64) { uint64_t v; std::memcpy(&v, (const void*)(uintptr_t)a, 8); return v; }
            uint32_t v; std::memcpy(&v, (const void*)(uintptr_t)a, 4); return v;
        }
        default: return 0;
        }
    };
    auto write = [&](const Operand& o, uint64_t v) {
        if (o.kind == K_REG) {
            r[o.reg] = v & mask(o.bits); /* 32-bit writes clear the upper half */
        } else if (o.kind == K_MEM) {
            uint64_t a = addr_of(o);
            if (!Readable(a, o.bits == 64 ? 8 : 4)) return;
            if (o.bits == 64) std::memcpy((void*)(uintptr_t)a, &v, 8);
            else { uint32_t w = (uint32_t)v; std::memcpy((void*)(uintptr_t)a, &w, 4); }
        }
    };

    for (const Insn* in = reinterpret_cast<const Insn*>(code);; ++in) {
        const uint8_t bits = in->dst.bits ? in->dst.bits : 64;
        const uint64_t m = mask(bits);
        switch (in->op) {
        case OP_RET: return;
        case OP_MOV:
            if (trace) {
                if (in->dst.kind == K_REG) from[in->dst.reg] = in->src.kind == K_MEM ? addr_of(in->src) : in->src.kind == K_REG ? from[in->src.reg] : 0;
                else if (in->dst.kind == K_MEM && in->src.kind == K_REG) {
                    const uint64_t a = addr_of(in->dst), base = (uint64_t)(uintptr_t)flat_dst;
                    if (a >= base && (a - base) / 4 < trace_n) trace[(a - base) / 4] = from[in->src.reg];
                }
            }
            write(in->dst, read(in->src));
            break;
        case OP_ADD: write(in->dst, (read(in->dst) + read(in->src)) & m); break;
        case OP_SUB: write(in->dst, (read(in->dst) - read(in->src)) & m); break;
        case OP_IMUL: write(in->dst, (read(in->dst) * read(in->src)) & m); break;
        case OP_AND: write(in->dst, read(in->dst) & read(in->src)); break;
        case OP_OR: write(in->dst, read(in->dst) | read(in->src)); break;
        case OP_XOR: write(in->dst, read(in->dst) ^ read(in->src)); break;
        case OP_NEG: write(in->dst, (0 - read(in->dst)) & m); break;
        case OP_NOT: write(in->dst, ~read(in->dst) & m); break;
        case OP_DEC: write(in->dst, (read(in->dst) - 1) & m); break;
        case OP_SHL: write(in->dst, (read(in->dst) << (read(in->src) & (bits == 64 ? 63 : 31))) & m); break;
        case OP_SHR: write(in->dst, (read(in->dst) & m) >> (read(in->src) & (bits == 64 ? 63 : 31))); break;
        case OP_CMP: {
            uint64_t a = read(in->dst) & m, b = read(in->src) & m;
            cf = a < b;
            zf = a == b;
            break;
        }
        case OP_CMOVA: write(in->dst, (!cf && !zf) ? read(in->src) : read(in->dst)); break;
        case OP_CMOVB: write(in->dst, cf ? read(in->src) : read(in->dst)); break;
        case OP_PUSH:
            r[RSP] -= 8;
            std::memcpy((void*)(uintptr_t)r[RSP], &r[in->dst.reg], 8);
            break;
        case OP_POP:
            std::memcpy(&r[in->dst.reg], (const void*)(uintptr_t)r[RSP], 8);
            r[RSP] += 8;
            break;
        default: return;
        }
    }
}

} // namespace Shader

extern "C" void gow3_dk_set_walker_plans(int on) {
    Shader::g_walker_plans = on != 0;
}
