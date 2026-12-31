// SPDX-License-Identifier: GPL-3.0-or-later
/* tb_vgpu_fmt.c - every virtio-gpu pixel format to 0xXXRRGGBB.
 *
 * to_rgb() is static, so this includes slop_vgpu.c whole. Each format
 * names its bytes in MEMORY order; the test builds the four bytes of an
 * R=0x11, G=0x22, B=0x33 pixel with X=0x5A in that order, reads them as a
 * little-endian word as the device does, and wants 0x5A112233 back: the
 * colour in 23:0, the X byte kept in 31:24 for a guest that stores
 * something there (8-bit indices, say). An x86 guest only ever exercises
 * B8G8R8X8, so the other three shuffles need a test of their own: a
 * big-endian guest such as m68k asks for X8R8G8B8, and a wrong shuffle
 * there shows up as a screen with no blue.
 */
#include <stdio.h>
#include "slop_vgpu.c"

static int fails;

static void one(const char *name, uint32_t fmt, const uint8_t b[4])
{
    uint32_t v = (uint32_t)b[0] | (uint32_t)b[1] << 8 |
                 (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
    uint32_t got = to_rgb(v, fmt);
    if (got != 0x5A112233u) {
        printf("  FAIL %-10s got %08x want 5a112233\n", name, got);
        fails++;
    } else {
        printf("  ok   %s\n", name);
    }
}

int main(void)
{
    const uint8_t R = 0x11, G = 0x22, B = 0x33, X = 0x5A;
    one("B8G8R8A8", FMT_B8G8R8A8, (const uint8_t[4]){ B, G, R, X });
    one("B8G8R8X8", FMT_B8G8R8X8, (const uint8_t[4]){ B, G, R, X });
    one("A8R8G8B8", FMT_A8R8G8B8, (const uint8_t[4]){ X, R, G, B });
    one("X8R8G8B8", FMT_X8R8G8B8, (const uint8_t[4]){ X, R, G, B });
    one("R8G8B8A8", FMT_R8G8B8A8, (const uint8_t[4]){ R, G, B, X });
    one("R8G8B8X8", FMT_R8G8B8X8, (const uint8_t[4]){ R, G, B, X });
    one("A8B8G8R8", FMT_A8B8G8R8, (const uint8_t[4]){ X, B, G, R });
    one("X8B8G8R8", FMT_X8B8G8R8, (const uint8_t[4]){ X, B, G, R });
    printf(fails ? "tb_vgpu_fmt: %d failure(s)\n" : "tb_vgpu_fmt ok\n", fails);
    return fails != 0;
}
