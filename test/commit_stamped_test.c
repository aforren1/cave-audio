/* commit_stamped_test.c: bwa_commit_stamped through the PUBLIC ABI, on the manual sink.
 *
 * The call is bwa_commit plus the client's own time for the frame, and the time reaches one thing:
 * the Doppler target. So the instrument is the pitch of a Doppler-shifted tone. A 1 kHz source flies
 * the playground's fly-by (x from -7 m to 7 m and back in 3.6 s, 0.8 m in front of the listener,
 * about 7.8 m/s), the test steps video frames over the audio blocks the way an offline client does,
 * and the rendered output's instantaneous frequency (complex demodulation at the carrier) is scored
 * in cents against the exact trajectory's delay through the engine's own two-pole smoother, at the
 * lag that fits best. test/doppler_fft.c is the same probe on the bare core and has the reasoning.
 *
 * What is pinned:
 *   1. the win: frames stepped over blocks, bwa_commit against bwa_commit_stamped
 *   2. the manual sink stays deterministic (two runs, identical samples)
 *   3. only differences between times matter: a clock that reads 1e10 s scores like one from 0
 *   4. the commit lands NOW whatever the time is (not finite, an hour ahead): it schedules nothing
 *   5. a time that is not finite, steps back, jumps ahead or stops: finite output, no chirp, and the
 *      Doppler target is following again a second later
 *   6. bwa_commit and bwa_commit_stamped mixed on one engine: the same
 *   7. it is bwa_commit in the other respects too (it adopts a finished async decode)
 *   8. a clock that steps by LESS than the 150 ms playout cap (20, 100, 140 ms, both ways), one that
 *      stands still and is then true again, and a frame that takes long to reach its commit: what
 *      each costs, and that the playout delay is not left longer than the event made it
 *
 *   test_commit_stamped             the checks
 *   test_commit_stamped --report    the checks, then more rows of (1) for the docs
 *   test_commit_stamped --steps     no checks: the table of (8) for the docs, more steps, stalls
 *                                   and slow frames, one row each
 *   test_commit_stamped --live      no checks: the same fly-by in REAL TIME on the null sink, where
 *                                   bwa_commit stamps with the engine's clock. A 60 Hz loop on this
 *                                   thread commits 0..5 ms after each frame's time, first with
 *                                   bwa_commit and then with bwa_commit_stamped. About 50 s.
 */
#include "bw_audio.h"
#include "os/os.h"                    /* os_sleep_ms: the async adoption waits on the loader thread */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define SR      48000
#define F_IN    1000.0
#define SOS     343.0
#define TAU     0.032                 /* rt.c's BWA_DOPPLER_TAU: the reference runs the same smoother */
#define HOP     48                    /* 1 ms */
#define MA      240                   /* two 5 ms moving averages: nulls at every multiple of 200 Hz */

static int fails;
#define CHECK(cond, msg) do { if (!(cond)) { ++fails; printf("FAIL: %s\n", msg); } } while (0)

static const char* WAV = "bwa_commit_stamped_tone.wav";

/* 16-bit mono, a whole number of cycles so the loop is seamless */
static int write_tone(const char* path, uint32_t frames) {
    FILE* f = fopen(path, "wb");
    if (!f) return 0;
    const uint32_t data = frames * 2u;
    uint32_t u; uint16_t w;
    fwrite("RIFF", 1, 4, f); u = 36u + data; fwrite(&u, 4, 1, f);
    fwrite("WAVEfmt ", 1, 8, f); u = 16; fwrite(&u, 4, 1, f);
    w = 1; fwrite(&w, 2, 1, f); w = 1; fwrite(&w, 2, 1, f);
    u = SR; fwrite(&u, 4, 1, f); u = SR * 2u; fwrite(&u, 4, 1, f);
    w = 2; fwrite(&w, 2, 1, f); w = 16; fwrite(&w, 2, 1, f);
    fwrite("data", 1, 4, f); fwrite(&data, 4, 1, f);
    for (uint32_t i = 0; i < frames; ++i) {
        const int16_t v = (int16_t)lrint(6000.0 * sin(2.0 * M_PI * F_IN * (double)i / SR));
        fwrite(&v, 2, 1, f);
    }
    fclose(f);
    return 1;
}

/* ---- the scripted client ---- */

typedef enum { EV_NONE, EV_NAN, EV_BACK, EV_FWD, EV_FWD2, EV_QUEUE, EV_STOP, EV_STICK, EV_MIX, EV_MIX2, EV_RATE, EV_BOTH } Event;
typedef struct {
    uint32_t nb;               /* block */
    uint32_t dev;              /* frames: the device pulls this many at a time, so the blocks of one pull render
                                * together and a commit waits for the next pull (0 = each block on time) */
    double   first_late;       /* s: the FIRST frame's commit trails its frame by this. A harness whose first
                                * frame is on time cannot see a start-up rule. */
    double   fps;
    int      stamped;          /* 0 = bwa_commit, 1 = bwa_commit_stamped with the frame's own time */
    double   late;             /* s: the commit is made a uniform 0..late after the frame it animated */
    double   t0;               /* the client clock's reading at frame 0 */
    Event    ev;               /* what happens to the client's clock at EV_T */
    double   stepv;            /* s: how far EV_BACK and EV_FWD step it (0 = 1000 s); EV_RATE: the
                                * clock's rate from frame 0 (0.5 = it runs at half speed) */
    double   stick;            /* s: how long EV_STICK holds the reading before it is true again, and
                                * how long EV_STOP holds it before it runs on behind (0 = 1 s).
                                * EV_FWD2: the clock steps forward 200 ms at EV_T (a restart) and by
                                * stepv more this long after it */
    double   xrun;             /* s: at EV_T the device drops this much audio (the wall clock is that far
                                * ahead of the frames rendered from then on). EV_QUEUE: until EV_T every
                                * commit trails its frame by `stick`, then none does (a queue that clears) */
    double   hitch;            /* s: the frame at EV_T takes this long to reach its commit, and the
                                * next frame starts (and is timed) when it ends */
    double   seconds;
} Case;
#define EV_T 5.0

static double fly_x(double t) { const double u = fmod(t, 3.6) / 3.6; return u < 0.5 ? -7.0 + 28.0 * u : 7.0 - 28.0 * (u - 0.5); }
static uint32_t lcg;
static double rnd(void) { lcg = lcg * 1664525u + 1013904223u; return lcg / 4294967296.0; }

/* The engine under test: default grid, manual sink, listener at the middle of the array. */
static bwa_engine* mk_engine(uint32_t nb, float ref[3], bwa_sink_type sink) {
    bwa_desc d = { .profile = BWA_PROFILE_CAVE, .sample_rate = SR, .block_size = nb, .sink = sink };
    bwa_engine* e = bwa_create(&d);
    if (!e) return NULL;
    static float xyz[BWA_MAX_CHANNELS * 3];
    const uint32_t n = bwa_get_speakers(e, xyz, BWA_MAX_CHANNELS);
    ref[0] = ref[1] = ref[2] = 0.f;
    for (uint32_t i = 0; i < n; ++i) for (int q = 0; q < 3; ++q) ref[q] += xyz[i * 3 + q] / (float)n;
    bwa_set_limiter(e, false);            /* a limiter's gain is not what is measured */
    bwa_set_tracked_directivity(e, false);
    bwa_set_listener_pose(e, ref[0], ref[1], ref[2], 0.f, 0.f, 0.f, 1.f);
    return e;
}

