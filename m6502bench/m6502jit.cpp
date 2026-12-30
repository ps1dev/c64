/*

MIT License

Copyright (c) 2026 PCSX-Redux authors

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.

*/

#include "m6502bench/m6502jit.hh"

#include "common/util/encoder.hh"

#include <stddef.h>
#include <stdint.h>

#include "common/syscalls/syscalls.h"
#include <new>

// The bus is picked at build time: a machine that wraps this file defines
// M6502JIT_BUS_HEADER and M6502JIT_BUS before including it.
#ifdef M6502JIT_BUS_HEADER
#include M6502JIT_BUS_HEADER
typedef M6502JIT_BUS JBus;
#else
typedef m6502::FlatBus JBus;
#endif

#ifndef M6502JIT_ARENA_WORDS
#define M6502JIT_ARENA_WORDS (224 * 1024)
#endif

// The nugget i-cache flush (common/hardware/flushcache.s). It masks interrupts
// around the cache isolation; the BIOS FlushCache is called with them live.
extern "C" void flushCache();

using namespace m6502;

namespace {

// The interpreter runs through this so the dispatcher learns when an I/O write
// or a pending interrupt asked the caller to look at its events again.
bool s_stopReq;
struct SBus {
    static inline uint32_t read(const uint8_t* mem, uint32_t a, uint32_t cyc) { return JBus::read(mem, a, cyc); }
    static inline bool write(uint8_t* mem, uint32_t a, uint8_t v, uint32_t cyc) {
        if (!JBus::write(mem, a, v, cyc)) return false;
        s_stopReq = true;
        return true;
    }
    static inline bool writeRmw(uint8_t* mem, uint32_t a, uint32_t old, uint8_t v, uint32_t cyc) {
        if (!JBus::writeRmw(mem, a, old, v, cyc)) return false;
        s_stopReq = true;
        return true;
    }
    static inline bool irqPending() {
        if (!JBus::irqPending()) return false;
        s_stopReq = true;
        return true;
    }
    static inline bool smcVisible(uint32_t a) { return JBus::smcVisible(a); }
};
constexpr bool c_hasIo = JBus::hasIo;
constexpr bool c_hasColor = JBus::hasColor;

// Pinned guest state while translated code runs. Everything in caller-saved
// registers is safe because translated code only calls out through the two
// thunks below, which keep it.
enum Reg {
    ZERO = 0,
    AT = 1,
    V0 = 2,
    V1 = 3,
    A0 = 4,
    A1 = 5,
    A2 = 6,
    A3 = 7,
    T0 = 8,
    T1 = 9,
    T2 = 10,
    T3 = 11,
    T4 = 12,
    T5 = 13,
    T6 = 14,
    T7 = 15,
    S0 = 16,
    S1 = 17,
    S2 = 18,
    S3 = 19,
    S4 = 20,
    S5 = 21,
    S6 = 22,
    S7 = 23,
    T8 = 24,
    T9 = 25,
    SP = 29,
    FP = 30,
    RA = 31,
};
constexpr int rA = S0, rX = S1, rY = S2, rS = S3;
constexpr int rZ = S4;    // Z is set iff rZ == 0
constexpr int rN = S5;    // N is bit 7 of rN
constexpr int rC = S6;    // 0 or 1
constexpr int rMEM = S7;  // guest RAM base + 0x8000, so every absolute address is a 16-bit offset
constexpr int rCYC = FP;  // remaining cycle budget, counts down
constexpr int rV = V1;    // 0 or 1
constexpr int rST = A2;   // State*
constexpr int rP = A0;    // 0x30 | D << 3 | I << 2: the P bits that are neither lazy nor pinned elsewhere
constexpr int rBITS = T8; // code bitmap; byte 8192 is "any code in page 1"
constexpr int rTAB = T9;  // block table
constexpr int rIDX = A3;  // rMEM plus rX or rY, within a block
constexpr int rCOL = A1;  // the high half of the colour RAM's address plus rX or rY, within a block

// EXIT_SLOW leaves before an instruction the translation cannot do (a
// read-modify-write on I/O, a bank change) so the interpreter runs just that
// one. EXIT_IRQ leaves after something that cleared I, for the caller to check
// its line. EXIT_WRITE leaves after a write through the bus that asked to end
// the run or hit translated code.
enum ExitReason : uint32_t {
    EXIT_CHAIN = 0,
    EXIT_BUDGET = 1,
    EXIT_DECIMAL = 2,
    EXIT_SMC = 3,
    EXIT_TRAP = 4,
    EXIT_SLOW = 5,
    EXIT_IRQ = 6,
    EXIT_WRITE = 7,
};

constexpr uint32_t c_threshold = 2;
constexpr int c_maxInsns = 40;
constexpr uint32_t c_arenaWords = M6502JIT_ARENA_WORDS;
constexpr uint32_t c_maxBlocks = 3072;

uint32_t s_arena[c_arenaWords] __attribute__((aligned(16)));
uint32_t s_arenaBase;  // first word after the trampolines
uint32_t s_arenaUsed;
uint32_t s_clearTo;  // no translation between s_arenaUsed and here
void* s_table[65536];
// Blocks translated for D = 1, in units of four words from the start of the
// arena. A D = 0 block containing ADC/SBC redirects here on entry when D is set.
uint16_t s_tableD[65536];
uint8_t s_hotD[1024];  // by the low bits, for the few programs that use decimal mode
// Where each instruction starts in a checked translation, in units of
// c_checkedUnit words from the start of the arena. A checked translation tests
// the budget before every instruction instead of once for the block, so it can
// be entered at any of them and stops exactly on time. It covers the end of a
// run, where a whole block no longer fits, and picks up again in the middle of
// one.
uint16_t s_checked[65536];
constexpr uint32_t c_checkedUnit = (c_arenaWords + 65534) / 65535;
uint8_t s_codeBits[8192 + 4];
// Visits before translation. c_noTranslate marks an entry point whose first
// instruction always needs the interpreter; it is single-stepped instead.
uint8_t s_hot[65536];
constexpr uint8_t c_noTranslate = 0xff;
bool s_failSlow;
// Bytes that have ever been written while covered by translated code. An
// immediate or an absolute address made of them is read from memory each time,
// and they no longer count as covered. Blocks stop at any other use of them.
uint8_t s_smcHist[8192];

// Pages that have ever held translated code, and pages that translated code
// stores to without looking whether there is any. The second kind is only made
// of pages that are not of the first, and when code turns up on one of them, the
// blocks that store there go.
uint32_t s_codePages[8], s_openPages[8];
bool testPages(const uint32_t* set, uint32_t lo, uint32_t hi) {
    for (uint32_t p = lo >> 8; p <= hi >> 8; p++) {
        if ((set[(p & 255) >> 5] >> (p & 31)) & 1) return true;
    }
    return false;
}
void addPages(uint32_t* set, uint32_t lo, uint32_t hi) {
    for (uint32_t p = lo >> 8; p <= hi >> 8; p++) set[(p & 255) >> 5] |= 1u << (p & 31);
}

bool smcTouched(uint32_t pc, uint32_t len) {
    for (uint32_t a = pc; a < pc + len; a++) {
        if ((s_smcHist[(a & 0xffff) >> 3] >> (a & 7)) & 1) return true;
    }
    return false;
}

struct Block {
    uint32_t start, end;  // [start, end) guest bytes covered
    bool dec, checked;
    uint16_t openLo, openHi;  // the pages it stores to without looking, or some around them; none when lo > hi
    uint16_t at;              // where in the arena, in units of 4 words
};
Block s_blocks[c_maxBlocks];
uint32_t s_firstBlock, s_numBlocks;  // oldest first

typedef void (*EnterFn)(void* code, State* st);
EnterFn s_enter;
uint32_t* s_exitCommon;
uint32_t* s_readThunk;
uint32_t* s_writeThunk;

// The bus, called from translated code. left is what remains of the budget
// after the instruction.
uint32_t s_limit;  // the cycle count at which the budget runs out
State* s_state;
uint32_t busRead(uint32_t a, uint32_t left) { return JBus::read(s_state->mem, a, s_limit - left); }
uint32_t busWrite(uint32_t a, uint32_t left, uint32_t v) {
    State& st = *s_state;
    uint32_t stop = SBus::write(st.mem, a, v, s_limit - left);
    if (JBus::smcVisible(a) && ((st.codeBits[a >> 3] >> (a & 7)) & 1)) {
        st.dirty = a + 1;
        stop = 1;
    }
    return stop;
}

m6502jit::Stats s_stats;

// Opcode classification.
enum Kind : uint8_t {
    K_ILL = 0,
    K_LDA, K_LDX, K_LDY, K_STA, K_STX, K_STY,
    K_AND, K_ORA, K_EOR, K_ADC, K_SBC, K_CMP, K_CPX, K_CPY, K_BIT,
    K_INC, K_DEC, K_ASL, K_LSR, K_ROL, K_ROR,
    K_IMPL,
};
enum Mode : uint8_t { M_IMP, M_ACC, M_IMM, M_ZP, M_ZPX, M_ZPY, M_ABS, M_ABSX, M_ABSY, M_INDX, M_INDY, M_IND, M_REL };

uint8_t s_kind[256];
uint8_t s_mode[256];
uint8_t s_len[256];

struct OpDef {
    uint8_t op, kind, mode;
};
// clang-format off
const OpDef c_ops[] = {
    {0xa9,K_LDA,M_IMM},{0xa5,K_LDA,M_ZP},{0xb5,K_LDA,M_ZPX},{0xad,K_LDA,M_ABS},{0xbd,K_LDA,M_ABSX},{0xb9,K_LDA,M_ABSY},{0xa1,K_LDA,M_INDX},{0xb1,K_LDA,M_INDY},
    {0xa2,K_LDX,M_IMM},{0xa6,K_LDX,M_ZP},{0xb6,K_LDX,M_ZPY},{0xae,K_LDX,M_ABS},{0xbe,K_LDX,M_ABSY},
    {0xa0,K_LDY,M_IMM},{0xa4,K_LDY,M_ZP},{0xb4,K_LDY,M_ZPX},{0xac,K_LDY,M_ABS},{0xbc,K_LDY,M_ABSX},
    {0x85,K_STA,M_ZP},{0x95,K_STA,M_ZPX},{0x8d,K_STA,M_ABS},{0x9d,K_STA,M_ABSX},{0x99,K_STA,M_ABSY},{0x81,K_STA,M_INDX},{0x91,K_STA,M_INDY},
    {0x86,K_STX,M_ZP},{0x96,K_STX,M_ZPY},{0x8e,K_STX,M_ABS},
    {0x84,K_STY,M_ZP},{0x94,K_STY,M_ZPX},{0x8c,K_STY,M_ABS},
    {0x29,K_AND,M_IMM},{0x25,K_AND,M_ZP},{0x35,K_AND,M_ZPX},{0x2d,K_AND,M_ABS},{0x3d,K_AND,M_ABSX},{0x39,K_AND,M_ABSY},{0x21,K_AND,M_INDX},{0x31,K_AND,M_INDY},
    {0x09,K_ORA,M_IMM},{0x05,K_ORA,M_ZP},{0x15,K_ORA,M_ZPX},{0x0d,K_ORA,M_ABS},{0x1d,K_ORA,M_ABSX},{0x19,K_ORA,M_ABSY},{0x01,K_ORA,M_INDX},{0x11,K_ORA,M_INDY},
    {0x49,K_EOR,M_IMM},{0x45,K_EOR,M_ZP},{0x55,K_EOR,M_ZPX},{0x4d,K_EOR,M_ABS},{0x5d,K_EOR,M_ABSX},{0x59,K_EOR,M_ABSY},{0x41,K_EOR,M_INDX},{0x51,K_EOR,M_INDY},
    {0x69,K_ADC,M_IMM},{0x65,K_ADC,M_ZP},{0x75,K_ADC,M_ZPX},{0x6d,K_ADC,M_ABS},{0x7d,K_ADC,M_ABSX},{0x79,K_ADC,M_ABSY},{0x61,K_ADC,M_INDX},{0x71,K_ADC,M_INDY},
    {0xe9,K_SBC,M_IMM},{0xe5,K_SBC,M_ZP},{0xf5,K_SBC,M_ZPX},{0xed,K_SBC,M_ABS},{0xfd,K_SBC,M_ABSX},{0xf9,K_SBC,M_ABSY},{0xe1,K_SBC,M_INDX},{0xf1,K_SBC,M_INDY},
    {0xc9,K_CMP,M_IMM},{0xc5,K_CMP,M_ZP},{0xd5,K_CMP,M_ZPX},{0xcd,K_CMP,M_ABS},{0xdd,K_CMP,M_ABSX},{0xd9,K_CMP,M_ABSY},{0xc1,K_CMP,M_INDX},{0xd1,K_CMP,M_INDY},
    {0xe0,K_CPX,M_IMM},{0xe4,K_CPX,M_ZP},{0xec,K_CPX,M_ABS},
    {0xc0,K_CPY,M_IMM},{0xc4,K_CPY,M_ZP},{0xcc,K_CPY,M_ABS},
    {0x24,K_BIT,M_ZP},{0x2c,K_BIT,M_ABS},
    {0xe6,K_INC,M_ZP},{0xf6,K_INC,M_ZPX},{0xee,K_INC,M_ABS},{0xfe,K_INC,M_ABSX},
    {0xc6,K_DEC,M_ZP},{0xd6,K_DEC,M_ZPX},{0xce,K_DEC,M_ABS},{0xde,K_DEC,M_ABSX},
    {0x0a,K_ASL,M_ACC},{0x06,K_ASL,M_ZP},{0x16,K_ASL,M_ZPX},{0x0e,K_ASL,M_ABS},{0x1e,K_ASL,M_ABSX},
    {0x4a,K_LSR,M_ACC},{0x46,K_LSR,M_ZP},{0x56,K_LSR,M_ZPX},{0x4e,K_LSR,M_ABS},{0x5e,K_LSR,M_ABSX},
    {0x2a,K_ROL,M_ACC},{0x26,K_ROL,M_ZP},{0x36,K_ROL,M_ZPX},{0x2e,K_ROL,M_ABS},{0x3e,K_ROL,M_ABSX},
    {0x6a,K_ROR,M_ACC},{0x66,K_ROR,M_ZP},{0x76,K_ROR,M_ZPX},{0x6e,K_ROR,M_ABS},{0x7e,K_ROR,M_ABSX},
    {0xaa,K_IMPL,M_IMP},{0xa8,K_IMPL,M_IMP},{0x8a,K_IMPL,M_IMP},{0x98,K_IMPL,M_IMP},{0xba,K_IMPL,M_IMP},{0x9a,K_IMPL,M_IMP},
    {0x48,K_IMPL,M_IMP},{0x68,K_IMPL,M_IMP},{0x08,K_IMPL,M_IMP},{0x28,K_IMPL,M_IMP},
    {0xe8,K_IMPL,M_IMP},{0xca,K_IMPL,M_IMP},{0xc8,K_IMPL,M_IMP},{0x88,K_IMPL,M_IMP},
    {0x4c,K_IMPL,M_ABS},{0x6c,K_IMPL,M_IND},{0x20,K_IMPL,M_ABS},{0x60,K_IMPL,M_IMP},{0x00,K_IMPL,M_IMP},{0x40,K_IMPL,M_IMP},
    {0x10,K_IMPL,M_REL},{0x30,K_IMPL,M_REL},{0x50,K_IMPL,M_REL},{0x70,K_IMPL,M_REL},
    {0x90,K_IMPL,M_REL},{0xb0,K_IMPL,M_REL},{0xd0,K_IMPL,M_REL},{0xf0,K_IMPL,M_REL},
    {0x18,K_IMPL,M_IMP},{0x38,K_IMPL,M_IMP},{0x58,K_IMPL,M_IMP},{0x78,K_IMPL,M_IMP},
    {0xb8,K_IMPL,M_IMP},{0xd8,K_IMPL,M_IMP},{0xf8,K_IMPL,M_IMP},{0xea,K_IMPL,M_IMP},
};
// clang-format on

uint8_t modeLen(uint8_t m) {
    switch (m) {
        case M_IMP:
        case M_ACC:
            return 1;
        case M_ABS:
        case M_ABSX:
        case M_ABSY:
        case M_IND:
            return 3;
        default:
            return 2;
    }
}

bool isBranch(uint8_t op) { return (op & 0x1f) == 0x10; }

// Control transfers end a translation. PLP/SED/CLD do not: they get a D guard
// instead, when an ADC/SBC follows them in the block.
bool endsTranslation(uint8_t op) {
    if (c_hasIo && op == 0x58) return true;
    switch (op) {
        case 0x00:
        case 0x20:
        case 0x40:
        case 0x4c:
        case 0x60:
        case 0x6c:
            return true;
    }
    return false;
}
bool changesD(uint8_t op) { return op == 0x28 || op == 0xd8 || op == 0xf8; }

// Flag liveness masks, C = 1, V = 2.
uint8_t flagWrites(uint8_t op) {
    switch (s_kind[op]) {
        case K_ADC:
        case K_SBC:
            return 3;
        case K_CMP:
        case K_CPX:
        case K_CPY:
        case K_ASL:
        case K_LSR:
        case K_ROL:
        case K_ROR:
            return 1;
        case K_BIT:
            return 2;
        default:
            break;
    }
    switch (op) {
        case 0x18:
        case 0x38:
            return 1;
        case 0xb8:
            return 2;
        case 0x28:
        case 0x40:
            return 3;
    }
    return 0;
}
uint8_t flagReads(uint8_t op) {
    switch (s_kind[op]) {
        case K_ADC:
        case K_SBC:
        case K_ROL:
        case K_ROR:
            return 1;
        default:
            break;
    }
    switch (op) {
        case 0x90:
        case 0xb0:
            return 1;
        case 0x50:
        case 0x70:
            return 2;
        case 0x08:
        case 0x00:
            return 3;
    }
    return 0;
}
bool mayExit(uint8_t op) {
    switch (s_kind[op]) {
        case K_STA:
        case K_STX:
        case K_STY:
        case K_INC:
        case K_DEC:
            return true;
        case K_ASL:
        case K_LSR:
        case K_ROL:
        case K_ROR:
            return s_mode[op] != M_ACC;
        default:
            break;
    }
    if (isBranch(op)) return true;
    switch (op) {
        case 0x48:
        case 0x08:
        case 0x20:
        case 0x00:
        case 0x28:
        case 0xd8:
        case 0xf8:
            return true;
        case 0x58:
            return c_hasIo;
    }
    return false;
}

bool isReadKind(uint8_t k) { return k >= K_LDA && k <= K_BIT && k != K_STA && k != K_STX && k != K_STY; }
bool isWriteKind(uint8_t k) { return k == K_STA || k == K_STX || k == K_STY; }
bool isRmwKind(uint8_t k) { return k >= K_INC && k <= K_ROR; }
bool isIndexed(uint8_t m) { return m == M_ZPX || m == M_ZPY || m == M_ABSX || m == M_ABSY || m == M_INDX || m == M_INDY; }

// Whether any address an indexed absolute access can reach satisfies pred. What
// a bus does changes from one 4K page to the next, or at the CPU port's $00 and
// $01, so the ends of the range stand for all of it.
template <typename F>
bool anyInRange(uint32_t base, F pred) {
    return pred(base) || pred((base + 255) & 0xffff) || (base > 0xff00 && pred(0));
}

// An instruction that may leave its block BEFORE it runs, at runtime.
bool mayExitBefore(uint8_t op, bool dyn) {
    if (!c_hasIo) return false;
    const uint8_t k = s_kind[op];
    return (isIndexed(s_mode[op]) || dyn) && (isReadKind(k) || isWriteKind(k) || isRmwKind(k));
}

// --------------------------------------------------------------------------
// Emitter. Instruction words come from nugget's Mips::Encoder; this layer only
// tracks load delays. It inserts a nop after a load only when the next
// instruction reads the loaded register (R3000 has no load interlock). Every
// branch and jump gets a nop delay slot.

namespace Enc = Mips::Encoder;

struct Emitter {
    uint32_t* code;
    uint32_t pos = 0;
    int lastLoad = -1;

