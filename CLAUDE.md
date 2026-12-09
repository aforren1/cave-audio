# CLAUDE.md

Guidance for working in this repository. Read this first, then the file under
`docs/` relevant to the task. The design is settled and implemented through M6
plus the calibration/tooling work (see "Current state" below) — most work now
extends the engine or verifies it on hardware, against these specs.

## What this is

A self-hosted native (C/C++) spatial audio engine for a CAVE installation. It
drives a **speaker array (up to 64 channels; the CAVE installation starts with 24)** over **ASIO**
into an **RME Digiface Dante** (a hardware Dante endpoint), with **binaural (HRTF) headphone output** as a second path — a
first-class direct render (`BWA_PROFILE_BINAURAL`) and an array-audition monitor
(`BWA_PROFILE_CAVE_SIM`). Unity and
Unreal are *thin control clients* over a C ABI — no rendered audio crosses that
boundary, only control (sound triggers, source positions, listener pose). The one
inbound exception is the opt-in push-source feed (caller PCM *into* the engine,
control thread) — a source feed, not a render path.

The engine is deliberately *not* built on FMOD/Wwise/middleware. Self-hosting buys
direct access to ASIO timing hooks (`ASIOTime.systemTime`, `ASIOGetSamplePosition`)
and a clean, engine-agnostic core. See `docs/architecture.md` for the why.

## The seam that organizes everything

