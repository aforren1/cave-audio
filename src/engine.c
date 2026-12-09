/*
 * engine.c — public C ABI: lifecycle, the device sink, and the control-thread side of
 * the API. The real-time machinery (rings, voice table, commit snapshot, mixing) lives
 * in rt.c behind sink.h's render callback; engine.c forwards the per-frame bwa_* calls to
 * it. This layer also resolves the layout and opens the sink at bwa_start, and decodes
 * assets on the control thread (bwa_load_sound: WAV/FLAC/MP3). No DSP runs here.
 */
#include "bw_audio.h"
#include "core/frame.h"         /* BWA_ROOM_* identity basis + frame_qrot */
#include "core/sane.h"         /* bwa_quat_unit, bwa_finite3_bounded, bwa_finite_bounded, bwa_finite_clamp */
#include "sink/sink.h"
#include "core/rt.h"
#include "core/assets.h"        /* by-path asset cache + loader thread (bwa_sound_acquire/_async) */
#include "core/layout.h"
#include "spatial/dbap.h"          /* offline panner evaluation (bwa_panner_gains_batch) */
#include "spatial/spcap.h"
#include "spatial/vbap.h"
#include "spatial/ambisonics.h"    /* offline bed evaluation (bwa_bed_gains_batch) */
#include "spatial/allrad.h"
#include "spatial/epad.h"
#include "spatial/ambiset.h"       /* bed channel sets (mixed-order FuMa, bwa_bed_gains_layout) */
#include "binaural/binaural.h"
#include "binaural/arraysim.h"      /* the array sim's room: distance, delay, directivity */
#include "tracking/natnet.h"
#include "binaural/steam_decode.h"   /* phonon-free interfaces; impls linked only when BWA_HAVE_STEAMAUDIO */
#include "core/profile.h"
#include "acoustics/steam_scene.h"
#include "acoustics/steam_reflect.h"
#include "acoustics/steam_path.h"
#include "acoustics/fdn.h"
#include "acoustics/ism.h"
#include "binaural/hpeq.h"           /* headphone correction EQ (bwa_load_headphone_eq) */
#include "os/os.h"                   /* os_monotonic_ns (bwa_host_time_ns) */

#include <math.h>           /* isfinite (the ABI input guards) */
#include <stdio.h>          /* snprintf (the backend readback string) */
#include <stdlib.h>
#include <string.h>

#include "os/os.h"                /* threads/sleep/strdup; the Win32 calls used to be inline here */
#include <stdatomic.h>         /* the hpeq handoff + the cave_both monitor seqlock */

#define BWA_VOICE_CAP 256       /* max simultaneous sources (the user-visible pool) */
/* Physical voice slots: rt_create adds a steal reserve, and a source created under pool pressure
 * LIVES on a reserve slot — so every per-source table indexed by BWA_H_IDX must span this count,
 * not BWA_VOICE_CAP, or exactly those sources silently lose orientation/pathing/occlusion. */
#define BWA_VOICE_SLOTS (BWA_VOICE_CAP + BWA_FADE_RESERVE)
#define BWA_SOUND_CAP 256       /* max loaded sounds */
#define BWA_MAX_BLOCK 8192      /* upper bound on a device's frames-per-block (ASIO picks its own) */
#define BWA_MAX_MATERIALS 64    /* material-table capacity (token == index; [0] = default) */

/* Built-in material presets. Coefficients are Steam Audio's published example materials: 3-band
 * absorption (low/mid/high), scattering, 3-band transmission. ORDER IS ABI — the row index is the
 * bwa_material_type value (bw_audio.h); the name column is documentation. */
static const struct { const char* name; float absorption[3], scattering, transmission[3]; } BWA_PRESETS[] = {
    { "generic",  {0.10f,0.20f,0.30f}, 0.05f, {0.100f,0.050f,0.030f} },
    { "brick",    {0.03f,0.04f,0.07f}, 0.05f, {0.015f,0.015f,0.015f} },
    { "concrete", {0.05f,0.07f,0.08f}, 0.05f, {0.015f,0.002f,0.001f} },
    { "ceramic",  {0.01f,0.02f,0.02f}, 0.05f, {0.060f,0.044f,0.011f} },
    { "gravel",   {0.60f,0.70f,0.80f}, 0.05f, {0.031f,0.012f,0.008f} },
    { "carpet",   {0.24f,0.69f,0.73f}, 0.05f, {0.020f,0.005f,0.003f} },
    { "glass",    {0.06f,0.03f,0.02f}, 0.05f, {0.060f,0.044f,0.011f} },
    { "plaster",  {0.12f,0.06f,0.04f}, 0.05f, {0.056f,0.056f,0.004f} },
    { "wood",     {0.11f,0.07f,0.06f}, 0.05f, {0.070f,0.014f,0.005f} },
    { "metal",    {0.20f,0.07f,0.06f}, 0.05f, {0.200f,0.025f,0.010f} },
    { "rock",     {0.13f,0.20f,0.24f}, 0.05f, {0.015f,0.002f,0.001f} },
};

/* The four profiles (docs/architecture.md):
 *   cave      — render the 26-ch array straight to a 26-ch device (ASIO/Digiface).
 *   binaural  — the direct headphone render: point voices SH-encode at their true directions
 *               (rt direct mode) while the diffuse layer renders to the in-memory array bus;
 *               the monitor decodes bus + direct field to a 2-ch device in one pass.
 *   cave_sim  — audition the ARRAY render on headphones: render the array into memory, decode
 *               its channels as virtual speakers to a 2-ch device (no direct field).
 *   cave_both — array to a 26-ch device AND the cave_sim monitor to a 2-ch device, concurrently.
 * The headphone decodes use the listener's head orientation; the array render ignores it.
 *
 * NOTE: an ASIO driver picks its own buffer size, usually != cfg.block_size. binaural/cave_sim
 * size their render scratch to BWA_MAX_BLOCK and render whatever block the device dictates, so they
 * work with any driver. The 'cave_both' double-buffer still assumes the two devices render the same
 * block (a mismatched monitor block is silenced; the array renders any size), which is why the
 * monitor is opened for the ARRAY's block rather than cfg.block_size. Live headphone output goes to
 * a WASAPI endpoint (wasapi_sink.cpp, the AUTO choice for a 2-channel request on Windows) or to a
 * 2-ch ASIO driver; cave_both takes both at once, ASIO for the array and WASAPI for the monitor,
 * which is the pair the one-driver-per-process ASIO SDK could never give it. */
struct bwa_engine {
    bwa_desc    cfg;
    int         started;
    const char* last_error;        /* points at errbuf or a literal; NULL when clean */
    char        errbuf[256];
    char        backend_buf[448];  /* bwa_get_audio_backend readback (device + which monitor is live).
                                    * Sized for a WASAPI endpoint name, which is the OS's friendly
                                    * string and can run well past an ASIO driver's 32 bytes - and
                                    * cave_both names TWO devices, the array's and the monitor's. */
    bwa_profile   profile;
    uint64_t    rq_bypasses_base;  /* rt's static room_eq bypass count at bwa_start (health reports the
                                    * difference, so it counts since start like the device counters) */

    RtCore*     rt;               /* rings + voice/sound tables + mixer (rt.c) */
    AssetCache* assets;           /* refcounted by-path cache over the same loaders (assets.c);
                                   * owns the handles it hands out, so bwa_unload_sound refuses them */
    Monitor*    monitor;          /* headphone profiles: 26->stereo decode (+ direct field in binaural) */
    ArraySim*   asim;             /* cave_sim/cave_both: the array sim's room (arraysim.h), applied to a copy
                                   * of the bus before either decoder reads it; NULL in cave and binaural */
    Layout      layout;           /* effective speaker geometry (for the Steam decoder at start) */
    int         layout_failed;    /* an EXPLICIT layout_path failed to load at create — engine is on
                                   * the 26-grid fallback and bwa_start refuses with BWA_ERR_LAYOUT */
    char        layout_errbuf[256]; /* the load failure reason, preserved across start's error clear */
    int         bed_import_missing; /* bed_decoder = BWA_DECODE_LAYOUT but the layout has no bed_decode:
                                     * create stays usable, bwa_start refuses with BWA_ERR_LAYOUT */
    uint32_t    bed_warned;       /* the bed/decoder mismatch notices already given, one bit per
                                   * (bed set, bed order): set * 4 + order (warn_bed_decoder) */
    uint32_t    cap;              /* scratch capacity in frames (== cfg.block_size) */

    bwa_sink*     sink;             /* primary: cave/cave_both array Nch / binaural+cave_sim 2ch */
    float*      scratch26;        /* binaural/cave_sim: the array-bus render before the monitor decode */

    bwa_sink*     sink_mon;         /* cave_both: the monitor (2-ch) device */
    /* cave_both stereo handoff, array thread -> monitor thread. The two devices run on
     * UNSYNCHRONIZED clocks, so a monitor callback drifted a full period behind can catch the
     * producer rewriting the buffer it is reading (the producer reuses a published buffer two
     * publishes later). A per-buffer seqlock (odd = rewrite in progress; the reader validates the
     * count around its copy) makes the read tear-detectable, and mon_last (reader-owned last-good
     * block) is the wait-free fallback: one repeated block beats a torn one. */
    float*      mon_buf[2];       /* stereo double-buffer (each 2*cap) */
    _Atomic int32_t  mon_idx;     /* index of the latest published buffer */
    _Atomic uint32_t mon_seq[2];  /* per-buffer seqlock (producer increments around a rewrite) */
    float*      mon_last;         /* monitor-thread-owned copy of the last good block (2*cap) */

    NatNet*     tracker;          /* internal tracking (bwa_tracker_connect); NULL = pushed pose */
    SteamMonitor* steam;          /* production HRTF decode (binaural/both); NULL = first-cut pan */
    SteamScene*   scene;          /* materials occlusion sim (off-thread); NULL without the SDK */
    SteamReflect* reflect;        /* reflection bed (created at bwa_start if configured); NULL otherwise */
    bwa_reflections_desc refl_cfg;  /* set via bwa_reflections_config before bwa_start */
    IsmRoom       ism_room;       /* the shoebox for the image-source early reflections (bwa_scene_set_box;
                                   * captured with or without the Steam build — ism.c is phonon-free) */
    int           room_mesh;      /* the scene's ROOM part holds the walls of the current room (set_box's
                                   * box or set_ground's quad), so a room call that brings no mesh knows
                                   * it has one to drop. Control-thread only; always 0 without a scene */
    int           ism_warned;     /* the "ISM + Steam bed = double early reflections" warning, once */
    Fdn*          fdn;            /* directional FDN reverb bed (bwa_fdn_config; created at bwa_start) */
    bwa_fdn_desc   fdn_cfg;        /* staged pre-start (zeros normalized to defaults in bwa_fdn_config);
                                   * when enabled, the FDN takes the bus tap (not the Steam bed) */
    float         refl_wet;       /* reverb wet level (bwa_set_reverb_gain, the one control);
                                   * seeds whichever bed bwa_start creates, live thereafter */
    int           max_re;         /* mirror of bwa_set_max_re, so a pre-start toggle seeds the FDN */
    bwa_tuning    cur;            /* live shadow of every knob bwa_tuning carries, so bwa_get_tuning
                                   * can read them back. The engine keeps no getters for the
                                   * individual A/B knobs by design; this is the readback half of a
                                   * struct the ABI already owns, and it exists because BOTH bindings
                                   * were hand-mirroring 16 fields to keep their inspectors honest.
                                   * EVERY setter below must update it, or the two writer paths
                                   * (individual setters and bwa_apply_tuning) drift apart. */
    int           beds_warned;    /* the "two reverb beds, one tap" notice, once */
    double        cst_base;       /* bwa_commit_stamped: the first client time seen, which every later one is
                                   * measured from (see BWA_COMMIT_STAMP_BIAS_NS) */
    uint32_t      cst_epoch;      /* bumped each time cst_base moves: the core restarts its clock on it */
    bool          cst_have;
    uint64_t      kind_drops_seen;  /* rt_held_kind_drops as of the last bwa_commit, so a NEW drop
                                     * (an async play whose asset landed as the other kind) becomes
                                     * a bwa_last_error notice instead of a silent no-sound */
    SteamPath*    path;           /* pathing (bwa_desc.enable_pathing); NULL otherwise */
    float         src_pos[BWA_VOICE_SLOTS][3];  /* control-side per-source positions, so set_pathing has the pos */
    /* control-side directivity cache: bwa_source_set_orientation and _set_directivity arrive as
     * separate calls, but the rt MANUAL path (no sim) wants them together — cache both and send the
     * combined command on either. Defaults: forward = room ahead, weight 0 (off), power 1. */
    float         src_fwd[BWA_VOICE_SLOTS][3];
    float         src_dirw[BWA_VOICE_SLOTS], src_dirp[BWA_VOICE_SLOTS];
    /* control-side shadow of every bwa_source_desc field, per voice SLOT — the readback half of
     * bwa_source_apply, and the exact mirror of `cur` above for bwa_tuning. It lives here rather
     * than in rt because the desc spans three owners (ring knobs, the control-side steal priority,
     * and the sims' occlusion/directivity gates) and only this layer sees all three; reading it
     * back out of the audio thread would need a publish path per field for no gain (invariant 3).
     * src_desc_h[] is the generation gate: a STALE handle must neither read nor write the slot's
     * current occupant, so every access goes through src_desc_slot(). EVERY per-source setter
     * below must update it, or the two writer paths (individual setters and bwa_source_apply)
     * drift apart. Directivity is the deliberate exception: src_dirw/src_dirp above already are
     * that shadow, so get_desc reads them instead of keeping a third copy. */
    uint32_t         src_desc_h[BWA_VOICE_SLOTS];
    bwa_source_desc  src_desc[BWA_VOICE_SLOTS];

    /* material table (control-thread): token == index; [0] is the built-in default. Coefficients are
     * resolved to per-triangle materials when a mesh is set. mat_free marks released slots (reusable by
     * a later bwa_material_define); num_materials is the high-water mark of ever-allocated slots. */
    struct { float absorption[3], scattering, transmission[3]; } materials[BWA_MAX_MATERIALS];
    uint8_t       mat_free[BWA_MAX_MATERIALS];   /* calloc'd 0 = in use; 1 = released, available for reuse */
    uint32_t      num_materials;

    /* output capture (bwa_set_output_capture): the audio thread reads these once per block. volatile +
     * write-user-before-cb ordering (x64 store order) so a non-NULL cb is always seen with its user. */
    bwa_output_fn volatile capture_cb;
    void*         volatile capture_user;

    /* headphone correction EQ (bwa_load_headphone_eq / bwa_set_headphone_eq): the control thread
     * parses into the BACK design slot, publishes idx then RELEASE-bumps gen, and
     * waits for the audio thread's ack before the slot may be rewritten (engine_hpeq ramps the old
     * correction out, adopts, ramps the new in — a click-free swap). hpeq_on is the ramped A/B. */
    HpEqDesign      hpeq[2];
    _Atomic int32_t hpeq_idx;     /* published design slot; -1 = none loaded */
    _Atomic int32_t hpeq_gen;     /* bumped per publish; the audio thread adopts on change */
    _Atomic int32_t hpeq_ack;     /* audio thread: last adopted gen (the control-side wait) */
    _Atomic int32_t hpeq_on;      /* the A/B toggle (default 1: loading engages) */
    HpEqState       hpeq_st;      /* audio-thread-only: filter histories + the applied mix */
    int32_t         hpeq_adopted; /* audio-thread-only: last adopted gen */
    int             hpeq_active;  /* audio-thread-only: adopted slot (-1 = none) */
};

/* audio thread: hard-clamp a device-bound stereo block. The rt output limiter never sees the
 * direct field (binaural: it bypasses the speaker bus) and the headphone EQ can boost past the
 * limited level in ANY headphone profile — this is the last stop before the DAC, for both
 * render_binaural and cave_both's monitor tap. */
static inline void engine_clamp2(float* stereo, uint32_t n) {
    for (uint32_t i = 0; i < n * 2; ++i) {
        /* a plain two-sided clamp passes NaN (every NaN comparison is false) — and this IS the
         * last stop, so scrub non-finite to 0 (silence), never to the rail (a DC step) */
        if (!isfinite(stereo[i])) stereo[i] = 0.f;
        else if (stereo[i] > 1.f) stereo[i] = 1.f; else if (stereo[i] < -1.f) stereo[i] = -1.f;
    }
}

/* audio thread: hand the final device-bound block to the capture callback, if one is set. */
static inline void engine_capture(bwa_engine* e, const float* planar, uint32_t channels, uint32_t n) {
    bwa_output_fn cb = e->capture_cb;
    if (cb) cb(e->capture_user, planar, channels, n);
}

/* audio thread: the headphone correction EQ on a device-bound stereo block. A published design
 * change first ramps the RUNNING correction out (one block), then adopts + resets and ramps the
 * new one in — so a live load never steps the spectrum (invariant 4 in spirit). Settled-off with
 * nothing pending costs nothing. Runs on exactly one thread per engine: render_binaural
 * (binaural/cave_sim) or render_both_array's monitor decode (cave_both) — never both. */
static void engine_hpeq(bwa_engine* e, float* stereo, uint32_t n) {
    /* ACQUIRE the generation BEFORE loading the slot index it publishes — the publish-then-flag
     * rule in CLAUDE.md. The other order pairs a new generation with the previous index and
     * swallows the load until something else bumps the counter. */
    const int32_t gen = atomic_load_explicit(&e->hpeq_gen, memory_order_acquire);
    if (e->hpeq_adopted != gen) {
        if (e->hpeq_st.mix > 1e-4f && e->hpeq_active >= 0) {   /* old correction still audible: */
            hpeq_apply(&e->hpeq[e->hpeq_active], &e->hpeq_st, stereo, n, 0.f);   /* ramp it out */
            return;
        }
        e->hpeq_adopted = gen;                          /* silent: adopt + reset, ramp in below */
        e->hpeq_active  = (int)atomic_load_explicit(&e->hpeq_idx, memory_order_relaxed);
        hpeq_state_reset(&e->hpeq_st);
        atomic_store_explicit(&e->hpeq_ack, gen, memory_order_release);  /* back slot free to rewrite */
    }
    if (e->hpeq_active < 0) return;
    const float tgt = atomic_load_explicit(&e->hpeq_on, memory_order_relaxed) ? 1.f : 0.f;
    if (tgt == 0.f && e->hpeq_st.mix <= 1e-6f) { e->hpeq_st.mix = 0.f; return; }   /* settled off */
    hpeq_apply(&e->hpeq[e->hpeq_active], &e->hpeq_st, stereo, n, tgt);
}

static void set_error(bwa_engine* e, const char* msg) {
    if (!e) return;
    if (msg && msg != e->errbuf) { strncpy(e->errbuf, msg, sizeof e->errbuf - 1); e->errbuf[sizeof e->errbuf - 1] = 0; }
    e->last_error = (msg && e->errbuf[0]) ? e->errbuf : msg;
}
/* Reset the error state at the start of an operation, so a SUCCESSFUL call leaves bwa_last_error at
 * NULL (not a stale pointer to a now-empty errbuf, which reads as a spurious non-NULL "" error). */
static void clear_error(bwa_engine* e) { if (e) { e->errbuf[0] = 0; e->last_error = NULL; } }

/* EVERY play-shaped entry point (bwa_source_play / _play_at / bwa_bed_play) must refuse a push
 * source WITH an error: the rt-level guard (rt_source_play_at) drops the play silently and relies
 * on the engine layer to report. Returns true when the play must be refused. */
static bool refuse_push_play(bwa_engine* e, bwa_source s, const char* msg) {
    if (!rt_source_is_push(e->rt, s)) return false;
    set_error(e, msg);
    return true;
}

/* A still-decoding async asset reports 0 CHANNELS, so the channel-count kind guards on the play
 * calls have nothing to judge and both of them let it through: a bed sailed into bwa_source_play
 * and a mono file into bwa_bed_play, and the mismatch only showed up as the wrong render once the
 * decode landed. The cache can answer, though - the load flags fixed the kind at acquire time - so
 * refuse it HERE, at the call that made the mistake, instead of dropping the held play silently
 * later. Returns true when the play must be refused. `want_bed` is the kind the call implies. */
static bool refuse_pending_kind(bwa_engine* e, bwa_sound snd, bool want_bed, const char* msg) {
    if (!rt_sound_pending(e->rt, snd)) return false;    /* decoded already: the channel count judges it */
    const int kind = assets_kind(e->assets, snd);       /* -1 = not cache-owned, so not judgeable */
    if (kind < 0 || (kind != 0) == want_bed) return false;
    set_error(e, msg);
    return true;
}

/* push-API guard: true = s is a live push source (proceed). A live NON-push handle is REPORTED —
 * a bare 0/no-op reads exactly like ring backpressure and the pacing loop would spin forever —
 * while a stale handle keeps the documented silent-no-op contract every bwa_* call shares. */
static bool push_guard(bwa_engine* e, bwa_source s, const char* msg) {
    if (rt_source_is_push(e->rt, s)) return true;
    if (rt_source_live(e->rt, s)) set_error(e, msg);
    return false;
}

/* cave: the 26-ch array goes straight to the device. */
static void render_cave(void* user, float* dev, uint32_t n, const bwa_timestamp* ts) {
    bwa_engine* e = (bwa_engine*)user;
    rt_render(e->rt, dev, n, ts);
    engine_capture(e, dev, e->layout.count, n);          /* final array output (post-limiter) */
}

/* binaural + cave_sim: render the array bus to scratch (in binaural, rt also fills the direct SH
 * field), then decode to the 2-ch device. The scratch is sized to BWA_MAX_BLOCK, so any device
 * block size works (the decode uses n internally and consistently — no cross-buffer offset to
 * keep in sync, unlike 'cave_both'). */
static void render_binaural(void* user, float* dev2, uint32_t n, const bwa_timestamp* ts) {
    bwa_engine* e = (bwa_engine*)user;
    if (n > BWA_MAX_BLOCK) { memset(dev2, 0, sizeof(float) * (size_t)n * 2); return; }
    rt_render(e->rt, e->scratch26, n, ts);
    const float* direct = rt_direct_ambi(e->rt);            /* non-NULL only in BWA_PROFILE_BINAURAL */
    float p[3], q[4];
    rt_get_listener(e->rt, p, q);
    /* cave_sim: the array sim's room (each virtual speaker's distance gain, propagation delay and
     * off-axis loss toward the listener), on a copy. asim is NULL in binaural, so bus26 IS scratch26
     * there and that profile's decode reads exactly what it always read. */
    const float* bus26 = arraysim_apply(e->asim, e->scratch26, p, rt_speed_of_sound(e->rt), n);
    BWA_ZONE_BEGIN(zbin, "binaural decode");                /* virtual speakers (+ direct field) -> HRTF -> 2 ch */
#ifdef BWA_HAVE_STEAMAUDIO
    if (e->steam) {
        const RtDirectVoice* dvs = NULL;                    /* mode 2: the per-voice point taps */
        uint32_t ndv = rt_direct_voices(e->rt, &dvs);
        steam_monitor_process(e->steam, bus26, direct, dvs, ndv, p, q, dev2, n);
    }
    else
#endif
    monitor_process(e->monitor, bus26, direct, p, q, dev2, n);
    engine_hpeq(e, dev2, n);                                /* headphone correction (post-decode) */
    engine_clamp2(dev2, n);                                 /* protection clamp (see engine_clamp2) */
    if (bwa_null_sink_tap) bwa_null_sink_tap(dev2, 2, n);   /* test hook: observe the device-bound
                                                             * stereo on ANY sink (see null_sink.c) */
    engine_capture(e, dev2, 2, n);                          /* public capture: the binaural headphone output */
    BWA_ZONE_END(zbin);
}