    static uint32_t m(int r) { return r ? (1u << r) : 0; }
    static Mips::Reg g(int r) { return Mips::Reg(r); }
    void raw(uint32_t w) {
        code[pos++] = w;
        lastLoad = -1;
    }
    void emit(uint32_t w, uint32_t reads, int loadDst = -1) {
        if (lastLoad > 0 && (reads & (1u << lastLoad))) code[pos++] = Enc::nop();
        code[pos++] = w;
        lastLoad = loadDst;
    }
    void nop() { raw(Enc::nop()); }
    void settle() {
        if (lastLoad > 0) nop();
    }
    uint32_t here() {
        settle();
        return pos;
    }

    void addu(int d, int s, int t) { emit(Enc::addu(g(d), g(s), g(t)), m(s) | m(t)); }
    void subu(int d, int s, int t) { emit(Enc::subu(g(d), g(s), g(t)), m(s) | m(t)); }
    void and_(int d, int s, int t) { emit(Enc::andd(g(d), g(s), g(t)), m(s) | m(t)); }
    void or_(int d, int s, int t) { emit(Enc::orr(g(d), g(s), g(t)), m(s) | m(t)); }
    void xor_(int d, int s, int t) { emit(Enc::xorr(g(d), g(s), g(t)), m(s) | m(t)); }
    void nor(int d, int s, int t) { emit(Enc::nor(g(d), g(s), g(t)), m(s) | m(t)); }
    void sltu(int d, int s, int t) { emit(Enc::sltu(g(d), g(s), g(t)), m(s) | m(t)); }
    void sll(int d, int t, int sa) { emit(Enc::sll(g(d), g(t), sa), m(t)); }
    void srl(int d, int t, int sa) { emit(Enc::srl(g(d), g(t), sa), m(t)); }
    void srlv(int d, int t, int s) { emit(Enc::srlv(g(d), g(t), g(s)), m(s) | m(t)); }
    void move(int d, int s) { addu(d, s, ZERO); }

    void addiu(int t, int s, int32_t imm) { emit(Enc::addiu(g(t), g(s), imm), m(s)); }
    void sltiu(int t, int s, int32_t imm) { emit(Enc::sltiu(g(t), g(s), imm), m(s)); }
    void andi(int t, int s, uint32_t imm) { emit(Enc::andi(g(t), g(s), imm), m(s)); }
    void ori(int t, int s, uint32_t imm) { emit(Enc::ori(g(t), g(s), imm), m(s)); }
    void xori(int t, int s, uint32_t imm) { emit(Enc::xori(g(t), g(s), imm), m(s)); }
    void lui(int t, uint32_t imm) { emit(Enc::lui(g(t), imm), 0); }
    void li(int t, uint32_t v) {
        if (v <= 0xffff) {
            ori(t, ZERO, v);
        } else {
            lui(t, v >> 16);
            if (v & 0xffff) ori(t, t, v & 0xffff);
        }
    }
    void lbu(int t, int32_t off, int base) { emit(Enc::lbu(g(t), off, g(base)), m(base), t); }
    void lhu(int t, int32_t off, int base) { emit(Enc::lhu(g(t), off, g(base)), m(base), t); }
    void lw(int t, int32_t off, int base) { emit(Enc::lw(g(t), off, g(base)), m(base), t); }
    void sb(int t, int32_t off, int base) { emit(Enc::sb(g(t), off, g(base)), m(base) | m(t)); }
    void sh(int t, int32_t off, int base) { emit(Enc::sh(g(t), off, g(base)), m(base) | m(t)); }
    void sw(int t, int32_t off, int base) { emit(Enc::sw(g(t), off, g(base)), m(base) | m(t)); }

