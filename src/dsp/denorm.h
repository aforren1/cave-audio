/*
 * denorm.h: the software denormal guard for the audio thread's recursive filters.
 *
 * Why it exists. An IIR state fed exact silence decays geometrically, and below FLT_MIN (1.2e-38)
 * every operation on it takes a microcode assist of a hundred cycles or more. x86 has a mode that
 * flushes such values to zero (rt_render sets FTZ/DAZ), but WebAssembly has none, and an ARM core
 * is only safe if somebody set FPCR.FZ. In the browser a click train through the three occlusion
 * biquads turned 0.3 ms blocks into 2 ms blocks once per click, because the subnormal tail then ran
 * through sixteen SH channels and an FFT decode (2026-12-07). It is also not only a tail: under
 * round-to-nearest a one-pole with a coefficient under 0.5 STICKS at the smallest subnormal and
 * never reaches zero, so the cost is permanent until signal returns.
 *
 * The rule, in two parts:
 *   1. Every recursive state is snapped at the end of the block (or chunk) that ran it. Nothing
 *      stays subnormal across blocks, and a tail spends at most one block below the floor.
 *   2. A fast filter can cross the whole gap inside one block, so every stage that runs one also
 *      flushes its output rows (vec_snap in vec.h). The state snap alone left 491 subnormal
 *      samples in the SH field of the scene above, and 65 per channel behind a 2.9 kHz shelf.
 * The guard is compiled on EVERY platform, x86 included, so the suite tests the path wasm runs.
 *
 * The floor is far above FLT_MIN on purpose: a state at the floor times any plausible chain of
 * downstream gains (down to 1e-17) is still a normal number. -400 dBFS is not a signal.
 * A per-block slewed CONTROL value needs none of this: it costs a few assists per block, not per
 * sample.
 *
 * Two build switches, for measuring and for proving the tests, never for a shipped build:
 *   BWA_DENORM_NO_HW    an x86 build that never sets FTZ/DAZ, which is how wasm runs (rt.c).
 *   BWA_DENORM_NO_SOFT  the guard compiled out: the A side of an A/B, and the way to see
 *                       test_denormal and dsp_test go red.
 */
#ifndef BWA_DSP_DENORM_H
#define BWA_DSP_DENORM_H

#include <stdint.h>

#define BWA_DENORM_FLOOR 1e-20f

/* 0 when |x| is under the floor, else x. A NaN fails both compares and passes through unchanged:
 * hiding one here would hide the defect that made it. */
static inline float bwa_snap(float x) {
#if defined(BWA_DENORM_NO_SOFT)
    return x;
#else
    return (x > -BWA_DENORM_FLOOR && x < BWA_DENORM_FLOOR) ? 0.f : x;
#endif
}

/* the same over a small state array (a handful of values; whole signal rows use vec_snap) */
static inline void bwa_snap_n(float* x, uint32_t n) {
    for (uint32_t i = 0; i < n; ++i) x[i] = bwa_snap(x[i]);
}

#endif /* BWA_DSP_DENORM_H */
