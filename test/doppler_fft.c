/*
 * doppler_fft.c — objective Doppler-quality probe (not a pass/fail test; prints a spectrum report).
 *
 * Renders a sine through the engine's Doppler path with the source approaching at a CONSTANT radial
 * velocity, committing the position per "video frame" (configurable blocks/commit) the way a real
 * client does. A clean constant-velocity Doppler is a single pitch-shifted tone, so any chop / glide
 * corners / interpolation error shows up as sidebands. We FFT the (settled) output and report the
 * shifted fundamental, the spurious-free dynamic range, and the total spurious power OUTSIDE a guard
 * band around the fundamental (the slow distance-attenuation AM lives inside that guard and is not a
 * Doppler artifact). Also lists the top spurious peaks + their offset from the fundamental, so we can
 * see whether they sit at the commit rate, the block rate, or harmonics.
 *
 *   doppler_fft [f_in_hz=1000] [vel_mps=8] [blocks_per_commit=3]
 *   doppler_fft --wobble [f_in_hz=1000] [block=256] [fps=60]   pitch error under real commit and pull timing
 *   doppler_fft --matrix [f_in_hz=1000]                        the same, over block x pull x frame rate x timing
 *   doppler_fft --stamped [quick]                              the engine's stamp against the client's frame time
 *                                                              over those cells and more, and the count of
 *                                                              client-clock restarts (exit 1 unless it is 0)
 */
#include "core/rt.h"
#include "core/layout.h"
#include "dsp/fft.h"
#include "dr_wav.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define SR     48000u
#define N      256u
#define FFTN   32768          /* power of two; ~0.68 s window, ~1.46 Hz/bin */
#define WARMUP 8192           /* discard while the 2-pole delay settles */

static float bus[BWA_DEFAULT_GRID * N];

static int write_sine(const char* path, double freq, uint32_t frames) {
    drwav_data_format fmt = { drwav_container_riff, DR_WAVE_FORMAT_IEEE_FLOAT, 1, SR, 32 };
    drwav wav;
    if (!drwav_init_file_write(&wav, path, &fmt, NULL)) return 0;
    float* buf = (float*)malloc((size_t)frames * sizeof(float));
    if (!buf) { drwav_uninit(&wav); return 0; }
    for (uint32_t i = 0; i < frames; ++i) buf[i] = (float)sin(2.0 * M_PI * freq * i / SR);
    drwav_uint64 w = drwav_write_pcm_frames(&wav, frames, buf);
    free(buf); drwav_uninit(&wav);
    return w == frames;
}

/* ---- --wobble / --matrix: what commit timing costs in pitch --------------------------------------
 *
 * The FFT report above commits on an even schedule locked to the blocks, which is the one schedule
 * a real client never keeps. These modes fly the playground's fly-by (x from -7 m to 7 m and back in
 * 3.6 s, 0.8 m in front of the listener, about 7.8 m/s) with a SIMULATED WALL CLOCK: the client's
 * frames fall at wall times of their own, the device pulls blocks at wall times of its own, and a
 * commit reaches the core in the first block rendered after it was made, stamped with the wall time
 * it was made at (rt_commit_stamped). The output's instantaneous frequency is measured by complex
 * demodulation at the carrier (a short-frame spectrum cannot see slow FM) and scored in cents
 * against the exact trajectory's delay through the engine's own smoother, at the lag that fits best
 * (each target runs a different, constant time behind the motion, and that lag is not wobble).
 * Each row is rendered twice: the committed staircase (rt_set_doppler_snapshots(rt, 0), the target
 * before 2026-12-07) and the timestamped snapshots.
 *
 *   doppler_fft --wobble [f_in_hz=1000] [block=256] [fps=60]   one block size and frame rate, every schedule
 *   doppler_fft --matrix [f_in_hz=1000]                        blocks x pulls x frame rates x timings
 */
#define WB_SOS      343.0
#define WB_TAU      0.032             /* rt.c's BWA_DOPPLER_TAU: the reference runs the same smoother */
#define WB_HOP      48                /* 1 ms at 48 kHz */
#define WB_MA       240               /* two 5 ms moving averages: nulls at every multiple of 200 Hz */

/* WORK and BUSY are --stamped's: what a frame does BEFORE its commit, which is where a frame's own
 * time and the time of its commit part. WORK: every 2 s one frame takes 100 ms to reach its commit,
 * and the next frame starts when it ends. BUSY: for 5 s of every 6 each frame works until 80 to 90%
 * of the way to the next one, and for the sixth second the frames reach the commit at once. */
typedef enum { WT_EVEN, WT_JIT, WT_DROP, WT_HITCH, WT_STOP, WT_WORK, WT_BUSY, WT_N } WbTiming;
#define WT_MATRIX_N WT_WORK           /* --matrix keeps its five timings (540 cells) */
static const char* const WT_NAME[WT_N] = { "even", "jitter+5% doubled", "1 doubled frame/s", "100 ms hitch/2 s", "1 s stop",
                                           "100 ms of work/2 s", "busy 5 s, quick 1 s" };
typedef enum { WC_ONE, WC_TWO, WC_VAR, WC_SPLIT } WbCommits;     /* SPLIT: the source, then the listener 3 ms later */
typedef enum { WM_FLYBY, WM_RIGID } WbMotion;                    /* RIGID: source and listener move together, 10 m/s */
typedef enum { WS_WALL, WS_NONE, WS_CLIENT } WbStamps;           /* NONE: rt_commit, as the manual sink; CLIENT: the frame's own
                                                                  * time on the client's clock (rt_commit_client) */

typedef struct {
    uint32_t nb, dev;           /* block; device pull in frames (0 = each block on time) */
    double fps; WbTiming timing; WbCommits commits; WbMotion motion; WbStamps stamps;
    double stamp_jit;           /* s: the commit is made a uniform 0..x after the frame it animated */
    int toggle;                 /* Doppler is switched on at t = 5 s, in mid-flight */
    int every_block;            /* one commit per block, on the block */
    double first_late;          /* s: the FIRST frame's commit trails its frame by this (a client's first frame is its
                                 * slowest, and a harness that starts on time cannot see a start-up rule) */
    double stop_len;            /* s: how long WT_STOP stops committing (0 = 1 s) */
    double step_at, step;       /* s: from frame time step_at on, the CLIENT's clock reads `step` more (a clock that stepped) */
    double rate;                /* the CLIENT's clock runs at this rate (0 = 1: real time) */
    double seconds, f_in;
} WbCase;

