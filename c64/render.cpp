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

#include "c64/render.hh"

#include <stddef.h>

#include "c64/c64.hh"
#include "c64/palette.hh"

// VRAM, outside the two 368x240 buffers at x = 0:
//   384,0     256 CLUTs {clear, clear, b, c}, then 256 CLUTs {a, b}, a opaque
//   640,0     four texture pages of character sets, two sets per page, each set
//             64 texels high as one bit per pixel and 64 more as pixel pairs
//   768,0     two texture pages of sprites, 24x21 each
//   896,0     two texture pages of expanded sprites, up to 48x42 each
//   768,256   4096 CLUTs {clear, a, b, c}
// The GPU works through a frame's uploads before it draws anything with them.

namespace {

using c64::SpriteSeg;

uint32_t s_expand1[256];  // one texel per bit, 0 or 1
uint32_t s_expand2[256];  // two texels per pair of bits, 0 to 3

render::Stats s_stats;

constexpr uint32_t clut3(uint32_t a, uint32_t b, uint32_t c) {
    return ((256 + (a << 4) + b) << 6) | (48 + c);
}
constexpr uint32_t clutFront(uint32_t b, uint32_t c) { return (b << 6) | (24 + c); }
constexpr uint32_t clutPair(uint32_t a, uint32_t b) { return ((16 + a) << 6) | (24 + b); }
constexpr uint32_t tpage(uint32_t x, uint32_t y) { return 0xe1000400 | (x / 64) | (y / 256) << 4; }

inline uint32_t rgb24(uint32_t color) {
    const uint32_t v = c64::c_palette[color & 15];
    return ((v >> 16) & 0xff) | (v & 0xff00) | ((v & 0xff) << 16);
}

// The frame's primitives, as a DMA list laid out in drawing order. Frame N's
// list is being sent while frame N + 1 builds the other one.
constexpr uint32_t c_listWords = 24 * 1024;
constexpr uint32_t c_nodeWords = 14;  // what the GPU's FIFO takes at once
uint32_t s_list[2][c_listWords];
uint32_t s_parity;
uint32_t* s_node;  // header of the open node
uint32_t* s_at;
uint32_t* s_end;
uint32_t s_page;  // texture page in effect

struct Link {
    uintptr_t head;
    size_t getActualFragmentSize() const { return head >> 24; }
};

inline void closeNode() {
    *s_node = ((s_at - s_node - 1) << 24) | (reinterpret_cast<uintptr_t>(s_at) & 0xffffff);
    s_node = s_at++;
}

// Room for a primitive of n words. The slack at the end of the list means a
// primitive that does not fit is dropped whole.
inline uint32_t* emit(uint32_t n) {
    if (s_at >= s_end) {
        static uint32_t s_dropped[c_nodeWords];
        s_stats.dropped++;
        return s_dropped;
    }
    if (s_at + n > s_node + 1 + c_nodeWords) closeNode();
    uint32_t* p = s_at;
    s_at = p + n;
    return p;
}

inline void setPage(uint32_t page) {
    if (page == s_page) return;
    s_page = page;
    *emit(1) = page;
}

void openUpload(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    uint32_t* p = emit(3);
    p[0] = 0xa0000000;
    p[1] = (y << 16) | x;
    p[2] = (h << 16) | w;
    s_stats.uploads++;
}

// Whether an upload of this many words is sure to fit, with what a full screen
// takes after it. Half of one would have the GPU take what follows it for the rest.
constexpr uint32_t c_drawWords = 5 * 1024;
inline bool room(uint32_t words) { return s_at + words + words / 4 + c_drawWords < s_end; }

void rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t color) {
    uint32_t* p = emit(3);
    p[0] = 0x60000000 | rgb24(color);
    p[1] = (y << 16) | x;
    p[2] = (h << 16) | w;
}

// Raster lines [a, b) as at most two runs of screen lines.
template <typename F>
inline void visible(uint32_t a, uint32_t b, F&& f) {
    const uint32_t a0 = a < 31 ? 31 : a;
    if (a0 < b) f(a0 - 31, b - a0, a0 - a);
    const uint32_t b1 = b < 8 ? b : 8;
    if (a < b1) f(232 + a, b1 - a, 0u);
}

