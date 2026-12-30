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

#include "c64/c64.hh"

#include "c64/idle.hh"
#include "c64/sid.hh"

namespace c64 {

uint8_t g_view[65536];
uint8_t g_ram[65536];
uint8_t g_color[1024];
uint8_t g_vic[64];
alignas(4) uint8_t g_keys[8];
uint8_t g_joy[2];
m6502::State g_cpu;
bool g_ioMapped;
uint32_t g_slowMap;
uint32_t g_raster;
uint32_t g_frame;
const uint8_t* g_chargen;

void (*g_bankHook)(uint32_t lo, uint32_t hi);
m6502::Stop (*g_core)(m6502::State& st, uint32_t budget);

namespace {

Roms s_roms;
Stats s_stats;

// What each banked region currently shows: 0 RAM, 1 ROM, 2 I/O (D000 only).
uint8_t s_mapA, s_mapD, s_mapE;

uint8_t s_vicIrq;
bool s_denFrame;
uint32_t s_frameT0;   // machine cycle at which the current frame's line 0 starts
uint32_t s_nextLine;  // first line whose start has not been processed yet
int32_t s_row;        // text row latched at the last bad line
uint32_t s_lfsr = 0x7ffff8;
bool s_nmiLine;

struct Cia {
    uint8_t pra, prb, ddra, ddrb;
    uint16_t ta, tb, latchA, latchB;
    uint8_t cra, crb, icr, mask;
    uint32_t last;
};
Cia s_cia1, s_cia2;

// CPU cycles and machine time run side by side from an anchor at a line start.
// From there on every line gives the CPU s_avail cycles.
uint32_t s_segCyc, s_segT, s_avail;
uint8_t s_dmaMask;     // sprites whose DMA is on
uint32_t s_badLine;    // the last bad line
uint32_t s_plannedLine;  // the line of the event the CPU runs up to
uint32_t s_stealLeft;  // of the sprite DMA cycles, those at the start of a line

inline uint32_t now(uint32_t cyc) {
    const uint32_t d = cyc - s_segCyc;
    if (s_avail == c_cyclesPerLine) return s_segT + d;
    return s_segT + d / s_avail * c_cyclesPerLine + d % s_avail;
}

// The CPU cycle count at machine time t.
inline uint32_t cycleFor(uint32_t t) {
    const uint32_t d = t - s_segT;
    if (s_avail == c_cyclesPerLine) return s_segCyc + d;
    const uint32_t r = d % c_cyclesPerLine;
    return s_segCyc + d / c_cyclesPerLine * s_avail + (r < s_avail ? r : s_avail);
}

// The raster line a CPU cycle falls on.
inline uint32_t lineAt(uint32_t cyc) {
    const uint32_t l = (now(cyc) - s_frameT0) / c_cyclesPerLine;
    return l < c_linesPerFrame ? l : c_linesPerFrame - 1;
}

// Where in its line a CPU cycle falls, as a VIC-II cycle from 0. On a bad line
// the CPU runs before cycle 12 and after cycle 53.
inline uint32_t rasterCycle(uint32_t cyc) {
    uint32_t r = (now(cyc) - s_frameT0) % c_cyclesPerLine;
    if (lineAt(cyc) == s_badLine && r >= c_badLineSteal && r < c_badLineSteal + 12) r -= c_badLineSteal;
    return r + s_stealLeft;
}

// The first line that shows a register write made at cyc.
inline uint32_t shownFrom(uint32_t cyc) {
    // Cycle 15 is the left edge of the display window, 55 the right one.
    return lineAt(cyc) + (rasterCycle(cyc) >= 35 ? 1 : 0);
}

// Start a span at `line` holding the current registers, after a write that may
// have changed them.
void markSpan(uint32_t line) {
    if (line >= c_linesPerFrame) return;  // the next frame starts with it
    Span& last = g_spans[g_spanCount - 1];
    const uint8_t bank = vicBase() >> 14;
    if (last.d011 == g_vic[0x11] && last.d016 == g_vic[0x16] && last.d018 == g_vic[0x18] &&
        last.d020 == g_vic[0x20] && last.d021 == g_vic[0x21] && last.d022 == g_vic[0x22] &&
        last.d023 == g_vic[0x23] && last.d024 == g_vic[0x24] && last.bank == bank) {
        return;
    }
    Span* sp = &last;
    if (last.line != line) {
        if (g_spanCount == c_maxSpans) return;
        sp = &g_spans[g_spanCount++];
        sp->line = line;
    }
    sp->d011 = g_vic[0x11];
    sp->d016 = g_vic[0x16];
    sp->d018 = g_vic[0x18];
    sp->d020 = g_vic[0x20];
    sp->d021 = g_vic[0x21];
    sp->d022 = g_vic[0x22];
    sp->d023 = g_vic[0x23];
    sp->d024 = g_vic[0x24];
    sp->bank = bank;
}

// Sprites. DMA starts on the line after the one whose number matches Y, and a
// sprite then runs its 21 rows whatever $D015 says. Its state is brought up to a
// line before anything it depends on changes.
struct Sprite {
    uint16_t line;  // first line not yet in a segment
    uint8_t row2;   // the shape row for that line, times two
    uint8_t shape;
};
Sprite s_sprite[8];
uint32_t s_spriteEvent;  // next line where a sprite starts or ends
uint8_t s_collision[2];  // $D01E, $D01F
uint32_t s_collideFrom;  // first segment not yet looked at for collisions
uint32_t s_collideUsed;  // frames left in which the collisions are worth having
uint8_t s_steal[256];

// The cycles sprite DMA takes from the CPU on one line. Each sprite uses two
// cycles, in order. The bus is claimed three cycles ahead, so a gap of a single
// sprite does not give it back.
uint32_t stealFor(uint32_t mask) {
    uint32_t n = 0, gap = 9;
    for (uint32_t i = 0; i < 8; i++) {
        if (!(mask & (1 << i))) {
            gap++;
            continue;
        }
        n += gap == 0 ? 2 : gap == 1 ? 4 : 5;
        gap = 0;
    }
    return n;
}

uint32_t spriteX(uint32_t i) { return g_vic[i * 2] | ((g_vic[0x10] >> i) & 1) << 8; }

// Close the segments of the sprites in mask at line.
void spritesTo(uint32_t mask, uint32_t line) {
    mask &= s_dmaMask;
    if (line > c_linesPerFrame) line = c_linesPerFrame;
    for (uint32_t i = 0; mask; i++, mask >>= 1) {
        if (!(mask & 1)) continue;
        Sprite& s = s_sprite[i];
        if (line <= s.line) continue;
        const uint32_t n = line - s.line;
        const uint32_t bit = 1 << i;
        const bool ey = g_vic[0x17] & bit;
        if (g_spriteCount < c_maxSpriteSegs) {
            SpriteSeg& g = g_sprites[g_spriteCount++];
            g.line = s.line;
            g.x = spriteX(i);
            g.lines = n;
            g.row2 = s.row2;
            g.sprite = i;
            g.flags = ((g_vic[0x1c] & bit) ? c_sprMulticolor : 0) | ((g_vic[0x1d] & bit) ? c_sprExpandX : 0) |
                      (ey ? c_sprExpandY : 0) | ((g_vic[0x1b] & bit) ? c_sprBehind : 0);
            g.color = g_vic[0x27 + i] & 15;
            g.mm0 = g_vic[0x25] & 15;
            g.mm1 = g_vic[0x26] & 15;
            g.shape = s.shape;
        }
        s.row2 += ey ? n : n * 2;
        s.line = line;
    }
}

// The first line from `from` on where a sprite starts or ends.
void findSpriteEvent(uint32_t from) {
    uint32_t e = c_linesPerFrame;
    const uint32_t enabled = g_vic[0x15];
    for (uint32_t i = 0; i < 8; i++) {
        const uint32_t bit = 1 << i;
        uint32_t l;
        if (s_dmaMask & bit) {
            const Sprite& s = s_sprite[i];
            const uint32_t left = 42 - s.row2;
            l = s.line + ((g_vic[0x17] & bit) ? left : (left + 1) / 2);
        } else if (enabled & bit) {
            l = g_vic[i * 2 + 1] + 1;
            if (l < from) l += 256;
        } else {
            continue;
        }
        if (l >= from && l < e) e = l;
    }
    s_spriteEvent = e;
}

void setDma(uint32_t mask, uint32_t line) {
    if (mask == s_dmaMask) return;
    s_dmaMask = mask;
    const uint32_t t = s_frameT0 + line * c_cyclesPerLine;
    s_segCyc = cycleFor(t);
    s_segT = t;
    s_avail = c_cyclesPerLine - s_steal[mask];
    s_stealLeft = s_steal[mask & 0xf8];
}

void spriteEvent(uint32_t line) {
    uint32_t dma = s_dmaMask;
    const uint8_t prev = line ? line - 1 : c_linesPerFrame - 1;
    for (uint32_t i = 0; i < 8; i++) {
        const uint32_t bit = 1 << i;
        Sprite& s = s_sprite[i];
        if (dma & bit) {
            const uint32_t left = 42 - s.row2;
            if (s.line + ((g_vic[0x17] & bit) ? left : (left + 1) / 2) > line) continue;
            spritesTo(bit, line);
            dma &= ~bit;
        }
        if (!(g_vic[0x15] & bit) || g_vic[i * 2 + 1] != prev || g_shapeCount == c_maxShapes) continue;
        const uint32_t at = vicRead(((g_vic[0x18] & 0xf0) << 6) + 0x3f8 + i) << 6;
        const uint32_t addr = vicBase() | at;
        Shape& sh = g_shapes[g_shapeCount];
        sh.addr = addr;
        if ((addr & 0x7000) != 0x1000) {
            __builtin_memcpy(sh.data, ramAt(addr), 64);
        } else {
            uint8_t* d = reinterpret_cast<uint8_t*>(sh.data);
            for (uint32_t k = 0; k < 64; k++) d[k] = vicRead(at + k);
        }
        s.shape = g_shapeCount++;
        s.line = line;
        s.row2 = 0;
        dma |= bit;
    }
    setDma(dma, line);
    findSpriteEvent(line + 1);
}

// A row of up to 48 pixels, the leftmost in bit 31 of hi. Two words, because a
// 64-bit shift is a library call here.
struct Row {
    uint32_t hi, lo;
};

// The opaque pixels of a segment's shape k lines down.
Row opaqueRow(const SpriteSeg& g, uint32_t k) {
    const uint32_t row = (g.row2 + ((g.flags & c_sprExpandY) ? k : k * 2)) >> 1;
    uint32_t b = shapeRow(g_shapes[g.shape], row);
    if (g.flags & c_sprMulticolor) {
        b |= (b >> 1) & 0x555555;
        b |= (b & 0x555555) << 1;
    }
    if (!(g.flags & c_sprExpandX)) return {b << 8, 0};
    // Every pixel twice.
    auto twice = [](uint32_t v) {
        v = (v | (v << 8)) & 0x00ff00ff;
        v = (v | (v << 4)) & 0x0f0f0f0f;
        v = (v | (v << 2)) & 0x33333333;
        v = (v | (v << 1)) & 0x55555555;
        return v | (v << 1);
    };
    return {twice(b >> 8), twice(b & 0xff) << 16};
}

Row right(Row r, uint32_t n) {
    if (n == 0) return r;
    if (n >= 32) return {0, r.hi >> (n - 32)};
    return {r.hi >> n, (r.lo >> n) | (r.hi << (32 - n))};
}

// Sprite-sprite collisions of the segments closed since the last call.
void collideSprites() {
    for (uint32_t i = s_collideFrom; i < g_spriteCount; i++) {
        const SpriteSeg& a = g_sprites[i];
        for (uint32_t j = 0; j < i; j++) {
            const SpriteSeg& b = g_sprites[j];
            const uint8_t both = (1 << a.sprite) | (1 << b.sprite);
            if (a.sprite == b.sprite || (s_collision[0] & both) == both) continue;
            const uint32_t from = a.line > b.line ? a.line : b.line;
            const uint32_t ea = a.line + a.lines, eb = b.line + b.lines;
            const uint32_t to = ea < eb ? ea : eb;
            const int32_t dx = (int32_t)b.x - (int32_t)a.x;
            if (from >= to || dx >= 48 || dx <= -48) continue;
            for (uint32_t l = from; l < to; l++) {
                Row ra = opaqueRow(a, l - a.line), rb = opaqueRow(b, l - b.line);
                if (dx >= 0) {
                    rb = right(rb, dx);
                } else {
                    ra = right(ra, -dx);
                }
                if ((ra.hi & rb.hi) | (ra.lo & rb.lo)) {
                    s_collision[0] |= both;
                    break;
                }
            }
        }
    }
    s_collideFrom = g_spriteCount;
}

void ciaUpdate(Cia& c, uint32_t t) {
    uint32_t el = t - c.last;
    c.last = t;
    if (el == 0) return;
    uint32_t ufA = 0;
    if ((c.cra & 0x21) == 0x01) {
        if (el <= c.ta) {
            c.ta -= el;
        } else {
            uint32_t rem = el - c.ta - 1;
            const uint32_t period = c.latchA + 1u;
            ufA = 1 + rem / period;
            c.ta = c.latchA - rem % period;
            if (c.cra & 0x08) {
                c.cra &= ~1;
                c.ta = c.latchA;
                ufA = 1;
            }
            c.icr |= 1;
        }
    }
    if (c.crb & 1) {
        const uint32_t mode = (c.crb >> 5) & 3;
        uint32_t count = mode == 0 ? el : mode == 2 ? ufA : 0;
        if (count) {
            if (count <= c.tb) {
                c.tb -= count;
            } else {
                uint32_t rem = count - c.tb - 1;
                const uint32_t period = c.latchB + 1u;
                c.tb = c.latchB - rem % period;
                if (c.crb & 0x08) {
                    c.crb &= ~1;
                    c.tb = c.latchB;
                }
                c.icr |= 2;
            }
        }
    }
}

uint8_t todReg(uint32_t r) {
    // A time-of-day clock good enough to read: derived from the frame count.
    const uint32_t tenths = g_frame / 6;
    switch (r) {
        case 8:
            return tenths % 10;
        case 9: {
            uint32_t s = (tenths / 10) % 60;
            return ((s / 10) << 4) | (s % 10);
        }
        case 10: {
            uint32_t m = (tenths / 600) % 60;
            return ((m / 10) << 4) | (m % 10);
        }
        default:
            return 1;
    }
}

uint8_t ciaRead(Cia& c, uint32_t r, uint32_t cyc, bool isCia1) {
    switch (r) {
        case 0: {
            uint8_t v = c.pra | ~c.ddra;
            if (isCia1) {
                v &= ~g_joy[1];
            } else {
                // IEC inputs: with nothing on the bus, CLK IN and DATA IN follow
                // our own (inverted) outputs.
                v = (v & 0x3f) | ((~c.pra & c.ddra & 0x10) ? 0x40 : 0) | ((~c.pra & c.ddra & 0x20) ? 0x80 : 0);
            }
            return v;
        }
        case 1: {
            uint8_t v = c.prb | ~c.ddrb;
            if (isCia1) {
                const uint8_t cols = c.pra | ~c.ddra;
                uint8_t rows = 0;
                const uint32_t* k = reinterpret_cast<const uint32_t*>(g_keys);
                if (k[0] | k[1]) {
                    for (uint32_t col = 0; col < 8; col++) {
                        if (!(cols & (1 << col))) rows |= g_keys[col];
                    }
                }
                v &= ~(rows | g_joy[0]);
            }
            return v;
        }
        case 2:
            return c.ddra;
        case 3:
            return c.ddrb;
        case 4:
            ciaUpdate(c, now(cyc));
            return c.ta & 0xff;
        case 5:
            ciaUpdate(c, now(cyc));
            return c.ta >> 8;
        case 6:
            ciaUpdate(c, now(cyc));
            return c.tb & 0xff;
        case 7:
            ciaUpdate(c, now(cyc));
            return c.tb >> 8;
        case 8:
        case 9:
        case 10:
        case 11:
            return todReg(r);
        case 13: {
            ciaUpdate(c, now(cyc));
            uint8_t v = c.icr | ((c.icr & c.mask) ? 0x80 : 0);
            c.icr = 0;
            return v;
        }
        case 14:
            return c.cra;
        case 15:
            return c.crb;
        default:
            return 0;
    }
}

void ciaWrite(Cia& c, uint32_t r, uint8_t v, uint32_t cyc) {
    switch (r) {
        case 0:
            c.pra = v;
            break;
        case 1:
            c.prb = v;
            break;
        case 2:
            c.ddra = v;
            break;
        case 3:
            c.ddrb = v;
            break;
        case 4:
            c.latchA = (c.latchA & 0xff00) | v;
            break;
        case 5:
            ciaUpdate(c, now(cyc));
            c.latchA = (c.latchA & 0x00ff) | (v << 8);
            if (!(c.cra & 1)) c.ta = c.latchA;
            break;
        case 6:
            c.latchB = (c.latchB & 0xff00) | v;
            break;
        case 7:
            ciaUpdate(c, now(cyc));
            c.latchB = (c.latchB & 0x00ff) | (v << 8);
            if (!(c.crb & 1)) c.tb = c.latchB;
            break;
        case 13:
            if (v & 0x80) {
                c.mask |= v & 0x1f;
            } else {
                c.mask &= ~(v & 0x1f);
            }
            break;
        case 14:
            ciaUpdate(c, now(cyc));
            if (v & 0x10) c.ta = c.latchA;
            c.cra = v & ~0x10;
            break;
        case 15:
            ciaUpdate(c, now(cyc));
            if (v & 0x10) c.tb = c.latchB;
            c.crb = v & ~0x10;
            break;
        default:
            break;
    }
}

}  // namespace
}  // namespace c64

