# Concurrency and real-time model

The spine of the engine is two SPSC rings and a voice table. A hard split
separates the control thread from the audio thread. That spine lives in
[`src/core/rt.c`](../src/core/rt.c) / [`src/core/rt.h`](../src/core/rt.h).
The `Voice`, `SoundData`, `Layout`, `Listener`, and `RtCore` structs are documented in
[`internal-types.md`](./internal-types.md).

This doc owns the threading and lifetime vocabulary: SPSC ring, commit snapshot, generation
handle, retire-ack, seqlock. [glossary.md](./glossary.md) deliberately does not repeat any of
it. It sends you here instead. Go the other way for the spatial-audio terms.

## Threads

Two threads carry the core:

- **Control thread**: whatever calls the `bwa_*` API (the engine main thread).
  Owns handle allocation, the slot free-lists, generation tables, and asset
  memory. Does all file decode, malloc/free, file I/O, and logging.
- **Audio thread**: whichever thread the sink renders on *is* this thread: the
  ASIO driver's `bufferSwitch` callback, the WASAPI, JACK, ALSA or AAudio render
  thread, the CoreAudio IOProc, the browser's AudioWorklet `process()`, or the null sink's pacing
  thread. It calls `rt_render`, which owns all DSP state: the voice table, the
  speaker bus, per-voice gains, the listener active fields. It never allocates,
  locks, blocks, or does I/O.

With the MANUAL sink there is no audio thread. You call `bwa_render_block` yourself,
so `rt_render` runs on your control thread, between your other `bwa_*` calls. The
rings still carry every command, so the same code paths run either way.

`cave_both` adds a third thread: the monitor device's own callback. It never calls
`rt_render`. The array's audio thread decodes the monitor mix into one of two stereo
buffers (`mon_buf`) and publishes it through a per-buffer seqlock; the monitor
callback copies the latest stable buffer, and on a torn read it replays the last good
block (`render_both_array` / `render_both_monitor` in [`src/engine.c`](../src/engine.c)).
The two device clocks are independent, so this handoff is wait-free on both sides.

The bus is **N channels wide, where N is the loaded layout's speaker count**
(`RtCore.channels`, 4..`BWA_MAX_CHANNELS`; 24 on the CAVE today, and `BWA_DEFAULT_GRID`
(26) for the built-in grid). It is fixed for the engine's lifetime: resolved at `bwa_create`, before
`rt_create`. `BWA_CHANNELS` ([`src/sink/sink.h`](../src/sink/sink.h), an alias of the public
`BWA_MAX_CHANNELS`, 64) is only the compile-time *capacity* that sizes the fixed arrays.

The two threads communicate through two SPSC rings:

- **Command ring** (control → audio): source/listener updates, play/stop, commit.
- **Event ring** (audio → control): voice-ended and sound-retired acks, plus the
  end and loop-wrap notices (see "Event type and ring").

Both are single-producer/single-consumer, so the indices need only
acquire/release, not CAS.

Around that spine sit auxiliary producer threads, each with its own channel
into the audio thread. Every channel is wait-free on the audio side. The audio
thread never blocks on any of them:

- **NatNet receiver thread** (`bwa_tracker_connect`): publishes the tracked head pose
  through a single-slot seqlock (`PoseSlot`, [`src/tracking/pose.h`](../src/tracking/pose.h)).
  `rt_render` samples the freshest pose once per block. If the position moved,
  it dirties every voice. If the reader loses the seqlock race it keeps the
  previous pose: bounded retries, never a block. The audio thread publishes
  the active pose back through a second seqlock slot for control-thread
  readback (`rt_read_pose`).
- **Occlusion sim thread** (`steam_scene.c`): publishes per-voice
  (level, 3-band EQ tilt, directivity) through the `occ_handle` / `occ_val` /
  `occ_eq` / `occ_dir` atomic arrays in `RtCore`. These live *outside* the
  `Voice` struct so a voice-create memset never races a publish. The handle is
  stored last with release. The audio thread gates on its own `v->gen` and
  ramps toward the published values.
- **Pathing sim thread** (`steam_path.c`): publishes per-voice SH coefficients
  plus a bending-loss tilt through a per-voice double buffer (`rt_set_pathing`:
  write the back `PathPub` slot, flip `path_idx` with release).
- **Streaming thread** (`stream.c`): decodes file chunks into per-stream SPSC
  rings. `mix_voice` drains them with `stream_pull`: pure ring reads, no I/O
  (see [`src/core/stream.h`](../src/core/stream.h)).
- **Asset loader thread** (`assets.c`, started lazily by the first
  `bwa_sound_acquire_async`): decodes and resamples a file off the control
  thread. This one is the odd member of the list, because it does not publish
  into the audio thread at all. It hands the finished buffer back to the
  *control* thread through a result ring. The control thread drains it at each pump
  point (`bwa_commit`, and the acquire, is-ready, find and release calls), and the
  control thread then writes the sound table it already owns. The audio thread
  learns about the asset only through an ordinary `CMD_PLAY`, so the loader adds
  no new audio-side channel and no new audio-side rule.

Those last two are the only threads with no clock of their own, and both **wait**
rather than poll (`os_event`, `src/os/os.h`). The loader waits forever on an empty
job ring; the control thread signals after every push and at stop, so an idle
session wakes it zero times and an async acquire reaches it at once.

