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

// A reference picture of what the VIC-II shows, one cycle and eight pixels at a
// time, written from Christian Bauer's description of the chip ("The MOS
// 6567/6569 video controller (VIC-II) and its application in the Commodore 64").
// It shares nothing with the PlayStation renderer: it follows the register
// writes and reads memory as the frame goes by, so the two can be compared.

#include "host/vicref.hh"

#include <string.h>

#include "c64/c64.hh"

using namespace c64;

namespace {

uint8_t s_reg[64];
uint8_t s_bank;
uint32_t s_line, s_cycle;  // the next cycle to run
uint8_t s_pix[vicref::c_height][vicref::c_width];
uint8_t s_done[vicref::c_height][vicref::c_width];

// Graphics.
bool s_den, s_display, s_mainBorder = true, s_vertBorder = true;
uint32_t s_vc, s_vcBase, s_rc, s_vmli;
uint8_t s_matrix[40], s_colorLine[40];
uint8_t s_shift, s_code, s_colorNow, s_pair;
uint32_t s_shiftPos;
bool s_loaded;  // the shift register has been loaded on this line
struct {
    uint8_t data, code, color;
    bool valid;
} s_next;

struct Sprite {
    bool dma, expand, has;
    uint32_t mc, mcBase;
    uint32_t data;
    int32_t pos;  // pixels shown so far on this line, or -1 before its X
} s_spr[8];
uint8_t s_ss, s_sb;

uint8_t mem(uint32_t a14) {
    const uint32_t base = s_bank << 14;
    if (!(base & 0x4000) && (a14 & 0x3000) == 0x1000) return g_chargen[a14 & 0x0fff];
    return ramByte(base | (a14 & 0x3fff));
}

bool badLine() { return s_den && s_line >= 0x30 && s_line <= 0xf7 && (s_line & 7) == (s_reg[0x11] & 7u); }

void pixel(int32_t x) {
    // Border unit.
    const bool csel = s_reg[0x16] & 8, rsel = s_reg[0x11] & 8;
    const uint32_t top = rsel ? 51 : 55, bottom = rsel ? 251 : 247;
    if (x == (csel ? 344 : 335)) s_mainBorder = true;
    if (x == (csel ? 24 : 31)) {
        if (s_line == bottom) s_vertBorder = true;
        if (s_line == top && (s_reg[0x11] & 0x10)) s_vertBorder = false;
        if (!s_vertBorder) s_mainBorder = false;
    }

    // Graphics sequencer.
    const int32_t gx = x - 24;
    if (gx >= 0 && (gx & 7) == (s_reg[0x16] & 7)) {
        s_shift = s_next.valid ? s_next.data : 0;
        s_code = s_next.code;
        s_colorNow = s_next.color;
        s_shiftPos = 0;
        s_loaded = true;
        s_next.valid = false;
    }
    const uint32_t mode = ((s_reg[0x11] >> 4) & 6) | ((s_reg[0x16] >> 4) & 1);
    const bool multi = (mode == 1 && (s_colorNow & 8)) || mode == 3 || (mode == 5 && (s_colorNow & 8)) || mode == 7;
    uint32_t v;
    if (multi) {
        if (!(s_shiftPos & 1)) s_pair = s_shift >> 6;
        v = s_pair;
    } else {
        v = (s_shift & 0x80) ? 3 : 0;
    }
    s_shift <<= 1;
    s_shiftPos++;
    const uint8_t bg = s_reg[0x21];
    uint8_t c = 0;
    switch (mode) {
        case 0:
            c = v ? s_colorNow : bg;
            break;
        case 1:
            if (multi) {
                c = v == 0 ? bg : v == 1 ? s_reg[0x22] : v == 2 ? s_reg[0x23] : s_colorNow & 7;
            } else {
                c = v ? s_colorNow & 7 : bg;
            }
            break;
        case 2:
            c = v ? s_code >> 4 : s_code;
            break;
        case 3:
            c = v == 0 ? bg : v == 1 ? s_code >> 4 : v == 2 ? s_code : s_colorNow;
            break;
        case 4:
            c = v ? s_colorNow : s_reg[0x21 + (s_code >> 6)];
            break;
        default:
            c = 0;
            break;
    }
    // XSCROLL leaves a gap at the left, taken to be background. The description
    // does not say what the modes with other background colours show there.
    if (s_vertBorder || !s_loaded) {
        v = 0;
        c = bg;
    }
    const bool fg = v >= 2;

    // Sprites.
    uint8_t opaque = 0, sc = 0;
    int32_t front = -1;
    for (int32_t i = 7; i >= 0; i--) {
        Sprite& s = s_spr[i];
        if (!s.has) continue;
        int32_t sx = s_reg[i * 2] | (((s_reg[0x10] >> i) & 1) << 8);
        if (sx >= 420) sx -= 512;
        if (s.pos < 0) {
            if (x != sx) continue;
            s.pos = 0;
        }
        const uint32_t p = (s_reg[0x1d] >> i) & 1 ? s.pos >> 1 : s.pos;
        s.pos++;
        if (p >= 24) continue;
        uint8_t col = 0;
        bool on;
        if ((s_reg[0x1c] >> i) & 1) {
            const uint32_t two = (s.data >> (22 - (p & ~1u))) & 3;
            on = two != 0;
            col = two == 1 ? s_reg[0x25] : two == 2 ? s_reg[0x27 + i] : s_reg[0x26];
        } else {
            on = (s.data >> (23 - p)) & 1;
            col = s_reg[0x27 + i];
        }
        if (!on) continue;
        opaque |= 1 << i;
        front = i;
        sc = col;
    }
    if (opaque & (opaque - 1)) s_ss |= opaque;
    if (fg) s_sb |= opaque;
    if (front >= 0 && !(((s_reg[0x1b] >> front) & 1) && fg)) c = sc;
    if (s_mainBorder) c = s_reg[0x20];

    int32_t y = s_line >= 31 ? (int32_t)s_line - 31 : s_line < 8 ? (int32_t)s_line + 232 : -1;
    if (y >= 0 && x >= 0 && x < (int32_t)vicref::c_width) s_pix[y][x] = c & 15;
}

void step() {
    const uint32_t c = s_cycle + 1;  // cycles count from 1 in the description
    if (c == 1) {
        if (s_line == 0) s_vcBase = 0;
        if (s_line == 0x30) s_den = false;
        for (auto& s : s_spr) s.pos = -1;
        s_next.valid = false;
        s_shift = 0;
        s_loaded = false;
    }
    if (s_line == 0x30 && (s_reg[0x11] & 0x10)) s_den = true;
    const bool bad = badLine();
    if (bad) s_display = true;
    if (c == 14) {
        s_vc = s_vcBase;
        s_vmli = 0;
        if (bad) s_rc = 0;
    }
    if (c == 16) {
        for (auto& s : s_spr) {
            if (s.dma && s.expand) s.mcBase += 3;
            if (s.mcBase == 63) s.dma = false;
        }
    }
    if (c >= 15 && c <= 54 && bad) {
        const uint32_t n = c - 15, vc = (s_vcBase + n) & 0x3ff;
        s_matrix[n] = mem(((s_reg[0x18] & 0xf0) << 6) | vc);
        s_colorLine[n] = g_color[vc] & 15;
    }
    // Cycle 16 covers X = 16 to 23. What it fetches shows in the next cycle.
    const int32_t x0 = ((int32_t)c - 16) * 8 + 16;
    for (int32_t x = x0; x < x0 + 8; x++) pixel(x);
    if (c >= 16 && c <= 55) {
        const bool ecm = s_reg[0x11] & 0x40, bmm = s_reg[0x11] & 0x20;
        uint32_t a;
        if (s_display) {
            const uint8_t code = s_matrix[s_vmli];
            if (bmm) {
                a = ((s_reg[0x18] & 8) << 10) | (s_vc << 3) | s_rc;
            } else {
                a = ((s_reg[0x18] & 0x0e) << 10) | (code << 3) | s_rc;
            }
            s_next.code = code;
            s_next.color = s_colorLine[s_vmli];
            s_vc = (s_vc + 1) & 0x3ff;
            s_vmli++;
        } else {
            a = 0x3fff;
            s_next.code = s_next.color = 0;
        }
        if (ecm) a &= 0x39ff;
        s_next.data = mem(a);
        s_next.valid = true;
    }
    if (c == 55) {
        for (uint32_t i = 0; i < 8; i++) {
            Sprite& s = s_spr[i];
            const bool ye = (s_reg[0x17] >> i) & 1;
            s.expand = ye ? !s.expand : true;
            if (((s_reg[0x15] >> i) & 1) && s_reg[i * 2 + 1] == (s_line & 0xff) && !s.dma) {
                s.dma = true;
                s.mcBase = 0;
                s.expand = !ye;
            }
        }
    }
    if (c == 58) {
        if (s_rc == 7) {
            s_vcBase = s_vc;
            if (!bad) s_display = false;
        }
        if (s_display) s_rc = (s_rc + 1) & 7;
    }
    if (c == 63) {
        const bool rsel = s_reg[0x11] & 8;
        if (s_line == (rsel ? 251u : 247u)) s_vertBorder = true;
        if (s_line == (rsel ? 51u : 55u) && (s_reg[0x11] & 0x10)) s_vertBorder = false;
    }
    if (c == 65) {
        for (uint32_t i = 0; i < 8; i++) {
            Sprite& s = s_spr[i];
            s.has = s.dma;
            if (!s.dma) continue;
            const uint32_t at = mem(((s_reg[0x18] & 0xf0) << 6) + 0x3f8 + i) << 6;
            s.data = (mem(at + s.mcBase) << 16) | (mem(at + s.mcBase + 1) << 8) | mem(at + s.mcBase + 2);
        }
        s_cycle = 0;
        if (++s_line == c_linesPerFrame) {
            s_line = 0;
            memcpy(s_done, s_pix, sizeof(s_done));
        }
        return;
    }
    s_cycle++;
}

// Run up to and including the given cycle.
void advance(uint32_t line, uint32_t cycle) {
    while (s_line < line || (s_line == line && s_cycle <= cycle)) {
        const uint32_t was = s_line;
        step();
        if (s_line < was) return;
    }
}

}  // namespace

