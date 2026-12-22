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

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../c64/palette.hh"
#include "psyqo/gpu.hh"

void psyqo::GPU::uploadToVRAM(const uint16_t* data, Rect r) {
    for (int y = 0; y < r.size.h; y++) memcpy(&m_vram[r.pos.y + y][r.pos.x], data + y * r.size.w, r.size.w * 2);
}

void psyqo::GPU::list(const uint32_t* first, const uint32_t* last) {
    for (const uint32_t* n = first;;) {
        const uint32_t count = *n >> 24;
        if (count > 14) {
            fprintf(stderr, "node of %u words\n", count);
            exit(1);
        }
        for (uint32_t i = 1; i <= count; i++) word(n[i]);
        if (n == last) break;
        n += count + 1;
    }
    if (m_have || m_copy) {
        fprintf(stderr, "list ends inside a command\n");
        exit(1);
    }
}

void psyqo::GPU::word(uint32_t w) {
    if (m_copy) {
        for (uint32_t k = 0; k < 2; k++, m_done++) m_vram[m_cy + m_done / m_cw][m_cx + m_done % m_cw] = w >> (k * 16);
        m_copy--;
        return;
    }
    m_cmd[m_have++] = w;
    const uint32_t op = m_cmd[0] >> 24;
    const uint32_t need = op == 0x01 || op == 0xe1 ? 1 : op == 0x60 || op == 0x75 || op == 0xa0 ? 3 : op == 0x65 ? 4 : 0;
    if (!need) {
        fprintf(stderr, "command %08x\n", w);
        exit(1);
    }
    if (m_have < need) return;
    m_have = 0;
    if (op == 0xe1) m_page = w;
    if (op == 0x75) m_cmd[3] = 8 << 16 | 8;
    if (op == 0x60 || op == 0x65 || op == 0x75) draw(op != 0x60);
    if (op == 0xa0) {
        m_cx = m_cmd[1] & 0xffff;
        m_cy = m_cmd[1] >> 16;
        m_cw = m_cmd[2] & 0xffff;
        m_copy = m_cw * (m_cmd[2] >> 16) / 2;
        m_done = 0;
    }
}

void psyqo::GPU::draw(bool textured) {
    const int32_t x0 = int16_t(m_cmd[1]), y0 = int16_t(m_cmd[1] >> 16);
    const uint32_t size = m_cmd[textured ? 3 : 2], w = size & 0xffff, h = size >> 16;
    const uint32_t c = m_cmd[0];
    const uint16_t flat = ((c >> 3) & 31) | (((c >> 11) & 31) << 5) | (((c >> 19) & 31) << 10);
    const uint16_t* clut = &m_vram[(m_cmd[2] >> 22) & 511][((m_cmd[2] >> 16) & 63) * 16];
    const uint32_t px = (m_page & 15) * 64, py = ((m_page >> 4) & 1) * 256;
    for (uint32_t j = 0; j < h; j++) {
        for (uint32_t i = 0; i < w; i++) {
            const int32_t x = x0 + i, y = y0 + j;
            if (x < 0 || x >= 368 || y < 0 || y >= 240) continue;
            uint16_t out = flat;
            if (textured) {
                const uint32_t u = (m_cmd[2] + i) & 255, v = ((m_cmd[2] >> 8) + j) & 255;
                out = clut[(m_vram[py + v][px + u / 4] >> ((u & 3) * 4)) & 15];
                if (!out) continue;
            }
            m_vram[y][x] = out;
        }
    }
}

void psyqo::GPU::picture(uint8_t* out) const {
    static uint8_t s_index[32768];
    static bool s_ready;
    if (!s_ready) {
        memset(s_index, 0xff, sizeof(s_index));
        for (uint32_t i = 0; i < 16; i++) s_index[c64::bgr15(c64::c_palette[i]) & 0x7fff] = i;
        s_ready = true;
    }
    for (uint32_t y = 0; y < 240; y++) {
        for (uint32_t x = 0; x < 368; x++) *out++ = s_index[m_vram[y][x] & 0x7fff];
    }
}
