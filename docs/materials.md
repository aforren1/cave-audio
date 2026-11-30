# Materials and reflections

How surface **materials** shape simulated **occlusion**, **reflections/reverb**, and **sound
pathing**, and how that audio reaches the speaker array (24 in the CAVE) and the binaural monitor.
Two implementations sit behind these features: Steam Audio's ray tracer
(`src/acoustics/steam_scene.c`, `src/acoustics/steam_reflect.c`, `src/acoustics/steam_path.c`, gated on the SDK build) and a
phonon-free geometric path (`src/acoustics/ism.c` early reflections + `src/acoustics/fdn.c` late reverb + manual
occlusion). **Read "Choosing an acoustics path" first.** They are complementary, not rivals, and
the recommended configuration mixes them. See [api.md](./api.md)'s "Feature overview" for what's
implemented and tested across the engine. See [glossary.md](./glossary.md) for a one-line lookup of
any term below.

## Choosing an acoustics path

The array render does not need Steam Audio. What the SDK buys is *automatic*
occlusion, pathing, and a real HRTF monitor. Feature by feature:

| | Steam Audio | Homegrown | Take |
|---|---|---|---|
| **Occlusion / transmission** | ray-traced against any mesh, automatic | `bwa_source_set_occlusion_manual` - the game supplies the answer | **Steam**, clearly |
| **Sound pathing** (around occluders) | yes (probe-baked visibility) | none | **Steam** |
| **Early reflections** | ray-traced, any geometry, but a **listener-centric bed** (one field around one point, 12 Hz) | image-source, shoebox only, **panned as point sources** (direction + parallax, per block) | **Homegrown** - see below |
| **Late reverb** | convolved IR (finite length) | FDN: infinite tail, designable, anisotropic decay | **Homegrown** |
| **Binaural HRTF monitor** | real HRTF (SOFA) | lateral pan, no HRTF | **Steam** |
| **Arbitrary scene geometry** | any mesh | shoebox only (ISM) | **Steam** |
| **Cost in sources** | O(1) - one shared bed, N sends | ISM is **O(N)** - six solves + six taps per wet voice | **Steam** at scale |
| **Determinism** | ray count drives CPU; sims update at 10 to 30 Hz | fixed cost, updates every block (~5 ms) | **Homegrown** |
| **Dependency** | submodule + built static archives + an alignment patch | small (`ism.c` under 50 lines, `fdn.c` under 300), no deps | **Homegrown** |

**Reflections are where the homegrown path wins the argument that matters here.** Steam's reflection
bed is listener-*centric*: one ambisonic field decoded around one point. Structurally, it cannot
give parallax. Walk toward a wall and the reflection does not change direction. The ISM
renders each bounce as a point source through the listener-relative panner, updated every block.
For a tracked listener roaming a 3×3 m area (the engine's whole premise), that is the correct
model. The price is that it costs per *source*, where Steam's bed costs per *scene*.

**Recommended configuration** (and the code allows it; the ISM is independent of the reverb bus tap,
which the FDN takes):

- **Steam scene** for occlusion + directivity + pathing (the ray tracer earns its keep here),
- **ISM** for early reflections (`bwa_source_set_early_reflections`, on the handful of sources that
  matter),
- **FDN** for the late tail (`bwa_fdn_config`: deterministic, infinite, designable).

That configuration never calls `steam_reflect` at all. **Do not run the Steam reflection bed and the
ISM at the same time.** Steam's bed already contains early reflections, so you would hear them twice.
`bwa_source_set_early_reflections` warns once via `bwa_last_error` if the bed owns the tap.

**No-SDK builds are fully viable** for the array: ISM + FDN + manual occlusion. What you lose is
automatic occlusion, pathing, and the real HRTF monitor. The monitor is the practical loss for a
developer working off-site. The fallback is a lateral pan: fine for routing checks, useless for
timbre or front/back.

**One doctrine reminder.** The ISM's shoebox is the **virtual** environment (a hall, a corridor), not
the CAVE room you are standing in. The physical room supplies its own reflections, and modeling it
double-counts. Same trap as matching the measured RT60 ([calibration.md](./calibration.md)).

> The one rule that governs everything here: **materials never become a third consumer of the bus.**
> They parameterize Steam Audio's scene. The *output* (occluded direct sound, an ambisonic
> reflection bed decoded to the speakers) lands on the same in-memory **speaker master bus** as
> everything else, so the ASIO array and the binaural monitor both get reflections for free.
> Protect that property; see [architecture.md](./architecture.md) "the bus seam."