The streaming thread cannot go that far. Its consumer is the audio thread, and the
audio thread may not make syscalls, so it cannot signal anything. Nobody tells the
streaming thread that a ring has drained. It waits with a timeout instead: the shortest
time any fillable ring could drain to empty at the engine rate, floored at 1 ms
and capped at 3 ms (`STREAM_POLL_MS`), so an active stream is served at least every
3 ms. With no fillable stream open the wait is infinite. The control thread signals
on open, start, close and stop.

A push stream is fed by the control thread and a finished one has nothing left to
read, so neither counts as fillable. Both still get reaped on close, which
signals. `bwa_health.stream_starves` is the counter that says whether the cadence
is enough, and `test_idle` renders a streamed voice at real time to watch it.

One rule generalizes across all of these: the audio thread owns its state and
*samples* published values. Publishers never touch audio-thread fields directly.
The audio side drops any publish for a stale or recycled handle. Everything
sampled is ramped in, never slammed.

## Why each mechanism exists

| mechanism                          | problem it solves                                            |
|------------------------------------|--------------------------------------------------------------|
| SPSC command ring                  | get control onto the audio thread without locks              |
| pending→active + `CMD_COMMIT`      | the mixer never sees a half-updated frame (listener moved, source not) |
| per-voice `dirty` flag             | skip the gain solve for static sources                       |
| gain ramp `gcur→gtarget`           | avoid zipper noise on position jumps                         |
| generation-counted handles         | reuse source slots safely with no round-trip                 |
| retire-ack via event ring          | free sound buffers only after the audio thread lets go       |
| seqlock pose slot                  | a 7-float pose is too wide for one atomic store; bounded reader retry |
| seqlock ISM-room slot              | a live room change (`bwa_scene_set_box`/`_set_ground`/`_clear_room`) must never tear under the mixer |
| handle-gated atomic publish        | the occlusion sim may publish for a since-recycled voice     |
| per-voice double buffer (pathing)  | a 16-float SH set must be read consistently, wait-free       |
| per-stream SPSC ring               | file decode off the audio thread; underrun ≠ EOF             |
| fade reserve + `CMD_SRC_STEAL`     | a full voice pool steals without a click                     |

## Command type and ring

Fixed-size POD slots, no framing. The command `enum` is the authoritative
list: it lives in [`rt.h`](../src/core/rt.h) and grows as features land. Most
commands need no explanation here; the few that carry protocol do:

- `CMD_SRC_CREATE`: async activation of a handle the control thread already
  allocated and returned (synchronous handle, async activation).
- `CMD_SET_POS` / `CMD_SET_LISTENER`: write source position / listener pose to
  *pending*; a later `CMD_COMMIT` promotes them.
- `CMD_COMMIT`: promote pending → active. Defines frame coherence.
- `CMD_SOUND_RETIRE`: the control thread asks to free a sound, the audio thread
  acks once it has let go (the retire-ack handshake).
- `CMD_SRC_STEAL`: fade a stolen voice out on its own slot, then free it.
- `CMD_SET_REGION`: the play region in content frames (`bwa_source_set_region`). Resolved against
  the bound asset into the SAME `loop_beg`/`loop_end` fields `CMD_PLAY` resolves the play-time loop
  region into, so a region and an intro-to-loop cannot drift apart. It is also the one per-frame
  command that can leave the mixer's cursor an unbounded distance past its own loop end, which is
  why the seam wraps by modulo rather than by walking spans (see "Held plays" below and `loop_wrap`
  in rt.c).
- `CMD_SET_CHANNEL`: the direct output-channel route (`bwa_source_set_channel`). A discrete
  control, not a per-frame value, so it applies at the drain and does not wait for the commit. It
  re-dirties the voice, because the route IS the gain vector: `compute_gains` installs a one-hot
  vector instead of the panner's solve, which is what makes the switch ramp like any other gain
  change rather than click.
- `CMD_SET_ONSET`: the per-source onset envelope (`bwa_source_set_onset_ramp`). It only sets a
  sticky byte on the voice. Every `CMD_PLAY` sets a second byte, `onset_first`, and the first
  `mix_voice` or `mix_bed` call that renders the play clears it: that block starts every gain ramp at its
  target and decides whether the envelope runs. The decision waits for the mixer because the
  targets for a new play are solved in that block, not when the command arrives. So a scheduled
  start in a later block keeps the byte until its block, and the setting may arrive before or
  after the play.

`Cmd` is `type` + `handle` + a union of small payload arms (see rt.h).
Most arms are a handle plus a bool or a float. `play` carries
`{ uint64_t start, loop_beg, loop_end; uint32_t sound; uint8_t loop, oneshot, seq; }`:
`start` is the dsp-sample to begin at (0 = now), `loop_beg`/`loop_end` are the
optional loop region (0/0 = whole clip), and `seq` is the control-side play counter
that end and loop notices carry back. Both sample-accurate scheduling and
intro→loop are wider commands, not new mechanisms. Scheduling a *stop*
(`CMD_STOP_AT`, one `uint64_t` sample) is the mirror: the audio thread fires the
existing click-free stop once a block reaches it. `CMD_QUEUE` appends a sound to a
voice's gapless play queue (a fixed FIFO in the `Voice`, depth `BWA_QUEUE`). At a
non-looping end the mixer pops the next entry and continues in the same block
instead of stopping. The entries are resolved `SoundData*`, so `CMD_SOUND_RETIRE`
tombstones any it frees (NULL) before acking. That is the same "detach before
free" discipline that protects the voice's current `sound`.

