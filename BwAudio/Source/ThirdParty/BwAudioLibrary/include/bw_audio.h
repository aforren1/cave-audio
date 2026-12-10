/*
 * bw_audio.h - public C ABI for the spatial audio core.
 *
 * Self-hosted native audio engine. It drives a speaker array (up to
 * BWA_MAX_CHANNELS; the CAVE starts with 24) via ASIO/Dante. A second path
 * does binaural (HRTF) headphone rendering: a first-class direct render
 * (BWA_PROFILE_BINAURAL) and an array-audition monitor (BWA_PROFILE_CAVE_SIM).
 * Engines (Unity/Unreal) are thin control clients. No
 * audio buffers cross this boundary, only control (sound triggers, source
 * positions, the listener pose).
 *
 * Usage docs: https://github.com/aforren1/cave-audio/blob/cf09f64155c1/docs/api.md - quickstart, profiles, the threading contract,
 * coordinates, error handling, environment variables, and the per-call
 * reference. examples/minimal.c runs the whole client lifecycle; examples/ambisonic.c
 * walks the bed API (AmbiX/FuMa, rotation, renderer/max-rE A/Bs); examples/streaming.c
 * walks disk streaming + push sources; examples/convenience.c walks the convenience
 * tier (shared/async assets, bwa_source_desc, group + scene stops).
 *
 * Naming follows the sokol / miniaudio conventions: the symbol prefix is `bwa_`
 * ("bw" is the family namespace, "a" is audio - other bw_* libraries can sit
 * beside this one), types are lowercase snake_case, config structs are `_desc`,
 * constants are `BWA_`. Internal (non-exported) code shares the same prefix.
 *
 * THREADING CONTRACT (see https://github.com/aforren1/cave-audio/blob/cf09f64155c1/docs/concurrency.md - this is load-bearing):
 *   - All bwa_* calls must come from ONE control thread (the engine main thread).
 *   - Every per-frame call is non-blocking: it encodes a command onto an SPSC
 *     ring that the audio thread drains. It does NOT touch DSP state.
 *   - Only create/start/load/source_create/tracker_connect may allocate or do
 *     I/O. Do these at load time, never mid-frame in a hot loop.
 *   - Position/pose are latest-wins; push them every frame, then bwa_commit once.
 *
 * MEMORY CONTRACT: every pointer argument is consumed before the call returns -
 * no call retains caller memory (bwa_create copies its path strings; descs,
 * geometry, and position arrays are copied at call time). Returned pointers are
 * engine-owned. Each call's comment states their lifetime.
 *
 * LICENSING NOTE: links the Steinberg ASIO SDK (GPLv3 option, see https://github.com/aforren1/cave-audio/blob/cf09f64155c1/docs/build.md)
 * and Steam Audio. Distribution implications are copyleft - read https://github.com/aforren1/cave-audio/blob/cf09f64155c1/docs/build.md.
 */
#ifndef BW_AUDIO_H
#define BW_AUDIO_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Header/DLL ABI version. bwa_get_version() returns the DLL's BWA_VERSION so a client can verify
 * the binary matches the header it compiled against (the desc structs grow via reserved fields,
 * but enum VALUES and struct layouts are only guaranteed within a major.minor). This tracks ABI
 * COMPATIBILITY. It is ALSO the release version: tools/release.ps1 sets these three defines to the
 * tag it cuts, CI refuses a v-tag whose header disagrees, and so the wheels, the MEX gateways, the
 * CMake package and bwa_get_version() all answer the same number a GitHub release carries. Do not
 * edit them by hand; a release moves them, and a patch release moves them too. */
#define BWA_VERSION_MAJOR 0
#define BWA_VERSION_MINOR 26
#define BWA_VERSION_PATCH 0
#define BWA_VERSION ((BWA_VERSION_MAJOR << 16) | (BWA_VERSION_MINOR << 8) | BWA_VERSION_PATCH)

#ifdef _WIN32
  #ifdef BWA_BUILD_DLL
    #define BWA_API __declspec(dllexport)
  #else
    #define BWA_API __declspec(dllimport)
  #endif
#elif defined(__GNUC__) || defined(__clang__)
  /* The library builds with -fvisibility=hidden, so the public ABI has to say so explicitly. */
  #define BWA_API __attribute__((visibility("default")))
#else
  #define BWA_API
#endif

typedef struct bwa_engine bwa_engine;   /* opaque */

/* Handles are (index | generation<<16). The audio side fails validation on a stale
 * handle (slot destroyed and reused) and silently drops it. 0 = invalid. */
typedef uint32_t bwa_sound;
typedef uint32_t bwa_source;
typedef uint32_t bwa_bed;       /* an ambisonic-bed voice (world-locked soundfield); see bwa_bed_* */

/* Render profile - WHAT the engine renders, fixed at create:
 *   CAVE      drives the physical array. BINAURAL is the first-class headphone render: point
 *             sources (and their ISM reflections) SH-encode at their TRUE listener-relative
 *             directions and HRTF-decode to stereo - no speaker-array simulation in the direct
 *             path, so none of its phantom-source spread. The diffuse layer (ambisonic beds,
 *             the FDN/reflection tails, pathing) still rides the virtual-speaker encode.
 *   CAVE_SIM  auditions the ARRAY RENDER on headphones: every bus channel becomes a virtual
 *             speaker at its surveyed position, DBAP artifacts included - what the room would
 *             do, not the best a headphone can do. CAVE_BOTH is the rig plus that sim tap.
 * BINAURAL/CAVE_SIM open a 2-ch device; CAVE/CAVE_BOTH open the array device. CAVE_BOTH opens TWO
 * devices, and only `sink`, `device` and `sink_flags` below describe the ARRAY one: the monitor
 * takes the platform's default stereo device on its own. That is what makes the profile work on
 * Windows, where the array holds the one ASIO driver a process may have and the monitor needs a
 * WASAPI endpoint. The exception is an explicit NULL or MANUAL sink, which the monitor follows so
 * an offline render stays offline. */
typedef enum {
    BWA_PROFILE_CAVE      = 0,  /* speaker bus -> ASIO/Digiface. Listener POSITION only. */
    BWA_PROFILE_BINAURAL  = 1,  /* direct per-source binaural -> stereo device. Full POSE. */
    BWA_PROFILE_CAVE_SIM  = 2,  /* speaker bus -> virtual-speaker monitor -> stereo device. Full POSE. */
    BWA_PROFILE_CAVE_BOTH = 3,  /* array to the Digiface + the CAVE_SIM tap to a stereo device. Full POSE. */
    BWA_PROFILE_FORCE_U32 = 0x7FFFFFFF   /* pins the ABI width for P/Invoke and GDExtension; never passed */
} bwa_profile;

/* Diffuse-bed ambisonic decoder (fixed for the engine's lifetime - the decode matrix is built
 * before start). ALLRAD (All-Round Ambisonic Decoding, the default) decodes to a uniform virtual
 * layout then VBAPs onto the real array - robust on an IRREGULAR/lopsided array, localizes a
 * touch sharper. EPAD (Energy-Preserving Ambisonic Decoding, Zotter/Pomberger/Noisternig 2012)
 * makes a panned plane wave's decoded ENERGY constant over direction by construction - the
 * flattest loudness-vs-direction of the two. Which sounds better on a real array is a by-ear
 * call. The plain sampling (projection) decode is NOT selectable: on an irregular array it
 * over-energizes dense speaker regions (dominated by both options above). It survives only as
 * the engine's automatic fallback when a degenerate layout defeats the chosen build. LAYOUT uses
 * a decoder designed ELSEWHERE (the Ambisonic Decoder Toolbox, via an AmbDec file and
 * tools/decoder/ambdec_to_json.py), carried in the layout file's `bed_decode` block: one FINAL
 * matrix per channel set (full-order decoders per order, "full1".."full3", plus optional
 * mixed-order sets), single- or two-band. A bed takes the decoder for its own set and order, else
 * the nearest full order (higher first), with a one-time note in bwa_last_error when the match is
 * not exact. The engine applies it as it is, so bwa_set_max_re and bwa_set_max_re_split do not touch a bed it decodes
 * (the designer already chose the per-order gains). Selecting LAYOUT with a layout that has no
 * `bed_decode` leaves bwa_create usable (reason in bwa_last_error) and makes bwa_start refuse
 * with BWA_ERR_LAYOUT. Affects the ambisonic + reflection BEDS only (and the FDN tail), not the
 * point-source panner. See https://github.com/aforren1/cave-audio/blob/cf09f64155c1/docs/spatialization.md. */
/* Diffuse-bed SH->speaker decoder. Value 0 is RESERVED for default-init (the sokol convention): a
 * zero-filled bwa_desc means "whatever the engine currently defaults to", not a named algorithm, so
 * the default can move without an ABI break and without silently re-pointing callers who did pick
 * one. Resolve it in exactly one place (engine.c's resolve_bed_decoder). */
typedef enum { BWA_DECODE_DEFAULT = 0,   /* reserved: the engine's current default */
               BWA_DECODE_ALLRAD  = 1,
               BWA_DECODE_EPAD    = 2,
               BWA_DECODE_LAYOUT  = 3,   /* the layout file's imported `bed_decode` (see above) */
               BWA_DECODE_FORCE_U32 = 0x7FFFFFFF } bwa_bed_decoder;

/* Output-device policy. AUTO (the default) picks by channel count and platform, then falls back
 * to the silent offline sink - the engine keeps rendering with no device (the tools' visual-only
 * mode). On Windows a 2-channel request (the headphone profiles) tries WASAPI first, then ASIO;
 * a request wider than 2 channels (the array) tries ASIO only, because the array's transport is a
 * settled decision. On Linux it is JACK then ALSA at every width, and on macOS CoreAudio at every
 * width. Naming a backend is an explicit demand: an open failure fails bwa_start
 * loudly instead of hiding behind silence (production, or a speaker audition that must reach real
 * speakers), and a backend this build does not carry fails with a message saying so. NULL forces
 * the offline sink (CI, profiling, tracking-only tools). MANUAL creates no device and no thread.
 * bwa_get_audio_backend reports what actually opened. The headphone profiles also name the decode
 * in use, "(steam HRTF ...)" or "(simple-pan ...)". The HRTF decode falls back to the simple pan
 * silently, and a by-ear report needs to know which ran. See https://github.com/aforren1/cave-audio/blob/cf09f64155c1/docs/backends.md. */
typedef enum { BWA_SINK_AUTO = 0, BWA_SINK_ASIO = 1, BWA_SINK_NULL = 2,
               BWA_SINK_MANUAL = 3, /* no device/thread - pump blocks yourself with bwa_render_block */
               BWA_SINK_WASAPI = 4, /* Windows shared-mode (or exclusive, see BWA_SINK_FLAG_EXCLUSIVE) */
               BWA_SINK_COREAUDIO = 5,  /* macOS   - the HAL, on the default output device or a
                                         * named one, at any width the device has outputs for.
                                         * The device runs at the engine rate or the open fails:
                                         * the open SETS the device's sample rate, because this
                                         * path has no resampler */
               BWA_SINK_ALSA      = 6,  /* Linux   - the no-server path: a raw hw: card, or a
                                         * plug/server PCM for a desk monitor */
               BWA_SINK_AAUDIO    = 7,  /* Android - the headphone path on a standalone VR
                                         * headset. STEREO ONLY; `device` is a decimal Android
                                         * device id, not a name (AAudio has none from C) */
               BWA_SINK_JACK      = 8,  /* Linux   - a JACK2 server or PipeWire through
                                         * pipewire-jack; `device` is a PORT REGEX here, not a
                                         * device name (JACK has ports, not devices) */
               BWA_SINK_WORKLET   = 9,  /* Browser - an Emscripten Wasm Audio Worklet. STEREO
                                         * ONLY; `device` is a decimal AudioContext HANDLE, not a
                                         * name (Web Audio enumerates no output devices) */
               BWA_SINK_FORCE_U32 = 0x7FFFFFFF } bwa_sink_type;

/* bwa_desc.sink_flags bits. All four are opt-in, and all four trade something a shared,
 * resampling, comfortably-buffered device gives you for free. None of them reaches the CAVE_BOTH
 * monitor: like `device`, they describe the PRIMARY device only (the monitor opens the platform
 * default shared, with no flags, which is the whole reason cave_both can hold an ASIO array and a
 * WASAPI headphone endpoint at once). https://github.com/aforren1/cave-audio/blob/cf09f64155c1/docs/api.md's "Latency classes" maps these onto
 * PsychPortAudio's 0..4 if you are porting a psychophysics rig.
 *
 * EXCLUSIVE takes the endpoint away from EVERY OTHER APPLICATION on the machine - a VR runtime,
 * the browser, the OS sounds - for as long as the engine holds it, which is why it is off by
 * default. It buys the lowest latency and a fixed callback size, and on a WASAPI endpoint it is
 * also the only way past 2 channels.
 *   WASAPI: AUDCLNT_SHAREMODE_EXCLUSIVE, one-period buffer, the device's own format walk.
 *   AAudio: AAUDIO_SHARING_MODE_EXCLUSIVE (the MMAP path) when the device grants it.
 *   CoreAudio: no-op. The sink never takes hog mode, which buys no latency on a Mac.
 *   ASIO/JACK/ALSA(hw:): no-op, those paths are already exclusive by construction.
 *
 * EXACT_RATE refuses a device that cannot run at bwa_desc.sample_rate: the open FAILS naming both
 * rates instead of accepting the OS's resampler. The ARRAY sinks already behave this way; this
 * flag extends the same strictness to the headphone sinks, where the default is to accept a
 * resampled rate and report the degradation through bwa_last_error (https://github.com/aforren1/cave-audio/blob/cf09f64155c1/docs/backends.md rule 6).
 * Use it when a measured rate is part of the experiment, not a preference.
 *   WASAPI: shared mode drops AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM and demands that
 *           IsFormatSupported take the rate as-is; exclusive mode already demanded it.
 *   ALSA:   snd_pcm_hw_params_set_rate_resample(0) plus an exact rate, so a plug PCM cannot
 *           silently resample.
 *   AAudio: the probed device rate must equal the engine rate.
 *   JACK:   the server owns the rate; a mismatch already fails the open.
 *   CoreAudio: no-op, it is always exact. The open sets the device's nominal rate to the engine
 *           rate, and fails naming both when the device has no such rate.
 *
 * TIGHT_BUFFER asks the backend for the SMALLEST device buffer it can take, trading dropout
 * margin for latency. Expect underruns on a loaded machine; it is for a quiet rig, not a default.
 *   ALSA:   2 periods instead of 3.
 *   AAudio: one burst instead of two.
 *   WASAPI: no-op. Exclusive mode already runs a one-period buffer, and shared mode's buffer
 *           belongs to the OS mixer.
 *   ASIO/JACK: no-op, the driver or the server owns the buffer.
 *   CoreAudio: no-op. The device's IO buffer is already set to the engine block.
 * DEEP_BUFFER asks for a DEEPER OUTPUT BUFFER: more latency, more slack for a render that
 * overruns its callback. Only the browser uses it:
 *   WORKLET: a context the sink creates (device NULL) gets latencyHint "playback" instead of
 *            "interactive". An ADOPTED context (device = a handle) keeps the hint its page gave it,
 *            so a page that wants this creates its AudioContext with the hint itself.
 *   Every other backend: no-op.
 * bwa_get_output_latency_frames reports what you actually got. */
#define BWA_SINK_FLAG_EXCLUSIVE    0x1u
#define BWA_SINK_FLAG_EXACT_RATE   0x2u
#define BWA_SINK_FLAG_TIGHT_BUFFER 0x4u
#define BWA_SINK_FLAG_DEEP_BUFFER  0x8u

/* Engine configuration. Zero-init and set what you need - every field's zero is its default. */
typedef struct {
    bwa_profile    profile;
    const char*  layout_path;   /* surveyed speaker geometry (JSON). cave/cave_both. */
    const char*  hrtf_path;     /* HRTF (SOFA) or NULL for built-in. binaural/cave_sim/cave_both. */
    uint32_t     sample_rate;   /* Hz; 0 = 48000. 48 kHz is the validated rate. The DSP is
                                 * rate-derived (96 kHz renders correctly in software), but rates
                                 * above 48 k are unverified against the real Digiface/Dante chain -
                                 * treat 48 kHz as supported until the rig confirms more. */
    uint32_t     block_size;    /* render quantum, frames; 0 = 256. Also the device PERIOD HINT -
                                 * a driver or an OS mixer may run its own size, and the sinks
                                 * adapt, but the render quantum handed to the DSP is exactly this
                                 * regardless; bwa_get_block_size reads it back. */
    bwa_sink_type sink;         /* output-device policy; 0 = AUTO (see bwa_sink_type) */
    /* Device to open, for whichever backend opens it: the friendly name or the stable id from the
     * device query below, matched EXACTLY (never by substring - two endpoints called "Speakers"
     * are common). NULL = the backend's default device (ASIO: the first registered driver with
     * enough output channels; WASAPI: the Windows default render endpoint; CoreAudio: the macOS
     * default output device, and the id there is the device UID). Under AUTO a backend
     * that has no device by this name is skipped, so the name reaches the backend that owns it.
     *
     * It names the PRIMARY device only. Under CAVE_BOTH that is the array; the monitor opens the
     * platform default on its own, because a name that belongs to the array's driver would be
     * skipped by every backend the monitor could use and leave it silent. Pinning the monitor's
     * endpoint wants a field of its own and does not have one yet (https://github.com/aforren1/cave-audio/blob/cf09f64155c1/docs/backend-development.md).
     * `asio_driver` is the legacy spelling of the same field and still compiles. */
    union {
        const char* device;
        const char* asio_driver;
    };
    bool         embree;        /* ray-trace the acoustics sims on Intel Embree - needs an
                                 * Embree-enabled phonon build; falls back to the default ray
                                 * tracer (one stderr notice) otherwise. No-op without the SDK. */
    bool         enable_pathing;/* run the sound-pathing sim from bwa_start (needs scene geometry +
                                 * the Steam Audio build; sources opt in via bwa_source_set_pathing). */
    bwa_bed_decoder bed_decoder;   /* diffuse-bed SH->speaker decoder; 0 = the engine default. */
    /* BWA_SINK_FLAG_* for whichever backend opens the PRIMARY device; 0 = default. Like `device`
     * it does not reach the CAVE_BOTH monitor: an exclusive-mode grab is a decision about the
     * array's interface, not about the machine's headphone endpoint. Carved from what used to be
     * reserved[0], so every field above keeps the offset it had and only the reserved tail
     * shortens - a 0.13 caller's zeroed desc is still a valid 0.14 one. */
    uint32_t     sink_flags;
    uint32_t     reserved[3];   /* zero; reserved so the struct can grow without an ABI break */
} bwa_desc;

/* Result codes for the calls that can fail with a reason (everything else reports through
 * bwa_last_error, or is fire-and-forget). 0 = success, nonzero = the failure class. */
typedef enum {
    BWA_OK           = 0,
    BWA_ERR_CONFIG   = 1,   /* invalid bwa_desc / bad call arguments */
    BWA_ERR_DEVICE   = 2,   /* audio device could not be opened / lacked channels / failed to start */
    BWA_ERR_LAYOUT   = 3,   /* bwa_start: an explicitly-passed layout_path failed to load at
                             * create (the reason is in bwa_last_error, and stably in
                             * bwa_get_layout_error from create on). Fix the file - or pass
                             * layout_path = NULL to opt into the 26-grid default deliberately.
                             * Also: bed_decoder = BWA_DECODE_LAYOUT with a layout that carries
                             * no `bed_decode` block. */
    BWA_ERR_HRTF     = 4,   /* reserved: HRTF failures are currently non-fatal (bwa_last_error) */
    BWA_ERR_STATE    = 5,   /* reserved: wrong-state calls currently report via bwa_last_error */
    BWA_ERR_INTERNAL = 6,   /* reserved */
    BWA_ERR_TRACKER  = 7,   /* tracker (NatNet) connection failed - bwa_last_error has the reason */
    BWA_RESULT_FORCE_U32 = 0x7FFFFFFF   /* pins the ABI width for P/Invoke and GDExtension; never passed */
} bwa_result;

