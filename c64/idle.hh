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

// Draws a recorded VIC-II frame with the PlayStation's GPU.

#pragma once

// Skips programs that wait. Games keep their work in interrupts and leave the
// main program in a loop that looks at a few variables until one changes. When
// one trip round such a loop, watched instruction by instruction, ends in exactly
// the state it began in (registers and every byte it touched) then so will every
// later one, until an interrupt runs. The clock is then moved to the next event
// by arithmetic, and the instructions of the last, partial trip are only run when
// an interrupt is about to see their effect. After the interrupt the loop goes on
// as before if everything it touches is as it was.
//
// Part of c64.cpp, the only file that includes it.

#include "../m6502bench/m6502.hh"
#include "c64.hh"

namespace idle {

static constexpr uint32_t c_maxSteps = 512, c_maxBytes = 96, c_maxWords = 192, c_maxTrip = 2400;

enum Phase : uint8_t {
    None,
    Trial,  // watching a trip
    Known,  // the CPU is on a known loop, its state possibly behind the clock
    Away,   // an interrupt has left a known loop
};
static Phase s_phase = None;
static bool s_enabled = true;

static m6502::State s_head;             // Trial: where the trip began. Away: where the loop was left.
static uint16_t s_offset[c_maxSteps];   // cycles from the start of the trip to each instruction
static uint32_t s_steps, s_period;
static uint32_t s_real, s_at;           // Known: the instruction the state is at, and the clock is at
static uint32_t s_wait, s_backoff = 1;  // interrupts to let pass before trying again

// What the trip touches: data by the byte, code by the word.
static uint32_t s_byteCount, s_wordCount;
static uint16_t s_byte[c_maxBytes], s_word[c_maxWords];
static uint8_t s_byteValue[c_maxBytes];
static uint32_t s_wordValue[c_maxWords];
static uint32_t s_seenByte[2048], s_seenWord[512];

static c64::IdleStats s_counts;

static inline uint32_t codeWord(uint32_t w) { return reinterpret_cast<const uint32_t*>(c64::g_view)[w]; }

static void clearSets() {
    for (uint32_t i = 0; i < s_byteCount; i++) s_seenByte[s_byte[i] >> 5] = 0;
    for (uint32_t i = 0; i < s_wordCount; i++) s_seenWord[s_word[i] >> 5] = 0;
    s_byteCount = s_wordCount = 0;
}

static inline bool touch(uint32_t a) {
    uint32_t& seen = s_seenByte[a >> 5];
    const uint32_t bit = 1u << (a & 31);
    if (seen & bit) return true;
    if (s_byteCount == c_maxBytes) return false;
    seen |= bit;
    s_byteValue[s_byteCount] = c64::g_view[a];
    s_byte[s_byteCount++] = a;
    return true;
}

static inline bool touchCode(uint32_t w) {
    uint32_t& seen = s_seenWord[w >> 5];
    const uint32_t bit = 1u << (w & 31);
    if (seen & bit) return true;
    if (s_wordCount == c_maxWords) return false;
    seen |= bit;
    s_word[s_wordCount++] = w;
    return true;
}

static inline bool sameRegisters(const m6502::State& a, const m6502::State& b) {
    return a.pc == b.pc && a.a == b.a && a.x == b.x && a.y == b.y && a.s == b.s && a.c == b.c && a.v == b.v && a.d == b.d &&
           a.i == b.i && ((a.n ^ b.n) & 0x80) == 0 && (a.nz == 0) == (b.nz == 0);
}

static bool sameBytes() {
    for (uint32_t i = 0; i < s_byteCount; i++) {
        if (c64::g_view[s_byte[i]] != s_byteValue[i]) return false;
    }
    return true;
}

// Notes what the next instruction touches. False when it is one a waiting loop
// does not have, or when it goes anywhere but plain memory.
static bool look(const m6502::State& st) {
    const uint8_t* mem = c64::g_view;
    const uint32_t pc = st.pc, op = mem[pc];
    const uint32_t p1 = mem[(pc + 1) & 0xffff], p2 = mem[(pc + 2) & 0xffff], stack = 0x100;
    if (!touchCode(pc >> 2) || !touchCode(((pc + 2) & 0xffff) >> 2)) return false;
    if ((op & 3) == 3) return false;
    uint32_t ea;
    switch (op & 0x1f) {
        case 0x00:
            if (op == 0x20) return touch(stack + st.s) && touch(stack + ((st.s - 1) & 0xff));
            if (op == 0x60) return touch(stack + ((st.s + 1) & 0xff)) && touch(stack + ((st.s + 2) & 0xff));
            return op >= 0xa0;
        case 0x02:
            return op == 0xa2;
        case 0x01:
        case 0x11: {
            const uint32_t zp = (op & 0x10) ? p1 : (p1 + st.x) & 0xff, next = (zp + 1) & 0xff;
            if (!touch(zp) || !touch(next)) return false;
            ea = mem[zp] | (mem[next] << 8);
            if (op & 0x10) ea = (ea + st.y) & 0xffff;
            break;
        }
        case 0x04:
        case 0x05:
        case 0x06:
            return touch(p1);
        case 0x14:
        case 0x15:
        case 0x16:
            return touch((p1 + ((op & 0xdf) == 0x96 ? st.y : st.x)) & 0xff);
        case 0x08:
            if (op == 0x48 || op == 0x08) return touch(stack + st.s);
            if (op == 0x68) return touch(stack + ((st.s + 1) & 0xff));
            return op != 0x28;
        case 0x09:
        case 0x0a:
        case 0x10:
        case 0x1a:
            return true;
        case 0x18:
            return op != 0x58 && op != 0x78;
        case 0x0c:
        case 0x0d:
        case 0x0e:
            if (op == 0x4c) return true;
            if (op == 0x6c) return false;
            ea = p1 | (p2 << 8);
            break;
        case 0x19:
        case 0x1c:
        case 0x1d:
        case 0x1e:
            ea = ((p1 | (p2 << 8)) + ((op & 0x1f) == 0x19 || op == 0xbe ? st.y : st.x)) & 0xffff;
            break;
        default:
            return false;
    }
    if (c64::Bus::plain(ea)) {
        // STA, STX, STY and everything that reads and writes. The VIC-II would
        // see old values of what is written behind the clock.
        const bool writes = (op & 0xe0) == 0x80 || ((op & 3) == 2 && (op & 0xe0) != 0xa0);
        if (writes && ((ea ^ c64::vicBase()) & 0xc000) == 0) return false;
        return touch(ea);
    }
    // Reading ROM is as good, it does not change.
    return (op & 0xe0) == 0xa0 && (ea >> 12) != 0xd && ea >= 0xa000 && touch(ea);
}

static void forget() {
    clearSets();
    s_phase = None;
}

static void fail() {
    forget();
    s_wait = s_backoff;
    if (s_backoff < 64) s_backoff *= 2;
}

// Runs up to budget cycles of a trip, without passing an event.
static void trial(m6502::State& st, uint32_t budget) {
    if (s_phase == None) {
        clearSets();
        s_head = st;
        s_steps = 0;
        s_phase = Trial;
        s_counts.trials++;
    }
    const uint32_t from = st.cycles;
    while (st.cycles - from < budget) {
        const uint32_t trip = st.cycles - s_head.cycles;
        if (s_steps == c_maxSteps || trip > c_maxTrip || !look(st)) {
            fail();
            return;
        }
        s_offset[s_steps++] = trip;
        const m6502::Stop why = m6502::run<false, false, c64::Bus>(st, 1);
        if (why != m6502::Stop::Budget) {
            fail();
            return;
        }
        if (st.pc == s_head.pc && sameRegisters(st, s_head) && sameBytes()) {
            s_period = st.cycles - s_head.cycles;
            s_real = s_at = 0;
            s_phase = Known;
            s_backoff = 1;
            s_counts.found++;
            return;
        }
    }
}

// Moves the clock to the first instruction at least budget cycles on.
static void skip(m6502::State& st, uint32_t budget) {
    uint32_t to = s_offset[s_at] + budget;
    uint32_t trips = 0;
    if (to >= s_period) {
        trips = to / s_period;
        to %= s_period;
    }
    uint32_t lo = 0, hi = s_steps;
    while (lo < hi) {
        const uint32_t mid = (lo + hi) / 2;
        if (s_offset[mid] < to) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    const uint32_t offset = lo == s_steps ? s_period : s_offset[lo];
    const uint32_t passed = trips * s_period + offset - s_offset[s_at];
    st.cycles += passed;
    s_counts.skipped += passed;
    s_at = lo == s_steps ? 0 : lo;
}

// Brings the state up to the clock.
static void settle(m6502::State& st) {
    if (s_phase != Known || s_real == s_at) return;
    const uint32_t clock = st.cycles;
    const uint32_t cycles = (s_at > s_real ? s_offset[s_at] : s_period + s_offset[s_at]) - s_offset[s_real];
    if (c64::g_core) {
        const uint32_t end = clock + cycles;
        while ((int32_t)(end - st.cycles) > 0) c64::g_core(st, end - st.cycles);
    } else {
        m6502::run<false, false, c64::Bus>(st, cycles);
    }
    st.cycles = clock;
    s_real = s_at;
}

// An interrupt is about to be taken.
static void leave(m6502::State& st) {
    if (s_phase == Trial) forget();
    if (s_phase != Known) return;
    settle(st);
    for (uint32_t i = 0; i < s_byteCount; i++) s_byteValue[i] = c64::g_view[s_byte[i]];
    for (uint32_t i = 0; i < s_wordCount; i++) s_wordValue[i] = codeWord(s_word[i]);
    s_head = st;
    s_phase = Away;
}

static bool resume(const m6502::State& st) {
    if (!sameRegisters(st, s_head)) return false;
    for (uint32_t i = 0; i < s_byteCount; i++) {
        const uint32_t a = s_byte[i];
        if (c64::g_view[a] == s_byteValue[i]) continue;
        // The interrupt used the stack below the pointer. A loop only finds its
        // own values there again after a JSR or a push has put them back.
        if ((a >> 8) == 1 && (a & 0xff) <= st.s) continue;
        return false;
    }
    for (uint32_t i = 0; i < s_wordCount; i++) {
        if (codeWord(s_word[i]) != s_wordValue[i]) return false;
    }
    s_phase = Known;
    s_counts.resumed++;
    return true;
}

// Called instead of the core when interrupts are on. False when the core has to
// run after all.
static bool run(m6502::State& st, uint32_t budget) {
    if (s_phase == Away) {
        if (!resume(st)) forget();
    }
    if (s_phase == None) {
        if (!s_enabled) return false;
        if (s_wait) return false;
    }
    if (s_phase == Known) {
        skip(st, budget);
    } else {
        trial(st, budget);
    }
    return true;
}

}  // namespace idle