```c
#define RING_CAP 4096                 /* power of two; sized for a worst-case frame burst */
typedef struct { Cmd slots[RING_CAP]; _Atomic uint32_t write, read; } CmdRing;
```

Handles are `(index | generation << 16)`; the macros live in rt.h:

```c
#define BWA_H_IDX(h)   ((uint16_t)((h) & 0xFFFFu))
#define BWA_H_GEN(h)   ((uint16_t)((h) >> 16))
#define BWA_MK_H(i, g) ((uint32_t)(i) | ((uint32_t)(g) << 16))
```

## Event type and ring

The return path is symmetric and likewise SPSC, roles reversed: the **audio
thread is the sole producer**, the **control thread the sole consumer**
(`drain_events`, called from `rt_commit` / `bwa_commit`). There is no second
producer. Keep it that way, or the relaxed/acquire/release scheme stops being
sufficient.

```c
enum { EVT_VOICE_ENDED = 0, EVT_SOUND_RETIRED, EVT_VOICE_DONE, EVT_VOICE_LOOPED };
typedef struct { uint8_t type, seq; uint32_t handle; } Evt;

#define EVT_CAP 1024                  /* power of two */
typedef struct { Evt slots[EVT_CAP]; _Atomic uint32_t write, read; } EvtRing;

/* audio thread only: */
static bool evt_push(EvtRing* r, const Evt* e) {
    uint32_t w  = atomic_load_explicit(&r->write, memory_order_relaxed);
    uint32_t rd = atomic_load_explicit(&r->read,  memory_order_acquire);
    if (w - rd >= EVT_CAP) return false;
    r->slots[w & (EVT_CAP - 1)] = *e;
    atomic_store_explicit(&r->write, w + 1, memory_order_release);
    return true;
}
```

(`cmd_push` is the same function modulo `RING_CAP`, with the control thread as
producer.)

The ring carries two KINDS of event, and the difference is the whole sizing argument. The first two
types are **ownership acks**: the audio thread is handing a slot or a buffer back, and losing one
leaks. The other two are **notices**: `EVT_VOICE_DONE` (a caller-owned voice finished, or an
explicit stop's fade landed, read by `bwa_poll_ended`) and `EVT_VOICE_LOOPED` (a voice wrapped at
its loop point, read by `bwa_poll_looped`). A notice needs no control-side action, so nothing bounds how many the audio
thread can emit between two drains: a voice re-arms with a bare `CMD_PLAY`, and a loop region
shorter than a block wraps several times in one block. So notices YIELD. `evt_push_notice` posts
one only while `voice_cap + sound_cap` slots remain free, and counts the refusal in that notice
type's own counter, which `rt_poll_ended` and `rt_poll_looped` add into their `dropped_out`. A
caller learns it missed events instead of silently losing them, and an ack can never be displaced.

Yielding bounds the DAMAGE, not the count, so the mixer still owes a bound on what it emits.
`loop_wrap` (rt.c) supplies it. Ordinary playback crosses at most four spans between two seam
tests, because pitch is clamped at 4.0 and the seam is tested every sample, so every wrap up to
that is posted. A larger skip means `bwa_source_set_region` moved the region under a resting
cursor, which wrapped nothing, so it collapses to one notice. Without that split, one region change
on a long loop could emit millions of notices in a single block.

Three facts about the event path:

- **`EVT_VOICE_ENDED` does not fire for every ended voice.** A regular
  non-looping voice only flips `playing` off at end-of-buffer; its handle still
  belongs to the app until `bwa_source_destroy`. The event fires only where the
  *audio thread* ends a slot's lifetime: a oneshot reaching end-of-buffer, and
  a stolen voice finishing its fade-out. The control side recycles the slot and
  clears its `stealing` flag.
- **The ring cannot overflow.** `rt_create` rejects configurations where
  `voice_cap + sound_cap > EVT_CAP`. Between two control-thread drains the
  audio thread emits at most one `EVT_VOICE_ENDED` per voice plus one
  `EVT_SOUND_RETIRED` per sound, so acks are never silently dropped.
- **`EVT_SOUND_RETIRED` also closes streams.** For a streamed sound, the
  control-side ack handler closes the stream (`stream_close`) before freeing
  the payload and recycling the slot.

## Producer side (control thread)

Per-frame calls are pure encode-and-push; they never touch voice state. From
rt.c:

```c
void rt_source_set_pos(RtCore* c, uint32_t h, float x, float y, float z) {
    /* keep NaN/Inf off the audio thread - and finite-but-absurd with it, because dist2 SQUARES the
     * difference, so a coordinate near FLT_MAX is Inf before any later guard can see it (BWA_MAX_COORD) */
    const float p3[3] = { x, y, z };
    if (!bwa_finite3_bounded(p3, BWA_MAX_COORD)) return;
    Cmd cmd = { .type = CMD_SET_POS, .handle = h };
    cmd.u.pos.x = x; cmd.u.pos.y = y; cmd.u.pos.z = z;
    cmd_push(&c->cmds, &cmd);
}

void rt_commit(RtCore* c) {
    Cmd cmd = { .type = CMD_COMMIT };
    cmd_push(&c->cmds, &cmd);
    drain_events(c);                    /* consume VOICE_ENDED / SOUND_RETIRED acks */
}
```

