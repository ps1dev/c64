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

// Runs the C64 one guest frame per PS1 frame and draws the recorded VIC-II frame
// with the GPU (render.cpp). Prints per-frame timing over the TTY, and in the
// default build alternates the interpreter and the recompiler in 300-frame
// windows after READY. so one run carries an A/B.
//
// C64_CHECK reads every picture back from VRAM and prints a hash of it, in the
// form host/run -H prints for the reference picture of the same frame. It is
// far too slow to play. C64_SCRIPT gives joystick input as frame,bits pairs,
// with frames counted from the start of the program.

#include <stdint.h>

#include "c64/c64.hh"
#include "c64/palette.hh"
#include "c64/disc.hh"
#include "c64/render.hh"
#include "c64/sid.hh"
#include "m6502bench/m6502jit.hh"
#include "common/hardware/counters.h"
#include "common/syscalls/syscalls.h"
#include "psyqo/advancedpad.hh"
#include "psyqo/application.hh"
#include "psyqo/gpu.hh"
#include "psyqo/scene.hh"
#include "c64/roms.h"
#ifdef C64_PRG
#include "c64/prg.h"
#endif

// Frames between two timing reports. Printing one takes longer than a frame.
#ifndef C64_REPORT
#define C64_REPORT 300
#endif

namespace {

class C64App final : public psyqo::Application {
    void prepare() override;
    void createScene() override;
};

class C64Scene final : public psyqo::Scene {
    void start(StartReason) override;
    void frame() override;
    void readPad();
    void startProgram(uint32_t entry, uint32_t size);
    psyqo::Coroutine<> loadFromDisc();
    psyqo::Coroutine<> m_loading;
#ifdef C64_CHECK
    void check();
#endif