    // Branches are emitted with a zero offset and return the index of the branch
    // word for patch(). The delay slot is a nop.
    uint32_t branch(uint32_t w, uint32_t reads) {
        emit(w, reads);
        uint32_t at = pos - 1;
        nop();
        return at;
    }
    uint32_t beq(int s, int t) { return branch(Enc::beq(g(s), g(t), 0), m(s) | m(t)); }
    uint32_t bne(int s, int t) { return branch(Enc::bne(g(s), g(t), 0), m(s) | m(t)); }
    uint32_t bltz(int s) { return branch(Enc::bltz(g(s), 0), m(s)); }
    uint32_t bgez(int s) { return branch(Enc::bgez(g(s), 0), m(s)); }
    // Fills in the 16-bit offset field of a branch emitted above.
    void patch(uint32_t at, uint32_t target) {
        int32_t off = (int32_t)target - (int32_t)(at + 1);
        code[at] = (code[at] & 0xffff0000) | (off & 0xffff);
    }
    void j(const void* addr) {
        emit(Enc::j((uint32_t)addr), 0);
        nop();
    }
    void jal(const void* addr) {
        emit(Enc::jal((uint32_t)addr), 0);
        nop();
    }
    void jr(int s) {
        emit(Enc::jr(g(s)), m(s));
        nop();
    }
};

// --------------------------------------------------------------------------

constexpr int32_t memOff(uint32_t ea) { return (int32_t)ea - 0x8000; }

// Where N and Z currently live, decided at translation time. Materializing into
// rZ/rN is deferred until an exit needs it or another op writes them directly.
enum NzLoc : uint8_t { NZ_MAT, NZ_A, NZ_X, NZ_Y };

int nzRegOf(NzLoc l) {
    switch (l) {
        case NZ_A:
            return rA;
        case NZ_X:
            return rX;
        case NZ_Y:
            return rY;
        default:
            return rZ;
    }
}

void materialize(Emitter& e, NzLoc l) {
    if (l == NZ_MAT) return;
    int r = nzRegOf(l);
    e.move(rZ, r);
    e.move(rN, r);
}

void exitWith(Emitter& e, uint32_t pc, uint32_t reason) {
    e.ori(V0, ZERO, pc);
    e.ori(A1, ZERO, reason);
    e.j(s_exitCommon);
}

// Jump to table[target] if it holds a block, or exit to the dispatcher with
// target and reason.
void emitChainJump(Emitter& e, void** table, uint32_t target, uint32_t reason) {
    uint32_t addr = (uint32_t)&table[target];
    e.lui(T0, (addr + 0x8000) >> 16);
    e.lw(T0, (int16_t)(addr & 0xffff), T0);
    e.ori(V0, ZERO, target);
    uint32_t b = e.beq(T0, ZERO);
    e.jr(T0);
    e.patch(b, e.here());
    e.ori(A1, ZERO, reason);
    e.j(s_exitCommon);
}

// Jump to the block for a static guest pc, or exit to the dispatcher with it.
void chainStatic(Emitter& e, uint32_t target) { emitChainJump(e, s_table, target, EXIT_CHAIN); }

// The same through s_tableD.
void chainDecimal(Emitter& e, uint32_t target) {
    uint32_t addr = (uint32_t)&s_tableD[target];
    e.lui(T0, (addr + 0x8000) >> 16);
    e.lhu(T0, (int16_t)(addr & 0xffff), T0);
    e.ori(V0, ZERO, target);
    uint32_t b = e.beq(T0, ZERO);
    e.li(T1, (uint32_t)s_arena);
    e.sll(T0, T0, 4);
    e.addu(T0, T0, T1);
    e.jr(T0);
    e.patch(b, e.here());
    e.ori(A1, ZERO, EXIT_DECIMAL);
    e.j(s_exitCommon);
}

// Same with the guest pc in a register.
void chainDynamic(Emitter& e, int r) {
    e.sll(T0, r, 2);
    e.addu(T0, T0, rTAB);
    e.lw(T0, 0, T0);
    e.move(V0, r);
    uint32_t b = e.beq(T0, ZERO);
    e.jr(T0);
    e.patch(b, e.here());
    e.ori(A1, ZERO, EXIT_CHAIN);
    e.j(s_exitCommon);
}

void emitTrampolines() {
    Emitter e;
    e.code = s_arena;

    // enter(a0 = code, a1 = state)
    s_enter = (EnterFn)&s_arena[e.here()];
    e.addiu(SP, SP, -48);
    e.sw(RA, 44, SP);
    e.sw(FP, 40, SP);
    e.sw(S7, 36, SP);
    e.sw(S6, 32, SP);
    e.sw(S5, 28, SP);
    e.sw(S4, 24, SP);
    e.sw(S3, 20, SP);
    e.sw(S2, 16, SP);
    e.sw(S1, 12, SP);
    e.sw(S0, 8, SP);
    e.move(rST, A1);
    e.lbu(rA, offsetof(State, a), rST);
    e.lbu(rX, offsetof(State, x), rST);
    e.lbu(rY, offsetof(State, y), rST);
    e.lbu(rS, offsetof(State, s), rST);
    e.lbu(rZ, offsetof(State, nz), rST);
    e.lbu(rN, offsetof(State, n), rST);
    e.lbu(rC, offsetof(State, c), rST);
    e.lbu(rV, offsetof(State, v), rST);
    e.move(T7, A0);
    e.lbu(T0, offsetof(State, d), rST);
    e.lbu(T1, offsetof(State, i), rST);
    e.sll(T0, T0, 3);
    e.sll(T1, T1, 2);
    e.or_(rP, T0, T1);
    e.ori(rP, rP, 0x30);
    e.lw(rCYC, offsetof(State, budget), rST);
    e.lw(rBITS, offsetof(State, codeBits), rST);
    e.lw(rTAB, offsetof(State, table), rST);
    e.lw(rMEM, offsetof(State, mem), rST);
    e.ori(AT, ZERO, 0x8000);
    e.addu(rMEM, rMEM, AT);
    e.jr(T7);

    // exitCommon(v0 = guest pc, a1 = reason)
    s_exitCommon = &s_arena[e.here()];
    e.sb(rA, offsetof(State, a), rST);
    e.sb(rX, offsetof(State, x), rST);
    e.sb(rY, offsetof(State, y), rST);
    e.sb(rS, offsetof(State, s), rST);
    e.sb(rZ, offsetof(State, nz), rST);
    e.sb(rN, offsetof(State, n), rST);
    e.sb(rC, offsetof(State, c), rST);
    e.sb(rV, offsetof(State, v), rST);
    e.srl(T0, rP, 3);
    e.andi(T0, T0, 1);
    e.sb(T0, offsetof(State, d), rST);
    e.srl(T0, rP, 2);
    e.andi(T0, T0, 1);
    e.sb(T0, offsetof(State, i), rST);
    e.sh(V0, offsetof(State, pc), rST);
    e.sw(rCYC, offsetof(State, budget), rST);
    e.sw(A1, offsetof(State, reason), rST);
    e.lw(S0, 8, SP);
    e.lw(S1, 12, SP);
    e.lw(S2, 16, SP);
    e.lw(S3, 20, SP);
    e.lw(S4, 24, SP);
    e.lw(S5, 28, SP);
    e.lw(S6, 32, SP);
    e.lw(S7, 36, SP);
    e.lw(FP, 40, SP);
    e.lw(RA, 44, SP);
    e.addiu(SP, SP, 48);
    e.jr(RA);

    // Thunks to the bus: T2 = address, T1 = budget left, T0 = value written.
    // The result is in V0.
    auto thunk = [&e](uint32_t fn) {
        uint32_t* const at = &s_arena[e.here()];
        e.addiu(SP, SP, -40);
        e.sw(RA, 36, SP);
        e.sw(rV, 32, SP);
        e.sw(rP, 28, SP);
        e.sw(rST, 24, SP);
        e.sw(rBITS, 20, SP);
        e.sw(rTAB, 16, SP);
        e.move(A0, T2);
        e.move(A1, T1);
        e.move(A2, T0);
        e.jal((const void*)fn);
        e.lw(RA, 36, SP);
        e.lw(rV, 32, SP);
        e.lw(rP, 28, SP);
        e.lw(rST, 24, SP);
        e.lw(rBITS, 20, SP);
        e.lw(rTAB, 16, SP);
        e.addiu(SP, SP, 40);
        e.jr(RA);
        return at;
    };
    if (c_hasIo) {
        s_readThunk = thunk((uint32_t)busRead);
        s_writeThunk = thunk((uint32_t)busWrite);
    }

    s_arenaBase = (e.pos + 3) & ~3u;
    s_arenaUsed = s_arenaBase;
}

// --------------------------------------------------------------------------
// Block translation.

struct Insn {
    uint32_t pc;
    uint32_t operand;
    uint8_t op, len;
    bool dyn;  // the operand is self-modified: read it when the instruction runs
};

enum StubKind : uint8_t { ST_SIDE, ST_SMC_CONST, ST_SMC_DYN, ST_SMC_STACK, ST_SLOW, ST_IRQ, ST_BUS_R, ST_BUS_W, ST_WRITE, ST_BUDGET };

struct Stub {
    uint32_t branchAt;
    uint32_t pc;  // guest pc to continue at
    int32_t adj;  // cycles to add back to the budget
    NzLoc nz;
    uint8_t kind;
    bool trap;
    uint32_t ea;
    // ST_BUS_R/W: the register loaded or stored, the index register if a read
    // can cross a page from its base in T4, the cycles after this instruction,
    // and where the block continues. The block itself still takes the penalty
    // from the budget there if owes is set. ea is the address when constant.
    int8_t reg;
    uint8_t index;
    bool owes;
    uint8_t insn;
    int32_t after;
    uint32_t resume;
};

struct Translator {
    Emitter e;
    State* st;
    uint8_t* mem;
    Insn ins[c_maxInsns];
    uint8_t liveAfter[c_maxInsns];
    static inline int32_t suffix[c_maxInsns];  // cycles already taken from the budget for later instructions
    static inline Stub stubs[c_maxInsns * 4 + 4];
    int numStubs = 0;
    NzLoc nz = NZ_MAT;
    int cur = 0;
    int n = 0;
    bool dec = false;     // translating for D = 1
    bool decAfter[c_maxInsns + 1];  // an ADC/SBC exists at index >= i

    // After an instruction that may change D, leave the block if D no longer
    // matches what this translation assumed and an ADC/SBC is still ahead.
    void dGuard() {
        if (!decAfter[cur + 1]) return;
        e.andi(T0, rP, 0x08);
        uint32_t b = dec ? e.beq(T0, ZERO) : e.bne(T0, ZERO);
        addStub(b, ST_SIDE, nextPc(), suffix[cur]);
    }