// Where the VIC-II's address a is in memory. The caller stays within 2K.
const uint8_t* vicMemory(uint32_t a) {
    if ((a & 0x7000) == 0x1000) return c64::g_chargen + (a & 0x0fff);
    return c64::ramAt(a);
}

// ---- Character sets ----
// A bitmap is drawn as four of these, 256 cells of 8 bytes each.

constexpr uint32_t c_sets = 8;
struct CharSet {
    uint32_t addr;
    uint32_t used;  // frame it was last drawn with
    uint8_t blank[256];
    uint32_t data[512];
};
CharSet s_sets[c_sets];

inline uint32_t setPageWord(uint32_t set) { return tpage(640 + (set & 2) * 32, (set & 4) * 64); }
inline uint32_t setV(uint32_t set) { return (set & 1) * 128; }

void uploadGlyph(uint32_t set, uint32_t code, const uint8_t* rows) {
    const uint32_t x = 640 + (set & 2) * 32 + (code & 31) * 2;
    const uint32_t y = (set & 4) * 64 + setV(set) + (code >> 5) * 8;
    const uint32_t* table = s_expand1;
    for (uint32_t pass = 0; pass < 2; pass++) {
        openUpload(x, y + pass * 64, 2, 8);
        uint32_t* p = emit(8);
        for (uint32_t r = 0; r < 8; r++) p[r] = table[rows[r]];
        table = s_expand2;
    }
}

// The whole set, when that is less than its glyphs one by one.
void uploadSet(uint32_t set) {
    openUpload(640 + (set & 2) * 32, (set & 4) * 64 + setV(set), 64, 128);
    const uint8_t* data = reinterpret_cast<const uint8_t*>(s_sets[set].data);
    const uint32_t* table = s_expand1;
    for (uint32_t pass = 0; pass < 2; pass++) {
        for (uint32_t y = 0; y < 64; y++) {
            const uint8_t* from = data + (y >> 3) * 256 + (y & 7);
            for (uint32_t c = 0; c < 32; c += 8) {
                uint32_t* p = emit(8);
                for (uint32_t k = 0; k < 8; k++, from += 8) p[k] = table[*from];
            }
        }
        table = s_expand2;
    }
}

// The set holding the characters at addr, brought up to date with memory.
uint32_t findSet(uint32_t addr) {
    uint32_t best = c_sets, oldest = ~0u;
    for (uint32_t i = 0; i < c_sets; i++) {
        CharSet& s = s_sets[i];
        if (s.addr == addr) {
            if (s.used == c64::g_frame) return i;
            best = i;
            break;
        }
        // A slot already drawn with this frame is referenced by an earlier
        // strip; evicting it would re-upload under that strip.
        if (s.used != c64::g_frame && s.used < oldest) {
            oldest = s.used;
            best = i;
        }
    }
    if (best == c_sets) {
        // More than c_sets charsets in one frame. Draw the new row with slot 0
        // rather than overwrite a referenced slot: the new row is wrong, the
        // earlier rows stay right.
        s_stats.dropped++;
        return 0;
    }
    CharSet& s = s_sets[best];
    s.addr = addr;
    s.used = c64::g_frame;
    const uint32_t* from = reinterpret_cast<const uint32_t*>(vicMemory(addr));
    static uint8_t s_changed[256];
    uint32_t changed = 0;
    for (uint32_t c = 0; c < 256; c++) {
        const uint32_t w0 = from[c * 2], w1 = from[c * 2 + 1];
        if (w0 == s.data[c * 2] && w1 == s.data[c * 2 + 1]) continue;
        s.data[c * 2] = w0;
        s.data[c * 2 + 1] = w1;
        s.blank[c] = (w0 | w1) == 0;
        s_changed[changed++] = c;
    }
    if (!room(changed > 180 ? 64 * 64 + 4 : changed * 22)) {
        // Next time, then.
        s_stats.dropped++;
        for (uint32_t i = 0; i < changed; i++) s.data[s_changed[i] * 2] ^= ~0u;
    } else if (changed > 180) {
        uploadSet(best);
    } else {
        for (uint32_t i = 0; i < changed; i++) {
            const uint32_t c = s_changed[i];
            uploadGlyph(best, c, reinterpret_cast<const uint8_t*>(&s.data[c * 2]));
        }
    }
    return best;
}