/* ---- lifecycle (control thread; may block/allocate; do at load time) ---- */
BWA_API bwa_engine* bwa_create(const bwa_desc* cfg);
BWA_API bwa_result  bwa_start(bwa_engine* e);   /* opens device(s), starts audio thread */
BWA_API bwa_result  bwa_stop(bwa_engine* e);
BWA_API void      bwa_destroy(bwa_engine* e);
/* Human-readable reason for the most recent failure/degradation on this engine; NULL when clean.
 * Lifetime: the engine clears it at ENTRY to the lifecycle/load-class calls (create, start, the
 * loads, the source creates, tracker_connect). A successful one leaves it NULL, with one deliberate
 * exception: a call that SUCCEEDS but degraded something says so here (bwa_start with two reverb
 * beds configured, for instance, keeps one and reports which). Per-frame calls set it when
 * they REJECT the call (bwa_source_push on a plain source, bwa_source_queue, bwa_play_oneshot on a
 * dead handle, bwa_fdn_set_decay, bwa_material_release, bwa_apply_tuning). A per-frame call that
 * merely ENQUEUES never does, with ONE exception: bwa_commit reports a held async play it had to
 * drop (see bwa_sound_acquire_async). That failure belongs to a play call that already returned
 * successfully frames earlier, so it is the one message here that does NOT describe the call you
 * just made - check for it after commit, not by attributing it to your last fallible call.
 * Otherwise read it right after the call you are checking: a later successful
 * lifecycle call wipes it. The string stays valid until the next bwa_* call on this engine. */
BWA_API const char* bwa_last_error(bwa_engine* e);
/* Why bwa_start will refuse this engine with BWA_ERR_LAYOUT, or NULL when it will not. Settled at
 * bwa_create and never changed after, so unlike bwa_last_error no later call overwrites it: ask
 * any time between create and destroy. Non-NULL for an explicit layout_path that failed to load
 * (missing file, bad JSON, a malformed `bed_decode` block; the engine then runs the default grid)
 * and for bed_decoder = BWA_DECODE_LAYOUT with a layout that carries no `bed_decode`. The string
 * is the engine's and stays valid until bwa_destroy. NULL engine -> NULL. Control thread; does
 * not allocate. */
BWA_API const char* bwa_get_layout_error(bwa_engine* e);
BWA_API uint32_t    bwa_get_version(void);  /* the DLL's BWA_VERSION - check against the header's */
/* Backend actually in use after bwa_start, as "<backend>:<device>" - "asio:Digiface Dante",
 * "wasapi:Headphones (Realtek Audio)", "coreaudio:MacBook Pro Speakers" - or "null"
 * (offline/SILENT), "manual", or "none" (not
 * started). The device part is the OS's own name, UTF-8. The headphone profiles also name the
 * decode in use - "(steam HRTF direct)" / "(simple-pan direct)" for BINAURAL, "(steam HRTF sim)" /
 * "(simple-pan sim)" for CAVE_SIM/CAVE_BOTH. CAVE_BOTH has TWO devices and names both, array
 * first: "asio:Digiface Dante + wasapi:Headphones (Realtek Audio) (steam HRTF sim)".
 * Human-readable (logs/HUDs); program logic wants bwa_get_sink_type. Never parse this string. */
BWA_API const char* bwa_get_audio_backend(bwa_engine* e);
/* The RESOLVED engine config (zero-defaulted desc fields resolved), valid from bwa_create on.
 * Derive time from these - seconds = frames / bwa_get_sample_rate(e) - not from the desc you
 * passed, which may have said 0. The block size is the engine's render quantum (the device may
 * buffer differently; bwa_get_output_latency_frames carries the real render->DAC delay). */
BWA_API uint32_t bwa_get_sample_rate(bwa_engine* e);   /* Hz */
BWA_API uint32_t bwa_get_block_size (bwa_engine* e);   /* frames per render block */
/* The sink actually running - the machine-readable side of bwa_get_audio_backend. Only a
 * SUCCESSFUL bwa_start resolves it: from then on it names the concrete backend that opened. Before
 * start, after stop, and after a FAILED start it reports the configured policy instead, so a start
 * that was refused still answers the backend you demanded rather than what is running. Gate on
 * bwa_start's result first; this call is not a substitute for it. */
BWA_API bwa_sink_type bwa_get_sink_type(bwa_engine* e);

/* ---- Device query (control thread; needs NO engine - call before bwa_create to populate a
 * device picker for bwa_desc.device). Reads the OS's list fresh each call, so a driver or an
 * endpoint that appeared since the last call shows up immediately. It loads, initializes, and
 * opens nothing, so it is safe alongside a running engine too.
 *
 * `backend` must be CONCRETE: AUTO, NULL, and MANUAL report 0 devices. A backend this build does
 * not carry also reports 0. Index 0 is the platform default device where the backend has one
 * (WASAPI's default render endpoint, CoreAudio's default output device); ASIO has no default, so
 * index 0 is just the first registered driver. ---- */
BWA_API uint32_t bwa_get_device_count(bwa_sink_type backend);
/* Copy device `index`'s friendly name into buf (always NUL-terminated, truncated to cap-1) - one
 * of the two exact strings bwa_desc.device accepts. False = index out of range or no buffer. */
BWA_API bool     bwa_get_device_name(bwa_sink_type backend, uint32_t index, char* buf, uint32_t cap);
/* Copy device `index`'s STABLE id into buf - the other string bwa_desc.device accepts. Prefer it
 * when you persist a choice, or when two devices share a friendly name (a headset and a dock
 * often do). ASIO has no separate id, so it reports the driver name. False = out of range. */
BWA_API bool     bwa_get_device_id(bwa_sink_type backend, uint32_t index, char* buf, uint32_t cap);
/* Is the device a (profile, sink, device) request would open LISTED on this machine? Control
 * thread, no engine, and like the three calls above it loads, initializes and opens nothing: it
 * reads the same lists. ASIO and WASAPI are read in one pass; the other backends cost one
 * enumeration per listed device. `device` is bwa_desc.device (NULL or "" = the backend's
 * default). The bindings' opt-in desk fallback asks this before bwa_create.
 *   NULL, MANUAL                         true: they open no device.
 *   ASIO, WASAPI, COREAUDIO + a device   that backend lists the exact name or id (rule 10).
 *   any named backend, no device         that backend lists at least one device.
 *   JACK, ALSA, AAUDIO, WORKLET + device true where this build carries that backend. Named as
 *                                        the sink, these open strings their own list never held
 *                                        (a JACK port pattern, an ALSA PCM such as hw:0,0, an
 *                                        AAudio id), so the list cannot call one missing. False
 *                                        in a build without the backend: that machine is not
 *                                        the rig that named it.
 *   AUTO                                 some backend AUTO would try on THIS platform for this
 *                                        profile's width lists it (the name or id, or with no
 *                                        device at least one device). CAVE and CAVE_BOTH are the
 *                                        array width, BINAURAL and CAVE_SIM stereo. With a
 *                                        device name this is the engine's own AUTO rule: the
 *                                        same order and the same match, so bwa_start skips a
 *                                        backend exactly when this does. With no name bwa_start
 *                                        skips nothing (it tries each backend's default), and
 *                                        this asks only whether there is a device to try.
 *                                        ONE CASE IS STRICTER THAN THE OPEN. On Windows, a stereo
 *                                        profile under AUTO with no device is true only when
 *                                        WASAPI has a default render endpoint. An installed ASIO
 *                                        driver does not count there, although bwa_start still
 *                                        tries ASIO after WASAPI: the driver list is the
 *                                        registry, which says nothing about an output this
 *                                        process can reach, and most ASIO hardware registers
 *                                        render endpoints too. Where it does not, name the
 *                                        device. The array width still counts ASIO, and so does
 *                                        any request with a device name.
 * CAVE_BOTH opens two devices. This checks the primary (the array) only, never the monitor.
 * A backend this build does not carry lists nothing and opens nothing, so it is never present.
 * An unknown profile reads as stereo.
 * True is NOT "it will open": an ASIO driver is listed when it is installed, with or without its
 * hardware; ALSA and CoreAudio list a default device on any machine; too few channels, a wrong
 * rate or another owner all read as listed. False is exact: bwa_start cannot open it. */
BWA_API bool     bwa_device_present(bwa_profile profile, bwa_sink_type sink, const char* device);
/* The ASIO-only spelling, kept because both bindings and the calibration tools call it: exactly
 * bwa_get_device_count/_name with backend = BWA_SINK_ASIO. */
BWA_API uint32_t bwa_get_asio_driver_count(void);
BWA_API bool     bwa_get_asio_driver_name(uint32_t index, char* buf, uint32_t cap);

/* ---- assets (control thread; file I/O; do at load time) ---- */
BWA_API bwa_sound bwa_load_sound(bwa_engine* e, const char* path); /* mono point-source asset; 0 = failure */
/* Like bwa_load_sound but STREAMED from disk for long files (music/ambience). The engine does not
 * decode the file into RAM. A background thread feeds the voice as it plays. Mono (downmixed) at the engine sample rate
 * (a rate mismatch fails - pre-convert, or use bwa_load_sound which resamples). Plays on one voice at a
 * time. 0 = failure. WAV/FLAC/MP3. */
BWA_API bwa_sound bwa_load_sound_streaming(bwa_engine* e, const char* path);
BWA_API void    bwa_unload_sound(bwa_engine* e, bwa_sound snd);    /* safe: retire-acked internally */
/* Load a pre-encoded AmbiX (ACN/SN3D) soundfield, KEEPING its channels (4/9/16 -> order 1/2/3). Plays
 * via bwa_bed_* as a world-locked diffuse bed decoded to the speakers. The load resamples it to the
 * engine rate if needed. 0 = failure (bad channel count / decode error). */
BWA_API bwa_sound bwa_load_ambix(bwa_engine* e, const char* path);
/* Like bwa_load_ambix for legacy FuMa B-format recordings (.amb and friends: WXYZ|RSTUV|KLMNOPQ
 * channel order, MaxN + the W -3 dB). The load converts it to AmbiX, so past this call the asset is
 * indistinguishable from an AmbiX load of the same field. Full 3D sets (4/9/16 channels) and the .amb
 * mixed-order sets (3/5/6/7/8/11 channels), stored in their highest order's ACN slots. */
BWA_API bwa_sound bwa_load_fuma(bwa_engine* e, const char* path);
/* Asset metadata (control thread; any time after a successful load). Frames are at the ENGINE
 * rate (in-memory assets were resampled at load; streams must already match), so
 * seconds = frames / bwa_get_sample_rate(e). get_frames returns 0 for an invalid handle or a
 * stream whose length is unknown (push sources); get_channels returns 1 for a mono point-source
 * asset, 4/9/16 for an ambisonic bed (order 1/2/3), 0 for an invalid handle. */
BWA_API uint64_t bwa_sound_get_frames(bwa_engine* e, bwa_sound snd);
BWA_API uint32_t bwa_sound_get_channels(bwa_engine* e, bwa_sound snd);

/* ---- shared-ownership asset cache (control thread; file I/O; do at load time) ----
 * bwa_load_* above is the EXPLICIT tier: you loaded it, you unload it, once. acquire/release is
 * the SHARED tier over those same loaders - a by-path cache with a refcount, so a client stops
 * rebuilding one. Both tiers are control-thread only and NOTHING new reaches the audio thread:
 * this layer allocates, does the file I/O, and hands the core the same asset it always got.
 *
 * The key is (path, flags). Paths compare case-insensitively with '/' and '\' equivalent
 * (Windows); no ".." or symlink resolution. The same key returns the SAME handle with the
 * refcount bumped. DIFFERENT flags on one path are different entries - a file held in RAM and
 * the same file streamed are two assets, which is exactly the multi-key case a client cache has
 * to special-case today.
 *
 * Mixing the tiers: bwa_unload_sound on an acquired handle is REFUSED (no-op plus an error
 * string), because freeing it would pull the asset out from under the other holders. Release what
 * you acquired, unload what you loaded. bwa_sound_release on a handle the cache does not own is
 * refused the same way. */
typedef enum {
    BWA_LOAD_STREAM = 1 << 0,   /* as bwa_load_sound_streaming: from disk, mono, one voice at a time */
    BWA_LOAD_AMBIX  = 1 << 1,   /* as bwa_load_ambix: a 4/9/16-channel AmbiX bed */
    BWA_LOAD_FUMA   = 1 << 2    /* as bwa_load_fuma: legacy B-format, converted to AmbiX at load */
} bwa_load_flags;
/* flags 0 = bwa_load_sound (decode to mono in RAM). Combinations no loader can express
 * (AMBIX|FUMA, STREAM with either) and unknown bits are REFUSED with a bwa_last_error message,
 * never silently narrowed to one of them. 0 = failure. */
BWA_API bwa_sound bwa_sound_acquire(bwa_engine* e, const char* path, uint32_t flags);
/* Drop one reference. The last release unloads through the same retire-ack path as
 * bwa_unload_sound, so releasing an asset that is still playing is safe. */
BWA_API void      bwa_sound_release(bwa_engine* e, bwa_sound snd);
/* Async twin: returns a usable handle IMMEDIATELY and decodes on the engine's loader thread (one
 * thread, started on the first async acquire, joined in bwa_destroy). Play it at once - the
 * source binds and stays SILENT until the data lands, then starts from the top of the asset on
 * the block it arrives. That hold is a CONTROL-thread hold: the audio thread is only ever handed
 * a finished asset, so it neither allocates nor branches for this.
 * This is for content that appears MID-SESSION. The CAVE's normal path is load-time and
 * synchronous - use bwa_sound_acquire there.
 * BWA_LOAD_STREAM loads synchronously here (a stream open is cheap and already decodes off the
 * control thread). bwa_play_oneshot and bwa_source_queue REFUSE a not-ready handle: neither can
 * be held, a oneshot because it owns no handle to start later, a queue entry because it resolves
 * at bind time. A decode that FAILS never becomes ready - release the handle and read the reason
 * from bwa_last_error at the bwa_sound_is_ready call.
 * The KIND rule still holds while the decode is in flight: a handle acquired with BWA_LOAD_AMBIX or
 * BWA_LOAD_FUMA is a bed and only bwa_bed_play takes it, anything else is a point source and only
 * bwa_source_play / _play_at / _play_loop take it. The wrong one is refused AT the play call (the
 * flags fix the kind, even though the not-yet-decoded handle still reports 0 channels), and a held
 * play whose asset lands as the other kind is dropped rather than bound, with a notice through
 * bwa_last_error at the bwa_commit that dropped it. */
BWA_API bwa_sound bwa_sound_acquire_async(bwa_engine* e, const char* path, uint32_t flags);
/* Has the data landed? True for anything acquired synchronously; false for a handle the cache
 * does not own. Calling it also adopts finished loads, as does bwa_commit, so a client that polls
 * this or commits every frame needs nothing else. */
BWA_API bool      bwa_sound_is_ready(bwa_engine* e, bwa_sound snd);
/* The handle for (path, flags) if the cache ALREADY holds it, else 0. A pure lookup: it never
 * loads, never touches the disk, and never takes a reference, so it is the call to probe with.
 * Do NOT probe with bwa_sound_acquire: a miss there LOADS the file, which turns a metadata
 * question into a hidden decode (and decodes mono, so an ambisonic bed would answer 1 channel).
 * A still-loading async entry answers with its handle - it is resident, ask bwa_sound_is_ready
 * about the data. A failed one answers 0: it holds nothing to answer about.
 * This exists for bindings whose public API is BY PATH (unload this file, how long is this clip).
 * Because it takes no reference, the handle it returns is only as alive as the references you
 * already hold: do not release against it. */
BWA_API bwa_sound bwa_sound_find(bwa_engine* e, const char* path, uint32_t flags);

/* ---- sources (control thread; non-blocking, enqueue only) ----
 * The model: a source drives at most ONE voice. Play on an already-playing source restarts it
 * (and a new sound replaces the old). The same bwa_sound can play on any number of sources at
 * once. Sound-position readback is bwa_source_get_playhead_frames. bwa_source_set_pos below is the
 * SPATIAL position, the playhead is the CONTENT position; they are unrelated. */
BWA_API bwa_source bwa_source_create(bwa_engine* e);              /* handle returned synchronously */
BWA_API void     bwa_source_destroy(bwa_engine* e, bwa_source s);
/* Voice-steal priority, 0 = expendable .. 255 = protected (default 128; out-of-range clamps).
 * When the voice pool is full, bwa_source_create stops the lowest-priority active source to make
 * room for the new one (so an overload drops the least-important sound instead of failing the
 * new one). Set high on music/critical SFX. */
BWA_API void     bwa_source_set_priority(bwa_engine* e, bwa_source s, int priority);
/* ROOM space, right-handed, meters. Each axis must be finite and within +/-1e6 m; outside that the
 * call is a silent no-op and the previous position stands (the same bound guards every position the
 * ABI takes - https://github.com/aforren1/cave-audio/blob/cf09f64155c1/docs/api.md, "Coordinates have a range, not just a finiteness rule").
 * Commit-gated: takes effect at the next bwa_commit. */
BWA_API void     bwa_source_set_pos(bwa_engine* e, bwa_source s, float x, float y, float z);
BWA_API void     bwa_source_set_gain(bwa_engine* e, bwa_source s, float linear);
/* Timed gain fade: glide the source's gain to `gain` over `seconds` (engine-side, so no per-frame
 * scripting; seconds <= 0 sets it immediately). A later bwa_source_set_gain or fade replaces it.
 * bwa_source_fade_out fades to silence and then STOPS the voice (the click-free stop path) - the
 * one-call answer to "fade this out and clean it up". Per-frame-safe. */
BWA_API void     bwa_source_fade_to (bwa_engine* e, bwa_source s, float gain, float seconds);
BWA_API void     bwa_source_fade_out(bwa_engine* e, bwa_source s, float seconds);
/* Mix groups (ids 0..BWA_GROUPS-1; sources start in group 0): group gain multiplies into every
 * member's gain solve (ramped), and a paused group ramps out + freezes its members' playheads
 * exactly like per-voice pause - "duck the SFX, keep the dialog", scene-wide category control
 * without touching each source. All per-frame-safe. Out of range: set_group falls back to group
 * 0; group gain/pause/stop calls are ignored.
 *
 * bwa_group_stop stops every member of one group; bwa_stop_all stops every voice in the engine
 * whatever its group - the one-call scene transition, instead of the hand-rolled loop every client
 * was writing. Both take the SAME click-free path as bwa_source_stop: each voice fades to silence
 * over one block (~5 ms), then ends, so a whole-scene stop cannot pop. Both also drop each stopped
 * voice's pending chain (bwa_source_queue), so nothing you queued starts after the transition.
 * BEDS are voices, so bwa_bed_* stops with everything else. A stopped source handle stays VALID
 * and re-playable; only bwa_play_oneshot's transient voices are recycled. A PUSH source's voice
 * stops like any other, but its feed ring is NOT ended - only bwa_source_stop / bwa_source_push_end
 * do that, so end it yourself if you are done with it. Neither call touches group gains, group
 * pause, the global pause, or the master gain: a stop stops sound, it does not reset the mixer.
 * Both also drop the plays still waiting on an async decode (bwa_sound_acquire_async), which
 * would otherwise start by themselves the moment their data lands: bwa_stop_all drops every one,
 * bwa_group_stop the ones issued on sources IN that group. So a play you issued and then stopped
 * never sounds, whichever stop you used. The group a still-decoding play belongs to is the one its
 * SOURCE was in when the stop ran, since the play itself has not reached a voice yet. */
#define BWA_GROUPS 8
BWA_API void     bwa_source_set_group(bwa_engine* e, bwa_source s, uint32_t group);
BWA_API void     bwa_group_set_gain  (bwa_engine* e, uint32_t group, float linear);
BWA_API void     bwa_group_set_paused(bwa_engine* e, uint32_t group, bool paused);
BWA_API void     bwa_group_stop      (bwa_engine* e, uint32_t group);
BWA_API void     bwa_stop_all        (bwa_engine* e);
/* Playback rate (1 = native; clamped to [0.25, 4]): a fractional-cursor linear-interp resample of
 * IN-MEMORY sounds - variation on repeated one-shots, slow-mo, engines. Rate changes GLIDE across a
 * block (a change bends the pitch, never steps it) and compose with Doppler. Streamed sounds ignore
 * it (the stream ring is sequential); beds are unaffected. Per-frame-safe. */
