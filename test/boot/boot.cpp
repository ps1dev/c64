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

// From a reset to READY., on the interpreter.

#include "test/machine.hh"
#include "gtest/gtest.h"

TEST(Boot, Ready) {
    c64::reset(machine::roms());
    EXPECT_EQ(machine::screenText().find("READY."), std::string::npos);
    ASSERT_TRUE(machine::runUntil("READY.", 600)) << machine::screenText();
    EXPECT_EQ(machine::screenRow(3), "~~~~      51199 BASIC BYTES FREE");
}

// The KERNAL tells NTSC from PAL by the number of raster lines.
TEST(Boot, Ntsc) {
    c64::reset(machine::roms());
    ASSERT_TRUE(machine::runUntil("READY.", 600)) << machine::screenText();
    EXPECT_EQ(machine::screenRow(8), "NTSC");
}

TEST(Boot, ResetStartsOver) {
    c64::reset(machine::roms());
    ASSERT_TRUE(machine::runUntil("READY.", 600)) << machine::screenText();
    const auto screen = machine::screenText();
    const auto frame = c64::g_frame;
    c64::reset(machine::roms());
    ASSERT_TRUE(machine::runUntil("READY.", 600)) << machine::screenText();
    EXPECT_EQ(machine::screenText(), screen);
    EXPECT_EQ(c64::g_frame, frame);
}