const uint8_t* vicref::picture() { return &s_done[0][0]; }
uint32_t vicref::s_collisionReads, vicref::s_collisionDiffs;

void c64::refLine(uint32_t line) {
    // Catch up with everything before this line.
    if (line == 0) {
        while (s_line != 0) step();
        return;
    }
    advance(line - 1, 64);
}

void c64::refWrite(uint32_t line, uint32_t cycle, uint32_t reg, uint8_t v) {
    advance(line, cycle);
    if (reg < 0x2f && reg != 0x1e && reg != 0x1f) s_reg[reg] = v;
}

void c64::refMemory(uint32_t line, uint32_t cycle) {
    // The end of the frame is refLine(0)'s to process.
    if (line == c64::c_linesPerFrame - 1 && cycle >= 63) cycle = 62;
    advance(line, cycle);
}

void c64::refBank(uint32_t line, uint32_t cycle, uint8_t bank) {
    if (bank == s_bank) return;
    advance(line, cycle);
    s_bank = bank;
}

void c64::refCollision(uint32_t line, uint32_t cycle, uint32_t reg, uint8_t got) {
    advance(line, cycle);
    uint8_t& mine = reg == 0x1e ? s_ss : s_sb;
    vicref::s_collisionReads++;
    if (reg == 0x1e && got != mine) vicref::s_collisionDiffs++;
    mine = 0;
}
