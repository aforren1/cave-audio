/*
 * flyby_mod_test.c: GLIDE, a source placed BETWEEN its commits (bwa_source_set_glide; rt.c,
 * Voice.pos_play).
 *
 * A client commits positions once per video frame. A source renders at its committed position, so
 * every gain target moves once per commit, ramps over one block and then holds: a staircase at the
 * frame rate. On a tone that is amplitude modulation, sidebands at the frame rate around the
 * carrier. That is the default and stays the contract: a commit lands on the next block. A GLIDE
 * source is placed every block on the path through its commits, at the placement clock's time.
 *
 * THE INSTRUMENT is the one the defect was found with: a 1 kHz tone flies the playground's fly-by
 * (x from -7 m to 7 m and back in 3.6 s, 0.8 m in front of the listener, about 7.8 m/s), and at
 * each closest approach an 8192-sample Blackman-Harris window gives the power more than 29 Hz from
 * the carrier against the power within 29 Hz of it, in dBc, summed over the output channels. A
 * frozen source scores perfectly on that, so each glide row must also MOVE (pan_span, pass_motion).
 *
 * What is pinned (the bare core on the default grid unless said, manual pumping, deterministic):
 *   1. the fly-by with glide on against glide off on the same schedule, and that glide off is the
 *      committed position in every block
 *   2. a path that TURNS (an orbit): the position each block was solved at, against the exact
 *      orbit at the best-fit lag. A straight line at constant speed is exact on any chord, so the
 *      fly-by alone would pass an interpolation across the wrong knots.
 *   3. on a steady client the Doppler target ends each block where the gains were solved
 *   4. a scene where nothing moves renders the same bits with glide on and off and solves as
 *      often; a glide source that comes to rest lands on the committed render, and on -0 as -0
 *   5. the listener is live for every voice: a glide source at rest under a moving listener
 *      (committed or tracked) is a step source to the bit, a listener teleport past one is no
 *      louder than its ends, a source and the listener moved together past the jump line land
 *      together, and a source that RIDES a committed listener trails it (the cost, with bounds)
 *   6. a source moved across the room and played in one frame starts at its commit's position;
 *      a pooled Doppler source moved under the jump line and played reads glide off's pitch
 *   7. the jump rule: over 100 m/s lands at once (a teleport through the head is never louder
 *      than its ends), under it glides
 *   8. the play rule: a retrigger of a heard glide voice joins the motion, every other play starts
 *      on its commit (each term of "heard" has a case, and the first play's hold is measured); a
 *      second play in one drain joins only when the first did (twice in a frame, play-commit-play,
 *      a retrigger behind deep pulls read by pitch, play-stop-play, two cold plays); a new source
 *      in a reused slot starts on its commit; glide on and off in mid-flight; after rt_set_layout
 *      the placement clock starts afresh (8c)
 *   9. the placement is back near its steady delay half a second after a 100 ms hitch
 *  10. the public ABI: bwa_source_set_glide, bwa_source_desc.glide, off by default, off = a step
 *  11. gains ramp: a teleport's largest sample-to-sample step is a one-block ramp's
 *
 *   test_flyby_mod                         the checks
 *   test_flyby_mod --report [layout.json]  no checks: schedules x panners on the core's bus, glide off against on
 *   test_flyby_mod --events                no checks: steps, teleports, a hitch, plays of a glide source
 *   test_flyby_mod --table [layout.json] [wav dir]
 *                                          no checks: the public ABI on the manual sink, every profile,
 *                                          30 / 60 / 120 Hz and a commit per block, Doppler and glide off
 *                                          and on. FLY_PHASE=<s> shifts the path against the frames,
 *                                          FLY_PROFILE=<name> prints one profile.
 *   test_flyby_mod --hash [layout.json]    no checks: hashes of glide-off scenes through the public ABI.
 *                                          It calls nothing this change added, so the same executable
 *                                          beside an older bw_audio.dll prints that build's hashes.
 *   test_flyby_mod --live [layout.json]    no checks: the fly-by in REAL TIME on the null sink, a 60 Hz
 *                                          loop on this thread, so bwa_commit carries the engine's own
 *                                          stamp (the manual sink has none). Public calls only.
 */
#include "bw_audio.h"
#include "core/rt.h"
#include "core/layout.h"
#include "tracking/pose.h"            /* check_listener publishes a tracked pose through the seqlock */
#include "dsp/fft.h"
#include "os/os.h"                    /* --live only: the control loop's clock and its sleep */
#include "dr_wav.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>          /* GetProcAddress: see glide_fn */
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define SR     48000u
#define F0     1000.0
#define AMP    0.25
#define WIN    8192
#define GUARD  29.0                    /* Hz: the carrier's own band (the window's main lobe and the pass's slow AM) */
/* With image sources on, the modulation is counted from here out instead. Each image is the tone
 * at its own Doppler shift (a wall's image moves against the source: up to 23 Hz at 7.8 m/s), and
 * the window spreads those lines past the 29 Hz guard, so a commit per block reads -29.5 dBc of
 * "modulation" that is the reflections themselves. A staircase at 60 Hz has lines at every
 * multiple of 60, and from 100 Hz out there is nothing else. */
#define GUARD_ISM  100.0

/* Features whose target derives from the source's position, each on its own source in its own run */
enum { F_NONE, F_DIRECTIVITY, F_ISM, F_SIZE, F_ATTEN, F_AIR, F_MDAP, F_SPECTRAL, F_NEAR, F_HOLE, F_CAP, F_EXTRA, F_COUNT };
static const char* const FEAT_NAME[F_COUNT] = { "plain", "manual directivity", "image sources", "metric size",
                                                "attenuation override", "air + loudness + proximity",
                                                "spread, MDAP ring", "spread, spectral", "near spread", "hole spread",
                                                "dual-band + CAP", "an extra listener" };

/* The thresholds, each beside the figure it was set from (the default grid, MSVC x64, 2026-12-09).
 * The fly-by's are tables over [panner][Doppler][frame time]: the worst pass with glide on
 * must be under FLY_ON, and the mean must sit FLY_GAIN under the committed staircase's mean.
 *   measured, worst pass on / mean off:
 *     DBAP   Doppler off  no stamp -57.6 / -35.4   frame time -77.5 / -35.4
 *            Doppler on   no stamp -48.3 / -35.3   frame time -48.8 / -35.3
 *     SPCAP  Doppler off  no stamp -50.1 / -27.9   frame time -69.1 / -27.9
 *            Doppler on   no stamp -46.7 / -27.8   frame time -47.3 / -27.8
 *     VBAP   Doppler off  no stamp -35.7 / -24.2   frame time -37.0 / -24.2
 *            Doppler on   no stamp -34.1 / -24.2   frame time -35.3 / -24.2
 * Three floors show in it. No stamp is the manual sink's bwa_commit: the frame times are rounded
 * to the block, so the path is right and its timing is not. Doppler on, the tone itself sweeps
 * 220 Hz/s through the window (a commit per block reads -52 there). And VBAP's gains have a
 * corner at every triangle edge: a commit per block reads -37 on this pass, so -37 is all the
 * glide can reach. */
static const double FLY_ON[3][2][2]   = { { { -54.0, -72.0 }, { -45.0, -45.0 } },
                                          { { -46.0, -64.0 }, { -43.0, -43.0 } },
                                          { { -32.0, -33.0 }, { -31.0, -32.0 } } };
static const double FLY_GAIN[3][2][2] = { { {  18.0,  36.0 }, {  10.0,  10.0 } },
                                          { {  18.0,  36.0 }, {  14.0,  14.0 } },
                                          { {   8.0,   9.0 }, {   7.0,   8.0 } } };
/* the same fly-by with one position-driven feature on (DBAP, the frame's time), in F_* order from
 * F_DIRECTIVITY, then the direct-binaural field: worst pass on, and the gain over the staircase
 *   measured, worst pass on / mean off: directivity -68.5 / -32.7, image sources (from 100 Hz out)
 *   -65.0 / -47.7, metric size -76.1 / -32.0, attenuation override -72.4 / -34.1, air + loudness +
 *   proximity -77.3 / -35.4, MDAP spread -79.4 / -34.6, spectral spread -78.2 / -34.0, near spread
 *   -76.5 / -32.2, hole spread -77.5 / -35.4 (the plain figures: this pass crosses no hole of the
 *   default grid, so that row pins nothing of its own), dual-band + CAP -74.7 / -34.2, an extra
 *   listener -67.9 / -33.9, the direct field -64.6 / -24.5. Each "on" figure is what a commit per
 *   block reads (directivity -70.9, the extra listener -70.8). */
static const double FEAT_ON[F_COUNT]   = { -63.0, -60.0, -70.0, -67.0, -71.0, -73.0, -72.0, -70.0, -71.0, -69.0, -62.0, -59.0 };
static const double FEAT_GAIN[F_COUNT] = {  30.0,  12.0,  36.0,  30.0,  34.0,  36.0,  36.0,  36.0,  34.0,  32.0,  28.0,  32.0 };
#define HOLE_ON_DBC         (-37.5)    /* the pass under the dome with the hole floor on, worst pass: -39.3. The staircase reads
                                        * -28.9, and with only the hole floor left on the committed bearing it is -35.6. */
#define HOLE_GAIN_DB        8.5
#define FLY_OFF_DBC         (-38.0)    /* the committed staircase, mean of the passes: it must stay visible (DBAP -35.4) */
#define ORBIT_ON_M          0.003      /* orbit, solve position against the exact path, rms: 1.73 and 2.07 mm */
#define ORBIT_ON_NOSTAMP_M  0.013      /* the same with the frame times rounded to the block: 9.55 mm */
#define ORBIT_OFF_M         0.025      /* the staircase's, which must stay visible: 34 mm */
#define ORBIT_BOW_M         0.0013     /* how far inside the orbit a solve position may sit: one frame's chord bows 1.16 mm */
#define ORBIT_GAIN_DB       15.0       /* -33 to -56 dBc with no stamp, to -68 with one */
#define RIDER_MIN_M         0.020      /* a glide source riding 1 m ahead of a committed listener at 3 m/s trails it: its solved */
#define RIDER_MAX_M         0.060      /* offset is 34.85 mm off, rms, 56.3 at worst (17.43 and 28.1 at 1.5 m/s, where both bounds are halved) */
#define RIDER_DBC_LO        (-50.0)    /* ...and in the direct field, where a constant offset is constant gains (-87.8 dBc */
#define RIDER_DBC_HI        (-30.0)    /* with glide off), the trail reads -37.2 dBc at 3 m/s and -41.2 at 1.5 */
#define FLY_SPAN_M          13.5       /* the fly-by's solve positions must span this much of its 14 m */
#define ONE_PATH_M          0.0005     /* no stamp: the Doppler target's end against the gains' position, at most (0.14 mm) */
#define ONE_PATH_JIT_M      0.008      /* ...with stamps the two clocks may sit one lateness record apart (32 frames here: 4.7 mm) */
#define TELE_DB             0.05       /* a jump through the head: the loudest block on the way against rest (+0.00 dB; a glide is +18) */
#define LIFE_TOL_MM         6.0        /* a play on the motion: within this of the steady error (a frame of travel is 33 mm) */
#define ABI_ON_DBC          (-72.0)    /* the public ABI's fly-by with glide on, worst pass (-77.5) */
#define ABI_MOTION          0.5        /* ...and its bus pattern either side of a pass, 1 - cosine (0.92; 0 for a frozen source) */

static int fails;
#define CHECK(cond, ...) do { if (!(cond)) { ++fails; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

static const char* WAV_TONE = "bwa_flyby_tone.wav";
static const char* WAV_DC   = "bwa_flyby_dc.wav";

static int write_wav(const char* path, double freq, double amp, uint32_t frames) {
    drwav_data_format fmt = { drwav_container_riff, DR_WAVE_FORMAT_IEEE_FLOAT, 1, SR, 32 };
    drwav wav;
    if (!drwav_init_file_write(&wav, path, &fmt, NULL)) return 0;
    float* buf = (float*)malloc((size_t)frames * sizeof(float));
    if (!buf) { drwav_uninit(&wav); return 0; }
    for (uint32_t i = 0; i < frames; ++i) buf[i] = (float)(freq > 0.0 ? amp * sin(2.0 * M_PI * freq * i / SR) : amp);
    const drwav_uint64 w = drwav_write_pcm_frames(&wav, frames, buf);
    free(buf); drwav_uninit(&wav);
    return w == frames;
}
static int write_out_wav(const char* path, const float* planar, uint32_t nch, size_t ns) {
    drwav_data_format fmt = { drwav_container_riff, DR_WAVE_FORMAT_IEEE_FLOAT, nch, SR, 32 };
    drwav wav;
    if (!drwav_init_file_write(&wav, path, &fmt, NULL)) return 0;
    float* il = (float*)malloc(ns * nch * sizeof(float));
    if (!il) { drwav_uninit(&wav); return 0; }
    for (size_t i = 0; i < ns; ++i) for (uint32_t c = 0; c < nch; ++c) il[i * nch + c] = planar[(size_t)c * ns + i];
    drwav_write_pcm_frames(&wav, ns, il);
    free(il); drwav_uninit(&wav);
    return 1;
}

/* ---- the motion ---- */

typedef enum { P_FLYBY, P_ORBIT, P_STILL, P_STILL0 } Path;   /* STILL0: on the listener's x, written as -0 */
static double g_phase;                 /* FLY_PHASE: the path's phase against the frames, s */
static int g_fly_low;                  /* the fly-by passes 0.8 m UNDER the listener (the dome's open floor) */
#define ORBIT_R   1.5
#define ORBIT_HZ  0.75                 /* 7.07 m/s, 4.5 degrees of bearing per 60 Hz frame */
static double fly_x(double t) { const double u = fmod(t + g_phase + 36.0, 3.6) / 3.6; return u < 0.5 ? -7.0 + 28.0 * u : 7.0 - 28.0 * (u - 0.5); }
static void traj(Path p, double t, const float ref[3], double out[3]) {
    if (p == P_FLYBY)      { out[0] = ref[0] + fly_x(t); out[1] = ref[1] - (g_fly_low ? 0.8 : 0.0); out[2] = ref[2] + (g_fly_low ? 0.1 : 0.8); }
    else if (p == P_ORBIT) { const double a = 2.0 * M_PI * ORBIT_HZ * t;
                             out[0] = ref[0] + ORBIT_R * sin(a); out[1] = ref[1]; out[2] = ref[2] + ORBIT_R * cos(a); }
    else if (p == P_STILL) { out[0] = ref[0] + 1.25; out[1] = ref[1] + 0.5; out[2] = ref[2] + 0.75; }
    else                   { out[0] = -0.0; out[1] = ref[1]; out[2] = ref[2] - 1.0; }
}
/* the listener: still at the listening point, or on a 0.6 m circle around it: at 3 m/s (a run)
 * for moving = 1, at 1.5 m/s (a walk) for moving = 2 */
#define LIS_R   0.6
#define LIS_HZ  0.8
static void lis_at(int moving, double t, const float ref[3], double out[3]) {
    out[0] = ref[0]; out[1] = ref[1]; out[2] = ref[2];
    if (moving) { const double a = 2.0 * M_PI * LIS_HZ / moving * t; out[0] += LIS_R * sin(a); out[2] += LIS_R * (cos(a) - 1.0); }
}
#define RIGID_AHEAD 1.0                /* m: a RIGID source sits this far in front of the listener (room +z) */

/* ---- the scripted client: video frames stepped over audio blocks on a simulated wall clock ---- */

typedef enum { ST_NONE, ST_WALL, ST_CLIENT } Stamps;   /* NONE: bwa_commit on the manual sink (the block that drains it).
                                                        * WALL: when the commit was made (bwa_commit on a device).
                                                        * CLIENT: the frame's own time (bwa_commit_stamped). */
typedef struct {
    uint32_t nb;                /* block */
    uint32_t dev;               /* frames the device pulls at a time (0 = each block on time). The blocks of one
                                 * pull render together, and a commit waits for the next pull. */
    double   fps;
    int      perblock;          /* one commit per block, on the block: the smooth-motion ceiling */
    Stamps   stamps;
    double   late;              /* s: the commit is made a uniform 0..late after the frame it animated */
    double   hitch_at, hitch_every, hitch_len;   /* s: the frame at hitch_at (+ k hitch_every) takes hitch_len */
    Path     path;
    double   seconds;
    /* the engine */
    int      panner, doppler;
    int      glide;                              /* the source glides (bwa_source_set_glide) */
    int      reapply;                            /* ABI only: bwa_source_apply of the source's own desc every frame */
    double   phys;                               /* Hz: the source's position only changes on this tick (0 = every frame) */
    int      dop_snap;                           /* core only: rt_set_doppler_snapshots */
    int      lis_moves;                          /* the listener runs lis_at's circle (1: 3 m/s, 2: 1.5 m/s), committed with the source */
    int      rigid;                              /* the source rides RIGID_AHEAD in front of the listener (path is ignored) */
    int      direct;                             /* core only: the direct-binaural SH field is rendered and scored, not the bus
                                                  * (2 = with the per-voice taps, whose direction is recorded) */
    int      feat;                               /* core only: one F_* feature on the source */
    const char* layout;                          /* NULL = the default grid */
    bwa_profile profile;                         /* ABI only */
    const char* wav;                             /* the source asset (NULL = the tone) */
} Case;

typedef struct { double next_frame, next_made, next_hitch; uint32_t lcg; int evb; } Clock;
static double rnd(Clock* k) { k->lcg = k->lcg * 1664525u + 1013904223u; return k->lcg / 4294967296.0; }
static void clock_init(const Case* c, Clock* k) {
    memset(k, 0, sizeof *k); k->lcg = 99u; k->evb = -1;
    k->next_hitch = c->hitch_len > 0.0 ? c->hitch_at : 1e300;
}
/* 1 while a frame's commit is due at wall time `wall`: *ft the frame's own time, *made when it was committed */
static int clock_due(const Case* c, Clock* k, int b, double wall, double* ft, double* made) {
    if (c->perblock) { if (k->evb == b) return 0; k->evb = b; *ft = *made = wall; return 1; }
    if (k->next_made > wall) return 0;
    *ft = k->next_frame; *made = k->next_made;
    double step = 1.0 / c->fps;
    if (k->next_frame + step > k->next_hitch) { step = c->hitch_len; k->next_hitch += c->hitch_every > 0.0 ? c->hitch_every : 1e300; }
    k->next_frame += step;
    k->next_made = k->next_frame + (c->late > 0.0 ? rnd(k) * c->late : 0.0);
    return 1;
}
static double wall_of(const Case* c, int b) {
    const double dsp = (double)b * c->nb;
    return (c->dev && c->stamps != ST_NONE) ? floor(dsp / c->dev) * c->dev / SR : dsp / SR;
}

typedef struct {
    float*   x;                 /* planar output, [nch][ns] */
    uint32_t nch; size_t ns;
    float    ref[3];
    double   lag_ms;            /* the playout delay at the end (core only) */
    uint32_t solves;            /* gain solves in the whole run (core only) */
    /* core only, one row per block: where the block was solved (pan), where the Doppler target ended it
     * (dop), and the position of the newest commit drained before it (com) */
    float  (*pan)[3], (*dop)[3], (*com)[3];
    float  (*lcom)[3];          /* core only: the newest committed listener position at each block (the live one: every
                                 * voice is solved and mixed against it) */
    float  (*dir)[3];           /* core only, direct = 2: the per-voice tap's direction (RtDirectVoice.dir) */
    int      nblk;
} Out;
static void out_free(Out* o) { free(o->x); free(o->pan); free(o->dop); free(o->com); free(o->lcom); free(o->dir); memset(o, 0, sizeof *o); }
/* one frame of the scripted scene: where the listener and the source are at frame time t */
static void scene(const Case* c, double t, const float ref[3], double src[3], double lis[3]) {
    lis_at(c->lis_moves, t, ref, lis);
    if (c->rigid) { src[0] = lis[0]; src[1] = lis[1]; src[2] = lis[2] + RIGID_AHEAD; }
    else traj(c->path, c->phys > 0.0 ? floor(t * c->phys + 1e-9) / c->phys : t, ref, src);
}

/* ---- the bare core ---- */

