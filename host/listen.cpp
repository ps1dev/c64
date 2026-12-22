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

// Checks c64/sid.cpp by ear and by number.
//
//   listen <prg> [-e entry] [-f frames] [-j frame:joy2]... [-s first frame] [-o dir]
//
// Runs the program and makes two recordings of it, from -s on: spu.wav is what
// the SPU settings of sid.cpp play out of the sound RAM it fills, ref.wav comes
// from a SID of my own that goes one cycle at a time through the chip's published
// description. The envelopes of the two have to agree exactly at the end of every
// slice. The filter is in neither.

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <map>
#include <string>
#include <vector>

#include "../c64/c64.hh"
#include "../c64/sid.hh"

static uint8_t s_basic[8192], s_kernal[8192], s_chargen[4096], s_prg[65538];

static size_t load(const char* name, uint8_t* to, size_t max) {
    FILE* f = fopen(name, "rb");
    if (!f) {
        perror(name);
        exit(1);
    }
    const size_t n = fread(to, 1, max, f);
    fclose(f);
    return n;
}

static bool ready() {
    static const uint8_t c_ready[6] = {18, 5, 1, 4, 25, 46};
    const uint32_t screen = (c64::g_vic[0x18] & 0xf0) << 6;
    for (uint32_t i = 0; i < 994; i++) {
        uint32_t k = 0;
        while (k < 6 && c64::vicRead(screen + i + k) == c_ready[k]) k++;
        if (k == 6) return true;
    }
    return false;
}

// ---- The SID, a cycle at a time ----
namespace ref {

uint8_t s_reg[32];
struct Voice {
    uint32_t phase, noise = 0x7ffff8;
    uint32_t rate, divider;
    uint8_t env;
    int state = 2;  // attack, decay, release
} s_v[3];

void write(uint32_t r, uint8_t v) {
    if (r < 21 && r % 7 == 4) {
        if ((v & 1) && !(s_reg[r] & 1)) s_v[r / 7].state = 0;
        if (!(v & 1) && (s_reg[r] & 1)) s_v[r / 7].state = 2;
    }
    s_reg[r] = v;
}

double cycle() {
    static const uint32_t c_rate[16] = {9,   32,  63,   95,   149,  220,   267,   313,
                                        392, 977, 1954, 3126, 3907, 11720, 19532, 31251};
    double sum = 0;
    for (uint32_t n = 0; n < 3; n++) {
        Voice& v = s_v[n];
        const uint8_t* r = s_reg + n * 7;
        // Envelope.
        const uint32_t period = c_rate[v.state == 0 ? r[5] >> 4 : v.state == 1 ? r[5] & 15 : r[6] & 15];
        v.rate = (v.rate + 1) & 0x7fff;
        if (v.rate == period) {
            v.rate = 0;
            if (v.state == 0) {
                v.divider = 0;
                if (v.env != 255) v.env++;
                if (v.env == 255) v.state = 1;
            } else {
                const uint32_t e = v.env, every = e > 93 ? 1 : e > 54 ? 2 : e > 26 ? 4 : e > 14 ? 8 : e > 6 ? 16 : 30;
                if (e && !(v.state == 1 && e == (r[6] >> 4) * 17u) && ++v.divider >= every) {
                    v.divider = 0;
                    v.env--;
                }
            }
        }
        // Oscillator.
        const uint32_t was = v.phase;
        v.phase = (r[4] & 8) ? 0 : (v.phase + (r[0] | (r[1] << 8))) & 0xffffff;
        if (!(was & 0x80000) && (v.phase & 0x80000)) {
            v.noise = ((v.noise << 1) | (((v.noise >> 22) ^ (v.noise >> 17)) & 1)) & 0x7fffff;
        }
        double w = 0;
        const double x = v.phase / 16777216.0;
        if (r[4] & 8) {
        } else if (r[4] & 0x40) {
            w = (v.phase >> 12) < (r[2] | ((r[3] & 15) << 8)) ? 1 : -1;
        } else if (r[4] & 0x20) {
            w = x * 2 - 1;
        } else if (r[4] & 0x10) {
            w = x < 0.5 ? x * 4 - 1 : 3 - x * 4;
        } else if (r[4] & 0x80) {
            const uint32_t s = v.noise;
            const uint32_t b = ((s >> 20) & 1) << 7 | ((s >> 18) & 1) << 6 | ((s >> 14) & 1) << 5 | ((s >> 11) & 1) << 4 |
                               ((s >> 9) & 1) << 3 | ((s >> 5) & 1) << 2 | ((s >> 2) & 1) << 1 | (s & 1);
            w = b / 127.5 - 1;
        }
        sum += w * v.env / 255;
    }
    return sum * (s_reg[0x18] & 15) / 15;
}

}  // namespace ref

