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

// Polls in, the matrix out.

#include <algorithm>
#include <initializer_list>
#include <vector>

#include "../../c64/c64.hh"
#include "feed.hh"
#include "gtest/gtest.h"

namespace {

constexpr int at(int c, int r) { return c * 8 + r; }
const int LShift = at(1, 7), RShift = at(6, 4), Ctrl = at(7, 2), Commodore = at(7, 5), A = at(1, 2), B = at(3, 4),
          Down = at(0, 7), Right = at(0, 2), F1 = at(0, 4);

using Held = std::vector<int>;

Held held() {
    Held keys;
    for (int i = 0; i < 64; i++) {
        if (c64::g_keys[i / 8] & (1 << (i % 8))) keys.push_back(i);
    }
    return keys;
}

Held poll(std::initializer_list<uint8_t> bytes = {}) {
    uint8_t reply[12] = {uint8_t(bytes.size())};
    int i = 1;
    for (uint8_t b : bytes) reply[i++] = b;
    feed(reply);
    return held();
}

class Matrix : public testing::Test {
  protected:
    void SetUp() override {
        const uint8_t nothing[12] = {0xff};
        feed(nothing);
    }
};

}  // namespace

TEST_F(Matrix, EveryKey) {
    struct Case {
        bool extended;
        uint8_t code;
        Held keys;
    };
    const Case cases[] = {
        // ` 1 2 3 4 5 6 7 8 9 0 - = Backspace
        {false, 0x0e, {at(7, 1)}}, {false, 0x16, {at(7, 0)}}, {false, 0x1e, {at(7, 3)}}, {false, 0x26, {at(1, 0)}},
        {false, 0x25, {at(1, 3)}}, {false, 0x2e, {at(2, 0)}}, {false, 0x36, {at(2, 3)}}, {false, 0x3d, {at(3, 0)}},
        {false, 0x3e, {at(3, 3)}}, {false, 0x46, {at(4, 0)}}, {false, 0x45, {at(4, 3)}}, {false, 0x4e, {at(5, 0)}},
        {false, 0x55, {at(5, 3)}}, {false, 0x66, {at(0, 0)}},
        // Tab Q W E R T Y U I O P [ ] backslash
        {false, 0x0d, {Ctrl}}, {false, 0x15, {at(7, 6)}}, {false, 0x1d, {at(1, 1)}}, {false, 0x24, {at(1, 6)}},
        {false, 0x2d, {at(2, 1)}}, {false, 0x2c, {at(2, 6)}}, {false, 0x35, {at(3, 1)}}, {false, 0x3c, {at(3, 6)}},
        {false, 0x43, {at(4, 1)}}, {false, 0x44, {at(4, 6)}}, {false, 0x4d, {at(5, 1)}}, {false, 0x54, {at(5, 6)}},
        {false, 0x5b, {at(6, 1)}}, {false, 0x5d, {at(6, 5)}},
        // A S D F G H J K L ; ' Enter
        {false, 0x1c, {A}}, {false, 0x1b, {at(1, 5)}}, {false, 0x23, {at(2, 2)}}, {false, 0x2b, {at(2, 5)}},
        {false, 0x34, {at(3, 2)}}, {false, 0x33, {at(3, 5)}}, {false, 0x3b, {at(4, 2)}}, {false, 0x42, {at(4, 5)}},
        {false, 0x4b, {at(5, 2)}}, {false, 0x4c, {at(5, 5)}}, {false, 0x52, {at(6, 2)}}, {false, 0x5a, {at(0, 1)}},
        // Shift Z X C V B N M , . / Shift
        {false, 0x12, {LShift}}, {false, 0x1a, {at(1, 4)}}, {false, 0x22, {at(2, 7)}}, {false, 0x21, {at(2, 4)}},
        {false, 0x2a, {at(3, 7)}}, {false, 0x32, {B}}, {false, 0x31, {at(4, 7)}}, {false, 0x3a, {at(4, 4)}},
        {false, 0x41, {at(5, 7)}}, {false, 0x49, {at(5, 4)}}, {false, 0x4a, {at(6, 7)}}, {false, 0x59, {RShift}},
        // Ctrl Space Ctrl Esc
        {false, 0x14, {Commodore}}, {false, 0x29, {at(7, 4)}}, {true, 0x14, {Ctrl}}, {false, 0x76, {at(7, 7)}},
        // F1-F8
        {false, 0x05, {F1}}, {false, 0x06, {F1, LShift}}, {false, 0x04, {at(0, 5)}},
        {false, 0x0c, {at(0, 5), LShift}}, {false, 0x03, {at(0, 6)}}, {false, 0x0b, {at(0, 6), LShift}},
        {false, 0x83, {at(0, 3)}}, {false, 0x0a, {at(0, 3), LShift}},
        // Insert Home Delete, down up right left
        {true, 0x70, {at(6, 0)}}, {true, 0x6c, {at(6, 3)}}, {true, 0x71, {at(6, 6)}}, {true, 0x72, {Down}},
        {true, 0x75, {Down, LShift}}, {true, 0x74, {Right}}, {true, 0x6b, {Right, LShift}},
        // The keypad
        {false, 0x70, {at(4, 3)}}, {false, 0x69, {at(7, 0)}}, {false, 0x72, {at(7, 3)}}, {false, 0x7a, {at(1, 0)}},
        {false, 0x6b, {at(1, 3)}}, {false, 0x73, {at(2, 0)}}, {false, 0x74, {at(2, 3)}}, {false, 0x6c, {at(3, 0)}},
        {false, 0x75, {at(3, 3)}}, {false, 0x7d, {at(4, 0)}}, {false, 0x71, {at(5, 4)}}, {false, 0x79, {at(5, 0)}},
        {false, 0x7b, {at(5, 3)}}, {false, 0x7c, {at(6, 1)}}, {true, 0x4a, {at(6, 7)}}, {true, 0x5a, {at(0, 1)}},
    };
    for (const Case& c : cases) {
        SCOPED_TRACE(testing::Message() << (c.extended ? "E0 " : "") << std::hex << int(c.code));
        Held keys = c.keys;
        std::sort(keys.begin(), keys.end());
        EXPECT_EQ(c.extended ? poll({0xe0, c.code}) : poll({c.code}), keys);
        EXPECT_EQ(c.extended ? poll({0xe0, 0xf0, c.code}) : poll({0xf0, c.code}), Held{});
    }
}