Sources → per-voice **listener-relative** panning (DBAP default, SPCAP, VBAP) → an in-memory
**N-channel master bus** (N = the layout's speaker count; 24 on the CAVE). The bus has
*consumers*:
- **ASIO device** (production): writes the speaker bus straight to the Digiface.
- **Array-sim monitor** (`cave_sim`, and `cave_both`'s tap): treats each bus channel
  as a virtual speaker at its room position, HRTFs to stereo, writes to a normal
  output device. Before the decode, `arraysim.c` puts the ROOM back on a copy of the
  bus (each speaker's distance gain, propagation delay and full-resolution directivity
  toward the live listener), and the phonon encode follows the live position
  (parallax), because the bus carries trims that only make sense against that room.

Adding the sim path did not complicate the core — it is just a second consumer of
the same bus. Protect that property. The one deliberate extension is the
**direct binaural render** (`BWA_PROFILE_BINAURAL`): point voices bypass the
panner — per-voice HRTF convolutions with the SDK (mode 2: rt exposes per-voice
mono taps + directions; spread power-splits toward the field), a 16-ch SH direct
field otherwise — beds pass SH->SH into that field (one diagonal,
ambi_canon_to_phonon) and pathing sums in raw; ONE HRTF decode + the per-voice
convolutions produce stereo. The bus keeps the synthesized-diffuse taps
(FDN/reflection bed). These are profile-gated render targets, not a parallel
engine — anything synthesized-diffuse still belongs on the bus. That bus drives no
physical speaker, so BINAURAL skips rt.c's whole align stage (trims, correction FIR,
room EQ, tracked room EQ, tracked alignment, directivity comp) and builds no sim room.

## Hard invariants (do not violate)

These are real-time-audio correctness rules. Breaking them causes dropouts/glitches
that are painful to debug, so they are non-negotiable:

1. **No allocation, locks, syscalls, or file I/O on the audio thread.** The audio
   thread is the ASIO `bufferSwitch` callback. wav decode, malloc/free, and logging
   all live on the control thread.
2. **One control thread.** All `bwa_*` calls come from a single thread. The command
   ring is single-producer/single-consumer; a second producer breaks it.
3. **Audio thread owns DSP state** (voice table, bus, panner gains, listener
   active fields). The control thread owns handle allocation and asset memory.
   They communicate only through the two SPSC rings.
4. **Gains ramp, never jump.** Per-voice `gcur -> gtarget` interpolated across the
   block. A discontinuous per-speaker gain change is audible zipper noise.
5. **Generation counts gate handle reuse.** A stale source handle must be dropped,
   not acted on. Sound *buffers* additionally need the retire-ack handshake before
   the control thread frees them.
6. **`CMD_COMMIT` defines frame coherence.** Position/pose write to *pending* fields;
   only commit promotes them to *active*. The mixer reads only active fields. What this
   protects: one frame's writes render together. The one deliberate exception is a GLIDE
   voice (`bwa_source_set_glide`, per source, default off): it renders its OWN committed
   positions a placement delay late, against the LIVE listener (committed or tracked), so a
   glide source and the listener are not from one frame. A source that rides the listener
   trails it by listener speed x delay with glide on.

See `docs/concurrency.md` for the full model and reference code.

## Repo layout (intended)

```
include/bw_audio.h      Public C ABI (authoritative contract).
src/
  engine.c             public ABI: lifecycle + sink + forwards per-frame calls to rt. [M0/M1/M2]
  core/
    rt.h / rt.c          rings, voice table, commit snapshot, generation handles, mixer. [M2]
    sound.h / sound.c    wav decode to mono float via dr_wav (Sound table lives in rt.c). [M3]
    assets.h / assets.c  the SHARED-ownership asset tier: a by-path cache (key = normalized path +
                         load flags, so "one file, memory vs streamed vs ambisonic" is just different
                         entries) with a refcount, over the SAME rt loaders bwa_load_* drives — the
                         Dictionary<path,handle> every binding was rebuilding, moved inward. Plus ONE
                         loader thread for bwa_sound_acquire_async: it decodes off the control thread
                         and hands the buffer over through an SPSC result ring; the control thread
                         publishes it (rt_sound_reserve/publish/abandon) and a play issued meanwhile
                         is HELD control-side until then, so the audio thread only ever sees a
                         finished asset and gains no new branch. The loader BLOCKS on an os_event
                         (signalled after every job push and at stop) rather than sleep-polling, so
                         idle costs zero wakeups. [assets]
    layout.h / layout.c  speaker geometry load (cave_layout.json via cJSON) + default grid. [M4] Plus the
                         PLAN: optional per-speaker plan_position / plan_aim, tools only, engine-ignored,
                         read through layout_plan_pos / layout_plan_aim (which fall back to the as-built).
                         layout_json_keep_plan is the one rule every measuring writer calls before it
                         overwrites position/aim: record once, never overwrite. Live aiming and the aiming
                         sheet read the plan; the engine renders `position`. [plan]
    stream.h / stream.c  background file streaming for long sounds (music / ambience), so
                         they never decode the whole file into RAM: a streaming thread fills
                         a per-stream SPSC ring from disk. [streaming]
    sane.h               input sanitizing for values crossing the ABI into audio-thread state:
                         the bwa_finite_* checks over the BWA_MAX_* caps, with the bound a
                         REQUIRED argument (see Traps). Header-only.
    bits.h               bit-twiddling shared by the engine and the offline DSP. Header-only.
    frame.h              the room frame identity basis (BWA_ROOM_*) plus frame_qrot, consumed
                         from one place. The convention itself is public ABI contract.
    profile.h            the zone-profiling seam: Tracy macros that compile to nothing unless
                         BWA_TRACY is defined. [profiling]
    profile_self.h/.c    the headless in-process zone profiler behind BWA_PROFILE_SELF:
                         per-zone numbers with no server tooling (bwa_prof_report). [profiling]
  os/
    os.h / os_win.c / os_posix.c  the OS portability shim: every platform call the engine makes
                         OUTSIDE the sinks (threads, sleep + os_sleep_until_ns, the monotonic clock,
                         mutex + rwlock, os_event (auto-reset, sticky signal, monotonic timed wait),
                         thread priority up (os_thread_set_realtime + its RLIMIT_RTPRIO probe) and
                         down, strdup/strcasecmp, os_fopen + the UTF-8 path family, os_dl_open/_sym/
                         _close (the run-time library load the two Linux sinks use; the Windows half
                         is LoadLibraryW and has no caller yet), natnet's UDP
                         sockets, BWA_EXPORT). Exactly one half compiles. Windows, Linux, macOS and
                         Android have device backends. Android takes the POSIX half unchanged (bionic has pthreads,
                         clock_nanosleep, pthread_condattr_setclock); what it refuses is SCHED_FIFO
                         for an app thread, which is the same reported degradation WSL produces.
                         [backends p2]
  sink/
    sink.h / sink.c      device-sink abstraction + backend dispatch: the AUTO order (Windows: 2-ch
                         requests try WASAPI then ASIO, wider ones ASIO only. Linux: JACK then ALSA at
                         every width. macOS: CoreAudio at every width) and the exact-match device
                         rule. [M1/backends] The order lives in ONE place, auto_order(), which both
                         bwa_sink_open and sink_device_present walk: bwa_device_present(profile, sink,
                         device) is the pure "is the device this would open LISTED here" answer the
                         bindings' desk fallback asks before bwa_create (opens nothing; a named
                         JACK/ALSA/AAudio/Worklet device reads present only where that backend is
                         compiled, since those backends never look the string up in a list; CaveBoth
                         checks the array device only). LISTED is not ATTACHED: an installed ASIO
                         driver with no hardware reads present. ASIO and WASAPI answer in one pass
                         (sink_asio_has_driver / sink_wasapi_has_device); asio_driver_names balances
                         the SDK's unchecked CoInitialize against an MTA caller. [desk fallback]
    sink_convert.h       planar float bus -> the device's format (f32/i32/i24/i16), planar or
                         interleaved. Moved out of asio_sink.cpp so every backend shares one set of
                         clamp + NaN rules. [backends]
    sink_tsbase.h        which clock a driver-supplied host stamp is on (ASIO's systemTime is documented as
                         timeGetTime: 1 ms coarse, 27 ms off QPC on the dev box), and the block-stamp rule:
                         the driver's stamp ONLY when its own stamps classify it as QPC, else QPC at callback
                         entry less the dispatch floor last measured on a QPC stamp; never backward or equal
                         (previous + one block); a timeGetTime stamp is NOT mapped through its offset (known
                         only to the tick). Header-only, pure; shared by asio_sink.cpp and the ZM-1 capture
                         shell, tested offline in test_audio_sink. bwa_sink_health (internal) carries
                         stamp_base / stamp_offset_ns for ASIO.
    sink_quant.h/.c      the FIXED-QUANTUM adapter. render() must always see the engine block, but no
                         device API past ASIO promises a fixed callback size, so this renders whole
                         blocks into a ring of block-sized SLOTS (the stride render() already wants,
                         so nothing copies) and serves the device any count. Owns the per-block
                         timestamp rule, the written-versus-device-position dropout, and the
                         late_blocks/render_ns_peak accounting for every backend it serves. [backends]
    jack_sink.c          JACK host (Linux): the production Linux path, and the one backend whose ports
                         are PLANAR FLOAT already, so the bus copies straight out - no convert, no
                         interleave. One JACK2 or pipewire-jack answers at RUN time; JackNoStartServer
                         makes "no server" the fast fall-through to ALSA. Activates and connects at
                         OPEN (that is where a port-count error can still reach the caller) and gates
                         the render on start(). xruns arrive on a notification thread and are parked
                         for the process thread to fold into the adapter. libjack is NOT LINKED:
                         the sink dlopens libjack.so.0 through os_dl_* and resolves its 23 symbols
                         into one table (an X-macro list generates the typedefs, the table and the
                         resolve loop together), so a box with no JACK still loads the engine. A
                         library that will not load is exactly "no device": count 0, an AUTO skip,
                         and an explicit open that fails naming the library; the next open retries.
                         [backends p5]
    alsa_sink.c          ALSA host (Linux): the no-server path - a raw `hw:` card for an experiment
                         that wants the device clock, a MADI/AES67 card for a rig, a plug PCM for a
                         desk monitor. The ONE backend with no fixed-quantum adapter: it writes, so it
                         picks the size, and it writes whole engine blocks. Blocking snd_pcm_writei IS
                         the pacing; -EPIPE is the underrun report; SCHED_FIFO is asked for and its
                         refusal is a reported degradation, never a failure. libasound is NOT
                         LINKED either - same loader shape, 36 symbols, and the snd_*_alloca macros
                         plus snd_strerror respelled over the table because they are library calls
                         too. [backends p5]
    aaudio_sink.c        AAudio host (Android): the headphone path on a standalone VR headset, and
                         STEREO ONLY - Android carries no array transport, so AUTO sends anything
                         wider straight to the offline sink and an explicit open says so. AAudio owns
                         the callback thread and treats setFramesPerDataCallback as a HINT, so the
                         fixed-quantum adapter is in the path. Dropouts are the OS's own
                         getXRunCount DELTA with dropped_frames 0 (AAudio counts events, never their
                         length); device_pos_valid is false, because the queued-depth rule would count
                         the same starve twice. The device rate is PROBED before the real open (one
                         throwaway stream, everything unspecified), since a shared-mode stream reports
                         the rate it was asked for whether or not the service is resampling -
                         without it rule 6 would have nothing to report. setUsage is never called:
                         it is __INTRODUCED_IN(28) and this targets API 26. AAUDIO_ERROR_DISCONNECTED
                         sets device_lost and starts the host-paced thread; nothing reopens.
                         [backends p3]
    coreaudio_sink.c     CoreAudio host (macOS): the HAL (AudioDevice*, not AUHAL), C with blocks, no
                         Objective-C. The desk path on a Mac (the system output device by default) and
                         ANY WIDTH the device has output channels for, so AUTO offers it at every
                         width. One interleaved float32 buffer per output STREAM; bus channels map
                         across the streams in order, and a stereo open takes the device's preferred
                         stereo pair. NOTHING RESAMPLES: the open SETS the device's nominal rate
                         (system-wide, never restored) and fails naming both rates when the device has
                         none such, whatever exact_rate says. The HAL owns the IO thread and its
                         buffer size is a request, so the fixed-quantum adapter is in the path
                         (pass-through when the device takes the block, which it normally does).
                         Dropouts are the adapter's queued-depth rule on inOutputTime's SAMPLE time;
                         the host stamp is inNow, NOT inOutputTime (see Traps); driver_resyncs is
                         the kAudioDeviceProcessorOverload listener. device_lost has TWO causes,
                         IsAlive going false and the nominal rate leaving the engine's (another app
                         changed it), and both stop the IOProc and start the host-paced thread.
                         No listener block holds a sink pointer: each holds a slot index into a
                         static table and close() clears the slot on the listener queue, because
                         the HAL does not say its Remove call waits for an invocation in flight.
                         The sink_flags are all no-ops here (no hog mode). sink_coreaudio_tap is the
                         internal test hook that shows what reaches the device, and the test makes
                         its own PRIVATE AGGREGATE device to destroy (the IsAlive loss path) and
                         to get two streams from (the map across streams). The IO buffer size is
                         per device per PROCESS, so a second open at another block moves the first
                         sink's cycle; output_latency() FOLLOWS the cycle (the one backend whose
                         latency is not constant) and adds NO adapter block, because a block's
                         first frame measured within 5 frames of its own stamp. VERIFIED on a Mac
                         mini (2026-11-12, stereo devices and a 4-channel aggregate of them);
                         nobody has LISTENED to it. [backends p4]
    worklet_sink.c       Wasm Audio Worklet host (the browser): the headphone path on a PAGE, and
                         STEREO ONLY - a browser carries no array transport, so AUTO sends anything
                         wider to the offline sink the way Android does. The worklet's process()
                         callback IS the audio thread (Emscripten instantiates the module in the
                         AudioWorkletGlobalScope against the SAME shared memory), and it gets 128
                         frames always, so the fixed-quantum adapter is in the path and has its
                         easiest customer: 128 divides every sensible block, and the output buffer
                         is PLANAR FLOAT already, so the runs copy straight out like JACK's.
                         Every webaudio.h call is PROXIED to the browser main thread, because
                         `new AudioContext()` needs a Window and emscripten's handle table is a
                         per-scope JS variable. `device` is a decimal AudioContext HANDLE, so a page
                         keeps the context it created in its gesture handler and keeps the right to
                         resume it. A SUSPENDED context is the normal state and is treated as rule
                         4's host-paced degradation (silence, clocks keep advancing, device_lost
                         set), which means two pullers on one SinkQuant: they share a WAIT-FREE
                         try-lock where whoever finds it taken BAILS, never waits. The host thread's
                         quiet window is max(8 blocks, 3 x baseLatency), because a deep output buffer
                         renders in bursts as long as the buffer. Dropouts are the browser's own
                         AudioContext.playbackStats, read in health() on the CONTROL thread, and
                         measured=true only where the browser has it; late_blocks and render_ns_peak
                         are the adapter's, on a 1 ms clock. BWA_SINK_FLAG_DEEP_BUFFER = latencyHint
                         "playback" on a context the sink creates (an adopted context keeps its page's
                         hint; the XR page makes its own at 0.05). RENDER AHEAD WAS TRIED AND REJECTED
                         (2026-09-24): a render thread filling a ring, then a hybrid with a rescue
                         render in process(), both lost to rendering in process() because a Worker has
                         no priority (descheduled mid-render for 40 to 200 ms on a busy laptop, and
                         holding the non-reentrant render when a rescue was needed). The slack for a
                         slow render is the BROWSER's output buffer; NOTES.md has the table.
                         VERIFIED in headless Chrome (bindings/web/tests/run-browser.mjs, the
                         `web_browser` ctest): worklet:1 renders at the audio clock and the
                         suspend/resume handoff flips device_lost both ways. Nobody has LISTENED
                         to it. [web]
    null_sink.c          offline (no-hardware) sink: threaded silence + timestamps. [M1]
    manual_sink.c        offline/deterministic sink: no thread, the caller pumps (bwa_render_block). [M1]
    asio_sink.cpp        ASIO host: driver load, bufferSwitch, sample-pos timestamp. [M1]
    wasapi_sink.cpp      WASAPI host: the headphone profiles + the cave_both monitor, on the endpoint
                         the headphones are actually on. Shared mode by default (IAudioClient3 period;
                         a VR runtime keeps its own audio open beside us), exclusive under
                         BWA_SINK_FLAG_EXCLUSIVE. IAudioClock for the timestamp pair,
                         AUDCLNT_E_DEVICE_INVALIDATED -> health.device_lost with the sink degrading to
                         host-paced silence so the engine's clocks keep advancing. It is also what
                         finally lets cave_both open TWO devices: the ASIO SDK allows one driver per
                         process. [backends]
  spatial/
    dbap.h / dbap.c      listener-relative, constant-power DBAP gain solve. [M4]
    spcap.h / spcap.c    Speaker-Placement Correction Amplitude Panning: the smooth,
                         all-speaker, power-conserving panner. Re-solved at the tracked listener
                         like the other two (it was never fixed-observer in the engine; only the
                         layout tool's old scoring solved it at the sweet spot). Since 2026-11-30
                         the RECOMMENDED panner, seated or roaming: in one by-ear case DBAP's
                         cardioid put a source on the wall behind a near-wall listener and SPCAP
                         did not. DBAP stays the default until the rig A/B (docs/spatialization.md
                         "Which panner to pick", which also has SPCAP's open weak spots).
                         [spatialization]
    vbap.h / vbap.c      Vector Base Amplitude Panning: the hull triangle that contains the
                         source bearing carries it, at constant power. [spatialization]
    hull.h / hull.c      convex-hull triangulation of unit directions + the VBAP gains within
                         it. Pure and alloc-free; shared by allrad.c (the load-time decode
                         build) and vbap.c. [spatialization]
    allrad.h / allrad.c  All-Round Ambisonic Decoding for the diffuse layer: the SH->speaker
                         bed-decode matrix built over a virtual layer (bed_decoder = 1).
                         [spatialization]
    epad.h / epad.c      Energy-Preserving Ambisonic Decoding for the diffuse layer, same
                         shape and convention (bed_decoder = 2). [spatialization]
    cap.h / cap.c        compensated amplitude panning: projects the dual-band LOW band so the rendered
                         ITD matches a real source's for the head's CURRENT orientation. NOT a panner -
                         a modifier on whatever panner is selected, so it reduces to that panner facing
                         the source. The one place head ORIENTATION reaches the speaker path.
                         bwa_set_dual_band_cap. [spatialization]
    hole.h / hole.c      hole-aware spread floor: a source aimed where the array has NO speaker (the
                         barrel's open poles) is floored WIDE instead of split across the hull triangle
                         that closes the hole. Cached per listener like spcap/vbap; bwa_set_hole_spread. [spatialization]
    dirstage.h/.c        per-channel slewed broadband gain + RBJ high shelf, state in a caller-owned
                         struct: the DSP of align.c's tracked directivity comp (the model's two-band
                         approximation). The array-sim room deliberately does NOT share it. [directivity]
    align.h / align.c    per-speaker gain trim + delay-line output stage. [M4] Also the tracked-listener
                         re-reference (bwa_set_tracked_align): re-aims the trims from the layout's fixed
                         ref onto the live head, slewed + dead-zoned because every delay change is a
                         resampling event. Off = the exact integer tap, bit-identical. [spatialization]
    ambisonics.h/.c      3rd-order ACN/SN3D encode (+ ambi_encode_phonon, the monitor-basis encode
                         shared by steam_decode and rt's direct mode). [M5]
    ambiset.h            the ambisonic CHANNEL SETS (full + the six .amb mixed-order #H#V sets: names,
                         ACN masks, highest order). Header-only and include-free so layout.h, sound.c,
                         rt.c and the tools share it (layout.h cannot include ambisonics.h, which
                         includes it). A mixed FuMa bed is stored in its highest order's (order+1)^2 slots
                         with zeros elsewhere, tagged SoundData.chset; mix_bed picks an imported
                         decoder by that tag. [imported decoder]
  acoustics/
    fdn.h / fdn.c        directional FDN reverb bed (phonon-free; takes the reflection bus tap). [innovations]
    ism.h / ism.c        image-source EARLY reflections: shoebox mirrors, panned as point sources. [innovations]
    steam_scene.h/.c     materials occlusion: IPLScene+IPLSimulator on a sim thread (with-SDK). [materials]
    steam_reflect.h/.c   reflection bed: IPLSimulator reflections -> ambisonic IR -> SH->speaker bus tap (with-SDK). [materials]
    steam_path.h/.c      sound pathing: indirect routing -> per-voice shCoeffs -> SH-encode -> bus tap (with-SDK). [materials]
  binaural/
    binaural.h/binaural.c  head-oriented array->stereo monitor + the no-SDK cardioid decode of the
                         direct-binaural field (Steam Audio HRTF is the upgrade). [M5]
    arraysim.h/.c        the array sim's ROOM (cave_sim + cave_both's tap, always; never BINAURAL), on a
                         copy of the bus before either decoder: per channel a graphic EQ fitted to the
                         directivity model at the speaker's angle to the listener (one peaking section per
                         model band, bandwidth in octaves, gains = a precomputed interaction-matrix
                         inverse x the table, one mat-vec per retarget; Liski/Valimaki 2017; SSE/NEON eight
                         channels per pass, 80-120 us per 256-block at 26 ch x 27 bands), a distance gain
                         r0/d (ABSOLUTE: the trims divide 1/r out, the room does not) and a propagation
                         delay (d - C)/c on a fractional line creeping at 3 m/s (the Doppler is physical;
                         ring sized for 4 m of excursion, clamps past it). Never writes the bus it reads:
                         cave_both's is the array's device buffer. [directivity]
    hpeq.h / hpeq.c      headphone correction EQ: AutoEq ParametricEQ.txt -> RBJ biquad cascade on
                         the headphone profiles' final stereo (bwa_load_headphone_eq). [binaural]
    steam_decode.h/.c    production ambisonics->stereo HRTF decode via phonon (with-SDK); sums the
                         direct field into the virtual-speaker encode pre-decode. [M5] `parallax` at create:
                         the sim profiles re-encode each virtual speaker from the LIVE listener position
                         (>1 cm move, matrix ramped across the block); BINAURAL keeps the fixed encode from
                         ref, bit-identical to before.
  dsp/
    biquad.h             RBJ "Audio EQ Cookbook" coefficients, a0-normalized, Direct Form I.
                         Shared by the transmission/pathing EQ, the room EQ and the headphone EQ.
    fft.h                small in-place radix-2 FFT (double precision) for the OFFLINE DSP:
                         measurement and the Doppler probe. NEVER the audio thread.
    sos.h                speed of sound for the MEASUREMENT tools and the layout schema. Control
                         side only, never the audio thread.
    denorm.h             the software denormal guard (BWA_DENORM_FLOOR 1e-20, bwa_snap): wasm has no
                         flush-to-zero mode and rt_render sets FTZ/DAZ on x86 only. Compiled on every
                         platform. See Traps. [web]
    vec.h                the audio thread's small SIMD kernels (SSE / AArch64 NEON / plain C), each over
                         ONE contiguous bus row: closed-form gain-ramped MACs (ramp_mac, ramp_mat_mac),
                         a decode-matrix row (mat_mac), the correction FIR over a linear history
                         (vec_fir), the eight-lane biquad shared by the array-sim EQ and the directivity
                         comp (vec_biquad8), and the limiter's abs-max + clamp. dsp_test pins every one
                         against a double-precision reference. [profiling]
  tracking/
    natnet.c             OptiTrack pose ingest (off-wire, see docs/build.md). [M6]
    natnet.c (survey)    besides the head tracker: the CONTROL-SIDE survey parsers natnet_parse_bodies
                         (every body in a frame; shares the prefix walk + per-body read with the audio
                         path so they cannot drift) and natnet_parse_modeldef (rigid-body descriptions
                         WITH marker offsets, 3.0-4.5; the per-description sizeInBytes is 4.1+, a typed
                         walk before it), plus NatNetRaw, a thread-free socket session for tools.
                         natnet_resolve_name uses the same walk below 4.1: it used to assume the size
                         field from 4.0 and so never resolved a name on a Motive 3.0 (NatNet 4.0)
                         stream. [survey]
    survey.h / survey.c  (survey_fit_depth: the baffle-to-acoustic-center depth as a FOURTH unknown of a frame
                         refit over the speakers --localize MEASURED, layout = R (optical - depth aim) + t; a plain
                         rigid fit absorbs a push along the aims into its translation, so a 60 mm depth read back
                         as 14 to 61 mm. bwa_speaker_survey prints the suggested --baffle-offset-m from it.
                         Layout positions are ACOUSTIC CENTERS, decided 2026-10-02.) The optical speaker survey's math: aim = the normal of the best-fit plane through a
                         body's markers (stuck flat on the baffle; sign toward the listening point, so
                         Motive's orientation convention is moot; flatness + colinearity rejection, or a
                         configured body axis), pose averaging, a Horn frame fit + a mirrored twin fit,
                         the two-match check, spk<N>/speaker<N> name matching + --map. Pure. [survey]
    pose.h               the lock-free single-slot pose handoff (seqlock) from the receiver
                         thread to the audio thread. The ONE header that carries stdatomic.h,
                         so nothing else may include it casually (see Traps). [M6]
  calib/
    measure.c/calib.c    bwa_calibrate DSP: sweep+deconvolution, trims, trilateration, room report. [calib]
                         calib.c also carries --verify's residual math (calib_verify_residuals: arrivals
                         against the ALIGNMENT GOAL, equal at the trim point, never the layout's own
                         delay_ms, which would cancel a corrupted one) and the aiming sheet
                         (calib_aim_angles/_row, calib_write_aim_sheet: bearing clockwise from room-ahead,
                         down-tilt positive below horizontal, both projected on BWA_ROOM_*). The mic for
                         everything on the rig is the ZM-1: zylia.c's zylia_pressure_proxy pools the 19
                         capsules into one omni-like measurement (power mean, energy-weighted direct
                         share, zylia_center_arrival, dead-capsule refusal; about +/-0.25 dB of leftover
                         direction dependence against up to 16 dB for one capsule; every ZM-1 sweep
                         path TIMES the capsules with zylia_ir_tdoa, cross-correlating each capsule's
                         impulse-response window with the strongest one and refining on a windowed-sinc
                         interpolation, absolute time from the reference's own interpolated peak: DOA
                         0.02 deg worst over 96 directions in the zylia ctest, against 1.0 deg from each
                         capsule's parabola-fitted |IR| peak; calib_measure_zylia_rows is the one helper
                         that writes the refined arrivals back into each MeasureResult), and
                         calib_capture.cpp's calib_stage_signal is the engine's own align stage applied to
                         one channel, which is what --verify plays. calib_capture.cpp's calib_measure_speaker is
                         THE one-speaker capture + measurement for the trims and --verify (omni, or the ZM-1's
                         19 rows -> calib_measure_zylia_rows -> zylia_pressure_proxy); bwa_calibrate and
                         calib_view's Capture tab both call it. The tab runs trims AND verify with either mic,
                         installs the capsule table a ZM-1 run needs (its own room-axes survey, or the
                         Placement panel's by mic_track's rules) and restores the previous one afterwards.
                         `calib_view --tests` runs bwa_calibrate (BWA_CALIBRATE_EXE, set by CMake) on the same
                         simulated room and requires identical trims. `bwa_calibrate --zylia` names the MIC;
                         --trims / --verify pick the mode (bare --zylia is still the position survey). The
                         trims align delays AT THE MIC and the engine assumes the listening point, so the
                         trim run warns when the mic is more than 5 cm from Layout.ref. [calib]
                         LIVE AIMING (`bwa_calibrate --live N --zylia`, calib_view's Aim tab): one
                         speaker swept repeatedly (a 0.5 s sweep + 0.25 s tail, CAL_LIVE_*, about one
                         reading a second) through calib_live_read, the ONE reading the CLI and the tab
                         share. It reports the ZM-1 position estimate (zylia_live_position) against the
                         layout, and the aim as a peak-hold tilt meter plus an off-axis MAGNITUDE
                         (calib_aim_curve / calib_aim_invert with a bracket and "on axis (under N)").
                         One mic position cannot say which way a box points. The live tilt bands are
                         CALIB_LIVE_*_HZ (3-10 kHz against 10 kHz up), NOT --check-aim's 1-3 / 3 kHz up:
                         on the 4410A those fall 0.25 dB by 15 deg, under the 0.3 dB a reading is good to,
                         so a meter on them could not find the peak; the live pair falls 1.0 dB there.
                         THE IN-CAPTURE LATENCY REFERENCE (`--live-ref R`, the Aim tab's dropdown, CalibLiveRef
                         in calib_live_read): Via's 0.3-0.4 ms latency steps read as 10-14 cm of range against
                         a latency taken once, so each reading plays the LIVE speaker and, CAL_LIVE_REF_GAP
                         (0.5 s, the sweep length: what leaves the live speaker a noise region after its
                         tail and ahead of R's harmonics) later in one 1.25 s capture, speaker R from its
                         measured layout position (calib_asio_capture_pair); R's arrival is that reading's
                         latency. The live speaker plays FIRST so a step inside the capture always reaches
                         R's sweep; its lags end ahead of R's arrival and harmonic products
                         (measure_response_lim), and R is the single-sweep measurement at a pointer offset,
                         measured FIRST. The windows are timed from the last good reference latency, and an
                         R outside its window is searched once more unwindowed, so a step past the margin
                         is followed. The first reading is CALIB_LIVE_BASELINE (nothing to compare with);
                         more than CAL_LIVE_LAT_MOVED_SAMPLES (2) off the previous reading's latency is
                         CALIB_LIVE_LAT_MOVED; an unclean R is CALIB_LIVE_REF_BAD. None is held.
                         `--sim-latency-step N,ms[,inside]` is its simulated step. Unverified on the rig.
                         The 0 deg tilt comes from a stored REFERENCE (a speaker known on-axis, like one
                         bwa_speaker_survey confirmed) or else the file's `on_axis_db`, which
                         clf_to_json.py now exports (byte 6456 of the 4410A CF2, self-checked, omitted
                         rather than guessed). The simulator's true position and aim, on-axis response
                         and screen are opt-in (CalibSimOpts); turned on globally they would shift every
                         pinned simulated figure, and its static scratch makes the Capture and Aim tabs
                         mutually exclusive. [live aiming]
    zylia (bootstrap)    THE CAPSULE SURVEY BOOTSTRAP (no tape measure, no prior orientation): `bwa_calibrate
                         --localize rows --zylia [--track]` ranges each speaker from the pooled CENTER arrival
                         (rotation-invariant, so no survey needed); then `--capsule-survey out.json --zylia`
                         sweeps those speakers from one placement into zylia_survey, and solves the ACOUSTIC
                         array center by trilaterating the center arrivals against the speaker positions
                         (zylia_survey's own origin is NOT a measurement, see Traps); tracked, it writes a
                         BODY-FRAME survey with offset = offset_in_use + R^T (center_acoustic - center_tracked).
                         Then leave-one-out on the final solve (zylia_survey_loo): a flag refuses with exit 6
                         (calibrate uses 1-4 and bwa_validate 5; the Session tab reads every tool's codes through
                         one table), naming the speaker and a --speakers list without it; --drop-outliers drops
                         the worst one, re-solves EVERYTHING (table, center, latency), re-checks, and stops on a
                         second flag. A RANGE CHECK beside it scores each speaker's range residual from the
                         acoustic center against the MEDIAN residual (flag over 10 mm, CSURVEY_RANGE_FLAG_MM),
                         refuses with the same exit 6 and joins the one-drop rule.
                         `--ref-speakers <list>` (live aiming and the --zylia survey; the capsule survey refuses
                         it) takes the system latency from 3+ speakers' MEASURED positions: each one's center
                         arrival minus |position - center|/c, the MEDIAN used, one more than 0.1 ms off FLAGGED
                         (a different Dante latency setting, or a wrong position), no majority = exit 6.
                         --sim-speaker-latency spk,ms is its simulated outlier. `--ref` outside the two modes
                         that read it is refused (it used to be ignored silently).
                         calib_sim_zm1_* (calib_capture) is the simulated physical ZM-1, turned in its mount.
                         The tracked CLICKER (examples/clicker_track.*, calib_view's Zylia tab) makes clap
                         positions measured: a second thread-free NatNet session on the same multicast port
                         (SO_REUSEADDR; unicast would break it), clap = mean tip over the 300 ms ending 50 ms
                         before the onset, refused unless still within 4 mm. The tab saves a body-frame survey
                         when every clap was against the tracked stand, and Load re-aims one at the live pose.
    zylia.h / zylia.c    Zylia ZM-1: single-position speaker localization (TDOA + GN position) AND the
                         validation-grade estimators — active-intensity DOA, capsule integrity,
                         SRP-PHAT cross-check, comb depth (spectral ripple: what coherent multi-speaker
                         copies cost in timbre, the measurable side of SPCAP focus). [calib]
    placement.h/.c       the tracked ZM-1's placement math: center = p + R(q).offset, the gate (still within
                         clamp(tol/4, 0.5..2 mm) over 0.5 s, within tolerance on the MEAN, held 1 s), the bump check
                         (half the tolerance), the ORIENTATION half for the direction modes (the --zylia survey,
                         the live position readout, bwa_validate: place_turn_deg, place_turn_limit_deg =
                         atan(tol/2/range) floored at 0.3 deg for Motive's single-frame jitter and capped at 5,
                         the gate's window turn spread, place_bump_pose's MOVED|TURNED mask; limit 0 = center
                         only; a turn about the array center moves no center, so only this sees it), mount
                         yaw/tilt, and place_ring_fit (plane + algebraic circle through a
                         marker ring: the offset for --mount-offset ring, because Motive's centroid pivot sits off an
                         UNEVEN ring's axis), and place_move_words (an error as the installer's move in
                         room words, room-right is -x, 5 mm box / 1 mm stand dead band; the Placement panel
                         and live aiming share it). Pure, sane.h-guarded, test_placement. [placement]
    (sweep quality)      EVERY calibration sweep passes calib_measure_speaker's quality loop: an EXPECTED-
                         ARRIVAL WINDOW (calib_arrival_window: latency + distance/c with per-mode margins, 0.10 m
                         after a survey placed the speaker, 0.50 m before; the peak is searched only inside it and
                         a stronger tap outside flags the capture), the IR SNR against a POSITIVE-lag floor
                         (measure_noise_floor: before the window and after the tail, never the negative lags where
                         the sweep's harmonics sit, and less 5 ms around orders 2-4 of the arrival, which a
                         LATE arrival puts at positive lags: the 0.5 s live sweep's second harmonic leads by
                         50 ms and the ZM-1 chain is 65 ms; 40 dB, provisional), a re-sweep on either, and for the trims and
                         verify TWO AGREEING SWEEPS (1 sample, 0.2 dB). --localize agrees at 3 samples, 1 dB
                         (CALIB_LOC_AGREE_*; pass_quality resets a pass to the trims' pair). Every mode gets
                         CALIB_SWEEP_MAX_TRIES 12 (the ZM-1's Via latency steps 0.3-0.4 ms and settles over ~30 s,
                         rig 2026-11-17). Past that the trims and verify stop; localize prints a GAP for that
                         speaker at that row and goes on: a null in the ranges file, masked out of the solve
                         (cuse = have), kept by a resume, filled by --retake K. Two bounds on that: a row whose
                         first 3 speakers all gap stops the run (a dead rig, LOC_DEAD_ROW_GAPS), and a row ending
                         under 4 captures is not kept (it would cost every row its latency), so a resume retakes
                         it. Localize does NOT wait a Via step out (3 samples agree mid-settle): its fit catches it. Live aiming's peak hold takes only clean
                         readings that two in a row agree on. bwa_validate holds every cell against one silent
                         capture per placement (VALID_BG_MIN_DB 20). --sim-interferer is the simulator's truth.
                         The CLAP path is ARM, THEN ACCEPT (the first transient in a 2 s armed window; the clicker
                         arms on stillness and must leave 5 cm after a taken window), then DIRECTION from 6 claps
                         (DOA within 10 deg of a provisional survey that leaves out its own outliers), then
                         zylia_survey_loo on Solve (held-out misfit > max(3 us, 5 x the rest's residual), Drop).
    valid.h / valid.c    phantom-localization validation: render a source, measure where the array
                         actually put it (feeds/simulate/score + medians, bootstrap, matched-cell
                         contrasts). The PHANTOM arm renders through a REAL ENGINE CORE (a cached
                         RtCore + push voice, limiter off, ramps settled, deterministic timestamp --
                         the same path bwa_render_block/BWA_SINK_MANUAL drives), so every live A/B knob
                         (ValidRender: focus/density, dual-band, CAP, hole spread, tracked align,
                         spread mode/decorrelation/near spread) is sweepable and valid_simulate just
                         propagates those feeds to the 19 capsules. The PHYSICAL REFERENCE arm (drive
                         one speaker alone = a real source, so a phantom miss reads against a floor --
                         also the comb-depth floor) deliberately does NOT: no panner, no knob, no
                         engine state. It IS captured like a phantom on both backends
                         (valid_reference_feeds -> the session's CaptureFn -> valid_score_reference;
                         simulate's device is valid_propagate_feeds over the same feed buffer and
                         window the rig plays). Until 2026-10-01 the tool scored it OFFLINE even on
                         the rig, so the "floor" was the model's; valid_reference_cell, the exact
                         offline field, now survives only as the ctest baseline. valid_speaker_feeds_direct is the pre-engine builder, kept as
                         the regression baseline the ctest pins the engine render against. Also
                         stimulus selection (broadband or a tone, analysis band follows). Drives
                         bwa_validate. [validation]
test/                  ctest suite; targets are prefixed test_* (test_smoke, test_rt_core, test_rt_feature,
                       test_dsp, ...) so the built tools (bwa_*) and the tests sort apart in the bin dir.
                       The rt test is split: test_rt_core (concurrency/lifecycle spine) + test_rt_feature
                       (spatial-feature DSP toggles), sharing test/rt_test_util.h. xval_data.h is
                       GENERATED (tools/xval) — don't hand-edit.
tools/android/         run-tests.ps1: ctest cannot drive an Android target, so this pushes
                       libbw_audio.so plus the test executables to /data/local/tmp/bwa over adb and
                       runs each one there, mapping the skip code 77 through. It reads the test list
                       out of the build dir's CTestTestfile.cmake, so it and ctest cannot disagree
                       about what the suite IS. [backends p3]
tools/phonon/          build-phonon.sh: THE phonon recipe (env-driven: BWA_PLATFORM, BWA_ARCH,
                       BWA_STAGE_DIR, BWA_CMAKE_FLAGS, BWA_ART). Two callers and no second copy of
                       the steps - the composite action .github/actions/build-phonon, and
                       cibw-before-all-linux.sh, which builds phonon INSIDE the manylinux container
                       that links the Python wheel (a composite action runs on the runner, so it
                       cannot). cibw-before-all-macos.sh is the universal2 side. [python wheels]
tools/ci/              build-engine-manylinux.sh: the LINUX engine, built, ctested and installed as
                       an SDK INSIDE the manylinux_2_28 image. A manylinux wheel needs a glibc-2.28
                       engine and ubuntu-latest carries 2.39, so CI used to build two Linux engines
                       and ship the one nothing had tested. Only the engine step is containerized -
                       MATLAB and the Godot toolchain do not install in AlmaLinux 8 and do not need
                       to, since a binding compiled on the runner against a glibc-2.28 shared object
                       is an ordinary ABI client. [engine sdk]
tools/wasm/            wasi-sdk.toolchain.cmake + build-wasm.sh: the wasm32 build. TWO toolchains and they
                       are not interchangeable: wasi-sdk (wasm32-wasip1-threads, plain clang, a STATIC
                       libbw_audio.a plus the offline test binaries, 33/33 under wasmtime) is the
                       offline leg (meant for CI, but NO CI job runs it yet: ci.yml and pages.yml are
                       Emscripten only); Emscripten with -pthread is the browser leg (Web Audio + Workers;
                       35/38 under node with the wasm phonon staged, the three reds being `os` and
                       `idle`, control-on-main-thread blocking waits, and `fuzz_api`, a phonon throw
                       aborting the module because the wasm phonon has exceptions off). The
                       toolchain file names the four link flags a run needs and what breaks without each;
                       the shadow-stack one is the trap below. Null and manual sinks only: the AudioWorklet
                       sink is the HOST's job. os_posix.c is the shim (BWA_OS_NO_SCHED + wasi socket stubs),
                       following the Android precedent. Decided 2026-09-21: faithful two-thread over
                       SharedArrayBuffer, control on a Worker, COOP/COEP accepted. The files:
                       build-wasm.sh (THE engine recipe for wasm32: wasi-sdk or emsdk, BWA_WASM_PROXY=1
                       for the -sPROXY_TO_PTHREAD shape the decision wants, CMAKE_MAKE_PROGRAM forwarded
                       for a host whose ninja is off PATH, ctest under a 600 s per-test timeout because
                       a broken wasm test hangs rather than fails), wasi-sdk.toolchain.cmake,
                       build-web.sh (THE shippable-page recipe: BWA_WITH_WORKLET + BWA_BUILD_WEB, staged
                       into bindings/web/dist/, three.js fetched by fetch-web-vendor.sh with sha256
                       pins) and gen-abi.mjs (the web binding's raw layer + export list, from the
                       header). docs/web.md. [wasm]
tools/directivity/     clf_to_json.py: the speaker vendor's CLF simulation file (.cf2; the Genelec 4410A's
                       is on its product page) -> the layout's `directivity` block (27 bands x 37 angles of
                       off-axis loss, axisymmetric). The CLF binary is UNDOCUMENTED: the layout was decoded
                       from that one file (30 bands, 72 x 37 balloons, on-axis at polar 0, a placeholder
                       37th entry) and the script REFUSES to write unless the decoded -6 dB half-angles
                       agree with the file's own coverage lists in 12 of the 15 bands that have one and
                       the measured-band count matches those lists (a zero region ahead of the balloon
                       matches the structural test too). Stdlib only. examples/genelec_4410a_directivity.json
                       is its output. Three consumers: bwa_calibrate's trim re-aim (calib_directivity_corr
                       -> calib_solve_corr, the mic's bearing -> the listening point's, applied to the
                       DIRECT share only: sqrt(f r^2 + 1 - f), f = measure.c's gated direct_frac); rt.c's
                       directivity_track -> align.c's slewed gain + HF shelf (bwa_set_tracked_directivity,
                       ON by default, identity at ref, clamped +6/+10 dB, skipped with the rest of the
                       align stage in BWA_PROFILE_BINAURAL); and the array-sim room's SIMULATED loss
                       (arraysim.c: each virtual speaker's ABSOLUTE loss toward the listener at the model's
                       FULL resolution, a per-band graphic EQ, on a COPY because cave_both's monitor reads
                       the array's device buffer). The comp is two bands and the audition is not, so the
                       audition plays the comp's two-band residual (monitor test: 6.4 dB at 16 kHz, 45 deg
                       off a 4410A). The trim re-aim needs the mic's REAL position: the CLI applies it only
                       with --mic, and calib_view's Capture tab only once the user edits the mic field
                       (which defaults to the layout's listening point). Speakers carry an `aim`; absent = toward ref. The
                       aim is the one input nothing else verifies, so `bwa_calibrate --localize
                       --check-aim` fits each box's real axis from the localize captures' DIRECT-sound
                       tilt (band_direct, 1-3 kHz vs 3 kHz up: CALIB_AIM_*_HZ, on both the measurement and
                       the model side; calib_check_aim refuses under 8 deg of bearing spread;
                       `--simulate --sim-aim-error N` is its self-check; it prints the whole-response fit
                       beside the gated one, so the dilution shows). `--simulate --sim-room [absorption]`
                       (calib_capture.cpp) puts a shoebox around the array: 24 image sources, each carrying
                       the model at its own departure angle, plus a deterministic diffuse tail, so the gate
                       and the direct share have something to act on; the calibrate_sim_room_aim and
                       _trim ctests pin a gated fit of about 20 deg with a smaller whole-response one (21 vs 14 measured), and direct shares below 1.
                       [directivity]
tools/layout/          gen_dome.py: the playgrounds' default array, a 24-speaker dome evenly spread over
                       the sphere ABOVE the floor. Writes examples/dome_24.json and the Godot addon's
                       copy (playground/dome_24.json) - regenerate, never hand-edit either. Stdlib only.
tools/decoder/         ambdec_to_json.py: an AmbDec preset (.ambdec, version 3; what the Ambisonic Decoder
                       Toolbox writes) -> the layout's `bed_decode` block, the IMPORTED bed decoder
                       (BWA_DECODE_LAYOUT). Expands the channel mask to 16 ACN columns, converts N3D/FuMa
                       input scaling to SN3D, folds order_gain and xover_ratio into the rows, matches AmbDec
                       speakers to layout INDICES by direction from the listening point (5 deg, unambiguous,
                       --map to pin), names the set from the mask (full1/full2/full3 by ORDER, since a
                       decoder's order gains fit one order, or one of the six .amb mixed sets), refuses the
                       rest. `--into` adds or replaces one decoder per set, so ADT's per-order presets go in
                       one file at a time. /opt/nfeff_comp is NOT applied by the engine: a printed note and
                       an engine-ignored `nfeff_comp` field. Stdlib only.
                       test/ambdec/convert_test.py (+ fixture.ambdec, layout.json) is the `ambdec_convert`
                       ctest. Format facts: OpenAL Soft's core/ambdec.cpp reader + docs/ambdec.txt (no
                       official spec), and the ADT-written presets OpenAL Soft ships. [imported decoder]
tools/xval/            gen_reference.py: cross-validation golden generator (scipy SH / l1-LP VBAP /
                       qhull AllRAD / bilinear RBJ / lfilter) -> test/xval_data.h for the xval ctest.
                       Needs numpy+scipy; ctest itself does not (the header is committed).
bindings/
  unity/               P/Invoke + Engine/Emitter (see docs/integration.md). The Engine (order -100)
                       does only the duplicate check, the Instance claim and Room Origin in Awake;
                       the cluster ownership decision (OwnsAudioPredicate) and the native bring-up
                       run in Start (StartNow(), idempotent), because a cluster toolkit such as
                       MiddleVR also wakes at -100 and Unity does not order a tie. Engine.Decided is
                       the pending state components wait on (ForComponent); Play/PlayAt/PlayLoop/Stop
                       made before Start are HELD and run at its end, only while the Engine is
                       enabled. DESK FALLBACK (both bindings): fallbackProfile (None/Binaural/
                       CaveSim) + its own sink/device/flags, taken only when bwa_device_present says
                       the primary is not listed, never after a failed bwa_start, never on a
                       non-owner, and gated to the Editor or a development build (Godot: the editor
                       only, because "Export With Debug" defaults on). A listed device that lands on
                       the silent null sink under AUTO logs an error saying the fallback did not
                       trigger. Unity skips the NatNet connect on the fallback and follows the
                       listener Transform or the main camera.
  godot/               GDExtension (godot-cpp, opt-in -DBWA_BUILD_GODOT=ON): addons/bw_audio/ is the
                       drop-in addon (which CONTAINS playground/, the Godot port of
                       examples/playground.cpp, so the demo ships with every install), demo/ the
                       self-checking test scenes (CI fixtures, never shipped). No 1:1 shim — each call lives on the class owning
                       its handle (BwaEngine / BwaSource → BwaEmitter, BwaPushSource / BwaBed), plus
                       BwaMaterial, Bwa{Acoustic,Dynamic}Geometry, BwaRoomBox, BwaSpeakerView.
  python/              nanobind extension (opt-in -DBWA_BUILD_PYTHON=ON; scikit-build-core wheel via
                       `uv build --wheel`). TWO layers, unlike the other two bindings: bw_audio._bwa
                       is the RAW 1:1 ABI (C name minus the bwa_ prefix, C field names, C units) and
                       bw_audio is a thin Pythonic layer over it (Engine context manager, Sound /
                       Source / PushSource / Bed / Listener, exceptions from bwa_result). The one
                       EXCLUSION is bwa_set_output_capture — its callback runs on the audio thread
                       and an interpreter must never run there (invariant 1, and docs/backend-development.md
                       says so for this binding by name); the manual sink + render_block is the
                       offline path, handing back a READ-ONLY numpy view of the engine's own planar
                       buffer with no copy. The GIL is released around the blocking/IO calls and
                       render_block; the one-control-thread rule gets a runtime guard here (Python
                       makes threads cheap where a game loop made the rule free). pyproject.toml
                       points scikit-build-core at the REPO ROOT with BWA_BUILD_PYTHON=ON, never at
                       bindings/python — the ASIO and phonon lookups resolve against
                       ${CMAKE_SOURCE_DIR} and a top-level project here would silently ship a
                       no-SDK, no-ASIO engine. The package version is BWA_VERSION from the header,
                       so a wheel cannot claim a version the library is not. Audience: PsychoPy
                       (Psychtoolbox is MATLAB and Octave, and gets the MEX below).
  matlab/              ONE classic-C-MEX gateway (opt-in -DBWA_BUILD_MATLAB=ON), for Psychtoolbox.
                       Two layers like python's: bwa_mex is the RAW 1:1 ABI, dispatching on a
                       SUBCOMMAND STRING (`bwa_mex('source_play', h, src, snd, false)`) because that
                       is PsychPortAudio's own shape and this audience reads it without being told;
                       +bwa is the class layer (Engine / Source / PushSource / Bed / Sound /
                       Listener / ClockBridge, plus Const for the enums) carrying the SAME
                       auto-commit model the python layer has, in the form MATLAB can express
                       (beginFrame/endFrame plus an onCleanup-based frame()). Same one EXCLUSION,
                       bwa_set_output_capture, kept as a subcommand that REFUSES with the reason so
                       a reader finds it where they looked. The API pin is the whole portability
                       story: the classic C MEX API is what OCTAVE implements, so one source builds
                       for both interpreters — but they need different BINARIES (different mexext,
                       different compiler), staged apart under bin/<matlab|octave>/<platform>/ and
                       picked at run time by +bwa/setup.m. The one-control-thread rule is free here
                       (a MEX call runs on the interpreter's main thread), so what needs care is
                       LIFETIME: mexLock while any engine is live so `clear mex` cannot unload the
                       gateway under a running audio thread, and mexAtExit stops + destroys the rest.
                       render_block hands back an [nframes, channels] single matrix, a COPY where
                       python's is a view (an mxArray cannot alias engine memory) — one memcpy and no
                       transpose, because the planar block IS column-major for that shape. Octave's
                       classdef support is partial and the layer is written to the intersection; the
                       one construct that BITES rather than failing to parse is a reference cycle
                       (Octave refcounts handle objects), so Engine.listener is DEPENDENT and not a
                       stored object pointing back.
  web/                 JS/ES-module binding (opt-in -DBWA_BUILD_WEB=ON, Emscripten only; built by
                       tools/wasm/build-web.sh into a self-contained bindings/web/dist/ with no
                       bundler and no server-side step). TWO LAYERS like python's: src/raw.js is the
                       RAW 1:1 ABI (C name minus bwa_, C units) built from src/abi.js, which is
                       GENERATED from the header by tools/wasm/gen-abi.mjs along with the
                       -sEXPORTED_FUNCTIONS list - so the layer cannot drift and the module cannot
                       carry a call it never heard of. src/engine.js is the thin idiomatic layer
                       (Engine / Sound / Source / PushSource / Bed / Listener, the same auto-commit
                       model python's has). Same ONE EXCLUSION, bwa_set_output_capture, absent from
                       BOTH layers rather than present-and-refusing. The one-control-thread rule is
                       STRUCTURAL here: the engine pointer lives only in the control Worker, and the
                       page reaches it through src/client.js over a small typed postMessage
                       protocol. The PER-FRAME path is a SharedArrayBuffer frame slab plus ONE
                       message (pose + N moved source positions + one commit), because a message
                       per call spreads one visual frame's writes across several audio blocks, which
                       is exactly what CMD_COMMIT exists to prevent. TWO TOPOLOGIES, and the second
                       is a measured deviation from docs/web.md's decision: "worker" (the default,
                       every sink but WORKLET) and "main" (the ONLY one where the AudioWorklet sink
                       can open, because new AudioContext() needs a Window and emscripten proxies
                       none of its Web Audio). example/ is a one-button page + serve.mjs, the tiny
                       COOP/COEP node server a local try needs. tests/ runs under node against the
                       SHIPPED module (-sENVIRONMENT includes node for that). [web]
  unreal/              two UE 5 plugins and their test host (Win64; built and tested against UE 5.8).
                       BwAudio/ is the binding: Source/ThirdParty/BwAudioLibrary is the engine as an
                       External module (header + import lib + DLL, all STAGED build output; the DLL is
                       delay-loaded by full path and its major.minor checked against the header in
                       BwAudioModule.cpp), Source/BwAudio the runtime (no 1:1 shim, like Godot: each call
                       lives on the class owning its handle), Source/BwAudioEditor the CAVE Rig item, the
                       file picker and the Details status. FBwaRoomFrame (BwaRoom.h) is the ONE seam:
                       Unreal LH/Z-up/cm -> room is (x,y,z) = (-Y, Z, X)/100 and q = (Y, -Z, -X, W), and a
                       mesh KEEPS its index order (Unreal's front normal is the reverse cross product).
                       ABwaEngine (a level actor) owns the handle; UBwaSubsystem (a world subsystem) is
                       the per-world locator and the frame hook. Bring-up runs in OnWorldBeginPlay, before
                       any actor's BeginPlay; the pump runs on FWorldDelegates::OnWorldPostActorTick (after
                       every tick group AND the camera manager), with OnWorldTickEnd covering a paused
                       world. Ownership: FBwaCluster::OwnsAudioPredicate, else the IBwaClusterProvider,
                       else yes. BwAudioNDisplay/ is that provider for nDisplay, a SEPARATE plugin so
                       BwAudio links no nDisplay: the primary node owns audio, the root actor is the room
                       origin, failover is NOT followed. nDisplay names its root actor in StartScene,
                       AFTER every BeginPlay and before the first tick (it spawns one at the first
                       PlayerStart when the level holds none), so the engine holds the registration
                       log line and the listener binding until IBwaClusterProvider::IsRoomOriginPending
                       reads false (bounded, 2 s); the bring-up itself does not wait. test/ is
                       run_unreal_tests.cmake plus the host project it stages and
                       stop_scratch_processes.ps1, which stops the editor a timed-out launch leaves
                       behind (matched by image name AND the scratch folder on the command line, so no
                       other Unreal process can match) (the suite pumps the MANUAL sink itself, so it is
                       lockstep, not wall-clock; -DNDISPLAY=ON adds a real two-node cluster probe, launched
                       twice: ownership, then a rehearsal). Raw audio files live
                       in Content/BwAudio and must be staged NonUFS for a packaged build.
                       MACHINE SETTINGS: FBwaMachineSettings (BwaTypes.h) is ONE struct in two places.
                       UBwaSettings::Machine is the project's (Project Settings > Plugins > BwAudio,
                       DefaultGame.ini as one Machine=(...) value): profile, layout file, sink, device,
                       sink flags, sample rate, block size, the desk-fallback group, the NatNet
                       connection, and the two measured latencies (PosePredictionSeconds,
                       DisplayLatencySeconds: frozen at bring-up like the rest, so NOT live-tunable in
                       PIE). ABwaEngine::Machine
                       is a level's own copy, used only while bOverrideProjectSettings is on (off by
                       default), and then it replaces the project's AS A WHOLE, never per value. Room
                       Origin, the listener (bFeedListener included), the room box, reverb and the live
                       knobs stay on the actor. The command line wins over
                       both: -BwaProfile=, -BwaSink=, -BwaDevice=, -BwaLayout= ("default" = the default
                       device / the built-in grid), -BwaDeskFallback. FBwaCommandLine::Parse +
                       FBwaEffectiveSettings::Resolve (BwaStatics.h) are the rule, PURE, and
                       ABwaEngine::GetSettings is the one reader: frozen at bring-up, re-resolved on
                       each call before it (the Details status and the editor's debug view read it).
                       A switch that cannot be used (bad value, EMPTY value, the same switch twice with
                       two values, ANY other -Bwa* switch, and a -BwaLayout file that is not on disk,
                       which BringUp adds on the OWNING node only, because the pure rule reads no
                       disk, Binaural would otherwise run the default grid, and a launcher gives every
                       node the same switches while the file may be on the audio machine alone) is an
                       error and NO engine starts, which is
                       why the test host's probe switches are -HostProbe*. The parser walks
                       FParse::Token, NOT FParse::Value: Value stops an unquoted value at ',' or ')'
                       and does not look inside a quoted argument. (On Windows LaunchWindows.cpp
                       rewrites "-K=a b" to -K="a b" before FCommandLine is set, so both quotings
                       arrive alike there; the parser takes either.) One "[bw_audio] settings:" line
                       at bring-up states every value with its source, on EVERY node. The rig item
                       leaves a new engine on the project's settings and writes the project's Layout
                       File instead (FBwaCaveRig::AdoptLayoutFile). CLUSTER REHEARSAL: the desk
                       fallback on a cluster node needs UBwaSettings::bDeskFallbackOnCluster or
                       -BwaDeskFallback (never a level: the struct has no such field), the node must
                       have DECIDED that it owns audio, and the build must not be Shipping whatever
                       bFallbackOnlyInDevBuilds says; the DESK FALLBACK line is then an Error that
                       says CLUSTER REHEARSAL. TEST TRAP: the automation framework lowers a message a
                       test registered with AddExpectedError to Verbose BEFORE any output device sees
                       it (errors and warnings go through GWarn, which is the framework's filter), so
                       FLogCapture reads an expected error as "Log:" and cannot assert its level.
                       EDITOR: FBwaProjectCheck::IsCompanionMissing (nDisplay enabled, BwAudioNDisplay
                       not, no provider and no OwnsAudioPredicate) feeds the engine's BwAudio Status
                       and Check Project, whose fix is IProjectManager::SetPluginEnabled +
                       SaveCurrentProjectToDisk (what UAssetGuideline does; edits the .uproject, needs
                       a restart). UNREAL'S OWN
                       AUDIO: there is no project setting for "no audio device", only -nosound, and a
                       plugin CANNOT add that switch. Unreal reads it when it pre-initializes the
                       audio device manager at EDelayedRegisterRunPhase::IniSystemReady
                       (AudioDeviceManager.cpp), one step BEFORE the EarliestPossible plugin modules
                       load. Appending -nosound from StartupModule was tried (2026-11-30): the plugin
                       logged it and Unreal opened its device anyway. What works: the BwAudio module
                       (PreDefault, ahead of UEngine::Init) sets the console variable
                       au.AudioMixerModuleName to a name that is no module, in a game process only
                       (never the editor or a commandlet; -enablesound or
                       UBwaSettings::bTurnOffUnrealAudio=false keeps Unreal's audio). Unreal's audio
                       init then FAILS on purpose ("Audio Device Manager Initialization Failed!", a
                       warning on every launch) and it runs with no device manager. Not identical to
                       -nosound: FApp::CanEverRenderAudio() stays true. On an editor executable with
                       -game, the Platform Audio API editor preference overrides the variable. The
                       cluster probe and the packaged game are launched WITHOUT -nosound and must
                       log both lines; -DPROBE_EXTRA_ARGS=-DeterministicAudio turns that check red.
                       Do not move the module to a later loading phase. The ini route (a blank
                       [Audio] AudioMixerModuleName) also silences the editor and can be SAVED from
                       memory, and UE4's AudioDeviceModuleName is not read in 5.8.
                       DISTRIBUTION: tools/unreal/pack.ps1 stages both plugins as SOURCE plus the
                       Windows engine into build/unreal/plugins and zips them (bw_audio-unreal-<ver>.zip,
                       unzip into Plugins/); a tag also publishes that stage to the `unreal` branch,
                       tagged unreal/v<ver>, for a submodule under Plugins/. The pack loads the DLL and
                       refuses a header of another version. BwAudioNDisplay.uplugin says
                       "EnabledByDefault": false, because Unreal enables anything it finds in a
                       project's Plugins folder and this one drags nDisplay in; the plain suite keeps
                       the companion in Plugins/ unlisted and fails if Unreal mounted it. CI packs but
                       CANNOT COMPILE the plugins (no Unreal on a hosted runner): the compile check is
                       the suite run with -DPLUGINS_FROM=build/unreal/plugins on a machine with UE.
cmake/                 bw_audioConfig.cmake.in + bwa_bindings.cmake. The first is the package config
                       the ENGINE SDK installs (`cmake --install <build> --prefix <sdk> --component
                       bwa_sdk`), which is how a binding links a PREBUILT engine instead of
                       compiling one: `-DBWA_ENGINE_SDK=<sdk>` at the root compiles nothing under
                       src/, imports `bwa::bw_audio` from there and includes the bindings only. The
                       second holds the three binding add_subdirectory blocks in ONE macro, because
                       both root modes call it and a second copy would let one mode gain a binding
                       the other has not. In-tree, `bwa::bw_audio` is an ALIAS of the real target,
                       so a binding never asks which mode built it. [engine sdk]
docs/                  Specs. Start here.
examples/              mic_track.h/.cpp: the tracked ZM-1 shared by bwa_calibrate --track, bwa_validate --track and
                       calib_view's Placement panel: NatNet open (gated on NN_STATUS_LIVE), the offset source
                       (body-frame survey, --mount-offset x,y,z, ring, or 0), capsule re-aim, the scripted
                       --track-sim stand (its truth from its own quaternion code, never placement.c), and the
                       console gate/bump loop. --track-sim-twist N turns the scripted stand 2 deg about the
                       array center (no center moves); calib_view's poller runs a center gate and a direction
                       gate on the same poses, and only the Aim tab's position readout uses the second. Only DIRECTION modes (the --zylia survey, the live position
                       readout, bwa_validate) need a body-frame survey: the pressure proxy and
                       zylia_center_arrival do not change when the array rotates.
                       calib_session.h/.cpp: the Session tab's model and runner (calib_view's FIRST tab): rig
                       day Stage 2 as subprocesses of the tested tools (frame -> localize -> capsules -> [aim in
                       the Aim tab] -> trims -> verify -> grid -> validate) in one session folder; each step
                       writes a NEW file (as_built.json, capsules.json, trims.json, grid.json) and the plan is
                       never written. session.json records each step's consumed and produced files with the
                       producer's run number and an FNV-1a hash, which is what makes a later step stale or
                       blocked; one session.log. bwa_calibrate --sim-truth and bwa_speaker_survey
                       --require-frame exist for it. Its UI tests are their own ctest, calib_view_session.
                       The tab has native pickers, an ASIO driver dropdown, a localize grid with per-row
                       retake, and one exclude list it passes to localize, trims, verify and the grid
                       (bwa_calibrate --exclude; the capsule survey gets the complement). A new session
                       defaults to the rig when an ASIO driver is installed. Every bwa_* exe carries
                       cmake/bwa_utf8.manifest (UTF-8 code page), so non-ASCII paths work in argv.
                       speaker_survey.c = bwa_speaker_survey: the camera-visible speakers' rigid bodies
                       (named spk<N>) -> aim, position, and whether Motive's frame IS the layout's room
                       frame (--write copies aims into a layout copy; --simulate is the rehearsal and the
                       speaker_survey_* ctests via test/speaker_survey_check.cmake, which asserts on the
                       report AND the exit code, since PASS_REGULAR_EXPRESSION ignores the exit code).
                       cave_layout.json (see docs/layout-schema.md); minimal.c (the client lifecycle),
                       ambisonic.c (beds: AmbiX/FuMa load, rotate/tilt, renderer + max-rE A/B),
                       streaming.c (disk streaming + push sources), convenience.c (the convenience
                       tier: shared/async assets, bwa_source_desc, group + scene stops, each part
                       naming the core calls it replaces) — console walkthroughs, built every build.
third_party/           asiosdk/ (GPLv3 option, fetched not committed), steam-audio-source/ (submodule) + steam-audio-artifacts/ (built phonon SDK, static archives per platform); dr_wav + cJSON are
                       fetched by CMake (FetchContent, pinned) — see third_party/README.md.
```

## Build

Target: **Windows** is production (ASIO is Windows-only; the Digiface is Windows/macOS). CMake.
Linux is a second host: JACK and ALSA are device backends there (docs/backend-development.md phase 5).
**Android** is a third: AAudio is a device backend there (phase 3), stereo only, cross-built with
the NDK against API 26 or later - `tools/android/run-tests.ps1` runs the suite on a device or
emulator, and docs/build.md's "Android" section has the toolchain. CI cross-builds both ABIs in its
own `android` job and ships them as their own artifact (`bw_audio-android-<ver>`); both bindings carry
the arm64-v8a library, and the `package` job takes it from that job rather than cross-building one of
its own. It carries phonon too now, built per ABI by the same composite action; nothing in either
binding's packaging changed for that, because phonon is linked STATICALLY and lands inside the
engine library (which costs 0.4 MB -> 7.0 MB stripped on arm64).
**macOS** is a fourth: CoreAudio is a device backend there (phase 4), at any width the device has
outputs for. It links two system frameworks and needs no SDK. Do not bake any backend's assumptions outside its own `*_sink` file.

The `linux` and `macos` jobs SHIP the same way since 2026-09-15: each builds its own Godot
GDExtension (both flavours) and uploads a standalone engine artifact (`bw_audio-linux-x64-<ver>`,
`bw_audio-macos-universal-<ver>`, the latter a UNIVERSAL x86_64+arm64 build) plus a fixed-name
`linux-pack-input` / `macos-pack-input` the `package` job downloads. So both bindings now carry FOUR
platforms' engine libraries and a tagged release has NINETEEN assets (nine of them Python wheels,
see below; the nineteenth is the Unreal plugins zip, added on the unreal-dev branch and not yet
through a tagged run).