`rt_source_create` is the one call that does **not** round-trip. The control
thread owns the free-list and generation table, so it allocates an index, bumps
the generation, returns `BWA_MK_H(idx, gen)` synchronously, and enqueues
`CMD_SRC_CREATE`. Synchronous handle, async activation. When the pool is full,
`rt_source_create` steals a voice instead of failing (see "Voice steal" below).

## Consumer side (audio thread): the snapshot

The drain runs once at block start. Structural commands apply immediately;
continuous parameters write to *pending* fields and promote to *active* only on
`CMD_COMMIT`. The mixer reads only active fields. A frame the producer hasn't
finished (set_pos sent, commit not yet) leaves pending half-updated but active
untouched. Because pending is latest-wins and persists across blocks, the
straggler promotes cleanly on the next commit. No need to hold commands back in
the ring.

What this protects: one frame's writes render together. The mixer never puts
a moved listener against a source that has not moved yet.

A glide voice (`bwa_source_set_glide`, per source, off by default) is the one
deliberate exception. It does not read its active position. It reads its own
position from the snapshots that `CMD_COMMIT` files from the active fields,
interpolated at a placement time (see "Doppler delay rings" below). So it
renders its committed positions one placement delay late, and between two
commits it renders a point between them. The listener is not delayed: every
voice is solved against the live one. A glide source and the listener are
therefore not from one frame, and a source that rides the listener trails it
by listener speed times the placement delay.

```c
static Voice* voice_for(RtCore* c, uint32_t h) {
    uint16_t i = BWA_H_IDX(h);
    if (i >= c->voice_cap) return NULL;
    Voice* v = &c->voices[i];
    return (v->active && v->gen == BWA_H_GEN(h)) ? v : NULL;    /* stale gen => dropped */
}
```

The drain is one switch over every command type (the rest is in rt.c). The
cases that carry the protocol:

```c
static void drain_commands(RtCore* c) {
    CmdRing* r = &c->cmds;
    uint32_t rd = atomic_load_explicit(&r->read,  memory_order_relaxed);
    uint32_t w  = atomic_load_explicit(&r->write, memory_order_acquire);
    for (; rd != w; ++rd) {
        const Cmd* cmd = &r->slots[rd & (RING_CAP - 1)];
        switch (cmd->type) {
        case CMD_SET_POS: { Voice* v = voice_for(c, cmd->handle);
            if (v) memcpy(v->pos_pending, &cmd->u.pos, sizeof v->pos_pending); } break;
        case CMD_COMMIT: {
            bool lis_moved = memcmp(c->lis.p_active, c->lis.p_pending, sizeof c->lis.p_active) != 0 ||
                             c->lis.nex_active != c->lis.nex_pending ||
                             memcmp(c->lis.ex_active, c->lis.ex_pending, sizeof c->lis.ex_active) != 0;
            /* orientation moves the gains only under CAP; every other panner is position-relative */
            if (!lis_moved && atomic_load_explicit(&c->cap_on, memory_order_acquire))
                lis_moved = memcmp(c->lis.q_active, c->lis.q_pending, sizeof c->lis.q_active) != 0;
            memcpy(c->lis.p_active, c->lis.p_pending, sizeof c->lis.p_active);
            memcpy(c->lis.q_active, c->lis.q_pending, sizeof c->lis.q_active);
            memcpy(c->lis.ex_active, c->lis.ex_pending, sizeof c->lis.ex_active);
            c->lis.nex_active = c->lis.nex_pending;
            for (uint32_t i = 0; i < c->voice_cap; ++i) {
                Voice* v = &c->voices[i];
                if (!v->active) continue;
                if (memcmp(v->pos_active, v->pos_pending, sizeof v->pos_active)) {
                    memcpy(v->pos_active, v->pos_pending, sizeof v->pos_active);
                    v->dirty = true;
                }
                if (lis_moved) v->dirty = true;                /* gains are listener-relative */
            }
        } break;
        case CMD_SOUND_RETIRE: {
            /* detach every voice still bound to this sound, then ack */
            const SoundData* s = sound_for(c, cmd->handle);
            if (s)
                for (uint32_t i = 0; i < c->voice_cap; ++i) {
                    if (c->voices[i].sound == s) { c->voices[i].playing = false; c->voices[i].sound = NULL; }
                    for (uint32_t k = 0; k < BWA_QUEUE; ++k)      /* tombstone queued references too */
                        if (c->voices[i].queue[k] == s) c->voices[i].queue[k] = NULL;
                }
            Evt ev = { .type = EVT_SOUND_RETIRED, .handle = cmd->handle };
            evt_push(&c->events, &ev);
        } break;
        /* ... create/destroy/play/stop, the per-voice feature toggles,
           pause/seek, steal, test signal - all handle-gated via voice_for. */
        }
    }
    atomic_store_explicit(&r->read, rd, memory_order_release);
}
```

## Three correctness points

- **A listener move dirties every voice**, since the panner gains are all
  listener-relative. That is the moving-observer case paying its cost:
  recompute the whole field on frames the head moves, nothing on frames it
  doesn't. A change to the extra listeners counts as a move. A head *turn* counts
  only while CAP is on (`bwa_set_dual_band_cap`), because CAP is the one speaker-path
  stage that reads orientation. The tracker override (a connected tracker) applies
  the same rules when the sampled pose moves.