// ---- Sprite shapes ----

constexpr uint32_t c_small = 240, c_big = 60;
struct Texture {
    uint32_t key;
    uint32_t used;
    uint32_t data[16];
};
Texture s_textures[c_small + c_big];
uint32_t s_nextSmall, s_nextBig;
uint8_t s_smallAt[1024][2];  // the slot last given to a shape address

inline void texturePlace(uint32_t slot, uint32_t& page, uint32_t& u, uint32_t& v) {
    if (slot < c_small) {
        const uint32_t n = slot % 120;
        page = tpage(slot < 120 ? 768 : 832, 0);
        u = (n % 10) * 24;
        v = (n / 10) * 21;
    } else {
        const uint32_t n = (slot - c_small) % 30;
        page = tpage(slot < c_small + 30 ? 896 : 960, 0);
        u = (n % 5) * 48;
        v = (n / 5) * 42;
    }
}

inline uint32_t doubled(uint32_t four) {
    uint32_t w = 0;
    for (uint32_t i = 0; i < 4; i++) w |= ((four >> (i * 4)) & 15) * 0x11 << (i * 8);
    return w;
}

void uploadShape(uint32_t slot, const uint32_t* data, uint32_t flags) {
    uint32_t page, u, v;
    texturePlace(slot, page, u, v);
    const uint32_t ex = (flags & c64::c_sprExpandX) ? 1 : 0, ey = (flags & c64::c_sprExpandY) ? 1 : 0;
    openUpload((page & 15) * 64 + u / 4, v, 6 << ex, 21 << ey);
    const uint32_t* table = (flags & c64::c_sprMulticolor) ? s_expand2 : s_expand1;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(data);
    for (uint32_t r = 0; r < 21; r++, p += 3) {
        for (uint32_t again = 0; again <= ey; again++) {
            if (!ex) {
                uint32_t* q = emit(3);
                q[0] = table[p[0]];
                q[1] = table[p[1]];
                q[2] = table[p[2]];
            } else {
                uint32_t* q = emit(6);
                for (uint32_t k = 0; k < 3; k++) {
                    const uint32_t w = table[p[k]];
                    q[k * 2] = doubled(w & 0xffff);
                    q[k * 2 + 1] = doubled(w >> 16);
                }
            }
        }
    }
}

inline bool sameShape(const uint32_t* a, const uint32_t* b) {
    uint32_t d = 0;
    for (uint32_t i = 0; i < 16; i++) d |= a[i] ^ b[i];
    return d == 0;
}

constexpr uint32_t c_noSlot = ~0u;

uint32_t takeSlot(uint32_t& next, uint32_t base, uint32_t count) {
    for (uint32_t tries = 0; tries < count; tries++) {
        const uint32_t s = base + next;
        if (++next == count) next = 0;
        if (s_textures[s].used != c64::g_frame) return s;
    }
    return c_noSlot;  // every slot in the pool is referenced by this frame
}

uint32_t findTexture(const SpriteSeg& g) {
    const c64::Shape& sh = c64::g_shapes[g.shape];
    const uint32_t flags = g.flags & (c64::c_sprMulticolor | c64::c_sprExpandX | c64::c_sprExpandY);
    const uint32_t key = sh.addr | flags | 0x80000000;
    uint32_t slot;
    if (!(flags & (c64::c_sprExpandX | c64::c_sprExpandY))) {
        uint8_t& at = s_smallAt[sh.addr >> 6][flags];
        slot = at;
        if (s_textures[slot].key != key ||
            (s_textures[slot].used == c64::g_frame && !sameShape(s_textures[slot].data, sh.data))) {
            const uint32_t s = takeSlot(s_nextSmall, 0, c_small);
            if (s == c_noSlot) {
                s_stats.dropped++;
                return c_noSlot;
            }
            slot = at = s;
        }
    } else {
        slot = c_small;
        while (slot < c_small + c_big && !(s_textures[slot].key == key && sameShape(s_textures[slot].data, sh.data))) slot++;
        if (slot == c_small + c_big) {
            slot = takeSlot(s_nextBig, c_small, c_big);
            if (slot == c_noSlot) {
                s_stats.dropped++;
                return c_noSlot;
            }
        }
    }
    Texture& t = s_textures[slot];
    if (t.key != key || !sameShape(t.data, sh.data)) {
        t.key = key;
        __builtin_memcpy(t.data, sh.data, sizeof(t.data));
        if (room(256)) {
            uploadShape(slot, t.data, flags);
        } else {
            s_stats.dropped++;
            t.key = 0;
        }
    }
    t.used = c64::g_frame;
    return slot;
}