TEST_F(Matrix, SequencesSplitBetweenPolls) {
    EXPECT_EQ(poll({0xe0}), Held{});
    EXPECT_EQ(poll({0x72}), Held{Down});
    EXPECT_EQ(poll({0xe0}), Held{Down});
    EXPECT_EQ(poll({0xf0}), Held{Down});
    EXPECT_EQ(poll({0x72}), Held{});
}

TEST_F(Matrix, TapIsDownForOnePoll) {
    EXPECT_EQ(poll({0x1c, 0xf0, 0x1c}), Held{A});
    EXPECT_EQ(poll(), Held{});
}

TEST_F(Matrix, TwiceTheSameKeyHasAGap) {
    EXPECT_EQ(poll({0x1c, 0xf0, 0x1c, 0x1c, 0xf0, 0x1c}), Held{A});
    EXPECT_EQ(poll(), Held{});
    EXPECT_EQ(poll(), Held{A});
    EXPECT_EQ(poll(), Held{});
}

TEST_F(Matrix, OneNewKeyAPoll) {
    EXPECT_EQ(poll({0x1c, 0x32}), Held{A});
    EXPECT_EQ(poll(), (Held{A, B}));
}

TEST_F(Matrix, ShiftStaysForItsKey) {
    EXPECT_EQ(poll({0x12, 0x1c, 0xf0, 0x12, 0xf0, 0x1c}), (Held{A, LShift}));
    EXPECT_EQ(poll(), Held{});
}

TEST_F(Matrix, ShiftComesAfterTheKeyBeforeIt) {
    EXPECT_EQ(poll({0x1c, 0x12}), Held{A});
    EXPECT_EQ(poll(), (Held{A, LShift}));
}

