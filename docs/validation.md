# Phantom localization validation (`bwa_validate`)

Calibration *fixes* the array: trims, delays, positions, EQ. This *grades* it. Render a source in a
known direction, measure where the array actually put it, report the angular miss.

That number is the one nobody has. You can listen to a layout all day and not produce it. The usual
substitutes ([rE error](./glossary.md#re-error), coverage maps, "sounds right to me") are proxies
for it, not it. [glossary.md](./glossary.md) is the one-line lookup for every term below.

Build it with `-DBWA_BUILD_CALIBRATE=ON` (same switch as `bwa_calibrate`). Run
`bwa_validate --simulate` to exercise the whole flow with no hardware.

## What it answers

- How far off is a phantom from its target, per direction, per panner, per listening position.
- **Does tracking actually buy anything.** A tracked renderer and a fixed one are identical at the
  sweet spot. That is where measurements are usually taken, so this question normally goes
  unanswered.
- Where in the room the layout works, and where it stops working.
- **How much of the error is the renderer at all.** Driving one speaker alone gives a physical source
  through the same chain, so you read the phantom miss against a floor rather than in a vacuum.
- **How much the content matters here**, by measuring the same cells broadband and on a tone.
- **What the render costs in timbre, not just in direction.** A phantom is many speakers radiating
  coherent copies of one signal, so it combs. Every cell carries a comb depth beside its angular miss,
  and `--focus` sweeps the SPCAP knob that trades one against the other.
- **What each live A/B knob actually buys.** Dual-band, CAP, the spread modes, decorrelation, the
  hole-aware spread floor and tracked alignment are all settings someone has to settle on rig day.
  Each is a swept axis here, measured as a matched-cell contrast against a fixed baseline.

## The seam: solve position versus microphone position

A panner solves its gains for *some* listener position. A listener then hears the result from
wherever they actually are. Those are the same point only for a tracked renderer.

- **tracked**: the panner solves at the listener's real position. What DBAP does every block.
- **fixed**: the panner solves once at the sweet spot and never corrects. What an SPCAP or VBAP
  install does at load.

`bwa_validate` keeps those two positions separate. That is the whole reason it can see anything a
sweet-spot measurement cannot.

One consequence worth stating, because it is easy to get backwards: **sources sit at fixed world
positions**, not at a bearing from the listener. Only then is every listening position judged against
the same physical sources, and only then does a fixed solve mean anything. Its gains were computed
for a source that must not move when the listener does.

## What the phantom is rendered by

A real engine core. `valid_speaker_feeds` places a push voice at the source, parks the listener at
the solve position, sets the knobs, and pumps blocks through `rt_render` into the speaker
bus, after `align.c`'s per-speaker trim and delay. What comes back out is what the array would emit.

That matters because the shipping render is much more than a panner solve: dual-band and CAP
renormalize the low band, the spread modes and decorrelation reshape the gain vector, the
hole-aware floor widens, tracked alignment re-references the delays. A harness that multiplied a
stimulus by panner gains could sweep every one of those flags and measure nothing.

The harness forces four things for measurement. They are not part of what it measures:

- **The limiter is off.** It is on by default at -1 dBFS and would quietly compress the very gains
  being read.
- **Master gain is exactly 1.**
- **The tracked-alignment slew guards are opened wide.** They exist to manage the transient of a
  walking head. This measurement is steady-state.
- **Tracked directivity compensation is off.** The engine turns it on by default. The simulated
  propagation and the physical reference model every speaker as omni, so in simulate the comp would
  correct a loss the capsules never see. Only tracked cells away from the listening point change,
  because the comp does nothing there. On the rig the real speakers lose level off axis, so a
  hardware session measures the array without the comp it ships with. `bwa_validate` has no flag
  to turn it on.

The harness renders and discards blocks until the gain ramps, the alignment delay lines, and the
tracked-alignment glide have settled. Then it takes the capture window. Gains ramp rather than
jump, so the first blocks after any change are a ramp, not the answer. The harness creates the
engine core once and reuses it across cells. The core has no audio thread and no wall clock, so a
cell renders identically every run. The `valid` ctest pins both: a cell does not depend on which
cell ran before it, and a cold engine renders the same cell as a warm one.

A layout with static `room_eq` cuts is the one case where the engine's own state would carry
between cells: it bypasses the cuts only after the listener has been 0.25 m off their measurement
point for 0.5 s, then glides. So each cell puts the cuts straight into the state a listener settled
at its solve position hears: bypassed past 0.25 m, engaged otherwise, with no hold and no glide.

**The physical reference arm does not go through the engine.** Driving one speaker alone involves
no panner and no knob. It is the floor everything else is quoted against, so it must not acquire
dependencies on engine runtime state. It builds its feed the direct way
(`valid_reference_feeds`), and it is **captured** like every other cell: only the feed builder
differs. The ABI has a live counterpart, `bwa_source_set_channel`, and it is for listening rather
than for measuring: see "The physical reference arm" below for why the two stay separate.

## Two paths, one scorer

```
valid_speaker_feeds    (phantom)    ↘                 ↗  ASIO play + record     (rig)       ↘
                                       one capture's                                           valid_score  →  statistics
valid_reference_feeds  (reference)  ↗     feeds       ↘  valid_propagate_feeds  (simulate)  ↗
```

`valid_score` is the seam. Every cell, phantom or physical reference, is one feed buffer and one
capture. The hardware path plays the feeds into a real room and hands back the 19 capsules; the
simulated path propagates the same buffer to the capsules analytically and reads the same window the
rig reads, the 8192 frames after the 200 ms head. Both paths share everything above the seam
(scoring, medians, bootstrap intervals, contrasts, the report), so they cannot drift.

Three pins hold the seam together, all in the `valid` ctest:

- **Feed/analytic agreement.** Feeds propagated the long way (explicit per-speaker sum,
  interpolated fractional delay, 1/r) score against the harness's own propagation to a worst
  disagreement of 0.64°.
- **A captured reference lands where the exact model does.** In `bwa_validate` both arms reach the
  capsules through the same propagation, the cubic fractional tap. The library keeps the exact
  phase-domain model for one speaker (`valid_reference_cell`) as a baseline only, and the session
  never uses it. One speaker captured the tool's way (feeds, `valid_propagate_feeds`,
  `valid_score_reference`) agrees with it to 0.01° and 0.01 dB of comb depth, so the propagation
  adds nothing to the matched contrast.
- **The engine reroute is a plain gain.** With every knob off, the engine render reproduces the
  pre-engine feed builder (`valid_speaker_feeds_direct`, still exported for this) to about 1e-7
  of peak across all three panners: float rounding (float gain then float trim, versus one folded
  double multiply). Anything larger would mean something in the render path stopped being a
  plain gain.

The same unification happens one level up: `bwa_validate` runs **one** session loop with two
capture backends, and the session, not the backend, builds each capture's feeds. So `--simulate`
executes the same feed build, analysis window, placement loop, capsule check, exclusion threading,
bump check and reporting the rig will run, for the physical reference arm as much as for the
phantoms. Only the handful of lines that actually talk to ASIO go untested. That is the irreducible
part.

### What simulate does and does not include

`valid_simulate` (and `valid_propagate_feeds`, its propagation half, which is what `bwa_validate`
calls) builds the field a ZM-1 records in an **anechoic** free field: the real feeds plus 1/r
spreading and the propagation delay to each of the 19 capsules, summed coherently.
So it has the real phantom-source physics, inter-speaker interference included, which is where
phantom error comes from. The fractional part of each delay is a 4-tap Lagrange (cubic)
interpolation. At these frequencies (analysis band under 1200 Hz against 48 kHz) the interpolator
is flat to better than 1e-5 dB, four orders below the ripple comb depth reports.

It has **no room**. Measured phantom error in a real room is roughly a rendering term plus a room
term. Simulate isolates the rendering term, the one placement and panner choice control and the
one that varies as the listener walks. Do not read a simulated miss as a predicted in-room miss;
read it as the floor the room then adds to. Modeling the room here would repeat the RT60 trap
(`calibration.md`): the physical room supplies its own acoustics, and baking a model of it into
the measurement double-counts.

## The estimator: active intensity (`zylia_intensity_doa`)

The rest of `zylia.c` answers "where are my speakers" from a transient, by arrival times. That will
not work here. A phantom has no arrival time of its own: it is the summed output of many speakers, so
the measurement has to read direction out of continuous content.

```c
int zylia_intensity_doa(const float* const x[ZYLIA_MICS], uint32_t n, double fs, double c,
                        double f_lo, double f_hi, const unsigned char* exclude,
                        float dir_out[3], float* diffuseness_out);
```

STFT each capsule, least-squares project the 19 pressures onto first-order real spherical harmonics
(ACN/SN3D, through the engine's own `ambi_encode_sn3d`), divide out the **rigid-sphere** mode
strengths `b_n(ka)`, then accumulate the active intensity `I = Σ Re{conj(W)·(X,Y,Z)}` over the band.
For a plane wave in SN3D the first-order components are the direction cosines, so `I` points at the
source.

The ZM-1 is a scattering sphere, not an open array. Skipping the `b_n(ka)` inversion biases the
direction.

**The band is the real limit and it is not negotiable.** A 49 mm sphere hits `kr ≈ 1` at about
1.1 kHz, and above that the first-order inversion stops being trustworthy. Broadband content gets
400–1200 Hz; a tone gets ±1/6 octave around itself. `f_hi` clamps to `ZYLIA_FOA_FMAX`, so a band
lying entirely above it collapses and the call **refuses**. That is deliberate. A confident wrong
direction is worse than no direction.

`diffuseness_out` is the trust number, the counterpart of `zylia_survey`'s `resid_us`: 0 is a clean
plane wave, 1 is fully diffuse. A measurement taken in the reverberant tail rather than the direct
sound shows up here as a high value.

If a capsule survey is installed, this estimator inherits its measured channel order and orientation
for free: it reads `zylia_geometry` like everything else.

### A sign trap, recorded so nobody repeats it

`fft.h`'s forward direction carries the twiddle `e^{+i2πnk/N}`, which is the `e^{-iωt}` convention,
which pairs with the spherical Hankel function of the **first** kind. Get that backwards and nothing
looks broken: `|b_n|` is identical, so levels, diffuseness, and conditioning are all unchanged, and
the DOA comes back exactly 180° out. Exactly 180, because the residual factor is
`cos(2(θ₀ − θ₁))` and at low `ka` consecutive degrees sit 90° apart.

This is the same class of bug as the `steam_decode` DC-polarity incident. You **cannot** catch it by
synthesizing test input from the model being inverted, because the error cancels on both sides. The
`zylia` test pins it with a pure geometric-delay forward model and a cross-check against the TDOA
estimator instead. Do not "simplify" that test into a spherical-harmonic round trip.

## Signal integrity (`zylia_check_capsules`)

Check the capsules before believing any direction.

The failure this exists for is not a quiet one. A dead capsule goes to zero and is obvious. A capsule
that goes **hot**, self-noise or a failing preamp, keeps the array's total power looking perfectly
healthy while it corrupts the spherical-harmonic projection. Every SH channel is a weighted sum over
*all* capsules.

**Two estimators agreeing does not clear this.** A hot capsule poisons every SH-domain estimator
identically, so intensity and steered-power will agree with each other and both be wrong. You have to
catch this on the raw signals or not at all.

```c
int zylia_check_capsules(const float* const x[ZYLIA_MICS], uint32_t n,
                         unsigned char flags_out[ZYLIA_MICS]);
```

Returns the number of faulty capsules. Flags are `ZYLIA_CAP_DEAD`, `_HOT`, `_CLIPPED`,
`_INCOHERENT`. Everything is judged against the array's own **robust median**, so a fault cannot
define the baseline it is measured by. The coherence check correlates each capsule against the
per-sample median signal over a small lag search. That catches a capsule at the right level carrying
the wrong signal, and it does not mistake a healthy off-axis capsule for a broken one.

The flags array drops straight in as the `exclude` argument to either estimator. That is the intended
flow: check, report what you dropped, then estimate on what is left. **Report every exclusion.** A
direction computed on 17 capsules is fine. A direction computed on 17 capsules that you believed came
from 19 is not.

Measured in the `zylia` test: a 45 dB fault (the magnitude of a real documented one) pulls the DOA
9.0° off. Excluding the flagged capsule brings it back to 0.35°.

## The cross-check (`zylia_srp_doa`)

A second estimator sharing as little as possible with the first. Intensity reads a phase relationship
between two SH degrees per bin; this steers a beam over a direction grid and takes the most powerful
one, PHAT-whitened so a loud bin cannot outvote the rest.

Different failure modes. When they agree the answer is probably real. When they diverge, something is
wrong with the **capture**, which is what you want to know before writing a number into a table.

It is not a free upgrade:

- It goes **higher**. 19 capsules support order 3, good to `kr ≈ 3`, so this is the only path here
  that sees above the first-order ceiling at all (`ZYLIA_SH3_FMAX`).
- It is **coarser**. The answer is the best direction on a finite grid, roughly 2°, against the
  intensity vector's continuous solve. Use it to check a number, not to be one.
- Excluding capsules **steps the order down** automatically (3 → 2 → 1) rather than returning a
  confidently over-fitted answer.

## Comb depth (`zylia_comb_depth`)

Everything above measures *where* a phantom went. This measures what making one cost.

A phantom is N loudspeakers radiating **coherent copies of one signal**. At any point in the room
those copies arrive at N different times, so the microphone sees the source through a comb filter:
peaks where they add, notches where they cancel. That is the timbral price of amplitude panning. No
direction estimator can see it, because a comb barely moves the intensity vector.

```c
int zylia_comb_depth(const float* const x[ZYLIA_MICS], uint32_t n, double fs,
                     double f_lo, double f_hi, const unsigned char* exclude,
                     float* depth_db_out, float* quality_out);
```

Welch power spectrum per capsule, sub-band energies across the analysis band, in dB, with a straight
line in (log f, dB) fitted out. What is left is the ripple. `depth_db` is its interdecile range, the
90th percentile minus the 10th, averaged over the included capsules. 0 dB is a flat response, which is
what a single coherent arrival gives.

### The axis is frequency, not the capsules

This is the design mistake worth naming, because it is the natural one to make. The ZM-1's shell
is 49 mm, so the widest capsule pair sits 98 mm apart. Across 400–1200 Hz every pair lies within
0.11 to 0.34 of a wavelength, so all 19 capsules see very nearly the **same** comb. They average
its noise down; they do not sample it independently. A statistic taken *across* capsules
measures nothing: the statistic is roughness **along frequency**, computed per capsule, and the
capsules only average it.

`quality_out` is the one honest use of the capsule axis: the standard error of that average, not
the raw spread (the spread is what the averaging already handled). It reads the opposite way to
`diffuseness`: 1 is good. Below about 0.5 the capsules are not seeing one comb, so suspect a
capsule fault, a band far above the shell's coherence, or a capture that drifted.

### Read it as an excess, never as an absolute

Three other things put ripple in a spectrum: the room, the stimulus's own line structure, and the
analysis itself. All three are present when **one speaker is driven alone**, which is exactly what the
physical reference arm already does. Measure the reference the same way and subtract. The tool reports
that subtraction as a matched-cell contrast, per speaker, in the physical-versus-phantom table.

An absolute comb depth says as little on its own as an absolute angular miss, and for the same reason.

### What comb depth cannot see

- Ripple **slower** than the analysis band is indistinguishable from a spectral tilt, and the detrend
  removes it. Copies within about 1 ms of each other put their first notch above the band and read as
  flat. That is the time-aligned case, and it is the right answer at the point the alignment was
  computed for and the wrong one everywhere else.
- Ripple **faster** than a sub-band is averaged away. On a 400–1200 Hz band the sub-band is 100 Hz, so
  copies more than about 5 ms apart are understated.
- A band too narrow to hold enough sub-bands is **refused**, so `--tone` cells get no comb number.
  That is correct rather than a gap: one frequency cannot show a frequency-dependent effect, and a
  comb evaluated at one point is just a gain. `comb_ok` is a separate flag from `ok` for this reason.
- There is **no first-order ceiling** here. Nothing inverts `b_n(ka)` or projects onto spherical
  harmonics, so `ZYLIA_FOA_FMAX` does not apply. The band is still matched to the DOA's so the two
  numbers can be read side by side, and because the harness stimulus has no energy outside it.
- `n` must be at least `ZYLIA_COMB_NFFT` (8192, which is `VAL_ANALYZE`). The frame is four times the
  DOA's because here the frequency resolution *is* the measurement, where the DOA only integrates a
  vector over bins.

Measured in the `zylia` test on a synthetic delay-and-add: one coherent copy reads 1.6 dB, the
analysis floor. Adding weaker copies takes it to 4.6, 5.6, 8.6, 10.3 dB. One capsule carrying a
different comb pulls the answer 0.4 dB off and drops quality from 1.00 to 0.62; masking it recovers the
clean answer exactly.

## Sweeping the render knobs

Every live A/B knob is a swept **axis**. The first value of each is the baseline, and each axis
carries into one condition per value:

| flag | axis |
| --- | --- |
| `--focus <v[,v,…]>` | SPCAP lobe sharpness. Inert under DBAP and VBAP, so those two are measured once however long the list is |
| `--dual-band off\|on\|both` | the ~700 Hz split: amplitude LF, power HF |
| `--cap off\|on\|both` | the ITD-exact low band. Needs dual-band, so a cap condition turns dual-band on with it |
| `--hole-spread <v[,v,…]>` | hole-aware spread floor strength. 0 is off |
| `--tracked-align off\|on\|both` | re-reference the per-speaker delay and gain trims onto the solve listener |
| `--spread-mode lobe\|mdap\|spectral\|all` | how source width renders |
| `--decorrelation off\|on\|both` | velvet-noise decorrelation of the wide part |
| `--near-spread <v[,v,…]>` | near-listener widening radius in meters. 0 is off |
| `--spread <0..1>` | the source's own width. Not an axis: one value for the run |

**One knob at a time is the default, and rig time is why.** A full factorial over these axes is 2^N
sessions' worth of cells and answers a question nobody asked. What settles a knob is its contrast
against a fixed baseline on the same directions at the same placements. So the tool measures the
baseline plus one condition per non-baseline value. That is N extra passes, not 2^N. `--factorial`
takes the cross product when you genuinely suspect an interaction.

The condition table prints before anything is measured, one line per condition, followed by the cell
count. Ask for a factorial and you see what you asked for while it is still cheap to change your mind.

Set `--spread` before sweeping `--spread-mode`, `--decorrelation` or `--near-spread`. Those three act
on the **wide part** of a source, so a point source gives them nothing to do and they read as broken
knobs. `--near-spread` has the same trap in its own right: the floor is `1 - dist/radius`, so a radius
that derives a floor below the width the source already has changes nothing.

Every condition after a panner's first appears in the **knob sweep** table, as a matched-cell contrast
against that panner's baseline, in two columns. Angular miss is where the phantom went; comb depth is
what making it cost in timbre. Read the comb column against the placement's comb floor rather than as
an absolute.

### Focus, and where the sweep has power

Focus sets how many speakers carry a source. More speakers means more coherent copies
interfering, so the knob trades image tightness against comb depth, and comb depth is now a
number. Two target populations behave completely differently, and mixing them hides the effect:

| target | what a tight lobe does | sweep |
| --- | --- | --- |
| **at a speaker's own position** | collapses onto that one real speaker: one copy, nothing to interfere with | full range, monotone |
| **an arbitrary direction** | falls between speakers, so the tightest render is two near-equal copies | weak, non-monotone |

Two equal copies null completely. They comb harder than twenty do. So tightening focus does **not**
monotonically reduce comb depth on a general direction, and reading focus off the grid rows will
mislead you.

Read the **physical-versus-phantom table** instead. Its targets sit on speaker positions and every row
carries the comb excess over that same speaker driven alone. On the default grid, off center, in
simulate:

| focus | comb depth | over the real source |
| --- | --- | --- |
| 2 | 7.5 dB | +6.7 |
| 8 | 7.4 dB | +6.5 |
| 16 | 7.1 dB | +6.3 |
| 32 | 3.5 dB | +2.7 |
| 64 | 1.1 dB | +0.3 |

Every interval excludes zero. The physical floor is 0.8 dB. Read that as: below about focus 16 this
array is combing as hard as it can, and the knob does not start buying anything back until the lobe is
tight enough to land on a single speaker.

What the sweep cannot tell you is which setting to ship. Comb depth is one side of the trade; the
other is coverage and image stability as the listener walks, which the angular miss and the
tracked-versus-fixed contrast measure. Run both columns and decide against both.

### What each knob moves, measured

From the `valid` ctest, in simulate, one off-center listener, so this is the rendering term with no
room. Treat it as evidence that the sweep has teeth, not as a result about your installation.

**Tracked alignment is the largest effect here, and how large depends on the calibration under it.**
It re-references an existing alignment onto the live head. It does not create one.

| layout, listener | miss off | miss on | comb off | comb on |
| --- | --- | --- | --- | --- |
| delays aligned at the reference, listener 0.7 m off | 16.7° | 9.3° | 8.54 dB | 0.80 dB |
| the same, listener at the reference | 3.2° | 3.2° | 0.81 dB | 0.81 dB |
| built-in grid (unity trims, no delays), 0.7 m off | 16.6° | 11.1° | 9.94 dB | 7.43 dB |

Row one is the calibrated case: coherence follows the head and the comb falls all the way to the
stimulus floor. Row two is the control, and it has to be a null, because at the point the trims were
computed for the correction is identity. Row three is the same knob on a layout that was never
aligned anywhere, and the comb only falls part way. **Calibrate first, then A/B this.**

Row three understates the risk. On an uncalibrated layout the knob does not merely help less, it can
measure **worse**. The shipped example layout carries unity trims and no delays. A
`--simulate --tracked-align both` run over it has DBAP's comb going 7.04 to 7.71 dB at one placement
and SPCAP's miss going 1.1 to 4.6 degrees at another, both in the wrong direction. Re-referencing an
alignment that was never established just displaces speakers that were already coincident. Judge
this knob on a surveyed layout or do not judge it at all.

**The other knobs, DBAP on the built-in grid, source width 0.5:**

| knob | miss off | miss on | comb off | comb on | diffuseness off | on |
| --- | --- | --- | --- | --- | --- | --- |
| dual-band | 11.9° | 12.3° | 9.93 dB | 9.77 dB | 0.166 | 0.170 |
| dual-band plus CAP | 11.9° | 12.4° | 9.93 dB | 9.90 dB | 0.166 | 0.175 |
| spread MDAP | 11.9° | 19.1° | 9.93 dB | 9.60 dB | 0.166 | 0.319 |
| spread spectral | 11.9° | 15.5° | 9.93 dB | 9.01 dB | 0.166 | 0.255 |
| decorrelation | 11.9° | 9.5° | 9.93 dB | 6.50 dB | 0.166 | 0.254 |
| near spread (radius 2 m) | 27.5° | 19.5° | 5.59 dB | 7.12 dB | 0.242 | 0.302 |

The dual-band and CAP rows are the smallest movers of the set, and that is expected rather than
disappointing: both act below 700 Hz and the analysis band starts at 400 Hz, so most of what the
estimator sees is untouched. Read those two as "the knob reaches the feeds", not as a verdict. The
test asserts reachability for this whole group and nothing about direction. Which way a single-point
intensity vector moves under a spread mode is a property of the array, and an assertion on it would
bake today's answer into a regression test.

**Decorrelation looks good in one cell and does not survive the sweep.**

- In the single cell above (source width 0.5, built-in grid) it improves both numbers: miss 11.9°
  to 9.5°, comb 9.93 to 6.50 dB.
- The full sweep (`--simulate --spread 0.5 --decorrelation both`) reverses that. At the sweet spot
  it is worse on both axes for all three panners (SPCAP worst: miss 1.0° to 3.0°, comb 5.48 to
  7.53 dB). Off-center it is mixed.
- A single cell is not evidence. That is why this tool sweeps directions and placements.
- The sweep bounds the knob's cost but cannot see its benefit: keeping a wide source from
  collapsing or combing **as the listener moves**. Every cell here is a static anechoic point.
- Nothing here supports a default change. Leave it off and settle it by ear.

**The hole-aware spread floor needs a barrel and a decisive floor.** On a barrel of 8 perimeter
positions at 3 heights with the listener at 1.4 m, a source at the listener's nadir, VBAP:

| | miss | comb dB | diffuseness |
| --- | --- | --- | --- |
| floor off | 25.1° | 7.92 | 0.505 |
| strength 1.0 | 32.1° | 7.64 | 0.495 |
| strength 2.0 | 33.5° | 7.44 | 0.539 |

Comb depth falls at both strengths, which is the feature's own claim: fewer near-equal coherent
copies. But **on these numbers the knob looks bad**: it costs 8.4° of angular miss to buy 0.48 dB
of comb. Diffuseness, the one column that would show the image actually getting wider, goes the
wrong way at strength 1.0 and only rises at 2.0.

The reason is not that the feature misbehaves; these estimators can see the knob's cost and
cannot see its benefit. The claim is that a source with no speaker near it is better rendered
honestly wide than as a split image across two distant speakers. A single-point intensity
vector has no way to prefer the first: widening genuinely moves the net energy flux away from
nadir toward the rim where the speakers are. The angular miss is real, not an artifact. So: **do
not A/B the hole-aware floor on `bwa_validate` numbers alone.** Use the comb column to confirm
the knob is doing something, then settle it by ear.

One caveat on the strengths: this barrel's nadir gap is 59° against a 33.7° knee, so strength 1.0
derives a floor of only 0.45. That moves diffuseness by less than the scatter between
neighboring bearings. A layout with a wider hole would show a decisive floor.

On the default 26-speaker grid the floor is 0 in every direction **from the reference**, and the tool
measures the knob as identical renders there. Do not read that as unconditional inertness. The knee
comes from `Layout.ref` while the gap follows the live listener, so angular gaps stretch
off-center. The grid's worst gap runs 27.5 degrees at center, 39.7 at 0.7 m out and 61 at a corner,
against a 37.5 degree knee. A hole-free array can therefore derive a floor at an off-center
placement, which is the feature working rather than misfiring. The inertness this tool observes on
the default placements is real but placement-dependent, not structural.

## Running it

```
bwa_validate --simulate                                   the whole flow, no hardware
bwa_validate --driver "<the Digiface's ASIO driver>" --mic-in 0     on the rig
bwa_validate --layout cave_layout.json --azimuths 24 --out cells.csv
bwa_validate --simulate --tracked-align both --dual-band both --cap both
```

Every flag is in [Flags](#flags) at the end of this doc.

The built-in placements are a plausible walking envelope, not your room. Pass your own with
`--position` or `--positions` and give them labels. The labels come back in the report and the CSV,
which matters once you have more than about four.

```
# mics.txt - surveyed listening positions, room meters
0.0  1.55  0.0    seated center
0.8  1.55 -0.4    front-right standing
-0.9 1.20  0.6    back-left seated
```

### Tracking the microphone instead of measuring it

`--track <id|name> --survey <body-frame survey>` follows the ZM-1's stand as a tracked rigid body.
The pose supplies both things a typed placement cannot:

**Position.** At the 1.4 m source radius a 5 cm tape-measure error injects about 2° of direction
error, the size of the phantom penalties you are measuring. Worse, in *tracked* mode the mic
position is also the solve position, so a mis-measured mic is mathematically identical to a
tracking error. You cannot separate the two afterwards.

**Orientation, the bigger prize.** A survey pins the array's orientation for *that* mounting, and
each remount is a fresh unknown yaw. With a tracked stand the tracker measures it:

```
capsules_room = R(pose) · capsules_body        center = pose_pos + R(pose) · offset
```

So the workflow is **survey once, then track**: run `zylia_survey` at any convenient mount pose,
rotate the result into the stand's body frame, save it with a `ZyliaMount`, and it is good for
every placement afterwards. Measured payoff (`zylia` test, synthetic data): a remount that leaves
the stale survey **18.1° wrong** is reconstructed to **0.033°** from the live pose.

You do not need markers on the sphere: mount it to something the cameras already see and probe
the offset from the stand's body origin to the array's acoustic center, which for a rigid sphere
is unambiguously the geometric center.

Two things the tool will not do for you:

- **The coupling must be rigid and stay rigid.** No shock mount, and do not loosen the collar after
  surveying. You are propagating an orientation through the mount, so a quarter turn on the thread is
  90° of azimuth error and nothing downstream notices. Mark the collar.
- **The offset must be probed or fitted.** `zylia_survey` takes source positions relative to a
  center, so it cannot solve for that center. The rotation falls out of the survey plus one pose
  sample; the translation does not. Probe it into the survey, or fit the marker ring
  (`--mount-offset ring`, below).

With `--track` the placements you pass become the **plan**, not the measurement. The placement is
the one `bwa_calibrate --track` uses ([calibration.md](./calibration.md), "Placing the ZM-1 with the
tracker"): one live line with the measured center, the plan, the delta per axis and in total, and
`HOLD` or `OK`. The run waits until the gate opens, then scores every cell of that placement from the
MEASURED center, both the tracked solve and the microphone position. After every capture it checks
for a bump.

```
bwa_validate --driver <name> --mic-in <n> --positions mics.txt --track zm1 --natnet-server 10.0.0.5 --survey body.json
```

#### The gate: tolerance, not stillness alone

The gate opens when the center has been within `--place-tol-mm` of the plan and still (every center
of the last 0.5 s within 2 mm of their mean) for 1 s, and the stand's orientation has held still too
(every pose of the window within 0.3° of their mean). While only the orientation holds it, the readout
says `HOLD turning`, and it shows the mount's yaw. The measured center is what the run uses, so the
tolerance does not bound a measurement error. You could gate on stillness alone, the way
`bwa_calibrate --localize` does. This tool does not, for two reasons:

- **The plan is the experiment's design.** "Right +0.7" and "seated -0.4" are the conditions the
  contrasts are read against, and the CSV is a before/after record across sessions. The tolerance
  keeps the realized placement on that design.
- **Stillness alone opens on the wrong placement.** The stand is still at the previous placement when
  the next one starts. With no tolerance the gate opens there after 1.5 s unless you have already
  picked the stand up. Placements are tens of centimeters apart, so any tolerance keeps it shut.

The default is 20 mm, twice the trims' 10 mm. The trims need 10 mm because a centimeter is 29 µs of
arrival error. Validation reads directions from wherever the center turns out to be, so hitting the
plan closer than 2 cm buys nothing: 2 cm of the 0.7 m envelope step is 3%. The bump limit is half the
tolerance, 10 mm. At the 1.4 m source radius that is 0.4° of direction, a fifth of the 2° floor
the published chamber measurement reports (see "The physical reference arm"). A placement with a full knob sweep can take an hour, and a tighter limit would stop
it for creep no result can resolve.

On the rig `F` takes the current reading anyway, with a warning. With no live pose it skips that
placement. `--place-timeout <s>` (default 300) gives up on a gate that never opens and also skips the
placement. A skipped placement is reported, never measured from a guess.

#### The bump check

After every capture the tool reads the center again. A move past half the tolerance stops the session
with exit 4:

- **The bumped placement is dropped.** Its cells were measured from two points, and none of them go
  into the report or the CSV.
- **The placements before it are kept.** Each was checked after every one of its own captures. The
  report and the CSV cover them, and the tool names the placements left to rerun.

After each placement the tool prints the bump history: the number of checks, the largest move, the
largest turn, and the captures that had no live pose to check.

The check also reads the orientation. A stand that turns about the array center moves no center, and
a turn of 1° is 1° of direction error in every cell after it. With a marker ring around the ZM-1's
equator the center sits close to the body's axis, so that turn is an easy one to make. The tool
compares each pose with the orientation the placement took (the gate window's mean) and stops on a
turn past the same direction budget the move limit has: 10 mm at the 1.4 m source radius is 0.41°, so
that is the turn limit. It scales with `--place-tol-mm` and `--radius`, and it never drops under 0.3°,
the floor Motive's single-frame orientation jitter allows (a few hundredths of a degree RMS on a small
body, peaks of 0.1° to 0.2°). The message names the turn, the capture and the limit:

```
validate: BUMP: the ZM-1 turned 2.01 deg during placement 2, after capture 6 (limit 0.41 deg),
          its center 0.1 mm from where it was taken. ...
```

The limits are unverified against live Motive. If a stand you know is still trips the turn limit on
the rig, the 0.3° floor is the number to revisit (`PLACE_TURN_MIN_DEG`, `placement.h`). The check does
not replace a rigid coupling: it sees a turn of the whole stand, not a ZM-1 slipping on its collar,
which turns the capsules and not the markers (above).

#### The mount offset

The center is `pose_pos + R(pose) · offset`, and the offset comes from one of:

- **the body-frame survey**, when it carries a probed offset. Then `--mount-offset` is refused: two
  offsets for one mount is a mistake, not a choice;
- **`--mount-offset x,y,z`** (meters, body axes), beside a body-frame survey saved with no offset;
- **`--mount-offset ring`**, beside a body-frame survey with no offset: the center of the circle
  through the body's markers, from Motive's model definition. It needs `--natnet-server` and assumes
  the ring sits at the array center's height ([calibration.md](./calibration.md), "The ring offset");
- **nothing**: 0. The rigid body's pivot is taken as the array center.

Unlike the trims, this tool always needs the body-frame survey (it turns capsule arrival differences
into directions), so `--mount-offset` matters only for a survey that has no offset of its own.

#### Two safety behaviors

- **A stale pose is refused, not reused.** `pose_read` hands back the last *published* pose forever,
  and NatNet only publishes tracking-valid frames. So an occluded stand or a wrong streaming id would
  silently return the *previous* placement's pose. A pose counts only while `natnet_status()` reports
  the body LIVE, and with no live pose the gate reads `HOLD` and never opens.
- **`--track-sim` proves the wiring** without a rig (with `--simulate`). A scripted stand walks in
  from 8.4 cm off each plan over 2 s, settles 5.4 mm off it, yawed 30° and 1.5° off level, and the
  simulated captures come from its TRUE center, which it computes with its own quaternion code. With
  no `--survey` the built-in capsule table stands in as the body frame. The run exits 5 unless the
  placement hook fired for every placement. An assertion on the *result* cannot replace that check:
  in simulate the field is synthesized from the same capsule table the estimator reads, so a wrong
  table cancels out and looks healthy. `--track-sim-bump <n>` knocks the stand 15 mm after the nth capture. `--track-sim-twist <n>`
  turns it 2° about the array center after the nth capture, which moves no center. Its orientation
  also wobbles by 0.03°, so a check that demanded a perfectly still pose would fail on it.

The ctests:

- `validate_track` checks that the hook fires.
- `validate_track_settle` checks that the gate waits and that every CSV cell carries the measured
  center, which sits within 1 mm of the scripted stand's truth and 5 mm off the plan. It runs at a
  40 mm tolerance, so a center computed a few centimeters wrong fails the truth check instead of
  timing out at the gate.
- `validate_track_bump` knocks the stand during the second placement: exit 4, that placement
  dropped, the first one's cells kept. It knocks it a second time inside the physical reference
  arm, which must be caught on the reference capture it lands on.
- `validate_track_twist` twists the stand during the second placement: exit 4 on a turn of about
  2° with the center within 1 mm of the take, that placement dropped, the first one's cells kept
  and turn-checked on every capture.
- `validate_ref_capture` pins that the reference arm is captured at all: the counted captures per
  placement, an injected capsule fault reaching the reference cells (an offline reference would be
  bit-identical with and without it), and the exclusion holding them under 1°.

Unverified against live Motive: the socket, the pose timing, the gate against real jitter, and the
model definition the ring reads.

### The physical reference arm

Every miss elsewhere in this doc is an **absolute** number: it silently folds together what the
estimator, the layout survey, the room, and the renderer each cost. Separating them needs a real
source measured through the same chain in the same room. That is why the published protocol
moved a physical loudspeaker to each target across dozens of sessions. You do not have to move
anything: **the array's own speakers are physical sources at known positions.** Drive speaker *i*
alone, no panning, and the estimator's answer is a real-source measurement. On by default;
`--no-reference` skips it.

**Every reference cell is a capture.** The tool builds the one-speaker feed (unit drive through that
speaker's own trim and alignment delay), plays it and records the 19 capsules through the same
capture function as the phantoms, then scores the capture against the layout's position for that
speaker. So on the rig the floor is a measurement in your room through your instrument, the capsule
exclusion applies to it, and the bump check runs after each reference capture like after any other.
In simulate the same feed goes through the simulated device instead.

It costs one capture per speaker per placement, 0.371 s of stimulus each: 26 captures and about
10 s of playback per placement on 26 speakers, before the host's own time per capture (building the
feed, scoring, the bump check). The matched phantoms that pair with it cost more: one capture per
speaker per condition per solve mode, so 156 more captures (58 s) at three conditions. The tool
prints both counts before it measures anything, on its `cost:` line, and the captures it actually
made after each placement.

It buys two things:

**A floor.** The reported `physical floor` is what the chain costs before any panning happens:
around 0.1° in anechoic simulate, 1 to 3° on hardware.

Do not read the simulate number as an instrument spec. It is the model's own self-consistency:
simulate synthesizes the field from the same capsule table the estimator inverts, with no noise, no
capsule tolerance, and no registration.

The hardware number is dominated by registration rather than by the estimator. The collaborators'
AES 161st Convention paper measures this same chain, on this same microphone, in an anechoic chamber,
and reports **2.1°** for noise-like content. The same paper reports 0.1° repeat scatter within a
position, a mount fit stable to about 2° day to day, and under 1° on a synthetic plane wave through
the exact array geometry. The estimator is therefore not the limit. Their ground truth was a
loudspeaker carried to each target at 1.63 m, where 6 cm of placement error is already 2.1°.

The reference arm here moves nothing, so it should beat that. What is left is your speaker survey,
the room, and the microphone's frame. A tracked mount measures the frame instead of fitting it, which
retires the mount term and leaves the speaker survey dominant.

**Above about 5°, stop.** A directly driven speaker that does not land on its surveyed position means
nothing measured afterwards is interpretable. You find that out in seconds rather than after a
session.

**A matched contrast.** Render a phantom at speaker *i*'s own position. The tool then measures the
same direction, room, and placement both ways, so the pair differences cleanly: the published
physical-versus-phantom comparison, obtained without moving a loudspeaker.

The floor is a bias, not scatter, so a matched contrast resolves differences well below it. Both arms
are the same microphone in the same pose at the same bearing, so the microphone's frame cancels
exactly. That is why the published phantom penalty of +2.6°, 95% interval [2.4, 2.9], is quoted
beside a 2.1° floor without contradiction. Read absolute misses against the floor. Read contrasts
against zero.

Two things to know before reading that table:

- **It is ~0 at the array center, by symmetry.** A blurred phantom's energy vector still points at
  the speaker when you are at the center of a symmetric array. The off-center rows carry the
  information; the center row is a null control.
- **Never pool it across placements.** The distribution is bimodal (≈0 centered, degrees off-center),
  so a pooled median lands in the empty middle and reads as "no effect", the exact opposite of the
  truth. The tool reports per placement for this reason.

Expect a triangle panner (VBAP) to show ~0 here even off-center, because it collapses onto the
coincident speaker, while a distance-blurred panner (DBAP) spreads and pays a real penalty. That
difference is a genuine characterization of the panners, not an artifact.

**The by-ear version is a different signal, and that is deliberate.**
`bwa_source_set_channel(e, s, i)` drives one speaker alone from a live engine, so a listener can
A/B a phantom against a real source in the room while the array is running. It is the same
*question*, not the same *path*. This arm builds its feed outside the engine so the floor it
reports cannot pick up engine state. The live route runs a real voice with the panner's solve
replaced by a one-hot vector, so it keeps the align trims, the room EQ, the master gain and the
limiter, which is exactly what makes it level-comparable by ear with the phantom next to it. Read
the numbers here, and use the route to hear what they mean.
[hardware-validation.md](./hardware-validation.md#stage-5-by-ear-checks) has the trial.

### Stimulus, and where content dependence actually comes from

`--tone <hz>` swaps the broadband default for a sustained tone. The analysis band follows:
broadband gets 400–1200 Hz, a tone gets ±1/6 octave around itself, and a tone whose band sits
entirely above the array's first-order ceiling is refused **with its frequency named**.

Localization is strongly content-dependent, and it is natural to credit that entirely to the
room. That is not the whole story:

| | anechoic (simulate) | anechoic (measured) | in a room |
| --- | --- | --- | --- |
| **physical source** (one speaker) | content-**independent** | 2 to 6°, by bandwidth | content-dependent (standing waves) |
| **phantom** (many speakers) | content-**dependent** | not measured | more so |

Two mechanisms, not one:

- **The room.** A steady tone sets up a standing-wave field, and a single-point intensity vector
  reports net energy flux, which near a pressure node need not point at the source. Hardware only.
- **The array itself.** A phantom is a coherent sum of many speakers, so its interference pattern is
  frequency-dependent *in free field*. Broadband averages over it; one tone cannot.

The published study's anechoic control used a **physical loudspeaker**, which has nothing to
interfere with, so it could only see the first mechanism. Measured here in simulate, the anechoic
content spread is about **0.1° for a physical source and tens of degrees for a phantom**. So a
simulate run *does* show content dependence for phantoms, and that is a result rather than a fault.

The measured chamber column is the one place simulate is optimistic. A physical source there runs
1.9° for applause up to 5.5° for a telephone ring, ordered by bandwidth, with no room at all.
Simulate cannot show that. It has no noise for a narrow band to average badly, and nothing stresses
the rigid-sphere mode-strength inversion, whose conditioning is worst at the low end of the band
(`ka` is about 0.22 at 250 Hz, where the `ZY_REG` Tikhonov floor starts to bias it). Both are real
properties of the chain on hardware. Treat a couple of degrees of chamber-grade content spread on a
physical source as normal rather than as a fault.

**The negative control is therefore the reference arm, not simulate.** In simulate a single driven
speaker must localize the same whatever the content, to well under a degree. If that ever stops
holding, the analysis chain is at fault and every content finding built on it is an artifact. The
`valid` ctest asserts exactly that and merely reports the phantom spread, whose size is a property of
the array rather than a contract.

**On hardware that control needs broadband content and a tolerance.** A physical source in a real
room is content-dependent too: the published CAVE measurements run 4.2° for applause and 33.0° for a
250 Hz tone, off one loudspeaker that never moved. Applied literally on the rig, the simulate form of
this control condemns a healthy chain. Compare broadband stimuli only, and allow a few degrees.

One property to keep in mind when reading tone results: the error is *precisely wrong*. Sub-degree
repeatable, tens of degrees biased. Repeats will agree beautifully with each other and with nothing
else.

### Proving the integrity layer on your own data

`--inject-fault <ch>` corrupts that capsule in **every** capture, the physical references
included, then requires `zylia_check_capsules` to catch it at every placement. Exit code 3 if it
does not.

Use it before trusting a session. It exercises the check, the reporting, and the exclusion threading
end to end on the exact signals your rig produces. It costs one extra run. It works on hardware
captures too, not only in simulate, so you can confirm the chain against your real room and your real
noise floor rather than against a model of them.

The negative control comes free: a clean run reports "all 19 healthy", so you can see the check is
not simply flagging everything.

### The session shape

```
for each microphone placement (you move the ZM-1, the tool waits):
    capture once with every feed silent                  the background
    for each speaker:                                    drive it alone → capture → score
    check the capsules once (on the first capture), report anything faulty, exclude it
    for each condition × {tracked, fixed} × speaker:     render at it → capture → score
    for each condition × {tracked, fixed} × direction:   render → capture → score
```

A **condition** is a panner plus one setting of every render knob. With no sweep flags there is one
per panner. Each swept axis adds one condition per non-baseline value, per
panner, and focus adds them only under SPCAP, so a sweep costs only what it measures.

The arithmetic for a realistic session: three panners, one baseline each is 3 conditions. Add
`--tracked-align both --dual-band both --cap both` and it is 3 + 3×3 = 12. Twelve conditions × 2
solve modes × 36 directions is 864 grid cells per placement, plus 26 physical references and
26 × 12 × 2 = 624 matched phantoms, so 1514 cells per placement and about 9000 over six placements.
Every cell is one capture of 0.371 s of stimulus, so that placement is at least 9.4 minutes of
playback on the rig, of which the 26 physical references are 10 s.
The same three axes as a `--factorial` is 3 × 2 × 3 = 18 conditions, which is not the explosion,
but add `--spread-mode all` and `--decorrelation both` and it is 108, six times the session.

**Only the microphone moves.** Phantom sources are rendered, not carried, so a whole direction grid
sweeps electronically from one placement. That inverts the usual cost of this measurement. A study
that moves a physical reference speaker needs one session per direction. This tool needs one per
*listening position*, and it gets every direction free. Half a dozen placements covers the walking
envelope.

Measure each placement, do not eyeball it. The mic position is an input to the scoring.

### Latency does not enter

The stimulus is **steady-state**, not a sweep. A swept measurement has to know its round-trip latency
to the sample, which is most of the difficulty in `calib_capture.cpp`. Here you play and capture
concurrently and analyze a window well inside the steady state, so device latency, driver buffering,
and the Digiface's own delay never reach the result. `VAL_SKIP` is simply "long enough that everything has
arrived".

The tool still logs `ASIOGetLatencies` at open, as a routing sanity check only. If it looks absurd,
the routing is wrong, and that is worth knowing before you spend an afternoon collecting cells.

### The background check

The same steady state that frees the stimulus from latency also leaves nothing to separate it from
whatever else the room is doing: a projector fan, an air handler, a voice. A sweep has a window to
search in (`calibration.md`, "Sweep quality"); a steady stimulus does not. So each placement first
takes **one capture with every feed silent**, the background, and every cell is held against it:
its capture power over the background's, each the median over the 19 capsules of the capsule's mean
square, so one hot capsule moves neither (that is the capsule check's business). A cell under
**20 dB** (`VALID_BG_MIN_DB` in `src/calib/valid.h`) is flagged:

```
  background: -30.0 dBFS (median capsule power, no stimulus)
  placement 1/1: 236 captures, 87.5 s of stimulus on the rig
  background check: 236 of 236 cell(s) under 20 dB over the background (the lowest 12.9 dB)   <-- the room is too loud for them
```

The flag is a flag: the cell stays in the medians, and `--out` carries it as the `bg_db` and
`bg_low` columns, so you decide whether a loud placement's cells count. 20 dB keeps the background's
share of the measured intensity a hundredth of the stimulus's. It is **provisional**: nothing has
been measured on the rig. The background capture costs one capture a placement. It is not one of
the placement's cells, so the capture count, the plan's cost line and the bump check's count do not
change.

A simulated room is silent, and the background reads `silent`. `--sim-background <dBFS>` adds a
steady noise floor to every simulated capsule, the silent capture included; the simulated stimulus
sits near -17 dBFS at the capsules, so -60 dBFS flags nothing and -30 dBFS flags every cell. The
`validate_background` ctest runs both.

### Getting the ZM-1 onto the same device

Full duplex on **one** device: speaker feeds out, 19 capsules in, one clock domain. Two separate
interfaces would leave the render and the capture free-running against each other. Dante Via puts the
ZM-1 on the network the Digiface already presents, so a single ASIO driver exposes both. Same unlock as the
sweep path, see `calibration.md` → "Getting the ZM-1 onto Dante".

A device exposing fewer than 19 inputs is refused. Unfilled capsules would enter the SH projection as
silent arrivals and point somewhere confidently wrong.

## Reading the output

Per placement you get a median miss for each panner in each solve mode, so a bad placement is visible
before you move the mic again. Then the claim worth making:

```
matched-cell contrast (fixed - tracked), median of paired differences
  SPCAP f 12.70 -                  right +0.7        +10.1  CI [+5.8, +11.5]  *
  (* = interval excludes zero)
```

That row is from `bwa_validate --simulate` on the built-in grid: the panner, its condition (SPCAP
at focus 12.70, no other knob), the placement label, the median paired difference in degrees, and
its bootstrap interval.

**Matched-cell** means the same direction and the same listening position under both conditions, so
the difference is paired. That matters more than it sounds: a median of differences and a difference
of medians are not the same number, and only the first is a statement about the same cells. Intervals
are percentile bootstrap on the median, fixed seed, so a reported interval is reproducible.

Medians rather than means throughout. Localization error is heavy-tailed, a handful of directions
fail badly, and a mean would follow them around.

`--out` writes every cell: panner, one column per render knob (focus, density, dual_band, cap,
hole_spread, tracked_align, spread_mode, decorrelation, near_spread, spread), arm, mode, positions,
target direction, measured direction, miss, diffuseness, comb depth, comb quality, and whether each
estimator resolved it. The `reference` column says which arm a row came from: 0 is a grid phantom,
1 is a speaker driven alone, 2 is the phantom matched to it. A reference row carries zeros in every
knob column, because it ran no panner and no knob.

## What it has found so far

The numbers in this section are from the `valid` ctest (`test/valid_test.c`), which pins this
sweep: the **default grid**, in simulate, so the rendering term with no room. `bwa_validate
--simulate` reports contrasts within a few tenths of a degree of these, and absolute misses up to
about a degree apart. Treat them as a worked example, not as a result about your installation.

**Tracking fixes horizontal displacement. It does not fix height.**

| displacement | contrast (fixed − tracked) |
| --- | --- |
| horizontal, 0.7 m | DBAP +2.7°, VBAP +4.6°, SPCAP +9.9°, all intervals exclude zero |
| height, 0.4 m | all three intervals include zero |

Height still hurts in absolute terms (SPCAP, tracked: 2.0° at the sweet spot, 7.7° seated and 7.8°
tall). The panner solve re-aims correctly for your
new height. What it cannot undo is that the array's vertical resolving power from there is worse, and
that the alignment delays were computed for one reference height. **Horizontal displacement is a
tracking problem. Height is a placement and calibration problem.** Different failure, different
remedy, and pooling them into one "off-center" number hides both.

**No gain-domain proxy ranks the measurement on every array.** `bwa_layout_tool` scores and
optimizes a layout on the energy vector: its direction error and its Frank spread. The `valid`
ctest computes three direction proxies on the same cells the harness measures acoustically:

- **bus**: the energy vector of the bus gains `g`.
- **at mic**: the energy vector of what reaches the microphone, `g * gain_lin / d`
  (`valid_re_proxy`). The layout tool scores `g / d`. The two agree wherever `gain_lin` is 1.
- **coherent**: the same amplitudes summed as pressures with each speaker's arrival phase, read as
  the active-intensity direction (`valid_coh_proxy`).

The table is the Spearman ρ of each proxy's direction error against the measured miss, within one
listener position, averaged over the seven positions. It covers four arrays: the default grid as
built (no trims, no delays), the grid with the delays a calibration writes, the grid with level
also equalized at the reference point, and `examples/dome_24.json`.

| array | panner | bus | at mic | coherent |
| --- | --- | --- | --- | --- |
| default grid, as built | DBAP | 0.82 | 0.60 | 0.97 |
| | SPCAP | 0.40 | 0.15 | 0.73 |
| | VBAP | 0.19 | 0.89 | 0.94 |
| default grid, delays aligned | DBAP | 0.75 | 0.74 | 0.95 |
| | SPCAP | 0.07 | 0.23 | 0.90 |
| | VBAP | 0.56 | 0.46 | 0.83 |
| default grid, delays and level aligned | DBAP | 0.53 | 0.75 | 0.92 |
| | SPCAP | 0.47 | 0.51 | 0.85 |
| | VBAP | 0.55 | 0.82 | 0.88 |
| `dome_24.json` | DBAP | 0.26 | 0.36 | 0.97 |
| | SPCAP | -0.02 | 0.01 | 0.96 |
| | VBAP | 0.32 | 0.37 | 0.82 |

Read it by column. The bus proxy ranks DBAP well on the grid as built (0.82) and poorly on the dome
(0.26). The at-mic proxy ranks VBAP well on the grid as built (0.89) and poorly on the dome (0.37).
Neither ranks SPCAP above 0.51 on any array. How well a gain-domain proxy agrees with the
measurement depends on the layout and on where the listener stands. It is not a property of the
panner. The Frank spread is the same: it reaches 0.77 for VBAP on the grid as built (bus weights)
and 0.16 to 0.51 for VBAP on the other three arrays, for either weighting.

Read alone, the first block suggests that direction error predicts DBAP and spread predicts VBAP.
A second layout breaks that reading.

The coherent proxy is 0.73 or higher in every cell. The reason is in what the instrument measures.
The capsules add pressures, so the speakers' copies of one signal interfere, and the intensity
direction follows that sum. An energy vector adds powers and cannot see the interference.

The at-mic weight keeps the 1/d because calibration leaves it in. `bwa_calibrate` equalizes each
speaker's sensitivity (level times distance), so identical speakers keep a trim near 0 dB and a far
speaker stays quieter at the microphone than a near one. `valid_re_proxy` multiplies `gain_lin` in
because the simulator plays identical speakers, so a trim there is a real level difference. The
layout tool leaves it out, because on a rig the trim cancels a real sensitivity difference.

Limits of this result:

- It is simulation only: point sources in free field, no room.
- The instrument is a first-order array analyzed from 400 Hz to 1200 Hz at one point. The result
  says nothing about localization at high frequencies, about precedence, or about a head.
- The coherent proxy models the ZM-1, not hearing. A high ρ here means it predicts what
  `bwa_validate` will print.
- Nobody has run this on the rig layout or with a real capture.

Two consequences in `bwa_layout_tool`. Its per-panner defaults (the focus weight and the
badness-map metric) came from the first block, so they are defaults with no measurement behind
them. The values did not change. And the coherent proxy is available as an opt-in score
(`--score <file> proxy=coherent`, or the badness map's third metric). It is not the default, and
the optimizer does not use it. See [layout-authoring.md](./layout-authoring.md#scoring-and-the-observer-model).

## Limits

Say these out loud before quoting any number from this tool.

- **Comb depth is a spectrum statistic, not a loudness model.** It says how rippled the response is,
  not how audible that is. The ear is far less bothered by a comb it can move its head out of than by
  one that follows it, and this measurement cannot tell those apart from one static point.
- **A microphone is not a listener.** A single-point intensity vector is a conservative observer.
  Listeners get two ears, head movement, and the precedence effect. Expect this to over-report,
  especially for narrowband content, where a standing wave can send the net energy flux at one point
  somewhere the source is not.
- **First-order band ceiling.** 400–1200 Hz for the primary estimator. That is the low end of where
  humans localize broadband content, and the whole HF regime is above it. `zylia_srp_doa` reaches
  ~3.3 kHz as a cross-check, not as the primary outcome.
- **Simulate is anechoic.** Rendering term only.
- **Single point per placement.** The map is as dense as the placements you measure.
- **A number quoted without its stimulus is incomplete.** Localization error is ordered by effective
  bandwidth: broadband best, narrowband tones far worse. The default is broadband, which is the
  *optimistic* end of that range; `--tone` reaches the other end. Always say which one a figure came
  from. The tool prints the stimulus and its analysis band in the header of every run for this reason.
- **Synthetic stimuli only.** Broadband tone-sum or a single tone, both steady-state. Real program
  material (speech, applause, transients) is not covered, and speech in particular sits between the
  two ends measured here. The steady-state property is what makes the measurement
  latency-independent, so supporting file playback would cost that.

### What the knob sweep still cannot see

The phantom arm renders through the engine, so the knobs reach the measurement. Three of their claims
still do not.

- **CAP's head-rotation claim.** The harness measures every cell with the listener facing room-ahead,
  because the pose it hands the engine is position plus identity orientation. CAP is the one engine
  feature that reads head **orientation** into the speaker path, and its claim is that the rendered
  ITD stays correct as you turn your head. A spherical array at a fixed point cannot see that at all.
  It needs the rotating two-mic rig below. What the sweep does measure is CAP facing ahead, which is
  the case where it is closest to a no-op.
- **Anything that only shows up while the listener walks.** `bwa_set_bed_renderer`'s parametric mode
  earns its keep by giving an off-center listener correct directions **and parallax**, and the
  decorrelation and spread-mode arguments are largely about timbre staying stable in motion. Every
  cell here is a static point. You can measure a walking envelope one placement at a time and read
  the spread across placements, which is worth doing, but it is not the same as measuring what
  motion does.
- **Beds at all.** The harness renders a point source. The bed path, its decoder choice and the
  max-rE taper never enter. That is deliberate:
  - The bed uses a **static** decode because diffuse energy is not sweet-spot sensitive, so the
    solve-versus-microphone seam does not apply to it.
  - The decoder and taper already have an offline metric that orders them decisively
    (`--score <layout> [epad] maxre`, with `dsp_test` pinning EPAD's energy flatness).
  - What remains is a by-ear question, and
    [hardware-validation.md](./hardware-validation.md) schedules it with a stated prior and a
    binomial test.

  The one exception worth building is `bwa_set_bed_renderer`. Alone among the bed knobs its claim
  is **position dependent**, it has no offline metric, and no trial is scheduled for it. The build
  is narrow: encode a plane wave per target direction, render through the bed path, and score with
  the DOA machinery at the existing placements. The taper comes along in the same mode, which
  would give the max-rE default (on) a rig confirmation.

## Not built yet: the rotating two-mic ITD rig

`bwa_set_dual_band_cap` ([spatialization.md](./spatialization.md)) claims the rendered ITD stays
correct **as the listener turns their head**. Nothing in this tool can see that: a spherical
array measures the field at a point, and ITD is a property of two ears on a head. So CAP has
unit-test evidence and no hardware evidence for the claim that actually distinguishes it.

The instrument that would settle it is cheap: two omnis at ear spacing on a rigid sphere, rotated
through yaw, ITD read by cross-correlation. Notes for whoever builds it:

- **Rotation is the measurement, not extra sampling.** A spherical array at a fixed point already
  samples the field completely up to its order, so turning it tells you nothing new about the field.
  What rotation changes is the **ear pair's orientation**, which is the only variable CAP's claim is
  about.
- **The ZM-1 is a half-scale head.** Two roughly antipodal equatorial capsules on its ~10 cm sphere
  give a usable ITD proxy for free, before anyone buys anything. Rigid-sphere diffraction holds below
  ka ~ 1, so a ~5 cm radius stays valid to about 1.1 kHz. That covers CAP's whole band, and it is
  actually a wider valid range than a real head's ~620 Hz. The cost is that the ITD comes out roughly
  half a head's, so this validates **stability under rotation** and **monotonicity with intended
  azimuth**, never absolute correctness. Stability is the discriminating half.
- **Put markers on the mount.** OptiTrack is already in the room, so the rotation angle can be
  measured rather than assumed.
- **The floor already exists.** The physical reference arm above drives one speaker alone, which is a
  real source. Put a phantom at the same bearing, sweep yaw, and compare ITD against that speaker.
  Plain dual-band should drift with yaw and CAP should not. If both sit under JND at this array
  density, that kills CAP for the cost of one sweep, which is the point of measuring first.
- **It settles the CAP band too.** The 700 Hz crossover CAP inherits is a rV/rE number, not an ITD
  number, and the sources disagree (VISR says ~1000 Hz, Zhao et al. 1500 Hz). Sweeping the analysis
  band on this rig answers it directly.

The same rotation buys two things for free on the estimators already here. First, the same field
through different capsules, which separates capsule error from field structure far more sharply than
`zylia_check_capsules` can from one orientation. Second, a direct bias check on
`zylia_intensity_doa`/`zylia_srp_doa`, whose estimates should rotate exactly with the array.

## Flags

`bwa_validate --help` prints every flag below.

| flag | meaning |
| --- | --- |
| `--simulate` | propagate the engine's feeds analytically instead of capturing them; no device needed |
| `--layout <path>` | `cave_layout.json` (default: the built-in grid) |
| `--driver <name>` | ASIO driver (default: first with enough channels) |
| `--mic-in <n>` | first Zylia input channel |
| `--position x,y,z` | one placement; repeatable, replaces the defaults |
| `--positions <file>` | placements from a file, `x y z [label]` per line, `#` comments |
| `--azimuths <n>` | azimuths per elevation row (default 12) |
| `--radius <m>` | source distance from the sweet spot (default 1.4) |
| `--focus <v[,v,…]>` | SPCAP lobe sharpness; a list sweeps it in one session. See "Focus, and where the sweep has power" |
| `--density <v>` | SPCAP placement-correction exponent, one value for the run |
| `--dual-band off\|on\|both` | swept axis, see "Sweeping the render knobs" |
| `--cap off\|on\|both` | swept axis; a cap condition turns dual-band on with it |
| `--hole-spread <v[,v,…]>` | swept axis; 0 is off |
| `--tracked-align off\|on\|both` | swept axis |
| `--spread-mode lobe\|mdap\|spectral\|all` | swept axis |
| `--decorrelation off\|on\|both` | swept axis |
| `--near-spread <v[,v,…]>` | swept axis, meters; 0 is off |
| `--spread <0..1>` | the source's own width; set it before sweeping the three knobs that act on width |
| `--factorial` | measure the cross product of the axes instead of one knob at a time |
| `--out <file.csv>` | every cell, one row each |
| `--no-prompt` | don't wait for ENTER between placements (untracked, unattended runs; a tracked run waits for its gate instead) |
| `--track <id or name>` | follow the ZM-1's stand as a tracked rigid body; needs a body-frame `--survey` |
| `--survey <file>` | capsule survey. With `--track`: a body-frame survey the tracker rotates per placement. Without: a room-axes survey taken at the current mounting; a body-frame one is refused |
| `--mount-offset x,y,z` or `ring` | the body origin to the array center, body axes, meters; only beside a body-frame survey that carries no offset. See "The mount offset" |
| `--place-tol-mm <mm>` | the placement gate's tolerance (default 20); the bump limit is half of it, and the turn limit is the same budget at `--radius` (0.41° at the defaults) |
| `--place-timeout <s>` | give up on one placement's gate after this many seconds (default 300) and skip that placement |
| `--place-clear-s <s>` | count this long once the gate opens, in place of waiting for Enter. 0 starts at once. With no console the default is 5 |
| `--place-wait-enter` | wait for Enter once the gate opens, from the console or from stdin's pipe. For a parent process that sends the Enter (the Session tab's **Send Enter**). `--place-timeout` then bounds the gate and the Enter together, and a closed pipe skips the placement at once. Without the flag, a console waits for Enter with no limit. Not with `--place-clear-s` |
| `--natnet-server <ip>` | Motive host; **required** to `--track` by name, since the streaming id is resolved from Motive's model definitions |
| `--natnet-multicast <g>` | NatNet group (default 239.255.42.99) |
| `--natnet-local <ip>` | this machine's IP on Motive's network (default: the adapter that routes to `--natnet-server`) |
| `--track-sim` | with `--simulate`: a scripted stand instead of Motive. See "Two safety behaviors" |
| `--track-sim-bump <n>` | knock the scripted stand 15 mm after the nth capture |
| `--track-sim-twist <n>` | turn the scripted stand 2° about the array center after the nth capture; no center moves |
| `--no-reference` | skip the physical reference arm (each speaker driven alone and captured) and its matched phantoms; saves one capture per speaker, plus one per speaker per condition per solve mode, at every placement |
| `--tone <hz>` | measure with a sustained tone instead of broadband. See "Stimulus, and where content dependence actually comes from" |
| `--inject-fault <ch>` | self-check. See "Proving the integrity layer on your own data" |
| `--sim-background <dBFS>` | with `--simulate`: a steady noise floor on every simulated capsule; see "The background check" |

## Where the code lives

| file | what |
| --- | --- |
| `src/calib/valid.c` / `valid.h` | the engine render, the propagation to the capsules, scoring, statistics. Hardware-free, unit-tested |
| `src/calib/zylia.c` | the estimators: intensity DOA, integrity, SRP-PHAT cross-check, comb depth |
| `examples/validate.cpp` | `bwa_validate`, the session driver |
| `examples/valid_capture.cpp` | full-duplex ASIO. **Rig-bound, not verified on hardware** |
| `test/valid_test.c` | the `valid` ctest: statistics, the feed/analytic agreement, the engine-versus-direct regression, determinism, the per-knob effects, the sweep |
| - | the `validate_sim` ctest: the whole session loop; `validate_fault`: the integrity chain; `validate_focus`: the multi-condition sweep; `validate_track`: the placement hook fires |
| `examples/mic_track.cpp` | the tracked ZM-1: NatNet, the mount offset, the capsule re-aim, the gate's console loop and the bump check, shared with `bwa_calibrate` |
| `test/validate_cli_test.cmake` | the `validate_track_settle`, `validate_track_bump`, `validate_track_twist`, `validate_ref_capture` and `validate_background` ctests: the measured center against the scripted stand's truth and the CSV, the bump (in the reference arm too), the turn, the reference arm going through the capture path, and the background flag |
| `test/zylia_test.c` | the `zylia` ctest: estimator, sign cross-check, integrity, order step-down |

`valid_capture.cpp` carries the same caveat as `calib_capture.cpp`: it mirrors a known-good ASIO host
sequence, and it has not been run against hardware. Everything it feeds is tested.