The bus is as wide as the loaded layout has speakers (4..64; 24 in the CAVE; see
[layout-schema.md](./layout-schema.md)). Everything below decodes to that count, not to a
hard-wired one.

## Where this fits the existing signal flow

The direct path is DBAP. Materials leave it unchanged except for occlusion. The **diffuse
layer** (ambient beds, reflections, reverb) is ambisonic. That energy is not
sweet-spot-sensitive, so a fixed decode is robust across the moving observer
([spatialization.md](./spatialization.md)). Materials build out that layer:

```
                   ┌─ direct:  occlusion (scalar gain + 3-band EQ) on the mono voice → per-source DBAP ─┐
   source ─────────┤                                                                                     ├─► speaker bus ─► { ASIO array;  binaural monitor (bus→ambi→stereo) }
                   └─ reflections: IPLSimulator (off-thread ray trace) → ambisonic IR →                  ─┘
                      IPLReflectionEffect convolution → IPLAmbisonicsDecodeEffect (panning, custom speaker layout)
```

Two paths, one bus. Materials feed both. (Sound pathing, the indirect route around occluders,
is a third feed onto the same bus; see "Sound pathing" below. The exception is
`BWA_PROFILE_BINAURAL`: there the pathing accumulator sums straight into the headphone SH field and
skips the bus. See [spatialization.md](./spatialization.md).) The engine decodes the reflection ambisonic field
to the **same bus channels**. The binaural monitor then re-encodes those bus channels back to
ambisonics for its stereo decode, like any other bus content; see "The monitor and reflections."

## The acoustic material model

A **material** is `IPLMaterial`: frequency-banded coefficients in Steam Audio's 3-band model
(low / mid / high):

| Field            | Type      | Meaning                                                              |
|------------------|-----------|---------------------------------------------------------------------|
| `absorption[3]`  | 0..1/band | fraction absorbed on reflection (1 = dead, 0 = perfect mirror)      |
| `scattering`     | 0..1      | fraction reflected diffusely vs specularly (surface roughness)      |
| `transmission[3]`| 0..1/band | fraction passing *through* the surface - the **spectral tilt** of occluded sound |