- **Generation counts make slot reuse safe without an ack.** A late
  `CMD_SET_POS` aimed at a destroyed-then-recycled slot fails the `gen` check
  and is dropped; the new voice in that slot has a fresh generation. Voices
  need no round-trip. Only *sound buffers* do (generations don't protect
  freed memory). `CMD_SOUND_RETIRE` detaches references and acks back, so the
  control thread frees exactly once the audio thread has provably let go.
- **Every per-handle readback gates on the handle table FIRST, then on the
  publish slot.** The four are `rt_source_is_playing`, `rt_source_get_position`,
  `rt_get_occlusion`, and `rt_get_directivity`. Each reads a word some other
  thread published, tagged with the generation or the handle it was published
  for. That tag alone is not enough: the tag does not change when the control
  thread destroys the source, so a destroy followed by a read still matches and
  still answers. How stale depends on the publisher. The mixer's words refresh
  next block, so the answer is one block old; the occlusion sim's word is never
  rewritten on a destroy at all, so it is stale forever. The handle table is
  control-thread-owned and authoritative the instant the destroy runs, and
  reading it costs the audio thread nothing, so all four take it first. A stale,
  destroyed, or recycled handle then reads the neutral value (not playing, 0,
  clear, on-axis) from all four at once, and the four can never contradict each
  other about one handle. Any new per-handle readback follows the same order.

## Sound lifetime: the retire-ack handshake (control side)

The audio side (above) detaches references on `CMD_SOUND_RETIRE` and acks with
`EVT_SOUND_RETIRED`. The control side closes the loop: `rt_unload_sound` only
*requests* retirement and marks the slot. The actual free happens later, when
`drain_events` (run from `rt_commit`) sees the ack. Freeing in
`rt_unload_sound` directly would be a use-after-free: an audio block can still
be mid-mix on that buffer.

```c
bool rt_unload_sound(RtCore* c, uint32_t sound) {
    SoundSlot* s = sound_slot_ctrl(c, sound);
    if (!s || s->retiring) return true;  /* invalid or already retiring: idempotent no-op */
    if (s->pending) return true;         /* a reserved async slot never rides CMD_SOUND_RETIRE */
    held_drop_snd(c, sound);             /* a play held on this sound must not fire after the unload */
    s->retiring = 1;                     /* refuse new binds (rt_source_play checks this) */
    Cmd cmd = { .type = CMD_SOUND_RETIRE, .handle = sound };
    if (!cmd_push(&c->cmds, &cmd)) {     /* ring full: revert so it can be retried */
        s->retiring = 0;
        return false;
    }
    return true;
}

/* consumer of the event ring; control thread, called from rt_commit.
 * Abridged: the EVT_VOICE_DONE / EVT_VOICE_LOOPED notice cases, the push-source release and the
 * parked internal retires are in rt.c. */
static void drain_events(RtCore* c) {
    EvtRing* r = &c->events;
    uint32_t rd = atomic_load_explicit(&r->read,  memory_order_relaxed);
    uint32_t w  = atomic_load_explicit(&r->write, memory_order_acquire);
    for (; rd != w; ++rd) {
        const Evt* ev = &r->slots[rd & (EVT_CAP - 1)];
        switch (ev->type) {
        case EVT_VOICE_ENDED:    recycle_handle(c, ev->handle);
                                 c->stealing[BWA_H_IDX(ev->handle)] = 0; break;
        case EVT_SOUND_RETIRED: {        /* audio dropped all refs: free pcm / close the stream */
            SoundSlot* s = sound_slot_ctrl(c, ev->handle);
            if (s) {
                if (s->data.stream) { stream_close(c->streams, s->data.stream); s->data.stream = NULL; }
                sound_unload(&s->data);
                srecycle_sound(c, BWA_H_IDX(ev->handle));
            }
        } break;
        }
    }
    atomic_store_explicit(&r->read, rd, memory_order_release);
}
```

This is the only handshake voices don't get: generation counts make a stale
*source* handle a safe no-op, but they do not protect *freed buffer memory*.
`recycle_handle` itself is gen-checked and idempotent, so a double-destroy or a
late `EVT_VOICE_ENDED` for a since-reallocated slot can never free a live
source's slot.

## Block structure

`rt_render(RtCore*, float* bus, uint32_t nframes, const bwa_timestamp* ts)` is
the whole audio-thread entry point (rt.c). The sink's render callback calls it
with the device's planar buffer (`cave` and `cave_both`) or with `scratch26`
(`binaural` and `cave_sim`; see below). The bus is planar, channel-major:
`bus[ch * nframes + i]`, `channels * nframes` floats. Stages, in order:

1. **Clock.** Take the block-start dsp-sample from the device timestamp
   (`ts->sample_pos`). Fall back to an internal block counter when no
   timestamp is supplied (direct `rt_render` in tests). Publish it (`dsp_now`)
   for control-thread scheduling via `rt_dsp_time`. With a host stamp, also
   publish the (sample, host time) pair and the drift fit through the `clk_seq`
   seqlock for `bwa_get_clock`. On x86, flush denormals to zero (FTZ/DAZ): gain
   ramps toward 0 otherwise produce subnormals that stall the FP pipeline.
   The engine sets that mode on x86 only, and WebAssembly has none. So every
   recursive filter also carries a software guard (`src/dsp/denorm.h`): each
   filter state is set to zero when it falls below 1e-20 at the end of its
   block or chunk (the FDN does it for each sample), and each of those stages
   flushes its output rows the same way. The guard is compiled on every
   platform.