    void adcDecimal(int m) {
        e.andi(T4, rA, 0xf);
        e.andi(T5, m, 0xf);
        e.addu(T4, T4, T5);
        e.addu(T4, T4, rC);  // lo
        e.andi(T5, rA, 0xf0);
        e.andi(T6, m, 0xf0);
        e.addu(T5, T5, T6);  // hi
        e.sltiu(T6, T4, 10);
        uint32_t b1 = e.bne(T6, ZERO);
        e.addiu(T4, T4, 6);
        e.patch(b1, e.here());
        e.sltiu(T6, T4, 0x10);
        uint32_t b2 = e.bne(T6, ZERO);
        e.addiu(T5, T5, 0x10);
        e.patch(b2, e.here());
        e.addu(T7, rA, m);
        e.addu(T7, T7, rC);
        e.andi(rZ, T7, 0xff);  // Z from the binary sum
        if (vLive()) adcOverflow(m, T5, T6, T7);
        e.sltiu(T6, T5, 0x91);
        uint32_t b3 = e.bne(T6, ZERO);
        e.addiu(T5, T5, 0x60);
        e.patch(b3, e.here());
        e.sltiu(T6, T5, 0x100);
        e.xori(rC, T6, 1);
        e.move(rN, T5);
        e.andi(T4, T4, 0xf);
        e.or_(T4, T4, T5);
        e.andi(rA, T4, 0xff);
        nz = NZ_MAT;
    }

    void sbcDecimal(int m) {
        e.xori(T6, rC, 1);  // borrow
        e.subu(T7, rA, m);
        e.subu(T7, T7, T6);  // binary result
        if (vLive()) {
            e.xor_(T4, rA, m);
            e.xor_(T5, rA, T7);
            e.and_(T4, T4, T5);
            e.srl(rV, T4, 7);
            e.andi(rV, rV, 1);
        }
        e.andi(T4, rA, 0xf);
        e.andi(T5, m, 0xf);
        e.subu(T4, T4, T5);
        e.subu(T4, T4, T6);  // lo, signed
        e.andi(T5, rA, 0xf0);
        e.andi(AT, m, 0xf0);
        e.subu(T5, T5, AT);  // hi, signed
        uint32_t b1 = e.bgez(T4);
        e.addiu(T4, T4, -6);
        e.addiu(T5, T5, -0x10);
        e.patch(b1, e.here());
        uint32_t b2 = e.bgez(T5);
        e.addiu(T5, T5, -0x60);
        e.patch(b2, e.here());
        e.srl(T6, T7, 8);
        e.sltiu(rC, T6, 1);
        e.andi(rZ, T7, 0xff);
        e.move(rN, rZ);
        e.andi(T4, T4, 0xf);
        e.andi(T5, T5, 0xf0);
        e.or_(rA, T4, T5);
        nz = NZ_MAT;
    }

    Stub& addStub(uint32_t branchAt, uint8_t kind, uint32_t pc, int32_t adj) {
        Stub& s = stubs[numStubs++];
        s.branchAt = branchAt;
        s.kind = kind;
        s.pc = pc;
        s.adj = adj;
        s.nz = nz;
        s.trap = false;
        s.ea = 0;
        s.reg = -1;
        s.index = ZERO;
        s.owes = false;
        s.after = suffix[cur];
        s.insn = cur;
        s.resume = 0;
        return s;
    }

    // The index register that rIDX or rCOL currently includes, or ZERO.
    int idxOf = ZERO, colOf = ZERO;
    uint32_t openLo, openHi;  // as in Block
    bool ioChecked = false;  // this block has made sure that I/O is mapped
    void forgetIndex() { idxOf = colOf = ZERO; }
    int memIndex(int r) {
        if (idxOf != r) e.addu(rIDX, r, rMEM);
        idxOf = r;
        return rIDX;
    }

    // An indexed access that can only reach the colour RAM while I/O is mapped.
    // The caller loads or stores at the returned offset from rCOL.
    bool colorAccess(uint32_t v, int r, int32_t& off) {
        if (!c_hasColor || v < 0xd800 || v > 0xdb00) return false;
        if (!ioChecked) {
            const uint32_t mapped = (uint32_t)JBus::ioMappedFlag();
            e.lui(AT, (mapped + 0x8000) >> 16);
            e.lbu(T0, (int16_t)(mapped & 0xffff), AT);
            slowStub(e.beq(T0, ZERO));
            ioChecked = !everyEntry;
        }
        const uint32_t color = (uint32_t)JBus::colorRam();
        // The offset is taken from the middle of the kilobyte's 64K, so that it
        // fits for all of it.
        const uint32_t base = (color + 0x8000) & 0xffff0000;
        off = (int32_t)(color + (v & 0x3ff) - base);
        if (off > 0x7fff) return false;
        if (colOf != r) {
            e.lui(rCOL, base >> 16);
            e.addu(rCOL, rCOL, r);
        }
        colOf = r;
        return true;
    }
    bool called = false;      // the instruction called the bus in line
    bool everyEntry = false;  // a checked translation, entered anywhere

    // The extra cycle of a read whose index carries out of the low byte.
    void indexPenalty(uint32_t v, int r) {
        if (!(v & 0xff)) return;
        e.addiu(T5, r, v & 0xff);
        e.srl(T5, T5, 8);
        e.subu(rCYC, rCYC, T5);
    }

    bool cLive() const { return liveAfter[cur] & 1; }
    bool vLive() const { return liveAfter[cur] & 2; }
    uint32_t nextPc() const { return (ins[cur].pc + ins[cur].len) & 0xffff; }

    // Leave before this instruction, for the interpreter to run it.
    void slowStub(uint32_t b) {
        addStub(b, ST_SLOW, ins[cur].pc, suffix[cur] + c_cycles[ins[cur].op]);
    }

    // The effective address in T2 may be I/O. With dst given the read then goes
    // through the bus out of line, and the caller sets the returned stub's
    // resume once the load is emitted. Without, leave before it.
    Stub* ioCheck(int dst = -1) {
        e.srl(T0, T2, 12);
        e.xori(T0, T0, 0xd);
        uint32_t b = e.beq(T0, ZERO);
        if (dst >= 0) {
            Stub& s = addStub(b, ST_BUS_R, ins[cur].pc, 0);
            s.reg = dst;
            return &s;
        }
        slowStub(b);
        return nullptr;
    }

    // A one-bit-per-4K-page map of where a write has to go through the bus.
    void loadSlowMap(int dst) {
        const uint32_t map = (uint32_t)JBus::slowMap();
        e.lui(AT, (map + 0x8000) >> 16);
        e.lw(dst, (int16_t)(map & 0xffff), AT);
    }

    // The effective address in T2 may not be plain RAM. With val given the
    // store then goes through the bus out of line, as for ioCheck. Without,
    // leave before it.
    Stub* writeCheck(int val = -1) {
        const Insn& in = ins[cur];
        const uint8_t mode = s_mode[in.op];
        if (mode == M_ZPX || mode == M_ZPY) {
            e.sltiu(T0, T2, 2);
            slowStub(e.bne(T0, ZERO));
            return nullptr;
        }
        const bool known = (mode == M_ABSX || mode == M_ABSY) && !in.dyn;
        if (known && !anyInRange(in.operand, [](uint32_t a) { return !JBus::direct(a); })) {
            return nullptr;
        }
        loadSlowMap(T1);
        e.srl(T0, T2, 12);
        e.srlv(T1, T1, T0);
        if (known) {
            // A store whose effective address is the CPU port ($00/$01) can
            // remap the page this block runs from, so it must leave and refetch
            // rather than write through the bus and resume the stale block.
            if (in.operand < 2 || in.operand > 0xff00) {
                e.sltiu(T0, T2, 2);
                slowStub(e.bne(T0, ZERO));
            }
        } else {
            e.sltiu(T0, T2, 2);
            slowStub(e.bne(T0, ZERO));
        }
        e.andi(T1, T1, 1);
        uint32_t b = e.bne(T1, ZERO);
        if (val >= 0) {
            Stub& s = addStub(b, ST_BUS_W, ins[cur].pc, 0);
            s.reg = val;
            return &s;
        }
        slowStub(b);
        return nullptr;
    }

    // The base address is in T4.
    void crossPenalty(int index) {
        e.andi(T5, T4, 0xff);
        e.addu(T5, T5, index);
        e.srl(T5, T5, 8);
        e.subu(rCYC, rCYC, T5);
    }

    // Load the operand byte of a read instruction into dst. Handles the dynamic
    // page-crossing penalty.
    void loadOperand(int dst) {
        const Insn& in = ins[cur];
        const uint8_t mode = s_mode[in.op];
        const uint32_t v = in.operand;
        if (in.dyn) {
            if (mode == M_IMM) {
                e.lbu(dst, memOff(in.pc + 1), rMEM);
                return;
            }
            const int index = mode == M_ABSX ? rX : mode == M_ABSY ? rY : ZERO;
            dynAddr(index);
            Stub* c = c_hasIo ? ioCheck(dst) : nullptr;
            if (c) c->index = index;
            if (index != ZERO) crossPenalty(index);
            e.addu(T1, T2, rMEM);
            e.lbu(dst, memOff(0), T1);
            if (c) c->resume = e.here();
            return;
        }
        switch (mode) {
            case M_IMM:
                e.ori(dst, ZERO, v);
                break;
            case M_ABS:
                if (c_hasIo && JBus::isIo(v)) {
                    e.ori(T2, ZERO, v);
                    e.addiu(T1, rCYC, suffix[cur]);
                    e.jal(s_readThunk);
                    called = true;
                    e.move(dst, V0);
                    break;
                }
                [[fallthrough]];
            case M_ZP:
                e.lbu(dst, memOff(v), rMEM);
                break;
            case M_ZPX:
            case M_ZPY:
                e.addiu(T2, mode == M_ZPX ? rX : rY, v);
                e.andi(T2, T2, 0xff);
                e.addu(T1, T2, rMEM);
                e.lbu(dst, memOff(0), T1);
                break;
            case M_ABSX:
            case M_ABSY: {
                int r = mode == M_ABSX ? rX : rY;
                int32_t off;
                if (colorAccess(v, r, off)) {
                    e.lbu(dst, off, rCOL);
                    e.ori(dst, dst, 0xf0);
                } else if (c_hasIo && anyInRange(v, JBus::isIo)) {
                    e.ori(T2, ZERO, v);
                    e.addu(T2, T2, r);
                    if (v > 0xff00) e.andi(T2, T2, 0xffff);
                    e.ori(T4, ZERO, v);
                    Stub* c = ioCheck(dst);
                    if (c) c->index = r;
                    if (c) c->owes = true;
                    e.addu(T1, T2, rMEM);
                    e.lbu(dst, memOff(0), T1);
                    if (c) c->resume = e.here();
                } else if (v <= 0xff00) {
                    const int base = memIndex(r);
                    e.lbu(dst, memOff(v), base);
                } else {
                    e.ori(T2, ZERO, v);
                    e.addu(T2, T2, r);
                    e.andi(T2, T2, 0xffff);
                    e.addu(T1, T2, rMEM);
                    e.lbu(dst, memOff(0), T1);
                }
                indexPenalty(v, r);
                break;
            }
            case M_INDX: {
                indxAddr(v);
                Stub* c = c_hasIo ? ioCheck(dst) : nullptr;
                e.addu(T1, T2, rMEM);
                e.lbu(dst, memOff(0), T1);
                if (c) c->resume = e.here();
                break;
            }
            case M_INDY: {
                indyAddr(v, !c_hasIo);
                Stub* c = nullptr;
                if (c_hasIo) {
                    c = ioCheck(dst);
                    if (c) c->index = rY;
                    crossPenalty(rY);
                }
                e.addu(T1, T2, rMEM);
                e.lbu(dst, memOff(0), T1);
                if (c) c->resume = e.here();
                break;
            }
        }
    }

    // A self-modified absolute address, plus an index: base in T4, sum in T2.
    void dynAddr(int index) {
        const uint32_t at = ins[cur].pc + 1;
        e.lbu(T4, memOff(at), rMEM);
        e.lbu(T5, memOff(at + 1), rMEM);
        e.sll(T5, T5, 8);
        e.or_(T4, T4, T5);
        if (index == ZERO) {
            e.move(T2, T4);
        } else {
            e.addu(T2, T4, index);
            e.andi(T2, T2, 0xffff);
        }
    }