/* cave_both, array thread: render the array to the 26-ch device (any block size), then — when the
 * block matches cap — decode the sim monitor into the back buffer and publish it (no direct
 * field: the headphone tap of a running rig auditions what the ARRAY does). */
static void render_both_array(void* user, float* dev26, uint32_t n, const bwa_timestamp* ts) {
    bwa_engine* e = (bwa_engine*)user;
    rt_render(e->rt, dev26, n, ts);
    engine_capture(e, dev26, e->layout.count, n);       /* primary output = the 26-ch array (post-limiter) */
    if (n != e->cap) return;                            /* off-spec block: skip the fixed-size monitor publish */
    const int32_t cur = atomic_load_explicit(&e->mon_idx, memory_order_relaxed);  /* sole writer */
    const int32_t bk  = 1 - cur;
    float p[3], q[4];
    rt_get_listener(e->rt, p, q);
    /* Seqlock on the back buffer. The BUFFER itself stays plain float (an audio block is not
     * something to make atomic); the counter carries the ordering, and the fence below is what
     * keeps the buffer writes from sinking above the odd store. */
    /* the array sim's room (cave_sim's, above) reads dev26 and writes its OWN scratch: dev26 is the
     * array's device buffer, and the array must never hear the monitor's room */
    const float* mon26 = arraysim_apply(e->asim, dev26, p, rt_speed_of_sound(e->rt), n);
    const uint32_t sq = atomic_load_explicit(&e->mon_seq[bk], memory_order_relaxed);
    atomic_store_explicit(&e->mon_seq[bk], sq + 1u, memory_order_relaxed);
    atomic_thread_fence(memory_order_seq_cst);          /* odd: rewrite in progress — a reader still on
                                                         * this buffer (drifted a full period behind on
                                                         * its own device clock) falls back to last-good */
#ifdef BWA_HAVE_STEAMAUDIO
    if (e->steam) steam_monitor_process(e->steam, mon26, NULL, NULL, 0, p, q, e->mon_buf[bk], n);
    else
#endif
    monitor_process(e->monitor, mon26, NULL, p, q, e->mon_buf[bk], n);
    engine_hpeq(e, e->mon_buf[bk], n);                  /* headphone correction on the monitor tap */
    engine_clamp2(e->mon_buf[bk], n);                   /* protection clamp (see engine_clamp2) */
    atomic_store_explicit(&e->mon_seq[bk], sq + 2u, memory_order_release);  /* even: stable */
    atomic_store_explicit(&e->mon_idx, bk, memory_order_release);           /* publish the back buffer */
}

/* cave_both, monitor thread: play the latest published stereo buffer. Wait-free: validate the
 * buffer's seqlock around the copy; on a torn read, retry once (the producer has published the
 * other buffer by then) and otherwise replay the last good block. */
static void render_both_monitor(void* user, float* dev2, uint32_t n, const bwa_timestamp* ts) {
    bwa_engine* e = (bwa_engine*)user;
    (void)ts;
    memset(dev2, 0, sizeof(float) * (size_t)n * 2);
    if (n != e->cap) return;                            /* off-spec block: silence */
    for (int t = 0; t < 2; ++t) {
        const int32_t  cur = atomic_load_explicit(&e->mon_idx, memory_order_acquire);
        const uint32_t s0  = atomic_load_explicit(&e->mon_seq[cur], memory_order_acquire);
        if (s0 & 1u) continue;                          /* producer mid-rewrite of this very buffer */
        const float* src = e->mon_buf[cur];             /* planar [L(cap), R(cap)], cap == n here */
        memcpy(dev2,     src,          sizeof(float) * n);  /* L */
        memcpy(dev2 + n, src + e->cap, sizeof(float) * n);  /* R */
        atomic_thread_fence(memory_order_acquire);      /* the copy stays ABOVE the validating reload */
        const uint32_t s1 = atomic_load_explicit(&e->mon_seq[cur], memory_order_relaxed);
        if (s0 == s1) {                                 /* no rewrite straddled the copy */
            memcpy(e->mon_last, dev2, sizeof(float) * (size_t)n * 2);  /* reader-owned last-good */
            return;
        }
    }
    memcpy(dev2, e->mon_last, sizeof(float) * (size_t)n * 2);   /* torn twice: repeat the last block */
}

/* Resolve bwa_bed_decoder to rt's internal numbering (1 = AllRAD, 2 = EPAD; 0 there means the bare
 * sampling decode a raw rt core uses). BWA_DECODE_DEFAULT is value 0 in the public enum precisely so
 * a zero-filled bwa_desc does not name an algorithm, and THIS is the one line that says which
 * algorithm the default currently is. Moving the diffuse-bed default is editing this function; it is
 * not an ABI break, and a caller who explicitly asked for AllRAD keeps getting AllRAD.
 *
 * The current answer is AllRAD. The taper (bwa_set_max_re) flipped ON after the offline bake-off, but
 * the decoder choice did not flip with it: the evidence there is a TRADE, EPAD winning
 * loudness-versus-direction and AllRAD localizing a touch sharper, not a sweep-wide win. See
 * docs/spatialization.md. */
static int resolve_bed_decoder(bwa_bed_decoder d) {
    if (d == BWA_DECODE_DEFAULT) d = BWA_DECODE_ALLRAD;
    if (d == BWA_DECODE_LAYOUT) return 3;     /* the layout's imported bed_decode (rt-internal 3) */
    return (d == BWA_DECODE_EPAD) ? 2 : 1;
}

/* Bed/decoder mismatch notice (bwa_bed_play*): the bed plays through a matrix that was not designed
 * for its channel set at its order. It works, but it is not the decode the content was made for, so
 * say so once per (set, order). A success-path notice, like the ISM one. Three shapes:
 *   built-in decoder, mixed bed: the FULL-order matrix (the absent channels contribute nothing);
 *   imported, a higher-order decoder: the bed's missing orders meet zero columns, but the decoder's
 *     per-order gains were designed for its own order (a 1st-order bed plays quieter and wider);
 *   imported, a lower-order decoder: the bed's orders above the decoder's are DROPPED. */
static void warn_bed_decoder(bwa_engine* e, bwa_sound snd) {
    if (e->profile == BWA_PROFILE_BINAURAL) return;   /* binaural: SH->SH, no speaker decode */
    const uint16_t nch = rt_sound_channels(e->rt, snd);
    const int order = (nch == 4) ? 1 : (nch == 9) ? 2 : (nch == 16) ? 3 : 0;
    if (!order) return;
    int set = rt_sound_chset(e->rt, snd);
    if (set < 0 || set >= AMBI_SET_COUNT) set = AMBI_SET_FULL;
    const uint32_t bit = 1u << (set * 4 + order);
    if (e->bed_warned & bit) return;
    int exact = 0;
    const int pick = rt_bed_decoder_pick(e->rt, set, order, &exact);
    char msg[320];
    if (pick < 0) {                                   /* a built-in decoder: only a mixed set is off */
        if (set == AMBI_SET_FULL) return;
        snprintf(msg, sizeof msg, "note: this %s mixed-order bed decodes through the FULL-order matrix, which "
                 "is not optimal for it. Import a decoder designed for the set (bed_decode in the layout, "
                 "bwa_desc.bed_decoder = BWA_DECODE_LAYOUT) for the best image.", ambi_set_names[set]);
    } else {
        if (exact) return;
        const BedDecoder* d = &e->layout.bed.dec[pick];
        const char* bed = ambi_chan_name(set, order);
        const char* dn  = ambi_chan_name(d->set, d->order);
        if (d->order < order)
            snprintf(msg, sizeof msg, "note: this %s bed decodes through the imported %s decoder: its orders above "
                     "%d are DROPPED. Import a %s (or higher) decoder into bed_decode for the full image.",
                     bed, dn, (int)d->order, ambi_chan_name(AMBI_SET_FULL, order));
        else
            snprintf(msg, sizeof msg, "note: this %s bed decodes through the imported %s decoder, whose per-order "
                     "gains were designed for order %d, not %d (the level and the order weighting differ from a matched decode). "
                     "Import a decoder for %s into bed_decode.", bed, dn, (int)d->order, order, bed);
    }
    e->bed_warned |= bit;
    set_error(e, msg);
}

/* ---- lifecycle ---- */

bwa_engine* bwa_create(const bwa_desc* cfg) {
    if (!cfg) return NULL;
    bwa_engine* e = (bwa_engine*)calloc(1, sizeof *e);
    if (!e) return NULL;
    e->cfg = *cfg;
    if (e->cfg.sample_rate == 0) e->cfg.sample_rate = 48000;   /* sane defaults */
    if (e->cfg.block_size  == 0) e->cfg.block_size  = 256;
    e->profile = e->cfg.profile;
    e->hpeq_idx = -1; e->hpeq_active = -1;      /* no headphone EQ loaded */
    e->hpeq_on  = 1;                            /* loading engages (the A/B defaults on) */

    /* Resolve the speaker geometry FIRST: the engine's CHANNEL COUNT is the layout's speaker count
     * (a file with 4..BWA_CHANNELS speakers, or the built-in 26-grid default with no path — the
     * default IS a layout, so tests/desk-dev still need no file). A failed EXPLICIT load falls
     * back to the default grid so create still succeeds (bwa_last_error has the reason, readable
     * NOW), but it is recorded and bwa_start refuses with BWA_ERR_LAYOUT — a session that named a
     * layout must not silently run 26 channels of the wrong geometry. NULL path = the default
     * grid deliberately. Loads straight into e->layout (heap): a Layout is never a stack local. */
    layout_default(&e->layout);                     /* kept for the Steam decoder, built at bwa_start */
    if (e->cfg.layout_path && e->cfg.layout_path[0]) {
        if (!layout_load(e->cfg.layout_path, e->cfg.sample_rate, &e->layout, e->errbuf, sizeof e->errbuf)) {
            snprintf(e->layout_errbuf, sizeof e->layout_errbuf, "%s",
                     e->errbuf[0] ? e->errbuf : "bwa_create: layout load failed");
            set_error(e, e->layout_errbuf);
            e->layout_failed = 1;
            layout_default(&e->layout);             /* a failed load can leave out half-written: re-seed the grid */
        }
    }

    e->rt = rt_create(BWA_VOICE_CAP, BWA_SOUND_CAP, e->cfg.sample_rate, e->layout.count);
    if (!e->rt) { free(e); return NULL; }
    e->assets = assets_create(e->rt, e->cfg.sample_rate, BWA_SOUND_CAP);   /* bounded by the sound table */
    if (!e->assets) { rt_destroy(e->rt); free(e); return NULL; }
    e->max_re = 1;                                  /* match rt_create's default so the FDN bwa_start
                                                     * creates is seeded ON too (see rt.c) */
    /* The DEFAULT preset IS the engine's own defaults, field for field, so this seeds the shadow
     * without a second list to keep in sync. Nothing asserts that today: if you move a default in
     * rt_create, move it in bwa_tuning_preset too. */
    bwa_tuning_preset(BWA_SETUP_DEFAULT, &e->cur);
    if (!rt_set_layout(e->rt, &e->layout) && !e->layout_failed) {
        /* the core was created at e->layout.count, so only an alloc failure lands here: the core still holds
         * its placeholder grid, so refuse the start rather than mix the wrong geometry */
        snprintf(e->layout_errbuf, sizeof e->layout_errbuf, "%s",
                 "bwa_create: the layout could not be installed in the render core");
        set_error(e, e->layout_errbuf);
        e->layout_failed = 1;
    }
    /* diffuse-bed decoder is create-time config: the SH->speaker decode matrix is (re)built here on
     * the control thread — it must not race mix_bed once the audio thread runs. */
    /* public decoder -> the rt/fdn-internal id (1 = AllRAD, 2 = EPAD). Internal 0 is the sampling
     * decode, which is NOT selectable from the API any more — it survives only as the automatic
     * fallback inside the builds when a degenerate layout defeats AllRAD/EPAD. */
    rt_set_bed_decoder(e->rt, resolve_bed_decoder(e->cfg.bed_decoder));
    /* an imported decoder the layout does not carry: create stays usable (the core runs AllRAD
     * underneath), the reason is readable now, and bwa_start refuses - the same shape as a failed
     * explicit layout load, because a session that asked for a decoder must not silently get another */
    if (resolve_bed_decoder(e->cfg.bed_decoder) == 3 && !rt_bed_imported(e->rt) && !e->layout_failed) {
        e->bed_import_missing = 1;
        snprintf(e->layout_errbuf, sizeof e->layout_errbuf, "%s",
                 "bwa_create: bed_decoder = BWA_DECODE_LAYOUT, but the layout carries no bed_decode block "
                 "(import one with tools/decoder/ambdec_to_json.py, or pick ALLRAD/EPAD)");
        set_error(e, e->layout_errbuf);
    }
    e->refl_wet = 1.0f;                             /* reverb wet default; bwa_set_reverb_gain */
    for (int i = 0; i < BWA_VOICE_SLOTS; ++i) {     /* directivity cache: forward = room ahead, off */
        e->src_fwd[i][2] = 1.f;
        e->src_dirp[i]   = 1.f;
    }

    /* material table: token 0 is always the built-in "generic" default (BWA_PRESETS[0]). */
    for (int b = 0; b < 3; ++b) {
        e->materials[0].absorption[b]   = BWA_PRESETS[0].absorption[b];
        e->materials[0].transmission[b] = BWA_PRESETS[0].transmission[b];
    }
    e->materials[0].scattering = BWA_PRESETS[0].scattering;
    e->num_materials = 1;

    if (e->profile == BWA_PROFILE_BINAURAL || e->profile == BWA_PROFILE_CAVE_SIM ||
        e->profile == BWA_PROFILE_CAVE_BOTH) {
        e->monitor = monitor_create(&e->layout, e->cfg.sample_rate);   /* count-driven virtual speakers */
        if (!e->monitor) { assets_destroy(e->assets); rt_destroy(e->rt); free(e); return NULL; }
    }
    /* the array sim's room (arraysim.h): only where the bus channels ARE physical speakers being
     * auditioned, and always there, model or no model (distance and arrival time are the room's too).
     * NULL is an allocation failure, fatal like the monitor's own. */
    if (e->profile == BWA_PROFILE_CAVE_SIM || e->profile == BWA_PROFILE_CAVE_BOTH) {
        e->asim = arraysim_create(&e->layout, e->cfg.sample_rate, BWA_MAX_BLOCK);
        if (!e->asim) {
            monitor_destroy(e->monitor); assets_destroy(e->assets); rt_destroy(e->rt); free(e); return NULL;
        }
    }
    /* BINAURAL routes point voices onto the direct SH bus for the engine's whole life (a create-
     * time topology, like the profile itself — never toggled once the audio thread exists). */
    rt_set_direct_ambi(e->rt, e->profile == BWA_PROFILE_BINAURAL);
#ifdef BWA_HAVE_STEAMAUDIO
    /* materials occlusion sim (off-thread); non-fatal — occlusion is just unavailable if it fails */
    e->scene = steam_scene_create(e->rt, e->cfg.sample_rate, e->cfg.block_size, BWA_VOICE_SLOTS, e->cfg.embree);
#endif
    /* OWN the path strings: the caller's buffers (e.g. a P/Invoke binding's marshalled UTF-8 temporaries)
     * may be freed once bwa_create returns, but bwa_start dereferences hrtf_path later — a shallow pointer
     * copy would dangle. Copy here, free in bwa_destroy. A strdup failure -> NULL = the default. */
    e->cfg.layout_path = os_strdup(cfg->layout_path);
    e->cfg.hrtf_path   = os_strdup(cfg->hrtf_path);
    e->cfg.device      = os_strdup(cfg->device);   /* asio_driver is the same field */
    return e;
}

/* Close any open device(s) and free the start-time scratch. Monitor sink (consumer) first,
 * then the array sink (producer), so the monitor thread stops reading mon_buf before we free
 * it. Each bwa_sink_close joins its audio thread. */
static void engine_close_devices(bwa_engine* e) {
    if (e->sink_mon) { bwa_sink_close(e->sink_mon); e->sink_mon = NULL; }
    if (e->sink)     { bwa_sink_close(e->sink);     e->sink     = NULL; }
#ifdef BWA_HAVE_STEAMAUDIO
    /* after the audio thread joins (sinks closed above): unregister the tap, then destroy the bed —
     * its IR aliases the bed source, so it must die before steam_scene_destroy (bwa_destroy, later). */
    if (e->reflect)  { rt_set_bus_tap(e->rt, NULL, NULL); steam_reflect_destroy(e->reflect); e->reflect = NULL; }
    if (e->path)     { rt_set_path_tap(e->rt, NULL, NULL, 0); steam_path_destroy(e->path); e->path = NULL; }
    if (e->steam)    { steam_monitor_destroy(e->steam); e->steam = NULL; }   /* after the audio thread joins */
#endif
    if (e->fdn)      { rt_set_bus_tap(e->rt, NULL, NULL); fdn_destroy(e->fdn); e->fdn = NULL; }   /* after the audio thread joins */
    /* NOTE: the tracker is NOT closed here — its lifetime is bwa_tracker_connect/disconnect (or
     * bwa_destroy), independent of start/stop, so tracking survives a device restart. */
    free(e->scratch26);  e->scratch26  = NULL;
    free(e->mon_buf[0]); e->mon_buf[0] = NULL;
    free(e->mon_buf[1]); e->mon_buf[1] = NULL;
    free(e->mon_last);   e->mon_last   = NULL;
}

/* EVERY reason bwa_start refuses with BWA_ERR_LAYOUT, and the only place they are decided, so
 * bwa_get_layout_error cannot disagree with the start it predicts. Each input is fixed at create,
 * which is what lets the getter promise a stable answer for the engine's life. */
static const char* layout_refusal(const bwa_engine* e) {
    /* An explicitly-requested layout that failed to load must not start: the engine sits on the
     * 26-grid fallback, very likely the WRONG channel count for the install. An imported decoder
     * the layout does not carry must not quietly become AllRAD. */
    if (e->layout_failed || e->bed_import_missing)
        return e->layout_errbuf[0] ? e->layout_errbuf : "bwa_start: layout_path failed to load at bwa_create";
    /* every sink, capture and monitor is sized from e->layout.count while the mixer writes
     * rt_channels() planes. They agree by construction (rt_create takes e->layout.count); this
     * keeps it that way. */
    if (rt_channels(e->rt) != e->layout.count)
        return "bwa_start: render core channel count differs from the layout's speaker count";
    return NULL;
}

const char* bwa_get_layout_error(bwa_engine* e) {
    return e ? layout_refusal(e) : NULL;
}

