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
#include "common/hardware/dma.h"
#include "common/hardware/spu.h"
#include "common/kernel/events.h"
#include "common/syscalls/syscalls.h"
#include "psyqo/kernel.hh"
#include "psyqo/spu.hh"
#include "sid.hh"
#ifdef C64_SAMPLE
#include "c64.hh"
#endif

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

#ifdef C64_SAMPLE
// Where the program is, sampled 32 times a frame. The addresses are 32 bytes
// apart and the counts go to the TTY from time to time.
constexpr uint32_t c_sampleRate = 8;
uint16_t s_samples[4096];
uint32_t s_sampled, s_elsewhere;
constexpr uint32_t c_ring = 6000;
uint32_t s_code[c_ring], s_codes;  // samples in RAM past the text, for blocks
void sample() {
    const uint32_t pc = *reinterpret_cast<uint32_t*>(**reinterpret_cast<uint32_t**>(0x108) + 8 + 32 * 4);
    const uint32_t at = ((pc & 0x1fffff) - 0x10000) / 32;
    s_sampled++;
    if (at < 4096) {
        s_samples[at]++;
    } else {
        s_elsewhere++;
        if (s_codes < c_ring && (pc & 0x1fffff) < 0x1fff00 && (s_sampled & 3) == 0) s_code[s_codes++] = pc & 0x1fffff;
    }
}
#else
constexpr uint32_t c_sampleRate = 1;
#endif

void tick() {
#ifdef C64_SAMPLE
    sample();
    static uint32_t s_turn;
    if (++s_turn % c_sampleRate) return;
#endif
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

alignas(4) uint8_t s_piece[8192];
uint32_t s_pieceAt, s_filled;
void sendPiece() {
    psyqo::SPU::dmaWrite(s_pieceAt, s_piece, s_filled);
    s_filled = 0;
}

#ifdef C64_SOUNDCHECK
// Reads sound RAM back and says what is not what was put there, then plays the
// pulses on voice 1 and shows what the SPU captured of them.
void readBack(uint32_t address, void* to, uint32_t size) {
    SPU_CTRL &= ~0x30;
    while (SPU_STATUS & 0x30);
    SPU_RAM_DTA = address / 8;
    SPU_CTRL |= 0x30;
    while ((SPU_STATUS & 0x30) != 0x30);
    SBUS_DEV4_CTRL = (SBUS_DEV4_CTRL & ~0x0f000000) | 0x02000000;
    DMA_CTRL[DMA_SPU].MADR = reinterpret_cast<uint32_t>(to);
    DMA_CTRL[DMA_SPU].BCR = (size / 16 << 16) | 4;
    DMA_CTRL[DMA_SPU].CHCR = 0x01000200;
    while (DMA_CTRL[DMA_SPU].CHCR & 0x01000000) __asm__ volatile("");
    SPU_CTRL &= ~0x30;
}

uint32_t s_pieces, s_bad;
void soundCheck() {
    sid::makeSamples([](uint32_t address, const uint8_t* data, uint32_t size) {
        alignas(4) static uint8_t s_got[512];
        readBack(address, s_got, size);
        s_pieces++;
        if (__builtin_memcmp(s_got, data, size) == 0) return;
        if (s_bad++ < 6) {
            ramsyscall_printf("C64 sound RAM %05x+%u: %08x %08x, expected %08x %08x\n", address, size, *(uint32_t*)s_got,
                              *(uint32_t*)(s_got + 4), *(const uint32_t*)data, *(const uint32_t*)(data + 4));
        }
    });
    ramsyscall_printf("C64 sound RAM: %u pieces, %u bad\n", s_pieces, s_bad);
    alignas(4) static int16_t s_wave[512];
    for (uint32_t k = 0; k < 6; k++) {
        const uint32_t at = 0x1010 + (((1 << k) - 1) * 131 + (66 << k)) * 16;
        volatile SPUVoice& v = SPU_VOICES[1];
        v.volumeLeft = v.volumeRight = 0x1000;
        v.sampleRate = 0x1000;
        for (uint32_t pass = 0; pass < 2; pass++) {
            if (pass) {
                v.sampleStartAddr = at >> 3;
                SPU_KEY_ON_LOW = 2;
            }
            v.sampleRepeatAddr = at >> 3;
            for (uint32_t w = 0; w < 400000; w++) {
                __asm__ volatile("");
                if (pass && !(w & 1023)) v.sampleRepeatAddr = at >> 3;
            }
            readBack(0x800, s_wave, 1024);
            int32_t lo = 0, hi = 0, edges = 0;
            for (uint32_t i = 0; i < 512; i++) {
                if (s_wave[i] < lo) lo = s_wave[i];
                if (s_wave[i] > hi) hi = s_wave[i];
                if (i && (s_wave[i] < 0) != (s_wave[i - 1] < 0)) edges++;
            }
            ramsyscall_printf("C64 pulse octave %u%s: %d to %d, %u edges, volume %04x repeat %04x\n", k,
                              pass ? " keyed" : "", lo, hi, edges, v.currentVolume, v.sampleRepeatAddr);
        }
    }
}
#endif

}  // namespace