// ---- The frame ----

// Part of a text row over which nothing it depends on changes.
struct Strip {
    uint16_t line;  // first raster line
    uint8_t lines;
    uint8_t rc;  // row of the characters at that line
    uint8_t row;
    uint8_t set[2];  // a bitmap row can need two
    uint8_t scroll;
    enum Mode : uint8_t { Text, Multi, Bitmap, MultiBitmap, Extended } mode;  // as ECM, BMM, MCM
    uint8_t bg[4];
    uint32_t addr;
};
constexpr uint32_t c_maxStrips = 224;
Strip s_strips[c_maxStrips];
uint32_t s_stripCount;

struct Bar {
    uint16_t y, h;
    uint8_t color, kind;  // 0 full width, 1 the sides at 40 columns, 2 at 38
};
constexpr uint32_t c_maxBars = 320;
Bar s_bars[c_maxBars];
uint32_t s_barCount;

void bar(uint32_t a, uint32_t b, uint32_t color, uint32_t kind) {
    visible(a, b, [&](uint32_t y, uint32_t h, uint32_t) {
        if (s_barCount) {
            Bar& l = s_bars[s_barCount - 1];
            if (l.y + l.h == (int)y && l.color == color && l.kind == kind) {
                l.h += h;
                return;
            }
        }
        if (s_barCount < c_maxBars) s_bars[s_barCount++] = {uint16_t(y), uint16_t(h), uint8_t(color), uint8_t(kind)};
    });
}

inline uint32_t windowTop(uint8_t d011) { return (d011 & 0x08) ? 51 : 55; }
inline uint32_t windowBottom(uint8_t d011) { return (d011 & 0x08) ? 251 : 247; }

inline uint32_t spanEnd(uint32_t i) {
    return i + 1 < c64::g_spanCount ? c64::g_spans[i + 1].line : c64::c_linesPerFrame;
}

void findStrips() {
    const c64::Span* sp = c64::g_spans;
    s_stripCount = 0;
    uint32_t si = 0;
    for (uint32_t r = 0; r < c64::g_rowCount; r++) {
        const uint32_t start = c64::g_rowLine[r];
        uint32_t end = start + 8;
        if (r + 1 < c64::g_rowCount && c64::g_rowLine[r + 1] < end) end = c64::g_rowLine[r + 1];
        while (si + 1 < c64::g_spanCount && sp[si + 1].line <= start) si++;
        Strip* open = nullptr;
        for (uint32_t k = si; k < c64::g_spanCount && sp[k].line < end; k++) {
            const c64::Span& s = sp[k];
            uint32_t a = s.line > start ? s.line : start;
            uint32_t b = spanEnd(k) < end ? spanEnd(k) : end;
            const uint32_t top = windowTop(s.d011), bottom = windowBottom(s.d011);
            if (a < top) a = top;
            if (b > bottom) b = bottom;
            const uint32_t mode = ((s.d011 >> 4) & 6) | ((s.d016 >> 4) & 1);
            if (!(s.d011 & 0x10) || a >= b || mode > Strip::Extended) {
                open = nullptr;
                continue;
            }
            Strip t;
            t.line = a;
            t.lines = b - a;
            t.rc = a - start;
            t.row = r;
            t.scroll = s.d016 & 7;
            t.mode = Strip::Mode(mode);
            t.bg[0] = s.d021 & 15;
            t.bg[1] = s.d022 & 15;
            t.bg[2] = s.d023 & 15;
            t.bg[3] = s.d024 & 15;
            t.addr = (s.bank << 14) | ((s.d018 & ((mode & 2) ? 0x08 : 0x0e)) << 10);
            if (open && open->line + open->lines == (int)a && open->addr == t.addr && open->scroll == t.scroll &&
                open->mode == t.mode &&
                (t.mode == Strip::Text || (t.mode & 2) || (open->bg[1] == t.bg[1] && open->bg[2] == t.bg[2] &&
                                           (t.mode == Strip::Multi || (open->bg[0] == t.bg[0] && open->bg[3] == t.bg[3]))))) {
                open->lines += t.lines;
                continue;
            }
            if (s_stripCount == c_maxStrips) return;
            open = &s_strips[s_stripCount++];
            *open = t;
        }
    }
}