    psyqo::AdvancedPad m_pad;
};

C64App g_app;
C64Scene g_scene;

uint32_t hblanks() { return COUNTERS[1].value; }

uint32_t s_late;  // frames that took more than one vsync
uint32_t s_maxEmu, s_maxFrame, s_over;  // the worst frame, and frames over a vsync
uint32_t s_sumBuild, s_sumEmu, s_sumTotal, s_maxTotal, s_frames, s_lastVsync, s_vsyncs;
bool s_reportedReady;
#ifdef C64_SPIKES
struct Spike {
    uint32_t frame, emu, build, did[5];
};
Spike s_spike[64];
uint32_t s_spikes;
#endif
bool s_jit = true;
uint32_t s_window;
uint32_t s_startFrame;  // guest frame at which the program was started

void setCore(bool jit) {
    s_jit = jit;
    if (jit) {
        m6502jit::invalidateRange(0, 0x10000);
        c64::g_core = m6502jit::run;
        c64::g_bankHook = m6502jit::invalidateRange;
    } else {
        c64::g_core = nullptr;
        c64::g_bankHook = nullptr;
    }
}

void dumpScreen() {
    const uint32_t screen = (c64::g_vic[0x18] & 0xf0) << 6;
    for (uint32_t r = 0; r < 25; r++) {
        char line[41];
        for (uint32_t c = 0; c < 40; c++) {
            uint8_t sc = c64::vicRead(screen + r * 40 + c) & 0x7f;
            line[c] = sc == 0 ? '@' : sc < 27 ? 'A' + sc - 1 : sc < 32 ? '?' : sc < 64 ? sc : '#';
        }
        line[40] = 0;
        ramsyscall_printf("C64 |%s|\n", line);
    }
}

bool screenHas(const char* s) {
    const uint32_t screen = (c64::g_vic[0x18] & 0xf0) << 6;
    const uint32_t len = __builtin_strlen(s);
    for (uint32_t i = 0; i + len <= 1000; i++) {
        uint32_t k = 0;
        for (; k < len; k++) {
            uint8_t sc = c64::vicRead(screen + i + k) & 0x7f;
            char want = s[k];
            uint8_t code = (want >= 'A' && want <= 'Z') ? want - 'A' + 1 : (uint8_t)want;
            if (sc != code) break;
        }
        if (k == len) return true;
    }
    return false;
}

void C64App::prepare() {
    psyqo::GPU::Configuration config;
    config.set(psyqo::GPU::Resolution::W368)
        .set(psyqo::GPU::VideoMode::NTSC)
        .set(psyqo::GPU::ColorMode::C15BITS)
        .set(psyqo::GPU::Interlace::PROGRESSIVE);
    gpu().initialize(config);
    disc::prepare();
}

void C64App::createScene() { pushScene(&g_scene); }

void C64Scene::start(StartReason) {
    psyqo::GPU& g = gpu();
    render::init(g, c_chargen);
    m_pad.initialize();
    c64::reset({c_basic, c_kernal, c_chargen});
    m6502jit::init(c64::g_cpu);
#ifdef C64_NOIDLE
    c64::enableIdleSkip(false);
#endif
#ifdef C64_INTERP
    setCore(false);
#else
    setCore(true);
#endif
    sid::start();
    ramsyscall_printf("C64: reset, pc=%04x\n", c64::g_cpu.pc);
    s_lastVsync = g.getFrameCount();
}

// Pad 1 is the joystick in port 2, the one most games read.
void C64Scene::readPad() {
#ifdef C64_SCRIPT
    static constexpr uint16_t c_script[] = {C64_SCRIPT};
    if (!s_startFrame) return;
    const uint32_t f = c64::g_frame - s_startFrame + 1;
    for (uint32_t i = 0; i + 1 < sizeof(c_script) / sizeof(c_script[0]); i += 2) {
        if (c_script[i] == f) c64::g_joy[1] = c_script[i + 1];
    }
#else
    using Pad = psyqo::AdvancedPad;
    auto held = [this](Pad::Button b) -> uint8_t { return m_pad.isButtonPressed(Pad::Pad::Pad1a, b) ? 1 : 0; };
    uint8_t joy = 0;
    if (m_pad.isPadConnected(Pad::Pad::Pad1a)) {
        joy = held(Pad::Up) | held(Pad::Down) << 1 | held(Pad::Left) << 2 | held(Pad::Right) << 3 |
              (held(Pad::Cross) | held(Pad::Circle) | held(Pad::Start)) << 4;
    }
    c64::g_joy[1] = joy;
#endif
}

#ifdef C64_CHECK
// The picture of the guest frame before the one about to run, once the GPU is
// done with it.
void C64Scene::check() {
    using namespace psyqo::Hardware;
    psyqo::GPU& g = gpu();
    static uint8_t s_index[32768];
    if (!s_index[c64::bgr15(c64::c_palette[1]) & 0x7fff]) {
        __builtin_memset(s_index, 0xff, sizeof(s_index));
        for (uint32_t i = 0; i < 16; i++) s_index[c64::bgr15(c64::c_palette[i]) & 0x7fff] = i;
    }
    if (!s_startFrame || c64::g_frame <= s_startFrame) return;
    while (g.isChainTransferring()) g.pumpCallbacks();
    g.waitReady();
    GPU::Data = 0xc0000000;
    GPU::Data = g.getParity() ? 256 << 16 : 0;
    GPU::Data = (240 << 16) | render::c_width;
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < 240 * render::c_width / 2; i++) {
        while (!((uint32_t)GPU::Ctrl & 0x08000000)) {
        }
        const uint32_t w = GPU::Data;
        h = (h ^ s_index[w & 0x7fff]) * 16777619u;
        h = (h ^ s_index[(w >> 16) & 0x7fff]) * 16777619u;
    }
    ramsyscall_printf("H %u %08x\n", c64::g_frame - s_startFrame, h);
}
#endif

void C64Scene::startProgram(uint32_t entry, uint32_t size) {
    if (!entry) {
        ramsyscall_printf("C64: %u bytes loaded, but nothing says where they start\n", size);
        return;
    }
    if (s_jit) m6502jit::invalidateRange(0, 0x10000);
    // The KERNAL may have been in the middle of its interrupt.
    c64::g_cpu.i = 0;
    c64::g_cpu.d = 0;
    c64::g_cpu.pc = entry;
    s_startFrame = c64::g_frame;
    ramsyscall_printf("C64: started prg (%u bytes) at %04x, guest frame %u\n", size, entry, c64::g_frame);
}

