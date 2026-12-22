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

#include "disc.hh"

#include "c64.hh"
#include "common/kernel/pcdrv.h"
#include "common/syscalls/syscalls.h"
#include "psyqo/cdrom-device.hh"
#include "psyqo/iso9660-parser.hh"

namespace {

psyqo::CDRomDevice s_cdrom;
psyqo::ISO9660Parser s_iso(&s_cdrom);
alignas(4) uint8_t s_sector[2048];

}  // namespace

void disc::prepare() {
#ifndef C64_PCDRV
    s_cdrom.prepare();
#endif
}

#ifdef C64_PCDRV

psyqo::Coroutine<uint32_t> disc::load(psyqo::GPU&) {
    uint32_t size = 0;
    if (PCinit() < 0) co_return 0;
    const int f = PCopen("GAME.PRG", 0, 0);
    if (f < 0) co_return 0;
    int got;
    while ((got = PCread(f, s_sector, sizeof(s_sector))) > 0) {
        // Nothing past the top of memory: the address would wrap to zero page.
        if (size + got > 65538) {
            got = -1;
            break;
        }
        c64::loadPart(s_sector, size, got);
        size += got;
    }
    PCclose(f);
    // A read error (-1) leaves a partial program; too few bytes is only the
    // load address. Match the CD path's bounds.
    if (got < 0 || size < 3 || size > 65538) co_return 0;
    co_return uint32_t(size);
}

#else

psyqo::Coroutine<uint32_t> disc::load(psyqo::GPU& gpu) {
    using namespace psyqo::timer_literals;
    while (!co_await s_cdrom.reset()) co_await gpu.delay(1_s);
    while (!co_await s_iso.initialize()) co_await gpu.delay(1_s);
    psyqo::CDRom& cdrom = s_cdrom;
    psyqo::ISO9660Parser::DirEntry entry;
    if (!co_await s_iso.getDirentry("GAME.PRG;1", &entry)) co_return 0;
    if (entry.type != psyqo::ISO9660Parser::DirEntry::FILE || entry.size < 3 || entry.size > 65538) co_return 0;
    for (uint32_t at = 0; at < entry.size; at += sizeof(s_sector)) {
        if (!co_await cdrom.readSectorsForCoroutine(entry.LBA + at / sizeof(s_sector), 1, s_sector)) co_return 0;
        const uint32_t left = entry.size - at;
        c64::loadPart(s_sector, at, left < sizeof(s_sector) ? left : sizeof(s_sector));
    }
    co_return uint32_t(entry.size);
}

#endif