// What the inner loop of drawStrip looks up for every character, in the
// scratchpad.
struct Lookup {
    uint32_t look[16];
    uint8_t blank[256];
};
#ifdef C64_REF
Lookup s_lookup;
#else
__attribute__((section(".scratchpad"))) Lookup s_lookup;
#endif
uint32_t s_blankOf;  // the set whose blank[] it holds

// Characters [from, to) of a strip. With `front`, only the pixels a sprite
// behind the graphics does not cover.
void drawStrip(const Strip& t, uint32_t from, uint32_t to, bool front) {
    const uint8_t* codes = c64::g_rowCodes[t.row];
    const uint8_t* colors = c64::g_rowColors[t.row];
    uint32_t xy = ((t.line - 31) << 16) | (24 + t.scroll + from * 8);
    const uint32_t wh = (t.lines << 16) | 8;
    auto cell = [&](uint32_t clut, uint32_t v, uint32_t glyph) {
        uint32_t* p = emit(4);
        p[0] = 0x65808080;
        p[1] = xy;
        p[2] = (clut << 16) | ((v + (glyph >> 5) * 8) << 8) | ((glyph & 31) * 8);
        p[3] = wh;
    };
    if (t.mode & 2) {
        uint32_t vc = t.row * 40 + from;
        const uint32_t first = (t.row * 40) >> 8;
        for (uint32_t i = from; i < to; i++, vc++, xy += 8) {
            const uint32_t set = t.set[(vc >> 8) - first];
            const uint32_t glyph = vc & 255, hi = codes[i] >> 4, lo = codes[i] & 15;
            const bool blank = s_sets[set].blank[glyph];
            const uint32_t v = setV(set) + t.rc;
            if (blank && (front || t.mode == Strip::MultiBitmap)) continue;
            setPage(setPageWord(set));
            if (t.mode == Strip::Bitmap) {
                cell(front ? clut3(hi, 0, 0) : clutPair(lo, hi), v, glyph);
            } else {
                cell(front ? clutFront(lo, colors[i]) : clut3(hi, lo, colors[i]), v + 64, glyph);
            }
        }
        return;
    }
    setPage(setPageWord(t.set[0]));
    const uint32_t v = setV(t.set[0]) + t.rc;
    if (t.mode == Strip::Extended) {
        for (uint32_t i = from; i < to; i++, xy += 8) {
            const uint32_t clut = front ? clut3(colors[i], 0, 0) : clutPair(t.bg[codes[i] >> 6], colors[i]);
            cell(clut, v, codes[i] & 63);
        }
        return;
    }
    // Most of a frame goes through here, so everything that depends on the colour
    // is worked out once, and the primitives are written without emit().
    if (s_blankOf != t.set[0]) {
        s_blankOf = t.set[0];
        __builtin_memcpy(s_lookup.blank, s_sets[t.set[0]].blank, 256);
    }
    const uint8_t* const blank = s_lookup.blank;
    uint32_t* const look = s_lookup.look;
    const uint32_t multi = front ? clutFront(t.bg[2], 0) : clut3(t.bg[1], t.bg[2], 0);
    for (uint32_t c = 0; c < 16; c++) {
        if (t.mode != Strip::Multi) {
            look[c] = (clut3(c, 0, 0) << 16) | (v << 8);
        } else if (c & 8) {
            look[c] = ((multi + (c & 7)) << 16) | ((v + 64) << 8);
        } else {
            look[c] = (clut3(c, 0, 0) << 16) | (v << 8);
        }
    }
    if (s_at + 40 * 5 >= s_end) {
        s_stats.dropped += to - from;
        return;
    }
    closeNode();
    // A whole character has a shorter command of its own.
    const uint32_t words = t.lines == 8 ? 3 : 4;
    const uint32_t command = t.lines == 8 ? 0x75808080 : 0x65808080;
    uint32_t* p = s_at;
    uint32_t* full = p + c_nodeWords - words;
    auto put = [&](uint32_t code, uint32_t color) {
        if (blank[code]) return;
        if (p > full) {
            s_at = p;
            closeNode();
            p = s_at;
            full = p + c_nodeWords - words;
        }
        p[0] = command;
        p[1] = xy;
        p[2] = look[color] | ((code & 0xe0) << 6) | ((code & 31) << 3);
        if (words == 4) p[3] = wh;
        p += words;
    };
    if (from == 0 && to == 40) {
        // Four at a time, and most of the sky is one blank character.
        const uint32_t* const code4 = reinterpret_cast<const uint32_t*>(codes);
        const uint32_t* const color4 = reinterpret_cast<const uint32_t*>(colors);
        for (uint32_t i = 0; i < 10; i++) {
            uint32_t k = code4[i];
            if (blank[k & 255] && k == (k & 255) * 0x01010101) {
                xy += 32;
                continue;
            }
            uint32_t c = color4[i];
            for (uint32_t n = 0; n < 4; n++, k >>= 8, c >>= 8, xy += 8) put(k & 255, c & 255);
        }
    } else {
        for (uint32_t i = from; i < to; i++, xy += 8) put(codes[i], colors[i]);
    }
    s_at = p;
}