2. **Drain commands** (the snapshot above). A block larger than
   `BWA_RT_MAX_BLOCK` then renders silence instead of overflowing the RT
   scratch buffers. Commands were already drained, so the ring never
   backs up.
3. **Sample the tracker pose.** With a tracker connected, read the seqlock slot,
   reject a non-finite or out-of-range pose, apply the prediction lead, and
   overwrite the active listener. A moved position (or, under CAP, a turned head)
   dirties every voice. This bypasses the commit path: lower latency than routing
   pose through the command ring.
4. **Zero the bus; latch the taps.** Acquire-load the reflection and path tap
   function pointers once per block (they were published with release *after*
   their user-data, so registration mid-run can't tear). Zero
   the aux-send, ambisonic, decorrelation and (in `binaural`) direct-field scratch
   buffers that this block can write. Adopt a published ISM-room change from its
   seqlock (one attempt; a torn read keeps the previous room for a block).
5. **Voice loop.** Per playing voice: hold a scheduled start until the block
   containing its `start_sample`, then begin at the exact in-block offset. If
   dirty, solve gains through the *selected* panner (DBAP/SPCAP/VBAP), apply
   spread, and derive the dual-band LF gain set. Then `mix_bed` (ambisonic
   assets: SH → bus through the bed-decode matrix) or `mix_voice` (mono point
   sources). `mix_voice` is where the per-voice DSP lives: the pause/seek
   gate, streaming pulls (`stream_pull`), the occlusion EQ + level +
   directivity ramps, the reflection send, air absorption, the Doppler delay
   ring, the pathing SH-encode of the *un-occluded* signal, and the per-sample
   gain ramps. In `binaural`, point voices write the direct SH field instead of
   the bus.
6. **Decorrelate.** Convolve the decorrelation bus through each channel's sparse
   velvet-noise filter onto the bus, plus one filter length of tail.
7. **Publish playback state** per slot (`play_pub` and `pos_pub`, gen-tagged) for
   `rt_source_is_playing` and `rt_source_get_position`.
8. **Bus taps.** Call the reflection tap (convolves the aux send, sums onto the
   bus) and the path tap (decodes the accumulated ambisonic field onto the
   bus): `RtBusTap` / `RtPathTap` in rt.h. In `binaural` the path field sums
   straight into the direct field instead. Both run *before* align, so their
   output gets the per-speaker trims too.
9. **Master gain.** One ramped scalar over everything mixed so far, applied before
   align so the per-speaker trims stay calibrated. In `binaural` it also scales the
   direct field and the per-voice point taps.
10. **Align.** `room_eq_static_track` decides whether a static `room_eq` is bypassed, from
    the pose this block renders (the hysteresis and the 0.5 s hold are audio-thread state; the
    result is published to `bwa_get_health` through two relaxed atomics). `room_eq_track`,
    `listener_align_track` and `directivity_track` re-aim their targets at the live listener.
    Then `align_process`
    ([`src/spatial/align.c`](../src/spatial/align.c)) runs the per-speaker output stage:
    correction FIR, room-EQ modal cuts, directivity comp, gain trim, delay line.
    `binaural` skips this whole step: its bus drives no physical speaker.
11. **Test signal.** `bwa_set_test_signal` injects its sine/noise onto a raw channel
    *after* align: a wiring check, outside the spatial path.
12. **Limiter** (final stage; on by default at -1 dBFS). One gain computed
    from the cross-channel peak (linked, so engaging never shifts the spatial
    image), with ~1 ms attack / ~120 ms release one-poles and a hard clamp at
    the ceiling. Protection, not mastering.
13. **Meters + readback.** Publish per-channel output peaks (`chan_peak` →
    `bwa_get_bus_levels`) and the active pose (the `readback` seqlock →
    `rt_read_pose`).

The headphone decode is not a bus tap: it is a *sink render callback* in
[`src/engine.c`](../src/engine.c) (`render_binaural`: `rt_render` into
`scratch26`; in the `binaural` profile, `rt_direct_ambi` / `rt_direct_voices`
read the block's direct SH field and per-voice point taps on the same thread
right after; in `cave_sim`, `arraysim_apply` puts the room back on a copy of the
bus; then `monitor_process` / `steam_monitor_process` decodes to the 2-ch device). Neither the direct field nor the point taps ever
cross a thread: `rt_render` fills them and the same callback consumes them before
returning. Device output likewise goes through the `bwa_sink` abstraction
([`src/sink/sink.h`](../src/sink/sink.h)). The render callback fills the device's planar
buffers directly.

`mix_voice` interpolates `gcur → gtarget` across the block, never slams the new
vector in at block start (gains ramp, never jump). A play's onset is the one place
this takes another shape: the first block of a play starts every gain at its
target, and a fixed 5 ms raised-cosine envelope on the voice's mono signal does
the ramping instead, so the onset is the same at any block size and start
offset. The one exception is opt-in and covers the onset only: a source with
`bwa_source_set_onset_ramp` off starts at full gain, for verbatim playback. The `dirty` flag means a
static source costs only the multiply-accumulate. End-of-buffer on a
non-looping voice flips `playing` off; only oneshots (and steal fades) push
`EVT_VOICE_ENDED`.

## Newer machinery, same rules

None of the machinery below adds a new kind of synchronization. Each piece applies the
existing invariants again: allocation on the control thread, ramps for every audible
change, generation-gated handles, and acks over the event ring.

### Voice steal (fade reserve + priority)

`rt_create` allocates `BWA_FADE_RESERVE` (8) physical slots beyond the user pool;
normal allocation never draws them down. When the user pool is full,
`rt_source_create` scans for the lowest-priority active source
(`bwa_source_set_priority`; control-side bytes, 255 = protected, slots already
mid-steal are skipped), gives the *new* source a reserve slot, and enqueues
`CMD_SRC_STEAL` for the victim. The audio thread fades the victim's gate to
zero over one block, then finalizes in `pause_gate`: `active = false` plus
`EVT_VOICE_ENDED`. The control thread recycles the slot on the ack. If the
reserve is exhausted (a steal burst) or the ring is full, the steal degrades to
a hard cut (`rt_source_destroy` + immediate reuse). Oneshots never spend the
reserve: a full pool drops them.

### The dsp clock and scheduled starts

The audio thread publishes each block's starting dsp-sample (`dsp_now`,
device-anchored via the sink timestamp). `rt_dsp_time` reads it on the control
thread. `rt_source_play_at` carries the target sample in the `play` command.
The mixer holds the voice silent until the block that contains it, then starts
at the exact in-block offset. All per-sample ramps span only the audible part
of the block, so a scheduled start lands its gains exactly.

