/* speed.c - the same two jobs in C on the 68000 and in jc on Tom (examples/speed_gpu.jc), to compare their cycles.
 * Build and run:  python tools/cbuild.py examples/speed.c examples/speed_gpu.jc --run 120
 * Measure:        python tools/speedcheck.py   (cycles per job from jagrun's profile)
 * main returns 0 when both ways give the same sum.
 */
#include <stdint.h>
#include "speed_gpu.h"

#define N 1000

static uint32_t values[N];

/* sum of the squares of n 16-bit values: two unsigned shorts multiply with one mulu */
__attribute__((noinline)) uint32_t sumsq_c(const uint32_t *p, uint32_t n)
{
    uint32_t s = 0, i;
    for (i = 0; i < n; i++) {
        uint16_t v = (uint16_t)p[i];
        s += (uint32_t)v * v;
    }
    return s;
}

/* fill the screen with one colour, a longword (two pixels) at a time, the loop unrolled 8 times */
__attribute__((noinline)) void clear_c(uint32_t colour)
{
    uint32_t *p = (uint32_t *)JC_DRAM_scr, i;
    for (i = 0; i < 320 * 240 / 2 / 8; i++) {
        p[0] = colour; p[1] = colour; p[2] = colour; p[3] = colour;
        p[4] = colour; p[5] = colour; p[6] = colour; p[7] = colour;
        p += 8;
    }
}

int main(void)
{
    uint32_t i, a, b;
    jc_init();
    for (i = 0; i < N; i++)
        values[i] = (i * 2654435761u) >> 20;   /* 12-bit pseudo-random values */
    a = sumsq_c(values, N);
    b = jc_gpu_call(JC_GPU_sumsq, (uint32_t)values, (uint32_t)N);
    clear_c(0x07C007C0u);
    jc_gpu_call(JC_GPU_clear, 0xF800F800u);
    return a == b ? 0 : 1;
}