BWA_API void     bwa_source_set_pitch(bwa_engine* e, bwa_source s, float rate);
/* Play `snd` on this source (looping or one-shot). Play on an already-playing source RESTARTS it
 * (new sound, un-paused, from frame 0). The start is click-free: every play fades in over a FIXED
 * 5 ms raised cosine, 0.5 - 0.5 cos(pi k / L) for output frame k after the start sample, with
 * L = round(0.005 x sample rate) (240 at 48 kHz). The start sample itself is exactly 0 and the play
 * is at full gain from frame L on. The shape does not depend on the block size or on where a
 * scheduled start falls in its block, so every onset is the same samples. The voice's other gains
 * (panning, occlusion, directivity, the sends) start at their current targets instead of ramping
 * from 0, so the envelope is the only onset shaping, and the NEW onset never pops even when the
 * asset does not begin near zero. The OLD content does: a play on a source that is still sounding
 * cuts what it was playing at the block boundary with no fade-out, and that step clicks (a full-scale
 * one for a sustained full-scale sound). To re-trigger cleanly, alternate between two sources, or
 * stop (or fade out) and play only once the fade has landed: bwa_poll_ended reports it, and a stop
 * and a play that reach the engine in the same block are just a play. (Under the Steam sim a
 * source's FIRST play has no occlusion result yet: it starts clear and ramps once the sim publishes. Early reflections keep their own ramp, since the
 * previous play's reflections may still be ringing.) Counted in output frames, so
 * bwa_source_set_pitch does not stretch it; a stream's envelope starts at its first delivered
 * sample, not during an underrun before it.
 * bwa_source_set_onset_ramp turns it off per source for verbatim playback. Stop, pause, seek and
 * fades keep their one-block ramps. Beds (bwa_bed_play) take the same envelope on every SH channel
 * before the decode, so the whole field fades in together; bwa_bed_set_onset_ramp is their opt-out. */
BWA_API void     bwa_source_play(bwa_engine* e, bwa_source s, bwa_sound snd, bool loop);
/* Sample-accurate scheduled play: begin output exactly when the engine's dsp clock reaches
 * `start_sample` (the voice is silent until then, then starts at the precise in-block sample).
 * Get "now" from bwa_get_dsp_time_frames (the clock/scheduling section below) and add a delay. For
 * example, to play 0.5 s out: bwa_get_dsp_time_frames(e) + rate/2. A start_sample already in the past plays
 * immediately (best-effort). 0 = play now (== bwa_source_play). */
BWA_API void     bwa_source_play_at(bwa_engine* e, bwa_source s, bwa_sound snd, bool loop, uint64_t start_sample);
/* Loop a sub-region (the intro->loop pattern): play from the start of the sound but, on reaching
 * loop_end, wrap back to loop_beg instead of the clip end - so a non-repeating intro [0, loop_beg)
 * plays once, then the body [loop_beg, loop_end) loops forever. Frames are engine-rate (seconds =
 * frame / rate). loop_end 0 means the clip end, so loop_beg 0 / loop_end 0 == bwa_source_play(loop
 * = true). Out-of-range bounds or loop_beg >= loop_end fall back to whole-clip looping. In-memory
 * sounds only. A streamed source loops its whole file (the ring is sequential, so the region is
 * ignored). Always loops. Same threading + guards as bwa_source_play. The loop seam is a hard wrap
 * (no crossfade), so the loop points want matched endpoints, as with any looped asset. */
BWA_API void     bwa_source_play_loop(bwa_engine* e, bwa_source s, bwa_sound snd, uint64_t loop_beg, uint64_t loop_end);
BWA_API void     bwa_source_stop(bwa_engine* e, bwa_source s);
/* Schedule a click-free stop: when the engine's dsp clock reaches stop_sample, the voice fades to
 * silence over one block (the same click-free path as bwa_source_stop) and ends - never a hard cut,
 * so a scheduled stop cannot pop. Block-granular: the fade begins in the block that contains
 * stop_sample, so silence lands within ~one block (~5 ms at 256/48k) of it. A stop_sample already
 * in the past stops immediately (best-effort). A later bwa_source_play / _play_at / _play_loop on
 * the same source clears a pending stop. Get "now" from bwa_get_dsp_time_frames, like bwa_source_play_at.
 * For push sources use bwa_source_stop / _push_end (their ring is control-thread owned). */
BWA_API void     bwa_source_stop_at(bwa_engine* e, bwa_source s, uint64_t stop_sample);
/* Gapless chaining: queue `snd` to play seamlessly the instant the current sound ends - no silence
 * at the seam (the mixer swaps sounds mid-block if the boundary falls there). Queue several to build
 * a sequence (A ends -> B -> C ...); a queued sound with `loop` = true is the terminal, looping item
 * (an intro clip then a looping body across two files: play(intro, loop=false) then queue(body,
 * loop=true)). Up to 7 pending (further queues drop). QUEUE AFTER the play: bwa_source_play / _at /
 * _loop RESTART the source and clear the queue. Nothing chains after a LOOPING current sound (it
 * never ends) or a stopped one. In-memory mono sounds only, on both ends: the engine rejects a
 * multichannel/streamed/push `snd` (see bwa_last_error), and it ignores a queue behind a streamed
 * current sound. The playhead (bwa_source_get_playhead_frames) restarts at each chained item. The
 * voice reads as playing throughout. Per-frame-safe. bwa_source_clear_queue drops the pending chain. */
BWA_API void     bwa_source_queue(bwa_engine* e, bwa_source s, bwa_sound snd, bool loop);
BWA_API void     bwa_source_clear_queue(bwa_engine* e, bwa_source s);
/* Pause/resume the source's voice in place. The gate ramps over one block (~5 ms - no click) and the
 * playhead freezes once silent, so resume continues exactly where pause landed. Works for in-memory,
 * streamed, and bed sounds. A paused voice still reads as playing (it has not ended); bwa_source_play
 * always starts un-paused. */
BWA_API void     bwa_source_set_paused(bwa_engine* e, bwa_source s, bool paused);
/* Jump the voice's content position to `frame` (engine-rate frames into the sound). Click-free: the
 * voice ramps out, jumps, ramps back in (~10 ms end to end); on a paused voice the jump is immediate
 * (and stays paused). Past-the-end: loops wrap, one-shots end. Issued after a play still held on a
 * bwa_sound_acquire_async decode, it rides with that play and lands with it. In-memory and bed
 * sounds only - streamed sounds ignore it (the stream ring cannot jump). */
BWA_API void     bwa_source_seek(bwa_engine* e, bwa_source s, uint64_t frame);
/* Play REGION: bound the voice's content to [start_frame, end_frame) in engine-rate frames.
 * end_frame 0 means the asset end (the default state). Reaching end_frame ENDS a non-looping voice,
 * exactly as reaching the asset end does (it reports through bwa_poll_ended, and a queued sound
 * chains); a LOOPING voice wraps back to start_frame instead and reports through bwa_poll_looped.
 * So a loop region and a truncated one-shot are the same call.
 *
 * Set it AFTER the play: the bounds resolve against the bound asset, and any bwa_source_play /
 * _play_at / _play_loop RESETS the region (bwa_source_play_loop is how you set one at play time).
 * That order holds for an asset still decoding under bwa_sound_acquire_async too: the region rides
 * with the held play and lands with it.
 * The region does not move the playhead - a region set mid-play takes effect at the next boundary,
 * so a cursor already past end_frame ends or wraps on the next block, and one before start_frame
 * plays on until end_frame. That catch-up wrap counts as ONE wrap in bwa_poll_looped however far
 * past end_frame the cursor was: the region moved, the content did not play through it.
 * bwa_source_seek lands INSIDE the region: below start_frame clamps up to
 * it, at or past end_frame wraps (looping) or ends (one-shot). end_frame out of range means the
 * asset end; end_frame <= start_frame (with end_frame != 0) is refused (see bwa_last_error).
 * start_frame at or past the asset end means the WHOLE clip, not an empty region.
 * In-memory and bed sounds only, the same scope as bwa_source_seek - streamed and push sources
 * ignore it (their ring is sequential). Per-frame-safe. */
BWA_API void     bwa_source_set_region(bwa_engine* e, bwa_source s, uint64_t start_frame, uint64_t end_frame);
/* Is the source's voice still producing audio? Control-thread poll (latest-wins readback): true while
 * a sound plays, false once a non-loop sound finishes, after stop, or for a stale/destroyed handle.
 * A play already ENQUEUED for the audio thread reads true before the thread runs it, INCLUDING a
 * re-play on a handle whose previous voice already ended (the published state carries a play
 * sequence, so it cannot mistake "not playing, before your play" for "after it"). A play HELD on a
 * still-decoding bwa_sound_acquire_async asset is the one exception: nothing is enqueued yet, so it
 * honestly reads false until the decode lands. Use bwa_sound_is_ready to watch for that.
 * Best-effort: you may never observe a sound shorter than your poll interval as playing. That is
 * exactly why bwa_poll_ended exists. Prefer it for completion. */
BWA_API bool     bwa_source_is_playing(bwa_engine* e, bwa_source s);
/* Drain the handles whose voices have ENDED since the last call, oldest first. Writes at most `cap`
 * to `out` and returns how many. This is completion as an EVENT rather than a poll, so you no longer
 * have to reconstruct it by edge-detecting bwa_source_is_playing, which misses any sound shorter than
 * your frame interval. Control thread.
 *
 * A voice ENDS when it runs off the end of its sound (or region, or queue) OR when an explicit stop
 * brings it to silence: bwa_source_stop, bwa_source_stop_at, bwa_source_fade_out, bwa_group_stop,
 * bwa_stop_all, and their bwa_bed_* twins. A stop reports once the fade lands, not when you call it,
 * and it reports a LOOPING voice too. Each play reports AT MOST ONCE: a stop after the voice already
 * ended (or whose fade meets its natural end) adds nothing, a stop on a source that is not playing
 * adds nothing, and a re-play issued before the next bwa_commit drains the report drops it. Every
 * playable kind reports: in-memory, streamed and push sources, and beds.
 *
 * Handles come back as you knew them, so comparing against a stored handle works. A plain source's
 * handle stays VALID (you can re-play it, and doing so is normal); only a oneshot's transient handle
 * is recycled, and those are never reported here because you were never given one. A STOLEN source
 * (a full pool's bwa_source_create took it) reports once its fade lands, or at once when a burst of
 * steals leaves no room to fade and the create cuts it, under the handle you held. The steal killed
 * that source, so compare the handle but call nothing on it. A destroyed source
 * does not report: its handle is dead, so a pending report is dropped.
 *
 * The same drain bwa_commit runs fills this, so poll after commit. Unpolled events are bounded and
 * drop OLDEST; pass `dropped_out` (or NULL) to read the running dropped total, which is how you tell
 * "nothing finished" from "I did not poll often enough". */
BWA_API uint32_t bwa_poll_ended(bwa_engine* e, bwa_source* out, uint32_t cap, uint64_t* dropped_out);
/* The loop-boundary sibling of bwa_poll_ended: drain the handles whose voices WRAPPED at a loop
 * point since the last call, oldest first. A looping voice never ends on its own, so bwa_poll_ended
 * reports it only once you stop it; this is how you pace trials or cue visuals off a loop. Same
 * drain point (the one bwa_commit runs), same handles-as-you-knew-them contract, same bounded
 * drop-OLDEST ring with its own `dropped_out` total. Control thread.
 *
 * ONE ENTRY PER WRAP, not per block or per poll: a short loop can wrap several times inside a single
 * audio block and every wrap is reported. The wrap point is the loop region's end when one is set
 * (bwa_source_play_loop / bwa_source_set_region), else the asset end. Shrinking a region under a
 * live cursor is the one thing that is NOT counted span by span: the cursor catches up in one step
 * and reports one wrap, because nothing played through the spans it skipped. In-memory and bed voices only -
 * a streamed source loops inside the stream, which this never sees. One-shot voices are never
 * reported (they do not loop, and you were never given their handle). */
BWA_API uint32_t bwa_poll_looped(bwa_engine* e, bwa_source* out, uint32_t cap, uint64_t* dropped_out);
/* The voice's CONTENT playhead in engine-rate frames (seconds = playhead / rate) as of the last
 * rendered block - the engine-owned truth for sync/UI (NOT the spatial position; that is
 * bwa_source_set_pos's domain). It freezes under pause, lands where a seek lands, tracks pitch,
 * wraps with a loop, and for stream/push sources counts frames actually CONSUMED (an underrun
 * slips it, like the audible clock). A finished non-loop voice keeps its final value; an idle
 * voice, a play_at still held silent, or a stale handle reads 0. Block-granular latest-wins
 * readback like is_playing - for tighter-than-a-block timing use bwa_get_dsp_time_frames arithmetic.
 * The full contract: https://github.com/aforren1/cave-audio/blob/cf09f64155c1/docs/api.md, "The playhead is a poll too". */
BWA_API uint64_t bwa_source_get_playhead_frames(bwa_engine* e, bwa_source s);
/* Fire-and-forget: an internal transient voice at (x,y,z), recycled when the sound ends - no
 * handle to manage. Default priority, and it never STEALS: with the voice pool (or the command
 * ring) momentarily full the engine DROPS the oneshot, so spam can't evict named sources.
 * Returns whether it was accepted. False means you will hear nothing, and bwa_last_error says
 * which drop it was (stale handle, multichannel asset, or the full-pool/full-ring case). There
 * is no handle to poll. To track the voice, use bwa_source_create + bwa_source_play instead.
 * (x,y,z) takes bwa_source_set_pos's bound (finite, within +/-1e6 m); out of range it returns
 * false, because a oneshot has no previous position to fall back on. */
BWA_API bool     bwa_play_oneshot(bwa_engine* e, bwa_sound snd, float x, float y, float z, float gain);

/* ---- clock / scheduling (control thread; the time base for bwa_source_play_at) ---- */
/* The engine's dsp-sample clock: the most recently rendered block's first sample - the device
 * sample position when running, an internal block counter otherwise. Monotonic; 0 before the
 * first block. */
BWA_API uint64_t bwa_get_dsp_time_frames(bwa_engine* e);
/* The (output sample position, host time) pair stamped INSIDE the last block callback - the
 * jitter-free wall<->dsp bridge for AV sync (pairing bwa_get_dsp_time_frames with your own clock read
 * carries up to a block of slack; this does not). Map with
 *   dsp_at(T) = dsp_sample + (T_ns - host_time_ns) * rate / 1e9,   then bwa_source_play_at.
 * host_time_ns is the platform's monotonic clock on a BACKEND-DEFINED epoch - anchor it against
 * your own monotonic clock and refresh the offset per frame (clocks drift ~ppm). Returns false
 * (outputs untouched) until a host-stamped block renders; the manual sink stamps a nominal,
 * wall-free time (exact for arithmetic, not real wall time). Lock-free.
 * Full recipe (epochs, graphics-side events, Unity helpers): https://github.com/aforren1/cave-audio/blob/cf09f64155c1/docs/api.md,
 * "Land a sound on a visual event". */
BWA_API bool     bwa_get_clock(bwa_engine* e, uint64_t* dsp_sample, uint64_t* host_time_ns);
/* A direct read of the clock bwa_get_clock's host_time_ns is stamped with: nanoseconds, the same
 * BACKEND-DEFINED epoch, monotonic, only DIFFERENCES mean anything. Engine-free - no handle, so it
 * is callable before bwa_create and after bwa_destroy. Control thread (it is a plain counter read,
 * but the ABI makes no audio-thread promise). Per platform it is QPC on Windows,
 * mach_absolute_time on macOS, and CLOCK_MONOTONIC on Linux and Android.
 *
 * WHY: it turns "what is the offset between my clock and the engine's" from an estimate into a
 * measurement. Sandwich this call between two reads of your own clock:
 *     a = my_clock(); h = bwa_host_time_ns(); b = my_clock();
 *     offset = h - (a + b) / 2;                 // my_clock time T  ->  host ns  T + offset
 * The error is bounded by (b - a) / 2, which you can SEE, and there is no convergence period -
 * one sandwich is enough, and you can repeat it whenever you want a tighter bound or a fresh
 * anchor. The alternative, a decaying max over the per-block bwa_get_clock stamps, stays valid and
 * is the fallback for a caller who cannot reach this call (an older DLL, or a host whose clock is
 * only readable from another process). See https://github.com/aforren1/cave-audio/blob/cf09f64155c1/docs/api.md, "Land a sound on a visual event".
 *
 * Whether your own clock IS this clock: on Windows and macOS most "high-resolution" clocks are,
 * because there is only one such counter (Python time.perf_counter is QPC on Windows and mach on
 * macOS; Psychtoolbox GetSecs the same). On Linux they diverge: perf_counter is CLOCK_MONOTONIC and
 * matches, Psychtoolbox GetSecs is CLOCK_REALTIME and does NOT (it steps with NTP and the system
 * clock). Python time.monotonic does not match on Windows - it is GetTickCount64, ~15.6 ms
 * granularity. When your clock is a different clock the offset still works, it just re-measures at
 * whatever rate the two clocks drift apart, so re-run the sandwich periodically.
 *
 * Two backends stamp with a DRIVER-supplied host time rather than reading this clock, and both are
 * still the same OS clock: an ASIO driver's ASIOTime.systemTime is used only when its own stamps
 * show it is on QPC (the SDK documents it as timeGetTime, which is not), and otherwise the sink
 * reads QPC itself at callback entry;
 * JACK's jack_get_cycle_times reports CLOCK_MONOTONIC microseconds through the server's DLL, so
 * the stamp is FILTERED (smoothed against the device clock) but on the same base. WASAPI (IAudioClock
 * reports its position paired with the QPC value at that instant), ALSA (CLOCK_MONOTONIC htstamp),
 * AAudio (getTimestamp asked for CLOCK_MONOTONIC), CoreAudio (the IO cycle's own mHostTime, which is
 * mach_absolute_time) and the null sink are all on this clock too.
 * The manual sink is the one exception: its stamps are SYNTHESIZED from the sample position, so
 * they are exact for arithmetic and unrelated to any wall clock - an offset measured against it
 * means nothing. */
BWA_API uint64_t bwa_host_time_ns(void);
/* How fast the device clock runs against the host clock. bwa_get_clock's pair is an exact INSTANT,
 * an extrapolation at the nominal rate drifts. The two are different oscillators, and 10 ppm is
 * 36 ms per hour, which is the whole long-show AV-sync problem. This is the slope: an exponentially
 * weighted least-squares fit (~2 min window) over the per-block stamps, so
 *   dsp_at(T) = dsp_sample + (T_ns - host_time_ns) * rate_hz / 1e9
 * stays true across a show instead of only near the anchor. Re-anchoring per frame off bwa_get_clock
 * needs none of this. A MINUTES-long extrapolation needs it, as does a drift readout for the rig
 * log, or reconciling with an external master (video, timecode, another node). */
typedef struct bwa_clock_model {
    double   ppm;        /* device clock vs host clock, parts per million (+ = device fast) */
    double   ppm_sigma;  /* 1-sigma standard error of `ppm` - the fit's own confidence. Assumes
                          * independent stamp noise, so real correlated jitter makes it optimistic:
                          * read it as a lower bound. Shrinks as span_s grows. */
    double   rate_hz;    /* fitted device rate in samples per host second (nominal x (1 + ppm/1e6)) */
    double   span_s;     /* host seconds of stamps behind the fit; the number is worth trusting to
                          * sub-ppm after a minute or two (watch ppm_sigma, not the clock) */
    double   jitter_ns;  /* rms residual of the stamps about the fit - driver stamp quality. A driver
                          * stamping from its own hardware reads ~microseconds; the QPC-synthesized
                          * fallback (no systemTime on QPC) carries callback-dispatch jitter on top. */
    uint32_t stamps;     /* effective (exponentially weighted) stamp count in the fit */
} bwa_clock_model;
/* False with `out` untouched until the fit has ~1 s of stamps: before bwa_start, under a backend
 * with no host stamp, and again for ~1 s after a restart re-bases the device sample position (the
 * fit reseeds rather than draw a line through the jump). The manual sink's clock is SYNTHESIZED from
 * the sample position, so it fits ppm = 0 exactly - true of that fiction, not of any hardware.
 * Lock-free. Same seqlock as bwa_get_clock, so the pair and the model agree on a block. */
BWA_API bool     bwa_get_clock_model(bwa_engine* e, bwa_clock_model* out);
/* The primary device's self-reported render->DAC latency in FRAMES at the engine rate
 * (ASIOGetLatencies - the Digiface includes its Dante buffering; on CoreAudio the device latency,
 * its safety offset, the stream latency and the IO buffer): audio scheduled for dsp time T
 * is HEARD at T + latency. The audio half of AV alignment (the video half - display delay - you
 * measure once; https://github.com/aforren1/cave-audio/blob/cf09f64155c1/docs/api.md). 0 = unknown or no physical output (null sink, or before
 * bwa_start). Constant while the device is open, with one exception: on CoreAudio it follows the
 * device's IO buffer, which belongs to the whole process, so a second engine or a host engine
 * that resizes that buffer moves this number to match. */
