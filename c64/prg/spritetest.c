/* A sprite exercise with no input, for comparing the PlayStation renderer with
   the host reference frame by frame. Deterministic: every position comes from a
   counter, so a given frame is the same picture every run.

   Sprite 0: a single-colour diamond, moves right, in front of the text.
   Sprite 1: a multicolour block, expanded in X and Y, moves left, behind.
   Sprite 2 and 3: two single-colour bars that cross each other so they collide;
   when $D01E reports them touching, the border goes white for that frame. */
#include <string.h>

#define VIC ((unsigned char*)0xd000)
#define SPR ((unsigned char*)0x3000) /* sprite shapes, bank 0 */
#define SCREEN ((unsigned char*)0x0400)
#define COLOR ((unsigned char*)0xd800)

static void shape(unsigned char n, unsigned char fill) {
    unsigned char* p = SPR + n * 64;
    unsigned i;
    for (i = 0; i < 63; i++) p[i] = fill;
    p[63] = 0;
}

static void diamond(unsigned char n) {
    unsigned char* p = SPR + n * 64;
    static const unsigned char row[21] = {0x01, 0x03, 0x07, 0x0f, 0x1f, 0x3f, 0x7f, 0xff, 0xff, 0xff, 0xff,
                                          0xff, 0xff, 0x7f, 0x3f, 0x1f, 0x0f, 0x07, 0x03, 0x01, 0x00};
    unsigned i;
    for (i = 0; i < 21; i++) {
        p[i * 3] = row[i];
        p[i * 3 + 1] = 0xff;
        p[i * 3 + 2] = row[i] << 0;
    }
}

int main(void) {
    unsigned t = 0;
    unsigned i;
    /* Screen pointer at $0400, charset the ROM upper-case set, sprites at $3000
       => pointer bytes $07f8.. = $3000/64 = 192. */
    memset(SCREEN, 0x20, 1000);
    for (i = 0; i < 40; i++) {
        SCREEN[12 * 40 + i] = 1 + (i % 26); /* a row of letters, to see priority */
        COLOR[12 * 40 + i] = 14;
    }
    diamond(0);
    shape(1, 0xdb); /* 11011011 -> multicolour pairs 01/10 pattern */
    shape(2, 0xff);
    shape(3, 0xff);
    for (i = 0; i < 4; i++) SCREEN[0x3f8 + i] = 192 + i;

    VIC[0x20] = 14;
    VIC[0x21] = 6;
    VIC[0x27] = 7;  /* sprite 0 yellow */
    VIC[0x28] = 0;  /* sprite 1 colour (multicolour foreground) */
    VIC[0x25] = 2;  /* multicolour 0 */
    VIC[0x26] = 10; /* multicolour 1 */
    VIC[0x29] = 3;  /* sprite 2 cyan */
    VIC[0x2a] = 4;  /* sprite 3 purple */
    VIC[0x1c] = 0x02; /* sprite 1 multicolour */
    VIC[0x1d] = 0x02; /* sprite 1 expand X */
    VIC[0x17] = 0x02; /* sprite 1 expand Y */
    VIC[0x1b] = 0x02; /* sprite 1 behind the text */
    VIC[0x15] = 0x0f; /* sprites 0-3 on */

    for (;;) {
        /* wait for a known raster line so the write is stable */
        while (VIC[0x12] != 0xfe) {
        }
        while (VIC[0x12] == 0xfe) {
        }
        VIC[0x00] = 40 + (t & 127);          /* sprite 0 X */
        VIC[0x01] = 100;
        VIC[0x02] = 200 - (t & 127);         /* sprite 1 X */
        VIC[0x03] = 110;
        VIC[0x04] = 60 + (t & 63);           /* sprite 2 X, moving right */
        VIC[0x05] = 170; /* clear of sprite 1, which ends at 152 */
        VIC[0x06] = 120 - (t & 63);          /* sprite 3 X, moving left: they cross near t&63==30 */
        VIC[0x07] = 170; /* clear of sprite 1, which ends at 152 */
        VIC[0x10] = 0;
        VIC[0x20] = (VIC[0x1e] & 0x0c) == 0x0c ? 1 : 14; /* white border on 2&3 collision */
        t++;
    }
    return 0;
}