static int render_core(const Case* c, Out* o) {
    static Layout L;
    memset(o, 0, sizeof *o);
    if (c->layout) { char err[256] = {0}; if (!layout_load(c->layout, SR, &L, err, sizeof err)) { printf("layout: %s\n", err); return 0; } }
    else layout_default(&L);
    const uint32_t nch = c->direct ? 16u : L.count;
    RtCore* rt = rt_create(8, 4, SR, L.count);
    if (!rt) return 0;
    rt_set_layout(rt, &L);
    if (c->direct) rt_set_direct_ambi(rt, c->direct);
    rt_set_limiter(rt, 0);                                   /* a limiter's gain is not what is measured */
    rt_set_panner(rt, c->panner);
    rt_set_doppler_snapshots(rt, c->dop_snap);
    char err[256] = {0};
    const uint32_t snd = rt_load_sound(rt, c->wav ? c->wav : WAV_TONE, err, sizeof err);
    if (!snd) { printf("load: %s\n", err); rt_destroy(rt); return 0; }
    const uint32_t h = rt_source_create(rt);
    if (c->glide) rt_source_set_glide(rt, h, true);
    const float q[4] = { 0, 0, 0, 1 };
    memcpy(o->ref, L.ref, sizeof o->ref);
    double p[3], lp[3]; scene(c, 0.0, o->ref, p, lp);
    float lf[3] = { (float)lp[0], (float)lp[1], (float)lp[2] };
    rt_set_listener(rt, lf, q);
    rt_source_set_pos(rt, h, (float)p[0], (float)p[1], (float)p[2]);
    if (c->doppler) rt_source_set_doppler(rt, h, true);
    if (c->feat == F_DIRECTIVITY) {                          /* a cardioid facing along the motion: the pass sweeps the pattern */
        const float fwd[3] = { 1.f, 0.f, 0.f };
        rt_source_set_directivity_manual(rt, h, fwd, 0.5f, 1.f);
    } else if (c->feat == F_ISM) {                           /* a room that holds the whole fly-by */
        IsmRoom room; memset(&room, 0, sizeof room);
        room.w = 16.f; room.h = 4.f; room.d = 16.f; room.valid = 1;
        for (int f = 0; f < ISM_FACES; ++f) for (int bnd = 0; bnd < 3; ++bnd) room.absorb[f][bnd] = 0.1f;
        rt_set_ism_room(rt, &room);
        rt_source_set_ism(rt, h, true);
    } else if (c->feat == F_SIZE)  rt_source_set_size(rt, h, 0.6f);
    else if (c->feat == F_ATTEN)   rt_source_set_attenuation(rt, h, 0.5f, 2.f, 0.f);
    else if (c->feat == F_AIR)     { rt_source_set_air_absorption(rt, h, true); rt_source_set_loudness_comp(rt, h, true); rt_source_set_proximity(rt, h, true); }
    else if (c->feat == F_MDAP)    { rt_set_spread_mode(rt, 1); rt_source_set_spread(rt, h, 0.3f); }
    else if (c->feat == F_SPECTRAL){ rt_set_spread_mode(rt, 2); rt_source_set_spread(rt, h, 0.3f); }
    else if (c->feat == F_NEAR)    rt_set_near_spread(rt, 1.5f);
    else if (c->feat == F_HOLE)    rt_set_hole_spread(rt, 1.f);
    else if (c->feat == F_CAP)     { rt_set_dual_band(rt, 1); rt_set_cap(rt, 1); }
    else if (c->feat == F_EXTRA)   { const float ex[3] = { o->ref[0] + 0.8f, o->ref[1], o->ref[2] - 0.5f }; rt_set_extra_listeners(rt, ex, 1); }
    rt_source_play(rt, h, snd, true);
    rt_commit(rt);

    const uint32_t nb = c->nb;
    const int total = (int)(c->seconds * SR / nb);
    o->nch = nch; o->ns = (size_t)total * nb; o->nblk = total;
    o->x = (float*)calloc(o->ns * nch, sizeof(float));
    o->pan = calloc((size_t)total, sizeof *o->pan); o->dop = calloc((size_t)total, sizeof *o->dop); o->com = calloc((size_t)total, sizeof *o->com);
    o->lcom = calloc((size_t)total, sizeof *o->lcom);
    o->dir = calloc((size_t)total, sizeof *o->dir);
    float* bus = (float*)malloc((size_t)L.count * nb * sizeof(float));
    bwa_timestamp ts; memset(&ts, 0, sizeof ts);
    Clock k; clock_init(c, &k);
    float last[3] = { (float)p[0], (float)p[1], (float)p[2] };
    for (int b = 0; b < total; ++b) {
        const double wall = wall_of(c, b);
        double ft, made;
        while (clock_due(c, &k, b, wall, &ft, &made)) {
            scene(c, ft, o->ref, p, lp);
            last[0] = (float)p[0]; last[1] = (float)p[1]; last[2] = (float)p[2];
            lf[0] = (float)lp[0]; lf[1] = (float)lp[1]; lf[2] = (float)lp[2];
            rt_source_set_pos(rt, h, last[0], last[1], last[2]);
            if (c->lis_moves) rt_set_listener(rt, lf, q);
            if (c->stamps == ST_NONE) rt_commit(rt);
            else if (c->stamps == ST_WALL) rt_commit_stamped(rt, (uint64_t)((made + 100.0) * 1e9));
            else rt_commit_client(rt, ((uint64_t)1 << 62) + (uint64_t)llround(ft * 1e9), 3u);
        }
        rt_render(rt, bus, nb, &ts);
        rt_source_render_pos(rt, h, o->pan[b], o->dop[b]);
        memcpy(o->com[b], last, sizeof last); memcpy(o->lcom[b], lf, sizeof lf);
        if (c->direct == 2) {
            const RtDirectVoice* dv = NULL;
            if (rt_direct_voices(rt, &dv) > BWA_H_IDX(h) && dv) memcpy(o->dir[b], dv[BWA_H_IDX(h)].dir, sizeof o->dir[b]);
        }
        const float* src = c->direct ? rt_direct_ambi(rt) : bus;
        for (uint32_t ch = 0; ch < nch; ++ch)
            memcpy(o->x + (size_t)ch * o->ns + (size_t)b * nb, src + (size_t)ch * nb, nb * sizeof(float));
    }
    o->lag_ms = rt_doppler_playout_lag(rt, NULL) / SR * 1e3;
    o->solves = rt_gain_solves(rt);
    free(bus);
    rt_source_destroy(rt, h); rt_commit(rt);
    rt_destroy(rt);
    return 1;
}

/* ---- the public ABI, on the manual sink ---- */

typedef void (*GlideFn)(bwa_engine*, bwa_source, bool);
static GlideFn glide_fn(void) {
#ifdef _WIN32
    /* by name, so this executable also loads beside a bw_audio.dll that predates the call
     * (--hash and --table compare two builds that way) */
    const HMODULE m = GetModuleHandleA("bw_audio.dll");
    return m ? (GlideFn)(void*)GetProcAddress(m, "bwa_source_set_glide") : NULL;
#else
    return bwa_source_set_glide;
#endif
}

static int render_abi(const Case* c, Out* o) {
    memset(o, 0, sizeof *o);
    bwa_desc d; memset(&d, 0, sizeof d);
    d.profile = c->profile; d.sample_rate = SR; d.block_size = c->nb; d.sink = BWA_SINK_MANUAL; d.layout_path = c->layout;
    bwa_engine* e = bwa_create(&d);
    if (!e) { printf("bwa_create: %s\n", bwa_last_error(NULL)); return 0; }
    if (bwa_start(e) != BWA_OK) { printf("bwa_start: %s\n", bwa_last_error(e)); bwa_destroy(e); return 0; }
    const bwa_sound snd = bwa_load_sound(e, c->wav ? c->wav : WAV_TONE);
    if (!snd) { printf("load: %s\n", bwa_last_error(e)); bwa_stop(e); bwa_destroy(e); return 0; }
    float q[4];
    bwa_get_listener_pose(e, o->ref, q);                     /* the layout's listening point */
    bwa_set_listener_pose(e, o->ref[0], o->ref[1], o->ref[2], 0.f, 0.f, 0.f, 1.f);
    bwa_set_panner(e, (bwa_panner)c->panner);
    const bwa_source h = bwa_source_create(e);
    double p[3], lp[3]; scene(c, 0.0, o->ref, p, lp);
    bwa_set_listener_pose(e, (float)lp[0], (float)lp[1], (float)lp[2], 0.f, 0.f, 0.f, 1.f);
    bwa_source_set_pos(e, h, (float)p[0], (float)p[1], (float)p[2]);
    if (c->doppler) bwa_source_set_doppler(e, h, true);
    if (c->glide) { const GlideFn f = glide_fn(); if (f) f(e, h, true); }
    bwa_source_play(e, h, snd, true);
    bwa_commit(e);

    const uint32_t nb = c->nb;
    const int total = (int)(c->seconds * SR / nb);
    Clock k; clock_init(c, &k);
    for (int b = 0; b < total; ++b) {
        const double wall = wall_of(c, b);
        double ft, made;
        while (clock_due(c, &k, b, wall, &ft, &made)) {
            scene(c, ft, o->ref, p, lp);
            bwa_source_set_pos(e, h, (float)p[0], (float)p[1], (float)p[2]);
            if (c->reapply) { bwa_source_desc sd; if (bwa_source_get_desc(e, h, &sd)) bwa_source_apply(e, h, &sd); }
            if (c->lis_moves) bwa_set_listener_pose(e, (float)lp[0], (float)lp[1], (float)lp[2], 0.f, 0.f, 0.f, 1.f);
            if (c->stamps == ST_CLIENT) bwa_commit_stamped(e, ft + 100.0); else bwa_commit(e);
        }
        uint32_t ch = 0, n = 0;
        const float* out = bwa_render_block(e, &ch, &n);
        if (!out || n != nb) { printf("render_block failed\n"); out_free(o); bwa_stop(e); bwa_destroy(e); return 0; }
        if (!o->x) { o->nch = ch; o->ns = (size_t)total * nb; o->x = (float*)calloc(o->ns * ch, sizeof(float)); }
        for (uint32_t cc = 0; cc < ch; ++cc)
            memcpy(o->x + (size_t)cc * o->ns + (size_t)b * nb, out + (size_t)cc * nb, nb * sizeof(float));
    }
    bwa_stop(e); bwa_destroy(e);
    return 1;
}

/* ---- the score ---- */

/* Power more than GUARD from the carrier against the power within it, in dB, in one window centered
 * on sample `mid`, summed over the channels. The carrier is the strongest bin near F0 of the summed
 * power spectrum (Doppler moves it a few Hz). */
static double mod_dbc_at(const Out* o, size_t mid, double guard) {
    static double re[WIN], im[WIN], pw[WIN / 2];
    if (mid < WIN / 2 || mid + WIN / 2 > o->ns) return 0.0;
    memset(pw, 0, sizeof pw);
    for (uint32_t ch = 0; ch < o->nch; ++ch) {
        const float* x = o->x + (size_t)ch * o->ns + mid - WIN / 2;
        for (int i = 0; i < WIN; ++i) {
            const double a = 2.0 * M_PI * i / (WIN - 1);
            const double w = 0.35875 - 0.48829 * cos(a) + 0.14128 * cos(2.0 * a) - 0.01168 * cos(3.0 * a);
            re[i] = x[i] * w; im[i] = 0.0;
        }
        fft(re, im, WIN, +1);
        for (int kk = 0; kk < WIN / 2; ++kk) pw[kk] += re[kk] * re[kk] + im[kk] * im[kk];
    }
    const double binhz = (double)SR / WIN;
    int kp = (int)(F0 / binhz);
    for (int kk = (int)((F0 - 100.0) / binhz); kk <= (int)((F0 + 100.0) / binhz); ++kk) if (pw[kk] > pw[kp]) kp = kk;
    double car = 0.0, mod = 0.0;
    for (int kk = 1; kk < WIN / 2; ++kk) { if (fabs((kk - kp) * binhz) <= GUARD) car += pw[kk]; else if (fabs((kk - kp) * binhz) > guard) mod += pw[kk]; }
    if (getenv("FLY_SPEC")) {                              /* debug: the strongest lines outside the guard */
        printf("    window at %.3f s, carrier bin %.1f Hz:", (double)mid / SR, kp * binhz);
        for (int r = 0; r < 6; ++r) { int bi = 1; double bv = -1.0;
            for (int kk = 1; kk < WIN / 2; ++kk) if (fabs((kk - kp) * binhz) > guard && pw[kk] > bv) { bv = pw[kk]; bi = kk; }
            printf("  %+.0f Hz %.1f", (bi - kp) * binhz, 10.0 * log10(bv / car)); pw[bi] = 0.0; }
        printf("\n");
    }
    return 10.0 * log10((mod + 1e-300) / (car + 1e-300));
}
/* The windows of a path: the fly-by's closest approaches from the second on (x = 0 at 0.9 s and every
 * 1.8 s after), one a second for the others. Returns the power mean in dB, and the worst window. */
static double mod_dbc(const Case* c, const Out* o, double* worst) {
    double sum = 0.0, w = -1e9; int n = 0;
    for (int kk = 1; kk < 64; ++kk) {
        const double t = c->path == P_FLYBY ? 0.9 + 1.8 * kk - g_phase : 1.5 + 1.0 * kk;
        size_t mid = (size_t)(t * SR);
        if (mid + SR / 2 > o->ns) break;
        /* The pass is RENDERED later than it was committed, by the playout delay (24 ms, and 107 ms
         * after a hitch), and a window off the pass's center puts the pass's own rise and fall
         * outside the guard: 61 ms off read -51 dBc on every panner alike, which was this and
         * not modulation. So each window is centered on the pass as rendered: the centroid of
         * the output power over the 0.8 s around the committed closest approach (the layouts
         * are mirror-symmetric in x, so the centroid is the closest approach). */
        if (c->path == P_FLYBY && !c->lis_moves) {
            const size_t a = mid - (size_t)(0.4 * SR), b = mid + (size_t)(0.4 * SR);
            double e = 0.0, et = 0.0;
            for (uint32_t ch = 0; ch < o->nch; ++ch) {
                const float* x = o->x + (size_t)ch * o->ns;
                for (size_t i = a; i < b; ++i) { const double p = (double)x[i] * x[i]; e += p; et += p * (double)(i - a); }
            }
            if (e > 0.0) mid = a + (size_t)(et / e + 0.5);
        }
        if (mid + WIN / 2 > o->ns) break;
        const double d = mod_dbc_at(o, mid, c->feat == F_ISM ? GUARD_ISM : GUARD);
        sum += pow(10.0, d / 10.0); ++n; if (d > w) w = d;
    }
    if (worst) *worst = w;
    return n ? 10.0 * log10(sum / n) : 0.0;
}

/* rms distance (m) between the position each block was solved at and the exact path `lag` seconds
 * before the block's end, at the lag that fits best. Skips the first second. */
static double pos_err(const Case* c, const Out* o, double* lag_out) {
    double best = 1e300, bl = 0.0;
    for (int pass = 0; pass < 2; ++pass) {
        const double lo = pass ? bl - 0.001 : 0.0, hi = pass ? bl + 0.001 : 0.200, st = pass ? 0.00005 : 0.001;
        for (double lag = lo; lag <= hi; lag += st) {
            double sq = 0.0; int n = 0;
            for (int b = (int)(1.0 * SR / c->nb); b < o->nblk; ++b) {
                double p[3]; traj(c->path, (double)(b + 1) * c->nb / SR - lag, o->ref, p);
                for (int q = 0; q < 3; ++q) { const double d = o->pan[b][q] - p[q]; sq += d * d; }
                ++n;
            }
            const double r = sqrt(sq / n);
            if (r < best) { best = r; bl = lag; }
        }
    }
    if (lag_out) *lag_out = bl;
    return best;
}

/* The orbit only: how far inside the circle the solve position gets, at most (m). It needs no lag
 * fit. A committed position is ON the circle (0). The chord between two neighboring commits bows
 * 1.16 mm inside it at 60 Hz. A chord across two frames (the wrong knots) bows 4.6 mm. */
static double orbit_bow(const Case* c, const Out* o) {
    double w = 0.0;
    for (int b = (int)(1.0 * SR / c->nb); b < o->nblk; ++b) {
        const double dx = o->pan[b][0] - o->ref[0], dz = o->pan[b][2] - o->ref[2];
        const double bow = ORBIT_R - sqrt(dx * dx + dz * dz);
        if (bow > w) w = bow;
    }
    return w;
}

/* A RIGID source: rms distance (m) between the offset each block was solved at (the solve position
 * less the live listener, which is the newest committed one here) and the offset the client
 * committed, and in *worst the largest. Skips the first second. */
static double rigid_err(const Case* c, const Out* o, double* worst) {
    double sq = 0.0, w = 0.0; int n = 0;
    for (int b = (int)(1.0 * SR / c->nb); b < o->nblk; ++b) {
        const double d[3] = { o->pan[b][0] - o->lcom[b][0], o->pan[b][1] - o->lcom[b][1], o->pan[b][2] - o->lcom[b][2] - RIGID_AHEAD };
        const double e2 = d[0]*d[0] + d[1]*d[1] + d[2]*d[2];
        sq += e2; ++n; if (e2 > w) w = e2;
    }
    if (worst) *worst = sqrt(w);
    return sqrt(sq / n);
}

static uint64_t fnv(const float* x, size_t n) {
    uint64_t h = 1469598103934665603ull;
    const unsigned char* p = (const unsigned char*)x;
    for (size_t i = 0; i < n * sizeof(float); ++i) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}

static Case base(void) {
    Case c; memset(&c, 0, sizeof c);
    c.nb = 256; c.fps = 60.0; c.seconds = 8.5; c.path = P_FLYBY; c.glide = 1; c.dop_snap = 1; c.profile = BWA_PROFILE_CAVE;
    return c;
}

/* ---- the checks ---- */

/* THE SCORE NEEDS A FLOOR ON THE MOTION. A source that never left its first position has no
 * sidebands at all, so the modulation figure alone passes a build that froze it (a review mutation
 * did exactly that). Two floors, one per harness. The core records where each block was solved:
 * the fly-by must span its 14 m. The public ABI has only the output: the per-channel level pattern
 * 0.3 s before a closest approach and 0.3 s after it must be two patterns (1 - their cosine; 0 for
 * a frozen source, and for any output whose channels do not tell left from right). */
static double pan_span(const Out* o) {
    float lo = 1e9f, hi = -1e9f;
    for (int b = 0; b < o->nblk; ++b) { if (o->pan[b][0] < lo) lo = o->pan[b][0]; if (o->pan[b][0] > hi) hi = o->pan[b][0]; }
    return (double)hi - (double)lo;
}
static double pass_motion(const Out* o) {
    double least = 1e9;
    const size_t half = (size_t)(0.025 * SR), d = (size_t)(0.3 * SR);
    for (int kk = 1; kk < 64; ++kk) {
        const size_t mid = (size_t)((0.9 + 1.8 * kk - g_phase) * SR);
        if (mid + SR / 2 > o->ns) break;
        double ab = 0.0, aa = 0.0, bb = 0.0;
        for (uint32_t ch = 0; ch < o->nch; ++ch) {
            const float* x = o->x + (size_t)ch * o->ns;
            double pa = 0.0, pb = 0.0;
            for (size_t i = mid - d - half; i < mid - d + half; ++i) pa += (double)x[i] * x[i];
            for (size_t i = mid + d - half; i < mid + d + half; ++i) pb += (double)x[i] * x[i];
            ab += sqrt(pa * pb); aa += pa; bb += pb;
        }
        const double m = 1.0 - ab / sqrt(aa * bb + 1e-300);
        if (m < least) least = m;
    }
    return least;
}