static double wb_x(double t) { double u = fmod(t, 3.6) / 3.6; return u < 0.5 ? -7.0 + 28.0 * u : 7.0 - 28.0 * (u - 0.5); }
static void wb_traj(const WbCase* w, double t, const float ref[3], float src[3], float lis[3]) {
    if (w->motion == WM_FLYBY) {
        src[0] = ref[0] + (float)wb_x(t); src[1] = ref[1]; src[2] = ref[2] + 0.8f;
        lis[0] = ref[0]; lis[1] = ref[1]; lis[2] = ref[2];
    } else {
        const float x = (float)(10.0 * t);
        src[0] = ref[0] + x; src[1] = ref[1]; src[2] = ref[2] + 2.f;
        lis[0] = ref[0] + x; lis[1] = ref[1]; lis[2] = ref[2];
    }
}
static double wb_delay(const float a[3], const float b[3]) {
    const double x = (double)a[0] - b[0], y = (double)a[1] - b[1], z = (double)a[2] - b[2];
    return sqrt(x*x + y*y + z*z) / WB_SOS * SR;
}
static uint32_t wb_lcg;
static double wb_rnd(void) { wb_lcg = wb_lcg * 1664525u + 1013904223u; return wb_lcg / 4294967296.0; }

/* chirp: a stop is a jump when the commits come back, and its measure is the read delay's own
 * slope there (the largest over one block within 0.6 s of the resume, in cents). The demodulator
 * cannot give it: its low-pass has a null 200 Hz off the carrier, which is where such a jump goes. */
typedef struct { float* f; double* ref; int nf; double lag_frames, chirp; uint32_t starves, restarts; } WbOut;

/* one commit, stamped the way the case says. `stamp` is in seconds on the case's clock. */
static void wb_commit(RtCore* rt, const WbCase* w, double stamp, uint32_t extra_ns) {
    const double epoch = 100.0;                              /* the stamp clock's zero is nobody's business */
    if (w->stamps == WS_NONE) rt_commit(rt);
    else if (w->stamps == WS_CLIENT) rt_commit_client(rt, ((uint64_t)1 << 62) + (uint64_t)llround(stamp * 1e9) + extra_ns, 3u);
    else rt_commit_stamped(rt, (uint64_t)((stamp + epoch) * 1e9) + extra_ns);
}

/* Renders the case and returns the output's instantaneous frequency (f, one value per WB_HOP) and
 * the reference playback rate on the same grid (ref). Caller frees both. */
/* Sized for the largest block any case renders, and wb_render refuses a larger one. It was sized
 * for 1024 while --stamped's pause rows render 2048: the overflow landed on padding under MSVC and
 * on the st_* counters under clang, so the macOS run printed bus samples as cell counts and failed. */