typedef struct { float* f; double* ref; int nf; int finite; uint64_t hash; } Out;

/* Complex demodulation: mix down by the carrier, low-pass, phase step per hop. x = the output (it is
 * scratch afterward), rr = the reference rate per sample, which takes the same two moving averages. */
static void demod(double* x, double* rr, size_t ns, Out* o) {
    double* zr = (double*)malloc(ns * sizeof(double)); double* zi = (double*)malloc(ns * sizeof(double));
    double* tr = (double*)malloc(ns * sizeof(double)); double* ti = (double*)malloc(ns * sizeof(double));
    for (size_t i = 0; i < ns; ++i) {
        const double a = 2.0 * M_PI * F_IN * (double)i / SR;
        zr[i] = x[i] * cos(a); zi[i] = -x[i] * sin(a);
    }
    for (int pass = 0; pass < 2; ++pass) {
        double ar = 0, ai = 0, aq = 0;
        for (size_t i = 0; i < ns; ++i) {
            ar += zr[i]; ai += zi[i]; aq += rr[i];
            if (i >= MA) { ar -= zr[i - MA]; ai -= zi[i - MA]; aq -= rr[i - MA]; }
            tr[i] = ar / MA; ti[i] = ai / MA; x[i] = aq / MA;
        }
        memcpy(zr, tr, ns * sizeof(double)); memcpy(zi, ti, ns * sizeof(double)); memcpy(rr, x, ns * sizeof(double));
    }
    const int nf = (int)(ns / HOP) - 1;
    o->f = (float*)malloc((size_t)nf * sizeof(float));
    o->ref = (double*)malloc((size_t)nf * sizeof(double));
    for (int kf = 0; kf < nf; ++kf) {
        const size_t a = (size_t)kf * HOP, b2 = a + HOP;
        const double re = zr[b2] * zr[a] + zi[b2] * zi[a], im = zi[b2] * zr[a] - zr[b2] * zi[a];
        o->f[kf] = (float)(F_IN + atan2(im, re) * SR / (2.0 * M_PI * HOP));
        double m = 0; for (size_t i = a + 1; i <= b2; ++i) m += rr[i];
        o->ref[kf] = m / HOP;
    }
    o->nf = nf;
    free(zr); free(zi); free(tr); free(ti);
}


/* Renders the case. f = the output's instantaneous frequency, one value per HOP; ref = the exact
 * trajectory's playback rate on the same grid. Caller frees both. */
static int run_case(const Case* w, Out* o) {
    float ref[3];
    bwa_engine* e = mk_engine(w->nb, ref, BWA_SINK_MANUAL);
    if (!e) return 0;
    const bwa_sound snd = bwa_load_sound(e, WAV);
    const bwa_source h = bwa_source_create(e);
    if (!snd || !h || bwa_start(e) != BWA_OK) { bwa_destroy(e); return 0; }
    bwa_source_set_pos(e, h, ref[0] + (float)fly_x(0.0), ref[1], ref[2] + 0.8f);
    bwa_source_set_doppler(e, h, true);
    bwa_source_play(e, h, snd, true);
    bwa_commit(e);

    const uint32_t nb = w->nb;
    const int total = (int)(w->seconds * SR / nb);
    const size_t ns = (size_t)total * nb;
    double* x  = (double*)calloc(ns, sizeof(double));
    double* rr = (double*)malloc(ns * sizeof(double));
    const double k = 1.0 / (TAU * SR);
    double p1 = sqrt(fly_x(0.0) * fly_x(0.0) + 0.64) / SOS * SR, p2 = p1;
    double next_frame = 0.0, next_made = w->first_late, shift = 0.0; long fc = 0; int hitch = w->hitch > 0.0 ? 1 : 0;
    const double stepv = w->stepv > 0.0 ? w->stepv : 1000.0;
    o->finite = 1; o->hash = 1469598103934665603ull;
    lcg = 99;
    for (int b = 0; b < total; ++b) {
        const double wall = (w->dev ? floor((double)b * nb / w->dev) * w->dev / SR : (double)b * nb / SR)
                          + (w->xrun > 0.0 && (double)b * nb / SR >= EV_T ? w->xrun : 0.0);
        while (next_made <= wall) {
            const double ft = next_frame;
            bwa_source_set_pos(e, h, ref[0] + (float)fly_x(ft), ref[1], ref[2] + 0.8f);
            /* the client's clock: true to the frame until EV_T, then what the event does to it */
            double t = w->t0 + ft; int stamped = w->stamped;
            if (w->ev == EV_RATE) t = w->t0 + ft * w->stepv;                               /* from the first frame */
            if (ft >= EV_T) switch (w->ev) {
                /* three bad times in 2 s, then a good clock again */
                case EV_NAN:  if (ft < EV_T + 2.0 && fc % 37 == 0) t = (fc / 37) % 2 ? (double)NAN : (double)INFINITY; break;
                case EV_BACK: if (shift == 0.0) shift = -stepv; break;
                case EV_FWD:  if (shift == 0.0) shift = stepv; break;
                case EV_FWD2: shift = ft >= EV_T + w->stick ? 0.2 + stepv : 0.2; break;
                case EV_STOP: { const double L = w->stick > 0.0 ? w->stick : 1.0;          /* stands for L (1 s), then runs L behind */
                                t = w->t0 + (ft < EV_T + L ? EV_T : ft - L); break; }
                case EV_STICK: if (ft < EV_T + w->stick) t = w->t0 + EV_T; break;          /* sticks, then is true again */
                /* the two calls take turns, half a second each, and then one of them stays */
                case EV_MIX:  stamped = ft < EV_T + 2.0 ? (int)((ft - EV_T) * 2.0) % 2 : 0; break;
                case EV_MIX2: stamped = ft < EV_T + 2.0 ? (int)((ft - EV_T) * 2.0) % 2 == 0 ? 0 : 1 : 1; break;
                default: break;
            }
            if (stamped) bwa_commit_stamped(e, t + shift); else bwa_commit(e);
            if (w->ev == EV_BOTH) bwa_commit(e);                                           /* both calls in every frame */
            ++fc;
            next_frame += 1.0 / w->fps;
            next_made = next_frame + (w->late > 0.0 ? rnd() * w->late : 0.0);
            if (w->ev == EV_QUEUE && next_frame < EV_T) next_made = next_frame + w->stick;
            if (hitch == 1 && next_frame >= EV_T) { next_made = next_frame + w->hitch; hitch = 2; }
            else if (hitch == 2) {
                next_frame += w->hitch - 1.0 / w->fps;
                next_made = next_frame + (w->late > 0.0 ? rnd() * w->late : 0.0);
                hitch = 0;
            }
        }
        uint32_t ch = 0, nf = 0;
        const float* p = bwa_render_block(e, &ch, &nf);
        if (!p || nf != nb) { free(x); free(rr); bwa_destroy(e); return 0; }
        for (uint32_t i = 0; i < ch * nf; ++i) {
            if (!isfinite(p[i])) o->finite = 0;
            uint32_t bits; memcpy(&bits, &p[i], sizeof bits);
            o->hash = (o->hash ^ bits) * 1099511628211ull;
        }
        for (uint32_t i = 0; i < nb; ++i) {
            double s = 0; for (uint32_t c = 0; c < ch; ++c) s += p[(size_t)c * nb + i];
            x[(size_t)b * nb + i] = s;
            const double xx = fly_x(((double)b * nb + i) / SR), d0 = p2;
            p1 += (sqrt(xx * xx + 0.64) / SOS * SR - p1) * k; p2 += (p1 - p2) * k;
            rr[(size_t)b * nb + i] = 1.0 - (p2 - d0);
        }
    }
    bwa_stop(e); bwa_destroy(e);
    demod(x, rr, ns, o);
    free(x); free(rr);
    return 1;
}