BUILDING AND PACKING ARE TWO JOBS since 2026-09-16. `windows` builds and tests the Windows engine
and every binding that links it, waits for NOTHING, and ends by uploading its own fixed-name
`windows-pack-input` the way the other three jobs do. `package` is the one that waits (`needs:
[windows, android, linux, macos, wheels-linux, wheels-macos, wheels-windows]`): it compiles nothing, downloads the four pack inputs plus
the release wheels, packs the Godot addon, the Unity package, the Unreal plugins and the MATLAB
toolbox, and on a tag cuts the release. The per-platform engine artifacts are uploaded by the jobs that built them, so
they survive a packing failure. Two consequences in the scripts: the windows job now builds the
`template_release` Godot flavour itself (the pack used to), and `tools/godot/pack.ps1` has a
`-WindowsFrom` switch beside its three cross-platform ones. Two wrinkles worth knowing: the Godot addon keeps the Linux engine
library in `bin/linux/` because Android's has the same file name (the extension finds it through an
`$ORIGIN` run path), and the macOS binaries are UNSIGNED and un-notarized, so a downloaded addon or
package needs its quarantine flag cleared before either editor loads it.

```
cmake -S . -B build -A x64      # default generator = newest installed Visual Studio
cmake --build build --config RelWithDebInfo
ctest --test-dir build -C RelWithDebInfo      # runs the full test suite (test_* targets)
```