bwa_result bwa_start(bwa_engine* e) {
    if (!e) return BWA_ERR_CONFIG;
    if (e->started) return BWA_OK;
    e->errbuf[0] = 0; e->last_error = NULL;

    {
        const char* why = layout_refusal(e);
        if (why) { set_error(e, why); return BWA_ERR_LAYOUT; }
    }

    const uint32_t sr = e->cfg.sample_rate, bs = e->cfg.block_size;
    e->cap = bs;
    rt_room_eq_state(e->rt, NULL, &e->rq_bypasses_base);   /* health counts bypasses since start */
    rt_room_eq_start(e->rt);                                /* ... and the hold starts over */
    arraysim_reset(e->asim);          /* no audio thread yet: a restart must not replay the last run's rings */

    /* exact_rate is the ARRAY's rule and only the array's: a resampled array shifts every
     * per-speaker delay, which is the whole point of the alignment stage. A headphone sink may
     * let the OS resample and report the degradation (bwa_last_error after a successful start). */
    if (e->profile == BWA_PROFILE_CAVE) {
        e->sink = bwa_sink_open(sr, bs, e->layout.count, e->cfg.sink, e->cfg.device, e->cfg.sink_flags,
                                true, render_cave, e, e->errbuf, sizeof e->errbuf);
    } else if (e->profile == BWA_PROFILE_BINAURAL || e->profile == BWA_PROFILE_CAVE_SIM) {
        e->scratch26 = (float*)calloc((size_t)BWA_MAX_BLOCK * BWA_CHANNELS, sizeof(float));
        if (e->scratch26)
            e->sink = bwa_sink_open(sr, bs, 2, e->cfg.sink, e->cfg.device, e->cfg.sink_flags,
                                    false, render_binaural, e, e->errbuf, sizeof e->errbuf);
    } else { /* cave_both: a 26-ch array sink + a 2-ch monitor sink sharing a double-buffer */
        /* Size the handoff for ANY device block (the ASIO driver picks its own, != cfg.block_size in
         * general); cap is set to the ACTUAL array block below, once the sink reports it. */
        e->mon_buf[0] = (float*)calloc((size_t)BWA_MAX_BLOCK * 2, sizeof(float));
        e->mon_buf[1] = (float*)calloc((size_t)BWA_MAX_BLOCK * 2, sizeof(float));
        e->mon_last   = (float*)calloc((size_t)BWA_MAX_BLOCK * 2, sizeof(float));
        atomic_store_explicit(&e->mon_idx, 0, memory_order_relaxed);
        atomic_store_explicit(&e->mon_seq[0], 0u, memory_order_relaxed);
        atomic_store_explicit(&e->mon_seq[1], 0u, memory_order_relaxed);   /* even = stable (calloc'd silence) */
        if (e->mon_buf[0] && e->mon_buf[1] && e->mon_last) {
            e->sink = bwa_sink_open(sr, bs, e->layout.count, e->cfg.sink, e->cfg.device, e->cfg.sink_flags,
                                    true, render_both_array, e, e->errbuf, sizeof e->errbuf);
            if (e->sink) {
                e->cap = bwa_sink_block_size(e->sink);   /* the array's real block; render_both_* gate on it */
                /* The monitor goes through the SAME bwa_sink_open, and that is what finally makes this
                 * profile work on hardware: under AUTO a 2-channel request resolves to WASAPI while the
                 * array holds the one ASIO driver the SDK allows per process. It is asked for the
                 * ARRAY's block, not cfg.block_size, because the handoff below exchanges cap-sized
                 * blocks and the fixed-quantum adapter can render exactly that.
                 *
                 * `device` and `sink_flags` describe the PRIMARY device only, so the monitor asks for
                 * AUTO on the platform default with no flags. Inheriting them re-created the exact
                 * defect WASAPI was added to fix: on the rig `device` names the array's ASIO driver,
                 * and rule 10 (docs/backends.md) SKIPS a backend that has no device by that name - so
                 * the monitor's 2-channel AUTO request skipped WASAPI, asked ASIO for a driver whose
                 * one process-wide slot the array already held, and fell to the silent null sink.
                 * Under BWA_SINK_ASIO it failed the start outright. The exception is the DEVICE-FREE
                 * sinks: a caller who ASKED for null or manual wants an offline render, and CI must
                 * not reach for a real endpoint behind its back.
                 *
                 * The exception reads the REQUESTED sink, not the resolved one, and the difference is
                 * the case worth naming: an AUTO array whose device is missing falls to the null sink,
                 * and reading the resolved type there would take the headphone monitor down with it -
                 * silence everywhere, on the one configuration where hearing the sim is how you find
                 * out the array never opened. An explicit null or manual still resolves to itself, so
                 * offline stays offline either way.
                 * Pinning the monitor's endpoint wants a `monitor_device` field; see docs/backend-development.md. */
                const bool mon_devfree = (e->cfg.sink == BWA_SINK_NULL || e->cfg.sink == BWA_SINK_MANUAL);
                const bwa_sink_type mon_type = e->cfg.sink;
                e->sink_mon = bwa_sink_open(sr, e->cap, 2,
                                            mon_devfree ? mon_type : BWA_SINK_AUTO, NULL, 0,
                                            false, render_both_monitor, e, e->errbuf, sizeof e->errbuf);
                /* the double-buffer handoff exchanges cap-sized blocks, so the two devices must agree.
                 * A mismatch would leave the monitor silent — fail with a clear message instead. */
                if (e->sink_mon && bwa_sink_block_size(e->sink_mon) != e->cap) {
                    set_error(e, "cave_both profile: the array and monitor devices must render the same block size");
                    engine_close_devices(e);
                    return BWA_ERR_DEVICE;
                }
            }
        }
    }

    if (!e->sink || (e->profile == BWA_PROFILE_CAVE_BOTH && !e->sink_mon)) {
        set_error(e, e->errbuf[0] ? e->errbuf : "bwa_start: device open failed");
        engine_close_devices(e);
        return BWA_ERR_DEVICE;
    }
    /* The "succeeded but degraded" channel (bwa_last_error's documented exception): a sink that
     * OPENED but had to accept something less than asked for writes the reason into errbuf and
     * still returns a sink. A headphone backend falling back on the OS resampler is the case that
     * exists today. Without this the message would sit in errbuf unreferenced and bwa_last_error
     * would report a clean start. */
    if (e->errbuf[0]) set_error(e, e->errbuf);

#ifdef BWA_HAVE_STEAMAUDIO
    /* production HRTF decode for the headphone profiles. phonon's effect frameSize is fixed at
     * create and must equal the device block n, which the ASIO driver dictates (!= cfg.block_size
     * in general) — so build it now that the sink is open and its real block size is known.
     * Non-fatal: render falls back to the simple-pan monitor if NULL. Torn down in
     * engine_close_devices. BINAURAL asks for the per-voice fleet (one IPLBinauralEffect per
     * voice slot — the mode-2 point taps); the sim profiles decode the bus only, and re-encode each
     * virtual speaker from the LIVE listener position (parallax: those speakers are physical), while
     * BINAURAL keeps the fixed-from-ref encode its synthesized-diffuse bus is decoded through. */
    if (e->profile == BWA_PROFILE_BINAURAL || e->profile == BWA_PROFILE_CAVE_SIM ||
        e->profile == BWA_PROFILE_CAVE_BOTH)
        e->steam = steam_monitor_create(&e->layout, e->cfg.sample_rate,
                                        bwa_sink_block_size(e->sink), e->cfg.hrtf_path,
                                        e->profile == BWA_PROFILE_BINAURAL ? BWA_VOICE_SLOTS : 0,
                                        e->profile != BWA_PROFILE_BINAURAL);

    /* reflection bed: a separate reflections sim + the audio-thread convolution registered as the rt
     * bus tap. Same frameSize-fixed-at-create reason as the monitor — build it now. Non-fatal: if it
     * fails, no tap is registered and the engine runs dry. Needs the occlusion scene (shared geometry). */
    if (e->scene && e->refl_cfg.enabled && !e->fdn_cfg.enabled) {
        e->reflect = steam_reflect_create(e->scene, e->rt, &e->layout, e->cfg.sample_rate,
                                          bwa_sink_block_size(e->sink), e->refl_cfg.order,
                                          e->refl_cfg.ir_seconds, e->refl_cfg.num_rays, e->refl_cfg.num_bounces,
                                          e->refl_wet, e->refl_cfg.bake != 0);
        if (e->reflect) rt_set_bus_tap(e->rt, steam_reflect_tap, e->reflect);
    }
    /* pathing (opt-in bwa_desc.enable_pathing): bake the visibility graph, register the order-1 path
     * tap. Sources opt in via bwa_source_set_pathing; the indirect field decodes onto the bus alongside
     * the reflection bed. */
    {
        if (e->scene && e->cfg.enable_pathing) {
            e->path = steam_path_create(e->scene, e->rt, &e->layout, e->cfg.sample_rate, bwa_sink_block_size(e->sink), 1);
            if (e->path) { rt_set_path_tap(e->rt, steam_path_tap, e->path, 4 /* (1+1)^2 */); steam_path_start(e->path); }
        }
    }
#endif

    /* directional FDN reverb bed (bwa_fdn_config; phonon-free): takes the bus tap the Steam bed would
     * otherwise use (mutually exclusive — one reverb bed at a time; the Steam block above is skipped
     * when the FDN is enabled). Consumes the same mono aux send + per-voice send levels. Non-fatal on
     * allocation failure: no tap, the engine runs dry, the reason surfaces via bwa_last_error. */
    if (e->fdn_cfg.enabled) {
        /* One reverb tap, two candidate beds. The Steam block above is SKIPPED when the FDN is on, so
         * a caller who configured both used to get a silent choice. Say which one won, once, the same
         * way the ISM-plus-Steam double-render is reported (bwa_source_set_early_reflections). */
        if (e->refl_cfg.enabled && !e->beds_warned) {
            e->beds_warned = 1;
            set_error(e, "both reverb beds were configured (bwa_reflections_config + bwa_fdn_config) "
                         "and they share ONE reverb tap: the FDN took it and the Steam reflection bed "
                         "was not created. Enable exactly one.");
        }
        e->fdn = fdn_create(&e->layout, e->cfg.sample_rate, e->layout.count,
                            resolve_bed_decoder(e->cfg.bed_decoder));   /* same internal mapping as rt */
        if (e->fdn) {
            fdn_set_decay(e->fdn, e->fdn_cfg.rt60_low_s, e->fdn_cfg.rt60_high_s, e->fdn_cfg.xover_hz);
            const float* d = e->fdn_cfg.decay_dir;
            if ((d[0] != 0.f || d[1] != 0.f || d[2] != 0.f) &&
                e->fdn_cfg.decay_factor > 0.f && e->fdn_cfg.decay_factor != 1.f)
                fdn_set_decay_direction(e->fdn, d, e->fdn_cfg.decay_factor);
            fdn_set_gain(e->fdn, e->refl_wet);
            fdn_set_max_re(e->fdn, e->max_re);      /* a pre-start bwa_set_max_re reaches the FDN too */
            rt_set_bus_tap(e->rt, fdn_tap, e->fdn);
        } else set_error(e, "bwa_start: FDN reverb allocation failed (running dry)");
    }

    /* BINAURAL: pick the direct mode for this run, BEFORE the audio thread starts. Mode 2 (per-
     * voice HRTF point taps) needs the phonon fleet; without it (no SDK, monitor/fleet creation
     * failed) the render stays on the shared SH field (mode 1). Re-decided every start — a stop/
     * start cycle re-dirties the voices, so the gain vectors re-solve in the new meaning. */
    if (e->profile == BWA_PROFILE_BINAURAL) {
        int mode = 1;
#ifdef BWA_HAVE_STEAMAUDIO
        if (e->steam && steam_monitor_pervoice(e->steam)) mode = 2;
#endif
        rt_set_direct_ambi(e->rt, mode);
    }

    if (bwa_sink_start(e->sink) != 0 || (e->sink_mon && bwa_sink_start(e->sink_mon) != 0)) {
        set_error(e, "bwa_start: sink failed to start");
        engine_close_devices(e);
        return BWA_ERR_DEVICE;
    }
    e->started = 1;
    return BWA_OK;
}

bwa_result bwa_stop(bwa_engine* e) {
    if (!e) return BWA_ERR_CONFIG;
    engine_close_devices(e);                            /* joins the audio thread(s) */
    rt_reset_clock(e->rt);   /* a restart re-bases the sample clock; the old pair must not survive */
    e->started = 0;
    return BWA_OK;
}

/* ---- internal tracking (OptiTrack/NatNet). Control thread; may block (socket open / a short
 * drain when replacing a live connection) — lifecycle-class calls, not per-frame ones. ---- */
bwa_result bwa_tracker_connect(bwa_engine* e, const bwa_tracker_desc* d) {
    if (!e || !d) return BWA_ERR_CONFIG;
    clear_error(e);
    NatNetConfig nc = {
        .multicast       = (d->multicast && d->multicast[0]) ? d->multicast : "239.255.42.99",
        .server          = (d->server && d->server[0]) ? d->server : NULL,
        .local_iface     = (d->local_iface && d->local_iface[0]) ? d->local_iface : NULL,
        .data_port       = d->data_port    ? d->data_port    : 1511,
        .command_port    = d->command_port ? d->command_port : 1510,
        .rigid_body      = d->rigid_body_id,
        .rigid_body_name = (d->rigid_body_name && d->rigid_body_name[0]) ? d->rigid_body_name : NULL,
        .major = (int)d->version_major, .minor = (int)d->version_minor,
    };
    NatNet* nn = natnet_open(&nc, e->errbuf, sizeof e->errbuf);
    if (!nn) {
        set_error(e, e->errbuf[0] ? e->errbuf : "bwa_tracker_connect: NatNet open failed");
        return BWA_ERR_TRACKER;
    }
    NatNet* old = e->tracker;
    e->tracker = nn;
    rt_set_tracker(e->rt, natnet_pose(nn));   /* release-published; the audio thread reads it next block */
    if (old) {
        if (e->started) os_sleep_ms(50);      /* an in-flight block may still read the old pose slot */
        natnet_close(old);
    }
    return BWA_OK;
}

void bwa_tracker_disconnect(bwa_engine* e) {
    if (!e || !e->tracker) return;
    NatNet* old = e->tracker;
    e->tracker = NULL;
    rt_set_tracker(e->rt, NULL);              /* back to the committed/pushed pose */
    if (e->started) os_sleep_ms(50);          /* an in-flight block may still read the old pose slot */
    natnet_close(old);
}

bwa_tracker_state bwa_tracker_status(bwa_engine* e) {
    if (!e || !e->tracker) return BWA_TRACKER_DISCONNECTED;
    switch (natnet_status(e->tracker)) {
        case NN_STATUS_LIVE:    return BWA_TRACKER_LIVE;
        case NN_STATUS_NO_BODY: return BWA_TRACKER_NO_BODY;
        default:                return BWA_TRACKER_NO_DATA;
    }
}

void bwa_destroy(bwa_engine* e) {
    if (!e) return;
    bwa_tracker_disconnect(e);                          /* tracker lifetime ends with the engine */
    engine_close_devices(e);                            /* stop audio + tear down the Steam decoder */
#ifdef BWA_HAVE_STEAMAUDIO
    steam_scene_destroy(e->scene);                      /* join the occlusion sim thread before rt is freed */
#endif
    monitor_destroy(e->monitor);
    arraysim_destroy(e->asim);
    assets_destroy(e->assets);                          /* joins the loader thread before rt's tables go */
    rt_destroy(e->rt);
    free((void*)e->cfg.layout_path);                    /* owned copies from bwa_create */
    free((void*)e->cfg.hrtf_path);
    free((void*)e->cfg.device);
    free(e);
}

const char* bwa_last_error(bwa_engine* e) {
    return e ? e->last_error : NULL;
}

const char* bwa_get_audio_backend(bwa_engine* e) {
    if (!e || !e->sink) return "none";
    if (e->profile == BWA_PROFILE_CAVE_BOTH && e->sink_mon) {
        /* BOTH devices, because they are different devices now: the array's `device` no longer
         * reaches the monitor, so "which endpoint is the monitor actually on" is a question only
         * this string answers. Human-readable by contract - parse bwa_get_sink_type instead. */
        snprintf(e->backend_buf, sizeof e->backend_buf, "%s + %s (%s sim)",
                 bwa_sink_backend(e->sink), bwa_sink_backend(e->sink_mon),
                 e->steam ? "steam HRTF" : "simple-pan");
        return e->backend_buf;
    }
    if (e->profile != BWA_PROFILE_CAVE) {
        /* name the decode too: the HRTF decode falls back to the simple-pan monitor SILENTLY
         * (steam_monitor_create is non-fatal), and a by-ear report is meaningless without knowing
         * which of the two actually rendered it — and whether it was the direct render (binaural)
         * or the virtual-speaker audition (cave_sim / cave_both's tap) */
        snprintf(e->backend_buf, sizeof e->backend_buf, "%s (%s %s)", bwa_sink_backend(e->sink),
                 e->steam ? "steam HRTF" : "simple-pan",
                 e->profile == BWA_PROFILE_BINAURAL ? "direct" : "sim");
        return e->backend_buf;
    }
    return bwa_sink_backend(e->sink);   /* cave: the array device */
}

uint32_t bwa_get_version(void) { return BWA_VERSION; }

/* resolved at bwa_create (zero-defaulted desc fields resolved there) — valid from create on */
uint32_t bwa_get_sample_rate(bwa_engine* e) { return e ? e->cfg.sample_rate : 0; }
uint32_t bwa_get_block_size (bwa_engine* e) { return e ? e->cfg.block_size  : 0; }

/* The machine-readable side of bwa_get_audio_backend: once a sink is open, AUTO has resolved to
 * what actually opened; otherwise the configured policy. The sink's vtable NAMES its backend, so
 * this no longer matches the human-readable backend string by prefix - a rule that could not have
 * survived a second backend whose name starts with the same letters. */
bwa_sink_type bwa_get_sink_type(bwa_engine* e) {
    if (!e) return BWA_SINK_NULL;
    if (e->sink) return bwa_sink_type_of(e->sink);
    return e->cfg.sink;
}

/* TEST HOOKS (see sink.h; deliberately not in bw_audio.h). cave_both is the one profile with TWO
 * devices, and the public health readback reports the array's. "The monitor is actually running on
 * its own device" has no other observable: the backend string names it, but only a block count
 * proves the second callback loop is turning. */
BWA_EXPORT bwa_sink_type bwa_monitor_sink_type(bwa_engine* e) {
    return (e && e->sink_mon) ? bwa_sink_type_of(e->sink_mon) : BWA_SINK_NULL;
}

BWA_EXPORT uint64_t bwa_monitor_blocks(bwa_engine* e) {
    if (!e || !e->sink_mon) return 0;
    bwa_sink_health h;
    bwa_sink_get_health(e->sink_mon, &h);
    return h.blocks;
}

/* ---- assets ---- */

bwa_sound bwa_load_sound(bwa_engine* e, const char* path) {
    if (!e) return 0;
    clear_error(e);
    bwa_sound snd = rt_load_sound(e->rt, path, e->errbuf, sizeof e->errbuf);
    if (snd == 0) set_error(e, e->errbuf[0] ? e->errbuf : "bwa_load_sound: failed");
    return snd;
}
bwa_sound bwa_load_sound_streaming(bwa_engine* e, const char* path) {
    if (!e) return 0;
    clear_error(e);
    bwa_sound snd = rt_load_sound_streaming(e->rt, path, e->errbuf, sizeof e->errbuf);
    if (snd == 0) set_error(e, e->errbuf[0] ? e->errbuf : "bwa_load_sound_streaming: failed");
    return snd;
}

void bwa_unload_sound(bwa_engine* e, bwa_sound snd) {
    if (!e) return;
    clear_error(e);
    /* A cache-owned handle has other holders by construction: unloading it here would free the
     * buffer under them AND leave the cache pointing at a recycled slot. Refuse loudly instead of
     * corrupting the refcount - the two ownership tiers stay separable (see bw_audio.h). */
    if (assets_owns(e->assets, snd)) {
        set_error(e, "bwa_unload_sound: handle came from bwa_sound_acquire - release it with bwa_sound_release");
        return;
    }
    rt_unload_sound(e->rt, snd);          /* safe any time; retire-acked internally */
}

/* ---- shared-ownership asset cache (bw_audio.h). The whole tier is control thread: assets.c
 * allocates, does the I/O, and drives the SAME rt loaders bwa_load_* drives. ---- */

/* assets.c mirrors the flag bits rather than including the public header. This is the one place
 * both are visible, so it is where the mirror is pinned. */
_Static_assert((int)BWA_LOAD_STREAM == (int)BWA_AF_STREAM &&
               (int)BWA_LOAD_AMBIX  == (int)BWA_AF_AMBIX  &&
               (int)BWA_LOAD_FUMA   == (int)BWA_AF_FUMA,
               "bwa_load_flags and assets.h's BWA_AF_* mirror have drifted apart");

bwa_sound bwa_sound_acquire(bwa_engine* e, const char* path, uint32_t flags) {
    if (!e) return 0;
    clear_error(e);
    bwa_sound snd = assets_acquire(e->assets, path, flags, e->errbuf, sizeof e->errbuf);
    if (snd == 0) set_error(e, e->errbuf[0] ? e->errbuf : "bwa_sound_acquire: failed");
    return snd;
}

bwa_sound bwa_sound_acquire_async(bwa_engine* e, const char* path, uint32_t flags) {
    if (!e) return 0;
    clear_error(e);
    bwa_sound snd = assets_acquire_async(e->assets, path, flags, e->errbuf, sizeof e->errbuf);
    if (snd == 0) set_error(e, e->errbuf[0] ? e->errbuf : "bwa_sound_acquire_async: failed");
    return snd;
}

bwa_sound bwa_sound_find(bwa_engine* e, const char* path, uint32_t flags) {
    if (!e) return 0;
    return assets_find(e->assets, path, flags);   /* pure lookup: no error to report, 0 = not resident */
}

bool bwa_sound_is_ready(bwa_engine* e, bwa_sound snd) {
    if (!e) return false;
    clear_error(e);
    bool ready = assets_is_ready(e->assets, snd, e->errbuf, sizeof e->errbuf);
    if (!ready && e->errbuf[0]) set_error(e, e->errbuf);   /* still-decoding is not an error */
    return ready;
}

void bwa_sound_release(bwa_engine* e, bwa_sound snd) {
    if (!e) return;
    clear_error(e);
    if (!assets_release(e->assets, snd, e->errbuf, sizeof e->errbuf))
        set_error(e, e->errbuf[0] ? e->errbuf : "bwa_sound_release: failed");
}

uint64_t bwa_sound_get_frames(bwa_engine* e, bwa_sound snd) {
    return e ? rt_sound_frames(e->rt, snd) : 0;
}

uint32_t bwa_sound_get_channels(bwa_engine* e, bwa_sound snd) {
    return e ? (uint32_t)rt_sound_channels(e->rt, snd) : 0;
}

/* Engine-free device query: forwards to sink.c, which dispatches to whichever backend owns the
 * requested type (ASIO's registry list, WASAPI's endpoint enumeration). A backend this build does
 * not carry, and AUTO/NULL/MANUAL, report zero devices rather than guessing. */
uint32_t bwa_get_device_count(bwa_sink_type backend) {
    return sink_device_count(backend);
}
bool bwa_get_device_name(bwa_sink_type backend, uint32_t index, char* buf, uint32_t cap) {
    return sink_device_name(backend, index, buf, cap);
}
bool bwa_get_device_id(bwa_sink_type backend, uint32_t index, char* buf, uint32_t cap) {
    return sink_device_id(backend, index, buf, cap);
}
/* The width is all the profile contributes: the array profiles open the layout's speaker count
 * (4 at the least, so always the wide order), the headphone profiles two channels. cave_both's
 * PRIMARY device is the array's; its monitor is a second open this does not describe. */
bool bwa_device_present(bwa_profile profile, bwa_sink_type sink, const char* device) {
    const bool array = profile == BWA_PROFILE_CAVE || profile == BWA_PROFILE_CAVE_BOTH;
    return sink_device_present(sink, array ? BWA_MAX_CHANNELS : 2u, device);
}

/* Engine-free too, and for the same reason: the host clock is a property of the PROCESS, not of an
 * engine. Every backend that stamps bwa_timestamp.system_time_ns itself reads this same counter
 * (the two that take a driver-supplied stamp are on the same OS clock too: JACK's by construction,
 * ASIO's because the sink uses systemTime only when it is on QPC - see bw_audio.h),
 * so a caller can measure its own clock against it before bwa_create and reuse the offset. */
uint64_t bwa_host_time_ns(void) {
    return os_monotonic_ns();
}

/* The ASIO-only spelling, kept as a wrapper because both bindings and the calibration tools
 * call it. */
uint32_t bwa_get_asio_driver_count(void) {
    return sink_device_count(BWA_SINK_ASIO);
}
bool bwa_get_asio_driver_name(uint32_t index, char* buf, uint32_t cap) {
    return sink_device_name(BWA_SINK_ASIO, index, buf, cap);
}

bwa_sound bwa_load_ambix(bwa_engine* e, const char* path) {
    if (!e) return 0;
    clear_error(e);
    bwa_sound snd = rt_load_ambix(e->rt, path, e->errbuf, sizeof e->errbuf);
    if (snd == 0) set_error(e, e->errbuf[0] ? e->errbuf : "bwa_load_ambix: failed");
    return snd;
}

bwa_sound bwa_load_fuma(bwa_engine* e, const char* path) {
    if (!e) return 0;
    clear_error(e);
    bwa_sound snd = rt_load_fuma(e->rt, path, e->errbuf, sizeof e->errbuf);
    if (snd == 0) set_error(e, e->errbuf[0] ? e->errbuf : "bwa_load_fuma: failed");
    return snd;
}