    void indxAddr(uint32_t zp) {
        e.addiu(T2, rX, zp);
        e.andi(T2, T2, 0xff);
        e.addu(T1, T2, rMEM);
        e.lbu(T4, memOff(0), T1);
        e.addiu(T2, T2, 1);
        e.andi(T2, T2, 0xff);
        e.addu(T1, T2, rMEM);
        e.lbu(T5, memOff(0), T1);
        e.sll(T5, T5, 8);
        e.or_(T2, T4, T5);
    }

    void indyAddr(uint32_t zp, bool penalty) {
        e.lbu(T4, memOff(zp), rMEM);
        e.lbu(T5, memOff((zp + 1) & 0xff), rMEM);
        e.sll(T5, T5, 8);
        e.or_(T4, T4, T5);
        e.addu(T2, T4, rY);
        e.andi(T2, T2, 0xffff);
        if (penalty) crossPenalty(rY);
    }

    // Compute the effective address of a write (or read-modify-write). Returns
    // true and sets ea for a constant address; false leaves it in T2.
    bool writeAddr(uint32_t& ea) {
        const Insn& in = ins[cur];
        const uint8_t mode = s_mode[in.op];
        const uint32_t v = in.operand;
        if (in.dyn) {
            dynAddr(mode == M_ABSX ? rX : mode == M_ABSY ? rY : ZERO);
            return false;
        }
        switch (mode) {
            case M_ZP:
            case M_ABS:
                ea = v;
                return true;
            case M_ZPX:
            case M_ZPY:
                e.addiu(T2, mode == M_ZPX ? rX : rY, v);
                e.andi(T2, T2, 0xff);
                return false;
            case M_ABSX:
            case M_ABSY:
                e.ori(T2, ZERO, v);
                e.addu(T2, T2, mode == M_ABSX ? rX : rY);
                if (v > 0xff00) e.andi(T2, T2, 0xffff);
                return false;
            case M_INDX:
                indxAddr(v);
                return false;
            case M_INDY:
                indyAddr(v, false);
                return false;
        }
        ea = 0;
        return true;
    }

    void loadAt(int dst, bool isConst, uint32_t ea) {
        if (isConst) {
            e.lbu(dst, memOff(ea), rMEM);
        } else {
            e.addu(T1, T2, rMEM);
            e.lbu(dst, memOff(0), T1);
        }
    }

    // Whether a store that stays in [lo, hi] can go without a look at the code
    // bitmap.
    bool open(uint32_t lo, uint32_t hi) {
        if (testPages(s_codePages, lo, hi)) return false;
        addPages(s_openPages, lo, hi);
        if ((lo >> 8) < openLo) openLo = lo >> 8;
        if ((hi >> 8) > openHi) openHi = hi >> 8;
        return true;
    }

    // Store, then check the code bitmap. Must be the last thing an instruction
    // does, since a hit exits to the next instruction.
    void storeAt(int val, bool isConst, uint32_t ea) {
        if (isConst) {
            if (ea < 0x200) {
                // Pages 0 and 1 are never translated, so nothing to invalidate.
                e.sb(val, memOff(ea), rMEM);
                return;
            }
            if (open(ea, ea)) {
                e.sb(val, memOff(ea), rMEM);
                return;
            }
            e.lbu(T0, ea >> 3, rBITS);
            e.sb(val, memOff(ea), rMEM);
            e.andi(T0, T0, 1u << (ea & 7));
            uint32_t b = e.bne(T0, ZERO);
            addStub(b, ST_SMC_CONST, nextPc(), suffix[cur]).ea = ea;
        } else {
            const uint8_t mode = s_mode[ins[cur].op];
            e.addu(T1, T2, rMEM);
            e.sb(val, memOff(0), T1);
            if (mode == M_ZPX || mode == M_ZPY) return;
            e.srl(T0, T2, 3);
            e.addu(T0, T0, rBITS);
            e.lbu(T0, 0, T0);
            e.andi(T1, T2, 7);
            e.srlv(T0, T0, T1);
            e.andi(T0, T0, 1);
            uint32_t b = e.bne(T0, ZERO);
            addStub(b, ST_SMC_DYN, nextPc(), suffix[cur]);
        }
    }

    // Push a byte without checking; caller checks the stack page afterwards.
    void pushNoCheck(int val) {
        e.addu(T1, rS, rMEM);
        e.sb(val, memOff(0x100), T1);
        e.addiu(rS, rS, -1);
        e.andi(rS, rS, 0xff);
    }
    // Page 1 is never translated, so a push cannot hit translated code.
    void stackCheck(uint32_t) {}
    void pull(int dst) {
        e.addiu(rS, rS, 1);
        e.andi(rS, rS, 0xff);
        e.addu(T1, rS, rMEM);
        e.lbu(dst, memOff(0x100), T1);
    }

    void packP(int dst) {
        int zr = nzRegOf(nz), nr = nz == NZ_MAT ? rN : nzRegOf(nz);
        e.andi(dst, nr, 0x80);
        e.sltiu(T5, zr, 1);
        e.sll(T5, T5, 1);
        e.or_(dst, dst, T5);
        e.or_(dst, dst, rC);
        e.sll(T5, rV, 6);
        e.or_(dst, dst, T5);
        e.or_(dst, dst, rP);
    }
    void unpackP(int src) {
        e.andi(rC, src, 1);
        e.andi(T5, src, 0x0c);
        e.ori(rP, T5, 0x30);
        e.srl(rV, src, 6);
        e.andi(rV, rV, 1);
        e.move(rN, src);
        e.nor(T5, src, ZERO);
        e.andi(rZ, T5, 2);
        nz = NZ_MAT;
    }

    // V = bit 7 of ~(A ^ m) & (A ^ sum), using scratch registers t0 and t1.
    void adcOverflow(int m, int sum, int t0, int t1) {
        e.xor_(t0, rA, m);
        e.nor(t0, t0, ZERO);
        e.xor_(t1, rA, sum);
        e.and_(t0, t0, t1);
        e.srl(rV, t0, 7);
        e.andi(rV, rV, 1);
    }

    void adc(int m) {
        e.addu(T4, rA, m);
        e.addu(T4, T4, rC);
        if (vLive()) adcOverflow(m, T4, T5, T6);
        if (cLive()) e.srl(rC, T4, 8);
        e.andi(rA, T4, 0xff);
        nz = NZ_A;
    }

    void compare(int reg) {
        const Insn& in = ins[cur];
        if (s_mode[in.op] == M_IMM && !in.dyn) {
            if (cLive()) {
                e.sltiu(rC, reg, in.operand);
                e.xori(rC, rC, 1);
            }
            e.addiu(T4, reg, -(int32_t)in.operand);
        } else {
            loadOperand(T3);
            if (cLive()) {
                e.sltu(rC, reg, T3);
                e.xori(rC, rC, 1);
            }
            e.subu(T4, reg, T3);
        }
        e.andi(rZ, T4, 0xff);
        e.move(rN, rZ);
        nz = NZ_MAT;
    }

    // Read-modify-write on memory or A.
    void rmw(uint8_t kind) {
        const Insn& in = ins[cur];
        if (s_mode[in.op] == M_ACC) {
            switch (kind) {
                case K_ASL:
                    if (cLive()) e.srl(rC, rA, 7);
                    e.sll(rA, rA, 1);
                    e.andi(rA, rA, 0xff);
                    break;
                case K_LSR:
                    if (cLive()) e.andi(rC, rA, 1);
                    e.srl(rA, rA, 1);
                    break;
                case K_ROL:
                    e.sll(T4, rA, 1);
                    e.or_(T4, T4, rC);
                    if (cLive()) e.srl(rC, rA, 7);
                    e.andi(rA, T4, 0xff);
                    break;
                case K_ROR:
                    e.sll(T4, rC, 7);
                    if (cLive()) e.andi(rC, rA, 1);
                    e.srl(rA, rA, 1);
                    e.or_(rA, rA, T4);
                    break;
            }
            nz = NZ_A;
            return;
        }
        uint32_t ea;
        bool isConst = writeAddr(ea);
        if (c_hasIo && !isConst) writeCheck();
        loadAt(T3, isConst, ea);
        switch (kind) {
            case K_INC:
                e.addiu(T4, T3, 1);
                e.andi(T4, T4, 0xff);
                break;
            case K_DEC:
                e.addiu(T4, T3, -1);
                e.andi(T4, T4, 0xff);
                break;
            case K_ASL:
                e.sll(T4, T3, 1);
                e.andi(T4, T4, 0xff);
                if (cLive()) e.srl(rC, T3, 7);
                break;
            case K_LSR:
                e.srl(T4, T3, 1);
                if (cLive()) e.andi(rC, T3, 1);
                break;
            case K_ROL:
                e.sll(T4, T3, 1);
                e.or_(T4, T4, rC);
                e.andi(T4, T4, 0xff);
                if (cLive()) e.srl(rC, T3, 7);
                break;
            case K_ROR:
                e.sll(T4, rC, 7);
                e.srl(T5, T3, 1);
                e.or_(T4, T4, T5);
                if (cLive()) e.andi(rC, T3, 1);
                break;
        }
        e.move(rZ, T4);
        e.move(rN, T4);
        nz = NZ_MAT;
        storeAt(T4, isConst, ea);
    }

    void branch() {
        const Insn& in = ins[cur];
        const uint32_t next = nextPc();
        const uint32_t target = (next + (int8_t)in.operand) & 0xffff;
        uint32_t b;
        switch (in.op) {
            case 0x10:
            case 0x30: {
                int nr = nz == NZ_MAT ? rN : nzRegOf(nz);
                e.andi(T0, nr, 0x80);
                b = in.op == 0x30 ? e.bne(T0, ZERO) : e.beq(T0, ZERO);
                break;
            }
            case 0x50:
                b = e.beq(rV, ZERO);
                break;
            case 0x70:
                b = e.bne(rV, ZERO);
                break;
            case 0x90:
                b = e.beq(rC, ZERO);
                break;
            case 0xb0:
                b = e.bne(rC, ZERO);
                break;
            case 0xd0:
                b = e.bne(nzRegOf(nz), ZERO);
                break;
            default:  // 0xf0
                b = e.beq(nzRegOf(nz), ZERO);
                break;
        }
        if ((int8_t)in.operand == -2) {
            Stub& s = addStub(b, ST_SIDE, in.pc, suffix[cur]);
            s.trap = true;
        } else {
            int32_t penalty = 1 + (((next ^ target) >> 8) & 1);
            addStub(b, ST_SIDE, target, suffix[cur] - penalty);
        }
    }