// ---- The SPU: decoding, straight-line interpolation, volumes ----
namespace spu {

uint8_t s_ram[512 * 1024];
struct Voice {
    uint32_t block, repeat;
    int32_t h0, h1;
    int16_t pcm[28];
    uint32_t at = 28 << 12;
    int32_t last;
} s_v[6];

void put(uint32_t address, const uint8_t* data, uint32_t size) { memcpy(s_ram + address, data, size); }

int32_t next(Voice& v, uint32_t pitch) {
    static const int32_t c_f[5][2] = {{0, 0}, {60, 0}, {115, -52}, {98, -55}, {122, -60}};
    v.at += pitch;
    while (v.at >= 28 << 12) {
        v.at -= 28 << 12;
        v.last = v.pcm[27];
        const uint8_t* b = s_ram + v.block;
        for (uint32_t i = 0; i < 28; i++) {
            const int32_t q = (int32_t)((b[2 + i / 2] >> (i & 1) * 4) & 15);
            int32_t s = ((q ^ 8) - 8) * 4096 >> (b[0] & 15);
            s += (v.h0 * c_f[b[0] >> 4][0] + v.h1 * c_f[b[0] >> 4][1] + 32) >> 6;
            s = s < -32768 ? -32768 : s > 32767 ? 32767 : s;
            v.h1 = v.h0;
            v.h0 = v.pcm[i] = s;
        }
        v.block = (b[1] & 1) ? v.repeat : v.block + 16;
    }
    const uint32_t i = v.at >> 12, f = v.at & 0xfff;
    const int32_t a = i ? v.pcm[i - 1] : v.last;
    return a + ((v.pcm[i] - a) * (int32_t)f >> 12);
}

double sample(const sid::Slice& s) {
    double sum = 0;
    for (uint32_t n = 0; n < 3; n++) {
        const auto& v = s.voice[n];
        s_v[n].repeat = v.toneRepeat * 8;
        s_v[n + 3].repeat = v.noiseRepeat * 8;
        sum += next(s_v[n], v.tonePitch) * (double)v.toneVolume + next(s_v[n + 3], v.noisePitch) * (double)v.noiseVolume;
    }
    return sum / (0x7000 * (double)0x1500);
}

}  // namespace spu

static bool wav(const std::string& name, const std::vector<int16_t>& pcm) {
    FILE* f = fopen(name.c_str(), "wb");
    if (!f) {
        fprintf(stderr, "listen: cannot open %s: %s\n", name.c_str(), strerror(errno));
        return false;
    }
    const uint32_t bytes = pcm.size() * 2;
    const uint32_t head[11] = {0x46464952, 36 + bytes, 0x45564157, 0x20746d66, 16, 0x00010001, 44100, 88200, 0x00100002, 0x61746164, bytes};
    bool ok = fwrite(head, 1, 44, f) == 44 && fwrite(pcm.data(), 2, pcm.size(), f) == pcm.size();
    if (fclose(f) != 0) ok = false;
    if (!ok) fprintf(stderr, "listen: writing %s failed\n", name.c_str());
    return ok;
}