/* 1 + 2 + 3: the fly-by and the orbit, glide on and off */
static void check_motion(void) {
    static const char* const PN[3] = { "DBAP", "SPCAP", "VBAP" };
    /* the fly-by, every panner, Doppler off and on, frames stepped over blocks with no stamp (the
     * manual sink) and with the frame's own time */
    for (int panner = 0; panner < 3; ++panner)
        for (int dop = 0; dop < 2; ++dop)
            for (int st = 0; st < 2; ++st) {
                Case c = base(); c.panner = panner; c.doppler = dop; c.stamps = st ? ST_CLIENT : ST_NONE;
                Out on, off;
                c.glide = 1; if (!render_core(&c, &on))  { CHECK(0, "render"); return; }
                c.glide = 0; if (!render_core(&c, &off)) { CHECK(0, "render"); return; }
                double won, woff;
                const double don = mod_dbc(&c, &on, &won), doff = mod_dbc(&c, &off, &woff);
                printf("  fly-by %-5s Doppler %d %-12s  glide off %6.1f dBc (worst pass %6.1f)   glide on %6.1f (%6.1f)\n",
                       PN[panner], dop, st ? "frame time" : "no stamp", doff, woff, don, won);
                CHECK(won < FLY_ON[panner][dop][st], "fly-by %s Doppler %d %s: %.1f dBc with glide on", PN[panner], dop, st ? "frame time" : "no stamp", won);
                CHECK(doff > FLY_OFF_DBC, "fly-by %s: the committed staircase reads %.1f dBc: the probe no longer sees it", PN[panner], doff);
                CHECK(don < doff - FLY_GAIN[panner][dop][st], "fly-by %s Doppler %d %s: %.1f against %.1f dBc: glide does not reach the gains", PN[panner], dop, st ? "frame time" : "no stamp", don, doff);
                CHECK(pan_span(&on) > FLY_SPAN_M, "fly-by %s Doppler %d %s: glide on, the solve position spans %.2f m of a 14 m pass: the source did not move", PN[panner], dop, st ? "frame time" : "no stamp", pan_span(&on));
                /* glide off IS the committed position, block for block: the contract HEAD had */
                int apart = 0;
                for (int b = 0; b < off.nblk; ++b) apart += memcmp(off.pan[b], off.com[b], sizeof off.pan[b]) != 0;
                CHECK(apart == 0, "fly-by %s Doppler %d: glide off, %d of %d blocks were solved off the committed position", PN[panner], dop, apart, off.nblk);
                out_free(&on); out_free(&off);
            }

    /* the orbit: the solve position against the exact path, and the Doppler target's end against it */
    for (int st = 0; st < 3; ++st) {
        Case c = base(); c.path = P_ORBIT; c.seconds = 6.0; c.doppler = 1;
        c.stamps = st == 0 ? ST_NONE : st == 1 ? ST_WALL : ST_CLIENT; c.late = st == 2 ? 0.005 : 0.0;
        static const char* const SN[3] = { "no stamp", "engine's stamp", "frame time, commit 0..5 ms late" };
        Out on, off;
        c.glide = 1; if (!render_core(&c, &on))  { CHECK(0, "render"); return; }
        c.glide = 0; if (!render_core(&c, &off)) { CHECK(0, "render"); return; }
        double lon, loff;
        const double eon = pos_err(&c, &on, &lon), eoff = pos_err(&c, &off, &loff);
        int apart_off = 0, moved = 0;
        double path2 = 0.0;
        for (int b = (int)(1.0 * SR / c.nb); b < on.nblk; ++b) {
            double d2 = 0.0;
            for (int q = 0; q < 3; ++q) { const double d = (double)on.pan[b][q] - on.dop[b][q]; d2 += d * d; }
            if (d2 > path2) path2 = d2;
            apart_off += memcmp(off.pan[b], off.dop[b], sizeof off.pan[b]) != 0;
            moved     += memcmp(on.pan[b],  on.com[b],  sizeof on.pan[b])  != 0;
        }
        const int nn = on.nblk - (int)(1.0 * SR / c.nb);
        double won, woff;
        const double don = mod_dbc(&c, &on, &won), doff = mod_dbc(&c, &off, &woff);
        printf("  orbit  %-32s solve position: glide off %5.1f mm rms (lag %5.1f ms)   on %5.2f mm (lag %5.1f ms, Doppler's %5.1f, %.2f mm apart at most)   %6.1f -> %6.1f dBc\n",
               SN[st], eoff * 1e3, loff * 1e3, eon * 1e3, lon * 1e3, on.lag_ms, sqrt(path2) * 1e3, doff, don);
        /* The chord across one 60 Hz frame of this orbit bows 1.2 mm; two frames' would bow 4.6. The
         * staircase is a frame of travel (118 mm) peak to peak. No stamp is the manual sink's case:
         * the frame times are rounded to the block there (rt_commit), which is 2.7 ms of 7 m/s. */
        /* the gains land on the placement position at the END of the block: a solve at the block's
         * start would fit one block (5.3 ms) later. No stamp fits 2.4 ms late, the mean rounding. */
        CHECK(fabs(lon * 1e3 - on.lag_ms) < 3.5, "orbit, %s: the solve position fits %.1f ms behind the path and the playout delay is %.1f", SN[st], lon * 1e3, on.lag_ms);
        CHECK(eon < (st == 0 ? ORBIT_ON_NOSTAMP_M : ORBIT_ON_M), "orbit, %s: the solve position is %.2f mm rms off the path", SN[st], eon * 1e3);
        CHECK(eoff > ORBIT_OFF_M, "orbit, %s: the committed staircase is only %.2f mm off the path: the probe no longer sees it", SN[st], eoff * 1e3);
        /* between the RIGHT two commits: the chord's bow is one frame's, and it is there at all */
        const double bow = orbit_bow(&c, &on), bow_off = orbit_bow(&c, &off);
        CHECK(bow > 0.0009 && bow < ORBIT_BOW_M, "orbit, %s: the solve position bows %.2f mm inside the orbit (one frame's chord is 1.16)", SN[st], bow * 1e3);
        CHECK(bow_off < 0.0001, "orbit, %s: the committed position bows %.2f mm inside the orbit", SN[st], bow_off * 1e3);
        /* one path while the two clocks agree (a steady client): the Doppler target ends each block
         * where the gains were solved, to within what a jittered lateness lets the two delays differ */
        CHECK(sqrt(path2) < (st ? ONE_PATH_JIT_M : ONE_PATH_M), "orbit, %s: the Doppler target ended a block %.2f mm off the gains' position", SN[st], sqrt(path2) * 1e3);
        /* ...and that is not said of two copies of the committed position: it differs from the
         * newest commit in most blocks, and with glide off the two do part */
        CHECK(moved > nn * 8 / 10, "orbit, %s: the solve position left the committed one in only %d of %d blocks", SN[st], moved, nn);
        CHECK(apart_off > nn * 8 / 10, "orbit, %s: glide off, the Doppler target and the gains parted in only %d of %d blocks", SN[st], apart_off, nn);
        CHECK(don < doff - ORBIT_GAIN_DB, "orbit, %s: %.1f against %.1f dBc", SN[st], don, doff);
        out_free(&on); out_free(&off);
    }

    /* Everything else that derives from the source's position reads the same one. Each feature on
     * the fly-by (DBAP, the frame's time), on the bus; then the direct-binaural SH field. A
     * feature left on the committed position keeps its own staircase under smooth panner gains. */
    for (int feat = 1; feat <= F_COUNT; ++feat) {
        Case c = base(); c.stamps = ST_CLIENT;
        if (feat < F_COUNT) c.feat = feat; else c.direct = 1;
        const char* name = feat < F_COUNT ? FEAT_NAME[feat] : "direct-binaural field";
        Out on, off;
        c.glide = 1; if (!render_core(&c, &on))  { CHECK(0, "render"); return; }
        c.glide = 0; if (!render_core(&c, &off)) { CHECK(0, "render"); return; }
        double won, woff;
        const double don = mod_dbc(&c, &on, &won), doff = mod_dbc(&c, &off, &woff);
        printf("  fly-by, %-27s glide off %6.1f dBc (worst pass %6.1f)   glide on %6.1f (%6.1f)\n", name, doff, woff, don, won);
        CHECK(won < FEAT_ON[feat - 1], "fly-by, %s: %.1f dBc with glide on", name, won);
        CHECK(don < doff - FEAT_GAIN[feat - 1], "fly-by, %s: %.1f against %.1f dBc", name, don, doff);
        CHECK(pan_span(&on) > FLY_SPAN_M, "fly-by, %s: glide on, the solve position spans %.2f m", name, pan_span(&on));
        out_free(&on); out_free(&off);
    }

    /* The hole floor. The default grid has no hole, so the row above pins nothing of its own.
     * The playgrounds' dome is open below: a pass 0.8 m under the listener crosses the hole, and
     * the floor (how wide the source is forced) follows the bearing. Skipped with a note when the
     * layout file is not where the build put it. */
#ifdef BWA_DOME_LAYOUT
    {
        Case c = base(); c.stamps = ST_CLIENT; c.feat = F_HOLE; c.layout = BWA_DOME_LAYOUT;
        Out on, off;
        g_fly_low = 1;
        c.glide = 1;
        if (!render_core(&c, &on)) { g_fly_low = 0; printf("  hole spread on the dome: SKIPPED, %s did not load\n", BWA_DOME_LAYOUT); }
        else {
            c.glide = 0; if (!render_core(&c, &off)) { g_fly_low = 0; CHECK(0, "render"); return; }
            g_fly_low = 0;
            double won, woff;
            const double don = mod_dbc(&c, &on, &won), doff = mod_dbc(&c, &off, &woff);
            printf("  fly-by under the dome, hole spread  glide off %6.1f dBc (worst pass %6.1f)   glide on %6.1f (%6.1f)\n", doff, woff, don, won);
            CHECK(won < HOLE_ON_DBC, "fly-by under the dome, hole spread: %.1f dBc with glide on", won);
            CHECK(don < doff - HOLE_GAIN_DB, "fly-by under the dome, hole spread: %.1f against %.1f dBc", don, doff);
            out_free(&on); out_free(&off);
        }
    }
#endif

    /* The per-voice HRTF tap's direction (direct mode 2) is the render position's, block by block,
     * seen from the live listener */
    for (int lm = 0; lm < 2; ++lm) {
        Case c = base(); c.path = P_ORBIT; c.seconds = 4.0; c.stamps = ST_CLIENT; c.direct = 2; c.lis_moves = lm;
        Out o;
        if (!render_core(&c, &o)) { CHECK(0, "render"); return; }
        int bad = 0, moved = 0;
        for (int b = (int)(1.0 * SR / c.nb); b < o.nblk; ++b) {
            double u[3], w[3], lu = 0.0, lw = 0.0;
            for (int q = 0; q < 3; ++q) { u[q] = (double)o.pan[b][q] - o.lcom[b][q]; w[q] = (double)o.com[b][q] - o.lcom[b][q]; lu += u[q] * u[q]; lw += w[q] * w[q]; }
            double eu = 0.0, ew = 0.0;
            for (int q = 0; q < 3; ++q) { eu += fabs(o.dir[b][q] - u[q] / sqrt(lu)); ew += fabs(o.dir[b][q] - w[q] / sqrt(lw)); }
            bad += eu > 1e-5; moved += ew > 1e-3;
        }
        const int nn = o.nblk - (int)(1.0 * SR / c.nb);
        CHECK(bad == 0, "per-voice direction (listener %s): off the render position in %d of %d blocks", lm ? "moving" : "still", bad, nn);
        CHECK(moved > nn * 8 / 10, "per-voice direction (listener %s): left the committed position's in only %d of %d blocks", lm ? "moving" : "still", moved, nn);
        out_free(&o);
    }
}

/* 4: nothing moves, and a source that moved and stopped */
static void check_still(void) {
    for (int doppler = 0; doppler < 6; ++doppler) {
        /* the second pair sits at x = -0 (what Unreal's room seam writes for Y = 0): interpolating
         * between two equal knots must hand back the bits that were committed. The third pair is
         * that scene's direct-binaural field, where a coordinate's sign reaches the SH encode. */
        Case c = base(); c.path = doppler < 2 ? P_STILL : P_STILL0; c.seconds = 1.0; c.doppler = doppler & 1; c.direct = doppler >= 4;
        Out on, off;
        c.glide = 0; if (!render_core(&c, &off)) { CHECK(0, "render"); return; }
        c.glide = 1; if (!render_core(&c, &on))  { CHECK(0, "render"); return; }
        CHECK(fnv(on.x, on.ns * on.nch) == fnv(off.x, off.ns * off.nch), "a still scene (Doppler %d%s) renders other bits with glide on", doppler & 1, doppler < 2 ? "" : ", x = -0");
        /* ...and costs what it did: the 60 commits of this second re-solve nothing */
        CHECK(on.solves == off.solves && on.solves <= 2u, "a still scene (Doppler %d) solved its gains %u times with glide on, %u with it off", doppler & 1, on.solves, off.solves);
        double e = 0.0; for (size_t i = 0; i < off.ns * off.nch; ++i) e += fabs(off.x[i]);
        CHECK(e > 1.0, "the still scene is silent");
        out_free(&on); out_free(&off);
    }
    /* A fly-by that stops: the commits go on (60 Hz) with the position held from 1.0 s. One second
     * later the snapshots hold one position and the gains have landed, so the two renders agree to
     * the bit from there on. In between they must differ, or this would compare two staircases. */
    uint64_t hh[2][2];
    for (int sn = 0; sn < 2; ++sn) {
        static Layout L; layout_default(&L);
        RtCore* rt = rt_create(8, 4, SR, L.count);
        rt_set_layout(rt, &L); rt_set_limiter(rt, 0);
        char err[64];
        const uint32_t snd = rt_load_sound(rt, WAV_TONE, err, sizeof err);
        const uint32_t h = rt_source_create(rt);
        rt_source_set_glide(rt, h, sn != 0);
        const float q[4] = { 0, 0, 0, 1 };
        rt_set_listener(rt, L.ref, q);
        static float bus[BWA_MAX_CHANNELS * 256];
        bwa_timestamp ts; memset(&ts, 0, sizeof ts);
        rt_source_play(rt, h, snd, true);
        hh[sn][0] = hh[sn][1] = 1469598103934665603ull;
        double next = 0.0;
        for (int b = 0; b < (int)(3.0 * SR / 256); ++b) {
            const double t = (double)b * 256 / SR;
            while (next <= t) {
                double p[3]; traj(P_FLYBY, 0.5 + (next < 1.0 ? next : 1.0), L.ref, p);
                rt_source_set_pos(rt, h, (float)p[0], (float)p[1], (float)p[2]);
                rt_commit(rt); next += 1.0 / 60.0;
            }
            rt_render(rt, bus, 256, &ts);
            const int part = t < 1.0 ? 0 : t >= 2.0 ? 1 : -1;
            if (part >= 0) hh[sn][part] ^= fnv(bus, (size_t)L.count * 256) + (uint64_t)b * 0x9E3779B97F4A7C15ull;
        }
        rt_destroy(rt);
    }
    CHECK(hh[0][0] != hh[1][0], "a moving source renders the same bits with glide on and off: nothing is being compared");
    CHECK(hh[0][1] == hh[1][1], "a glide source that moved and came to rest does not land on the committed render");

    /* A glide source that comes to rest ON x = -0 reads -0, the bits it was committed with (the
     * still scenes above only ever hold equal knots). Two ways to rest, one per half of the rule in
     * knots_at: the commits stop, so the placement sits ON the newest knot with an older, different
     * one after it in the ring (a + (b - a) * 0 is +0); or the commits go on, so it sits between
     * two equal knots (a + (a - a) * f is +0). The first approaches from +x: with the older knot
     * on the negative side (b - a) * 0 is -0, and -0 + -0 hides the missing rule. */
    for (int keep = 0; keep < 2; ++keep) {
        static Layout L; layout_default(&L);
        RtCore* rt = rt_create(8, 4, SR, L.count);
        rt_set_layout(rt, &L); rt_set_limiter(rt, 0);
        char err[64];
        const uint32_t snd = rt_load_sound(rt, WAV_DC, err, sizeof err);
        const uint32_t h = rt_source_create(rt);
        rt_source_set_glide(rt, h, true);
        const float q[4] = { 0, 0, 0, 1 };
        rt_set_listener(rt, L.ref, q);
        const float x0 = keep ? -1.f : 1.f;
        rt_source_set_pos(rt, h, x0, L.ref[1], L.ref[2] + 1.f);
        rt_source_play(rt, h, snd, true);
        rt_commit(rt);
        static float bus[BWA_MAX_CHANNELS * 256];
        bwa_timestamp ts; memset(&ts, 0, sizeof ts);
        float pan[3] = { 1.f, 1.f, 1.f }, dop[3];
        int glided = 0;
        for (int b = 0; b < 400; ++b) {
            if (b % 3 == 0 && (b <= 90 || keep)) {
                const float x = b < 90 ? x0 * (1.f - (float)b / 90.f) : -0.f;
                rt_source_set_pos(rt, h, x, L.ref[1], L.ref[2] + 1.f);
                rt_commit(rt);
            }
            rt_render(rt, bus, 256, &ts);
            rt_source_render_pos(rt, h, pan, dop);
            glided += b > 10 && b < 90 && fabsf(pan[0]) < 1.f && fabsf(pan[0]) > 0.01f;
        }
        rt_destroy(rt);
        CHECK(glided > 60, "rest on -0 (%s): the source did not glide there (%d blocks on the way)", keep ? "commits go on" : "commits stop", glided);
        CHECK(pan[0] == 0.f && signbit(pan[0]), "rest on -0 (%s): the render position reads %s%g", keep ? "commits go on" : "commits stop", signbit(pan[0]) ? "-" : "+", fabs((double)pan[0]));
    }
}

/* A source at rest and a listener who runs lis_at's circle for 3 s, committed at 60 Hz or TRACKED
 * (a pose per block, outside any commit). glide: 0 off, 1 on, 2 on with an off and an on again in
 * mid-run. Returns the hash of every bus block. */
static uint64_t lis_live_run(int glide, int tracked, int doppler, uint32_t* solves) {
    static Layout L; layout_default(&L);
    static PoseSlot slot;                                   /* single writer (this thread) */
    RtCore* rt = rt_create(8, 4, SR, L.count);
    rt_set_layout(rt, &L); rt_set_limiter(rt, 0);
    char e[64];
    const uint32_t snd = rt_load_sound(rt, WAV_TONE, e, sizeof e);
    const uint32_t h = rt_source_create(rt);
    if (glide) rt_source_set_glide(rt, h, true);
    if (doppler) rt_source_set_doppler(rt, h, true);
    const float q[4] = { 0, 0, 0, 1 };
    rt_set_listener(rt, L.ref, q);
    rt_source_set_pos(rt, h, L.ref[0] + 0.5f, L.ref[1], L.ref[2] + 1.f);
    rt_source_play(rt, h, snd, true);
    rt_commit(rt);
    static float bus[BWA_MAX_CHANNELS * 256];
    bwa_timestamp ts; memset(&ts, 0, sizeof ts);
    uint64_t hh = 1469598103934665603ull;
    double next = 0.0;
    for (int b = 0; b < (int)(3.0 * SR / 256); ++b) {
        const double t = (double)b * 256 / SR;
        if (tracked) {
            double lp[3]; lis_at(1, t, L.ref, lp);
            const float tp[3] = { (float)lp[0], (float)lp[1], (float)lp[2] };
            pose_write(&slot, tp, q);
            if (!b) rt_set_tracker(rt, &slot);
        }
        while (next <= t) {
            if (!tracked) {
                double lp[3]; lis_at(1, next, L.ref, lp);
                const float lf[3] = { (float)lp[0], (float)lp[1], (float)lp[2] };
                rt_set_listener(rt, lf, q);
            }
            rt_commit(rt); next += 1.0 / 60.0;
        }
        if (glide == 2 && (b == 280 || b == 380)) rt_source_set_glide(rt, h, b == 380);
        rt_render(rt, bus, 256, &ts);
        hh ^= fnv(bus, (size_t)L.count * 256) + (uint64_t)b * 0x9E3779B97F4A7C15ull;
    }
    *solves = rt_gain_solves(rt);
    if (tracked) rt_set_tracker(rt, NULL);
    rt_destroy(rt);
    return hh;
}

/* The listener is set `dist` along x in ONE commit (the review's probe: commits at `fps`, the move
 * in the first commit at or after 1.0 s, DC, an attenuation override with rolloff 2 so a pass
 * through the head is loud). rigid = 0: the source is at rest between the two places, 5 cm off
 * the listener's chord. rigid = 1: the source rides 1 m ahead and the same commit moves it with
 * the listener. Returns the loudest block around the move against the louder of the two levels at
 * rest, in dB. *off_m: the largest distance between the offset a block was solved at and the
 * committed one; *off_blocks: the blocks more than 1 cm off; *hash: every bus block. */
static double lis_tele(int glide, double fps, int rigid, double dist, double* off_m, int* off_blocks, uint64_t* hash) {
    static Layout L; layout_default(&L);
    RtCore* rt = rt_create(8, 4, SR, L.count);
    rt_set_layout(rt, &L); rt_set_limiter(rt, 0);
    char err[64];
    const uint32_t snd = rt_load_sound(rt, WAV_DC, err, sizeof err);
    const uint32_t h = rt_source_create(rt);
    rt_source_set_glide(rt, h, glide != 0);
    rt_source_set_onset_ramp(rt, h, false);
    rt_source_set_attenuation(rt, h, 0.5f, 2.f, 0.f);
    const float q[4] = { 0, 0, 0, 1 };
    float lp[3] = { L.ref[0] - (float)dist / 2, L.ref[1], L.ref[2] };
    rt_set_listener(rt, lp, q);
    if (rigid) rt_source_set_pos(rt, h, lp[0], lp[1], lp[2] + 1.f);
    else       rt_source_set_pos(rt, h, L.ref[0], L.ref[1], L.ref[2] + 0.05f);
    rt_source_play(rt, h, snd, true);
    rt_commit(rt);
    static float bus[BWA_MAX_CHANNELS * 256];
    bwa_timestamp ts; memset(&ts, 0, sizeof ts);
    double next = 1.0 / fps, rest = 0.0, peak = 0.0, worst = 0.0;
    int nb_off = 0, moved = 0;
    uint64_t hh = 1469598103934665603ull;
    for (int b = 0; b < (int)(2.0 * SR / 256); ++b) {
        const double t = (double)b * 256 / SR;
        while (next <= t) {
            if (next >= 1.0 - 1e-9 && !moved) {
                moved = 1;
                lp[0] = L.ref[0] + (float)dist / 2;
                rt_set_listener(rt, lp, q);
                if (rigid) rt_source_set_pos(rt, h, lp[0], lp[1], lp[2] + 1.f);
            }
            rt_commit(rt); next += 1.0 / fps;
        }
        rt_render(rt, bus, 256, &ts);
        hh ^= fnv(bus, (size_t)L.count * 256) + (uint64_t)b * 0x9E3779B97F4A7C15ull;
        double pw = 0.0;
        for (size_t i = 0; i < (size_t)L.count * 256; ++i) pw += (double)bus[i] * bus[i];
        float pan[3], dop[3];
        rt_source_render_pos(rt, h, pan, dop);
        if ((t > 0.5 && t < 0.95) || t > 1.6) { if (pw > rest) rest = pw; }
        if (t >= 0.95 && t < 1.4) {
            if (pw > peak) peak = pw;
            if (rigid) {
                const double oe = sqrt(pow((double)pan[0] - lp[0], 2) + pow((double)pan[1] - lp[1], 2) + pow((double)pan[2] - lp[2] - 1.0, 2));
                if (oe > worst) worst = oe;
                nb_off += oe > 0.01;
            }
        }
    }
    rt_destroy(rt);
    if (off_m) *off_m = worst;
    if (off_blocks) *off_blocks = nb_off;
    if (hash) *hash = hh;
    return 10.0 * log10(peak / rest);
}

/* 5: THE LISTENER IS LIVE FOR EVERY VOICE. A glide voice takes its own position from the
 * snapshots and nothing else. (A listener read at the placement time was built and cut: the
 * listener history has no jump rule, so a committed listener teleport swept the listener past
 * every glide source, +13 to +18 dB.) Four things follow, and each is pinned:
 *   a glide source at rest under a moving listener is a step source, to the bit;
 *   a listener teleport is a step for a glide source too;
 *   a source and the listener moved together past the jump line land together;
 *   a source that RIDES a moving committed listener trails it by listener speed x the placement
 *   delay with glide on. That last one is the cost of the cut, and the docs say to leave glide
 *   off for such a source. */
static void check_listener(void) {
    for (int tracked = 0; tracked < 2; ++tracked)
        for (int doppler = 0; doppler < 2; ++doppler) {
            uint32_t s[3]; uint64_t hh[3];
            for (int gl = 0; gl < 3; ++gl) hh[gl] = lis_live_run(gl, tracked, doppler, &s[gl]);
            const char* const who = tracked ? "tracked" : "committed";
            CHECK(hh[1] == hh[0], "a source at rest under a moving %s listener (Doppler %d) renders other bits with glide on", who, doppler);
            CHECK(hh[2] == hh[0], "a source at rest under a moving %s listener (Doppler %d) renders other bits when glide is turned off and on", who, doppler);
            CHECK(s[1] == s[0] && s[2] == s[0], "a source at rest under a moving %s listener: %u gain solves with glide off, %u on, %u flipped", who, s[0], s[1], s[2]);
            /* ...and the listener did move the solve, or this would compare two still scenes */
            CHECK(s[0] > (tracked ? 500u : 150u), "the moving %s listener reached only %u gain solves in 3 s", who, s[0]);
        }
    {   /* the same in the direct-binaural field */
        Case c = base(); c.path = P_STILL; c.lis_moves = 1; c.direct = 1; c.stamps = ST_WALL; c.seconds = 3.0;
        Out on, off;
        c.glide = 0; if (!render_core(&c, &off)) { CHECK(0, "render"); return; }
        c.glide = 1; if (!render_core(&c, &on))  { CHECK(0, "render"); return; }
        CHECK(fnv(on.x, on.ns * on.nch) == fnv(off.x, off.ns * off.nch), "a source at rest under a moving listener, direct field: other bits with glide on");
        CHECK(off.solves > 150u, "direct field: the moving listener reached only %u gain solves", off.solves);
        out_free(&on); out_free(&off);
    }

    /* THE COST. Glide off, one commit moves the source and the listener and the offset holds.
     * Glide on, the source is its own past and the listener is not. */
    printf("  a source riding 1 m ahead of a committed listener (60 Hz, the engine's stamp): error of the offset it is solved at, rms (worst), and dBc\n");
    for (int sp = 1; sp <= 2; ++sp)
        for (int direct = 0; direct < 2; ++direct) {
            double err[2], dbc[2], ew[2];
            for (int gl = 0; gl < 2; ++gl) {
                Case c = base(); c.path = P_STILL; c.rigid = 1; c.lis_moves = sp; c.direct = direct; c.stamps = ST_WALL; c.seconds = 5.0; c.glide = gl;
                Out o;
                if (!render_core(&c, &o)) { CHECK(0, "render"); return; }
                err[gl] = rigid_err(&c, &o, &ew[gl]); dbc[gl] = mod_dbc(&c, &o, NULL);
                out_free(&o);
            }
            printf("    %.1f m/s, %-12s glide off %5.2f mm, %6.1f dBc   glide on %5.2f mm (%5.2f), %6.1f dBc\n", 3.0 / sp, direct ? "direct field" : "bus, DBAP",
                   err[0] * 1e3, dbc[0], err[1] * 1e3, ew[1] * 1e3, dbc[1]);
            CHECK(err[0] < 1e-6, "a source riding the listener at %.1f m/s, glide off: the offset is off by %.3f mm", 3.0 / sp, err[0] * 1e3);
            CHECK(err[1] > RIDER_MIN_M / sp && err[1] < RIDER_MAX_M / sp,
                  "a source riding the listener at %.1f m/s, glide on: %.2f mm off its offset (it trails a live listener by speed x the placement delay: %.0f to %.0f mm)",
                  3.0 / sp, err[1] * 1e3, RIDER_MIN_M / sp * 1e3, RIDER_MAX_M / sp * 1e3);
            /* The readback above is against this test's own listener. What the ENGINE solved against
             * shows in the direct field, where a constant offset is constant gains: glide off holds
             * the offset and reads the floor, glide on trails the live listener and the offset
             * moves with every commit. */
            if (direct) {
                CHECK(dbc[0] < -70.0, "a source riding the listener at %.1f m/s, glide off, direct field: %.1f dBc on a constant offset", 3.0 / sp, dbc[0]);
                CHECK(dbc[1] > RIDER_DBC_LO && dbc[1] < RIDER_DBC_HI,
                      "a source riding the listener at %.1f m/s, glide on, direct field: %.1f dBc (the trail behind a live listener reads %.0f to %.0f)",
                      3.0 / sp, dbc[1], RIDER_DBC_LO, RIDER_DBC_HI);
            }
        }

    /* A LISTENER TELEPORT past a glide source at rest: the gains ramp across one block from one
     * side's to the other's, as a step source's do. */
    static const double FPS[3] = { 30.0, 60.0, 120.0 };
    for (int f = 0; f < 3; ++f) {
        double db[2]; uint64_t hh[2];
        for (int gl = 0; gl < 2; ++gl) db[gl] = lis_tele(gl, FPS[f], 0, 3.0, NULL, NULL, &hh[gl]);
        printf("  the listener teleports 3 m past a source at rest, %3.0f Hz commits: loudest block against rest, glide off %+.2f dB, on %+.2f dB\n", FPS[f], db[0], db[1]);
        CHECK(db[1] < TELE_DB, "a listener teleport past a glide source at rest (%.0f Hz commits): the loudest block is %+.2f dB against rest", FPS[f], db[1]);
        CHECK(hh[1] == hh[0], "a listener teleport past a source at rest (%.0f Hz commits): glide on renders other bits than glide off", FPS[f]);
    }
    /* A source and the listener moved TOGETHER in one commit, faster than the jump line: the
     * source lands with the listener on the next block. (Under the line the source glides to its
     * new place while the listener is already there: --events prints such rows. With no stamp a
     * commit's time is its block's, so 120 Hz commits are 5.33 or 10.67 ms apart here and 1.2 m
     * is past the line on both; 1.0 m is 94 m/s on the long one and glides.) */
    static const struct { double fps, dist; } R[] = { { 60, 3.0 }, { 60, 1.8 }, { 30, 4.0 }, { 120, 1.2 } };
    for (size_t i = 0; i < sizeof R / sizeof R[0]; ++i) {
        double om = 0.0, db; int nb = 0; uint64_t hh[2];
        lis_tele(0, R[i].fps, 1, R[i].dist, NULL, NULL, &hh[0]);
        db = lis_tele(1, R[i].fps, 1, R[i].dist, &om, &nb, &hh[1]);
        printf("  a glide source and the listener move %.1f m in one %3.0f Hz commit (%3.0f m/s): the offset is off by %.2f m at worst, %d blocks; loudest block %+.2f dB\n",
               R[i].dist, R[i].fps, R[i].dist * R[i].fps, om, nb, db);
        CHECK(om == 0.0 && nb == 0, "a glide source and the listener moved %.1f m together in one %.0f Hz commit: the offset was off by %.2f m, for %d blocks",
              R[i].dist, R[i].fps, om, nb);
        CHECK(hh[1] == hh[0], "a source and the listener moved %.1f m together (%.0f Hz): glide on renders other bits than glide off", R[i].dist, R[i].fps);
        CHECK(db < TELE_DB, "a source and the listener moved %.1f m together (%.0f Hz): the loudest block is %+.2f dB against rest", R[i].dist, R[i].fps, db);
    }
}