/* ---- ambisonic beds: a bed is a voice that plays a multichannel asset; mix_bed decodes it ---- */
bwa_bed bwa_bed_create(bwa_engine* e)                                { return bwa_source_create(e); }
void  bwa_bed_play(bwa_engine* e, bwa_bed b, bwa_sound snd, bool loop) {
    if (!e) return;
    /* A still-loading async asset reports 0 channels (nothing is decoded yet), so the mono guard
     * would reject a perfectly good bed. Let it through: rt holds the play until the data lands.
     * Its acquire flags still say which kind it will be, and a mono one is refused right here. */
    if (refuse_pending_kind(e, snd, true,
            "bwa_bed_play: this async asset was acquired as mono - acquire it with BWA_LOAD_AMBIX or BWA_LOAD_FUMA"))
        return;
    if (rt_sound_channels(e->rt, snd) <= 1 && !rt_sound_pending(e->rt, snd)) {
        set_error(e, "bwa_bed_play: asset is mono - load it with bwa_load_ambix (a 4/9/16-ch AmbiX file)");
        return;
    }
    if (refuse_push_play(e, b, "bwa_bed_play: push source (bwa_source_create_push) - feed it with bwa_source_push"))
        return;
    rt_bed_play(e->rt, b, snd, loop);               /* direct: bypass bwa_source_play's mono-only guard.
                                                     * The bed-kind entry point, so a HELD play carries
                                                     * the kind into rt_sound_publish's re-check. */
    warn_bed_decoder(e, snd);
}
/* The two scheduled/region play forms. They repeat bwa_bed_play's kind guards rather than call it,
 * because the guard is what makes the prefix mean anything: routing them through bwa_source_play_at
 * would reject the multichannel asset a bed exists to play. Each names ITSELF in its error, so a
 * caller reading bwa_last_error learns which call it made. */
void  bwa_bed_play_at(bwa_engine* e, bwa_bed b, bwa_sound snd, bool loop, uint64_t start_sample) {
    if (!e) return;
    if (refuse_pending_kind(e, snd, true,
            "bwa_bed_play_at: this async asset was acquired as mono - acquire it with BWA_LOAD_AMBIX or BWA_LOAD_FUMA"))
        return;
    if (rt_sound_channels(e->rt, snd) <= 1 && !rt_sound_pending(e->rt, snd)) {
        set_error(e, "bwa_bed_play_at: asset is mono - load it with bwa_load_ambix (a 4/9/16-ch AmbiX file)");
        return;
    }
    if (refuse_push_play(e, b, "bwa_bed_play_at: push source (bwa_source_create_push) - feed it with bwa_source_push"))
        return;
    rt_bed_play_at(e->rt, b, snd, loop, start_sample); warn_bed_decoder(e, snd);
}
void  bwa_bed_play_loop(bwa_engine* e, bwa_bed b, bwa_sound snd, uint64_t loop_beg, uint64_t loop_end) {
    if (!e) return;
    if (refuse_pending_kind(e, snd, true,
            "bwa_bed_play_loop: this async asset was acquired as mono - acquire it with BWA_LOAD_AMBIX or BWA_LOAD_FUMA"))
        return;
    if (rt_sound_channels(e->rt, snd) <= 1 && !rt_sound_pending(e->rt, snd)) {
        set_error(e, "bwa_bed_play_loop: asset is mono - load it with bwa_load_ambix (a 4/9/16-ch AmbiX file)");
        return;
    }
    if (refuse_push_play(e, b, "bwa_bed_play_loop: push source (bwa_source_create_push) - feed it with bwa_source_push"))
        return;
    rt_bed_play_loop(e->rt, b, snd, loop_beg, loop_end); warn_bed_decoder(e, snd);
}
void  bwa_bed_set_gain(bwa_engine* e, bwa_bed b, float linear)       { bwa_source_set_gain(e, b, linear); }
void  bwa_bed_stop(bwa_engine* e, bwa_bed b)                         { bwa_source_stop(e, b); }
void  bwa_bed_destroy(bwa_engine* e, bwa_bed b)                      { bwa_source_destroy(e, b); }
/* the rest of the facade: same voice machinery, bed-named (see bw_audio.h — a bed IS a voice) */
void  bwa_bed_stop_at(bwa_engine* e, bwa_bed b, uint64_t stop_sample) { bwa_source_stop_at(e, b, stop_sample); }
void  bwa_bed_set_onset_ramp(bwa_engine* e, bwa_bed b, bool on)      { bwa_source_set_onset_ramp(e, b, on); }
void  bwa_bed_fade_to (bwa_engine* e, bwa_bed b, float gain, float seconds) { bwa_source_fade_to(e, b, gain, seconds); }
void  bwa_bed_fade_out(bwa_engine* e, bwa_bed b, float seconds)      { bwa_source_fade_out(e, b, seconds); }
void  bwa_bed_set_paused(bwa_engine* e, bwa_bed b, bool paused)      { bwa_source_set_paused(e, b, paused); }
void  bwa_bed_seek(bwa_engine* e, bwa_bed b, uint64_t frame)         { bwa_source_seek(e, b, frame); }
/* Alias of bwa_source_set_region, but it re-states the guard so bwa_last_error names the call the
 * caller actually made. A facade whose whole point is that bed code never mixes prefixes must not
 * answer a bed mistake with a bwa_source_* message. */
void  bwa_bed_set_region(bwa_engine* e, bwa_bed b, uint64_t start_frame, uint64_t end_frame) {
    if (!e) return;
    if (end_frame != 0 && end_frame <= start_frame) {
        set_error(e, "bwa_bed_set_region: end_frame must be 0 (the asset end) or greater than start_frame");
        return;
    }
    rt_source_set_region(e->rt, b, start_frame, end_frame);
}
void  bwa_bed_set_priority(bwa_engine* e, bwa_bed b, int priority)   { bwa_source_set_priority(e, b, priority); }
void  bwa_bed_set_group(bwa_engine* e, bwa_bed b, uint32_t group)    { bwa_source_set_group(e, b, group); }
bool  bwa_bed_is_playing(bwa_engine* e, bwa_bed b)                   { return bwa_source_is_playing(e, b); }
uint64_t bwa_bed_get_playhead_frames(bwa_engine* e, bwa_bed b)              { return bwa_source_get_playhead_frames(e, b); }

/* ---- sources (forward to the rt core) ---- */

/* The desc shadow's slot for `s`, or NULL when `s` does not own it. The handle compare IS the
 * generation gate (handles are index | gen << 16), so a stale handle can neither read another
 * source's configuration nor scribble on it. */
static bwa_source_desc* src_desc_slot(bwa_engine* e, bwa_source s) {
    if (!e || s == 0) return NULL;
    uint16_t idx = (uint16_t)(s & 0xFFFFu);
    if (idx >= BWA_VOICE_SLOTS || e->src_desc_h[idx] != s) return NULL;
    return &e->src_desc[idx];
}

/* Claim the slot for a freshly created source and seed every control-side per-source cache with the
 * engine's own defaults. A slot is RECYCLED, so anything left here would otherwise be inherited by
 * the next occupant — rt memsets its Voice on CMD_SRC_CREATE for exactly this reason, and the caches
 * up here have to agree with it or the readback lies. */
static void src_desc_reset(bwa_engine* e, bwa_source s) {
    uint16_t idx = (uint16_t)(s & 0xFFFFu);
    if (!e || s == 0 || idx >= BWA_VOICE_SLOTS) return;
    e->src_desc_h[idx] = s;
    bwa_source_preset(BWA_SRC_DEFAULT, &e->src_desc[idx]);
    e->src_pos[idx][0] = e->src_pos[idx][1] = e->src_pos[idx][2] = 0.f;
    e->src_fwd[idx][0] = 0.f; e->src_fwd[idx][1] = 0.f; e->src_fwd[idx][2] = 1.f;  /* room ahead */
    e->src_dirw[idx] = 0.f; e->src_dirp[idx] = 1.f;                                /* omni, matching rt */
}

bwa_source bwa_source_create(bwa_engine* e) {
    if (!e) return 0;
    bwa_source s = rt_source_create(e->rt);
    src_desc_reset(e, s);
    return s;
}
/* procedural (push) sources: the voice plays caller-pushed PCM (see bw_audio.h) */
bwa_source bwa_source_create_push(bwa_engine* e) {
    if (!e) return 0;
    clear_error(e);
    bwa_source s = rt_source_create_stream(e->rt, e->errbuf, sizeof e->errbuf);
    if (s == 0) set_error(e, e->errbuf[0] ? e->errbuf : "bwa_source_create_push: failed");
    src_desc_reset(e, s);
    return s;
}
uint32_t bwa_source_push(bwa_engine* e, bwa_source s, const float* frames, uint32_t n) {
    if (!e || !push_guard(e, s, "bwa_source_push: not a push source (create it with bwa_source_create_push)")) return 0;
    return rt_source_push(e->rt, s, frames, n);
}
uint32_t bwa_source_push_space(bwa_engine* e, bwa_source s) {
    if (!e || !push_guard(e, s, "bwa_source_push_space: not a push source (create it with bwa_source_create_push)")) return 0;
    return rt_source_push_space(e->rt, s);
}
void bwa_source_push_end(bwa_engine* e, bwa_source s) {
    if (e && push_guard(e, s, "bwa_source_push_end: not a push source (create it with bwa_source_create_push)"))
        rt_source_push_end(e->rt, s);
}
void bwa_source_set_priority(bwa_engine* e, bwa_source s, int priority) {
    if (!e) return;
    rt_source_set_priority(e->rt, s, priority);
    bwa_source_desc* d = src_desc_slot(e, s);
    if (d) d->priority = priority < 0 ? 0 : (priority > 255 ? 255 : priority);   /* rt's own clamp */
}
void bwa_source_destroy(bwa_engine* e, bwa_source s) {
    if (!e) return;
    { uint16_t idx = (uint16_t)(s & 0xFFFFu);   /* release the shadow slot with the handle */
      if (idx < BWA_VOICE_SLOTS && e->src_desc_h[idx] == s) e->src_desc_h[idx] = 0; }
#ifdef BWA_HAVE_STEAMAUDIO
    /* clear ALL scene features (occlusion + directivity) so the sim tears down this source's
     * IPLSource and stops simulating the slot (else it leaks + a recycled slot inherits stale state). */
    if (e->scene) steam_scene_source_gone(e->scene, s);
    if (e->path)  steam_path_source_gone(e->path, s);   /* reclaim the slot (the sim thread releases the IPLSource) */
#endif
    rt_source_destroy(e->rt, s);
}
void bwa_source_set_pos(bwa_engine* e, bwa_source s, float x, float y, float z) {
    if (!e) return;
    /* Validate once at the ABI boundary: rt rejects non-finite internally, but the sims
     * (steam_scene/steam_path) were fed the raw coordinates and have no guard of their own. Bounded,
     * not merely finite: an absurd coordinate overflows the sims exactly as it does the panner. */
    const float p3[3] = { x, y, z };
    if (!bwa_finite3_bounded(p3, BWA_MAX_COORD)) return;
    rt_source_set_pos(e->rt, s, x, y, z);
    uint16_t idx = (uint16_t)(s & 0xFFFFu);
    if (idx < BWA_VOICE_SLOTS) { e->src_pos[idx][0]=x; e->src_pos[idx][1]=y; e->src_pos[idx][2]=z; }  /* so set_pathing has the pos */
#ifdef BWA_HAVE_STEAMAUDIO
    if (e->scene) steam_scene_set_pos(e->scene, s, x, y, z);   /* keep the occlusion sim in sync */
    if (e->path)  steam_path_set_pos(e->path, s, x, y, z);     /* keep the pathing sim in sync */
#endif
}
void bwa_source_set_gain(bwa_engine* e, bwa_source s, float linear) {
    if (!e) return;
    rt_source_set_gain(e->rt, s, linear);
    bwa_source_desc* d = src_desc_slot(e, s);
    /* mirror rt's guard exactly: it REJECTS a non-finite/negative gain, so the shadow must keep the
     * old value there too or the readback reports a setting the engine never took */
    if (d && isfinite(linear) && linear >= 0.f) d->gain = linear > BWA_MAX_GAIN ? BWA_MAX_GAIN : linear;
}
void bwa_source_play(bwa_engine* e, bwa_source s, bwa_sound snd, bool loop) {
    if (!e) return;
    if (rt_sound_channels(e->rt, snd) > 1) {        /* a multichannel asset is a bed, not a point source */
        set_error(e, "bwa_source_play: asset is multichannel - use bwa_bed_play (or bwa_load_sound for a point source)");
        return;
    }
    if (refuse_pending_kind(e, snd, false,          /* not decoded yet, but acquired as a bed */
            "bwa_source_play: this async asset was acquired as an ambisonic bed - use bwa_bed_play"))
        return;
    if (refuse_push_play(e, s, "bwa_source_play: push source (bwa_source_create_push) - feed it with bwa_source_push"))
        return;
    rt_source_play(e->rt, s, snd, loop);
}
void bwa_source_play_at(bwa_engine* e, bwa_source s, bwa_sound snd, bool loop, uint64_t start_sample) {
    if (!e) return;
    if (rt_sound_channels(e->rt, snd) > 1) {
        set_error(e, "bwa_source_play_at: asset is multichannel - use a point source");
        return;
    }
    if (refuse_pending_kind(e, snd, false,
            "bwa_source_play_at: this async asset was acquired as an ambisonic bed - use bwa_bed_play"))
        return;
    if (refuse_push_play(e, s, "bwa_source_play_at: push source (bwa_source_create_push) - feed it with bwa_source_push"))
        return;
    rt_source_play_at(e->rt, s, snd, loop, start_sample);
}
void bwa_source_play_loop(bwa_engine* e, bwa_source s, bwa_sound snd, uint64_t loop_beg, uint64_t loop_end) {
    if (!e) return;
    if (rt_sound_channels(e->rt, snd) > 1) {
        set_error(e, "bwa_source_play_loop: asset is multichannel - use bwa_bed_play (or bwa_load_sound for a point source)");
        return;
    }
    if (refuse_pending_kind(e, snd, false,
            "bwa_source_play_loop: this async asset was acquired as an ambisonic bed - use bwa_bed_play"))
        return;
    if (refuse_push_play(e, s, "bwa_source_play_loop: push source (bwa_source_create_push) - feed it with bwa_source_push"))
        return;
    rt_source_play_loop(e->rt, s, snd, loop_beg, loop_end);
}
uint64_t bwa_get_dsp_time_frames(bwa_engine* e)                                     { return e ? rt_dsp_time(e->rt) : 0; }
bool bwa_get_clock(bwa_engine* e, uint64_t* dsp_sample, uint64_t* host_time_ns) { return e ? rt_get_clock(e->rt, dsp_sample, host_time_ns) : false; }
bool bwa_get_clock_model(bwa_engine* e, bwa_clock_model* out) {
    RtClockFit f;
    if (!e || !out || !rt_get_clock_model(e->rt, &f)) return false;
    out->ppm = f.ppm; out->ppm_sigma = f.ppm_sigma; out->rate_hz = f.rate_hz;
    out->span_s = f.span_s; out->jitter_ns = f.jitter_ns; out->stamps = f.stamps;
    return true;
}
uint32_t bwa_get_output_latency_frames(bwa_engine* e)                               { return e ? bwa_sink_output_latency(e->sink) : 0; }

bool bwa_get_health(bwa_engine* e, bwa_health* out) {
    if (!out) return false;
    memset(out, 0, sizeof *out);
    if (!e) return false;

    bwa_sink_health h;
    bwa_sink_get_health(e->sink, &h);            /* zeroed + measured=false when there is no sink */
    out->blocks         = h.blocks;
    out->xruns          = h.dropouts;
    out->dropped_frames = h.dropped_frames;
    out->driver_resyncs = h.driver_resyncs;
    out->late_blocks    = h.late_blocks;
    /* The stream ring is the engine's, not the device's — it starves under ANY sink, so it is
     * reported whether or not the device could be measured. */
    out->stream_starves = rt_stream_starves(e->rt);
    /* WINDOWED, not since start (sink.h, SinkPeakWindow): the first blocks and any one early stall
     * used to pin this for the whole session, which made it useless as a live reading. */
    out->peak_load      = h.period_ns ? (float)((double)h.render_ns_peak / (double)h.period_ns) : 0.f;
    /* Reported whether or not the device could be measured: "the device went away" is a fact the
     * sink observed, not an inference from a position it may never have been given. */
    out->device_lost    = h.device_lost;
    /* The static room_eq state is the render's, not the device's: reported under any sink. */
    uint64_t byp = 0;
    rt_room_eq_state(e->rt, &out->room_eq_bypassed, &byp);
    out->room_eq_bypasses = byp - e->rq_bypasses_base;
    /* a warning, not a state: nothing bypasses this filter, and BINAURAL never applies it */
    if (e->profile != BWA_PROFILE_BINAURAL && e->layout.eq_source == LAYOUT_EQ_ROOM)
        for (uint32_t i = 0; i < e->layout.count; ++i)
            if (e->layout.speakers[i].eq_len) { out->eq_room_measured = 1; break; }
    return h.measured;
}

uint64_t bwa_get_xruns(bwa_engine* e) {
    bwa_health h;
    bwa_get_health(e, &h);                       /* false (unmeasurable) leaves h zeroed: 0 xruns */
    return h.xruns;
}
void bwa_source_stop(bwa_engine* e, bwa_source s)                           { if (e) rt_source_stop(e->rt, s); }
void bwa_source_stop_at(bwa_engine* e, bwa_source s, uint64_t stop_sample)  { if (e) rt_source_stop_at(e->rt, s, stop_sample); }
void bwa_source_queue(bwa_engine* e, bwa_source s, bwa_sound snd, bool loop) {
    if (!e) return;
    if (rt_sound_channels(e->rt, snd) != 1 || rt_sound_is_stream(e->rt, snd)) {   /* in-memory mono only */
        set_error(e, rt_sound_pending(e->rt, snd)
                     ? "bwa_source_queue: asset is still loading (bwa_sound_acquire_async) - a queue entry resolves at bind time; check bwa_sound_is_ready"
                     : "bwa_source_queue: asset must be an in-memory mono sound (not a bed/stream/invalid)");
        return;
    }
    if (refuse_push_play(e, s, "bwa_source_queue: push source (bwa_source_create_push) - feed it with bwa_source_push"))
        return;
    rt_source_queue(e->rt, s, snd, loop);
}
void bwa_source_clear_queue(bwa_engine* e, bwa_source s)                    { if (e) rt_source_clear_queue(e->rt, s); }
void bwa_source_set_paused(bwa_engine* e, bwa_source s, bool paused)        { if (e) rt_source_set_paused(e->rt, s, paused); }
void bwa_source_seek(bwa_engine* e, bwa_source s, uint64_t frame)           { if (e) rt_source_seek(e->rt, s, frame); }
void bwa_source_set_region(bwa_engine* e, bwa_source s, uint64_t start_frame, uint64_t end_frame) {
    if (!e) return;
    if (end_frame != 0 && end_frame <= start_frame) {   /* rt refuses it too; report the reason here */
        set_error(e, "bwa_source_set_region: end_frame must be 0 (the asset end) or greater than start_frame");
        return;
    }
    rt_source_set_region(e->rt, s, start_frame, end_frame);
}
/* DIRECT output-channel route: the psychophysics ground-truth condition (one real speaker, no
 * spatial processing), NOT bwa_set_test_signal - that one injects a built-in tone after the align
 * stage, this one replaces the voice's panner solve with a one-hot vector, so it plays real content
 * and stays on the same output stage and the same ramps as the phantom it is A/B'd against. */
void bwa_source_set_channel(bwa_engine* e, bwa_source s, int32_t channel) {
    if (!e) return;
    /* BWA_CHANNEL_AUTO is the ONE negative that means anything. Folding every other negative into
     * it (the guard used to test only the upper bound) makes a bad index look like it was taken:
     * the source keeps panning, nothing is reported, and the caller reads a phantom as a
     * single-speaker reference. Refuse it exactly as a too-large index is refused. */
    if (channel != BWA_CHANNEL_AUTO && (channel < 0 || channel >= (int32_t)e->layout.count)) {
        set_error(e, "bwa_source_set_channel: channel out of range (0 .. bwa_get_channel_count()-1, "
                     "or BWA_CHANNEL_AUTO to restore spatial panning)");
        return;
    }
    rt_source_set_channel(e->rt, s, (int)channel);
}
/* The per-source onset envelope; off = verbatim playback (see bw_audio.h). */
void bwa_source_set_onset_ramp(bwa_engine* e, bwa_source s, bool on) {
    if (e) rt_source_set_onset_ramp(e->rt, s, on);
}
bool bwa_source_is_playing(bwa_engine* e, bwa_source s)                     { return e ? rt_source_is_playing(e->rt, s) : false; }
uint64_t bwa_source_get_playhead_frames(bwa_engine* e, bwa_source s)               { return e ? rt_source_get_position(e->rt, s) : 0; }
void bwa_set_test_signal(bwa_engine* e, uint32_t channel, bwa_test_kind kind, float gain) { if (e) rt_test_signal(e->rt, channel, (uint8_t)kind, gain); }


void bwa_set_panner(bwa_engine* e, bwa_panner panner) { if (e) { e->cur.panner = panner; rt_set_panner(e->rt, (int)panner); } }
void bwa_set_dual_band(bwa_engine* e, bool on)       { if (e) { e->cur.dual_band = on; rt_set_dual_band(e->rt, on); } }
void bwa_set_dual_band_cap(bwa_engine* e, bool on)   { if (e) { e->cur.dual_band_cap = on; rt_set_cap(e->rt, on); } }
void bwa_set_max_re(bwa_engine* e, bool on) {
    if (!e) return;
    e->cur.max_re = on;
    e->max_re = on ? 1 : 0;                          /* staged for the FDN bwa_start may still create */
    rt_set_max_re(e->rt, e->max_re);
    if (e->fdn) fdn_set_max_re(e->fdn, e->max_re);   /* live: the FDN crossfades its render pair */
}
void bwa_set_max_re_split(bwa_engine* e, bool on)     { if (e) { e->cur.max_re_split = on; rt_set_max_re_split(e->rt, on); } }
void bwa_set_spread_mode(bwa_engine* e, bwa_spread_mode mode) { if (e) { e->cur.spread_mode = mode; rt_set_spread_mode(e->rt, (int)mode); } }
void bwa_set_tracked_room_eq(bwa_engine* e, bool on)  { if (e) { e->cur.tracked_room_eq = on; rt_set_room_eq_dyn(e->rt, on); } }
void bwa_set_tracked_directivity(bwa_engine* e, bool on) { if (e) { e->cur.tracked_directivity = on; rt_set_tracked_directivity(e->rt, on); } }
void bwa_set_tracked_align(bwa_engine* e, bool on) {
    if (e) { e->cur.tracked_align = on; rt_set_tracked_align(e->rt, on); }
}
void bwa_set_tracked_align_guards(bwa_engine* e, float dead_zone_m, float slew_frames_per_s) {
    if (e) { e->cur.align_dead_zone_m = dead_zone_m; e->cur.align_slew_frames_per_s = slew_frames_per_s;
             rt_set_tracked_align_guards(e->rt, dead_zone_m, slew_frames_per_s); }
}
void bwa_set_decorrelation(bwa_engine* e, bool on)    { if (e) { e->cur.decorrelation = on; rt_set_decorrelation(e->rt, on); } }

