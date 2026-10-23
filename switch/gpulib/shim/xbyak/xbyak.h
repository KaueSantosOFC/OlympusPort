// gow3: stand-in for Xbyak on AArch64. shadPS4's SRT walker generator
// (flatten_extended_userdata_pass.cpp) emits x86-64 code with Xbyak; this header records the same
// calls as a small bytecode, which SrtWalkerRun (xbyak_interp.cpp) executes with x86 semantics.
// Only the subset that pass uses is provided.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <vector>
#include <cstring>
#include <type_traits>

namespace Xbyak {

enum RegId : uint8_t { RAX, RCX, RDX, RSP, RSI, RDI, R10, NUM_REGS };

struct Reg {
    RegId id;
    uint8_t bits;
    constexpr Reg cvt64() const { return Reg{id, 64}; }
    constexpr bool operator==(const Reg& o) const { return id == o.id && bits == o.bits; }
    constexpr bool operator!=(const Reg& o) const { return !(*this == o); }
};
using Reg64 = Reg;
using Reg32 = Reg;
using Reg8 = Reg;

/* [base + index + disp] */
struct Address {
    uint8_t base, index; /* NUM_REGS = none */
    int64_t disp;
    uint8_t bits;        /* 0: from the other operand */
};

struct RegExp {
    uint8_t base, index;
    int64_t disp;
};
inline RegExp operator+(const Reg& r, int64_t d) { return RegExp{r.id, NUM_REGS, d}; }
inline RegExp operator+(const Reg& r, unsigned d) { return RegExp{r.id, NUM_REGS, (int64_t)d}; }
inline RegExp operator+(const Reg& r, int d) { return RegExp{r.id, NUM_REGS, (int64_t)d}; }
inline RegExp operator+(const Reg& a, const Reg& b) { return RegExp{a.id, b.id, 0}; }

struct AddressFrame {
    uint8_t bits;
    Address operator[](const RegExp& e) const { return Address{e.base, e.index, e.disp, bits}; }
    Address operator[](const Reg& r) const { return Address{r.id, NUM_REGS, 0, bits}; }
};

/* One instruction: opcode, then destination and source operands */
enum OpCode : uint8_t {
    OP_RET, OP_MOV, OP_ADD, OP_SUB, OP_NEG, OP_IMUL, OP_SHL, OP_SHR, OP_AND, OP_OR, OP_XOR, OP_NOT,
    OP_CMP, OP_CMOVA, OP_CMOVB, OP_PUSH, OP_POP, OP_DEC,
};
enum OperandKind : uint8_t { K_NONE, K_REG, K_MEM, K_IMM };
struct Operand {
    uint8_t kind, reg, base, index, bits;
    int64_t value; /* immediate or displacement */
};
struct Insn {
    uint8_t op;
    Operand dst, src;
};

class CodeGenerator {
public:
    /* gow3: blocks of `size` bytes, a new one whenever a walker would not fit. A single fixed
     * buffer filled up in long sessions (the cache warm-up alone registers every cached walker):
     * walkers registered after that got an empty program (or one past the end of the buffer), so
     * their flattened user data stayed as the copy stored in the shader cache, with descriptors
     * of a previous session (logs 145-147: the arena and enemies without textures). Programs
     * never move, so the handles already given out stay valid. */
    explicit CodeGenerator(size_t size = 1u << 20) : block_(size / sizeof(Insn)) {
        newBlock(block_);
        gow3_instance = this;
    }
    /* A274c: the one generator (flatten_extended_userdata_pass.cpp's g_srt_codegen), for rewind() */
    static inline CodeGenerator* gow3_instance = nullptr;
    /* A274c, the pre-loading tool only (xbyak_interp.cpp gow3_walker_rewind): every walker forgotten, the memory of
     * all blocks but the first freed. The tool needs a program's walker only while it translates that program; a
     * whole game's walkers (~97k programs) took ~1.2 GB of the console's heap. Never while a handle is in use. */
    void rewind() {
        for (size_t i = 1; i < blocks_.size(); i++) std::free(blocks_[i]);
        blocks_.resize(1);
        buf_ = blocks_[0], capacity_ = block_, used_ = 0;
        std::memset(buf_, 0, capacity_ * sizeof(Insn));
    }
    ~CodeGenerator() {
        for (Insn* b : blocks_) std::free(b);
    }

    /* Room for n more instructions in the current block, so that a program starting at getCurr()
     * stays contiguous */
    void reserve(size_t n) {
        if (used_ + n + 1 > capacity_) newBlock(n + 1 > block_ ? n + 1 : block_);
    }
    template <typename T = const uint8_t*>
    T getCurr() const {
        const uint8_t* p = reinterpret_cast<const uint8_t*>(buf_ + used_);
        if constexpr (std::is_pointer_v<T>) return reinterpret_cast<T>(const_cast<uint8_t*>(p));
        else return T{p};
    }
    size_t getSize() const { return used_ * sizeof(Insn); }
    size_t blockCount() const { return blocks_.size(); }
    void ready() {}
    /* raw instructions (cached walkers): call reserve() before taking getCurr() */
    void db(const uint8_t* p, size_t size) {
        size_t n = size / sizeof(Insn);
        reserve(n);
        std::memcpy(buf_ + used_, p, n * sizeof(Insn));
        used_ += n;
    }

