/* main.c - your Jaguar game in C: catch the falling stars with the ship (pad left and right).
 * The game logic runs here on the 68000; gfx.jc draws on Tom and plays sounds on Jerry.
 *
 * Build and start:   build.bat run       (or: python build.py run)
 * Cartridge image:   build.bat cart      -> build\game.j64 for GameDrive, MiSTer or a burned cartridge
 * build\gfx.h is generated from gfx.jc: JC_GPU_clear, JC_GPU_show, JC_GPU_beep, the picture addresses
 * (JC_DRAM_ship, JC_DRAM_star), jc_wait_field(), jc_pad(0) and the key bits JC_PAD_LEFT ...
 */
#include <stdint.h>
#include "gfx.h"

#define STARS 6
#define SHIP_Y 208

struct star { int x, y, dy; };
static struct star stars[STARS];
static uint32_t seed = 1234;

static uint32_t random8(void)          /* xorshift: a new random number 0..255 */
{
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    return (seed >> 16) & 255;
}

int main(void)
{
    int i, x = 152;
    uint32_t score = 0;
    jc_init();                                    /* screen, sprites, joypads, sound */
    jc_gpu_call(JC_GPU_clear, 0x02040204u);       /* dark blue (rgb16: red 15..11, blue 10..6, green 5..0) */
    for (i = 0; i < STARS; i++) {
        stars[i].x = 16 + i * 50;
        stars[i].y = -i * 40;
        stars[i].dy = 1 + (i & 1);
    }
    for (;;) {
        uint32_t t;
        jc_wait_field();                          /* one pass per picture (60 per second) */
        t = jc_pad(0);
        if ((t & JC_PAD_LEFT) && x > 0)
            x -= 4;
        if ((t & JC_PAD_RIGHT) && x < 304)
            x += 4;
        for (i = 0; i < STARS; i++) {
            struct star *s = &stars[i];
            int hit;
            s->y += s->dy;
            hit = s->y > SHIP_Y - 14 && s->y < SHIP_Y + 14 && s->x > x - 14 && s->x < x + 14;
            if (hit) {
                score++;
                jc_gpu_call(JC_GPU_beep);
            }
            if (hit || s->y > 240) {
                s->x = 8 + (int)((random8() * 288) >> 8);
                s->y = -16;
            }
            jc_gpu_call(JC_GPU_show, (uint32_t)(1 + i), JC_DRAM_star, (uint32_t)s->x, (uint32_t)s->y);
        }
        jc_gpu_call(JC_GPU_show, 0u, JC_DRAM_ship, (uint32_t)x, (uint32_t)SHIP_Y);
        if (score >= 1000)
            break;
    }
    return (int)score;
}