#define WB_MAX_NB 2048
static float wb_bus[BWA_DEFAULT_GRID * WB_MAX_NB];
static int wb_render(const WbCase* w, int snapshots, WbOut* o) {
    if (w->nb == 0 || w->nb > WB_MAX_NB) { printf("wb_render: block %u is outside 1..%d\n", (unsigned)w->nb, WB_MAX_NB); return 0; }
    static Layout L; layout_default(&L);
    RtCore* rt = rt_create(8, 4, SR, BWA_DEFAULT_GRID);
    if (!rt) return 0;
    rt_set_layout(rt, &L);
    rt_set_limiter(rt, 0);
    rt_set_doppler_snapshots(rt, snapshots);
    const char* WAV = "bwa_dop_wobble.wav";
    char err[256] = {0};
    if (!write_sine(WAV, w->f_in, SR * 4)) { rt_destroy(rt); return 0; }
    const uint32_t snd = rt_load_sound(rt, WAV, err, sizeof err);
    const uint32_t h = rt_source_create(rt);
    const float q[4] = { 0, 0, 0, 1 };
    float src[3], lis[3];
    wb_traj(w, 0.0, L.ref, src, lis);
    rt_set_listener(rt, lis, q);
    rt_source_set_pos(rt, h, src[0], src[1], src[2]);
    if (!w->toggle) rt_source_set_doppler(rt, h, true);
    rt_source_play(rt, h, snd, true);
    rt_commit(rt);

    const uint32_t nb = w->nb;
    const int total = (int)(w->seconds * SR / nb);
    const size_t ns = (size_t)total * nb;
    double* x = (double*)calloc(ns, sizeof(double));
    double* rr = (double*)malloc(ns * sizeof(double));       /* reference rate, per sample */
    bwa_timestamp ts; memset(&ts, 0, sizeof ts);
    wb_lcg = 99;
    const double k = 1.0 / (WB_TAU * SR);
    double rt_t = wb_delay(src, lis), rt_d = rt_t;
    double next_frame = 0.0, next_made = w->first_late, d_prev = 0.0; long fc = 0; int evb = -1;
    o->chirp = 0.0;
    double pend_wall = -1.0, pend_stamp = 0.0; float pend_lis[3] = { 0, 0, 0 };
    int work_pending = 0;
    for (int b = 0; b < total; ++b) {
        const double dsp = (double)b * nb;
        const double wall = (w->dev && w->stamps != WS_NONE) ? floor(dsp / w->dev) * w->dev / SR : dsp / SR;
        for (;;) {
            if (pend_wall >= 0.0 && pend_wall <= wall && (pend_wall <= next_made || next_made > wall)) {
                rt_set_listener(rt, pend_lis, q);
                wb_commit(rt, w, pend_stamp, 0u);
                pend_wall = -1.0; continue;
            }
            /* a frame animates for its own time and commits when its work is done (next_made, up
             * to stamp_jit later): the commit's stamp and its drain both follow the commit */
            if (w->every_block ? evb == b : next_made > wall) break;
            if (w->every_block) { evb = b; next_frame = next_made = wall; }
            const double ft = next_frame;
            wb_traj(w, ft, L.ref, src, lis);
            const double made = next_made;
            const double stamp = w->stamps == WS_CLIENT ? ft * (w->rate > 0.0 ? w->rate : 1.0) + (w->step_at > 0.0 && ft >= w->step_at ? w->step : 0.0) : made;
            rt_source_set_pos(rt, h, src[0], src[1], src[2]);
            if (w->commits == WC_SPLIT) {
                wb_commit(rt, w, stamp, 0u);
                pend_wall = made + 0.003; pend_stamp = stamp + 0.003; memcpy(pend_lis, lis, sizeof pend_lis);
            } else {
                rt_set_listener(rt, lis, q);
                const int nc = w->commits == WC_TWO ? 2 : w->commits == WC_VAR ? 1 + (int)(wb_rnd() * 3.0) : 1;
                for (int c2 = 0; c2 < nc; ++c2) wb_commit(rt, w, stamp, (uint32_t)c2 * 20000u);
            }
            double step = 1.0 / w->fps; ++fc;
            if (w->timing == WT_JIT) { const double r1 = wb_rnd(), r2 = wb_rnd(); step = (r1 < 0.05 ? 2.0 / w->fps : 1.0 / w->fps) + (r2 - 0.5) * 0.006; }
            if (w->timing == WT_DROP  && fc % (long)w->fps == 0) step = 2.0 / w->fps;
            if (w->timing == WT_HITCH && fc % (2 * (long)w->fps) == 0) step = 0.1;
            if (w->timing == WT_STOP  && next_frame < 8.0 && next_frame + step >= 8.0) step = w->stop_len > 0.0 ? w->stop_len : 1.0;
            next_frame += step;
            if (work_pending) { next_frame = ft + 0.1; work_pending = 0; }     /* the frame after the slow one starts when it ends */
            next_made = next_frame + (w->stamp_jit > 0.0 ? wb_rnd() * w->stamp_jit : 0.0);
            if (w->timing == WT_WORK && fc % (2 * (long)w->fps) == 0) { next_made = next_frame + 0.1; work_pending = 1; }
            if (w->timing == WT_BUSY && fmod(next_frame, 6.0) < 5.0) next_made = next_frame + (0.8 + 0.1 * wb_rnd()) / w->fps;
        }
        if (w->toggle && b == (int)(5.0 * SR / nb)) rt_source_set_doppler(rt, h, true);   /* rides the next commit's drain */
        rt_render(rt, wb_bus, nb, &ts);
        {
            const double d = rt_doppler_delay(rt, h);
            if (w->timing == WT_STOP && dsp / SR > 8.9 && dsp / SR < 9.6) {
                const double c = fabs(1200.0 * log2(1.0 - (d - d_prev) / nb));
                if (c > o->chirp) o->chirp = c;
            }
            d_prev = d;
        }
        for (uint32_t i = 0; i < nb; ++i) {
            double s = 0; for (int ch = 0; ch < BWA_DEFAULT_GRID; ++ch) s += wb_bus[(size_t)ch * nb + i];
            x[(size_t)b * nb + i] = s;
            float rs[3], rl[3]; wb_traj(w, (dsp + i) / SR, L.ref, rs, rl);
            const double tgt = wb_delay(rs, rl), d0 = rt_d;
            rt_t += (tgt - rt_t) * k; rt_d += (rt_t - rt_d) * k;
            rr[(size_t)b * nb + i] = 1.0 - (rt_d - d0);
        }
    }
    o->lag_frames = rt_doppler_playout_lag(rt, &o->starves);
    o->restarts = rt_doppler_restarts(rt);
    rt_source_destroy(rt, h); rt_commit(rt);
    rt_destroy(rt); remove(WAV);

    /* complex demodulation: mix down by the carrier, low-pass, phase step per hop. The reference
     * rate takes the same two moving averages. */
    double* zr = (double*)malloc(ns * sizeof(double)); double* zi = (double*)malloc(ns * sizeof(double));
    double* tr = (double*)malloc(ns * sizeof(double)); double* ti = (double*)malloc(ns * sizeof(double));
    for (size_t i = 0; i < ns; ++i) {
        const double a = 2.0 * M_PI * w->f_in * (double)i / SR;
        zr[i] = x[i] * cos(a); zi[i] = -x[i] * sin(a);
    }
    for (int pass = 0; pass < 2; ++pass) {
        double ar = 0, ai = 0, aq = 0;
        for (size_t i = 0; i < ns; ++i) {
            ar += zr[i]; ai += zi[i]; aq += rr[i];
            if (i >= WB_MA) { ar -= zr[i - WB_MA]; ai -= zi[i - WB_MA]; aq -= rr[i - WB_MA]; }
            tr[i] = ar / WB_MA; ti[i] = ai / WB_MA; x[i] = aq / WB_MA;
        }
        memcpy(zr, tr, ns * sizeof(double)); memcpy(zi, ti, ns * sizeof(double)); memcpy(rr, x, ns * sizeof(double));
    }
    const int nf = (int)(ns / WB_HOP) - 1;
    o->f = (float*)malloc((size_t)nf * sizeof(float));
    o->ref = (double*)malloc((size_t)nf * sizeof(double));
    for (int kf = 0; kf < nf; ++kf) {
        const size_t a = (size_t)kf * WB_HOP, b2 = a + WB_HOP;
        const double re = zr[b2] * zr[a] + zi[b2] * zi[a], im = zi[b2] * zr[a] - zr[b2] * zi[a];
        o->f[kf] = (float)(w->f_in + atan2(im, re) * SR / (2.0 * M_PI * WB_HOP));
        /* the phase step over a hop is the mean rate over it: average the reference the same way */
        double m = 0; for (size_t i = a + 1; i <= b2; ++i) m += rr[i];
        o->ref[kf] = m / WB_HOP;
    }
    o->nf = nf;
    free(x); free(rr); free(zr); free(zi); free(tr); free(ti);
    return 1;
}