**Two root modes, and ONE engine per platform.** A plain configure is the above. With
`-DBWA_ENGINE_SDK=<dir>` the root compiles NOTHING under src/ - no engine, no test, no tool - and
instead imports `bwa::bw_audio` out of an install tree a previous build wrote
(`cmake --install <build> --prefix <dir> --component bwa_sdk`), then includes whichever bindings
are enabled. The component matters: the same tree carries raylib's install rules and the Python
binding's, and an unfiltered install mixes all three into one prefix. Both modes hand the bindings
the one name `bwa::bw_audio` and take the engine file from `$<TARGET_FILE:bwa::bw_audio>`, and the
repo root stays the CMake source dir either way, which is what lets pyproject keep
`cmake.source-dir = "../.."`; a wheel reaches SDK mode through
`uv build --wheel -C cmake.define.BWA_ENGINE_SDK=<dir>`. This exists because each binding used to
pull the engine in as a source dependency: a desktop CI job compiled the engine for its ctest run,
again for each of the two Godot flavours, and again inside the wheel build - four binaries that
were only meant to be the same. CI now installs the SDK right after ctest and configures every
binding against it, and each staging step asserts the file it staged against the SDK's. The Linux
engine is built inside the manylinux_2_28 container (tools/ci/build-engine-manylinux.sh) so the
release wheel and the tested binary are the same file; the wheels jobs build no engine and no
phonon, so each `needs` the desktop job that installed its SDK (THREE jobs sharing one step list
through a YAML anchor since 2026-12-07: `needs` is per job, not per matrix leg, and the one matrix
job made the Linux wheels wait for Windows). Local test counts do not change - configure
everything in one tree and you get the same suite. What changes is CI's per-tree split: the engine
tree registers 82 on Windows at full options and 52 off it, and each job's bindings tree registers
the binding tests alone.

