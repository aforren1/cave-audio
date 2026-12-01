/*
 * spcap.h — Speaker-Placement Correction Amplitude Panning: a smooth, all-speaker, power-conserving
 * panner with a narrow lobe toward the source's bearing; the recommended panner, seated or roaming
 * (docs/spatialization.md, "Which panner to pick"). Same gain-vector interface
 * as dbap.c, so it drops in behind the bus seam as a selectable alternative (bwa_set_panner). The
 * placement correction (1/local-density) de-biases an uneven array so a source isn't pulled toward a
 * cluster of speakers. The cached state (speaker directions + per-speaker correction) is recomputed
 * only when the listener or layout changes, so the per-voice solve stays alloc/lock-free like DBAP.
 */
#ifndef BWA_SPCAP_H
#define BWA_SPCAP_H

#include "core/layout.h"

typedef struct {
    float    c[BWA_CHANNELS];          /* placement correction (1 / local density) per speaker */
    float    sdir[BWA_CHANNELS][3];    /* unit speaker directions from the cached listener */
    float    cached_lis[3];           /* listener the cache was built for */
    uint32_t cached_gen;              /* layout generation the cache was built for */
    float    cached_density;          /* density exponent c[] was built with (a live change rebuilds it) */
    int      valid;
} SpcapState;

/* Zero a fresh SpcapState (call once before first use; rt_create's calloc also suffices). The cache
 * thereafter self-invalidates when the listener moves or the layout generation `gen` changes. */
void spcap_reset(SpcapState* s);

/* Per-speaker target gains for a source at `src` heard by a listener at `lis`, scaled by
 * `user_gain`. Direction-based + placement-corrected + constant-power, with the same source->listener
 * distance attenuation as DBAP. `gen` is the caller's layout generation — the cached placement
 * correction is rebuilt when it changes (or the listener moves). Writes L->count gains into out[]
 * (caller provides >= BWA_CHANNELS). With a tracked listener the correction rebuilds on most blocks:
 * O(N^2), alloc-free. The lobe width is derived from the spacing seen from the listening point, so a
 * listener near a wall (nearest speakers far apart in angle) is SPCAP's open weak spot.
 *
 * `focus` (lobe sharpness) and `density` (placement-correction kernel exponent) are the two tuning
 * knobs, both dimensionless. Callers pass the layout's values (Layout.spcap_focus /
 * .spcap_density) or the engine's live override (bwa_set_spcap_focus). focus is a pure per-solve
 * term; density feeds the CACHED correction, so changing it forces a rebuild. */
void spcap_gains(SpcapState* s, const float src[3], const float lis[3], const Layout* L,
                 uint32_t gen, float focus, float density, float user_gain, float* out);

#endif /* BWA_SPCAP_H */
