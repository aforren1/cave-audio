/*
 * align.h — the output alignment stage: per-speaker gain trim + delay line, to align
 * arrival times from unequally-distant CAVE speakers (docs/spatialization.md). align_create
 * allocates on the control thread; align_process runs on the audio thread (no alloc/lock).
 */
#ifndef BWA_ALIGN_H
#define BWA_ALIGN_H

#include "core/layout.h"

#include <stdint.h>

typedef struct Aligner Aligner;

/* sample_rate derives the room_eq biquad coefficients (the layout stores rate-independent fc/Q). */
Aligner* align_create(uint32_t channels, const Layout* L, uint32_t sample_rate);   /* NULL on alloc failure */
void     align_destroy(Aligner* a);
void     align_process(Aligner* a, float* bus, uint32_t nframes);  /* in place; planar bus */

/* Tracked room EQ (layouts with a room_eq_grid): set the section-gain targets (dB, <= 0) the next
 * align_process blocks slew toward — rt.c interpolates them from the grid at the live listener
 * position. gain_db is [channel][section] over the grid's fc/q ladder. AUDIO thread (the same thread
 * as align_process — plain stores, no atomics needed); no-op for a gridless layout. */
void     align_room_eq_targets(Aligner* a, const float (*gain_db)[BWA_ROOM_EQ_MAX]);

/* Static room_eq bypass: hand the layout's fixed modal cuts to the tracked-room-EQ slew and aim
 * every section at 0 dB (bypass = 1) or back at its measured depth (bypass = 0), so the cuts GLIDE
 * (24 dB/s) instead of stepping. Idempotent; a no-op for a layout with no static room_eq (or with a
 * grid, which slews on its own). A re-engage that lands restores the exact static coefficients, so
 * an engaged run is the static path again. rt.c decides when (room_eq_static_track). AUDIO thread,
 * like align_process; no alloc. Until the first bypass the static path is untouched. */
void     align_room_eq_bypass(Aligner* a, int bypass);
/* The same two states with NO glide: the sections land at once. For an offline render that must not
 * depend on what it rendered before (rt_room_eq_snap, bwa_validate's cached core); never on a live
 * stream, where a jump is a click (invariant 4). The biquad state is kept. */
void     align_room_eq_snap(Aligner* a, int bypass);
/* Nonzero when the aligner carries static room_eq cuts (at least one section survived the rate). */
int      align_room_eq_static(const Aligner* a);

/* ---- tracked listener alignment (bwa_set_tracked_align + _guards; OFF by default) ----------------
 * The layout's delay/gain trims align the array at ONE point (Layout.ref). These three calls add an
 * EXTRA per-channel delay and gain on top, re-referencing that alignment onto the tracked listener:
 * rt.c derives the targets from |speaker - listener| against |speaker - ref| (listener_align_track),
 * align_process slews toward them.
 *
 * Every delay change is a resampling event, so the slew is RATE LIMITED (align_tracked_slew) — a
 * listener who outruns the limit gets stale alignment instead of a pitch-shifted array. While no
 * channel is displaced, align_process runs its original INTEGER delay tap, so the default (off) path
 * is bit-identical to a build without this feature; the fractional (linear-interpolated) tap only
 * engages once something leaves identity, and disengages again the moment everything lands back.
 * All three are AUDIO thread, like align_process. */

/* Aim the comp at `delay_frames` (>= 0, extra frames per channel; rt.c normalizes the minimum to 0 so
 * a listener standing at `ref` is exact identity) and `gain_lin` (per-channel linear trim, clamped to
 * +/-6 dB). Both arrays are `channels` long. Pass NULL for BOTH to aim at identity (feature off) —
 * align then SLEWS back rather than stepping out. Targets past the delay ceiling clamp. */
void     align_tracked_targets(Aligner* a, const float* delay_frames, const float* gain_lin);
/* The rate limit: max delay change in frames per second (<= 0 ignored). Live; re-sent every block. */
void     align_tracked_slew(Aligner* a, float frames_per_s);
/* The comp delay ceiling in frames (the extra ring headroom align_create reserved). rt.c clamps its
 * targets to this, so a listener far outside the array degrades instead of wrapping the ring. */
uint32_t align_tracked_max_frames(const Aligner* a);
/* Readback of the CURRENT (slewed, not target) comp state — diagnostics and tests. Either pointer may
 * be NULL; both are `channels` long. */
void     align_tracked_state(const Aligner* a, float* delay_frames, float* gain_lin);

/* ---- tracked directivity compensation (layouts with a directivity model; ON by default) ----------
 * Per channel an EXTRA broadband gain and a high-shelf gain at the model's split_hz, both in dB and
 * both SLEWED (24 dB/s, the tracked-room-EQ rate), on top of the layout trims: rt.c derives them each
 * block from the listener's angle off each speaker's axis against the reference point's
 * (directivity_track), so what the listening point hears of each speaker's directivity follows the
 * head. The stage exists only when the layout carried a model (align_create precomputes the shelf
 * prototype); without one both calls are no-ops. While every channel sits at identity the stage is
 * skipped outright, so the default path is bit-identical to a build without it. AUDIO thread.
 *
 * Targets clamp to +/-6 dB broadband and +/-10 dB on the shelf (the constants below; rt.c applies
 * them to the low- and high-band TOTALS before splitting off the shelf, so the treble never exceeds
 * the shelf clamp): past that a speaker is not reaching the listener and boosting it only raises
 * the room. NaN targets read as 0. */
#define BWA_DIR_GAIN_MAX_DB   6.0f
#define BWA_DIR_SHELF_MAX_DB 10.0f
void     align_dir_targets(Aligner* a, const float* gain_db, const float* shelf_db);   /* NULL, NULL = identity */
/* Readback of the current (slewed) directivity comp; either pointer may be NULL. */
void     align_dir_state(const Aligner* a, float* gain_db, float* shelf_db);

#endif /* BWA_ALIGN_H */
