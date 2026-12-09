# Internal types and helper contracts

These types are **internal** to `src/`: they are *not* part of the public ABI
and must **not** go in [`include/bw_audio.h`](../include/bw_audio.h).

The field names below carry the engine's domain vocabulary; [glossary.md](./glossary.md)
defines those terms in one line each.

This file pins the protocol fields that [`concurrency.md`](./concurrency.md)
reasons about and summarizes the per-subsystem field groups around them. It
tracks the *shape* of the structs, not every field; the full definitions live in
[`src/core/rt.c`](../src/core/rt.c). When a detail matters, read the struct.

The thread-ownership rules from [`concurrency.md`](./concurrency.md) apply: the
**audio thread** owns the DSP state (`Voice`, the bus, `Listener.*_active`);
the **control thread** owns handle allocation, the free-lists, generation
tables, and asset (`SoundSlot`) memory.

## Handles

`bwa_source` / `bwa_sound` are `uint32_t = (index | generation<<16)`: the
`BWA_H_IDX` / `BWA_H_GEN` / `BWA_MK_H` macros in [`src/core/rt.h`](../src/core/rt.h). Index
and generation are each 16-bit, so the voice and sound tables are each ≤ 65536
slots and generations wrap at 2¹⁶. The wrap is safe: a stale handle only has to
differ from the *current* occupant of the slot.

The real ceiling is lower. `rt_create` refuses a voice table plus a sound table larger
than `EVT_CAP` (1024 slots, `rt.c`). The voice table counts the fade reserve below, so the
requested pool plus 8 plus the sound cap must fit in 1024. The bound keeps the ownership acks
from overflowing the event ring.

`rt_create` adds `BWA_FADE_RESERVE` (8) physical voice slots beyond the requested
pool, kept free so a stolen voice can fade out on its own slot (see
concurrency.md).

## DSP state (audio thread owns)

`Voice` (rt.c) is large: well over 100 fields once every feature's state is counted.
The protocol core, the fields the concurrency doc's snapshot logic manipulates:

```c
typedef struct {
    /* identity / lifecycle */
    uint16_t gen;                  /* generation of the handle currently in this slot */
    bool     active;               /* slot in use (created, not destroyed) */
    bool     playing;              /* currently advancing a sound */
    bool     loop;
    bool     dirty;                /* gains need recompute (pos/gain/listener changed) */

    /* playback */
    const SoundData* sound;        /* NULL when idle; set by CMD_PLAY, cleared on retire/stop/destroy */
    uint32_t cursor;               /* sample cursor into sound->pcm (in-memory sounds) */

    /* spatialization */
    float    pos_pending[3];       /* room space; written by CMD_SET_POS */
    float    pos_active[3];        /* promoted on CMD_COMMIT; filed into dop_hist there */
    float    pos_play[3];          /* where THIS BLOCK renders the source (voice_play_pos): pos_active,
                                      or for a glide voice dop_hist at the placement time */
    bool     glide;                /* bwa_source_set_glide: the commits are a motion (default off) */
    float    gain_user;            /* linear, from CMD_SET_GAIN (default 1.0) */
    float    gtarget[BWA_CHANNELS]; /* panner solve output (per-speaker target gains) */
    float    gcur[BWA_CHANNELS];    /* ramp state; mix_voice interpolates gcur -> gtarget */

    /* ... the per-feature groups below ... */
} Voice;
```

`BWA_CHANNELS` is defined in [`src/sink/sink.h`](../src/sink/sink.h) as an alias of the
public `BWA_MAX_CHANNELS` (64), and is the **capacity**, not the count. Every `[BWA_CHANNELS]` array in these structs (gain
vectors, the bed decode matrix, the meters) is sized to that capacity, but only
the first `RtCore.channels` entries are used. `channels` is the loaded layout's
speaker count (`Layout.count`, 4..`BWA_CHANNELS`; `BWA_DEFAULT_GRID` for the default grid).
The default grid's count is not the capacity: never use one where you mean the other. `bwa_create`
resolves it *before* `rt_create`, and it stays fixed for the engine's lifetime. It is
what `bwa_get_channel_count` reports. Loops over the bus must use `channels`, never
`BWA_CHANNELS`: the tail entries belong to no speaker.

The rest of the struct is per-subsystem DSP state, one group per feature. All of
it is audio-thread-only (ramp state, filter histories), which is why it lives
*inside* `Voice`:

- **scheduling / streaming**: `oneshot` (self-recycling voice),
  `stream_pos` (absolute position into a stream's ring),
  `start_sample` (dsp-sample for a scheduled `bwa_source_play_at`),
  `stop_at`/`stop_sched` (a scheduled click-free stop, `bwa_source_stop_at`;
  `rt_render` fires the one-block fade once the block reaches `stop_at`),
  `queue`/`queue_loop`/`queue_head`/`queue_len` (the gapless chain FIFO, depth `BWA_QUEUE`;
  entries are resolved `SoundData*` like `sound`, so `CMD_SOUND_RETIRE` NULL-tombstones any
  it frees; `mix_voice` pops the next valid entry at a non-looping end instead of stopping).
- **play region**: `loop_beg`/`loop_end`, 0/0 = whole clip. `bwa_source_play_loop` sets
  it at play time and `bwa_source_set_region` sets it later. Both resolve against the asset
  the same way, at `CMD_PLAY` and `CMD_SET_REGION`. At `loop_end` a looping voice hands
  `cursor` to `loop_wrap`, which folds the overshoot by modulo and posts `EVT_VOICE_LOOPED`
  per wrap. A non-looping voice ends there. `mix_voice` and both `mix_bed` renderers share
  that helper, so both mixers answer one `bwa_source_set_region` the same way.
- **direct output-channel route**: `out_ch_on` / `out_ch` (`bwa_source_set_channel`). The enable
  is a separate byte so the voice-create memset leaves routing off, which a signed index whose zero
  meant "channel 0" would not. `compute_gains` installs a one-hot vector instead of the panner's
  solve, and `mix_voice` suppresses its per-sample spatial and propagation stages to match.
- **onset envelope**: `no_onset` (sticky opt-out, `bwa_source_set_onset_ramp`; stored inverted so
  the create memset leaves the envelope on), `onset_first` (set by every `CMD_PLAY`, cleared by
  the first `mix_voice` or `mix_bed` call that renders the play, which starts every ramp at its target and
  decides whether the envelope runs), `stop_late` (that block's stop came from a `stop_at` strictly
  after the start sample: a short play, not a cancel) and `onset_k` (envelope position in output samples;
  `>= RtCore.onset_len` means done or skipped). `RtCore.onset_env` is the raised-cosine table,
  built once at `rt_create`.
- **dual-band panning**: `gtarget_lo` / `gcur_lo` (amplitude-normalized LF
  gain set), `xover_lp` (crossover one-pole state), `dual_mix` (0↔1 A/B
  crossfade factor).
- **bed band splits**: `re_lp[16]` (the built-in max-rE split's one-pole per SH channel) and,
  for an imported two-band decoder, `imp_lz1[16]` / `imp_lz2[16]` / `imp_ap[16]` (the AmbDec /
  OpenAL Soft splitter: two low-pass stages and a first-order allpass per SH channel). Kept
  apart so the two splits never share a filter, and all four reset on every play, so a replayed
  slot does not ring the previous bed into the new one.
- **occlusion / directivity**: `occ_cur`, `dir_cur` ramp state plus the
  3-band transmission-EQ biquad state `eq`, a `VoiceEq` (`g_cur`, `co`, DF-I
  histories, `engaged`). The published *targets* live in `RtCore`'s atomic arrays,
  not here (see below).
- **reflection send**: `refl_send`, `refl_dist`, `refl_gain`, `refl_g_cur`
  (ramped effective send gain).
- **pathing**: `path_on`, `path_sh_cur` (ramped SH coefficients), and a
  second `VoiceEq` for the bending-loss tilt (`path_eq`).
- **propagation**: `air_on` / `air_a_cur` / `air_y1` (air-absorption
  low-pass), `dop_on` / `dop_init` / `dop_delay` / `dop_dtgt` / `dop_w`
  (Doppler fractional-delay line), `dop_hist` / `dop_cold` (the voice's
  committed position at each of the playout clock's snapshots, kept for
  every active voice: the Doppler target and a glide voice's `pos_play`
  both read them),
  `spread` (source angular width).
- **pause / seek**: `paused`, `pause_g` (the ramped gate), `stopping`
  (fade-out for stop/steal; a stop landing on a non-oneshot voice posts
  `EVT_VOICE_DONE`, a steal posts `EVT_VOICE_ENDED`), `seek_pending` / `seek_pos`.

## Listener (audio thread owns active; control writes via ring)

```c
typedef struct {
    float p_pending[3], q_pending[4];   /* written by CMD_SET_LISTENER */
    float p_active[3],  q_active[4];    /* promoted on CMD_COMMIT */
    float   ex_pending[BWA_EXTRA_LIS][3], ex_active[BWA_EXTRA_LIS][3];   /* extra listeners */
    uint8_t nex_pending, nex_active;    /* how many extra listeners are set */
} Listener;
```

The position drives the panners. The extra listeners feed the compromise solve
(`bwa_set_extra_listeners`). The quaternion drives the binaural monitor and CAP,
and the reflection/pathing taps receive it too. With a tracker connected,
`rt_render` overwrites the active fields from the tracker's seqlock each block.

## Sound (control thread owns; audio thread only reads via const*)

A sound is two structs: the **payload** ([`src/core/sound.h`](../src/core/sound.h)) and
the **lifecycle wrapper** (rt.c; the sound table is a `SoundSlot[]`):

```c
/* sound.h - the payload */
typedef struct {
    float*   pcm;            /* frames * channels interleaved; NULL when empty or streaming */
    uint32_t frames;
    uint32_t sample_rate;
    uint16_t channels;       /* 1 = mono point source; 4/9/16 = ambisonic bed */
    uint16_t order;          /* ambisonic order (0 for mono; 1/2/3 for a bed: a mixed set's HIGHEST) */
    uint8_t  chset;          /* channel set (spatial/ambiset.h AMBI_SET_*): 0 = full; a mixed-order
                              * FuMa bed sits in the (order+1)^2 slots, zeros where its set has none */
    struct Stream* stream;   /* non-NULL = streamed from disk (mono; see stream.h) */
} SoundData;

/* rt.c - the lifecycle wrapper */
typedef struct {
    SoundData data;
    uint16_t  gen;           /* generation for the sound handle */
    uint8_t   inuse;
    uint8_t   retiring;      /* unload requested; awaiting EVT_SOUND_RETIRED before free */
    uint8_t   pending;       /* reserved for an async load: live handle, empty data, no bind may use it */
} SoundSlot;
```

Notes:

- `channels` does double duty: 1 is a mono point source, 4/9/16 is an AmbiX
  ambisonic bed (played by `mix_bed`, not the panner).
- Loads **resample to the engine rate at load time** (windowed-sinc in
  sound.c). Streams do not: a stream whose rate differs from the engine rate is
  rejected at open.
- The audio thread resolves a handle to `const SoundData*` via `sound_for`; the
  control thread resolves to the `SoundSlot` via `sound_slot_ctrl`.

## Layout (loaded once from `cave_layout.json`; read-only on the audio thread)

See [`layout-schema.md`](./layout-schema.md) for the file format. Replaceable
while the audio thread is stopped (`rt_set_layout`). Its `count` is the engine's
channel count. The loader accepts 4..`BWA_CHANNELS` speakers whose indices form a
complete `0..count-1` permutation. A layout with fewer than `BWA_CHANNELS` speakers
leaves the tail `speakers[]` entries unused (harmless: `count` gates every consumer).
Abridged from [`src/core/layout.h`](../src/core/layout.h) (the SPCAP defaults, the tracked
room-EQ grid, the directivity model and the imported bed decoders are left out). The last of
those, `BedImport bed`, holds up to `BWA_BED_DEC_MAX` (9, one per channel set: three full
orders and six mixed sets) `BedDecoder`s, each a channel set, the order it was designed for, an
`hf[speaker][16]` matrix and a derived `dlf = LF - HF` (zero for a single-band one). Pick one
through `layout_bed_decoder_for(&L->bed, set, order, &exact)`: a bed's own set and order, else
the lowest full order above, else the highest below, with `exact` saying whether the pick was a
match. At 64 speakers a `Layout` is about 252 KiB (257,988 bytes), 72 KiB of it the decoders
(8.0 KiB each): it is never a stack local.

```c
typedef struct { float fc, gain_db, q; } RoomEqSection;   /* cut-only by schema */

typedef struct {
    float    pos[3];               /* room space, right-handed, meters (the as-built) */
    float    aim[3];               /* unit acoustic axis (`aim`, else toward ref) */
    float    gain_lin;             /* per-speaker level trim (linear) */
    uint32_t delay_samples;        /* per-speaker arrival-time alignment */
    uint16_t eq_len;               /* correction-FIR length (0 = none) */
    float    eq[BWA_EQ_TAPS];       /* 512 taps max; minimum-phase speaker correction */
    uint8_t  room_eq_count;        /* LF modal cuts (seated installs; bypassed off the measurement point) */
    RoomEqSection room_eq[BWA_ROOM_EQ_MAX];   /* 8 sections max */
    uint8_t  has_plan;             /* the record carries plan_position (tools only; the engine never reads these) */
    float    plan_pos[3], plan_aim[3];   /* read through layout_plan_pos / layout_plan_aim */
} Speaker;

typedef struct {
    Speaker  speakers[BWA_CHANNELS];   /* capacity; only `count` are real */
    uint32_t count;                /* 4..BWA_CHANNELS - and it IS the engine's channel count */
    float    ref[3];               /* nominal listening point: `listening_point_m`, else the array centroid */
    float    rolloff_r;            /* DBAP spatial blur (meters) */
    /* distance attenuation: atten = clamp((ref/max(d,ref))^rolloff, min_lin, 1) */
    float    atten_ref_m, atten_rolloff, atten_min_lin;
    uint32_t max_delay_samples;    /* max over speakers; sizes the delay lines */
    uint8_t  has_room_eq_point;    /* `room_eq_point_m` present: where the room_eq cuts were measured */
    float    room_eq_point[3];     /* the static room_eq bypass measures from here, else from ref */
    uint8_t  eq_source;            /* LAYOUT_EQ_UNKNOWN / _SPEAKER / _ROOM, from `eq_source` */
} Layout;
```

## Engine (the opaque `bwa_engine`)

The engine state sits at two levels.

**`RtCore`** (rt.c, opaque behind [`src/core/rt.h`](../src/core/rt.h)) is the real-time
core: the two rings, the voice table + `Listener`, the `Layout` + `Aligner`, and
the control-side allocation state (`gen` / `inuse` / `priority` / `group` /
`stealing` / free-lists, plus the `SoundSlot` table). The whole `bwa_*` API
forwards to it. `group` is a mirror, not the truth: the voice owns its own mix
group, and this copy exists so `rt_group_stop` can find the held plays of
sources in that group. See [`concurrency.md`](./concurrency.md).

**`bwa_engine`** (engine.c) is the ABI-facing shell around it:

```c
struct bwa_engine {                /* abridged; see engine.c */
    bwa_desc    cfg;
    bwa_profile   profile;
    RtCore*     rt;              /* rings + voice/sound tables + mixer */
    Monitor*    monitor;         /* headphone profiles: speaker bus -> stereo decode */
    Layout      layout;          /* effective geometry; layout.count IS the channel count */
    bwa_sink*     sink;            /* primary device (cave: layout.count ch / binaural: 2 ch) */
    bwa_sink*     sink_mon;        /* both: the monitor (2-ch) device */
    float*      scratch26;       /* binaural/cave_sim: array render before the monitor decode */
    float*      mon_buf[2];      /* both: stereo double-buffer, array -> monitor thread */
    NatNet*     tracker;         /* internal tracking (bwa_tracker_connect); NULL otherwise */
    SteamMonitor* steam;         /* production HRTF decode; NULL = simple-pan fallback */
    SteamScene* scene;  SteamReflect* reflect;  SteamPath* path;
    /* + material table, per-source position mirror, error buffer */
};
```

There is no bus field in either struct. The bus is a `float* bus` **argument**
to `rt_render`. Whichever sink render callback is running supplies it per block:
the device's own buffer for `cave` and `cave_both`, `scratch26` for `binaural` and
`cave_sim`. (`scratch26` is
allocated at the `BWA_CHANNELS` capacity; `rt_render` fills only `channels` of it.)

### Also lives in RtCore

Subsystem state parked in `RtCore` (the struct definition in rt.c is the
reference):

- **panner caches**: `SpcapState` / `VbapState`, self-invalidated via
  `layout_gen`; the `panner` / `dual_band` atomics.
- **channel count**: `channels` (the layout's speaker count; set at `rt_create`),
  the width every bus loop, decode matrix, and meter array actually runs to.
- **bed decode**: the `bed_decode[BWA_CHANNELS][BWA_AMBI_CH]` matrix (built for the
  first `channels` rows) + `bed_decoder` selector (rt-internal numbering: 1 = AllRAD, 2 = EPAD,
  3 = the layout's imported `bed_decode`; 0 is the sampling fallback a bare rt core uses and is
  not selectable through the public ABI). Under 3, `bed_decode` holds a copy of the HF matrix
  of the full decoder a 3rd-order bed gets, `imp_on` says the import is live, `imp_ac[]` /
  `imp_lc[]` hold each imported decoder's splitter coefficients at its own crossover, and
  `imp_pick[set][order]` / `imp_exact[set][order]` tabulate `layout_bed_decoder_for` at load,
  so `mix_bed` does a lookup and `rt_bed_decoder_pick` (the engine's mismatch notice) reads the
  same table. `mix_bed` reads the imported matrices straight out of `layout.bed`.
- **limiter**: `lim_on` / `lim_ceiling` atomics, the `lim_gain` envelope,
  rate-derived attack/release coefficients.
- **pathing publish**: the `PathPub` double buffer + `path_idx` flip atomics,
  the `path_accum` ambisonic scratch, the path tap pointer.
- **pose**: the `tracker` (`const PoseSlot*`, [`src/tracking/pose.h`](../src/tracking/pose.h))
  and the `readback` `PoseSlot` the audio thread publishes each block.
- **streaming**: the `StreamSet` (background thread + ring pool) and the
  per-block `stream_scratch`.
- **occlusion publish**: the `occ_handle` / `occ_val` / `occ_eq` / `occ_dir`
  atomic arrays (parallel to `voices`, outside `Voice` so a voice-create memset
  can't race a publish).
- **readback / meters**: `play_pub` (per-slot playing state), `chan_peak`
  (per-channel output peaks), `dsp_now` (the published dsp clock).
- **misc DSP**: the reflection `aux` scratch, the `dop_ring` Doppler pool,
  the test-signal state, the `eq_proto` biquad prototypes.

## Helper signatures (implemented in `src/`)

Everything marked *(audio)* runs on the audio thread and must not allocate, lock,
make a syscall, or do I/O; see [`concurrency.md`](./concurrency.md).

```c
/* rings (rt.c; static) */
bool cmd_push (CmdRing* r, const Cmd* c);      /* control thread */
bool evt_push (EvtRing* r, const Evt* e);      /* (audio) */
void drain_commands(RtCore* c);                /* (audio) */
void drain_events  (RtCore* c);                /* control; called from rt_commit */

/* lookups (rt.c; static) */
Voice*           voice_for(RtCore* c, uint32_t handle);   /* (audio) */
const SoundData* sound_for(RtCore* c, uint32_t handle);   /* (audio) */

/* dsp (all audio thread, all real-time safe) */
void dbap_gains(const float src[3], const float lis[3], const Layout* L,
                float user_gain, float* out);              /* dbap.h; writes L->count gains */
void mix_voice(RtCore* c, Voice* v, uint16_t idx, float* bus,
               uint32_t n, uint32_t start, float* aux);    /* rt.c: mono point sources */
void mix_bed  (RtCore* c, Voice* v, uint16_t idx, float* bus,
               uint32_t n, uint32_t start);                /* rt.c: ambisonic beds */
void align_process(Aligner* a, float* bus, uint32_t nframes);  /* align.h; in place, planar */
```

In `mix_voice`, `idx` is the voice's slot index (for the handle-gated
publishes), `start` the scheduled-start offset within the block, and `aux` the
reflection aux-send buffer. `align_process` takes the `Aligner`, not the engine.

Two things that are *not* helpers here:

- **The headphone decode** is a sink render callback in engine.c
  (`render_binaural` → `arraysim_apply` in `cave_sim` → `monitor_process` /
  `steam_monitor_process`, with the `binaural` profile's direct SH field and point
  taps read via `rt_direct_ambi` / `rt_direct_voices` on the same thread), not a bus
  tap. The engine creates the Steam scene at `bwa_create` and the HRTF monitor at
  `bwa_start`; the decode runs inside the sink render callback.
- **Device output** goes through the `bwa_sink` abstraction
  ([`src/sink/sink.h`](../src/sink/sink.h)), whose render callback fills the device's
  planar buffers directly.