uint16_t s_slotOf[c64::c_maxSpriteSegs];

inline int32_t screenX(const SpriteSeg& g) { return g.x >= 480 ? (int32_t)g.x - 512 : g.x; }

void drawSprite(uint32_t i) {
    if (s_slotOf[i] == uint16_t(c_noSlot)) return;  // dropped: the texture pool was full
    const SpriteSeg& g = c64::g_sprites[i];
    uint32_t page, u, v;
    texturePlace(s_slotOf[i], page, u, v);
    const uint32_t w = (g.flags & c64::c_sprExpandX) ? 48 : 24;
    const bool ey = g.flags & c64::c_sprExpandY;
    v += ey ? g.row2 : g.row2 >> 1;
    const uint32_t clut = (g.flags & c64::c_sprMulticolor) ? clut3(g.mm0, g.color, g.mm1) : clut3(g.color, 0, 0);
    visible(g.line, g.line + g.lines, [&](uint32_t y, uint32_t h, uint32_t skip) {
        setPage(page);
        uint32_t* p = emit(4);
        p[0] = 0x65808080;
        p[1] = (y << 16) | (screenX(g) & 0xffff);
        p[2] = (clut << 16) | ((v + skip) << 8) | u;
        p[3] = (h << 16) | w;
    });
}

// The graphics' own pixels again, over a sprite that goes behind them.
void drawFront(const SpriteSeg& g) {
    const int32_t x0 = screenX(g), x1 = x0 + ((g.flags & c64::c_sprExpandX) ? 48 : 24);
    for (uint32_t k = 0; k < s_stripCount; k++) {
        const Strip& t = s_strips[k];
        if (t.line >= g.line + g.lines || t.line + t.lines <= g.line) continue;
        const int32_t left = 24 + t.scroll;
        int32_t from = (x0 - left) >> 3, to = (x1 - left + 7) >> 3;
        if (from < 0) from = 0;
        if (to > 40) to = 40;
        if (from >= to) continue;
        Strip part = t;
        if (part.line < g.line) {
            part.rc += g.line - part.line;
            part.lines -= g.line - part.line;
            part.line = g.line;
        }
        if (part.line + part.lines > g.line + g.lines) part.lines = g.line + g.lines - part.line;
        drawStrip(part, from, to, true);
    }
}