TEST_F(Matrix, TypematicRepeatIsOnePress) {
    for (int i = 0; i < 100; i++) EXPECT_EQ(poll({0x1c, 0x1c, 0x1c}), Held{A});
    EXPECT_EQ(poll({0xf0, 0x1c}), Held{});
}

TEST_F(Matrix, ShiftSurvivesAShiftedKey) {
    poll({0x12});
    poll({0xe0, 0x75});
    EXPECT_EQ(poll({0xe0, 0xf0, 0x75}), Held{LShift});
}

TEST_F(Matrix, UpThenDownIsANewPress) {
    poll({0xe0, 0x75});
    EXPECT_EQ(poll({0xe0, 0xf0, 0x75, 0xe0, 0x72}), Held{});
    EXPECT_EQ(poll(), Held{Down});
}

TEST_F(Matrix, MadeUpShiftsAreIgnored) {
    EXPECT_EQ(poll({0xe0, 0x12, 0xe0, 0x72}), Held{Down});
    EXPECT_EQ(poll({0xe0, 0xf0, 0x72, 0xe0, 0xf0, 0x12}), Held{});
    EXPECT_EQ(poll({0xe0, 0x59}), Held{});
}

TEST_F(Matrix, PauseIsNothing) {
    EXPECT_EQ(poll({0xe1, 0x14, 0x77, 0xe1}), Held{});
    EXPECT_EQ(poll({0xf0, 0x14, 0xf0, 0x77}), Held{});
    EXPECT_EQ(poll({0x1c}), Held{A});
}

TEST_F(Matrix, NoKeyboardReleasesEverything) {
    poll({0x1c, 0x32});
    const uint8_t nothing[12] = {0xff, 0x1c};
    feed(nothing);
    EXPECT_EQ(held(), Held{});
    EXPECT_EQ(poll(), Held{});
    poll({0xf0});
    feed(nothing);
    EXPECT_EQ(poll({0x1c}), Held{A});
}

TEST_F(Matrix, KeyboardResetOrOverrunReleasesEverything) {
    for (uint8_t code : {0xaa, 0x00, 0xff, 0xfc}) {
        EXPECT_EQ(poll({0x1c}), Held{A});
        EXPECT_EQ(poll({code}), Held{}) << int(code);
    }
}

TEST_F(Matrix, KeyboardResetOrLostKeysInsideAPause) {
    for (uint8_t code : {0xaa, 0x00}) {
        EXPECT_EQ(poll({0x1c}), Held{A});
        EXPECT_EQ(poll({0xe1, 0x14, code}), Held{}) << int(code);
        // Nothing is left to skip.
        EXPECT_EQ(poll({0x32}), Held{B}) << int(code);
        EXPECT_EQ(poll({0xf0, 0x32}), Held{}) << int(code);
    }
}

TEST_F(Matrix, AnswersToCommandsDoNotBreakASequence) {
    poll({0x1c});
    EXPECT_EQ(poll({0xf0, 0xfa, 0x1c}), Held{});
}

TEST_F(Matrix, OnlyTheCountedBytes) {
    const uint8_t one[12] = {1, 0x1c, 0x32};
    feed(one);
    EXPECT_EQ(poll(), Held{A});
}

TEST_F(Matrix, CountAboveElevenReleasesEverything) {
    for (int count = 12; count <= 255; count++) {
        EXPECT_EQ(poll({0x1c}), Held{A}) << count;
        const uint8_t reply[12] = {uint8_t(count), 0x32};
        feed(reply);
        EXPECT_EQ(held(), Held{}) << count;
        EXPECT_EQ(poll(), Held{}) << count;
    }
}

TEST_F(Matrix, FullQueueLeavesNothingStuck) {
    for (int i = 0; i < 100; i++) poll({0x1c, 0xf0, 0x1c, 0x1c, 0xf0, 0x1c, 0x1c, 0xf0, 0x1c});
    for (int i = 0; i < 100; i++) poll();
    EXPECT_EQ(held(), Held{});
}