/* ---- situation tuning (bwa_setup / bwa_tuning; see the header for the design and the evidence) ----
 *
 * Everything a preset asserts is one of three things and the header labels which: MEASURED (a sweep
 * in docs/validation.md or the offline bed metric), design INTENT (the docs argue for it but no
 * hardware has), or LEFT AT THE ENGINE DEFAULT because it is still a rig-day question. Values that
 * would be guesses are deliberately not guessed - a preset that launders opinion as a recommendation
 * is worse than no preset, in an install whose whole purpose is measuring which settings are right.
 *
 * Today SEATED and ROAMING differ in exactly three fields. That is not an oversight, it is what the
 * evidence currently supports; the gap should widen after the rig day. */
void bwa_tuning_preset(bwa_setup setup, bwa_tuning* out) {
    if (!out) return;
    memset(out, 0, sizeof *out);
    out->struct_size = (uint32_t)sizeof(bwa_tuning);

    /* shared across setups: measured, or left at the engine default on purpose */
    out->panner          = BWA_PAN_DBAP;
    out->spcap_focus     = 0.f;              /* the array-derived default */
    out->spcap_density   = 0.f;
    out->spread_mode     = BWA_SPREAD_LOBE;  /* measured: sharpest of the three */
    out->decorrelation   = false;            /* measured: worse on both axes at the sweet spot */
    out->near_spread     = 0.f;              /* measured mixed; an install-specific radius anyway */
    out->hole_spread     = 0.f;              /* measured cost, benefit invisible to the estimators */
    out->max_re          = true;             /* measured: won every axis in the offline bed sweep */
    out->max_re_split    = false;            /* no evidence either way */
    out->bed_renderer    = BWA_BED_MATRIX;   /* parametric's claim needs a walking listener */
    out->tracked_room_eq = true;             /* no-op without a room_eq_grid; harmless when absent */
    out->tracked_directivity = true;         /* no-op without a directivity model; harmless when absent */
    out->tracked_align   = false;            /* needs a CALIBRATED layout; measures worse without one */
    out->align_dead_zone_m       = 0.f;      /* 0 = the built-in guards */
    out->align_slew_frames_per_s = 0.f;

    /* the three that actually depend on the situation */
    if (setup == BWA_SETUP_SEATED) {
        out->panner        = BWA_PAN_SPCAP;  /* the recommended panner; a seat is its easy case */
        out->dual_band     = true;           /* sweet-spot dependent, which a seat satisfies */
        out->dual_band_cap = true;           /* its stated target case; UNMEASURED on hardware */
    } else {                                 /* ROAMING, and DEFAULT resolves here */
        out->panner        = BWA_PAN_DBAP;   /* the engine default; SPCAP is now recommended here too
                                              * (docs/spatialization.md), the preset has not moved */
        out->dual_band     = false;          /* sweet-spot dependent, which roaming does not satisfy */
        out->dual_band_cap = false;          /* inert without dual_band anyway */
    }
}

/* The readback half of bwa_apply_tuning: whatever the individual setters and apply_tuning have left
 * the engine at. Not "getters for the A/B knobs" one at a time, which the engine deliberately does
 * not have; this is one struct the ABI already defines, and it exists because both bindings were
 * hand-mirroring its fields to stop their inspectors lying about live state. */
bool bwa_get_tuning(bwa_engine* e, bwa_tuning* out) {
    if (!e || !out) return false;
    *out = e->cur;
    /* Report what the engine will RENDER, not what the caller asked for. rt clamps or rejects several
     * of these (guards to [0, 0.5] m and [0, 4096] frames/s, near-spread and hole-spread to their own
     * ranges, an out-of-range panner or spread mode to 0), and a readback whose whole job is to stop
     * an inspector lying about live state must not itself report the unsanitized value. */
    {
        int pan = 0, spm = 0;
        rt_get_tuning_sanitized(e->rt, &pan, &spm, &out->near_spread, &out->hole_spread,
                                &out->align_dead_zone_m, &out->align_slew_frames_per_s);
        rt_get_spcap_sanitized(e->rt, &out->spcap_focus, &out->spcap_density);
        out->panner = (bwa_panner)pan;
        out->spread_mode = (bwa_spread_mode)spm;
    }
    out->struct_size = (uint32_t)sizeof(bwa_tuning);
    return true;
}

uint32_t bwa_poll_ended(bwa_engine* e, bwa_source* out, uint32_t cap, uint64_t* dropped_out) {
    if (!e) { if (dropped_out) *dropped_out = 0; return 0; }
    return rt_poll_ended(e->rt, out, cap, dropped_out);
}

uint32_t bwa_poll_looped(bwa_engine* e, bwa_source* out, uint32_t cap, uint64_t* dropped_out) {
    if (!e) { if (dropped_out) *dropped_out = 0; return 0; }
    return rt_poll_looped(e->rt, out, cap, dropped_out);
}

bool bwa_apply_tuning(bwa_engine* e, const bwa_tuning* t) {
    if (!e) return false;
    if (!t || t->struct_size != (uint32_t)sizeof(bwa_tuning)) {
        set_error(e, "bwa_apply_tuning: NULL or wrong-sized bwa_tuning. This struct's zero is NOT its "
                     "default (a zero-filled one forces max-rE off), so start from bwa_tuning_preset "
                     "and edit what you disagree with.");
        return false;
    }
    bwa_set_panner(e, t->panner);
    bwa_set_spcap_focus(e, t->spcap_focus, t->spcap_density);
    bwa_set_dual_band(e, t->dual_band);
    bwa_set_dual_band_cap(e, t->dual_band_cap);
    bwa_set_spread_mode(e, t->spread_mode);
    bwa_set_decorrelation(e, t->decorrelation);
    bwa_set_near_spread(e, t->near_spread);
    bwa_set_hole_spread(e, t->hole_spread);
    bwa_set_max_re(e, t->max_re);
    bwa_set_max_re_split(e, t->max_re_split);
    bwa_set_bed_renderer(e, t->bed_renderer);
    bwa_set_tracked_room_eq(e, t->tracked_room_eq);
    bwa_set_tracked_directivity(e, t->tracked_directivity);
    /* guards before the enable, so turning it on never runs a block at stale guards */
    bwa_set_tracked_align_guards(e, t->align_dead_zone_m, t->align_slew_frames_per_s);
    bwa_set_tracked_align(e, t->tracked_align);
    return true;
}
void bwa_set_bed_renderer(bwa_engine* e, bwa_bed_renderer r) { if (e) { e->cur.bed_renderer = r; rt_set_bed_renderer(e->rt, (int)r); } }
void bwa_set_pose_prediction(bwa_engine* e, float lead_s) { if (e) rt_set_pose_prediction(e->rt, lead_s); }
void bwa_set_near_spread(bwa_engine* e, float radius_m)    { if (e) { e->cur.near_spread = radius_m; rt_set_near_spread(e->rt, radius_m); } }
void bwa_set_hole_spread(bwa_engine* e, float strength)    { if (e) { e->cur.hole_spread = strength; rt_set_hole_spread(e->rt, strength); } }
void bwa_set_spcap_focus(bwa_engine* e, float focus, float density) { if (e) { e->cur.spcap_focus = focus; e->cur.spcap_density = density; rt_set_spcap_focus(e->rt, focus, density); } }
/* Not in bwa_tuning on purpose: a by-ear trial knob, so a preset applied mid-trial leaves it alone. */
void bwa_set_dbap_direction_exponent(bwa_engine* e, float p) { if (e) rt_set_dbap_direction_exponent(e->rt, p); }
void bwa_set_extra_listeners(bwa_engine* e, const float* xyz, uint32_t count) { if (e) rt_set_extra_listeners(e->rt, xyz, count); }
void bwa_source_set_loudness_comp(bwa_engine* e, bwa_source s, bool on) {
    if (!e) return;
    rt_source_set_loudness_comp(e->rt, s, on);
    bwa_source_desc* d = src_desc_slot(e, s); if (d) d->loudness_comp = on;
}
void bwa_source_set_proximity(bwa_engine* e, bwa_source s, bool on) {
    if (!e) return;
    rt_source_set_proximity(e->rt, s, on);
    bwa_source_desc* d = src_desc_slot(e, s); if (d) d->proximity = on;
}
void bwa_set_speed_of_sound(bwa_engine* e, float mps) { if (e) rt_set_speed_of_sound(e->rt, mps); }
void bwa_source_set_size(bwa_engine* e, bwa_source s, float radius_m) {
    if (!e) return;
    rt_source_set_size(e->rt, s, radius_m);
    bwa_source_desc* d = src_desc_slot(e, s);
    if (d && isfinite(radius_m)) d->size_m = radius_m < 0.f ? 0.f : radius_m;   /* rt's clamp */
}

void     bwa_set_master_gain(bwa_engine* e, float linear)  { if (e) rt_set_master_gain(e->rt, linear); }
void     bwa_set_paused(bwa_engine* e, bool paused)        { if (e) rt_set_all_paused(e->rt, paused); }
uint32_t bwa_get_active_voices(bwa_engine* e)              { return e ? rt_active_voices(e->rt) : 0; }
uint32_t bwa_get_channel_count(bwa_engine* e)                  { return e ? e->layout.count : 0; }
void bwa_set_output_capture(bwa_engine* e, bwa_output_fn cb, void* user) {
    if (!e) return;
    e->capture_user = user;      /* publish user BEFORE cb: the audio thread gates on cb (x64 store order + */
    e->capture_cb   = cb;        /* volatile), so a non-NULL cb is never seen with a stale/mismatched user */
}
const float* bwa_render_block(bwa_engine* e, uint32_t* channels, uint32_t* nframes) {
    if (!e) return NULL;
    if (!e->started) { set_error(e, "bwa_render_block: engine not started"); return NULL; }
    const float* out = bwa_sink_render_block(e->sink, channels, nframes);   /* NULL unless a MANUAL sink */
    if (!out) set_error(e, "bwa_render_block: requires bwa_desc.sink = BWA_SINK_MANUAL");
    return out;
}
/* fade_to is a gain SETTING spread over time, so the desc shadow takes its target (a round-trip
 * once the fade lands is then exact). fade_out is a STOP, not a gain setting — it must not rewrite
 * the source's configured level to 0, or replaying it later would come back silent. */
void bwa_source_fade_to (bwa_engine* e, bwa_source s, float gain, float seconds) {
    if (!e) return;
    rt_source_fade_to(e->rt, s, gain, seconds, false);
    bwa_source_desc* d = src_desc_slot(e, s);
    if (d) { float g = (!isfinite(gain) || gain < 0.f) ? 0.f : gain;   /* rt's own cleanse */
             d->gain = g > BWA_MAX_GAIN ? BWA_MAX_GAIN : g; }
}
void bwa_source_fade_out(bwa_engine* e, bwa_source s, float seconds)             { if (e) rt_source_fade_to(e->rt, s, 0.f, seconds, true); }
void bwa_source_set_group(bwa_engine* e, bwa_source s, uint32_t group) {
    if (!e) return;
    rt_source_set_group(e->rt, s, group);
    bwa_source_desc* d = src_desc_slot(e, s);
    if (d) d->group = group < BWA_GROUPS ? group : 0;                  /* rt's own fallback */
}
void bwa_group_set_gain  (bwa_engine* e, uint32_t group, float linear){ if (e) rt_group_set_gain(e->rt, group, linear); }
void bwa_group_set_paused(bwa_engine* e, uint32_t group, bool paused) { if (e) rt_group_set_paused(e->rt, group, paused); }
/* Scene transition: stop a whole category, or everything. One ring command each, and the audio
 * thread stops each member on rt_source_stop's click-free path (see bw_audio.h). */
void bwa_group_stop      (bwa_engine* e, uint32_t group)              { if (e) rt_group_stop(e->rt, group); }
void bwa_stop_all        (bwa_engine* e)                              { if (e) rt_stop_all(e->rt); }
void bwa_source_set_pitch(bwa_engine* e, bwa_source s, float rate) {
    if (!e) return;
    rt_source_set_pitch(e->rt, s, rate);
    bwa_source_desc* d = src_desc_slot(e, s);
    if (d && isfinite(rate)) d->pitch = rate < 0.25f ? 0.25f : (rate > 4.f ? 4.f : rate);  /* rt's clamp */
}
void bwa_bed_set_orientation(bwa_engine* e, bwa_bed b, float yaw_rad, float pitch_rad, float roll_rad) {
    if (e) rt_bed_set_orientation(e->rt, b, yaw_rad, pitch_rad, roll_rad);
}

/* Manual occlusion: the same handle-gated, audio-thread-ramped publish path the Steam sim uses
 * (rt_set_occlusion / rt_set_occlusion_eq), driven from the control thread. Do not drive a source
 * from BOTH this and the sim (bwa_source_set_occlusion) — the sim republishes every tick and wins. */
void bwa_source_set_occlusion_manual(bwa_engine* e, bwa_source s, float level, const float bands[3]) {
    if (!e) return;
    if (!(level > 0.f)) level = 0.f; else if (level > 1.f) level = 1.f;   /* NaN-safe: a NaN here
                                                                          * reaches the mixer gain */
    if (bands) {
        float b[3];
        for (int i = 0; i < 3; ++i) b[i] = !(bands[i] > 0.f) ? 0.f : (bands[i] > 1.f ? 1.f : bands[i]);
        rt_set_occlusion_eq(e->rt, s, level, b);
    } else {
        rt_set_occlusion(e->rt, s, level);
    }
}
void bwa_set_limiter(bwa_engine* e, bool on)         { if (e) rt_set_limiter(e->rt, on); }
void bwa_set_limiter_ceiling(bwa_engine* e, float linear) {
    if (!e) return;
    if (!(linear > 0.f)) return;     /* contract is (0..1]; non-positive/NaN ignored (0 would mute the output) */
    if (linear > 1.f) linear = 1.f;  /* the ceiling is a maximum, never a boost */
    rt_set_limiter_ceiling(e->rt, linear);
}

/* publish the back design slot, then wait (bounded) for the audio thread's adoption ack so the
 * next load can't rewrite a slot the renderer is still reading. No renderer = no reader: skip the
 * wait when stopped, and on the MANUAL sink (its "audio thread" is the caller — the same thread
 * as this one, so waiting would only burn the timeout; single-threaded means no race either). */
static void hpeq_publish(bwa_engine* e, int32_t idx) {
    atomic_store_explicit(&e->hpeq_idx, idx, memory_order_relaxed);
    /* RELEASE on the generation bump, so the audio thread's acquire of it also acquires the index
     * (and the parsed design behind it). Publish idx BEFORE gen — see engine_hpeq. */
    const int32_t gen = atomic_fetch_add_explicit(&e->hpeq_gen, 1, memory_order_release) + 1;
    if (!e->started || e->profile == BWA_PROFILE_CAVE ||     /* cave: no headphone render, no ack */
        bwa_get_sink_type(e) == BWA_SINK_MANUAL) return;
    for (int tries = 0; tries < 100 &&
         atomic_load_explicit(&e->hpeq_ack, memory_order_acquire) != gen; ++tries) os_sleep_ms(1);
}

bwa_result bwa_load_headphone_eq(bwa_engine* e, const char* path) {
    if (!e) return BWA_ERR_CONFIG;
    clear_error(e);
    if (!path || !path[0]) {                         /* clear the correction (ramped out) */
        if (atomic_load_explicit(&e->hpeq_idx, memory_order_relaxed) >= 0) hpeq_publish(e, -1);
        return BWA_OK;
    }
    const int32_t cur  = atomic_load_explicit(&e->hpeq_idx, memory_order_relaxed);
    const int32_t back = (cur == 0) ? 1 : 0;         /* -1 (none) writes slot 0 */
    if (!hpeq_parse(path, e->cfg.sample_rate, &e->hpeq[back], e->errbuf, sizeof e->errbuf)) {
        set_error(e, e->errbuf);                     /* parse failure keeps the previous EQ */
        return BWA_ERR_CONFIG;
    }
    hpeq_publish(e, back);
    return BWA_OK;
}

void bwa_set_headphone_eq(bwa_engine* e, bool on) {
    if (e) atomic_store_explicit(&e->hpeq_on, on ? 1 : 0, memory_order_relaxed);
}

/* Offline: SPCAP's geometry-derived default focus for an array of `n` speaker positions. Pure —
 * same "for layout scoring/optimization in tools" contract as bwa_panner_gains_batch below. */
float bwa_spcap_focus_default(const float* positions, uint32_t n) {
    if (!positions || n < 2 || n > BWA_CHANNELS) return 0.f;
    Layout* L = (Layout*)calloc(1, sizeof *L);       /* never a stack local (layout.h) */
    if (!L) return 0.f;
    L->count = n;
    for (uint32_t s = 0; s < n; ++s) {
        L->speakers[s].pos[0] = positions[s*3+0];
        L->speakers[s].pos[1] = positions[s*3+1];
        L->speakers[s].pos[2] = positions[s*3+2];
    }
    layout_compute_ref(L);                           /* the derivation is centroid-relative */
    const float f = layout_derive_spcap_focus(L);
    free(L);
    return f;
}

/* Offline: the chosen panner's per-speaker gains for `nsrc` source positions heard from one listener,
 * over a layout given as `n` speaker positions (3 floats each). Default DBAP/distance tuning. Shares
 * the SPCAP/VBAP per-listener cache across the batch, so it is efficient for grid evaluation. Writes
 * out[i*n + s]; returns nsrc. Not engine state — pure, for layout scoring/optimization in tools.
 * `focus`/`density` are SPCAP's knobs (inert for DBAP/VBAP, which have no lobe); <= 0 on either
 * reverts that one to this array's default. See the header contract. */
uint32_t bwa_panner_gains_batch(bwa_panner panner, const float* positions, uint32_t n,
                               const float lis[3], const float* srcs, uint32_t nsrc,
                               float focus, float density, float* out) {
    if (!positions || !lis || !srcs || !out || n == 0 || n > BWA_CHANNELS || nsrc == 0) return 0;
    Layout* L = (Layout*)malloc(sizeof *L);              /* never a stack local (layout.h) */
    if (!L) return 0;
    layout_default(L);                                   /* default rolloff_r / distance attenuation */
    L->count = n;
    for (uint32_t s = 0; s < n; ++s) {
        L->speakers[s].pos[0] = positions[s*3+0];
        L->speakers[s].pos[1] = positions[s*3+1];
        L->speakers[s].pos[2] = positions[s*3+2];
        L->speakers[s].gain_lin = 1.0f;
        L->speakers[s].delay_samples = 0;
    }
    layout_compute_ref(L);          /* keep the struct coherent (the panners themselves are listener-relative) */
    SpcapState sp; VbapState vb;
    if (panner == BWA_PAN_SPCAP) {
        /* the same <= 0 sentinel bwa_set_spcap_focus honors: revert to the default for THIS array,
         * which for focus means derive it from the caller's geometry rather than inherit the default
         * grid's. Only SPCAP reads these and the derivation is O(N^2), so DBAP/VBAP skip it — a
         * layout optimizer calls this in a hot loop. That is also what makes the two arguments
         * INERT for those panners: nothing downstream of here looks at them. */
        L->spcap_focus   = (focus   > 0.f) ? focus   : layout_derive_spcap_focus(L);
        L->spcap_density = (density > 0.f) ? density : BWA_SPCAP_DENSITY_DEFAULT;
        spcap_reset(&sp);
    }
    else if (panner == BWA_PAN_VBAP) vbap_reset(&vb);
    for (uint32_t i = 0; i < nsrc; ++i) {
        const float* src = &srcs[(size_t)i * 3];
        float* o = &out[(size_t)i * n];
        if (panner == BWA_PAN_SPCAP)     spcap_gains(&sp, src, lis, L, 1u, L->spcap_focus,   /* cache reused */
                                                     L->spcap_density, 1.0f, o);              /* across the batch */
        else if (panner == BWA_PAN_VBAP) vbap_gains(&vb, src, lis, L, 1u, 1.0f, o);
        else                            dbap_gains(src, lis, L, 1.0f, o);
    }
    free(L);
    return nsrc;
}

/* Offline: the bed decode's per-speaker gains for `ndir` plane-wave directions over a layout of `n`
 * speaker positions. Same builds the engine runs at load (allrad.c / epad.c, SAD on a degenerate
 * layout), same encode (ambi_encode_sn3d) and max-rE weights the render applies — so a tool scores
 * the layout against the ACTUAL diffuse-bed render, not a copy. Pure; see the header contract. */
uint32_t bwa_bed_gains_batch(bwa_bed_decoder decoder, bool max_re,
                             const float* positions, uint32_t n,
                             const float* dirs, uint32_t ndir, float* out) {
    if (!positions || !dirs || !out || n == 0 || n > BWA_CHANNELS || ndir == 0) return 0;
    if (decoder == BWA_DECODE_LAYOUT) return 0;          /* no file, no imported matrix: bwa_bed_gains_layout */
    Layout* L = (Layout*)malloc(sizeof *L);              /* never a stack local (layout.h) */
    if (!L) return 0;
    layout_default(L);
    L->count = n;
    for (uint32_t s = 0; s < n; ++s) {
        L->speakers[s].pos[0] = positions[s*3+0];
        L->speakers[s].pos[1] = positions[s*3+1];
        L->speakers[s].pos[2] = positions[s*3+2];
        L->speakers[s].gain_lin = 1.0f;
        L->speakers[s].delay_samples = 0;
    }
    layout_compute_ref(L);          /* the decode aims from the array centroid, like the engine's */
    float dec[BWA_CHANNELS][BWA_AMBI_CH];                        /* ~4 KB stack at capacity 64 */
    int ok = (resolve_bed_decoder(decoder) == 2) ? epad_build_decode(L, dec)
                                                 : allrad_build_decode(L, dec);
    if (!ok) ambi_sad_decode(L, n, dec);                        /* the engine's own degenerate fallback */
    float w[BWA_AMBI_CH];
    if (max_re) ambi_max_re_weights(BWA_AMBI_ORDER, w);
    for (uint32_t i = 0; i < ndir; ++i) {
        float a[3], y[BWA_AMBI_CH];
        room_to_ambi(&dirs[(size_t)i * 3], a);
        ambi_encode_sn3d(a, y);
        if (max_re) for (int k = 0; k < BWA_AMBI_CH; ++k) y[k] *= w[k];
        float* o = &out[(size_t)i * n];
        for (uint32_t s = 0; s < n; ++s) {
            float acc = 0.f;
            for (int k = 0; k < BWA_AMBI_CH; ++k) acc += dec[s][k] * y[k];
            o[s] = acc;
        }
    }
    free(L);
    return ndir;
}