### Pause, seek, and click-free stop

`CMD_SET_PAUSED` sets a target. The mixer's gate (`pause_g`) ramps toward it
across one block (gains ramp, never jump), and the playhead freezes only once fully silent.
Resume then continues exactly where pause landed. Seek is click-free: a pending
`CMD_SEEK` lands only while the gate is silent, so seeking a running voice is
ramp-out → jump → ramp-in (two blocks, ~10 ms at 256/48k). Streamed sounds
ignore seek: the ring can't jump. `CMD_STOP` rides the same gate: fade out,
*then* `playing = false`, and, for a caller-owned voice, an `EVT_VOICE_DONE`
notice carrying the play's sequence, so `bwa_poll_ended` reports a stop exactly
as it reports a natural end. A voice whose fade block also runs out of sound
ends in the mixer first, posts that end's notice, and never reaches the
finalize, so one play gives one notice. `CMD_STOP_AT` is the scheduled form:
`rt_render` fires that same fade in the block that contains `stop_at`
(block-granular, so it can't pop).
**Starts** fade in too, but not on a block-long ramp. `CMD_PLAY` arms the
onset (`onset_first`) and clears the voice's filter memories and its Doppler
line (not the early-reflection ring, which rings out like the room would).
The first block that mixes the play starts every gain at its target and runs a
fixed 5 ms raised cosine over the mono signal, counted in output samples from
the start sample (`onset_k`, one table read per sample, the table built at
`rt_create`). A stream that has delivered nothing yet does not advance it. If
that block finds the play cancelled (a stop, pause or seek already pending),
the gate starts closed instead of fading the new content out, so the play
renders nothing. A `stop_at` strictly after the start sample is not a cancel:
`rt_render` marks it (`stop_late`) and the block sounds as the envelope times
the stop's fade. Beds take the same envelope in `mix_bed`, on every SH channel
before the decode, and `CMD_PLAY` also clears a bed's parametric-renderer state.
Only `CMD_SRC_DESTROY` hard-cuts. A `CMD_PLAY` on a voice that is still sounding
is not a fade either: the old content stops at the block boundary, unfaded. A paused voice still reads as playing.

### Async asset staging (held plays)

`bwa_sound_acquire_async` returns a usable handle before the PCM exists, which
sounds like it breaks the asset-memory rule. It does not, because the audio
thread never sees the slot until the data is real. `rt_sound_reserve` takes a
sound slot and leaves it empty. While a slot is reserved, no command may carry
it: `CMD_PLAY`, `CMD_QUEUE`, and `CMD_SOUND_RETIRE` all refuse a pending handle,
so the audio thread cannot hold a pointer into a slot the control thread is
about to write.

A play issued against a reserved slot is recorded on the control thread as a
`HeldPlay` instead of being enqueued. When the loader thread returns the buffer,
`bwa_commit` drains it, `rt_sound_publish` writes the slot, and only then does
the held play go out as an ordinary `CMD_PLAY`. That command is the same
release/acquire hand-off a synchronous load uses, so the publish
needs no barrier of its own and the mixer needs no new branch.

A held play also carries the **kind** it was issued as, one byte per entry: point source, or bed
(`rt_bed_play` / `_play_at` / `_play_loop`, one entry point per play form because the voice cannot
be asked afterwards which kind the caller meant). A reserved slot reports 0 channels, so the kind guards at the ABI boundary have
nothing to compare against and the check has to run again at the publish. `rt_sound_publish` drops
a held play whose asset landed as the other kind instead of binding it, and counts the drop in
`rt_held_kind_drops`, which `bwa_commit` turns into a `bwa_last_error` notice. The engine layer
refuses the mismatch at the play call itself, because the asset cache knows the load flags, so this
is the backstop rather than the first line.

It carries the **play region** and a pending **seek** for a related reason. Both calls target a
BOUND asset, so the documented order is play, then set the region or seek. A held play has not
bound anything, so an enqueued `CMD_SET_REGION` would be consumed against an empty voice and the
adoption's `source_bind` would then overwrite the region from the play call. Recording them on the
held entry makes the documented order work unchanged: the region goes out inside the released
`CMD_PLAY`, and the seek is re-issued straight after it, so the ring order matches a synchronous
play-then-seek exactly. A newer play on the same source clears both, because it supersedes the
whole held entry.

Cancellation follows the voice, not the asset. `rt_source_stop`, `rt_stop_all`,
`rt_group_stop`, a newer play on the same source, and an unload all delete the
held entry outright. Destroying or stealing the source does not delete it, but
its play still never sounds: `rt_sound_publish` checks the source handle for
liveness before it binds, and a destroyed or stolen handle is no longer its
slot's occupant. The entry then goes at the publish instead of at the destroy.

`rt_group_stop` needs one extra piece to do it. A held play is not bound to a
voice, and the voice is where the mix group lives, so the group stop has nothing
on the audio thread to match against. `RtCore.group` is the answer: a
control-side mirror of each source's group, one byte per voice slot, alongside
`priority` and `play_seq` in the same control-owned block. The audio thread never
reads it. `rt_source_set_group` and `rt_source_apply_cfg` write it, and only once
their command push landed, so the mirror can never claim a group the voice did
not take. `alloc_handle` resets it to 0, the group the voice's own create memset
gives it, so a recycled slot never inherits the previous occupant's group.

Both stops push the command first and drop the held plays only after that push
lands. On a momentarily full ring the stop never reaches the audio thread, and
clearing first would leave a half-effect: voices still playing, pending plays
silently gone, and nothing the caller could read to tell.

### Doppler delay rings

Per-voice fractional-delay rings live in one contiguous `RtCore.dop_ring`
allocation: one power-of-two slice per voice, sized at `rt_create` for
`BWA_DOPPLER_MAX_DIST` (8 m) at the engine rate. The audio thread writes each
sample and reads at a delay that follows `distance/c`. Its rate of change *is*
the pitch shift. The write index stays integer (masked ring) with the fraction as a
separate small float, so a long-lived voice never loses sample precision.
Allocation happens at create time, so the audio thread only runs DSP.

The target delay does not come from the active position. `bwa_commit` reads the
monotonic clock on the control thread and `CMD_COMMIT` carries that stamp. On
the drain, the audio thread files the commit as a snapshot: the stamp in
`RtCore.dopc`, the listener beside it, each voice's position in its own
`dop_hist` at the same index. The target is those snapshots interpolated at a
playout time that advances with the audio thread's frame count. All of it is
audio-thread state. The stamp is the only new thing that crosses the ring, and
the two threads' clocks are never compared: stamps are used only against each
other. `bwa_commit` on the manual sink, and before `bwa_start`, sends no stamp,
and the commit's time is the block that drains it. `bwa_commit_stamped` sends
the caller's frame time in place of the engine's stamp, with a clock id beside
it. The audio thread treats each clock id as its own timeline and restarts the
playout when the id changes, so the engine's clock and a client's are never
compared either. A client's clock can also step inside one id. The audio
thread finds that from the stamps alone, against its own frame count, and
restarts the playout then too.
[spatialization.md](./spatialization.md#doppler-follows-your-motion-not-your-frame-timing)
has the design.

The same snapshots place a glide voice. `dop_hist` is kept for every active
voice, Doppler or glide on or not. Once per block `voice_play_pos` sets
`Voice.pos_play`: the active position for a step voice, and for a glide voice
its `dop_hist` interpolated at the placement time (`DopClock.jp` / `fp`). The
gain solve, the distance effects and the image sources read `pos_play`. A
voice whose `pos_play` did not change is not solved again. The listener is
the live one for every voice, so the listener-keyed panner caches are built
as they were. Nothing new crosses a ring: `CMD_SET_GLIDE` is one more per-source command,
and all of this is audio-thread state.
[spatialization.md](./spatialization.md#glide-a-moving-source-between-commits)
has the rules.

### Dual-band gains and the bed decode

Both are plain audio-thread state, not new channels. `compute_gains` derives
the amplitude-normalized LF gain set (`gtarget_lo`) on every solve, so
`bwa_set_dual_band` A/Bs live: an atomic flag the mixer reads, crossfaded per
voice via `dual_mix`. The control thread rebuilds the ambisonic-bed decode
matrix (`bed_decode`) only while the audio thread is stopped (`rt_set_layout` /
`rt_set_bed_decoder`), like the aligner and the taps.

## Invariants recap

- Nothing in `drain_commands`, the mix path, or any registered tap allocates,
  locks, or blocks.
- File decode and malloc/free live on the control thread (or the streaming and
  sim threads, which are also not the audio thread).
- The command ring is sized so a worst-case frame's burst can't fill it between
  two drains (~one audio block apart). If it fills anyway, the code does not
  spin. It makes the drop safe instead: `rt_source_destroy` recycles the
  handle only if the destroy actually enqueued, `rt_source_create` undoes its
  allocation, `rt_unload_sound` reverts the `retiring` flag so it can be
  retried, and a oneshot reserves its 4 commands up front (`cmd_free`) so it
  drops whole, never half.
- The event ring cannot fill at all: `EVT_CAP >= voice_cap + sound_cap` is
  enforced at `rt_create`.

That is the entire concurrency surface: two rings, a commit snapshot,
generation gates, one ack handshake, and a handful of wait-free publish slots.
Everything else (panners, EQs, the limiter) is single-threaded DSP behind it.