/* Cents against the reference `lag` ms late, over hops [k0, k1): [0] steady rms [1] steady worst
 * [2] run rms [3] run worst. steady = 2.5 m < |x| < 6 m of each pass, away from the closest approach
 * (where a wrong lag reads as pitch) and the turnarounds. */
static void score_lag(const Out* o, int k0, int k1, double lag, double out[4]) {
    double sq_s = 0, mx_s = 0, sq_a = 0, mx_a = 0; long n_s = 0, n_a = 0;
    const int li = (int)floor(lag); const double lf = lag - li;
    if (k1 > o->nf) k1 = o->nf;
    for (int kf = k0; kf < k1; ++kf) {
        const double rr = o->ref[kf - li] * (1.0 - lf) + o->ref[kf - li - 1] * lf;
        const double c = 1200.0 * log2((double)o->f[kf] / (F_IN * rr));
        const double ax = fabs(fly_x((kf - lag) * 0.001));
        sq_a += c * c; ++n_a; if (fabs(c) > mx_a) mx_a = fabs(c);
        if (ax > 2.5 && ax < 6.0) { sq_s += c * c; ++n_s; if (fabs(c) > mx_s) mx_s = fabs(c); }
    }
    out[0] = n_s ? sqrt(sq_s / (double)n_s) : 0.0; out[1] = mx_s; out[2] = n_a ? sqrt(sq_a / (double)n_a) : 0.0; out[3] = mx_a;
}
static double score(const Out* o, int k0, int k1, double out[4]) {
    double best = 0, bv = 1e300, tmp[4];
    for (int lag = 0; lag <= 300; ++lag) { score_lag(o, k0, k1, lag, tmp); if (tmp[2] < bv) { bv = tmp[2]; best = lag; } }
    const double c0 = best;
    for (double l = c0 - 1.0; l <= c0 + 1.0; l += 0.125) { if (l < 0) continue; score_lag(o, k0, k1, l, tmp); if (tmp[2] < bv) { bv = tmp[2]; best = l; } }
    score_lag(o, k0, k1, best, out);
    return best;
}

static Case base_case(uint32_t nb, double fps, int stamped) {
    Case w; memset(&w, 0, sizeof w); w.nb = nb; w.fps = fps; w.stamped = stamped; w.seconds = 20.0; return w;
}
/* one case, scored over the whole run from 2 s; returns 0 on a render failure */
static int row(const char* label, Case w, double sc[4], double* lag, Out* keep) {
    Out o;
    if (!run_case(&w, &o)) { printf("FAIL: render (%s)\n", label); ++fails; return 0; }
    *lag = score(&o, 2000, o.nf, sc);
    printf("  %-34s %4u-frame blocks %3.0f fps  %-18s  steady %5.2f /%5.1f  run %5.2f /%6.1f cents rms / worst, lag %5.1f ms\n",
           label, w.nb, w.fps, w.stamped ? "bwa_commit_stamped" : "bwa_commit", sc[0], sc[1], sc[2], sc[3], *lag);
    if (keep) *keep = o; else { free(o.f); free(o.ref); }
    return 1;
}

/* ---- 4: the commit lands now ---- */

/* The energy per channel over `blocks`, normalized: where the array puts the source. */
static void pan_vector(bwa_engine* e, int blocks, double v[BWA_MAX_CHANNELS], uint32_t* chn) {
    memset(v, 0, sizeof(double) * BWA_MAX_CHANNELS);
    for (int b = 0; b < blocks; ++b) {
        uint32_t ch = 0, nf = 0;
        const float* p = bwa_render_block(e, &ch, &nf);
        if (!p) return;
        *chn = ch;
        for (uint32_t c = 0; c < ch; ++c) for (uint32_t i = 0; i < nf; ++i) v[c] += (double)p[(size_t)c * nf + i] * p[(size_t)c * nf + i];
    }
    double n = 0; for (uint32_t c = 0; c < *chn; ++c) n += v[c] * v[c];
    n = sqrt(n); if (n > 0) for (uint32_t c = 0; c < *chn; ++c) v[c] /= n;
}
static double vdot(const double a[BWA_MAX_CHANNELS], const double b[BWA_MAX_CHANNELS], uint32_t n) {
    double s = 0; for (uint32_t c = 0; c < n; ++c) s += a[c] * b[c]; return s;
}
/* A still source on the left; move it to the right and commit with `how`: 0 = no commit at all (the
 * control), 1 = bwa_commit_stamped(NaN), 2 = bwa_commit_stamped(an hour ahead). 3 and 4 = both of
 * those before bwa_start, the source put on the right by the first and on the left by the second:
 * 3 ends on the time that is not finite, 4 on the finite one, because only the LAST commit before
 * start can be told from a dropped one. Returns the similarity of the array's picture before and
 * after (1 = unmoved). */
static double lands(int how) {
    float ref[3];
    bwa_engine* e = mk_engine(256, ref, BWA_SINK_MANUAL);
    if (!e) return -1.0;
    const bwa_sound snd = bwa_load_sound(e, WAV);
    const bwa_source h = bwa_source_create(e);
    double a[BWA_MAX_CHANNELS], b[BWA_MAX_CHANNELS]; uint32_t ch = 0;
    if (how >= 3) {
        /* before start: the positions still land (the time is dropped, the commit is not) */
        bwa_source_set_pos(e, h, ref[0] + 3.f, ref[1], ref[2]);
        bwa_commit_stamped(e, how == 3 ? 3600.0 : (double)NAN);
        bwa_source_set_pos(e, h, ref[0] - 3.f, ref[1], ref[2]);
        bwa_commit_stamped(e, how == 3 ? (double)NAN : 3600.0);
        if (bwa_start(e) != BWA_OK) { bwa_destroy(e); return -1.0; }
        bwa_source_play(e, h, snd, true);
        pan_vector(e, 40, a, &ch);                    /* where it is: it should be the LEFT */
        bwa_source_set_pos(e, h, ref[0] - 3.f, ref[1], ref[2]); bwa_commit(e);
        pan_vector(e, 20, b, &ch); pan_vector(e, 40, b, &ch);
        bwa_stop(e); bwa_destroy(e);
        return vdot(a, b, ch);                        /* 1 = the pre-start commits had already put it there */
    }
    if (bwa_start(e) != BWA_OK) { bwa_destroy(e); return -1.0; }
    bwa_source_set_pos(e, h, ref[0] - 3.f, ref[1], ref[2]);
    bwa_source_play(e, h, snd, true);
    bwa_commit_stamped(e, 10.0);
    pan_vector(e, 20, a, &ch); pan_vector(e, 40, a, &ch);
    bwa_source_set_pos(e, h, ref[0] + 3.f, ref[1], ref[2]);
    if (how == 1) bwa_commit_stamped(e, (double)NAN);
    if (how == 2) bwa_commit_stamped(e, 10.0 + 3600.0);
    pan_vector(e, 20, b, &ch); pan_vector(e, 40, b, &ch);       /* the gains ramp over the first blocks */
    bwa_stop(e); bwa_destroy(e);
    return vdot(a, b, ch);
}