static void gl_err(char* err, uint32_t cap, const char* msg) {
    if (err && cap) { strncpy(err, msg, cap - 1); err[cap - 1] = 0; }
}

/* The argument checks bwa_bed_gains_layout and bwa_bed_decode_matrix share, in the order the first
 * one always made them, so its error for a given bad call does not change. `fn` prefixes messages. */
static bool bed_layout_args(const char* fn, const char* layout_path, uint32_t band, const char* channels,
                            int* set, int* order, char* err, uint32_t err_cap) {
    char m[200];
    if (!layout_path) { snprintf(m, sizeof m, "%s: NULL layout_path", fn); gl_err(err, err_cap, m); return false; }
    if (band > 1) {
        snprintf(m, sizeof m, "%s: band must be 0 (HF/broadband) or 1 (LF)", fn);
        gl_err(err, err_cap, m); return false;
    }
    *set = AMBI_SET_FULL; *order = BWA_AMBI_ORDER;
    if (channels && channels[0] && !ambi_chan_parse(channels, set, order)) {
        snprintf(m, sizeof m, "%s: channels must be NULL (full3), full1, full2, full3, 1H, 2H, "
                              "2H1V, 3H, 3H1V or 3H2V", fn);
        gl_err(err, err_cap, m); return false;
    }
    return true;
}

/* The bed decode a LAYOUT FILE gets, as ONE matrix: the decoder with the bed's channel mask and the
 * max-rE taper folded into its columns, so gains = dec x Y_SN3D(dir) for that bed. Follows the engine
 * step for step: layout_load as bwa_create runs it, the decoder build_bed_decode installs (imported
 * by channel set and order through layout_bed_decoder_for, AllRAD/EPAD from the file's geometry and
 * listening point, SAD on a degenerate array), and mix_bed's taper rule (re_w by the bed's highest
 * order, never on an imported matrix; mix_bed tapers the encode rather than the columns, so the
 * two agree to rounding, not bit for bit). dec = NULL validates only (the file, an imported decoder for
 * the bed) and skips the build, which is what keeps a size query cheap. Returns N, or 0 with `err` set.
 * Both bed_layout readers go through here so the gains and the matrix readback cannot disagree. */
static uint32_t bed_layout_matrix(const char* fn, const char* layout_path, bwa_bed_decoder decoder,
                                  int set, int order, bool max_re, uint32_t band,
                                  float (*dec)[BWA_AMBI_CH], char* err, uint32_t err_cap) {
    char m[200];
    Layout* L = (Layout*)malloc(sizeof *L);              /* never a stack local (layout.h) */
    if (!L) { snprintf(m, sizeof m, "%s: out of memory", fn); gl_err(err, err_cap, m); return 0; }
    char lerr[256] = { 0 };
    if (!layout_load(layout_path, 48000, L, lerr, sizeof lerr)) {   /* the rate only converts delay_ms */
        snprintf(m, sizeof m, "%s: layout load failed", fn);
        gl_err(err, err_cap, lerr[0] ? lerr : m);
        free(L); return 0;
    }
    const uint32_t n = L->count;
    const int id = resolve_bed_decoder(decoder);
    const BedDecoder* imp = (id == 3) ? layout_bed_decoder_for(&L->bed, set, order, NULL) : NULL;
    if (id == 3 && !imp) {
        snprintf(m, sizeof m, "%s: BWA_DECODE_LAYOUT, but the layout carries no bed_decode block", fn);
        gl_err(err, err_cap, m); free(L); return 0;
    }
    if (!dec) { free(L); return n; }
    float w[BWA_AMBI_CH];
    for (int k = 0; k < BWA_AMBI_CH; ++k) w[k] = 1.f;
    if (imp) {
        for (uint32_t s = 0; s < n; ++s)
            for (int k = 0; k < BWA_AMBI_CH; ++k)
                dec[s][k] = imp->hf[s][k] + (band == 1 ? imp->dlf[s][k] : 0.f);   /* LF = HF + (LF - HF) */
    } else {
        int ok = (id == 2) ? epad_build_decode(L, dec) : allrad_build_decode(L, dec);
        if (!ok) ambi_sad_decode(L, n, dec);             /* the engine's own degenerate fallback */
        if (max_re) ambi_max_re_weights(order, w);
    }
    const uint16_t mask = ambi_set_mask_for(set, order);
    for (int k = 0; k < BWA_AMBI_CH; ++k) {
        const float c = (mask & (1u << k)) ? w[k] : 0.f;
        for (uint32_t s = 0; s < n; ++s) dec[s][k] *= c;
    }
    free(L);
    return n;
}

/* Offline: the bed decode a LAYOUT FILE gets, including its imported matrices, evaluated at
 * directions. The SIZE QUERY (out = NULL) validates everything the full call can know without
 * directions: path, band, channels, the file, and an imported decoder for the bed. See the header
 * contract. */
uint32_t bwa_bed_gains_layout(const char* layout_path, bwa_bed_decoder decoder,
                              const char* channels, bool max_re, uint32_t band,
                              const float* dirs, uint32_t ndir,
                              float* out, uint32_t out_cap, char* err, uint32_t err_cap) {
    static const char fn[] = "bwa_bed_gains_layout";
    if (err && err_cap) err[0] = 0;
    int set, order;
    if (!bed_layout_args(fn, layout_path, band, channels, &set, &order, err, err_cap)) return 0;
    if (out && (!dirs || ndir == 0)) { gl_err(err, err_cap, "bwa_bed_gains_layout: NULL dirs or ndir 0"); return 0; }
    if (!out) return bed_layout_matrix(fn, layout_path, decoder, set, order, max_re, band, NULL, err, err_cap);
    float (*dec)[BWA_AMBI_CH] = (float (*)[BWA_AMBI_CH])malloc(sizeof(float) * BWA_CHANNELS * BWA_AMBI_CH);
    if (!dec) { gl_err(err, err_cap, "bwa_bed_gains_layout: out of memory"); return 0; }
    const uint32_t n = bed_layout_matrix(fn, layout_path, decoder, set, order, max_re, band, dec, err, err_cap);
    if (!n) { free(dec); return 0; }
    if ((uint64_t)ndir * n > out_cap) {
        char m[160];
        snprintf(m, sizeof m, "bwa_bed_gains_layout: out_cap %u floats is too small (need ndir*N = %u*%u)",
                 (unsigned)out_cap, (unsigned)ndir, (unsigned)n);
        gl_err(err, err_cap, m); free(dec); return 0;
    }
    for (uint32_t i = 0; i < ndir; ++i) {
        float a[3], y[BWA_AMBI_CH];
        room_to_ambi(&dirs[(size_t)i * 3], a);
        ambi_encode_sn3d(a, y);
        float* o = &out[(size_t)i * n];
        for (uint32_t s = 0; s < n; ++s) {
            float acc = 0.f;
            for (int k = 0; k < BWA_AMBI_CH; ++k) acc += dec[s][k] * y[k];
            o[s] = acc;
        }
    }
    free(dec);
    return n;
}

/* Offline: the same decode as bwa_bed_gains_layout, read back as the N x 16 matrix itself (ACN/SN3D
 * columns in the bed's AmbiX frame), for comparison against an external decoder design. See the
 * header contract. */
uint32_t bwa_bed_decode_matrix(const char* layout_path, bwa_bed_decoder decoder,
                               const char* channels, bool max_re, uint32_t band,
                               float* out, uint32_t out_cap, char* err, uint32_t err_cap) {
    static const char fn[] = "bwa_bed_decode_matrix";
    if (err && err_cap) err[0] = 0;
    int set, order;
    if (!bed_layout_args(fn, layout_path, band, channels, &set, &order, err, err_cap)) return 0;
    if (!out) return bed_layout_matrix(fn, layout_path, decoder, set, order, max_re, band, NULL, err, err_cap);
    float (*dec)[BWA_AMBI_CH] = (float (*)[BWA_AMBI_CH])malloc(sizeof(float) * BWA_CHANNELS * BWA_AMBI_CH);
    if (!dec) { gl_err(err, err_cap, "bwa_bed_decode_matrix: out of memory"); return 0; }
    const uint32_t n = bed_layout_matrix(fn, layout_path, decoder, set, order, max_re, band, dec, err, err_cap);
    if (!n) { free(dec); return 0; }
    if ((uint64_t)n * BWA_AMBI_CH > out_cap) {
        char m[160];
        snprintf(m, sizeof m, "bwa_bed_decode_matrix: out_cap %u floats is too small (need N*16 = %u*16)",
                 (unsigned)out_cap, (unsigned)n);
        gl_err(err, err_cap, m); free(dec); return 0;
    }
    memcpy(out, dec, sizeof(float) * (size_t)n * BWA_AMBI_CH);   /* rows are contiguous: out[s*16 + k] */
    free(dec);
    return n;
}
uint32_t bwa_get_speakers(bwa_engine* e, float* xyz, uint32_t cap) {
    if (!e) return 0;
    uint32_t n = e->layout.count;
    if (!xyz) return n;                      /* count-only query: the total (== bwa_get_channel_count) */
    uint32_t m = (n < cap) ? n : cap;
    for (uint32_t i = 0; i < m; ++i) {
        xyz[i * 3 + 0] = e->layout.speakers[i].pos[0];
        xyz[i * 3 + 1] = e->layout.speakers[i].pos[1];
        xyz[i * 3 + 2] = e->layout.speakers[i].pos[2];
    }
    return m;                                /* the count FILLED — same convention as bwa_get_bus_levels */
}

uint32_t bwa_get_bus_levels(bwa_engine* e, float* peaks, uint32_t cap) {
    if (!e) return 0;
    return rt_bus_peaks(e->rt, peaks, cap);
}

bool bwa_play_oneshot(bwa_engine* e, bwa_sound snd, float x, float y, float z, float gain) {
    if (!e) return false;
    const uint16_t ch = rt_sound_channels(e->rt, snd);
    if (ch == 0) {
        set_error(e, rt_sound_pending(e->rt, snd)
                     ? "bwa_play_oneshot: asset is still loading (bwa_sound_acquire_async) - a oneshot owns no handle to start later; check bwa_sound_is_ready"
                     : "bwa_play_oneshot: sound handle is stale or was never loaded");
        return false;
    }
    if (ch > 1) {
        set_error(e, "bwa_play_oneshot: asset is multichannel - oneshots are point sources (use bwa_load_sound)");
        return false;
    }
    if (!rt_play_oneshot(e->rt, snd, x, y, z, gain)) {
        /* The transient drops: no free voice (the steal reserve is not spent on fire-and-forget,
         * so oneshot spam can never evict a named source), or the command ring is momentarily
         * full. Both are load, not a caller bug — but the caller still gets to know. */
        set_error(e, "bwa_play_oneshot: dropped - voice pool or command ring full, or a bad position/gain");
        return false;
    }
    return true;
}

/* ---- materials / occlusion (no-ops without the Steam Audio backend) ---- */

#ifdef BWA_HAVE_STEAMAUDIO
/* Geometry can change at runtime. The occlusion sim owns the IPLScene and serializes commits on its
 * own thread; the borrowing reflection/pathing sims take the scene lock SHARED around their ray traces
 * (steam_scene_ray_lock), so an iplSceneCommit can no longer race a RunReflections/RunPathing. The one
 * caveat is BAKED reflections/pathing: the bake froze the geometry, so a runtime change won't move the
 * baked reverb/paths (real-time reflections + occlusion track it fine). "Locked" now means only "no
 * scene" (no SDK, or a failed create). */
static int scene_locked(bwa_engine* e) {
    return (!e || !e->scene);
}
#endif

/* Clamp a coefficient to [0,1] and sanitize non-finite input (NaN/Inf -> 0): the `!(x>=0)` test is
 * true for NaN and negatives, so both map to 0 — keeping garbage out of phonon's ray/reverb math. */
static float clamp01(float x) { if (!(x >= 0.f)) return 0.f; return (x > 1.f) ? 1.f : x; }

/* Material tokens are plain control-thread state — the table exists with or without the SDK, so
 * minting works regardless; the mesh setters that consume the tokens are the SDK-gated no-ops. */
bwa_material bwa_material_define(bwa_engine* e, const float absorption[3], float scattering, const float transmission[3]) {
    if (!e) return 0;
    if (!absorption || !transmission) { set_error(e, "bwa_material_define: NULL coefficients"); return 0; }
    uint32_t i = 0; int found = 0;
    for (uint32_t k = 1; k < e->num_materials; ++k)          /* reuse a released slot before growing (skip 0 = default) */
        if (e->mat_free[k]) { i = k; found = 1; break; }
    if (!found) {
        if (e->num_materials >= BWA_MAX_MATERIALS) { set_error(e, "bwa_material_define: material table full"); return 0; }
        i = e->num_materials++;
    }
    e->mat_free[i] = 0;
    for (int b = 0; b < 3; ++b) { e->materials[i].absorption[b] = clamp01(absorption[b]); e->materials[i].transmission[b] = clamp01(transmission[b]); }
    e->materials[i].scattering = clamp01(scattering);
    return (bwa_material)i;
}

/* Release a token so its slot can be reused. Caller-managed lifetime (like free()): only release a
 * token no live mesh/source still references — already-set meshes copied the coefficients at set time,
 * so they're unaffected, but a FUTURE mesh set with a released token gets whatever the slot is reused
 * for. Token 0 (the built-in default) and out-of-range tokens are refused. */
void bwa_material_release(bwa_engine* e, bwa_material token) {
    if (!e) return;
    uint32_t t = (uint32_t)token;
    if (t == 0)                 { set_error(e, "bwa_material_release: token 0 is the built-in default (can't release)"); return; }
    if (t >= e->num_materials)  { set_error(e, "bwa_material_release: token out of range"); return; }
    e->mat_free[t] = 1;
}

bwa_material bwa_material_preset(bwa_engine* e, bwa_material_type preset) {
    if (!e) return 0;
    if ((unsigned)preset >= sizeof BWA_PRESETS / sizeof BWA_PRESETS[0]) {
        set_error(e, "bwa_material_preset: unknown preset value");
        return 0;
    }
    /* GENERIC (preset 0) IS the built-in default — return the canonical token 0 rather than
     * minting a duplicate slot (callers tag many surfaces with it; don't burn the table). */
    return (preset == BWA_MAT_GENERIC) ? 0
                    : bwa_material_define(e, BWA_PRESETS[preset].absorption, BWA_PRESETS[preset].scattering, BWA_PRESETS[preset].transmission);
}

#ifdef BWA_HAVE_STEAMAUDIO
/* Caller-supplied triangle indices, checked ONCE before the geometry reaches phonon. Unlike every
 * other guard in this file this is not a magnitude question: an index outside [0, nverts) is an
 * out-of-bounds READ inside the ray tracer's BVH build, in third-party code we do not control, so
 * a wrong VALUE is not the worst case here. The material token beside it is clamped rather than
 * refused because a wrong material is only a wrong sound; a wrong index is a wrong memory access.
 * O(ntris) on the control thread at mesh-add time, nowhere near the audio thread. */
static bool mesh_geometry_ok(const float* verts, int nverts, const int* tris, int ntris) {
    if (!verts || !tris || nverts <= 0 || ntris <= 0) return false;
    for (int i = 0; i < ntris * 3; ++i)
        if (tris[i] < 0 || tris[i] >= nverts) return false;
    return true;
}

/* Stage one part of the static scene: the caller's mesh (room = false) or the engine-held room
 * walls (room = true). The material table is flattened into the part at THIS call, so each part keeps
 * the coefficients its tokens had when it was set. */
static void scene_part_set(bwa_engine* e, bool room, const float* verts, int nverts, const int* tris,
                           int ntris, const bwa_material* tri_material) {
    uint32_t nmat = e->num_materials;                    /* flatten the table to the arrays steam_scene wants */
    float absorption[BWA_MAX_MATERIALS*3], transmission[BWA_MAX_MATERIALS*3], scattering[BWA_MAX_MATERIALS];
    for (uint32_t k = 0; k < nmat; ++k) {
        for (int b = 0; b < 3; ++b) { absorption[k*3+b] = e->materials[k].absorption[b]; transmission[k*3+b] = e->materials[k].transmission[b]; }
        scattering[k] = e->materials[k].scattering;
    }
    /* bwa_material tokens ARE the indices (uint32 -> int, small values); steam_scene clamps any out-of-range. */
    if (room) steam_scene_set_room_mesh_mat(e->scene, verts, nverts, tris, ntris, (int)nmat,
                                            absorption, scattering, transmission, (const int*)tri_material);
    else      steam_scene_set_mesh_mat(e->scene, verts, nverts, tris, ntris, (int)nmat,
                                       absorption, scattering, transmission, (const int*)tri_material);
}
#endif

/* Drop the engine-held room walls, if there are any: bwa_scene_clear_room must not leave the OLD
 * room's walls occluding.
 * Skipped when nothing is held, so a caller who never used set_box/set_ground pays no scene commit. */
static void room_mesh_drop(bwa_engine* e) {
#ifdef BWA_HAVE_STEAMAUDIO
    if (!e->room_mesh || scene_locked(e)) return;
    steam_scene_set_room_mesh_mat(e->scene, NULL, 0, NULL, 0, 0, NULL, NULL, NULL, NULL);
    e->room_mesh = 0;
#else
    (void)e;
#endif
}

void bwa_scene_set_mesh_mat(bwa_engine* e, const float* verts, int nverts, const int* tris, int ntris,
                           const bwa_material* tri_material) {
#ifdef BWA_HAVE_STEAMAUDIO
    if (scene_locked(e)) return;
    /* The header's documented CLEAR (both pointers NULL, both counts <= 0) goes straight through:
     * steam_scene recognizes the same shape and drops the caller's part. The check below would refuse
     * it as an empty mesh, which left the old geometry occluding after its last owner went away. */
    const bool clear = !verts && !tris && nverts <= 0 && ntris <= 0;
    if (!clear && !mesh_geometry_ok(verts, nverts, tris, ntris)) {
        set_error(e, "bwa_scene_set_mesh_mat: every triangle index must be in [0, nverts), and the "
                     "mesh must be non-empty");
        return;
    }
    scene_part_set(e, false, verts, nverts, tris, ntris, tri_material);
#else
    (void)e; (void)verts; (void)nverts; (void)tris; (void)ntris; (void)tri_material;
#endif
}

/* A shoebox dimension must be positive AND bounded (BWA_MAX_ROOM_DIM, rt.h): ism.c mirrors the
 * source across the faces, so an absurd-but-finite dimension is an absurd IMAGE POSITION, which is
 * the coordinate-overflow class one step removed. Written one-sided so NaN and Inf fail both
 * compares.
 *
 * ONE predicate for all three shoebox entry points, because they must agree exactly:
 *  - bwa_scene_set_ism_room refuses the room outright;
 *  - bwa_scene_set_box must re-test the ARGUMENTS rather than ism_room.valid, because a refused set
 *    leaves an EARLIER good room valid and the ray-traced mesh would then be rebuilt from the
 *    refused dimensions;
 *  - bwa_box_mesh is PURE and exported, so a caller reaches it without an engine at all. Its
 *    vertices are +/-w/2, 0..h, +/-d/2, and they legitimately flow on into bwa_scene_set_mesh_mat
 *    or bwa_scene_add_dynamic_mesh, which take them as ROOM COORDINATES. Bounding the dimension at
 *    BWA_MAX_ROOM_DIM (half BWA_MAX_COORD) therefore guarantees every emitted vertex is inside the
 *    coordinate envelope the ABI promises, with the same bound the room calls use, so the recipe
 *    the header documents (set_ism_room + box_mesh into one set_mesh_mat) can never half-succeed. */
static bool ism_dims_ok(float w, float h, float d) {
    return w > 0.f && w <= BWA_MAX_ROOM_DIM
        && h > 0.f && h <= BWA_MAX_ROOM_DIM
        && d > 0.f && d <= BWA_MAX_ROOM_DIM;
}

/* Emit triangle (i0,i1,i2) into tris[*n], flipping the last two indices if needed so the face normal
 * points toward `ctr` (the box center — inward; the listener is inside). Testing toward the ORIGIN
 * would degenerate for a floor-based box, whose bottom face contains the origin.
 * NOT under BWA_HAVE_STEAMAUDIO: its only caller, bwa_box_mesh, is a pure exported helper that the
 * header documents as SDK-free, so guarding this broke the link of every no-SDK build. */
static void emit_inward(const float* v, const float ctr[3], int* tris, int* n, int i0, int i1, int i2) {
    const float *p0 = &v[i0*3], *p1 = &v[i1*3], *p2 = &v[i2*3];
    float e1x = p1[0]-p0[0], e1y = p1[1]-p0[1], e1z = p1[2]-p0[2];
    float e2x = p2[0]-p0[0], e2y = p2[1]-p0[1], e2z = p2[2]-p0[2];
    float nx = e1y*e2z - e1z*e2y, ny = e1z*e2x - e1x*e2z, nz = e1x*e2y - e1y*e2x;
    float cx = (p0[0]+p1[0]+p2[0])/3.f, cy = (p0[1]+p1[1]+p2[1])/3.f, cz = (p0[2]+p1[2]+p2[2])/3.f;
    if (nx*(ctr[0]-cx) + ny*(ctr[1]-cy) + nz*(ctr[2]-cz) < 0.f) { int tmp = i1; i1 = i2; i2 = tmp; }   /* outward -> flip */
    tris[*n*3+0] = i0; tris[*n*3+1] = i1; tris[*n*3+2] = i2; (*n)++;
}

/* The 8 vertices / 12 inward-facing triangles of a floor-based shoebox, and the per-triangle material
 * for each. Pure: no engine, no allocation, same contract as bwa_spcap_focus_default. It exists so a
 * caller composing a scene does not have to re-derive the box (both bindings did, including the
 * flip-toward-center subtlety) just to keep it alongside their own geometry. Writes 24 floats,
 * 36 ints and 12 materials. Returns false, writing nothing, on a NULL output or a dimension
 * ism_dims_ok refuses.
 * The bool return IS the whole report: there is no engine here, so set_error/bwa_last_error are not
 * reachable, exactly as for the other pure exports. */
bool bwa_box_mesh(float w, float h, float d, const bwa_material faces[6],
                  float* out_verts, int* out_tris, bwa_material* out_tri_material) {
    if (!ism_dims_ok(w, h, d) || !out_verts || !out_tris) return false;
    const float hw = w*0.5f, hd = d*0.5f;
    const float v[8*3] = {
        -hw, 0.f,-hd,   hw, 0.f,-hd,   hw, h,-hd,  -hw, h,-hd,
        -hw, 0.f, hd,   hw, 0.f, hd,   hw, h, hd,  -hw, h, hd };
    memcpy(out_verts, v, sizeof v);
    static const int quad[6][4] = {            /* face order: -x,+x,-y,+y,-z,+z (matches faces[6]) */
        {0,4,7,3}, {1,2,6,5}, {0,1,5,4}, {3,7,6,2}, {0,3,2,1}, {4,5,6,7} };
    const float ctr[3] = { 0.f, h * 0.5f, 0.f };
    int n = 0;
    for (int fq = 0; fq < 6; ++fq) {
        const bwa_material m = faces ? faces[fq] : 0;
        const int a = quad[fq][0], b = quad[fq][1], c = quad[fq][2], dd = quad[fq][3];
        emit_inward(out_verts, ctr, out_tris, &n, a, b, c);  if (out_tri_material) out_tri_material[n-1] = m;
        emit_inward(out_verts, ctr, out_tris, &n, a, c, dd); if (out_tri_material) out_tri_material[n-1] = m;
    }
    return true;
}

