/*
 * dbap.h — listener-relative Distance-Based Amplitude Panning gain solve. Pure + audio-
 * thread safe (no alloc/lock). See docs/spatialization.md for the rationale.
 */
#ifndef BWA_DBAP_H
#define BWA_DBAP_H

#include "core/layout.h"

/* Per-speaker target gains for a source at `src` heard by a listener at `lis`, scaled by
 * `user_gain`. Constant-power, blurred by layout->rolloff_r, weighted toward the source's
 * bearing from the listener, and attenuated by the source->listener distance. Writes
 * L->count gains into out[] (caller provides >= BWA_CHANNELS floats). */
void dbap_gains(const float src[3], const float lis[3], const Layout* L,
                float user_gain, float* out);

/* dbap_gains with the direction weight raised to `dir_exp`: ((1 + cos)/2)^p. The first-order
 * cardioid (p = 1, what dbap_gains runs) still gives a speaker 90 degrees off the bearing half the
 * on-axis weight (a quarter of the power) and some to speakers behind the listener; a larger p
 * narrows the lobe toward the bearing. p = 1 is bit-identical to dbap_gains; outside (0, 64] (or
 * NaN) it is treated as 1. Any p keeps at least one speaker live, so a large p cannot underflow the
 * whole vector to silence. The engine's DBAP solve calls this with the live exponent
 * (rt_set_dbap_direction_exponent); layout_tool's dbap_dir= scores any p with it. */
void dbap_gains_dir(const float src[3], const float lis[3], const Layout* L,
                    float user_gain, float dir_exp, float* out);

#endif /* BWA_DBAP_H */