int main(int argc, char** argv) {
    if (argc < 2) return 1;
    uint32_t entry = 0, frames = 1200, from = 1;
    std::map<uint32_t, uint8_t> joy;
    std::string dir = ".";
    for (int i = 2; i + 1 < argc; i += 2) {
        const std::string a = argv[i];
        const char* v = argv[i + 1];
        if (a == "-e") entry = strtoul(v, nullptr, 16);
        if (a == "-f") frames = strtoul(v, nullptr, 10);
        if (a == "-s") from = strtoul(v, nullptr, 10);
        if (a == "-o") dir = v;
        if (a == "-j") {
            char* end;
            const uint32_t f = strtoul(v, &end, 10);
            joy[f] = strtoul(end + 1, nullptr, 16);
        }
    }
    load("basic_generic.rom", s_basic, sizeof(s_basic));
    load("kernal_generic.rom", s_kernal, sizeof(s_kernal));
    load("chargen_openroms.rom", s_chargen, sizeof(s_chargen));
    const size_t len = load(argv[1], s_prg, sizeof(s_prg));
    c64::reset({s_basic, s_kernal, s_chargen});
    sid::makeSamples(spu::put);
    for (auto& v : spu::s_v) v.block = v.repeat = 0x1010;
    sid::Slice slices[sid::c_slices];
    for (uint32_t boot = 0; !ready() && boot < 600; boot++) {
        c64::runFrame();
        sid::g_writeCount = 0;
    }
    c64::loadPrg(s_prg, len);
    if (entry) {
        c64::g_cpu.pc = entry;
    } else {
        c64::typeKeys("RUN\r");
    }

    std::vector<int16_t> a, b;
    double refSum = 0, due = 0;
    uint8_t live[32] = {};
    uint32_t refCount = 0, checked = 0, wrong = 0, most = 0;
    const double c_perSample = 1022727.0 / 44100;
    for (uint32_t f = 1; f <= frames; f++) {
        if (joy.count(f)) c64::g_joy[1] = joy[f];
        c64::runFrame();
        const std::vector<sid::Write> log(sid::g_writes, sid::g_writes + sid::g_writeCount);
        if (log.size() > most) most = log.size();
        sid::update(slices);
        size_t w = 0;
        for (uint32_t c = 0; c < 263 * 65; c++) {
            while (w < log.size() && log[w].cycle <= c) {
                ref::write(log[w].reg, log[w].value);
                live[log[w].reg] = log[w].value;
                w++;
            }
            refSum += ref::cycle();
            refCount++;
            if (++due >= c_perSample) {
                due -= c_perSample;
                // A slice is heard while the one after it is being emulated.
                const double s = spu::sample(slices[c * sid::c_slices / (263 * 65)]);
                if (f >= from) {
                    a.push_back(lrint(refSum / refCount * 8000));
                    b.push_back(lrint(s * 8000));
                }
                refSum = 0;
                refCount = 0;
            }
        }
        for (; w < log.size(); w++) {
            ref::write(log[w].reg, log[w].value);
            live[log[w].reg] = log[w].value;
        }
        // Writes that did not fit in the log, as sid::update() has them.
        for (uint32_t r = 0; r < 25; r++) {
            if (live[r] != sid::g_regs[r]) ref::write(r, sid::g_regs[r]);
            live[r] = sid::g_regs[r];
        }
        for (uint32_t n = 0; n < 3; n++) {
            checked++;
            if (sid::envelope(n) != ref::s_v[n].env) {
                if (!wrong++) printf("frame %u voice %u: envelope %u, reference %u\n", f, n, sid::envelope(n), ref::s_v[n].env);
            }
        }
    }
    const bool wrote = wav(dir + "/ref.wav", a) & wav(dir + "/spu.wav", b);
    printf("%u envelope levels compared, %u differ; at most %u SID writes a frame\n", checked, wrong, most);
    return wrong != 0 || !wrote;
}

// The reference picture's hooks, unused here.
void c64::refWrite(uint32_t, uint32_t, uint32_t, uint8_t) {}
void c64::refBank(uint32_t, uint32_t, uint8_t) {}
void c64::refLine(uint32_t) {}
void c64::refMemory(uint32_t, uint32_t) {}
void c64::refCollision(uint32_t, uint32_t, uint32_t, uint8_t) {}