// Lines [a, b) of the window with no text row on them, which show the last byte
// of the VIC-II's bank over and over in black.
void drawIdle(const c64::Span& s, uint32_t a, uint32_t b) {
    if (s.d011 & 0x40) return;
    const uint32_t bits = *vicMemory((s.bank << 14) | 0x3fff);
    const bool bitmap = s.d011 & 0x20, multi = s.d016 & 0x10;
    if (bitmap && !multi) {
        rect(24, a - 31, 320, b - a, 0);
        return;
    }
    if (!bits) return;
    const uint32_t left = 24 + (s.d016 & 7);
    if (bits == 0xff) {
        rect(left, a - 31, 344 - left, b - a, 0);
        return;
    }
    for (uint32_t x = left; x < 344; x += 8) {
        for (uint32_t k = 0; k < 8; k++) {
            const bool on = (bitmap ? (bits >> (6 - (k & 6))) & 3 : (bits >> (7 - k)) & 1) != 0;
            if (on) rect(x + k, a - 31, 1, b - a, 0);
        }
    }
}

// The parts of a window span between text rows.
void drawIdleParts(const c64::Span& s, uint32_t a, uint32_t b) {
    for (uint32_t r = 0; r < c64::g_rowCount && a < b; r++) {
        const uint32_t row = c64::g_rowLine[r];
        if (row >= b) break;
        if (row > a) drawIdle(s, a, row);
        if (row + 8 > a) a = row + 8;
    }
    if (a < b) drawIdle(s, a, b);
}

void build() {
    // Textures first.
    findStrips();
    s_blankOf = c_sets;
    for (uint32_t i = 0; i < s_stripCount; i++) {
        Strip& t = s_strips[i];
        if (t.mode & 2) {
            const uint32_t vc = t.row * 40;
            t.set[0] = findSet(t.addr + (vc >> 8) * 2048);
            t.set[1] = findSet(t.addr + ((vc + 39) >> 8) * 2048);
        } else {
            t.set[0] = findSet(t.addr);
        }
    }
    const uint32_t sprites = c64::g_spriteCount;
    bool behind = false;
    for (uint32_t i = 0; i < sprites; i++) {
        s_slotOf[i] = findTexture(c64::g_sprites[i]);
        behind |= (c64::g_sprites[i].flags & c64::c_sprBehind) != 0;
    }
    *emit(1) = 0x01000000;

    // Background, and the border kept for last.
    s_barCount = 0;
    int32_t runY = -1;
    uint32_t runH = 0, runColor = 0;
    for (uint32_t i = 0; i < c64::g_spanCount; i++) {
        const c64::Span& s = c64::g_spans[i];
        const uint32_t a = s.line, b = spanEnd(i), border = s.d020 & 15;
        if (!(s.d011 & 0x10)) {
            bar(a, b, border, 0);
            continue;
        }
        const uint32_t top = windowTop(s.d011), bottom = windowBottom(s.d011);
        if (a < top) bar(a, b < top ? b : top, border, 0);
        const uint32_t wa = a > top ? a : top, wb = b < bottom ? b : bottom;
        if (wa < wb) {
            bar(wa, wb, border, (s.d016 & 8) ? 1 : 2);
            // ECM with either of the other mode bits shows black.
            const uint32_t color = ((s.d011 & 0x40) && ((s.d011 & 0x20) || (s.d016 & 0x10))) ? 0 : s.d021 & 15;
            if (runY >= 0 && color == runColor && runY + runH == wa) {
                runH += wb - wa;
            } else {
                if (runY >= 0) rect(24, runY - 31, 320, runH, runColor);
                runY = wa;
                runH = wb - wa;
                runColor = color;
            }
        }
        if (b > bottom) bar(a > bottom ? a : bottom, b, border, 0);
    }
    if (runY >= 0) rect(24, runY - 31, 320, runH, runColor);

    for (uint32_t i = 0; i < c64::g_spanCount; i++) {
        const c64::Span& s = c64::g_spans[i];
        if (!(s.d011 & 0x10)) continue;
        const uint32_t top = windowTop(s.d011), bottom = windowBottom(s.d011);
        const uint32_t a = s.line > top ? s.line : top, b = spanEnd(i) < bottom ? spanEnd(i) : bottom;
        if (a < b) drawIdleParts(s, a, b);
    }
    for (uint32_t i = 0; i < s_stripCount; i++) drawStrip(s_strips[i], 0, 40, false);

    // Sprite 0 is the frontmost.
    if (behind) {
        for (int32_t n = 7; n >= 0; n--) {
            for (uint32_t i = 0; i < sprites; i++) {
                if (c64::g_sprites[i].sprite == n && (c64::g_sprites[i].flags & c64::c_sprBehind)) drawSprite(i);
            }
        }
        for (uint32_t i = 0; i < sprites; i++) {
            if (c64::g_sprites[i].flags & c64::c_sprBehind) drawFront(c64::g_sprites[i]);
        }
    }
    for (int32_t n = 7; n >= 0; n--) {
        for (uint32_t i = 0; i < sprites; i++) {
            if (c64::g_sprites[i].sprite == n && !(c64::g_sprites[i].flags & c64::c_sprBehind)) drawSprite(i);
        }
    }

    for (uint32_t i = 0; i < s_barCount; i++) {
        const Bar& b = s_bars[i];
        if (b.kind == 0) {
            rect(0, b.y, render::c_width, b.h, b.color);
        } else {
            const uint32_t left = b.kind == 1 ? 24 : 31, right = b.kind == 1 ? 344 : 335;
            rect(0, b.y, left, b.h, b.color);
            rect(right, b.y, render::c_width - right, b.h, b.color);
        }
    }
}

}  // namespace