/* cents against the reference `lag` ms late: [0] steady rms [1] steady worst [2] run rms [3] run worst.
 * steady = 2.5 m < |x| < 6 m of each pass, away from the closest approach and the turnarounds. */
static void wb_score_lag(const WbCase* w, const WbOut* o, double lag, double out[4]) {
    double sq_s = 0, mx_s = 0, sq_a = 0, mx_a = 0; long n_s = 0, n_a = 0;
    const int li = (int)floor(lag); const double lf = lag - li;
    for (int kf = w->toggle ? 5020 : 2000; kf < o->nf; ++kf) {         /* skip the start (and the enable's own re-seat) */
        if (w->timing == WT_STOP && kf >= 8900 && kf < 9700) continue;   /* the resume's jump: WbOut.chirp has it */
        const double rr = o->ref[kf - li] * (1.0 - lf) + o->ref[kf - li - 1] * lf;
        const double c = 1200.0 * log2((double)o->f[kf] / (w->f_in * rr));
        const double ax = w->motion == WM_FLYBY ? fabs(wb_x((kf - lag) * 0.001)) : 3.0;
        sq_a += c * c; ++n_a; if (fabs(c) > mx_a) mx_a = fabs(c);
        if (ax > 2.5 && ax < 6.0) { sq_s += c * c; ++n_s; if (fabs(c) > mx_s) mx_s = fabs(c); }
    }
    out[0] = n_s ? sqrt(sq_s / (double)n_s) : 0.0; out[1] = mx_s; out[2] = sqrt(sq_a / (double)n_a); out[3] = mx_a;
}
static double wb_score(const WbCase* w, const WbOut* o, double out[4]) {
    double best = 0, bv = 1e300, tmp[4];
    for (int lag = 0; lag <= 300; ++lag) { wb_score_lag(w, o, lag, tmp); if (tmp[2] < bv) { bv = tmp[2]; best = lag; } }
    const double c0 = best;
    for (double l = c0 - 1.0; l <= c0 + 1.0; l += 0.125) { if (l < 0) continue; wb_score_lag(w, o, l, tmp); if (tmp[2] < bv) { bv = tmp[2]; best = l; } }
    wb_score_lag(w, o, best, out);
    return best;
}

static int wb_cells = 0, wb_lose = 0;
static double wb_sum[WT_N][2][2]; static double wb_max[WT_N][2][2]; static int wb_cnt[WT_N];
/* One row: the case under both targets. Returns 0 on a render failure. */
static int wb_row(const char* label, WbCase w) {
    double sc[2][4], lag[2]; WbOut o[2];
    for (int sn = 0; sn < 2; ++sn) {
        if (!wb_render(&w, sn, &o[sn])) { printf("FAIL wobble render\n"); return 0; }
        lag[sn] = wb_score(&w, &o[sn], sc[sn]);
        free(o[sn].f); free(o[sn].ref);
    }
    /* "worse beyond noise": 10% and 0.05 cents, on either rms */
    const int lose = sc[1][0] > sc[0][0] * 1.1 + 0.05 || sc[1][2] > sc[0][2] * 1.1 + 0.05;
    ++wb_cells; wb_lose += lose;
    for (int sn = 0; sn < 2; ++sn) for (int m = 0; m < 2; ++m) {
        wb_sum[w.timing][sn][m] += sc[sn][m * 2];
        if (sc[sn][m * 2] > wb_max[w.timing][sn][m]) wb_max[w.timing][sn][m] = sc[sn][m * 2];
    }
    wb_cnt[w.timing]++;
    char pull[24]; if (w.dev) snprintf(pull, sizeof pull, "pull %u", w.dev); else snprintf(pull, sizeof pull, "on time");
    printf("  %-22s %4u %-9s %3.0f fps %-18s | %5.2f /%5.1f  %5.2f /%6.1f  %5.1f | %5.2f /%5.1f  %5.2f /%6.1f  %5.1f  %5.1f %3u %s\n",
           label, w.nb, pull, w.fps, WT_NAME[w.timing],
           sc[0][0], sc[0][1], sc[0][2], sc[0][3], lag[0], sc[1][0], sc[1][1], sc[1][2], sc[1][3], lag[1],
           o[1].lag_frames / SR * 1e3, o[1].starves, lose ? "LOSE" : "");
    if (w.timing == WT_STOP) printf("  %-22s the jump when the commits resume, largest shift over one block: %.0f -> %.0f cents\n", "", o[0].chirp, o[1].chirp);
    fflush(stdout);
    return 1;
}
static void wb_header(void) {
    printf("  cents, rms / worst, against the exact trajectory at the best-fit lag (ms). steady = 2.5 m < |x| < 6 m of each pass.\n"
           "  playout = the snapshot clock's delay at the end (ms); out = times it ran out of snapshots.\n\n"
           "  %-22s %-37s | %-34s | %-34s\n", "", "", "committed staircase", "timestamped snapshots");
    printf("  %-22s %-37s | %-13s %-14s %-5s | %-13s %-14s %-5s  playout out\n", "case", "block, pull, client",
           "steady", "run", "lag", "steady", "run", "lag");
}
static WbCase wb_base(double f_in, uint32_t nb, double fps) {
    WbCase w; memset(&w, 0, sizeof w); w.nb = nb; w.fps = fps; w.seconds = 20.0; w.f_in = f_in; return w;
}