BWA_API uint32_t bwa_get_output_latency_frames(bwa_engine* e);

/* ---- procedural (push) sources: engine-generated audio, no file (full story: https://github.com/aforren1/cave-audio/blob/cf09f64155c1/docs/api.md,
 *      "Procedural (push) sources") ----
 * bwa_source_create_push returns a source whose voice plays mono float PCM you PUSH at the engine
 * rate through a per-source ring (65536 frames, ~1.37 s at 48 kHz). A normal source otherwise:
 * position/gain/spread/occlusion/Doppler/groups/fades all apply, while the engine rejects
 * play/seek/pitch. It consumes from create: underrun renders silence without losing your place (the
 * clock slips, never drops). Push from the ONE control thread, a frame ahead. bwa_source_push
 * returns the count accepted (< n = ring full, so pace with bwa_source_push_space). Non-finite
 * samples become 0, and the engine clamps samples beyond +-32 (+30 dBFS): finite-but-absurd values
 * would otherwise overflow the bus into filter state. File loads sanitize identically.
 * bwa_source_push_end ends the voice once the ring drains (one-way - not restartable; stop/fade_out
 * end it the same way, set_paused just silences). destroy releases the ring, safe while playing. */
BWA_API bwa_source bwa_source_create_push(bwa_engine* e);            /* 0 = failure (see bwa_last_error) */
BWA_API uint32_t   bwa_source_push(bwa_engine* e, bwa_source s, const float* frames, uint32_t n);
BWA_API uint32_t   bwa_source_push_space(bwa_engine* e, bwa_source s);
BWA_API void       bwa_source_push_end(bwa_engine* e, bwa_source s);

/* ---- global mix control (control thread; live, per-frame-safe) ---- */
/* Master gain: one ramped scalar over the whole mix - voices, beds, reverb/pathing, and the
 * direct-binaural field under BWA_PROFILE_BINAURAL - applied
 * BEFORE the per-speaker align stage (trims and the raw channel-test signal stay calibrated) and
 * before the limiter (which still guards the sum). The volume knob / scene fade. It ramps across a
 * block, so slider drags never zipper. */
BWA_API void     bwa_set_master_gain(bwa_engine* e, float linear);
/* Global pause (app focus loss, menu pause): EVERY voice ramps out and freezes - memory,
 * streamed, and bed alike - and resume continues exactly. Same semantics as per-voice pause
 * (paused voices still read as playing). */
BWA_API void     bwa_set_paused(bwa_engine* e, bool paused);

/* ---- ambisonic beds (control thread; a world-locked soundfield decoded straight to the speakers,
 * not DBAP-panned - for diffuse/ambient content). Play a bwa_load_ambix asset; no position. Occlusion
 * and directivity do NOT apply to a bed (it is world-locked diffuse). bwa_bed_play requires a
 * multichannel asset and bwa_source_play a mono one. The engine rejects a mismatch (see bwa_last_error),
 * including one still decoding: an async handle is judged on the flags it was acquired with. ---- */
BWA_API bwa_bed bwa_bed_create(bwa_engine* e);
BWA_API void  bwa_bed_play(bwa_engine* e, bwa_bed b, bwa_sound snd, bool loop);
/* The scheduled and intro-to-loop play forms, bed-typed: same time base as bwa_source_play_at
 * (bwa_get_dsp_time_frames) and same region semantics as bwa_source_play_loop. They are separate calls
 * rather than bwa_source_* aliases because the multichannel-asset check runs the other way round. */
BWA_API void  bwa_bed_play_at(bwa_engine* e, bwa_bed b, bwa_sound snd, bool loop, uint64_t start_sample);
BWA_API void  bwa_bed_play_loop(bwa_engine* e, bwa_bed b, bwa_sound snd, uint64_t loop_beg, uint64_t loop_end);
BWA_API void  bwa_bed_set_gain(bwa_engine* e, bwa_bed b, float linear);   /* master gain, ramped */
/* Full 3-axis orientation of the bed's soundfield (radians): LEVEL or reorient a recorded soundfield
 * whose capture wasn't upright, line a capture up with the scene, or spin it slowly for effect.
 * Positive yaw turns the field about the room's vertical axis from room +z/front toward room +x;
 * positive pitch tilts the field's front (+z) upward; positive roll tilts its top toward the room's
 * right (-x). Applied roll -> pitch -> yaw. Yaw-only (pitch=roll=0) stays on the exact closed-form
 * phasor path (each degree's +-m pair rotates by m*yaw - exact, all orders). Any pitch/roll runs a
 * full SH rotation matrix (Ivanic-Ruedenberg). The engine rebuilds that matrix per block from angles
 * that glide at ~one turn/s: click-free and live, applied before EITHER bed renderer (matrix and
 * parametric see the same turned field). Per-frame-safe. */
BWA_API void  bwa_bed_set_orientation(bwa_engine* e, bwa_bed b, float yaw_rad, float pitch_rad, float roll_rad);
BWA_API void  bwa_bed_stop(bwa_engine* e, bwa_bed b);
BWA_API void  bwa_bed_destroy(bwa_engine* e, bwa_bed b);
/* The rest of a bed's control surface matches the bwa_source_* call of the same name (a bed IS a
 * voice - same pool, same semantics; these are DELIBERATE aliases so bed code never mixes prefixes):
 * the scheduled stop, timed fades (fade_out = the click-free stop), pause/seek/region (resume and
 * jump land exactly, and the region wraps or ends the bed the same way), steal priority (a bed
 * competes for voices like any source - protect a music bed with 255), mix groups, and the
 * is-playing/playhead readbacks. bwa_poll_ended and bwa_poll_looped report bed handles too; they are
 * engine-wide drains, so they have no bed-named twin.
 *
 * What has NO bed alias, and why: position and every spatial call (pos, spread, extent, size,
 * proximity, attenuation, doppler, air absorption, occlusion, directivity) - a bed is world-locked
 * and carries no position. The reverb, early-reflection, and pathing sends - the bed decode never
 * writes the aux bus those read. bwa_source_set_channel - a bed decodes to all speakers by
 * definition, and the route is skipped before it is consulted. bwa_source_queue / _clear_queue - a
 * bed does not chain (the queue is in-memory mono only, and the bed mix never pops it). The
 * bwa_source_desc tier (preset / create_desc / apply / get_desc) - that struct is a point-source
 * configuration. Pitch is a no-op on beds (see bwa_source_set_pitch). */
BWA_API void  bwa_bed_stop_at(bwa_engine* e, bwa_bed b, uint64_t stop_sample);
/* The onset envelope's opt-out, bed-typed: bwa_source_set_onset_ramp's semantics (sticky, applies
 * at the play's first block, a gate-moving first block keeps the envelope). Off plays the bed's SH
 * channels verbatim from the start sample. */
BWA_API void  bwa_bed_set_onset_ramp(bwa_engine* e, bwa_bed b, bool on);
BWA_API void  bwa_bed_fade_to (bwa_engine* e, bwa_bed b, float gain, float seconds);
BWA_API void  bwa_bed_fade_out(bwa_engine* e, bwa_bed b, float seconds);
BWA_API void  bwa_bed_set_paused(bwa_engine* e, bwa_bed b, bool paused);
BWA_API void  bwa_bed_seek(bwa_engine* e, bwa_bed b, uint64_t frame);
BWA_API void  bwa_bed_set_region(bwa_engine* e, bwa_bed b, uint64_t start_frame, uint64_t end_frame);
BWA_API void  bwa_bed_set_priority(bwa_engine* e, bwa_bed b, int priority);
BWA_API void  bwa_bed_set_group(bwa_engine* e, bwa_bed b, uint32_t group);
BWA_API bool  bwa_bed_is_playing(bwa_engine* e, bwa_bed b);
BWA_API uint64_t bwa_bed_get_playhead_frames(bwa_engine* e, bwa_bed b);

/* ---- materials / occlusion (control thread; needs the Steam Audio build) ---- */

/* An acoustic material - an opaque, engine-scoped token. 0 is always a built-in generic default.
 * Mint materials at LOAD time (the table is fixed-capacity). A token indexes both occlusion
 * (per-band transmission) and the reflection bed (absorption/scattering). */
typedef uint32_t bwa_material;
/* The built-in material presets. Values are ABI: they index the engine's coefficient table. */
typedef enum {
    BWA_MAT_GENERIC = 0, BWA_MAT_BRICK, BWA_MAT_CONCRETE, BWA_MAT_CERAMIC, BWA_MAT_GRAVEL,
    BWA_MAT_CARPET, BWA_MAT_GLASS, BWA_MAT_PLASTER, BWA_MAT_WOOD, BWA_MAT_METAL, BWA_MAT_ROCK,
    BWA_MAT_FORCE_U32 = 0x7FFFFFFF   /* pins the ABI width for P/Invoke and GDExtension; never passed */
} bwa_material_type;
/* Mint a material from a built-in preset. GENERIC returns the canonical token 0 without minting
 * (it IS the default - tag as many surfaces as you like without spending table slots). Returns 0
 * also on a full table or an out-of-range value - bwa_last_error distinguishes. The returned token
 * is the same kind of handle bwa_material_define returns. The enum only names the preset. */
BWA_API bwa_material bwa_material_preset(bwa_engine* e, bwa_material_type preset);
/* Mint a custom material: 3-band absorption + 3-band transmission (low/mid/high, each 0..1) and a
 * scattering coefficient (0..1). Returns the new token, reusing a released slot before growing the
 * table. Returns 0 if the (64-slot) table is full. */
BWA_API bwa_material bwa_material_define(bwa_engine* e, const float absorption[3], float scattering, const float transmission[3]);
/* Release a token so bwa_material_define can reuse its slot - the churn escape hatch for the fixed
 * table (long-running apps that mint many distinct materials over their lifetime). CALLER-MANAGED,
 * like free(): only release a token no live mesh or source still references. Meshes copy the material
 * at set time, so already-set geometry is unaffected. A FUTURE bwa_scene_set_mesh_mat with a released
 * token gets whatever the slot is reused for. The engine refuses token 0 (the default) and
 * out-of-range tokens (bwa_last_error says which). Most apps mint once and never release, so this is opt-in. */
BWA_API void         bwa_material_release(bwa_engine* e, bwa_material token);
/* Set the STATIC occluding geometry (room space, RH meters; tris are CCW vertex-index triples) with
 * PER-TRIANGLE materials: tri_material is ntris bwa_material tokens (one per triangle; out-of-range
 * clamps to the default). Replaces the mesh an earlier call set. The ray-traced static scene is this
 * mesh PLUS the walls of the current room (bwa_scene_set_box / bwa_scene_set_ground), which the
 * engine holds separately: this call never touches them, and they never touch it, so the order of
 * the calls does not matter. Safe to call at runtime, but it rebuilds this mesh's BVH - for things
 * that MOVE, use the dynamic-mesh API below (a cheap instance transform).
 * CLEARS this mesh when called with verts = NULL, tris = NULL and both counts <= 0, so removing
 * geometry does not require replacing it with something harmless. The room's walls stay; to remove
 * them, bwa_scene_clear_room.
 * No-op without the Steam Audio backend. */
BWA_API void     bwa_scene_set_mesh_mat(bwa_engine* e, const float* verts, int nverts, const int* tris, int ntris,
                                      const bwa_material* tri_material);
/* The ROOM: a FLOOR-based shoebox of w x h x d meters - centered on the origin in x/z, y from 0
 * (floor) to h - one material per face. faces[6] = (-x,+x,-y,+y,-z,+z), each a bwa_material token
 * (0 = default); triangle normals face inward. Works WITH and WITHOUT the Steam build: it ALWAYS
 * captures the box for the image-source early reflections, and with the SDK it also puts the box's
 * walls in the ray-traced scene, beside your bwa_scene_set_mesh_mat geometry rather than in place of
 * it. One call is the whole recipe, whether or not you have other geometry.
 * LIVE-safe: the ISM capture publishes to the audio thread lock-free and each opted-in source
 * re-solves its images next block (gains ramp, delays glide - a room change bends, not clicks).
 * With the SDK a live call also pays the walls' own (12-triangle) BVH rebuild.
 * One room at a time: this replaces any box or ground set before it, walls included. To remove it,
 * bwa_scene_clear_room. Why it is built this way: https://github.com/aforren1/cave-audio/blob/cf09f64155c1/docs/api.md, "Materials and scene geometry". */
BWA_API void     bwa_scene_set_box(bwa_engine* e, float w, float h, float d, const bwa_material faces[6]);
/* The image-source shoebox ONLY: same arguments as bwa_scene_set_box, but it puts no walls in the
 * ray-traced scene. Use it when you put the box's walls into your own bwa_scene_set_mesh_mat
 * (bwa_box_mesh gives them), so there is exactly one copy. It never touches the ray-traced scene,
 * so walls an earlier set_box or set_ground put there STAY: call bwa_scene_clear_room first when you
 * are replacing such a room with a hand-composed one. Phonon-free, so it works in a
 * no-SDK build. Live-safe: the capture publishes lock-free and each opted-in source re-solves its
 * images next block.
 * w/h/d must each be positive and at most 5e5 m (both calls). A dimension is not a coordinate: the
 * renderer MIRRORS the source across the faces, so an absurd dimension is an absurd image position,
 * which is bwa_source_set_pos's overflow one step removed. Out of range the call is refused with a
 * reason in bwa_last_error and any room already set stands, walls included. */
BWA_API void     bwa_scene_set_ism_room(bwa_engine* e, float w, float h, float d, const bwa_material faces[6]);
/* The 8 vertices and 12 inward-facing triangles of that same shoebox, plus each triangle's material.
 * PURE: no engine handle, no allocation (the bwa_spcap_focus_default contract). Writes 24 floats to
 * out_verts, 36 ints to out_tris, and 12 tokens to out_tri_material (which may be NULL). For a caller
 * that composes the box into its OWN mesh (with bwa_scene_set_ism_room, never bwa_scene_set_box,
 * whose walls would then be in the scene twice), without re-deriving the winding and the
 * inward-facing normals. Returns false, writing nothing, on a NULL out_verts/out_tris or a w/h/d
 * outside bwa_scene_set_ism_room's range (positive, at most 5e5 m) - the SAME range, so the two
 * halves of that composition can never disagree, and the vertices it writes (+/-w/2, 0..h, +/-d/2)
 * are always legal room coordinates for bwa_scene_set_mesh_mat. There is no engine handle here, so
 * the bool return is the whole report: bwa_last_error says nothing about a pure call. */
BWA_API bool     bwa_box_mesh(float w, float h, float d, const bwa_material faces[6],
                              float* out_verts, int* out_tris, bwa_material* out_tri_material);
/* The OUTDOOR degenerate of the box: one horizontal mirror plane at height y (room meters) - the
 * ground bounce, the dominant early reflection when there is no room around you. Same dual capture
 * as the box: the image-source reflections get the plane (every build), the ray-traced scene (SDK)
 * gets a large ground quad as the room's walls, beside your bwa_scene_set_mesh_mat geometry. It is
 * the ROOM, so it REPLACES any prior box, walls included (one room at a time; last call wins), and
 * bwa_scene_clear_room removes it. Like the box it is live-safe (a mid-scene call re-solves the
 * reflections next block - the submerge transition). pressure_release flips the reflection's
 * polarity - a boundary into a much SOFTER medium reflects inverted (the underside of a water
 * surface: y = the surface height, a submerged listener, and the ground bounce becomes the
 * Lloyd's-mirror comb that makes near-surface sources sound thin). For ordinary ground, pass false.
 * y is a room coordinate, so it takes bwa_source_set_pos's bound (finite, within +/-1e6 m), not the
 * shoebox's. Out of range the call is refused with a reason and any room already set stands. */
BWA_API void     bwa_scene_set_ground(bwa_engine* e, float y, bwa_material mat, bool pressure_release);
/* Remove the ROOM, both halves: the image-source room (whichever of set_box, set_ism_room or
 * set_ground set it, its pressure-release mask included) and any walls set_box or set_ground put in
 * the ray-traced scene. Your bwa_scene_set_mesh_mat geometry stays. Live-safe: sources with early
 * reflections on fade their images out, as if they had walked out of the room, and pick them up
 * again when a later call sets a room. A no-op when there is no room. */
BWA_API void     bwa_scene_clear_room(bwa_engine* e);
/* Flag box faces as pressure-release boundaries (bit f = face f in the set_box order
 * -x,+x,-y,+y,-z,+z): that face's image-source reflection NEGATES - the physics of reflecting off
 * a much softer medium (air, seen from water: reflection coefficient ~ -1). The flagship case is a
 * virtual underwater room whose ceiling is the surface: mask 1u<<3 (+y). Only the image-source
 * renderer is affected (polarity is a specular concept); the ray-traced scene keeps the face's
 * material for occlusion/reverb. Call AFTER set_box/set_ground (it flags the captured room);
 * live-safe, like the room itself. A later set_box/set_ground resets every face to normal, and
 * bwa_scene_clear_room drops the mask with the room. */
BWA_API void     bwa_scene_set_pressure_release(bwa_engine* e, uint32_t face_mask);

/* Dynamic (movable) occluders/reflectors - the acoustic analogue of a physics collider with a
 * transform. The engine commits the static mesh above once (BVH built once). A dynamic mesh is a
 * rigid INSTANCE of its own sub-scene, so moving it is a cheap top-level BVH refit, not a rebuild.
 * Occlusion and REAL-TIME reflections/pathing pick up the motion on their next sim tick (~10-30 Hz);
 * BAKED reflections/pathing do NOT (the bake froze the geometry - see https://github.com/aforren1/cave-audio/blob/cf09f64155c1/docs/materials.md).
 *
 * add: geometry is in the mover's LOCAL space (meters, CCW), placed by set_dynamic_transform; one
 * `material` token covers every triangle. Returns a handle >= 0, or -1 (no SDK / bad geometry / the
 * movable table is full - bwa_last_error distinguishes). Runtime- and load-time-safe. NOTE: this
 * handle is deliberately a plain small int index (movers are few and app-managed), not a
 * generation-checked bwa_* handle - the one deviation from the 0-is-invalid handle scheme. */
BWA_API int      bwa_scene_add_dynamic_mesh(bwa_engine* e, const float* verts, int nverts, const int* tris, int ntris,
                                          bwa_material material);
/* Move/rotate a dynamic mesh (rigid: room-space position + orientation quaternion). Per-frame-safe;
 * unknown/removed handles are ignored. No-op without the Steam Audio backend. */
BWA_API void     bwa_scene_set_dynamic_transform(bwa_engine* e, int handle, float x, float y, float z,
                                               float qx, float qy, float qz, float qw);
/* Remove a dynamic mesh (frees its sub-scene). No-op without the Steam Audio backend. */
BWA_API void     bwa_scene_remove_dynamic_mesh(bwa_engine* e, int handle);

/* Enable per-source occlusion: geometry between the source and listener attenuates it (ramped).
 * Per-frame-safe. No-op without the Steam Audio backend. */
BWA_API void     bwa_source_set_occlusion(bwa_engine* e, bwa_source s, bool on);
/* MANUAL occlusion (no SDK needed): drive the same handle-gated, audio-thread-ramped path the sim
 * publishes through, from your own game logic - "behind a door the gameplay knows about",
 * underwater, muffled-by-menu. `level` is broadband transmittance (1 = clear .. 0 = blocked);
 * `bands` (optional, NULL = broadband only) is a low/mid/high tilt in [0,1] rendered as the same
 * 3-biquad transmission EQ the sim uses (so a wall MUFFLES, not just attenuates). Everything ramps.
 * Do not drive a source from both this and the sim (bwa_source_set_occlusion) - the sim republishes
 * every tick and wins. Per-frame-safe. */
BWA_API void     bwa_source_set_occlusion_manual(bwa_engine* e, bwa_source s, float level, const float bands[3]);

/* ---- reverb & reflections: the map ----
 * Shared REVERB TAP (bwa_source_set_reverb + _send / _distance): rendered by EITHER the Steam
 * reflection bed (bwa_reflections_config) OR the FDN (bwa_fdn_config), one at a time, with
 * bwa_set_reverb_gain the single live wet level. Image-source EARLY reflections
 * (bwa_source_set_early_reflections) are a SEPARATE per-source system: pair them with the FDN,
 * never with the Steam bed (double early reflections; the engine warns once).
 * The decision guide: https://github.com/aforren1/cave-audio/blob/cf09f64155c1/docs/materials.md, "Choosing an acoustics path". */