The engine ships a **named palette of presets**: `generic` (the built-in default, token 0),
`brick`, `concrete`, `ceramic`, `gravel`, `carpet`, `glass`, `plaster`, `wood`, `metal`, `rock`
(Steam Audio's published example coefficients), plus custom materials. Materials are **static**.
A surface's material never changes at audio rate.

### Minting materials

A `bwa_material` is an **opaque, engine-scoped token** (a small integer; `0` is always the built-in
`generic` default). Mint one from a preset (Steam Audio's published coefficients) or from custom
3-band absorption/scattering/transmission, then attach a token per triangle. Minting works with or
without the Steam Audio build. The geometry setters are no-ops without it. The signatures and their
full contract (the preset enum, coefficient clamping, `bwa_material_release`, and the dynamic-mesh
movers) live in [api.md](./api.md) → "Materials and scene geometry".

**Scene lifecycle.** The geometry setters are safe to call at runtime, reflection bed or not. The
occlusion sim owns the `IPLScene` and is the sole thread that commits it. The borrowing reflection
and pathing sims take that scene's reader-writer lock **shared** around their ray traces
(`steam_scene_ray_lock`, an `os_rwlock`), so an `iplSceneCommit` cannot race a
`RunReflections`/`RunPathing`.

What moves each frame is a **dynamic mesh** (`bwa_scene_add_dynamic_mesh` → an `IPLInstancedMesh` you reposition
with `bwa_scene_set_dynamic_transform`), a cheap top-level BVH refit (not a geometry rebuild). It is
the acoustic analogue of a physics collider with a transform. Replacing your *static* mesh at runtime
also works but rebuilds that mesh's whole BVH, so it's for occasional swaps, not per-frame motion. The one
thing runtime geometry does **not** move is a **baked** reverb/pathing result: the bake froze the
geometry at `bwa_start`, so a mover changes nothing there. Use real-time reflections (the default) if
the scene animates. `scene_locked` in `src/engine.c` means only "no scene" (no SDK, or a failed
create).

### Reflection bed: hybrid reverb (directional early reflections + parametric tail)

The reflection bed runs Steam Audio's **HYBRID** reverb: an early-reflection **convolution** plus a
**parametric (FDN)** late tail, rendered as a **full ambisonic field** (order `order`, decoded
across the layout's speakers). The early reflections are **directional**: they arrive from the
directions the geometry actually reflects them. A symmetric scene with a centered listener
correctly collapses to a near-omni field (the directional ambisonic channels cancel). Asymmetric
geometry lights them up (verified: an offset source puts ~half the omni energy into a directional
channel).

The vendored phonon carries a local patch for a **Steam Audio 4.8.1 bug**: the complex
`ArrayMath::multiplyAccumulate` reads its accumulator with an *aligned* SSE load on its *unaligned*
code path. That access-violates on the odd ambisonic channels (the per-channel FFT stride is
`8 mod 16` bytes, because `numSpectrumSamples` is always odd), so any `numChannels > 1` reflection
effect crashes at channel 1. The fix is one line (`load`→`loadu`); see
[third_party/patches/](../third_party/patches/) and [third_party/README.md](../third_party/README.md).
Report it upstream and drop the patch once it lands.

The same per-triangle materials drive **both** occlusion (per-band transmission) and the
reflection bed (absorption/scattering), because both simulators share one committed `IPLScene`. A
per-triangle smoke test confirms a source behind a `concrete` triangle is occluded to ~0.015 while
one behind a high-transmission triangle passes at ~0.6.

The occlusion *amount* is separate from the material. Steam Audio's `IPLDirectEffectParams`
carries a **scalar `occlusion`** (how much of the direct path is blocked, a geometry/ray result)
*and* the **3-band `transmission`** (the material's spectral tilt of what leaks through). The
material supplies `transmission`; the ray query supplies `occlusion`.

## Geometry: what materials attach to

Materials live on the **virtual acoustic scene**: an `IPLStaticMesh` (vertices + triangle indices +
one material index per triangle) plus the material list. This is the geometry of the rendered
*virtual* environment, **not** the speaker layout ([layout-schema.md](./layout-schema.md) is
physical and stays separate).

**Coordinate frame.** The mesh, the source/listener positions Steam Audio
ray-traces against, and the ambisonic IR it returns are all in **room space** (right-handed,
meters, the same frame DBAP and the layout use; see [integration.md](./integration.md)). A binding
that pushes geometry from a Unity/Unreal level **must convert mesh vertices through the same
registration matrix** it already uses for source/listener positions. Skip that and reflections
arrive rotated/mirrored relative to the array, exactly the failure integration.md warns about for
direct sources. Triangle **winding** must follow Steam Audio's inside/outside convention. The
shoebox mode builds its mesh directly in room space.

Two authoring modes, and they **layer**:

1. **Shoebox room**: `bwa_scene_set_box(w, h, d)` + a material per face. The engine generates the
   12-triangle mesh in room space. Covers the common room-like space with no asset pipeline.
2. **Arbitrary mesh**: vertices/triangles/material-tokens from the content scene, via
   `bwa_scene_set_mesh_mat`.

The ray tracer sees both. The engine holds the box's walls as their own static mesh, beside the
one `bwa_scene_set_mesh_mat` sets, so a box plus a pillar is `bwa_scene_set_box` and
`bwa_scene_set_mesh_mat` in either order. Each call replaces only its own part, and each part is
its own phonon static mesh with its own BVH, so changing your mesh never rebuilds the walls.
`bwa_scene_clear_room` removes the room (the image-source room and the walls) and leaves your mesh.
The mesh clear (`bwa_scene_set_mesh_mat` with NULL arrays) removes your mesh and leaves the walls.

Mode 1 used to be implemented *as* mode 2: `bwa_scene_set_box` replaced the static mesh with the
box. A box plus a pillar then needed a hand-built merge, and two bindings got it wrong by never
setting the image-source room once other geometry existed. That is why the walls are now the
engine's.

You can still merge the walls into your own mesh, which is what Godot does so the walls follow
the `BwaRoomBox` node's transform:

1. `bwa_scene_set_ism_room(w, h, d, faces)` captures the shoebox for the image-source reflections
   only. It puts no walls in the ray-traced scene, and it works without the SDK.
2. `bwa_box_mesh(w, h, d, faces, ...)` returns the same box's 8 vertices, 12 inward-facing
   triangles and per-triangle materials. It is pure: no engine, no allocation.

Concatenate the box triangles with yours and pass them to ONE `bwa_scene_set_mesh_mat`. The walls
then exist once, in your mesh. Do not also call `bwa_scene_set_box`, or they exist twice. See
`BwaEngine::build_static_scene` in `bindings/godot/src/bwa_engine_node.cpp`.

`bwa_scene_set_ground(y, mat, pressure_release)` is the outdoor case: one horizontal mirror plane
instead of a box, and a large ground quad as the room's walls. It replaces any prior room, walls
included: there is one room at a time, whichever call set it. `bwa_scene_set_pressure_release`
flips the image-source polarity of chosen box faces. Contracts: [api.md](./api.md) → "Materials
and scene geometry".

Set geometry before `bwa_start` if you use the reflection bed. The runtime-swap rule is under
"Scene lifecycle" above.

## How materials drive the audio: the two paths

### Direct sound (per source): occlusion, not distance

The panner keeps owning **distance attenuation** (spatialization.md step 4 scales gains by
`user_gain · atten(|src − lis|)`), and per-voice DSP keeps owning **air absorption**.
Materials add only a per-source occlusion stage. The occlusion sim ray-traces with phonon's direct
simulation configured for **occlusion + transmission only**. The `distanceAttenuation` and
`airAbsorption` flags stay **off**, so distance is not counted twice and the level is identical
the instant you toggle occlusion on. Occlusion is **volumetric** (partial cover attenuates
smoothly, not as a binary shadow).

Occlusion applies to the **mono voice signal, upstream of panning**: a scalar occlusion gain plus
a 3-band transmission EQ on the pre-DBAP signal. It does **not** enter `dbap_gains` and does
**not** set the per-voice `dirty` flag. The per-speaker DBAP gain vector stays
position/listener-driven and constant-power, and the solve stays dirty-gated on geometry only.

What the sim publishes, per source at 30 Hz: it folds occlusion and transmission per band
(`raw[b] = occlusion + (1 − occlusion) · transmission[b]`), then splits that into a broadband
**level** (`max(raw)`) and a normalized 3-band **tilt** (`raw / max`), plus the directivity gain.
The handoff is a set of per-voice atomics in `rt.c` (`occ_handle`/`occ_val`/`occ_eq`/`occ_dir`),
gated by the audio thread's own generation. A publish for a recycled slot is dropped.

On the audio thread this is its **own** per-voice state, distinct from the DBAP `gcur→gtarget`
ramp. The occlusion gain and the three band gains ramp **per sample** (invariant 4). The engine derives the biquad
coefficient sets once per block from per-band filter prototypes precomputed at create
(`eq_proto`, rate-derived; this runs at 96 kHz too), and interpolates them across the block.
`bufferSwitch` never rebuilds filter prototypes. The result: a wall *muffles*, it doesn't just
attenuate.

### Source directivity (cheap, per source)

A source facing away from you is a strong perceptual cue. The shipped model is a **weighted
dipole** (phonon's `IPLDirectivity`):

- **`bwa_source_set_directivity(e, s, weight, power)`**: `weight` 0 = omni (off), 0.5 = cardioid,
  1 = figure-8; `power >= 1` sharpens the lobe.
- **`bwa_source_set_directivity_preset(e, s, pattern)`**: named sugar, `BWA_DIR_OMNI` /
  `BWA_DIR_CARDIOID` / `BWA_DIR_FIGURE8` (OMNI disables it).
- **`bwa_source_set_orientation(e, s, qx, qy, qz, qw)`**: the dipole axis is the source's forward
  (+z rotated by the quaternion), same room frame and handedness as the listener pose.

The sim evaluates the dipole gain from the source's orientation and the source→listener vector and
publishes it alongside the occlusion values. The audio thread ramps it on the same pre-pan mono
stage. Directivity needs no geometry and is independent of occlusion: a source can be directional
without being occluded. No panning cost.

### Reflections + reverb: a diffuse ambisonic bed

A dedicated sim thread (12 Hz) runs Steam Audio's **`IPLSimulator`** reflections against the scene
+ materials for a single listener-centric bed source. It produces a **single mixed ambisonic IR**
(early reflections *and* late reverb together; the public C API does **not** expose discrete
image sources). The audio thread runs the **`IPLReflectionEffect`** convolution against that IR,
which yields an ambisonic reflection signal. It then **decodes that signal to the bus channels with
an `IPLAmbisonicsDecodeEffect` in panning mode** (`binaural = false`), and sums it onto the bus.
That decode's `speakerLayout` is an **`IPL_SPEAKERLAYOUTTYPE_CUSTOM` layout** that
`steam_reflect.c` builds from the surveyed geometry: one direction per layout speaker, seen from
the layout's listening point. This bed does not use the engine's own AllRAD/EPAD bed decode.

Decoding an ambisonic field onto an **irregular** speaker array (a real CAVE survey, *not* a
uniform sphere) is the hard, non-unique direction. A naïve sampling/transpose or raw
pseudo-inverse gives uneven loudness and direction errors. Steam Audio's decoder handles the custom
layout with a sane decode law and the right SH channel-order/normalization convention. A literal
precomputed matrix is only an *optimization* of the same effect (skipping per-block effect
overhead). If you take it, it must reproduce phonon's SH convention **and** a proper
irregular-layout decode (for example, AllRAD / energy-preserving max-rE), or you get a
rotated/scaled bed.

Reflections carry **spaciousness and distance**, not primary localization, so the sweet-spot
argument that mandates DBAP for the direct sound is weak for the diffuse field. A fixed decode
across the 3×3 m roam is fine (the split in [spatialization.md](./spatialization.md)). A **lower
ambisonic order suffices** for a diffuse bed (`order` is 1 or 2, default 1; the direct binaural
monitor uses 3rd). That keeps the reflection channel count and the convolution cheap. The hybrid
reverb split described above bounds the convolution cost itself: the convolution runs against a
short early IR, and the long tail is a cheap parametric reverb that shares the same ambisonic→bus
decode (`reverb_estimator` / `hybrid_reverb_estimator` in the SDK).

## Threading and RT-safety

Simulation (ray tracing) is expensive and never runs on the audio thread (invariant 1). It runs on
dedicated **simulation threads**, and they are *not* the `bwa_*` control thread.

- **Control thread** (`bwa_*`, single producer of the command ring; invariant 2): owns material
  minting, scene setup, source create/destroy, and the per-source feature toggles. It stays the
  **only** producer of the command ring.
- **Simulation threads** (below-normal priority, so they never preempt the audio callback):
  **occlusion at 30 Hz** (`SIM_HZ`, `steam_scene.c`), **reflections at 12 Hz** (`REFL_HZ`,
  `steam_reflect.c`; reverb changes slowly, so it's cheaper than occlusion), **pathing at 10 Hz**
  (`PATH_HZ`, `steam_path.c`). None of them touch the command/event rings or any control-owned
  allocation state (that would make them a second ring producer and break the SPSC scheme). Their
  inputs come through dedicated single-writer publications:
  - **listener pose** via the existing pose seqlock, correct for both `feedListener` and
    internal tracking (with a tracker connected the live pose is audio-thread-owned; the seqlock is
    how everyone else reads it). They must **not** read `Listener.*_active`.
  - **source positions/features** from a control-thread-fed locked shadow, **not** the audio
    thread's `Voice.pos_active`. Each tick the sim snapshots the shadow and pushes
    `iplSourceSetInputs` per source + `iplSimulatorSetSharedInputs` for the listener.
- **Audio thread**: applies only the per-block effects (below). The engine allocates all effect/context objects, the
  decode effect, and every FFT/convolution scratch **at `bwa_start`**, never in
  the callback.
- **`bwa_desc.embree`** runs the ray-tracing sims on Intel Embree: opt-in, with a graceful
  fallback to the default tracer. Details in [api.md](./api.md).

**The reflection convolution is the feature's CPU cost center on the audio thread, not "cheap."**
`iplReflectionEffectApply` is a **partitioned (FFT) convolution**
(`IPL_REFLECTIONEFFECTTYPE_CONVOLUTION` on CPU for the early part; TrueAudio Next is GPU and out
of scope) of the source against an `(order+1)²`-channel ambisonic IR, every block. A 1–2 s IR at
48 kHz over a 512–1024-sample block is ~48k–96k taps × channels per reflection stream. Budget it
against the ASIO block deadline. The decisive cost-control choice: the bed is **a single shared
listener-centric instance** (one immortal bed `IPLSource` co-located with the listener), so the
convolution is **one** instance regardless of source count. The engine does not build per-source reflection
streams. Each would add a convolution. This call is the same one
[internal-types.md](./internal-types.md) already flags ("its real-time safety is not assumed"):
`iplReflectionEffectApply`/`iplAmbisonicsDecodeEffectApply` run per block, so the
allocation-free verification gate applies to them. Do not add anything to the tap that hasn't
cleared it.

**Fixed-at-create, not live knobs.** The engine creates `IPLReflectionEffect` with a fixed `irSize` and
`numChannels = (order+1)²`, and the simulator's reflection channel count **must match the
effect's** (a mismatch is a hard crash). So **IR length, ambisonic order, and the ray/bounce
budget are load-time configuration**. `bwa_reflections_config` is callable only between
`bwa_create` and `bwa_start`. Changing any of them means `bwa_stop`/`bwa_start`. The one live
control is the wet gain: `bwa_set_reverb_gain` (an atomic the audio-thread tap reads). Per
block, only `IPLReflectionEffectParams.numChannels` may be *reduced* (≤ created) to shed CPU;
nothing is resized.

**The IR handoff is a params publish, never a per-block copy.** An ambisonic IR is multi-megabyte
(for example, 2nd order × 2 s × 48 kHz ≈ 9 × 96000 floats ≈ 3.4 MB), far too large to copy in
`bufferSwitch`. The IR lives in simulator/source-owned memory. The sim thread runs the simulation,
retrieves the `IPLReflectionEffectParams` (IR pointer + `numChannels` + `irSize`) via
`iplSourceGetOutputs`, and publishes that small POD through a **seqlock** (`steam_reflect.c`). The
audio-thread tap reads it consistently or keeps the previous block's params. The sim thread is the
sole writer; the tap is the sole reader and the sole consumer of the IR (apply mutates the IR's
read state). Ownership solves lifetime, not a pool: `params.ir` aliases interior memory of
the immortal bed `IPLSource`. The engine creates that source once and releases it only at destroy,
after the audio thread has joined, so there is no use-after-free window.

**Per-source results are generation-keyed.** The engine keys occlusion/directivity publishes by the
full generation-counted `bwa_source` handle, and **drops them on a generation mismatch** at consume
time (just as `voice_for` drops stale commands). A slot destroyed and recycled between simulation
and consumption can't apply stale values to a different sound. This path is **decoupled from
`CMD_COMMIT` frame coherence**. Occlusion/reflection energy is diffuse and low-rate, and the ramps
hide the sub-frame skew, so it does not need the listener/source atomicity the direct DBAP pan
requires (where a torn snapshot *is* audible).

**No clicks on low-rate updates.** The occlusion gain and the band gains ramp **per sample**
(invariant 4). The engine rebuilds the filter coefficients once per block (above).
The IR transition is phonon's own: one persistent `IPLReflectionEffect`, with only `params->ir`
updated per publish, and the library cross-fades in place.

## The monitor and reflections

To keep the bus seam, reflections go **ambisonic → speaker decode → bus**. The binaural monitor
then re-encodes those bus channels back to ambisonics for its stereo decode, like any other bus
content. That is a deliberate double ambisonic round-trip (low-order reflection ambi → the
irregular speaker bus → 3rd-order monitor ambi → stereo). Its cost and directionality loss buy the "both consumers
audition the identical bus" guarantee. **Do not** short-circuit the monitor by feeding it the pre-decode
reflection ambisonics directly. That would create a second, bus-bypassing binaural
consumer and desync the array-versus-monitor reflection content.

## Geometric default, perceptual option

Everything above is the **geometric** path (materials + scene → ray-traced reflections), and it
is the **default**. For content with no usable mesh (abstract or musical), the *perceptual*
school (IRCAM Spat) drives a parametric reverb from listener-tested knobs instead of geometry:
presence, warmth / brillance, room presence, reverberance, envelopment. The hybrid reverb's FDN
late tail already exposes what such a mapping targets, so a perceptual mode is a control mapping
(**no new DSP**), same bus, mutually exclusive with geometry *per source*. **Not implemented.**

## The API surface

The material and reflection calls are **additive**: an engine with no scene renders exactly as if
materials didn't exist. [api.md](./api.md) documents the full surface with per-call threading semantics
("Materials and scene geometry", "Occlusion and directivity", "Reflection
bed"). Signatures live in [include/bw_audio.h](../include/bw_audio.h).

One design boundary worth stating here: **there is no scene-file loader** (`bwa_scene_load` does
not exist). A binding pushes room-space geometry and materials through the setters at load time.
The game owns the scene ([integration.md](./integration.md)). A standalone scene JSON, and the
perceptual reverb mode above, are both future work.

## CPU budget and tuning knobs

Reflections are the cost center. Every sizing knob is baked at `bwa_start` (it fixes effect/IR
allocation sizes; see "Fixed-at-create" above). The wet gain is the one live control.

| Knob                       | Effect                                          | Default       | When set |
|----------------------------|-------------------------------------------------|---------------|----------|
| hybrid reverb (early IR + FDN tail) | **the** cost control - convolve a short early IR, not a long one | always on | compile-time (`REFL_TYPE`) |
| `ir_seconds`               | reverb tail / IR length                         | 1.0 (~0.5..2.0) | baked at `bwa_start` |
| `order`                    | bed directionality vs channel count / IR width  | 1 (max 2)     | baked at `bwa_start` |
| `num_rays`                 | reflection accuracy vs ray-trace cost (off-thread) | 4096       | baked at `bwa_start` |
| `num_bounces`              | bounce depth (off-thread)                       | 16            | baked at `bwa_start` |
| wet level                  | reverb level summed onto the bus                | 1.0           | **live** (`bwa_set_reverb_gain`) |
| sim update rate            | reflection responsiveness vs CPU (off-thread)   | 12 Hz         | compile-time (`REFL_HZ`) |

Two multiplicative cost controls: **hybrid reverb** keeps each convolution short (early IR only;
the long tail is a cheap recursive reverb), and the **single shared listener-centric bed** bounds
it to one convolution regardless of source count.

## Limitations

By design this path does **not** do a few things, and they cluster by cause:

- **Fixed at effect-create.** phonon bakes an `IPLReflectionEffect`'s IR length and ambisonic order
  at create, so **runtime order/IR-length changes**, **full-length-IR convolution** (the bed always
  runs hybrid), and **GPU / TrueAudio Next convolution** are `bwa_stop`/`bwa_start`-class or out of
  scope: not live knobs (see "Fixed-at-create, not live knobs" above).
- **The mixed IR hides the image sources.** phonon's public API returns one mixed ambisonic IR, so
  **per-image-source DBAP early reflections** can't be pulled out of it. That per-source parallax is
  exactly what the [ISM path](./spatialization.md) renders instead.

One more is simply future work: the
**perceptual reverb mode** (above). Doppler and air absorption are phonon-free per-voice DSP
([api.md](./api.md)), not part of this path at all. See [api.md](./api.md)'s "Feature overview"
for status across the engine.

## Baked reflections (`bwa_reflections_desc.bake`)

`bwa_reflections_desc.bake` precomputes the listener-centric reverb at a grid of probes covering the listening
zone (`steam_reflect.c` `do_bake`, gated `BWA_HAVE_STEAMAUDIO`). The reflection sim thread then *looks
up* the reverb at the listener each tick instead of ray-tracing it. The ray-trace runs once, offline,
at `bwa_start`, and can afford more rays/bounces than real time. The reverb still renders through the
same hybrid effect + speaker decode, so it stays **directional**. The `bake` test confirms the +X-near
listener gets +X-biased reverb out of baked data (ratio ≈ 1.4, versus ~1.0 for an omni bed).

Two things must be right:

- **Probe placement.** `UNIFORMFLOOR` generation is sensitive to floor-mesh winding (it finds no floor
  in a box whose floor faces down). Place probes manually with one `CENTROID` call per grid point.
  But phonon's `generateCentroidProbe` reads the probe **center from the transform's translation
  column** and the influence **radius from the basis-column lengths (min/2)** (it treats the matrix
  as an OBB center+basis, NOT the documented unit-cube→box mapping). So the translation must be the
  grid point itself (not a corner), and a box edge of `2*spacing` gives `radius == spacing`, so the
  probes' influence spheres overlap.
- **Influencing probes.** `SimulationManager::lookupBakedReflections` only fills the reverb for sources
  whose listener has **influencing probes** (`getInfluencingProbes` → `validSimulationData`). Get the
  transform wrong and the probes land outside their own influence radius of the listener: no
  influencing probe → the lookup is silently skipped and the reverb stays zero.

The CPU win for *this* installation is marginal (the real-time ray-trace already runs off the audio
thread with Tracy headroom), but baking enables much higher bake-time quality and is the right
default for a static room.

## Sound pathing (`bwa_desc.enable_pathing`)

`IPL_SIMULATIONFLAGS_PATHING` + `iplPathBakerBake` + `IPLSimulationInputs.pathingProbes` route sound
around occluders / through portals over the same probe network baking uses (`steam_path.c`,
with-SDK, opt in with `bwa_desc.enable_pathing` at `bwa_create`):

- **Bake (Stage 1, `steam_path_create`).** A probe grid spans the layout (+margin) at mean speaker
  height. It uses the SAME OBB-transform convention learned for reflections (center in the translation
  column, radius from the basis lengths; see above). `iplPathBakerBake` writes the probe-to-probe
  visibility graph. Set the pathing sim's `IPLSimulationSettings.maxOrder` to the path order. If you
  don't, the path field is silently capped to order-0 (omni, no direction). The `path` test proves a
  route bends around a wall AND that the recovered shCoeffs point the right way (−X toward the
  source, +Z out the opening).
- **Render (Stage 2).** A 10 Hz sim thread runs pathing per opted-in source and publishes each one's
  `IPLPathEffectParams.shCoeffs` (+ the normalized bending-loss `eqCoeffs`, below) to rt.c via
  `rt_set_pathing` (handle-gated, double-buffered). In the mixer, a pathing voice SH-encodes its
  UN-occluded signal (`accum[k] += s·shCoeffs[k]`; the indirect path goes around the occluder, so
  the direct-path occlusion must NOT apply to it) into a shared ambisonic accumulator, ramped per
  sample (invariant 4). After the voice loop the `path` tap decodes that accumulator to the speaker
  bus through phonon's own `iplAmbisonicsDecodeEffect`, so phonon's ACN/N3D convention is
  consistent encode-to-decode, no hand-rolled normalization. The `rt` test verifies the encode
  lands exactly on `s·shCoeffs`; the decode is the same call the (tested) reflection bed uses.

Opt sources in with `bwa_source_set_pathing`. The **bending-loss EQ (`eqCoeffs[3]`) is rendered
too.** phonon splits a path's response two ways (`path_simulator.cpp`): `shCoeffs` carry the
direction *and* level (each path is SH-projected weighted by its distance attenuation), while
`eqCoeffs` carry the frequency-dependent *deviation* (bending) loss. To add the color without
disturbing the level, the sim normalizes `eqCoeffs` to a pure tilt (loudest band = 1, floored at
phonon's `kMaxEQGain` (0.0625)), exactly phonon's `normalizeEQ` mode. It publishes that tilt beside
the shCoeffs (`rt_set_pathing`, same handle-gated double buffer). The mixer applies that tilt as the
same low-shelf/peak/high-shelf biquad cascade the occlusion EQ uses, to the **un-occluded** `s_raw`
*before* the SH-encode. That is precisely phonon's own `path_effect.cpp` render order (EQ the mono
signal, then scale each SH channel). It's ramped per sample (invariant 4) and bypassed while flat, so a
path with no occluder to bend around costs nothing and is byte-identical to the pre-EQ render. The
`rt` test asserts a non-flat tilt colors the encoded field (a DC source through `{0.5,1,1}` lands
the accumulator at `0.5·shCoeffs`, the RBJ low-shelf DC gain). Pathing only does anything where the
scene has real occluders to bend sound around. Judge it by ear at the rig.

## The real room

Materials simulate the *virtual* scene. The physical CAVE also reflects sound off its real walls,
and those reflections are not under engine control. For the simulated acoustics to read correctly,
**acoustically treat the physical room (make it absorptive)** so the rendered virtual
reflections dominate. That is a deployment requirement.