static int wobble_main(int argc, char** argv) {
    const double f_in = argc > 2 ? atof(argv[2]) : 1000.0;
    const uint32_t nb = argc > 3 ? (uint32_t)atoi(argv[3]) : N;
    const double fps  = argc > 4 ? atof(argv[4]) : 60.0;
    if (nb < 32 || nb > 1024 || fps < 10.0) { printf("block 32..1024, fps >= 10\n"); return 1; }
    printf("Doppler pitch error on the fly-by, %.0f Hz carrier\n", f_in);
    wb_header();
    WbCase w;
    const uint32_t pulls[5] = { 0, 480, 2 * nb, 2048, 4096 };
    for (int t = 0; t < WT_MATRIX_N; ++t)
        for (int p = 0; p < 5; ++p) {
            if (pulls[p] && pulls[p] < nb) continue;
            w = wb_base(f_in, nb, fps); w.timing = (WbTiming)t; w.dev = pulls[p];
            if (!wb_row("fly-by", w)) return 1;
        }
    w = wb_base(f_in, nb, fps); w.commits = WC_TWO;                    if (!wb_row("2 commits per frame", w)) return 1;
    w = wb_base(f_in, nb, fps); w.commits = WC_VAR;                    if (!wb_row("1..3 commits per frame", w)) return 1;
    w = wb_base(f_in, nb, fps); w.commits = WC_VAR; w.dev = 480; w.timing = WT_JIT; if (!wb_row("1..3 commits per frame", w)) return 1;
    /* more commits inside the playout delay than the snapshot ring holds, whatever fps was asked for */
    w = wb_base(f_in, nb, 240.0); w.timing = WT_HITCH;                 if (!wb_row("fast client", w)) return 1;
    w = wb_base(f_in, nb, 500.0); w.timing = WT_HITCH;                 if (!wb_row("fast client", w)) return 1;
    w = wb_base(f_in, nb, fps); w.stamp_jit = 0.002;                   if (!wb_row("commit 0..2 ms late", w)) return 1;
    w = wb_base(f_in, nb, fps); w.stamp_jit = 0.005;                   if (!wb_row("commit 0..5 ms late", w)) return 1;
    w = wb_base(f_in, nb, fps); w.stamp_jit = 0.005; w.stamps = WS_CLIENT; if (!wb_row("same, client's stamp", w)) return 1;
    w = wb_base(f_in, nb, fps); w.stamps = WS_NONE;                    if (!wb_row("no stamp (manual sink)", w)) return 1;
    w = wb_base(f_in, nb, fps); w.stamps = WS_NONE; w.timing = WT_HITCH; if (!wb_row("no stamp (manual sink)", w)) return 1;
    w = wb_base(f_in, nb, fps); w.stamps = WS_NONE; w.every_block = 1; if (!wb_row("no stamp, every block", w)) return 1;
    w = wb_base(f_in, nb, fps); w.toggle = 1;                          if (!wb_row("Doppler on at 5 s", w)) return 1;
    w = wb_base(f_in, nb, fps); w.toggle = 1; w.dev = 480; w.timing = WT_JIT; if (!wb_row("Doppler on at 5 s", w)) return 1;
    w = wb_base(f_in, nb, fps); w.motion = WM_RIGID;                   if (!wb_row("rigid with listener", w)) return 1;
    w = wb_base(f_in, nb, fps); w.motion = WM_RIGID; w.dev = 480; w.timing = WT_JIT; if (!wb_row("rigid with listener", w)) return 1;
    w = wb_base(f_in, nb, fps); w.motion = WM_RIGID; w.commits = WC_TWO; if (!wb_row("rigid, 2 commits", w)) return 1;
    w = wb_base(f_in, nb, fps); w.motion = WM_RIGID; w.commits = WC_SPLIT; if (!wb_row("rigid, listener 3 ms on", w)) return 1;
    w = wb_base(f_in, nb, fps); w.motion = WM_RIGID; w.stamps = WS_NONE; if (!wb_row("rigid, no stamp", w)) return 1;
    printf("\n  %d rows, %d where the snapshots are worse beyond noise (10%% + 0.05 cents on either rms)\n", wb_cells, wb_lose);
    return 0;
}

static int matrix_main(int argc, char** argv) {
    const double f_in = argc > 2 ? atof(argv[2]) : 1000.0;
    static const uint32_t NB[] = { 128, 256, 512, 1024 };
    static const double FPS[] = { 30, 60, 72, 90, 120, 144 };
    printf("Doppler pitch error on the fly-by, %.0f Hz carrier: block x pull x frame rate x frame timing\n", f_in);
    wb_header();
    for (int t = 0; t < WT_MATRIX_N; ++t)
        for (int i = 0; i < 4; ++i) {
            const uint32_t pulls[5] = { 0, 480, 2 * NB[i], 2048, 4096 };
            for (int p = 0; p < 5; ++p)
                for (int f = 0; f < 6; ++f) {
                    if (pulls[p] && pulls[p] < NB[i]) continue;
                    WbCase w = wb_base(f_in, NB[i], FPS[f]); w.seconds = 12.0; w.timing = (WbTiming)t; w.dev = pulls[p];
                    if (!wb_row("fly-by", w)) return 1;
                }
        }
    printf("\n  per frame timing, mean and largest rms over its cells (staircase -> snapshots):\n");
    for (int t = 0; t < WT_MATRIX_N; ++t)
        printf("    %-18s %3d cells  steady %5.2f -> %5.2f (max %5.2f -> %5.2f)   run %5.2f -> %5.2f (max %5.2f -> %5.2f)\n",
               WT_NAME[t], wb_cnt[t], wb_sum[t][0][0] / wb_cnt[t], wb_sum[t][1][0] / wb_cnt[t], wb_max[t][0][0], wb_max[t][1][0],
               wb_sum[t][0][1] / wb_cnt[t], wb_sum[t][1][1] / wb_cnt[t], wb_max[t][0][1], wb_max[t][1][1]);
    printf("\n  %d cells, %d where the snapshots are worse beyond noise (10%% + 0.05 cents on either rms)\n", wb_cells, wb_lose);
    return 0;
}