/* Capture the shoebox for the IMAGE-SOURCE reflections (ism.c). Phonon-free. Returns false, with the
 * reason set, when the dimensions are refused; any room already set then stands. */
static bool ism_room_capture(bwa_engine* e, float w, float h, float d, const bwa_material faces[6]) {
    if (!ism_dims_ok(w, h, d)) {
        char msg[96];   /* formatted, not a literal, so the message cannot drift from the macro */
        snprintf(msg, sizeof msg, "scene box: w/h/d must be positive and at most %g m",
                 (double)BWA_MAX_ROOM_DIM);
        set_error(e, msg);          /* named for the caller, who may have reached here via set_box */
        return false;
    }
    e->ism_room.w = w; e->ism_room.h = h; e->ism_room.d = d;
    e->ism_room.plane_only = 0; e->ism_room.ground_y = 0.f;     /* a box replaces any prior ground plane */
    memset(e->ism_room.press, 0, sizeof e->ism_room.press);     /* faces reflect normally until flagged */
    for (int f = 0; f < 6; ++f) {
        uint32_t m = faces ? faces[f] : 0;
        if (m >= e->num_materials) m = 0;
        for (int b = 0; b < 3; ++b) e->ism_room.absorb[f][b] = e->materials[m].absorption[b];
    }
    e->ism_room.valid = 1;
    rt_set_ism_room(e->rt, &e->ism_room);          /* seqlock publish — live-safe (rt.h) */
    return true;
}

/* The shoebox for the IMAGE-SOURCE reflections ONLY: it neither registers nor drops walls, so a
 * caller composing the box into their own bwa_scene_set_mesh_mat (with bwa_box_mesh) gets exactly one
 * copy, and a caller who set walls with set_box keeps them. Touching the ray-traced scene here would
 * make an ISM-only call silently change occlusion (bench_situations sets a box, then this). */
void bwa_scene_set_ism_room(bwa_engine* e, float w, float h, float d, const bwa_material faces[6]) {
    if (!e) return;
    (void)ism_room_capture(e, w, h, d, faces);
}

/* The box as a room: the ISM shoebox plus the box's walls in the ray-traced scene. The walls are the
 * engine-held ROOM part of the static scene, beside the caller's bwa_scene_set_mesh_mat part rather
 * than in place of it, so the order of the two calls does not matter. One staged change, so a live
 * call costs one scene commit (the box's own 12-triangle BVH). */
void bwa_scene_set_box(bwa_engine* e, float w, float h, float d, const bwa_material faces[6]) {
    if (!e) return;
    if (!ism_room_capture(e, w, h, d, faces)) return;
    if (!ism_dims_ok(w, h, d)) return;             /* the capture refused the dims and said why.
                                                    * Test the ARGUMENTS, not ism_room.valid: a
                                                    * refused set leaves an EARLIER good room valid,
                                                    * and the mesh below would then be built from
                                                    * the refused dimensions. bwa_box_mesh tests the
                                                    * SAME predicate, so this line is the backstop
                                                    * rather than the only defense - keep both,
                                                    * because the capture's return and bwa_box_mesh
                                                    * could each be loosened on their own. */
#ifdef BWA_HAVE_STEAMAUDIO
    if (scene_locked(e)) return;
    /* floor-based: x/z centered on the origin, y from 0 (the floor, where the room origin
     * canonically sits) up to h — so a listener at ear height stands inside the box */
    float verts[8*3]; int tris[12*3]; bwa_material tri_mat[12];
    if (bwa_box_mesh(w, h, d, faces, verts, tris, tri_mat)) {
        scene_part_set(e, true, verts, 8, tris, 12, tri_mat);
        e->room_mesh = 1;
    }
#endif
}

void bwa_scene_set_ground(bwa_engine* e, float y, bwa_material mat, bool pressure_release) {
    if (!e) return;
    /* bounded, not merely finite: plane_only has no inside test, so the image is 2*y - src_y and an
     * absurd-but-finite y overflows it straight to +Inf (BWA_MAX_COORD, rt.h). A plane HEIGHT is a
     * room coordinate, so it takes the coordinate bound, not the room-dimension one. */
    if (!bwa_finite_bounded(y, BWA_MAX_COORD)) {
        char msg[96];   /* formatted, not a literal, so the message cannot drift from the macro */
        snprintf(msg, sizeof msg, "bwa_scene_set_ground: y must be finite and within +/-%g m",
                 (double)BWA_MAX_COORD);
        set_error(e, msg); return;
    }
    /* The outdoor degenerate of the box: ONE horizontal mirror plane at height y — the ground
     * bounce, the dominant early reflection when there is no room. Captured for the image-source
     * reflections with or without the Steam build (the plane lives in face slot 2, the box's -y).
     * pressure_release flips the reflection's polarity — the underside of a water surface. */
    memset(&e->ism_room, 0, sizeof e->ism_room);
    uint32_t m = mat;
    if (m >= e->num_materials) m = 0;
    for (int b = 0; b < 3; ++b) e->ism_room.absorb[2][b] = e->materials[m].absorption[b];
    e->ism_room.press[2]   = pressure_release ? 1 : 0;
    e->ism_room.plane_only = 1;
    e->ism_room.ground_y   = y;
    e->ism_room.valid      = 1;
    rt_set_ism_room(e->rt, &e->ism_room);          /* seqlock publish — live-safe (rt.h) */
#ifdef BWA_HAVE_STEAMAUDIO
    if (scene_locked(e)) return;
    /* a large finite quad for the ray tracer (occlusion sees the ground too), normal up. It is the
     * ROOM part, like set_box's walls, so it replaces a box's walls and leaves the caller's mesh. */
    const float H = 100.f;                          /* half-extent (m): far past any tracked volume */
    float verts[4*3] = { -H, y, -H,   H, y, -H,   H, y, H,   -H, y, H };
    int tris[2*3] = { 0, 2, 1,  0, 3, 2 };
    bwa_material tri_mat[2] = { mat, mat };
    scene_part_set(e, true, verts, 4, tris, 2, tri_mat);
    e->room_mesh = 1;
#endif
}

/* Remove the room, both halves: the image-source room (box or ground) and the walls set_box or
 * set_ground put in the ray-traced scene. The caller's bwa_scene_set_mesh_mat part stays. Without
 * this the only way to drop a room was to replace it, and a box's walls could not be removed at all
 * once the mesh clear stopped reaching them. Live-safe: voices with early reflections on ramp their
 * images out (rt.c treats an invalid room like a source outside it). */
void bwa_scene_clear_room(bwa_engine* e) {
    if (!e) return;
    memset(&e->ism_room, 0, sizeof e->ism_room);   /* valid = 0, and no stale pressure-release mask */
    rt_set_ism_room(e->rt, &e->ism_room);          /* seqlock publish — live-safe (rt.h) */
    room_mesh_drop(e);
}

void bwa_scene_set_pressure_release(bwa_engine* e, uint32_t face_mask) {
    if (!e) return;
    if (!e->ism_room.valid) {
        set_error(e, "bwa_scene_set_pressure_release: no room - call bwa_scene_set_box (or _set_ground) first");
        return;
    }
    /* Flag faces as pressure-release boundaries (bit f = face f, the bwa_scene_set_box order
     * -x,+x,-y,+y,-z,+z): the reflection coefficient negates, so the image interferes destructively
     * with the direct sound near the boundary — the Lloyd's-mirror comb of a water surface seen
     * from below (+y for an underwater room's ceiling). Load-time, like the box itself. The ray-
     * traced scene is untouched — polarity is an image-source concept; occlusion/reverb keep the
     * face's material. */
    for (int f = 0; f < 6; ++f) e->ism_room.press[f] = (face_mask >> f) & 1u;
    rt_set_ism_room(e->rt, &e->ism_room);
}

/* ---- dynamic (movable) occluders/reflectors (instanced meshes; SDK-gated no-ops otherwise) ---- */

int bwa_scene_add_dynamic_mesh(bwa_engine* e, const float* verts, int nverts, const int* tris, int ntris,
                               bwa_material material) {
#ifdef BWA_HAVE_STEAMAUDIO
    if (!e) return -1;
    if (!e->scene) { set_error(e, "bwa_scene_add_dynamic_mesh: no scene (needs the Steam Audio backend)"); return -1; }
    if (!mesh_geometry_ok(verts, nverts, tris, ntris)) {
        set_error(e, "bwa_scene_add_dynamic_mesh: every triangle index must be in [0, nverts), and "
                     "the mesh must be non-empty");
        return -1;
    }
    uint32_t m = material; if (m >= e->num_materials) m = 0;      /* out-of-range token -> default */
    int h = steam_scene_add_dynamic_mesh(e->scene, verts, nverts, tris, ntris,
                                         e->materials[m].absorption, e->materials[m].scattering, e->materials[m].transmission);
    if (h < 0) set_error(e, "bwa_scene_add_dynamic_mesh: invalid geometry or the movable-mesh table is full");
    return h;
#else
    (void)e; (void)verts; (void)nverts; (void)tris; (void)ntris; (void)material; return -1;
#endif
}

void bwa_scene_set_dynamic_transform(bwa_engine* e, int handle, float x, float y, float z,
                                     float qx, float qy, float qz, float qw) {
#ifdef BWA_HAVE_STEAMAUDIO
    if (!e || !e->scene) return;
    /* The translation is a ROOM POSITION and takes the same bound as bwa_source_set_pos, for the
     * reason stated there: it reaches the shared scene the occlusion, reflection and pathing sims
     * read, and none of them guards its own input. Rejecting leaves the instance at its previous
     * transform, which is what a dropped frame from the game already means. The quaternion needs no
     * check: the normalize below falls back to s = 0 on a non-finite or degenerate q, which yields
     * the identity rotation. */
    const float t3[3] = { x, y, z };
    if (!bwa_finite3_bounded(t3, BWA_MAX_COORD)) {
        set_error(e, "bwa_scene_set_dynamic_transform: position out of range");
        return;
    }
    /* rigid local-to-room affine: rotation from the (normalized) quaternion + translation, row-major
     * to match phonon's IPLMatrix4x4. The Unity binding delivers room-space pos/quat (Room.Pos/Rot). */
    float n = qx*qx + qy*qy + qz*qz + qw*qw, s = (n > 1e-12f) ? 2.0f / n : 0.0f;
    float xs = qx*s, ys = qy*s, zs = qz*s;
    float wx = qw*xs, wy = qw*ys, wz = qw*zs, xx = qx*xs, xy = qx*ys, xz = qx*zs, yy = qy*ys, yz = qy*zs, zz = qz*zs;
    float m16[16] = {
        1.f-(yy+zz), xy-wz,       xz+wy,       x,
        xy+wz,       1.f-(xx+zz), yz-wx,       y,
        xz-wy,       yz+wx,       1.f-(xx+yy), z,
        0.f,         0.f,         0.f,         1.f };
    steam_scene_set_dynamic_transform(e->scene, handle, m16);
#else
    (void)e; (void)handle; (void)x; (void)y; (void)z; (void)qx; (void)qy; (void)qz; (void)qw;
#endif
}

void bwa_scene_remove_dynamic_mesh(bwa_engine* e, int handle) {
#ifdef BWA_HAVE_STEAMAUDIO
    if (e && e->scene) steam_scene_remove_dynamic_mesh(e->scene, handle);
#else
    (void)e; (void)handle;
#endif
}

/* ---- image-source early reflections (phonon-free; see ism.h) ---- */
void bwa_source_set_early_reflections(bwa_engine* e, bwa_source s, bool on) {
    if (!e) return;
    if (on && !e->ism_room.valid) {
        set_error(e, "bwa_source_set_early_reflections: no room - call bwa_scene_set_box (or bwa_scene_set_ground) first");
        return;
    }
#ifdef BWA_HAVE_STEAMAUDIO
    /* the Steam reflection bed ALREADY contains early reflections — running both renders them twice.
     * Warn once (this is a per-frame call; don't spam), and let it through: the caller may be
     * deliberately A/B-ing the two. The recommended pairing is Steam scene + ISM + FDN, which never
     * creates the Steam bed at all (docs/materials.md). */
    if (on && e->reflect && !e->ism_warned) {
        e->ism_warned = 1;
        set_error(e, "bwa_source_set_early_reflections: the Steam reflection bed is running and already "
                     "renders early reflections - you will hear them twice. Use the FDN (bwa_fdn_config; "
                     "it takes the reverb tap instead) for the late tail, or drop the ISM.");
    }
#endif
    rt_source_set_ism(e->rt, s, on);
    bwa_source_desc* d = src_desc_slot(e, s); if (d) d->early_reflections = on;
}
void bwa_set_early_reflections_gain(bwa_engine* e, float linear) { if (e) rt_set_ism_gain(e->rt, linear); }

void bwa_source_set_occlusion(bwa_engine* e, bwa_source s, bool on) {
    if (!e) return;
    /* the shadow records the REQUEST even in a no-SDK build: the setting is what the desc carries,
     * and whether a sim exists to honor it is a build property, not a per-source one */
    bwa_source_desc* d = src_desc_slot(e, s); if (d) d->occlusion = on;
#ifdef BWA_HAVE_STEAMAUDIO
    if (e->scene) steam_scene_set_occlusion(e->scene, s, on);   /* no-SDK: the shadow above is all there is */
#endif
}

float bwa_source_get_occlusion(bwa_engine* e, bwa_source s) {
    return e ? rt_get_occlusion(e->rt, s) : 1.0f;
}

void bwa_reflections_config(bwa_engine* e, const bwa_reflections_desc* cfg) {
    if (!e || !cfg) return;
    if (e->started) {   /* load-time only: the bed's IR length + order are baked at bwa_start, so a
                         * post-start config would silently do nothing until the next stop/start */
        set_error(e, "bwa_reflections_config: load-time only (call between bwa_create and bwa_start)");
        return;
    }
    e->refl_cfg = *cfg;                                         /* applied at bwa_start; zero -> defaults */
    if (e->refl_cfg.ir_seconds <= 0.f) e->refl_cfg.ir_seconds = 1.0f;
    if (e->refl_cfg.order == 0)        e->refl_cfg.order       = 1;
    if (e->refl_cfg.order > 2)         e->refl_cfg.order       = 2;   /* v1: order 1 or 2 (3 = 16ch is heavy) */
    if (e->refl_cfg.num_rays == 0)     e->refl_cfg.num_rays    = 4096;
    if (e->refl_cfg.num_bounces == 0)  e->refl_cfg.num_bounces = 16;
}

/* The ONE reverb wet control: stored on the engine (so a pre-start value seeds whichever bed
 * bwa_start creates) and forwarded live to whichever bed owns the tap. */
void bwa_set_reverb_gain(bwa_engine* e, float linear) {
    if (!e) return;
    e->refl_wet = !(linear > 0.f) ? 0.f : linear;   /* NaN-safe: this multiplies the reverb bed */
    if (e->refl_wet > BWA_MAX_GAIN) e->refl_wet = BWA_MAX_GAIN;   /* finite is not enough: an absurd
                                                                   * wet gain overflows the bus to Inf */
#ifdef BWA_HAVE_STEAMAUDIO
    if (e->reflect) steam_reflect_set_gain(e->reflect, e->refl_wet);
#endif
    if (e->fdn) fdn_set_gain(e->fdn, e->refl_wet);   /* the FDN is "the reflection bed" when enabled */
}

/* ---- directional FDN reverb bed (phonon-free; see fdn.h) ---- */
void bwa_fdn_config(bwa_engine* e, const bwa_fdn_desc* cfg) {
    if (!e || !cfg) return;
    if (e->started) {   /* load-time only: the FDN's lines + decay filters are built at bwa_start */
        set_error(e, "bwa_fdn_config: load-time only (call between bwa_create and bwa_start)");
        return;
    }
    e->fdn_cfg = *cfg;                                          /* applied at bwa_start; zero -> defaults */
    /* `<= 0` is FALSE for NaN, so these defaults used to let a NaN through into the decay
     * coefficients and out to the device. `!(x > 0)` takes the default for NaN too. */
    if (!(e->fdn_cfg.rt60_low_s  > 0.f)) e->fdn_cfg.rt60_low_s  = 1.2f;
    if (!(e->fdn_cfg.rt60_high_s > 0.f)) e->fdn_cfg.rt60_high_s = 0.7f;
    if (!(e->fdn_cfg.xover_hz    > 0.f)) e->fdn_cfg.xover_hz    = 2000.f;
    /* out-of-range decay/direction values reach fdn_set_decay(_direction)'s own clamps at start */
}

/* LIVE decay retune: the one FDN parameter set that is safe while the audio thread runs (the tap
 * ramps its loss gains over one block — the tail keeps ringing, only its slope changes). <= 0 keeps
 * a parameter's current value. Pre-start it just updates the staged config, so a scene can call it
 * unconditionally. The FDN's STRUCTURE (enable, anisotropy) stays load-time (bwa_fdn_config). */
void bwa_fdn_set_decay(bwa_engine* e, float rt60_low_s, float rt60_high_s, float xover_hz) {
    if (!e) return;
    if (rt60_low_s  > 0.f) e->fdn_cfg.rt60_low_s  = rt60_low_s;
    if (rt60_high_s > 0.f) e->fdn_cfg.rt60_high_s = rt60_high_s;
    if (xover_hz    > 0.f) e->fdn_cfg.xover_hz    = xover_hz;
    if (!e->started) return;                       /* staged; bwa_start applies it */
    if (!e->fdn) {
        set_error(e, "bwa_fdn_set_decay: no FDN bed (enable one with bwa_fdn_config before bwa_start)");
        return;
    }
    fdn_set_decay(e->fdn, e->fdn_cfg.rt60_low_s, e->fdn_cfg.rt60_high_s, e->fdn_cfg.xover_hz);
}

void bwa_source_set_reverb(bwa_engine* e, bwa_source s, bool on) {
    if (!e) return;
    rt_source_set_reflections(e->rt, s, on);                    /* phonon-free; the tap consumes the send */
    bwa_source_desc* d = src_desc_slot(e, s); if (d) d->reverb = on;
}

void bwa_source_set_pathing(bwa_engine* e, bwa_source s, bool on) {
    if (!e) return;
    rt_source_set_pathing(e->rt, s, on);                        /* gate the voice into the indirect render */
    { bwa_source_desc* d = src_desc_slot(e, s); if (d) d->pathing = on; }
#ifdef BWA_HAVE_STEAMAUDIO
    if (e->path) {                                              /* register/enable in the sim with the tracked pos */
        uint16_t idx = (uint16_t)(s & 0xFFFFu);
        float zero[3] = {0,0,0};
        steam_path_set_source(e->path, s, (idx < BWA_VOICE_SLOTS) ? e->src_pos[idx] : zero, on);
    }
#else
    (void)on;
#endif
}

void bwa_source_set_reverb_send(bwa_engine* e, bwa_source s, float gain) {
    if (!e) return;
    rt_source_set_reflection_send(e->rt, s, gain);
    bwa_source_desc* d = src_desc_slot(e, s);
    if (d && isfinite(gain) && gain >= 0.f) d->reverb_send = gain > BWA_MAX_GAIN ? BWA_MAX_GAIN : gain;
}

void bwa_source_set_reverb_distance(bwa_engine* e, bwa_source s, bool on) {
    if (!e) return;
    rt_source_set_reflection_distance(e->rt, s, on);
    bwa_source_desc* d = src_desc_slot(e, s); if (d) d->reverb_distance = on;
}

void bwa_source_set_doppler(bwa_engine* e, bwa_source s, bool on) {
    if (!e) return;
    rt_source_set_doppler(e->rt, s, on);
    bwa_source_desc* d = src_desc_slot(e, s); if (d) d->doppler = on;
}
void bwa_source_set_glide(bwa_engine* e, bwa_source s, bool on) {
    if (!e) return;
    rt_source_set_glide(e->rt, s, on);
    bwa_source_desc* d = src_desc_slot(e, s); if (d) d->glide = on;
}

void bwa_source_set_air_absorption(bwa_engine* e, bwa_source s, bool on) {
    if (!e) return;
    rt_source_set_air_absorption(e->rt, s, on);
    bwa_source_desc* d = src_desc_slot(e, s); if (d) d->air_absorption = on;
}

void bwa_source_set_spread(bwa_engine* e, bwa_source s, float amount) {
    if (!e) return;
    rt_source_set_spread(e->rt, s, amount);
    bwa_source_desc* d = src_desc_slot(e, s);
    if (d && isfinite(amount)) {
        d->spread = amount < 0.f ? 0.f : (amount > 1.f ? 1.f : amount);   /* rt's clamp */
        d->extent_height = -1.f;              /* a scalar spread resets to isotropic (last call wins) */
    }
}

void bwa_source_set_extent(bwa_engine* e, bwa_source s, float width, float height) {
    if (!e) return;
    rt_source_set_extent(e->rt, s, width, height);
    bwa_source_desc* d = src_desc_slot(e, s);
    if (d && isfinite(width) && isfinite(height)) {
        d->spread        = width  < 0.f ? 0.f : (width  > 1.f ? 1.f : width);
        d->extent_height = height < 0.f ? 0.f : (height > 1.f ? 1.f : height);  /* never "unset" */
    }
}

void bwa_source_set_attenuation_override(bwa_engine* e, bwa_source s,
                                         float ref_dist, float rolloff, float min_gain) {
    if (!e) return;
    rt_source_set_attenuation(e->rt, s, ref_dist, rolloff, min_gain);
    bwa_source_desc* d = src_desc_slot(e, s);
    if (d && isfinite(ref_dist) && isfinite(rolloff) && isfinite(min_gain)) {
        if (ref_dist <= 0.f) { d->atten_ref_dist = 0.f; d->atten_rolloff = 0.f; d->atten_min_gain = 0.f; }
        else {
            d->atten_ref_dist = ref_dist;
            d->atten_rolloff  = rolloff  < 0.f ? 0.f : rolloff;
            d->atten_min_gain = min_gain < 0.f ? 0.f : (min_gain > 1.f ? 1.f : min_gain);
        }
    }
}