/* 6: a play starts at its commit's position. Core A plays a source at P1, stops it, then (with a
 * second of commit history behind it) moves it to P2 and plays it in ONE frame. Core B only ever
 * had the source at P2 and plays it in the same block. From that block on the two must agree to
 * the bit: any glide from P1 is a difference. Glide off, that is the step contract. Glide on, it
 * is the jump rule: P1 to P2 in one frame is 3.9 m, far past 100 m/s. */
static void check_first_play(void) {
    for (int gl = 0; gl < 2; ++gl) {
        uint64_t hash[2] = { 0, 0 };
        for (int ref = 0; ref < 2; ++ref) {
            static Layout L; layout_default(&L);
            RtCore* rt = rt_create(8, 4, SR, L.count);
            rt_set_layout(rt, &L); rt_set_limiter(rt, 0);
            char err[64];
            const uint32_t snd = rt_load_sound(rt, WAV_TONE, err, sizeof err);
            const uint32_t h = rt_source_create(rt);
            rt_source_set_glide(rt, h, gl != 0);
            const float q[4] = { 0, 0, 0, 1 };
            const float P1[3] = { L.ref[0] - 2.f, L.ref[1], L.ref[2] + 1.f }, P2[3] = { L.ref[0] + 1.5f, L.ref[1] + 0.5f, L.ref[2] - 1.f };
            const float* p0 = ref ? P2 : P1;
            rt_set_listener(rt, L.ref, q);
            rt_source_set_pos(rt, h, p0[0], p0[1], p0[2]);
            if (!ref) rt_source_play(rt, h, snd, true);
            rt_commit(rt);
            static float bus[BWA_MAX_CHANNELS * 256];
            bwa_timestamp ts; memset(&ts, 0, sizeof ts);
            uint64_t hs = 1469598103934665603ull;
            double energy = 0.0;
            for (int b = 0; b < 400; ++b) {
                if (b == 100 && !ref) rt_source_stop(rt, h);
                /* The play is at block 238, one block after a commit and two before the next, so
                 * the placement sits between two snapshots there. */
                if (b == 238) {                             /* the frame that moves the pooled source and plays it */
                    rt_source_set_pos(rt, h, P2[0], P2[1], P2[2]);
                    rt_source_play(rt, h, snd, true);
                    rt_commit(rt);
                } else if (b % 3 == 0) {                    /* frames go on: the clock has a history and a delay */
                    /* the pooled source rides something while idle (3.75 m/s), so its snapshots trail it */
                    if (!ref && b < 238) rt_source_set_pos(rt, h, P1[0] + 0.02f * (float)b, P1[1], P1[2]);
                    rt_commit(rt);
                }
                rt_render(rt, bus, 256, &ts);
                if (b >= 238) { hs ^= fnv(bus, (size_t)L.count * 256) + (uint64_t)b * 0x9E3779B97F4A7C15ull;
                                for (size_t i = 0; i < (size_t)L.count * 256; ++i) energy += fabs(bus[i]); }
            }
            hash[ref] = hs;
            CHECK(energy > 1.0, "first play: silent");
            rt_destroy(rt);
        }
        CHECK(hash[0] == hash[1], "glide %s: a source moved across the room and played in one frame does not start at its commit's position", gl ? "on" : "off");
    }
}

/* 6b: a POOLED Doppler source (after the review's rev3_dop P). It played at 2 m, was stopped at
 * 1.0 s, and at 1.5 s is moved D m further out and played in one frame, under the 100 m/s jump
 * line. The play is cold, so it starts on its commit and the Doppler read delay starts on that
 * distance: no sweep from the old spot. Glide on must read what glide off reads (0 cents); the
 * review measured 50 to 250 cents while a play joined the history. */
static void pooled_run(int glide, double D, double fps, double* worst, int* on_commit) {
    static Layout L; layout_default(&L);
    RtCore* rt = rt_create(8, 4, SR, L.count);
    rt_set_layout(rt, &L); rt_set_limiter(rt, 0);
    char err[64];
    const uint32_t snd = rt_load_sound(rt, WAV_DC, err, sizeof err);
    const uint32_t h = rt_source_create(rt);
    rt_source_set_doppler(rt, h, true);
    rt_source_set_glide(rt, h, glide != 0);
    const float q[4] = { 0, 0, 0, 1 };
    rt_set_listener(rt, L.ref, q);
    rt_source_set_pos(rt, h, L.ref[0], L.ref[1], L.ref[2] + 2.f);
    rt_source_play(rt, h, snd, true);
    rt_commit_client(rt, ((uint64_t)1 << 62), 3u);
    static float bus[BWA_MAX_CHANNELS * 256];
    bwa_timestamp ts; memset(&ts, 0, sizeof ts);
    const double T = 1.5; const float zp = L.ref[2] + 2.f + (float)D;
    long fk = 1; int moved = 0, first = -1; double prev = -1.0;
    *worst = 0.0; *on_commit = 0;
    for (int b = 0; b < (int)(2.5 * SR / 256); ++b) {
        const double t = (double)b * 256 / SR;
        for (; (double)fk / fps <= t; ++fk) {
            const double ft = (double)fk / fps;
            if (ft >= 1.0 && ft < 1.0 + 0.5 / fps) rt_source_stop(rt, h);
            if (!moved && ft >= T) { moved = 1; first = b; rt_source_set_pos(rt, h, L.ref[0], L.ref[1], zp); rt_source_play(rt, h, snd, true); }
            rt_commit_client(rt, ((uint64_t)1 << 62) + (uint64_t)llround(ft * 1e9), 3u);
        }
        rt_render(rt, bus, 256, &ts);
        const double d = rt_doppler_delay(rt, h);
        if (b == first) { float pan[3], dop[3]; rt_source_render_pos(rt, h, pan, dop); *on_commit = pan[2] == zp && dop[2] == zp; }
        if (prev >= 0.0 && t > T + 2.0 * 256 / SR && t < T + 0.3) {
            const double c = fabs(1200.0 * log2(1.0 - (d - prev) / 256.0));
            if (c > *worst) *worst = c;
        }
        prev = d;
    }
    rt_destroy(rt);
}
static void check_pooled_doppler(void) {
    static const struct { double D, fps; } P[] = { { 0.3, 60 }, { 1.0, 60 }, { 1.5, 60 }, { 2.5, 30 } };
    printf("  a pooled Doppler source stopped at 2 m, moved out and played in one frame: worst pitch from the 3rd block to 0.3 s (glide off / on), first block on its commit\n");
    for (size_t i = 0; i < sizeof P / sizeof P[0]; ++i) {
        double w0, w1; int c0, c1;
        pooled_run(0, P[i].D, P[i].fps, &w0, &c0);
        pooled_run(1, P[i].D, P[i].fps, &w1, &c1);
        printf("    %.1f m at %2.0f Hz: %.2f / %.2f cents; on its commit %s / %s\n", P[i].D, P[i].fps, w0, w1, c0 ? "yes" : "no", c1 ? "yes" : "no");
        CHECK(c0 && c1, "pooled %.1f m: the first block is not on the committed position (glide off %d, on %d)", P[i].D, c0, c1);
        CHECK(w1 < w0 + 0.5, "pooled %.1f m at %.0f Hz, glide on: the Doppler pitch swept %.1f cents (glide off %.1f): the play joined the history from the old spot", P[i].D, P[i].fps, w1, w0);
    }
}

/* One STEP of a playing DC source along x, in one commit, on a cadence of one commit every
 * `every` blocks (no stamp): the share of the way at the end of the first block after it, and the
 * number of blocks until the render position lands. glide 2: a glide source, and the step is made
 * the documented way to jump on purpose, glide off and on again around the move. `axis`: the room
 * axis the step is along (the jump line is a distance in the room, not on the floor). */
static void step_run(double dist, int every, int glide, int axis, double* first, int* land) {
    static Layout L; layout_default(&L);
    RtCore* rt = rt_create(8, 4, SR, L.count);
    rt_set_layout(rt, &L); rt_set_limiter(rt, 0);
    char err[64];
    const uint32_t snd = rt_load_sound(rt, WAV_DC, err, sizeof err);
    const uint32_t h = rt_source_create(rt);
    rt_source_set_glide(rt, h, glide != 0);
    const float q[4] = { 0, 0, 0, 1 };
    rt_set_listener(rt, L.ref, q);
    float a[3] = { L.ref[0], L.ref[1], L.ref[2] + 1.f }, b[3];
    if (axis == 2) a[0] += 1.f;                              /* a step along z passes beside the listener, not through */
    a[axis] -= (float)(dist * 0.5);
    memcpy(b, a, sizeof b); b[axis] = a[axis] + (float)dist;
    rt_source_set_pos(rt, h, a[0], a[1], a[2]);
    rt_source_play(rt, h, snd, true);
    rt_commit(rt);
    static float bus[BWA_MAX_CHANNELS * 256];
    bwa_timestamp ts; memset(&ts, 0, sizeof ts);
    const int at = 48 * every;
    *first = -1.0; *land = -1;
    for (int blk = 0; blk < at + 64; ++blk) {
        if (blk && blk % every == 0) {
            if (blk == at) {
                if (glide == 2) rt_source_set_glide(rt, h, false);
                rt_source_set_pos(rt, h, b[0], b[1], b[2]);
                if (glide == 2) rt_source_set_glide(rt, h, true);
            }
            rt_commit(rt);
        }
        rt_render(rt, bus, 256, &ts);
        float pan[3], dop[3];
        rt_source_render_pos(rt, h, pan, dop);
        if (blk < at) continue;
        if (blk == at) *first = ((double)pan[axis] - a[axis]) / ((double)b[axis] - a[axis]);
        if (*land < 0 && pan[axis] == b[axis]) *land = blk - at + 1;
    }
    rt_destroy(rt);
}

/* One STEP of a playing glide source (2 m, in one commit), by how the client committed before it:
 * when the render position leaves the old place and when it lands on the new one, in ms after the
 * commit. `cadence` > 0: a commit every 1/cadence s whether or not anything moved. `quiet`: the
 * time with no commit at all before the step. `keep`: the cadence goes on after the step.
 * `hitch` > 0: the cadence skips that long at 0.5 s (one slow frame, under the cap). */
static void step_case(double dist, double cadence, double quiet, int keep, double hitch, double* first_out, double* leave_ms, double* land_ms) {
    static Layout L; layout_default(&L);
    RtCore* rt = rt_create(8, 4, SR, L.count);
    rt_set_layout(rt, &L); rt_set_limiter(rt, 0);
    char err[64];
    const uint32_t snd = rt_load_sound(rt, WAV_DC, err, sizeof err);
    const uint32_t h = rt_source_create(rt);
    rt_source_set_glide(rt, h, true);
    const float q[4] = { 0, 0, 0, 1 };
    rt_set_listener(rt, L.ref, q);
    const float a[3] = { L.ref[0] - (float)dist * 0.5f, L.ref[1], L.ref[2] + 1.f }, b[3] = { a[0] + (float)dist, L.ref[1], L.ref[2] + 1.f };
    rt_source_set_pos(rt, h, a[0], a[1], a[2]);
    rt_source_play(rt, h, snd, true);
    rt_commit(rt);
    static float bus[BWA_MAX_CHANNELS * 256];
    bwa_timestamp ts; memset(&ts, 0, sizeof ts);
    const double t_run = cadence > 0.0 ? 1.0 : 0.0, t_step = t_run + quiet;
    double next = cadence > 0.0 ? 1.0 / cadence : 1e9, t_leave = -1.0, t_land = -1.0, first = 0.0;
    int stepped = 0;
    for (int blk = 0; blk < (int)((t_step + 0.5) * SR / 256); ++blk) {
        const double t = (double)blk * 256 / SR;
        if (!stepped && t >= t_step) { rt_source_set_pos(rt, h, b[0], b[1], b[2]); rt_commit(rt); stepped = blk + 1; if (keep) next = t + 1.0 / cadence; }
        while (next <= t && (next < t_run || (stepped && keep))) {
            if (!(next >= 0.5 && next < 0.5 + hitch)) rt_commit(rt);
            next += 1.0 / cadence;
        }
        rt_render(rt, bus, 256, &ts);
        float pan[3], dop[3];
        rt_source_render_pos(rt, h, pan, dop);
        if (!stepped) continue;
        const double done = ((double)pan[0] - a[0]) / ((double)b[0] - a[0]);
        const double ms = (double)(blk + 2 - stepped) * 256 / SR * 1e3;      /* the END of this block */
        if (blk + 1 == stepped) first = done;
        if (t_leave < 0.0 && done > 0.0005) t_leave = ms;
        if (t_land  < 0.0 && done > 0.9995) t_land  = ms;
    }
    rt_destroy(rt);
    *first_out = first; *leave_ms = t_leave; *land_ms = t_land;
}

/* A playing source is set from one side of the listener to the other in one commit (the review's
 * scene: 3 m, the chord passes 5 cm from the head, an attenuation override with rolloff 2 so a
 * pass through the head is loud). Returns the loudest block on the way against the level at rest
 * in dB, and the largest sample-to-sample step against a one-block ramp of the peak. */
static double tele_run(int glide, double fps, double* step_ratio, double* closest) {
    static Layout L; layout_default(&L);
    RtCore* rt = rt_create(8, 4, SR, L.count);
    rt_set_layout(rt, &L); rt_set_limiter(rt, 0);
    char err[64];
    const uint32_t snd = rt_load_sound(rt, WAV_DC, err, sizeof err);
    const uint32_t h = rt_source_create(rt);
    rt_source_set_glide(rt, h, glide != 0);
    const float q[4] = { 0, 0, 0, 1 };
    rt_set_listener(rt, L.ref, q);
    rt_source_set_onset_ramp(rt, h, false);
    rt_source_set_attenuation(rt, h, 0.5f, 2.f, 0.f);
    rt_source_set_pos(rt, h, L.ref[0] - 1.5f, L.ref[1], L.ref[2] + 0.05f);
    rt_source_play(rt, h, snd, true);
    rt_commit(rt);
    static float bus[BWA_MAX_CHANNELS * 256], prev[BWA_MAX_CHANNELS];
    bwa_timestamp ts; memset(&ts, 0, sizeof ts);
    double next = 1.0 / fps, rest = 0.0, peak = 0.0, worst = 0.0, top = 0.0, mind = 1e9;
    for (int b = 0; b < (int)(2.0 * SR / 256); ++b) {
        const double t = (double)b * 256 / SR;
        while (next <= t) {
            if (next >= 1.0) rt_source_set_pos(rt, h, L.ref[0] + 1.5f, L.ref[1], L.ref[2] + 0.05f);
            rt_commit(rt); next += 1.0 / fps;
        }
        rt_render(rt, bus, 256, &ts);
        double pw = 0.0;
        for (uint32_t ch = 0; ch < L.count; ++ch) {
            const float* x = bus + (size_t)ch * 256;
            for (int i = 0; i < 256; ++i) {
                if (b > 8) { const double d = fabs((double)x[i] - (double)(i ? x[i - 1] : prev[ch])); if (d > worst) worst = d; }
                if (fabs(x[i]) > top) top = fabs(x[i]);
                pw += (double)x[i] * x[i];
            }
            prev[ch] = x[255];
        }
        float pan[3], dop[3];
        rt_source_render_pos(rt, h, pan, dop);
        const double dd = sqrt(pow(pan[0] - L.ref[0], 2) + pow(pan[1] - L.ref[1], 2) + pow(pan[2] - L.ref[2], 2));
        if (t > 0.5 && t < 0.95) { if (pw > rest) rest = pw; }
        if (t >= 0.95 && t < 1.4) { if (pw > peak) peak = pw; if (dd < mind) mind = dd; }
    }
    rt_destroy(rt);
    if (step_ratio) *step_ratio = worst / (top / 256.0);
    if (closest) *closest = mind;
    return 10.0 * log10(peak / rest);
}

/* 7: the jump rule. A commit that moves a glide source faster than 100 m/s lands at once. */
static void check_jump(void) {
    /* either side of the line, on a cadence of exactly 4 blocks (21.33 ms: 100 m/s is 2.133 m) */
    double f_under, f_over; int l_under, l_over, l_off; double f_off;
    step_run(2.11, 4, 1, 0, &f_under, &l_under);
    step_run(2.16, 4, 1, 0, &f_over,  &l_over);
    step_run(2.11, 4, 0, 0, &f_off,   &l_off);
    printf("  a step in one commit, 21.33 ms after the last: 2.11 m (98.9 m/s) is %.0f %% of the way after one block and lands in %d blocks;\n"
           "    2.16 m (101.3 m/s) %.0f %% and %d; glide off, 2.11 m: %.0f %% and %d\n", 100.0 * f_under, l_under, 100.0 * f_over, l_over, 100.0 * f_off, l_off);
    CHECK(f_under < 0.5 && l_under >= 3, "a 98.9 m/s move did not glide: %.0f %% after one block, landed in %d", 100.0 * f_under, l_under);
    CHECK(f_under >= 0.0 && l_under > 0 && l_under < 16, "a 98.9 m/s move never landed (%d blocks)", l_under);
    CHECK(f_over == 1.0 && l_over == 1, "a 101.3 m/s move did not land at once: %.0f %% after one block, landed in %d", 100.0 * f_over, l_over);
    CHECK(f_off == 1.0 && l_off == 1, "glide off: a step did not land on the next block (%.0f %%, %d blocks)", 100.0 * f_off, l_off);
    /* the line is a distance in the room: the same two steps straight up, and along z */
    for (int ax = 1; ax < 3; ++ax) {
        double fu, fo; int lu, lo;
        step_run(2.11, 4, 1, ax, &fu, &lu);
        step_run(2.16, 4, 1, ax, &fo, &lo);
        printf("    along %c: 2.11 m is %.0f %% after one block and lands in %d; 2.16 m %.0f %% and %d\n", "xyz"[ax], 100.0 * fu, lu, 100.0 * fo, lo);
        CHECK(fu < 0.5 && lu >= 3 && lu < 16, "a 98.9 m/s move along %c did not glide: %.0f %% after one block, landed in %d", "xyz"[ax], 100.0 * fu, lu);
        CHECK(fo == 1.0 && lo == 1, "a 101.3 m/s move along %c did not land at once: %.0f %% after one block, landed in %d", "xyz"[ax], 100.0 * fo, lo);
    }
    /* a 1 m step is 47 m/s here and glides; made with glide off and on around it, it is a jump */
    double f_g, f_tog; int l_g, l_tog;
    step_run(1.0, 4, 1, 0, &f_g, &l_g);
    step_run(1.0, 4, 2, 0, &f_tog, &l_tog);
    printf("    a 1 m step (46.9 m/s): lands in %d blocks; with glide off and on again around the move: %d\n", l_g, l_tog);
    CHECK(l_g >= 3, "a 1 m step of a glide source landed in %d blocks: it did not glide", l_g);
    CHECK(f_tog == 1.0 && l_tog == 1, "glide off and on around a move is not a jump: %.0f %% after one block, landed in %d", 100.0 * f_tog, l_tog);

    /* through the head at 60 Hz commits (180 m/s): a jump. The gains ramp across one block from one
     * side's to the other's, and a mix of two gain sets is never louder than the louder one. */
    double sr[2], cl[2], db[2];
    for (int gl = 0; gl < 2; ++gl) db[gl] = tele_run(gl, 60.0, &sr[gl], &cl[gl]);
    printf("  3 m across the head in one 60 Hz commit (rolloff 2): loudest block on the way against rest, glide off %+.2f dB, on %+.2f dB (closest solve %.2f m);\n"
           "    largest sample step against a one-block ramp of the peak: %.3f and %.3f\n", db[0], db[1], cl[1], sr[0], sr[1]);
    CHECK(db[1] < TELE_DB, "a teleport through the head, glide on: the loudest block on the way is %+.2f dB against rest", db[1]);
    CHECK(cl[1] > 1.4, "a teleport through the head, glide on: a block was solved %.2f m from the listener", cl[1]);
    for (int gl = 0; gl < 2; ++gl)
        CHECK(sr[gl] <= 1.001, "a teleport, glide %s: a gain stepped %.3f times a one-block ramp in one sample", gl ? "on" : "off", sr[gl]);
    /* the same move at 30 Hz commits is 90 m/s, under the line: it GLIDES, through the head. Not a
     * check of what is wanted: the pin of what the rule does, so a change to it shows here. */
    double cl30; const double db30 = tele_run(1, 30.0, NULL, &cl30);
    printf("    the same move at 30 Hz commits (90 m/s, under the line) glides: %+.1f dB, closest solve %.2f m\n", db30, cl30);
    CHECK(cl30 < 0.5, "3 m in one 30 Hz commit no longer glides through the head (closest solve %.2f m): update docs/api.md, Glide", cl30);
}