psyqo::Coroutine<> C64Scene::loadFromDisc() {
    const uint32_t size = co_await disc::load(gpu());
    if (!size) {
        // Part of one may be in memory.
        if (s_jit) m6502jit::invalidateRange(0, 0x10000);
        ramsyscall_printf("C64: no GAME.PRG\n");
        co_return;
    }
    startProgram(c64::loaded(size), size);
}

void C64Scene::frame() {
    psyqo::GPU& g = gpu();
#ifdef C64_CHECK
    check();
#endif
    readPad();
    const uint32_t h0 = hblanks();
#ifdef C64_SAMPLE
    sid::sampled(false);  // nothing from the wait for the vsync
#endif
#ifndef C64_TRANSLATIONS
#define C64_TRANSLATIONS 12
#endif
    m6502jit::allowTranslations(C64_TRANSLATIONS);
    c64::runFrame();
#ifdef C64_STATE
    // The machine after every frame, for host/state to print the same of.
    if (s_startFrame) {
        c64::settle();
        uint32_t h = 2166136261u;
        auto add = [&h](const void* p, uint32_t n) {
            for (uint32_t i = 0; i < n / 4; i++) h = (h ^ static_cast<const uint32_t*>(p)[i]) * 16777619u;
        };
        const uint32_t s = (c64::g_cpu.s + 4) & ~3u;
        add(c64::g_view, 256);
        add(c64::g_view + 256 + s, 65536 - 256 - s);
        add(c64::g_color, 1024);
        add(&c64::g_cpu.cycles, 4);
        ramsyscall_printf("S %u %08x\n", c64::g_frame - s_startFrame, h);
#if C64_STATE > 1
        // All of it, for the frame asked for.
        if (c64::g_frame - s_startFrame == C64_STATE) {
            const auto& c = c64::g_cpu;
            ramsyscall_printf("D cpu %u %04x %02x %02x %02x %02x\n", c.cycles, c.pc, c.a, c.x, c.y, c.s);
            for (uint32_t i = 0; i < 65536; i += 32) {
                ramsyscall_printf("D %04x", i);
                for (uint32_t k = 0; k < 8; k++) ramsyscall_printf(" %08x", reinterpret_cast<uint32_t*>(c64::g_view + i)[k]);
                ramsyscall_printf("\n");
            }
        }
#endif
    }
#endif
    sid::play();
    const uint32_t h1 = hblanks();
#ifndef NODRAW
    render::frame(g);
#endif
    const uint32_t h2 = hblanks();
    s_sumBuild += (uint16_t)(h2 - h1);
    const uint32_t emu = (uint16_t)(h1 - h0);
    const uint32_t total = (uint16_t)(h2 - h0);
    s_sumEmu += emu;
    s_sumTotal += total;
    if (total > s_maxTotal) {
        s_maxTotal = total;
        s_maxEmu = emu;
        s_maxFrame = c64::g_frame;
    }
    if (total > 262) s_over++;
#ifdef C64_SAMPLE
    sid::sampled(total >= C64_SAMPLE);
#endif
#ifdef C64_SPIKES
    // Every slow frame, kept and printed with the report.
    {
        static uint32_t s_was[5];
        const auto& js = m6502jit::stats();
        const auto& idle = c64::idleStats();
        const uint32_t now[5] = {js.compiled, js.interpCycles, js.exitsBudget, idle.trials, idle.skipped};
        if (s_spikes < 64 && total > 262) {
            Spike& s = s_spike[s_spikes++];
            s.frame = c64::g_frame;
            s.emu = emu;
            s.build = total - emu;
            for (uint32_t i = 0; i < 5; i++) s.did[i] = now[i] - s_was[i];
        }
        for (uint32_t i = 0; i < 5; i++) s_was[i] = now[i];
    }
#endif
    s_frames++;
    const uint32_t vs = g.getFrameCount();
    s_vsyncs += vs - s_lastVsync;
    // The first frame after a report pays for the printing.
    if (vs - s_lastVsync > 1 && s_frames > 1) s_late++;
    s_lastVsync = vs;

    if (!s_reportedReady && screenHas("READY.")) {
        s_reportedReady = true;
        ramsyscall_printf("C64: READY. on screen at guest frame %u\n", c64::g_frame);
        dumpScreen();
#ifdef C64_PRG
        startProgram(c64::loadPrg(c_prg, c_prg_len), c_prg_len);
#else
        m_loading = loadFromDisc();
        m_loading.resume();
#endif
    }
#if defined(C64_PRG) && !defined(C64_GAME)
    // The test programs say so when they have finished.
    static bool s_reportedDone;
    if (s_reportedReady && !s_reportedDone && screenHas("DONE")) {
        s_reportedDone = true;
        uint32_t colorHash = 2166136261u;
        for (unsigned i = 0; i < 1000; i++) colorHash = (colorHash ^ c64::g_color[i]) * 16777619u;
        ramsyscall_printf("C64: prg DONE at guest frame %u, colour RAM hash %08x\n", c64::g_frame, colorHash);
        dumpScreen();
    }
#endif
    if (s_frames == C64_REPORT) {
        const uint32_t avgEmuUs = s_sumEmu * 6356 / 100 / s_frames;
        const uint32_t avgBuildUs = s_sumBuild * 6356 / 100 / s_frames;
        const uint32_t avgTotUs = s_sumTotal * 6356 / 100 / s_frames;
        const uint32_t maxUs = s_maxTotal * 6356 / 100;
        ramsyscall_printf(
            "C64 TIMING %s frame %u: per guest frame emu %u.%03u ms, build %u.%03u ms, emu+build+send avg %u.%03u ms max "
            "%u.%03u ms; %u guest frames in %u vsyncs; irqs %u bad %u illegal %u words %u uploads %u dropped %u\n",
            s_jit ? "jit" : "interp", c64::g_frame, avgEmuUs / 1000, avgEmuUs % 1000, avgBuildUs / 1000, avgBuildUs % 1000,
            avgTotUs / 1000, avgTotUs % 1000, maxUs / 1000, maxUs % 1000, s_frames, s_vsyncs, c64::stats().irqs,
            c64::stats().badLines, c64::stats().illegal, render::stats().words, render::stats().uploads,
            render::stats().dropped);
        ramsyscall_printf("C64 WORST frame %u: emu %u us, total %u us; %u of %u frames over 16.65 ms, %u missed a vsync\n", s_maxFrame,
                          s_maxEmu * 6356 / 100, maxUs, s_over, s_frames, s_late);
        s_late = 0;
        ramsyscall_printf("C64 IDLE: %u trials, %u loops, %u resumed, %u cycles\n", c64::idleStats().trials, c64::idleStats().found,
                          c64::idleStats().resumed, c64::idleStats().skipped);
        ramsyscall_printf("C64 SID: %u slices late, %u skipped\n", sid::outStats().starved, sid::outStats().skipped);
#ifdef C64_SPIKES
        for (uint32_t i = 0; i < s_spikes; i++) {
            const Spike& s = s_spike[i];
            ramsyscall_printf("K %u emu %u build %u us: %u compiled, %u interpreted, %u budget, %u trials, %u skipped\n", s.frame,
                              s.emu * 6356 / 100, s.build * 6356 / 100, s.did[0], s.did[1], s.did[2], s.did[3], s.did[4]);
        }
        s_spikes = 0;
#endif
        s_over = 0;
#ifdef C64_SAMPLE
        sid::printSamples();
#endif
        if (s_jit) {
            const auto& js = m6502jit::stats();
            ramsyscall_printf(
                "C64 JIT: compiled %u failed %u words %u chain %u budget %u slow %u write %u irq %u smc %u steps %u interpBlocks %u "
                "interpCycles %u rangeFlushes %u flushes %u killed %u evicted %u\n",
                js.compiled, js.compileFailed, js.codeWords, js.exitsChain, js.exitsBudget, js.exitsSlow, js.exitsWrite, js.exitsIrq,
                js.exitsSmc, js.singleSteps, js.interpBlocks, js.interpCycles, js.rangeFlushes, js.flushes, js.blocksKilled, js.evicted);
        }
        s_sumBuild = s_sumEmu = s_sumTotal = s_maxTotal = s_frames = s_vsyncs = 0;
#if !defined(C64_INTERP) && !defined(C64_JIT_ONLY)
        if (s_reportedReady) setCore((++s_window & 1) == 0);
#endif
    }
}

}  // namespace

int main() { return g_app.run(); }