    void ret() { emit(OP_RET, none(), none()); }
    void mov(const Reg& d, const Reg& s) { emit(OP_MOV, reg(d), reg(s)); }
    void mov(const Reg& d, uint64_t imm) { emit(OP_MOV, reg(d), immediate(imm)); }
    void mov(const Reg& d, const Address& s) { emit(OP_MOV, reg(d), mem(s, d.bits)); }
    void mov(const Address& d, const Reg& s) { emit(OP_MOV, mem(d, s.bits), reg(s)); }
#define XBYAK_BINOP(name, OP)                                                                      \
    void name(const Reg& d, const Reg& s) { emit(OP, reg(d), reg(s)); }                           \
    void name(const Reg& d, uint64_t imm) { emit(OP, reg(d), immediate(imm)); }                   \
    void name(const Reg& d, const Address& s) { emit(OP, reg(d), mem(s, d.bits)); }               \
    void name(const Address& d, const Reg& s) { emit(OP, mem(d, s.bits), reg(s)); }
    XBYAK_BINOP(add, OP_ADD)
    XBYAK_BINOP(sub, OP_SUB)
    XBYAK_BINOP(and_, OP_AND)
    XBYAK_BINOP(or_, OP_OR)
    XBYAK_BINOP(xor_, OP_XOR)
    XBYAK_BINOP(cmp, OP_CMP)
    XBYAK_BINOP(cmova, OP_CMOVA)
    XBYAK_BINOP(cmovb, OP_CMOVB)
    XBYAK_BINOP(imul, OP_IMUL)
#undef XBYAK_BINOP
    /* imul r, r/m, imm */
    void imul(const Reg& d, const Reg& s, uint64_t imm) {
        if (!(d == s)) mov(d, s);
        emit(OP_IMUL, reg(d), immediate(imm));
    }
    void shl(const Reg& d, uint64_t imm) { emit(OP_SHL, reg(d), immediate(imm)); }
    void shl(const Reg& d, const Reg& count) { emit(OP_SHL, reg(d), reg(count)); }
    void shl(const Address& d, const Reg& count) { emit(OP_SHL, mem(d, 32), reg(count)); }
    void shr(const Reg& d, uint64_t imm) { emit(OP_SHR, reg(d), immediate(imm)); }
    void shr(const Reg& d, const Reg& count) { emit(OP_SHR, reg(d), reg(count)); }
    void shr(const Address& d, const Reg& count) { emit(OP_SHR, mem(d, d.bits ? d.bits : 32), reg(count)); }
    void neg(const Reg& d) { emit(OP_NEG, reg(d), none()); }
    void not_(const Reg& d) { emit(OP_NOT, reg(d), none()); }
    void dec(const Reg& d) { emit(OP_DEC, reg(d), none()); }
    void push(const Reg& r) { emit(OP_PUSH, reg(r), none()); }
    void pop(const Reg& r) { emit(OP_POP, reg(r), none()); }

private:
    static Operand none() { return Operand{K_NONE, 0, 0, 0, 0, 0}; }
    static Operand reg(const Reg& r) { return Operand{K_REG, r.id, 0, 0, r.bits, 0}; }
    static Operand immediate(uint64_t v) { return Operand{K_IMM, 0, 0, 0, 64, (int64_t)v}; }
    static Operand mem(const Address& a, uint8_t bits) {
        return Operand{K_MEM, 0, a.base, a.index, a.bits ? a.bits : bits, a.disp};
    }
    /* the last slot of each block stays OP_RET (zero), ending a program that overflows it */
    void emit(uint8_t op, const Operand& d, const Operand& s) {
        if (used_ + 1 < capacity_) buf_[used_++] = Insn{op, d, s};
    }
    void newBlock(size_t insns) {
        buf_ = static_cast<Insn*>(std::calloc(insns, sizeof(Insn)));
        blocks_.push_back(buf_);
        capacity_ = insns, used_ = 0;
    }

    size_t block_;
    std::vector<Insn*> blocks_;
    Insn* buf_ = nullptr;
    size_t capacity_ = 0, used_ = 0;
};

namespace util {
inline constexpr Reg rax{RAX, 64}, rcx{RCX, 64}, rdx{RDX, 64}, rsp{RSP, 64}, rsi{RSI, 64},
    rdi{RDI, 64}, r10{R10, 64};
inline constexpr Reg eax{RAX, 32}, ecx{RCX, 32}, edx{RDX, 32}, r10d{R10, 32};
inline constexpr Reg cl{RCX, 8};
inline constexpr AddressFrame ptr{0}, dword{32}, qword{64};
} // namespace util

} // namespace Xbyak