uint8_t idle::portRead(uint32_t reg) { return c64::ciaRead(c64::s_cia1, reg, 0, true); }
void idle::portWrite(uint32_t reg, uint8_t v) { c64::ciaWrite(c64::s_cia1, reg, v, 0); }
uint32_t idle::ports() {
    const c64::Cia& c = c64::s_cia1;
    return c.pra | c.prb << 8 | c.ddra << 16 | (uint32_t)c.ddrb << 24;
}

namespace c64 {
namespace {

inline uint32_t rasterCompare() { return g_vic[0x12] | ((g_vic[0x11] & 0x80) << 1); }

void rebank() {
    const uint32_t p = (g_view[1] | ~g_view[0]) & 7;
    const bool lo = p & 1, hi = p & 2, ch = p & 4;
    const uint8_t mapA = (lo && hi) ? 1 : 0;
    const uint8_t mapE = hi ? 1 : 0;
    const uint8_t mapD = (lo || hi) ? (ch ? 2 : 1) : 0;
    auto swap = [](uint8_t& was, uint8_t is, uint32_t at, uint32_t size, uint32_t pages, const uint8_t* rom) {
        if (is == was) return;
        if (was == 0) __builtin_memcpy(g_ram + at, g_view + at, size);
        if (is == 0) __builtin_memcpy(g_view + at, g_ram + at, size);
        if (is == 1) __builtin_memcpy(g_view + at, rom, size);
        was = is;
        g_slowMap = is == 0 ? g_slowMap & ~pages : g_slowMap | pages;
        if (g_bankHook) g_bankHook(at, at + size);
    };
    swap(s_mapA, mapA, 0xa000, 0x2000, 0x0c00, s_roms.basic);
    swap(s_mapE, mapE, 0xe000, 0x2000, 0xc000, s_roms.kernal);
    swap(s_mapD, mapD, 0xd000, 0x1000, 0x2000, s_roms.chargen);
    g_ioMapped = mapD == 2;
}

uint8_t vicRegRead(uint32_t r, uint32_t cyc) {
    switch (r) {
        case 0x11:
            return (g_vic[0x11] & 0x7f) | ((lineAt(cyc) & 0x100) >> 1);
        case 0x12:
            return lineAt(cyc) & 0xff;
        case 0x13:
        case 0x14:
            return 0;
        case 0x16:
            return g_vic[0x16] | 0xc0;
        case 0x18:
            return g_vic[0x18] | 0x01;
        case 0x19:
            return s_vicIrq | 0x70 | ((s_vicIrq & g_vic[0x1a]) ? 0x80 : 0);
        case 0x1a:
            return g_vic[0x1a] | 0xf0;
        case 0x1e:
        case 0x1f: {
            s_collideUsed = 120;
            spritesTo(0xff, shownFrom(cyc));
            collideSprites();
            const uint8_t v = s_collision[r - 0x1e];
            s_collision[r - 0x1e] = 0;
#ifdef C64_REF
            refCollision(lineAt(cyc), rasterCycle(cyc), r, v);
#endif
            return v;
        }
        default:
            if (r >= 0x20 && r <= 0x2e) return g_vic[r] | 0xf0;
            if (r > 0x2e) return 0xff;
            return g_vic[r];
    }
}

inline bool irqLine() { return (s_vicIrq & g_vic[0x1a]) || (s_cia1.icr & s_cia1.mask); }

// The lines up to the one the CPU is on have started with the registers as they
// were. None of them is an event, or the CPU would have stopped there.
void passLines(uint32_t cyc) {
    uint32_t next = lineAt(cyc) + 1;
    if (next > s_plannedLine) next = s_plannedLine;
    if (next > s_nextLine) s_nextLine = next;
}

// Returns whether the CPU has to stop for the write: an event may now come
// before the one it is running up to, or an interrupt is waiting.
bool vicRegWrite(uint32_t r, uint8_t v, uint32_t cyc) {
#ifdef C64_REF
    refWrite(lineAt(cyc), rasterCycle(cyc), r, v);
#endif
    const uint8_t changed = g_vic[r] ^ v;
    switch (r) {
        case 0x11:
        case 0x12:
        {
            passLines(cyc);
            // The interrupt comes from the comparison becoming true.
            const uint32_t line = lineAt(cyc);
            const bool was = rasterCompare() == line;
            g_vic[r] = v;
            // Either it has just done so, or it did when this line started and that
            // is still to be processed.
            if (was ? s_nextLine <= line : rasterCompare() == line) s_vicIrq |= 1;
            if (r == 0x11) {
                if (changed) markSpan(shownFrom(cyc));
                return true;
            }
            return irqLine() || rasterCompare() < s_plannedLine;
        }
        case 0x16:
        case 0x18:
        case 0x20:
        case 0x21:
        case 0x22:
        case 0x23:
        case 0x24:
            g_vic[r] = v;
            break;
        case 0x19:
            s_vicIrq &= ~v & 0x0f;
            return false;
        case 0x1a:
            g_vic[0x1a] = v & 0x0f;
            return irqLine();
        case 0x1e:
        case 0x1f:
            return false;
        default: {
            // Everything else is about sprites.
            if (!changed) return false;
            uint32_t mask;
            if (r < 0x10) {
                mask = (r & 1) ? 0 : 1 << (r >> 1);
            } else if (r == 0x25 || r == 0x26) {
                mask = g_vic[0x1c];
            } else if (r >= 0x27) {
                mask = r < 0x2f ? 1 << (r - 0x27) : 0;
            } else {
                mask = r == 0x15 ? 0 : changed;
            }
            const uint32_t line = shownFrom(cyc);
            if (mask & s_dmaMask) spritesTo(mask, line);
            g_vic[r] = v;
            if (r != 0x15 && r != 0x17 && (r >= 0x10 || !(r & 1))) return false;
            passLines(cyc);
            findSpriteEvent(s_nextLine);
            return s_spriteEvent < s_plannedLine;
        }
    }
    if (changed) markSpan(shownFrom(cyc));
    return false;
}

}  // namespace

uint32_t vicBase() {
    const uint8_t pa = s_cia2.pra | ~s_cia2.ddra;
    return ((~pa) & 3) << 14;
}

uint32_t ioRead(uint32_t a, uint32_t cyc) {
    switch ((a >> 8) & 0x0f) {
        case 0x0:
        case 0x1:
        case 0x2:
        case 0x3:
            return vicRegRead(a & 0x3f, cyc);
        case 0x4:
        case 0x5:
        case 0x6:
        case 0x7: {
            const uint32_t r = a & 0x1f;
            if (r == 0x19 || r == 0x1a) return 0xff;
            // As of the end of the last frame.
            if (r == 0x1c) return sid::envelope(2);
            if (r == 0x1b) {
                s_lfsr = (s_lfsr >> 1) | (((s_lfsr ^ (s_lfsr >> 5)) & 1) << 22);
                return s_lfsr & 0xff;
            }
            return 0;
        }
        case 0x8:
        case 0x9:
        case 0xa:
        case 0xb:
            return g_color[a & 0x3ff] | 0xf0;
        case 0xc:
            return ciaRead(s_cia1, a & 0x0f, cyc, true);
        case 0xd:
            return ciaRead(s_cia2, a & 0x0f, cyc, false);
        default:
            return 0xff;
    }
}

// Also stops the core when an interrupt returns to a loop that idle.hh knows.
bool irqPending() { return irqLine() || idle::s_phase == idle::Away; }

bool slowWrite(uint32_t a, uint8_t v, uint32_t cyc) {
    if (a < 2) {
        g_view[a] = v;
        rebank();
        return false;
    }
    const uint32_t region = a >> 12;
    if (region == 0xd) {
        if (s_mapD == 2) {
            switch ((a >> 8) & 0x0f) {
                case 0x0:
                case 0x1:
                case 0x2:
                case 0x3:
                    return vicRegWrite(a & 0x3f, v, cyc);
                case 0x4:
                case 0x5:
                case 0x6:
                case 0x7:
                    sid::write(now(cyc) - s_frameT0, a & 0x1f, v);
                    return false;
                case 0x8:
                case 0x9:
                case 0xa:
                case 0xb:
#ifdef C64_REF
                    refStore(cyc);
#endif
                    g_color[a & 0x3ff] = v & 0x0f;
                    return false;
                case 0xc:
                    ciaWrite(s_cia1, a & 0x0f, v, cyc);
                    return a & 0x0c;
                case 0xd:
                    ciaWrite(s_cia2, a & 0x0f, v, cyc);
#ifdef C64_REF
                    refBank(lineAt(cyc), rasterCycle(cyc), vicBase() >> 14);
#endif
                    if (!(a & 0x0d)) markSpan(shownFrom(cyc));
                    return a & 0x0c;
                default:
                    return false;
            }
        }
    }
#ifdef C64_REF
    refStore(cyc);
#endif
    *ramAt(a) = v;
    return false;
}

#ifdef C64_REF
void refStore(uint32_t cyc) {
    // Only for writes inside the frame being drawn; one timed outside it (an
    // idle loop's catch-up) would run the reference past its own frame.
    if (now(cyc) - s_frameT0 >= c_linesPerFrame * c_cyclesPerLine) return;
    refMemory(lineAt(cyc), rasterCycle(cyc));
}
#endif

void reset(const Roms& roms) {
    s_roms = roms;
    g_chargen = roms.chargen;
    __builtin_memset(g_view, 0, sizeof(g_view));
    __builtin_memset(g_ram, 0, sizeof(g_ram));
    // Power-on RAM is not zero on real machines; the common pattern is 64 bytes
    // of $00 then 64 of $FF. The ROMs do not care, but programs that peek at
    // uninitialised memory see something closer to hardware.
    for (uint32_t i = 0; i < 65536; i++) {
        uint8_t b = (i & 0x40) ? 0xff : 0x00;
        g_ram[i] = b;
        if (Bus::direct(i)) g_view[i] = b;
    }
    g_view[0] = 0;
    g_view[1] = 0;
    __builtin_memset(g_color, 0, sizeof(g_color));
    __builtin_memset(g_vic, 0, sizeof(g_vic));
    __builtin_memset(g_keys, 0, sizeof(g_keys));
    __builtin_memset(&s_cia1, 0, sizeof(s_cia1));
    __builtin_memset(&s_cia2, 0, sizeof(s_cia2));
    s_cia1.ta = s_cia1.tb = s_cia1.latchA = s_cia1.latchB = 0xffff;
    s_cia2.ta = s_cia2.tb = s_cia2.latchA = s_cia2.latchB = 0xffff;
    s_vicIrq = 0;
    s_mapA = s_mapD = s_mapE = 0xff;
    g_slowMap = 0xec00;
    rebank();
    g_cpu = m6502::State{};
    g_cpu.mem = g_view;
    g_cpu.s = 0xfd;
    g_cpu.i = 1;
    g_cpu.nz = 1;
    g_cpu.pc = g_view[0xfffc] | (g_view[0xfffd] << 8);
    g_raster = 0;
    g_frame = 0;
    s_frameT0 = 0;
    s_segCyc = s_segT = 0;
    s_avail = c_cyclesPerLine;
    s_dmaMask = 0;
    s_stealLeft = 0;
    for (uint32_t i = 0; i < 256; i++) s_steal[i] = stealFor(i);
    s_collision[0] = s_collision[1] = 0;
    s_collideUsed = 0;
    sid::reset();
    g_spriteCount = g_shapeCount = 0;
    __builtin_memset(g_joy, 0, sizeof(g_joy));
    s_nmiLine = false;
    __builtin_memset(&s_stats, 0, sizeof(s_stats));
    idle::forget();
}

Span g_spans[c_maxSpans];
uint32_t g_spanCount;
uint16_t g_rowLine[25];
uint32_t g_rowCount;
SpriteSeg g_sprites[c_maxSpriteSegs];
uint32_t g_spriteCount;
Shape g_shapes[c_maxShapes];
uint32_t g_shapeCount;
alignas(4) uint8_t g_rowCodes[25][40];
alignas(4) uint8_t g_rowColors[25][40];

namespace {

void latchRow(uint32_t row) {
    const uint32_t at = ((g_vic[0x18] & 0xf0) << 6) + row * 40;
    const uint32_t addr = vicBase() | at;
    // A row never crosses a 4K page.
    if ((addr & 0x7000) != 0x1000) {
        __builtin_memcpy(g_rowCodes[row], ramAt(addr), 40);
    } else {
        for (uint32_t i = 0; i < 40; i++) g_rowCodes[row][i] = vicRead(at + i);
    }
    __builtin_memcpy(g_rowColors[row], g_color + row * 40, 40);
}

}  // namespace

namespace {

// The machine time of the next interrupt-enabled timer underflow, or `never`.
uint32_t ciaNextIrq(const Cia& c, uint32_t never) {
    uint32_t t = never;
    if ((c.cra & 0x21) == 0x01 && (c.mask & 1)) {
        const uint32_t u = c.last + c.ta + 1;
        if ((int32_t)(u - t) < 0) t = u;
    }
    if ((c.crb & 0x61) == 0x01 && (c.mask & 2)) {
        const uint32_t u = c.last + c.tb + 1;
        if ((int32_t)(u - t) < 0) t = u;
    }
    return t;
}

// The machine time of the next interrupt in this frame, as things stand.
uint32_t nextIrq(uint32_t frameEnd) {
    uint32_t t = frameEnd;
    if ((g_vic[0x1a] & 1) && rasterCompare() >= s_nextLine) {
        const uint32_t r = s_frameT0 + rasterCompare() * c_cyclesPerLine;
        if ((int32_t)(r - t) < 0) t = r;
    }
    return ciaNextIrq(s_cia1, t);
}

bool isBadLine(uint32_t line) {
    return s_denFrame && line >= 0x30 && line <= 0xf7 && (line & 7) == (g_vic[0x11] & 7u);
}

void lineStart(uint32_t line) {
    g_raster = line;
#ifdef C64_REF
    refLine(line);
#endif
    if (line == 0x30) s_denFrame = g_vic[0x11] & 0x10;
    if (line == rasterCompare()) s_vicIrq |= 1;
    if (line == s_spriteEvent) spriteEvent(line);
    if (isBadLine(line)) {
        s_badLine = line;
        s_segCyc -= c_badLineSteal;
        s_stats.badLines++;
        if (s_row < 24) {
            latchRow(++s_row);
            g_rowLine[s_row] = line;
            g_rowCount = s_row + 1;
        }
    }
}

// The next line from `from` whose start the scheduler has to stop at: a bad
// line, the raster compare line, the DEN latch line, a sprite starting or
// ending, or the end of the frame.
uint32_t nextEventLine(uint32_t from) {
#ifdef C64_REF
    return from;
#endif
    uint32_t e = c_linesPerFrame;
    if (from <= 0x30) e = 0x30;
    const uint32_t cmp = rasterCompare();
    if (cmp >= from && cmp < e) e = cmp;
    if (s_spriteEvent >= from && s_spriteEvent < e) e = s_spriteEvent;
    if (s_denFrame) {
        uint32_t l = from < 0x30 ? 0x30 : from;
        const uint32_t ys = g_vic[0x11] & 7u;
        l += (ys - l) & 7;
        if (l <= 0xf7 && l < e) e = l;
    }
    return e;
}

}  // namespace

void runFrame() {
    s_nextLine = 0;
    s_row = -1;
    s_badLine = c_linesPerFrame;
    g_rowCount = 0;
    g_spanCount = 1;
    g_spans[0].line = 0;
    g_spans[0].d011 = ~g_vic[0x11];
    markSpan(0);
    // A sprite still running at the end of the last frame goes on at line 0.
    g_spriteCount = s_collideFrom = g_shapeCount = 0;
    // In the order of their shapes, which move down over the ones that are done.
    for (uint32_t left = s_dmaMask; left;) {
        uint32_t i = 8;
        for (uint32_t k = 0; k < 8; k++) {
            if ((left & (1 << k)) && (i == 8 || s_sprite[k].shape < s_sprite[i].shape)) i = k;
        }
        left &= ~(1 << i);
        Sprite& s = s_sprite[i];
        s.line = 0;
        if (s.shape != g_shapeCount) g_shapes[g_shapeCount] = g_shapes[s.shape];
        s.shape = g_shapeCount++;
    }
    findSpriteEvent(0);
    const uint32_t frameEnd = s_frameT0 + c_linesPerFrame * c_cyclesPerLine;
    for (;;) {
        uint32_t t = now(g_cpu.cycles);
        while (s_nextLine < c_linesPerFrame && (int32_t)(t - (s_frameT0 + s_nextLine * c_cyclesPerLine)) >= 0) {
            lineStart(s_nextLine++);
            t = now(g_cpu.cycles);
        }
        if ((int32_t)(t - frameEnd) >= 0) break;
        // A timer that cannot interrupt is brought up to date when it is read.
        if (s_cia1.mask) ciaUpdate(s_cia1, t);
        if (s_cia2.mask) ciaUpdate(s_cia2, t);
        const bool nmi = (s_cia2.icr & s_cia2.mask) != 0;
        if (nmi && !s_nmiLine) {
            s_nmiLine = true;
            idle::leave(g_cpu);
            m6502::interrupt(g_cpu, 0xfffa);
            s_stats.nmis++;
            continue;
        }
        s_nmiLine = nmi;
        if (!g_cpu.i && irqLine()) {
            idle::leave(g_cpu);
            if (idle::s_wait) idle::s_wait--;
            m6502::interrupt(g_cpu, 0xfffe);
            s_stats.irqs++;
            continue;
        }
        s_plannedLine = nextEventLine(s_nextLine);
        uint32_t e = s_frameT0 + s_plannedLine * c_cyclesPerLine;
        e = ciaNextIrq(s_cia1, e);
        e = ciaNextIrq(s_cia2, e);
        int32_t budget = (int32_t)(cycleFor(e) - g_cpu.cycles);
        if (budget <= 0) budget = 1;
        if (!g_cpu.i && idle::run(g_cpu, budget, nextIrq(frameEnd) - t)) continue;
        const m6502::Stop why = g_core ? g_core(g_cpu, budget) : m6502::run<false, false, Bus>(g_cpu, budget);
        if (why == m6502::Stop::Trap || why == m6502::Stop::Illegal) {
            // JMP * or a branch to itself idles until the next event; an illegal
            // opcode jams the CPU the same way.
            if (why == m6502::Stop::Illegal) s_stats.illegal++;
            const uint32_t target = cycleFor(e);
            if ((int32_t)(target - g_cpu.cycles) > 0) g_cpu.cycles = target;
        }
    }
    idle::endFrame(g_cpu);
    spritesTo(0xff, c_linesPerFrame);
    if (s_collideUsed) {
        s_collideUsed--;
        collideSprites();
    }
    s_frameT0 = frameEnd;
    g_frame++;
}

void settle() {
    idle::settle(g_cpu);
    idle::forget();
}

void enableIdleSkip(bool on) {
    settle();
    idle::s_enabled = on;
}

const IdleStats& idleStats() { return idle::s_counts; }

// Where the program being loaded goes.
static uint32_t s_loadAt;

void loadPart(const uint8_t* data, uint32_t at, uint32_t size) {
    settle();
    for (uint32_t i = 0; i < size; i++, at++) {
        if (at == 0) {
            s_loadAt = data[i];
        } else if (at == 1) {
            s_loadAt |= data[i] << 8;
        } else {
            // A program that runs past the top of memory loses what does not fit.
            const uint32_t to = s_loadAt + at - 2;
            if (to <= 0xffff) *ramAt(to) = data[i];
        }
    }
}

uint32_t loaded(uint32_t size) {
    if (s_loadAt != 0x0801) return s_loadAt;
    const uint32_t end = (s_loadAt + size - 2) & 0xffff;
    // VARTAB, ARYTAB, STREND
    for (uint32_t z = 0x2d; z <= 0x31; z += 2) {
        g_view[z] = end & 0xff;
        g_view[z + 1] = end >> 8;
    }
    // The first line: a link, a line number, then SYS as one byte and the
    // address in digits, with or without a space or a parenthesis before it.
    uint32_t p = 0x0805;
    if (g_view[p++] != 0x9e) return 0;
    while (g_view[p] == ' ' || g_view[p] == '(') p++;
    uint32_t entry = 0;
    while (g_view[p] >= '0' && g_view[p] <= '9') entry = entry * 10 + g_view[p++] - '0';
    return entry & 0xffff;
}

uint32_t loadPrg(const uint8_t* prg, uint32_t len) {
    loadPart(prg, 0, len);
    return loaded(len);
}

void typeKeys(const char* s) {
    settle();
    uint32_t n = 0;
    while (s[n] && n < 10) {
        g_view[0x277 + n] = s[n];
        n++;
    }
    g_view[0xc6] = n;
}

const Stats& stats() { return s_stats; }

}  // namespace c64