#define LIFE_V 2.0                     /* m/s: the straight-line motion of the timing and lifecycle harnesses */

/* A glide source that alternates between two places 2 m apart every `period` seconds, committed
 * only when it changes (no stamp): the share of the blocks from 1 s on that render it AT a place
 * (within 2 cm), after the review's probe. */
static double alt_share(double period) {
    static Layout L; layout_default(&L);
    RtCore* rt = rt_create(8, 4, SR, L.count);
    rt_set_layout(rt, &L); rt_set_limiter(rt, 0);
    char err[64];
    const uint32_t snd = rt_load_sound(rt, WAV_DC, err, sizeof err);
    const uint32_t h = rt_source_create(rt);
    rt_source_set_glide(rt, h, true);
    const float q[4] = { 0, 0, 0, 1 };
    rt_set_listener(rt, L.ref, q);
    const float xa = L.ref[0] - 1.f, xb = L.ref[0] + 1.f, y = L.ref[1], z = L.ref[2] + 1.f;
    rt_source_set_pos(rt, h, xa, y, z);
    rt_source_play(rt, h, snd, true);
    rt_commit(rt);
    static float bus[BWA_MAX_CHANNELS * 256];
    bwa_timestamp ts; memset(&ts, 0, sizeof ts);
    long side = 0; int at = 0, n = 0;
    for (int b = 0; b < (int)(3.0 * SR / 256); ++b) {
        const double t = (double)b * 256 / SR;
        const long now = (long)floor(t / period + 1e-9);
        if (now != side) { side = now; rt_source_set_pos(rt, h, (side & 1) ? xb : xa, y, z); rt_commit(rt); }
        rt_render(rt, bus, 256, &ts);
        float pan[3], dop[3];
        rt_source_render_pos(rt, h, pan, dop);
        if (t < 1.0) continue;
        ++n; at += fabs((double)pan[0] - xa) < 0.02 || fabs((double)pan[0] - xb) < 0.02;
    }
    rt_destroy(rt);
    return (double)at / n;
}

/* A glide source at LIFE_V along x, a commit every 3 blocks (no stamp), and no commit at all from
 * 0.3 s to 0.6 s (a gap, past the cap). Returns how many of the 80 blocks after the block that
 * drains the resume moved the render position by less than 0.9 of one block of the motion. */
static int stall_run(void) {
    static Layout L; layout_default(&L);
    RtCore* rt = rt_create(8, 4, SR, L.count);
    rt_set_layout(rt, &L); rt_set_limiter(rt, 0);
    char err[64];
    const uint32_t snd = rt_load_sound(rt, WAV_DC, err, sizeof err);
    const uint32_t h = rt_source_create(rt);
    rt_source_set_glide(rt, h, true);
    const float q[4] = { 0, 0, 0, 1 };
    rt_set_listener(rt, L.ref, q);
    const float x0 = L.ref[0] - 3.f, y = L.ref[1], z = L.ref[2] + 1.f;
    rt_source_set_pos(rt, h, x0, y, z);
    rt_source_play(rt, h, snd, true);
    rt_commit(rt);
    static float bus[BWA_MAX_CHANNELS * 256];
    bwa_timestamp ts; memset(&ts, 0, sizeof ts);
    const int s0 = 57, s1 = 114;                             /* 0.304 s and 0.608 s: the resume is in the window's second bucket */
    const double per_block = LIFE_V * 256.0 / SR;
    float prev = x0; int weak = 0;
    for (int b = 1; b <= s1 + 80; ++b) {
        if (b % 3 == 0 && (b < s0 || b >= s1)) {
            rt_source_set_pos(rt, h, (float)(x0 + LIFE_V * (double)b * 256 / SR), y, z);
            rt_commit(rt);
        }
        rt_render(rt, bus, 256, &ts);
        float pan[3], dop[3];
        rt_source_render_pos(rt, h, pan, dop);
        if (b > s1) weak += ((double)pan[0] - prev) < 0.9 * per_block;
        prev = pan[0];
    }
    rt_destroy(rt);
    return weak;
}

/* 7b: the placement clock's GAP rule. A commit more than the 150 ms cap after the last one is not
 * a path to walk at the catch-up rate: the placement goes straight to its delay behind the new
 * commit, so the step is there at once but for the last placement delay of it. This is what a
 * client that commits only on a change gets, and without it such a step takes 0.8 of the gap to
 * land (the catch-up rate over the whole gap). */
static void check_gap(void) {
    double f_chg, f_cad, f_near, lv, land_chg, land_cad, land_near;
    step_case(1.0, 0.0,  0.300, 0, 0.0, &f_chg,  &lv, &land_chg);     /* nothing committed for 300 ms, then the step */
    step_case(1.0, 60.0, 0.300, 0, 0.0, &f_cad,  &lv, &land_cad);     /* a 60 Hz client that paused 300 ms */
    step_case(1.0, 60.0, 0.100, 0, 0.0, &f_near, &lv, &land_near);    /* a 100 ms pause is under the cap: a path */
    printf("  a 1 m step alone after a gap: 300 ms with no cadence before it, %.0f %% of the way after one block, landed %.1f ms after its commit;\n"
           "    60 Hz and then 300 ms of nothing: %.0f %% and %.1f ms; 60 Hz and then 100 ms (under the cap, a path): %.0f %% and %.1f ms\n",
           100.0 * f_chg, land_chg, 100.0 * f_cad, land_cad, 100.0 * f_near, land_near);
    CHECK(f_chg > 0.9 && land_chg > 0.0 && land_chg < 40.0, "a step 300 ms after the last commit is %.0f %% of the way after one block and landed after %.1f ms: a gap is walked, not jumped", 100.0 * f_chg, land_chg);
    CHECK(f_cad > 0.9 && land_cad > 0.0 && land_cad < 40.0, "60 Hz, a 300 ms pause, a step: %.0f %% of the way after one block, landed after %.1f ms", 100.0 * f_cad, land_cad);
    CHECK(f_near < 0.5 && land_near > 60.0, "a step 100 ms after the last commit is %.0f %% of the way after one block (landed %.1f ms): under the cap it is a path", 100.0 * f_near, land_near);
    /* The same 300 ms pause with a 100 ms hitch in the window before it. The Doppler delay holds
     * the hitch (about 120 ms); the placement must not, so the step still lands within the
     * placement's own delay. Two lines carry that: the gap's interval is not this commit's
     * cadence (dopc_commit, `dl`), and the gap re-aims at the placement delay (dopc_block). */
    double f_hit, land_hit;
    step_case(1.0, 60.0, 0.300, 0, 0.100, &f_hit, &lv, &land_hit);
    printf("    60 Hz with a 100 ms hitch at 0.5 s, then 300 ms of nothing: %.0f %% and %.1f ms\n", 100.0 * f_hit, land_hit);
    CHECK(f_hit > 0.9 && land_hit > 0.0 && land_hit < 40.0, "a hitch in the window, a 300 ms pause, a step: %.0f %% of the way after one block, landed after %.1f ms (the placement took the Doppler delay)", 100.0 * f_hit, land_hit);
    /* A pause in the client's FIRST half second: one bucket holds intervals, so there is no
     * second interval to stand on and the placement takes the Doppler delay (dopc_commit,
     * `iv2 > 0`). Placed by this commit's own interval instead, which is none, the source lands
     * on its commit at once and stands there until the next one: a stair, right after the pause. */
    const int weak = stall_run();
    printf("    a 300 ms pause at 0.3 s, then the motion goes on: blocks after the resume moving under 0.9 of the motion: %d\n", weak);
    CHECK(weak == 0, "a pause in the first half second: the source moved slow or stood in %d blocks after the resume", weak);
    const double s200 = alt_share(0.200), s160 = alt_share(0.160);
    printf("    a source that changes place every 200 ms, committed on the change: at a place in %.0f %% of the blocks; every 160 ms: %.0f %%\n", 100.0 * s200, 100.0 * s160);
    CHECK(s200 > 0.95 && s160 > 0.95, "a source that alternates on a period over the cap is at a place only %.0f %% (200 ms) and %.0f %% (160 ms) of the time", 100.0 * s200, 100.0 * s160);
}

/* A glide source at LIFE_V along x whose client changes its timing for good at about 1.0 s:
 *   kind 0: the commit interval goes from 3 blocks to 9 (no stamp);
 *   kind 1: the commits start to trail their frames by 6 blocks (the engine's stamp, each commit
 *           carrying the position of the frame it is stamped with; two commits are lost while the
 *           queue builds, so no stamp goes back and the stamp interval stays 3 blocks).
 * Returns how many of the 72 blocks after the first commit on the new timing moved the render
 * position by less than 0.6 of one block of the motion: a source that waits for its commits. */
static int slow_run(int kind) {
    static Layout L; layout_default(&L);
    RtCore* rt = rt_create(8, 4, SR, L.count);
    rt_set_layout(rt, &L); rt_set_limiter(rt, 0);
    char err[64];
    const uint32_t snd = rt_load_sound(rt, WAV_DC, err, sizeof err);
    const uint32_t h = rt_source_create(rt);
    rt_source_set_glide(rt, h, true);
    const float q[4] = { 0, 0, 0, 1 };
    rt_set_listener(rt, L.ref, q);
    const float x0 = L.ref[0] - 3.f, y = L.ref[1], z = L.ref[2] + 1.f;
    rt_source_set_pos(rt, h, x0, y, z);
    rt_source_play(rt, h, snd, true);
    if (kind) rt_commit_stamped(rt, (uint64_t)(100.0 * 1e9)); else rt_commit(rt);
    static float bus[BWA_MAX_CHANNELS * 256];
    bwa_timestamp ts; memset(&ts, 0, sizeof ts);
    const int b1 = 189;                                      /* 1.008 s, on both cadences */
    const int first = b1 + 9;                                /* the first commit on the new timing (both kinds) */
    const double per_block = LIFE_V * 256.0 / SR;
    float prev = x0; int weak = 0;
    for (int b = 1; b < first + 73; ++b) {
        int due = b % 3 == 0, late = 0;
        if (kind == 0 && b > b1) due = b % 9 == 0;
        if (kind == 1 && b > b1) { due = due && b >= first; late = 6; }
        if (due) {
            const double ft = (double)(b - late) * 256 / SR;
            rt_source_set_pos(rt, h, (float)(x0 + LIFE_V * ft), y, z);
            if (kind) rt_commit_stamped(rt, (uint64_t)((ft + 100.0) * 1e9)); else rt_commit(rt);
        }
        rt_render(rt, bus, 256, &ts);
        float pan[3], dop[3];
        rt_source_render_pos(rt, h, pan, dop);
        if (b > first) weak += ((double)pan[0] - prev) < 0.6 * per_block;
        prev = pan[0];
    }
    rt_destroy(rt);
    return weak;
}

/* 9b: a client that slows down is believed at once. The placement delay is never under THIS
 * commit's own interval and lateness, so the first commit on a longer interval, or the first late
 * one, already asks for the delay that covers it. Without that the placement runs into its newest
 * commit and waits there, every frame, until a second half-second bucket has learned the new
 * timing: a staircase with the corners rounded, for up to a second. */
static void check_slow(void) {
    const int w_iv = slow_run(0), w_late = slow_run(1);
    printf("  a client that slows down at 1 s (%.0f m/s): of the 72 blocks after its first slow commit, the render position moved under 0.6 of a block's travel\n"
           "    in %d (the commit interval goes from 16 to 48 ms) and %d (the commits start to trail their frames by 32 ms)\n", LIFE_V, w_iv, w_late);
    CHECK(w_iv == 0, "the commit interval tripled: the source waited on its commits in %d of the next 72 blocks (the placement delay ignored this commit's interval)", w_iv);
    CHECK(w_late == 0, "the commits began to trail by 32 ms: the source waited on its commits in %d of the next 72 blocks (the placement delay ignored this commit's lateness)", w_late);
}

/* The lifecycle harness (after the review's): a source moves along x at LIFE_V on 60 Hz frames with
 * the engine's stamp (EV_HITCH_NOSTAMP: rt_commit, the manual sink's), something happens at 1.0 s,
 * and each block records the render x against the true x at the block's end. Steady state is
 * -LIFE_V x delay. */
enum { EV_NONE, EV_REPLAY, EV_STOP_PLAY, EV_FIRST_PLAY, EV_SLOT_REUSE, EV_HITCH, EV_HITCH_NOSTAMP, EV_GLIDE_ON_OFF,
       EV_PLAY_AT_WAIT, EV_UNPAUSE_PLAY, EV_PAUSE_PLAY, EV_GPAUSE_PLAY, EV_APAUSE_PLAY, EV_SEEK_PLAY,
       EV_PLAY_PLAY, EV_PLAY_COMMIT_PLAY, EV_PLAY_STOP_PLAY, EV_FIRST_PLAY_PLAY };
typedef struct { int nblk, b_ev, b_ev2; double* err; double* derr; double* dd; unsigned char* ok; unsigned char* at_commit; } Life;
static void life_free(Life* l) { free(l->err); free(l->derr); free(l->dd); free(l->ok); free(l->at_commit); memset(l, 0, sizeof *l); }
static int life_run(int ev, int glide, double seconds, Life* l) {
    static Layout L; layout_default(&L);
    memset(l, 0, sizeof *l);
    RtCore* rt = rt_create(8, 4, SR, L.count);
    if (!rt) return 0;
    rt_set_layout(rt, &L); rt_set_limiter(rt, 0);
    char err[64];
    const uint32_t snd = rt_load_sound(rt, WAV_DC, err, sizeof err);
    uint32_t h = rt_source_create(rt);
    const float q[4] = { 0, 0, 0, 1 };
    rt_set_listener(rt, L.ref, q);
    const float x0 = L.ref[0] - 3.f, y = L.ref[1], z = L.ref[2] + 1.f;
    rt_source_set_pos(rt, h, x0, y, z);
    rt_source_set_doppler(rt, h, true);                      /* so the Doppler target's position is recorded too */
    if (glide && ev != EV_GLIDE_ON_OFF) rt_source_set_glide(rt, h, true);
    if (ev == EV_GPAUSE_PLAY) rt_source_set_group(rt, h, 1);
    if (ev != EV_FIRST_PLAY && ev != EV_FIRST_PLAY_PLAY) rt_source_play(rt, h, snd, true);
    const int stamped = ev != EV_HITCH_NOSTAMP;
    if (stamped) rt_commit_stamped(rt, (uint64_t)(100.0 * 1e9)); else rt_commit(rt);
    static float bus[BWA_MAX_CHANNELS * 256];
    bwa_timestamp ts; memset(&ts, 0, sizeof ts);
    l->nblk = (int)(seconds * SR / 256);
    l->b_ev = (int)ceil(1.0 * SR / 256); l->b_ev2 = (int)ceil(2.0 * SR / 256);
    l->err = calloc((size_t)l->nblk, sizeof *l->err); l->derr = calloc((size_t)l->nblk, sizeof *l->derr);
    l->dd = calloc((size_t)l->nblk, sizeof *l->dd);
    l->ok = calloc((size_t)l->nblk, 1); l->at_commit = calloc((size_t)l->nblk, 1);
    long fk = 1; int done = 0, half = 0; double skip_until = -1.0; float com = x0;
    for (int b = 0; b < l->nblk; ++b) {
        const double t = (double)b * 256 / SR;
        for (; (double)fk / 60.0 <= t; ++fk) {
            const double ft = (double)fk / 60.0;
            if (ft < skip_until) continue;                   /* a hitch: no frames at all */
            com = (float)(x0 + LIFE_V * ft);
            rt_source_set_pos(rt, h, com, y, z);
            if (!half && ft >= 0.5) {                        /* the setups that need the voice silent first */
                half = 1;
                if (ev == EV_PLAY_AT_WAIT) rt_source_play_at(rt, h, snd, true, (uint64_t)SR * 100u);   /* a start that never comes */
                if (ev == EV_UNPAUSE_PLAY) rt_source_set_paused(rt, h, true);
            }
            if (!done && ft >= 1.0) {
                done = 1;
                if (ev == EV_REPLAY) rt_source_play(rt, h, snd, true);
                if (ev == EV_STOP_PLAY) { rt_source_stop(rt, h); rt_source_play(rt, h, snd, true); }
                if (ev == EV_FIRST_PLAY || ev == EV_PLAY_AT_WAIT) rt_source_play(rt, h, snd, true);
                if (ev == EV_UNPAUSE_PLAY) { rt_source_set_paused(rt, h, false); rt_source_play(rt, h, snd, true); }
                if (ev == EV_PAUSE_PLAY) { rt_source_set_paused(rt, h, true); rt_source_play(rt, h, snd, true); }
                if (ev == EV_GPAUSE_PLAY) { rt_group_set_paused(rt, 1, true); rt_source_play(rt, h, snd, true); rt_group_set_paused(rt, 1, false); }
                if (ev == EV_APAUSE_PLAY) { rt_set_all_paused(rt, 1); rt_source_play(rt, h, snd, true); }
                if (ev == EV_SEEK_PLAY) { rt_source_seek(rt, h, 0); rt_source_play(rt, h, snd, true); }
                if (ev == EV_PLAY_PLAY || ev == EV_FIRST_PLAY_PLAY) { rt_source_play(rt, h, snd, true); rt_source_play(rt, h, snd, true); }
                if (ev == EV_PLAY_COMMIT_PLAY) {             /* two frames' plays in one drain, as behind a deep pull */
                    rt_source_play(rt, h, snd, true);
                    if (stamped) rt_commit_stamped(rt, (uint64_t)((ft + 100.0) * 1e9)); else rt_commit(rt);
                    rt_source_play(rt, h, snd, true);
                }
                if (ev == EV_PLAY_STOP_PLAY) { rt_source_play(rt, h, snd, true); rt_source_stop(rt, h); rt_source_play(rt, h, snd, true); }
                if (ev == EV_HITCH || ev == EV_HITCH_NOSTAMP) skip_until = ft + 0.1;
                if (ev == EV_GLIDE_ON_OFF) rt_source_set_glide(rt, h, true);
                if (ev == EV_SLOT_REUSE) {
                    rt_source_destroy(rt, h); rt_commit_stamped(rt, (uint64_t)((ft + 100.0) * 1e9));
                    h = rt_source_create(rt);
                    rt_source_set_glide(rt, h, glide != 0);
                    rt_source_set_pos(rt, h, com, y, z);
                    rt_source_play(rt, h, snd, true);
                }
            }
            if (ev == EV_GLIDE_ON_OFF && done == 1 && ft >= 2.0) { rt_source_set_glide(rt, h, false); done = 2; }
            if (stamped) rt_commit_stamped(rt, (uint64_t)((ft + 100.0) * 1e9)); else rt_commit(rt);
        }
        rt_render(rt, bus, 256, &ts);
        if (ev == EV_APAUSE_PLAY && b == l->b_ev) rt_set_all_paused(rt, 0);   /* the engine pause covered the play's drain only */
        float pan[3] = { 0, 0, 0 }, dop[3] = { 0, 0, 0 };
        l->ok[b] = rt_source_render_pos(rt, h, pan, dop) ? 1 : 0;
        l->dd[b] = rt_doppler_delay(rt, h);
        const double xt = x0 + LIFE_V * (double)(b + 1) * 256 / SR;
        l->err[b] = ((double)pan[0] - xt) * 1e3; l->derr[b] = ((double)dop[0] - xt) * 1e3;
        l->at_commit[b] = pan[0] == com;
    }
    rt_destroy(rt);
    return 1;
}

/* 8: THE PLAY RULE. A retrigger of a glide voice that is HEARD joins its motion. Every other play
 * starts COLD, on its commit: the next commit fills the history, so the source holds there for one
 * placement delay and then follows. What counts as heard is one test at CMD_PLAY, and each of its
 * terms has a case here: a first play (not playing), stop and play in one frame (stopping), a
 * play_at that has not started (onset_first), an un-pause in the play's frame (the gate has not
 * reopened), and a pause of its own, its group's or the engine's in the play's frame. A seek
 * pending is not silence, so a seek and a play in one frame join. A play earlier in the same drain
 * that found it heard vouches for a later one (it has just reset the first-block and gate state),
 * unless a stop or a pause came between. */
static double life_cents(const Life* l, int b) {
    return 1200.0 * log2(1.0 - (l->dd[b] - l->dd[b - 1]) / 256.0);
}
/* A source receding at LIFE_V with Doppler on, retriggered every `every` 60 Hz frames while it
 * plays, the device pulling `pull` frames at a time (pull/256 blocks back to back once every frame
 * due is committed, after the review's rev5_play S). A pull deeper than the retrigger interval puts
 * two frames' plays in ONE drain: the second must find the voice heard too. Per-block pitch from
 * 1.3 s, read from the Doppler read delay. */