/* ---- --stamped: the client's own frame time against the engine's stamp, and the restart count ----
 *
 * Every cell is rendered twice with the snapshots on: stamped by the engine when the commit is made
 * (WS_WALL: bwa_commit on a device), and stamped with the frame's own time on a client clock
 * (WS_CLIENT: bwa_commit_stamped). No clock in here ever steps, so the client-clock rules of
 * rt.c's dopc_commit must never fire: `rst` is how many times they restarted the playout, and the
 * run fails unless every cell reads 0. The cells are --matrix's (block x pull x frame rate x frame
 * timing) with each commit made 0 to 5 ms after its frame, plus the two timings that part a
 * frame's time from its commit's, plus SLOW BEATS: a frame period a frame or two off a whole
 * number of blocks or pulls (or the other way around), so the lateness climbs for seconds and then
 * wraps down by the whole quantum, which is the one way a true clock undercuts its own window.
 *
 *   doppler_fft --stamped          about 1400 cells
 *   doppler_fft --stamped quick    one block size, two frame rates, and the slow beats */
#define ST_LOSS_CENTS 0.25   /* a cell where the frame's time scores this much worse than the engine's stamp (cents rms, steady) fails the run */
static int st_cells = 0, st_lose = 0, st_loss = 0, st_rst_cells = 0, st_lag_worse = 0; static uint32_t st_rst = 0;
static int st_row(const char* label, WbCase w) {
    double sc[2][4], lag[2]; WbOut o[2];
    for (int cl = 0; cl < 2; ++cl) {
        w.stamps = cl ? WS_CLIENT : WS_WALL;
        if (!wb_render(&w, 1, &o[cl])) { printf("FAIL stamped render\n"); return 0; }
        lag[cl] = wb_score(&w, &o[cl], sc[cl]);
        free(o[cl].f); free(o[cl].ref);
    }
    const int lose = sc[1][0] > sc[0][0] * 1.1 + 0.05 || sc[1][2] > sc[0][2] * 1.1 + 0.05;
    const int loss = sc[1][0] > sc[0][0] + ST_LOSS_CENTS;     /* steady only: the run holds each client's own start-up */
    st_loss += loss;
    const int lagw = o[1].lag_frames > o[0].lag_frames + 0.005 * SR;
    ++st_cells; st_lose += lose; st_lag_worse += lagw; st_rst += o[1].restarts; st_rst_cells += o[1].restarts ? 1 : 0;
    char pull[24]; if (w.dev) snprintf(pull, sizeof pull, "pull %u", w.dev); else snprintf(pull, sizeof pull, "on time");
    printf("  %-10s %4u %-9s %7.3f fps %-19s late %1.0f | %5.2f /%5.1f  %5.2f /%6.1f  %5.1f %5.1f | %5.2f /%5.1f  %5.2f /%6.1f  %5.1f %5.1f %3u  %3u %s%s%s\n",
           label, w.nb, pull, w.fps, WT_NAME[w.timing], w.stamp_jit * 1e3,
           sc[0][0], sc[0][1], sc[0][2], sc[0][3], lag[0], o[0].lag_frames / SR * 1e3,
           sc[1][0], sc[1][1], sc[1][2], sc[1][3], lag[1], o[1].lag_frames / SR * 1e3, o[1].starves, o[1].restarts,
           loss ? "LOSS " : lose ? "LOSE " : "", lagw ? "LAG " : "", o[1].restarts ? "RESTART" : "");
    fflush(stdout);
    return 1;
}
static int stamped_main(int argc, char** argv) {
    const double f_in = 1000.0;
    const int quick = argc > 2 && strcmp(argv[2], "quick") == 0;
    static const uint32_t NB[] = { 128, 256, 512, 1024 };
    static const double FPS[] = { 30, 60, 72, 90, 120, 144 };
    printf("Doppler pitch error on the fly-by, snapshots on: the engine's stamp (when the commit was made) against the client's (the frame's own time)\n"
           "  cents rms / worst, steady then run; best-fit lag (ms); playout delay at the end (ms). out = times the playout ran out; rst = client-clock restarts\n\n"
           "  %-73s | %-41s | %-41s out  rst\n", "block, pull, client, ms a commit may trail its frame", "engine's stamp", "client's stamp");
    for (int t = 0; t < WT_N; ++t)
        for (int i = quick ? 1 : 0; i < (quick ? 2 : 4); ++i) {
            const uint32_t pulls[5] = { 0, 480, 2 * NB[i], 2048, 4096 };
            for (int p = 0; p < 5; ++p)
                for (int f = quick ? 1 : 0; f < (quick ? 3 : 6); ++f) {
                    if (pulls[p] && pulls[p] < NB[i]) continue;
                    for (int j = 0; j < 2; ++j) {
                        if (t == WT_BUSY && j) continue;                 /* BUSY sets each commit's lateness itself */
                        WbCase w = wb_base(f_in, NB[i], FPS[f]); w.seconds = 12.0; w.timing = (WbTiming)t; w.dev = pulls[p];
                        w.stamp_jit = j ? 0.005 : 0.0;
                        /* The first frame is late in the jittered cells only. In an even cell it would be
                         * the one late commit the client ever makes, and the delay it leaves for 4 s (then
                         * the 10 ms/s it comes down at) is that client's own start-up cost with either
                         * rule set, which the loss count below would book against the frame's time. */
                        w.first_late = j ? (double)((st_cells * 7 + 3) % 10) * 0.09 / w.fps : 0.0;   /* 0 to 0.81 of a frame, by cell */
                        if (!st_row("fly-by", w)) return 1;
                    }
                }
        }
    /* slow beats: the frame period is `off` frames away from `per` frames, and the lateness walks by
     * that much a frame until it wraps. Both directions; the one that climbs and wraps DOWN is the
     * one that undercuts the window. 30 s, so each sees its wrap several times. */
    static const struct { uint32_t nb, dev; double per, off; } SB[] = {
        { 256,  480,  960.0, 1.2 }, { 256,  480,  960.0, -1.2 },    /* 50 Hz frames on a 10 ms device period */
        { 256,  480,  480.0, 0.6 }, { 256,  480,  480.0, -0.6 },    /* 100 Hz */
        { 128,  480,  480.0, 0.6 }, { 128,  480,  480.0, -0.6 },
        { 256,  480,  800.0, 0.4 }, { 256,  480,  800.0, -0.4 },    /* 60 Hz: three phases 3.3 ms apart */
        { 1024, 0,   1024.0, 1.3 }, { 1024, 0,   1024.0, -1.3 },    /* a frame per block */
        { 1024, 0,   2048.0, 2.6 }, { 1024, 0,   2048.0, -2.6 },
        { 256,  0,    256.0, 0.3 }, { 256,  0,    256.0, -0.3 },
        { 256,  0,    768.0, 1.0 }, { 256,  0,    768.0, -1.0 },    /* 62.5 Hz on 256-frame blocks */
        { 512,  2048, 2048.0, 2.6 }, { 512,  2048, 2048.0, -2.6 },
        { 256,  4096, 4096.0, 5.0 }, { 256,  4096, 4096.0, -5.0 },  /* a frame per 85 ms pull */
        { 256,  4096, 1024.0, 1.3 }, { 256,  4096, 1024.0, -1.3 },  /* four frames per pull */
    };
    for (size_t i = 0; i < sizeof SB / sizeof SB[0]; ++i)
        for (int j = 0; j < 2; ++j) {
            WbCase w = wb_base(f_in, SB[i].nb, (double)SR / (SB[i].per + SB[i].off)); w.seconds = 30.0; w.dev = SB[i].dev;
            w.stamp_jit = j ? 0.001 : 0.0;
            if (!st_row("slow beat", w)) return 1;
        }
    /* Clients that stop committing for as long as the window (4 s) and come back, and clients slower
     * than the cap (5 commits a second): both true clocks. The pause leaves the window empty, so the
     * first lateness back stands alone as it does after a restart. */
    static const struct { uint32_t nb, dev; double fps, stop; } PZ[] = {
        { 512, 0, 60.0, 4.0 }, { 512, 0, 60.0, 4.3 }, { 256, 2048, 60.0, 4.0 }, { 256, 2048, 60.0, 3.7 }, { 2048, 0, 120.0, 4.0 },
        { 256, 0, 60.0, 6.0 }, { 256, 4096, 90.0, 4.1 }, { 256, 0, 5.0, 0.0 }, { 256, 480, 5.3, 0.0 }, { 512, 2048, 4.7, 0.0 },
    };
    for (size_t i = 0; i < sizeof PZ / sizeof PZ[0]; ++i)
        for (int j = 0; j < 2; ++j) {
            WbCase w = wb_base(f_in, PZ[i].nb, PZ[i].fps); w.dev = PZ[i].dev; w.stamp_jit = j ? 0.004 : 0.0;
            w.first_late = 0.5 / w.fps;
            if (PZ[i].stop > 0.0) { w.timing = WT_STOP; w.stop_len = PZ[i].stop; w.seconds = 20.0; } else w.seconds = 60.0;
            if (!st_row(PZ[i].stop > 0.0 ? "pause" : "slow", w)) return 1;
        }
    printf("\n  %d cells. Client-clock restarts: %u in %d cells (must be 0: no clock steps here).\n"
           "  %d cells where the client's stamp is worse beyond noise (10%% + 0.05 cents on either rms); %d where its playout delay ends 5 ms longer.\n",
           st_cells, st_rst, st_rst_cells, st_lose, st_lag_worse);
    printf("  %d cells where it is worse by more than %.2f cents rms (must be 0).\n", st_loss, ST_LOSS_CENTS);
    return st_rst || st_loss ? 1 : 0;
}

