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

#pragma once

#include <stdint.h>

#include "../m6502bench/m6502.hh"

#ifdef _MSC_VER
#include <string.h>
#define __builtin_memcpy memcpy
#define __builtin_memset memset
#endif

// A C64 (NTSC, 6567R8 VIC-II) on top of the m6502 core. CPU and VIC-II share
// one clock of 65 cycles per raster line. Between two events the CPU gets the
// same number of cycles on every line: 65, less what sprite DMA takes. A bad
// line takes 40 more.
//
// Memory: g_view is what the CPU sees, so the core's direct accesses (zero
// page, stack, operands, vectors) read the right thing. $0000-$9FFF and
// $C000-$CFFF are plain RAM and live in g_view only. The RAM of the three banked
// regions ($A000, $D000, $E000) is in g_view while the CPU sees it and in g_ram
// while something else covers it; it moves when $01 changes. g_slowMap has a bit
// set for every 4K page whose RAM is covered. $D000-$DFFF reads go through ioRead while I/O is mapped.

namespace c64 {

static constexpr uint32_t c_linesPerFrame = 263;
static constexpr uint32_t c_cyclesPerLine = 65;
static constexpr uint32_t c_badLineSteal = 40;

extern uint8_t g_view[65536];
extern uint8_t g_ram[65536];
extern uint8_t g_color[1024];
extern uint8_t g_vic[64];
extern m6502::State g_cpu;
extern bool g_ioMapped;
extern uint32_t g_slowMap;
extern uint32_t g_raster;
extern uint32_t g_frame;
extern const uint8_t* g_chargen;

// Keyboard matrix: bit r of g_keys[c] set means the key at column c, row r is
// held. Column is what CIA1 port A selects, row is what port B reads.
extern uint8_t g_keys[8];

// Joysticks, index 0 for port 1 and 1 for port 2: bits 0-4 are up, down, left,
// right and fire, set while held.
extern uint8_t g_joy[2];

struct Roms {
    const uint8_t* basic;
    const uint8_t* kernal;
    const uint8_t* chargen;
};

void reset(const Roms& roms);

// What the renderer needs, as spans of lines over which the VIC registers it
// reads did not change. A register write takes effect from its own line in the
// left half of the display window and from the next line after that. Drawing
// happens after the frame, so the emulation loop stays small.
struct Span {
    uint16_t line;  // first line of the span; it lasts until the next one starts
    uint8_t d011, d016, d018, d020, d021, d022, d023, d024;
    uint8_t bank;  // VIC bank, 0-3
};
static constexpr uint32_t c_maxSpans = 320;
extern Span g_spans[c_maxSpans];
extern uint32_t g_spanCount;
// Screen codes and colours of each text row, latched at its bad line.
extern uint8_t g_rowCodes[25][40];
extern uint8_t g_rowColors[25][40];
extern uint16_t g_rowLine[25];
extern uint32_t g_rowCount;

// A run of lines over which one sprite kept its position, shape and colours.
struct SpriteSeg {
    uint16_t line, x;
    uint8_t lines;
    uint8_t row2;    // first line's row of the shape, times two
    uint8_t sprite;  // 0-7
    uint8_t flags;
    uint8_t color, mm0, mm1;
    uint8_t shape;  // index in g_shapes
};
static constexpr uint8_t c_sprMulticolor = 1, c_sprExpandX = 2, c_sprExpandY = 4, c_sprBehind = 8;
static constexpr uint32_t c_maxSpriteSegs = 192;
extern SpriteSeg g_sprites[c_maxSpriteSegs];
extern uint32_t g_spriteCount;

// The 63 bytes of each sprite shape shown this frame, copied when the sprite
// started, with the address they came from.
struct Shape {
    uint32_t data[16];
    uint32_t addr;
};
static constexpr uint32_t c_maxShapes = 64;
extern Shape g_shapes[c_maxShapes];
extern uint32_t g_shapeCount;

// The shape's row, leftmost pixel in bit 23.
static inline uint32_t shapeRow(const Shape& s, uint32_t row) {
    const uint8_t* p = reinterpret_cast<const uint8_t*>(s.data) + row * 3;
    return (p[0] << 16) | (p[1] << 8) | p[2];
}

void runFrame();

// While the program waits in a loop its state may be behind the clock (idle.hh).
// This brings g_cpu and memory up to date, for anyone about to change them.
void settle();
void enableIdleSkip(bool on);
struct IdleStats {
    uint32_t trials, found, resumed, skipped;
};
const IdleStats& idleStats();

// Puts a piece of a .prg (two-byte load address first) in RAM, at being its place
// in the file. The first piece has to come first.
void loadPart(const uint8_t* data, uint32_t at, uint32_t size);
// To be called when all of it is there. Where to start the program: the address
// its BASIC line has after SYS, or for one that does not load where BASIC
// programs do, where it begins. 0 when neither is known. For a BASIC program
// this also points the BASIC end-of-program pointers past it.
uint32_t loaded(uint32_t size);
// Both, for a program in one piece.
uint32_t loadPrg(const uint8_t* prg, uint32_t len);
// Queues up to 10 PETSCII characters in the KERNAL keyboard buffer.
void typeKeys(const char* s);

uint32_t ioRead(uint32_t a, uint32_t cyc);
bool slowWrite(uint32_t a, uint8_t v, uint32_t cyc);
bool irqPending();

// Called with [lo, hi) when $01 swaps what the CPU sees in a banked region, so
// translated code from the old contents can be dropped.
extern void (*g_bankHook)(uint32_t lo, uint32_t hi);

// The CPU core runFrame drives: the interpreter, or the recompiler when set.
extern m6502::Stop (*g_core)(m6502::State& st, uint32_t budget);

#ifdef C64_REF
void refStore(uint32_t cyc);  // memory the VIC-II may see is about to change
#endif

struct Bus {
    static inline uint32_t read(const uint8_t* mem, uint32_t a, uint32_t cyc) {
        if (((a >> 12) == 0xd) && g_ioMapped) return ioRead(a, cyc);
        return mem[a];
    }
    // Always plain RAM, whatever $01 says.
    static inline bool direct(uint32_t a) { return (a - 2) < 0x9ffe || (a >> 12) == 0xc; }
    static inline bool plain(uint32_t a) { return a >= 2 && !((g_slowMap >> (a >> 12)) & 1); }
    static inline bool write(uint8_t* mem, uint32_t a, uint8_t v, uint32_t cyc) {
        if (plain(a)) {
#ifdef C64_REF
            refStore(cyc);
#endif
            mem[a] = v;
            return false;
        }
        return slowWrite(a, v, cyc);
    }
    static inline bool writeRmw(uint8_t* mem, uint32_t a, uint32_t old, uint8_t v, uint32_t cyc) {
        if (plain(a)) {
#ifdef C64_REF
            refStore(cyc);
#endif
            mem[a] = v;
            return false;
        }
        slowWrite(a, old, cyc);
        return slowWrite(a, v, cyc);
    }
    static inline bool irqPending() { return c64::irqPending(); }
    static constexpr bool hasIo = true;
    static inline bool isIo(uint32_t a) { return (a >> 12) == 0xd; }
    // A write under ROM lands in g_ram, never in what the CPU executes.
    static inline bool smcVisible(uint32_t a) { return plain(a); }
    static constexpr bool hasColor = true;
    static inline uint8_t* colorRam() { return g_color; }
    static inline const bool* ioMappedFlag() { return &g_ioMapped; }
    static inline const uint32_t* slowMap() { return &g_slowMap; }
};

// The VIC-II's view of memory: 16K bank selected by CIA2, character ROM at
// $1000-$1FFF of banks 0 and 2, RAM everywhere else (never I/O or the other ROMs).
uint32_t vicBase();
static inline uint8_t* ramAt(uint32_t a) { return (((g_slowMap >> (a >> 12)) & 1) ? g_ram : g_view) + a; }
static inline uint8_t ramByte(uint32_t a) { return *ramAt(a); }
static inline uint8_t vicRead(uint32_t a14) {
    const uint32_t base = vicBase();
    if (!(base & 0x4000) && (a14 & 0x3000) == 0x1000) return g_chargen[a14 & 0x0fff];
    return ramByte(base | (a14 & 0x3fff));
}

#ifdef C64_REF
// The host reference renderer (host/vicref.cpp) follows the machine through
// these. A cycle is a VIC-II cycle within the line, counted from 0.
void refWrite(uint32_t line, uint32_t cycle, uint32_t reg, uint8_t v);
void refBank(uint32_t line, uint32_t cycle, uint8_t bank);
void refLine(uint32_t line);
void refMemory(uint32_t line, uint32_t cycle);
void refCollision(uint32_t line, uint32_t cycle, uint32_t reg, uint8_t got);
#endif

struct Stats {
    uint32_t illegal;
    uint32_t irqs;
    uint32_t nmis;
    uint32_t badLines;
};
const Stats& stats();

}  // namespace c64
