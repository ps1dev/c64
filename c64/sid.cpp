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

#include "c64/sid.hh"

namespace sid {

Write g_writes[c_maxWrites];
uint32_t g_writeCount;
uint8_t g_regs[32];

namespace {

constexpr uint32_t c_cyclesPerFrame = 263 * 65;

// ---- Sound RAM ----
// Octave k has cycles of 28 << k samples: 1 << k ADPCM blocks. A block is 16
// bytes. All of them end in "loop, address left alone", so the repeat address is
// whatever was last written to the voice.

constexpr uint32_t c_octaves = 6;
constexpr uint32_t c_widths = 128;
constexpr uint32_t c_base = 0x1010;

constexpr uint32_t blocksBefore(uint32_t k) { return (1 << k) - 1; }  // in octaves below k
constexpr uint32_t c_blocksPerShape = blocksBefore(c_octaves);
constexpr uint32_t c_shapes = 2 + c_widths + 1;  // triangle, sawtooth, pulses

constexpr uint32_t shapeAddress(uint32_t shape, uint32_t k) {
    return c_base + (blocksBefore(k) * c_shapes + (shape << k)) * 16;
}
// Noise with each value held for 1, 4 and 16 samples.
constexpr uint32_t c_noiseBlocks[3] = {292, 584, 1168};
constexpr uint32_t noiseAddress(uint32_t n) {
    uint32_t a = shapeAddress(0, c_octaves);
    for (uint32_t i = 0; i < n; i++) a += c_noiseBlocks[i] * 16;
    return a;
}
static_assert(noiseAddress(3) <= 512 * 1024);

constexpr int32_t c_filter[5][2] = {{0, 0}, {60, 0}, {115, -52}, {98, -55}, {122, -60}};
constexpr int32_t c_peak = 0x7000;

inline int32_t clamp16(int32_t v) { return v < -32768 ? -32768 : v > 32767 ? 32767 : v; }

// One block of 28 samples, trying every filter and shift. h is the decoder's
// history, before and after.
void encode(const int16_t* pcm, uint8_t* out, int32_t h[2], uint8_t flags) {
    uint32_t best = ~0u;
    int32_t after[2] = {0, 0};
    for (uint32_t f = 0; f < 5; f++) {
        for (int32_t shift = 12; shift >= 0; shift--) {
            uint8_t data[14] = {};
            int32_t h0 = h[0], h1 = h[1];
            uint32_t error = 0;
            for (uint32_t i = 0; i < 28 && error < best; i++) {
                const int32_t guess = (h0 * c_filter[f][0] + h1 * c_filter[f][1] + 32) >> 6;
                const int32_t step = 12 - shift;
                int32_t q = (pcm[i] - guess + ((1 << step) >> 1)) >> step;
                q = q < -8 ? -8 : q > 7 ? 7 : q;
                const int32_t got = clamp16(guess + (q << step));
                const int32_t e = (got - pcm[i]) >> 4;
                error += e * e;
                h1 = h0;
                h0 = got;
                data[i >> 1] |= (q & 15) << ((i & 1) * 4);
            }
            if (error >= best) continue;
            best = error;
            after[0] = h0;
            after[1] = h1;
            out[0] = shift | (f << 4);
            out[1] = flags;
            for (uint32_t i = 0; i < 14; i++) out[2 + i] = data[i];
        }
    }
    h[0] = after[0];
    h[1] = after[1];
}

// A block of plain 4-bit samples, which decodes the same after anything.
struct Plain {
    uint8_t* at;
    uint32_t n = 0;
    void put(int32_t q) {
        uint8_t* block = at + n / 28 * 16;
        const uint32_t i = n % 28;
        if (i == 0) {
            for (uint32_t k = 0; k < 16; k++) block[k] = 0;
        }
        block[2 + (i >> 1)] |= (q & 15) << ((i & 1) * 4);
        n++;
    }
};

// The registers as of the cycle the envelopes have reached.
uint8_t s_live[32];

// ---- Envelopes ----

// Cycles per step for each of the 16 rates.
constexpr uint16_t c_rate[16] = {9,   32,  63,  95,   149,  220,  267,   313,
                                 392, 977, 1954, 3126, 3907, 11720, 19532, 31251};

struct Voice {
    uint32_t counter;  // rate counter, 15 bits
    uint32_t divider;  // decay and release steps wait for this many rate periods
    uint8_t env;
    enum : uint8_t { Attack, Decay, Release } state;
    uint8_t octave;
} s_voice[3];

inline uint32_t divisorFor(uint32_t env) {
    return env > 93 ? 1 : env > 54 ? 2 : env > 26 ? 4 : env > 14 ? 8 : env > 6 ? 16 : 30;
}

void run(uint32_t n, uint32_t cycles) {
    Voice& v = s_voice[n];
    const uint8_t ad = s_live[n * 7 + 5], sr = s_live[n * 7 + 6];
    const uint32_t sustain = (sr >> 4) * 17;
    while (cycles) {
        const uint32_t period = c_rate[v.state == Voice::Attack ? ad >> 4 : v.state == Voice::Decay ? ad & 15 : sr & 15];
        // The counter is compared for equality, so a period shortened past it
        // makes it go all the way round.
        const uint32_t wait = v.counter < period ? period - v.counter : 0x8000 - v.counter + period;
        if (cycles < wait) {
            v.counter = (v.counter + cycles) & 0x7fff;
            return;
        }
        cycles -= wait;
        v.counter = 0;
        if (v.state == Voice::Attack) {
            uint32_t steps = 1 + cycles / period;
            if (steps > 255u - v.env) steps = v.env == 255 ? 1 : 255 - v.env;
            cycles -= (steps - 1) * period;
            v.env = v.env + steps > 255 ? 255 : v.env + steps;
            v.divider = 0;
            if (v.env == 255) v.state = Voice::Decay;
            continue;
        }
        const bool still = v.env == 0 || (v.state == Voice::Decay && v.env == sustain);
        if (still) {
            v.counter = cycles % period;
            return;
        }
        // A decay counts down to zero when the sustain level is above it.
        const uint32_t divisor = divisorFor(v.env);
        if (++v.divider >= divisor) {
            v.divider = 0;
            v.env--;
        } else if (cycles >= period) {
            // The periods that only count, except the last before a step.
            uint32_t idle = divisor - 1 - v.divider;
            if (cycles < idle * period) idle = cycles / period;
            v.divider += idle;
            cycles -= idle * period;
        }
    }
}

// ---- What the SPU is told ----

// A SID voice does its 24-bit phase in 2^24 / F cycles of 1022727 Hz, and an SPU
// pitch of 4096 is 44100 samples a second. For 28 samples a cycle that makes
// F * 0.158533, and for a noise value every sixteenth of a cycle F * 0.0905905.
constexpr uint32_t c_tone = 10390, c_noise = 5937;

void describe(uint32_t n, Slice& out) {
    const uint8_t* r = s_live + n * 7;
    Voice& v = s_voice[n];
    auto& o = out.voice[n];
    const uint32_t f = r[0] | (r[1] << 8), control = r[4];
    const uint32_t volume = (v.env * (s_live[0x18] & 15) * 0x1500) / (255 * 15);

    // The octave stays while the pitch is comfortable, so that an arpeggio does
    // not change it on every step.
    auto pitch = [f](uint32_t k) { return (f * c_tone) >> (16 - k); };
    const uint32_t now = pitch(v.octave);
    if (now > 0x2000 || now < 0x0800) {
        uint32_t k = c_octaves - 1;
        while (k && pitch(k) > 0x1800) k--;
        v.octave = k;
    }
    const uint32_t p = pitch(v.octave);
    o.tonePitch = p > 0x3fff ? 0x3fff : p;
    uint32_t shape = 0;
    bool tone = true;
    if (control & 0x40) {
        const uint32_t width = r[2] | ((r[3] & 15) << 8);
        shape = 2 + ((width * c_widths + 0x800) >> 12);
    } else if (control & 0x20) {
        shape = 1;
    } else {
        tone = control & 0x10;
    }
    // The test bit holds the oscillator still.
    if (control & 0x08) tone = false;
    o.toneVolume = tone ? volume : 0;
    o.toneRepeat = shapeAddress(shape, v.octave) >> 3;

    uint32_t held = 2;
    while (held && ((f * c_noise) >> (16 - held * 2)) > 0x3000) held--;
    o.noisePitch = (f * c_noise) >> (16 - held * 2);
    o.noiseRepeat = noiseAddress(held) >> 3;
    o.noiseVolume = (control & 0xf8) == 0x80 ? volume : 0;
}

void apply(uint32_t reg, uint8_t value) {
    if (reg < 21 && reg % 7 == 4) {
        Voice& v = s_voice[reg / 7];
        const uint8_t old = s_live[reg];
        if ((value & 1) && !(old & 1)) v.state = Voice::Attack;
        if (!(value & 1) && (old & 1)) v.state = Voice::Release;
    }
    s_live[reg] = value;
}

}  // namespace

void reset() {
    for (auto& r : g_regs) r = 0;
    for (auto& r : s_live) r = 0;
    for (auto& v : s_voice) {
        v.counter = v.divider = v.env = 0;
        v.state = Voice::Release;
        v.octave = 2;
    }
    g_writeCount = 0;
}

uint32_t envelope(uint32_t n) { return s_voice[n].env; }

void update(Slice out[c_slices]) {
    uint32_t at[3] = {}, w = 0;
    auto advance = [&at](uint32_t n, uint32_t to) {
        if (to <= at[n]) return;
        run(n, to - at[n]);
        at[n] = to;
    };
    for (uint32_t i = 0; i < c_slices; i++) {
        const uint32_t end = c_cyclesPerFrame * (i + 1) / c_slices;
        while (w < g_writeCount && g_writes[w].cycle < end) {
            // Only a voice's last three registers mean anything to its envelope.
            const uint32_t reg = g_writes[w].reg;
            if (reg < 21 && reg % 7 >= 4) advance(reg / 7, g_writes[w].cycle);
            apply(reg, g_writes[w].value);
            w++;
        }
        for (uint32_t n = 0; n < 3; n++) advance(n, end);
        if (i == c_slices - 1) {
            // Writes that slipped past the end of the frame, or past the log.
            for (; w < g_writeCount; w++) apply(g_writes[w].reg, g_writes[w].value);
            for (uint32_t r = 0; r < 25; r++) {
                if (s_live[r] != g_regs[r]) apply(r, g_regs[r]);
            }
        }
        for (uint32_t n = 0; n < 3; n++) describe(n, out[i]);
    }
    g_writeCount = 0;
}

void makeSamples(void (*put)(uint32_t address, const uint8_t* data, uint32_t size)) {
    alignas(4) static uint8_t s_out[512];
    static int16_t s_pcm[28 << (c_octaves - 1)];
    for (uint32_t k = 0; k < c_octaves; k++) {
        const int32_t length = 28 << k;
        const uint32_t blocks = 1 << k;
        for (uint32_t shape = 0; shape < 2; shape++) {
            for (int32_t i = 0; i < length; i++) {
                // The middle of each sample's share of the cycle.
                const int32_t at = (2 * i + 1) * 32768 / length;  // 0 to 65535
                const int32_t up = shape ? at : at < 32768 ? at * 2 : 131071 - at * 2;
                s_pcm[i] = ((up - 32768) * c_peak) >> 15;
            }
            // A second pass starts from where the first one ended, as the loop does.
            int32_t h[2] = {0, 0};
            for (uint32_t pass = 0; pass < 2; pass++) {
                for (uint32_t b = 0; b < blocks; b++) {
                    encode(s_pcm + b * 28, s_out + b * 16, h, b + 1 == blocks ? 3 : 0);
                }
            }
            put(shapeAddress(shape, k), s_out, blocks * 16);
        }
        for (uint32_t w = 0; w <= c_widths; w++) {
            // High for the first w / c_widths of the cycle, with the sample the
            // edge falls in at a level in between.
            Plain out{s_out};
            const int32_t high = w * length;
            for (int32_t i = 0; i < length; i++) {
                int32_t part = high - i * (int32_t)c_widths;
                part = part < 0 ? 0 : part > (int32_t)c_widths ? c_widths : part;
                out.put(((part * 14 + (int32_t)c_widths / 2) / (int32_t)c_widths) - 7);
            }
            s_out[(blocks - 1) * 16 + 1] = 3;
            put(shapeAddress(2 + w, k), s_out, blocks * 16);
        }
    }
    uint32_t shift = 0x7ffff8;
    for (uint32_t held = 0; held < 3; held++) {
        uint32_t left = 0;
        int32_t value = 0;
        for (uint32_t b = 0; b < c_noiseBlocks[held]; b += 32) {
            const uint32_t count = c_noiseBlocks[held] - b < 32 ? c_noiseBlocks[held] - b : 32;
            Plain out{s_out};
            for (uint32_t i = 0; i < count * 28; i++) {
                if (left) {
                    left--;
                } else {
                    left = (1 << (held * 2)) - 1;
                    // 23 bits, of which the output shows bits 20, 18, 14, 11, 9,
                    // 5, 2 and 0. The top four are what a sample can hold.
                    shift = ((shift << 1) | (((shift >> 22) ^ (shift >> 17)) & 1)) & 0x7fffff;
                    value = (int32_t)(((shift >> 20) & 1) << 3 | ((shift >> 18) & 1) << 2 | ((shift >> 14) & 1) << 1 |
                                      ((shift >> 11) & 1)) - 8;
                    if (value == -8) value = -7;
                }
                out.put(value);
            }
            if (b + count == c_noiseBlocks[held]) s_out[(count - 1) * 16 + 1] = 3;
            put(noiseAddress(held) + b * 16, s_out, count * 16);
        }
    }
}

}  // namespace sid
