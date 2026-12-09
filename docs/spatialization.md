# Spatialization

This doc defines most of the engine's spatial vocabulary. For a one-line lookup of any term here,
or of one this doc uses without defining, see [glossary.md](./glossary.md).

## Why tracked panning, not ambisonics, for point sources

The observer moves across a ~3×3 m area inside the array. Ambisonics is a
single-sweet-spot format: correct only at the decode origin, with no real near-field
behavior. Off-center, the nearest speaker dominates and the image collapses. So the
engine pans localized point sources **object-based**. It recomputes the gains per
frame from the **tracked listener position**. All three panners work this way:
`rt.c` hands DBAP, SPCAP and VBAP the same live listener.

DBAP (Distance/Direction-Based Amplitude Panning) is the default. It works directly
from speaker and source **positions** and needs no triangulation. Textbook VBAP
assumes a listener fixed at the array origin. The engine's VBAP and SPCAP do not:
they re-solve at the tracked listener too.

The formulation below is a house design. Its two load-bearing departures from
the original Lossius DBAP have published support. Sundstrom (I3DA 2021,
arXiv:2109.08704) documents how the original's convex-hull projection fails for
sources *outside* the array: projections landing on a hull vertex make distinct
positions produce identical gains, and total power "undulates wildly" across the
boundary. Sundstrom lands on the same shape as the fix, hull-free with a
reference-distance rolloff. The engine's solve never touches a hull, so both
failures are impossible by construction. The `dsp` test sweeps a source from the
center out through a corner speaker to 10 m and pins gain continuity, monotone
level, and exterior injectivity.

