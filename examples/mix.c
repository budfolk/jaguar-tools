// mix.c - a C main program on the 68000 that hands work to Tom (GPU) and Jerry (DSP) through jc functions.
// Build and run:  python tools/cbuild.py examples/mix.c examples/mix_gpu.jc --run 30
// cbuild.py builds mix_gpu.jc with jagcc and writes build/mix_gpu.h with the function addresses.
// The result block shows 'JCOK' and main's return value 00 00 00 00 when Tom, Jerry and the 68000 agree.
#include <stdint.h>
#include "mix_gpu.h"

#define N 100

static uint32_t values[N];

static uint32_t gcd_c(uint32_t a, uint32_t b)
{
    while (b != 0) {
        uint32_t r = a % b;
        a = b;
        b = r;
    }
    return a;
}

int main(void)
{
    uint32_t i, sum_c = 0, sum_tom, gcd_jerry;
    int errors = 0;
    for (i = 0; i < N; i++) {
        values[i] = (i * 2654435761u) >> 20;   // 12-bit pseudo-random values
        sum_c += values[i] * values[i];
    }
    jc_init();                                            // load Tom's and Jerry's code
    jc_dsp_start(JC_DSP_gcd, 1071u * 4096u, 462u * 4096u); // Jerry starts and runs on his own
    sum_tom = jc_gpu_call(JC_GPU_sumsq, (uint32_t)values, (uint32_t)N);   // Tom works meanwhile
    gcd_jerry = jc_dsp_wait();
    if (sum_tom != sum_c)
        errors += 1;
    if (gcd_jerry != gcd_c(1071u * 4096u, 462u * 4096u))
        errors += 2;
    return errors;
}