/* --steps: a client clock that steps forward once, in front of device pulls of three depths. The
 * step table in bw_audio.h is measured on 256-frame blocks pulled on time (test_commit_stamped
 * --steps); this is the same event behind a deep pull, where the playout delay holds the pull and
 * both the threshold and the price of a restart (speed x delay) grow with it. */
static int steps_main(void) {
    static const uint32_t DEV[] = { 0, 2048, 4096 };
    static const double ST[] = { 0.0, 0.020, 0.030, 0.045, 0.060, 0.075, 0.090, 0.120, 0.160 };
    printf("a client clock that steps FORWARD once near 8 s, at 12 phases of the pull: 256-frame blocks, 60 fps, the fly-by\n"
           "  pull    step   restarted in   delay 2 s later (ms), least to most\n");
    for (size_t d = 0; d < sizeof DEV / sizeof DEV[0]; ++d)
        for (size_t i = 0; i < sizeof ST / sizeof ST[0]; ++i) {
            int nr = 0; double lo = 1e9, hi = 0.0;
            for (int ph = 0; ph < 12; ++ph) {
                WbCase w = wb_base(1000.0, 256, 60.0); w.seconds = 10.0 + ph * 0.0171; w.dev = DEV[d]; w.stamps = WS_CLIENT;
                w.first_late = 0.3 / w.fps; w.step_at = ST[i] > 0.0 ? 8.0 + ph * 0.0171 : 0.0; w.step = ST[i];
                WbOut o;
                if (!wb_render(&w, 1, &o)) { printf("FAIL steps render\n"); return 1; }
                nr += o.restarts ? 1 : 0;
                const double lag = o.lag_frames / SR * 1e3;
                if (lag < lo) lo = lag;
                if (lag > hi) hi = lag;
                free(o.f); free(o.ref);
            }
            printf("  %4u  %4.0f ms   %2d of 12       %6.1f to %6.1f\n", DEV[d], ST[i] * 1e3, nr, lo, hi);
        }
    static const double RT[] = { 0.5, 0.9, 0.97, 0.99, 1.01, 1.03, 1.1, 2.0, 10.0 };
    printf("\na client clock at the wrong rate for 20 s: 256-frame blocks on time, 60 fps\n"
           "  rate    cents rms / worst from 2 s   delay at the end   restarts\n");
    for (size_t i = 0; i < sizeof RT / sizeof RT[0]; ++i) {
        WbCase w = wb_base(1000.0, 256, 60.0); w.seconds = 20.0; w.stamps = WS_CLIENT; w.rate = RT[i];
        WbOut o; double sc[4];
        if (!wb_render(&w, 1, &o)) { printf("FAIL steps render\n"); return 1; }
        wb_score(&w, &o, sc);
        printf("  %5.2f   %5.2f / %5.1f              %6.1f ms         %u\n", RT[i], sc[0], sc[1], o.lag_frames / SR * 1e3, o.restarts);
        free(o.f); free(o.ref);
    }
    return 0;
}

