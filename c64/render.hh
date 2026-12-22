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

#pragma once

#include <stdint.h>

#include "psyqo/gpu.hh"

namespace render {

// The screen is 368 pixels wide with sprite X 0 in column 0, which puts the
// display window at 24. Raster 31 to 262 are lines 0 to 231, and raster 0 to 7
// are lines 232 to 239; the lines in between are vertical blank.
static constexpr uint32_t c_width = 368;

void init(psyqo::GPU& gpu, const uint8_t* chargen);

// Build the picture of the frame c64::runFrame just ran and chain it, so it is
// sent at the flip and drawn during the next frame.
void frame(psyqo::GPU& gpu);

struct Stats {
    uint32_t words, uploads, dropped;
};
const Stats& stats();

}  // namespace render
