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

#include "common/hardware/counters.h"
#include "common/hardware/spu.h"
#include "common/kernel/events.h"
#include "common/syscalls/syscalls.h"
#include "psyqo/kernel.hh"
#include "psyqo/spu.hh"
#include "sid.hh"

// SPU voices 0 to 2 play the tones of the SID's voices, 3 to 5 their noise.

namespace {

// Emulation finishes a frame in a burst, so its slices wait here for a timer
// interrupt that plays one every quarter frame. A frame of the console and one of
// the C64 take the same time to within a part in a thousand; the timer runs a
// little slow, and a slice is skipped when more than two frames are waiting.
constexpr uint32_t c_queue = 16;
static_assert(c_queue % sid::c_slices == 0);
sid::Slice s_queue[c_queue];
volatile uint32_t s_head, s_tail;  // free running
sid::OutStats s_stats;

// 33868800 / 8 / (4 * 59.826), and a bit.
constexpr uint32_t c_period = 17700;

void tick() {
    uint32_t tail = s_tail;
    const uint32_t waiting = s_head - tail;
    if (waiting == 0) {
        s_stats.starved++;
        return;
    }
    if (waiting > 2 * sid::c_slices) {
        tail++;
        s_stats.skipped++;
    }
    const sid::Slice& s = s_queue[tail % c_queue];
    for (uint32_t n = 0; n < 3; n++) {
        const auto& v = s.voice[n];
        volatile SPUVoice& tone = SPU_VOICES[n];
        volatile SPUVoice& noise = SPU_VOICES[n + 3];
        tone.volumeLeft = v.toneVolume;
        tone.volumeRight = v.toneVolume;
        tone.sampleRepeatAddr = v.toneRepeat;
        tone.sampleRate = v.tonePitch;
        noise.volumeLeft = v.noiseVolume;
        noise.volumeRight = v.noiseVolume;
        noise.sampleRepeatAddr = v.noiseRepeat;
        noise.sampleRate = v.noisePitch;
    }
    s_tail = tail + 1;
}

}  // namespace

const sid::OutStats& sid::outStats() { return s_stats; }

void sid::start() {
    makeSamples([](uint32_t address, const uint8_t* data, uint32_t size) { psyqo::SPU::dmaWrite(address, data, size); });
    // Silent voices, going round the samples they were given.
    static Slice s_first[c_slices];
    update(s_first);
    for (uint32_t i = 0; i < 6; i++) {
        volatile SPUVoice& v = SPU_VOICES[i];
        const auto& f = s_first[0].voice[i % 3];
        v.volumeLeft = 0;
        v.volumeRight = 0;
        v.sampleRate = 0x1000;
        v.sampleStartAddr = i < 3 ? f.toneRepeat : f.noiseRepeat;
        v.adsrLo = 0x000f;  // straight to full level, and stay there
        v.adsrHi = 0x0000;
    }
    SPU_KEY_ON_LOW = 0x3f;
    SPU_KEY_ON_HIGH = 0;

    const uint32_t event = psyqo::Kernel::openEvent(0xf2000002, 2, EVENT_MODE_CALLBACK, []() { tick(); });
    syscall_enableEvent(event);
    COUNTERS[2].target = c_period;
    COUNTERS[2].mode = TM_CLK_DIV8 | TM_RESET_TARGET | TM_IRQ_TARGET | TM_IRQ_REPEAT;
    syscall_enableTimerIRQ(2);
    syscall_setTimerAutoAck(2, 1);
}

void sid::play() {
    const uint32_t head = s_head;
    // With the queue full the interrupt has stopped. The frame is dropped.
    static Slice s_dropped[c_slices];
    const bool room = head - s_tail <= c_queue - c_slices;
    update(room ? &s_queue[head % c_queue] : s_dropped);
    __asm__ volatile("" ::: "memory");
    if (room) s_head = head + c_slices;
}