int main(int argc, char** argv) {
    if (argc > 1 && strcmp(argv[1], "--steps") == 0) return steps_main();
    if (argc > 1 && strcmp(argv[1], "--wobble") == 0) return wobble_main(argc, argv);
    if (argc > 1 && strcmp(argv[1], "--matrix") == 0) return matrix_main(argc, argv);
    if (argc > 1 && strcmp(argv[1], "--stamped") == 0) return stamped_main(argc, argv);
    double f_in = argc > 1 ? atof(argv[1]) : 1000.0;
    double vel  = argc > 2 ? atof(argv[2]) : 8.0;       /* m/s, approaching */
    int    bpc  = argc > 3 ? atoi(argv[3]) : 3;          /* blocks per position commit (~60 fps @ 256/48k) */
    if (bpc < 1) bpc = 1;

    static Layout L; layout_default(&L);
    RtCore* rt = rt_create(8, 4, SR, BWA_DEFAULT_GRID);
    if (!rt) { printf("FAIL rt_create\n"); return 1; }
    rt_set_layout(rt, &L);
    const char* WAV = "bwa_dop_sine.wav";
    if (!write_sine(WAV, f_in, SR * 4)) { printf("FAIL write sine\n"); rt_destroy(rt); return 1; }
    char err[256] = {0};
    uint32_t snd = rt_load_sound(rt, WAV, err, sizeof err);
    if (!snd) { printf("FAIL load: %s\n", err); rt_destroy(rt); remove(WAV); return 1; }
    uint32_t h = rt_source_create(rt);
    rt_source_set_doppler(rt, h, true);
    rt_source_play(rt, h, snd, true);

    double* re = (double*)calloc(FFTN, sizeof(double));
    double* im = (double*)calloc(FFTN, sizeof(double));
    float dist = 7.5f;                                   /* start far; stays inside the 8 m Doppler range */
    const double dt = (double)N / SR;
    bwa_timestamp ts; memset(&ts, 0, sizeof ts);
    int cap = 0, blk = 0, warm = 0;
    while (cap < FFTN) {
        if (blk % bpc == 0) { rt_source_set_pos(rt, h, dist, L.ref[1], 0.f); rt_commit(rt); }   /* ear plane: distance == dist */
        rt_render(rt, bus, N, &ts);
        for (uint32_t i = 0; i < N; ++i) {
            double s = 0; for (int ch = 0; ch < BWA_DEFAULT_GRID; ++ch) s += bus[(size_t)ch * N + i];
            if (warm < WARMUP) { ++warm; continue; }
            if (cap < FFTN) re[cap++] = s;               /* mono sum = source * sum(gains) */
        }
        dist -= (float)(vel * dt); if (dist < 1.0f) dist = 1.0f;
        ++blk;
    }

    /* Hann window + FFT */
    for (int i = 0; i < FFTN; ++i) { double w = 0.5 * (1.0 - cos(2.0 * M_PI * i / (FFTN - 1))); re[i] *= w; im[i] = 0.0; }
    fft(re, im, FFTN, +1);

    int half = FFTN / 2;
    double binhz = (double)SR / FFTN;
    double* mag = (double*)calloc(half, sizeof(double));
    int kpeak = 1; double mpeak = 0;
    for (int k = 1; k < half; ++k) { mag[k] = sqrt(re[k]*re[k] + im[k]*im[k]); if (mag[k] > mpeak) { mpeak = mag[k]; kpeak = k; } }
    double fpeak = kpeak * binhz;

    /* fundamental power = bins within +-3 of the peak; guard band excludes peak +- 25 Hz (peak leakage
     * + the slow distance-AM sidebands) and DC; everything else is Doppler-artifact spurious. */
    int guard = (int)(25.0 / binhz);
    double fund_pow = 0; for (int k = kpeak - 3; k <= kpeak + 3 && k < half; ++k) if (k > 0) fund_pow += mag[k]*mag[k];
    double spur_pow = 0, max_spur = 0; int kspur = 0;
    for (int k = 5; k < half; ++k) {
        if (abs(k - kpeak) <= guard) continue;
        spur_pow += mag[k]*mag[k];
        if (mag[k] > max_spur) { max_spur = mag[k]; kspur = k; }
    }
    double sfdr = 20.0 * log10(mpeak / (max_spur + 1e-300));
    double thdn = 10.0 * log10((spur_pow + 1e-300) / (fund_pow + 1e-300));

    printf("Doppler FFT probe:  f_in=%.0f Hz  vel=%.1f m/s  commit every %d blocks (~%.0f Hz)\n",
           f_in, vel, bpc, (double)SR / (bpc * N));
    printf("  fundamental: %.1f Hz (expected ~%.1f, shift %+.2f%%)   SFDR=%.1f dB   spurious(out of band)=%.1f dB\n",
           fpeak, f_in * (1.0 + vel / 343.0), 100.0 * (fpeak / f_in - 1.0), sfdr, thdn);
    printf("  top spurious peaks (dB below fundamental, offset from fundamental):\n");
    /* greedily report the 6 largest spurious peaks, suppressing +-guard around each found one */
    char* used = (char*)calloc(half, 1);
    for (int n_ = 0; n_ < 6; ++n_) {
        int kb = 0; double mb = 0;
        for (int k = 5; k < half; ++k) {
            if (abs(k - kpeak) <= guard || used[k]) continue;
            if (mag[k] > mb) { mb = mag[k]; kb = k; }
        }
        if (kb == 0) break;
        printf("      %6.1f Hz   %5.1f dB   (%+.1f Hz from fundamental)\n",
               kb * binhz, 20.0 * log10(mb / mpeak), kb * binhz - fpeak);
        for (int k = kb - guard; k <= kb + guard && k < half; ++k) if (k >= 0) used[k] = 1;
    }

    free(used); free(mag); free(re); free(im);
    rt_source_destroy(rt, h); rt_commit(rt);
    rt_destroy(rt); remove(WAV);
    return 0;
}
