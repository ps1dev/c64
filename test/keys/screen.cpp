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

// Types on the machine through feed(), once per frame, and reads its screen. Only keys that
// are the same by position and by symbol, so either mapping passes.

#include <initializer_list>

#include "test/machine.hh"
#include "feed.hh"
#include "gtest/gtest.h"

namespace {

void frame(std::initializer_list<uint8_t> bytes = {}) {
    uint8_t poll[12] = {uint8_t(bytes.size())};
    int i = 1;
    for (uint8_t b : bytes) poll[i++] = b;
    feed(poll);
    c64::runFrame();
}

void boot() {
    c64::reset(machine::roms());
    const uint8_t nothingConnected[12] = {0xff};
    feed(nothingConnected);
    ASSERT_TRUE(machine::runUntil("READY.", 600)) << machine::screenText();
    // The KERNAL does not look at the keyboard right away.
    for (int i = 0; i < 30; i++) frame();
}

// Three frames down, three frames up.
void type(uint8_t code) {
    frame({code});
    frame();
    frame();
    frame({0xf0, code});
    frame();
    frame();
}

// Down and up in the same poll.
void tap(uint8_t code) {
    frame({code, 0xf0, code});
    for (int i = 0; i < 5; i++) frame();
}

const uint8_t A = 0x1c, B = 0x32, C = 0x21, E = 0x24, I = 0x43, L = 0x4b, M = 0x3a, R = 0x2d, S = 0x1b, T = 0x2c,
              Zero = 0x45, One = 0x16, Six = 0x36, Four = 0x25, Space = 0x29, Return = 0x5a;

}  // namespace

// The line is typed, stored, and listed again.
TEST(Screen, ProgramLine) {
    boot();
    for (uint8_t code : {One, Zero, Space, R, E, M, Space, C, Six, Four, Return}) type(code);
    for (uint8_t code : {L, I, S, T, Return}) type(code);
    for (int i = 0; i < 30; i++) frame();
    EXPECT_NE(machine::screenText().find("\n10 REM C64\nLIST\n\n10 REM C64\n"), std::string::npos) << machine::screenText();
}

TEST(Screen, PressedAndReleasedInOnePoll) {
    boot();
    for (uint8_t code : {A, B, C}) tap(code);
    EXPECT_NE(machine::screenText().find("\nABC\n"), std::string::npos) << machine::screenText();
}