The sweet-spot claim is measured, not just argued. The layout tool's bed metric
(`bwa_bed_gains_batch`, the engine's real AllRAD/EPAD builds; see
[layout-authoring.md](./layout-authoring.md#beds-in-the-cost)) scores the AllRAD decode
on `examples/dome_24.json` at 2.7°/9.3° mean/worst [rE error](./glossary.md#re-error)
for a sweet-spot listener and 15.9°/54.9° over the 3×3 m roam. Over the same roam,
tracked DBAP scores 5.0°/43.5°, tracked VBAP 6.6°/58.1° and tracked SPCAP 8.4°/54.2°.
At the center the static decode has the best worst case on the array, and its mean is
within 0.2° of the best panner's. Off-center it loses
1.9 to 3.2 times on the mean to every tracked panner. These are the 2026-12-01 scores,
with point sources 3 m out, just outside the 2 m dome. For what the score models, see
[Which panner to pick](#which-panner-to-pick). The physics sets that scale. An order-N
decode reconstructs the field only within roughly N·c/(2πf) of the center, about 16 cm
at 1 kHz for 3rd order. No order the CAVE's 24 speakers can drive reaches a 3 m working
volume.

### Fixed-observer installs

Fixed-observer installs are a supported mode. The case above is the *moving*,
tracked listener. A seated install needs no extra machinery. Leave tracking off and
set the listener once to the sweet spot. You can also leave the pose unset: the
default is the layout's nominal listening point (`listening_point_m`, else the array
centroid). Every panner solves for that fixed point, unlike an origin-only ambisonic
decode. At the sweet spot SPCAP scores best on both example layouts: 2.5° mean rE error
on `dome_24.json` and 2.4° on the cube grid, against DBAP's 3.5° and 2.9°. The layout
tool's `V` key scores either observer model
([layout-authoring.md](./layout-authoring.md#scoring-and-the-observer-model)).

### SPCAP

**SPCAP** (speaker-placement correction amplitude panning) is a selectable panner:
`bwa_set_panner(e, BWA_PAN_SPCAP)` (`spcap.c`, next to `dbap.c` behind the bus
seam). It is the recommended panner, seated or roaming; see
[Which panner to pick](#which-panner-to-pick). It weights every speaker by a
smooth lobe `((1+cos)/2)^focus` toward the source's bearing from the listener.
Then it scales by a per-speaker **placement correction** `1/local-density`, so a
*cluster* of speakers doesn't pull the image toward it. Finally it normalizes for
constant power, with the same distance attenuation as DBAP. The engine caches the
correction and rebuilds it when the listener or layout changes. A tracked listener
moves most blocks, so expect a rebuild most blocks: O(N²), with no allocation and no
lock.

**The lobe width follows the array.** The default `focus` comes from the geometry.
Measure the mean angle from each speaker to its nearest neighbor, seen from the
listening point. Then pick the exponent that puts the lobe 6 dB down in energy at
that angle, `n = ln(0.25) / ln((1+cos delta)/2)`. A sparse array gets a broad lobe, a
dense one a tight lobe. The cube grid sits at 37.5 degrees of mean spacing and lands
on 12.7. `bwa_spcap_focus_default` computes the number for any speaker set, so a tool
can show what an in-progress array implies. It measures from the array centroid, so
on a layout that declares `listening_point_m` it can differ from the engine's value.

**Both exponents are live knobs**, not file settings:
`bwa_set_spcap_focus(e, focus, density)` retunes the render on the next block. Pass
0 or less on either argument to revert that one to its default. Like the rest of the live
A/B group they persist nowhere on disk. Focus rewrites the gain vector of every
source, so the engine re-solves even sources that never move (rt.c bumps a panner
generation the mixer compares against, rather than writing voice state from the
control thread). The same knobs reach the offline scoring path
(`bwa_panner_gains_batch`, same "0 or less means this array's default" sentinel).
They are inert under DBAP and VBAP, which have no lobe.

### VBAP and the convex hull

**VBAP** (`BWA_PAN_VBAP`, `vbap.c`) is also selectable: the 2-3 speakers of the
hull triangle containing the source carry it. Sharpest of the three, and tracked
like the other two. It needs a clean triangulation (it falls back to DBAP for a
non-triangulable array) and has VBAP's direction-dependent source-width artifact,
so SPCAP stays the recommended panner on an irregular survey. Pick VBAP when
pinpoint localization is the priority and the array triangulates cleanly. It shares the
convex-hull + VBAP solve (`hull.c`) with AllRAD's decode. It is also the optimal
*sparse* panner: with non-negative gains, the solution that minimizes the sum of the
speaker gains (the l1 norm) is exactly VBAP over a Delaunay triangulation (Franck, Wang
and Fazi 2017, IEEE TASLP).

The hull is incremental (`hull.c`). It starts from a tetrahedron, adds speakers in
index order, and replaces the faces each new speaker can see with a cone to their
rim. That is O(n^2) at worst, under 30 microseconds at 64 speakers, with no allocation,
so the panner rebuilds it on the audio thread whenever the tracked listener moves. A hull on
n speakers has at most 2n-4 triangles (48 at 26, 124 at 64).

A coplanar ring, such as a barrel's top cap, gets one triangulation of its polygon,
not every triple of its points. Which triangulation depends on speaker order, and every
one covers the cap exactly once. A speaker within 1e-5 of the hull surface, about half a degree from a
neighbor, counts as on it and merges into that neighbor. Faces the listener sees from
the front only exist when it stands outside the array. The hull drops them, because
the far faces already cover those bearings.

### Which panner to pick

**Pick SPCAP, seated or roaming.** The default is still DBAP. Changing the default is
a separate decision, not made yet.

The old advice was "DBAP for a moving observer, SPCAP for a fixed one". It rested on a
scoring mistake: the layout tool solved SPCAP and VBAP at the sweet spot, while the
engine solves every panner at the tracked listener. The new advice rests on one by-ear
case and a model, so treat it as a strong lead, not a settled result.

The by-ear case (2026-11-30): a listener stood between an emitter and a wall, with
the emitter across the room. Under DBAP the sound came from the wall behind them.
Under SPCAP it came from the emitter.

The mechanism is DBAP's direction term, `0.5 + 0.5·cos` (see
[Implemented formulation](#implemented-formulation-dbapc)). It is a first-order
cardioid: only 12 dB down in energy at 120 degrees, and zero only at 180. A source far
from every speaker gets a nearly flat proximity term, so the cardioid decides, and some
energy lands on the speakers behind you. Near a wall those speakers are close. At
0.5 m against 3 m they gain about 15 dB from 1/r, and they arrive about 7 ms early, so
precedence pulls the image to them too. SPCAP's lobe at the cube grid's derived focus
(12.7) is about 77 dB down at 120 degrees, so almost nothing reaches the wall behind you.

The layout tool's score shows where the model agrees. Each cell is the mean/worst rE
error in degrees over the 27-point roaming grid, every panner tracked. Each speaker
counts at its level at the ear: its gain divided by its distance to the listener. A front-back reversal scores 180°, and an elevation
miss counts 0.3 times as much as the same miss in azimuth. Sources sit at the given
distance from the center (`--score <file> src_r=<m>`):

| Layout | Sources | DBAP | SPCAP | VBAP |
|---|---|---|---|---|
| `dome_24.json` (2 m radius) | 1.0 m, inside | 19.9 / 103.8 | 5.3 / 40.4 | 3.7 / 36.3 |
| | 1.5 m, inside | 11.3 / 74.9 | 6.8 / 50.7 | 4.9 / 59.3 |
| | 3.0 m, outside | 5.0 / 43.5 | 8.4 / 54.2 | 6.6 / 58.1 |
| cube grid (`cave_layout.json`) | 1.0 m, inside | 15.2 / 120.4 | 4.7 / 25.0 | 3.4 / 17.4 |
| | 1.5 m, on the faces | 9.5 / 70.3 | 5.4 / 43.6 | 4.5 / 46.8 |
| | 3.0 m, outside | 5.4 / 34.5 | 7.7 / 47.7 | 7.4 / 46.9 |

These are the 2026-12-01 scores. The cube grid's rows moved that day, when the level at
the ear stopped assuming trims that equalize level at the listening point (see
[layout-authoring.md](./layout-authoring.md#scoring-and-the-observer-model)). The dome's
speakers sit at one distance from that point, so its rows did not move.

Inside the array, where the by-ear case happened, SPCAP beats DBAP by 1.7 to 3.8 times
on the mean. DBAP's worst cells there are front-back reversals: 104° on the dome and
120° on the cube grid with sources 1 m out. No panner reverses a source at 1.5 m or
farther.

Outside the array the order changes. With sources beyond the speakers, DBAP scores best
on the mean and SPCAP worst. There, SPCAP solved once at the listening point also beats
SPCAP solved at the listener: 4.3° against 8.4° mean on `dome_24.json`, and 5.3° against
7.7° on the cube grid. A center solve picks the speakers nearest the source's position.
A tracked solve near a wall aims between near speakers far apart in angle (the first
weak spot below). Flattening the density correction closes about 1° of that gap (7.2°
against 8.4° on the dome). A sharper focus does not close it either (focus 20 on the
dome: 7.5° tracked against 5.6° fixed).

Inside the array that flips back. The tracked solve wins for every panner: SPCAP at 1 m
scores 5.3° tracked against 26.8° fixed on the dome.

**A sharper DBAP.** Raising DBAP's direction term to a power p,
`((1 + cos) / 2)^p`, cuts the energy that reaches you from speakers behind you. The
engine exposes p live as `bwa_set_dbap_direction_exponent`. The default stays 1, the
cardioid, and at 1 the render is bit-identical to before, so nothing changes until you set
it. p = 4 is not the default either: it waits on the by-ear A/B below. The playground and
the layout tool's preview have a slider for it beside the panner switch, and the
playground's ABX scene has "DBAP p = 4 vs SPCAP". The layout tool scores any p
(`--score <file> dbap_dir=<p>`, or the same slider). In the
model, p = 2 or more removes every front-back reversal on both layouts. At p = 4, with
sources 3 m out, the energy from behind drops about 20 dB, to SPCAP's level or below,
and the mean costs about 1° and still beats SPCAP: 6.1° against 8.4° on the dome, 6.5°
against 7.7° on the cube grid. Inside the array p = 4 does not reach SPCAP (12.2°
against 5.3° on the dome, sources 1 m out), and its energy from behind stays about 8 dB
above SPCAP's. A hybrid, SPCAP for sources inside the speakers and DBAP outside with a crossfade
between, gains 0.3° or less over the better single panner, so the engine does not have
one. If your sources sit at or beyond the walls, a by-ear A/B of DBAP at p = 4 against
SPCAP is the open question.

VBAP scores best on the mean inside the array. Do not read that as a win: the rE
score does not rank the simulated acoustic measurement reliably for any panner
([validation.md](./validation.md#what-it-has-found-so-far)), and VBAP has the width
artifact above.

The score models level at the ear, not precedence, so it still flatters a panner that
leaks onto near speakers. Tracked alignment (`bwa_set_tracked_align`, off by default)
would undo part of the level term, within ±6 dB. The score does not model that either.

**SPCAP's open weak spots.** Check these on the rig before you trust it
([hardware-validation.md](./hardware-validation.md#stage-5-by-ear-checks)):

- **Walking along a wall with a still source.** The default focus comes from the
  speaker spacing seen from the listening point. Near a wall the nearest speakers sit
  farther apart in angle, so the narrow lobe can fall between them and jump from one
  to the next. On `dome_24.json` the model's worst SPCAP cells are this case: a corner
  listener half a meter from the dome, with sources beyond the near wall.
  `bwa_set_spcap_focus` widens the lobe. In the model that costs mean accuracy (focus 8
  scores 10.3° against 8.4° at the default, sources 3 m out), because a wider lobe leaks
  toward the near speakers again.
- **A source close to one speaker.** SPCAP pans by bearing only. DBAP's proximity term
  pulls such a source onto that speaker; SPCAP does not.
- **A source passing quickly by the head.** The bearing swings fast, and the narrow lobe
  hands the source from speaker to speaker. Listen for steps.

The layout tool's preview `B` key A/Bs the panners live, with the focus and density
sliders beside it.

### Array holes, and why the panner has no imaginary speakers

The real array does not surround the listener. Speakers mount in the band between the
CAVE screen cube and the truss (`constraints.json`): a **barrel**, open at both poles.
From seated ear height the worst case is roughly a 46 degree hole at nadir and 54 at
zenith. The final geometry should beat the zenith figure, since a few speakers can poke
through the top. The nadir hole is the floor and does not improve. The hull closes those
holes with big triangles of distant speakers, so a source aimed into one is carried by
speakers far apart. At exact nadir on a symmetric barrel the containing triangle is an
antipodal pair 113 degrees apart: a split image, not a phantom.

The obvious fix is [allrad.c](../src/spatial/allrad.c)'s imaginary pole speaker, which the bed
decode already uses, or VISR's `<virtualspeaker>` with explicit routes. **It was tried and
it makes point-source localization worse.** Measured on a jittered barrel, rE direction
error against the intended bearing:

| Source elevation | Plain hull | Imaginary speaker, routed to the rim | Imaginary speaker, share discarded |
|---|---|---|---|
| -60 deg | 14.0 | 26.4 | 29.8 |
| -70 deg | 13.7 | 31.0 | 39.7 |
| -80 deg | 9.1 | 26.0 | 49.6 |
| -90 deg (nadir) | 4.3 | 1.5 | 90 (silent) |

An imaginary speaker at the pole is a triangulation vertex, so it claims a share of every
direction in the hole and drags it toward the pole. Routing that share to the rim smears
it. Discarding it fades the source out. Only the exact pole improves, and only slightly.
The plain hull already interpolates across the hole about as well as the geometry allows.

The distinction that resolves this: BS.2127 and VISR use virtual loudspeakers for
**channel-format compatibility**, rendering content authored for a nominal channel that is
not physically present. That virtual speaker sits where content actually is. It is not a
general hole-filler for arbitrary 3D directions, and using it as one costs accuracy.
AllRAD's imaginary speaker is a different case again: a diffuse bed aimed into a hole
*should* lose that energy, so discarding is right there and wrong here.

What the plain hull still does badly is image **compactness**, not direction. In the
mid-hole band it spreads a source across speakers up to 113 degrees apart, while keeping
the direction roughly right. The fix is not a virtual speaker. It is flooring the source's
spread as it enters the hole, the way near-listener widening already floors it for close
sources. A source with no speaker anywhere near it is genuinely not a point, and rendering
it as an honest wide source beats pretending.

`bwa_set_hole_spread(e, strength)` turns that on. It is off by default (`strength` 0), so
an array you never asked about renders exactly as before. Per voice the engine measures one
angle: the **gap** from the source bearing to the nearest speaker bearing, both seen from
the tracked listener. The spread floor follows

```
floor = strength * clamp( (gap - knee) / (90 degrees - knee), 0, 1 )
```

`knee` is the array's own mean nearest-neighbor speaker angle, the same geometry SPCAP's
lobe width comes from (`layout_mean_speaker_spacing`). The feature therefore scales itself
to any layout instead of hard-coding an angle. Both ends of the ramp carry meaning:

- Below the knee the floor is exactly 0. On an array that surrounds the listener, no
  direction is ever a full speaker spacing away from a speaker **as seen from the
  reference**, so the floor is 0 there. Watch the frame mismatch though. The knee is an
  array property measured from `Layout.ref`, while the gap follows the live listener.
  Angular gaps stretch as you leave the middle. On the default grid the worst gap is 27.3
  degrees at center, 39.7 at 0.7 m out and 61 at a corner, against a 37.5 degree knee. A
  hole-free array can therefore still derive a floor off-center. That is the feature
  working rather than misfiring: from a corner those bearings really do have no speaker
  near them.
- At a 90 degree gap the floor is fully wide. A source with no speaker in its own
  hemisphere has nothing point-like left to render, so diffuse is the honest answer.
- The slope scales too. A sparse array has a wider knee, so less angular room between
  covered and fully wide, so it widens faster. That is what a sparse array needs.

The floor composes with the metric-size and near-listener floors as a **max**, so the
widest honest claim wins. It then feeds the ordinary spread machinery: it follows the
selected spread mode, it decorrelates when decorrelation is on, and the gains ramp like any
other solve. `strength` scales the result. 1.0 is the honest width, less is a partial
widening, more exaggerates (clamped at 2). It does nothing in `BWA_PROFILE_BINAURAL`, which
has no speakers and so no holes.

**It weakens CAP on the sources it widens, by design.** CAP's correction strength is
`1 - spread`, so raising the floor lowers it: a source deep in a hole ends up with most of
its ITD correction withdrawn. That is the right behavior, because a deliberately wide source
has no single bearing whose ITD is worth fixing. Know about it before you A/B the two knobs
on the rig. Turning hole spread up quietly turns CAP down in exactly the directions where
the array is worst.

The cost is small and the cache self-invalidates. The per-listener part, the unit speaker
directions, rebuilds only when the listener moves or the layout changes, the same idiom
SPCAP and VBAP use. The knee rebuilds only on a layout change. Per voice it is one dot
product per speaker plus one arc cosine.

Measured on a barrel of 8 perimeter positions at 3 heights with the listener at 1.4 m: mean
speaker spacing 33.7 degrees, nadir gap 59.0 degrees, floor 0.45, which is a 40 degree
half-width. The zenith gap is 53.7 degrees and floors at 0.36. The default 26-speaker cube
grid never exceeds a 27.3 degree gap in any direction, well inside its 37.5 degree knee, so
its floor is 0 everywhere. Both numbers come out of the `dsp_test` suite, which prints them.

Still untested by ear on the rig. The mapping is a defensible first cut, not a measured
optimum, and `strength` is the knob to A/B on rig day.

Ambisonics is still the right tool for the **diffuse layer** (ambient beds,
reflections/reverb). Diffuse energy isn't sweet-spot-sensitive, so a fixed decode is
fine: decode it with a static matrix (see below). [materials.md](./materials.md)
specifies the material-driven build-out of that layer.

## The gain solve (`dbap_gains`)

Per voice, per frame *if dirty*: produce a gain vector `gtarget`, one entry per
speaker, from the source position, the listener position (the array render does
**not** use orientation), and the surveyed speaker layout. The vector is as long
as the **layout's** speaker count (`bwa_get_channel_count()`, 4..64), never a
hard-coded count.

`r` (blur) and the distance-attenuation curve are the two tuning knobs. The layout
file exposes them, so you can dial them against the real array. If the layout omits
`rolloff_r`, the loader derives it from the geometry: `0.25 ×` the mean distance from the
listening point (`listening_point_m`, else the centroid) to the speakers (Sundstrom 2021
recommends 0.2 to 0.5 of it). That is a defensible starting point, not a substitute for
dialing it by ear.

### Implemented formulation (`dbap.c`)

For each speaker `k` (positions in room space):

1. **Proximity**: blurred source→speaker distance `d_k = sqrt(|src − spk_k|² + r²)`,
   weight `p_k = 1 / d_k^a` (rolloff exponent `a = 2`). `r` controls how many speakers
   share energy and removes the singularity at `src == spk_k`.
2. **Listener-relative direction**: multiply by `dir_k = 0.5 + 0.5·cos∠(src−lis, spk_k−lis)`
   ∈ [0,1]. This emphasizes speakers in the source's *bearing from the listener*, so
   an off-center listener still gets the right distribution. If the source sits on
   the listener, the bearing is undefined and `dir_k = 1` for all: omnidirectional.
3. **Constant power**: normalize `g_k ← g_k / ‖g‖₂` so `Σ g_k² = 1`.
4. **Level**: scale all gains by `user_gain · atten(|src − lis|)`, where the inverse
   distance-attenuation is `atten = clamp((ref/max(d,ref))^rolloff, min, 1)`. The
   layout's `dbap.distance_attenuation` sets the default curve. A per-source
   attenuation (see [api.md](./api.md)) replaces it for that source, applied as a ratio
   on top of the solve, so it works the same under every panner.

The result: a source *at* a speaker localizes to that speaker (smallest `d_k`,
`dir_k ≈ 1`), two speakers split a source between them, the total power is
`user_gain·atten` regardless of position, and the distribution shifts as the
listener moves.

> Implementation note: keep the math in `dbap.c` pure and listener-position-driven.
> A listener move dirties every voice (concurrency.md), so this runs for all active
> voices on move frames. Keep it allocation-free and tight.

## Dual-band panning (`bwa_set_dual_band`, off by default)

The panners normalize gains to constant **power** (`Σg² = gain²`, an energy-vector /
`rE` pan) across the whole band. That is right for high frequencies, where the ear
localizes by energy. Below ~700 Hz the ear localizes by summed **pressure** (the
velocity vector `rV`), where **amplitude** normalization (`Σg = gain`) gives a
sharper image: it maximizes `|rV|`.

Dual-band panning (SPAT's "VBP Dual-Band") splits each source at a 700 Hz
complementary 1st-order crossover (`hi = s − lo`, sums flat). It pans the low band
amplitude-normalized and the high band power-normalized.

`compute_gains` derives the low-band gains (`gtarget_lo`) every solve: the same
directions, rescaled so the amplitude sum `Σg` equals the power-normalized gains'
own magnitude `‖g‖₂` (`rt.c`, `sc = sqrt(gp)/gs`). Not the bare user gain: that
would cancel the distance attenuation and leave a distant source's bass at full
level. The *direction* is unchanged. The LF pressure sum matches the HF energy level
at every distance. The mixer reads the second gain set only when the `dual_band`
atomic is on, so it A/Bs live.

Dual-band is sweet-spot dependent (like VBAP). The dense array + small working area
is favorable, but whether it helps a *roaming* listener is a by-ear/rig call.

## Compensated amplitude panning (`bwa_set_dual_band_cap`, off by default)

Dual-band's low band aims the velocity vector at the source and takes whatever
`|rV| < 1` the geometry gives. The shortfall is direction-dependent, so the rendered
ITD is short of a real source's by a varying amount. The image also shifts when you
turn your head. CAP (Menzies and Fazi) fixes that by constraining the one quantity
the ear actually reads below the crossover.

Below ~700 Hz the ear localizes by ITD, and ITD depends only on the **interaural
component** of the incident field. The rigid-sphere low-frequency diffraction factor
multiplies every incident wave equally, so it cancels out of the ratio and leaves one
scalar constraint on the gains:

```
rV . e  ==  u_s . e        e = interaural axis, u_s = source direction
```

Matching one scalar is satisfiable where matching a 3-vector is not. Any two speakers
straddling the target hit it exactly, so the rendered ITD equals a real source's at
that bearing. Because `e` is fixed in the head frame while the speakers are not,
re-solving per block against the current `e` **is** the head-rotation compensation.

`cap.c` applies this as a projection on top of the selected panner, not as a fourth
panner. Weighting the correction by the seed gains collapses it to a multiplicative
tilt `g_k = g0_k * (1 - lam * a_k)`, which means a speaker the panner left silent
stays exactly silent. CAP never recruits a distant speaker to buy an ITD, and a VBAP
seed stays on its triangle. Facing the source the constraint is already satisfied and
CAP is a no-op, so it reduces to whatever panner seeded it. It fades out with
`bwa_source_set_spread`, because an engulfing source has no single bearing to fix.

**Two known exclusions.** Spectral spread (`BWA_SPREAD_SPECTRAL`) replaces the
single-path output stage with per-band targets, and those bands never see the
projection. A spread source in that mode gets plain dual-band on its low bands and
no ITD correction at all, rather than the documented fade. Projecting them is not a
one-liner: the scattered bands each sit off the point bearing and need their own ITD
target. Both modes are off by default, so it is a corner, but a real one. Second, the
offline scoring path (`bwa_panner_gains_batch`) never solves a low band, so CAP cannot
be swept there the way `--focus` sweeps SPCAP.

`cap.c` computes everything in room space on purpose. The SPCAP and VBAP direction
caches key on listener **position**. Rotate the interaural axis into room space
instead of rotating the speakers into head space, and a head that only turns
invalidates no panner cache. A seated listener costs one 3-vector rotate plus one dot
product per speaker per block.

**What the array can and cannot do.** `rV` is a convex combination of speaker
directions, so no non-negative gain vector renders an ITD more lateral than the most
lateral speaker the panner lit. CAP clamps the target into that range and saturates
there rather than diverging. On the default grid from the center this binds only when
the head turns to put the source within about 11 degrees of the interaural axis while
the nearest speaker sits 15 degrees off it. Over the `dsp_test` yaw sweep that is 2 of
24 angles, and the worst residual is 0.017 against dual-band's 0.404.

CAP requires dual-band, since the low band is the only thing it touches. It is the one
engine feature that reads head orientation into the speaker path, so it wants a real
tracked pose. With an identity head it still corrects ITD for a listener facing room
ahead, but the head-rotation benefit is exactly what you are not getting.

This implementation deliberately leaves out the near-field ILD arm of the published
method (one first-order filter per image). It needs per-speaker frequency-dependent
gain, which would make this a render mode rather than a gain-vector modifier and
break the bus seam. The
near-field proximity shelf and near-listener widening cover adjacent ground.

### How this differs from the reference implementation

VISR (`librcl/cap_gain_calculator`, `libpanning/CAP`) is the authors' own CAP, and it
uses the **same constraint**: its `a[i] = rL . (r[i] - rI)` is this file's
`a_k = u_k.e - u_s.e`. Two things differ, both deliberate.

**The objective.** VISR minimizes total energy subject to the constraint plus a unit
gain sum, which has the closed form `g_i = (-b*a_i + c) / (c*n - b*b)`. That makes CAP a
standalone panner. This engine instead minimizes the *seed-weighted* change from the
selected panner's gains, which makes CAP a modifier. It inherits DBAP's or VBAP's image
and only corrects ITD, and it reduces exactly to the seed when the constraint is already
satisfied.

**Non-negativity.** The min-energy solution is free to go **negative**, which is how it
reaches ITDs more lateral than any real speaker. This engine's multiplicative tilt on a
non-negative seed cannot, which is where the lateral limit above comes from. That is a
deliberate trade. Negative low-frequency gains are a crosstalk-cancellation-flavored
trick that is sharply position-dependent and can blow up. VISR needs a singularity
guard plus two gain clamps (1.5 pre-compensation, 10 overall) to hold it together. A
CAVE listener who walks and turns is the worst case for that, so this implementation
takes the conservative arm and saturates instead.

### Open question: the CAP band

CAP currently rides the dual-band low band, so its crossover is 700 Hz. That number comes
from the Gerzon rV/rE argument, not from ITD. The ITD literature puts the useful range
higher, and the three sources disagree. VISR's own header says "valid in ITD frequency
range ~(0,1000) Hz", Zhao et al. (2025) low-pass at 1500 Hz, and this engine splits at
700 Hz. Since CAP is justified by ITD and not by rV, there is a real case for decoupling
the two crossovers and running CAP wider than the panner's dual-band split. Untested: it
needs a listening or measurement call on the rig, not a decision from theory.

## Multi-listener compromise (`bwa_set_extra_listeners`)

Single-listener panning is exact for the tracked head and wrong for every other
occupant, and CAVEs usually hold a group. With extra listener positions supplied
(up to 3), `compute_gains` solves the same source once per listener. Each extra
keeps its **own** SPCAP/VBAP cache, since those caches are listener-keyed. The solve
then takes the per-speaker **energy mean** `g[k] = sqrt(mean_i g_i[k]²)`, the L2
barycenter of the individual renderings. The solve preserves constant power, and every
occupant hears an image biased toward their own solve instead of one exact and the
rest wrong. Everything else (spread direction, Doppler, air absorption, reverb-send
distance, the headphone renders) stays primary-relative. Call contract:
[api.md](./api.md#extra-listeners-multi-occupant-compromise).

## Gain ramping

`dbap_gains` writes `gtarget`. The mixer holds `gcur` and interpolates
`gcur → gtarget` across the block (per-sample, or a short per-block fade). Never
apply a new gain vector discontinuously: a position jump otherwise produces
audible zipper noise. This is a hard invariant.

## Per-speaker alignment

CAVE speakers sit at unequal distances from the working area, so the final output
stage corrects each channel after the mix and before the device write. This is the
spec's `align_speakers`. `align.c` implements it as `align_process`, driven by
per-speaker values in the layout file (schema parsed in `layout.c`). Per channel,
in order:

- **Correction FIR** (`eq`, up to `BWA_EQ_TAPS` = 512 taps): the speaker-flattening
  inverse EQ written by `bwa_calibrate --eq`. Applied before the gain+delay.
- **LF room-EQ cuts** (`room_eq`, up to `BWA_ROOM_EQ_MAX` = 8 sections): RBJ peaking
  cuts for room modes, written by `--room-eq`. Seated installs only: while the listener is more
  than 0.25 m from the measurement point, or an extra listener is set, they glide to bypass, and
  they come back within 0.15 m. Also before the gain+delay.
- **Directivity comp**: a broadband gain plus a high shelf from the layout's `directivity`
  model, re-aimed at the tracked listener. Calibration does not write it. See
  "Compensating speaker directivity for the tracked listener" below.
- **Gain trim**: per-speaker level equalization.
- **Delay line**: a short integer-sample delay aligning arrival times to a
  reference.

The gain trim + delay are not optional for a real array, but they are trivial DSP.
The two EQ stages are optional and bypass when absent. See
[calibration.md](./calibration.md) for how `bwa_calibrate` measures and writes the
other four.

### Re-aligning to the tracked listener (`bwa_set_tracked_align`, off by default)

The reference the trims align to is **fixed**, so the array is time-coherent at one point
and progressively less so as the listener walks away from it. Turn this on and the output
stage re-references that alignment onto the tracked listener, so coherence follows the
head. VISR has the same component (`librcl/listener_compensation`).

The correction is pure geometry. Per speaker, against `Layout.ref`:

```
dref = |speaker - ref|
dlis = |speaker - listener|
extra delay (frames) = (dref - dlis) * rate / c
extra gain  (linear) = dlis / dref
```

Sign: walk **toward** a speaker and its wavefront arrives early and loud, so the fix
delays it further and turns it down. The engine then shifts the delay set so its minimum
over the array is zero. That does three things. It makes the correction purely relative,
since a delay common to every speaker is just latency. It keeps every target non-negative,
so the aligner only ever reads further back in its ring. It also makes a listener standing
exactly at `ref` bit-exact identity rather than approximately so. The cost of that choice
is added latency. At 1 m off-center the speaker you walked toward is delayed about 280 frames
(5.8 ms at 48 kHz) and the speakers you walked away from not at all. Every speaker waits for
the farthest one, so the aligned wavefront reaches you about 140 frames (2.9 ms) later than it
does at the reference.

Both corrections ride on top of the layout's own trims and are slewed, never stepped.
Nothing here touches the gain solve, so it composes with every panner and re-solves
nothing.

#### Why it is off by default

Every delay change is a resampling event on that speaker. A walking listener means every
speaker's delay line gliding at once, which is one simultaneous Doppler shift per speaker on everything the
array plays. That is a global, always-audible failure mode, unlike a local one. Two guards
keep it usable, and both are yours to tune:

- **Dead zone** (`dead_zone_m`, default 0.05). The engine recomputes nothing until the head
  moves further than this from where it solved the standing targets. Tracker position
  output is jittery. Without a dead zone the array glides permanently. 5 cm of slack costs
  0.15 ms of residual arrival error, well under the ~1 ms scale where precedence and
  comb-filtering start to read, and about 3% of the correction at a 1.5 m excursion.
- **Rate limit** (`slew_frames_per_s`, default about 63 at 48 kHz). The ceiling on how fast
  a speaker's delay may change. That rate over the sample rate **is** the resampling ratio,
  so it is what bounds the pitch shift. The default is stated as a listener closing speed
  it can follow, 0.45 m/s, which works out to 0.13% of shift (2.3 cents). A brisk walk at
  1.4 m/s therefore outruns it on purpose. The alignment lags, then catches up when the
  listener slows. Stale alignment is the cheap failure. Warble is not.

The mechanics mirror the tracked room EQ ([`calibration.md`](./calibration.md) -> "`--room-eq-grid`"):
`rt.c` re-derives the targets each block
from the live listener position and hands them to `align.c`, which slews toward them.
Because it reads the active listener position it fires on both listener paths, the
committed pose and the internal tracker, which writes that field directly.

Off is exact, not approximate. While no channel is displaced, `align_process` runs its
original integer delay tap and the output is bit-identical to a build without the feature.
The fractional (linear-interpolated) tap engages only once something leaves identity, and
disengages again the moment everything lands back. Toggling either way glides.

Two limits to know. Corrections saturate about 4 m from the reference, which is the delay
headroom the ring reserves. The per-speaker level trim is clamped to +/-6 dB, because a
listener standing on top of a speaker asks for an unbounded cut on it and an unbounded
boost on the far side.

**That level clamp binds inside the working area, so treat the gain half as partial.** On
the shipped grid a listener 1 m off center already asks for -9.5 dB on the nearest speaker
against a -6 dB clamp, and at 1.5 m they are standing on one. The delay half stays exact
across the same excursion. Saturating is the safe failure, but it does mean the level
re-reference is fully applied only near the middle. The two halves ride one toggle. If the
rig says the level half hurts, splitting it off is a small change.

**The added latency is not reported anywhere.** `bwa_get_output_latency_frames` does not
include the tracked-align shift, so a client doing audio-video sync against the DSP clock
will drift as the listener walks: about 140 frames of aligned-arrival delay 1 m out, with
single speakers shifted by up to about 280. The drift reverses as they
return. Nothing else in the engine has position-dependent latency. Worth knowing before
you use this in a session that also cares about AV sync.

Untested on hardware. The by-ear question is whether the improvement in coherence is worth
any warble the rate limit still lets through, and that is a rig call, not a theory call.

### Compensating speaker directivity for the tracked listener (`bwa_set_tracked_directivity`, on by default)

A speaker is loudest on its acoustic axis and falls off to the sides, more so with
frequency. The Genelec 4410A is within 2 dB of on-axis out to 60 degrees at 250 Hz, about
7 dB down there at 4 kHz and 17 dB at 16 kHz. The trims align the array at one point, and the gain solve
assumes every speaker reaches the listener the way it reaches that point. A tracked
listener does not stay there. Walk toward one wall and you move onto those speakers' axes
and off the far wall's, so the far wall loses treble, and the phantom images that depend on
a level balance across speakers pull toward the near wall.

The engine can put the loss back. The layout carries a `directivity` model (the vendor's
measured balloon, converted by `tools/directivity/clf_to_json.py`; see
[layout-schema.md](./layout-schema.md) and [calibration.md](./calibration.md)) and each
speaker's `aim`. Each block, per speaker:

```
theta_ref = angle(aim, ref - speaker)          the listening point's bearing off the axis
theta_lis = angle(aim, listener - speaker)     the live listener's
broadband (dB) = lo(theta_ref) - lo(theta_lis)
shelf     (dB) = [hi(theta_ref) - hi(theta_lis)] - broadband
```

`lo` and `hi` are the model's power-mean loss below and above its split frequency (1 kHz
by default). The align stage applies the pair as a broadband gain plus a high shelf at the
split, per channel, glided at 24 dB/s. So the comp is identity at the listening point, a
boost with extra treble as the listener moves off a speaker's axis, and a cut as they move
onto one. It rides on top of the trims, touches no gain solve, and works with every panner:
the same shape as tracked alignment, one stage over.

Why it is on by default where tracked alignment is off: it is pure gain. No delay moves, so
nothing resamples and there is no warble to guard against. A layout without a model is a
no-op, and off glides back to the layout's own trims.

#### What it can and cannot do

Given a speaker's loss versus angle off its axis, can you compensate the drop dynamically
from the tracked position? Yes, within four limits that decide how far to push it:

- **The loss is frequency dependent, so one gain is the wrong shape.** Below about 500 Hz a
  small box is close to omnidirectional and needs nothing; at 10 kHz the 4410A is 7 dB
  down at 45 degrees and 12 dB at 60. A broadband gain fitted to the treble over-boosts the bass by that
  much, and one fitted to the bass does nothing where it matters. Two bands is the smallest
  honest shape. It leaves a residual of a few dB against the true 27-band curve at the band
  edges: 45 degrees off a 4410A's axis, the comp overshoots by 2 dB around 5 kHz and falls
  6 dB short at 16 kHz. The full correction is a per-speaker graphic EQ that follows the head,
  which the headphone audition already runs (next bullet) and the array does not.
- **Boosting a speaker the listener is far off-axis of raises the room, not the listener.**
  The model describes the direct sound. The reverberant field is set by the speaker's
  total radiated power, which the boost raises uniformly, so past the -6 dB angle you buy a
  little direct level and a lot of reverberant treble, and the direct-to-reverberant ratio
  that localization rides on gets worse. That is why the comp clamps the broadband gain at ±6 dB
  and the high band's total (broadband plus shelf) at ±10 dB instead of chasing the curve.
- **It compensates the level, not the beam.** Off-axis, a two-way speaker also has a
  crossover lobe and, with a waveguide, a different horizontal and vertical width. The
  model is the power mean over rotation about the axis, because the mounting roll is not in
  the layout, so a speaker mounted on its side gets the average of its two planes. On the
  4410A the two agree within 2 dB over most of the range but differ by up to 6 dB around
  2 to 2.5 kHz, where the woofer beams just under the crossover, so in that band a box
  rolled 90 degrees is up to 3 dB off the mean.
- **The headphone audition simulates the loss at the model's full resolution, so it shows the
  two-band residual.** With a model loaded, `cave_sim` and the `cave_both` headphone tap give
  each virtual speaker its physical off-axis loss toward the live listener: the model's whole
  curve at `angle(aim, listener - speaker)`, absolute, not relative to the listening point,
  because the real array has that loss. It runs as a graphic EQ with one section per model
  band (see "The array sim's room" below), within 1 dB of the table out to 90 degrees. The
  comp (relative, two bands) and the simulated loss (absolute, full curve) combine the way the
  real room would, so what you hear on a walk is the comp's residual, its clamps and its glide
  lag (the simulated loss glides at 96 dB/s, four times the comp's rate), not a cancellation of
  two matching approximations. The `monitor` test pins it: at 45 degrees off a 4410A's axis
  with the comp on, the audition equals the comp plus the model's loss to within 0.4 dB, and
  that residual peaks at 6.4 dB. The array's own output never sees the simulated loss: the
  `cave_both` monitor works on a copy of the array's buffer.
- **The direct binaural render has no speakers to compensate.** `BWA_PROFILE_BINAURAL`'s bus
  carries only synthesized-diffuse taps decoded through virtual directions, so that profile
  skips the whole align stage (the trims, the correction FIR, the room EQ cuts, tracked room EQ,
  tracked alignment and this comp) and builds no simulated room. `bwa_set_tracked_directivity`
  keeps its value and has nothing to act on in that profile.
- **It is single-listener.** The correction changes what every other occupant hears. That
  is the trade every tracked feature makes, and `bwa_set_extra_listeners` does not reach
  into it.

One more loss follows the listener the same way and is not in the model: an acoustically
transparent screen's transmission loss rises with incidence angle. Nothing measures it
yet. Calibrate through the screens and the trims carry it at the listening point; the comp
only sees the speaker.

A/B it on the rig: pan a bright source to one wall, walk to the opposite wall, toggle. The
measurable claim is a flatter speaker-to-speaker treble balance off-center; the audible one
is that the far wall keeps its brightness as you walk away from it. Untested on hardware.

## Propagation effects (opt-in, per source)

Physically-motivated per-voice effects, toggled per emitter (default off,
phonon-free). Full call contracts and parameter values:
[api.md](./api.md#propagation-effects-control-thread-per-frame). The design points
that belong here:

- **Doppler** renders the voice through its acoustic propagation delay,
  `distance / c`, on a per-voice fractional delay ring. The read tap follows
  the target delay, and *its rate of change is the resampling ratio*
  `1 − v_radial/c`. The pitch shift falls out of the changing delay, so you never
  supply a velocity. This is a **per-source** delay, distinct from the
  **per-speaker** align delay above. The two compose. The delay saturates past ~8 m
  (bounding the ring), and ring indices stay integer (the fraction is a separate
  float), so a voice running for hours never loses sample precision. Where the
  target delay comes from is its own section,
  [below](#doppler-follows-your-motion-not-your-frame-timing).
- **Air absorption** is a distance-driven one-pole low-pass on the direct path
  (cutoff ≈ 18 kHz near, −650 Hz/m, ≥1.2 kHz floor).
- **Loudness compensation** is the perceptual counterpart of distance attenuation:
  at lower levels the ear loses LF sensitivity (ISO 226), so an attenuated source
  reads *thin* as well as far. An LF shelf restores 0.4 dB per dB of attenuation,
  capped +8 dB. A stylization, not physics: strict realism leaves it off.
- **Near-field proximity** (`bwa_source_set_proximity`) is the near mirror of loudness
  compensation: an LF shelf that rises linearly from 0 dB at 1 m to +6 dB at the head.

All ramp per sample (no zipper) and tap the reflection send *before* themselves.

**Source spread/size** gives a source angular width: a waterfall or a crowd
shouldn't collapse to a point. It runs in the per-block gain solve, not the sample
loop, renormalized to *the panner's own power*. Widening redistributes energy
without re-leveling and keeps the centroid on the source direction. It is
panner-agnostic, and the new gains ramp like any other gain change. Three render
modes sit behind `bwa_set_spread_mode` (an atomic live A/B, like the panner switch):

- **Lobe** (default): the engine blends the panner's point gains toward a
  width-controlled lobe `(½(1+cosθ))^q` centered on the source direction (`q`
  shrinks as spread→1, widening the lobe). One solve: smooth and cheap, but the
  extent is a reshaping of gains solved for a *point*.
- **MDAP** (Pulkki 1999, multiple-direction amplitude panning): a ring of virtual
  sources around the source direction: 8 at the full cone angle (`spread`·90°)
  plus 4 offset at half, at the source's own distance, each panned with the
  *selected panner*, summed, and renormalized to the point solve's power. The
  extent is built from real panner solves, so it inherits the panner's character
  (VBAP stays sparse per direction, SPCAP stays placement-corrected) and sharpens
  the extent's edge. ~13× the gain-solve cost, block-rate + dirty-gated, so still
  cheap. At spread→0 the ring collapses onto the point solve, so MDAP and lobe
  meet continuously.
- **Spectral** (Zotter/Frank phantom-source widening): the source splits into 6
  complementary bands (crossovers at 250, 700, 1800, 4500 and 10000 Hz) and each
  band pans to its *own* direction inside the cone, the low band staying put. Every
  band gain is a real panner solve, so the extent is panner-true as MDAP's is. The
  difference is what arrives at the speakers. Different frequencies come from
  different speakers, so there are no coherent copies to collapse into a phantom or
  to comb as the listener walks. That is width with no decorrelation noise, and it
  is the mode to reach for when a wide source has to survive a walking listener.
  About 6 band filters plus 6 gain sets per wide voice. Point sources pay nothing.

Both MDAP's ring and the spectral mode's band directions hang off an orthonormal
frame around the source direction. That frame is **parallel-transported** per voice
(project the previous frame off the new direction) rather than derived from a fixed
up-vector. The fixed-up branch flips the frame ~180° in one solve when a moving
source leaves the pole zone, which teleports the ring/band directions. Pulkki's
reference `vbap` external carries the same state for the same reason. The `rt`
test sweeps a wide source over the zenith and pins step-to-step continuity.

Either mode still feeds every speaker the **same signal**: coherent copies, which
collapse to phantom images and comb-filter *position-dependently* as the tracked
listener walks. **`bwa_set_decorrelation`** (off by default, live A/B) splits a spread source's
energy: the coherent share takes the normal path, the rest routes through a
per-speaker **sparse velvet-noise filter bank** (`rt.c`, ~30 signed taps jittered
over 30 ms with an exponential envelope, unit energy; Välimäki et al.'s
velvet-noise decorrelator, DAFx-17/18; time-domain, no FFT, no onset latency). The
split amplitude is `sqrt(spread)` and ramps per sample. Power is conserved because
incoherent energy adds. The same filter bank renders the parametric bed's diffuse
stream (below).

**Near-listener widening** (`bwa_set_near_spread`, off by default): a source
approaching the head subtends a growing solid angle, but a point panner collapses
it into the nearest speaker and snaps it across the head as it passes through. With
a radius `R` set, every source's spread is floored at `1 − dist/R` in the gain
solve (untouched beyond `R`, fully wide at the head). The widened part rides
the selected spread mode and the decorrelators. Sources flying through the room are
the common CAVE case this exists for.

**Metric source size** (`bwa_source_set_size`, radius in meters, 0 = point) is the
physical parametrization of the same machinery: the spread is floored at the angle
the radius subtends from the tracked listener, `asin(r/d)/(π/2)`, capped at 1 when
the listener is inside the source. A 2 m waterfall therefore *stays* 2 m wide as
the listener walks (an angular spread would change physical size with distance).
A sized source also subsumes the near-listener policy (engulfment = the `d < r`
case). The larger of spread and the size-derived floor wins. Everything
downstream (lobe/MDAP, decorrelation, constant-power) is unchanged.

**Anisotropic extent** (`bwa_source_set_extent`, width + height each 0..1) is the
BS.2127-style refinement: a shoreline is wide but not tall, rain is tall but not
wide. The ring modes squash their virtual-source cap per axis (affine tangent
scaling: a 1×0 extent is a horizontal *arc* of real panner solves, never a
collapse). The lobe stretches its falloff on the extent ellipse. Width/height are
room-referenced, so anisotropic sources use the up-anchored frame (with its pole
ambiguity: "width" straight overhead is undefined, same as BS.2127) instead of the
transported one. Equal extents are exactly the isotropic spread, same solve path.
The size/near floors apply to both axes. Pinned in the `rt` test (vertical-spill
contrast + iso-equality).

### Doppler follows your motion, not your frame timing

You commit positions once per video frame. The audio thread sees a commit at its
next block boundary. Read straight off the committed position, `distance / c` is
a staircase, and the times of its steps are the drain times: rounded to the
block, bunched when the device pulls several blocks at once, late after a hitch.
The delay smoother turns every one of those into pitch wobble. The motion was
smooth. The timing was not.

The engine does what game netcode does with snapshots, and what RWTH's Virtual
Acoustics does with its motion keys:

1. Each commit carries a time. `bwa_commit` stamps it on the control thread
   with the moment of the call. `bwa_commit_stamped` takes your frame's own
   time instead (below).
2. The audio thread keeps 16 snapshots: the stamp, the listener and every
   source. A client that commits more than 16 times inside the playout delay
   (240 Hz after a hitch) has its snapshots thinned evenly, never dropped at
   one end.
3. The Doppler target is the snapshots, interpolated at a playout time that runs
   a little behind the newest one. It never extrapolates. A predictor steps its
   output when it turns on, off or wrong, and that step is a chirp.

The rules that fall out:

- **The playout delay** is the longest commit interval plus the worst lateness
  seen in the last 4 s, plus 2 ms. A 60 Hz client on 256-frame blocks gets 24 ms.
  The cap is 150 ms. The interval is the shorter of two: between the stamps,
  and between the arrivals on the audio thread. A slow frame shows in both the
  lateness and the stamp interval when the stamp is your frame's start, and
  the shorter interval keeps it from being counted twice.
- **A hitch** runs the playout out of snapshots once. The source holds its last
  committed position, the delay grows to cover a hitch of that size, and the
  next one plays through. Four seconds later the delay comes back down, at no
  more than 1% of playout rate, which is 1% of the shift in pitch. This holds
  for both calls. The table under "Your frame time on the commit" has the
  delay each one leaves.
- **A gap past 150 ms** is a jump, not a motion to replay late. The delay glides
  to the new distance like any teleport, and the playout delay does not grow.
  For `bwa_commit` the gap is an interval between commits. For a frame time it
  is a commit that arrives more than 150 ms after its frame.
- **A play starts at rest** at its committed position, glide or not. Move a
  pooled source and play it in one frame, and nothing sweeps. A retrigger of a
  glide source that is heard keeps its motion. Turning Doppler on in mid-flight is
  different: every voice keeps its snapshots, so the line starts on the motion.
- **Listener and source are read at one playout time.** A source that moves
  with the listener keeps its delay exactly. Commit them together. Commits less
  than 1 ms apart share a snapshot.
- **The two clocks never meet.** Stamps are compared only with each other, and
  the playout time advances with the audio thread's own frame count. No sink
  timestamp is read, so a sink with a coarse clock costs nothing.
- **Only the Doppler target waits.** Gains, panning and the other distance
  effects use the newest commit, unless the source has glide on. See "Glide: a
  moving source between commits" below.
- **No stamp** from `bwa_commit` on `BWA_SINK_MANUAL`, or from either call
  before `bwa_start`: a commit's time is the block that drains it. That is
  exact when you commit on the block, and deterministic always.
- **A tracked listener** moves per block, outside any commit. It ramps from the
  last block's pose to this one.

Measured: a 1 kHz source flying past the listener at 7.8 m/s, 60 Hz commits,
256-frame blocks. The numbers are the pitch error in cents, rms and worst, over
the steady part of each pass, against the exact trajectory.

| Schedule | Committed distance | Snapshots |
|---|---|---|
| Blocks on time, even frames | 0.82 / 1.7 | 0.08 / 0.2 |
| 256-frame blocks in 480-frame device periods | 0.96 / 2.7 | 0.11 / 0.6 |
| Blocks pulled 2048 frames at a time | 3.16 / 7.5 | 0.13 / 0.5 |
| Blocks pulled 4096 frames at a time | 8.83 / 17.7 | 0.18 / 0.9 |
| Frame times jittered, 5% of frames doubled | 1.57 / 7.9 | 0.09 / 0.4 |
| A 100 ms hitch every 2 s | 5.41 / 29.8 | 2.30 / 26.4 |
| Commit made 0 to 5 ms after the frame it animated | 0.84 / 2.8 | 0.46 / 1.4 |
| Doppler turned on in mid-flight | 2.19 / 33.2 | 0.09 / 0.4 |
| Manual sink, 60 Hz frames stepped over the blocks | 0.82 / 1.7 | 0.69 / 1.3 |

The probe's own floor is about 0.08. `test_doppler_fft --matrix` runs 540
schedules (four block sizes, five pull patterns, six frame rates, even, jittered,
dropped, hitching and stopping clients), and the snapshots are worse in none.
`test_doppler_fft --wobble <f> <block> <fps>` prints one block size and frame
rate with the rest: commits per frame, late commits, the manual sink, a source
riding with the listener.

#### Glide: a moving source between commits

The same staircase reaches the gains. The panner solves a source where its
last commit put it, so every gain target moves once per commit: it ramps over
one block and then holds until the next commit. On a tone that is amplitude
modulation, with sidebands at your frame rate.

That is the default, and it stays. A committed position is where the source
is, from the next block on. `bwa_source_set_glide` opts one source out. Each
block then places that source on the path through its snapshots, at the
placement time of the block's last sample, and the gain targets move every
block along your motion. [api.md](./api.md#glide-place-a-moving-source-between-commits)
is the guide. This section has the rules and the measurements.

Everything on the audio thread that derives from the source's position reads
that one position:

- the panner (DBAP, SPCAP, VBAP) and the extra-listener compromise
- distance attenuation, the per-source attenuation override, air absorption,
  loudness compensation, the proximity boost, the distance-driven reverb send
- manual directivity
- spread: metric size, near spread, the hole floor, the lobe, the MDAP ring
  and the spectral split
- CAP
- the direct binaural render: the SH encode and each voice's HRTF direction
- the image sources

The Steam Audio scene, pathing and reflection simulations run on their own
threads and read the position you set.

The rules:

- **Glide has its own playout time.** It reads the snapshots the Doppler delay
  reads. The Doppler delay covers the worst commit of the last 4 s, because a
  snapshot that is not there yet is a pitch error. Placement runs closer: a
  late snapshot costs it a short hold, not a pitch error. Its delay is the second-longest commit interval among the window's
  eight half-second buckets, plus the second-worst lateness, plus 2 ms. It is
  never less than the newest commit needs and never more than the Doppler
  delay. One slow frame is forgotten within half a second. Two inside 4 s are
  your cadence.
- **It re-aims fast.** The placement time runs within 25% of real time while
  it re-aims, where the Doppler time stays within 1%. While it catches up
  after a hitch, the source moves up to 25% fast.
- **On a steady client the two times agree**, so a source with Doppler and
  glide both on is delayed and panned along one path. With blocks on time and
  commits that arrive unevenly, the placement runs ahead of the Doppler
  target by up to 2 ms with a frame time and 4 ms without. Behind 480-frame
  device periods it runs ahead by up to 9.3 ms, frame time or not. Behind
  device pulls deeper than the block the placement delay also wanders inside
  one client. At 256-frame blocks behind 2048- or 4096-frame pulls it wanders
  by 0.6 to 5.8 ms with commits on time, and by up to 10.4 ms with commits 0
  to 5 ms late. At 1024-frame blocks it wanders by 19 to 23 ms. The path
  error there is 0.2 to 63 mm rms, where a step source reads 84 to 194 mm.
  The sideband probe below does not see this wander: it is slower than the
  probe's 29 Hz guard. After a single hitch the two times part until the
  Doppler window forgets it: the gains are back in half a second, and the
  pitch follows the rule above.
- **The listener is always live.** Every source, glide or not, is solved and
  mixed against the live listener: the newest committed pose, or the tracked
  head. Only a glide source's own position is late. A glide source and the
  listener are therefore not from one frame of your scene: a source that
  rides the listener trails it by listener speed times the placement delay.
  The array-sim room, the tracked trims and the extra listeners read the same
  listener.
- **A listener move is a step for every source.** It lands on the next block,
  however far. Move a source and the listener together faster than the jump
  line and both land on that block. Under the line the listener lands and the
  glide source follows one placement delay later.
- **A commit that moves a glide source faster than 100 m/s is a jump.** The
  speed is the distance from the snapshot before, over the snapshot interval.
  A jump fills the source's history with the new position, so the source
  lands on the next block and the gains ramp across that block, as for a step
  source. The Doppler target steps with it, and the delay smoother bends the
  pitch on the way: a 3 m move away from the listener dips
  the pitch to 0.90 of nominal for about 0.1 s, as it does for a step source,
  and starts one playout delay sooner.
- **A play starts on its commit**, as turning glide on does: the next commit
  fills the history, so a pooled source moved and played in one frame does not
  glide in from its old place. A retrigger of a glide source that is heard is
  the exception and keeps its history, so it does not jump. Heard means
  audible as the block began (playing, its first block mixed, its gate open)
  with no stop or pause in force when the play lands. A second play in one
  block joins when the first did. A moving source that starts from silence
  pays for it: it holds on its commit for one placement delay, 31 mm ahead of
  its path at 2 m/s on 60 Hz frames.
- **Turning glide on starts from the committed position.** The next commit
  fills the history, then the source falls one delay behind and follows.
  Turning glide off and on again in one frame is therefore a jump.
- **A source at rest costs what it did.** A voice whose position and listener
  did not change is not solved again, glide or not, and a glide source at rest
  renders the bits a step source renders.
- **A moving glide source is solved every block**, where a step source is
  solved once per commit: 3.1 times as many solves at 60 Hz on 256-frame
  blocks.
- **Gains still ramp.** The solve moves the targets, and the ramp across the
  block is unchanged.

Measured: a 1 kHz tone flying past the head at 7.8 m/s, 0.8 m away, on
`examples/dome_24.json` through the public calls on the manual sink, 256-frame
blocks, DBAP. The number is the power more than 29 Hz from the carrier against
the power within 29 Hz, at the closest approach, in dBc. Lower is cleaner. The
first number is the `cave_sim` output and the second is the speaker bus. The
glide column is the mean over 19 start phases of the path against the frames,
and in brackets the worst pass of the worst phase.

| Commits | Glide off | Glide on |
|---|---|---|
| 30 Hz, `bwa_commit` | -22 / -25 | -62 / -64 (-58 / -61) |
| 60 Hz, `bwa_commit` | -29 / -32 | -55 / -57 (-49 / -52) |
| 120 Hz, `bwa_commit` | -35 / -38 | -45 / -48 (-43 / -46) |
| 60 Hz, `bwa_commit_stamped` | -29 / -32 | -79 / -78 (-77 / -77) |
| 60 Hz, `bwa_commit_stamped`, commit 0 to 5 ms late | -28 / -31 | -79 / -78 (-77 / -78) |
| 60 Hz, `bwa_commit_stamped`, blocks pulled 2048 frames at a time | -22 / -25 | -73 / -78 (-69 / -78) |
| 60 Hz, a 100 ms hitch at every pass | -23 / -27 | -49 / -50 (-44 / -45) |
| A commit on every block | -80 / -78 | -80 / -78 (-80 / -78) |

The three `bwa_commit` rows are the manual sink's own limit. That sink has no
clock, so a commit's time is the block that drains it, and your frame times
are rounded to the block. The path is right and its timing is not. The 30 Hz
row reads better than the 60 Hz row because of the probe: 30 Hz
frames against these blocks beat at 7.5 Hz, inside the 29 Hz band the probe
counts as carrier. Measured as distance from the true path instead, the three
rows read 10, 11 and 8 mm rms, against 2.5 mm with a frame time.

On a device `bwa_commit` stamps each commit when you call it. The same fly-by
in real time on the null sink, from a 60 Hz loop, one run of each:

| Commit made | Glide off | Glide on, `bwa_commit` | Glide on, `bwa_commit_stamped` |
|---|---|---|---|
| On time | -29 / -32 | -68 / -74 | -79 / -78 |
| 0 to 2 ms late | -29 / -32 | -52 / -56 | -79 / -78 |
| 0 to 5 ms late | -28 / -31 | -46 / -48 | -79 / -78 |

A commit that runs a varying time after its frame carries that as a rougher
path. Your frame time removes it.

By panner, on the speaker bus, 60 Hz with a frame time:

| Panner | Glide off | Glide on | A commit on every block |
|---|---|---|---|
| DBAP | -32 | -78 | -78 |
| SPCAP | -28 | -69 | -69 |
| VBAP | -23 | -38 | -38 |

With Doppler on, the same probe reads -49 to -53 with glide on and -29 to -32
with it off. The tone itself sweeps 220 Hz per second through the window
there, and a commit on every block reads -48 to -54.

One 100 ms hitch on a 60 Hz client, 2 m/s. How far behind the true motion
each clock renders, in ms:

| Time after the hitch starts | 0.05 s | 0.1 s | 0.2 s | 0.3 s | 0.4 s | 0.5 s | 0.6 s | 1 s | 3.9 s | 5.5 s | 6.9 s |
|---|---|---|---|---|---|---|---|---|---|---|---|
| Placement (glide) | 51 | 104 | 83 | 59 | 37 | 28 | 25 | 23 | 23 | 23 | 23 |
| Doppler | 51 | 104 | 105 | 106 | 106 | 106 | 106 | 107 | 107 | 92 | 78 |

Both read 23 ms before the hitch. A client that hitches at every pass keeps
the long delay, and reads -49 (`cave_sim`) and -50 (bus) on the fly-by.

A 1 m step of a playing glide source in one commit. When the rendered
position lands, counted from the commit:

| How you commit | Lands after |
|---|---|
| Every frame at 60 Hz | 27 ms |
| Every frame at 30 Hz | 43 ms |
| Only on a change, 43 ms after the last commit | 53 ms |
| Only on a change, 100 ms after the last commit | 107 ms |
| Only on a change, 140 ms after the last commit | 149 ms |
| Only on a change, 300 ms after the last commit | 5 ms, a jump |
| Every frame at 60 Hz, a 100 ms pause, then the step | 123 ms |
| Every frame at 60 Hz, a 300 ms pause, then the step | 94% at once, the rest in 27 ms |
| Every frame at 60 Hz, a 2 m step (120 m/s) | 5 ms, a jump |
| Every frame at 30 Hz, a 2 m step (60 m/s) | 43 ms |
| Every frame at 30 Hz, a 4 m step (120 m/s) | 5 ms, a jump |

With glide off every row is 5 ms: the next block.

A 3 m move from one side of the head to the other in one commit, with an
attenuation override of rolloff 2. The loudest block on the way against the
level at either end, and the closest the source was solved to the head:

| Commits | Speed | Glide off | Glide on |
|---|---|---|---|
| 120 Hz | 360 m/s | +0.0 dB, 1.50 m | +0.0 dB, 1.50 m |
| 60 Hz | 180 m/s | +0.0 dB, 1.50 m | +0.0 dB, 1.50 m |
| 30 Hz | 90 m/s | +0.0 dB, 1.50 m | +18.1 dB, 0.19 m |
| 20 Hz | 60 m/s | +0.0 dB, 1.50 m | +18.9 dB, 0.07 m |

The 100 m/s line is a speed, so the distance it allows grows with your commit
interval. At 30 Hz a 3 m move is under it and glides through the head. Turn
glide off and on again around a move like that.

The listener runs a 0.6 m circle, committed with the source at 60 Hz.
Modulation in dBc on the speaker bus and in the direct binaural field, on the
dome (`test_flyby_mod --report examples/dome_24.json`):

| Source | Listener | Output | Glide off | Glide on |
|---|---|---|---|---|
| Rides 1 m ahead of the listener | 3 m/s | bus | -43 | -47 |
| Rides 1 m ahead of the listener | 3 m/s | direct field | -88 | -37 |
| Rides 1 m ahead of the listener | 1.5 m/s | bus | -49 | -52 |
| Rides 1 m ahead of the listener | 1.5 m/s | direct field | -88 | -43 |
| Still | 3 m/s | bus | -49 | -49 |
| Still | 3 m/s | direct field | -42 | -42 |
| The fly-by | 3 m/s | bus | -32 | -46 |
| The fly-by | 3 m/s | direct field | -25 | -37 |

With glide off the riding source is solved 0.00 mm off its offset. With glide
on it trails by 34 mm rms at 3 m/s, 56 mm at worst, and by 17 mm rms at
1.5 m/s, 28 mm at worst. The still source renders the same samples in both
columns. The fly-by gains, down to the listener's own staircase.

The listener is set 3 m past a source at rest in one commit, 5 cm from it on
the way, rolloff 2: the loudest block reads +0.0 dB against the level at rest
at 20, 30, 60 and 120 Hz commits, glide on or off. A source that rides the
listener and is moved with it in one commit lands with it when the move is
over the jump line. Under the line (1.5 m at 60 Hz, 3 m at 30 Hz) a glide
source is off its offset by the whole move at first, and back on it 21 to
37 ms later.

What glide does not fix:

- **Positions that do not change on every commit.** The engine interpolates
  your commits and adds nothing. On the fly-by with a frame time: a 50 Hz
  physics tick under 60 Hz commits reads -38 on the bus where a position per
  frame reads -78, a 30 Hz tick reads -30, and a 60 Hz tick under a 144 Hz
  display reads -35. Glide off reads -30, -25 and -31 on the same three.
  Interpolate a physics transform to the frame before you set it.
- **VBAP** stops at -37 to -38. Its gains have a corner at every triangle
  edge, and a commit on every block reads the same.
- **Block size bounds it.** One solve per block and a linear ramp between: the
  bus reads -55 at 1024-frame blocks and -84 at 64.
- **The manual sink without a frame time** rounds your frame times to the
  block: -55 to -60 at 60 Hz and -46 to -48 at 120 Hz on the bus, depending on where
  the frames fall against the blocks.
- **Point voices in `BWA_PROFILE_BINAURAL`** read -18 on this probe with glide
  on and -14 to -17 with it off. The per-voice HRTF sets that floor, not the
  position.
- **A moving listener** keeps its staircase with any source: the listener
  steps once per commit, and glide delays only the source.
- **A source that rides the listener.** With glide on it trails the listener
  by listener speed times the delay, tracked or committed. Leave glide off for
  a source you attach to the listener or the camera.

The `flyby_mod` ctest pins this on the bare core and through the public calls:
the fly-by on each panner with glide on against off, an orbit against its
exact path, each feature in the list above, still scenes bit for bit, the
live listener (a source at rest under a moving listener bit for bit, a
listener teleport, a source moved with the listener, the rider's trail), the
jump line from both sides, the play rule (a heard retrigger on the path, every
other play on its commit, a pooled Doppler source with no sweep), the hitch
recovery, and
glide off against the committed position in every block. `test_flyby_mod --report <layout>` prints every schedule by
panner, `--table <layout>` the first table, `--live <layout>` the real-time
one, `--events` the steps, the jumps, the hitch and the plays, and `--hash`
the glide-off scenes whose hashes match the build before the call existed.

#### Your frame time on the commit

The engine's own stamp is when `bwa_commit` was called: the frame's time plus
however long the frame took to reach its commit. The engine cannot tell that
second part from real frame jitter. Only you know the frame's time, and
`bwa_commit_stamped(e, frame_time_seconds)` is where you say it. It closes the
last two rows of the table above.

The same fly-by through the public calls, steady part, cents rms and worst:

| Case | `bwa_commit` | `bwa_commit_stamped` |
|---|---|---|
| Null sink in real time, 256-frame blocks, commit on time | 0.09 to 0.18 / 0.3 to 0.8 | 0.08 / 0.2 |
| Null sink in real time, commit 0 to 5 ms late | 0.47 / 1.3 | 0.08 / 0.2 |
| Manual sink, 256-frame blocks, 60 Hz frames | 0.69 / 1.3 | 0.08 / 0.2 |
| Manual sink, 256-frame blocks, commit 0 to 5 ms late | 0.69 / 2.2 | 0.08 / 0.2 |
| Manual sink, 128-frame blocks, 144 Hz frames | 0.12 / 0.4 | 0.05 / 0.1 |
| Manual sink, 512-frame blocks, 30 Hz frames | 1.50 / 3.1 | 0.07 / 0.3 |
| Manual sink, 1024-frame blocks, 30 Hz frames | 1.94 / 4.7 | 0.05 / 0.4 |

`test_commit_stamped --report` prints the manual-sink rows, and
`test_commit_stamped --live` runs the two real-time rows on your machine. The
on-time row moves from run to run with the control thread's wakeup jitter,
which is the point: the engine's stamp carries it and yours does not.

A slow frame costs the same with either call. The frame takes this long to
reach its commit, once, on the same fly-by. Worst pitch error on the way, and
the playout delay from 1 s to 3.5 s after (25.8 ms and 24.0 ms before):

| The frame takes | `bwa_commit` | `bwa_commit_stamped` |
|---|---|---|
| 30 ms | 10.8 cents, 52.2 ms | 11.6 cents, 52.6 ms |
| 60 ms | 20.6 cents, 79.1 ms | 21.3 cents, 79.4 ms |
| 100 ms | 30.8 cents, 121.8 ms | 31.2 cents, 122.0 ms |
| 140 ms | 35.4 cents, 25.5 ms | 35.6 cents, 23.4 ms |
| 200 ms | 61.9 cents, 25.8 ms | 63.9 cents, 23.4 ms |

From 140 ms on the delay does not move. No delay inside the 150 ms cap covers
a frame that slow and the commit interval after it, so neither call learns
it. `bwa_commit` sees an interval of 157 ms. The frame time sees a commit
140 ms late with one interval to come. The source jumps once.

A client clock can misbehave where the engine's cannot, so the playout has
more rules for it:

- **Each clock is its own timeline.** The engine's stamp, a client's time and
  "no stamp" are never compared. A switch between them restarts the playout:
  the Doppler target takes the committed position and follows again within a
  few commits. So does a client time that the engine has to re-base, more than
  1e9 s from the first one it saw.
- **A time that is not finite** makes that one call a plain `bwa_commit`.
- **A stamp earlier than everything in the last 4 s** is a clock that stepped
  forward, and restarts the playout. The margin is half the playout delay, or
  your longest commit interval plus 2 ms if that is more. Half the delay,
  because a restart costs speed times the delay and a step of half that costs
  about the same. One interval, because a true clock can undercut its own
  window by that much: after a run of busy frames, one frame is skipped and
  the next reaches its commit at once. So a forward step shorter than the
  margin is played through. A stamp earlier by the whole cap restarts at
  once.
- **One device pull is judged as a whole.** Behind a deep pull the commits of
  three frames arrive in one block. Each is held against the window as it
  stood before that block. Judged one at a time, each commit moved the window
  for the next, and a 60 ms step behind 2048-frame pulls restarted in 7 of 12
  phases of the pull. It restarts in all 12 now.
- **The times must have jumped.** A lateness that falls and stays down is not
  always a step. A queue between your frame and its commit that clears does
  the same, and so does a device that drops audio. After those two the frame
  times are as true as before, and playing through costs nothing: 0.4 cents
  for a 40 ms queue, where a restart is 11. A step is different in one way:
  one of your times comes later after the one before it than any commit
  interval in the window. So the rule fires only in a device pull that holds
  such a time, with 2 ms of slack. A slow frame makes one too, but the frame
  after a slow one is not earlier than the whole window. A stamp earlier by
  the whole cap needs no jump, so a device dropout of 150 ms or more
  restarts.
- **The margin waits until the window holds a commit interval.** After a
  restart the window holds one lateness, and behind a deep pull that one is
  the latest, not the earliest. The margin is an interval, and nothing says
  what a jump is until the engine has learned one: that takes a second
  commit, or a second device pull behind a deep one. A step inside the wait
  is played through. The same rule covers a pause of 4 s or more, which
  empties the window, and a client that commits less often than every
  150 ms, which never teaches an interval. With no wait, 66 of the 194
  clients in the ctest restart.
- **A stamp earlier than the last one** is a clock that stepped back. The
  time holds until the clock passes it again. If the new lateness leaves the
  delay no room under the cap, the playout restarts instead.
- **Two commits in a row more than 150 ms late** restart the playout: the
  clock stopped, or runs behind since it did. One such commit is a slow
  frame, a gap. A clock that stops for 130 to 150 ms and then runs on behind
  trips neither this rule nor the last one. That is the one case with a delay
  that stays too short.
- **A commit the cap cannot cover is a gap.** A commit later than everything
  in the window by more than 150 ms less one commit interval is rendered as a
  jump, and its lateness is not learned. `bwa_commit` treats a commit interval
  past 150 ms the same way. The lateness is counted from the latest commit in
  the window, so the spread of a deep pull is not taken for a slow frame.
- **The rules are held to true clocks.** A restart costs what a small
  teleport costs. The `doppler_stamped` ctest renders 194 clients with true
  clocks twice, with the engine's stamp and with the frame's time. It
  requires zero restarts, and a steady pitch error with the frame's time that
  is not more than 0.25 cents rms worse than with the engine's stamp.
  `test_doppler_fft --stamped` is the same sweep at 1468 clients, run by
  hand: zero restarts on 2026-12-08. Three true clocks still restart, and
  none is in that sweep: frames that reach their commit more than 150 ms late
  twice in a row, a device dropout of 150 ms or more, and a queue that clears
  on a slow frame (40 ms behind, a 60 ms frame, then on time: 22 cents, where
  the slow frame alone is 21).
- **The frame's time does not always win.** In 14 of the 1468 clients it
  scores worse than the engine's stamp over the whole pass, beyond noise. The
  steady part is better in all 14. Eight of them sit behind 4096-frame device
  pulls, at 120 and 144 Hz with one doubled frame a second and commits up to
  5 ms late: 0.67 to 0.82 cents rms against 0.45 to 0.66. The other six are
  30 Hz clients with commits up to 5 ms late: 1.19 to 1.39 against 0.55 to
  0.95. Behind a deep pull the engine's stamp is the safer choice.

A restart is a glide of speed times the playout delay: 4.7 cents at the 24 ms
of the fly-by (256-frame blocks, 60 Hz), 17 at the 61 ms behind 2048-frame
device pulls, 36 at the 104 ms behind 4096.
[api.md](./api.md#stamp-the-commit-with-your-frame-time) has the table of
what each bad clock does and the worst pitch error on the way.

`test_commit_stamped --steps` prints that table's rows and more step sizes. One
second after each one-time event the fly-by is back at 0.08 to 0.11 cents,
the 130 to 150 ms stop excepted.
Where the table says the delay is longer, it comes down at 10 ms per second
once the 4 s have passed, and reads 0.4 cents while it does.

The frame time you pass must be real, unscaled time. No binding passes one by
default. Each binding's switch, the clock behind it, and when to leave it off
are in [integration.md](./integration.md#the-frame-time).

What it does not fix:

- **The first hitch after a quiet spell still sags.** The playout stalls for
  the hitch (26 cents worst against 30). It no longer lurches afterward, and the
  hitches that follow in the next 4 s cost nothing.
- **The pitch trails the picture** by the playout delay. At 24 ms nobody will
  see it. At the 150 ms cap, after hitches or with deep device buffers, a fast
  fly-by peaks in pitch a little after it passes.
- **A commit with no frame time** keeps the two errors the section above
  removes: a commit made a varying time after its frame (five milliseconds of
  it is half a cent), and manual-sink frame times rounded to the block.
- **A frame time on a clock that is not real time** (a paused or scaled game
  clock, a fixed time step that the machine cannot hold) disagrees with the
  audio. The playout runs out of snapshots or restarts, and you are back to the
  committed distance for as long as it lasts.
- **Motion that is not smooth in any frame clock** stays rough. A source moved
  at a 60 Hz physics rate under a 144 Hz display sits still for two frames and
  then jumps.
- **Image-source reflections** keep their own per-block delay glide, and they
  do not wait. With both on, the direct sound trails its reflections by radial
  speed times the playout delay over `c`: 0.55 ms at 7.8 m/s and 24 ms. On a
  glide source the images mirror the placed position, so on a steady client
  the two stay together.
- **A tracked listener is read now, the source one playout delay ago.** A
  source attached to the tracked head picks up head acceleration times the
  delay over `c`: 0.4 cents at 3 m/s^2 and 24 ms. A tracker slower than the
  block rate still hands the listener over in steps.
- **A play and its commit split by a block boundary** start the line on the
  old position, then jump. That was always so. Issue the play and the commit
  together.

## Headphone renders: direct binaural and the array sim

Two headphone profiles share one decode; they answer different questions.

**`BWA_PROFILE_CAVE_SIM`** is the array audition: a **bus→stereo** transform. It
consumes the same speaker bus the array render does, so it auditions the actual
render: panner spread, alignment, gain staging, everything. Each bus channel is a
virtual speaker at its surveyed room position, heard from the live listener
position through the array sim's room (below). Head orientation rotates the
virtual array. `BWA_PROFILE_CAVE_BOTH` runs this same transform as the rig's
headphone tap.

**`BWA_PROFILE_BINAURAL`** is the first-class headphone render. Point sources (and
their ISM reflection images) bypass the speaker panner. The mixer SH-encodes each
at its **true** listener-relative direction into a 16-channel direct field
(`rt.c`, the same `gcur→gtarget` ramp machinery; the coefficients ramp, so motion
never zippers). It applies the same user gain and distance curve the panner
would. None of the array's phantom-source spread reaches the ears. Ambisonic
**beds pass SH→SH** into the same field: one diagonal per channel
(`ambi_canon_to_phonon`: the `(-1)^|m|` axis flip times the orthonormal rescale)
instead of decode-to-speakers plus virtual-speaker re-encode. The **pathing
accumulator sums in raw** (it is already phonon-basis SH), which also puts head
orientation on the indirect arrivals, as it should. Only the synthesized-diffuse
taps (the FDN tail, the Steam reflection bed) still render to the speaker bus and
join the decode as virtual speakers. Dual-band, decorrelation, the speaker spread
modes, max-rE, the parametric bed renderer, and extra listeners are speaker-array
concerns and don't apply. Spread maps to a per-degree taper toward omni
(energy-renormalized, `cos^l`). One decode serves every contribution.

With the SDK, the dry render goes one step further: **one `IPLBinauralEffect` per
voice** (mode 2, chosen at `bwa_start` when the phonon monitor and its per-voice
fleet exist). Each point voice's post-DSP mono block and true direction feed a
real per-source HRTF convolution: no ambisonic order ceiling on localization.
Spread **power-splits** the dry between the point tap (`sqrt(1−s)`) and the
tapered SH field (`sqrt(s)`). Both paths therefore always exist, and a spread change
crossfades through the gain solve instead of switching render paths. A recycled
voice slot resets its effect (generation-gated), so no overlap tail bleeds across
voices. Without the SDK (or if the fleet fails to build) the render stays on the
shared SH field: mode 1, the same 3rd-order path the tests pin.

### The per-voice HRTF of a moving source

Stock phonon does not move a per-voice HRTF cleanly. The engine builds phonon with four patches
that fix it. [third_party/README.md](../third_party/README.md) lists them, and each patch file
has its measurements.

- **Interpolation.** phonon interpolated the unwrapped phase of neighboring measurements. Two
  neighbors unwrapped onto different turns averaged to antiphase with both. The patch takes each
  response's own delay out at load, interpolates the delay-free spectra and the delay apart, and
  puts the delay back.
- **Crossfade.** The binaural effect held one filter per block and blended blocks over a quarter
  block. The patch crossfades the old and the new filter across the whole block.
- **SOFA seam.** A SOFA set rendered mirrored within one grid step to the right of straight ahead.
- **Elevation gap.** The built-in set has no data in an 84-degree wedge under the head. phonon
  clamped a direction there to one end of the wedge and flipped ends straight down, 13 to 15 dB
  within 2 cm. The patch blends the two ends by angle.

This is what a moving source gets. A 1 kHz tone passes 0.8 m ahead at 7.8 m/s with a new direction
every 256-frame block. The figure is the power more than 29 Hz from the carrier at the closest
approach, worse ear, over 16 phases of the pass against the blocks, on phonon alone:

| HRTF | Stock | Patched |
|---|---|---|
| Built-in (CIPIC subject 124) | -18.1 to -17.4 dBc | -19.3 to -18.5 dBc |
| SADIE II D1 (SOFA) | -30.0 to +0.3 dBc, median -8.6 | -36.4 to -31.0 dBc, median -35.7 |

The built-in set's floor is in its data, not in the renderer. An interpolant that passes through
the measured points reads -15 to -17 dBc on the same pass. A smooth fit that does not pass
through them reads -81. The measurements scatter from one direction to the next, and a source that
moves across them carries that scatter as modulation. It is not Doppler: a pure interaural delay
on the same path reads -86.5. To get lower, you need a smoother HRTF set, not a better
interpolator.
What does not change:

- The ambisonic paths (the `CAVE_SIM` decode, the spread share, beds, pathing) are bit-identical
  to stock, for the built-in set and for SOFA sets.
- A source on a measured direction renders the measured response, but not bit for bit: the
  patch stores each response with its delay taken out and puts the delay back. On the built-in
  set's 1250 measured directions the difference against stock is -43 dB at worst (median -67),
  within 0.007 dB in every third octave and 0.004 samples in arrival.

Known limits. The patches do not fix these:

- **SADIE II H12 under the head.** Below -45 degrees of elevation its responses rise slowly, and
  the delay the interpolation reads is not stable there: 52 of 4228 delays land 6 to 50 samples
  from their neighbors. The broadband ITD then steps by up to 1.2 ms per half degree (stock: 3.0).
  The built-in set, SADIE II D1 and CIPIC subject 124 do not show it.
- **Steps near a SOFA set's poles.** phonon's SOFA lookup steps in level near the poles. With
  SADIE II H12, a source under the head steps 10.8 to 13.3 dB per cm as it crosses z = +0.03 to
  +0.08 m.
- **Responses that start at sample 0.** The delay is read from each response's onset, and a set
  cut so short that its responses start at or before their first sample (or made minimum phase)
  gives the read nothing to work with. The interpolated response then wraps a copy of its start
  to the end of the window, one window late. Worst share of one ear's energy in the last 24
  samples: 50% (stock 19%) with SADIE II D1 cut by 94 samples, 7.2% (stock 18.5%) with D1 made
  minimum phase. Measured sets as distributed read 0.8% or less, except H12 at 4.1% (stock 14%).
- **The exact interaural axis is singular.** On the axis (a source exactly to the left or right),
  phonon's interaural elevation is undefined and it picks one, and the built-in set has no data
  past 80 degrees of interaural azimuth. The exact axis renders the blend from below the head,
  7.0 dB away from the response half a degree ahead or behind (stock: 6.5 dB). A source moving
  through the axis steps there.
- **A long SOFA response at a small block.** The crossfade is exact only while the response
  fits the block's FFT. The built-in set and SADIE II D1 fit at every block size, and any set
  up to 512 taps fits at 256 frames. A set of 257 to 353 taps at 128 frames, or of 129 to 176
  or 257 to 433 taps at 64 frames, wraps its last taps into the current block. SADIE II H20
  (279 taps at 48 kHz) at 64 frames reads -34.7 dB against its own 256-frame render, where
  stock reads -47.9.
- **phonon's spatial blend below 1.** The patched interpolation runs only at a spatial blend of 1.
  The engine always passes 1, so this matters only if you drive phonon directly.

What it costs, with the built-in set in `BWA_PROFILE_BINAURAL` on Windows x64: about 11 MB more
private memory and 9 to 15 ms more at `bwa_start`. Each per-voice effect is about 32 KB larger,
and the engine keeps 264 of them (8.3 MB); the built-in set itself grows 2.5 MB. With SADIE II D1
the set grows 17.6 MB, about 26 MB in all.

CPU, on phonon alone, per voice per 256-frame block, patched (stock): a moving voice costs 9.9 us
(9.2), 11.1 (10.7) at 32 voices, and a still voice 7.8 (9.0). With SADIE II D1 a moving voice costs
16.2 us (13.6) and a still one 12.4 (13.6). These are medians of 6 interleaved rounds on a machine
that was 2 to 54% busy, so read them as rough. A run on a quiet machine read 10.2 (9.9) and 17.2
(15.9) us for the moving cases.

Verified on Windows x64 and in the wasm module under node. In both, an impulse 85 degrees to the
side reads an interaural delay of 0.65 ms (left) and 0.68 ms (right) by cross-correlation.
ARM, macOS, Linux and Android run it only in CI.

### The array sim's room

The bus the audition plays already carries the layout's gain and delay trims, and the tracked
compensations when they are on. All of them exist to fight a room: distance, arrival time,
off-axis loss. A decode that models only direction plays the fixes without the problems, so a
walk on headphones hears the trims instead of the array. `arraysim.c` puts the room back, on a
copy of the bus, before either decoder reads it. It runs in `cave_sim` and on the `cave_both`
tap, always, with or without a directivity model. Per channel `k`, listener at `p`:

1. **Directivity, full resolution** (only with a model): a cascade graphic EQ, one peaking
   biquad per model band, fitted to the model's loss at `angle(aim_k, p - pos_k)`. The section
   gains come from an interaction matrix (Liski and Valimaki 2017, the accurate cascade graphic
   EQ), built and inverted once at create; each retarget is one mat-vec. Bandwidth is set in
   octaves, so the sections near Nyquist keep their width. On the 4410A the fit is within
   0.8 dB of the table at and between the band centers out to 90 degrees, 1.5 dB at 180.
   Section gains saturate at 36 dB and glide at 96 dB/s.
2. **Distance gain** `r0 / d_k`: `d_k = |p - pos_k|` floored at 0.3 m, `r0` the mean
   `|ref - pos_k|`, so the overall level at the listening point stays where it was. Clamped to
   -24..+18 dB, ramped per sample. Absolute on purpose: the calibration trims divide 1/r out and
   equalize sensitivity only, so a real listener at `ref` hears the nearer speakers louder, and
   the audition does too.
3. **Propagation delay** `(d_k - C) / c * rate` frames: `c` the engine's live speed of sound,
   `C` the smallest `|ref - pos_k|`, so the nearest speaker at `ref` adds no latency beyond
   the interpolator's own 8 frames (0.17 ms at 48 kHz). A fractional delay line read with a
   16-tap windowed sinc, flat within 0.03 dB to 16 kHz at any fraction. A linear tap, which
   the engine's other delay lines use, would cost 6 dB at 16 kHz half a sample off, and a
   walking listener sweeps that fraction, so the audition would play the interpolator instead
   of the room. The tap creeps at a physical closing
   speed of 3 m/s, and the Doppler that produces is the real one, so there is no dead zone. The
   ring is sized at create for a listener up to 4 m from `ref`; further out the delay clamps and
   never wraps. On the 26-speaker grid at 48 kHz that is 26 rings of 1024 samples, 104 KB.

With the SDK, the HRTF monitor then re-encodes each virtual speaker from the live position:
walk past a speaker and its image moves. It re-solves the encode when you move more than
1 cm and ramps the matrix across the block. `BWA_PROFILE_BINAURAL` keeps the fixed encode from
`ref`, because its bus holds only the synthesized-diffuse taps. The no-SDK pan already reads
the live position.

What it costs: 80 to 120 us per 256-frame block for 26 channels with all 27 sections of the
4410A model engaged (x64, SSE across eight channels at a time, measured on a laptop whose clock
state drifts), about 2% of the block. In `cave_both` that
runs on the array's audio thread, after the array's own output is written.

What it cannot show: the room's own reflections and a real speaker's crossover lobes.

Either way, the chain ends at real headphones, which are not acoustically flat:
`bwa_load_headphone_eq` runs an AutoEq correction on the final stereo of every
headphone profile (the headphone-side align stage; docs/api.md "Headphone
correction EQ"). Personalized SOFA HRTFs (`hrtf_path`) correct the ears. The EQ
corrects the transducer. The two compose.

Two decode implementations sit behind the same seam:

- **Production (`steam_decode.c`, gated `BWA_HAVE_STEAMAUDIO`)**: ambisonics →
  Steam Audio HRTF decode, described below. The direct field sums straight into
  the virtual-speaker encode's SH scratch, same basis by construction
  (`ambi_encode_phonon`, shared with `rt.c`).
- **Fallback (`binaural.c`, no SDK)**: a simple lateral-projection pan for the bus
  channels (`gL² + gR² = 1`), plus two opposed cardioids at the ear axes on the
  direct field's first-order channels. No HRTF. It verifies routing and gross
  laterality, not timbre or externalization.

The production decode is efficient: do **not** run one HRTF convolution per bus
channel (24 of them on the CAVE array):
1. Treat each bus channel as a virtual speaker at its surveyed room **direction**
   relative to the listener. This is where head **orientation** enters: rotate the
   speaker directions with the head.
2. Encode those feeds into ambisonics: a gain matrix from the speaker directions,
   fixed from `ref` in `BINAURAL`, re-solved from the live position in the sim
   profiles (see "The array sim's room"). Cheap.
3. Sum the direct field (`BINAURAL` only; it is already in this basis).
4. Do a single **ambisonics → binaural** decode (Steam Audio's ambisonics-binaural
   effect with the configured HRTF).

Convention details in the implemented encode (one function, `ambi_encode_phonon`
in `ambisonics.c`, used by the virtual-speaker matrix AND the direct-field solve
so they cannot drift apart):

- **Axes.** The phonon net-AmbiX map: front = `-z`room, left = `-x`room, up =
  `+y`room (`steam_decode.c` CONVENTION 1).
- **Normalization.** The engine encodes SN3D (AmbiX); phonon's
  `iplAmbisonicsDecodeEffect` decodes orthonormal real SH. Each ACN channel is
  rescaled per degree by `sqrt(2l+1)/sqrt(4π)` (`ambi_phonon_scale`,
  `ambisonics.c`).
- **m<0 sign: no fix-up.** phonon's real-SH m<0 convention **matches** the
  engine's encode on every channel (the xval golden pins `ambi_encode_sn3d`
  against phonon's own SH table, sin harmonics included). Do not add a sign
  flip. Never check laterality with DC: the default HRTF's per-ear DC gains are
  laterally opposite its audible ILD, so a DC test passes exactly when the field
  is mirrored. If you touch any convention, run the `steam_decode` laterality test
  (a 660 Hz **tone**; right source → right ear, 180° flips). `test_ambi` only
  checks m≥0 and will not catch a mirror.

**Ambisonic order:** default to **3rd order (16 channels, 3D)** for the
encode/decode. This is the right balance for the CAVE's 24-speaker array: order `N` uses
`(N+1)²` channels, so 3rd order is 16 and 4th is 25. By 4th order the ambisonic bus
is wider than doing the 24 HRTF convolutions directly, which defeats the
purpose. 1st–2nd order (4–9 ch) noticeably blurs the directionality the array is
there to reproduce. Expose the order as a config/build knob (alongside `r` and the
distance curve) so you can trade it against CPU on the monitor path, but 3rd order
is the baseline. The decode cost is fixed by the order, **independent of the source
count**, the right trade for the bus audition. `BINAURAL`'s dry render pays the
per-source cost instead where it buys localization: mode 2 convolves each point
voice through its own `IPLBinauralEffect` (O(voices), block-rate direction
updates, bilinear HRTF interpolation), with the shared field carrying the wide
shares, the beds, and the pathing. The field's 3rd-order ceiling then bounds only
the diffuse-ish content, where it doesn't hurt.

## Diffuse-bed decode (AllRAD versus EPAD)

A fixed SH→speaker **decode matrix** renders the diffuse layer (ambisonic beds and the
FDN reverb) per block (`build_bed_decode` / `mix_bed` in `rt.c`). The Steam reflection bed
is the exception: it decodes through phonon's own decode effect
([materials.md](./materials.md)). The engine
builds that matrix from the speaker geometry at load time. Two built-in decoders are selectable
with **`bwa_desc.bed_decoder`** (create-time), and a third choice takes a matrix designed
elsewhere (see [Imported decoders](#imported-decoders-bwa_decode_layout)). The plain **sampling (projection) decode**
`decode[s][k] = (2l+1)·Y_k^SN3D(dir_s)/N` (`ambi_sad_decode`) is **not** one of
them. It is exact on a perfectly uniform array, but it over-energizes dense regions on
an irregular one, since every speaker radiates a fixed diffuse energy regardless of
position. Both selectable decoders dominate it. It survives only as the automatic fallback
when a degenerate layout defeats the chosen build, and as the FDN's
non-triangulable fallback.

- **AllRAD (`BWA_DECODE_ALLRAD`, default, `allrad.c`)**: All-Round Ambisonic Decoding
  (Zotter and Frank 2012). Sampling-decode to a dense **uniform virtual layout** (a
  Fibonacci sphere), then **VBAP** each virtual loudspeaker onto the real array
  (its convex-hull triangulation), then energy-normalize to the sampling decode.
  The virtual layer is uniform, so the decode is well-conditioned there. VBAP
  absorbs the real array's irregularity. Robust on a lopsided survey, at the cost
  of a heavier load-time build: a convex hull + VBAP over ~240 virtual
  directions. The audio thread still only applies the matrix.

  A pole with no real speaker within ~60° gets an **imaginary loudspeaker** (IEM
  AllRADecoder practice): it closes the triangulation at the hole and its decode
  share is *discarded*. Without it, a floor-less array's hull spans the nadir
  with triangles of bottom-ring speakers, and downward diffuse energy smears onto
  them. With it, energy aimed where no speaker exists is dropped. A covered pole is
  untouched: the cube grid has a speaker straight above and straight below the
  listening point, so it gets no imaginary speaker.

- **EPAD (`BWA_DECODE_EPAD`, `epad.c`)**: Energy-Preserving Ambisonic Decoding
  (Zotter, Pomberger and Noisternig 2012). The decode is the **polar factor** of the
  transposed encode matrix, `D = c·Yᵀ(YYᵀ)^(-1/2)`: the constant-singular-value
  member of the pseudo-inverse family, which makes a panned plane wave's decoded
  **energy constant over direction**, by construction, not by approximation.
  Envelop-scale HOA venues reach the same goal through AllRAD. EPAD attacks it
  directly. Rank-deficient field components (a degenerate survey) truncate out of
  the inverse square root instead of amplifying. A 16×16 Jacobi eigensolve at load
  time (`xval` pins it against numpy's SVD polar factor). A degenerate array falls
  back to sampling. Loudness-versus-direction is EPAD's win (the `dsp` test measures
  CV ≈ 0.09 versus sampling's 0.95 on a clustered array). AllRAD tends to localize a
  touch sharper. Which sounds better on the real array is a by-ear A/B.

Validated against the cube grid + a deliberately clustered array (per-direction
energy CV / rE error): on the near-uniform cube AllRAD matches sampling (≈7% CV, a
few degrees). On the **clustered** array it cuts the loudness-versus-direction variance
from **91%→29%** and the localization error from **34°→18°**.

AllRAD doesn't touch the point-source panner (DBAP/SPCAP/VBAP). It is the
diffuse-layer counterpart to the speaker-placement correction SPCAP makes for
localized sources. Its convex-hull + VBAP solve is factored into `hull.c`, shared with the
`BWA_PAN_VBAP` point panner.

### Imported decoders (`BWA_DECODE_LAYOUT`)

AllRAD and EPAD are one design each. Decoder design is a field of its own, and a tool
built for it can do things the engine does not try. The Ambisonic Decoder Toolbox (ADT,
Heller, Benjamin and Lopez-Lezcano) is the reference: it optimizes **two-band** decoders
whose low-frequency matrix matches the velocity vector rV to the energy vector rE, and
**mixed-order** decoders for arrays with sparse vertical coverage ("Optimized Decoders for
Mixed-Order Ambisonics", AES 150th Convention, paper 10507, 2021; arXiv 2210.00378). The
engine does not port that optimizer. It imports the result.

`BWA_DECODE_LAYOUT` decodes beds through the layout file's own **`bed_decode`** block
([layout-schema.md](./layout-schema.md#bed-decoder-top-level-bed_decode-optional)). The pipeline:

1. Design the decoder in ADT for the speaker positions in your layout, and write it as an
   AmbDec preset (`.ambdec`). One preset per channel set: a full-order one for each order
   your content uses (`full1`, `full2`, `full3`), plus one per mixed-order set.
2. Convert each preset into the layout:
   `uv run tools/decoder/ambdec_to_json.py dec.ambdec --into cave_layout.json`.
   The converter matches AmbDec speakers to layout indices by direction from the listening
   point (within 5° and unambiguous, or pinned with `--map`), converts N3D or FuMa input
   scaling to SN3D, expands the channel mask to 16 ACN columns, and folds AmbDec's per-order
   gains and crossover ratio into the rows. It refuses what it cannot represent: a 4th-order
   mask, a mask that is no known set, a speaker it cannot place. `--into` adds or replaces
   one decoder by its set name, so run it once per preset. A preset that asks for near-field
   compensation (`/opt/nfeff_comp`) gets a printed note: the engine does not apply it (see
   [below](#near-field-compensation-deliberately-omitted)).
3. Set `bwa_desc.bed_decoder = BWA_DECODE_LAYOUT`. A layout without the block leaves
   `bwa_create` usable with the reason in `bwa_last_error`, and `bwa_start` refuses with
   `BWA_ERR_LAYOUT`.
4. Grade it before the rig day: `bwa_layout_tool --score cave_layout.json layout` prints the
   rE error, rV, the rV-rE angle and the energy flatness of the imported decode
   ([layout-authoring.md](./layout-authoring.md)). `bwa_bed_gains_layout` is the same
   numbers from code.

**The matrix is final.** The designer already chose the per-order gains (ADT's max-rE and
rV-matching weights live inside the rows), so the engine applies no taper of its own:
`bwa_set_max_re` and `bwa_set_max_re_split` keep working for AllRAD and EPAD and have no
effect on a bed the imported decoder renders. A second taper would double-weight the high
orders. The FDN follows the same rule: under `BWA_DECODE_LAYOUT` its lines render through
the imported full decoder's HF matrix, untapered.

**Per order.** A full-order decoder is designed for one order, so the layout names it
`full1`, `full2` or `full3`, and each full bed takes the decoder of its own order. With no
exact match, a bed takes the lowest full order above its own (its missing orders meet zero
columns, but the order gains were chosen for the decoder's order: a 1st-order bed through a
3rd-order max-rE decoder gets a first-order gain of 0.86 where its own design would use
0.577, and on a regular array it plays about 2.5 dB quiet: computed from the order gains, the
1st-order share of the energy is 3.2 of 5.7, not measured), else the highest order below (the bed's higher orders
are dropped). A mixed-order bed takes its own set's decoder, else the full decoder that rule
picks for the set's highest order. Every pick that is not an exact match sets a one-time
notice per bed shape in `bwa_last_error`.

**Two-band.** A decoder with an `lf` matrix splits each (rotated) SH signal per bed voice with
the phase-matched band splitter AmbDec uses, as OpenAL Soft implements it
(`core/filters/splitter.cpp`, `BandSplitter`; its dual-band `BFormatDec` mixes the two bands
through the HF and LF matrices). From one coefficient `c = (sin w − 1) / cos w`,
`w = 2π·xover_hz/fs`: the low band is two cascaded one-pole low-pass stages (coefficient
`(c + 1)/2` each), the allpass is first order (`c`), and the high band is `allpass − low`. So
the two bands are 12 dB/octave each side, both −6 dB at the crossover, and they sum to the
allpass: flat in magnitude, a phase shift only. The render is
`out = HF·high + LF·low = HF·allpass + (LF − HF)·low`; `LF − HF` is precomputed at load, so the
audio thread pays one extra matrix pass per two-band bed through the same `mat_mac` kernel. A
decoder whose two matrices agree renders the allpassed field, the same magnitude as a
single-band one. The `rt_feature` test pins each band against the analytic response from a
quarter to 8 times the crossover (the low band is about −14 dB at twice the crossover, where
the one-pole split this replaced leaked −7 dB). The splitter state is reset on every play.
The built-in max-rE split (`bwa_set_max_re_split`) keeps its own one-pole at 700 Hz.

**Mixed order.** A FuMa `.amb` file identifies its mixed-order set by channel count (3 = 1H,
5 = 2H, 6 = 2H1V, 7 = 3H, 8 = 3H1V, 11 = 3H2V). The loader stores such a bed in the ACN
slots of its highest order with zeros in the absent channels and tags the set. Under
`BWA_DECODE_LAYOUT` the bed decodes through the decoder for its set, else through the full
decoder picked by its highest order. Under AllRAD or EPAD it always decodes through the full matrix, which works (the absent
channels contribute nothing) but is not the decode the content was mixed for, so the first
such `bwa_bed_play*` sets a one-time notice in `bwa_last_error`. The max-rE taper on a
built-in decoder applies by the bed's highest order. Rotation turns the stored field as
usual; a pitch or roll moves energy into channels the set lacks, which a mixed-order decoder
then drops. AmbiX has no mixed-order convention, so `bwa_load_ambix` still takes 4, 9 or 16
channels only.

What uses the imported matrix, and what does not:

- `mix_bed`'s matrix decode and the parametric renderer's matrix share: the decoder picked
  for the bed's set and order, two-band when it has `lf`.
- The parametric renderer's DIFFUSE stream decodes its first-order (FOA) signal through that
  decoder's HF first-order columns only. It ignores the LF matrix and the crossover: the
  stream is already band-split by the renderer's own analysis bands and goes to the
  decorrelators, so a two-band import's low-frequency rV design does not reach it. Its
  re-panned direct stream never used a matrix.
- `bed_pref` and `bed_radius` (the parametric loudness match) derive from the HF matrix of
  the full decoder a 3rd-order bed would get, exactly as they derive from AllRAD's. That holds
  for EVERY bed, including one that decodes through a mixed-set or lower-order decoder, so
  the parametric direct stream of such a bed is loudness-matched to a different matrix than
  the one its matrix share uses. Expect a level step on the matrix/parametric A/B for those
  beds when the decoders differ much in gain.
- `BWA_PROFILE_BINAURAL` skips the speaker decode entirely (beds pass SH to SH), so the block
  is inert there.

### Near-field compensation: deliberately omitted

The SH→speaker decodes are plane-wave: no NFC-HOA distance-coding filters
(Daniel 2003, AES 23rd Int. Conf.). This is a decision, not an oversight, and the
error is quantified. At 3rd order on a ~2 m-radius array, skipping the compensation
costs **exactly 0 dB at the array center** (only order 0 contributes there at LF)
and **±2–6 dB below ~150–250 Hz off-center**. Above ~250 Hz it vanishes. Three
things eat what's left. First, max-rE weighting tapers the higher orders where the
error lives. Second, the room's Schroeder frequency (~200–300 Hz for a 3×3 m space)
sits *above* the entire effect band, so down there the physical room's modal field
dominates whatever the array synthesizes (the tracked room EQ's territory, and the
same "don't fight the room" logic as [calibration.md](./calibration.md)). Third,
NFC's real payoff (finite-distance *sources*) is the job the listener-relative point
panner already does. The parametric bed renderer sidesteps the wavefront question
entirely: it re-pans direction at the array shell on purpose. No mainstream
≤3rd-order decoder (IEM AllRADecoder, Resonance, Steam Audio) applies playback NFC
either. Revisit only if hardware calibration ever measures an off-center LF boost.
The fix is three fixed per-order IIR sections on the bed SH channels
(`sfs.td.nfchoa`'s matched-z realization is the reference).

## Parametric bed rendering (`bwa_set_bed_renderer`, live A/B)

Any matrix decode, sampling or AllRAD, has two limits on this rig. The array is
sparse for 3rd-order content: 24 speakers on the CAVE, so directional material
blurs. The decode is also locked to the array center, and walking off-center skews a
recorded field in exactly the way the engine's listener-relative panning was built
to avoid.

`BWA_BED_PARAMETRIC` renders beds the DirAC way (Pulkki's directional audio coding,
first-order, in 4 coarse time-domain bands instead of an STFT; `mix_bed` in
`rt.c`). Per band, the smoothed **intensity vector** of the bed's FOA channels
gives a direction and a **diffuseness** `ψ = 1 − |I|/E` (0 = a plane wave, 1 =
isotropic). Two streams render per band:

- **direct** (`√(1−ψ)`): the W signal, panned through the engine's own
  **listener-relative panner** at a virtual source on the array shell
  (`ref + R·doa`). The direct stream re-pans *per listener position*, so a recorded
  soundfield becomes **walkable**: correct directions and parallax off-center.
- **diffuse** (`√ψ`): the FOA band decoded through the bed matrix into the
  **velvet-noise decorrelators**: envelopment from incoherent speaker feeds, not a
  correlated copy on every speaker.

Both streams are loudness-matched to the matrix decode (a direction-averaged
plane-wave power reference computed with the decode). Parameters ramp per block
(invariant 4), and the renderer crossfades per bed on the toggle, so the matrix
versus parametric comparison is a clean live A/B. Analysis is first-order (HO-DirAC
sectors are the upgrade path if band-level parameters prove too coarse). Beds with
fewer than 4 channels stay on the matrix.

## Early reflections: image sources, panned like point sources (`ism.c`)

The FDN below renders the late tail. `ism.c` renders the **first-order specular
reflections**: the six wall bounces that carry room size and source distance (one ground
bounce in the outdoor case).
Together they are the classic early+late hybrid, and neither needs phonon. The
engine has a complete acoustics path with no SDK at all.

The geometry is trivial for a shoebox: mirroring the source across a face flips the
one coordinate normal to it. `bwa_scene_set_box` or `bwa_scene_set_ism_room` sets the
shoebox. `bwa_scene_set_ground` replaces it with a single horizontal mirror plane,
`bwa_scene_clear_room` removes it (the images fade out), and
`bwa_scene_set_pressure_release` inverts the polarity of chosen faces (the underside of a
water surface). Contracts: [api.md](./api.md) → "Materials and scene geometry". The engine then renders each of the six images as **a point source at its mirrored
position, through the engine's own listener-relative panner**. A reflection therefore
has the right *direction*, the panner's own distance attenuation over its longer path,
and, crucially, **parallax**. Walk toward the wall and its reflection changes
direction and level as it physically must. A shared listener-centric bed (Steam's,
or the FDN's) cannot do that: it decodes one field around one point. This is the
engine's central thesis (re-solve per listener position) applied to reflections.

Per image: a gliding fractional delay (path/c; a moving source *bends* its
reflections), a one-pole HF damping derived from the material's high-versus-mid
absorption (walls eat treble, which is why a reflection sounds duller than the
direct sound), and a ramped gain vector from the panner. Order 1 only: higher
orders blend into the diffuse field within tens of ms, which is precisely what the
FDN renders for free. A source outside the room renders dry.

## Directional FDN reverb (`bwa_fdn_config`)

The reverb bed does not need phonon: a 16-line **feedback delay
network** (`fdn.c`, Householder feedback, two-band decay filters per line) can
take the reverb bus tap instead. The engine assigns each line a Fibonacci-sphere
direction and renders it as a plane wave through the same SH→speaker bed decode. The
per-line decay time scales with direction (`bwa_fdn_desc.decay_dir`/`decay_factor`):
**anisotropic decay**, the diagonal direction-domain case of the Directional FDN
(Alary/Politis/Schlecht, JAES 2019). Deterministic CPU, infinite tail, no rays or
IRs. The decay is a *design* parameter. Don't set it from the room's measured
RT60, because the real room adds its own reverb on top
([calibration.md](./calibration.md)). The `fdn` test pins RT60 landing, the two-band
split, anisotropy, and stability.

## Steam Audio usage

Via the **C API**, not the Unity/FMOD integration (the C API supports custom
speaker layouts; the integrations do not; see
[architecture.md](./architecture.md)). One boundary worth stating here: Steam
Audio's own custom-layout **panning** is a simpler projection law than VBAP/DBAP
and is angular/center-listener. It serves the binaural virtual-speaker encode. It
is *not* the array panner. The array panner is the engine's own listener-relative
DBAP. Occlusion, reflections, and pathing: [materials.md](./materials.md).
