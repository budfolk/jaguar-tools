/* game.c: start values, then the world runs STEPS steps */
#include "game.h"

int main(void)
{
    int i;
    for (i = 0; i < N; i++) {
        pos[i] = i * 50;
        vel[i] = (i % 7) - 3;
    }
    return step_world(STEPS) + settle(100);
}
