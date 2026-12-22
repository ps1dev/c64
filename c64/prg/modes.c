/* Every VIC-II graphics mode with no input, for comparing the PlayStation
   renderer with the host reference frame by frame. Each mode stays for 32
   frames while the fine scroll registers move, first with the full 40x25
   window and then with 38x24, and a sprite goes behind the graphics. */
#define VIC ((volatile unsigned char*)0xd000)
#define BITMAP ((unsigned char*)0x2000)
#define SCREEN ((unsigned char*)0x0400)
#define COLOR ((unsigned char*)0xd800)
#define SPRITE ((unsigned char*)0x0340)

static const unsigned char d011[8] = {0x00, 0x00, 0x20, 0x20, 0x40, 0x40, 0x60, 0x60};
static const unsigned char d016[8] = {0x00, 0x10, 0x00, 0x10, 0x00, 0x10, 0x00, 0x10};

int main(void) {
    unsigned i, t = 0;
    unsigned char r = 1, mode, window;
    for (i = 0; i < 8000; i++) {
        r = r * 5 + 77;
        BITMAP[i] = (i & 0x100) ? r : (i & 7) * 0x11;
    }
    for (i = 0; i < 1000; i++) {
        SCREEN[i] = i + (i >> 5);
        COLOR[i] = i;
    }
    for (i = 0; i < 63; i++) SPRITE[i] = 0xf7;
    SCREEN[0x3f8] = 0x0d;
    VIC[0x20] = 11;
    VIC[0x21] = 6;
    VIC[0x22] = 2;
    VIC[0x23] = 5;
    VIC[0x24] = 9;
    VIC[0x27] = 7;
    VIC[0x1b] = 1;
    VIC[0x17] = VIC[0x1d] = 1;
    VIC[0x15] = 1;
    for (;;) {
        while (VIC[0x12] != 0xfe) {
        }
        mode = (t >> 5) & 7;
        window = (t & 0x100) ? 0 : 0x08;
        VIC[0x18] = (mode & 2) ? 0x18 : 0x14;
        VIC[0x11] = 0x10 | window | d011[mode] | ((t >> 2) & 7);
        VIC[0x16] = window | d016[mode] | (t & 7);
        VIC[0] = 30 + t;
        VIC[1] = 60 + (t & 127);
        t++;
        while (VIC[0x12] == 0xfe) {
        }
    }
    return 0;
}