    // Returns false if the instruction ended the block (emitted its own exit).
    bool insn() {
        const Insn& in = ins[cur];
        const uint8_t op = in.op;
        const uint8_t kind = s_kind[op];
        const bool imm = s_mode[op] == M_IMM && !in.dyn;
        switch (kind) {
            case K_LDA:
                loadOperand(rA);
                nz = NZ_A;
                return true;
            case K_LDX:
                loadOperand(rX);
                nz = NZ_X;
                return true;
            case K_LDY:
                loadOperand(rY);
                nz = NZ_Y;
                return true;
            case K_STA:
            case K_STX:
            case K_STY: {
                uint32_t ea;
                const uint8_t mode = s_mode[op];
                if ((mode == M_ABSX || mode == M_ABSY) && !in.dyn) {
                    const uint32_t v = in.operand;
                    const int r = mode == M_ABSX ? rX : rY;
                    const int from = kind == K_STA ? rA : kind == K_STX ? rX : rY;
                    int32_t off;
                    if (colorAccess(v, r, off)) {
                        e.andi(T1, from, 0x0f);
                        e.sb(T1, off, rCOL);
                        return true;
                    }
                    if (v >= 0x200 && v <= 0xff00 && !anyInRange(v, [](uint32_t a) { return !JBus::direct(a); }) &&
                        open(v, v + 255)) {
                        const int base = memIndex(r);
                        e.sb(from, memOff(v), base);
                        return true;
                    }
                }
                bool isConst = writeAddr(ea);
                const int val = kind == K_STA ? rA : kind == K_STX ? rX : rY;
                Stub* c = nullptr;
                if (c_hasIo && isConst && !JBus::direct(ea)) {
                    if (JBus::isIo(ea)) {
                        e.ori(T2, ZERO, ea);
                        e.addiu(T1, rCYC, suffix[cur]);
                        e.move(T0, val);
                        e.jal(s_writeThunk);
                        called = true;
                        addStub(e.bne(V0, ZERO), ST_WRITE, nextPc(), suffix[cur]);
                        return true;
                    }
                    loadSlowMap(T1);
                    e.srl(T1, T1, ea >> 12);
                    e.andi(T1, T1, 1);
                    c = &addStub(e.bne(T1, ZERO), ST_BUS_W, in.pc, 0);
                    c->reg = val;
                    c->ea = ea;
                } else if (c_hasIo && !isConst) {
                    c = writeCheck(val);
                }
                storeAt(val, isConst, ea);
                if (c) c->resume = e.here();
                return true;
            }
            case K_AND:
            case K_ORA:
            case K_EOR:
                if (imm) {
                    if (kind == K_AND) e.andi(rA, rA, in.operand);
                    if (kind == K_ORA) e.ori(rA, rA, in.operand);
                    if (kind == K_EOR) e.xori(rA, rA, in.operand);
                } else {
                    loadOperand(T3);
                    if (kind == K_AND) e.and_(rA, rA, T3);
                    if (kind == K_ORA) e.or_(rA, rA, T3);
                    if (kind == K_EOR) e.xor_(rA, rA, T3);
                }
                nz = NZ_A;
                return true;
            case K_ADC:
                loadOperand(T3);
                if (dec) {
                    adcDecimal(T3);
                } else {
                    adc(T3);
                }
                return true;
            case K_SBC:
                loadOperand(T3);
                if (dec) {
                    sbcDecimal(T3);
                } else {
                    e.xori(T3, T3, 0xff);
                    adc(T3);
                }
                return true;
            case K_CMP:
                compare(rA);
                return true;
            case K_CPX:
                compare(rX);
                return true;
            case K_CPY:
                compare(rY);
                return true;
            case K_BIT:
                loadOperand(T3);
                e.move(rN, T3);
                if (vLive()) {
                    e.srl(rV, T3, 6);
                    e.andi(rV, rV, 1);
                }
                e.and_(rZ, rA, T3);
                nz = NZ_MAT;
                return true;
            case K_INC:
            case K_DEC:
            case K_ASL:
            case K_LSR:
            case K_ROL:
            case K_ROR:
                rmw(kind);
                return true;
            default:
                break;
        }

        if (isBranch(op)) {
            branch();
            return true;
        }

        switch (op) {
            case 0xaa:
                e.move(rX, rA);
                nz = NZ_X;
                return true;
            case 0xa8:
                e.move(rY, rA);
                nz = NZ_Y;
                return true;
            case 0x8a:
                e.move(rA, rX);
                nz = NZ_A;
                return true;
            case 0x98:
                e.move(rA, rY);
                nz = NZ_A;
                return true;
            case 0xba:
                e.move(rX, rS);
                nz = NZ_X;
                return true;
            case 0x9a:
                e.move(rS, rX);
                return true;
            case 0xe8:
            case 0xca:
                e.addiu(rX, rX, op == 0xe8 ? 1 : -1);
                e.andi(rX, rX, 0xff);
                nz = NZ_X;
                return true;
            case 0xc8:
            case 0x88:
                e.addiu(rY, rY, op == 0xc8 ? 1 : -1);
                e.andi(rY, rY, 0xff);
                nz = NZ_Y;
                return true;
            case 0x48:
                pushNoCheck(rA);
                stackCheck(nextPc());
                return true;
            case 0x08:
                packP(T4);
                pushNoCheck(T4);
                stackCheck(nextPc());
                return true;
            case 0x68:
                pull(rA);
                nz = NZ_A;
                return true;
            case 0x18:
                e.move(rC, ZERO);
                return true;
            case 0x38:
                e.ori(rC, ZERO, 1);
                return true;
            case 0xb8:
                e.move(rV, ZERO);
                return true;
            case 0x58:
                e.andi(rP, rP, 0x3b);
                if (c_hasIo) {
                    materialize(e, nz);
                    exitWith(e, nextPc(), EXIT_IRQ);
                    return false;
                }
                return true;
            case 0x78:
                e.ori(rP, rP, 0x04);
                return true;
            case 0xea:
                return true;

            // Block terminators below.
            case 0x28:
                pull(T4);
                unpackP(T4);
                dGuard();
                if (c_hasIo) {
                    e.andi(T0, rP, 0x04);
                    addStub(e.beq(T0, ZERO), ST_IRQ, nextPc(), suffix[cur]);
                }
                return true;
            case 0xd8:
            case 0xf8:
                if (op == 0xf8) {
                    e.ori(rP, rP, 0x08);
                } else {
                    e.andi(rP, rP, 0x37);
                }
                dGuard();
                return true;
            case 0x4c:
                if (in.dyn) {
                    dynAddr(ZERO);
                    materialize(e, nz);
                    chainDynamic(e, T4);
                    return false;
                }
                if (in.operand == in.pc) {
                    materialize(e, nz);
                    exitWith(e, in.pc, EXIT_TRAP);
                    return false;
                }
                materialize(e, nz);
                chainStatic(e, in.operand);
                return false;
            case 0x6c: {
                uint32_t p = in.operand;
                uint32_t p2 = (p & 0xff00) | ((p + 1) & 0xff);
                e.lbu(T4, memOff(p), rMEM);
                e.lbu(T5, memOff(p2), rMEM);
                e.sll(T5, T5, 8);
                e.or_(T4, T4, T5);
                materialize(e, nz);
                chainDynamic(e, T4);
                return false;
            }
            case 0x20: {
                uint32_t ret = (in.pc + 2) & 0xffff;
                e.ori(T4, ZERO, ret >> 8);
                pushNoCheck(T4);
                e.ori(T4, ZERO, ret & 0xff);
                pushNoCheck(T4);
                stackCheck(in.operand);
                if (in.dyn) dynAddr(ZERO);
                materialize(e, nz);
                if (in.dyn) {
                    chainDynamic(e, T4);
                } else {
                    chainStatic(e, in.operand);
                }
                return false;
            }
            case 0x60:
                pull(T4);
                pull(T5);
                e.sll(T5, T5, 8);
                e.or_(T4, T4, T5);
                e.addiu(T4, T4, 1);
                e.andi(T4, T4, 0xffff);
                materialize(e, nz);
                chainDynamic(e, T4);
                return false;
            case 0x40:
                pull(T4);
                unpackP(T4);
                pull(T4);
                pull(T5);
                e.sll(T5, T5, 8);
                e.or_(T4, T4, T5);
                if (c_hasIo) {
                    e.andi(T0, rP, 0x04);
                    uint32_t b = e.bne(T0, ZERO);
                    e.move(V0, T4);
                    e.ori(A1, ZERO, EXIT_IRQ);
                    e.j(s_exitCommon);
                    e.patch(b, e.here());
                }
                chainDynamic(e, T4);
                return false;
            case 0x00: {
                uint32_t ret = (in.pc + 2) & 0xffff;
                e.ori(T4, ZERO, ret >> 8);
                pushNoCheck(T4);
                e.ori(T4, ZERO, ret & 0xff);
                pushNoCheck(T4);
                packP(T4);
                pushNoCheck(T4);
                e.ori(rP, rP, 0x04);
                e.lbu(T6, memOff(0xfffe), rMEM);
                e.lbu(T5, memOff(0xffff), rMEM);
                e.sll(T5, T5, 8);
                e.or_(T6, T6, T5);
                // The SMC stub for a stack hit exits at the BRK vector, which it
                // reads again itself, so it only needs to know this is a BRK.
                {
                    e.lbu(T0, 8192, rBITS);
                    uint32_t b = e.bne(T0, ZERO);
                    Stub& s = addStub(b, ST_SMC_STACK, 0x10000, 0);
                    (void)s;
                }
                materialize(e, nz);
                chainDynamic(e, T6);
                return false;
            }
        }
        return true;
    }

    // A load or store that goes through the bus, except for colour RAM, which is
    // done in place.
    void busStub(Stub& s) {
        const bool read = s.kind == ST_BUS_R;
        if (s.ea) e.ori(T2, ZERO, s.ea);
        if (c_hasColor && !s.ea) {
            e.andi(T0, T2, 0xfc00);
            e.xori(T0, T0, 0xd800);
            uint32_t notColor = e.bne(T0, ZERO);
            const uint32_t mapped = (uint32_t)JBus::ioMappedFlag();
            e.lui(AT, (mapped + 0x8000) >> 16);
            e.lbu(T0, (int16_t)(mapped & 0xffff), AT);
            uint32_t unmapped = e.beq(T0, ZERO);
            if (s.index != ZERO && !s.owes) crossPenalty(s.index);
            const uint32_t color = (uint32_t)JBus::colorRam();
            e.andi(T0, T2, 0x3ff);
            e.lui(AT, (color + 0x8000) >> 16);
            e.addu(AT, AT, T0);
            if (read) {
                e.lbu(s.reg, (int16_t)(color & 0xffff), AT);
                e.ori(s.reg, s.reg, 0xf0);
            } else {
                e.andi(T1, s.reg, 0x0f);
                e.sb(T1, (int16_t)(color & 0xffff), AT);
            }
            e.j(&e.code[s.resume]);
            e.patch(notColor, e.here());
            e.patch(unmapped, e.here());
        }
        if (s.index != ZERO) crossPenalty(s.index);
        e.addiu(T1, rCYC, s.after);
        if (s.owes) e.addu(rCYC, rCYC, T5);
        if (read) {
            e.jal(s_readThunk);
            e.move(s.reg, V0);
            e.j(&e.code[s.resume]);
            return;
        }
        e.move(T0, s.reg);
        e.jal(s_writeThunk);
        uint32_t stop = e.bne(V0, ZERO);
        e.j(&e.code[s.resume]);
        e.patch(stop, e.here());
        materialize(e, s.nz);
        if (s.after) e.addiu(rCYC, rCYC, s.after);
        exitWith(e, (ins[s.insn].pc + ins[s.insn].len) & 0xffff, EXIT_WRITE);
    }

