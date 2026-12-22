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

// Runs the machine on the host and compares the picture c64/render.cpp makes with
// the reference one, every frame.
//
//   run <prg> [-e entry] [-f frames] [-j frame:joy2]... [-d frame]... [-D] [-o dir] [-H]
//
// The program is started with RUN once READY. is up, or at -e's address. Frames
// count from that point. -j holds the port 2 joystick bits (hex) from a frame on.
// -d writes a frame as <dir>/<frame>.ppm: what the PlayStation draws, then the
// reference, then where they differ. -D lists the frames that differ and does
// that for the first few. -H prints a hash of every reference picture.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <map>
#include <set>
#include <string>

#include "../c64/c64.hh"
#include "../c64/palette.hh"
#include "../c64/render.hh"
#include "psyqo/gpu.hh"
#include "vicref.hh"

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

static constexpr uint32_t c_w = vicref::c_width, c_h = vicref::c_height;

static void dump(const std::string& name, const uint8_t* mine) {
    FILE* f = fopen(name.c_str(), "wb");
    if (!f) return;
    fprintf(f, "P6\n%u %u\n255\n", c_w * 3, c_h);
    const uint8_t* ref = vicref::picture();
    for (uint32_t y = 0; y < c_h; y++) {
        for (uint32_t x = 0; x < c_w * 3; x++) {
            const uint32_t at = y * c_w + x % c_w;
            uint32_t rgb = c64::c_palette[(x < c_w ? mine : ref)[at] & 15];
            if (x >= c_w * 2) rgb = mine[at] != ref[at] ? 0xff00ff : (rgb >> 2) & 0x3f3f3f;
            fputc(rgb >> 16, f);
            fputc(rgb >> 8, f);
            fputc(rgb, f);
        }
    }
    fclose(f);
}

int main(int argc, char** argv) {
    if (argc < 2) return 1;
    uint32_t entry = 0, frames = 600;
    std::map<uint32_t, uint8_t> joy;
    std::set<uint32_t> dumps;
    std::string dir = ".";
    bool hashes = false;
    uint32_t dumpDiffs = 0;
    bool listDiffs = false;
    for (int i = 2; i < argc; i++) {
        const std::string a = argv[i];
        if (a == "-H") {
            hashes = true;
        } else if (a == "-D") {
            dumpDiffs = 6;
            listDiffs = true;
        } else if (i + 1 < argc) {
            const char* v = argv[++i];
            if (a == "-e") entry = strtoul(v, nullptr, 16);
            if (a == "-f") frames = strtoul(v, nullptr, 10);
            if (a == "-d") dumps.insert(strtoul(v, nullptr, 10));
            if (a == "-o") dir = v;
            if (a == "-j") {
                char* end;
                const uint32_t f = strtoul(v, &end, 10);
                joy[f] = strtoul(end + 1, nullptr, 16);
            }
        }
    }
    load("basic_generic.rom", s_basic, sizeof(s_basic));
    load("kernal_generic.rom", s_kernal, sizeof(s_kernal));
    load("chargen_openroms.rom", s_chargen, sizeof(s_chargen));
    const size_t len = load(argv[1], s_prg, sizeof(s_prg));

    c64::reset({s_basic, s_kernal, s_chargen});
    uint32_t boot = 0;
    while (!ready() && boot < 600) {
        c64::runFrame();
        boot++;
    }
    c64::loadPrg(s_prg, len);
    if (entry) {
        c64::g_cpu.pc = entry;
    } else {
        c64::typeKeys("RUN\r");
    }
    printf("started at frame %u\n", boot);
    static psyqo::GPU gpu;
    static uint8_t mine[c_w * c_h];
    render::init(gpu, s_chargen);
    uint32_t differ = 0, worst = 0, worstFrame = 0;
    for (uint32_t f = 1; f <= frames; f++) {
        if (joy.count(f)) c64::g_joy[1] = joy[f];
        c64::runFrame();
        // The reference finishes a frame when the next one's first line starts,
        // so what it holds now is the frame before.
        if (f > 1) {
            uint32_t n = 0;
            for (uint32_t i = 0; i < c_w * c_h; i++) n += mine[i] != vicref::picture()[i];
            if (n) differ++;
            if (n > worst) {
                worst = n;
                worstFrame = f - 1;
            }
            const bool want = n && dumpDiffs;
            if (want) dumpDiffs--;
            if (n && listDiffs) printf("frame %u: %u pixels differ\n", f - 1, n);
            if (want || dumps.count(f - 1)) dump(dir + "/" + std::to_string(f - 1) + ".ppm", mine);
        }
        render::frame(gpu);
        gpu.picture(mine);
        if (hashes && f > 1) {
            uint32_t h = 2166136261u;
            const uint8_t* p = vicref::picture();
            for (uint32_t i = 0; i < vicref::c_width * vicref::c_height; i++) h = (h ^ p[i]) * 16777619u;
            printf("H %u %08x\n", f - 1, h);
        }
    }
    printf("%u pictures compared, %u differ, worst frame %u by %u pixels, %u primitives dropped\n", frames - 1, differ,
           worstFrame, worst, render::stats().dropped);
    printf("%u frames, irqs %u, undocumented opcodes %u, $D01E reads %u, answered differently %u\n", frames,
           c64::stats().irqs, c64::stats().illegal, vicref::s_collisionReads, vicref::s_collisionDiffs);
    return 0;
}