**Current state (M6 + occlusion).** The engine builds `bw_audio.dll` and the full ctest
suite — 82 tests with the Steam Audio SDK, 77 without (the 5 SDK-gated ones are `reflect`,
`bake`, `path`, `dynmesh`, `steam_decode`) — a count that INCLUDES `ambdec_convert` (the AmbDec
converter's Python test, registered wherever CMake finds a Python 3 interpreter and never when
cross-compiling, so Android and wasm keep their counts and a host with no Python 3 reads one
lower in every desktop count below; added 2026-10-15, the CI counts with it are UNVERIFIED), the four GUI-tool suites
(`calib_view`, `calib_view_session`, `layout_tool`, `playground`), the nine `validate_*` runs (four plus `validate_track_settle`/`_bump`/`_twist`/`_ref_capture`/`_background`), the ten calibrate CLI runs
(`calibrate_sim_room_aim`/`_trim`, `calibrate_verify_omni`/`_zylia`, `calibrate_zylia_trims`,
`calibrate_aim_sheet`, `calibrate_live_zylia`, `calibrate_zylia_localize`, `calibrate_capsule_survey`,
`calibrate_sweep_quality`; `calibrate_exclude` and `calibrate_utf8_path` came after them on 2026-11-18,
so every Windows count in this section is two higher than written; `denormal` came on 2026-12-07
on EVERY platform, so every count in this section, on every platform, is one higher again, and
`commit_stamped` on 2026-12-08 the same way, one more, and `doppler_stamped` the same day, one more
again: `test_doppler_fft --stamped quick`, about 45 s on the dev box, run on Windows only so far, and
`flyby_mod` on 2026-12-09, one more again, also run on Windows only), the six tracked-placement runs (`calibrate_track_settle`/
`_ring`/`_bump`/`_refuse`/`_survey`/`_twist`) plus `calibrate_grid_rows`, the twelve optical-survey tests (`survey` plus eleven `speaker_survey_*`),
and the four
`example_*` runs (the console examples driven with `--tests`: offline sink, short waits), all
under their build flags. On Linux or macOS at the DEFAULT options it is 47: `calib_view`
and the ASIO capture tools are WIN32-only targets there, which drops the viewer's suite and the
`validate_*` and seventeen calibrate runs on top of the SDK-gated five, and `layout_tool` + `playground` sit behind
`BWA_BUILD_PLAYGROUND`, which defaults OFF. Android is 35 at the defaults: the eleven
`speaker_survey_*` runs need a host CMake to drive them (`if(NOT CMAKE_CROSSCOMPILING)`), so only
`survey` comes along. Those two GUI tools are NOT Windows-bound (raylib + rlImGui +
imgui and nothing else, since 2026-09-21) - turn the option on in a Linux tree and their suites come
back, for 54 with phonon and 49 without (MEASURED as 40 / 35 on Ubuntu 22.04 / gcc 11.4 before the
survey's eight). They need a DISPLAY:
a WSLg or X session, or `xvfb-run ctest` (software GL passes both suites). Android runs its 35
through `tools/android/run-tests.ps1` rather
than ctest, because the binaries are the device's. **Linux, macOS and Android now stage phonon
too** (CI builds it per platform into `lib/linux-x64` / `lib/osx-universal` /
`lib/android-arm64` + `lib/android-x64`), so the count there is **52** on Linux and macOS and
**40** on Android: the defaults plus the SDK-gated five. Linux was verified locally at 38/38 (before
the survey's eight) against a static phonon built
with gcc 14.3; Android is verified locally too, 37/38 on an x86_64 emulator (the red is `os`'s
sleep-lateness bound, which a no-SDK library of the same commit misses identically); macOS is
verified locally both ways (2026-11-12, a Mac mini: 47 registered without phonon and 57 with it and
Octave, one red each time, `ambdec_convert`, because the system Python there is 3.9 and the
converter calls `Path.write_text(newline=...)`, which is 3.10). That local phonon came from
`build-phonon.sh`'s Makefiles branch, taken when there is no Xcode.app; CI builds it with Xcode. Phases 4 and 5 added no
target - the CoreAudio, JACK and ALSA sections live inside
`test_audio_sink`, and on a box with no device, no server and no card that one test reports SKIPPED
rather than passing. The UTF-8 path work added three (`utf8_path`, `idle`, `cave_both`), on every
platform. `-DBWA_BUILD_PYTHON=ON` adds four more on top of whatever the rest of the flags give
(`python_bindings` plus `python_example_minimal` / `python_example_offline_render` /
`python_example_live_onset`), so the full-options Windows tree is 86 and the default Windows tree
56; `python_bindings` reports SKIPPED rather than failing when pytest is missing, because a C
developer should not need it. The `minimal` example is the SAME demo in every binding since
2026-09-22 (a hand-spelled LCG click orbiting the head, docs/integration.md "The minimal
example"), so a change to the stimulus is a change to five files plus the web page.
`-DBWA_BUILD_WEB=ON` is EMSCRIPTEN-ONLY and adds four (`web_bindings`, the node tests against the
module that was just linked, 32 of them as of 2026-09-22 including the per-profile master-gain pin
and the XR frame seam; `web_browser`, the AudioWorklet sink driven in headless Chromium;
`web_playground` and `web_xr`, the two demo pages driven the same way, each with a `--site` mode
that drives the STAGED copy with its content-addressed dist), each SKIPPING rather than failing
when node or a browser is missing. It changes no desktop count, because a desktop configure
refuses the option with a status line. The two page checks are load-sensitive (a 4 ms meter tick
against a 2 ms click): one ran red while the full native suite ran beside it and green twice
after, so run them alone before believing a red.
`-DBWA_BUILD_MATLAB=ON` adds up to FIVE PER INTERPRETER it finds (`<matlab|octave>_tests` plus
`_example_minimal` / `_example_offline_render` / `_example_live_onset` /
`_example_AudioTunnel3DDemo_bwa`), so a Windows box with both MATLAB and Octave installed reaches
92 (82 + 10) and 96 at full options (96 registered, 2026-10-15); a Linux or macOS box with Octave
alone reaches 57 (52 + 5) and with both 62 (52 + 10). Each suite exits 77
(SKIPPED) when the MEX for the running interpreter
was not staged, and neither half is registered when its toolchain was not found at configure time -
ctest cannot run a MATLAB test with no MATLAB. In CI BOTH MEX files are built INSIDE each desktop
job (so each links that job's own engine, backends intact) and the `package` job assembles all six
into ONE toolbox folder, bin/{win64,glnxa64,maca64} each holding that platform's pair plus the ONE
engine library both load, shipped as its own release asset. Every desktop job installs its own
Octave (apt on Linux, chocolatey's `octave.portable` on Windows, homebrew on macOS), configures
`BWA_BUILD_MATLAB=ON` before the engine build, and runs the four `octave_*` tests through ctest:
that is the 56 the linux and macos jobs report, and on Windows 86 registered with 82 run (the four
GUI suites need a display). MATLAB's four never run under ctest in CI - the license exists only
inside matlab-actions' run-command, so each job drives them there instead. Those MATLAB steps are
UNVERIFIED LOCALLY - no runner MATLAB is
reachable from here, so they follow mathworks/ci-configuration-examples. The Windows Octave build
IS verified locally (Octave 10.1.0, the four tests green), and so is the macOS one (Octave 11.3.0
from Homebrew, Apple silicon, the five tests green, 2026-11-12). CI also
builds a `cp312-abi3` WHEEL on each of the three desktops, installs it into a fresh venv, and runs
that same pytest suite from the INSTALLED wheel rather than the source tree - shipped as
`bw_audio-python-<platform>-<ver>`. Those three are the FAST GATE and are tagged for the runner
that built them AND for the one interpreter the step pins, so none of them is a release asset; a
separate set of three jobs (`wheels-linux` / `-macos` / `-windows`) builds the NINE a RELEASE ships with cibuildwheel, on all three desktops
(`manylinux_2_28` in a container, macOS `universal2`, Windows in place with nuget-installed
CPythons). Three per platform: `cp310` and `cp311` version-specific, `cp312-abi3` covering 3.12 and
every later Python, which is nanobind's stable-ABI floor; 3.10 is the language floor, set by the
pinned nanobind's own `Requires-Python`. cibuildwheel's Windows `delvewheel` repair is turned OFF -
it fails on this wheel and a working repair would mangle the engine's filename out from under
`os.add_dll_directory`. The wheels jobs are also why the phonon recipe is now ONE
script, `tools/phonon/build-phonon.sh`, that both the composite action and the container's
before-all call - a composite action runs on the runner, and a wheel's phonon has to come from the
image that links it. `rt.c` is the concurrency
spine (two SPSC rings, voice + sound tables, commit snapshot, generation handles, retire-ack)
and the whole `bwa_*` API forwards to it. Spatialization (the DBAP/SPCAP/VBAP gain solve,
layout load, per-speaker align), calibration (`bwa_calibrate`, the Zylia capsule survey),
validation (`bwa_validate`), and OptiTrack tracking (`natnet.c` + the seqlock pose handoff)
are all implemented and covered by the off-hardware test suite.

Four subsystems gate on `BWA_HAVE_STEAMAUDIO` (phonon built from the vendored submodule and
linked STATICALLY since 2026-09-15 — four archives under
`third_party/steam-audio-artifacts/lib/<platform>/`, nothing beside the engine at runtime):
`steam_decode.c` (the production HRTF monitor upgrade), `steam_scene.c` (automatic occlusion +
transmission EQ + directivity), `steam_reflect.c` (the reflection bed), and `steam_path.c`
(sound pathing). A no-SDK build is fully viable: the simple-pan binaural monitor, ISM early
reflections + the FDN late tail for reverb, and manual occlusion cover the same ground. What
it loses is automatic occlusion, pathing, and the real HRTF monitor.

Channel count is runtime. `BWA_MAX_CHANNELS` (64, `bw_audio.h`; `sink.h`'s `BWA_CHANNELS` is an
alias) is the CAPACITY, a transport fact (an ASIO/MADI/Dante endpoint carries 64), not a rig
detail. The layout's speaker count (4..BWA_MAX_CHANNELS) is the ACTIVE count, fixed per engine
instance and threaded through the rt core, sinks, monitor, and FDN. `bwa_get_channel_count()`
reads it back. `BWA_DEFAULT_GRID` (26) is the built-in 3x3x3-minus-center grid that runs with no
layout_path. A failed explicit layout load leaves `bwa_create` usable on that grid (reason via
`bwa_last_error`), but `bwa_start` refuses it with `BWA_ERR_LAYOUT` - only `layout_path = NULL`
runs the default grid. The capacity and the default grid are DIFFERENT numbers since the cap went
26 -> 64: never use one where you mean the other. Tests that build a core with no layout use
`BWA_DEFAULT_GRID`; fixed arrays use `BWA_MAX_CHANNELS`; loops use the active count. The rig
starts with 24 and may grow to 36, which is a layout file, not a recompile. The three playgrounds
(native, web, Godot) default to a generated 24-speaker DOME (`examples/dome_24.json`, from
`tools/layout/gen_dome.py`), not the default grid: argument > ./cave_layout.json > dome > grid.

The three GUI tools are on the imgui stack — `calib_view` on imgui + implot + implot3d (win32 +
d3d11, so WINDOWS-ONLY, and it links the ASIO capture shells too), `layout_tool` and `playground`
on rlImGui (a raylib 3D scene under imgui panels, and PORTABLE — they build and pass on Linux) —
and each has a `--tests` suite that drives the real UI under ctest.

For the feature-level catalog — every `bwa_*` call and what it does — see docs/api.md's
"Feature overview". NOTES.md holds the historical per-feature narration this section used to carry.

Remaining: the by-ear headphone check (HRTF quality), and live Motive verification of the
tracker path (parser + lifecycle are tested off-wire). See docs/hardware-validation.md.

## Traps

Regression-preventing gotchas. Each has bitten before or guards a real invariant:

- **A level check cannot see a missing interaural TIME difference.** phonon's NEON `float4::round`
  reinterprets where it meant to convert, so it never rounded, and its one caller (`wrapPhase`) set
  every bin of the bilinear-interpolated HRTF to a phase of plus or minus pi. On every ARM and wasm
  build (Apple silicon, the Android headsets, the browser) the per-voice convolution kept its level
  difference and spectrum and had an ITD of exactly 0, and every laterality test passed, because
  they all compare ear energies. Found 2026-11-12 from a by-ear report on a Mac ("no spatial
  percept"); x86 was never affected. `third_party/patches/phonon-neon-round.patch` fixes it (the same line as upstream PR #591, open) and
  `test_steam_decode` section 6b measured the delay with an impulse (0.54 ms patched, 0.00 without).
  Since `phonon-hrtf-interpolation.patch` the per-voice path no longer calls `wrapPhase` (the
  ambisonic paths still do), and 6b guards the delay that patch puts back instead: on x86 0.60 to
  0.65 ms at 85 degrees by peak pick (0.65 and 0.68 by cross-correlation), which it asserts, and 0.58 to 0.60 on the exact interaural axis, which it
  only prints, because the axis is singular (docs/spatialization.md, "Known limits").
  Two things it did not change: the no-SDK decode is a level pan with no delay by construction, and
  phonon's AMBISONIC binaural decode (cave_sim, and any spread share) is built from minimum-phase
  HRIRs, so it measures only about 0.15 ms at 90 degrees. `bwa_minimal` now says so when it runs on
  the simple pan.
- **Blending two HRTFs far apart tears the phase, and every level test passes it.** The built-in
  set has no data in an 84-degree wedge under the head. Blending its two end rings by angle
  (`phonon-hrtf-elevation-wrap.patch`) removed a 13 to 15 dB flip, but on stock phonon, which
  interpolates UNWRAPPED phase, mid-gap up to 53 percent of the bins from 500 Hz up sat in
  antiphase with both ends: two responses unwrapped onto different turns average to half a turn
  off. Levels were clean. The broadband ITD jumped up to 82 us per 2 degrees and IACC fell from
  0.58 to 0.37. Only a broadband ITD (cross-correlate an impulse) or a per-bin phase check sees
  it. The wrap needs `phonon-hrtf-interpolation.patch`, and `test_steam_decode` 6e reads level
  AND ITD across the gap.
- **Flush-to-zero is an x86 mode, so a decaying filter is a late block everywhere else.** `rt_render`
  sets FTZ/DAZ on x86 only. wasm has no such mode, and in the browser a click train through the
  occlusion EQ turned 0.3 ms blocks into 2 ms blocks once per click: the tail went subnormal and then
  ran through the spread share's 16 SH channels and the HRTF FFT (web playground, medium boundary
  scene, 2026-12-07; a 1e-25 noise floor on the input removed every spike, which is the quick test
  for this class). `src/dsp/denorm.h` is the software guard, compiled on every platform. It has two
  halves and both are needed: every recursive state is snapped under 1e-20 at the end of its chunk,
  and a stage that feeds more DSP also flushes its output rows (`vec_snap`). The state snap alone left
  491 subnormal samples in the SH field, because a tail crosses from the floor to the subnormals
  inside one block. The FDN is snapped per sample, since its state is seconds of delay line. A new
  IIR state on the audio thread goes into `VOICE_IIR_MONO` / `VOICE_IIR_BED` (rt.c) or gets its own
  snap, and `test_denormal` runs with the hardware flush off (`rt_set_hw_denormal_flush`) to check
  it. On x86 the cost is invisible, so only that test and a `-DBWA_DENORM_NO_HW` bench build can see
  a missing guard. Native reproduction: 1775 us p99 without the guard, 150 with it (docs/profiling.md,
  "Denormals"). In wasm under node (the emsdk 6.0.10 container, the web module through the manual
  sink, same scene, same source with `-DBWA_DENORM_NO_SOFT` against without): 2.0 to 3.3 ms worst
  block per second with the guard compiled out, 0.2 to 0.6 with it. Not run on ARM
  or in a browser yet, and `vec_snap`'s NEON branch has never been compiled.
- **"No local Emscripten" is false on the dev box: `wslc` runs the pinned emsdk container.** `emcc`
  is not on PATH, and a claim that the browser leg "needs a Pages deploy" went out on that check
  alone. `wslc run --rm -v <snapshot>:/snap -v <out>:/out emscripten/emsdk:6.0.10 ...` with
  `tools/wasm/build-web.sh` builds the web module in about 2 minutes against the wasm phonon staged
  under `third_party/steam-audio-artifacts/lib/wasm32`. That archive is a local build nothing
  refreshes: the one staged until 2026-12-09 was dated 2026-09-22, predated
  `phonon-neon-round.patch` (per-voice ITD 0) and went unnoticed for a month. After any change
  under `third_party/patches`, rebuild it with `tools/phonon/build-phonon.sh` in the same
  container (about 20 minutes) before trusting a binaural result. Build from a tar snapshot inside the
  container and stage to a directory outside the repo: a bind-mounted build dir breaks
  FetchContent's rename on a Windows host, and the script regenerates `abi.js` in the source tree.
- **A publish slot the audio thread clears on create drops what the caller published for the new
  handle.** `CMD_SRC_CREATE` reset the occlusion slot "for the prior occupant", but the slot is gated
  on the whole handle, so that publish was already inert, and the clear instead wiped any publish
  made between `rt_source_create` and the drain: manual occlusion set on a new source's first frame
  was lost until the caller changed it. It hid for months because the tests it broke could not fail:
  the zero-band EQ test and two bench rows published before their first render and so never ran the
  EQ at all. Found 2026-12-07 when the denormal test's occlusion would not take. The one stale case
  the gate cannot see is the 16-bit generation wrapping onto an old handle, and `alloc_handle` drops
  that on the control thread. Rule: a test of a published value asserts that the value TOOK (a level,
  not only "finite").
- **Doppler turned commit timing into pitch; the fix is timestamped snapshots played in the past,
  not prediction.** The delay target used to be the committed distance: a staircase whose step
  TIMES are the drain times (rounded to the block, bunched when a device pulls blocks in a burst,
  late after a hitch) behind a 2-pole smoother, so timing came out as pitch wobble. A 7.8 m/s
  fly-by on 60 Hz frames and 256-frame blocks: 0.8 cents rms on time, 3.2 pulled 2048 frames at a
  time, 8.8 at 4096, 30 worst on a 100 ms hitch (a short-frame spectrum cannot see it, an
  instantaneous-frequency probe can: `test_doppler_fft --wobble <f> <block> <fps>`, and `--matrix`
  for 540 schedules). Since 2026-12-07 `bwa_commit` stamps each commit on the control thread
  (`rt_commit_stamped`; no stamp on the manual sink or before start, where a commit's time is the block
  that drains it), CMD_COMMIT files a snapshot (rt.c `DopClock`, per-voice `dop_hist`), and the
  target is the snapshots interpolated at a playout time a little behind the newest: the longest
  interval plus the worst lateness over 4 s plus 2 ms (24 ms at 60 Hz on 256), capped at 150 ms.
  Never worse in the 540 cells; 0.1 to 0.2 cents where the staircase had 1 to 9; hitches after the
  first play through; the FIRST hitch still stalls (26 cents). `rt_set_doppler_snapshots(c, 0)` is
  the old target, for the probe and the tests only. A dead-reckoned target was tried first the same
  day and lost on the headphone paths. What the two attempts taught:
  a predictor that switches on and off steps its output by the prediction, and interpolating in
  the past has no such state. An estimate that learns only from samples that fit it has wrong
  fixed points it never leaves; the playout delay learns from EVERY commit (a windowed maximum).
  Never compare the two threads' clocks: stamps against stamps, frames against frames, and steer
  the offset between them. A measured sum (lateness and interval coinciding) breathes on a slow
  beat (256-frame blocks in 480-frame pulls); bound the two separately and add them. An interval
  past the cap is a GAP, not a cadence: learned, a 1 s stall held the pitch 150 ms late for the
  next 4 s. The ramp inside a block is the closed form here too: `ds += step` at a delay of 500
  rounds the same way 256 times, a 0.03 cent sawtooth. A probe's timing model must be physical:
  a "late commit" row that moved the stamp and not the drain showed the snapshots losing where
  they win. And sweep block size, device period, frame rate and commits per frame before believing
  a timing estimator (the dead reckoning's table was one of each). Even that sweep had an edge an
  independent review walked off: it stopped at 144 fps, a 100 ms hitch is 15.4 of those frames,
  and the ring holds 16 snapshots; at 240 Hz the ring filled and one segment was stretched over the
  rest of the delay, a 90 ms chord that cuts every turn in the path (the reviewer's model: 0.2
  cents to 1.0, 9 worst). The ring now thins itself to an even share of the delay. A fixed-size
  history needs a test at more events per window than it holds, and on a path that TURNS:
  positions are interpolated, so a straight line at constant speed is exact on any chord and the
  first version of that test passed with the thinning disabled. The same review found `tracked` meant "a tracker is attached",
  not "it has published": a silent Motive put the committed listener outside the snapshots.
  Unverified by ear, on a real device, on ARM.
- **Glide is PER SOURCE and OFF by default (`bwa_source_set_glide`, 2026-12-09).** Placing every
  source from the Doppler snapshots was built first as the default, and a review threw it out: a
  set position no longer landed on the next block (53 to 107 ms late for a commit-on-change
  client), a teleport swept through the head (+15 dB), and one hitch held placement 107 ms
  late for 12 s. Glide voices have their own placement clock (rt.c `off_p`), a 100 m/s jump
  rule (3 m at 30 Hz is 90 m/s and still glides). A play is COLD (on its commit, as glide on is)
  except a retrigger of a HEARD voice (CMD_PLAY's `heard`: playing, first block mixed, gate open,
  no stop or pause of voice, group or engine; a play earlier in the SAME drain that found it heard
  counts, `Voice.heard_drain`, because behind a deep pull two frames' plays share a drain and the
  second used to start cold, -253 cents a block): a pooled Doppler source that joined its history
  swept 50 to 250 cents, and a moving source starting from silence pays a one-delay hold (31 mm
  at 2 m/s) instead. The listener is live for every voice: a
  listener read at the placement time was built and cut the same day (the listener history
  has no jump rule, so a listener teleport read +13 to +18 dB), and a rider now trails by
  34 mm rms (56 worst) at 3 m/s. `test_flyby_mod --hash` beside the HEAD DLL matches on 216 glide-off scenes (a 28-seed multi-voice A/B in review matched too). A
  modulation metric passes a FROZEN source: pair it with a motion floor. The binding spellings:
  `SourceBase.glide` / `Glide` (Unity), `BwaSource.glide` (Godot), `bGlide` / `SetGlide`
  (Unreal, NOT COMPILED), `setGlide` (web, both layers); Python and MATLAB have `glide` too.
- **The client's frame time is public, `bwa_commit_stamped(e, frame_time_seconds)`, and NO
  BINDING PASSES ONE BY DEFAULT (2026-12-08).** The four engine bindings first stamped every
  frame with a host clock, and the owner turned that into an opt-in the same day, on the
  numbers: with the engine's own stamp the snapshots already read 0.1 to 0.2 cents, a frame
  time buys about 0.4 in the live case (a commit 0 to 5 ms late), and what a host clock can do
  to it costs more than that (8 to 30 cents for one step or stall played through, 17 to 36 for
  a restart behind 2048- to 4096-frame pulls, and 14 of 1468 true-clock clients scoring worse
  over a whole pass than with no frame time: 8 behind 4096-frame pulls, 6 at 30 Hz with commits
  up to 5 ms late). A feature whose failure mode
  is larger than its gain does not get to be a default. The switches: `Engine.stampFrameTime`
  (Unity), `BwaEngine.stamp_frame_time` (Godot), `ABwaEngine::bStampFrameTime` (Unreal),
  `engine.frameTime = true` (web client); the three web pages pass no time and have no UI for
  it. ONE RULE IN ALL FOUR: a provider is an opt-in by itself (its time is used whatever the
  switch says), the switch selects the built-in clock while no provider is set, and with
  neither the call is the plain `bwa_commit`. Each suite pins the default and both ways in.
  Where it is worth turning on: an offline render on the manual sink with large blocks, and a
  commit that trails its frame by a varying few ms when the clock is clean real time. Where it
  is not: deep device pulls, a host clock that steps or is scaled, Godot's summed delta under a
  clamped or fixed step.
  The engine's own stamp is when `bwa_commit` was CALLED, so a commit made a varying time after
  the frame it animated carried that as pitch (0 to 5 ms: 0.47 cents rms), and the manual sink,
  with no clock, rounded frame times to the block (0.69 at 256/60, 1.94 at 1024/30). With the
  frame's own time all of them read 0.05 to 0.08 (`test_commit_stamped`, `--report`, `--live`). It
  schedules nothing, which is why it is not `_at`. Seconds on any clock: engine.c counts from the
  first time it saw (`cst_base`, biased so 0 stays "no stamp") and `rt_commit_client` carries an
  epoch. rt.c keeps each CLOCK as its own timeline (`RT_CLOCK_NONE` / `_ENGINE` / one id per
  client epoch) and restarts the playout when the id changes. What the client clock taught:
  a client's clock can STEP where the engine's cannot, and the playout delay's "gap" rule only
  looks at intervals, so a stamp an hour ahead left the playout waiting an hour. The first rule
  for that (a lateness outside the window by more than the 150 ms cap restarts) was tested with
  steps of 1000 s only, and an independent review found the step UNDER the cap was the worst
  clock there was: forward 100 ms read 29 cents and held the delay at the cap for 8 s, because
  nothing saw it. Test a threshold rule just below its threshold, not only far past it. The
  same review found a slow frame counted twice with a frame-start stamp: the commit is late AND
  the next stamp interval is long, and the delay is their separately bounded sum (100 ms: 142
  where 122 covers it). A separable bound counts one event twice when the two terms are not
  independent; the interval is now the smaller of the stamp interval and the arrival interval,
  on every clock. The rules now (rt.c `dopc_commit`, THE CLIENT'S CLOCK): a stamp earlier than
  everything in the 4 s window by max(half the delay, one interval + 2 ms) restarts, but only
  in a drain where the stamps JUMPED (a stamp interval longer than every interval in the
  window, plus 2 ms, so never while the window holds no interval), with all the commits of one
  drain judged against the window as it stood before the drain; a stamp
  earlier than the LAST one restarts only when the cap leaves its lateness no room; two commits
  running that are late past the cap restart; a commit later than the window's LATEST by more
  than the cap less one interval is a gap and is not learned. What writing
  them taught: a restart is a teleport by speed x delay, so a rule that fires on a TRUE clock
  is worse than the step it hunts, and two rules did (a 100 ms frame behind an 85 ms device
  pull is "late past the cap"; a frame rate 0.1% off the pull period wraps the lateness by a
  whole pull, early or late, and stays there). `test_doppler_fft --stamped` renders 1468
  true-clock clients and requires 0 restarts and no steady loss past 0.25 cents against the
  engine's stamp; its quick form (194 clients) is the `doppler_stamped` ctest, and
  `test_rt_feature` check 13 pins a dozen of them. A second review the same day deleted three
  parts of the rules with every test green, and what that taught: A HARNESS WHOSE FIRST FRAME IS
  ALWAYS ON TIME CANNOT SEE A START-UP RULE. The wait after a restart (then 16 commits and 1 s)
  could be removed because every scripted client committed frame 0 at time 0. With late first
  frames no wait is 186 restarts in 66 of 194 clients. The first repair was a shorter counter
  (4 frames and 50 ms) with a re-arm on an arrival gap (a 4 s pause empties the window: 16 of
  40 phases restarted on 512/60), coalesced commits counted once, and a fallback interval for a
  client slower than the cap (5 commits a second: a restart every 30 to 60 s). A mutation run
  on THAT showed three of the four parts unpinned, because TWO FIXES FOR ONE FAILURE HIDE EACH
  OTHER: the re-arm and the fallback each passed every test with the other deleted. Deleting
  the fallback as the redundant one then broke a client NO test had: a slow first frame that
  lands alone before a 4096-frame pull (one lateness of 16 ms in the window, the next pull's
  frames from 85 ms down to 2). A SURVIVING MUTATION IS DEAD CODE OR A MISSING TEST, AND YOU DO
  NOT KNOW WHICH UNTIL YOU CAN SAY WHAT THE LINE WAS FOR. What all four parts were for is one
  sentence, and it is the rule now: the margin is an interval, so with no interval in the
  window there is no rule. No counter, no timer, no re-arm: a restart, a long pause and a slow
  client all leave the window without one. The half-delay term of the margin was the last
  survivor, and it is there for the PRICE as much as for any true clock (a 30 ms step behind a
  4096-frame pull is 12 cents played through and 38 restarted), so a test that reads cents
  holds it. AN EARLY ARRIVAL IS NOT A STEPPED CLOCK: judging a drain as a whole fixed the
  deep-pull step and made two TRUE clocks restart that had not before, a queue that clears
  (commits 40 ms behind their frames, then on time) and a device that drops 43 ms of audio,
  because both leave every later lateness lower, as a step does. A copy of the reviewer's own
  probe found it (0 restarts on the rules it had reviewed, 6 on the fix); no test of mine had
  a lateness that FELL for good. What tells a step apart is the stamp interval, so the rule
  asks for that too (0.4 cents played through where a restart was 11), and the wait fell out
  of the same condition. RERUN THE REVIEWER'S PROBES ON THE FIX, not only the tests the fix
  came with. A
  RESTART COSTS SPEED x DELAY, NOT A CONSTANT: "4.7 cents" was the shallow client's figure (17
  behind a 2048-frame pull's 61 ms, 36 behind a 4096's 104 ms), and every row that prices or
  places a restart needs the pull depth in it. Behind a deep pull the forward-step rule was
  also wrong, because the commits of one drain were judged one at a time against a window each
  of them moved (a 60 ms step behind 2048 restarted in 7 of 12 phases of the pull, 12 now). And
  a gap test measured from the window's EARLIEST counts a deep pull's own spread as the stall:
  measured from the latest, one rule fixed both the 140 ms frame (150 ms of delay for 4 s with
  the frame's time, 25 with `bwa_commit`) and the cells behind 4096-frame pulls where the
  frame's time lost to the engine's stamp. Never run two probe processes in one directory:
  `test_doppler_fft` writes its tone into the cwd and a shared file corrupted a whole sweep.
  What is left: two true clocks still restart (a device dropout of 150 ms or more, by "earlier
  than the whole cap", and a queue that clears ON a slow frame, which shows both signs of a
  step: 22 cents where the slow frame alone is 21); a forward step shorter than the margin is
  not told from a skipped frame with a quick one after it (8.4 cents at 20 ms), and a clock
  that stands still for under 150 ms reads as one slow frame (30 cents at 100 ms), and one that stops for 130 to 150 ms and then runs on that far behind
  gets the squeeze the backward rule exists to prevent (12.6 ms of delay, 0.44 rms for 4 s:
  no stamp goes backward and no commit is late past the cap); the table is in `bw_audio.h`. `rt_doppler_playout_lag` counts from the
  window's earliest stamp, so after a backward step it reads the step for 4 s while the real
  delay is unchanged: fit the lag from the audio (`test_commit_stamped`) before believing it.
  A time that is not finite makes that call a plain `bwa_commit`, which is another clock, so
  each one costs two restarts: a NaN every 37th frame read 1.6 cents, worse than no time at
  all, and the cheaper rules (reuse the last time, extrapolate from arrival) each hid a bad
  clock instead. Both calls in every frame is the same thing all the time: 0.82 rms, worse than
  never stamping (0.69). Before `bwa_start` the commit lands and the time is ignored: the first
  half is pinned only because the test ends on the commit under test (only the LAST commit
  before start can be told from a dropped one), and the second half still has NO test that can
  fail. The binding suites for Unity, Godot and Unreal pin the time each binding COMPUTED (a
  diagnostic), not that `bwa_commit_stamped` was the call; only MATLAB has a pin (the gateway
  rejects a non-scalar). The web slab is a seqlock now (`protocol.js`): the Worker read the
  frame in place while the page could be writing the next one. A DELTA PROTOCOL CANNOT SKIP A
  FRAME: the slab carries only what moved, so the first seqlock, whose reader gave up on a frame
  it could not read whole, lost that move for good. The host now publishes the last sequence it
  applied (`SLAB_ACK`) and the client keeps an entry (and the pose) in every frame until a
  sequence at or after its write is acknowledged. `PROTOCOL_VERSION` is checked both ways at
  INIT, because a cached page beside a new Worker read the old layout without a word. The
  validating read is a compareExchange: a plain load after non-atomic copies is not ordered
  under the JS memory model, and breaking it stays GREEN on x86, so that one has no test here.
  In the bindings the hard part is the HOST clock (the built-in one behind each switch), which
  must be the one the motion is smooth in AND real, unscaled time. Unity has it
  (`Time.unscaledTimeAsDouble`).
  Unreal's is `UWorld::GetRealTimeSeconds` and not `FApp::GetCurrentTime`, which stands still in
  a test host that ticks the world by hand. Godot has no frame-start readback at all: `BwaEngine`
  sums the `_process` delta with `Engine.time_scale` divided out, and the scale a delta was made
  with is the one read at the TOP of the iteration, so a script that sets `time_scale` in its own
  `_process` had the frame divided by the wrong one until the tick step was used to tell the two
  apart (`demo/frame.gd` changes it both before and after the engine in a frame). Python and
  MATLAB stamp nothing for you. Providers: `Engine.FrameTimeProvider` (Unity),
  `BwaEngine.frame_time_provider` (Godot), `FBwaCluster::FrameTimeProvider` (Unreal),
  `engine.frameTime` as a function (web client). The Unreal edits, the switch and its two tests
  included, were NOT COMPILED (no UE on the machine that wrote them), so the floors of 82 and
  85 are counted by hand; `Time.captureFramerate`, a paused Unity editor, nDisplay's
  primary-node clock and `XRFrame.predictedDisplayTime` on a headset are unchecked.
- **Laterality checks must never drive DC.** A DC-driven `steam_decode` laterality assertion had
  inverted polarity (the default HRTF's per-ear DC gains oppose its audible ILD), mis-diagnosed a
  correct encode, and shipped a left/right mirror that only a by-ear report caught. Drive tones,
  never DC. See NOTES.md.
- **Walk the planar bus CHANNEL-major, never frame-major.** Every large win of the 2026-10-03
  profiling pass was this one shape: a per-sample loop whose inner loop runs over channels at a row
  stride of n. `mix_voice` panned that way at 3 to 4 cycles per MAC (the bus may alias the voice, so
  each ramped gain also round-tripped memory); the limiter's two frame-major passes were half an idle
  block; and `align`'s correction FIR, a masked ring read per tap, took 1.9 ms of the 5.33 ms block at
  24 speakers x 512 taps (156 us over a linear history). Write the serial per-sample chain into a
  contiguous row first, then one vectorized pass per channel (`dsp/vec.h`), in chunks so the rows stay
  in L1. Two corollaries: a ramp is the closed form `g0 + k*st`, not a running `g += st` (a loop-carried
  add that cannot vectorize), and scratch rows are packed at the chunk stride, because rows 32 KB apart
  all land in the same L1 sets. Measure with `bwa_bench_situations` interleaved against the old build
  (docs/profiling.md, "Comparing two builds"): sequential runs on a laptop drift 2x.
- **`isfinite()` is not a range check — finite-but-absurd is its own defect class.** `isfinite(3e38)`
  is TRUE, so the whole reject-non-finite guard family passes it, and then `bus * 3e38` OVERFLOWS to
  Inf. Gains are sticky, so every later block overflows too, and the Inf reaches the align delay line
  and the room-EQ biquads, whose IIR state holds it past any later correction. `test_fuzz_api` seed
  12648430 found this on master gain. Any new value that SCALES the bus needs a magnitude cap, not
  just a finite check. Note this is invisible to a reviewer scanning for missing guards — the guard
  is right there.
  The same defect then turned up on POSITION, which is worth stating separately because the
  overflow step is different: nothing multiplies a coordinate by the bus, but EVERY spatial solve
  begins by SQUARING a coordinate difference (`dbap.c`'s dist2, the spread frame's normalize, the
  ISM path length), so `dx*dx` on a 3e38 is +Inf before any downstream guard sees a number it could
  reject, and the Inf/Inf or Inf*0 of the normalize that follows is NaN — which the gain ramp
  `x + (t - x) * k` can never expel. `test_fuzz_api` seeds 126 / 142 / 185 found it on the listener
  pose. Corollary: a value DERIVED from a bounded one is not automatically bounded. An ISM room
  dimension is not a coordinate but `ism.c` mirrors the source across it (`2*plane - src`), so an
  absurd-but-finite room is an absurd IMAGE position that reaches the panner the same way.
  There are now THREE magnitude caps in this family, all in `rt.h`: `BWA_MAX_GAIN` (+80 dB, anything
  that scales the bus), `BWA_MAX_SAMPLE` (+30 dBFS, any sample entering from outside) and
  `BWA_MAX_COORD` (1e6 m, every room coordinate), plus `BWA_MAX_ROOM_DIM` derived from the last as
  the factor one image-source mirror multiplies through. `sane.h` spells the checks
  (`bwa_finite_clamp` / `bwa_finite_bounded` / `bwa_finite3_bounded`) with the bound as a REQUIRED
  argument, so "I checked finite and forgot the magnitude" stops being expressible — use them.
- **`powf(base, exp)` with a negative base and a NON-INTEGER exponent is NaN**, and one NaN
  poisons a whole normalized gain vector. `spcap.c`'s lobe `0.5 + 0.5*cos` rounds to ~-5e-8 for an
  antipodal speaker, which was harmless for as long as the focus exponent was the integer 12 and
  silenced *every* default-grid SPCAP solve the moment focus became geometry-derived (12.70). The
  lobe is clamped at 0 now. Any exponent that stops being a literal integer re-opens this class:
  clamp the base, do not trust the caller's range.
- **Publish-then-flag needs the reader to acquire the flag FIRST.** `rt_set_spcap_focus` stores
  focus/density and then release-bumps `RtCore.pan_gen`; `rt_render` must acquire `pan_gen` *before*
  loading the knobs. Read in the other order it is not a memory-model subtlety but a plain
  program-order interleaving (it bites on x86): a block pairs the NEW generation with the OLD value,
  stamps every voice current, and swallows the change until the next bump, so the last set of a
  slider drag silently never takes. Same rule for any future live knob that uses a generation
  counter, and note this is untestable single-threaded, so the ordering comment is the guard.
- **`/experimental:c11atomics`** is required on MSVC for every file that includes `stdatomic.h` —
  wired per-file in CMake, where source properties are directory-scoped so one entry covers every
  target compiling that file. The list is `rt.c`, `stream.c`, `assets.c`, `fdn.c`, `natnet.c`,
  `engine.c`, `null_sink.c`, `profile_self.c`, `steam_scene.c`, `steam_path.c`, `steam_reflect.c`,
  plus `test/os_test.c`, `test/natnet_test.c`, `test/audio_sink_test.c`,
  `test/rt_feature_test.c` and `test/flyby_mod_test.c`. Miss one and the error is a confusing `<stdatomic.h> is not yet
  supported`, pointing at the header rather than at the missing flag. The list is deliberately
  MSVC-only, so a platform sink MSVC never compiles stays off it however many atomics it carries:
  `jack_sink.c`, `alsa_sink.c`, `aaudio_sink.c`, `coreaudio_sink.c` and `worklet_sink.c` all use
  `stdatomic.h` and none belongs there.
- **`pose.h` is the one HEADER that carries `stdatomic.h`, so nothing else may include it
  casually.** Its seqlock moved off the Interlocked intrinsics onto C11 atomics (Boehm 2012: the
  payload fields are relaxed atomics, and fences carry the ordering), which means every translation
  unit that includes it needs the MSVC flag. `rt.h` and `natnet.h` therefore FORWARD-DECLARE
  `PoseSlot` — include `pose.h` only where `pose_read`/`pose_write` are actually called, or the
  flag spreads to twenty-odd files. Two consequences worth knowing: `_Atomic` is not C++, so
  `pose.h` gives C++ the type as opaque and `examples/validate.cpp` reads the pose through
  `natnet_read_pose` instead; and the payload is no longer memcpy-able, so a caller that used to
  seed `slot.p` directly must go through `pose_write` or stop seeding (rt.c's readback did the
  latter — `rt_read_pose` already falls back to the active fields).
- **Nothing in `src/` outside the `*_sink` files may call the OS directly.** `src/os/os.h` is the
  seam (threads, sleep, `os_sleep_until_ns`, the monotonic clock, mutex + rwlock, thread priority,
  `strdup`/`strcasecmp`, UDP sockets, `BWA_EXPORT`), with `os_win.c` and `os_posix.c` behind it.
  It must stay C++-includable, because `sink.h` includes it and the two C++ sinks include
  `sink.h`: no `<stdatomic.h>`, no `<windows.h>`, no `<winsock2.h>` in that header, ever. The .c
  files use C11 atomics directly instead. Tests may include `src/os/os.h`; examples are client code
  of the public ABI and use `examples/portable.h` instead.
- **A self-paced loop waits on an ABSOLUTE deadline, never a relative sleep.** `os_sleep_until_ns`
  exists because a relative sleep is computed from a clock reading that is already stale, so its
  error accumulates block after block. It also removes the reason the null sink used to call
  `timeBeginPeriod(1)`, which is SYSTEM-WIDE in effect: a visual-only tool that happened to open
  the offline sink held the whole machine at a 1 ms timer tick. Device-paced paths (the ASIO
  callback, the WASAPI event wait) keep their own wait — the device is the clock there.
- **An ALSA "macro" can be a library CALL.** `snd_pcm_hw_params_alloca(&hw)` looks like pure
  stack arithmetic and expands to `alloca(snd_pcm_hw_params_sizeof())` - a symbol like any other,
  and one of three (`_status`, `_hw_params`, `_sw_params`). `snd_strerror` is another, behind a
  name that reads like libc. Moving `alsa_sink.c` onto a dlopen'd libasound therefore could not be
  driven by grepping `snd_*(` alone: the three `_alloca` call sites carry no library name at all.
  What CATCHES the class is the link line, not the reading: with nothing linked, a missed symbol is
  an undefined reference at build time rather than a crash on a machine that has no alsa-lib. The
  CI assertion is the same shape - `nm -D --undefined-only | grep -cE ' (snd_|jack_)'` must be 0.
- **A NatNet session must say which of its three failures it has, and must not guess a version.** The
  tools printed "occluded, wrong id, or not streaming" for all of them, while `natnet_status` already
  knew frames from no frames. Three defects hid behind that one line: `mic_track` could not name an
  interface, so the group join took the OS default on a box with Dante, Wi-Fi, VPN and Hyper-V adapters;
  a numeric id with no reply assumed 3.1, which never parses the 4.x stream every Motive since 3.0 sends;
  and a Windows firewall rule is per executable path, while the handshake is a reply and passes anyway, so
  a tool can connect and lose every frame. Now the join defaults to the NIC routing to `server`
  (`os_udp_route_local_ipv4`), the version comes off the frames when nothing else says
  (`natnet_sniff_version`; a frame with no body gets no vote, because empty sections read the same in both
  layouts, and the suffix stamps stay off since it only knows "4.1 or later"), and `natnet_explain` is the
  line every tool prints. NAT_SERVERINFO also carries sSender_Server's DataPort, IsMulticast and group, and
  the handshake ignored them for years: a Motive on unicast or a moved port connects fine and then sends
  nothing here. A multicast session now follows them. `test_natnet` drives the real socket path on loopback against a fake Motive;
  only multicast delivery itself still needs a rig. Unverified against live Motive 3.3.4.1.
- **A device API's OUTPUT time is not its callback time.** CoreAudio's IOProc gets `inNow` and
  `inOutputTime`, and the plan stamped blocks with the second while summing the buffer and the
  safety offset into the reported latency. Measured, `inOutputTime` leads the cycle by exactly
  those two (12.00 ms at 256 + 320 frames), so every `bwa_get_clock` pair plus
  `bwa_get_output_latency_frames` would have landed 576 frames late, and no test could see it:
  the pair stays consistent, only the sum is wrong. The sink stamps `inNow`. Rule for the next
  backend: before pairing a stamp with a latency figure, measure what the stamp leads or lags the
  callback by, and check that the latency sum does not already hold it.
- **A queue-bound HAL listener can be a SYNCHRONOUS call from the IO thread.**
  `AudioObjectAddPropertyListenerBlock` dispatches asynchronously, except for the two properties
  sent from the IO context (`kAudioDeviceProcessorOverload` is one), which it dispatches
  synchronously onto the queue. Put that listener on the queue whose handler calls
  `AudioDeviceStop`, and the IO thread waits for the queue while the queue waits for the IO
  thread. The overload listener takes a NULL queue and does one atomic add. `AudioHardware.h` is
  the source, in the parameter comment, not in the property's own entry.
- **A probe on the bus cannot see the channel map.** `test_audio_sink`'s render probe passed with
  the CoreAudio stereo map pointed off the end of the buffer list: every timing, position and
  health assertion looks only at what the sink ASKED the engine for. What reaches the device is a
  separate fact, and for a sink that interleaves or maps channels it is the one that matters.
  `sink_coreaudio_tap` hands the test the buffers the IOProc wrote, and the render writes a
  pattern that encodes its bus channel and stream frame, so a wrong map, stride or frame offset
  corrupts something the test reads. The other device sinks still have no such check.
- **Do not link the NatNet SDK.** It is proprietary and conflicts with GPLv3 under distribution.
  `natnet.c` parses the wire format off-wire (reference only, never linked).
- **Proprietary VR-toolkit integrations (MiddleVR, Igloo) live OUTSIDE this repo**, in their own
  package consuming a released `com.brainworks.bw_audio`. Same reasoning as the NatNet rule: the
  Unity package is `GPL-3.0-only`, and an assembly referencing proprietary DLLs shipped inside it
  raises the same distribution conflict. Second, independent reason: CI has no license for either, so
  in-repo code would never be compiled by anything, giving sprawl AND silent drift. The sync cost is
  small because the contact patch is small (pose, registration, listener), and an integration SHOULD
  pin a released ABI rather than chase a moving one. What must track the ABI exactly (the rig-day
  harness) stays in-repo, where CI compiles it.
- **Assemblies point INWARD only.** `BwAudio` (core, no references) <- `BwAudio.RigDay` <-
  `BwAudio.RigDay.Editor`. The core must never reference a tool or an integration, and the asmdefs
  make that a compile error rather than a matter of discipline. The rig-day assemblies are
  `autoReferenced: false` so they stay out of a consumer's default reference set.
- **`tools/upm/gen-meta.ps1` must RECURSE.** An `.asmdef` governs its own folder, so assembly splits
  mean subfolders, and the original flat `Get-ChildItem -File` silently skipped every asset in one
  (folders included, which need a `.meta` as much as files do). A missing `.meta` regenerates that
  GUID per project and breaks every reference into it, which is the exact failure the script exists
  to prevent. Both existing asmdefs also carried `noBwAudioReferences`, a mangled `noEngineReferences`
  that Unity silently ignores.
- **Do not bake a backend's assumptions outside its own `*_sink` file.** ASIO is just the Windows
  ARRAY sink, WASAPI the Windows monitor sink, JACK and ALSA the Linux pair, CoreAudio the macOS
  one; the cross-platform
  move added files behind the same seam and changed nothing else. The two shared pieces are
  deliberate exceptions and carry no backend types: `sink_convert.h` and `sink_quant.c`. The one
  thing that is NOT an exception is `alsa_sink.c`'s `S24_LE` interleave: the shared header's int24
  is three PACKED bytes, and a 24-bit value in a 32-bit container is a different container, so the
  sink writes the container itself and still takes its clamp and NaN rules from `sink_to_i32`.
- **`bwa_desc.device` and `sink_flags` describe the PRIMARY device only.** `cave_both` opens two,
  and handing the array's device string to the monitor's open is not a harmless copy: on the rig
  `device` names the ASIO driver, rule 10 SKIPS a backend that has no device by that name, so the
  monitor's 2-channel AUTO request skips WASAPI, asks ASIO for a driver whose one process-wide slot
  the array already holds, and falls to the SILENT null sink. Under `BWA_SINK_ASIO` it fails the
  start outright. That is the defect WASAPI was added to fix, re-created one argument at a time, and
  it is invisible offline: with no device string there is nothing to inherit, so every null-sink test
  passes. The monitor opens AUTO with device NULL and flags 0. The exception reads the REQUESTED
  sink, not the resolved one: an explicit null or manual keeps the monitor device-free, while an
  AUTO array whose device is missing still gets a live monitor - reading the resolved sink there
  would give silence on the one configuration where hearing the sim is how you learn the array never
  opened. `test_cave_both` pins it against whatever stereo device AUTO finds.
- **A device-name copy TRUNCATES, it does not fail.** `bwa_get_device_name` promises "always
  NUL-terminated, truncated to cap-1", and `WideCharToMultiByte` straight into a short buffer does
  the opposite: it returns 0 with `ERROR_INSUFFICIENT_BUFFER` and writes NOTHING, so a picker that
  sized its buffer for the common case got an empty name and no error it could act on. The cut also
  has to land on a UTF-8 character boundary, because half a character is an invalid string rather
  than a shorter name - and it is a string the caller must be able to hand back as
  `bwa_desc.device`. `sink_copy_device_name` in `sink.h` is the one implementation; every backend
  uses it.
- **A device API that does not promise a fixed callback size must go through `sink_quant`.** ASIO
  is the only backend whose buffer size is fixed once buffers exist. WASAPI shared mode hands out
  `bufferFrameCount - GetCurrentPadding()`, which MOVES, and with the SDK the headphone decode is
  built for one frame size and SILENCES any other (`steam_decode.c`). A backend that passes the
  device's own count to render() therefore produces silence on some machines and not others,
  which is the worst shape a bug can take. Two rules travel with the adapter: the FIFO is a ring
  of block-sized SLOTS rather than of frames, because render()'s planar channel stride IS nframes
  and only a slot has that stride (a frame-indexed ring would need a copy per block); and two
  blocks rendered inside ONE device callback must not share `system_time_ns`, or the
  device-versus-host drift fit gets a zero-slope pair, which is worse than no pair. The corollary
  bit twice over: extrapolating those stamps FORWARD lets the NEXT callback land behind them when
  a device catches up after a fault, and a backward stamp is worse than a flat one, so the adapter
  also floors each stamp at the previous one plus a nominal block.
- **A device API's "obvious" fault signal may be structurally unreachable.** WASAPI shared mode
  looks like it reports underruns through `GetCurrentPadding() == 0` at a wake. It never does: the
  client refills the buffer to FULL every event, and a starve leaves the stream event already
  signalled, so the catch-up wake returns immediately holding the frames just written. A live
  starve produced zero such wakes. What works is the RELEASE INTERVAL exceeding the buffer depth,
  which is a measurement rather than an inference. Two lessons past the one fact: `measured` must
  follow whether the chosen rule has any HEADROOM (a one-period buffer leaves none, so it reports
  false rather than a zero it could not earn), and a fault detector is not believable until a real
  fault has been injected against it.
- **A DEVICE POSITION is not a wall clock, so a stall sized against the buffer can miss the
  dropout it injects.** The exclusive-mode rule is the queued depth: `written` against what
  IAudioClock reports the device consumed. But GetPosition counts frames READ FROM OUR BUFFER, and
  a starved device is not reading any, so during a stall the position advances by only about HALF
  the wall time. On a Realtek endpoint an exclusive buffer is one 144-frame period (3 ms), and the
  "two buffers plus slack" stall that is exactly right for the shared-mode release-interval rule
  came to 36 ms and tripped the depth rule at ONE of the three block sizes tried. 150 ms trips it
  at all three, every run. The shape to remember: when a fault detector reads a DEVICE-reported
  quantity, size the injection against that quantity's own behavior under fault, not against the
  buffer arithmetic that looks like it should govern. And a stall that fires sometimes is worse
  than one that never fires, because it reads as flakiness rather than as a finding.
- **A self-checking test that CANNOT FAIL is the default outcome, not a rare mistake.** It happened
  three times in the convenience-tier work alone. `examples/convenience.c` counted its failures and
  then returned 0 regardless, so it could only ever have caught a crash. `demo/api.gd` asserted
  `get_preset(KIND_UI)["atten_rolloff"] == 0.0`, which `BWA_SRC_DEFAULT` also satisfies (the
  sanitizer zeroes the whole attenuation triple when `atten_ref_dist <= 0`), so it would have passed
  against a completely unimplemented `BWA_SRC_UI`. And both async tests "covered" the held-play
  window while a fast decode meant the held path never ran. The rule that catches all three: BREAK
  THE THING ON PURPOSE and confirm the test goes red, before believing it green. Where a race is what
  hides the coverage, prefer ORDERING over a test hook: an async decode is adopted only at a pump
  point (acquire / is_ready / find / release / commit), and `bwa_source_play` is not one, so a play
  issued straight after `bwa_sound_acquire_async` is deterministically HELD. A `bwa_set_loader_stall`
  diagnostic was written for this and then deleted, because ordering buys the same guarantee without
  a public call that exists only for tests. Two corollaries: an assertion whose two sides both land
  near zero when the mechanism breaks is a COIN FLIP, so demand a margin; and `clock()` does not
  advance while a thread sleeps, so a test timing an async wait needs a wall clock (`GetTickCount64`)
  or it measures nothing. Where neither ordering nor a margin can settle it, SAY SO in the test
  rather than let it imply coverage it does not have.
- **A restored file can keep an OLD mtime, so the build skips it and you test a stale binary.** `mv`
  and `cp -p` preserve timestamps, so reverting an A/B edit from a backup can leave the object file
  newer than the source. Half an hour went into "the hook is broken" that was really an unrebuilt
  DLL. `touch` the file after any restore, and when a result contradicts the code you are reading,
  suspect the binary before the logic.
- **A build tree carries install rules it does not own, so an SDK install must name a
  COMPONENT.** `cmake --install <build> --prefix <sdk>` with no `--component` writes raylib's
  headers and import library, and the Python binding's wheel payload, into the same prefix as the
  engine SDK - and the mirror image is worse: scikit-build-core installs EVERY component by
  default, so a wheel built from a tree that also has the SDK rules grows a second copy of the
  engine at `bin/` plus the header and the CMake package files. The two halves are `bwa_sdk` and
  `bwa_python`, and `pyproject.toml` names the second in `install.components`. Both were seen
  before the split, in the same install listing.
- **An import library and the runtime file are siblings in a BUILD TREE and not in an INSTALL
  TREE.** `mkoctfile_mex.cmake` derived the DLL to stage from `$<TARGET_LINKER_FILE>`'s directory,
  which is right for `build/RelWithDebInfo/` and wrong for an SDK, where the .lib is under `lib/`
  and the .dll under `bin/`. It copies nothing and fails only later, on a machine with no engine on
  PATH. The runtime path is passed explicitly now (`BWA_ENGINE_DLL`).
- **`test/xval_data.h` is GENERATED** by `tools/xval/gen_reference.py` — don't hand-edit.
  Regenerating needs numpy + scipy; ctest stays hermetic on the committed header.
- **`-DBWA_ASAN=ON`** builds `test_sound` under AddressSanitizer — the control-side
  use-after-free check for the sound retire handshake.
- **A unit belongs in a NAME only when the quantity has two live units.** Time is the only one:
  frames (dsp clock, `play_at`/`stop_at`/`seek`, playheads, output latency) and seconds (fades,
  RT60, IR length, pose lead), so every time-valued name says which — `_frames` on a getter,
  `seconds`/`_s` on a parameter. Distances (meters), frequencies (Hz), angles (radians) and gains
  (linear) have no competitor, so they carry the unit on the VALUE (`radius_m`, `xover_hz`,
  `yaw_rad`) and never on the call. The one hard rule for new calls: a decibel value must say
  `_db`, because linear is the unmarked default everywhere. Full statement in docs/api.md →
  "Coordinates and units".
- **A binding call must not borrow a host-engine name with a different unit or meaning.**
  Godot's `AudioServer.get_output_latency()` is SECONDS and `AudioStreamPlayer3D.seek()` takes
  SECONDS; the binding's frame-valued twins are `get_output_latency_frames/_seconds` and
  `seek_frames/_seconds` for that reason. The 0.4.0 zip shipped the colliding spelling and it hid
  behind the null sink, which returns 0 — and 0 is 0 in any unit.
- **Runtime-printed strings are ASCII.** An en-dash in a `push_warning` becomes mojibake on a
  Windows console codepage. Comments, docs and inspector hint strings keep their punctuation;
  anything that can reach a console does not. The rule is REPO-WIDE, not a Godot rule: every
  `set_error` string reaches `bwa_last_error`, which every binding and every example prints. It was
  only ever *checked* on `bindings/godot/src`, and `src/` had accumulated 14 em-dashed `set_error`
  and `set_err` messages behind that gap (engine.c, layout.c, zylia.c) before anyone looked.
  `rg -P '"[^"]*[^\x00-\x7F][^"]*"' src bindings/godot/src` should stay empty (the one hit it can
  legitimately return is a quoted phrase inside a `//` comment, `asio_sink.cpp`).
- **wasm-ld's default shadow stack (64 KB) is too small for the engine, and the failure does not
  say so.** The shadow-stack pointer wraps past zero and the next write lands near 4 GB, so wasmtime
  reports `memory fault at wasm address 0xffff46fc` with a backtrace naming whatever libc function
  was running. It presented first as `FAIL: rt_create`, then as `test_golden` spinning for minutes
  on 0.25 s of audio. Bisected: 64 KB and 128 KB fault, 256 KB and up pass; the toolchain file asks
  for 1 MB (`BWA_WASM_STACK_SIZE`), and that one flag took the suite from 14/33 to 33/33. The
  other three load-bearing flags (`--import-memory --export-memory`, `--max-memory`,
  `-lwasi-emulated-process-clocks`) each have a comment in `tools/wasm/wasi-sdk.toolchain.cmake`.
  Also: `os` under wasmtime is the same sleep-lateness flake the Android emulator shows (32/33 then
  33/33 on back-to-back runs); it passes in isolation.
- **A `Layout` is never a stack local.** (It is about 252 KiB since the imported bed decoders, 2026-10-15:
  nine decoders of two 64 x 16 bands each, 72 KiB together.) Raising the capacity to 64 grew it from
  72 KiB to 176 KiB, almost all of it the 512-tap FIR each `Speaker` embeds. Four tests (`rt_feature`,
  `dsp`, `xval`, `valid`) then overflowed the 1 MiB main-thread stack with exit `0xC00000FD` BEFORE
  PRINTING ANYTHING, so the log shows a bare SegFault and no failing check. The fix is residency, not
  a bigger stack: a binding can call in from a 512 KiB thread (a macOS secondary thread), and wasm's
  shadow stack is 1 MiB total. So a `Layout` lives in a heap struct (`RtCore`, `bwa_engine`), a
  calloc (the pure `bwa_*_batch` helpers), or a static in non-reentrant code (tests, tool mains).
  `layout_default(Layout*)` fills in place because a by-value return is a hidden stack temporary;
  do not bring the by-value form back. The note above the struct in `layout.h` says the same.
- **An AudioWorklet has NO monotonic clock, and an unchecked `clock_gettime` reads stack garbage.**
  An AudioWorkletGlobalScope has no `performance` object, so Emscripten's `clock_time_get` returns
  ENOSYS there (its `nowIsMonotonic` is `!!globalThis.performance?.now`), and `os_monotonic_ns`
  ignored the return value and read the never-written `timespec`: the constant 1069547520 every
  quantum. Every render time on the worklet read 0 except the first (1.07 s), so `peak_load` sat at
  40108% on the headset, `late_blocks` was dead on that sink, and the "330 to 480% start-up peak"
  docs/web.md once claimed was this bug. `os_monotonic_ns` now checks the return and falls back to
  `emscripten_get_now` (Date.now in that scope: 1 ms, wall time, can step BACKWARD, which is why
  `sink_quant` books a backward step as a zero-length render). Two rules: never present a web render
  time as a percentage of a 2.7 ms quantum from a 1 ms clock, and a health number needs a test that
  proves the clock behind it ticks (`test_sink_quant`'s injectable clock).
- **`git apply` INSIDE a repository is a silent no-op for paths outside the current directory.**
  It resolves the patch's paths against the repository root, and "patched paths outside the
  directory are ignored", so `git -C core/deps/flatbuffers apply` (a directory inside the
  steam-audio submodule's repo) matched nothing, exited 0 for `--check`, for `--reverse --check` AND
  for the apply, printed "applied", and left the header unpatched; phonon then died on the exact
  line the patch removes (Pages run 35716986768). It passed locally because the scratch copy had no
  `.git`, where git apply behaves like patch(1). `build-phonon.sh` now runs from the submodule root
  with `--directory=core/deps/flatbuffers` and GREPS for the patched line afterward. The fix then
  failed once more (run 35717926513) because the script had already `cd`'d into `core/build` and the
  submodule path was RELATIVE, so `git -C` died on "cannot change to" behind a `2>/dev/null` and read
  as "neither applies": a local proof run from the repo root could not see it. Absolute paths after
  the cd, and the failure path now prints git's own reason. General form: a check whose positive and
  negative BOTH pass is not a check, so after any patch step assert on the file's content, not on the
  tool's exit code, and never hide the stderr of the command whose exit code you branch on.
- **A global stage that scales "the bus" is not global once a profile bypasses the bus.**
  `bwa_set_master_gain` ramped the 26-channel speaker bus pre-align, and under
  `BWA_PROFILE_BINAURAL` point voices never touch that bus (they live in `ambi_direct` and, in mode
  2, the `dv_mono` point taps), so the knob was INERT on headphones and worked on the array sim. It
  shipped through every test because the tests checked it on the bus. Found from the web playground's
  slider, 2026-09-22; measured through the manual sink at 0.10 / 0.10 / 1.00 across cave, cave_sim
  and binaural before the fix. Rule: anything described as "over the whole mix" (master gain, global
  pause, a scene fade) must be applied to EVERY buffer a decoder reads, and its test must run in
  every profile, because the direct render is a second output path, not a second consumer of the
  first. `bindings/web/tests/master_gain.test.mjs` and the two `rt_feature` checks pin it.
- **An angle error built from the TANGENTIAL deviation alone cannot see a front-back reversal.**
  The layout tool's perceptual `loc_err_deg` returned `asin(|weighted sideways part|)`, and an
  image straight behind the target has no sideways part, so a reversal scored about 0 degrees and
  anything past 90 folded back under it. That was the exact failure heard on 2026-11-30 (DBAP put
  a source on the wall behind a near-wall listener), and every default score hid it: DBAP's worst
  cell inside the dome read 84 degrees and is really 132. The first fix, `atan2(weighted sideways,
  signed cos)`, was wrong twice more: weighting in TANGENT space lost the elevation discount near
  90 (an 85-degree vertical miss scored 74), and an angle-space form scored a reversal tilted 5
  degrees up as a vertical miss (52 instead of 175). Now an azimuth arc (faded by
  `sqrt(cos el_t * cos el_i)` near the poles) plus `elev_wt` x the elevation difference, capped at
  the great-circle angle; `logic/loc_err` pins six cases including both. The same day showed two
  more ways a panner score can flatter: solving one panner where the engine does not (auto mode
  solved SPCAP/VBAP at the sweet spot), and weighting the energy vector by bus gains instead of
  the level at the ear (a near speaker is 1/r louder). Any new localization metric: test it on a
  plain reversal, a tilted reversal and a pure vertical miss first.
- **Calibration equalizes SENSITIVITY, not level at the listening point, and a proxy study on one
  layout is not a per-panner fact.** `calib_solve_corr` trims level x distance (cut-only), so
  identical boxes keep `gain_lin` near 1 and the 1/r stays in. The layout tool's at-ear weight was
  `g * dref / dl` until 2026-12-01, which no calibration produces (up to 4.8 dB too much on the
  cube's far corners; identical on an equidistant dome). It is `g / dl` now, with NO `gain_lin`: on a rig
  the trim cancels a real sensitivity difference. `valid_re_proxy` keeps `g * gain_lin / dl`
  because its simulator renders identical boxes, so a trim there is a real level difference. The same day undid "rE direction predicts DBAP (0.82),
  Frank spread predicts VBAP (0.77)": those rank correlations came from the unaligned default cube
  alone, and on the delay-aligned cube and on `dome_24.json` no gain-domain proxy ranks the simulated
  measurement (the dome: 0.37 at best). The layout tool's per-panner focus weight and map metric
  keep their values as defaults with nothing behind them. What does rank it everywhere (0.73 to
  0.97) is the COHERENT point model (`src/calib/valid_coh.h`, `valid_coh_proxy`, `--score
  proxy=coherent`): the same amplitudes summed as pressures with their arrival phase. It models the
  ZM-1 instrument, not hearing, so it is opt-in and the optimizer never uses it. `test_valid` prints
  the table for four arrays; docs/validation.md has it.
- **A check whose expectation is computed from the value under test cannot catch that value.**
  `bwa_calibrate --verify` first predicted each arrival as latency + distance/c + the layout's own
  `delay_ms`, and a corrupted `delay_ms` then cancelled out of its own residual. The expectation is
  the alignment GOAL (equal arrivals at the trim point); the `calibrate_verify_*` ctests corrupt one
  delay and require the flag.
- **A gate in front of an assertion can catch a break for the wrong reason.** With the default
  10 mm placement tolerance, a center computed 3 cm wrong never opened the gate, so the test failed
  by a 300 s timeout and never reached the check against the truth. It went red, but not because the
  thing under test was caught. The `calibrate_track_*` settle and ring runs widen the tolerance so the
  truth assertion is what fires. Related: a CMake `function()` that calls `run()` must re-export
  `${name}_OUT` with `PARENT_SCOPE`, or the caller's `expect` silently matches an empty string.
- **A cross-check between two tools that share the code under test cannot catch a break in that
  code.** The Capture tab's ZM-1 trims match `bwa_calibrate`'s bit for bit even with the pooling
  broken (one capsule instead of the proxy), because both call `calib_measure_speaker`. The match
  catches GUI wiring (wrong mic, room, c, capsule table); the comparison against the simulator's own
  truth (`calib_sim_sensitivity`, geometry) is what catches the shared DSP. Likewise the capsule
  cross-correlation refine is invisible to trims and verify (whole-sample delays, 19 biases
  averaged), so "break the refine" cannot go red there; the `zylia` ctest pins it through the DOA.
- **An arm computed offline is indistinguishable from a captured one in simulate.** `bwa_validate`'s
  physical reference arm was scored from the model even on the rig, and every simulate test stayed
  green, because in simulate both land on the model. Discriminate on what ONLY the capture path
  carries: an injected capsule fault (the reference rows were bit-identical with and without
  `--inject-fault`), the counted captures, the bump hook. `validate_ref_capture` pins all three.
- **A rigid fit absorbs a systematic offset along the point normals.** Reading the speakers' baffle
  depth as (optical - acoustic) . aim AFTER a frame fit gave 14 to 61 mm for a true 60 mm, and the
  lopsided subsets then failed the frame check on the depth alone. Solve such an offset INSIDE the
  fit (`survey_fit_depth`), never after it. Also: the localize latency warning is mic-aware
  (`calib_latency_check`): the ZM-1's Dante Via path is tens of ms, so its bound IS
  `CALIB_WIN_LAT_DRIVER_S` (150 ms), the same allowance the sweep window uses.
- **A layout writer finds a speaker by its `index`, never by array position.** The loader accepts
  records in any order and files record k at `L.speakers[index]`, but four `calib_write_*` functions
  wrote measurement i into ARRAY element i, so a reordered file got speaker 0's trim and position on
  another speaker (found 2026-10-01; `spk_by_index` in calib.c, pinned by calib_test's reorder case).
  Related: a writer that overwrites `position` or `aim` calls `layout_json_keep_plan` first, or the
  installer's intent is gone on the first survey; and a failed solve keeps the old value rather than
  writing a confident (0,0,0).
- **A center read from `zylia_survey`'s origin is the center you gave it.** The survey subtracts each
  observation's mean arrival, so a translation of the whole capsule cloud is a gauge it fixes at the
  source frame's origin, and its sphere-fit center lands exactly on the point the positions were given
  from. "Acoustic offset = R^T (survey center - p)" therefore returns the offset the run was handed
  (a break returned (0.0200 -0.1100 0.0400) to the digit). The position is in the MEANS it throws away:
  the center arrivals, trilaterated against the speakers (`capsule_survey` in calibrate.cpp).
- **A survey's residual is a weak detector of clap-position errors.** Claps 11.6 cm off (a clicker tip
  offset left at 0) raised the residual from 0.035 us to only 3.2 us while the capsules moved 3.2 mm:
  most of the error is absorbed into the geometry. Treat a few microseconds as a warning, not a pass.
- **A linear trilateration loses the latency on a dome.** `calib_trilaterate` subtracts each range from
  the first, so with every speaker at about one distance from the point (a dome around the listening
  point) the latency column is noise: 2 m out on 3.5 mm of position error in calib_test, while the
  geometry itself pins it to dilution x the range error (2.75 there). The capsule survey refines with
  `calib_trilaterate_refine` and prints `calib_latency_dilution`, and with `--latency` (the Session tab
  passes localize's, whose moving mic rows pin it) it solves only the center
  (`calib_locate_known_latency`). `--localize` solves every speaker at once with one latency per mic
  row (`calib_localize_joint`, below).
- **The ZM-1 is NOT sample-locked to the Digiface.** It samples on its own crystal and Dante Via bridges
  that clock onto Dante's, so the latency through Via is bounded but not known to be constant: it can
  wander, or step on a Via re-sync. Capsule-to-capsule timing is unaffected (one clock, one bridge);
  every RANGE is exposed. The docs said "sample-locked" until 2026-10-15. So `--localize` solves a latency
  per mic row (`calib_localize_joint`, Gauss-Newton with a Schur complement onto the K latencies) and
  warns when they spread past `CALIB_ROW_LAT_STEADY_S`; the Session tab then stops carrying that
  latency forward. A 0.2 ms step put the old per-speaker linear solve 8.9 m off in calib_test (bunched
  mic rows trade the latency against the radius), so the linear answers are no start once the latency
  moves: the joint solve also starts from the layout and keeps the smaller residual.
  `--sim-latency-step row,ms` is the simulated step. Unmeasured on hardware (runbook Stage 0).
- **A test that depends on an earlier test's in-memory state passes vacuously when run alone**
  (`session/resume` returned early under `--tests resume`), and an exit code shared by two failures
  hides one of them (`speaker_survey_mirror`'s exit 3 came from the write refusal, so
  `--require-frame` needed its own pin). Each test sets up what it needs.
- **CMake `string(REGEX REPLACE "^0+...")` re-anchors `^` after each match:** `0505` -> `55`. It sat in
  three test converters and read 1.0505 m as 1.0055. `math(EXPR)` reads leading zeros as decimal, so
  never strip them.
- **An IR SNR does not bound a level error, and two agreeing sweeps do not catch a steady one.** A
  250 ms burst at the sweep's level moved one sweep's level 3.4 dB while its IR SNR stayed 47 dB (the
  level averages |H| over every bin; the IR peak gathers the whole sweep). The two-sweep agreement is
  what catches that, and an identical disturbance in both sweeps (steady background) passes agreement:
  there the floor check is the only defense, and it is weak on level.
- **A provisional fit used as a gate must exclude its own outliers.** A slipped clap interferer among
  the first 6 bent the provisional capsule table enough to refuse 2 good clicks; leaving out the
  leave-one-out flags fixed it. Corollary on the survey residual: a FAR interferer does raise it
  (23 us at 59 deg); it is small position errors it hides.
- **A clipped ImGui item cannot be found by label.** The test engine records an item only when
  `ItemAdd` succeeds, so a button scrolled below the visible area is "Unable to locate item". Two
  status lines above the Zylia tab's Solve broke `clicker_survey`; scroll first (`zy_reach`).
- **Leave-one-out is blind ALONG the line of sight.** A speaker 40 mm out radially held out at 0.02 us
  against the 3 us floor, yet bent the acoustic center 4.8 mm; a box with a different Dante latency is
  the same (it delays every capsule alike). The range check catches both, and it compares against the
  MEDIAN residual: against zero, a `--latency` 20 mm off flagged all 14 clean speakers.
- **A simulator must not be timed against a clock its consumer reads separately.** The tracked-clicker
  sim fired a click at one wall-clock reading and started the next walk there, a free-running pose
  thread kept writing that walk, and the arm judged the click at a LATER reading in the same frame:
  under load 25-60 ms of preemption fit between the reads and still clicks were refused as moving
  (14 of 18 runs under heavy load). Fixed with a virtual clock (`clicker_now`) the UI steps once per
  frame, writing poses up to the new time before the script may fire at it, capped so a stalled frame
  slows the script instead of skipping it. Rule: what a simulated event's consumer reads must be
  complete up to the event's time and frozen while the frame judges it. The rig-side cousin is
  closed: the ZM-1 capture callback stamps each snapshot's onset on `os_monotonic_ns` (the clock
  `clicker_clock_s` now calls), from the trigger's sample in its block and the block's switch time,
  and the tab judges the arm and the take at that stamp. The simulated tab notices each scripted clap
  80 ms past its post-roll on purpose (`ZY_SIM_HITCH_S`); `clicker_late_notice_estimate` shows the old
  estimate losing every click there.
- **An ASIO `systemTime` is not on QPC unless the stamps say so.** The SDK documents it as
  timeGetTime-derived (1 ms resolution; 27 ms off QPC on the development box), and the ENGINE's ASIO
  sink passed it straight through as `system_time_ns` until 2026-10-02, against `bw_audio.h`'s promise
  that `bwa_get_clock`'s host time is on `bwa_host_time_ns` (QPC): every pair tens of ms off and a 1 ms
  sawtooth into the drift fit. `src/sink/sink_tsbase.h` classifies the base per block (the smallest
  QPC - systemTime over ~2 s inside [-0.5, +5] ms means QPC) for both the sink and `zylia_capture`,
  and uses the stamp only then, else the QPC read at callback entry.
- **A dropped observation must leave EVERY solve that used it.** With a capsule-survey speaker dropped
  from the table but left in the center's trilateration, the table stayed within 14 um of the truth
  while the center moved 4.9 mm, and only the center check saw it. Corollary: leave-one-out sees a
  position error mostly ACROSS the line of sight (an 80 mm move cleared the 3 us floor only because
  70 mm of it was lateral); an error along it shows in the per-speaker range residual instead.
- **A handedness check on coplanar points is blind.** Three points, or any set on one plane, fit a
  mirror exactly as well as the truth (reflect across their own plane). `survey.c` therefore lets
  positions decide handedness only when the mirrored fit is clearly worse, falls back to the aims,
  and otherwise says UNDETERMINED: a 3-speaker "OK" from positions alone would be a guess. And the
  room frame's right is -x (right-handed, +y up, +z ahead): the runbook said "step right, +x grows"
  until 2026-09-29, which would have sent someone to mirror a correct Motive setup.
- **A shipped artifact must not cite a doc it does not ship.** All three packs (Unity, Godot, Unreal) run
  `tools/dist/doc-pointers.ps1`, which rewrites repo-doc references in the staged tree to
  permalinks at the packed commit and then fails the pack on any relative `.md` reference the
  stage cannot satisfy. The 0.4.0 Godot zip shipped three dangling ones.

## What NOT to do

- Do not introduce FMOD/Wwise or route audio through the engine's mixer.
- Do not use Unity's built-in audio (8-channel cap) or the device's WDM/DirectSound
  driver (a consumer path: its own mixing, resampling, and no timing hooks).
  The array's channel count (24 on the CAVE) requires ASIO. This is settled.
- Do not pan via pure ambisonics for localized point sources — the listener moves
  across ~3×3 m and a single sweet spot fails. The point-source panner (DBAP, SPCAP or
  VBAP) is recomputed per frame from tracked position. See `docs/spatialization.md`.
- Do not assume Steam Audio's Unity/FMOD *integration* limits apply to its C API.
  The C API supports custom speaker layouts; the integrations do not expose them.
- Do not run the Steam reflection bed AND the ISM early reflections together — the
  bed already contains early reflections, so they render twice (engine.c warns once).
- Do not model the CAVE room itself with the ISM. Its shoebox is the *virtual*
  environment; the physical room supplies its own reflections, and modeling it
  double-counts (same trap as matching the measured RT60 — docs/calibration.md).
- Do not let any `bwa_*` per-frame call block or allocate.

## Which acoustics path (the recommendation)

Three implementations now overlap here; they are complementary, not rivals (the full
comparison + rationale is `docs/materials.md` → "Choosing an acoustics path"):

- **Steam scene** (`steam_scene.c`) for occlusion + directivity + pathing — ray tracing
  earns its keep; the manual path needs the game to already know the answer.
- **ISM** (`ism.c`) for early reflections — the Steam bed is listener-CENTRIC (one field
  around one point, 12 Hz) so its reflections have no parallax; the ISM pans each bounce
  as a point source through the listener-relative panner, per block. That is the engine's
  own thesis applied to reflections. Cost: O(N) in sources vs the bed's O(1) — opt in on
  the few that matter.
- **FDN** (`fdn.c`) for the late tail — deterministic, infinite, designable.

That configuration never creates the Steam reflection bed. A **no-SDK build is fully
viable** (ISM + FDN + manual occlusion); what it loses is automatic occlusion, pathing,
and the real HRTF monitor — the last being a *developer-workstation* dependency, since
the production array render never uses HRTF.

## Docs style

**US English spelling, everywhere:** `docs/*.md`, headers, and code comments alike.
`center`/`color`/`behavior`/`optimize`/`meter`/`license`, not `centre`/`colour`/
`behaviour`/`optimise`/`metre`/`licence`. Catches the usual `-ise`/`-isation` family
(`normalize`, not `normalise`) too.

**Prose voice, `docs/*.md` and `README.md` only:** short, blunt prose (the
floooh/sokol voice: direct statements, second person, no throat-clearing), following
the Google developer documentation style guide beyond that. No em dashes, `e.g.`,
`i.e.`, or `&`; spell out `for example`, `that is`, `and` (a hyphen or a rewritten
sentence replaces the em dash). `vs` stays fine in an A/B-style label (`DBAP vs
SPCAP`), just not in flowing prose. Code comments keep their own punctuation and are
exempt from the voice rule.

CLAUDE.md itself is not user-facing (see "Repo layout" note on `docs/api.md` owning
the manual) and is exempt from the voice rule too; it predates it and mixes styles
freely. It still follows the US English rule above.

## Doc index

- `docs/architecture.md` — system overview, the bus seam, the full signal-flow diagram
  (every signal kind, source → device, with tap-order rationale), locked decisions + rationale.
  `docs/signal-flow.md` is the same diagram as a rendered Mermaid graph (ASCII is canonical).
- `docs/concurrency.md` — threading model, SPSC rings, commit snapshot, lifetimes. **Most load-bearing.**
- `docs/api.md` — C ABI reference and per-call threading semantics.
- `docs/spatialization.md` — the three panners and which to pick, moving observer, binaural decode
  (3rd-order), speaker alignment.
- `docs/materials.md` — material/geometry model → Steam Audio occlusion + reflections → the bus.
- `docs/integration.md` — Unity + Godot + Unreal bindings + the per-engine coordinate seams.
- `docs/build.md` — platform, dependencies, licensing, Dante config.
- `docs/web.md` — the browser target: the settled two-thread decision, the measured toolchain
  verdicts (wasi-sdk, Emscripten, zig), the OS shim under wasm, the AudioWorklet sink and the JS
  binding as built, the "main" topology deviation and its ways out, phonon under wasm and its
  exception-model residue, GitHub Pages hosting through the service worker, the playground and XR
  pages, and the list of what a browser has never run. Live at aforren1.github.io/cave-audio.
- `docs/backends.md` — the backend REFERENCE: the 10-rule sink contract (fixed quantum, timestamp pair,
  health, exact-rate policy), the shared pieces (sink_convert, the fixed-quantum adapter, the OS shim
  inventory), the ABI (enum, `bwa_desc.device`, device query, AUTO order), per-backend notes, CMake, tests.
  ASIO, WASAPI, CoreAudio, JACK, ALSA, AAudio and the Worklet sink are all IMPLEMENTED.
- `docs/backend-development.md` — the backend EXPLANATION + contributor how-to: why (goals per platform:
  Windows + Android = dev ease + reach for head-mounted VR games; Mac = dev ease; Linux = future rig
  alternative + seated headphone experiments from Psychtoolbox/PsychoPy), scope (Linux reaches the array
  via AES67 into the Dante net, JACK the production Linux backend, ALSA the no-server path), what stays
  fixed, design decisions per backend (CoreAudio's included, with what a desk Mac verified), phases,
  the next-backend checklist,
  deferred follow-ups, and the verify-on-hardware list.
- `docs/profiling.md` — Tracy instrumentation (`BWA_TRACY`), the headless benches (`profile_bench`/`bench_situations`), real-time scheduling + memory notes.
- `docs/layout-schema.md` — `cave_layout.json` format: speaker geometry, per-speaker gain/delay, DBAP knobs.
- `docs/layout-authoring.md` — authoring a layout with `bwa_layout_tool` (how-to first), then how the
  scoring, observer model, conditions, guard and optimizer work. layout-schema.md is the pure file reference.
- `docs/calibration.md` — `bwa_calibrate`: acoustic position survey, delay/gain trims, room report → `cave_layout.json`.
- `docs/validation.md` — `bwa_validate`: render a phantom, measure where it landed. The Zylia
  intensity/integrity/SRP/comb-depth estimators, the solve-position-versus-mic-position seam, the
  SPCAP focus sweep (and where it has power), simulate versus hardware, and what the measurements
  have said so far.
- `docs/hardware-validation.md` — the rig-day runbook: staged on-hardware checks (device → wiring → calibration → Motive → end-to-end → by-ear) with pass criteria.
- `docs/internal-types.md` — internal structs (`Voice`/`Sound`/`Layout`/`Listener`) + helper signatures. **Not ABI.**
- `docs/glossary.md` — the domain vocabulary across all of the above (panners + knobs, rE/rV metrics,
  ambisonic decoders, spread/decorrelation, acoustics paths, binaural, calibration + validation
  coinages), each entry short, formula-cited to `file:line`, and linked to the doc that owns it.
  Threading vocabulary is deliberately excluded (concurrency.md owns it).