/* ---- 7: it pumps the asset loader like bwa_commit ---- */
static int adopts_async(void) {
    float ref[3];
    bwa_engine* e = mk_engine(256, ref, BWA_SINK_MANUAL);
    if (!e || bwa_start(e) != BWA_OK) { if (e) bwa_destroy(e); return 0; }
    const bwa_source h = bwa_source_create(e);
    bwa_source_set_pos(e, h, ref[0] + 1.f, ref[1], ref[2]);
    const bwa_sound snd = bwa_sound_acquire_async(e, WAV, 0);
    bwa_source_play(e, h, snd, true);                 /* held until the decode is adopted at a pump point */
    int heard = 0; double t = 0.0;
    for (int i = 0; i < 3000 && !heard; ++i) {        /* up to 3 s for the loader thread */
        bwa_commit_stamped(e, t += 0.005);            /* the ONLY pump point this loop reaches */
        uint32_t ch = 0, nf = 0;
        const float* p = bwa_render_block(e, &ch, &nf);
        for (uint32_t k = 0; p && k < ch * nf; ++k) if (fabsf(p[k]) > 1e-4f) { heard = 1; break; }
        if (!heard) os_sleep_ms(1);
    }
    bwa_stop(e); bwa_destroy(e);
    return heard;
}

/* ---- --live: a paced sink, a real control loop ---- */

#define LIVE_MAX ((size_t)SR * 30u)
static float  live_buf[LIVE_MAX];
static size_t live_n;                 /* the audio thread's while the engine runs; read after bwa_stop */
static void live_cb(void* user, const float* planar, uint32_t ch, uint32_t nf) {
    (void)user;
    for (uint32_t i = 0; i < nf && live_n < LIVE_MAX; ++i) {
        float s = 0.f; for (uint32_t c = 0; c < ch; ++c) s += planar[(size_t)c * nf + i];
        live_buf[live_n++] = s;
    }
}
/* `late`: each commit is made a uniform 0..late s after its frame's time, on top of whatever this
 * thread's wakeup adds. The frame's time is its place in an even 60 Hz schedule, which is what a
 * display's vsync gives a renderer. */
static int run_live(int stamped, double late, double seconds, Out* o) {
    float ref[3];
    bwa_engine* e = mk_engine(256, ref, BWA_SINK_NULL);
    if (!e) return 0;
    const bwa_sound snd = bwa_load_sound(e, WAV);
    const bwa_source h = bwa_source_create(e);
    live_n = 0;
    bwa_set_output_capture(e, live_cb, NULL);
    if (!snd || !h || bwa_start(e) != BWA_OK) { bwa_destroy(e); return 0; }
    bwa_source_set_pos(e, h, ref[0] + (float)fly_x(0.0), ref[1], ref[2] + 0.8f);
    bwa_source_set_doppler(e, h, true);
    bwa_source_play(e, h, snd, true);
    bwa_commit(e);
    lcg = 99;
    const uint64_t t_start = os_monotonic_ns();
    for (long fc = 0; (double)fc / 60.0 < seconds; ++fc) {
        const double ft = (double)fc / 60.0;
        os_sleep_until_ns(t_start + (uint64_t)((ft + rnd() * late) * 1e9));
        bwa_source_set_pos(e, h, ref[0] + (float)fly_x(ft), ref[1], ref[2] + 0.8f);
        if (stamped) bwa_commit_stamped(e, ft); else bwa_commit(e);
    }
    bwa_stop(e); bwa_destroy(e);
    const size_t ns = live_n;
    if (ns < (size_t)SR * 5u) return 0;
    double* x  = (double*)malloc(ns * sizeof(double));
    double* rr = (double*)malloc(ns * sizeof(double));
    const double k = 1.0 / (TAU * SR);
    double p1 = sqrt(fly_x(0.0) * fly_x(0.0) + 0.64) / SOS * SR, p2 = p1;
    for (size_t i = 0; i < ns; ++i) {
        x[i] = live_buf[i];
        const double xx = fly_x((double)i / SR), d0 = p2;
        p1 += (sqrt(xx * xx + 0.64) / SOS * SR - p1) * k; p2 += (p1 - p2) * k;
        rr[i] = 1.0 - (p2 - d0);
    }
    o->finite = 1; o->hash = 0;
    demod(x, rr, ns, o);
    free(x); free(rr);
    return 1;
}
static int live_main(void) {
    printf("commit_stamped --live: the fly-by in real time on the null sink, 256-frame blocks, a 60 Hz loop on this thread\n");
    static const double LATE[2] = { 0.0, 0.005 };
    for (int l = 0; l < 2; ++l)
        for (int st = 0; st < 2; ++st) {
            Out o; double sc[4];
            if (!run_live(st, LATE[l], 12.0, &o)) { printf("FAIL: live render\n"); return 1; }
            const double lag = score(&o, 2000, o.nf, sc);
            printf("  commit 0..%.0f ms after its frame   %-18s  steady %5.2f /%5.1f  run %5.2f /%6.1f cents rms / worst, lag %5.1f ms\n",
                   LATE[l] * 1e3, st ? "bwa_commit_stamped" : "bwa_commit", sc[0], sc[1], sc[2], sc[3], lag);
            free(o.f); free(o.ref);
        }
    return 0;
}

/* ---- --steps: what a bad clock and a slow frame cost, for the docs ---- */

/* One event at EV_T (5 s) in a 16 s run. Prints the lag fitted before; the worst error in the second
 * that holds the event; the lag and steady rms from 1 s to 3.5 s after (inside the 4 s window); and
 * the same from 5.5 s after (past it). Returns 0 on a render failure. */
typedef struct { double lag0, worst, lag1, rms1, lag2, rms2; int finite; } EvRow;
static int ev_row(Case w, EvRow* r) {
    Out o; double pre[4], on[4], p1[4], p2[4];
    w.seconds = 16.0;
    if (!run_case(&w, &o)) return 0;
    const int e0 = (int)(EV_T * 1000.0);
    r->lag0 = score(&o, 2000, e0, pre);
    score(&o, e0, e0 + 1000, on); r->worst = on[3];
    r->lag1 = score(&o, e0 + 1000, e0 + 3500, p1); r->rms1 = p1[0];
    r->lag2 = score(&o, e0 + 5500, e0 + 9000, p2); r->rms2 = p2[0];
    r->finite = o.finite;
    free(o.f); free(o.ref);
    return 1;
}
static void ev_print(const char* what, const EvRow* r) {
    printf("  %-44s lag %5.1f ms before; worst %5.1f cents in the second of the event; 1 to 3.5 s after: lag %5.1f ms, steady %.2f; "
           "5.5 s on: lag %5.1f ms, steady %.2f%s\n", what, r->lag0, r->worst, r->lag1, r->rms1, r->lag2, r->rms2, r->finite ? "" : "  NOT FINITE");
}
/* The forward step behind a deep device pull. The playout delay holds the pull, so half of it (the
 * step the rule plays through) and the price of a restart (speed x delay) both grow with it. */