    void emitStubs() {
        for (int i = 0; i < numStubs; i++) {
            Stub& s = stubs[i];
            e.patch(s.branchAt, e.here());
            if (c_hasIo && (s.kind == ST_BUS_R || s.kind == ST_BUS_W)) {
                busStub(s);
                continue;
            }
            materialize(e, s.nz);
            if (s.adj) e.addiu(rCYC, rCYC, s.adj);
            switch (s.kind) {
                case ST_SIDE:
                    if (s.trap) {
                        exitWith(e, s.pc, EXIT_TRAP);
                    } else {
                        chainStatic(e, s.pc);
                    }
                    break;
                case ST_SMC_CONST:
                    e.li(T1, s.ea + 1);
                    e.sw(T1, offsetof(State, dirty), rST);
                    exitWith(e, s.pc, EXIT_SMC);
                    break;
                case ST_SMC_DYN:
                    e.addiu(T1, T2, 1);
                    e.sw(T1, offsetof(State, dirty), rST);
                    exitWith(e, s.pc, EXIT_SMC);
                    break;
                case ST_SLOW:
                    exitWith(e, s.pc, EXIT_SLOW);
                    break;
                case ST_IRQ:
                    exitWith(e, s.pc, EXIT_IRQ);
                    break;
                case ST_BUDGET:
                    exitWith(e, s.pc, EXIT_BUDGET);
                    break;
                case ST_WRITE:
                    exitWith(e, s.pc, EXIT_WRITE);
                    break;
                case ST_SMC_STACK:
                    e.ori(T1, ZERO, 0x101);
                    e.sw(T1, offsetof(State, dirty), rST);
                    if (s.pc == 0x10000) {
                        e.move(V0, T6);
                        e.ori(A1, ZERO, EXIT_SMC);
                        e.j(s_exitCommon);
                    } else {
                        exitWith(e, s.pc, EXIT_SMC);
                    }
                    break;
            }
        }
    }
};

// Every word emitted goes through its fields, so all but its two large arrays are
// in the scratchpad.
alignas(Translator) __attribute__((section(".scratchpad"))) uint8_t s_trBytes[sizeof(Translator)];
Translator& s_tr = *reinterpret_cast<Translator*>(s_trBytes);

void setBits(uint32_t start, uint32_t end) {
    for (uint32_t a = start; a < end; a++) s_codeBits[a >> 3] |= (1u << (a & 7)) & ~s_smcHist[a >> 3];
}

void recomputeStackFlag() {
    uint8_t any = 0;
    for (uint32_t i = 0x100 >> 3; i < 0x200 >> 3; i++) any |= s_codeBits[i];
    s_codeBits[8192] = any ? 1 : 0;
}

void flushAll() {
    // Going over the blocks takes a millisecond, over the tables twenty.
    for (uint32_t i = s_firstBlock; i < s_numBlocks; i++) {
        const Block& b = s_blocks[i];
        if (b.checked) {
            for (uint32_t a = b.start; a < b.end; a++) s_checked[a & 0xffff] = 0;
        } else if (b.dec) {
            s_tableD[b.start] = 0;
        } else {
            s_table[b.start] = nullptr;
        }
    }
    for (uint32_t i = 0; i < sizeof(s_codeBits); i++) s_codeBits[i] = 0;
    s_firstBlock = s_numBlocks = 0;
    s_arenaUsed = s_arenaBase;
    s_clearTo = c_arenaWords;
    for (auto& p : s_openPages) p = 0;
    s_stats.flushes++;
}

// Kill every block that overlaps [lo, hi).
void killRange(uint32_t lo, uint32_t hi) {
    // Kill every block covering the range, remembering the union of their spans
    // so only those bits are cleared and rebuilt.
    uint32_t klo = 0x10000, khi = 0;
    uint32_t w = s_firstBlock;
    for (uint32_t i = s_firstBlock; i < s_numBlocks; i++) {
        Block& b = s_blocks[i];
        if (b.start < hi && b.end > lo) {
            if (b.checked) {
                for (uint32_t a = b.start; a < b.end; a++) s_checked[a] = 0;
            } else if (b.dec) {
                s_tableD[b.start] = 0;
            } else {
                s_table[b.start] = nullptr;
            }
            s_hot[b.start] = 0;
            s_hotD[b.start & 1023] = 0;
            s_stats.blocksKilled++;
            if (b.start < klo) klo = b.start;
            if (b.end > khi) khi = b.end;
        } else {
            s_blocks[w++] = b;
        }
    }
    s_numBlocks = w;
    if (klo >= khi) {
        // Only what evictOldest() left behind.
        for (uint32_t a = lo; a < hi;) {
            if ((a & 7) == 0 && hi - a >= 8) {
                s_codeBits[a >> 3] = 0;
                a += 8;
            } else {
                s_codeBits[a >> 3] &= ~(1u << (a & 7));
                a++;
            }
        }
        if (lo < 0x200) recomputeStackFlag();
        return;
    }
    for (uint32_t a = klo; a < khi; a++) s_codeBits[a >> 3] &= ~(1u << (a & 7));
    for (uint32_t i = s_firstBlock; i < s_numBlocks; i++) {
        const Block& b = s_blocks[i];
        if (b.start < khi && b.end > klo) {
            setBits(b.start > klo ? b.start : klo, b.end < khi ? b.end : khi);
        }
    }
    recomputeStackFlag();
}

// Kill every block that stores to pages lo to hi without looking.
void killOpen(uint32_t lo, uint32_t hi) {
    for (uint32_t i = s_firstBlock; i < s_numBlocks;) {
        const Block& b = s_blocks[i];
        if (b.openLo <= hi && b.openHi >= lo) {
            killRange(b.start, b.start + 1);
            i = s_firstBlock;
        } else {
            i++;
        }
    }
    for (uint32_t p = lo; p <= hi; p++) s_openPages[p >> 5] &= ~(1u << (p & 31));
}

void invalidate(uint32_t ea) {
    uint32_t lo = ea, hi = ea + 1;
    if (ea >= 0x100 && ea < 0x200) {
        lo = 0x100;
        hi = 0x200;
    }
    s_stats.invalidations++;
    const uint32_t killed = s_stats.blocksKilled;
    killRange(lo, hi);
    if (s_stats.blocksKilled != killed) s_smcHist[ea >> 3] |= 1u << (ea & 7);
}

// Drops the oldest translation. The map of what is code keeps its bytes, until a
// write to one of them finds nothing there: sorting out who else has them would
// take longer than all the rest.
void evictOldest() {
    const Block& b = s_blocks[s_firstBlock++];
    const uint32_t from = b.at * 4;
    uint32_t to = c_arenaWords;
    if (s_firstBlock < s_numBlocks && s_blocks[s_firstBlock].at > b.at) to = s_blocks[s_firstBlock].at * 4;
    if (b.checked) {
        for (uint32_t a = b.start; a < b.end; a++) {
            const uint32_t at = s_checked[a] * c_checkedUnit;
            if (at >= from && at < to) s_checked[a] = 0;
        }
    } else if (b.dec) {
        if (s_tableD[b.start] == b.at) s_tableD[b.start] = 0;
    } else {
        if (s_table[b.start] == &s_arena[from]) s_table[b.start] = nullptr;
    }
    s_stats.evicted++;
}

// Makes sure of `need` words of arena at s_arenaUsed. The arena is a ring, so new
// code replaces the oldest a little at a time, and what of that is still in use
// is translated again when it is wanted, not all in one frame.
void makeRoom(uint32_t need) {
    constexpr uint32_t c_step = 2048;
    if (s_numBlocks == c_maxBlocks) {
        if (s_firstBlock < 256) {
            for (uint32_t i = 0; i < 256; i++) evictOldest();
        }
        uint32_t w = 0;
        for (uint32_t i = s_firstBlock; i < s_numBlocks; i++) s_blocks[w++] = s_blocks[i];
        s_firstBlock = 0;
        s_numBlocks = w;
    }
    if (s_arenaUsed + need > c_arenaWords) {
        while (s_firstBlock < s_numBlocks && s_blocks[s_firstBlock].at * 4 >= s_arenaUsed) evictOldest();
        s_arenaUsed = s_clearTo = s_arenaBase;
        s_stats.flushes++;
    }
    if (s_arenaUsed + need <= s_clearTo) return;
    s_clearTo = s_arenaUsed + need + c_step;
    if (s_clearTo > c_arenaWords) s_clearTo = c_arenaWords;
    while (s_firstBlock < s_numBlocks) {
        const uint32_t at = s_blocks[s_firstBlock].at * 4;
        if (at < s_arenaUsed || at >= s_clearTo) break;
        evictOldest();
    }
}

// Run exactly one instruction in the interpreter.
Stop stepOne(State& st) {
    s_stats.singleSteps++;
    s_stopReq = false;
    Stop w = m6502::run<false, true, SBus>(st, 1);
    if (w == Stop::Smc) {
        invalidate(st.dirty - 1);
        w = Stop::Budget;
    }
    return w;
}

// An instruction that always needs the interpreter, decided from its operand:
// a read-modify-write or a jump through I/O, or a write to $00 or $01, which can
// change what the rest of the block should be.
bool staticSlow(const Insn& in) {
    if (!c_hasIo || in.dyn) return false;
    const uint8_t k = s_kind[in.op];
    const uint8_t mode = s_mode[in.op];
    if (in.op == 0x6c) return JBus::isIo(in.operand) || JBus::isIo((in.operand & 0xff00) | ((in.operand + 1) & 0xff));
    if (mode != M_ABS && mode != M_ZP) return false;
    if (isWriteKind(k)) return in.operand < 2;
    if (isRmwKind(k)) return !JBus::direct(in.operand);
    return false;
}

uint32_t s_allowed = ~0u;
// Interpreting this many cycles loses about as much time as one translation
// takes, and so earns another one.
constexpr uint32_t c_earn = 512;
uint32_t s_earned;

// The start of a translated block with an instruction at pc, or pc itself.
uint32_t blockAround(const uint8_t* mem, uint32_t pc) {
    const uint32_t low = pc > c_maxInsns * 2 ? pc - c_maxInsns * 2 : 0;
    for (uint32_t start = pc; start-- > low;) {
        if (!s_table[start]) continue;
        uint32_t a = start;
        int n = 0;
        while (a < pc && n < c_maxInsns && s_len[mem[a]] && !endsTranslation(mem[a])) {
            a += s_len[mem[a]];
            n++;
        }
        if (a == pc && n < c_maxInsns) return start;
    }
    return pc;
}

void* compile(State& st, uint32_t start, bool dec, bool checked = false) {
    s_failSlow = false;
    if (s_allowed == 0) return nullptr;
    s_allowed--;
    Translator& t = s_tr;
    uint8_t* mem = st.mem;

    // Pages 0 and 1 are never translated: that removes the code-map check from
    // every zero-page and stack store.
    if (start < 0x200) {
        s_stats.compileFailed++;
        return nullptr;
    }

    // Decode.
    int n = 0;
    uint32_t pc = start;
    bool hasDec = false;
    s_failSlow = false;
    while (n < c_maxInsns) {
        uint8_t op = mem[pc];
        if (s_kind[op] == K_ILL) break;
        uint8_t len = s_len[op];
        if (pc + len > 0x10000) break;
        // Neither of these changes while the block start stays hot, so a start
        // that fails on them is single-stepped instead of retried.
        const uint8_t mode = s_mode[op];
        const bool dyn = len > 1 && smcTouched(pc + 1, len - 1);
        if (smcTouched(pc, 1) || (dyn && mode != M_IMM && mode != M_ABS && mode != M_ABSX && mode != M_ABSY)) {
            if (n == 0) s_failSlow = true;
            break;
        }
        // Code is never translated from the I/O page.
        if (c_hasIo && (JBus::isIo(pc) || JBus::isIo(pc + len - 1))) {
            if (n == 0) s_failSlow = true;
            break;
        }
        Insn& in = t.ins[n];
        in.pc = pc;
        in.op = op;
        in.len = len;
        in.dyn = dyn;
        in.operand = len == 2 ? mem[pc + 1] : len == 3 ? (mem[pc + 1] | (mem[pc + 2] << 8)) : 0;
        if (staticSlow(in)) {
            if (n == 0) s_failSlow = true;
            break;
        }
        n++;
        pc += len;
        if (s_kind[op] == K_ADC || s_kind[op] == K_SBC) hasDec = true;
        if (endsTranslation(op)) break;
    }
    if (n == 0) {
        s_stats.compileFailed++;
        return nullptr;
    }
    const uint32_t end = pc;
    if (testPages(s_openPages, start, end - 1)) killOpen(start >> 8, (end - 1) >> 8);
    addPages(s_codePages, start, end - 1);
    t.n = n;
    t.dec = dec;
    t.decAfter[n] = false;
    for (int i = n - 1; i >= 0; i--) {
        const uint8_t k = s_kind[t.ins[i].op];
        t.decAfter[i] = t.decAfter[i + 1] || k == K_ADC || k == K_SBC;
    }
    // Only the ADC/SBC that run before any D-changing instruction depend on the
    // D seen at entry; later ones are covered by dGuard.
    bool entryDec = false;
    for (int i = 0; i < n; i++) {
        const uint8_t op = t.ins[i].op;
        const uint8_t k = s_kind[op];
        if (k == K_ADC || k == K_SBC) {
            entryDec = true;
            break;
        }
        if (changesD(op)) break;
    }
    (void)hasDec;

    // Cycle totals.
    int32_t total = 0;
    for (int i = n - 1; i >= 0; i--) {
        t.suffix[i] = checked ? 0 : total;
        total += c_cycles[t.ins[i].op];
    }

    // C/V liveness. An exit reads both.
    uint8_t live = 3;
    for (int i = n - 1; i >= 0; i--) {
        uint8_t op = t.ins[i].op;
        uint8_t after = live | (mayExit(op) ? 3 : 0);
        if (i == n - 1 || checked) after = 3;
        t.liveAfter[i] = after;
        live = (after & ~flagWrites(op)) | flagReads(op);
        if (mayExitBefore(op, t.ins[i].dyn)) live = 3;
    }

    // Room: generous worst case per instruction.
    const uint32_t need = (uint32_t)n * 110 + 64;
    makeRoom(need);

    t.e.code = &s_arena[s_arenaUsed];
    t.e.pos = 0;
    t.e.lastLoad = -1;
    t.numStubs = 0;
    t.nz = NZ_MAT;
    t.forgetIndex();
    t.openLo = 256;
    t.openHi = 0;
    t.ioChecked = false;
    t.called = false;
    t.everyEntry = checked;
    t.st = &st;
    t.mem = mem;
    Emitter& e = t.e;

    // Entry: D check (redirect to the D = 1 translation), then the budget. A
    // D = 1 translation is only ever entered through that redirect.
    uint32_t decBranch = 0;
    const bool entryCheck = entryDec && !dec && !checked;
    if (entryCheck) {
        e.andi(T0, rP, 0x08);
        decBranch = e.bne(T0, ZERO);
    }
    uint32_t budBranch = 0;
    if (!checked) {
        e.addiu(rCYC, rCYC, -total);
        budBranch = e.bltz(rCYC);
    }

    bool open = true;
    for (int i = 0; i < n && open; i++) {
        t.cur = i;
        if (checked) {
            const Insn& in = t.ins[i];
            materialize(e, t.nz);
            t.nz = NZ_MAT;
            e.settle();
            while ((s_arenaUsed + e.pos) % c_checkedUnit) e.nop();
            if (!s_checked[in.pc]) s_checked[in.pc] = (s_arenaUsed + e.pos) / c_checkedUnit;
            const int32_t cycles = c_cycles[in.op];
            e.emit(Enc::blez(Emitter::g(rCYC), 0), Emitter::m(rCYC));
            const uint32_t at = e.pos - 1;
            e.addiu(rCYC, rCYC, -cycles);
            t.addStub(at, ST_BUDGET, in.pc, cycles);
        }
        if (checked) t.forgetIndex();
        const int stubs = t.numStubs;
        open = t.insn();
        // What is cached goes when its register changes, and when the bus may
        // have been called.
        const uint8_t op = t.ins[i].op;
        const uint8_t k = s_kind[op];
        if (k == K_LDX || k == K_LDY || op == 0xaa || op == 0xa8 || op == 0xba || op == 0xe8 || op == 0xca || op == 0xc8 ||
            op == 0x88 || t.called) {
            t.forgetIndex();
        }
        for (int s = stubs; s < t.numStubs; s++) {
            if (t.stubs[s].kind == ST_BUS_R || t.stubs[s].kind == ST_BUS_W) t.forgetIndex();
        }
        t.called = false;
    }
    if (open) {
        materialize(e, t.nz);
        chainStatic(e, end & 0xffff);
    }

    if (entryCheck) {
        e.patch(decBranch, e.here());
        chainDecimal(e, start);
    }
    if (!checked) {
        e.patch(budBranch, e.here());
        e.addiu(rCYC, rCYC, total);
        exitWith(e, start, EXIT_BUDGET);
    }

    t.emitStubs();
    e.settle();

    void* code = &s_arena[s_arenaUsed];
    s_arenaUsed += (e.pos + 3) & ~3u;
    s_stats.codeWords += e.pos;
    s_stats.compiled++;

    Block& b = s_blocks[s_numBlocks++];
    b.start = start;
    b.end = end;
    b.dec = dec;
    b.checked = checked;
    b.at = ((uint32_t*)code - s_arena) / 4;
    b.openLo = t.openLo;
    b.openHi = t.openHi;
    setBits(start, end);
    recomputeStackFlag();
    if (dec) {
        s_tableD[start] = ((uint32_t*)code - s_arena) / 4;
    } else if (!checked) {
        s_table[start] = code;
    }
#ifdef JIT_DUMP
    if (start == JIT_DUMP) {
        ramsyscall_printf("DUMP %04x dec=%d n=%d words=%u\n", start, dec ? 1 : 0, n, e.pos);
        for (uint32_t i = 0; i < e.pos; i++) ramsyscall_printf("W %08x\n", ((uint32_t*)code)[i]);
    }
#endif
#ifdef JIT_HASH
    {
        uint32_t h = 2166136261u;
        for (uint32_t i = 0; i < e.pos; i++) h = (h ^ ((uint32_t*)code)[i]) * 16777619u;
        ramsyscall_printf("H %04x %d %u %08x\n", start, dec ? 1 : 0, e.pos, h);
    }
#endif

    flushCache();
    return code;
}

}  // namespace

