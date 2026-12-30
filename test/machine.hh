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

#pragma once

// What a test needs to run the machine: the ROMs, and its screen as text.

#include <stdint.h>
#include <stdio.h>

#include <stdexcept>
#include <string>
#include <vector>

#include "c64/c64.hh"

namespace machine {

inline std::vector<uint8_t> load(const std::string& name, size_t size) {
    std::vector<uint8_t> data(size + 1);
    FILE* f = fopen(name.c_str(), "rb");
    if (!f) throw std::runtime_error("cannot open " + name);
    data.resize(fread(data.data(), 1, data.size(), f));
    fclose(f);
    if (data.size() != size) throw std::runtime_error(name + " has the wrong size");
    return data;
}

// The Open ROMs, which mk/host.mk puts where the test runs. For c64::reset.
inline const c64::Roms& roms() {
    static const auto s_basic = load("basic_generic.rom", 8192);
    static const auto s_kernal = load("kernal_generic.rom", 8192);
    static const auto s_chargen = load("chargen_openroms.rom", 4096);
    static const c64::Roms s_roms = {s_basic.data(), s_kernal.data(), s_chargen.data()};
    return s_roms;
}

// A row of the text screen, 0-24, without the spaces at its end. Letters are upper
// case, as they are after a reset. Reverse video, so the cursor too, reads like
// normal text. The arrows are '^' and '_', the pound sign and the graphics '~'.
inline std::string screenRow(uint32_t row) {
    const uint32_t at = ((c64::g_vic[0x18] & 0xf0) << 6) + row * 40;
    std::string text;
    for (uint32_t i = 0; i < 40; i++) {
        const uint8_t code = c64::vicRead(at + i) & 0x7f;
        text += code < 0x20 ? "@ABCDEFGHIJKLMNOPQRSTUVWXYZ[~]^_"[code] : code < 0x40 ? char(code) : '~';
    }
    text.erase(text.find_last_not_of(' ') + 1);
    return text;
}

// The whole screen, a line for each row.
inline std::string screenText() {
    std::string text;
    for (uint32_t row = 0; row < 25; row++) text += screenRow(row) + "\n";
    return text;
}

// Runs frames until the text is somewhere on the screen. False if it is not after that many.
inline bool runUntil(const std::string& text, uint32_t frames) {
    while (screenText().find(text) == std::string::npos) {
        if (!frames--) return false;
        c64::runFrame();
    }
    return true;
}

}  // namespace machine