static int deep_steps(void) {
    static const uint32_t DEV[] = { 2048, 4096 };
    static const double ST[] = { 0.020, 0.030, 0.045, 0.060, 0.075, 0.090, 0.160 };
    EvRow r; char what[96];
    for (size_t d = 0; d < sizeof DEV / sizeof DEV[0]; ++d)
        for (size_t i = 0; i < sizeof ST / sizeof ST[0]; ++i) {
            Case w = base_case(256, 60.0, 1); w.dev = DEV[d]; w.first_late = 0.005; w.ev = EV_FWD; w.stepv = ST[i];
            if (!ev_row(w, &r)) return 0;
            snprintf(what, sizeof what, "behind %u-frame pulls, FORWARD %.0f ms", DEV[d], ST[i] * 1e3);
            ev_print(what, &r);
        }
    return 1;
}

static int steps_main(void) {
    printf("commit_stamped --steps: one event at 5 s on the fly-by, 256-frame blocks, 60 fps, manual sink\n");
    static const double ST[] = { 0.004, 0.008, 0.012, 0.016, 0.020, 0.050, 0.100, 0.140, 0.160, 1000.0 };
    char what[96]; EvRow r;
    for (int dir = 0; dir < 2; ++dir)
        for (size_t i = 0; i < sizeof ST / sizeof ST[0]; ++i) {
            Case w = base_case(256, 60.0, 1); w.ev = dir ? EV_FWD : EV_BACK; w.stepv = ST[i];
            if (!ev_row(w, &r)) return 1;
            if (ST[i] < 1.0) snprintf(what, sizeof what, "the clock steps %s %.0f ms", dir ? "FORWARD" : "BACK", ST[i] * 1e3);
            else snprintf(what, sizeof what, "the clock steps %s %.0f s", dir ? "FORWARD" : "BACK", ST[i]);
            ev_print(what, &r);
        }
    static const double SK[] = { 1.0 / 60.0, 3.0 / 60.0, 6.0 / 60.0, 0.130, 0.150, 0.170, 0.2, 0.250, 0.300, 1.0 };
    for (size_t i = 0; i < sizeof SK / sizeof SK[0]; ++i) {
        Case w = base_case(256, 60.0, 1); w.ev = EV_STICK; w.stick = SK[i];
        if (!ev_row(w, &r)) return 1;
        snprintf(what, sizeof what, "the clock sticks for %.0f ms, then is true", SK[i] * 1e3);
        ev_print(what, &r);
    }
    static const double SP[] = { 0.050, 0.100, 0.125, 0.140, 0.160, 1.0 };
    for (size_t i = 0; i < sizeof SP / sizeof SP[0]; ++i) {
        Case w = base_case(256, 60.0, 1); w.ev = EV_STOP; w.stick = SP[i];
        if (!ev_row(w, &r)) return 1;
        snprintf(what, sizeof what, "the clock stops for %.0f ms and runs on behind", SP[i] * 1e3);
        ev_print(what, &r);
    }
    static const double H[] = { 0.030, 0.060, 0.100, 0.140, 0.200, 0.300 };
    for (size_t i = 0; i < sizeof H / sizeof H[0]; ++i)
        for (int st = 0; st < 2; ++st) {
            Case w = base_case(256, 60.0, st); w.hitch = H[i];
            if (!ev_row(w, &r)) return 1;
            snprintf(what, sizeof what, "a frame takes %.0f ms, %s", H[i] * 1e3, st ? "bwa_commit_stamped" : "bwa_commit");
            ev_print(what, &r);
        }
    if (!deep_steps()) return 1;
    /* THE WAIT: a second step that lands before the window holds an interval is played through */
    static const double W2[] = { 0.010, 0.020, 0.040, 0.100, 0.300 };
    for (size_t i = 0; i < sizeof W2 / sizeof W2[0]; ++i) {
        Case w = base_case(256, 60.0, 1); w.ev = EV_FWD2; w.stepv = 0.100; w.stick = W2[i];
        if (!ev_row(w, &r)) return 1;
        snprintf(what, sizeof what, "a restart, then FORWARD 100 ms %.0f ms later", W2[i] * 1e3);
        ev_print(what, &r);
    }
    {   /* true clocks whose lateness falls for good: not steps */
        static const double Q[] = { 0.020, 0.040, 0.080, 0.140 };
        for (size_t i = 0; i < sizeof Q / sizeof Q[0]; ++i) {
            Case w = base_case(256, 60.0, 1); w.ev = EV_QUEUE; w.stick = w.first_late = Q[i];
            if (!ev_row(w, &r)) return 1;
            snprintf(what, sizeof what, "commits %.0f ms behind their frames, then on time", Q[i] * 1e3);
            ev_print(what, &r);
        }
        {   /* the true clock the rule still restarts: the queue clears ON a slow frame, so the next
             * time is both a long stamp interval and earlier than the whole window, as a step is */
            Case w = base_case(256, 60.0, 1); w.ev = EV_QUEUE; w.stick = w.first_late = 0.040; w.hitch = 0.060;
            if (!ev_row(w, &r)) return 1;
            ev_print("40 ms behind, a 60 ms frame, then on time", &r);
        }
        /* the lag is against the frames rendered, which the dropout puts behind the frame times:
         * played through it does not move, restarted it falls by the dropout (the fit stops at 0) */
        static const double X[] = { 0.021, 0.043, 0.100, 0.200 };
        for (size_t i = 0; i < sizeof X / sizeof X[0]; ++i) {
            Case w = base_case(256, 60.0, 1); w.xrun = X[i];
            if (!ev_row(w, &r)) return 1;
            snprintf(what, sizeof what, "the device drops %.0f ms", X[i] * 1e3);
            ev_print(what, &r);
        }
    }
    /* not events: a clock that is wrong, or a client that is, for the whole run */
    printf("\n  the whole run, scored from 2 s (bwa_commit and bwa_commit_stamped with a true clock first):\n");
    {
        double sc[4], lag;
        row("a true clock", base_case(256, 60.0, 0), sc, &lag, NULL);
        row("a true clock", base_case(256, 60.0, 1), sc, &lag, NULL);
        static const double RT[] = { 0.5, 0.9, 0.97, 0.99, 1.01, 1.03, 1.1, 2.0, 10.0 };
        for (size_t i = 0; i < sizeof RT / sizeof RT[0]; ++i) {
            Case w = base_case(256, 60.0, 1); w.ev = EV_RATE; w.stepv = RT[i];
            snprintf(what, sizeof what, "the clock runs at %.2f of real time", RT[i]);
            row(what, w, sc, &lag, NULL);
        }
        Case w = base_case(256, 60.0, 1); w.ev = EV_BOTH;
        row("both calls in every frame", w, sc, &lag, NULL);
    }
    return 0;
}