/* ---- reflection bed (materials; needs the Steam Audio build) ----
 * A single shared listener-centric reverb bed (Steam Audio hybrid reverb), decoded straight to the
 * speakers and summed onto the bus. Configure at LOAD time (the IR length + order are baked at
 * bwa_start), then opt sources into its wet send. v1 assumes a static scene (set geometry before
 * bwa_start). No-op without the Steam Audio backend. */
typedef struct {
    float    ir_seconds;     /* reverb tail / IR length; 0 -> default 1.0 (range ~0.5..2.0) */
    uint32_t order;          /* reflection ambisonic order, 1 or 2; 0 -> default 1 */
    uint32_t num_rays;       /* off-thread ray budget; 0 -> default 4096 */
    uint32_t num_bounces;    /* off-thread bounce depth; 0 -> default 16 */
    int      enabled;        /* 0 = no bed created (engine behaves exactly as today) */
    int      bake;           /* non-0: precompute (bake) the reverb over a probe grid at bwa_start,
                              * so the sim thread looks it up instead of ray-tracing live */
    uint32_t reserved[3];    /* zero; reserved so the struct can grow without an ABI break */
} bwa_reflections_desc;
/* Set the reflection config. Load-time only (between bwa_create and bwa_start); copies the struct,
 * zero fields take defaults. No-op without the Steam Audio backend. */
BWA_API void     bwa_reflections_config(bwa_engine* e, const bwa_reflections_desc* cfg);
/* The reverb wet level (linear; 1 = unity, the default) - the ONE control, live, for whichever
 * reverb bed owns the tap (the Steam bed or the FDN below). Valid from bwa_create on: a value set
 * before bwa_start seeds the bed it creates. Per-frame-safe; a change ramps across one block. */
BWA_API void     bwa_set_reverb_gain(bwa_engine* e, float linear);

/* ---- directional FDN reverb bed (load-time; no SDK needed) ----
 * A phonon-free late-reverb alternative to the Steam reflection bed: a 16-line feedback delay
 * network whose lines are rendered as plane waves through the layout's SH->speaker bed decode, fed by
 * the SAME mono aux send (bwa_source_set_reverb + the per-source send levels apply unchanged).
 * The decay is a DESIGN parameter: set what the content wants. Don't copy the room's measured RT60 -
 * the real room adds its own decay on top (https://github.com/aforren1/cave-audio/blob/cf09f64155c1/docs/calibration.md). Decay can be ANISOTROPIC: scale the decay time toward a
 * direction (factor < 1 = the field dies faster that way - an open or treated side), the diagonal
 * special case of the Directional FDN (Alary/Politis/Schlecht, JAES 2019). Enabling it takes the
 * reverb tap INSTEAD of the Steam bed (one reverb bed at a time). It works in no-SDK builds: the
 * playground's reverb scene runs without phonon. Load-time (between bwa_create and bwa_start);
 * zero fields take the defaults. The wet level is bwa_set_reverb_gain (live, default 1) and the
 * DECAY is live-retunable after start via bwa_fdn_set_decay below. */
typedef struct {
    int      enabled;        /* 0 = no FDN created (the default) */
    float    rt60_low_s;     /* low-band decay time; 0 -> default 1.2 */
    float    rt60_high_s;    /* high-band decay time; 0 -> default 0.7 */
    float    xover_hz;       /* decay-band crossover; 0 -> default 2000 */
    float    decay_dir[3];   /* anisotropy direction (room space); all-zero = uniform decay */
    float    decay_factor;   /* decay-time scale toward decay_dir: < 1 = the field dies faster
                              * that way, > 1 = slower; 0 or 1 = uniform */
    uint32_t reserved[3];    /* zero; reserved so the struct can grow without an ABI break */
} bwa_fdn_desc;
BWA_API void     bwa_fdn_config(bwa_engine* e, const bwa_fdn_desc* cfg);
/* LIVE decay retune - the acoustic character knob that works while the engine runs: the FDN ramps
 * its per-line loss gains to the new decay across one block (~5 ms), so the tail keeps ringing and
 * only its slope changes (no click, no restart). This is what a room TRANSITION sounds like:
 * stepping into a cathedral, submerging (long low band, short high band), leaving for open air
 * (both short) - pair it with bwa_set_reverb_gain for the wet level. <= 0 keeps a parameter's
 * current value. Pre-start it updates the staged config, so call it unconditionally. After start it
 * needs the FDN enabled (bwa_last_error otherwise). Decay clamps to [0.05, 30] s, the crossover to
 * [100, 0.4*rate] Hz. Control thread. */
BWA_API void     bwa_fdn_set_decay(bwa_engine* e, float rt60_low_s, float rt60_high_s, float xover_hz);

/* ---- image-source EARLY reflections (per source; no SDK needed) ----
 * The other half of a phonon-free acoustics path: the FDN above renders the late diffuse tail, this
 * renders the six FIRST-ORDER specular reflections - the wall bounces that actually carry room size
 * and source distance. Needs the room: call bwa_scene_set_box (which now captures the shoebox even in
 * a no-SDK build). The engine renders each reflection as a real POINT SOURCE at its mirrored
 * position, panned through its own LISTENER-RELATIVE panner. So reflections have correct direction
 * AND parallax as the listener walks, which no shared reverb bed (Steam's or the FDN's) can give.
 * Path delay, distance attenuation, and per-band wall absorption (walls eat treble, so a reflection
 * is duller than the direct sound) all fall out of the geometry. Delays glide and gains ramp, so a
 * moving source bends its reflections instead of stepping them. Order 1 only by design: higher
 * orders blend into the diffuse field within tens of ms - that is the FDN's job, and it renders
 * them for free. A source outside the room renders dry. Per-frame-safe. The gain is live. */
BWA_API void     bwa_source_set_early_reflections(bwa_engine* e, bwa_source s, bool on);
BWA_API void     bwa_set_early_reflections_gain(bwa_engine* e, float linear);   /* default 1 */
/* Opt a source into the shared bed's wet send (per-frame-safe, enqueue-only). With the bed disabled
 * or no SDK, this just gates a send that goes nowhere. */
BWA_API void     bwa_source_set_reverb(bwa_engine* e, bwa_source s, bool on);
/* Per-source wet-send LEVEL (default 1.0; 0 = none). Scales how much of this source feeds the shared
 * reverb bed - drive it yourself for a manual dry/wet, or use the distance mode below. Per-frame-safe. */
BWA_API void     bwa_source_set_reverb_send(bwa_engine* e, bwa_source s, float gain);
/* Distance->wet: when on, the engine scales this source's send by its distance to the listener (near =
 * drier, far = wetter), on top of the level above. Off by default (constant send). Per-frame-safe. */
BWA_API void     bwa_source_set_reverb_distance(bwa_engine* e, bwa_source s, bool on);
/* Opt a source into sound PATHING: when the direct line is blocked, the engine routes its sound to
 * the listener along indirect paths (around occluders / through openings) and decodes it to the array
 * from those arrival directions. Requires the scene geometry + bwa_desc.enable_pathing; no-op otherwise.
 * Per-frame-safe (enqueue-only). The indirect field updates at the sim rate (~10 Hz), ramped. */
BWA_API void     bwa_source_set_pathing(bwa_engine* e, bwa_source s, bool on);
/* Read the source's current occlusion factor (1 = clear .. 0 = fully blocked) - for HUD/diagnostics.
 * A stale or destroyed handle reads 1 (clear), the same instant bwa_source_is_playing goes false:
 * every per-handle readback answers for the handle you hold, never for the slot's history. */
BWA_API float    bwa_source_get_occlusion(bwa_engine* e, bwa_source s);

/* ---- directivity (control thread; works in EVERY build) ----
 * Source radiation pattern. Sources are omni by default; set a weighted-dipole pattern + the
 * source's forward orientation, and a listener off the source's forward axis hears it attenuated.
 * Independent of occlusion (a source can be directional without being occluded). Two renderers,
 * same |(1-w) + w cos(theta)|^p model. WITH the Steam scene the occlusion sim evaluates it
 * (~10-30 Hz, published + ramped). Without a scene (or without the SDK at all) the audio thread
 * evaluates it per block from the same forward axis. Walk-correct in both. */
typedef enum { BWA_DIR_OMNI = 0, BWA_DIR_CARDIOID = 1, BWA_DIR_FIGURE8 = 2, BWA_DIR_FORCE_U32 = 0x7FFFFFFF } bwa_directivity;
/* Source orientation as a quaternion (same room frame + handedness as bwa_set_listener_pose); the
 * dipole axis is the source's forward (+z rotated by q). Per-frame-safe. */
BWA_API void     bwa_source_set_orientation(bwa_engine* e, bwa_source s, float qx, float qy, float qz, float qw);
/* Radiation pattern: weight 0=omni (off) .. 0.5=cardioid .. 1=figure-8; power>=1 sharpens the lobe.
 * Per-frame-safe. */
BWA_API void     bwa_source_set_directivity(bwa_engine* e, bwa_source s, float weight, float power);
/* Named-preset sugar over bwa_source_set_directivity (OMNI disables it). */
BWA_API void     bwa_source_set_directivity_preset(bwa_engine* e, bwa_source s, bwa_directivity pattern);
/* Read the source's current directivity gain (1 = on-axis/omni .. 0 = full null) - HUD/diagnostics.
 * A stale or destroyed handle reads 1 (omni), the same rule bwa_source_get_occlusion follows. */
BWA_API float    bwa_source_get_directivity(bwa_engine* e, bwa_source s);

/* ---- propagation effects (control thread; no SDK needed - pure per-voice DSP) ----
 * Physically-motivated, opt-in per source; both derive from the live source<->listener distance.
 * Per-frame-safe (enqueue-only), default OFF, independent of the panner/profile and of each other. */
/* Doppler: render the source through its acoustic propagation delay (distance/c). As the source (or
 * the tracked listener) moves, the delay glides and the audio resamples - pitch up when approaching,
 * down when receding. The delay (hence the effect) saturates past ~8 m. Enabling it adds the real
 * propagation latency. Best for fast movers; subtle for slow ones in a small room. */
BWA_API void     bwa_source_set_doppler(bwa_engine* e, bwa_source s, bool on);
/* Air absorption: a distance-driven high-frequency low-pass (far sources sound duller). Subtle at a
 * few meters, pronounced for sources placed at large virtual distances. */
BWA_API void     bwa_source_set_air_absorption(bwa_engine* e, bwa_source s, bool on);
/* Equal-loudness distance compensation: as distance attenuation takes level away, the ear also loses
 * LF sensitivity (ISO 226 contours), so an attenuated source reads THIN as well as far. This restores
 * part of the body with an LF shelf that tracks the attenuation (+0.4 dB per dB taken, capped +8 dB) -
 * "far, not tinny". A perceptual stylization, not physics; leave it off for strict realism. Direct
 * path only (like air/Doppler); ramped; per-frame-safe. */
BWA_API void     bwa_source_set_loudness_comp(bwa_engine* e, bwa_source s, bool on);
/* Near-field proximity boost: an LF shelf that RISES as the source closes inside ~1 m - the
 * spherical-wavefront proximity effect, and the near mirror of loudness comp above (that one
 * restores body far away). In a walkable volume this is the missing half of distance: "at arm's
 * length" should read as bass, not just level (0 dB at 1 m, up to +6 dB at the head; ~300 Hz
 * corner). Direct path only; ramped; per-frame-safe. */
BWA_API void     bwa_source_set_proximity(bwa_engine* e, bwa_source s, bool on);
/* Engine-wide speed of sound (m/s; default 343 - air). Everything that renders a propagation DELAY
 * derives from it: Doppler (delay AND pitch-shift magnitude) and the image-source reflection
 * delays. Live + per-frame-safe: a change glides every delay to its new target (bends, never
 * steps). Underwater is 1480. Small values exaggerate Doppler for slow-motion effects, saturating
 * against each delay ring's capacity (~40 ms at 48 k). The value clamps to [30, 20000]. The Steam
 * sim's ray clock is phonon's own and does not follow this. */
BWA_API void     bwa_set_speed_of_sound(bwa_engine* e, float meters_per_s);
/* Override the LAYOUT's distance-attenuation curve for one source (mono point sources; a bed has
 * no distance). Same formula as the layout knob: atten = clamp((ref/max(d,ref))^rolloff, min, 1),
 * with d the source-to-primary-listener distance. rolloff 0 = constant level at any distance (a
 * direction-only cue that never fades); ref_dist <= 0 CLEARS the override (back to the layout
 * curve). The gain solve applies it by ratio, so it is panner-agnostic. It composes with spread,
 * dual-band, decorrelation, and loudness compensation (which tracks the override's own curve).
 * The reflection distance-to-wet-send keeps its own mapping. Per-frame-safe; ramps like any gain. */
BWA_API void     bwa_source_set_attenuation_override(bwa_engine* e, bwa_source s,
                                                     float ref_dist, float rolloff, float min_gain);
/* Source spread / size: angular width of the source, 0 = a point (default) .. 1 = wide. Spreads the
 * source's energy across the speakers around its direction (a waterfall/crowd/ambience that shouldn't
 * collapse to one point), centered on its direction and constant-power. Works with any panner. */
BWA_API void     bwa_source_set_spread(bwa_engine* e, bwa_source s, float amount);
/* Anisotropic extent (BS.2127-style width/height): separate HORIZONTAL and VERTICAL angular extents,
 * each 0..1 - a shoreline is wide but not tall, rain is tall but not wide. Equal values behave as the
 * isotropic spread; bwa_source_set_spread resets to isotropic (last call wins). Width/height are
 * room-referenced (anchored to the room's up axis), so straight overhead the split is inherently
 * ill-defined - BS.2127's polar extent shares the singularity. Rides the selected spread mode, the
 * size/near-widening floors (they floor BOTH axes), and decorrelation; constant-power like spread. */
BWA_API void     bwa_source_set_extent(bwa_engine* e, bwa_source s, float width, float height);
/* Source size in METERS (radius; 0 = point, the default) - the physical alternative to the angular
 * spread above. The rendered width is the angle the radius subtends from the tracked listener, so a
 * 2 m waterfall STAYS 2 m wide as the listener walks (an angular spread changes physical size with
 * distance), and a source that engulfs the listener (dist < radius) goes fully wide. Floors spread
 * (the larger of the two wins), rides the selected spread mode + decorrelation, and subsumes
 * bwa_set_near_spread for sized sources. Per-frame-safe. */
BWA_API void     bwa_source_set_size(bwa_engine* e, bwa_source s, float radius_m);

/* ---- source configuration: every per-source knob at once ------------------------------------
 * There are 26 bwa_source_set_* calls above and configuring one source fully takes eighteen of
 * them. This is
 * the same fill-then-apply shape bwa_tuning uses for the ENGINE knobs, applied to a SOURCE:
 * `bwa_source_kind` names what the source IS, bwa_source_preset fills a complete configuration for
 * it, and bwa_source_apply pushes the lot. Read bwa_tuning's design note below - all four of its
 * arguments hold here too:
 *   - you can PRINT what a source is set to, which nothing could do before (only occlusion and
 *     directivity had getters, and they report the SIM's live value, not your setting);
 *   - preset -> override a field -> apply composes, where apply-then-re-override is order-dependent;
 *   - bwa_source_preset is pure (no engine handle), so a tool can show the table off-hardware;
 *   - two sources diff field by field, which is how you find the one that sounds wrong.
 * It also gives a source a RESET, which the API had no way to express: fill a preset, apply, done.
 *
 * WHAT IS IN: configuration - the settings that describe the source and stay put. WHAT IS OUT, and
 * why: POSITION and ORIENTATION are per-frame (latest-wins, pushed every frame, commit-gated), so
 * they belong to the frame loop, not to a configuration struct. PLAYBACK STATE (play/stop/pause/
 * seek/queue/fade) is what the source is DOING, not what it is; an apply must never restart a
 * sound. MANUAL OCCLUSION (bwa_source_set_occlusion_manual) is a live measured VALUE the game
 * publishes per frame, the same kind of thing the sim publishes - the desc carries the on/off, not
 * the level. Push data is a feed. Everything else above is here.
 *
 * Per-frame-safe and non-blocking like the setters it wraps, and it is ONE command on the ring for
 * the fifteen knobs the audio thread owns (bwa_play_oneshot documents dropping when the ring is
 * momentarily full, so a fifteen-command spawn is real pressure). Priority, occlusion, pathing
 * registration and directivity are not ring traffic at all; they land on the control thread or in
 * the sim. */
typedef enum { BWA_SRC_DEFAULT  = 0,  /* the engine's own per-source defaults, field for field */
               BWA_SRC_PROP     = 1,  /* a physical object in the room: it obeys the room */
               BWA_SRC_VOICE    = 2,  /* dialog/narration: obeys the room, but never gets stolen */
               BWA_SRC_AMBIENCE = 3,  /* a wide non-localized layer (rain, crowd, a waterfall) */
               BWA_SRC_UI       = 4,  /* non-diegetic (menu click, HUD): outside the room entirely */
               BWA_SRC_FORCE_U32 = 0x7FFFFFFF } bwa_source_kind;

typedef struct {
    uint32_t struct_size;    /* sizeof(bwa_source_desc). bwa_source_preset sets it; bwa_source_apply
                              * REFUSES a struct whose size is wrong. Deliberate, and the same
                              * argument bwa_tuning makes below: unlike bwa_desc - whose zero IS its
                              * default - this struct's zero is NOT. A zero-filled one means gain 0
                              * (silence) and pitch 0 (invalid), so a zero-init mistake has to fail
                              * loudly instead of silently misconfiguring the source. Always start
                              * from bwa_source_preset. */
    float    gain;           /* linear; 1 = unity. bwa_source_set_gain. */
    float    pitch;          /* playback rate; 1 = native, clamped [0.25, 4]. bwa_source_set_pitch. */
    int32_t  priority;       /* steal priority 0..255; 128 = the default. bwa_source_set_priority. */
    uint32_t group;          /* mix group 0..BWA_GROUPS-1. bwa_source_set_group. */
    float    spread;         /* angular width 0 = point .. 1 = wide. bwa_source_set_spread. */
    float    extent_height;  /* vertical extent 0..1 when >= 0 (`spread` is then the WIDTH:
                              * bwa_source_set_extent); < 0 = isotropic, which is the default. */
    float    size_m;         /* METRIC radius (m); 0 = point. bwa_source_set_size. */
    float    reverb_send;    /* wet-send level; 1 = the default. bwa_source_set_reverb_send. */
    float    atten_ref_dist; /* distance-attenuation override: <= 0 = no override (use the layout's
                              * curve), which is the default. bwa_source_set_attenuation_override. */
    float    atten_rolloff;  /* ... its exponent; 0 = constant level at any distance. */
    float    atten_min_gain; /* ... its floor, 0..1. */
    float    directivity_weight; /* radiation pattern: 0 = omni (off) .. 0.5 = cardioid .. 1 = fig-8.
                                  * bwa_source_set_directivity. NOTE it only bites once you give the
                                  * source an ORIENTATION, which is per-frame and not in this struct;
                                  * an un-oriented source aims at room-ahead (+z). */
    float    directivity_power;  /* ... lobe sharpness, >= 1; 1 = the default. */
    bool     doppler;            /* bwa_source_set_doppler */
    bool     air_absorption;     /* bwa_source_set_air_absorption */
    bool     loudness_comp;      /* bwa_source_set_loudness_comp */
    bool     proximity;          /* bwa_source_set_proximity */
    bool     occlusion;          /* bwa_source_set_occlusion (the SIM; no-op without the Steam build) */
    bool     early_reflections;  /* bwa_source_set_early_reflections (needs a room; see below) */
    bool     reverb;             /* bwa_source_set_reverb */
    bool     reverb_distance;    /* bwa_source_set_reverb_distance */
    bool     pathing;            /* bwa_source_set_pathing */
    uint32_t reserved[4];    /* zero; reserved so the struct can grow without an ABI break */
} bwa_source_desc;

/* Fill `out` with the complete configuration for `kind`. Pure: no engine, no allocation,
 * deterministic. Sets struct_size. Does nothing if `out` is NULL.
 * HOW SETTLED ARE THE VALUES? Less than bwa_tuning's, and honestly so: NOTHING here is measured.
 * The kinds differ only where a doc already argues the case, and every other field sits at the
 * engine default rather than a guess. https://github.com/aforren1/cave-audio/blob/cf09f64155c1/docs/api.md has the field-by-field table. */
