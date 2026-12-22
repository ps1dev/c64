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

#include <stdint.h>

// The SID on the SPU. The machine logs the register writes of a guest frame;
// update() turns them into c_slices sets of SPU settings, spread evenly over
// the frame. Each SID voice has two SPU voices that never stop: one loops a
// single cycle of a triangle, sawtooth or pulse, the other loops noise. Pulse
// width, waveform and octave change through the repeat address, so they take
// effect between two cycles. The envelopes are worked out here, exactly, and
// reach the SPU as volumes.
//
// Not done: ring modulation, hard sync, combined waveforms (the pulse is played
// alone) and the filter.

namespace sid {

static constexpr uint32_t c_slices = 4;

// The write log. When it is full, writes go on changing the registers and their
// last values take effect at the end of the frame.
struct Write {
    uint16_t cycle;  // machine cycle within the frame
    uint8_t reg, value;
};
static constexpr uint32_t c_maxWrites = 256;
extern Write g_writes[c_maxWrites];
extern uint32_t g_writeCount;
extern uint8_t g_regs[32];

static inline void write(uint32_t cycle, uint32_t reg, uint8_t v) {
    g_regs[reg] = v;
    if (g_writeCount < c_maxWrites) g_writes[g_writeCount++] = {uint16_t(cycle), uint8_t(reg), v};
}

struct Slice {
    struct {
        uint16_t tonePitch, toneVolume, toneRepeat;
        uint16_t noisePitch, noiseVolume, noiseRepeat;
    } voice[3];
};

void reset();
// The envelope level of a voice, as ENV3 shows it.
uint32_t envelope(uint32_t voice);
// Consumes the log of one guest frame.
void update(Slice out[c_slices]);

// Sound RAM contents, made piece by piece: calls put(address, data, size) with
// 4-byte aligned data.
void makeSamples(void (*put)(uint32_t address, const uint8_t* data, uint32_t size));

#ifndef C64_HOST_ONLY
// The PlayStation side, sidout.cpp.
void start();
void play();  // once per guest frame
struct OutStats {
    uint32_t starved, skipped;
};
const OutStats& outStats();
#ifdef C64_SAMPLE
void sampled(bool keep);  // after each frame: keep this frame's samples if it was slow
void printSamples();      // dump the kept slow-frame samples with the report
#endif
#endif

}  // namespace sid
