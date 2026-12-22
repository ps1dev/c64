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

// Stands in for psyqo's GPU class on the host: enough of it to run
// c64/render.cpp, with a rasterizer for the few GPU commands that uses.

#pragma once

#include <stdint.h>

namespace psyqo {

struct Rect {
    struct {
        struct {
            int16_t x, y;
        };
    } pos;
    struct {
        struct {
            int16_t w, h;
        };
    } size;
};

class GPU {
  public:
    void uploadToVRAM(const uint16_t* data, Rect r);
    // Draws a list right away. The nodes of render.cpp's lists follow each
    // other in memory.
    template <typename A, typename B>
    void chain(A* first, B* last) {
        list(reinterpret_cast<const uint32_t*>(first), reinterpret_cast<const uint32_t*>(last));
    }
    // One colour index per pixel of the 368x240 picture, 255 for any other colour.
    void picture(uint8_t* out) const;

  private:
    void list(const uint32_t* first, const uint32_t* last);
    void word(uint32_t w);
    void draw(bool textured);
    uint16_t m_vram[512][1024] = {};
    uint32_t m_cmd[4], m_have = 0, m_page = 0;
    uint32_t m_copy = 0, m_cx, m_cy, m_cw, m_done;  // words left of an upload
};

}  // namespace psyqo