BWA_API void       bwa_source_preset(bwa_source_kind kind, bwa_source_desc* out);
/* bwa_source_create followed by bwa_source_apply, with the desc checked BEFORE the source is
 * allocated (a rejected desc must not leak a voice). 0 = failure, reason in bwa_last_error. */
BWA_API bwa_source bwa_source_create_desc(bwa_engine* e, const bwa_source_desc* d);
/* Push every field of `d` to `s`. Per-frame-safe and live, like the individual setters it wraps.
 * False (and bwa_last_error set) if `d` is NULL, its struct_size is wrong - which is what a
 * zero-initialized struct looks like - or any field is non-finite. Out-of-RANGE finite values
 * CLAMP, exactly as the individual setters clamp them; only NaN/Inf is a caller bug worth
 * refusing. A stale/destroyed handle is the usual silent no-op, and still returns true: the desc
 * was valid, the source was not.
 * early_reflections = true with no room set (bwa_scene_set_box / _set_ground) leaves them off and
 * says so in bwa_last_error, the same as bwa_source_set_early_reflections - apply still returns
 * true, because the rest of the configuration landed. */
BWA_API bool       bwa_source_apply(bwa_engine* e, bwa_source s, const bwa_source_desc* d);
/* Read back what this source is configured at. Fills struct_size, so you can edit the result and
 * hand it straight back to bwa_source_apply (a round-trip is a no-op). False on NULL or a
 * stale/destroyed handle. This reports what you SET, which is what a config readback is for; for
 * what the sim is currently DOING to the source use bwa_source_get_occlusion /
 * bwa_source_get_directivity, which report live per-block values. A gain fade in flight already
 * reads its TARGET (bwa_source_fade_to is a gain setting spread over time); bwa_source_fade_out is
 * a stop, not a gain setting, so it leaves this alone. */
BWA_API bool       bwa_source_get_desc(bwa_engine* e, bwa_source s, bwa_source_desc* out);

/* ---- channel test / diagnostics (control thread; no SDK needed) ----
 * Drive a single OUTPUT channel with a built-in test signal, injected AFTER the per-speaker align
 * stage: no gain trim, no delay, no room EQ, deliberately DEAF to the calibration. That is what
 * makes it a wiring and speaker check - it answers "is speaker 7 wired to channel 7", and a trim or
 * a delay would confound that answer. So it is NOT a way to verify calibration, and NOT a spatial
 * path (it bypasses the panner; don't use it to "place" audio). To hear the trims, drive a real
 * source through bwa_source_set_channel, which enters upstream of the whole output stage.
 * `channel` is in [0, bwa_get_channel_count()). Per-frame-safe, next block, no bwa_commit needed;
 * multiple channels at once.
 * gain 0 or BWA_TEST_OFF silences a channel. Composes with the profiles: cave/cave_both -> a raw
 * tone on that Digiface channel/speaker; the headphone profiles -> that bus channel HRTF'd as its
 * virtual speaker (in BINAURAL the test tone rides the diffuse/virtual-speaker path - only point
 * SOURCES render direct). */
typedef enum { BWA_TEST_OFF = 0, BWA_TEST_SINE = 1, BWA_TEST_NOISE = 2, BWA_TEST_FORCE_U32 = 0x7FFFFFFF } bwa_test_kind;
BWA_API void     bwa_set_test_signal(bwa_engine* e, uint32_t channel, bwa_test_kind kind, float gain);

/* Play a SOURCE out of exactly one output channel, with no spatial processing. The one-hot gain
 * vector goes in where the panner's solve would, UPSTREAM of the whole output stage, so the routed
 * voice still takes every align trim and delay, the room EQ, the master gain and the limiter. That
 * is what makes it the psychophysics ground-truth / reference condition (one real speaker A/B'd
 * against a phantom): both sides of the comparison carry the same calibration. It is also a wiring
 * check you can run with real stimuli. `channel` is in [0, bwa_get_channel_count());
 * BWA_CHANNEL_AUTO restores normal panning. Out of range is refused (see bwa_last_error).
 * Per-frame-safe.
 *
 * This is NOT bwa_set_test_signal, and the tap point is the whole difference. That one injects a
 * built-in sine or noise AFTER the align stage, which makes it deaf to the trims (a wiring tool)
 * and NOT level-comparable with a rendered source. Each call needs its own side of that line.
 * Switching this route on or off RAMPS instead of clicking.
 *
 * The route is dry by design. Distance attenuation, spread/extent/size, near-widening, hole spread,
 * CAP, dual-band, occlusion, directivity, the reverb and early-reflection sends, pathing, Doppler
 * and air absorption are all suppressed while it is on, so what reaches the speaker is the asset's
 * samples times the source gain times the group and master gains. Position, and every knob those
 * stages read, is remembered and takes effect again the moment you go back to BWA_CHANNEL_AUTO.
 * Playback rate (bwa_source_set_pitch) and the pause gate still apply - they are content controls,
 * not spatial ones. The route survives a bwa_source_play, so a reference source keeps its channel
 * across trials.
 *
 * Mono point sources only. A bed voice (bwa_bed_play, a 4/9/16-channel asset) ignores the call and
 * keeps decoding to all speakers - route a mono copy instead. The profiles: cave/cave_both put the
 * content on that Digiface channel/speaker; cave_sim HRTFs that bus channel as its virtual speaker;
 * BINAURAL renders the voice as a point source AT that speaker's surveyed position (point voices
 * never reach the bus there), dry, which is the same thing your ears would get in cave_sim. */
#define BWA_CHANNEL_AUTO (-1)
BWA_API void     bwa_source_set_channel(bwa_engine* e, bwa_source s, int32_t channel);

/* The ONSET ENVELOPE, per source. On (the default) every play fades in over the fixed 5 ms raised
 * cosine bwa_source_play describes. Off is VERBATIM playback, the Psychtoolbox model: each play
 * outputs the asset's samples exactly, from the start sample, at full gain, so a stimulus with its
 * own designed onset (a click, a tone burst with its own ramp, a sync probe) comes out sample for
 * sample. The cost is the one you expect: an asset that does not begin at 0 CLICKS. That is the one
 * deliberate exception to "gains ramp, never jump", and it covers the onset only. Stop, pause, seek,
 * fades, position changes and loop wraps keep their ramps either way.
 *
 * The onset is verbatim only if the gain TARGETS are right in the play's first block. A position
 * committed AFTER the play gives that block the previous committed position, and the next block
 * ramps to the new one. Unity's Emitter.Play pushes the play at once and the frame's bwa_commit
 * comes later, so this bites there. Pair verbatim playback with bwa_source_set_channel (the dry
 * single-speaker route: position is ignored, and air absorption, occlusion and Doppler are
 * suppressed), or schedule the start a few blocks ahead with bwa_source_play_at so the commit lands
 * first. Doppler, if on and not routed, still delays the onset by distance / speed of sound.
 *
 * A play CANCELLED before it sounds (stopped, faded out or stolen before its first block; a
 * bwa_source_stop_at at or before its start sample; paused in the same frame; made while the engine
 * or its group is paused) produces nothing until the gate opens. A bwa_source_stop_at strictly
 * AFTER the start sample is a short play, not a cancel: it sounds as the envelope times the stop's
 * one-block fade. Whenever a play's first block moves the gate (that stop, the un-pause of a
 * cancelled play, a seek issued with the play) the envelope applies even when it is off, so the
 * opt-out never turns a gate transition into a full-level step.
 *
 * "Before its first block" is a race for an immediate play. A play, a stop and a pause each reach
 * the audio thread as you call them, not at bwa_commit, so the engine can render one block of the
 * play before the stop or pause arrives. With the envelope that block is click-free; with the
 * opt-out it is a verbatim onset and then the stop's ramp-out. To make a cancel certain, schedule
 * the play a few blocks ahead with bwa_source_play_at, or pause the source before you play it.
 *
 * Sticky: it survives bwa_source_play like the channel route does. It applies at the play's first
 * rendered block, so a set after the play but before that block still applies to that play. A push
 * source plays from its create, and its envelope starts at the first sample you push, but the
 * opt-out is decided at the first block rendered after the create, not at the first push: set it
 * right after bwa_source_create_push, and if a block renders between the two calls that source
 * keeps the envelope.
 * Beds follow every rule above through bwa_bed_set_onset_ramp (the bed-typed alias; a bed has no
 * channel route, so verbatim needs only the play's first block to have its gain right). Per-frame-
 * safe, no bwa_commit needed, and a stale handle is the usual silent no-op. Not a bwa_source_desc
 * field: like the channel route it is an experimental condition, not configuration. */
BWA_API void     bwa_source_set_onset_ramp(bwa_engine* e, bwa_source s, bool on);

/* Read back the effective speaker layout (the default grid, or the file from bwa_desc.layout_path):
 * fills `xyz` with up to `cap` speakers' positions (3 floats each: x,y,z room space, in channel/index
 * order) and returns the count FILLED - min(cap, count), the same convention as bwa_get_bus_levels.
 * Pass xyz = NULL to query the total count (== bwa_get_channel_count()). For visualizing or
 * auditioning the geometry the engine is actually panning with. Control thread; safe any time. */
BWA_API uint32_t bwa_get_speakers(bwa_engine* e, float* xyz, uint32_t cap);

/* Per-channel SPEAKER-BUS meter: fills `peaks` with up to `cap` channels' LAST-BLOCK peak |sample|
 * (linear), measured at the very end of the render: after align, the test signal, and the limiter.
 * In the array profiles (CAVE, CAVE_BOTH) that is exactly what each device channel received. In
 * CAVE_SIM it is the virtual speakers ahead of the HRTF decode; the device receives the stereo,
 * which this does not meter. In BINAURAL point voices and beds bypass the bus, so it carries only
 * the reverb/diffuse taps and reads 0 under an audible dry source or bed. Nothing meters the
 * headphone stereo. Returns the count filled. Control thread,
 * per-frame-safe (relaxed atomic reads; no locks/alloc) - drive channel meters or a speaker-activity
 * display (the playground lights each speaker gizmo with it). Reads 0 until audio is running. */
BWA_API uint32_t bwa_get_bus_levels(bwa_engine* e, float* peaks, uint32_t cap);
/* Last block's ACTIVE voice count (playing, sound bound) - a voice-pool gauge for HUDs/health
 * monitoring next to the meters. Control thread, per-frame-safe; 0 until audio runs. */
BWA_API uint32_t bwa_get_active_voices(bwa_engine* e);

/* ---- device health: was the callback starved, and by whom ----
 * Every other readback here describes the RENDER - voices, meters, the clock. None of them can tell
 * you the device asked for a block and did not get one, which is the failure that makes a clean
 * render sound broken. These counters do, and they are monotonic since bwa_start.
 *
 * The two halves answer different questions and have different fixes. `xruns` is the DEVICE running
 * on without us: its sample position jumped past where the last callback said the next one would
 * land, so it clocked out audio nobody rendered (bigger buffer, fewer other loads on the machine,
 * check the driver). `late_blocks` is US overrunning the block period, which is what eventually
 * produces those (cheaper scene, fewer voices, look at peak_load). `stream_starves` is neither: the
 * device kept its deadline and a streamed voice had nothing to give it, because the disk thread
 * didn't refill in time - the block's tail rendered silence.
 *
 * Reading it: the counts mean nothing without `blocks` under them. One xrun in two million blocks is
 * a machine hiccup; one in a thousand is a configuration to fix. */
typedef struct bwa_health {
    uint64_t blocks;          /* blocks rendered since start - the denominator for everything else  */
    uint64_t xruns;           /* device dropouts: it ran on without us                              */
    uint64_t dropped_frames;  /* frames those dropouts swallowed (xruns tells you how many events)  */
    uint64_t driver_resyncs;  /* the driver reporting a discontinuity itself (ASIO kAsioResyncRequest) */
    uint64_t late_blocks;     /* our render overran the block period - we are the cause             */
    uint64_t stream_starves;  /* a streamed voice's ring ran dry without the asset having ended     */
    float    peak_load;       /* worst single-block render time / block period, over the LAST 4-5 s
                               * of stream time (whole-second buckets), not since start. 1.0 =
                               * exactly at budget, so anything approaching it is living
                               * dangerously. Windowed after 0.16.0 (2026-09-23) so a slow first
                               * block or one old stall stops pinning it; same field, same layout,
                               * so no ABI bump. On the web worklet the clock under it is 1 ms     */
    uint32_t device_lost;     /* nonzero: the device went away (unplugged, a driver reset, the
                               * session torn down). The engine keeps rendering, paced from the
                               * host clock, so clocks and playheads stay live and the audio is
                               * SILENT. Nothing reopens on its own - bwa_stop then bwa_start, or
                               * leave it. Always 0 on a backend that cannot detect one           */
    /* The rest describe the RENDER, not the device, and are filled under any sink. Static room_eq
     * (bwa_calibrate --room-eq) is room correction at ONE point, so the engine bypasses it while the
     * rendered listener is more than 0.25 m from that point or any extra listener is set, and
     * re-engages it under 0.15 m with none; each condition must hold for 0.5 s, and both directions
     * glide. Appended after 0.24.0: the struct grew from 56 to 72 bytes, so rebuild against this
     * header.                                                                                       */
    uint64_t room_eq_bypasses; /* times the static room_eq cuts went to bypass since bwa_start      */
    uint32_t room_eq_bypassed; /* nonzero: the static room_eq cuts are bypassed now (or gliding out).
                                * Always 0 for a layout without static room_eq, and in BINAURAL,
                                * which never applies it                                          */
    uint32_t eq_room_measured; /* nonzero: the layout says its per-speaker `eq` filters came from a
                                * room-windowed measurement (--room-eq). That is room correction at
                                * the measurement point above 200 Hz, and it is NOT bypassed with
                                * the room_eq cuts. 0 for a speaker-only filter (--eq), a file that
                                * does not say, no filter, or BINAURAL                           */
} bwa_health;
/* Fills `out` and returns whether the numbers MEAN anything. False = this configuration cannot
 * observe a dropout at all: no engine, not started, the manual sink (no clock, no deadline - an
 * offline render cannot miss one by construction), or an ASIO driver that never flags a valid
 * sample position, leaving nothing to compare against. The engine zeroes the DEVICE-side counters
 * either way. `stream_starves` is not zeroed, because the stream ring is the engine's rather than
 * the device's, and it stays meaningful even when the device cannot be judged.
 *
 * That boolean is the point. A zero xrun count means "none happened" ONLY when this returned true;
 * on its own it is indistinguishable from "never measured", and silently reading it as a clean bill
 * of health is exactly how a starved device goes unnoticed. Control thread, per-frame-safe. */
BWA_API bool     bwa_get_health(bwa_engine* e, bwa_health* out);
/* The one-line form: device dropouts since bwa_start, for a HUD or a log line. 0 when nothing was
 * dropped AND when nothing could be measured - call bwa_get_health once at startup if you need to
 * tell those apart (and you do, on an unfamiliar driver). */
BWA_API uint64_t bwa_get_xruns(bwa_engine* e);

/* ---- output capture (recording / offline sanity + golden checks) ----
 * Tap the FINAL device-bound output - post-limiter, exactly what reaches the device. The callback runs
 * on the AUDIO thread, once per block, with PLANAR channel-major data: `planar[c*nframes + i]` is
 * channel c, sample i. `channels` is the PRIMARY device's channel count - the array count
 * (bwa_get_channel_count) for cave/cave_both, 2 for binaural/cave_sim. Obey the audio-thread
 * rules: copy out only, no alloc/lock/syscall/file I/O (write to a ring your OWN thread drains to a
 * file/buffer). Pass cb = NULL to stop; keep `user` alive until after the NULL set plus one block.
 * Run the engine on the offline null sink (bwa_desc.sink = BWA_SINK_NULL) for a hardware-free,
 * deterministically-paced render - the basis for golden-audio tests. Note: the async sim layers
 * (Steam occlusion/reflection/pathing) are wall-clock-timed and NOT bit-reproducible, so golden
 * comparisons want the synchronous DSP (or the manual occlusion path) - see https://github.com/aforren1/cave-audio/blob/cf09f64155c1/docs/api.md. */
typedef void (*bwa_output_fn)(void* user, const float* planar, uint32_t channels, uint32_t nframes);
BWA_API void bwa_set_output_capture(bwa_engine* e, bwa_output_fn cb, void* user);

/* ---- offline / deterministic render (bwa_desc.sink = BWA_SINK_MANUAL) ----
 * With a MANUAL sink, the engine creates no device and no audio thread. YOU pump one block at a time
 * on your own thread. Each call renders exactly one block (bwa_desc.block_size frames) of the profile's primary
 * output - binaural/cave_sim: 2 ch; cave/cave_both: bwa_get_channel_count() ch - into engine-owned memory and returns
 * a pointer to it (PLANAR, `channels * nframes` floats, `p[c*nframes + i]`), valid until the next call
 * or bwa_stop. Fills *channels / *nframes (either may be NULL). Returns NULL if the engine isn't started
 * or the sink isn't MANUAL. The timestamp is a pure sample counter (no wall clock), so a fixed input +
 * fixed call sequence renders bit-identically every run - the basis for golden-audio tests. Same caveat
 * as bwa_set_output_capture: the async Steam sims aren't reproducible; keep golden renders on the
 * synchronous DSP (or the manual occlusion path). Control thread. */
BWA_API const float* bwa_render_block(bwa_engine* e, uint32_t* channels, uint32_t* nframes);

/* ---- panner selection & layout query (load-time, or live: the switch is atomic) ----
 * The per-source panner that writes the speaker bus. All three are listener-relative and re-solve
 * per block from the tracked position (with no tracker, set the listener once). DBAP (default)
 * weighs speakers by distance to the source and a cardioid toward its bearing. SPCAP is a smooth,
 * all-speaker, placement-correcting panner with a narrow lobe toward the bearing; it conserves
 * loudspeaker power across an uneven array and is the recommended panner, seated or roaming. VBAP is
 * the sharpest (the 2-3 nearest speakers of the containing triangle carry a source), best when the
 * array triangulates cleanly. It falls back to DBAP for a non-triangulable array. SPCAP's and VBAP's
 * caches rebuild when the listener moves. Does not affect the diffuse bed / ambisonic paths. See
 * https://github.com/aforren1/cave-audio/blob/cf09f64155c1/docs/spatialization.md ("Which panner to pick"). */
typedef enum { BWA_PAN_DBAP = 0, BWA_PAN_SPCAP = 1, BWA_PAN_VBAP = 2, BWA_PAN_FORCE_U32 = 0x7FFFFFFF } bwa_panner;
BWA_API void     bwa_set_panner(bwa_engine* e, bwa_panner panner);
/* SPCAP's two tuning knobs (dimensionless exponents; inert under DBAP/VBAP). `focus` is the lobe
 * sharpness in ((1+cos)/2)^focus: higher concentrates a source on fewer speakers (tighter image),
 * lower spreads it (smoother, blurrier). `density` is the exponent of the placement-correction
 * kernel that de-biases a clustered array; 2.0 is the default and it is rarely worth moving.
 * Pass <= 0 for EITHER argument to revert that one to the default: focus falls back to a value
 * DERIVED from the array geometry (the exponent that puts the lobe 6 dB down at the mean
 * nearest-neighbor speaker angle, seen from the layout's listening point - about 12.7 on the
 * 26-speaker default grid, wider on a sparse array),
 * density to 2.0. Live and per-frame-safe: every source re-solves on the next block, static ones
 * included, and the gains ramp. A runtime knob like the other live A/B toggles, so it lives nowhere
 * on disk - persisting a dialed value is your application's business, not the layout file's. */
BWA_API void     bwa_set_spcap_focus(bwa_engine* e, float focus, float density);
/* DBAP's direction exponent p (dimensionless; inert under SPCAP and VBAP, VBAP's own DBAP fallback
 * included). DBAP weights each speaker by ((1 + cos)/2)^p, cos being the angle between the source's
 * bearing and the speaker's, both seen from the listener. p = 1 is the default first-order cardioid:
 * a speaker 90 degrees off gets half the on-axis weight (a quarter of the power), and speakers
 * behind you get some, which can pull a near-wall source onto the wall behind. A larger p narrows the lobe; 4 is the candidate under trial
 * (https://github.com/aforren1/cave-audio/blob/cf09f64155c1/docs/spatialization.md, "A sharper DBAP"). Pass <= 0 to revert to 1. Clamped to 64; NaN and Inf
 * are ignored. At 1 the render is bit-identical to an engine that never set it. Live and
 * per-frame-safe: every DBAP source re-solves on the next block, static ones included, and the gains
 * ramp. Every DBAP solve takes it: point sources, extra listeners, spread, image-source reflections
 * and the parametric bed renderer. Not a bwa_tuning field and not scored by
 * bwa_panner_gains_batch, which keeps p = 1: it is an A/B knob, not shipped tuning. */