static void retrig_pull_run(int pull, int every, int glide, double* cmin, double* cmax) {
    static Layout L; layout_default(&L);
    RtCore* rt = rt_create(8, 4, SR, L.count);
    rt_set_layout(rt, &L); rt_set_limiter(rt, 0);
    char err[64];
    const uint32_t snd = rt_load_sound(rt, WAV_DC, err, sizeof err);
    const uint32_t h = rt_source_create(rt);
    const float q[4] = { 0, 0, 0, 1 };
    rt_set_listener(rt, L.ref, q);
    const float x = L.ref[0] + 0.3f, y = L.ref[1], z0 = L.ref[2] + 1.0f;
    rt_source_set_pos(rt, h, x, y, z0);
    rt_source_set_glide(rt, h, glide != 0);
    rt_source_set_doppler(rt, h, true);
    rt_source_play(rt, h, snd, true);
    rt_commit_stamped(rt, (uint64_t)(100.0 * 1e9));
    static float bus[BWA_MAX_CHANNELS * 256];
    bwa_timestamp ts; memset(&ts, 0, sizeof ts);
    const int per = pull / 256;
    long fk = 1; double prevd = -1.0;
    *cmin = 1e9; *cmax = -1e9;
    for (int b = 0; b < (int)(3.0 * SR / 256); b += per) {
        const double t = (double)b * 256 / SR;
        for (; (double)fk / 60.0 <= t; ++fk) {
            const double ft = (double)fk / 60.0;
            rt_source_set_pos(rt, h, x, y, (float)(z0 + LIFE_V * ft));
            if (ft > 1.0 && fk % every == 0) rt_source_play(rt, h, snd, true);
            rt_commit_stamped(rt, (uint64_t)((ft + 100.0) * 1e9));
        }
        for (int k = 0; k < per; ++k) {
            ts.sample_pos = (uint64_t)(b + k) * 256;
            rt_render(rt, bus, 256, &ts);
            const double d = rt_doppler_delay(rt, h);
            if (b + k > (int)(1.3 * SR / 256) && prevd >= 0.0) {
                const double c = 1200.0 * log2(1.0 - (d - prevd) / 256.0);
                if (c < *cmin) *cmin = c;
                if (c > *cmax) *cmax = c;
            }
            prevd = d;
        }
    }
    rt_destroy(rt);
}
/* A first play that started cold does not vouch for a second play in the same drain. Behind a
 * 2048-frame pull, frames k and k+1 both play a silent moving glide source and both commit before
 * one drain. Neither play finds it heard, so the second re-arms the cold start and the first block
 * lands on frame k+1's commit. Were the first play's drain taken as "heard", the second would join
 * the history frame k's commit had just filled and render a placement delay behind. */
static int cold_twice_on_commit(void) {
    static Layout L; layout_default(&L);
    RtCore* rt = rt_create(8, 4, SR, L.count);
    rt_set_layout(rt, &L); rt_set_limiter(rt, 0);
    char err[64];
    const uint32_t snd = rt_load_sound(rt, WAV_DC, err, sizeof err);
    const uint32_t h = rt_source_create(rt);
    const float q[4] = { 0, 0, 0, 1 };
    rt_set_listener(rt, L.ref, q);
    const float x0 = L.ref[0] - 3.f, y = L.ref[1], z = L.ref[2] + 1.f;
    rt_source_set_glide(rt, h, true);
    rt_source_set_pos(rt, h, x0, y, z);
    rt_commit_stamped(rt, (uint64_t)(100.0 * 1e9));
    static float bus[BWA_MAX_CHANNELS * 256];
    bwa_timestamp ts; memset(&ts, 0, sizeof ts);
    long fk = 1; float com = x0; int on = -1;
    for (int b = 0; b < (int)(1.5 * SR / 256); b += 8) {
        const double t = (double)b * 256 / SR;
        int first = 0;
        for (; (double)fk / 60.0 <= t; ++fk) {
            const double ft = (double)fk / 60.0;
            com = (float)(x0 + LIFE_V * ft);
            rt_source_set_pos(rt, h, com, y, z);
            if (b == 192 && (double)(fk + 1) / 60.0 <= t) { rt_source_play(rt, h, snd, true); first = 1; }
            else if (first) { rt_source_play(rt, h, snd, true); first = 2; }
            rt_commit_stamped(rt, (uint64_t)((ft + 100.0) * 1e9));
        }
        for (int k = 0; k < 8; ++k) {
            ts.sample_pos = (uint64_t)(b + k) * 256;
            rt_render(rt, bus, 256, &ts);
            if (first == 2 && k == 0) { float pan[3], dop[3]; rt_source_render_pos(rt, h, pan, dop); on = pan[0] == com; }
        }
    }
    rt_destroy(rt);
    return on;
}

static void check_retrig_pull(void) {
    static const struct { int pull, every; } R[] = { { 256, 2 }, { 2048, 2 }, { 4096, 3 } };
    const int ct = cold_twice_on_commit();
    printf("  a silent moving glide source played in two frames that share one 2048-frame pull: first block %s\n",
           ct == 1 ? "on the newest commit" : ct == 0 ? "NOT on the newest commit" : "never rendered");
    CHECK(ct == 1, "two cold plays in one drain: the second joined the history the first one's commit filled");
    const double steady = 1200.0 * log2(1.0 / (1.0 + LIFE_V / 343.0));
    printf("  a Doppler source receding at %.0f m/s (steady %.1f cents), retriggered while it plays, per-block pitch from 1.3 s (glide off / on):\n", LIFE_V, steady);
    for (size_t i = 0; i < sizeof R / sizeof R[0]; ++i) {
        double lo0, hi0, lo1, hi1;
        retrig_pull_run(R[i].pull, R[i].every, 0, &lo0, &hi0);
        retrig_pull_run(R[i].pull, R[i].every, 1, &lo1, &hi1);
        printf("    every %d frames, %4d-frame pulls: %+.1f to %+.1f / %+.1f to %+.1f cents\n", R[i].every, R[i].pull, lo0, hi0, lo1, hi1);
        CHECK(lo1 > steady - 1.5 && hi1 < steady + 1.5, "retrigger every %d frames behind %d-frame pulls, glide on: the pitch read %+.1f to %+.1f cents against a steady %+.1f (a second play in one drain started cold)",
              R[i].every, R[i].pull, lo1, hi1, steady);
    }
}

static void check_life(void) {
    Life n;
    if (!life_run(EV_NONE, 1, 3.0, &n)) { CHECK(0, "life"); return; }
    double steady = 0.0; for (int b = n.b_ev - 20; b < n.b_ev; ++b) steady += n.err[b] / 20.0;
    printf("  a glide source at %.0f m/s, 60 Hz: render x less true x, steady %.1f mm (a frame is %.1f mm; on its commit it would read about %+.0f)\n",
           LIFE_V, steady, LIFE_V / 60.0 * 1e3, -LIFE_V * 0.008 * 1e3);
    static const struct { int ev; const char* name; } J[] = {
        { EV_REPLAY, "played again while playing" }, { EV_SEEK_PLAY, "a seek and a play in one frame" },
        { EV_PLAY_PLAY, "played twice in one frame while playing" }, { EV_PLAY_COMMIT_PLAY, "play, commit, play in one drain while playing" } };
    for (size_t i = 0; i < sizeof J / sizeof J[0]; ++i) {
        Life l;
        if (!life_run(J[i].ev, 1, 3.0, &l)) { CHECK(0, "life"); life_free(&n); return; }
        double lo = 1e9, hi = -1e9; int seen = 0;
        for (int b = l.b_ev; b < l.b_ev + 60; ++b) if (l.ok[b]) { ++seen; if (l.err[b] < lo) lo = l.err[b]; if (l.err[b] > hi) hi = l.err[b]; }
        printf("    joins: %-52s %.1f to %.1f mm over the next 60 blocks\n", J[i].name, lo, hi);
        CHECK(seen >= 58, "%s: the voice rendered only %d of the 60 blocks after the event", J[i].name, seen);
        CHECK(hi < steady + LIFE_TOL_MM && lo > steady - LIFE_TOL_MM, "%s: the render position left the motion (%.1f to %.1f mm, steady %.1f): a retrigger of a heard glide voice is not on it", J[i].name, lo, hi, steady);
        life_free(&l);
    }
    static const struct { int ev; const char* name; } C[] = {
        { EV_FIRST_PLAY, "first play of a source that moved unplayed for 1 s" }, { EV_STOP_PLAY, "stop, then play in one frame" },
        { EV_PLAY_AT_WAIT, "played while a play_at has not started" }, { EV_UNPAUSE_PLAY, "un-paused and played in one frame" },
        { EV_PAUSE_PLAY, "paused and played in one frame" }, { EV_GPAUSE_PLAY, "its group paused around the play" },
        { EV_APAUSE_PLAY, "the engine paused over the play's block" }, { EV_PLAY_STOP_PLAY, "play, stop, play in one frame" },
        { EV_FIRST_PLAY_PLAY, "a first play made twice in one frame" } };
    for (size_t i = 0; i < sizeof C / sizeof C[0]; ++i) {
        Life l;
        if (!life_run(C[i].ev, 1, 3.0, &l)) { CHECK(0, "life"); life_free(&n); return; }
        /* On its commit at the play's block, never behind the path, never backing up, and on the
         * path again within 8 blocks (43 ms: the placement delay is about 23). */
        double lo = 1e9; int back = 0, rejoin = -1;
        for (int b = l.b_ev; b < l.b_ev + 60; ++b) {
            if (l.err[b] < lo) lo = l.err[b];
            if (b > l.b_ev && (l.err[b] - l.err[b - 1]) * 1e-3 + LIFE_V * 256.0 / SR < -1e-6) ++back;
            if (rejoin < 0 && fabs(l.err[b] - steady) < LIFE_TOL_MM) rejoin = b - l.b_ev;
            else if (rejoin >= 0 && fabs(l.err[b] - steady) >= LIFE_TOL_MM) rejoin = 1000;
        }
        printf("    cold:  %-52s first block %s (%+.1f mm), on the path from block %d\n", C[i].name,
               l.at_commit[l.b_ev] ? "on its commit" : "NOT on its commit", l.err[l.b_ev], rejoin);
        CHECK(l.ok[l.b_ev] && l.at_commit[l.b_ev], "%s: the first block is not on the committed position (it joined the motion, %+.1f mm)", C[i].name, l.err[l.b_ev]);
        CHECK(lo > steady - LIFE_TOL_MM && back == 0, "%s: the cold start fell behind the path (%.1f mm, steady %.1f) or backed up (%d blocks)", C[i].name, lo, steady, back);
        CHECK(rejoin >= 1 && rejoin <= 8, "%s: back on the path at block %d after the play, expected 1 to 8", C[i].name, rejoin);
        if (C[i].ev == EV_FIRST_PLAY) {
            /* THE COST, measured: the position error for the first blocks, and the Doppler pitch
             * against the same motion played from the start (EV_NONE). Every play resets the
             * Doppler line to a standing source, glide or not, so the same first play with glide
             * off is the floor the pitch is read against. */
            printf("      the cost: render x less true x for the first 8 blocks:");
            for (int b = l.b_ev; b < l.b_ev + 8; ++b) printf(" %.1f", l.err[b]);
            printf(" mm (steady %.1f)\n", steady);
            Life n0, l0;
            if (!life_run(EV_NONE, 0, 3.0, &n0) || !life_run(EV_FIRST_PLAY, 0, 3.0, &l0)) { CHECK(0, "life"); life_free(&l); life_free(&n); return; }
            double worst = 0.0, worst0 = 0.0; int settle = -1;
            for (int b = l.b_ev + 1; b < l.b_ev + 60; ++b) {
                const double d = fabs(life_cents(&l, b) - life_cents(&n, b)), d0 = fabs(life_cents(&l0, b) - life_cents(&n0, b));
                if (d > worst) worst = d;
                if (d0 > worst0) worst0 = d0;
                if (d >= 0.5) settle = b - l.b_ev;
            }
            life_free(&n0); life_free(&l0);
            printf("      Doppler pitch against the same motion played from the start: %.1f cents worst (glide off: %.1f), within 0.5 cents from block %d (%.0f ms)\n",
                   worst, worst0, settle + 1, (settle + 1) * 256.0 / SR * 1e3);
            CHECK(worst < worst0 + 1.0, "first play: the Doppler pitch at the onset is %.1f cents off the motion's, %.1f with glide off", worst, worst0);
        }
        life_free(&l);
    }
    life_free(&n);
    /* ...and COLD when the history is not its own: a new source in a reused slot starts on its
     * commit, never on the previous occupant's knots, and joins the motion from the front */
    {
        Life l;
        if (!life_run(EV_SLOT_REUSE, 1, 3.0, &l)) { CHECK(0, "life"); return; }
        double lo = 1e9, hi = -1e9;
        for (int b = l.b_ev; b < l.b_ev + 60; ++b) if (l.ok[b]) { if (l.err[b] < lo) lo = l.err[b]; if (l.err[b] > hi) hi = l.err[b]; }
        printf("    %-52s %.1f to %.1f mm; first block on its commit: %s\n", "the slot is reused by a new source", lo, hi, l.at_commit[l.b_ev] ? "yes" : "no");
        CHECK(l.ok[l.b_ev] && l.at_commit[l.b_ev], "slot reuse: the new source's first block is not on its committed position");
        CHECK(lo > steady - LIFE_TOL_MM, "slot reuse: the new source was rendered %.1f mm behind the truth (steady is %.1f): it read knots that are not its own", lo, steady);
        life_free(&l);
    }
    /* glide turned ON in mid-flight (1.0 s) and OFF again (2.0 s). Before and after, every block is
     * on the committed position. On: the source never runs ahead of its commit and never backs up
     * (it holds for about one delay, then follows). Off: the committed position, on the next block. */
    {
        Life l;
        if (!life_run(EV_GLIDE_ON_OFF, 1, 3.0, &l)) { CHECK(0, "life"); return; }
        int off_bad = 0, back = 0, ahead = 0;
        for (int b = 2; b < l.nblk; ++b) {
            if (b < l.b_ev || b >= l.b_ev2) off_bad += !l.at_commit[b];
            else {
                /* err + true x is the render x: it must not decrease */
                const double dx = (l.err[b] - l.err[b - 1]) * 1e-3 + LIFE_V * 256.0 / SR;
                back += dx < -1e-6; ahead += l.err[b] > 1e-3;
            }
        }
        double mid = 0.0; for (int b = l.b_ev + 60; b < l.b_ev + 80; ++b) mid += l.err[b] / 20.0;
        printf("    glide on at 1.0 s, off at 2.0 s: %.1f mm at 1.35 s (steady %.1f); blocks off the commit outside: %d; backward steps %d, blocks ahead %d\n", mid, steady, off_bad, back, ahead);
        CHECK(off_bad == 0, "glide off (before the on, after the off): %d blocks were not on the committed position", off_bad);
        CHECK(back == 0 && ahead == 0, "glide on in mid-flight: the source backed up in %d blocks and ran ahead of the truth in %d", back, ahead);
        CHECK(fabs(mid - steady) < LIFE_TOL_MM, "glide on in mid-flight: %.1f mm behind after 0.35 s, steady is %.1f", mid, steady);
        /* The voice has Doppler on. Turning glide OFF changes where the gains are solved and
         * nothing about the Doppler target: its history is still this source's motion. (Were
         * the off to restart the history, the target would step forward by speed x delay, a
         * chirp.) The same is measured at the ON, where the history IS restarted, by design. */
        double d_on = 0.0, d_off = 0.0;
        for (int b = l.b_ev - 1; b < l.b_ev + 12; ++b)   { const double d = fabs(l.derr[b] - l.derr[b - 1]); if (d > d_on) d_on = d; }
        for (int b = l.b_ev2 - 1; b < l.b_ev2 + 12; ++b) { const double d = fabs(l.derr[b] - l.derr[b - 1]); if (d > d_off) d_off = d; }
        printf("      the Doppler target's largest block-to-block move against the truth: %.2f mm around the ON, %.2f mm around the OFF (it trails by %.1f mm)\n", d_on, d_off, -l.derr[l.b_ev2 - 2]);
        CHECK(d_off < 1.0, "glide off: the Doppler target of the same voice stepped %.1f mm against its motion", d_off);
        life_free(&l);
    }
}

/* 8b: glide turned ON between two commits. Until its next commit the voice has no history that
 * starts at the ON, and it renders the committed position, as it did the block before. Reading
 * the snapshots there would step it back by speed x delay and forward again on the commit. */
static void check_on_gap(void) {
    static Layout L; layout_default(&L);
    RtCore* rt = rt_create(8, 4, SR, L.count);
    rt_set_layout(rt, &L); rt_set_limiter(rt, 0);
    char e[64];
    const uint32_t snd = rt_load_sound(rt, WAV_TONE, e, sizeof e);
    const uint32_t h = rt_source_create(rt);
    const float q[4] = { 0, 0, 0, 1 };
    rt_set_listener(rt, L.ref, q);
    float com[3] = { L.ref[0] - 2.f, L.ref[1], L.ref[2] + 1.f };
    rt_source_set_pos(rt, h, com[0], com[1], com[2]);
    rt_source_play(rt, h, snd, true);
    rt_commit(rt);
    static float bus[BWA_MAX_CHANNELS * 256];
    bwa_timestamp ts; memset(&ts, 0, sizeof ts);
    int off_commit = 0, glides = 0;
    for (int b = 1; b < 260; ++b) {
        if (b % 4 == 0) { com[0] = L.ref[0] - 2.f + (float)(LIFE_V * b * 256.0 / SR); rt_source_set_pos(rt, h, com[0], com[1], com[2]); rt_commit(rt); }
        if (b == 202) rt_source_set_glide(rt, h, true);
        rt_render(rt, bus, 256, &ts);
        float pan[3], dop[3];
        rt_source_render_pos(rt, h, pan, dop);
        if (b == 202 || b == 203) off_commit += memcmp(pan, com, sizeof pan) != 0;
        if (b >= 220) glides += pan[0] < com[0];
    }
    rt_destroy(rt);
    CHECK(off_commit == 0, "glide turned on between two commits: %d of the 2 blocks before its next commit left the committed position", off_commit);
    CHECK(glides == 40, "glide turned on between two commits: the source trails its commits in only %d of 40 later blocks", glides);
}

/* 8c: a glide voice on a clock with NO snapshots. rt_set_layout empties them (the engine calls it
 * only before bwa_start; a core caller may call it while stopped) and leaves the voice's own
 * history warm. Until the next commit the voice renders its committed position: dopc_block puts
 * the placement on the newest knot, fraction 0, every block, whatever the last block left there. */
static void check_no_snapshots(void) {
    static Layout L; layout_default(&L);
    RtCore* rt = rt_create(8, 4, SR, L.count);
    rt_set_layout(rt, &L); rt_set_limiter(rt, 0);
    char e[64];
    const uint32_t snd = rt_load_sound(rt, WAV_DC, e, sizeof e);
    const uint32_t h = rt_source_create(rt);
    rt_source_set_glide(rt, h, true);
    const float q[4] = { 0, 0, 0, 1 };
    rt_set_listener(rt, L.ref, q);
    float com[3] = { L.ref[0] - 2.f, L.ref[1], L.ref[2] + 1.f };
    rt_source_set_pos(rt, h, com[0], com[1], com[2]);
    rt_source_play(rt, h, snd, true);
    rt_commit(rt);
    static float bus[BWA_MAX_CHANNELS * 256];
    bwa_timestamp ts; memset(&ts, 0, sizeof ts);
    int between = 0, off_after = 0;
    double err[320];
    for (int b = 1; b < 320; ++b) {
        if (b % 3 == 0) { com[0] = L.ref[0] - 2.f + (float)(LIFE_V * b * 256.0 / SR); rt_source_set_pos(rt, h, com[0], com[1], com[2]); rt_commit(rt); }
        if (b == 200) rt_set_layout(rt, &L);                 /* between two commits */
        rt_render(rt, bus, 256, &ts);
        float pan[3], dop[3];
        rt_source_render_pos(rt, h, pan, dop);
        if (b == 199) between = memcmp(pan, com, sizeof pan) != 0;
        if (b == 200) off_after = memcmp(pan, com, sizeof pan) != 0;
        err[b] = ((double)pan[0] - (L.ref[0] - 2.0 + LIFE_V * (b + 1) * 256.0 / SR)) * 1e3;
    }
    rt_destroy(rt);
    CHECK(between, "no snapshots: the glide source sat on its commit in the block before the layout change, so nothing is tested");
    CHECK(!off_after, "no snapshots: in the block after rt_set_layout a glide voice was not on its committed position");
    /* The commits after it start a new timeline: the source lands on the first (block 201), holds
     * for the delay, and from block 204 moves at its speed. A placement clock that took its stale
     * position for the start instead of re-aiming fell 8 mm back in one block (a quarter of a
     * block's travel) and crept up over the next 40. */
    const double per = LIFE_V * 256.0 / SR * 1e3;
    int slow = 0;
    for (int b = 204; b < 320; ++b) slow += (err[b] - err[b - 1]) + per < 0.9 * per;
    printf("  the timeline after rt_set_layout: blocks 200 to 206 at %.1f %.1f %.1f %.1f %.1f %.1f %.1f mm against the truth; %d slow blocks from 204\n",
           err[200], err[201], err[202], err[203], err[204], err[205], err[206], slow);
    CHECK(slow == 0, "no snapshots: after the restart the source moved under 0.9 of a block's travel in %d blocks (the placement clock started from its stale position)", slow);
}

/* 9: one 100 ms hitch. The placement is back near its steady delay within half a second; the
 * Doppler delay keeps the hitch for the life of its window, as it did (rt.c, THE DELAY). */