int main(int argc, char** argv) {
    const int report = argc > 1 && strcmp(argv[1], "--report") == 0;
    if (!write_tone(WAV, SR * 4)) { printf("FAIL: cannot write %s\n", WAV); return 1; }
    if (argc > 1 && strcmp(argv[1], "--live") == 0) { const int r = live_main(); remove(WAV); return r; }
    if (argc > 1 && strcmp(argv[1], "--steps") == 0) { const int r = steps_main(); remove(WAV); return r; }
    double sc[4], sc2[4], lag, lag2;

    /* 1. THE WIN. 60 Hz frames stepped over 256-frame blocks: bwa_commit has no clock on the manual
     *    sink, so each commit takes the block that renders it; with the frame's own time the
     *    target is the motion. */
    printf("commit_stamped: Doppler pitch error on a 7.8 m/s fly-by, manual sink\n");
    {
        int ok = row("frames stepped over blocks", base_case(256, 60.0, 0), sc, &lag, NULL);
        ok = ok && row("frames stepped over blocks", base_case(256, 60.0, 1), sc2, &lag2, NULL);
        if (ok) {
            CHECK(sc2[0] < 0.15, "commit_stamped: with the frame's time the fly-by is on pitch (steady rms under 0.15 cents)");
            CHECK(sc[0] > 3.0 * sc2[0] && sc[0] > 0.4, "commit_stamped: bwa_commit on the manual sink is not, by 3x (the check has its premise)");
        }
    }

    /* 2. DETERMINISM. The time is the caller's, so the manual sink renders the same samples twice. */
    {
        Out a, b; Case w = base_case(256, 60.0, 1); w.seconds = 6.0; w.late = 0.005;
        if (run_case(&w, &a) && run_case(&w, &b)) {
            CHECK(a.hash == b.hash, "commit_stamped: two runs on the manual sink render identical samples");
            free(a.f); free(a.ref); free(b.f); free(b.ref);
        } else CHECK(0, "commit_stamped: render (determinism)");
    }

    /* 3. ONLY DIFFERENCES MATTER. A clock that reads 1e10 s (317 years: its ns count does not fit
     *    64 bits, and a double still holds 2 us there), and one that reads -1e10 s. */
    {
        Case w = base_case(256, 60.0, 1); w.t0 = 1.0e10;
        double a[4], b[4], l;
        int ok = row("the clock reads 1e10 s", w, a, &l, NULL);
        w.t0 = -1.0e10;
        ok = ok && row("the clock reads -1e10 s", w, b, &l, NULL);
        if (ok) CHECK(a[0] < sc2[0] + 0.03 && b[0] < sc2[0] + 0.03, "commit_stamped: a clock far from zero scores like one from zero");
    }

    /* 4. THE COMMIT LANDS NOW. Whatever the time says, the positions take effect at the next block. */
    {
        const double none = lands(0), nan = lands(1), ahead = lands(2), pre = lands(3), pre2 = lands(4);
        printf("  array picture before / after a move across the room (1 = unmoved): no commit %.3f, time NaN %.3f, time an hour ahead %.3f; "
               "committed before start against where it plays: the last time not finite %.3f, the last time finite %.3f\n", none, nan, ahead, pre, pre2);
        CHECK(none > 0.99, "commit_stamped: with no commit the source does not move (the check has its premise)");
        CHECK(nan >= 0.0 && nan < 0.5, "commit_stamped: a time that is not finite still commits");
        CHECK(ahead >= 0.0 && ahead < 0.5, "commit_stamped: a time an hour ahead commits now (it schedules nothing)");
        CHECK(pre > 0.99, "commit_stamped: before bwa_start a commit whose time is not finite lands its positions");
        CHECK(pre2 > 0.99, "commit_stamped: before bwa_start a commit with a finite time lands its positions");
    }

    /* 5, 6. A BAD CLOCK, AND THE TWO CALLS MIXED. At 5 s the client's clock goes wrong the way each
     *    row says. The output stays finite; the worst pitch error on the way is far inside a
     *    teleport's (hundreds of cents); and from 1 s after the clock is good again the fly-by is
     *    back on pitch with the playout at its delay. For the two steps "on pitch" is scored at the
     *    lag fitted BEFORE the event, so a playout left at the 150 ms cap fails the run rms (its
     *    error is at the closest approach). The others fit a lag of their own and bound it: the
     *    mix that ends on bwa_commit ends at bwa_commit's own lag and quality (row 1). The 25 cents
     *    is these rows' bound, not every bad clock's: (8) has the ones that cost more.
     *    A time that is not finite is one call of bwa_commit, so each one is the mix twice over
     *    (two restarts): the row is three of them, then a good clock. */
    {
        static const struct { Event ev; const char* what; double good; int fixed_lag; double steady_max, run_max, lag_max; } EVS[] = {
            { EV_NAN,  "time not finite 3 times in 2 s",    EV_T + 2.0, 0, 0.20, 1.0,  60.0 },
            { EV_BACK, "clock steps back 1000 s",           EV_T,       1, 0.20, 1.0,   0.0 },
            { EV_FWD,  "clock steps forward 1000 s",        EV_T,       1, 0.20, 1.0,   0.0 },
            { EV_STOP, "clock stands for 1 s",              EV_T + 1.0, 0, 0.20, 1.0,  60.0 },
            { EV_MIX,  "mixed, then bwa_commit",            EV_T + 2.0, 0, 1.00, 1.5,  60.0 },
            { EV_MIX2, "mixed, then bwa_commit_stamped",    EV_T + 2.0, 0, 0.20, 1.0,  60.0 },
        };
        for (size_t i = 0; i < sizeof EVS / sizeof EVS[0]; ++i) {
            Case w = base_case(256, 60.0, 1); w.ev = EVS[i].ev; w.seconds = 20.0;
            Out o;
            if (!run_case(&w, &o)) { CHECK(0, "commit_stamped: render (bad clock)"); continue; }
            double pre[4], on[4], post[4];
            const double lag0 = score(&o, 2000, (int)(EV_T * 1000.0), pre);
            score(&o, (int)(EV_T * 1000.0), (int)((EVS[i].good + 1.0) * 1000.0), on);
            const int k0 = (int)((EVS[i].good + 1.0) * 1000.0);
            double lag1 = lag0;
            if (EVS[i].fixed_lag) score_lag(&o, k0, k0 + 7200, lag0, post); else lag1 = score(&o, k0, k0 + 7200, post);
            printf("  %-34s before: steady %.2f, lag %.1f ms; on the way: worst %.1f cents; from 1 s after: steady %.2f, run %.2f at lag %.1f ms%s%s\n",
                   EVS[i].what, pre[0], lag0, on[3], post[0], post[2], lag1, EVS[i].fixed_lag ? " (held)" : "", o.finite ? "" : "  NOT FINITE");
            CHECK(o.finite, "commit_stamped: a bad clock leaves the output finite");
            CHECK(on[3] < 25.0, "commit_stamped: this bad clock is no chirp (the worst pitch error on the way is under 25 cents)");
            CHECK(post[0] < EVS[i].steady_max, "commit_stamped: a second after the clock is good again the fly-by is on pitch");
            CHECK(post[2] < EVS[i].run_max, "commit_stamped: and the closest approach is on time");
            if (!EVS[i].fixed_lag) CHECK(lag1 < EVS[i].lag_max, "commit_stamped: and the playout is back inside its delay");
            free(o.f); free(o.ref);
        }
    }

    /* 8. A STEP SHORTER THAN THE CAP, A CLOCK THAT STANDS STILL, A SLOW FRAME. One event at 5 s.
     *    The 1000 s steps of (5) never came near these: a step under the 150 ms cap was not seen at
     *    all and was the worst clock there was (forward 100 ms: 29 cents, and the delay at the cap
     *    for 8 s). `worst` is over the second that holds the event; lag and steady rms are fitted
     *    from 1 s to 3.5 s after it, inside the 4 s the delay looks back over, and again from 5.5 s.
     *    What each row may cost is the table in bw_audio.h. */
    {
        static const struct { Event ev; double v; const char* what; double worst_max, lag_add; } ST[] = {
            /* far enough to be a step and nothing else: the playout restarts (a teleport by speed x
             * delay, 4.7 cents here) and the delay is where it was */
            { EV_FWD,   0.100, "clock steps forward 100 ms",  10.0,  3.0 },
            { EV_FWD,   0.140, "clock steps forward 140 ms",  10.0,  3.0 },
            { EV_BACK,  0.140, "clock steps back 140 ms",     10.0,  3.0 },
            { EV_STICK, 0.200, "clock stands for 200 ms",     10.0,  3.0 },
            /* played through. Back: the stamps clamp until the clock catches up. Forward by about a
             * frame: not told from a frame that reached its commit quickly, so the path is
             * stretched by the step once and the delay is the step longer for 4 s, and no more */
            { EV_BACK,  0.020, "clock steps back 20 ms",      10.0,  3.0 },
            { EV_BACK,  0.100, "clock steps back 100 ms",     10.0,  3.0 },
            { EV_FWD,   0.020, "clock steps forward 20 ms",   12.0, 23.0 },
            /* stands still for less than the cap: it reads as one frame that took that long */
            { EV_STICK, 0.050, "clock stands for 50 ms",      25.0, 53.0 },
        };
        for (size_t i = 0; i < sizeof ST / sizeof ST[0]; ++i) {
            Case w = base_case(256, 60.0, 1); w.ev = ST[i].ev; w.stepv = w.stick = ST[i].v;
            EvRow r;
            if (!ev_row(w, &r)) { CHECK(0, "commit_stamped: render (a step under the cap)"); continue; }
            ev_print(ST[i].what, &r);
            CHECK(r.finite, "commit_stamped: a step under the cap leaves the output finite");
            if (r.worst >= ST[i].worst_max) { ++fails; printf("FAIL: commit_stamped: %s costs under %.0f cents on the way (%.1f)\n", ST[i].what, ST[i].worst_max, r.worst); }
            if (r.lag1 >= r.lag0 + ST[i].lag_add) { ++fails; printf("FAIL: commit_stamped: %s leaves the playout delay within %.0f ms of where it was (%.1f against %.1f)\n", ST[i].what, ST[i].lag_add, r.lag1, r.lag0); }
            if (r.lag1 <= r.lag0 - 3.0) { ++fails; printf("FAIL: commit_stamped: %s does not squeeze the playout delay (%.1f against %.1f)\n", ST[i].what, r.lag1, r.lag0); }
            if (r.rms1 >= 0.2) { ++fails; printf("FAIL: commit_stamped: a second after, %s is on pitch (steady rms %.2f)\n", ST[i].what, r.rms1); }
            if (ST[i].ev != EV_STICK && fabs(r.lag2 - r.lag0) >= 3.0) { ++fails; printf("FAIL: commit_stamped: once the window forgot, %s leaves the delay where it was (%.1f against %.1f)\n", ST[i].what, r.lag2, r.lag0); }
        }
        /* A frame that takes H to reach its commit. With the frame's own time the commit is H late
         * AND the next stamp is H on: one event. Counted as both, it left the delay 20 ms longer
         * than bwa_commit's, whose stamp is the commit itself. */
        static const double H[2] = { 0.060, 0.100 };
        for (int i = 0; i < 2; ++i) {
            EvRow c, t; char what[64];
            Case w = base_case(256, 60.0, 0); w.hitch = H[i];
            Case v = base_case(256, 60.0, 1); v.hitch = H[i];
            if (!ev_row(w, &c) || !ev_row(v, &t)) { CHECK(0, "commit_stamped: render (a slow frame)"); continue; }
            snprintf(what, sizeof what, "a frame takes %.0f ms, bwa_commit", H[i] * 1e3); ev_print(what, &c);
            snprintf(what, sizeof what, "a frame takes %.0f ms, bwa_commit_stamped", H[i] * 1e3); ev_print(what, &t);
            CHECK(c.lag1 > c.lag0 + 0.7 * H[i] * 1e3, "commit_stamped: a slow frame lengthens bwa_commit's playout delay (the check has its premise)");
            CHECK(t.lag1 > t.lag0 + 0.7 * H[i] * 1e3, "commit_stamped: and bwa_commit_stamped's, so the next one plays through");
            CHECK(t.lag1 < c.lag1 + 5.0, "commit_stamped: a slow frame is counted once: the delay is bwa_commit's, within 5 ms");
        }
        /* A slow frame the cap cannot cover is a GAP for both calls: no delay inside the cap plays
         * through it, so it is not learned. Learned, it held the playout at the cap for the next
         * 4 s. "Cannot cover" is the frame plus one interval past 150 ms, so 140 ms is one: with
         * the frame's time that commit is only 140 ms late, inside the cap, and until 2026-12-08
         * it was learned (150 ms of delay for 4 s where bwa_commit kept 25). */
        static const double G[2] = { 0.140, 0.200 };
        for (int i = 0; i < 2; ++i) {
            EvRow c, t; char what[64];
            Case w = base_case(256, 60.0, 0); w.hitch = G[i];
            Case v = base_case(256, 60.0, 1); v.hitch = G[i];
            if (ev_row(w, &c) && ev_row(v, &t)) {
                snprintf(what, sizeof what, "a frame takes %.0f ms, bwa_commit", G[i] * 1e3); ev_print(what, &c);
                snprintf(what, sizeof what, "a frame takes %.0f ms, bwa_commit_stamped", G[i] * 1e3); ev_print(what, &t);
                CHECK(fabs(c.lag1 - c.lag0) < 5.0, "commit_stamped: a frame the cap cannot cover leaves bwa_commit's playout delay alone (the check has its premise)");
                CHECK(fabs(t.lag1 - t.lag0) < 5.0, "commit_stamped: and bwa_commit_stamped's");
            } else CHECK(0, "commit_stamped: render (a frame the cap cannot cover)");
        }
        /* THE RESIDUAL NOTHING SEES, pinned from both sides so that a regression and a fix both
         * show: a clock that stops for 140 ms and then runs on 140 ms behind. No stamp goes
         * backward and no commit is late past the cap, so the cap holds the delay about 12 ms
         * short for 4 s, and the pitch reads the staircase's 0.4 cents. */
        {
            EvRow r;
            Case w = base_case(256, 60.0, 1); w.ev = EV_STOP; w.stick = 0.140;
            if (ev_row(w, &r)) {
                ev_print("clock stops for 140 ms and runs on behind", &r);
                CHECK(r.worst < 10.0, "commit_stamped: a clock that stops for 140 ms costs under 10 cents on the way");
                CHECK(r.lag1 > 10.0 && r.lag1 < 16.0, "commit_stamped: a clock that stops for 140 ms and runs on behind leaves 10 to 16 ms of delay for 4 s (the known residual; change the docs' row with this bound)");
                CHECK(r.rms1 > 0.2 && r.rms1 < 0.6, "commit_stamped: and 0.2 to 0.6 cents rms there (the same row)");
                CHECK(fabs(r.lag2 - r.lag0) < 3.0 && r.rms2 < 0.2, "commit_stamped: and is whole again once the window forgot");
            } else CHECK(0, "commit_stamped: render (a clock that stops for 140 ms)");
        }
        /* AN EARLY ARRIVAL IS NOT A STEPPED CLOCK. A queue between the frame and the commit that
         * clears (a busy page's message queue) and a device that drops audio both make every
         * later commit arrive early by D, for good, as a forward step of D does. But the stamps
         * never jumped: the snapshots are as true as before, so playing through costs nothing
         * and a restart is a glide the client did nothing to earn (40 ms: 11 cents restarted). */
        {
            EvRow r;
            Case w = base_case(256, 60.0, 1); w.ev = EV_QUEUE; w.stick = 0.040; w.first_late = 0.040;
            if (ev_row(w, &r)) {
                ev_print("commits 40 ms behind their frames, then on time", &r);
                CHECK(r.lag0 > 55.0 && r.lag0 < 75.0, "commit_stamped: commits 40 ms behind their frames play 40 ms further back (the check has its premise)");
                CHECK(r.worst < 2.0, "commit_stamped: a queue that clears is played through: under 2 cents (a restart is 11)");
                CHECK(fabs(r.lag1 - r.lag0) < 5.0, "commit_stamped: and the delay stays where it was until the window forgets");
                CHECK(r.lag2 < r.lag0 - 25.0 && r.rms2 < 0.6, "commit_stamped: and comes down afterward");
            } else CHECK(0, "commit_stamped: render (a queue that clears)");
            /* The lag here is fitted against the FRAMES RENDERED, and the dropout puts those 43 ms
             * behind the frame times: played through, the delay is 43 ms longer and the fitted
             * lag does not move. A restart puts the delay back at 24 ms, which is a fitted lag of
             * -19 (the fit stops at 0) and a glide. Past the window the delay comes down by the
             * dropout and the fit cannot follow it under 0, so nothing is asserted there.
             * No bwa_commit row: on the manual sink it has no clock, so a dropout is a position
             * jump there (20 cents), which says nothing about a device sink's own stamp. */
            Case x = base_case(256, 60.0, 1); x.xrun = 0.043;
            if (ev_row(x, &r)) {
                ev_print("the device drops 43 ms", &r);
                CHECK(fabs(r.lag1 - r.lag0) < 5.0, "commit_stamped: a device dropout is played through: the source stays where it was against the frames rendered");
                CHECK(r.worst < 2.0 && r.rms1 < 0.2, "commit_stamped: with no glide (a restart is 11 cents) and on pitch after it");
            } else CHECK(0, "commit_stamped: render (a device dropout)");
        }
        /* BEHIND A DEEP PULL the playout delay holds the pull, and a restart is a glide of speed x
         * delay: 4.7 cents at the 24 ms above, about 17 at 61 ms, about 36 at 104 ms. So the row
         * "a restart costs 4.7" is the shallow client's only.
         * Under half the delay a step is played through, because that is the cheaper of the two
         * there (4096: 12 cents for 30 ms against 38 for the restart). No true clock needs that
         * term of the margin; this price is all that holds it. */
        static const struct { uint32_t dev; double v, hi; } DT[2] = { { 2048, 0.030, 16.0 }, { 4096, 0.030, 16.0 } };
        for (int i = 0; i < 2; ++i) {
            EvRow r; char what[80];
            Case w = base_case(256, 60.0, 1); w.dev = DT[i].dev; w.first_late = 0.005; w.ev = EV_FWD; w.stepv = DT[i].v;
            if (!ev_row(w, &r)) { CHECK(0, "commit_stamped: render (a short step behind a deep pull)"); continue; }
            snprintf(what, sizeof what, "behind %u-frame pulls, clock steps forward %.0f ms", DT[i].dev, DT[i].v * 1e3); ev_print(what, &r);
            CHECK(r.lag1 - r.lag0 > DT[i].v * 1e3 - 8.0 && r.lag1 - r.lag0 < DT[i].v * 1e3 + 8.0, "commit_stamped: a step under half the delay behind a deep pull is played through: the delay is the step longer");
            if (r.worst >= DT[i].hi) { ++fails; printf("FAIL: commit_stamped: %s costs under %.0f cents, less than the restart (%.1f)\n", what, DT[i].hi, r.worst); }
        }
        /* Past it the step restarts, and the price is the delay's. Both sides again. */
        static const struct { uint32_t dev; double v, lo, hi; } DP[2] = { { 2048, 0.075, 12.0, 22.0 }, { 4096, 0.120, 28.0, 44.0 } };
        for (int i = 0; i < 2; ++i) {
            EvRow r; char what[80];
            Case w = base_case(256, 60.0, 1); w.dev = DP[i].dev; w.first_late = 0.005; w.ev = EV_FWD; w.stepv = DP[i].v;
            if (!ev_row(w, &r)) { CHECK(0, "commit_stamped: render (a step behind a deep pull)"); continue; }
            snprintf(what, sizeof what, "behind %u-frame pulls, clock steps forward %.0f ms", DP[i].dev, DP[i].v * 1e3); ev_print(what, &r);
            CHECK(fabs(r.lag1 - r.lag0) < 5.0, "commit_stamped: a step forward behind a deep pull restarts: the delay is where it was");
            if (r.worst <= DP[i].lo || r.worst >= DP[i].hi) { ++fails; printf("FAIL: commit_stamped: %s costs %.0f to %.0f cents, speed x the delay (%.1f)\n", what, DP[i].lo, DP[i].hi, r.worst); }
        }
    }

    /* 7. IT IS bwa_commit: a finished async decode is adopted here too. */
    CHECK(adopts_async(), "commit_stamped: bwa_commit_stamped adopts a finished async decode (a held play starts)");

    if (report) {
        printf("\ncommit_stamped --report: more rows, no assertions\n");
        static const struct { uint32_t nb; double fps, late; const char* label; } R[] = {
            { 128,  60.0, 0.0,   "frames stepped over blocks" }, { 512,  60.0, 0.0,   "frames stepped over blocks" },
            { 512,  30.0, 0.0,   "frames stepped over blocks" }, { 1024, 30.0, 0.0,   "frames stepped over blocks" },
            { 1024, 60.0, 0.0,   "frames stepped over blocks" }, { 256,  90.0, 0.0,   "frames stepped over blocks" },
            { 128, 144.0, 0.0,   "frames stepped over blocks" },
            { 256,  60.0, 0.002, "commit 0..2 ms after its frame" }, { 256,  60.0, 0.005, "commit 0..5 ms after its frame" },
            { 128, 144.0, 0.005, "commit 0..5 ms after its frame" }, { 512,  30.0, 0.005, "commit 0..5 ms after its frame" },
        };
        for (size_t i = 0; i < sizeof R / sizeof R[0]; ++i)
            for (int st = 0; st < 2; ++st) {
                Case w = base_case(R[i].nb, R[i].fps, st); w.late = R[i].late;
                row(R[i].label, w, sc, &lag, NULL);
            }
    }

    remove(WAV);
    if (fails) { printf("commit_stamped_test: %d FAILURES\n", fails); return 1; }
    printf("commit_stamped_test OK\n");
    return 0;
}