const render::Stats& render::stats() { return s_stats; }

void render::init(psyqo::GPU& gpu, const uint8_t* chargen) {
    for (uint32_t b = 0; b < 256; b++) {
        uint32_t w1 = 0, w2 = 0;
        for (uint32_t k = 0; k < 8; k++) {
            if (b & (0x80 >> k)) w1 |= 1u << (k * 4);
            w2 |= ((b >> (6 - (k & 6))) & 3) << (k * 4);
        }
        s_expand1[b] = w1;
        s_expand2[b] = w2;
    }
    uint16_t color[16];
    for (uint32_t i = 0; i < 16; i++) color[i] = c64::bgr15(c64::c_palette[i]);
    alignas(4) static uint16_t row[256];
    auto upload = [&](uint32_t x, uint32_t y) {
        psyqo::Rect r;
        r.pos = {{.x = int16_t(x), .y = int16_t(y)}};
        r.size = {{.w = 256, .h = 1}};
        gpu.uploadToVRAM(row, r);
    };
    for (uint32_t i = 0; i < 256; i++) row[i] = 0;
    for (uint32_t ab = 0; ab < 256; ab++) {
        for (uint32_t c = 0; c < 16; c++) {
            row[c * 16 + 1] = color[ab >> 4];
            row[c * 16 + 2] = color[ab & 15];
            row[c * 16 + 3] = color[c];
        }
        upload(768, 256 + ab);
    }
    for (uint32_t b = 0; b < 16; b++) {
        for (uint32_t c = 0; c < 16; c++) {
            row[c * 16 + 1] = 0;
            row[c * 16 + 2] = color[b];
            row[c * 16 + 3] = color[c];
        }
        upload(384, b);
    }
    for (uint32_t a = 0; a < 16; a++) {
        for (uint32_t b = 0; b < 16; b++) {
            row[b * 16] = color[a];
            row[b * 16 + 1] = color[b];
        }
        upload(384, 16 + a);
    }
    for (uint32_t i = 0; i < c_sets; i++) {
        s_sets[i].addr = ~0u;
        // Nothing drawn yet, as an empty set.
        for (auto& b : s_sets[i].blank) b = 1;
    }
}

void render::frame(psyqo::GPU& gpu) {
    s_parity ^= 1;
    s_node = s_list[s_parity];
    s_at = s_node + 1;
    s_end = s_node + c_listWords - 16;
    s_page = 0;
    Link* first = reinterpret_cast<Link*>(s_node);
    build();
    s_stats.words = s_at - s_list[s_parity];
    // The last node is the one psyqo links onwards.
    *s_node = (s_at - s_node - 1) << 24;
    gpu.chain(first, reinterpret_cast<Link*>(s_node));
}
