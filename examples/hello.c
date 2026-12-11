// hello.c - a first C program for the Jaguar's 68000, built with jagc.
// Build and run:  python tools/cbuild.py examples/hello.c --run 30
// The last line shows the result block: 4A 43 4F 4B ('JCOK'), then main's return value 00 05 6B 4D (355149),
// then 00 00 00 00 and the run counter 00 00 00 01.
//
// Eight balls bounce in a 320 x 240 box for 200 steps (fixed point 8.8, structs, arrays, multiply and divide
// through the runtime), the background colour shows the progress. main returns the sum of the final positions.
#include <stdint.h>
#include <string.h>
#include <jaguar.h>

#define BALLS 8
#define STEPS 200
#define W (320 << 8)
#define H (240 << 8)

struct ball {
    int32_t x, y;     // position, 8.8 fixed point
    int32_t dx, dy;   // speed per step
};

static struct ball balls[BALLS];

static void bounce(int32_t *p, int32_t *d, int32_t max)
{
    *p += *d;
    if (*p < 0) {
        *p = -*p;
        *d = -*d;
    } else if (*p >= max) {
        *p = 2 * (max - 1) - *p;
        *d = -*d;
    }
}

int main(void)
{
    int i, s;
    int32_t sum = 0;
    memset(balls, 0, sizeof balls);
    for (i = 0; i < BALLS; i++) {
        balls[i].x = (i * 37 % 320) << 8;
        balls[i].y = (i * 53 % 240) << 8;
        balls[i].dx = (i * 77) % 700 - 350;   // signed remainder: negative speeds too
        balls[i].dy = 400 - (i * 131) % 800;
    }
    for (s = 0; s < STEPS; s++) {
        for (i = 0; i < BALLS; i++) {
            bounce(&balls[i].x, &balls[i].dx, W);
            bounce(&balls[i].y, &balls[i].dy, H);
        }
        BG = (uint16_t)(s * 0x0101);          // background colour: visible progress in jagemu
    }
    for (i = 0; i < BALLS; i++)
        sum += (balls[i].x >> 8) * 1000 / 4 + (balls[i].y >> 8);
    return (int)sum;
}
