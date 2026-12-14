/* world.c: integer world update, the hot loop of this test program */
#include "game.h"

int pos[N], vel[N];
static int checksum(void)
{
    int s = 0, i;
    for (i = 0; i < N; i++)
        s = (s << 1) ^ pos[i] ^ (s >> 7);
    return s;
}

int step_world(int n)
{
    int i, k, s = 0;
    for (k = 0; k < n; k++) {
        for (i = 0; i < N; i++) {
            pos[i] += vel[i];
            if (pos[i] < 0 || pos[i] > 4000) vel[i] = -vel[i];
        }
        s += checksum();
    }
    return s;
}