void m6502jit::init(State& st) {
    for (unsigned i = 0; i < 256; i++) {
        s_kind[i] = K_ILL;
        s_mode[i] = M_IMP;
        s_len[i] = 0;
    }
    for (const auto& d : c_ops) {
        s_kind[d.op] = d.kind;
        s_mode[d.op] = d.mode;
        s_len[d.op] = modeLen(d.mode);
    }
    new (s_trBytes) Translator();
    emitTrampolines();
    for (uint32_t i = 0; i < 65536; i++) {
        s_table[i] = nullptr;
        s_tableD[i] = s_checked[i] = 0;
    }
    s_firstBlock = s_numBlocks = 0;
    flushAll();
    s_stats = {};
    for (uint32_t i = 0; i < 65536; i++) s_hot[i] = s_hotD[i & 1023] = 0;
    for (uint32_t i = 0; i < 8192; i++) s_smcHist[i] = 0;
    st.codeBits = s_codeBits;
    st.table = s_table;
    flushCache();
}

const m6502jit::Stats& m6502jit::stats() { return s_stats; }

void m6502jit::invalidateRange(uint32_t lo, uint32_t hi) {
    s_stats.rangeFlushes++;
    if (lo == 0 && hi == 0x10000) {
        flushAll();
    } else {
        killRange(lo, hi);
    }
    for (uint32_t a = lo; a < hi; a++) s_hot[a] = s_hotD[a & 1023] = 0;
}

void m6502jit::allowTranslations(uint32_t blocks) {
    s_allowed = blocks;
    s_earned = 0;
}

m6502::Stop m6502jit::run(State& st, uint32_t budget) {
    const uint32_t limit = st.cycles + budget;
    s_limit = limit;
    s_state = &st;
    // Whether execution got to st.pc other than by a jump, so that this may be
    // the middle of a translated block, and whether that block did not fit.
    bool resumed = true, noFit = false;
    while ((int32_t)(limit - st.cycles) > 0) {
        const uint32_t pc = st.pc;
        void* b = noFit ? nullptr : s_table[pc];
        if (!b && pc >= 0x200 && s_hot[pc] != c_noTranslate) {
            const uint32_t covered = (s_codeBits[pc >> 3] >> (pc & 7)) & 1;
            if (noFit || (resumed && covered)) {
                if (!st.d) {
                    if (!s_checked[pc]) {
                        // All of the block it is in the middle of, so that the next
                        // place to stop in it needs nothing new.
                        const uint32_t from = blockAround(st.mem, pc);
                        if (from != pc) compile(st, from, false, true);
                        if (!s_checked[pc]) compile(st, pc, false, true);
                        if (s_failSlow) s_hot[pc] = c_noTranslate;
                    }
                    if (s_checked[pc]) b = &s_arena[s_checked[pc] * c_checkedUnit];
                }
            } else if (++s_hot[pc] >= c_threshold) {
                s_hot[pc] = 0;
                b = compile(st, pc, false);
                if (!b) s_hot[pc] = s_failSlow ? c_noTranslate : c_threshold - 1;
            }
        }
        resumed = true;
        noFit = false;
        if (b) {
            st.budget = (int32_t)(limit - st.cycles);
            s_stopReq = false;
            st.dirty = 0;
            s_enter(b, &st);
            st.cycles = limit - (uint32_t)st.budget;
            switch (st.reason) {
                case EXIT_CHAIN:
                    s_stats.exitsChain++;
                    resumed = false;
                    break;
                case EXIT_BUDGET:
                    s_stats.exitsBudget++;
                    noFit = true;
                    break;
                case EXIT_DECIMAL:
                    s_stats.exitsDecimal++;
                    if (++s_hotD[st.pc & 1023] >= c_threshold) {
                        s_hotD[st.pc & 1023] = 0;
                        if (compile(st, st.pc, true)) break;
                    }
                    noFit = true;
                    break;
                case EXIT_SMC:
                    s_stats.exitsSmc++;
                    invalidate(st.dirty - 1);
                    break;
                case EXIT_TRAP:
                    return Stop::Trap;
                case EXIT_SLOW: {
                    s_stats.exitsSlow++;
#ifdef JIT_SLOWHIST
                    {
                        static uint16_t s_slowHist[65536];
                        const uint32_t n = ++s_slowHist[st.pc];
                        if (n >= 256 && (n & (n - 1)) == 0)
                            ramsyscall_printf("SLOW pc=%04x op=%02x n=%u\n", st.pc, st.mem[st.pc], n);
                    }
#endif
                    const Stop w = stepOne(st);
                    if (w != Stop::Budget) return w;
                    if (s_stopReq) return Stop::Budget;
                    break;
                }
                case EXIT_WRITE:
                    s_stats.exitsWrite++;
                    if (st.dirty) {
                        s_stats.exitsSmc++;
                        invalidate(st.dirty - 1);
                    }
                    if (s_stopReq) return Stop::Budget;
                    break;
                case EXIT_IRQ:
                    s_stats.exitsIrq++;
                    if (!st.i && JBus::irqPending()) return Stop::Budget;
                    break;
            }
            continue;
        }
        if (s_hot[pc] == c_noTranslate) {
            const Stop w = stepOne(st);
            if (w != Stop::Budget) return w;
            if (s_stopReq) return Stop::Budget;
            continue;
        }
        s_stats.interpBlocks++;
        const uint32_t c0 = st.cycles;
        s_stopReq = false;
        Stop w = m6502::run<true, true, SBus>(st, limit - st.cycles);
        s_stats.interpCycles += st.cycles - c0;
        s_earned += st.cycles - c0;
        if (s_allowed == 0 && s_earned >= c_earn) {
            s_allowed = 1;
            s_earned = 0;
        }
        resumed = false;
        if (w == Stop::Smc) {
            invalidate(st.dirty - 1);
            if (s_stopReq) return Stop::Budget;
            continue;
        }
        if (w != Stop::Budget) return w;
        if (s_stopReq) return Stop::Budget;
    }
    return Stop::Budget;
}
