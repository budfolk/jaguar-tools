/* physics.c: a fall with gravity in floating point (the 68000 has no FPU: the import report flags it) */
#include "game.h"

int settle(int y)
{
    float v = 0.0f, p = (float)y;
    int t;
    for (t = 0; t < 20; t++) {
        v += 0.5f;
        p -= v;
        if (p < 0.0f) p = 0.0f;
    }
    return (int)p;
}