void bwa_source_set_orientation(bwa_engine* e, bwa_source s, float qx, float qy, float qz, float qw) {
    if (!e) return;
    /* Same treatment as the listener quaternion, for the same reason: frame_qrot assumes a UNIT
     * quat, so a finite but large one overflows it and a non-finite one poisons the forward axis
     * that feeds the sim. Reject non-finite, normalize the rest, degenerate falls back to
     * identity (which points the dipole at room-ahead). */
    float q4[4] = { qx, qy, qz, qw }, f[3];
    if (!bwa_quat_unit(q4)) return;
    frame_qrot(q4, BWA_ROOM_AHEAD, f);
    uint16_t idx = (uint16_t)(s & 0xFFFFu);
    if (idx < BWA_VOICE_SLOTS) { e->src_fwd[idx][0]=f[0]; e->src_fwd[idx][1]=f[1]; e->src_fwd[idx][2]=f[2]; }
#ifdef BWA_HAVE_STEAMAUDIO
    if (e->scene) { steam_scene_set_orientation(e->scene, s, f[0], f[1], f[2]); return; }
#endif
    /* no sim: keep the rt MANUAL dipole tracking the orientation. Only sources that actually have a
     * pattern enqueue (this is per-frame-safe; an omni source should not pay a command per frame). */
    if (idx < BWA_VOICE_SLOTS && e->src_dirw[idx] > 0.f)
        rt_source_set_directivity_manual(e->rt, s, f, e->src_dirw[idx], e->src_dirp[idx]);
}

void bwa_source_set_directivity(bwa_engine* e, bwa_source s, float weight, float power) {
    if (!e) return;
    if (!isfinite(power)) return;               /* never clamped anywhere; goes raw into the sim */
    if (!(weight > 0.f)) weight = 0.f; else if (weight > 1.f) weight = 1.f;   /* NaN-safe */
    uint16_t idx = (uint16_t)(s & 0xFFFFu);
    /* GENERATION-GATED like every other per-source setter (invariant 5). The rt and sim calls below
     * drop a stale handle on their own, but this CACHE is now read by bwa_source_apply (to skip a
     * matching pattern) and by bwa_source_get_desc, so an ungated write from a stale handle would
     * outlive its source: the slot's NEXT occupant would inherit the value, apply would conclude
     * "already matches" and skip a real change, and the readback would report a pattern the mixer
     * is not rendering. Silent, and invisible to anyone reading the setter alone. */
    if (!src_desc_slot(e, s)) return;                                /* stale/destroyed: drop it */
    e->src_dirw[idx] = weight; e->src_dirp[idx] = power;
#ifdef BWA_HAVE_STEAMAUDIO
    if (e->scene) { steam_scene_set_directivity(e->scene, s, weight, power); return; }
#endif
    /* no sim (no SDK, or SDK without a scene): the rt core evaluates the same weighted dipole on
     * the audio thread per block — walk-correct directivity from pure math. weight 0 disables. */
    rt_source_set_directivity_manual(e->rt, s, (idx < BWA_VOICE_SLOTS) ? e->src_fwd[idx] : BWA_ROOM_AHEAD,
                                     weight, power);
}

void bwa_source_set_directivity_preset(bwa_engine* e, bwa_source s, bwa_directivity pattern) {
    float weight = 0.0f, power = 1.0f;
    if      (pattern == BWA_DIR_CARDIOID) weight = 0.5f;
    else if (pattern == BWA_DIR_FIGURE8)  weight = 1.0f;   /* OMNI -> weight 0 (off) */
    bwa_source_set_directivity(e, s, weight, power);
}

float bwa_source_get_directivity(bwa_engine* e, bwa_source s) {
    return e ? rt_get_directivity(e->rt, s) : 1.0f;
}

/* ---- source configuration (bwa_source_kind / bwa_source_desc; see the header for the design) ----
 *
 * Same three-way honesty rule bwa_tuning_preset follows, and the answer comes out weaker here:
 * NOTHING in this table is measured. A kind differs from BWA_SRC_DEFAULT only where a doc already
 * argues the case, and every other field sits at the engine default. Where a value had to be
 * picked, it is an ENDPOINT the ABI already names (1 = wide, 255 = protected, rolloff 0 = constant
 * level) rather than a tuned middle number, because a middle number here would be opinion wearing
 * a measurement's clothes. */

/* Clamp every field to the range the individual setters clamp it to. IDEMPOTENT by construction,
 * which is what makes get_desc -> apply a no-op: the shadow only ever holds sanitized values, so a
 * round-trip re-applies exactly what is already there. Both writers (this and rt_source_apply_cfg)
 * must agree, so keep the two lists in step. Non-finite is not clamped here - bwa_source_apply
 * refuses it outright - but the guards are written NaN-safe anyway, because bwa_source_preset and
 * the reset path also come through. */
static void src_desc_sanitize(bwa_source_desc* d) {
    d->gain     = (!isfinite(d->gain) || d->gain < 0.f) ? 0.f
                : (d->gain > BWA_MAX_GAIN ? BWA_MAX_GAIN : d->gain);
    d->pitch    = !isfinite(d->pitch) ? 1.f
                : (d->pitch < 0.25f ? 0.25f : (d->pitch > 4.f ? 4.f : d->pitch));
    d->priority = d->priority < 0 ? 0 : (d->priority > 255 ? 255 : d->priority);
    d->group    = d->group < BWA_GROUPS ? d->group : 0;
    d->spread   = (!isfinite(d->spread) || d->spread < 0.f) ? 0.f
                : (d->spread > 1.f ? 1.f : d->spread);
    d->extent_height = (!isfinite(d->extent_height) || d->extent_height < 0.f) ? -1.f
                     : (d->extent_height > 1.f ? 1.f : d->extent_height);   /* < 0 = isotropic */
    d->size_m   = (!isfinite(d->size_m) || d->size_m < 0.f) ? 0.f : d->size_m;
    d->reverb_send = (!isfinite(d->reverb_send) || d->reverb_send < 0.f) ? 0.f
                   : (d->reverb_send > BWA_MAX_GAIN ? BWA_MAX_GAIN : d->reverb_send);
    /* the attenuation override travels as a unit: a ref that does not enable it zeroes the rest,
     * so two descs that both mean "no override" compare equal */
    if (!isfinite(d->atten_ref_dist) || d->atten_ref_dist <= 0.f) {
        d->atten_ref_dist = 0.f; d->atten_rolloff = 0.f; d->atten_min_gain = 0.f;
    } else {
        d->atten_rolloff  = (!isfinite(d->atten_rolloff) || d->atten_rolloff < 0.f) ? 0.f : d->atten_rolloff;
        d->atten_min_gain = (!isfinite(d->atten_min_gain) || d->atten_min_gain < 0.f) ? 0.f
                          : (d->atten_min_gain > 1.f ? 1.f : d->atten_min_gain);
    }
    /* directivity mirrors bwa_source_set_directivity, which clamps the WEIGHT and only requires the
     * power to be finite (the sim takes it raw; rt's manual dipole clamps it at its own boundary).
     * Clamping the power here as well would break the round-trip against a source configured
     * through the individual setter. */
    d->directivity_weight = !(d->directivity_weight > 0.f) ? 0.f
                          : (d->directivity_weight > 1.f ? 1.f : d->directivity_weight);
    if (!isfinite(d->directivity_power)) d->directivity_power = 1.f;
    for (int i = 0; i < 4; ++i) d->reserved[i] = 0;
}

/* `glide` took a padding byte: a client built against the header before it hands over the same
 * struct_size, and the byte it never wrote is the zero bwa_source_preset put there. */
_Static_assert(offsetof(bwa_source_desc, reserved) == 68 && sizeof(bwa_source_desc) == 84,
               "bwa_source_desc changed size or layout: that is an ABI break, bump the major version");

void bwa_source_preset(bwa_source_kind kind, bwa_source_desc* out) {
    if (!out) return;
    memset(out, 0, sizeof *out);
    out->struct_size = (uint32_t)sizeof(bwa_source_desc);

    /* BWA_SRC_DEFAULT IS the engine's own per-source defaults, field for field (rt.c's
     * CMD_SRC_CREATE and alloc_handle). Nothing asserts that today: if you move a default there,
     * move it here too - src_desc_reset seeds the readback shadow from this call. */
    out->gain               = 1.f;
    out->pitch              = 1.f;
    out->priority           = 128;    /* alloc_handle's defined default for every slot */
    out->group              = 0;
    out->spread             = 0.f;
    out->extent_height      = -1.f;   /* isotropic (rt: spread_h < 0) */
    out->size_m             = 0.f;
    out->reverb_send        = 1.f;    /* full wet-send level, gated by `reverb` */
    out->atten_ref_dist     = 0.f;    /* no override: the layout's curve */
    out->directivity_weight = 0.f;    /* omni */
    out->directivity_power  = 1.f;
    /* every bool stays false: the engine's per-source effects are all opt-in. That includes glide
     * in every kind: it changes WHEN a committed position is heard, which a preset must not do. */

    switch (kind) {
    case BWA_SRC_PROP:
        /* A physical object in a walkable room. INTENT, from the header's own arguments: proximity
         * is "the missing half of distance" in a volume you can walk up to, air absorption is what
         * distance does to timbre, and a real object is occluded by real geometry and excites the
         * room (wetter far, drier near). Doppler stays OFF: the header calls it best for fast
         * movers and subtle for slow ones, and "prop" says nothing about speed - turn it on for the
         * ones that move. Early reflections stay off too: they need a room AND cost O(N) in
         * sources, so they are an explicit per-source opt-in, not something a preset spends. */
        out->proximity       = true;
        out->air_absorption  = true;
        out->occlusion       = true;
        out->reverb          = true;
        out->reverb_distance = true;
        break;
    case BWA_SRC_VOICE:
        /* Dialog. Same room behavior as a prop, minus the effects that trade intelligibility for
         * realism (air absorption dulls a distant line; proximity is a walk-up cue a talker rarely
         * gets). INTENT. Priority is the ABI's own "protected" endpoint, not a tuned number: a full
         * pool must drop an effect before it drops a line. Directivity stays OMNI even though a
         * mouth is a cardioid, because a pattern without an ORIENTATION aims at room-ahead and the
         * orientation is per-frame - a preset that quietly nulls an un-aimed source is a trap. */
        out->priority        = 255;
        out->occlusion       = true;
        out->reverb          = true;
        out->reverb_distance = true;
        break;
    case BWA_SRC_AMBIENCE:
        /* A layer that must not collapse to a point. spread 1 is the ABI's documented WIDE
         * endpoint, not a tuned width - dial it down, or use size_m for a physical extent that
         * holds as the listener walks. No reverb send: ambience content usually already carries its
         * space, and sending it to the shared bed double-counts, the same argument that keeps the
         * CAVE room itself out of the image-source model. */
        out->spread = 1.f;
        break;
    case BWA_SRC_UI:
        /* Non-diegetic. It should not obey the room at all, and the ABI already has the exact tool:
         * an attenuation override with rolloff 0 is "constant level at any distance, a direction-only
         * cue that never fades". 1 m is the canonical reference distance, and min_gain 1 keeps the
         * floor out of the way. Priority 255 for the same reason as VOICE. */
        out->priority       = 255;
        out->atten_ref_dist = 1.f;
        out->atten_rolloff  = 0.f;
        out->atten_min_gain = 1.f;
        break;
    default: break;                   /* BWA_SRC_DEFAULT, and anything unknown, resolves here */
    }
    src_desc_sanitize(out);
}

/* Shared by apply and create_desc - create_desc must not allocate a voice for a desc it will
 * refuse, so the whole check runs before anything is created. */
static bool src_desc_check(bwa_engine* e, const bwa_source_desc* d, const char* who) {
    char msg[256];
    if (!d || d->struct_size != (uint32_t)sizeof(bwa_source_desc)) {
        snprintf(msg, sizeof msg,
                 "%s: NULL or wrong-sized bwa_source_desc. This struct's zero is NOT its default "
                 "(a zero-filled one means gain 0 and pitch 0), so start from bwa_source_preset and "
                 "edit what you disagree with.", who);
        set_error(e, msg);
        return false;
    }
    if (!(isfinite(d->gain) && isfinite(d->pitch) && isfinite(d->spread) &&
          isfinite(d->extent_height) && isfinite(d->size_m) && isfinite(d->reverb_send) &&
          isfinite(d->atten_ref_dist) && isfinite(d->atten_rolloff) && isfinite(d->atten_min_gain) &&
          isfinite(d->directivity_weight) && isfinite(d->directivity_power))) {
        snprintf(msg, sizeof msg,
                 "%s: a bwa_source_desc field is NaN or infinite. Out-of-range FINITE values clamp "
                 "to the documented range; non-finite ones are a caller bug and refuse the whole "
                 "apply rather than land half a configuration.", who);
        set_error(e, msg);
        return false;
    }
    return true;
}

bool bwa_source_apply(bwa_engine* e, bwa_source s, const bwa_source_desc* d) {
    if (!e) return false;
    /* no clear_error here, deliberately: this is a PER-FRAME call, and the lifecycle contract
     * (bw_audio.h) says only the lifecycle/load-class calls clear. A per-frame call that clears
     * would wipe an error the caller has not read yet. Same as bwa_apply_tuning. */
    if (!src_desc_check(e, d, "bwa_source_apply")) return false;

    bwa_source_desc cfg = *d;
    src_desc_sanitize(&cfg);

    /* Same guard bwa_source_set_early_reflections applies, and the same reason: the ISM has nothing
     * to mirror against without a room. Report it, drop THAT field, and let the rest land - the
     * call still succeeded, so the return stays true (bwa_last_error carries the degradation, the
     * documented pattern for a call that succeeds but gives something up). */
    if (cfg.early_reflections && !e->ism_room.valid) {
        cfg.early_reflections = false;
        set_error(e, "bwa_source_apply: early reflections need a room - call bwa_scene_set_box (or "
                     "bwa_scene_set_ground) first. The rest of the desc was applied.");
    }

    /* Liveness comes from rt, not from the shadow: a STOLEN voice's slot is recycled by the event
     * drain, which engine.c never sees, so the shadow can still be claimed by a handle rt has
     * already retired. rt would drop the command anyway; checking here keeps the shadow from
     * recording a configuration that never happened. */
    if (!rt_source_live(e->rt, s)) return true;   /* stale handle: the documented silent no-op */
    bwa_source_desc* sh = src_desc_slot(e, s);

    /* ONE ring command for the fifteen knobs the audio thread owns. */
    RtSrcCfg rc;
    rc.gain              = cfg.gain;
    rc.pitch             = cfg.pitch;
    rc.spread            = cfg.spread;
    rc.extent_h          = cfg.extent_height;
    rc.size_m            = cfg.size_m;
    rc.reverb_send       = cfg.reverb_send;
    rc.atten_ref         = cfg.atten_ref_dist;
    rc.atten_rolloff     = cfg.atten_rolloff;
    rc.atten_min         = cfg.atten_min_gain;
    rc.group             = cfg.group;
    rc.doppler           = cfg.doppler;
    rc.air               = cfg.air_absorption;
    rc.loudness_comp     = cfg.loudness_comp;
    rc.proximity         = cfg.proximity;
    rc.early_reflections = cfg.early_reflections;
    rc.reverb            = cfg.reverb;
    rc.reverb_distance   = cfg.reverb_distance;
    rc.pathing           = cfg.pathing;
    rc.glide             = cfg.glide;
    rt_source_apply_cfg(e->rt, s, &rc);

    /* The rest never travels the ring: steal priority is control-side state, and occlusion +
     * directivity are sim gates that branch on whether a scene exists. */
    rt_source_set_priority(e->rt, s, cfg.priority);
    bwa_source_set_occlusion(e, s, cfg.occlusion);
    /* Directivity cannot ride the cfg command (it needs the control-side forward-axis cache and the
     * sim/no-sim branch), so it is the one call that CAN cost a second ring slot. Skip it when the
     * pattern already matches, which is the omni case every ordinary source is in - so an apply on
     * a plain source stays exactly one command. */
    { uint16_t idx = (uint16_t)(s & 0xFFFFu);
      if (idx >= BWA_VOICE_SLOTS ||
          e->src_dirw[idx] != cfg.directivity_weight || e->src_dirp[idx] != cfg.directivity_power)
          bwa_source_set_directivity(e, s, cfg.directivity_weight, cfg.directivity_power);
#ifdef BWA_HAVE_STEAMAUDIO
      if (e->path) {                            /* register/enable in the pathing sim with the tracked pos */
          float zero[3] = { 0.f, 0.f, 0.f };
          steam_path_set_source(e->path, s, (idx < BWA_VOICE_SLOTS) ? e->src_pos[idx] : zero, cfg.pathing);
      }
#endif
    }

    if (sh) *sh = cfg;   /* the readback shadow holds only sanitized values (see src_desc_sanitize) */
    return true;
}

bool bwa_source_get_desc(bwa_engine* e, bwa_source s, bwa_source_desc* out) {
    if (!e || !out) return false;
    const bwa_source_desc* sh = src_desc_slot(e, s);
    /* rt_source_live for the same reason bwa_source_apply checks it: a stolen voice's slot is
     * recycled behind engine.c's back, so the shadow alone would report a dead source's settings. */
    if (!sh || !rt_source_live(e->rt, s)) return false;   /* stale/destroyed: nothing to report */
    *out = *sh;
    /* directivity lives in the control-side cache the sim path shares, so read it from there rather
     * than keep a third copy that could disagree with what bwa_source_set_directivity published */
    { uint16_t idx = (uint16_t)(s & 0xFFFFu);
      out->directivity_weight = e->src_dirw[idx];
      out->directivity_power  = e->src_dirp[idx]; }
    out->struct_size = (uint32_t)sizeof(bwa_source_desc);
    return true;
}

bwa_source bwa_source_create_desc(bwa_engine* e, const bwa_source_desc* d) {
    if (!e) return 0;
    clear_error(e);
    if (!src_desc_check(e, d, "bwa_source_create_desc")) return 0;   /* check BEFORE the voice exists */
    bwa_source s = bwa_source_create(e);
    if (s == 0) { set_error(e, "bwa_source_create_desc: no voice available"); return 0; }
    bwa_source_apply(e, s, d);
    return s;
}

/* ---- listener ---- */

void bwa_set_listener_pose(bwa_engine* e, float px, float py, float pz,
                                       float qx, float qy, float qz, float qw) {
    if (!e) return;
    const float p[3] = { px, py, pz };
    const float q[4] = { qx, qy, qz, qw };
    rt_set_listener(e->rt, p, q);
}


void bwa_get_listener_pose(bwa_engine* e, float p[3], float q[4]) {
    if (!e || !p || !q) return;
    rt_read_pose(e->rt, p, q);
}

/* ---- frame boundary ---- */

/* everything a commit does ahead of the commit command itself; bwa_commit and bwa_commit_stamped share it */
static void commit_pump(bwa_engine* e) {
    /* Adopt finished async decodes BEFORE the commit, so a load that landed this frame is bound to
     * its waiting voice within the same frame boundary the rest of the pose/position state gets. */
    assets_pump(e->assets);
    /* The publish above may have dropped a held play whose asset landed as the other kind. That
     * happens long after the call that issued it returned, and a client that never polls readiness
     * would otherwise only hear silence, so report it here: the drop is rare enough that one notice
     * per drop costs nothing, and this is the frame boundary every client already crosses. */
    const uint64_t kind_drops = rt_held_kind_drops(e->rt);
    if (kind_drops != e->kind_drops_seen) {
        e->kind_drops_seen = kind_drops;
        set_error(e, "bwa_commit: an async asset landed as the other kind than the play that was waiting on it "
                     "(a bed on a point source, or a mono asset on a bed) - the play was dropped, not bound");
    }
}

void bwa_commit(bwa_engine* e) {
    if (!e) return;
    commit_pump(e);
    /* Stamp the commit with when it was made, so the Doppler target follows this thread's frame
     * timing and not the block boundaries (rt_commit_stamped). Not before start: those commits all
     * drain in the first block, however far apart they were made. Not on the manual sink: its
     * caller pumps the blocks, so the block a commit drains in IS its time, and a wall clock
     * would make an offline render differ from run to run. */
    uint64_t stamp = 0;
    if (e->started && bwa_get_sink_type(e) != BWA_SINK_MANUAL) { stamp = os_monotonic_ns(); if (!stamp) stamp = 1; }
    rt_commit_stamped(e->rt, stamp);
}

/* The client's time becomes a ns stamp RELATIVE TO THE FIRST TIME SEEN, plus a bias. Relative,
 * because the reading itself times 1e9 leaves an integer's range at 9.2e9 s, while the difference
 * of two readings loses nothing the readings had: it is exact when they are within a factor of 2
 * of each other (Sterbenz), which two readings of a clock at 1e9 s always are, and otherwise it is
 * rounded to its own last bit, finer than either reading's. What a double cannot hold is the
 * reading: 0.1 us at 1e9 s. Biased, so that the one stamp the core reads as "no stamp", 0, is out of
 * reach: BWA_COMMIT_STAMP_SPAN_S bounds the offset (the finite check is not a range check: 1e300 is
 * finite and its difference from anything is not a ns count), and the assert below is the whole
 * guarantee. No test renders it: without the bias only a time EQUAL to the first one would read 0
 * and make that commit a plain bwa_commit. That is the first commit itself, which would start the
 * clock one commit later, and a clock that came back to its first reading, which has stepped and
 * restarts the Doppler playout anyway. Past the span the time is a
 * new clock: the base moves there and the epoch the core sees changes, which it renders as a gap. */
#define BWA_COMMIT_STAMP_BIAS_NS  ((uint64_t)1 << 62)
#define BWA_COMMIT_STAMP_SPAN_S   1000000000            /* an integer, for the assert; compared as a double */
_Static_assert((uint64_t)BWA_COMMIT_STAMP_SPAN_S * 1000000000u + 1u < BWA_COMMIT_STAMP_BIAS_NS,
               "an offset inside the span must leave the biased stamp above 0 and below 2^63");

void bwa_commit_stamped(bwa_engine* e, double frame_time_seconds) {
    if (!e) return;
    /* Before start the time is dropped, like bwa_commit's own stamp: no block has rendered, so
     * every commit made so far drains in the first one and there is no audio clock to place a
     * time against. A time that is not finite is not a time. Either way the commit still lands,
     * as bwa_commit. */
    if (!e->started || !isfinite(frame_time_seconds)) { bwa_commit(e); return; }
    commit_pump(e);
    if (!e->cst_have || !(fabs(frame_time_seconds - e->cst_base) <= BWA_COMMIT_STAMP_SPAN_S)) {
        e->cst_base = frame_time_seconds; e->cst_have = true; e->cst_epoch++;
    }
    const int64_t off_ns = (int64_t)llround((frame_time_seconds - e->cst_base) * 1e9);
    rt_commit_client(e->rt, BWA_COMMIT_STAMP_BIAS_NS + (uint64_t)off_ns, e->cst_epoch);
}