static void hitch_curve(int ev, int print, double* steady_ms, double* worst_after_ms, double* dop_at2_ms, double* rate_max, double* rate_first) {
    Life l;
    if (!life_run(ev, 1, 8.0, &l)) { *steady_ms = *worst_after_ms = *dop_at2_ms = *rate_max = *rate_first = -1.0; return; }
    /* the render position's travel per block against one block of the motion, over the hitch
     * and the catch-up: err + true x is the render x. `first`: the first block that moves again
     * after the hitch (the block that drains the late commit). */
    *rate_max = 0.0; *rate_first = -1.0;
    for (int b = l.b_ev + 1; b < l.b_ev + (int)(0.7 * SR / 256); ++b) {
        const double r = (l.err[b] - l.err[b - 1]) * 1e-3 / (LIFE_V * 256.0 / SR) + 1.0;
        if (r > *rate_max) *rate_max = r;
        if (*rate_first < 0.0 && b > l.b_ev + 12 && r > 0.01) *rate_first = r;
    }
    double st = 0.0; for (int b = l.b_ev - 40; b < l.b_ev; ++b) st += -l.err[b] / LIFE_V / 40.0;
    double worst = 0.0;
    for (int b = (int)(1.6 * SR / 256); b < l.nblk; ++b) { const double lag = -l.err[b] / LIFE_V; if (lag > worst) worst = lag; }
    *steady_ms = st; *worst_after_ms = worst; *dop_at2_ms = -l.derr[(int)(2.0 * SR / 256)] / LIFE_V;
    if (print) {
        static const double T[] = { 0.95, 1.05, 1.10, 1.15, 1.20, 1.25, 1.30, 1.40, 1.50, 1.60, 2.0, 3.0, 4.0, 4.9, 5.5, 6.5, 7.9 };
        printf("  one 100 ms hitch at 1.0 s (60 Hz, %s, %.0f m/s): how far behind the truth each clock renders, ms\n    %-10s",
               ev == EV_HITCH ? "engine's stamp" : "no stamp", LIFE_V, "t (s)");
        for (size_t i = 0; i < sizeof T / sizeof T[0]; ++i) printf(" %6.2f", T[i]);
        printf("\n    %-10s", "placement");
        for (size_t i = 0; i < sizeof T / sizeof T[0]; ++i) printf(" %6.1f", -l.err[(int)(T[i] * SR / 256)] / LIFE_V);
        printf("\n    %-10s", "Doppler");
        for (size_t i = 0; i < sizeof T / sizeof T[0]; ++i) printf(" %6.1f", -l.derr[(int)(T[i] * SR / 256)] / LIFE_V);
        printf("\n");
    }
    life_free(&l);
}
static void check_hitch(void) {
    double st, worst, dop2, rmax, rfirst;
    hitch_curve(EV_HITCH, 1, &st, &worst, &dop2, &rmax, &rfirst);
    CHECK(st > 15.0 && st < 35.0, "hitch: the steady placement delay reads %.1f ms", st);
    CHECK(worst < 1.5 * st, "hitch: from 0.5 s after a 100 ms hitch the placement is still up to %.1f ms behind (steady %.1f)", worst, st);
    /* the pitch clock is NOT sped up: it still holds the hitch a second later */
    CHECK(dop2 > 90.0, "hitch: the Doppler target is %.1f ms behind a second after the hitch: its window forgot the hitch", dop2);
    /* the catch-up is a source that moves up to 25 percent fast (BWA_GLIDE_SLEW), and it does
     * get there; the block that drains the late commit is an ordinary block of the motion, not
     * two (the placement clock is not credited for the time it stood at the newest commit) */
    printf("    the render position's fastest block over the hitch and the catch-up: x%.3f of the motion; the first block after the hitch: x%.3f\n", rmax, rfirst);
    CHECK(rmax < 1.27, "hitch: the catch-up moved the source at x%.2f of its speed in one block (the bound is 1.25)", rmax);
    CHECK(rmax > 1.2, "hitch: the catch-up never ran faster than x%.2f (it should reach the 1.25 bound)", rmax);
    CHECK(rfirst > 0.5 && rfirst < 1.27, "hitch: the first block after the late commit moved x%.2f of a block's travel", rfirst);
    /* The same hitch with no stamp. Every lateness is 0 there, so the window's lateness records
     * TIE, and the placement's "second largest" must be found among the ties (dopc_commit, `u1`
     * leaves out ONE bucket): leave out every bucket that ties and none is left, and the placement
     * falls back to the Doppler delay, the hitch's, for 4 s. */
    double st0, worst0, dop0, rm0, rf0;
    hitch_curve(EV_HITCH_NOSTAMP, 0, &st0, &worst0, &dop0, &rm0, &rf0);
    printf("    no stamp: steady %.1f ms, worst from 0.5 s after the hitch on %.1f ms, the Doppler target a second after it %.1f ms\n", st0, worst0, dop0);
    CHECK(st0 > 15.0 && st0 < 35.0, "hitch, no stamp: the steady placement delay reads %.1f ms", st0);
    CHECK(worst0 < 1.5 * st0, "hitch, no stamp: from 0.5 s after a 100 ms hitch the placement is still up to %.1f ms behind (steady %.1f)", worst0, st0);
    CHECK(dop0 > 90.0, "hitch, no stamp: the Doppler target is %.1f ms behind a second after the hitch: its window forgot the hitch", dop0);
}

/* 10: the public ABI. bwa_source_set_glide and bwa_source_desc.glide reach the voice, off is the
 * default, and off is a step: the fly-by on the manual sink (the bus), and one 1 m step of a DC
 * source (60 m/s on 60 Hz commits: under the jump line, so glide on must take more than a block). */
/* how: 0 = nothing (the default), 1 = bwa_source_set_glide, 2 = bwa_source_apply with desc.glide.
 * Returns the number of blocks after the step's commit until the bus stops changing. */
static int abi_step_blocks(int how) {
    bwa_desc d; memset(&d, 0, sizeof d);
    d.profile = BWA_PROFILE_CAVE; d.sample_rate = SR; d.block_size = 256; d.sink = BWA_SINK_MANUAL;
    bwa_engine* e = bwa_create(&d);
    if (!e || bwa_start(e) != BWA_OK) { if (e) bwa_destroy(e); return -1; }
    const bwa_sound snd = bwa_load_sound(e, WAV_DC);
    float ref[3], q[4];
    bwa_get_listener_pose(e, ref, q);
    const bwa_source h = bwa_source_create(e);
    if (how == 1) { const GlideFn f = glide_fn(); if (f) f(e, h, true); }
    if (how == 2) {
        bwa_source_desc sd;
        if (!bwa_source_get_desc(e, h, &sd) || sd.glide) { bwa_stop(e); bwa_destroy(e); return -2; }   /* off by default */
        sd.glide = true;
        if (!bwa_source_apply(e, h, &sd)) { bwa_stop(e); bwa_destroy(e); return -3; }
        bwa_source_desc back;
        if (!bwa_source_get_desc(e, h, &back) || !back.glide) { bwa_stop(e); bwa_destroy(e); return -4; }
    }
    bwa_source_set_onset_ramp(e, h, false);
    bwa_source_set_pos(e, h, ref[0] - 0.5f, ref[1], ref[2] + 1.f);
    bwa_source_play(e, h, snd, true);
    bwa_commit(e);
    static float last[BWA_MAX_CHANNELS * 256];
    int at = 60 * 3, settle = -1;
    for (int b = 0; b < at + 40; ++b) {
        if (b && b % 3 == 0) {
            if (b == at) bwa_source_set_pos(e, h, ref[0] + 0.5f, ref[1], ref[2] + 1.f);
            bwa_commit(e);
        }
        uint32_t ch = 0, n = 0;
        const float* out = bwa_render_block(e, &ch, &n);
        if (!out) { bwa_stop(e); bwa_destroy(e); return -5; }
        if (b > at && memcmp(out, last, (size_t)ch * n * sizeof(float)) != 0) settle = b - at;
        memcpy(last, out, (size_t)ch * n * sizeof(float));
    }
    bwa_stop(e); bwa_destroy(e);
    return settle;
}
/* Glide turned ON and then OFF through the public ABI, one way or the other (how: 0 =
 * bwa_source_apply with desc.glide, 1 = bwa_source_set_glide). A 1 m step with it on (*s_on), then
 * the off, then a 1 m step back (*s_off): the blocks after each step until the bus stops changing,
 * as abi_step_blocks counts them. The first step is what makes the second mean something: it says
 * the ON took. */
static void abi_toggle_blocks(int how, int* s_on, int* s_off) {
    *s_on = *s_off = -1;
    bwa_desc d; memset(&d, 0, sizeof d);
    d.profile = BWA_PROFILE_CAVE; d.sample_rate = SR; d.block_size = 256; d.sink = BWA_SINK_MANUAL;
    bwa_engine* e = bwa_create(&d);
    if (!e || bwa_start(e) != BWA_OK) { if (e) bwa_destroy(e); return; }
    const bwa_sound snd = bwa_load_sound(e, WAV_DC);
    float ref[3], q[4];
    bwa_get_listener_pose(e, ref, q);
    const bwa_source h = bwa_source_create(e);
    const GlideFn f = glide_fn();
    bwa_source_desc sd;
    if (!bwa_source_get_desc(e, h, &sd)) { bwa_stop(e); bwa_destroy(e); return; }
    if (how == 0) { sd.glide = true; bwa_source_apply(e, h, &sd); } else if (f) f(e, h, true);
    bwa_source_set_onset_ramp(e, h, false);
    bwa_source_set_pos(e, h, ref[0] - 0.5f, ref[1], ref[2] + 1.f);
    bwa_source_play(e, h, snd, true);
    bwa_commit(e);
    static float last[BWA_MAX_CHANNELS * 256];
    const int at1 = 60 * 3, off = 90 * 3, at2 = 120 * 3;
    for (int b = 0; b < at2 + 40; ++b) {
        if (b && b % 3 == 0) {
            if (b == at1) bwa_source_set_pos(e, h, ref[0] + 0.5f, ref[1], ref[2] + 1.f);
            if (b == off) {
                if (how == 0) { bwa_source_get_desc(e, h, &sd); sd.glide = false; bwa_source_apply(e, h, &sd); }
                else if (f) f(e, h, false);
            }
            if (b == at2) bwa_source_set_pos(e, h, ref[0] - 0.5f, ref[1], ref[2] + 1.f);
            bwa_commit(e);
        }
        uint32_t ch = 0, n = 0;
        const float* out = bwa_render_block(e, &ch, &n);
        if (!out) break;
        if (memcmp(out, last, (size_t)ch * n * sizeof(float)) != 0) {
            if (b > at1 && b < at1 + 40) *s_on = b - at1;
            if (b > at2) *s_off = b - at2;
        }
        memcpy(last, out, (size_t)ch * n * sizeof(float));
    }
    bwa_stop(e); bwa_destroy(e);
}
static void check_abi(void) {
    const int s0 = abi_step_blocks(0), s1 = abi_step_blocks(1), s2 = abi_step_blocks(2);
    printf("  the public ABI, a 1 m step of a DC source in one 60 Hz commit: the bus last changes %d blocks after it by default,\n"
           "    %d with bwa_source_set_glide, %d with bwa_source_desc.glide\n", s0, s1, s2);
    /* block 0 after the commit ramps the gains to the new place, block 1 is the first to hold them
     * end to end, so the last CHANGE is at 1 */
    CHECK(s0 == 1, "public ABI, glide off: a step's last change is %d blocks after its commit (1 = it landed on the next block)", s0);
    CHECK(s1 >= 3 && s1 < 12, "public ABI, bwa_source_set_glide: a 1 m step settled in %d blocks (it should glide for about one delay)", s1);
    CHECK(s2 == s1, "public ABI, bwa_source_desc.glide: settled in %d blocks, bwa_source_set_glide in %d", s2, s1);
    /* ...and OFF reaches the voice both ways: the step after it lands on the next block */
    for (int how = 0; how < 2; ++how) {
        static const char* const HN[2] = { "bwa_source_apply with desc.glide", "bwa_source_set_glide" };
        int son, soff;
        abi_toggle_blocks(how, &son, &soff);
        printf("    %s on, then off: a step settles in %d blocks with it on, %d after the off\n", HN[how], son, soff);
        CHECK(son >= 3 && son < 12, "public ABI, %s on: a 1 m step settled in %d blocks (it should glide)", HN[how], son);
        CHECK(soff == 1, "public ABI, %s off: a step settled in %d blocks after it (1 = it landed on the next block)", HN[how], soff);
    }

    double d[2], w[2], m[2];
    for (int gl = 0; gl < 2; ++gl) {
        Case c = base(); c.glide = gl; c.stamps = ST_CLIENT; c.seconds = 6.5;
        Out o;
        if (!render_abi(&c, &o)) { CHECK(0, "render_abi"); return; }
        d[gl] = mod_dbc(&c, &o, &w[gl]); m[gl] = pass_motion(&o);
        out_free(&o);
    }
    printf("  the public ABI, the fly-by on the bus with the frame's time: glide off %.1f dBc (worst %.1f), on %.1f (%.1f); motion %.3f and %.3f\n", d[0], w[0], d[1], w[1], m[0], m[1]);
    CHECK(d[0] > FLY_OFF_DBC, "public ABI, glide off: the staircase reads %.1f dBc", d[0]);
    CHECK(w[1] < ABI_ON_DBC, "public ABI, glide on: %.1f dBc", w[1]);
    CHECK(m[1] > ABI_MOTION && m[0] > ABI_MOTION, "public ABI: the pass does not cross the room (motion %.3f off, %.3f on)", m[0], m[1]);

    /* A desc applied every frame that does not change glide changes nothing. The Unreal, Unity and
     * Godot components re-apply their whole desc on any edit, so a set of the value the voice
     * already has must not restart the motion (rt.c glide_set): restarted, a moving glide source
     * jumps to its newest commit every frame and its Doppler target steps with it. Doppler on, so
     * both show; glide off as well, so the two glide-on renders are not two step sources. */
    uint64_t hr[3];
    for (int k = 0; k < 3; ++k) {
        Case c = base(); c.glide = k > 0; c.reapply = k == 2; c.doppler = 1; c.stamps = ST_CLIENT; c.seconds = 3.0;
        Out o;
        if (!render_abi(&c, &o)) { CHECK(0, "render_abi"); return; }
        hr[k] = fnv(o.x, o.ns * o.nch);
        out_free(&o);
    }
    printf("  the public ABI, the fly-by with Doppler, its own desc re-applied every frame: %s the render without it\n", hr[2] == hr[1] ? "the same bits as" : "OTHER BITS than");
    CHECK(hr[1] != hr[0], "public ABI: the fly-by renders the same bits with glide on and off: nothing is compared");
    CHECK(hr[2] == hr[1], "public ABI: a glide source whose unchanged desc is re-applied every frame renders other bits (a re-apply restarts its motion)");
}

/* 11: gains ramp. A DC source on 60 Hz frames jumps to the far corner once; the bus is then the
 * gain trajectory itself, and its largest sample-to-sample step is bounded by a full-scale change
 * spread over one block. */
static void check_ramp(void) {
    for (int sn = 0; sn < 2; ++sn) {
        static Layout L; layout_default(&L);
        RtCore* rt = rt_create(8, 4, SR, L.count);
        rt_set_layout(rt, &L); rt_set_limiter(rt, 0);
        char err[64];
        const uint32_t snd = rt_load_sound(rt, WAV_DC, err, sizeof err);
        const uint32_t h = rt_source_create(rt);
        rt_source_set_glide(rt, h, sn != 0);
        const float q[4] = { 0, 0, 0, 1 };
        rt_set_listener(rt, L.ref, q);
        rt_source_set_onset_ramp(rt, h, false);
        rt_source_play(rt, h, snd, true);
        static float bus[BWA_MAX_CHANNELS * 256], prev[BWA_MAX_CHANNELS];
        bwa_timestamp ts; memset(&ts, 0, sizeof ts);
        double next = 0.0, worst = 0.0, peak = 0.0;
        for (int b = 0; b < (int)(2.0 * SR / 256); ++b) {
            const double t = (double)b * 256 / SR;
            while (next <= t) {
                const float sgn = next < 1.0 ? -1.f : 1.f;       /* the far corner, at 1.0 s */
                rt_source_set_pos(rt, h, L.ref[0] + sgn * 1.4f, L.ref[1] + sgn * 1.0f, L.ref[2] + sgn * 1.4f);
                rt_commit(rt); next += 1.0 / 60.0;
            }
            rt_render(rt, bus, 256, &ts);
            for (uint32_t ch = 0; ch < L.count; ++ch) {
                const float* x = bus + (size_t)ch * 256;
                for (int i = 0; i < 256; ++i) {
                    if (b > 8) { const double d = fabs((double)x[i] - (double)(i ? x[i - 1] : prev[ch])); if (d > worst) worst = d; }
                    if (fabs(x[i]) > peak) peak = fabs(x[i]);
                }
                prev[ch] = x[255];
            }
        }
        rt_destroy(rt);
        CHECK(peak > 0.05, "teleport: silent");
        CHECK(worst <= peak / 256.0 * 1.001, "teleport to the far corner, glide %d: a gain stepped by %.5f in one sample (a one-block ramp of the peak is %.5f)", sn, worst, peak / 256.0);
    }
}

/* ---- the reports ---- */

static void report_step(const char* name, double dist, double cadence, double quiet, int keep) {
    double first, leave, land;
    step_case(dist, cadence, quiet, keep, 0.0, &first, &leave, &land);
    printf("  %-58s | %5.1f %% | %6.1f ms | %6.1f ms\n", name, 100.0 * first, leave, land);
}

static int report_main(int argc, char** argv) {
    const char* layout = argc > 2 ? argv[2] : NULL;
    static const char* const PN[3] = { "DBAP", "SPCAP", "VBAP" };
    printf("fly-by modulation on the core's bus (%s), 1 kHz, dBc more than %.0f Hz from the carrier: mean of the passes (worst pass)\n"
           "  %-44s %-6s | %-22s | %-22s | fitted lag, and the solve position's rms distance from the true path there\n", layout ? layout : "default grid", GUARD, "schedule", "panner", "glide off", "glide on");
    typedef struct { const char* name; uint32_t nb, dev; double fps; int perblock; Stamps st; double late, hitch; int doppler; double phys; } Row;
    static const Row rows[] = {
        { "30 Hz, no stamp (manual sink)",       256, 0, 30, 0, ST_NONE, 0, 0, 0 },
        { "60 Hz, no stamp (manual sink)",       256, 0, 60, 0, ST_NONE, 0, 0, 0 },
        { "120 Hz, no stamp (manual sink)",      256, 0, 120, 0, ST_NONE, 0, 0, 0 },
        { "a commit per block",                  256, 0, 0, 1, ST_NONE, 0, 0, 0 },
        { "60 Hz, no stamp, Doppler on",         256, 0, 60, 0, ST_NONE, 0, 0, 1 },
        { "60 Hz, engine's stamp (a device)",    256, 0, 60, 0, ST_WALL, 0, 0, 0 },
        { "60 Hz, frame time",                   256, 0, 60, 0, ST_CLIENT, 0, 0, 0 },
        { "60 Hz, commit 0..5 ms late, engine",  256, 0, 60, 0, ST_WALL, 0.005, 0, 0 },
        { "60 Hz, commit 0..5 ms late, frame t", 256, 0, 60, 0, ST_CLIENT, 0.005, 0, 0 },
        { "60 Hz, pulls of 2048, engine's stamp",256, 2048, 60, 0, ST_WALL, 0, 0, 0 },
        { "60 Hz, pulls of 2048, frame time",    256, 2048, 60, 0, ST_CLIENT, 0, 0, 0 },
        { "60 Hz, 100 ms hitch AT each pass",    256, 0, 60, 0, ST_WALL, 0, 0.1, 0 },
        { "60 Hz, 100 ms hitch 0.5 s before",    256, 0, 60, 0, ST_WALL, 0, -0.1, 0 },
        { "60 Hz, block 64, engine's stamp",     64, 0, 60, 0, ST_WALL, 0, 0, 0 },
        { "60 Hz, block 1024, engine's stamp",   1024, 0, 60, 0, ST_WALL, 0, 0, 0 },
        { "90 Hz, engine's stamp",               256, 0, 90, 0, ST_WALL, 0, 0, 0 },
        { "60 Hz frame time, a 50 Hz physics tick", 256, 0, 60, 0, ST_CLIENT, 0, 0, 0, 50 },
        { "60 Hz frame time, a 30 Hz physics tick", 256, 0, 60, 0, ST_CLIENT, 0, 0, 0, 30 },
        { "144 Hz frame time, a 60 Hz physics tick", 256, 0, 144, 0, ST_CLIENT, 0, 0, 0, 60 },
    };
    const char* only = getenv("FLY_ROW");                    /* a substring of the schedule's name: print those rows only */
    for (size_t r = 0; r < sizeof rows / sizeof rows[0]; ++r)
        for (int panner = 0; panner < 3; ++panner) {
            if (only && !strstr(rows[r].name, only)) continue;
            Case c = base(); c.layout = layout; c.panner = panner; c.seconds = 10.4;
            c.nb = rows[r].nb; c.dev = rows[r].dev; c.fps = rows[r].fps; c.perblock = rows[r].perblock; c.stamps = rows[r].st;
            c.late = rows[r].late; c.doppler = rows[r].doppler; c.phys = rows[r].phys;
            if (rows[r].hitch != 0.0) { c.hitch_len = 0.1; c.hitch_every = 1.8; c.hitch_at = rows[r].hitch > 0.0 ? 2.7 - 0.05 : 2.7 - 0.5; }
            Out o; double d[2], w[2], lag = 0.0, perr = 0.0;
            for (int sn = 0; sn < 2; ++sn) {
                c.glide = sn;
                if (!render_core(&c, &o)) return 1;
                d[sn] = mod_dbc(&c, &o, &w[sn]); if (sn) perr = pos_err(&c, &o, &lag);
                out_free(&o);
            }
            printf("  %-44s %-6s | %6.1f (%6.1f)       | %6.1f (%6.1f)       | %5.1f ms %6.1f mm\n", rows[r].name, PN[panner], d[0], w[0], d[1], w[1], lag * 1e3, perr * 1e3);
            fflush(stdout);
        }
    /* one position-driven feature at a time (DBAP, 60 Hz, the frame's time), and what a commit per
     * block reads with it: the ceiling glide can reach */
    printf("\nfeatures, DBAP, 60 Hz with the frame's time. dBc, mean of the passes (worst pass)\n"
           "  %-28s | %-18s | %-18s | %-18s\n", "feature", "glide off", "glide on", "a commit per block");
    for (int feat = 0; feat <= F_COUNT && !only; ++feat) {
        double d[3], w[3];
        for (int k = 0; k < 3; ++k) {
            Case c = base(); c.layout = layout; c.seconds = 10.4; c.stamps = ST_CLIENT;
            if (feat < F_COUNT) c.feat = feat; else c.direct = 1;
            c.glide = k == 1; if (k == 2) { c.perblock = 1; c.stamps = ST_NONE; }
            Out o;
            if (!render_core(&c, &o)) return 1;
            d[k] = mod_dbc(&c, &o, &w[k]);
            out_free(&o);
        }
        printf("  %-28s | %6.1f (%6.1f)   | %6.1f (%6.1f)   | %6.1f (%6.1f)\n", feat < F_COUNT ? FEAT_NAME[feat] : "direct-binaural field",
               d[0], w[0], d[1], w[1], d[2], w[2]);
        fflush(stdout);
    }

    /* the listener moves (committed with the source, 60 Hz, the engine's stamp) */
    printf("\nthe LISTENER runs a 0.6 m circle, committed with the source at 60 Hz. It is live for every source. dBc, mean of\n"
           "the windows; for the riding source also the rms error of the offset it was solved at (mm)\n"
           "  %-26s %-8s %-12s | %-22s | %-22s\n", "scene", "listener", "output", "glide off", "glide on");
    static const struct { const char* name; int rigid; Path path; } LR[] = {
        { "source rides 1 m ahead", 1, P_STILL }, { "source still", 0, P_STILL }, { "fly-by", 0, P_FLYBY } };
    for (size_t r = 0; r < sizeof LR / sizeof LR[0] && !only; ++r)
        for (int sp = 1; sp <= 2; ++sp)
            for (int direct = 0; direct < 2; ++direct) {
                double d[2], e[2];
                for (int gl = 0; gl < 2; ++gl) {
                    Case c = base(); c.layout = layout; c.seconds = 10.4; c.stamps = ST_WALL; c.lis_moves = sp;
                    c.rigid = LR[r].rigid; c.path = LR[r].path; c.direct = direct; c.glide = gl;
                    Out o;
                    if (!render_core(&c, &o)) return 1;
                    d[gl] = mod_dbc(&c, &o, NULL); e[gl] = c.rigid ? rigid_err(&c, &o, NULL) * 1e3 : 0.0;
                    out_free(&o);
                }
                if (LR[r].rigid) printf("  %-26s %3.1f m/s  %-12s | %6.1f  %7.2f mm     | %6.1f  %7.2f mm\n", LR[r].name, 3.0 / sp, direct ? "direct field" : "bus, DBAP", d[0], e[0], d[1], e[1]);
                else             printf("  %-26s %3.1f m/s  %-12s | %6.1f                 | %6.1f\n", LR[r].name, 3.0 / sp, direct ? "direct field" : "bus, DBAP", d[0], d[1]);
                fflush(stdout);
            }
    return 0;
}