const sid::OutStats& sid::outStats() { return s_stats; }

void sid::start() {
    // The end of a transfer takes long to be sure of, so there are few of them.
    // The samples come in order and without gaps.
    makeSamples([](uint32_t address, const uint8_t* data, uint32_t size) {
        if (s_filled + size > sizeof(s_piece)) sendPiece();
        if (!s_filled) s_pieceAt = address;
        __builtin_memcpy(s_piece + s_filled, data, size);
        s_filled += size;
    });
    sendPiece();
    // Silent voices, standing still until the first slice. The end of a sample
    // goes to the repeat address, and a voice that finds no loop there turns
    // itself off for good, so it has to be set before anything moves.
    static Slice s_first[c_slices];
    update(s_first);
    for (uint32_t i = 0; i < 6; i++) {
        volatile SPUVoice& v = SPU_VOICES[i];
        const auto& f = s_first[0].voice[i % 3];
        v.volumeLeft = 0;
        v.volumeRight = 0;
        v.sampleRate = 0;
        v.sampleStartAddr = i < 3 ? f.toneRepeat : f.noiseRepeat;
        v.adsrLo = 0x000f;  // straight to full level, and stay there
        v.adsrHi = 0x0000;
        v.sampleRepeatAddr = v.sampleStartAddr;
    }
    SPU_KEY_ON_LOW = 0x3f;
    SPU_KEY_ON_HIGH = 0;

#ifdef C64_SOUNDCHECK
    soundCheck();
#endif

    const uint32_t event = psyqo::Kernel::openEvent(0xf2000002, 2, EVENT_MODE_CALLBACK, []() { tick(); });
    syscall_enableEvent(event);
    COUNTERS[2].target = c_period / c_sampleRate;
    COUNTERS[2].mode = TM_CLK_DIV8 | TM_RESET_TARGET | TM_IRQ_TARGET | TM_IRQ_REPEAT;
    syscall_enableTimerIRQ(2);
    syscall_setTimerAutoAck(2, 1);
}

void sid::play() {
#ifdef C64_SAMPLE
    if (s_sampled > 90000) {
        ramsyscall_printf("C64 SAMPLES %u, not in the program text %u\n", s_sampled, s_elsewhere);
        for (uint32_t i = 0; i < 4096; i++) {
            if (s_samples[i] > 60) ramsyscall_printf("P %08x %u\n", 0x80010000 + i * 32, s_samples[i]);
            s_samples[i] = 0;
        }
        // Those, and where each translated block is.
        void* const* table = c64::g_cpu.table;
        for (uint32_t p = 0; p < 65536; p++) {
            if (table[p]) ramsyscall_printf("T%04x%06x\n", p, reinterpret_cast<uint32_t>(table[p]) & 0x1fffff);
        }
        for (uint32_t i = 0; i < s_codes; i++) ramsyscall_printf("B%06x%c", s_code[i], (i & 7) == 7 ? '\n' : ' ');
        ramsyscall_printf("\nC64 SAMPLES end, %u of them\n", s_codes);
        s_codes = 0;
        s_sampled = s_elsewhere = 0;
    }
#endif
    const uint32_t head = s_head;
    // With the queue full the interrupt has stopped. The frame is dropped.
    static Slice s_dropped[c_slices];
    const bool room = head - s_tail <= c_queue - c_slices;
    update(room ? &s_queue[head % c_queue] : s_dropped);
    __asm__ volatile("" ::: "memory");
    if (room) s_head = head + c_slices;
}