BWA_API void     bwa_set_dbap_direction_exponent(bwa_engine* e, float p);
/* The focus value bwa_set_spcap_focus reverts to, for an array given as `n` speaker positions
 * (3 floats each, the bwa_panner_gains_batch convention), measured from their centroid: it matches
 * the engine's value when the layout declares no listening_point_m. Pure, not engine state: a tool can show
 * what an in-progress layout implies before you override it. Returns 0 on bad arguments or when
 * its scratch allocation fails (it allocates; do not call it from an audio callback). */
BWA_API float    bwa_spcap_focus_default(const float* positions, uint32_t n);
/* The array-width CAPACITY: the most speaker channels one engine can drive. 64 is the transport's
 * bound (an ASIO/MADI/Dante endpoint carries 64), so it is a transport fact, not a rig detail. The
 * ACTIVE count is the layout's, below. BWA_DEFAULT_GRID is the built-in 3x3x3-minus-center grid the
 * engine runs with no layout_path (and falls back to after a failed explicit load). */
#define BWA_MAX_CHANNELS 64
#define BWA_DEFAULT_GRID 26
/* The engine's ACTIVE channel count = the layout's speaker count (4..BWA_MAX_CHANNELS; BWA_DEFAULT_GRID
 * with no layout_path). Fixed for the engine's lifetime - size meter/speaker arrays with it, or with
 * BWA_MAX_CHANNELS for a static buffer. A collaborator's 24-speaker layout loads into the same binary.
 * A failed EXPLICIT layout load leaves the engine on the default grid (channel count included) but then
 * FAILS bwa_start with BWA_ERR_LAYOUT - a wrong-channel-count session can't start silently. */
BWA_API uint32_t bwa_get_channel_count(bwa_engine* e);
/* Dual-band panning (off by default): split each source at ~700 Hz and pan the low band with
 * amplitude (pressure / velocity-vector) normalization, the high band with the panner's usual power
 * (energy-vector) normalization - better low-frequency localization for a near-centered listener. Wraps
 * the selected panner; live-toggleable for A/B. Sweet-spot dependent like VBAP (see docs). */
BWA_API void     bwa_set_dual_band(bwa_engine* e, bool on);
/* Compensated amplitude panning on that low band (off by default; live A/B). REQUIRES dual-band: the
 * low band is the only thing it touches, so with bwa_set_dual_band off this call changes nothing.
 *
 * Dual-band's low band aims the velocity vector at the source and accepts whatever |rV| < 1 the
 * speaker geometry gives. That leaves the rendered ITD short of a real source's by a direction-
 * dependent amount, so the image shifts when you turn your head. CAP instead uses the tracked head
 * ORIENTATION. It constrains the one quantity the ear reads below ~700 Hz, the INTERAURAL component
 * of the summed field, to equal a real source's at that bearing. Matching one scalar is
 * satisfiable where matching a 3-vector is not, so the ITD comes out exact and stays exact as the
 * head turns. Facing the source it is a no-op and reduces to the selected panner. It fades out with
 * bwa_source_set_spread (an engulfing source has no single bearing to fix).
 *
 * This is the one engine feature that reads head orientation into the SPEAKER path - everywhere
 * else orientation enters only at the binaural decode. So it wants a real pose: with an untracked
 * (identity) head it still corrects ITD for a listener facing room-ahead, but the head-rotation
 * benefit is exactly what you are not getting. Aimed at the seated/fixed-position case, where it
 * costs one 3-vector rotate plus one dot product per speaker per block and rebuilds no panner cache.
 * Composes with any panner and with the multi-listener compromise (primary head). Spread fades it
 * out under LOBE and MDAP, but BWA_SPREAD_SPECTRAL bypasses it entirely: that mode replaces the
 * single-path output stage, so a spread source there gets plain dual-band on its low bands and no
 * ITD correction at all. Known exclusion. See https://github.com/aforren1/cave-audio/blob/cf09f64155c1/docs/spatialization.md. */
BWA_API void     bwa_set_dual_band_cap(bwa_engine* e, bool on);
/* max-rE weighting for the SH->speaker BED decode (ON by default since the offline bake-off; live
 * A/B, crossfaded): tapers the
 * higher ambisonic orders (Zotter & Frank's psychoacoustic decoder weights, diffuse-energy-matched so
 * A and B stay level-fair), which suppresses decode sidelobes and lengthens the energy vector.
 * That is better localization AWAY from the sweet spot, exactly the walking-listener case, at a
 * slightly wider main lobe. Reaches every consumer of the engine's own decode: ambisonic beds (matrix
 * renderer), the FDN reverb's line render. Point-source panning (DBAP/SPCAP/VBAP) and phonon's own
 * decodes are untouched. Bake the winner after the hardware bake-off. */
BWA_API void     bwa_set_max_re(bwa_engine* e, bool on);
/* Band-split max-rE (off by default; live A/B, crossfaded; only meaningful with bwa_set_max_re on):
 * apply the taper only ABOVE the ~700 Hz crossover and keep the unweighted (rV-optimal) decode below -
 * the ear localizes LF by summed pressure, where the plain decode maximizes |rV|, and HF by energy,
 * where max-rE wins. The literature-standard Gerzon basic-LF/max-rE-HF split (the broadband taper is
 * the incumbent A/B side). Bed matrix decodes only; the FDN's render stays broadband (a diffuse tail
 * has no LF image to sharpen). */
BWA_API void     bwa_set_max_re_split(bwa_engine* e, bool on);
/* How bwa_source_set_spread renders a source's width (engine-wide, live A/B; spread-0 sources
 * unaffected). LOBE (default): reshape the point gains toward a width lobe - one solve, cheap,
 * approximate. MDAP (Pulkki): pan a ring of virtual sources around the direction with the selected
 * panner and sum - panner-true extent (VBAP sparse, SPCAP placement-corrected), ~13x solve cost.
 * SPECTRAL (Zotter/Frank): split into 6 bands, pan each to its own direction in the cone (LF stays
 * put) - width with no decorrelation noise, nothing to comb as the listener walks. All constant-
 * power. Full story: https://github.com/aforren1/cave-audio/blob/cf09f64155c1/docs/api.md, "Source spread / size" (design: https://github.com/aforren1/cave-audio/blob/cf09f64155c1/docs/spatialization.md). */
typedef enum { BWA_SPREAD_LOBE = 0, BWA_SPREAD_MDAP = 1, BWA_SPREAD_SPECTRAL = 2, BWA_SPREAD_FORCE_U32 = 0x7FFFFFFF } bwa_spread_mode;
BWA_API void     bwa_set_spread_mode(bwa_engine* e, bwa_spread_mode mode);
/* Decorrelate the WIDE part of spread sources (off by default; live A/B). Amplitude panning feeds
 * every speaker the SAME signal, so a wide source still collapses to phantom images and comb-filters
 * as the tracked listener walks. With this on, a spread source's energy splits: the coherent share
 * stays on the normal path, the rest passes through per-speaker sparse velvet-noise filters
 * (~30 taps, time-domain, no latency) so the copies are mutually incoherent - real extent, stable
 * timbre while moving. Constant-power (incoherent energy adds); the split follows spread (0 = all
 * coherent). Point sources (spread 0) are untouched. */
BWA_API void     bwa_set_decorrelation(bwa_engine* e, bool on);
/* Near-listener widening (0 = off, the default): floor every source's spread at 1 - dist/radius, so
 * a source flying at the head WIDENS (it subtends a growing angle) instead of collapsing into the
 * nearest speaker and snapping across it. radius_m ~ 1.0 is a good start; the widened part follows
 * the selected spread mode and (when enabled) decorrelates. Engine-wide policy; live-safe. */
BWA_API void     bwa_set_near_spread(bwa_engine* e, float radius_m);
/* Hole-aware spread floor (0 = off, the default): floor a source's spread by how far its bearing
 * sits from the NEAREST speaker, so a source aimed where the array has no speaker renders as an
 * honest WIDE source instead of a fake point.
 *
 * Only arrays with holes are affected. The CAVE array is a barrel: speakers mount between the screen
 * cube and the truss, so nothing covers the poles. Aim a source into one and the panner closes the
 * hole with a big triangle of distant speakers. The direction comes out about right, but speakers
 * up to 113 degrees apart carry the energy. That is a split image, not a phantom. A source
 * with no speaker anywhere near it is genuinely not a point, so this stops pretending it is.
 *
 * The floor is 0 until the nearest speaker is more than one mean inter-speaker spacing away (the
 * same array geometry bwa_spcap_focus_default measures, so it self-scales), then rises linearly,
 * reaching fully wide when no speaker is within 90 degrees. A surrounding array is therefore inert
 * by construction, not by tuning: no direction on it is ever a full speaker spacing from a speaker.
 *
 * `strength` scales the derived floor: 1.0 is the honest width, below that a partial widening, above
 * it an exaggeration (clamped to 0..2, so a negative value reads as off). The widened part follows
 * the selected spread mode and (when
 * enabled) decorrelates, exactly like bwa_source_set_spread, and it composes with the other spread
 * floors as a max - the widest claim wins. Engine-wide policy; live-safe, and every source re-solves
 * on the next block, static ones included. No effect in BWA_PROFILE_BINAURAL (no speakers, no
 * holes). Full story: https://github.com/aforren1/cave-audio/blob/cf09f64155c1/docs/spatialization.md, "Array holes". */
BWA_API void     bwa_set_hole_spread(bwa_engine* e, float strength);

/* ---- output protection limiter (ON by default at -1 dBFS) ----
 * The final stage on the speaker output - everything (voices, beds, reflections, pathing, per-speaker
 * trims, the test signal) passes through it before the device. LINKED across channels: one gain from
 * the cross-channel peak, so engaging never shifts the spatial image. ~1 ms attack / ~120 ms release,
 * then a hard clamp at the ceiling. This is driver/speaker protection against digital overs, not a
 * mastering limiter - if it engages in normal use, turn the content down. Control thread; live. */
BWA_API void     bwa_set_limiter(bwa_engine* e, bool on);
BWA_API void     bwa_set_limiter_ceiling(bwa_engine* e, float linear);   /* peak amplitude ceiling, linear in (0..1]; default 0.891251f (-1 dBFS). A value >1 clamps to 1; <=0 is ignored. */

/* ---- headphone correction EQ (the headphone-side align stage) ----
 * Corrects the TRANSDUCER, not the render: an AutoEq-style parametric EQ file
 * (ParametricEQ.txt - "Preamp: -6.4 dB" + "Filter N: ON PK Fc 105 Hz Gain -4.6 dB Q 0.70";
 * PK/LSC/HSC map onto the engine's RBJ biquads). The engine parses that file into a cascade and
 * applies it to the final device-bound STEREO of every headphone profile (binaural, cave_sim,
 * cave_both's monitor tap), after the HRTF decode and before the output clamp. The array render
 * never sees it, because speakers get the per-speaker align stage instead. In the cave profile it
 * is inert. AutoEq (github.com/jaakkopasanen/AutoEq) publishes corrections for thousands of
 * headphone models. The engine honors the Preamp line: corrections boost dips, and the preamp is
 * the headroom that keeps them out of the clamp.
 * bwa_load_headphone_eq parses + swaps in click-free (a running correction ramps out, the new
 * one ramps in); NULL or "" clears. Load-class: file I/O, may block - not per-frame. A parse
 * failure returns BWA_ERR_CONFIG with the reason in bwa_last_error and KEEPS the previous EQ.
 * bwa_set_headphone_eq is the ramped live A/B (default ON: loading engages). Per-frame-safe. */
BWA_API bwa_result bwa_load_headphone_eq(bwa_engine* e, const char* path);
BWA_API void       bwa_set_headphone_eq(bwa_engine* e, bool on);

/* Select how ambisonic BEDS render (live: each bed crossfades to the selection - a click-free A/B).
 * MATRIX (default) is the static SH->speaker decode (AllRAD or EPAD per bwa_desc.bed_decoder) - cheap,
 * world-locked, sweet-spot-ish. PARAMETRIC analyzes the bed's first-order channels per frequency
 * band into a direction + diffuseness (DirAC-style intensity analysis). The engine RE-PANS the
 * non-diffuse stream through its listener-relative panner at the array shell, so a recorded
 * soundfield becomes WALKABLE (off-center listeners get correct directions + parallax, which no
 * matrix decode can give). The diffuse stream decodes through the matrix into per-speaker
 * decorrelators (incoherent envelopment). Loudness-matched to the matrix decode. Beds with < 4
 * channels stay on the matrix. See https://github.com/aforren1/cave-audio/blob/cf09f64155c1/docs/spatialization.md. */
typedef enum { BWA_BED_MATRIX = 0, BWA_BED_PARAMETRIC = 1, BWA_BED_FORCE_U32 = 0x7FFFFFFF } bwa_bed_renderer;
BWA_API void     bwa_set_bed_renderer(bwa_engine* e, bwa_bed_renderer renderer);

/* Tracked room EQ (layouts carrying a room_eq_grid, written by bwa_calibrate --room-eq-grid): the
 * engine re-interpolates the LF modal cuts at the LIVE listener position each block, and the per-speaker
 * biquads glide toward them. That is room correction that survives a moving/tracked listener, unlike
 * the static per-speaker room_eq, which the engine bypasses whenever the listener is off its one
 * measurement point (see bwa_health.room_eq_bypassed). ON by default when a grid is
 * present; this is the live kill switch (off glides every cut to flat - a click-free A/B). A no-op
 * for layouts without a grid. Control thread, per-frame-safe. See https://github.com/aforren1/cave-audio/blob/cf09f64155c1/docs/calibration.md. */
BWA_API void     bwa_set_tracked_room_eq(bwa_engine* e, bool on);

/* Tracked directivity compensation (layouts carrying a `directivity` model, written by
 * tools/directivity/clf_to_json.py from the speaker vendor's CLF simulation file, plus each
 * speaker's `aim`). A speaker's output falls off its acoustic axis, more so with frequency, and a
 * tracked listener walks across every speaker's beam; the trims and the gain solve both assume the
 * listening point's view of each speaker. Each block the engine takes each speaker's angle to the live
 * listener against its angle to the listening point, looks both up in the model, and hands the align
 * stage the difference as a broadband gain plus a high shelf at the model's split frequency (glided at
 * 24 dB/s; clamped to +/-6 dB and +/-10 dB, because past that a speaker is not reaching the listener
 * and boosting it only raises the room). Identity at the listening point, so a calibrated layout is
 * unchanged there. Pure gain, no resampling, which is why it defaults ON where tracked alignment does
 * not. This is the live kill switch (off glides to identity, a click-free A/B). A no-op for layouts
 * without a model. Control thread, per-frame-safe. See https://github.com/aforren1/cave-audio/blob/cf09f64155c1/docs/spatialization.md. */
BWA_API void     bwa_set_tracked_directivity(bwa_engine* e, bool on);

/* Tracked listener alignment (OFF by default). The layout's per-speaker delay and gain trims align
 * the array's arrival times at ONE point, the layout's listening point (listening_point_m, else the
 * array centroid), so the array is time-coherent there and progressively less so as the listener
 * walks away. Turn this on and the output stage re-references that alignment onto the TRACKED
 * listener instead: per speaker it adds the propagation delay and the 1/r level for
 * |speaker - listener| against |speaker - listening point|, so coherence follows the head.
 * Purely geometric, downstream of every panner, and works with any of them.
 *
 * It is opt-in because a moving delay line is a resampling event. A walking listener means every
 * speaker's delay gliding at once, which is a Doppler shift on everything the array plays - a global,
 * always-audible failure mode rather than a local one. Two guards keep it usable, and both are yours
 * to tune (pass <= 0 for either to take the default):
 *
 *   dead_zone_m         How far the head must move before anything is recomputed. Default 0.05 (5 cm).
 *                       Tracker position output is jittery; without a dead zone the array glides
 *                       permanently. 5 cm of slack is 0.15 ms of residual arrival error.
 *   slew_frames_per_s   Ceiling on how fast a speaker's delay may change, in output FRAMES per second.
 *                       This ratio against the sample rate IS the resampling ratio, so it is what
 *                       bounds the pitch shift. The default follows a listener closing on a speaker at
 *                       0.45 m/s, which is about 63 frames/s at 48 kHz and 0.13% (2.3 cents) of shift.
 *                       Move faster than that and the alignment LAGS instead of warbling, which is the
 *                       trade the default takes deliberately. Raise it for tighter tracking of a fast
 *                       listener, and expect to hear it.
 *
 * Corrections saturate about 4 m from the listening point (the reserved delay headroom) and the
 * per-speaker level trim is clamped to +/-6 dB. Off is exact: the trims revert to the layout's own values, and
 * toggling either way glides rather than steps. Control thread, per-frame-safe, live A/B.
 *
 * The enable and its guards are SEPARATE calls, the same split as bwa_set_limiter /
 * bwa_set_limiter_ceiling: the enable is what you A/B, and toggling it must not silently reset a
 * dialed guard. Order does not matter, and the guards may be changed while it is running (the
 * renderer re-reads them every block).
 * See https://github.com/aforren1/cave-audio/blob/cf09f64155c1/docs/spatialization.md, "Re-aligning to the tracked listener". */
BWA_API void     bwa_set_tracked_align(bwa_engine* e, bool on);
BWA_API void     bwa_set_tracked_align_guards(bwa_engine* e, float dead_zone_m,
                                              float slew_frames_per_s);

/* ---- situation tuning: every rendering knob at once ------------------------------------------
 * The knobs above are individually meaningful and collectively a lot to get right. `bwa_setup` names
 * how the LISTENER uses the install, `bwa_tuning_preset` fills a complete tuning for it, and
 * `bwa_apply_tuning` pushes the lot in one call.
 *
 * Fill-then-apply, deliberately, rather than a single apply_preset(e, SEATED):
 *   - you can PRINT what the preset chose, which matters because most of these values are contested
 *     and measured rather than obvious;
 *   - preset -> override a field -> apply composes, where apply-then-re-override is order-dependent;
 *   - bwa_tuning_preset is pure (no engine handle), so a tool can show the table off-hardware, the
 *     same contract as bwa_spcap_focus_default and bwa_panner_gains_batch;
 *   - two setups diff field by field, which is the natural rig-day question.
 *
 * ORTHOGONAL TO bwa_profile. Profile is what you render TO (array, binaural, sim); setup is how the
 * listener uses it. Seated-CAVE, roaming-CAVE and seated-binaural are all real. Create-time config is
 * deliberately NOT part of this: bwa_desc.bed_decoder already defaults correctly and profile is the
 * caller's to choose.
 *
 * HOW SETTLED ARE THE VALUES? Unevenly, and the header says so per field below. Several are measured
 * (https://github.com/aforren1/cave-audio/blob/cf09f64155c1/docs/validation.md), several are documented design intent with no hardware behind them yet, and
 * the ones still marked for rig day are left at the engine default rather than guessed. Read the
 * evidence table in https://github.com/aforren1/cave-audio/blob/cf09f64155c1/docs/api.md before treating a preset as a recommendation. */
typedef enum { BWA_SETUP_DEFAULT = 0,   /* reserved for default-init; currently resolves to ROAMING */
               BWA_SETUP_SEATED  = 1,   /* one listener at a fixed spot; sweet-spot renders are fair game */
               BWA_SETUP_ROAMING = 2,   /* tracked listener crossing the array; the CAVE's own case */
               BWA_SETUP_FORCE_U32 = 0x7FFFFFFF } bwa_setup;

