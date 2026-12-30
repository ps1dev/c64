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

#include "m6502bench/m6502.hh"
#include "c64/c64.hh"

namespace idle {

static constexpr uint32_t c_worthwhile = 3000;
static constexpr uint32_t c_maxSteps = 512, c_maxBytes = 96, c_maxWords = 192, c_maxTrip = 1200;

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

static uint32_t s_trialFrame, s_trialCount;  // the frame of the last trial, and how many it has had

// The first four registers of CIA 1 are ports, which a loop may write and read
// as long as it leaves them as they were. What they read only changes with the
// joysticks and keys, between two frames. c64.cpp has these three.
static uint8_t portRead(uint32_t reg);
static void portWrite(uint32_t reg, uint8_t v);
static uint32_t ports();
static bool s_usesPorts;
static uint32_t s_headPorts;

struct Inputs {
    uint32_t keys[2], joys;
    bool operator==(const Inputs& o) const { return keys[0] == o.keys[0] && keys[1] == o.keys[1] && joys == o.joys; }
};
static Inputs s_inputs;

static Inputs inputs() {
    const uint32_t* const keys = reinterpret_cast<const uint32_t*>(c64::g_keys);
    return {{keys[0], keys[1]}, c64::g_joy[0] | (uint32_t)c64::g_joy[1] << 8};
}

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

static void forget() {
    clearSets();
    s_phase = None;
}

static void fail() {
    forget();
    s_wait = s_backoff;
    if (s_backoff < 64) s_backoff *= 2;
}

// Runs up to budget cycles of a trip, without passing an event, and notes what
// it touches. This is a small interpreter of its own, for the instructions that
// waiting loops are made of; anything else, and any access that is not to plain
// memory, ends the trial with the CPU in front of that instruction.
static void trial(m6502::State& st, uint32_t budget) {
    if (s_phase == None) {
        clearSets();
        s_head = st;
        s_usesPorts = false;
        s_headPorts = ports();
        s_inputs = inputs();
        s_steps = 0;
        s_phase = Trial;
        s_counts.trials++;
    }
    uint8_t* const mem = c64::g_view;
    const uint32_t bank = c64::vicBase() >> 14, slow = c64::g_slowMap, head = s_head.pc;
    const uint32_t start = st.cycles - s_head.cycles, end = start + budget;
    uint32_t trip = start, pc = st.pc, a = st.a, x = st.x, y = st.y, s = st.s, c = st.c, v = st.v, n = st.n, nz = st.nz;
    bool good = !st.d, found = false;
    uint8_t port = 0;
    while (good && trip < end) {
        const uint32_t op = mem[pc], p1 = mem[(pc + 1) & 0xffff];
        if (s_steps == c_maxSteps || trip > c_maxTrip || pc > 0xfffc || !touchCode(pc >> 2) || !touchCode((pc + 2) >> 2)) {
            good = false;
            break;
        }
        uint32_t cycles = m6502::c_cycles[op], next = pc + 2, ea = p1;
        const uint32_t group = op & 3, what = op >> 5;
        bool io = false;
        // Where the operand is. 0x10000 stands for the accumulator.
        switch (op & 0x1f) {
            case 0x00:
                if (op < 0xa0) {
                    if (op == 0x20) {
                        const uint32_t second = (s - 1) & 0xff;
                        if (!touch(0x100 + s) || !touch(0x100 + second)) break;
                        const uint32_t to = p1 | (mem[pc + 2] << 8);
                        mem[0x100 + s] = (pc + 2) >> 8;
                        mem[0x100 + second] = pc + 2;
                        s = (s - 2) & 0xff;
                        next = to;
                    } else if (op == 0x60) {
                        const uint32_t lo = 0x100 + ((s + 1) & 0xff), hi = 0x100 + ((s + 2) & 0xff);
                        if (!touch(lo) || !touch(hi)) break;
                        next = ((mem[lo] | (mem[hi] << 8)) + 1) & 0xffff;
                        s = (s + 2) & 0xff;
                    } else {
                        break;
                    }
                    goto done;
                }
                [[fallthrough]];
            case 0x02:
                if (op != 0xa2 && op != 0xa0 && op != 0xc0 && op != 0xe0) break;
                [[fallthrough]];
            case 0x09:
                if (op == 0x89) break;
                ea = pc + 1;
                goto execute;
            case 0x01:
                ea = (p1 + x) & 0xff;
                if (!touch(ea) || !touch((ea + 1) & 0xff)) break;
                ea = mem[ea] | (mem[(ea + 1) & 0xff] << 8);
                goto check;
            case 0x11: {
                if (!touch(p1) || !touch((p1 + 1) & 0xff)) break;
                const uint32_t base = mem[p1] | (mem[(p1 + 1) & 0xff] << 8);
                ea = (base + y) & 0xffff;
                if (what != 4) cycles += ((base ^ ea) >> 8) & 1;
                goto check;
            }
            case 0x04:
                if (op == 0x04 || op == 0x44 || op == 0x64) break;
                [[fallthrough]];
            case 0x05:
            case 0x06:
                // The CPU port is for the core.
                if (ea < 2 || !touch(ea)) break;
                goto execute;
            case 0x14:
                if (op != 0x94 && op != 0xb4) break;
                [[fallthrough]];
            case 0x15:
            case 0x16:
                ea = (p1 + ((op & 0xdf) == 0x96 ? y : x)) & 0xff;
                if (ea < 2 || !touch(ea)) break;
                goto execute;
            case 0x08:
                next = pc + 1;
                switch (op) {
                    case 0x48:
                        if (!touch(0x100 + s)) goto refuse;
                        mem[0x100 + s] = a;
                        s = (s - 1) & 0xff;
                        goto done;
                    case 0x68:
                        s = (s + 1) & 0xff;
                        if (!touch(0x100 + s)) {
                            s = (s - 1) & 0xff;
                            goto refuse;
                        }
                        a = n = nz = mem[0x100 + s];
                        goto done;
                    case 0x88:
                        y = n = nz = (y - 1) & 0xff;
                        goto done;
                    case 0xa8:
                        y = n = nz = a;
                        goto done;
                    case 0xc8:
                        y = n = nz = (y + 1) & 0xff;
                        goto done;
                    case 0xe8:
                        x = n = nz = (x + 1) & 0xff;
                        goto done;
                }
                break;
            case 0x18:
                next = pc + 1;
                switch (op) {
                    case 0x18:
                        c = 0;
                        goto done;
                    case 0x38:
                        c = 1;
                        goto done;
                    case 0x98:
                        a = n = nz = y;
                        goto done;
                    case 0xb8:
                        v = 0;
                        goto done;
                }
                break;
            case 0x0a:
                next = pc + 1;
                switch (op) {
                    case 0x8a:
                        a = n = nz = x;
                        goto done;
                    case 0xaa:
                        x = n = nz = a;
                        goto done;
                    case 0xca:
                        x = n = nz = (x - 1) & 0xff;
                        goto done;
                    case 0xea:
                        goto done;
                }
                ea = 0x10000;
                goto execute;
            case 0x10: {
                const bool taken = (what < 2   ? (n >> 7) & 1
                                    : what < 4 ? v
                                    : what < 6 ? c
                                               : (uint32_t)(nz == 0)) == (what & 1);
                if (taken) {
                    const uint32_t to = (next + (int8_t)p1) & 0xffff;
                    cycles += 1 + (((next ^ to) >> 8) & 1);
                    next = to;
                }
                goto done;
            }
            case 0x0c:
                if (op == 0x4c) {
                    next = p1 | (mem[pc + 2] << 8);
                    goto done;
                }
                if (op == 0x0c || op == 0x6c) break;
                [[fallthrough]];
            case 0x0d:
            case 0x0e:
                next = pc + 3;
                ea = p1 | (mem[pc + 2] << 8);
                goto check;
            case 0x19:
                if (0) {
                    case 0x1c:
                        if (op != 0xbc) break;
                        [[fallthrough]];
                    case 0x1d:
                    case 0x1e:
                        if (op == 0x9e) break;
                }
                {
                    next = pc + 3;
                    const uint32_t base = p1 | (mem[pc + 2] << 8);
                    ea = (base + ((op & 0x1f) == 0x19 || op == 0xbe ? y : x)) & 0xffff;
                    if (group != 2 ? what != 4 : what == 5) cycles += ((base ^ ea) >> 8) & 1;
                }
                goto check;
        }
    refuse:
        good = false;
        break;

    check : {
        // resume() counts on the stack only being used as one.
        if ((ea >> 8) == 1) goto refuse;
        // The VIC-II would see old values of what is written behind the clock.
        // Reading ROM is as good as RAM, it does not change.
        const bool writes = group == 1 ? what == 4 : group == 2 ? what != 5 : what == 4;
        if ((ea & 0xfffc) == 0xdc00 && c64::g_ioMapped) {
            // Not for an instruction that both reads and writes.
            if (group == 2 && what != 4 && what != 5) goto refuse;
            io = s_usesPorts = true;
            if (!writes) port = portRead(ea & 3);
            goto execute;
        }
        if (ea < 2 || ((slow >> (ea >> 12)) & 1)) {
            if (writes || ea < 0xa000 || (ea >> 12) == 0xd) goto refuse;
        }
        if (writes && (ea >> 14) == bank) goto refuse;
        // A write to translated code is for the recompiler to see.
        if (writes && st.codeBits && ((st.codeBits[ea >> 3] >> (ea & 7)) & 1)) goto refuse;
        if (!touch(ea)) goto refuse;
    }
    execute: {
        uint8_t* const at = io ? &port : mem + ea;
        if (group == 1) {
            const uint32_t m = *at;
            switch (what) {
                case 0:
                    a = n = nz = a | m;
                    break;
                case 1:
                    a = n = nz = a & m;
                    break;
                case 2:
                    a = n = nz = a ^ m;
                    break;
                case 3: {
                    const uint32_t r = a + m + c;
                    v = ((~(a ^ m) & (a ^ r)) >> 7) & 1;
                    c = r >> 8;
                    a = n = nz = r & 0xff;
                    break;
                }
                case 4:
                    *at = a;
                    break;
                case 5:
                    a = n = nz = m;
                    break;
                case 6:
                    c = a >= m;
                    n = nz = (a - m) & 0xff;
                    break;
                case 7: {
                    const uint32_t r = a - m - (c ^ 1);
                    v = (((a ^ m) & (a ^ r)) >> 7) & 1;
                    c = (r >> 8) ? 0 : 1;
                    a = n = nz = r & 0xff;
                    break;
                }
            }
        } else if (group == 2) {
            if (what == 4) {
                *at = x;
            } else if (what == 5) {
                x = n = nz = *at;
            } else {
                uint32_t m = ea == 0x10000 ? a : *at;
                const uint32_t old = c;
                switch (what) {
                    case 0:
                        c = m >> 7;
                        m = m << 1;
                        break;
                    case 1:
                        c = m >> 7;
                        m = m << 1 | old;
                        break;
                    case 2:
                        c = m & 1;
                        m = m >> 1;
                        break;
                    case 3:
                        c = m & 1;
                        m = m >> 1 | old << 7;
                        break;
                    case 6:
                        m--;
                        break;
                    case 7:
                        m++;
                        break;
                }
                n = nz = m & 0xff;
                if (ea == 0x10000) {
                    a = n;
                } else {
                    *at = n;
                }
            }
        } else {
            const uint32_t m = *at;
            switch (what) {
                case 1:
                    v = (m >> 6) & 1;
                    n = m;
                    nz = a & m;
                    break;
                case 4:
                    *at = y;
                    break;
                case 5:
                    y = n = nz = m;
                    break;
                case 6:
                case 7: {
                    const uint32_t r = what == 6 ? y : x;
                    c = r >= m;
                    n = nz = (r - m) & 0xff;
                    break;
                }
            }
        }
        if (io && (what == 4)) portWrite(ea & 3, port);
    }
    done:
        s_offset[s_steps++] = trip;
        trip += cycles;
        pc = next;
        if (pc == head && a == s_head.a && x == s_head.x && y == s_head.y && s == s_head.s && c == s_head.c && v == s_head.v &&
            ((n ^ s_head.n) & 0x80) == 0 && (nz == 0) == (s_head.nz == 0) && sameBytes() &&
            (!s_usesPorts || ports() == s_headPorts)) {
            found = true;
            break;
        }
    }
    st.pc = pc;
    st.a = a;
    st.x = x;
    st.y = y;
    st.s = s;
    st.c = c;
    st.v = v;
    st.n = n;
    st.nz = nz;
    st.cycles = s_head.cycles + trip;
    if (found) {
        s_period = trip;
        s_real = s_at = 0;
        s_phase = Known;
        s_backoff = 1;
        s_counts.found++;
    } else if (!good) {
        fail();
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
    s_headPorts = ports();
    s_head = st;
    s_phase = Away;
}

static bool resume(const m6502::State& st) {
    if (!sameRegisters(st, s_head)) return false;
    if (s_usesPorts && (ports() != s_headPorts || !(inputs() == s_inputs))) return false;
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

// The joysticks and keys may change before the next frame.
static void endFrame(m6502::State& st) {
    if (s_usesPorts && s_phase == Known) settle(st);
}

// Called instead of the core when interrupts are on. False when the core has to
// run after all. quiet is the time until an interrupt is due.
static bool run(m6502::State& st, uint32_t budget, uint32_t quiet) {
    if (s_phase == Away) {
        if (!resume(st)) forget();
    }
    if (s_usesPorts && s_phase != None && !(inputs() == s_inputs)) forget();
    if (s_phase == None) {
        if (!s_enabled) return false;
        if (s_wait) return false;
        // Watching a trip costs about what running this many cycles does, and what
        // it finds is often of no use after an interrupt.
        if (quiet < c_worthwhile || (s_trialFrame == c64::g_frame && s_trialCount >= 2)) return false;
        if (s_trialFrame != c64::g_frame) s_trialCount = 0;
        s_trialFrame = c64::g_frame;
        s_trialCount++;
    }
    if (s_phase == Known) {
        skip(st, budget);
    } else {
        trial(st, budget);
    }
    return true;
}

}  // namespace idle