/* --events: what a glide source does at a step, a teleport, a hitch, a play. Prints only. */
/* --events: what the Doppler delay does when a playing source with Doppler on is moved 3 m away
 * in one 60 Hz commit (180 m/s: a jump for a glide source). The smoothed read delay after the
 * commit, and the lowest pitch ratio on the way (1 less the delay's rate of change). */
static void jump_doppler(int glide) {
    static Layout L; layout_default(&L);
    RtCore* rt = rt_create(8, 4, SR, L.count);
    rt_set_layout(rt, &L); rt_set_limiter(rt, 0);
    char err[64];
    const uint32_t snd = rt_load_sound(rt, WAV_TONE, err, sizeof err);
    const uint32_t h = rt_source_create(rt);
    rt_source_set_glide(rt, h, glide != 0);
    rt_source_set_doppler(rt, h, true);
    const float q[4] = { 0, 0, 0, 1 };
    rt_set_listener(rt, L.ref, q);
    rt_source_set_pos(rt, h, L.ref[0], L.ref[1], L.ref[2] + 1.f);
    rt_source_play(rt, h, snd, true);
    rt_commit(rt);
    static float bus[BWA_MAX_CHANNELS * 256];
    bwa_timestamp ts; memset(&ts, 0, sizeof ts);
    double next = 1.0 / 60.0, prev = 0.0, peak = 0.0; int jb = -1, moved = 0;
    printf("  glide %s |", glide ? "on " : "off");
    for (int b = 0; b < (int)(1.7 * SR / 256); ++b) {
        const double t = (double)b * 256 / SR;
        while (next <= t) {
            if (next >= 1.0 && !moved) { rt_source_set_pos(rt, h, L.ref[0], L.ref[1], L.ref[2] + 4.f); moved = 1; jb = b; }
            rt_commit(rt); next += 1.0 / 60.0;
        }
        rt_render(rt, bus, 256, &ts);
        const double d = (double)rt_doppler_delay(rt, h) / SR * 1e3;
        if (jb >= 0) {
            const double rate = (d - prev) / (256.0 / SR * 1e3);
            if (rate > peak) peak = rate;
            const int k = b - jb;
            if (k == 0 || k == 2 || k == 4 || k == 6 || k == 8 || k == 10 || k == 15 || k == 20 || k == 30 || k == 50 || k == 100) printf(" %6.2f", d);
        }
        prev = d;
    }
    printf(" | %.3f\n", 1.0 - peak);
    rt_destroy(rt);
}

static int events_main(void) {
    printf("a playing GLIDE source steps in one commit (the core, no stamp, block 256): the share of the way at the end of\n"
           "the first block, and when the render position leaves the old place and lands on the new one\n"
           "  %-58s | %-7s | %-9s | %-9s\n", "how the client committed (a 1 m step unless said)", "first", "leaves", "lands");
    report_step("a commit every frame at 60 Hz, before and after", 1.0, 60.0, 0.0, 1);
    report_step("a commit every frame at 30 Hz, before and after", 1.0, 30.0, 0.0, 1);
    report_step("60 Hz before and after, a 2 m step (over 100 m/s)", 2.0, 60.0, 0.0, 1);
    report_step("30 Hz before and after, a 2 m step (60 m/s)", 2.0, 30.0, 0.0, 1);
    report_step("30 Hz before and after, a 4 m step (over 100 m/s)", 4.0, 30.0, 0.0, 1);
    report_step("only on a change: the step 43 ms after the play", 1.0, 0.0, 0.043, 0);
    report_step("only on a change: the step 100 ms after the play", 1.0, 0.0, 0.100, 0);
    report_step("only on a change: the step 140 ms after the play", 1.0, 0.0, 0.140, 0);
    report_step("only on a change: the step 300 ms after the play", 1.0, 0.0, 0.300, 0);
    report_step("60 Hz, then no commit for 100 ms, then the step alone", 1.0, 60.0, 0.100, 0);
    report_step("60 Hz, then no commit for 300 ms, then the step alone", 1.0, 60.0, 0.300, 0);
    report_step("60 Hz, then no commit for 5 s, then the step alone", 1.0, 60.0, 5.0, 0);

    printf("\n3 m from one side of the head to the other in one commit (DC, attenuation override 0.5 m, rolloff 2):\n"
           "the loudest block on the way against the level at rest, and the closest a block was solved to the listener\n");
    static const double FPS[] = { 120.0, 60.0, 30.0, 20.0 };
    for (size_t i = 0; i < sizeof FPS / sizeof FPS[0]; ++i) {
        double cl[2], db[2];
        for (int gl = 0; gl < 2; ++gl) db[gl] = tele_run(gl, FPS[i], NULL, &cl[gl]);
        printf("  %3.0f Hz commits (%5.0f m/s) | glide off %+5.1f dB, %.2f m | glide on %+5.1f dB, %.2f m\n", FPS[i], 3.0 * FPS[i], db[0], cl[0], db[1], cl[1]);
    }
    printf("\nthe LISTENER is set 3 m past a source at rest in one commit (the same scene, the listener moved instead):\n"
           "the loudest block against the level at rest\n");
    for (size_t i = 0; i < sizeof FPS / sizeof FPS[0]; ++i) {
        double db[2];
        for (int gl = 0; gl < 2; ++gl) db[gl] = lis_tele(gl, FPS[i], 0, 3.0, NULL, NULL, NULL);
        printf("  %3.0f Hz commits | glide off %+5.2f dB | glide on %+5.2f dB\n", FPS[i], db[0], db[1]);
    }
    printf("\na source that rides 1 m ahead of the listener is moved WITH it in one commit: the largest error of the offset a\n"
           "block was solved at, the blocks more than 1 cm off, and the loudest block against rest\n");
    static const struct { double fps, dist; } RD[] = { { 60, 3.0 }, { 60, 1.8 }, { 60, 1.5 }, { 30, 4.0 }, { 30, 3.0 }, { 120, 1.2 }, { 120, 1.0 } };
    for (size_t i = 0; i < sizeof RD / sizeof RD[0]; ++i)
        for (int gl = 0; gl < 2; ++gl) {
            double om; int nb;
            const double db = lis_tele(gl, RD[i].fps, 1, RD[i].dist, &om, &nb, NULL);
            printf("  %.1f m at %3.0f Hz commits (%3.0f m/s) glide %s | off by %.2f m, %2d blocks (%3.0f ms) | %+5.2f dB\n", RD[i].dist, RD[i].fps, RD[i].dist * RD[i].fps,
                   gl ? "on " : "off", om, nb, nb * 256e3 / SR, db);
        }
    printf("\n");
    printf("a source with Doppler on is moved from 1 m to 4 m away in one 60 Hz commit: the read delay in ms (2.92 to 11.66),\n"
           "0, 2, 4, 6, 8, 10, 15, 20, 30, 50 and 100 blocks after the commit, and the lowest pitch ratio on the way\n");
    jump_doppler(0); jump_doppler(1);
    printf("\n");
    double st, worst, dop2;
    { double rm, rf; hitch_curve(EV_HITCH, 1, &st, &worst, &dop2, &rm, &rf); }
    printf("    steady %.1f ms; worst from 0.5 s after the hitch on %.1f ms\n", st, worst);

    printf("\nlifecycle of a glide source at %.0f m/s, 60 Hz: render x less true x at each block's end, mm, from 2 blocks before the event\n", LIFE_V);
    static const struct { int ev, gl; const char* name; } E[] = {
        { EV_NONE, 1, "nothing happens" }, { EV_REPLAY, 1, "played again while playing" }, { EV_STOP_PLAY, 1, "stop, then play in one frame (cold)" },
        { EV_FIRST_PLAY, 1, "first play after moving unplayed (cold)" }, { EV_SLOT_REUSE, 1, "the slot is reused by a new source" },
        { EV_GLIDE_ON_OFF, 1, "glide turned on at the event" }, { EV_REPLAY, 0, "glide OFF: played again while playing" } };
    for (size_t i = 0; i < sizeof E / sizeof E[0]; ++i) {
        Life l;
        if (!life_run(E[i].ev, E[i].gl, 3.0, &l)) return 1;
        printf("  %-44s", E[i].name);
        for (int b = l.b_ev - 2; b < l.b_ev + 12; ++b) { if (l.ok[b]) printf(" %s%6.1f", b == l.b_ev ? "|" : "", l.err[b]); else printf(" %s     -", b == l.b_ev ? "|" : ""); }
        printf("\n");
        life_free(&l);
    }
    return 0;
}

static int table_main(int argc, char** argv) {
    const char* layout = argc > 2 && strcmp(argv[2], "-") != 0 ? argv[2] : NULL;
    const char* wavdir = argc > 3 ? argv[3] : NULL;
    static const struct { const char* name; bwa_profile p; } PR[3] = {
        { "cave_sim", BWA_PROFILE_CAVE_SIM }, { "cave", BWA_PROFILE_CAVE }, { "binaural", BWA_PROFILE_BINAURAL } };
    typedef struct { const char* name; const char* tag; double fps; int perblock; Stamps st; double late, hitch; uint32_t dev; } Row;
    static const Row rows[] = {
        { "30 Hz, bwa_commit",                   "30",  30, 0, ST_NONE, 0, 0, 0 },
        { "60 Hz, bwa_commit",                   "60",  60, 0, ST_NONE, 0, 0, 0 },
        { "120 Hz, bwa_commit",                  "120", 120, 0, ST_NONE, 0, 0, 0 },
        { "a commit per block",                  "perblock", 0, 1, ST_NONE, 0, 0, 0 },
        { "60 Hz, bwa_commit_stamped",           "60st", 60, 0, ST_CLIENT, 0, 0, 0 },
        { "60 Hz stamped, commit 0..5 ms late",  "60late", 60, 0, ST_CLIENT, 0.005, 0, 0 },
        { "60 Hz stamped, pulls of 2048",        "60pull", 60, 0, ST_CLIENT, 0, 0, 2048 },
        { "60 Hz, 100 ms hitch at each pass",    "60hitch", 60, 0, ST_NONE, 0, 0.1, 0 },
    };
    const int have = glide_fn() != NULL;
    const char* onlyp = getenv("FLY_PROFILE");
    printf("fly-by modulation through the public ABI on the manual sink (%s), 1 kHz, block 256, path phase %g s%s\n"
           "dBc more than %.0f Hz from the carrier at the closest approaches: mean of 5 passes (worst pass)\n"
           "  %-9s %-36s | %-37s | %-37s\n  %-9s %-36s | %-18s %-18s | %-18s %-18s\n", layout ? layout : "default grid", g_phase,
           have ? "" : " (this library has no bwa_source_set_glide)", GUARD,
           "profile", "schedule", "Doppler off", "Doppler on", "", "", "glide off", "glide on", "glide off", "glide on");
    for (int p = 0; p < 3; ++p)
        for (size_t r = 0; r < sizeof rows / sizeof rows[0]; ++r) {
            if (onlyp && strcmp(onlyp, PR[p].name) != 0) continue;
            double d[2][2] = { { 0, 0 }, { 0, 0 } }, w[2][2] = { { 0, 0 }, { 0, 0 } };
            for (int dop = 0; dop < 2; ++dop)
                for (int gl = 0; gl <= have; ++gl) {
                    Case c = base(); c.layout = layout; c.profile = PR[p].p; c.seconds = 10.4; c.doppler = dop; c.glide = gl;
                    c.fps = rows[r].fps; c.perblock = rows[r].perblock; c.stamps = rows[r].st; c.late = rows[r].late; c.dev = rows[r].dev;
                    if (rows[r].hitch != 0.0) { c.hitch_len = 0.1; c.hitch_every = 1.8; c.hitch_at = 2.7 - 0.05 - g_phase; }
                    Out o;
                    if (!render_abi(&c, &o)) return 1;
                    d[dop][gl] = mod_dbc(&c, &o, &w[dop][gl]);
                    if (wavdir && p != 1) {
                        char path[512]; snprintf(path, sizeof path, "%s/%s_%s_dop%d_glide%d.wav", wavdir, PR[p].name, rows[r].tag, dop, gl);
                        write_out_wav(path, o.x, o.nch, o.ns);
                    }
                    out_free(&o);
                }
            printf("  %-9s %-36s | %6.1f (%6.1f)   %6.1f (%6.1f)   | %6.1f (%6.1f)   %6.1f (%6.1f)\n", PR[p].name, rows[r].name,
                   d[0][0], w[0][0], d[0][1], w[0][1], d[1][0], w[1][0], d[1][1], w[1][1]);
            fflush(stdout);
        }
    return 0;
}

/* --hash: GLIDE OFF IS THE BUILD BEFORE GLIDE. Moving and still scenes through the public ABI with
 * no call this change added, every profile and panner, Doppler off and on, the listener still and
 * moving, bwa_commit and bwa_commit_stamped: one hash a line. Run it beside two libraries and diff. */
static int hash_main(int argc, char** argv) {
    const char* layout = argc > 2 && strcmp(argv[2], "-") != 0 ? argv[2] : NULL;
    static const struct { const char* name; bwa_profile p; } PR[3] = {
        { "cave", BWA_PROFILE_CAVE }, { "cave_sim", BWA_PROFILE_CAVE_SIM }, { "binaural", BWA_PROFILE_BINAURAL } };
    static const struct { const char* name; Path path; int lis, rigid; Stamps st; double fps, late, hitch; uint32_t dev; } SC[] = {
        { "still",                         P_STILL, 0, 0, ST_NONE,   60, 0, 0, 0 },
        { "fly-by 60 Hz",                  P_FLYBY, 0, 0, ST_NONE,   60, 0, 0, 0 },
        { "fly-by 30 Hz hitch",            P_FLYBY, 0, 0, ST_NONE,   30, 0, 0.1, 0 },
        { "fly-by stamped late pulls",     P_FLYBY, 0, 0, ST_CLIENT, 60, 0.005, 0, 2048 },
        { "orbit, listener runs",          P_ORBIT, 1, 0, ST_NONE,   60, 0, 0, 0 },
        { "rides the listener, stamped",   P_STILL, 1, 1, ST_CLIENT, 90, 0, 0, 0 },
    };
    printf("glide off through the public ABI (%s): 2.5 s each, fnv of the output\n", layout ? layout : "default grid");
    for (int p = 0; p < 3; ++p)
        for (int panner = 0; panner < 3; ++panner)
            for (int dop = 0; dop < 2; ++dop)
                for (size_t s = 0; s < sizeof SC / sizeof SC[0]; ++s) {
                    Case c = base(); c.glide = 0; c.layout = layout; c.profile = PR[p].p; c.seconds = 2.5; c.panner = panner; c.doppler = dop;
                    c.path = SC[s].path; c.lis_moves = SC[s].lis; c.rigid = SC[s].rigid; c.stamps = SC[s].st; c.fps = SC[s].fps; c.late = SC[s].late; c.dev = SC[s].dev;
                    if (SC[s].hitch != 0.0) { c.hitch_len = SC[s].hitch; c.hitch_at = 0.8; }
                    Out o;
                    if (!render_abi(&c, &o)) return 1;
                    double e = 0.0; for (size_t i = 0; i < o.ns * o.nch; ++i) e += fabs(o.x[i]);
                    printf("  %-9s panner %d Doppler %d  %-28s %016llx  (sum |x| %.3f)\n", PR[p].name, panner, dop, SC[s].name, (unsigned long long)fnv(o.x, o.ns * o.nch), e);
                    out_free(&o);
                }
    return 0;
}

/* ---- --live: a paced sink and a real control loop, so bwa_commit is stamped by the engine ---- */

static float* live_x;                  /* planar [ch][live_cap]; the audio thread's while the engine runs */
static size_t live_n, live_cap;
static uint32_t live_ch;
static void live_cb(void* user, const float* planar, uint32_t ch, uint32_t nf) {
    (void)user;
    if (ch != live_ch || live_n + nf > live_cap) return;
    for (uint32_t c = 0; c < ch; ++c) memcpy(live_x + (size_t)c * live_cap + live_n, planar + (size_t)c * nf, nf * sizeof(float));
    live_n += nf;
}
/* `late`: each commit is made a uniform 0..late s after its frame's time, on top of whatever this
 * thread's wakeup adds. The frame's time is its place in an even 60 Hz schedule (a display's vsync). */
static int run_live(bwa_profile prof, const char* layout, int glide, int stamped, double late, double seconds, double* mean, double* worst) {
    bwa_desc d; memset(&d, 0, sizeof d);
    d.profile = prof; d.sample_rate = SR; d.block_size = 256; d.sink = BWA_SINK_NULL; d.layout_path = layout;
    bwa_engine* e = bwa_create(&d);
    if (!e) { printf("bwa_create: %s\n", bwa_last_error(NULL)); return 0; }
    live_ch = prof == BWA_PROFILE_CAVE ? bwa_get_channel_count(e) : 2u;
    live_cap = (size_t)((seconds + 2.0) * SR); live_n = 0;
    live_x = (float*)calloc(live_cap * live_ch, sizeof(float));
    float ref[3], q[4];
    bwa_get_listener_pose(e, ref, q);
    bwa_set_listener_pose(e, ref[0], ref[1], ref[2], 0.f, 0.f, 0.f, 1.f);
    const bwa_sound snd = bwa_load_sound(e, WAV_TONE);
    const bwa_source h = bwa_source_create(e);
    if (glide) { const GlideFn f = glide_fn(); if (f) f(e, h, true); }
    bwa_set_output_capture(e, live_cb, NULL);
    if (!live_x || !snd || !h || bwa_start(e) != BWA_OK) { printf("live: %s\n", bwa_last_error(e)); bwa_destroy(e); free(live_x); return 0; }
    double p[3]; traj(P_FLYBY, 0.0, ref, p);
    bwa_source_set_pos(e, h, (float)p[0], (float)p[1], (float)p[2]);
    bwa_source_play(e, h, snd, true);
    bwa_commit(e);
    uint32_t lcg = 99u;
    const uint64_t t_start = os_monotonic_ns();
    for (long fc = 0; (double)fc / 60.0 < seconds; ++fc) {
        const double ft = (double)fc / 60.0;
        lcg = lcg * 1664525u + 1013904223u;
        os_sleep_until_ns(t_start + (uint64_t)((ft + lcg / 4294967296.0 * late) * 1e9));
        traj(P_FLYBY, ft, ref, p);
        bwa_source_set_pos(e, h, (float)p[0], (float)p[1], (float)p[2]);
        if (stamped) bwa_commit_stamped(e, ft); else bwa_commit(e);
    }
    bwa_stop(e); bwa_destroy(e);
    /* repack to the stride the scorer wants (the capture filled live_n of live_cap per channel) */
    Out o; memset(&o, 0, sizeof o);
    o.nch = live_ch; o.ns = live_n;
    o.x = (float*)malloc(o.ns * o.nch * sizeof(float));
    for (uint32_t c = 0; c < live_ch; ++c) memcpy(o.x + (size_t)c * o.ns, live_x + (size_t)c * live_cap, o.ns * sizeof(float));
    free(live_x); live_x = NULL;
    Case c = base();
    *mean = mod_dbc(&c, &o, worst);
    out_free(&o);
    return 1;
}
static int live_main(int argc, char** argv) {
    const char* layout = argc > 2 && strcmp(argv[2], "-") != 0 ? argv[2] : NULL;
    printf("fly-by modulation in real time on the null sink (%s), 1 kHz, block 256, a 60 Hz loop on this thread\n"
           "dBc more than %.0f Hz from the carrier at the closest approaches: mean of the passes (worst pass)\n"
           "  %-9s %-16s | %-18s | %-18s | %-18s\n", layout ? layout : "default grid", GUARD, "profile", "commit made", "glide off", "glide on, bwa_commit", "glide on, stamped");
    static const struct { const char* name; bwa_profile p; } PR[2] = { { "cave_sim", BWA_PROFILE_CAVE_SIM }, { "cave", BWA_PROFILE_CAVE } };
    static const double LATE[3] = { 0.0, 0.002, 0.005 };
    static const char* const LN[3] = { "on time", "0 to 2 ms late", "0 to 5 ms late" };
    for (int pr = 0; pr < 2; ++pr)
        for (int l = 0; l < 3; ++l) {
            double m[3], w[3];
            for (int k = 0; k < 3; ++k)
                if (!run_live(PR[pr].p, layout, k > 0, k == 2, LATE[l], 10.4, &m[k], &w[k])) return 1;
            printf("  %-9s %-16s | %6.1f (%6.1f)   | %6.1f (%6.1f)   | %6.1f (%6.1f)\n", PR[pr].name, LN[l], m[0], w[0], m[1], w[1], m[2], w[2]);
            fflush(stdout);
        }
    return 0;
}

int main(int argc, char** argv) {
    if (!write_wav(WAV_TONE, F0, AMP, SR) || !write_wav(WAV_DC, 0.0, AMP, SR)) { printf("FAIL: wav write\n"); return 1; }
    if (getenv("FLY_PHASE")) g_phase = atof(getenv("FLY_PHASE"));
    int rc = 0;
    if (argc > 1 && strcmp(argv[1], "--report") == 0)      rc = report_main(argc, argv);
    else if (argc > 1 && strcmp(argv[1], "--events") == 0) rc = events_main();
    else if (argc > 1 && strcmp(argv[1], "--table") == 0)  rc = table_main(argc, argv);
    else if (argc > 1 && strcmp(argv[1], "--hash") == 0)   rc = hash_main(argc, argv);
    else if (argc > 1 && strcmp(argv[1], "--live") == 0)   rc = live_main(argc, argv);
    else {
        check_motion();
        check_still();
        check_listener();
        check_first_play();
        check_pooled_doppler();
        check_jump();
        check_gap();
        check_life();
        check_retrig_pull();
        check_on_gap();
        check_no_snapshots();
        check_hitch();
        check_slow();
        check_abi();
        check_ramp();
        printf(fails ? "flyby_mod: %d FAILED\n" : "flyby_mod: all checks passed\n", fails);
        rc = fails ? 1 : 0;
    }
    remove(WAV_TONE); remove(WAV_DC);
    return rc;
}