typedef struct {
    uint32_t struct_size;        /* sizeof(bwa_tuning). bwa_tuning_preset sets it; bwa_apply_tuning
                                  * REFUSES a struct whose size is wrong. That is deliberate: unlike
                                  * bwa_desc this struct's zero is NOT its default (a zero-filled one
                                  * would force max-rE off, which is no longer the engine default), so
                                  * a zero-init mistake has to fail loudly instead of silently
                                  * misconfiguring the render. Always start from bwa_tuning_preset. */
    bwa_panner       panner;         /* SEATED: SPCAP. ROAMING: DBAP. Design intent (docs). */
    float            spcap_focus;    /* 0 = the array-derived default. Both. */
    float            spcap_density;  /* 0 = the 2.0 default. Both. */
    bool             dual_band;      /* SEATED: on. ROAMING: off. Sweet-spot dependent, so intent. */
    bool             dual_band_cap;  /* SEATED: on (its stated target case). ROAMING: off. UNMEASURED
                                      * on hardware: needs the rotating two-mic rig. */
    bwa_spread_mode  spread_mode;    /* LOBE both. MEASURED: MDAP 19.1 deg against LOBE's 11.9. */
    bool             decorrelation;  /* off both. MEASURED: worse on both axes at the sweet spot. */
    float            near_spread;    /* 0 both. Measured mixed (direction better, comb worse). */
    float            hole_spread;    /* 0 both. Measured cost, benefit invisible to the estimators. */
    bool             max_re;         /* ON both. MEASURED: won every axis in the offline bed sweep. */
    bool             max_re_split;   /* off both. No evidence either way. */
    bwa_bed_renderer bed_renderer;   /* MATRIX both. Parametric's claim needs a walking listener. */
    bool             tracked_room_eq;/* on both; a no-op without a room_eq_grid in the layout. */
    bool             tracked_align;  /* OFF both, though it is the largest measured effect there is
                                      * (comb 8.54 -> 0.80 dB off-center). It requires a CALIBRATED
                                      * layout and measures WORSE without one, and a preset cannot
                                      * know whether you surveyed. Turn it on after bwa_calibrate. */
    float            align_dead_zone_m;      /* 0 = the 5 cm default. */
    float            align_slew_frames_per_s;/* 0 = the ~63 at 48 kHz default. */
    bool             tracked_directivity;    /* on both; a no-op without a directivity model in the layout.
                                              * Took one reserved slot (0.18), so struct_size is unchanged;
                                              * a client built against an older header that zeroes
                                              * reserved[] after bwa_tuning_preset turns this OFF. */
    uint32_t         reserved[3];    /* zero; reserved so the struct can grow without an ABI break */
} bwa_tuning;

/* Fill `out` with the complete tuning for `setup`. Pure: no engine, no allocation, deterministic.
 * Sets struct_size. Does nothing if `out` is NULL. */
BWA_API void     bwa_tuning_preset(bwa_setup setup, bwa_tuning* out);
/* Push every field of `t` to the engine, in one call. Per-frame-safe and live, like the individual
 * setters it wraps. Returns false (and sets bwa_last_error) if `t` is NULL or its struct_size is
 * wrong, which is what a zero-initialized struct looks like. */
BWA_API bool     bwa_apply_tuning(bwa_engine* e, const bwa_tuning* t);
/* Read back whatever the individual setters and bwa_apply_tuning have left the engine at. Fills
 * struct_size, so you can edit the result and hand it straight back to bwa_apply_tuning. Returns
 * false on NULL. This is not per-knob getters (the live A/B knobs deliberately have none); it is the
 * readback half of a struct the ABI already owns, so a client can show live state without shadowing
 * every field itself. */
BWA_API bool     bwa_get_tuning(bwa_engine* e, bwa_tuning* out);

/* ---- offline panner evaluation (no engine handle; for layout scoring/optimization in tools) ----
 * The per-speaker gains the given `panner` produces for `nsrc` source positions heard from one
 * listener `lis`, over a layout of `n` speaker positions (`positions` = n*3 floats, room space). Writes
 * out[i*n + s] (nsrc*n floats); returns nsrc. Default DBAP/distance tuning, DBAP's direction
 * exponent at 1. Shares the SPCAP/VBAP per-listener cache across the batch (efficient over a grid). Pure AND reentrant - the cache is
 * per-call state, no globals, so any thread may call it, concurrently with a running engine. It
 * ALLOCATES (one heap scratch layout per call, freed before it returns; returns 0 if that fails), so
 * never call it from an audio callback.
 * Uses the same panner solves the audio path does, so a tool scores a layout against the ACTUAL
 * panner, not a copy.
 *
 * `focus` / `density` are SPCAP's tuning knobs, the SAME two bwa_set_spcap_focus sets live and with
 * the SAME <= 0 sentinel: either one <= 0 reverts that one to the default for THIS array (focus to
 * the geometry-derived value bwa_spcap_focus_default returns for `positions`, density to 2.0). Pass
 * 0, 0 for the array's own defaults. Both are INERT under BWA_PAN_DBAP and BWA_PAN_VBAP - those
 * panners have no lobe to sharpen, so any value scores the same. Score the panner you will ship at
 * the tuning you will ship it at: a layout graded at the derived focus says nothing about how it
 * behaves once you dial the knob. */
BWA_API uint32_t bwa_panner_gains_batch(bwa_panner panner, const float* positions, uint32_t n,
                                      const float lis[3], const float* srcs, uint32_t nsrc,
                                      float focus, float density, float* out);

/* The BED counterpart: the per-speaker gains the diffuse-bed decode produces for `ndir` plane-wave
 * DIRECTIONS (`dirs` = ndir*3 unit vectors, room space; a bed is content at infinity, so directions,
 * not positions), over a layout of `n` speaker positions. Builds the same SH->speaker decode the
 * engine builds for this layout: AllRAD or EPAD per `decoder`, with the sampling decode as the
 * automatic degenerate fallback. It then encodes each direction (3rd order ACN/SN3D), applies max-rE
 * weighting when `max_re`, and multiplies through. Writes out[i*n + s] (ndir*n floats; gains may be negative - SH
 * sidelobes); returns ndir. Pure and reentrant, same as the panner batch. A layout that scores well
 * here is a good QUADRATURE for the sphere, which is what ambisonic content wants from an array and
 * what the point-source panners cannot see. BWA_DECODE_LAYOUT returns 0: positions carry no
 * imported matrix, so grade one with bwa_bed_gains_layout. */
BWA_API uint32_t bwa_bed_gains_batch(bwa_bed_decoder decoder, bool max_re,
                                     const float* positions, uint32_t n,
                                     const float* dirs, uint32_t ndir, float* out);

/* The same grading against a LAYOUT FILE, so it can see what bwa_bed_gains_batch cannot: the
 * file's imported `bed_decode` (BWA_DECODE_LAYOUT), its listening point, and its speaker count. It
 * loads `layout_path` exactly as bwa_create would and builds the decode bwa_start would install:
 * AllRAD / EPAD from the file's geometry, or the imported matrix the engine would pick for a bed of
 * channel set `channels`.
 *
 *   channels  the bed: NULL (a 3rd-order full bed), "full1", "full2" or "full3" for a full-order
 *             bed of that order, else a mixed-order set name ("1H", "2H", "2H1V", "3H", "3H1V",
 *             "3H2V"; the FuMa .amb sets). Each direction is encoded with the channels outside the
 *             bed zeroed, as the loader stores such a bed, then decoded through the matrix that bed
 *             would get: the imported decoder the engine picks (its own set and order, else the
 *             nearest full order, higher first), or the built-in full matrix.
 *   max_re    the taper bwa_set_max_re applies, by the bed's highest order. It has NO effect on
 *             an imported matrix, exactly as in the engine.
 *   band      0 = the HF (or only) matrix, 1 = the LF matrix of a two-band imported decoder (a
 *             single-band one, and every built-in decoder, read the same matrix for both).
 *   dirs      ndir unit room-space directions (ndir*3 floats), as for bwa_bed_gains_batch.
 *   out       out[i*N + s] for speaker index s of the file's N speakers; out_cap is its size in
 *             FLOATS. out = NULL is a SIZE QUERY: it returns N and writes nothing, after the same
 *             checks the full call makes on everything but dirs/ndir/out_cap (so a size query on a
 *             file the full call would refuse returns 0, with the same reason in err).
 *   err       optional; on failure it receives the reason (NUL-terminated, truncated to err_cap-1).
 *             There is no engine here, so bwa_last_error cannot carry it.
 *
 * Returns N (the speaker count) on success, 0 on any failure: NULL path or dirs with out set,
 * ndir 0, an unloadable layout (layout_load's own message), an unknown `channels`, band not 0 or 1,
 * out_cap < ndir*N, BWA_DECODE_LAYOUT on a file with no `bed_decode`, or allocation failure. Pure
 * and reentrant; it reads the file and allocates, so keep it off an audio callback. */
BWA_API uint32_t bwa_bed_gains_layout(const char* layout_path, bwa_bed_decoder decoder,
                                      const char* channels, bool max_re, uint32_t band,
                                      const float* dirs, uint32_t ndir,
                                      float* out, uint32_t out_cap, char* err, uint32_t err_cap);

/* The decode bwa_bed_gains_layout evaluates, read back as the MATRIX itself, so it can be compared
 * with a decoder designed elsewhere (the Ambisonic Decoder Toolbox, for example). Same arguments and
 * the same refusals, minus the directions.
 *
 *   out       out[s*16 + k]: speaker index s of the file's N speakers (rows), ACN channel k (columns),
 *             SN3D input scaling. The columns are in the bed's AmbiX frame: x = room ahead (+z),
 *             y = room left (+x), z = room up (+y). Columns outside the `channels` set are 0, and
 *             the max-rE taper (built-in decoders only) is folded in, so out x Y_SN3D(a), with a the
 *             AmbiX image (ahead, left, up) of a room direction d, is what bwa_bed_gains_layout
 *             returns for d, up to float rounding. out_cap is its size in FLOATS, at least
 *             N*16. out = NULL is the size query, as for bwa_bed_gains_layout.
 *
 * Returns N on success, 0 on any failure (reason in err). Pure and reentrant; it reads the file and
 * allocates, so keep it off an audio callback. */
BWA_API uint32_t bwa_bed_decode_matrix(const char* layout_path, bwa_bed_decoder decoder,
                                       const char* channels, bool max_re, uint32_t band,
                                       float* out, uint32_t out_cap, char* err, uint32_t err_cap);

/* ---- listener (control thread; skip when a tracker is connected) ---- */
/* Position in room space. The quaternion is head orientation. Only the headphone
 * renders use it; the array render ignores orientation (real speakers, real ears).
 * ROOM FRAME: right-handed, +y up, meters, identity orientation faces +z (so the
 * right ear is at -x). The origin sits ON THE FLOOR at the working-area center
 * (x/z) - Motive's ground-plane calibration - so OptiTrack rigid-body poses pass
 * through unchanged and y is height above the floor. The engine's world-locked
 * decodes reference the layout's LISTENING POINT (listening_point_m, else the
 * array centroid; also the default listener position), not the origin, so
 * nothing breaks if a survey places the origin elsewhere. */
/* The identity-listener basis, as data - derive "forward"/"right" from these
 * (the engine's own orientation seams do) rather than re-hardcoding the
 * convention. An identity quaternion's ahead is BWA_ROOM_AHEAD, etc.
 * (BWA__UNUSED keeps -Wunused-const-variable quiet in TUs that include but
 * don't reference them; each TU gets its own copy - they are data, not ABI.) */
#if defined(__GNUC__) || defined(__clang__)
  #define BWA__UNUSED __attribute__((unused))
#else
  #define BWA__UNUSED
#endif
static const float BWA_ROOM_AHEAD[3] BWA__UNUSED = {  0.0f, 0.0f, 1.0f };
static const float BWA_ROOM_UP[3]    BWA__UNUSED = {  0.0f, 1.0f, 0.0f };
static const float BWA_ROOM_RIGHT[3] BWA__UNUSED = { -1.0f, 0.0f, 0.0f };
/* Position in ROOM space, meters: each axis must be finite and within +/-1e6 m, or the call is a
 * silent no-op and the previous pose stands (bwa_source_set_pos's bound; https://github.com/aforren1/cave-audio/blob/cf09f64155c1/docs/api.md, "Coordinates
 * have a range"). The quaternion is normalized for you; a degenerate one becomes identity.
 * Commit-gated: takes effect at the next bwa_commit. */
BWA_API void bwa_set_listener_pose(bwa_engine* e, float px, float py, float pz,
                                              float qx, float qy, float qz, float qw);

/* Read back the listener pose the engine is currently rendering with - the committed pose, or,
 * with a tracker connected, the freshest tracked pose. For visuals/logging/debugging tracking;
 * safe to poll from the control thread. Fills p[3] (position) and q[4] (orientation xyzw).
 * Reads identity until the first rendered block / tracked frame. */
BWA_API void bwa_get_listener_pose(bwa_engine* e, float p[3], float q[4]);

/* ---- internal tracking (OptiTrack/NatNet; control thread, may block - like the lifecycle calls) ----
 * Connect the engine to a NatNet (Motive) stream. It then samples the freshest head pose itself at
 * block time and overrides the committed listener. No per-frame bwa_set_listener_pose is needed.
 * Callable ANY time (before or after bwa_start; that is how NatNet clients work everywhere else);
 * a repeat connect replaces the previous connection, disconnect returns to the pushed/committed
 * pose. Zero-init the desc and set what you need - every field's zero is its default.
 * A wire pose is sanitized like a pushed one: an axis outside bwa_source_set_pos's +/-1e6 m bound,
 * or a non-finite one, drops that FRAME and the last good pose stands. */
typedef struct {
    const char* multicast;       /* NatNet multicast group; NULL -> "239.255.42.99" */
    const char* server;          /* Motive host, for the command handshake + rigid-body names;
                                  * NULL -> multicast-only (no handshake) */
    const char* local_iface;     /* local interface IP to join the group on; NULL -> the interface
                                  * that routes to `server`, else the OS default */
    uint16_t    data_port;       /* 0 -> 1511 */
    uint16_t    command_port;    /* 0 -> 1510 */
    int32_t     rigid_body_id;   /* streaming ID to follow; 0 -> first rigid body in the frame */
    const char* rigid_body_name; /* follow by name instead of ID (needs `server`); NULL -> use the ID */
    int32_t     version_major;   /* NatNet bitstream version, used when the handshake does not answer;
                                  * 0 -> read from the first frame holding a rigid body */
    int32_t     version_minor;
    uint32_t    reserved[4];     /* zero; reserved so the struct can grow without an ABI break */
} bwa_tracker_desc;
BWA_API bwa_result bwa_tracker_connect(bwa_engine* e, const bwa_tracker_desc* desc);
BWA_API void       bwa_tracker_disconnect(bwa_engine* e);

/* Liveness of a connected tracker's stream - for status displays and dropout alarms. A successful
 * bwa_tracker_connect only means the socket opened; on multicast there is no handshake, so it says
 * nothing about whether Motive is actually streaming or whether your rigid body is in view. This
 * reports what the wire is doing right now, split so the two operator-actionable failures are
 * distinct: NO_DATA -> check the stream/network/port; NO_BODY -> check the rigid body id/name, or
 * the person is occluded. "Recent" means within ~250 ms; a live stream at 100-360 Hz never trips
 * that. Derived from local arrival timing, not the pose stamps (those ride the server clock). */
typedef enum {
    BWA_TRACKER_DISCONNECTED = 0,  /* no tracker connected on this engine (or NULL engine) */
    BWA_TRACKER_NO_DATA      = 1,  /* connected, but no frames arriving - Motive not streaming, a
                                    * network/interface problem, or the wrong data port/multicast group */
    BWA_TRACKER_NO_BODY      = 2,  /* frames ARE arriving, but the followed rigid body has no recent
                                    * valid pose - wrong rigid_body_id/name, or the body is occluded now */
    BWA_TRACKER_LIVE         = 3,  /* the followed rigid body's pose is arriving and current */
    BWA_TRACKER_FORCE_U32 = 0x7FFFFFFF   /* pins the ABI width for P/Invoke and GDExtension; never passed */
} bwa_tracker_state;
/* Control thread; never blocks; cheap enough to poll every frame. */
BWA_API bwa_tracker_state bwa_tracker_status(bwa_engine* e);

/* Pose prediction (internal tracking only - needs a connected tracker; 0 = off, the default):
 * extrapolate the tracked POSITION by
 * `lead_s` SECONDS along a velocity estimated from the tracker's own frame timestamps (smoothed
 * ~100 ms, speed-capped, reset across drop-outs). The tracking chain - Motive solve, network, the
 * audio block, the DAC - puts the rendered pose 20-40 ms behind the head. At walking speed that is a
 * few cm of panning lag, which this hides. Set lead_s to your measured motion-to-ears latency (in
 * seconds). Too much lead OVERSHOOTS on direction changes (clamped at 0.2 s). Live-safe. */
BWA_API void bwa_set_pose_prediction(bwa_engine* e, float lead_s);

/* Extra listeners (multi-occupant compromise panning; 0 = off, the default). A CAVE usually holds
 * more than one person, and single-listener panning is exact for the tracked head and wrong for
 * everyone else. Give the OTHER occupants' positions here (up to BWA_EXTRA_LIS, `xyz` = count*3
 * floats, copied at call; the primary listener stays bwa_set_listener_pose / tracking): every source's gains become
 * the per-speaker ENERGY MEAN of the per-listener solves - each occupant hears the image biased
 * toward their own solve instead of one exact + N wrong. Constant-power. It works with every panner
 * (each extra gets its own SPCAP/VBAP cache). Spread/Doppler/air and the headphone renders stay
 * primary-relative. BWA_PROFILE_BINAURAL ignores extras entirely (headphones: one head, one
 * decode). Per-frame-safe, commit-gated like the pose. Count 0 restores single-listener panning.
 * While any extra is set, a layout's static room_eq cuts are bypassed (they fit one seat); they
 * re-engage after the extras are cleared and the primary is back on the seat (bwa_health).
 * Every axis takes bwa_source_set_pos's bound (finite, within +/-1e6 m); one bad position makes the
 * whole call a silent no-op, so the previous set stands. */
#define BWA_EXTRA_LIS 3
BWA_API void bwa_set_extra_listeners(bwa_engine* e, const float* xyz, uint32_t count);

/* ---- frame boundary ----
 * Promotes this frame's position/pose updates as one coherent snapshot and drains
 * the event ring (voice-ended, sound-retired). Call once per frame after pushing
 * all source + listener updates. Only position/pose-class state is commit-gated
 * (bwa_source_set_pos, bwa_set_listener_pose, bwa_set_extra_listeners - each says
 * so at its declaration); every other call lands on the next audio block without
 * a commit. Forgetting commit therefore renders everything at its LAST committed
 * (or default) position - sounds play, nothing moves.
 * Also adopts finished async decodes, so a load that lands this frame binds to its waiting voice
 * inside this same frame boundary. That is the one place a held play can be DROPPED (its asset
 * decoded as the other kind), and the only per-frame call that sets bwa_last_error without having
 * rejected the call you just made - see bwa_last_error and bwa_sound_acquire_async. */
BWA_API void bwa_commit(bwa_engine* e);
/* bwa_commit plus the time of the frame whose positions it carries. It takes effect NOW, exactly
 * like bwa_commit: the time schedules nothing. (Scheduling is bwa_source_play_at / _stop_at, in
 * frames on the DSP clock. This is neither.) Only Doppler reads the time: the Doppler delay
 * follows your committed positions against time, and bwa_commit can only use when the call was
 * MADE (on the manual sink, the block that drains it), so a commit that runs a varying time after
 * the frame it animated carries that as pitch.
 * frame_time_seconds: seconds on ANY clock you pick, from any zero. Only differences between your
 * own times are used, and they keep their precision at any reading a double holds. It must be
 * real, unscaled time, the same clock on every call, and the clock your motion is smooth in. A
 * constant offset is fine, future included (an XR predicted display time).
 * The gain, in cents rms on a 7.8 m/s pass: a commit 0 to 5 ms late, 0.47 to 0.08. The manual
 * sink at 256-frame blocks and 60 Hz frames, 0.69 to 0.08, and at 1024 and 30 Hz, 1.94 to 0.05.
 * The risk: a clock that steps or stalls once costs 8 to 30 cents, and behind device pulls of
 * 2048 frames or more a restart costs 17 to 36. So pass a time when your clock is clean real
 * time and you have one of those gains, and call bwa_commit when you are not sure. No binding
 * passes a time unless it is asked to.
 * A bad time never loses the commit and never makes a NaN. Not finite: this call is a plain
 * bwa_commit. A step, a stall or a wrong rate costs pitch: a RESTART of the Doppler target (a
 * glide of speed x playout delay), a STALL, or the committed positions block by block. Mixing
 * the two calls on one engine is legal, and each switch is a restart: pick one. Before bwa_start
 * the time is ignored. https://github.com/aforren1/cave-audio/blob/cf09f64155c1/docs/api.md, "Stamp the commit with your frame time", has every case with
 * its measured cost.
 * Per-frame-safe like bwa_commit, and everything said there holds here. */
BWA_API void bwa_commit_stamped(bwa_engine* e, double frame_time_seconds);

#ifdef __cplusplus
}
#endif
#endif /* BW_AUDIO_H */
