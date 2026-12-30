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

#include "keyboard.hh"

#include <stdint.h>

#include "c64.hh"

namespace keyboard {

namespace {

constexpr uint8_t at(uint32_t c, uint32_t r) { return c * 8 + r; }
constexpr uint8_t c_shifted = 0x80;
constexpr uint16_t E0 = 0x100;

struct Key {
    uint16_t code;
    uint8_t c64;
};

constexpr Key c_keys[] = {
    // The digit row.
    {0x0e, at(7, 1)},  // ` is left arrow
    {0x16, at(7, 0)}, {0x1e, at(7, 3)}, {0x26, at(1, 0)}, {0x25, at(1, 3)}, {0x2e, at(2, 0)},  // 1-5
    {0x36, at(2, 3)}, {0x3d, at(3, 0)}, {0x3e, at(3, 3)}, {0x46, at(4, 0)}, {0x45, at(4, 3)},  // 6-0
    {0x4e, at(5, 0)},                                                                          // - is +
    {0x55, at(5, 3)},                                                                          // = is -
    {0x66, at(0, 0)},                                                                          // Backspace is DEL
    // Tab to backslash.
    {0x0d, at(7, 2)},                                                                          // Tab is CTRL
    {0x15, at(7, 6)}, {0x1d, at(1, 1)}, {0x24, at(1, 6)}, {0x2d, at(2, 1)}, {0x2c, at(2, 6)},  // QWERT
    {0x35, at(3, 1)}, {0x3c, at(3, 6)}, {0x43, at(4, 1)}, {0x44, at(4, 6)}, {0x4d, at(5, 1)},  // YUIOP
    {0x54, at(5, 6)},                                                                          // [ is @
    {0x5b, at(6, 1)},                                                                          // ] is *
    {0x5d, at(6, 5)},                                                                          // backslash is =
    // Home row.
    {0x1c, at(1, 2)}, {0x1b, at(1, 5)}, {0x23, at(2, 2)}, {0x2b, at(2, 5)}, {0x34, at(3, 2)},  // ASDFG
    {0x33, at(3, 5)}, {0x3b, at(4, 2)}, {0x42, at(4, 5)}, {0x4b, at(5, 2)},                    // HJKL
    {0x4c, at(5, 5)},                                                                          // ; is :
    {0x52, at(6, 2)},                                                                          // ' is ;
    {0x5a, at(0, 1)},                                                                          // Enter is RETURN
    // Bottom row.
    {0x12, at(1, 7)},                                                                          // left shift
    {0x1a, at(1, 4)}, {0x22, at(2, 7)}, {0x21, at(2, 4)}, {0x2a, at(3, 7)}, {0x32, at(3, 4)},  // ZXCVB
    {0x31, at(4, 7)}, {0x3a, at(4, 4)}, {0x41, at(5, 7)}, {0x49, at(5, 4)}, {0x4a, at(6, 7)},  // NM,./
    {0x59, at(6, 4)},                                                                          // right shift
    {0x14, at(7, 5)},                                                                          // left Ctrl is C=
    {0x29, at(7, 4)},                                                                          // space
    {E0 | 0x14, at(7, 2)},                                                                     // right Ctrl is CTRL
    {0x76, at(7, 7)},                                                                          // Esc is RUN/STOP
    // F1 to F8.
    {0x05, at(0, 4)}, {0x06, at(0, 4) | c_shifted}, {0x04, at(0, 5)}, {0x0c, at(0, 5) | c_shifted},
    {0x03, at(0, 6)}, {0x0b, at(0, 6) | c_shifted}, {0x83, at(0, 3)}, {0x0a, at(0, 3) | c_shifted},
    // The keys above the cursor keys.
    {E0 | 0x70, at(6, 0)},  // Insert is pound
    {E0 | 0x6c, at(6, 3)},  // Home is CLR/HOME
    {E0 | 0x71, at(6, 6)},  // Delete is up arrow
    // Cursor keys.
    {E0 | 0x72, at(0, 7)}, {E0 | 0x75, at(0, 7) | c_shifted},  // down, up
    {E0 | 0x74, at(0, 2)}, {E0 | 0x6b, at(0, 2) | c_shifted},  // right, left
    // The keypad, as with Num Lock on.
    {0x70, at(4, 3)}, {0x69, at(7, 0)}, {0x72, at(7, 3)}, {0x7a, at(1, 0)}, {0x6b, at(1, 3)},  // 0-4
    {0x73, at(2, 0)}, {0x74, at(2, 3)}, {0x6c, at(3, 0)}, {0x75, at(3, 3)}, {0x7d, at(4, 0)},  // 5-9
    {0x71, at(5, 4)}, {0x79, at(5, 0)}, {0x7b, at(5, 3)}, {0x7c, at(6, 1)},                    // . + - *
    {E0 | 0x4a, at(6, 7)}, {E0 | 0x5a, at(0, 1)},                                              // / Enter
};
constexpr uint32_t c_count = sizeof(c_keys) / sizeof(c_keys[0]);
static_assert(c_count <= 128);

bool s_extended, s_release;
uint32_t s_skip;

bool s_down[c_count], s_shown[c_count];
constexpr uint32_t c_queue = 64;
uint8_t s_queue[c_queue];
uint32_t s_read, s_write;

void releaseAll() {
    s_extended = s_release = false;
    s_skip = 0;
    s_read = s_write = 0;
    for (uint32_t i = 0; i < c_count; i++) s_down[i] = s_shown[i] = false;
}

void decode(uint8_t byte) {
    if (byte == 0x00 || byte == 0xaa) {
        releaseAll();
        return;
    }
    if (s_skip) {
        s_skip--;
        return;
    }
    switch (byte) {
        case 0xe0:
            s_extended = true;
            return;
        case 0xf0:
            s_release = true;
            return;
        case 0xe1:  // Pause: seven more bytes, and no release to come
            s_skip = 7;
            return;
        case 0xff:  // lost keys too
        case 0xfc:  // self test failed
            releaseAll();
            return;
        case 0xee:  // answers to commands
        case 0xfa:
        case 0xfe:
            return;
    }
    const uint16_t code = byte | (s_extended ? E0 : 0);
    const bool down = !s_release;
    s_extended = s_release = false;

    uint32_t i = 0;
    while (i < c_count && c_keys[i].code != code) i++;
    if (i == c_count || s_down[i] == down) return;  // the same again is typematic repeat
    if (s_write - s_read == c_queue) {
        releaseAll();  // dropping a release would leave its key stuck
        return;
    }
    s_down[i] = down;
    s_queue[s_write++ % c_queue] = i | (down ? 0x80 : 0);
}

void apply() {
    uint64_t pressed = 0, released = 0;
    bool typed = false;
    for (; s_read != s_write; s_read++) {
        const uint8_t event = s_queue[s_read % c_queue];
        const uint32_t i = event & 0x7f;
        const bool down = event & 0x80;
        const uint8_t pos = c_keys[i].c64 & ~c_shifted;
        const bool modifier = pos == at(1, 7) || pos == at(6, 4) || pos == at(7, 2) || pos == at(7, 5);
        const uint64_t bit = uint64_t(1) << pos;
        if (down) {
            if (typed || (released & bit)) break;
            pressed |= bit;
            typed = !modifier;
        } else {
            // Releasing a shifted key releases a shift too.
            if ((pressed & bit) || (typed && (modifier || (c_keys[i].c64 & c_shifted)))) break;
            released |= bit;
        }
        s_shown[i] = down;
    }
}

void rebuild() {
    uint8_t matrix[8] = {};
    for (uint32_t i = 0; i < c_count; i++) {
        if (!s_shown[i]) continue;
        const uint8_t key = c_keys[i].c64;
        matrix[(key >> 3) & 7] |= 1 << (key & 7);
        if (key & c_shifted) matrix[1] |= 1 << 7;  // left shift
    }
    __builtin_memcpy(c64::g_keys, matrix, sizeof(matrix));
}

}  // namespace

void poll(const uint8_t reply[12]) {
    const uint8_t count = reply[0];
    if (count > 11) {
        releaseAll();
    } else {
        for (uint32_t i = 1; i <= count; i++) decode(reply[i]);
    }
    apply();
    rebuild();
}

}  // namespace keyboard
