/*
 * rt_feature_test.c — the spatial-feature DSP half of the old rt_test monolith, driven off the RT
 * path (single-threaded, deterministic). Where rt_core_test.c pins rt.c's machinery (rings, commit,
 * generation handles, voice lifecycle, scheduling, streaming, limiter, readbacks), this pins the
 * DSP behavior toggles layered on top: the ambisonic bed + bed renderers (rotation/orientation/
 * parametric/max-rE + band split), the panner variants (dual-band) and reflection/pathing taps,
 * source spread (lobe/MDAP/spectral) + extent + frame transport + near-spread + hole-aware
 * spread floor + metric size,
 * decorrelation, pathing transmission EQ, air absorption + Doppler + loudness comp + near-field
 * proximity + manual directivity + the engine-wide speed of sound +
 * distance→reverb send + attenuation override, tracked room EQ, pose prediction, multi-listener
 * compromise panning, image-source early reflections (box, ground plane, pressure-release
 * polarity), pitch, and the direct-binaural SH routing (BWA_PROFILE_BINAURAL's rt half).
 *
 * Routing goes through real DBAP, so the observable is "a source at speaker k's surveyed position
 * makes channel k dominate"; the shared harness (layout, probes, wav writers, taps, CHECK) is
 * rt_test_util.h. Uses its own scratch wav name so it never collides with rt_core_test's.
 */
#include "rt_test_util.h"
#include "spatial/hole.h"        /* the hole-floor section derives its expected width straight from hole.c */
#include "dsp/biquad.h"      /* the zero-band section pins the shared RBJ design's gain floor directly */
#include "tracking/pose.h"        /* the tracked-listener + prediction sections publish through the seqlock */
#include "spatial/allrad.h"       /* the imported-decoder section imports the AllRAD matrix itself */

/* ---- tracked listener alignment helpers (rt_set_tracked_align) ----------------------------------
 * The expected per-channel comp: (|spk - ref| - |spk - listener|) * rate / c, with the set's minimum
 * re-zeroed. This is the test's own restatement of listener_align_track's math, so a sign flip or a
 * dropped normalization in rt.c shows up as a mismatch rather than as "some number changed". */
static void lc_expect(const float lp[3], float* out) {
    float dmin = 0.f;
    for (int k = 0; k < CH; ++k) {
        const float* s = LD.speakers[k].pos;
        float ax = s[0]-LD.ref[0], ay = s[1]-LD.ref[1], az = s[2]-LD.ref[2];
        float bx = s[0]-lp[0],     by = s[1]-lp[1],     bz = s[2]-lp[2];
        out[k] = (sqrtf(ax*ax+ay*ay+az*az) - sqrtf(bx*bx+by*by+bz*bz)) * (float)RATE / 343.f;
        if (k == 0 || out[k] < dmin) dmin = out[k];
    }
    for (int k = 0; k < CH; ++k) out[k] -= dmin;
}
/* Sub-sample arrival time of an impulse on one channel: the energy centroid over the capture (exact
 * for the aligner's two-tap linear interpolation, which an integer argmax would round away). */
static float lc_arrival(RtCore* c, int ch, int nb) {
    bwa_timestamp ts = { 0, 0 };
    double num = 0, den = 0; long t = 0;
    for (int b = 0; b < nb; ++b) {
        rt_render(c, bus, N, &ts);
        for (int i = 0; i < N; ++i, ++t) {
            double v = bus[(size_t)ch * N + i]; v *= v;
            num += v * (double)t; den += v;
        }
    }
    return den > 0 ? (float)(num / den) : -1.f;
}
/* One measurement: a fresh one-shot impulse voice at speaker K, captured on channel K. Fresh each
 * time so the voice's gain ramp and the capture window line up identically across runs. */
static float lc_measure(RtCore* c, uint32_t snd, int K) {
    uint32_t h = rt_source_create(c);
    rt_source_play(c, h, snd, false);
    set_pos_spk(c, h, K);
    rt_commit(c);
    float t = lc_arrival(c, K, 12);
    rt_source_destroy(c, h); rt_commit(c);
    return t;
}
static void lc_settle(RtCore* c, int nb) {              /* silence: let the comp glide land + flush */
    bwa_timestamp ts = { 0, 0 };
    for (int b = 0; b < nb; ++b) rt_render(c, bus, N, &ts);
}

/* A bus tap that plants an 8 kHz tone on one channel, the way the FDN or the reflection bed puts its
 * tail on the bus: the directivity section uses it to put signal on the bus in direct-binaural mode,
 * where point voices never reach it. ud = a per-core phase counter. */
static int dir_tap_ch = 0;
static void dir_tone_tap(void* ud, float* b, uint32_t n, const float* lp, const float* lq, const float* aux) {
    uint64_t* ph = (uint64_t*)ud;
    (void)lp; (void)lq; (void)aux;
    for (uint32_t i = 0; i < n; ++i)
        b[(size_t)dir_tap_ch * n + i] += 0.1f * sinf(6.2831853f * 8000.f * (float)((*ph + i) % RATE) / (float)RATE);
    *ph += n;
}

/* A BARREL: 8 perimeter positions x 3 heights, no top or bottom cap — the CAVE array's real shape,
 * open at both poles. 24 speakers, so its RtCore is 24 channels wide, not 26. */
static void make_barrel(Layout* L) {
    memset(L, 0, sizeof *L);
    const float rad = 1.5f, ys[3] = { 0.5f, 1.5f, 2.5f };
    uint32_t k = 0;
    for (int ri = 0; ri < 3; ++ri)
        for (int a = 0; a < 8; ++a, ++k) {
            const float th = (float)a * 0.785398163f;
            L->speakers[k].pos[0] = rad * cosf(th);
            L->speakers[k].pos[1] = ys[ri];
            L->speakers[k].pos[2] = rad * sinf(th);
            L->speakers[k].gain_lin = 1.f;
        }
    L->count = k;
    layout_compute_ref(L);
    L->rolloff_r     = 0.7f;
    L->spcap_focus   = layout_derive_spcap_focus(L);
    L->spcap_density = BWA_SPCAP_DENSITY_DEFAULT;
    L->atten_ref_m   = 1.f;
    L->atten_rolloff = 1.f;
    L->atten_min_lin = 0.01f;
}

/* An N-channel bed of one sine, per-channel amplitudes amp[0..nch-1] (in the FILE's own channel order:
 * ACN for AmbiX, WXYZ.. for FuMa). The imported-decoder section drives TONES, never DC (CLAUDE.md's
 * laterality trap: a DC check proved the opposite of what was audible once). */
static int write_bed_sine_wav(const char* path, int nch, const float* amp, double freq, uint32_t frames) {
    drwav_data_format fmt = { drwav_container_riff, DR_WAVE_FORMAT_IEEE_FLOAT, (drwav_uint32)nch, RATE, 32 };
    drwav wav;
    if (!drwav_init_file_write(&wav, path, &fmt, NULL)) return 0;
    float* buf = (float*)malloc((size_t)frames * nch * sizeof(float));
    if (!buf) { drwav_uninit(&wav); return 0; }
    for (uint32_t i = 0; i < frames; ++i) {
        const float v = 0.5f * (float)sin(2.0 * 3.14159265358979 * freq * i / RATE);
        for (int k = 0; k < nch; ++k) buf[(size_t)i * nch + k] = amp[k] * v;
    }
    drwav_uint64 wrote = drwav_write_pcm_frames(&wav, frames, buf);
    free(buf); drwav_uninit(&wav);
    return wrote == frames;
}
/* Noise with every other sample tiny (about 1e-7 of the rest): a one-pole at a = 1 computed as
 * y + (s - y) rounds a tiny s after a large y to 0, so this tells an exact pass-through from one. */
static int write_spiky_noise_wav(const char* path, uint32_t frames) {
    drwav_data_format fmt = { drwav_container_riff, DR_WAVE_FORMAT_IEEE_FLOAT, 1, RATE, 32 };
    drwav wav;
    if (!drwav_init_file_write(&wav, path, &fmt, NULL)) return 0;
    float* buf = (float*)malloc((size_t)frames * sizeof(float));
    if (!buf) { drwav_uninit(&wav); return 0; }
    uint32_t r = 12345u;
    for (uint32_t i = 0; i < frames; ++i) {
        r = r * 1664525u + 1013904223u;
        const float u = (float)(r >> 8) / 16777216.f * 2.f - 1.f;
        buf[i] = (i & 1u) ? 0.5f * u : 1e-7f * u;
    }
    drwav_uint64 wrote = drwav_write_pcm_frames(&wav, frames, buf);
    free(buf); drwav_uninit(&wav);
    return wrote == frames;
}
/* imported decoder `d` (channel set `set` at `order`) routes the W channel (ACN 0) to speaker `spk`
 * only: HF, and LF when lf_spk >= 0 */
static void imp_route_w(BedDecoder* d, int set, int order, int spk, int lf_spk, float xover_hz) {
    memset(d, 0, sizeof *d);
    d->set = (uint8_t)set;
    d->order = (uint8_t)order;
    d->hf[spk][0] = 1.f;
    if (lf_spk >= 0) {                                 /* dlf = LF - HF */
        d->two_band = 1; d->xover_hz = xover_hz;
        d->dlf[lf_spk][0] += 1.f;
        d->dlf[spk][0]    -= 1.f;
    }
}

/* The AmbDec / OpenAL Soft band splitter's ANALYTIC response at f for a crossover fc (double, from
 * the transfer functions, not from rt.c's recurrence): LP = LP1^2 with LP1 = k(1 + z^-1)/(1 + c z^-1),
 * AP = (c + z^-1)/(1 + c z^-1), HP = AP - LP; c = (sin w0 - 1)/cos w0, k = (c + 1)/2. Writes |LP|^2
 * and |HP|^2. */
static void splitter_resp(double fc, double f, double* lp2, double* hp2) {
    const double PI_ = 3.14159265358979323846;
    const double w0 = 2.0 * PI_ * fc / RATE, c = (sin(w0) - 1.0) / cos(w0), k = 0.5 * (c + 1.0);
    const double w = 2.0 * PI_ * f / RATE, zr = cos(w), zi = -sin(w);      /* z^-1 */
    const double dr = 1.0 + c * zr, di = c * zi, d2 = dr * dr + di * di;
    const double nr = k * (1.0 + zr), ni = k * zi;
    const double l1r = (nr * dr + ni * di) / d2, l1i = (ni * dr - nr * di) / d2;
    const double lr = l1r * l1r - l1i * l1i, li = 2.0 * l1r * l1i;
    const double anr = c + zr, ani = zi;
    const double ar = (anr * dr + ani * di) / d2, ai = (ani * dr - anr * di) / d2;
    *lp2 = lr * lr + li * li;
    *hp2 = (ar - lr) * (ar - lr) + (ai - li) * (ai - li);
}
static double chan_sumsq(int ch) {
    double e = 0; for (int i = 0; i < N; ++i) { const double v = bus[(size_t)ch * N + i]; e += v * v; } return e;
}

/* pathing tap for the onset replay-reset check: the peak |sample| over every accumulator channel and
 * every sample (test_path_tap keeps only each channel's last sample, which a decaying tail can miss) */
static float g_onset_path_peak;
static void onset_path_tap(void* ud, float* bus, uint32_t n, const float* lp, const float* lq, const float* ambi, uint32_t ambi_ch) {
    (void)ud; (void)bus; (void)lp; (void)lq;
    for (size_t i = 0; i < (size_t)ambi_ch * n; ++i) g_onset_path_peak = fmaxf(g_onset_path_peak, fabsf(ambi[i]));
}

/* Doppler snapshot checks: a core with one looping 1 kHz voice, Doppler on, at (x0, 1.2, 0), and
 * the listener at (0, 1.2, 0) facing +z, so the distance is x. snapshots = 0 is the old target, the
 * committed distance as a staircase. */
static RtCore* dop_core(const char* wav, int snapshots, float x0, uint32_t* h) {
    char e[128] = {0};
    RtCore* c = rt_create(8, 4, RATE, CH);
    if (!c) return NULL;
    rt_set_limiter(c, 0);
    rt_set_doppler_snapshots(c, snapshots);
    const float lp[3] = { 0.f, 1.2f, 0.f }, lq[4] = { 0.f, 0.f, 0.f, 1.f };
    rt_set_listener(c, lp, lq);
    const uint32_t s = rt_load_sound(c, wav, e, sizeof e);
    *h = rt_source_create(c);
    rt_source_set_pos(c, *h, x0, 1.2f, 0.f);
    rt_source_set_doppler(c, *h, true);
    rt_source_play(c, *h, s, true);
    rt_commit(c);
    return c;
}
/* The scripted client's wall clock. Block b is rendered at dop_wall: on time (dev = 0), or when the
 * device period that holds its first frame begins (dev = that period in frames, so 256-frame blocks
 * in 480-frame pulls arrive one or two at a time). */
static double dop_wall(int b, uint32_t dev) {
    const uint64_t f = (uint64_t)b * N;
    return (double)(dev ? f / dev * dev : f) / RATE;
}
/* A scripted 60 Hz client. Returns 1 while a video frame is due at `wall`, with the frame's own time
 * in *t (the position a client would commit is the one at that time). hitch_every > 0: every
 * hitch_every-th frame takes 100 ms. */
typedef struct { double next; int fc; } DopSched;
static int dop_frame_due(DopSched* k, double wall, int hitch_every, double* t) {
    if (wall < k->next) return 0;
    *t = k->next;
    k->fc++;
    k->next += (hitch_every > 0 && k->fc % hitch_every == 0) ? 0.1 : 1.0 / 60.0;
    return 1;
}
/* What bwa_commit does on a device sink: the commit carries the control thread's clock. The offset
 * only keeps the stamp off 0, which means "no stamp". */
static void dop_commit(RtCore* c, double t) { rt_commit_stamped(c, (uint64_t)((t + 100.0) * 1e9)); }
/* One block's pitch error in cents: the read delay's slope over the block against a source receding
 * at v m/s. */
static double dop_cents(float d, float prev, double v) {
    return 1200.0 * log2((1.0 - (double)(d - prev) / N) / (1.0 - v / 343.0));
}
/* The bounds of the wobble check, in cents; the check also requires the staircase to miss each by
 * 3x. Measured values are in the test's own output. */
#define DOP_SNAP_RMS_CENTS   0.10
#define DOP_SNAP_WORST_CENTS 0.30

int main(void) {
    layout_default(&LD);                          /* listener stays at the default (the array center, LD.ref) */
    const char* WAV = "bwa_rt_fconst.wav";          /* distinct from rt_core_test's scratch wav */
    if (!write_const_wav(WAV, 1.0f, 8 * N)) { printf("FAIL: write wav\n"); return 1; }
    char err[256] = {0};

    /* 12. ambisonic bed: a W-only field decodes equally to all speakers; a front-encoded 1st-order
     *     field favors the front speaker over the back one. Room convention (post +z-forward flip):
     *     the listener faces +z, so AmbiX-front (ACN3 X) must decode to the room +z speaker. */
    {
        const char* AMB_OMNI = "bwa_amb_omni.wav", *AMB_FRONT = "bwa_amb_front.wav";
        if (write_ambix4_wav(AMB_OMNI, 0.5f, 0.f, 0.f, 0.f, 4 * N) &&
            write_ambix4_wav(AMB_FRONT, 0.5f, 0.f, 0.f, 0.5f, 4 * N)) {     /* W,Y,Z,X — X(ACN3) = front */
            RtCore* cb = rt_create(8, 4, RATE, CH);
            CHECK(cb != NULL, "rt_create (bed)");
            if (cb) {
                uint32_t so = rt_load_ambix(cb, AMB_OMNI, err, sizeof err);
                CHECK(so != 0, err[0] ? err : "load ambix omni");
                uint32_t b1 = rt_source_create(cb);
                rt_source_play(cb, b1, so, true);
                rt_commit(cb); render2(cb);
                CHECK(chan_energy(0) > 0.0 && fabs(chan_energy(25) / chan_energy(0) - 1.0) < 0.02,
                      "omni (W-only) bed decodes equally across speakers");
                {   /* the bed's own gain scales its decode (render2: the ramp lands in block 1, block 2
                     * is settled). Every other bed check runs at unity, which a mixer that dropped the
                     * gain entirely also passed. */
                    const double e1 = chan_energy(0);
                    rt_source_set_gain(cb, b1, 0.5f); rt_commit(cb); render2(cb);
                    CHECK(e1 > 0.0 && fabs(chan_energy(0) / e1 - 0.5) < 0.01, "bed gain scales the decode (0.5 -> half)");
                    rt_source_set_gain(cb, b1, 1.0f); rt_commit(cb); render2(cb);
                }
                rt_source_stop(cb, b1); render2(cb);

                int s_front = -1, s_back = -1;
                for (int s = 0; s < CH; ++s)
                    if (fabsf(LD.speakers[s].pos[0]) < 0.1f && fabsf(LD.speakers[s].pos[1]) < 0.1f) {
                        if (LD.speakers[s].pos[2] >  1.0f) s_front = s;   /* room +z: the listener faces +z */
                        if (LD.speakers[s].pos[2] < -1.0f) s_back  = s;
                    }
                uint32_t sf = rt_load_ambix(cb, AMB_FRONT, err, sizeof err);
                CHECK(sf != 0, "load ambix front");
                uint32_t b2 = rt_source_create(cb);
                rt_source_play(cb, b2, sf, true);
                rt_commit(cb); render2(cb);
                CHECK(s_front >= 0 && s_back >= 0 && chan_energy(s_front) > chan_energy(s_back) * 1.5,
                      "front-encoded bed favors the front speaker");
                rt_destroy(cb);
            }
            remove(AMB_OMNI); remove(AMB_FRONT);
        } else {
            CHECK(0, "could not write ambix test wavs");
        }
    }

    /* 13. bus tap + reflection aux send: the tap is called once per block with the summed mono send
     *     of opted-in voices, and it can sum onto the bus; opting out removes the voice. */
    {
        RtCore* ct = rt_create(8, 4, RATE, CH);
        CHECK(ct != NULL, "rt_create (tap)");
        if (ct) {
            uint32_t st = rt_load_sound(ct, WAV, err, sizeof err);
            uint32_t vt = rt_source_create(ct);
            rt_source_play(ct, vt, st, true);
            rt_source_set_pos(ct, vt, LD.speakers[4].pos[0], LD.speakers[4].pos[1], LD.speakers[4].pos[2]);
            rt_source_set_reflections(ct, vt, true);
            rt_set_bus_tap(ct, test_tap, NULL);
            g_tap_calls = 0; g_aux_energy = 0; g_tap_n = 0;
            rt_commit(ct); render2(ct);
            CHECK(g_tap_calls == 2 && g_tap_n == (uint32_t)N, "bus tap called once per block with the block size");
            CHECK(g_aux_energy > 0.0, "aux send carries the opted-in voice's signal");
            CHECK(chan_energy(0) > 0.0, "tap can sum onto the bus");
            rt_source_set_reflections(ct, vt, false);    /* opt out -> aux is silent */
            g_aux_energy = -1.0; rt_commit(ct); render2(ct);
            CHECK(g_aux_energy == 0.0, "opting out removes the voice from the aux send");
            rt_destroy(ct);
        }
    }

    /* 14. pathing render: an opted-in voice SH-encodes its (un-occluded) signal s*shCoeffs into the
     *     shared ambisonic accumulator, which the path tap receives. The const-1.0 source means the
     *     landed accumulator equals the published shCoeffs exactly; opting out zeroes it. */
    {
        RtCore* cp = rt_create(8, 4, RATE, CH);
        CHECK(cp != NULL, "rt_create (path)");
        if (cp) {
            uint32_t sp = rt_load_sound(cp, WAV, err, sizeof err);
            uint32_t vp = rt_source_create(cp);
            rt_source_play(cp, vp, sp, true);
            rt_source_set_pos(cp, vp, LD.speakers[2].pos[0], LD.speakers[2].pos[1], LD.speakers[2].pos[2]);
            rt_set_path_tap(cp, test_path_tap, NULL, 4);
            rt_source_set_pathing(cp, vp, true);
            const float want[4] = { 0.5f, 0.25f, -0.1f, 0.3f };
            rt_set_pathing(cp, vp, want, NULL, 4);           /* publish a fixed indirect field (flat EQ) for this voice */
            g_path_calls = 0; g_path_chn = 0;
            rt_commit(cp); render2(cp);                      /* block 1 ramps 0->want, block 2 holds at want */
            CHECK(g_path_calls == 2 && g_path_chn == 4, "path tap called once per block with the ambi channel count");
            int matched = 1;
            for (int k = 0; k < 4; ++k) if (fabs((double)g_path_cap[k] - want[k]) > 1e-3) matched = 0;
            CHECK(matched, "accumulator lands on s*shCoeffs (s=1) — the indirect field is encoded from the published directions");
            /* bending-loss EQ: a non-flat band tilt colors the indirect signal BEFORE the SH-encode. The
             * source is DC (s=1) and the RBJ low-shelf DC gain is exactly its band gain, so {0.5,1,1} scales
             * every SH channel by 0.5 once the band-gain slew + biquads settle -> accumulator = 0.5*shCoeffs. */
            const float eqtilt[3] = { 0.5f, 1.0f, 1.0f };
            rt_set_pathing(cp, vp, want, eqtilt, 4);
            for (int b = 0; b < 16; ++b) render2(cp);        /* settle the EQ_SLEW glide + biquad transient */
            int tilted = 1;
            for (int k = 0; k < 4; ++k) if (fabs((double)g_path_cap[k] - 0.5 * want[k]) > 5e-3) tilted = 0;
            CHECK(tilted, "bending-loss EQ tilts the indirect field pre-encode (low-shelf DC gain applied to s_raw)");
            rt_set_pathing(cp, vp, want, NULL, 4);           /* back to flat for the opt-out check */
            for (int b = 0; b < 16; ++b) render2(cp);        /* let the EQ settle back to bypass */
            rt_source_set_pathing(cp, vp, false);            /* opt out -> the accumulator is silent */
            for (int k = 0; k < 4; ++k) g_path_cap[k] = 9.f;
            rt_commit(cp); render2(cp);
            int silent = 1; for (int k = 0; k < 4; ++k) if (fabs((double)g_path_cap[k]) > 1e-6) silent = 0;
            CHECK(silent, "opting out removes the voice from the pathing render");
            rt_destroy(cp);
        }
    }

    /* source spread: widening a point source spreads its energy across more speakers, constant-power */
    {
        RtCore* cs = rt_create(8, 4, RATE, CH);
        CHECK(cs != NULL, "rt_create (spread)");
        if (cs) {
            uint32_t ssnd = rt_load_sound(cs, WAV, err, sizeof err);
            uint32_t hsp = rt_source_create(cs);
            rt_source_play(cs, hsp, ssnd, true);
            set_pos_spk(cs, hsp, 7);                         /* a point at speaker 7 */
            rt_commit(cs); render2(cs);
            int    act_point = active_channels(0.03);
            double l2_point  = total_l2();
            double share_pt  = chan_energy(argmax_channel()) / total_energy();
            rt_source_set_spread(cs, hsp, 1.0f);             /* widen to maximum */
            rt_commit(cs); render2(cs);
            int    act_spread = active_channels(0.03);
            double l2_spread  = total_l2();
            double share_sp   = chan_energy(argmax_channel()) / total_energy();
            CHECK(act_spread > act_point + 2, "spread widens the source across more speakers");
            CHECK(share_sp < share_pt, "spread lowers the dominant channel's share");
            CHECK(l2_point > 0 && fabs(l2_spread - l2_point) / l2_point < 0.02, "spread preserves total power (constant-power)");

            /* MDAP mode: the same widening contract from a different construction (a ring of virtual
             * panner solves). Live A/B atomic like the panner: switch, re-dirty via commit, render. */
            rt_set_spread_mode(cs, 1);
            rt_source_set_pos(cs, hsp, 0.f, 0.f, 0.f); rt_commit(cs); render2(cs);   /* nudge -> re-solve */
            set_pos_spk(cs, hsp, 7); rt_commit(cs); render2(cs);
            int    act_mdap = active_channels(0.03);
            double l2_mdap  = total_l2();
            double share_md = chan_energy(argmax_channel()) / total_energy();
            CHECK(act_mdap > act_point + 2, "MDAP spread widens the source across more speakers");
            CHECK(share_md < share_pt, "MDAP spread lowers the dominant channel's share");
            CHECK(l2_point > 0 && fabs(l2_mdap - l2_point) / l2_point < 0.02, "MDAP spread preserves total power");
            /* spread 0 under MDAP mode = the plain point solve (the ring collapses onto the source) */
            rt_source_set_spread(cs, hsp, 0.0f); rt_commit(cs); render2(cs);
            int    act_md0 = active_channels(0.03);
            double l2_md0  = total_l2();
            CHECK(act_md0 == act_point && fabs(l2_md0 - l2_point) / l2_point < 0.02,
                  "MDAP at spread 0 is the point solve");
            rt_set_spread_mode(cs, 0);
            rt_source_destroy(cs, hsp); rt_commit(cs);
            rt_destroy(cs);
        }
    }

    /* spectral spread (BWA_SPREAD_SPECTRAL = mode 2): the widening contract again (more speakers,
     * lower dominant share, ~constant power — power to within the crossover overlap), PLUS the
     * mode's signature no other spread mode has: a LOW tone and a HIGH tone leave the same spread
     * source from DIFFERENT directions (frequency-dependent panning), while at spread 0 they pan
     * identically. Finally the retire handoff: leaving mode 2 lands back on the lobe rendering. */
    {
        RtCore* cf = rt_create(8, 4, RATE, CH);
        CHECK(cf != NULL, "rt_create (spectral spread)");
        if (cf) {
            const char* NW2 = "bwa_rt_fsnoise.wav";
            bwa_timestamp ts0 = { 0, 0 };
            /* 8 blocks = exactly one noise-loop pass, so the summed power is loop-phase-independent */
            #define L2_LOOP(C, OUT) do { double acc_ = 0; \
                for (int b_ = 0; b_ < 8; ++b_) { rt_render((C), bus, N, &ts0); acc_ += total_l2(); } \
                (OUT) = acc_; } while (0)
            if (write_noise_wav(NW2, 8 * N)) {
                uint32_t nf = rt_load_sound(cf, NW2, err, sizeof err);
                uint32_t hf = rt_source_create(cf);
                rt_source_play(cf, hf, nf, true);
                set_pos_spk(cf, hf, 7);
                rt_commit(cf); render2(cf);
                int    act_pt = active_channels(0.03);
                double share_pt = chan_energy(argmax_channel()) / total_energy();
                double l2_pt; L2_LOOP(cf, l2_pt);
                rt_set_spread_mode(cf, 2);
                rt_source_set_spread(cf, hf, 1.0f); rt_commit(cf);   /* re-dirties: the mode lands */
                for (int b = 0; b < 4; ++b) render2(cf);             /* engage + splitter settle */
                int    act_fs = active_channels(0.03);
                double share_fs = chan_energy(argmax_channel()) / total_energy();
                double l2_fs; L2_LOOP(cf, l2_fs);
                CHECK(act_fs > act_pt + 2, "spectral spread widens the source across more speakers");
                CHECK(share_fs < share_pt, "spectral spread lowers the dominant channel's share");
                printf("spectral: power delta %.2f dB\n", 20.0 * log10(l2_fs / l2_pt));
                CHECK(l2_pt > 0 && fabs(20.0 * log10(l2_fs / l2_pt)) < 0.5,
                      "spectral spread is constant-power (overlap-compensated)");
                /* retire handoff: back to LOBE — the rendering matches lobe's own, not a stuck band path */
                rt_set_spread_mode(cf, 0);
                rt_source_set_pos(cf, hf, 0.f, 0.f, 0.f); rt_commit(cf); render2(cf);   /* nudge -> re-solve */
                set_pos_spk(cf, hf, 7); rt_commit(cf);
                for (int b = 0; b < 4; ++b) render2(cf);
                int    act_lb = active_channels(0.03);
                double l2_lb; L2_LOOP(cf, l2_lb);
                CHECK(act_lb > act_pt + 2 && fabs(20.0 * log10(l2_lb / l2_pt)) < 0.5,
                      "leaving spectral mode hands back to the lobe rendering (constant power)");
                rt_source_destroy(cf, hf); rt_commit(cf);
            } else CHECK(0, "write noise wav (spectral)");
            #undef L2_LOOP
            /* the signature: frequency splits direction. 200 Hz sits in the LF band (kept on the
             * source direction), 6 kHz in a scattered band — their dominant speakers must differ at
             * spread 1 and agree at spread 0. Integer cycles per file: both loop seamlessly. */
            const char* SL = "bwa_rt_fs_lo.wav", *SH2 = "bwa_rt_fs_hi.wav";
            if (write_sine_wav(SL, 200.0, 4800) && write_sine_wav(SH2, 6000.0, 4800)) {
                uint32_t slo = rt_load_sound(cf, SL, err, sizeof err);
                uint32_t shi = rt_load_sound(cf, SH2, err, sizeof err);
                uint32_t hv  = rt_source_create(cf);
                rt_set_spread_mode(cf, 2);
                int a_lo0, a_hi0, a_lo1, a_hi1;
                rt_source_play(cf, hv, slo, true); set_pos_spk(cf, hv, 7);
                rt_commit(cf); for (int b = 0; b < 4; ++b) render2(cf);
                a_lo0 = argmax_channel();                            /* spread 0: the point solve */
                rt_source_play(cf, hv, shi, true);
                rt_commit(cf); for (int b = 0; b < 4; ++b) render2(cf);
                a_hi0 = argmax_channel();
                CHECK(a_lo0 == a_hi0, "spread 0: low and high tones pan identically (mode 2 inactive)");
                rt_source_set_spread(cf, hv, 1.0f);
                rt_commit(cf); for (int b = 0; b < 6; ++b) render2(cf);
                a_hi1 = argmax_channel();
                rt_source_play(cf, hv, slo, true);
                rt_commit(cf); for (int b = 0; b < 6; ++b) render2(cf);
                a_lo1 = argmax_channel();
                CHECK(a_lo1 == a_lo0, "spread 1: the LF band stays on the source direction");
                CHECK(a_hi1 != a_lo1, "spread 1: the HF band leaves from its own direction (frequency-dependent panning)");
                rt_set_spread_mode(cf, 0);
                rt_source_destroy(cf, hv); rt_commit(cf);
                remove(SL); remove(SH2);
            } else CHECK(0, "write tone wavs (spectral)");
            rt_destroy(cf);
            remove(NW2);
        }
    }

    /* spread-frame continuity over the pole: the ring/band frame (u, w) around the source direction
     * is PARALLEL-TRANSPORTED per voice (spread_frame in rt.c) rather than derived from a fixed
     * up-vector. The fixed-up construction flips the frame ~180° in ONE solve when a moving source
     * leaves the |d.y| > 0.9 zone — under spectral spread every scattered band's direction teleports
     * and the speaker distribution steps (Pulkki's reference vbap external transports the same state
     * for the same reason). Sweep a wide spectral noise source along a 2°-step arc over the zenith
     * and pin the worst step-to-step change of the normalized per-channel energy distribution to the
     * same order as the geometric drift of a 2° move. */
    {
        RtCore* cw = rt_create(8, 4, RATE, CH);
        CHECK(cw != NULL, "rt_create (spread frame)");
        if (cw) {
            const char* NW3 = "bwa_rt_pole.wav";
            if (write_noise_wav(NW3, 8 * N)) {
                uint32_t nf = rt_load_sound(cw, NW3, err, sizeof err);
                uint32_t hf = rt_source_create(cw);
                rt_source_play(cw, hf, nf, true);
                rt_set_spread_mode(cw, 2);
                rt_source_set_spread(cw, hf, 0.8f);
                bwa_timestamp tsw = { 0, 0 };
                double prev[CH], worst = 0.0;
                int first = 1;
                for (int s = -20; s <= 20; ++s) {            /* -40°..+40° across the zenith */
                    float th = (float)s * 0.0349066f;        /* 2° per step */
                    rt_source_set_pos(cw, hf, LD.ref[0] + 1.5f * sinf(th),
                                              LD.ref[1] + 1.5f * cosf(th), LD.ref[2]);
                    rt_commit(cw);
                    for (int b = 0; b < 6; ++b) rt_render(cw, bus, N, &tsw);   /* ramps + splitter land */
                    double e[CH], tot = 0.0;
                    for (int k = 0; k < CH; ++k) e[k] = 0.0;
                    for (int b = 0; b < 8; ++b) {            /* one full noise loop: phase-independent */
                        rt_render(cw, bus, N, &tsw);
                        for (int k = 0; k < CH; ++k) e[k] += chan_energy(k);
                    }
                    for (int k = 0; k < CH; ++k) tot += e[k];
                    for (int k = 0; k < CH; ++k) e[k] /= tot;
                    if (!first) {
                        double dmax = 0.0;
                        for (int k = 0; k < CH; ++k) { double d = fabs(e[k] - prev[k]); if (d > dmax) dmax = d; }
                        if (dmax > worst) worst = dmax;
                    }
                    memcpy(prev, e, sizeof prev);
                    first = 0;
                }
                printf("spread frame: worst pole-crossing step %.4f\n", worst);
                CHECK(worst < 0.02, "the spread frame is continuous over the pole (no ring snap)");
                rt_set_spread_mode(cw, 0);
                rt_source_destroy(cw, hf); rt_commit(cw);
                remove(NW3);
            } else CHECK(0, "write noise wav (spread frame)");
            rt_destroy(cw);
        }
    }

    /* tracked room EQ (room_eq_grid): the align biquads re-aim as the committed listener moves — a
     * 100 Hz voice equidistant from two grid positions (flat at A, -12 dB at B on EVERY channel)
     * drops by ~the IDW-interpolated depth when the listener walks A -> B, and the live kill switch
     * glides it back to flat. Total L2 isolates the EQ: the move also redistributes the panning, but
     * constant power keeps ||bus|| fixed, and the same cut on every channel scales it uniformly. */
    {
        RtCore* cg = rt_create(8, 4, RATE, CH);
        CHECK(cg != NULL, "rt_create (tracked room eq)");
        if (cg) {
            static Layout G; layout_default(&G);
            G.rq_grid.npos = 2;
            G.rq_grid.pos[0][0] = -0.5f; G.rq_grid.pos[0][1] = 1.5f; G.rq_grid.pos[0][2] = 0.f;
            G.rq_grid.pos[1][0] =  0.5f; G.rq_grid.pos[1][1] = 1.5f; G.rq_grid.pos[1][2] = 0.f;
            for (int k = 0; k < CH; ++k) {
                G.rq_grid.nsec[k]  = 1;
                G.rq_grid.fc[k][0] = 100.f; G.rq_grid.q[k][0] = 2.f;
                G.rq_grid.gain_db[0][k][0] = 0.f;
                G.rq_grid.gain_db[1][k][0] = -12.f;
            }
            rt_set_layout(cg, &G);
            const char* SW = "bwa_rt_sine100.wav";
            if (write_sine_wav(SW, 100.0, 4800)) {               /* exactly 10 cycles: seamless loop */
                uint32_t sg = rt_load_sound(cg, SW, err, sizeof err);
                uint32_t hg = rt_source_create(cg);
                rt_source_play(cg, hg, sg, true);
                rt_source_set_pos(cg, hg, 0.f, 1.5f, 0.f);       /* equidistant from A and B (same atten) */
                const float qid[4] = { 0, 0, 0, 1 };
                const float pa[3] = { -0.5f, 1.5f, 0.f }, pb[3] = { 0.5f, 1.5f, 0.f };
                rt_set_listener(cg, pa, qid); rt_commit(cg);
                double l2_a = 0, l2_b = 0, l2_off = 0;
                for (int b = 0; b < 100; ++b) render2(cg);       /* settle at A */
                for (int b = 0; b <   8; ++b) { render2(cg); l2_a += total_l2(); }
                rt_set_listener(cg, pb, qid); rt_commit(cg);
                for (int b = 0; b < 200; ++b) render2(cg);       /* walk + settle (12 dB at 24 dB/s = 0.5 s) */
                for (int b = 0; b <   8; ++b) { render2(cg); l2_b += total_l2(); }
                double drop_db = 20.0 * log10(l2_a / l2_b);      /* IDW at B: ~ -11.7 dB (A still pulls a little) */
                CHECK(drop_db > 9.0 && drop_db < 14.0, "tracked room EQ follows the listener (A flat -> B cut)");
                rt_set_room_eq_dyn(cg, 0);                       /* kill switch: glide every section to flat */
                for (int b = 0; b < 200; ++b) render2(cg);
                for (int b = 0; b <   8; ++b) { render2(cg); l2_off += total_l2(); }
                CHECK(fabs(20.0 * log10(l2_a / l2_off)) < 1.5, "tracked room EQ off glides back to flat");
                rt_source_destroy(cg, hg); rt_commit(cg);
            } else CHECK(0, "write 100 Hz sine");
            rt_destroy(cg);
            remove("bwa_rt_sine100.wav");
        }
    }

    /* static room_eq on the INTERNAL TRACKER path: the tracker overwrites p_active each block without
     * passing through commit, so the bypass must judge the pose the block renders with, not a
     * committed one. (a) tracked far while a seated pose is committed every block: bypassed on the
     * 94th far block, engaged again on the 94th seated one. (b) pose prediction: the decision uses
     * the PREDICTED position, so a steady walk flips when the rendered pose crosses 0.25 m, well
     * before the raw tracker sample does. */
    {
        RtCore* cs = rt_create(8, 4, RATE, CH);
        CHECK(cs != NULL, "rt_create (static room_eq, tracker)");
        if (cs) {
            static Layout S; layout_default(&S);
            for (int k = 0; k < CH; ++k) {
                S.speakers[k].room_eq_count = 1;
                S.speakers[k].room_eq[0].fc = 100.f; S.speakers[k].room_eq[0].gain_db = -12.f; S.speakers[k].room_eq[0].q = 2.f;
            }
            CHECK(rt_set_layout(cs, &S), "rt_set_layout (static room_eq)");
            static PoseSlot slot;                            /* single writer (this thread) */
            memset(&slot, 0, sizeof slot);
            rt_set_tracker(cs, &slot);
            const float q[4] = { 0, 0, 0, 1 };
            const float seat[3] = { S.ref[0], S.ref[1], S.ref[2] }, far[3] = { S.ref[0], S.ref[1], S.ref[2] + 1.f };
            bwa_timestamp ts = { 0, 0 };
            uint32_t byp = 0; uint64_t cnt = 0;
            int on_at = -1, off_at = -1;
            for (int b = 0; b < 300; ++b) {
                rt_set_listener(cs, seat, q); rt_commit(cs); /* a pushed seat the tracker must override */
                pose_write(&slot, b < 150 ? far : seat, q);
                rt_render(cs, bus, N, &ts);
                rt_room_eq_state(cs, &byp, &cnt);
                if (byp && on_at < 0) on_at = b;
                if (!byp && on_at >= 0 && off_at < 0) off_at = b;
            }
            printf("static room_eq (tracker): bypassed at block %d, engaged at %d, %llu bypass(es)\n",
                   on_at, off_at, (unsigned long long)cnt);
            CHECK(on_at == 93 && off_at == 150 + 93 && cnt == 1, "static room_eq: the tracked pose bypasses and re-engages after the hold");

            /* (b) a 0.1 m/s walk along x from the seat, 200 ms lead: the rendered pose runs 2 cm ahead */
            CHECK(rt_set_layout(cs, &S), "rt_set_layout (static room_eq, prediction)");
            rt_set_pose_prediction(cs, 0.2f);
            int cross_r = -1, cross_raw = -1, flip = -1;
            for (int b = 0; b < 800 && flip < 0; ++b) {
                const double t = (double)b * N / RATE;
                const float p[3] = { seat[0] + (float)(0.1 * t), seat[1], seat[2] };
                pose_write_t(&slot, p, q, (uint64_t)(t * 1e9) + 1000000ull);
                rt_render(cs, bus, N, &ts);
                float rp[3], rq[4];
                rt_read_pose(cs, rp, rq);
                if (cross_r < 0 && rp[0] - seat[0] > BWA_ROOM_EQ_BYPASS_M) cross_r = b;
                if (cross_raw < 0 && p[0] - seat[0] > BWA_ROOM_EQ_BYPASS_M) cross_raw = b;
                rt_room_eq_state(cs, &byp, NULL);
                if (byp) flip = b;
            }
            printf("static room_eq (prediction): rendered pose crossed at block %d, raw at %d, bypassed at %d\n",
                   cross_r, cross_raw, flip);
            CHECK(cross_r >= 0 && flip == cross_r + 93 && cross_raw - cross_r > 20,
                  "static room_eq: judged on the predicted pose the block renders");
            rt_set_pose_prediction(cs, 0.f);
            rt_set_tracker(cs, NULL);
            rt_destroy(cs);
        }
    }

    /* tracked listener alignment (rt_set_tracked_align): the output stage's per-speaker delay is
     * re-referenced from Layout.ref onto the live listener. Measured end to end — an impulse voice at
     * speaker K, and where it ARRIVES on channel K. Off must be bit-identical, on must shift by the
     * geometry (lc_expect), the dead zone must swallow jitter, and it must engage off the TRACKER
     * pose as well as off a committed one (the tracker overwrites p_active without ever passing
     * through commit, so a feature hooked only to commit would be dead on the rig). */
    {
        const char* IMP = "bwa_rt_lc_imp.wav";
        if (write_impulse_at_wav(IMP, 512, 4 * N)) {
            const int K = 7;                              /* the speaker we walk toward */
            const float qid[4] = { 0, 0, 0, 1 };
            float dir[3];
            unit_dir(LD.ref, LD.speakers[K].pos, dir);
            float lp[3], lpj[3], lpm[3], want[CH], wantm[CH];
            for (int j = 0; j < 3; ++j) {
                lp[j]  = LD.ref[j] + 1.00f * dir[j];      /* 1 m off the reference, straight at K */
                lpj[j] = LD.ref[j] + 1.02f * dir[j];      /* + 2 cm: inside the 5 cm dead zone */
                lpm[j] = LD.ref[j] + 1.30f * dir[j];      /* + 30 cm: a real move */
            }
            lc_expect(lp,  want);
            lc_expect(lpm, wantm);

            /* (1) OFF is inert, bit for bit: two identical cores, one of which had the call made with
             * on = 0 and both knobs set. Same displaced listener, same voice, same blocks. */
            {
                RtCore* ca = rt_create(8, 4, RATE, CH);
                RtCore* cb = rt_create(8, 4, RATE, CH);
                CHECK(ca && cb, "rt_create (tracked align, off-path)");
                if (ca && cb) {
                    static float tmp[CH * N];
                    rt_set_tracked_align_guards(cb, 0.02f, 500.f); rt_set_tracked_align(cb, 0);   /* knobs live, feature off */
                    uint32_t sa = rt_load_sound(ca, IMP, err, sizeof err);
                    uint32_t sb = rt_load_sound(cb, IMP, err, sizeof err);
                    uint32_t ha = rt_source_create(ca), hb = rt_source_create(cb);
                    rt_source_play(ca, ha, sa, false); rt_source_play(cb, hb, sb, false);
                    set_pos_spk(ca, ha, K);            set_pos_spk(cb, hb, K);
                    rt_set_listener(ca, lp, qid);      rt_set_listener(cb, lp, qid);
                    rt_commit(ca);                     rt_commit(cb);
                    int same = 1;
                    bwa_timestamp ts = { 0, 0 };
                    for (int b = 0; b < 12; ++b) {
                        rt_render(ca, bus, N, &ts);
                        memcpy(tmp, bus, sizeof tmp);
                        rt_render(cb, bus, N, &ts);
                        if (memcmp(tmp, bus, sizeof tmp) != 0) same = 0;
                    }
                    CHECK(same, "tracked align off: the bus is bit-identical to a core that never saw the call");
                    rt_destroy(ca); rt_destroy(cb);
                }
            }

            /* (2) engaged, via the COMMIT path: sign, magnitude, dead zone, and the off round trip */
            {
                RtCore* cl = rt_create(8, 4, RATE, CH);
                CHECK(cl != NULL, "rt_create (tracked align)");
                if (cl) {
                    uint32_t sl = rt_load_sound(cl, IMP, err, sizeof err);
                    rt_set_listener(cl, lp, qid); rt_commit(cl);
                    float t_off = lc_measure(cl, sl, K);
                    /* slew wide open here: this section is about the geometry, not the rate limit */
                    rt_set_tracked_align_guards(cl, 0.05f, 20000.f); rt_set_tracked_align(cl, 1);
                    lc_settle(cl, 120);
                    float t_on = lc_measure(cl, sl, K);
                    printf("tracked align: 1.0 m toward speaker %d -> channel %d arrives %+.2f frames "
                           "later (want %+.2f)\n", K, K, t_on - t_off, want[K]);
                    CHECK(t_on - t_off > 1.f,
                          "tracked align: walking TOWARD a speaker DELAYS it (sign)");
                    CHECK(fabs((t_on - t_off) - want[K]) < 0.5,
                          "tracked align: the shift matches the speaker/listener geometry (magnitude)");
                    /* dead zone: 2 cm of jitter must change nothing at all */
                    rt_set_listener(cl, lpj, qid); rt_commit(cl);
                    lc_settle(cl, 60);
                    float t_jit = lc_measure(cl, sl, K);
                    printf("tracked align: 2 cm jitter moved the arrival %.4f frames (dead zone 5 cm)\n",
                           t_jit - t_on);
                    CHECK(fabs(t_jit - t_on) < 0.01, "tracked align: the dead zone suppresses small jitter");
                    /* 30 cm is a real move: it re-solves, to the new geometry */
                    rt_set_listener(cl, lpm, qid); rt_commit(cl);
                    lc_settle(cl, 120);
                    float t_mov = lc_measure(cl, sl, K);
                    printf("tracked align: +30 cm -> %+.2f frames from the off baseline (want %+.2f)\n",
                           t_mov - t_off, wantm[K]);
                    CHECK(fabs((t_mov - t_off) - wantm[K]) < 0.5,
                          "tracked align: a move past the dead zone re-solves the alignment");
                    /* off again: glides back to exactly the layout's own trims */
                    rt_set_tracked_align_guards(cl, 0.f, 0.f); rt_set_tracked_align(cl, 0);
                    lc_settle(cl, 200);
                    rt_set_listener(cl, lp, qid); rt_commit(cl);
                    float t_back = lc_measure(cl, sl, K);
                    CHECK(fabs(t_back - t_off) < 0.01, "tracked align: off glides back to the fixed reference");
                    rt_destroy(cl);
                }
            }

            /* (3) the TRACKER path: no listener is ever committed, the pose arrives only through the
             * seqlock slot rt_render samples. The same shift must appear. */
            {
                RtCore* ct = rt_create(8, 4, RATE, CH);
                CHECK(ct != NULL, "rt_create (tracked align, tracker path)");
                if (ct) {
                    static PoseSlot slot;                 /* single writer (this thread) */
                    memset(&slot, 0, sizeof slot);
                    pose_write(&slot, lp, qid);           /* the ONLY place this position is published */
                    rt_set_tracker(ct, &slot);
                    uint32_t st = rt_load_sound(ct, IMP, err, sizeof err);
                    lc_settle(ct, 4);
                    float t_off = lc_measure(ct, st, K);
                    rt_set_tracked_align_guards(ct, 0.05f, 20000.f); rt_set_tracked_align(ct, 1);
                    lc_settle(ct, 120);
                    float t_on = lc_measure(ct, st, K);
                    printf("tracked align: via the TRACKER slot -> %+.2f frames (want %+.2f)\n",
                           t_on - t_off, want[K]);
                    CHECK(fabs((t_on - t_off) - want[K]) < 0.5,
                          "tracked align: engages off the tracker pose, with no commit at all");
                    rt_set_tracker(ct, NULL);
                    rt_destroy(ct);
                }
            }

            /* (4) the rate limit at the rt level: with the DEFAULT slew (about 63 frames/s at 48 kHz)
             * a 1 m teleport cannot land inside one block — after 4 blocks the arrival has moved only
             * a fraction of the way, which is the whole point (stale beats warble). */
            {
                RtCore* cr = rt_create(8, 4, RATE, CH);
                CHECK(cr != NULL, "rt_create (tracked align, rate limit)");
                if (cr) {
                    uint32_t sr = rt_load_sound(cr, IMP, err, sizeof err);
                    rt_set_listener(cr, LD.ref, qid); rt_commit(cr);
                    rt_set_tracked_align_guards(cr, 0.05f, 0.f); rt_set_tracked_align(cr, 1);      /* 0 = the default rate limit */
                    lc_settle(cr, 20);
                    float t_ref = lc_measure(cr, sr, K);          /* at the reference: comp == identity */
                    rt_set_listener(cr, lp, qid); rt_commit(cr);
                    lc_settle(cr, 4);                             /* 4 blocks = 1024 frames */
                    float t_4 = lc_measure(cr, sr, K);
                    double cap = 63.0 * (4 + 12) * N / (double)RATE;   /* the capture glides on too */
                    printf("tracked align: default slew moved the arrival %.2f frames in %d blocks "
                           "(ceiling %.2f, target %.2f)\n", t_4 - t_ref, 4 + 12, cap, want[K]);
                    CHECK(t_4 - t_ref > 0.f && (t_4 - t_ref) < cap + 1.0,
                          "tracked align: the default rate limit bounds how fast the alignment moves");
                    CHECK((t_4 - t_ref) < 0.5 * want[K],
                          "tracked align: a 1 m teleport LAGS rather than snapping (rate limited)");
                    rt_destroy(cr);
                }
            }
            remove(IMP);
        } else CHECK(0, "write impulse wav (tracked align)");
    }

    /* tracked directivity compensation (rt_set_tracked_directivity): with a directivity model in the
     * layout, a listener who walks off speaker K's axis gets channel K boosted by the model's loss at
     * that angle, re-referenced from the listening point: a 100 Hz tone by the low half-band loss, an
     * 8 kHz tone by the high one (the shelf carries the difference). Measured as the level ratio of
     * two cores at the SAME listener position, one with the comp on and one off, so the panner's own
     * response to the move cancels. At the listening point the comp is exact identity, bit for bit. */
    {
        const char* T1 = "bwa_rt_dir_100.wav", *T2 = "bwa_rt_dir_8k.wav";
        if (write_sine_wav(T1, 100.0, 4 * N) && write_sine_wav(T2, 8000.0, 4 * N)) {
            static Layout DL;
            DL = LD;                                      /* aims toward ref (layout_default set them) */
            DL.dir.nband = 2; DL.dir.nang = 5; DL.dir.split_hz = 1000.f;
            DL.dir.band_hz[0] = 250.f; DL.dir.band_hz[1] = 4000.f;
            const float ang[5] = { 0, 30, 60, 90, 180 };
            for (int a = 0; a < 5; ++a) {                 /* lo: -0.1 dB/deg, hi: -0.3 dB/deg */
                DL.dir.ang_deg[a] = ang[a];
                DL.dir.loss_db[0][a] = -0.1f * ang[a];
                DL.dir.loss_db[1][a] = -0.3f * ang[a];
            }
            directivity_derive(&DL.dir);
            const int K = 7;
            const float qid[4] = { 0, 0, 0, 1 };
            /* a listener 30 deg off speaker K's axis: ref + d*tan(30) along a direction
             * perpendicular to the axis, where d = |ref - pos_K| */
            float axis[3], perp[3], lp[3];
            unit_dir(DL.speakers[K].pos, DL.ref, axis);
            { float up[3] = { 0, 1, 0 };
              if (fabsf(axis[1]) > 0.9f) { up[0] = 1; up[1] = 0; }
              perp[0] = axis[1]*up[2] - axis[2]*up[1]; perp[1] = axis[2]*up[0] - axis[0]*up[2]; perp[2] = axis[0]*up[1] - axis[1]*up[0];
              float l = sqrtf(perp[0]*perp[0] + perp[1]*perp[1] + perp[2]*perp[2]);
              perp[0] /= l; perp[1] /= l; perp[2] /= l; }
            float dx = DL.ref[0]-DL.speakers[K].pos[0], dy = DL.ref[1]-DL.speakers[K].pos[1], dz = DL.ref[2]-DL.speakers[K].pos[2];
            float d = sqrtf(dx*dx + dy*dy + dz*dz), t = d * tanf(30.f * 3.14159265f / 180.f);
            for (int j = 0; j < 3; ++j) lp[j] = DL.ref[j] + t * perp[j];
            float th = layout_speaker_off_axis_deg(&DL, (uint32_t)K, lp);
            printf("tracked directivity: listener placed %.1f deg off speaker %d's axis\n", th, K);
            CHECK(fabs(th - 30.f) < 0.5, "tracked directivity: the test geometry puts the listener 30 deg off axis");

            /* one measurement: the level of channel K over 16 blocks with tone `snd` looping at K */
            #define DIR_LEVEL(core, snd, out) do {                                                  \
                uint32_t h_ = rt_source_create(core);                                              \
                rt_source_play(core, h_, snd, true); rt_source_set_gain(core, h_, 0.05f);          \
                set_pos_spk(core, h_, K); rt_commit(core);                                         \
                bwa_timestamp ts_ = { 0, 0 }; double e_ = 0;                                       \
                for (int b_ = 0; b_ < 8; ++b_) rt_render(core, bus, N, &ts_);                      \
                for (int b_ = 0; b_ < 16; ++b_) { rt_render(core, bus, N, &ts_);                    \
                    for (int i_ = 0; i_ < N; ++i_) e_ += (double)bus[(size_t)K*N+i_]*bus[(size_t)K*N+i_]; } \
                rt_source_destroy(core, h_); rt_commit(core);                                      \
                for (int b_ = 0; b_ < 4; ++b_) rt_render(core, bus, N, &ts_);                      \
                (out) = 10.0 * log10(e_ + 1e-30);                                                  \
            } while (0)
            RtCore* ca = rt_create(8, 4, RATE, CH);       /* comp on (the default) */
            RtCore* cb = rt_create(8, 4, RATE, CH);       /* comp off */
            CHECK(ca && cb, "rt_create (tracked directivity)");
            if (ca && cb) {
                CHECK(rt_set_layout(ca, &DL) && rt_set_layout(cb, &DL), "rt_set_layout (directivity model)");
                rt_set_tracked_directivity(cb, 0);
                uint32_t a1 = rt_load_sound(ca, T1, err, sizeof err), a2 = rt_load_sound(ca, T2, err, sizeof err);
                uint32_t b1 = rt_load_sound(cb, T1, err, sizeof err), b2 = rt_load_sound(cb, T2, err, sizeof err);
                /* (1) at the listening point: bit-identical, the stage never engages */
                {
                    static float tmp[CH * N];
                    uint32_t ha = rt_source_create(ca), hb = rt_source_create(cb);
                    rt_source_play(ca, ha, a2, true); rt_source_play(cb, hb, b2, true);
                    set_pos_spk(ca, ha, K); set_pos_spk(cb, hb, K);
                    rt_commit(ca); rt_commit(cb);
                    int same = 1; bwa_timestamp ts = { 0, 0 };
                    for (int b = 0; b < 12; ++b) {
                        rt_render(ca, bus, N, &ts); memcpy(tmp, bus, sizeof tmp);
                        rt_render(cb, bus, N, &ts);
                        if (memcmp(tmp, bus, sizeof tmp) != 0) same = 0;
                    }
                    CHECK(same, "tracked directivity: at the listening point the comp is bit-exact identity");
                    rt_source_destroy(ca, ha); rt_source_destroy(cb, hb); rt_commit(ca); rt_commit(cb);
                    lc_settle(ca, 4); lc_settle(cb, 4);
                }
                /* (2) 30 deg off axis: +3 dB at 100 Hz (lo), +9 dB at 8 kHz (hi), after the glide */
                rt_set_listener(ca, lp, qid); rt_set_listener(cb, lp, qid);
                rt_commit(ca); rt_commit(cb);
                lc_settle(ca, 120); lc_settle(cb, 120);   /* 9 dB at 24 dB/s = 0.4 s; 120 blocks = 0.64 s */
                double on_lo, off_lo, on_hi, off_hi;
                DIR_LEVEL(ca, a1, on_lo); DIR_LEVEL(cb, b1, off_lo);
                DIR_LEVEL(ca, a2, on_hi); DIR_LEVEL(cb, b2, off_hi);
                printf("tracked directivity: 30 deg off axis -> channel %d +%.2f dB at 100 Hz (want 3), +%.2f dB at 8 kHz (want 9)\n",
                       K, on_lo - off_lo, on_hi - off_hi);
                CHECK(fabs((on_lo - off_lo) - 3.0) < 0.5, "tracked directivity: the low band is boosted by the model's low-band loss");
                CHECK(fabs((on_hi - off_hi) - 9.0) < 0.8, "tracked directivity: the high band is boosted by the model's high-band loss");
                /* (3) toggled off: glides back to identity */
                rt_set_tracked_directivity(ca, 0);
                lc_settle(ca, 120);
                DIR_LEVEL(ca, a1, on_lo); DIR_LEVEL(cb, b1, off_lo);
                CHECK(fabs(on_lo - off_lo) < 0.1, "tracked directivity: off glides back to the layout's own trims");
                rt_destroy(ca); rt_destroy(cb);
            }
            /* (4) direct-binaural mode (BWA_PROFILE_BINAURAL) forces the comp inert: that bus carries
             * only synthesized-diffuse taps decoded through VIRTUAL directions, so no physical speaker
             * has an axis to compensate. A bus tap plants a tone on channel K, the listener stands 30
             * deg off its axis: a direct-mode core with the comp ON (the default, untouched) renders
             * bit-identically to one with it OFF, while a speaker-mode pair does not (so the tap does
             * reach the stage and the check can fail). Without the direct_on gate (then inside
             * directivity_track, now around rt_render's whole align stage) the first check went red. */
            {
                RtCore* d_on  = rt_create(8, 4, RATE, CH), *d_off = rt_create(8, 4, RATE, CH);
                RtCore* s_on  = rt_create(8, 4, RATE, CH), *s_off = rt_create(8, 4, RATE, CH);
                CHECK(d_on && d_off && s_on && s_off, "rt_create (directivity, direct mode)");
                if (d_on && d_off && s_on && s_off) {
                    static uint64_t ph[4];
                    RtCore* cs[4] = { d_on, d_off, s_on, s_off };
                    dir_tap_ch = K;
                    for (int i = 0; i < 4; ++i) {
                        ph[i] = 0;
                        rt_set_layout(cs[i], &DL);
                        rt_set_bus_tap(cs[i], dir_tone_tap, &ph[i]);
                        rt_set_listener(cs[i], lp, qid);
                        rt_commit(cs[i]);
                    }
                    rt_set_direct_ambi(d_on, 1); rt_set_direct_ambi(d_off, 1);
                    rt_set_tracked_directivity(d_off, 0); rt_set_tracked_directivity(s_off, 0);
                    static float tmp[CH * N];
                    bwa_timestamp ts = { 0, 0 };
                    int dsame = 1, sdiff = 0;
                    for (int b = 0; b < 160; ++b) {                  /* past the 0.4 s glide */
                        rt_render(d_on, bus, N, &ts);  memcpy(tmp, bus, sizeof tmp);
                        rt_render(d_off, bus, N, &ts); if (memcmp(tmp, bus, sizeof tmp) != 0) dsame = 0;
                        rt_render(s_on, bus, N, &ts);  memcpy(tmp, bus, sizeof tmp);
                        rt_render(s_off, bus, N, &ts); if (memcmp(tmp, bus, sizeof tmp) != 0) sdiff = 1;
                    }
                    CHECK(dsame, "tracked directivity: inert in direct-binaural mode, bit for bit, with the toggle left ON");
                    CHECK(sdiff, "tracked directivity: the same tap and pose DO move the speaker-mode bus (the check can fail)");
                    for (int i = 0; i < 4; ++i) rt_set_bus_tap(cs[i], NULL, NULL);
                }
                rt_destroy(d_on); rt_destroy(d_off); rt_destroy(s_on); rt_destroy(s_off);
            }
            #undef DIR_LEVEL
            remove(T1); remove(T2);
        } else CHECK(0, "write tone wavs (tracked directivity)");
    }

    /* decorrelation (bwa_set_decorrelation): a fully-spread noise source's speaker feeds are IDENTICAL
     * scaled copies with decor off (zero-lag correlation ~ +1) and mutually incoherent with it on
     * (each channel passes its own velvet filter), at the same total power; toggling back restores
     * coherence (the split amplitude ramps out and the velvet tail flushes). */
    {
        RtCore* cd = rt_create(8, 4, RATE, CH);
        CHECK(cd != NULL, "rt_create (decorrelation)");
        if (cd) {
            const char* NW = "bwa_rt_noise.wav";
            if (write_noise_wav(NW, 8 * N)) {
                uint32_t nd = rt_load_sound(cd, NW, err, sizeof err);
                uint32_t hd = rt_source_create(cd);
                rt_source_play(cd, hd, nd, true);
                rt_source_set_pos(cd, hd, 0.7f, 1.5f, 0.4f);
                rt_source_set_spread(cd, hd, 1.0f);              /* wide: many active channels */
                rt_commit(cd);
                for (int b = 0; b < 8; ++b) render2(cd);
                /* pick the two strongest channels while coherent (stable across the toggle) */
                int ca = argmax_channel(); double ea = chan_energy(ca);
                int cb2 = -1; double eb = -1;
                for (int ch = 0; ch < CH; ++ch) if (ch != ca && chan_energy(ch) > eb) { eb = chan_energy(ch); cb2 = ch; }
                double l2_coh = total_l2();
                #define XCORR(A, B, OUT) do {                                                   \
                    double sab_ = 0, saa_ = 0, sbb_ = 0;                                        \
                    for (int i_ = 0; i_ < (int)N; ++i_) {                                       \
                        double xa_ = bus[(size_t)(A)*N + i_], xb_ = bus[(size_t)(B)*N + i_];    \
                        sab_ += xa_*xb_; saa_ += xa_*xa_; sbb_ += xb_*xb_;                      \
                    }                                                                           \
                    (OUT) = (saa_ > 0 && sbb_ > 0) ? sab_ / sqrt(saa_*sbb_) : 0.0;              \
                } while (0)
                double r_off; XCORR(ca, cb2, r_off);
                CHECK(r_off > 0.95, "decor off: spread feeds are coherent copies (corr ~ +1)");
                rt_set_decorrelation(cd, 1);
                for (int b = 0; b < 20; ++b) render2(cd);        /* ramp in + fill the velvet history */
                double r_on; XCORR(ca, cb2, r_on);
                double l2_dc = total_l2();
                CHECK(fabs(r_on) < 0.4, "decor on: the same feeds are mutually incoherent");
                CHECK(l2_coh > 0 && fabs(20.0 * log10(l2_dc / l2_coh)) < 1.5,
                      "decorrelation preserves total power (~unit-energy filters)");
                rt_set_decorrelation(cd, 0);
                for (int b = 0; b < 20; ++b) render2(cd);        /* ramp out + flush the tail */
                double r_back; XCORR(ca, cb2, r_back);
                CHECK(r_back > 0.95, "decor off again: coherence restored (click-free A/B round trip)");
                #undef XCORR
                rt_source_destroy(cd, hd); rt_commit(cd);
            } else CHECK(0, "write noise wav");
            rt_destroy(cd);
            remove("bwa_rt_noise.wav");
        }
    }

    /* parametric bed renderer (bwa_set_bed_renderer): a noise PLANE-WAVE bed (W=X: from room +z)
     * localizes SHARPER than the matrix decode and stays loudness-matched; a W-only bed (zero
     * intensity -> fully diffuse) spreads across many channels through the decorrelators at matched
     * power. The switch crossfades live. */
    {
        RtCore* cb = rt_create(8, 4, RATE, CH);
        CHECK(cb != NULL, "rt_create (parametric bed)");
        if (cb) {
            /* This block A/Bs the bed RENDERER, so pin the taper to a known state and compare like
             * with like. The engine default is max-rE ON; leaving it there would put the taper on the
             * matrix side of every comparison below and silently change what they mean. */
            rt_set_max_re(cb, 0);
            const char* PW = "bwa_rt_bed_pw.wav", *DW = "bwa_rt_bed_w.wav";
            if (write_ambix4_noise_wav(PW, 1.f, 0.f, 0.f, 1.f, 8 * N) &&
                write_ambix4_noise_wav(DW, 1.f, 0.f, 0.f, 0.f, 8 * N)) {
                uint32_t sp = rt_load_ambix(cb, PW, err, sizeof err);
                CHECK(sp != 0, err[0] ? err : "load plane-wave bed");
                uint32_t hp = rt_source_create(cb);
                rt_source_play(cb, hp, sp, true);
                rt_commit(cb);
                for (int b = 0; b < 8; ++b) render2(cb);
                double l2_m    = total_l2();
                double share_m = chan_energy(argmax_channel()) / total_energy();
                rt_set_bed_renderer(cb, 1);
                for (int b = 0; b < 60; ++b) render2(cb);        /* crossfade + analysis smoothing settle */
                double l2_p    = total_l2();
                double share_p = chan_energy(argmax_channel()) / total_energy();
                int    amax    = argmax_channel();
                CHECK(LD.speakers[amax].pos[2] > 1.0f, "parametric: plane wave from room +z lands on the +z wall");
                CHECK(share_p > share_m * 1.3, "parametric: the direct stream localizes sharper than the matrix decode");
                CHECK(l2_m > 0 && fabs(20.0 * log10(l2_p / l2_m)) < 2.5,
                      "parametric: plane-wave loudness matches the matrix decode (bed_pref)");
                rt_set_bed_renderer(cb, 0);
                for (int b = 0; b < 60; ++b) render2(cb);
                double l2_back = total_l2();
                CHECK(fabs(20.0 * log10(l2_back / l2_m)) < 0.5, "parametric -> matrix round trip restores the decode");
                rt_source_destroy(cb, hp); rt_commit(cb);

                uint32_t sd = rt_load_ambix(cb, DW, err, sizeof err);   /* W-only: fully diffuse */
                uint32_t hd2 = rt_source_create(cb);
                rt_source_play(cb, hd2, sd, true);
                rt_commit(cb);
                for (int b = 0; b < 8; ++b) render2(cb);
                double l2_dm = total_l2();
                rt_set_bed_renderer(cb, 1);
                for (int b = 0; b < 60; ++b) render2(cb);
                double l2_dp = total_l2();
                CHECK(active_channels(0.02) >= 10, "parametric: a diffuse bed stays spread over many speakers");
                CHECK(l2_dm > 0 && fabs(20.0 * log10(l2_dp / l2_dm)) < 2.0,
                      "parametric: diffuse loudness matches the matrix decode (decorrelated, unit energy)");
                rt_source_destroy(cb, hd2); rt_commit(cb);
            } else CHECK(0, "write ambix noise beds");
            rt_destroy(cb);
            remove(PW); remove(DW);
        }
    }

    /* pose prediction (rt_set_pose_prediction): with a tracked listener walking at a constant
     * velocity, the rendered pose LEADS the freshest tracker sample by lead x velocity — the
     * velocity estimated purely from the tracker's own timestamps. Lead 0 = passthrough. */
    {
        RtCore* cp = rt_create(8, 4, RATE, CH);
        CHECK(cp != NULL, "rt_create (pose prediction)");
        if (cp) {
            static PoseSlot slot;                            /* single writer (this thread) */
            memset(&slot, 0, sizeof slot);
            rt_set_tracker(cp, &slot);
            const float q[4] = { 0, 0, 0, 1 };
            bwa_timestamp ts = { 0, 0 };
            float px = 0.f;
            rt_set_pose_prediction(cp, 0.f);                 /* off: readback == written */
            for (int k = 0; k < 20; ++k) {
                px = 0.5f * (float)k * 0.01f;                /* 0.5 m/s, one write per 10 ms */
                float p[3] = { px, 1.5f, 0.f };
                pose_write_t(&slot, p, q, (uint64_t)(k + 1) * 10000000ull);
                rt_render(cp, bus, N, &ts);
            }
            float rp[3], rq[4];
            rt_read_pose(cp, rp, rq);
            CHECK(fabsf(rp[0] - px) < 1e-6f, "prediction off: rendered pose == tracked pose");
            rt_set_pose_prediction(cp, 0.05f);               /* 50 ms lead */
            int k0 = 20;
            for (int k = k0; k < k0 + 60; ++k) {             /* 0.6 s: the velocity estimate settles */
                px = 0.5f * (float)k * 0.01f;
                float p[3] = { px, 1.5f, 0.f };
                pose_write_t(&slot, p, q, (uint64_t)(k + 1) * 10000000ull);
                rt_render(cp, bus, N, &ts);
            }
            rt_read_pose(cp, rp, rq);
            float lead_m = rp[0] - px;                       /* want 0.5 m/s * 0.05 s = 25 mm */
            printf("posepred: lead = %.1f mm (want 25)\n", lead_m * 1000.f);
            CHECK(lead_m > 0.018f && lead_m < 0.030f, "predicted pose leads by ~velocity x lead");
            CHECK(fabsf(rp[1] - 1.5f) < 1e-4f, "no lead on the static axes");
            rt_set_tracker(cp, NULL);
            rt_destroy(cp);
        }
    }

    /* near-listener widening (rt_set_near_spread): a point source close to the listener widens
     * (spread floored by 1 - dist/radius) instead of collapsing into the nearest speaker; a source
     * beyond the radius is untouched. */
    {
        RtCore* cn = rt_create(8, 4, RATE, CH);
        CHECK(cn != NULL, "rt_create (near spread)");
        if (cn) {
            uint32_t ns = rt_load_sound(cn, WAV, err, sizeof err);
            uint32_t hn = rt_source_create(cn);
            rt_source_play(cn, hn, ns, true);
            /* stand the listener 0.3 m from speaker 7, source AT the speaker: without the policy the
             * point solve concentrates there (the collapse the feature exists to prevent) */
            const float* sp7 = LD.speakers[7].pos;
            const float qn[4] = { 0, 0, 0, 1 };
            const float lp7[3] = { sp7[0] - 0.3f, sp7[1], sp7[2] };
            rt_set_listener(cn, lp7, qn);
            set_pos_spk(cn, hn, 7);
            rt_commit(cn); render2(cn);
            int act_close = active_channels(0.03);
            rt_set_near_spread(cn, 1.0f);
            rt_source_set_pos(cn, hn, sp7[0], sp7[1] + 0.001f, sp7[2]);   /* nudge: re-solve with the policy */
            rt_commit(cn); render2(cn);
            int act_near = active_channels(0.03);
            CHECK(act_near > act_close + 2, "a source inside the radius widens (spread floor engages)");
            rt_source_set_pos(cn, hn, lp7[0] - 2.5f, sp7[1], sp7[2]);     /* beyond the radius: point behavior */
            rt_commit(cn); render2(cn); render2(cn);
            int act_far = active_channels(0.03);
            rt_set_near_spread(cn, 0.f);
            rt_source_set_pos(cn, hn, lp7[0] - 2.501f, sp7[1], sp7[2]);
            rt_commit(cn); render2(cn); render2(cn);
            int act_far_off = active_channels(0.03);
            CHECK(abs(act_far - act_far_off) <= 1, "a source beyond the radius is untouched");
            rt_source_destroy(cn, hn); rt_commit(cn);
            rt_destroy(cn);
        }
    }

    /* hole-aware spread floor (rt_set_hole_spread): on an array with a HOLE, a source aimed into it
     * is floored wide instead of rendered as a split image across the hull triangle that closes the
     * hole. Three claims, in order: the floor equals the user having asked for exactly that spread
     * (so the mapping is pinned, not just "something changed"); it engages on a STATIC voice with no
     * position nudge (the pan_gen bump); and it is bit-identical to off wherever the array actually
     * covers the bearing, plus everywhere on the surrounding default grid. */
    {
        memset(bus, 0, sizeof bus);                      /* the barrel is 24-wide: park channels 24-25 */
        static Layout LBAR; make_barrel(&LBAR);
        RtCore* ch = rt_create(8, 4, RATE, LBAR.count);
        CHECK(ch != NULL, "rt_create (hole spread)");
        if (ch) {
            rt_set_layout(ch, &LBAR);                    /* also re-centers the listener on LBAR.ref */
            uint32_t hs = rt_load_sound(ch, WAV, err, sizeof err);
            uint32_t hh = rt_source_create(ch);
            rt_source_play(ch, hh, hs, true);

            /* straight down: the nadir hole. 1 m below the ear point, so atten == 1. */
            const float nad[3] = { LBAR.ref[0], LBAR.ref[1] - 1.f, LBAR.ref[2] };
            rt_source_set_pos(ch, hh, nad[0], nad[1], nad[2]);
            rt_commit(ch); render2(ch); render2(ch);
            double e_off[CH]; for (int k = 0; k < CH; ++k) e_off[k] = chan_energy(k);
            const double l2_off = total_l2();

            /* what the floor SHOULD be at this bearing, straight from hole.c */
            HoleState hst; hole_reset(&hst);
            hole_block(&hst, &LBAR, LBAR.ref, 1u);
            float u_nad[3]; unit_dir(LBAR.ref, nad, u_nad);
            const float want = hole_floor(&hst, u_nad);

            rt_set_hole_spread(ch, 1.0f);                /* the ONLY call: no move, no commit */
            render2(ch); render2(ch);
            double e_on[CH]; for (int k = 0; k < CH; ++k) e_on[k] = chan_energy(k);
            const double l2_on = total_l2();
            double moved = 0, e_tot = 0;
            for (int k = 0; k < CH; ++k) { moved += fabs(e_on[k] - e_off[k]); e_tot += e_off[k]; }
            printf("hole: barrel nadir floor %.3f moves %.1f%% of the energy across channels, "
                   "power %.4f -> %.4f\n", (double)want, 100.0 * moved / e_tot, l2_off, l2_on);
            CHECK(want > 0.25f, "the barrel's nadir bearing derives a real spread floor");
            CHECK(moved > 1e-3, "a STATIC voice re-solves after rt_set_hole_spread (pan_gen)");
            CHECK(l2_off > 0 && fabs(l2_on - l2_off) / l2_off < 0.02,
                  "the floor is constant-power (it widens the image, it does not change level)");

            /* the mapping, pinned: flooring to `want` must render exactly like asking for `want` */
            rt_set_hole_spread(ch, 0.f);
            rt_source_set_spread(ch, hh, want);
            rt_commit(ch); render2(ch); render2(ch);
            double diff = 0, tot = 0;
            for (int k = 0; k < CH; ++k) { diff += fabs(chan_energy(k) - e_on[k]); tot += e_on[k]; }
            CHECK(tot > 0 && diff / tot < 1e-3,
                  "the hole floor renders exactly as bwa_source_set_spread at the derived width");
            rt_source_set_spread(ch, hh, 0.f);

            /* in-coverage bearing: aimed AT a speaker, the knob must change nothing at all */
            const float* sp0 = LBAR.speakers[0].pos;
            rt_source_set_pos(ch, hh, sp0[0], sp0[1], sp0[2]);
            rt_commit(ch); render2(ch); render2(ch);
            double e_cov[CH]; for (int k = 0; k < CH; ++k) e_cov[k] = chan_energy(k);
            rt_set_hole_spread(ch, 1.0f);
            render2(ch); render2(ch);
            double cov_diff = 0;
            for (int k = 0; k < CH; ++k) cov_diff += fabs(chan_energy(k) - e_cov[k]);
            CHECK(cov_diff < 1e-6, "a covered bearing is untouched, even with the knob on");
            rt_source_destroy(ch, hh); rt_commit(ch);
            rt_destroy(ch);
        }
        memset(bus, 0, sizeof bus);
    }

    /* the discriminating other half: the default grid SURROUNDS the listener (speakers at both
     * poles, no holes), so the same knob at full strength must be inert at every bearing. */
    {
        RtCore* cg = rt_create(8, 4, RATE, CH);
        CHECK(cg != NULL, "rt_create (hole spread, no holes)");
        if (cg) {
            uint32_t gs = rt_load_sound(cg, WAV, err, sizeof err);
            uint32_t hg = rt_source_create(cg);
            rt_source_play(cg, hg, gs, true);
            double worst = 0;
            for (int i = 0; i < 24; ++i) {              /* a coarse sweep of bearings, poles included */
                const float y  = 1.f - 2.f * ((float)i + 0.5f) / 24.f;
                const float r  = sqrtf(fmaxf(0.f, 1.f - y * y)), th = (float)i * 2.39996323f;
                rt_set_hole_spread(cg, 0.f);
                rt_source_set_pos(cg, hg, LD.ref[0] + 1.2f * r * cosf(th), LD.ref[1] + 1.2f * y,
                                  LD.ref[2] + 1.2f * r * sinf(th));
                rt_commit(cg); render2(cg); render2(cg);
                double e0[CH]; for (int k = 0; k < CH; ++k) e0[k] = chan_energy(k);
                rt_set_hole_spread(cg, 2.0f);           /* full strength: still nothing to floor */
                render2(cg); render2(cg);
                double d = 0; for (int k = 0; k < CH; ++k) d += fabs(chan_energy(k) - e0[k]);
                if (d > worst) worst = d;
            }
            printf("hole: default grid, worst per-bearing energy change with the knob at 2.0 = %.2e\n", worst);
            CHECK(worst < 1e-6, "a surrounding array is inert under the hole floor (off-by-default parity)");
            rt_source_destroy(cg, hg); rt_commit(cg);
            rt_destroy(cg);
        }
    }

    /* SPCAP live tuning (rt_set_spcap_focus). The point of the panner generation counter: a voice
     * that never moves, in a scene whose listener never moves, must still re-solve when the knob
     * turns. Nothing here nudges a position or commits — remove the counter and this section fails.
     * Also pins the <= 0 sentinel (revert to the layout's derived default). */
    {
        RtCore* cf = rt_create(8, 4, RATE, CH);
        CHECK(cf != NULL, "rt_create (spcap focus)");
        if (cf) {
            rt_set_panner(cf, 1);                            /* 1 = SPCAP */
            uint32_t fs = rt_load_sound(cf, WAV, err, sizeof err);
            uint32_t hf = rt_source_create(cf);
            rt_source_play(cf, hf, fs, true);
            rt_source_set_pos(cf, hf, 0.6f, LD.ref[1] + 0.3f, 1.2f);
            rt_commit(cf); render2(cf); render2(cf);
            double e_def[CH]; for (int k = 0; k < CH; ++k) e_def[k] = chan_energy(k);
            int act_def = active_channels(0.03);

            rt_set_spcap_focus(cf, 40.f, 0.f);               /* the ONLY call: no move, no commit */
            render2(cf); render2(cf);
            int act_tight = active_channels(0.03);
            double moved = 0;
            for (int k = 0; k < CH; ++k) moved += fabs(chan_energy(k) - e_def[k]);
            CHECK(moved > 1e-3, "a STATIC voice re-solves after rt_set_spcap_focus (pan_gen)");
            CHECK(act_tight < act_def, "raising focus concentrates a static source on fewer speakers");

            rt_set_spcap_focus(cf, 2.f, 0.f);                /* broad lobe: more speakers, not fewer */
            render2(cf); render2(cf);
            CHECK(active_channels(0.03) > act_tight, "lowering focus spreads it back out");

            rt_set_spcap_focus(cf, 0.f, 0.f);                /* sentinel: back to the derived default */
            render2(cf); render2(cf);
            double back = 0;
            for (int k = 0; k < CH; ++k) back += fabs(chan_energy(k) - e_def[k]);
            CHECK(back < 1e-3, "focus <= 0 reverts to the geometry-derived default");
            rt_source_destroy(cf, hf); rt_commit(cf);
            rt_destroy(cf);
        }
    }

    /* DBAP direction exponent (rt_set_dbap_direction_exponent). Three pins:
     * (1) p = 1 is bit-identical to never setting it: a scene with spread, an extra listener and a
     *     moving source renders the same bus, sample for sample, on a core that set 1 (and on one
     *     that went to 4 and back to 1, once the ramp block has passed);
     * (2) p = 4 takes the energy off the speakers behind a near-wall listener, through the real
     *     voice solve, and it takes LIVE on a static voice with no move and no commit (pan_gen);
     * (3) the setter's sanitizing: NaN and Inf are dropped, <= 0 reverts to 1, the top clamps to 64.
     * What a single-threaded test cannot catch: rt_render loading the exponent BEFORE it acquires
     * pan_gen. That bites only when the setter runs between the two loads on another thread, so
     * the ordering comment in rt_render is the guard (CLAUDE.md, "Publish-then-flag"). */
    {
        static float b0[CH * N], b1[CH * N], b2[CH * N];
        RtCore* cd[3] = { rt_create(8, 4, RATE, CH), rt_create(8, 4, RATE, CH), rt_create(8, 4, RATE, CH) };
        CHECK(cd[0] && cd[1] && cd[2], "rt_create (dbap exponent parity)");
        if (cd[0] && cd[1] && cd[2]) {
            uint32_t hv[3][2];
            for (int j = 0; j < 3; ++j) {
                rt_set_limiter(cd[j], 0);
                const uint32_t sn = rt_load_sound(cd[j], WAV, err, sizeof err);
                hv[j][0] = rt_source_create(cd[j]); hv[j][1] = rt_source_create(cd[j]);
                rt_source_set_spread(cd[j], hv[j][1], 0.4f);
                rt_source_set_pos(cd[j], hv[j][0], 0.7f, 1.2f, 1.1f);
                rt_source_set_pos(cd[j], hv[j][1], -1.0f, 2.0f, -0.4f);
                const float ex[3] = { 0.5f, 1.5f, -0.5f };
                rt_set_extra_listeners(cd[j], ex, 1);
                rt_source_play(cd[j], hv[j][0], sn, true); rt_source_play(cd[j], hv[j][1], sn, true);
                rt_commit(cd[j]);
            }
            rt_set_dbap_direction_exponent(cd[1], 1.f);
            int same = 1, same_back = 1;
            bwa_timestamp tsd = { 0, 0 };
            for (int b = 0; b < 12; ++b) {
                if (b == 3) rt_set_dbap_direction_exponent(cd[2], 4.f);
                if (b == 6) rt_set_dbap_direction_exponent(cd[2], 1.f);
                for (int j = 0; j < 3; ++j) {   /* the moving source re-solves every block */
                    rt_source_set_pos(cd[j], hv[j][0], 0.7f - 0.1f * (float)b, 1.2f, 1.1f);
                    rt_commit(cd[j]);
                }
                tsd.sample_pos = (uint64_t)b * N;
                rt_render(cd[0], b0, N, &tsd); rt_render(cd[1], b1, N, &tsd); rt_render(cd[2], b2, N, &tsd);
                if (memcmp(b0, b1, sizeof b0) != 0) same = 0;
                if (b >= 7 && memcmp(b0, b2, sizeof b0) != 0) same_back = 0;
            }
            CHECK(same, "dbap exponent: p = 1 renders bit-identical to never setting it");
            CHECK(same_back, "dbap exponent: back to 1 after 4, the render is bit-identical again once the ramp lands");
        }
        for (int j = 0; j < 3; ++j) if (cd[j]) rt_destroy(cd[j]);

        RtCore* cw = rt_create(8, 4, RATE, CH);
        CHECK(cw != NULL, "rt_create (dbap exponent near wall)");
        if (cw) {
            rt_set_limiter(cw, 0);
            /* the listener 0.3 m from the +z wall, facing a source 3 m out past the far (-z) wall.
             * "Behind" = the speakers on the listener's side of the plane through it, normal to the
             * source bearing: those are the ones a soft cardioid leaks onto. */
            const float lis[3] = { 0.f, 1.5f, 1.2f }, q[4] = { 0, 0, 0, 1 }, src[3] = { 0.f, 1.5f, -4.5f };
            rt_set_listener(cw, lis, q);
            const uint32_t sw = rt_load_sound(cw, WAV, err, sizeof err);
            const uint32_t hw = rt_source_create(cw);
            rt_source_set_pos(cw, hw, src[0], src[1], src[2]);
            rt_source_play(cw, hw, sw, true);
            rt_commit(cw);
            #define BEHIND_FRAC(out) do { double eb = 0, et = 0; \
                for (int s = 0; s < CH; ++s) { \
                    const float* sp = LD.speakers[s].pos; \
                    const double dot = (sp[0]-lis[0])*(src[0]-lis[0]) + (sp[1]-lis[1])*(src[1]-lis[1]) + (sp[2]-lis[2])*(src[2]-lis[2]); \
                    double e = 0; for (int i = 0; i < N; ++i) e += (double)bus[(size_t)s*N+i] * bus[(size_t)s*N+i]; \
                    et += e; if (dot < 0) eb += e; } \
                (out) = et > 0 ? eb / et : -1.0; } while (0)
            render2(cw); render2(cw);
            double f1; BEHIND_FRAC(f1);
            rt_set_dbap_direction_exponent(cw, 4.f);         /* the ONLY call: no move, no commit */
            render2(cw); render2(cw);
            double f4; BEHIND_FRAC(f4);
            rt_set_dbap_direction_exponent(cw, 0.f);         /* <= 0: back to the cardioid */
            render2(cw); render2(cw);
            double fb; BEHIND_FRAC(fb);
            #undef BEHIND_FRAC
            char msg[200];
            snprintf(msg, sizeof msg, "dbap exponent: p = 4 takes the energy off the speakers behind a near-wall listener, live "
                     "(behind share %.2f dB at p = 1, %.2f dB at p = 4, %.2f dB back at the default)",
                     10.0 * log10(f1), 10.0 * log10(f4), 10.0 * log10(fb));
            CHECK(f1 > 0.0 && f4 > 0.0 && 10.0 * log10(f1 / f4) > 6.0 && fabs(fb - f1) < 1e-9 * f1, msg);

            /* the setter's own sanitizing, read back */
            rt_set_dbap_direction_exponent(cw, 4.f);
            rt_set_dbap_direction_exponent(cw, NAN);
            const float pn = rt_get_dbap_direction_exponent(cw);
            rt_set_dbap_direction_exponent(cw, INFINITY);
            const float pi_ = rt_get_dbap_direction_exponent(cw);
            rt_set_dbap_direction_exponent(cw, 3.0e38f);
            const float pbig = rt_get_dbap_direction_exponent(cw);
            rt_set_dbap_direction_exponent(cw, -2.f);
            const float pneg = rt_get_dbap_direction_exponent(cw);
            snprintf(msg, sizeof msg, "dbap exponent: NaN and Inf are dropped, 3e38 clamps to 64, <= 0 reverts to 1 "
                     "(after NaN %g, after Inf %g, 3e38 -> %g, -2 -> %g)", pn, pi_, pbig, pneg);
            CHECK(pn == 4.f && pi_ == 4.f && pbig == 64.f && pneg == 1.f, msg);
            rt_destroy(cw);
        }
    }

    /* metric source size (bwa_source_set_size): the rendered width is the angle the radius subtends
     * from the listener — a source that engulfs the listener is fully wide, the SAME physical size
     * narrows with distance, and size 0 restores the point solve. */
    {
        RtCore* cz = rt_create(8, 4, RATE, CH);
        CHECK(cz != NULL, "rt_create (source size)");
        if (cz) {
            uint32_t zs = rt_load_sound(cz, WAV, err, sizeof err);
            uint32_t hz = rt_source_create(cz);
            rt_source_play(cz, hz, zs, true);
            const float* sp7 = LD.speakers[7].pos;
            const float qz[4] = { 0, 0, 0, 1 };
            const float lz[3] = { sp7[0] - 0.5f, sp7[1], sp7[2] };
            rt_set_listener(cz, lz, qz);                 /* 0.5 m from speaker 7 */
            set_pos_spk(cz, hz, 7);                      /* source at the speaker: concentrated point */
            rt_commit(cz); render2(cz);
            int act_point = active_channels(0.03);
            rt_source_set_size(cz, hz, 1.0f);            /* radius 1 m > dist 0.5 m: engulfed */
            rt_commit(cz); render2(cz);
            int act_engulfed = active_channels(0.03);
            CHECK(act_engulfed > act_point + 2, "a source that engulfs the listener goes fully wide");
            rt_source_set_pos(cz, hz, lz[0] + 4.0f, sp7[1], sp7[2]);   /* same 1 m radius, 4 m away */
            rt_commit(cz); render2(cz); render2(cz);
            int act_far = active_channels(0.03);
            CHECK(act_far < act_engulfed, "the same physical size subtends less at distance (narrows)");
            rt_source_set_size(cz, hz, 0.f);             /* back to a point */
            set_pos_spk(cz, hz, 7);
            rt_commit(cz); render2(cz); render2(cz);
            int act_back = active_channels(0.03);
            CHECK(abs(act_back - act_point) <= 1, "size 0 restores the point solve");
            rt_source_destroy(cz, hz); rt_commit(cz);
            rt_destroy(cz);
        }
    }

    /* equal-loudness distance compensation (bwa_source_set_loudness_comp): at -12 dB of distance
     * attenuation a 100 Hz tone gains ~ +4.5 dB of shelf (0.4 dB/dB, below the 250 Hz corner);
     * a 5 kHz tone is untouched; opt-out ramps back to flat. */
    {
        RtCore* cl = rt_create(8, 4, RATE, CH);
        CHECK(cl != NULL, "rt_create (loudness comp)");
        if (cl) {
            const char* LW = "bwa_rt_ldc100.wav";
            if (write_sine_wav(LW, 100.0, 4800)) {
                uint32_t sl = rt_load_sound(cl, LW, err, sizeof err);
                uint32_t hl = rt_source_create(cl);
                rt_source_play(cl, hl, sl, true);
                rt_source_set_pos(cl, hl, 4.0f, 1.5f, 0.f);  /* 4 m: atten = 1/4 = -12 dB (ref 1 m, rolloff 1) */
                rt_commit(cl);
                for (int b = 0; b < 4; ++b) render2(cl);
                double l2_off = 0; for (int b = 0; b < 4; ++b) { render2(cl); l2_off += total_l2(); }
                rt_source_set_loudness_comp(cl, hl, true);
                for (int b = 0; b < 8; ++b) render2(cl);     /* ramp + shelf settle */
                double l2_on = 0; for (int b = 0; b < 4; ++b) { render2(cl); l2_on += total_l2(); }
                double boost_db = 20.0 * log10(l2_on / l2_off);
                printf("ldc: 100 Hz boost at -12 dB atten = %.2f dB (want ~4.5)\n", boost_db);
                CHECK(boost_db > 3.2 && boost_db < 5.6, "LF shelf tracks the attenuation (~0.4 dB/dB)");
                rt_source_set_loudness_comp(cl, hl, false);
                for (int b = 0; b < 8; ++b) render2(cl);
                double l2_back = 0; for (int b = 0; b < 4; ++b) { render2(cl); l2_back += total_l2(); }
                CHECK(fabs(20.0 * log10(l2_back / l2_off)) < 0.3, "opt-out ramps back to flat");
                rt_source_destroy(cl, hl); rt_commit(cl);

                const char* HW2 = "bwa_rt_ldc5k.wav";         /* HF: the shelf must not touch it */
                if (write_sine_wav(HW2, 5000.0, 4800)) {
                    uint32_t sh = rt_load_sound(cl, HW2, err, sizeof err);
                    uint32_t hh = rt_source_create(cl);
                    rt_source_play(cl, hh, sh, true);
                    rt_source_set_pos(cl, hh, 4.0f, 1.5f, 0.f);
                    rt_commit(cl);
                    for (int b = 0; b < 4; ++b) render2(cl);
                    double h_off = 0; for (int b = 0; b < 4; ++b) { render2(cl); h_off += total_l2(); }
                    rt_source_set_loudness_comp(cl, hh, true);
                    for (int b = 0; b < 8; ++b) render2(cl);
                    double h_on = 0; for (int b = 0; b < 4; ++b) { render2(cl); h_on += total_l2(); }
                    CHECK(fabs(20.0 * log10(h_on / h_off)) < 0.8, "the shelf leaves HF content alone");
                    rt_source_destroy(cl, hh); rt_commit(cl);
                    remove(HW2);
                } else CHECK(0, "write 5 kHz sine (ldc)");
                remove(LW);
            } else CHECK(0, "write 100 Hz sine (ldc)");
            rt_destroy(cl);
        }
    }

    /* near-field proximity boost (bwa_source_set_proximity): the near mirror of loudness comp — at
     * 0.25 m the LF shelf sits at ~ +4.2 dB (6 dB * (1 - dist/1 m) through the ~300 Hz corner); a
     * 5 kHz tone is untouched; a source outside the 1 m radius gets nothing; opt-out ramps flat. */
    {
        RtCore* cn = rt_create(8, 4, RATE, CH);
        CHECK(cn != NULL, "rt_create (proximity)");
        if (cn) {
            /* a full-scale sine 0.25 m from the listener rides the -1 dBFS output limiter, which
             * would eat part of the boost (and its ~120 ms release would smear the comparisons) —
             * take protection out of the measurement */
            rt_set_limiter(cn, 0);
            const char* NW = "bwa_rt_nf100.wav";
            if (write_sine_wav(NW, 100.0, 4800)) {
                uint32_t sn = rt_load_sound(cn, NW, err, sizeof err);
                uint32_t hn = rt_source_create(cn);
                rt_source_play(cn, hn, sn, true);
                rt_source_set_pos(cn, hn, LD.ref[0] + 0.25f, LD.ref[1], LD.ref[2]);   /* arm's length */
                rt_commit(cn);
                for (int b = 0; b < 4; ++b) render2(cn);
                double l2_off = 0; for (int b = 0; b < 4; ++b) { render2(cn); l2_off += total_l2(); }
                rt_source_set_proximity(cn, hn, true);
                for (int b = 0; b < 8; ++b) render2(cn);     /* ramp + shelf settle */
                double l2_on = 0; for (int b = 0; b < 4; ++b) { render2(cn); l2_on += total_l2(); }
                double boost_db = 20.0 * log10(l2_on / l2_off);
                printf("nf: 100 Hz boost at 0.25 m = %.2f dB (want ~4.2)\n", boost_db);
                CHECK(boost_db > 3.0 && boost_db < 5.6, "the proximity shelf boosts LF at arm's length");
                rt_source_set_proximity(cn, hn, false);
                for (int b = 0; b < 8; ++b) render2(cn);
                double l2_back = 0; for (int b = 0; b < 4; ++b) { render2(cn); l2_back += total_l2(); }
                CHECK(fabs(20.0 * log10(l2_back / l2_off)) < 0.3, "opt-out ramps back to flat");
                /* outside the radius: nothing (this is the near HALF of distance, not a fixed EQ) */
                rt_source_set_pos(cn, hn, LD.ref[0] + 2.0f, LD.ref[1], LD.ref[2]);
                rt_commit(cn);
                for (int b = 0; b < 4; ++b) render2(cn);
                double f_off = 0; for (int b = 0; b < 4; ++b) { render2(cn); f_off += total_l2(); }
                rt_source_set_proximity(cn, hn, true);
                for (int b = 0; b < 8; ++b) render2(cn);
                double f_on = 0; for (int b = 0; b < 4; ++b) { render2(cn); f_on += total_l2(); }
                CHECK(fabs(20.0 * log10(f_on / f_off)) < 0.3, "no boost outside the ~1 m near field");
                rt_source_destroy(cn, hn); rt_commit(cn);
                remove(NW);
            } else CHECK(0, "write 100 Hz sine (nf)");
            const char* NH = "bwa_rt_nf5k.wav";              /* HF: the shelf must not touch it */
            if (write_sine_wav(NH, 5000.0, 4800)) {
                uint32_t s5 = rt_load_sound(cn, NH, err, sizeof err);
                uint32_t h5 = rt_source_create(cn);
                rt_source_play(cn, h5, s5, true);
                rt_source_set_pos(cn, h5, LD.ref[0] + 0.25f, LD.ref[1], LD.ref[2]);
                rt_commit(cn);
                for (int b = 0; b < 4; ++b) render2(cn);
                double h_off = 0; for (int b = 0; b < 4; ++b) { render2(cn); h_off += total_l2(); }
                rt_source_set_proximity(cn, h5, true);
                for (int b = 0; b < 8; ++b) render2(cn);
                double h_on = 0; for (int b = 0; b < 4; ++b) { render2(cn); h_on += total_l2(); }
                CHECK(fabs(20.0 * log10(h_on / h_off)) < 0.8, "the proximity shelf leaves HF content alone");
                rt_source_destroy(cn, h5); rt_commit(cn);
                remove(NH);
            } else CHECK(0, "write 5 kHz sine (nf)");
            rt_destroy(cn);
        }
    }

    /* MANUAL directivity (rt_source_set_directivity_manual — bwa_source_set_directivity's no-sim
     * path): the audio thread evaluates the weighted dipole toward the active listener, per block.
     * A cardioid facing away nulls; facing toward passes at full level; a figure-8 broadside nulls;
     * weight 0 disables; the readback reports the manual gain (dir_pub). */
    {
        RtCore* cd = rt_create(8, 4, RATE, CH);
        CHECK(cd != NULL, "rt_create (manual directivity)");
        if (cd) {
            uint32_t sd = rt_load_sound(cd, WAV, err, sizeof err);
            uint32_t hd = rt_source_create(cd);
            rt_source_play(cd, hd, sd, true);
            rt_source_set_pos(cd, hd, LD.ref[0], LD.ref[1], LD.ref[2] + 2.f);   /* 2 m ahead */
            rt_commit(cd);
            render2(cd); render2(cd);
            double e_base = total_energy();
            CHECK(e_base > 0.0, "baseline renders");
            /* cardioid facing AWAY (forward +z, listener at -z): cos = -1 -> |0.5 - 0.5| = 0 */
            rt_source_set_directivity_manual(cd, hd, (const float[3]){ 0.f, 0.f, 1.f }, 0.5f, 1.f);
            render2(cd); render2(cd); render2(cd);
            double e_away = total_energy();
            CHECK(e_away < 0.05 * e_base, "a cardioid facing away nulls the source");
            CHECK(rt_get_directivity(cd, hd) < 0.05f, "readback reports the manual null");
            /* cardioid facing TOWARD: cos = +1 -> full */
            rt_source_set_directivity_manual(cd, hd, (const float[3]){ 0.f, 0.f, -1.f }, 0.5f, 1.f);
            render2(cd); render2(cd); render2(cd);
            double e_toward = total_energy();
            CHECK(fabs(e_toward - e_base) < 0.1 * e_base, "a cardioid facing the listener passes at full level");
            CHECK(fabsf(rt_get_directivity(cd, hd) - 1.f) < 0.05f, "readback reports on-axis");
            /* figure-8 broadside (forward +x, listener at -z): cos = 0 -> |1 - 1 + 0| = 0 */
            rt_source_set_directivity_manual(cd, hd, (const float[3]){ 1.f, 0.f, 0.f }, 1.f, 1.f);
            render2(cd); render2(cd); render2(cd);
            double e_side = total_energy();
            CHECK(e_side < 0.05 * e_base, "a figure-8 broadside nulls the source");
            /* weight 0 disables the pattern entirely (back to omni) */
            rt_source_set_directivity_manual(cd, hd, (const float[3]){ 1.f, 0.f, 0.f }, 0.f, 1.f);
            render2(cd); render2(cd);
            double e_off = total_energy();
            CHECK(fabs(e_off - e_base) < 0.1 * e_base, "weight 0 disables the pattern");
            CHECK(fabsf(rt_get_directivity(cd, hd) - 1.f) < 1e-6f,
                  "readback clears with the pattern (no stale dipole gain)");
            /* The dead-handle window: the mixer clears dir_pub when it consumes CMD_SRC_DESTROY,
             * which is a block away, so a read taken BEFORE the next render can only be answered by
             * the control-side handle table. Re-arm a deep null first so the margin is real (a
             * readback that trusts the publish reports ~0, a correct one reports omni = 1). */
            rt_source_set_directivity_manual(cd, hd, (const float[3]){ 0.f, 0.f, 1.f }, 0.5f, 1.f);
            render2(cd); render2(cd); render2(cd);
            CHECK(rt_get_directivity(cd, hd) < 0.05f, "re-armed null publishes before the destroy");
            rt_source_destroy(cd, hd);                 /* no render: the publish still names hd */
            CHECK(fabsf(rt_get_directivity(cd, hd) - 1.f) < 1e-6f,
                  "a destroyed handle reads omni BEFORE the next block");
            rt_commit(cd);
            rt_destroy(cd);
        }
    }

    /* multi-listener compromise (rt_set_extra_listeners): one listener west of a centered source
     * biases the render east (DBAP weights the source's bearing); adding a mirrored second listener
     * makes the compromise SYMMETRIC at unchanged total power; clearing restores the bias. */
    {
        RtCore* cm = rt_create(8, 4, RATE, CH);
        CHECK(cm != NULL, "rt_create (multi-listener)");
        if (cm) {
            uint32_t sm = rt_load_sound(cm, WAV, err, sizeof err);
            uint32_t hm = rt_source_create(cm);
            rt_source_play(cm, hm, sm, true);
            rt_source_set_pos(cm, hm, 0.f, 1.5f, 0.f);       /* the array center */
            const float qid2[4] = { 0, 0, 0, 1 };
            rt_set_listener(cm, (const float[3]){ -1.f, 1.5f, 0.f }, qid2);
            rt_commit(cm); render2(cm);
            #define SIDE_E(SGN, OUT) do {                                                  \
                double e_ = 0;                                                             \
                for (int ch_ = 0; ch_ < CH; ++ch_)                                         \
                    if ((SGN) * LD.speakers[ch_].pos[0] > 1.f) e_ += chan_energy(ch_);     \
                (OUT) = e_;                                                                \
            } while (0)
            double epx, enx;
            SIDE_E(+1, epx); SIDE_E(-1, enx);
            double l2_single = total_l2();
            CHECK(epx > enx * 1.15, "single listener west of the source biases the render east");
            const float exl[3] = { 1.f, 1.5f, 0.f };         /* the mirrored second occupant */
            rt_set_extra_listeners(cm, exl, 1);
            rt_commit(cm); render2(cm); render2(cm);
            double epx2, enx2;
            SIDE_E(+1, epx2); SIDE_E(-1, enx2);
            double l2_multi = total_l2();
            CHECK(fabs(epx2 - enx2) / (epx2 + enx2) < 0.08,
                  "mirrored second listener makes the compromise symmetric (energy mean)");
            CHECK(fabs(20.0 * log10(l2_multi / l2_single)) < 1.0,
                  "compromise panning preserves total power");
            rt_set_extra_listeners(cm, NULL, 0);             /* back to single-listener panning */
            rt_commit(cm); render2(cm); render2(cm);
            double epx3, enx3;
            SIDE_E(+1, epx3); SIDE_E(-1, enx3);
            CHECK(epx3 > enx3 * 1.15, "clearing the extras restores single-listener panning");
            #undef SIDE_E
            rt_source_destroy(cm, hm); rt_commit(cm);
            rt_destroy(cm);
        }
    }

    /* pitch (bwa_source_set_pitch): a looping 1 kHz sine at rate 2 doubles its zero-crossing count,
     * at rate 0.5 halves it; rate 1 is the untouched integer path. */
    {
        RtCore* cz = rt_create(8, 4, RATE, CH);
        CHECK(cz != NULL, "rt_create (pitch)");
        if (cz) {
            const char* PW2 = "bwa_rt_pitch1k.wav";
            if (write_sine_wav(PW2, 1000.0, 4800)) {           /* integer cycles: seamless loop */
                enum { KB = 8 };
                static float mono[KB * N];
                uint32_t sp2 = rt_load_sound(cz, PW2, err, sizeof err);
                uint32_t hp2 = rt_source_create(cz);
                rt_source_play(cz, hp2, sp2, true);
                rt_source_set_pos(cz, hp2, 0.f, 1.5f, 0.f);
                rt_commit(cz); render2(cz);
                render_capture_mono(cz, mono, KB);
                int zc1 = count_zc(mono, KB * N);
                rt_source_set_pitch(cz, hp2, 2.0f);
                render2(cz); render2(cz);                      /* glide lands within a block; settle */
                render_capture_mono(cz, mono, KB);
                int zc2 = count_zc(mono, KB * N);
                rt_source_set_pitch(cz, hp2, 0.5f);
                render2(cz); render2(cz);
                render_capture_mono(cz, mono, KB);
                int zch = count_zc(mono, KB * N);
                printf("pitch: zc x1=%d x2=%d x0.5=%d\n", zc1, zc2, zch);
                CHECK(zc1 > 60, "baseline tone renders");
                CHECK(fabs((double)zc2 / zc1 - 2.0) < 0.12, "pitch 2.0 doubles the frequency");
                CHECK(fabs((double)zch / zc1 - 0.5) < 0.06, "pitch 0.5 halves the frequency");
                rt_source_destroy(cz, hp2); rt_commit(cz);
                remove(PW2);
            } else CHECK(0, "write 1 kHz sine (pitch)");
            rt_destroy(cz);
        }
    }

    /* bed rotation (bwa_bed_set_orientation yaw-only): a plane-wave bed from room +z, yawed +pi/2,
     * re-localizes on the +x wall at conserved level — the closed-form yaw SH rotation, glided. */
    {
        RtCore* cr = rt_create(8, 4, RATE, CH);
        CHECK(cr != NULL, "rt_create (bed rotation)");
        if (cr) {
            const char* BW2 = "bwa_rt_bed_rot.wav";
            if (write_ambix4_noise_wav(BW2, 1.f, 0.f, 0.f, 1.f, 8 * N)) {
                uint32_t sb = rt_load_ambix(cr, BW2, err, sizeof err);
                uint32_t hb = rt_source_create(cr);
                rt_source_play(cr, hb, sb, true);
                rt_commit(cr);
                for (int b = 0; b < 8; ++b) render2(cr);
                int    a0  = argmax_channel();
                double l0  = total_l2();
                CHECK(LD.speakers[a0].pos[2] > 1.0f, "unrotated plane wave lands on the +z wall");
                rt_bed_set_orientation(cr, hb, 1.5707963f, 0.f, 0.f);  /* +90° yaw: field turns toward room +x */
                for (int b = 0; b < 80; ++b) render2(cr);      /* glide (0.25 s at 1 turn/s) + settle */
                int    a1 = argmax_channel();
                double l1 = total_l2();
                CHECK(LD.speakers[a1].pos[0] > 1.0f && fabsf(LD.speakers[a1].pos[2]) < 1.0f,
                      "rotated +90 deg: the field re-localizes on the +x wall");
                CHECK(fabs(20.0 * log10(l1 / l0)) < 1.5, "rotation conserves level (orthogonal transform)");
                rt_source_destroy(cr, hb); rt_commit(cr);
                remove(BW2);
            } else CHECK(0, "write rotation bed");
            rt_destroy(cr);
        }
    }

    /* bed orientation (bwa_bed_set_orientation): pitch +90 deg tilts a front plane wave to the
     * CEILING at conserved level (the full Ivanic-Ruedenberg matrix path), and steering back to a
     * yaw-only pose re-localizes on the +x wall — the matrix -> phasor handoff is seamless. */
    {
        RtCore* co = rt_create(8, 4, RATE, CH);
        CHECK(co != NULL, "rt_create (bed orientation)");
        if (co) {
            const char* BW3 = "bwa_rt_bed_ori.wav";
            if (write_ambix4_noise_wav(BW3, 1.f, 0.f, 0.f, 1.f, 8 * N)) {
                uint32_t sb = rt_load_ambix(co, BW3, err, sizeof err);
                uint32_t hb = rt_source_create(co);
                rt_source_play(co, hb, sb, true);
                rt_commit(co);
                for (int b = 0; b < 8; ++b) render2(co);
                double l0 = total_l2();
                rt_bed_set_orientation(co, hb, 0.f, 1.5707963f, 0.f);   /* front tilts up */
                for (int b = 0; b < 80; ++b) render2(co);               /* glide (0.25 s) + settle */
                int    a1 = argmax_channel();
                double l1 = total_l2();
                CHECK(LD.speakers[a1].pos[1] > 2.0f && fabsf(LD.speakers[a1].pos[0]) < 1.0f &&
                      fabsf(LD.speakers[a1].pos[2]) < 1.0f,
                      "pitch +90 deg: the field re-localizes on the ceiling");
                CHECK(fabs(20.0 * log10(l1 / l0)) < 1.5, "full rotation conserves level (orthogonal blocks)");
                rt_bed_set_orientation(co, hb, 1.5707963f, 0.f, 0.f);   /* back to yaw-only: phasor handoff */
                for (int b = 0; b < 120; ++b) render2(co);
                int    a2 = argmax_channel();
                double l2 = total_l2();
                CHECK(LD.speakers[a2].pos[0] > 1.0f && fabsf(LD.speakers[a2].pos[2]) < 1.0f,
                      "settling to yaw-only lands on the +x wall (matrix -> phasor handoff)");
                CHECK(fabs(20.0 * log10(l2 / l0)) < 1.5, "level still conserved after the handoff");
                rt_source_destroy(co, hb); rt_commit(co);
                remove(BW3);
            } else CHECK(0, "write orientation bed");
            rt_destroy(co);
        }
    }

    /* max-rE bed weighting (bwa_set_max_re): for a plane-wave FOA bed the matrix decode's REAR
     * hemisphere is pure sidelobe — the taper must shrink its share of the energy at ~unchanged
     * total level (diffuse-normalized weights), and toggling back restores the raw decode. */
    {
        RtCore* cm = rt_create(8, 4, RATE, CH);
        CHECK(cm != NULL, "rt_create (max-rE)");
        if (cm) {
            const char* BW4 = "bwa_rt_bed_re.wav";
            if (write_ambix4_noise_wav(BW4, 1.f, 0.f, 0.f, 1.f, 8 * N)) {   /* plane wave from room +z */
                uint32_t sb = rt_load_ambix(cm, BW4, err, sizeof err);
                uint32_t hb = rt_source_create(cm);
                rt_source_play(cm, hb, sb, true);
                rt_commit(cm);
                for (int b = 0; b < 8; ++b) render2(cm);
                #define REAR_SHARE(OUT) do { double r_ = 0, t_ = 0;                     \
                    for (int ch_ = 0; ch_ < CH; ++ch_) { double e_ = chan_energy(ch_);  \
                        t_ += e_; if (LD.speakers[ch_].pos[2] < LD.ref[2] - 0.5f) r_ += e_; } \
                    (OUT) = t_ > 0 ? r_ / t_ : 1.0; } while (0)
                double share_off, share_on, share_back, l_off, l_on;
                /* Set the A-side EXPLICITLY. The engine default is max-rE ON, and a test that reads
                 * its baseline from whatever the default happens to be measures nothing the day that
                 * default moves. */
                rt_set_max_re(cm, 0);
                for (int b = 0; b < 8; ++b) render2(cm);
                REAR_SHARE(share_off); l_off = total_l2();
                rt_set_max_re(cm, 1);
                for (int b = 0; b < 8; ++b) render2(cm);     /* re_mix crossfades within a block */
                REAR_SHARE(share_on); l_on = total_l2();
                printf("max-rE: rear share %.3f -> %.3f\n", share_off, share_on);
                CHECK(share_on < 0.6 * share_off, "max-rE shrinks the rear-hemisphere sidelobes");
                CHECK(fabs(20.0 * log10(l_on / l_off)) < 2.0, "max-rE keeps the level (energy-normalized weights)");
                rt_set_max_re(cm, 0);
                for (int b = 0; b < 8; ++b) render2(cm);
                REAR_SHARE(share_back);
                CHECK(fabs(share_back - share_off) < 0.05, "max-rE off restores the raw decode (A/B round trip)");
                #undef REAR_SHARE
                rt_source_destroy(cm, hb); rt_commit(cm);
                remove(BW4);
            } else CHECK(0, "write max-rE bed");
            rt_destroy(cm);
        }
    }

    /* band-split max-rE (bwa_set_max_re_split): with the split on, the taper acts only ABOVE the
     * 700 Hz crossover — a LOW tone's speaker distribution stays (nearly) the raw decode's while a
     * HIGH tone's matches the broadband taper's. Tones at 187.5 Hz / 6 kHz (integer cycles per
     * 8-block loop; the one-pole crossover leaks ~7% LF energy into the high band, so "nearly" =
     * much closer to raw than the broadband taper is, ratio-asserted). */
    {
        RtCore* cs = rt_create(8, 4, RATE, CH);
        CHECK(cs != NULL, "rt_create (max-rE split)");
        if (cs) {
            const char* BLO = "bwa_rt_bed_relo.wav", *BHI = "bwa_rt_bed_rehi.wav";
            if (write_ambix4_sine_wav(BLO, 1.f, 0.f, 0.f, 1.f, 187.5, 8 * N) &&
                write_ambix4_sine_wav(BHI, 1.f, 0.f, 0.f, 1.f, 6000.0, 8 * N)) {
                uint32_t slo = rt_load_ambix(cs, BLO, err, sizeof err);
                uint32_t shi = rt_load_ambix(cs, BHI, err, sizeof err);
                uint32_t hb  = rt_source_create(cs);
                bwa_timestamp tsb = { 0, 0 };
                double D[3][CH];                     /* [config][ch]: normalized loop-energy distribution */
                #define BED_DIST(OUT) do { double t_ = 0;                                   \
                    for (int b_ = 0; b_ < 6; ++b_) rt_render(cs, bus, N, &tsb);   /* settle */ \
                    for (int ch_ = 0; ch_ < CH; ++ch_) (OUT)[ch_] = 0.0;                    \
                    for (int b_ = 0; b_ < 8; ++b_) {                            /* one loop */ \
                        rt_render(cs, bus, N, &tsb);                                        \
                        for (int ch_ = 0; ch_ < CH; ++ch_) (OUT)[ch_] += chan_energy(ch_);  \
                    }                                                                       \
                    for (int ch_ = 0; ch_ < CH; ++ch_) t_ += (OUT)[ch_];                    \
                    for (int ch_ = 0; ch_ < CH; ++ch_) (OUT)[ch_] /= (t_ > 0 ? t_ : 1.0);   \
                } while (0)
                #define DIST_LINF(A, B, OUT) do { double m_ = 0;                            \
                    for (int ch_ = 0; ch_ < CH; ++ch_) { double d_ = fabs((A)[ch_] - (B)[ch_]); \
                        if (d_ > m_) m_ = d_; } (OUT) = m_; } while (0)
                for (int tone = 0; tone < 2; ++tone) {
                    rt_set_max_re(cs, 0); rt_set_max_re_split(cs, 0);
                    rt_source_play(cs, hb, tone ? shi : slo, true);
                    rt_commit(cs);
                    BED_DIST(D[0]);                                  /* raw decode */
                    rt_set_max_re(cs, 1);
                    BED_DIST(D[1]);                                  /* broadband taper */
                    rt_set_max_re_split(cs, 1);
                    BED_DIST(D[2]);                                  /* band-split taper */
                    double d_bb, d_sp;
                    DIST_LINF(D[1], D[0], d_bb);                     /* broadband vs raw */
                    DIST_LINF(D[2], tone ? D[1] : D[0], d_sp);       /* split vs its own reference */
                    printf("re-split %s: broadband-vs-raw %.4f  split-vs-%s %.4f\n",
                           tone ? "hi" : "lo", d_bb, tone ? "broadband" : "raw", d_sp);
                    if (tone) CHECK(d_sp < 0.25 * d_bb, "high tone: the split taper matches the broadband taper");
                    else      CHECK(d_bb > 0.01 && d_sp < 0.4 * d_bb,
                                    "low tone: the split leaves the raw (rV-optimal) decode in place");
                }
                #undef BED_DIST
                #undef DIST_LINF
                rt_set_max_re(cs, 0); rt_set_max_re_split(cs, 0);
                rt_source_destroy(cs, hb); rt_commit(cs);
                remove(BLO); remove(BHI);
            } else CHECK(0, "write split-re beds");
            rt_destroy(cs);
        }
    }

    /* anisotropic extent (bwa_source_set_extent): a WIDE-FLAT source (width 1, height 0) keeps its
     * energy in the horizontal band around the source — its vertical spill is well under the
     * isotropic spread's — and a TALL-THIN one (0, 1) reverses that; equal extents ARE the isotropic
     * spread (identical solve path). MDAP + lobe modes (spectral shares the same ellipse). */
    {
        RtCore* ce = rt_create(8, 4, RATE, CH);
        CHECK(ce != NULL, "rt_create (extent)");
        if (ce) {
            const char* NW4 = "bwa_rt_extnoise.wav";
            if (write_noise_wav(NW4, 8 * N)) {
                uint32_t nf = rt_load_sound(ce, NW4, err, sizeof err);
                uint32_t hx = rt_source_create(ce);
                rt_source_play(ce, hx, nf, true);
                rt_source_set_pos(ce, hx, 1.5f, 1.5f, 0.f);          /* the +x wall's center speaker */
                bwa_timestamp tse = { 0, 0 };
                /* vertical spill: energy on speakers OFF the source's horizontal plane (y != 1.5) */
                #define VSPILL(OUT) do { double v_ = 0, t_ = 0;                                \
                    for (int b_ = 0; b_ < 4; ++b_) rt_render(ce, bus, N, &tse);   /* settle */  \
                    for (int b_ = 0; b_ < 8; ++b_) {                              /* one loop */ \
                        rt_render(ce, bus, N, &tse);                                           \
                        for (int ch_ = 0; ch_ < CH; ++ch_) { double e_ = chan_energy(ch_);     \
                            t_ += e_; if (fabs(LD.speakers[ch_].pos[1] - 1.5f) > 0.1f) v_ += e_; } \
                    }                                                                          \
                    (OUT) = t_ > 0 ? v_ / t_ : 0.0; } while (0)
                for (int mode = 0; mode <= 1; ++mode) {              /* lobe, MDAP */
                    rt_set_spread_mode(ce, mode);
                    double sp_iso, sp_flat, sp_tall;
                    rt_source_set_spread(ce, hx, 1.f);   rt_commit(ce); VSPILL(sp_iso);
                    rt_source_set_extent(ce, hx, 1.f, 0.f); rt_commit(ce); VSPILL(sp_flat);
                    rt_source_set_extent(ce, hx, 0.f, 1.f); rt_commit(ce); VSPILL(sp_tall);
                    printf("extent mode %d: vspill iso %.3f flat %.3f tall %.3f\n",
                           mode, sp_iso, sp_flat, sp_tall);
                    CHECK(sp_flat < 0.6 * sp_iso, "wide-flat extent keeps energy near the horizontal plane");
                    CHECK(sp_tall > sp_iso * 0.9, "tall-thin extent keeps (or grows) the vertical share");
                }
                /* equal extents = the isotropic spread, same solve path (bit-exact distributions) */
                {
                    rt_set_spread_mode(ce, 1);
                    double da[CH], db[CH];
                    rt_source_set_spread(ce, hx, 0.7f); rt_commit(ce);
                    { double t_ = 0; for (int b_ = 0; b_ < 4; ++b_) rt_render(ce, bus, N, &tse);
                      for (int ch_ = 0; ch_ < CH; ++ch_) da[ch_] = 0.0;
                      for (int b_ = 0; b_ < 8; ++b_) { rt_render(ce, bus, N, &tse);
                          for (int ch_ = 0; ch_ < CH; ++ch_) da[ch_] += chan_energy(ch_); }
                      for (int ch_ = 0; ch_ < CH; ++ch_) t_ += da[ch_];
                      for (int ch_ = 0; ch_ < CH; ++ch_) da[ch_] /= (t_ > 0 ? t_ : 1.0); }
                    rt_source_set_extent(ce, hx, 0.7f, 0.7f); rt_commit(ce);
                    { double t_ = 0; for (int b_ = 0; b_ < 4; ++b_) rt_render(ce, bus, N, &tse);
                      for (int ch_ = 0; ch_ < CH; ++ch_) db[ch_] = 0.0;
                      for (int b_ = 0; b_ < 8; ++b_) { rt_render(ce, bus, N, &tse);
                          for (int ch_ = 0; ch_ < CH; ++ch_) db[ch_] += chan_energy(ch_); }
                      for (int ch_ = 0; ch_ < CH; ++ch_) t_ += db[ch_];
                      for (int ch_ = 0; ch_ < CH; ++ch_) db[ch_] /= (t_ > 0 ? t_ : 1.0); }
                    double dmax = 0;
                    for (int ch_ = 0; ch_ < CH; ++ch_) { double d_ = fabs(da[ch_] - db[ch_]); if (d_ > dmax) dmax = d_; }
                    CHECK(dmax < 1e-6, "equal extents render exactly as the isotropic spread");
                }
                #undef VSPILL
                rt_set_spread_mode(ce, 0);
                rt_source_destroy(ce, hx); rt_commit(ce);
                remove(NW4);
            } else CHECK(0, "write extent noise wav");
            rt_destroy(ce);
        }
    }

    /* asset metadata (rt_sound_frames / rt_sound_channels) + the per-source attenuation override
     * (rt_source_set_attenuation): metadata reports what load stored — streamed assets report the
     * decoder's file length; the override swaps the LAYOUT distance curve for the source's own,
     * applied by ratio in the solve — rolloff 0 pins a constant-level source, a steeper curve
     * attenuates harder, and clearing (ref <= 0) restores the layout behavior exactly. */
    {
        RtCore* ca = rt_create(8, 8, RATE, CH);
        CHECK(ca != NULL, "rt_create (atten/meta)");
        if (ca) {
            uint32_t sm = rt_load_sound(ca, WAV, err, sizeof err);
            CHECK(rt_sound_frames(ca, sm) == 8 * N && rt_sound_channels(ca, sm) == 1,
                  "in-memory metadata: frames + channels as loaded");
            uint32_t st = rt_load_sound_streaming(ca, WAV, err, sizeof err);
            CHECK(st != 0 && rt_sound_frames(ca, st) == 8 * N,
                  "streamed metadata: the decoder's file length");
            CHECK(rt_sound_frames(ca, 0) == 0 && rt_sound_channels(ca, 0) == 0, "invalid handle reads 0");
            const char* B4 = "bwa_rt_meta4.wav";
            if (write_ambix4_noise_wav(B4, 1.f, 0.f, 0.f, 1.f, 8 * N)) {
                uint32_t sb = rt_load_ambix(ca, B4, err, sizeof err);
                CHECK(rt_sound_channels(ca, sb) == 4 && rt_sound_frames(ca, sb) == 8 * N,
                      "bed metadata: channel count + frames");
                remove(B4);
            } else CHECK(0, "write meta bed wav");

            uint32_t h = rt_source_create(ca);
            rt_source_play(ca, h, sm, true);                 /* WAV = constant 1.0: a clean level probe */
            bwa_timestamp tsa = { 0, 0 };
            #define LVL(OUT) do { double a_ = 0;                                                  \
                rt_commit(ca);                                                                    \
                for (int b_ = 0; b_ < 2; ++b_) rt_render(ca, bus, N, &tsa);   /* ramps land */    \
                for (int b_ = 0; b_ < 8; ++b_) { rt_render(ca, bus, N, &tsa); a_ += total_l2(); } \
                (OUT) = a_; } while (0)
            double l_near, l_far, l_flat, l_steep, l_back;
            rt_source_set_pos(ca, h, 0.5f, LD.ref[1], 0.f);  LVL(l_near);   /* inside ref: atten = 1 */
            rt_source_set_pos(ca, h, 4.0f, LD.ref[1], 0.f);  LVL(l_far);    /* layout rolloff 1: 1/4 */
            printf("atten: near/far %.2f (want ~4)  ", l_near / l_far);
            CHECK(fabs(l_near / l_far - 4.0) < 0.5, "layout curve attenuates 1/d (rolloff 1)");
            rt_source_set_attenuation(ca, h, 1.0f, 0.0f, 0.0f); LVL(l_flat);
            CHECK(fabs(l_flat / l_near - 1.0) < 0.05, "override rolloff 0 = constant level at any distance");
            rt_source_set_attenuation(ca, h, 1.0f, 2.0f, 0.0f); LVL(l_steep);
            printf("near/steep %.2f (want ~16)\n", l_near / l_steep);
            CHECK(fabs(l_near / l_steep - 16.0) < 2.0, "override rolloff 2 attenuates 1/d^2");
            rt_source_set_attenuation(ca, h, 0.0f, 0.0f, 0.0f); LVL(l_back);
            CHECK(fabs(l_back / l_far - 1.0) < 0.05, "clearing the override restores the layout curve");
            #undef LVL
            rt_source_destroy(ca, h); rt_commit(ca);
            rt_destroy(ca);
        }
    }

    /* image-source early reflections (bwa_source_set_early_reflections): a source hard against the +x
     * wall of a shoebox. Its +x image sits just BEYOND that wall, so the reflection must (a) appear
     * only when enabled, (b) arrive AFTER the direct sound, and (c) come from the +x side — a real
     * point source panned at the mirrored position, not a diffuse bed. */
    {
        RtCore* ci = rt_create(8, 4, RATE, CH);
        CHECK(ci != NULL, "rt_create (early reflections)");
        if (ci) {
            IsmRoom room; memset(&room, 0, sizeof room);
            room.w = 6.f; room.h = 3.f; room.d = 6.f; room.valid = 1;
            for (int f = 0; f < ISM_FACES; ++f)                  /* lively walls: strong first-order returns */
                for (int b = 0; b < 3; ++b) room.absorb[f][b] = 0.1f;
            rt_set_ism_room(ci, &room);
            const float qi[4] = { 0, 0, 0, 1 };
            rt_set_listener(ci, (const float[3]){ 0.f, 1.5f, 0.f }, qi);   /* center of the room */

            const char* IW = "bwa_rt_imp.wav";
            enum { IMP_AT = 300 };                               /* fires after the voice's one-block gain ramp-in */
            if (write_impulse_at_wav(IW, IMP_AT, 8 * N)) {
                enum { KB = 6 };                                 /* 1536 samples: past every reflection path */
                static double env[KB * N], envp[KB * N], envn[KB * N];   /* |sum| all / +x side / -x side */
                uint32_t si = rt_load_sound(ci, IW, err, sizeof err);
                uint32_t hi = rt_source_create(ci);
                /* fire the impulse and capture KB blocks: the per-sample envelope over the whole
                 * capture, split into the +x and -x speaker halves (the reflection's direction). */
                #define ISM_CAPTURE() do {                                                        \
                    rt_source_play(ci, hi, si, false);                                            \
                    rt_source_set_pos(ci, hi, 2.5f, 1.5f, 0.f);   /* 0.5 m from the +x wall */    \
                    rt_commit(ci);                                                                \
                    bwa_timestamp ts_ = { 0, 0 };                                                   \
                    for (int b_ = 0; b_ < KB; ++b_) {                                             \
                        rt_render(ci, bus, N, &ts_);                                              \
                        for (int i_ = 0; i_ < (int)N; ++i_) {                                     \
                            double a_ = 0, p_ = 0, n_ = 0;                                        \
                            for (int ch_ = 0; ch_ < CH; ++ch_) {                                  \
                                double v_ = fabs(bus[(size_t)ch_ * N + i_]);                      \
                                a_ += v_;                                                         \
                                if (LD.speakers[ch_].pos[0] >  1.f) p_ += v_;                     \
                                if (LD.speakers[ch_].pos[0] < -1.f) n_ += v_;                     \
                            }                                                                     \
                            env[b_ * (int)N + i_] = a_; envp[b_ * (int)N + i_] = p_;              \
                            envn[b_ * (int)N + i_] = n_;                                          \
                        }                                                                         \
                    }                                                                             \
                } while (0)
                #define ISM_SUM(A, B, OUT, SRC) do {                                              \
                    double s_ = 0; for (int i_ = (A); i_ < (B); ++i_) s_ += (SRC)[i_]; (OUT) = s_; \
                } while (0)

                ISM_CAPTURE();                                   /* dry (ISM off): the direct sound only */
                double dry_direct, dry_late;
                ISM_SUM(IMP_AT - 10, IMP_AT + 50, dry_direct, env);
                ISM_SUM(IMP_AT + 120, KB * (int)N, dry_late, env);   /* the reflection window: silent when dry */
                CHECK(dry_direct > 1e-3, "the direct impulse renders");
                CHECK(dry_late < dry_direct * 0.02, "no reflections without the opt-in");

                rt_source_set_ism(ci, hi, true);
                rt_commit(ci);
                ISM_CAPTURE();                                   /* wet: direct + the six wall images */
                double wet_direct, wet_late, wet_px, wet_nx;
                ISM_SUM(IMP_AT - 10, IMP_AT + 50, wet_direct, env);
                ISM_SUM(IMP_AT + 120, KB * (int)N, wet_late, env);
                CHECK(fabs(wet_direct - dry_direct) / dry_direct < 0.05, "the direct sound is unchanged");
                CHECK(wet_late > dry_direct * 0.05, "reflections arrive AFTER the direct sound");
                /* Every arrival is pinned by geometry (source (2.5,1.5,0), listener (0,1.5,0), room
                 * 6x3x6 -> x,z in +-3, y in [0,3]):
                 *   +x wall  image (3.5, 1.5, 0)     -> 3.50 m -> 490 samples
                 *   floor    image (2.5,-1.5, 0)     -> 3.91 m -> 546  (coincident with the ceiling,
                 *   ceiling  image (2.5, 4.5, 0)     -> 3.91 m -> 546   so this PAIR is the largest peak)
                 *   +-z wall images (2.5, 1.5, +-6)  -> 6.50 m -> 909
                 * The peak past the direct sound is therefore the floor/ceiling pair at ~546. */
                int pk = IMP_AT + 120; double pkv = 0;          /* search PAST the direct arrival */
                for (int i = IMP_AT + 120; i < KB * (int)N; ++i) if (env[i] > pkv) { pkv = env[i]; pk = i; }
                printf("ism: strongest reflection %d samples after the direct (floor+ceiling pair: 546)\n", pk - IMP_AT);
                CHECK(pk - IMP_AT > 500 && pk - IMP_AT < 590, "reflections land at their geometric path delays");
                /* the near +x wall's own reflection (~490) must come from the +x side: it is a point
                 * source at the mirrored position, not a diffuse bed */
                ISM_SUM(IMP_AT + 460, IMP_AT + 520, wet_px, envp);
                ISM_SUM(IMP_AT + 460, IMP_AT + 520, wet_nx, envn);
                CHECK(wet_px > wet_nx * 1.2, "the +x wall's reflection arrives from the +x side");
                /* the +-z wall images (~909) are mirror twins of each other (the source sits at z = 0),
                 * so they arrive together and balanced front to back. Losing one image (it happened to
                 * the last, +z) left every check above green. */
                {
                    double pz = 0, nz = 0;
                    rt_source_play(ci, hi, si, false);
                    rt_source_set_pos(ci, hi, 2.5f, 1.5f, 0.f);
                    rt_commit(ci);
                    bwa_timestamp tz = { 0, 0 };
                    for (int b = 0; b < KB; ++b) {
                        rt_render(ci, bus, N, &tz);
                        for (int i = 0; i < (int)N; ++i) {
                            const int at = b * (int)N + i;
                            if (at < IMP_AT + 880 || at >= IMP_AT + 940) continue;
                            for (int ch = 0; ch < CH; ++ch) {
                                const double v = fabs(bus[(size_t)ch * N + i]);
                                if (LD.speakers[ch].pos[2] >  1.f) pz += v;
                                if (LD.speakers[ch].pos[2] < -1.f) nz += v;
                            }
                        }
                    }
                    printf("ism: +-z wall pair at ~909: front %.4g back %.4g\n", pz, nz);
                    CHECK(pz > 0 && nz > 0 && pz < 1.3 * nz && nz < 1.3 * pz,
                          "the +z and -z wall reflections arrive balanced (all six images render)");
                }

                rt_source_set_ism(ci, hi, false);                /* opt out: the reflections ramp away */
                rt_commit(ci);
                ISM_CAPTURE();
                double off_direct, off_late;
                ISM_SUM(IMP_AT - 10, IMP_AT + 50, off_direct, env);
                ISM_SUM(IMP_AT + 120, KB * (int)N, off_late, env);
                CHECK(fabs(off_direct - dry_direct) / dry_direct < 0.05, "direct sound survives the opt-out");
                CHECK(off_late < dry_direct * 0.02, "opting out silences the reflections");
                #undef ISM_SUM
                #undef ISM_CAPTURE
                rt_source_destroy(ci, hi); rt_commit(ci);
                remove(IW);
            } else CHECK(0, "write impulse wav (ism)");
            rt_destroy(ci);
        }
    }

    /* ground-plane ISM (bwa_scene_set_ground): plane_only renders exactly ONE reflection — the
     * ground bounce at its geometric path delay — and flipping the plane to pressure-release
     * INVERTS it (the Lloyd's-mirror polarity, carried through the same ramped gain render). */
    {
        RtCore* cg = rt_create(8, 4, RATE, CH);
        CHECK(cg != NULL, "rt_create (ground ISM)");
        if (cg) {
            IsmRoom plane; memset(&plane, 0, sizeof plane);
            plane.plane_only = 1; plane.ground_y = 0.f; plane.valid = 1;   /* absorb 0: refl = +1 */
            rt_set_ism_room(cg, &plane);
            const float qg[4] = { 0, 0, 0, 1 };
            rt_set_listener(cg, (const float[3]){ 0.f, 1.5f, 0.f }, qg);
            const char* IW3 = "bwa_rt_imp_gnd.wav";
            enum { GIMP = 300, GKB = 4 };
            if (write_impulse_at_wav(IW3, GIMP, 8 * N)) {
                uint32_t sg = rt_load_sound(cg, IW3, err, sizeof err);
                static float gcap[GKB * N];
                uint32_t hg = rt_source_create(cg);
                rt_source_set_pos(cg, hg, 1.5f, 1.5f, 0.f);
                rt_source_set_ism(cg, hg, true);
                rt_source_play(cg, hg, sg, false);
                rt_commit(cg);
                render_capture_mono(cg, gcap, GKB);
                /* image (1.5,-1.5,0), listener (0,1.5,0) -> path 3.354 m -> ~469 samples of delay */
                const int w0 = GIMP + 380, w1 = GIMP + 560;
                int pk = w0; float pv = 0;
                for (int i = w0; i < w1; ++i) if (fabsf(gcap[i]) > pv) { pv = fabsf(gcap[i]); pk = i; }
                printf("ground ism: bounce %d samples after the direct (want ~469), %s\n",
                       pk - GIMP, gcap[pk] > 0.f ? "positive" : "NEGATIVE");
                CHECK(pv > 0.02f * fabsf(gcap[GIMP]), "the ground bounce renders");
                CHECK(pk - GIMP > 440 && pk - GIMP < 500, "the bounce lands at its geometric path delay");
                CHECK(gcap[pk] > 0.f, "a hard ground reflects with positive polarity");
                const float hard_pk = pv;
                plane.press[2] = 1;                          /* the water surface: pressure-release */
                rt_set_ism_room(cg, &plane);
                rt_source_play(cg, hg, sg, false);           /* replay the impulse */
                rt_commit(cg);
                render_capture_mono(cg, gcap, GKB);
                int pk2 = w0; float pv2 = 0;
                for (int i = w0; i < w1; ++i) if (fabsf(gcap[i]) > pv2) { pv2 = fabsf(gcap[i]); pk2 = i; }
                CHECK(gcap[pk2] < 0.f, "a pressure-release surface INVERTS the bounce (Lloyd's mirror)");
                CHECK(fabs((double)pv2 - hard_pk) < 0.2 * hard_pk, "the polarity flip keeps the magnitude");
                rt_source_destroy(cg, hg); rt_commit(cg);
                remove(IW3);
            } else CHECK(0, "write impulse wav (ground)");
            rt_destroy(cg);
        }
    }

    /* A CLEARED room (bwa_scene_clear_room publishes an invalid one) must FADE an opted-in voice's
     * images over one block, as if the source walked out of the room, not cut them: a cut is a step
     * in the output. Two identical cores, one cleared before block K. Block K's FIRST frame must still
     * match (a ramp starts from the current gains, a cut starts from zero), and the end of block K
     * must not (the reflections are gone from the cleared core, so the difference IS them). Both
     * halves matter: the first alone passes if the clear never lands at all. */
    {
        RtCore* cc[2] = { rt_create(8, 4, RATE, CH), rt_create(8, 4, RATE, CH) };
        CHECK(cc[0] && cc[1], "rt_create (room clear)");
        const char* SWC = "bwa_rt_sine_clear.wav";
        if (cc[0] && cc[1] && write_sine_wav(SWC, 440.0, 8 * N)) {
            IsmRoom room; memset(&room, 0, sizeof room);
            room.w = 6.f; room.h = 3.f; room.d = 6.f; room.valid = 1;
            for (int f = 0; f < ISM_FACES; ++f)
                for (int b = 0; b < 3; ++b) room.absorb[f][b] = 0.1f;
            static float out[2][CH * N];
            const float qc[4] = { 0, 0, 0, 1 };
            for (int k = 0; k < 2; ++k) {
                char e2[256];
                rt_set_ism_room(cc[k], &room);
                rt_set_listener(cc[k], (const float[3]){ 0.f, 1.5f, 0.f }, qc);
                uint32_t sc = rt_load_sound(cc[k], SWC, e2, sizeof e2);
                uint32_t hc = rt_source_create(cc[k]);
                rt_source_set_pos(cc[k], hc, 2.5f, 1.5f, 0.f);
                rt_source_set_ism(cc[k], hc, true);
                rt_source_play(cc[k], hc, sc, true);
                rt_commit(cc[k]);
            }
            bwa_timestamp tc[2] = { { 0, 0 }, { 0, 0 } };
            double pre = 0;                                  /* the cores really are identical */
            for (int b = 0; b < 12; ++b) {                   /* past every image delay (~19 ms) */
                for (int k = 0; k < 2; ++k) { rt_render(cc[k], bus, N, &tc[k]); memcpy(out[k], bus, sizeof bus); }
                for (int i = 0; i < CH * (int)N; ++i) pre += fabs((double)out[0][i] - out[1][i]);
            }
            CHECK(pre == 0.0, "two identical cores render identically before the clear");
            rt_set_ism_room(cc[0], NULL);                    /* what bwa_scene_clear_room publishes */
            for (int k = 0; k < 2; ++k) { rt_render(cc[k], bus, N, &tc[k]); memcpy(out[k], bus, sizeof bus); }
            double first = 0, last = 0, lvl = 0;
            for (int ch = 0; ch < CH; ++ch) {
                const size_t r = (size_t)ch * N;
                first += fabs((double)out[0][r] - out[1][r]);
                for (int i = (int)N - 32; i < (int)N; ++i) {
                    last += fabs((double)out[0][r + i] - out[1][r + i]);
                    lvl  += fabs((double)out[1][r + i]);
                }
            }
            first *= 32.0;                                   /* per-frame scale, against the 32-frame sums */
            printf("room clear: block-K frame-0 difference %.3g, last-32-frame difference %.3g (level %.3g)\n",
                   first, last, lvl);
            CHECK(last > 0.01 * lvl, "a cleared room must take the reflections away by the block's end");
            CHECK(first < 1e-3 * last, "a cleared room must RAMP the reflections out, not cut them at the "
                  "block edge");
            rt_set_ism_room(cc[0], &room);                   /* and back: the images return, still finite */
            for (int b = 0; b < 4; ++b) rt_render(cc[0], bus, N, &tc[0]);
            double back = 0; int finite = 1;
            for (int i = 0; i < CH * (int)N; ++i) { finite &= isfinite(bus[i]) != 0; back += fabs((double)bus[i]); }
            CHECK(finite && back > 0.0, "a room set again after a clear renders finite");
            remove(SWC);
        } else if (cc[0] && cc[1]) CHECK(0, "write sine wav (room clear)");
        for (int k = 0; k < 2; ++k) if (cc[k]) rt_destroy(cc[k]);
    }

    /* propagation effects (opt-in per voice): air absorption (distance low-pass) + Doppler (glided delay) */
    {
        RtCore* cp = rt_create(8, 4, RATE, CH);
        CHECK(cp != NULL, "rt_create (propagation)");
        if (cp) {
            /* air absorption: at a far distance, enabling it dulls an 8 kHz tone (same position, so
             * the panning + distance attenuation are identical — the energy drop is purely the LPF). */
            const char* SW8 = "bwa_rt_sine8k.wav";
            if (write_sine_wav(SW8, 8000.0, 8 * N)) {
                uint32_t s8 = rt_load_sound(cp, SW8, err, sizeof err);
                uint32_t hv = rt_source_create(cp);
                rt_source_set_pos(cp, hv, 24.f, 0.f, 0.f);          /* far: air cutoff well below 8 kHz */
                rt_source_play(cp, hv, s8, true);
                rt_commit(cp); render2(cp); render2(cp);
                double e_off = total_energy();
                rt_source_set_air_absorption(cp, hv, true);
                rt_commit(cp); render2(cp); render2(cp);            /* settle the ramped coeff */
                double e_on = total_energy();
                CHECK(e_off > 0.0 && e_on < 0.6 * e_off, "air absorption dulls an 8 kHz tone at distance");
                rt_source_destroy(cp, hv); rt_commit(cp);
                remove(SW8);
            } else CHECK(0, "write 8k sine wav");

            /* Doppler delay: a static source's signal arrives delayed by distance/c. At 3.43 m that's
             * 480 samples (343 m/s, 48 kHz); an impulse peaks that far after its own frame with Doppler
             * on, and on its own frame with it off. */
            const char* IW = "bwa_rt_impulse.wav";
            /* The impulse sits at frame IMP0, past the 5 ms onset envelope, which zeroes frame 0 of
             * every play: at frame 0 it would never be heard at all. */
            enum { IMP0 = 300 };
            if (write_impulse_at_wav(IW, IMP0, 16 * N)) {
                uint32_t si = rt_load_sound(cp, IW, err, sizeof err);
                float cap[4 * N];
                uint32_t hoff = rt_source_create(cp);
                rt_source_set_pos(cp, hoff, 3.43f, LD.ref[1], 0.f);   /* ear plane: distance == 3.43 m */
                rt_source_play(cp, hoff, si, false);
                rt_commit(cp);
                render_capture_mono(cp, cap, 4);
                int peak_off = argmax_abs(cap, 4 * N);
                rt_source_destroy(cp, hoff); rt_commit(cp);

                uint32_t hon = rt_source_create(cp);
                rt_source_set_pos(cp, hon, 3.43f, LD.ref[1], 0.f);
                rt_source_set_doppler(cp, hon, true);
                rt_source_play(cp, hon, si, false);
                rt_commit(cp);
                render_capture_mono(cp, cap, 4);
                int peak_on = argmax_abs(cap, 4 * N);
                CHECK(peak_off >= IMP0 && peak_off < IMP0 + 4, "no Doppler -> impulse arrives immediately");
                CHECK(peak_on >= IMP0 + 476 && peak_on <= IMP0 + 484, "Doppler -> impulse delayed by distance/c (~480 samples)");
                rt_source_destroy(cp, hon); rt_commit(cp);
                remove(IW);
            } else CHECK(0, "write impulse wav");

            /* Doppler pitch: an approaching source is pitched up vs a static one (more zero crossings).
             * Both start at 4 m with Doppler on (same initial propagation fill); the moving one glides
             * in to 0.5 m, so its read pointer outruns its write -> the 1 kHz tone resamples higher. */
            const char* SW1 = "bwa_rt_sine1k.wav";
            if (write_sine_wav(SW1, 1000.0, 128 * N)) {
                /* The delay smoother is heavy (low cutoff, for a clean spectrum), so warm up past its
                 * group delay + the ring fill, then measure the STEADY-STATE pitch over the tail. */
                enum { WARM = 16, KB = 24, TOT = WARM + KB };
                uint32_t s1 = rt_load_sound(cp, SW1, err, sizeof err);
                float cap[KB * N];
                bwa_timestamp ts = { 0, 0 };

                uint32_t hst = rt_source_create(cp);                  /* static reference at 4 m */
                rt_source_set_pos(cp, hst, 4.f, 0.f, 0.f);
                rt_source_set_doppler(cp, hst, true);
                rt_source_play(cp, hst, s1, true); rt_commit(cp);
                for (int b = 0; b < TOT; ++b) {
                    rt_render(cp, bus, N, &ts);
                    if (b >= WARM) for (uint32_t i = 0; i < N; ++i) {
                        double s = 0; for (int ch = 0; ch < CH; ++ch) s += bus[(size_t)ch*N + i]; cap[(b-WARM)*N + i] = (float)s; }
                }
                int zc_static = count_zc(cap, KB * N);
                rt_source_destroy(cp, hst); rt_commit(cp);

                uint32_t hmv = rt_source_create(cp);                  /* constant approach 7.5 m -> 0.5 m */
                rt_source_set_doppler(cp, hmv, true);
                rt_source_play(cp, hmv, s1, true);
                float md = 7.5f; const float mstep = (7.5f - 0.5f) / (TOT - 1);
                for (int b = 0; b < TOT; ++b) {
                    rt_source_set_pos(cp, hmv, md, 0.f, 0.f); rt_commit(cp);
                    rt_render(cp, bus, N, &ts);
                    if (b >= WARM) for (uint32_t i = 0; i < N; ++i) {
                        double s = 0; for (int ch = 0; ch < CH; ++ch) s += bus[(size_t)ch*N + i]; cap[(b-WARM)*N + i] = (float)s; }
                    md -= mstep;
                }
                int zc_moving = count_zc(cap, KB * N);
                CHECK(zc_moving > zc_static + 8, "Doppler: an approaching source is pitched up");
                rt_source_destroy(cp, hmv); rt_commit(cp);
                remove(SW1);
            } else CHECK(0, "write 1k sine wav");
            rt_destroy(cp);
        }
    }

    /* Doppler snapshots: the delay target is the committed positions interpolated on a playout clock
     * that runs a little behind the newest commit (rt.c, BWA_DOP_KNOTS), so the client's frame timing
     * and the device's pull pattern stop being pitch. Every check drives a scripted client on its own
     * wall clock (dop_wall / dop_frame_due / dop_commit) and reads the voice's read delay through
     * rt_doppler_delay; the "before" is the same core on the committed staircase
     * (rt_set_doppler_snapshots(c, 0)). */
    {
        const char* SWD = "bwa_rt_dopsnap.wav";
        if (write_sine_wav(SWD, 1000.0, 16 * N)) {
            const double V = 3.0, FS = (double)RATE / 343.0;            /* m/s; samples of delay per meter */
            bwa_timestamp ts = { 0, 0 };
            uint32_t h = 0;

            /* 1. THE WOBBLE BOUND. A source receding at 3 m/s on 60 Hz frames; the pitch error is the
             *    read delay's per-block slope against V/c.
             *      case 0: even frames, 256-frame blocks pulled in 480-frame device periods (WASAPI
             *              shared mode). The commit's lateness walks a sawtooth and the staircase
             *              turns it into wobble. This is the cell the dead reckoning LOST in.
             *      case 1: on-time blocks, a 100 ms hitch every 30th frame. The first hitch falls in
             *              the unmeasured start and grows the playout delay; the later ones are
             *              played through it. The staircase stalls and lurches on each. */
            for (int cs = 0; cs < 2; ++cs) {
                double worst[2] = { 0, 0 }, rms[2] = { 0, 0 };
                for (int sn = 0; sn < 2; ++sn) {
                    RtCore* c = dop_core(SWD, sn, 1.f, &h);
                    CHECK(c != NULL, "rt_create (Doppler snapshots)");
                    if (!c) continue;
                    DopSched k = { 0.0, 0 }; double tf, sq = 0; float prev = 0.f; int cnt = 0;
                    for (int b = 0; b < 412; ++b) {                      /* 2.2 s: 1 m out to 7.6 m */
                        while (dop_frame_due(&k, dop_wall(b, cs == 0 ? 480u : 0u), cs == 1 ? 30 : 0, &tf)) {
                            rt_source_set_pos(c, h, (float)(1.0 + V * tf), 1.2f, 0.f); dop_commit(c, tf);
                        }
                        rt_render(c, bus, N, &ts);
                        const float d = rt_doppler_delay(c, h);
                        if (b > 170) {                                   /* past the first 0.9 s */
                            const double cents = dop_cents(d, prev, V);
                            sq += cents * cents; ++cnt; if (fabs(cents) > worst[sn]) worst[sn] = fabs(cents);
                        }
                        prev = d;
                    }
                    rms[sn] = sqrt(sq / cnt);
                    rt_destroy(c);
                }
                printf("doppler snapshots: pitch error, %s, cents rms / worst: staircase %.3f / %.3f, snapshots %.3f / %.3f\n",
                       cs == 0 ? "256-frame blocks in 480-frame pulls" : "a 100 ms hitch every 30th frame", rms[0], worst[0], rms[1], worst[1]);
                CHECK(rms[1] < DOP_SNAP_RMS_CENTS && worst[1] < DOP_SNAP_WORST_CENTS,
                      cs == 0 ? "Doppler snapshots: blocks pulled in device bursts add no pitch error"
                              : "Doppler snapshots: a hitching client's later hitches add no pitch error");
                CHECK(rms[0] > 3.0 * DOP_SNAP_RMS_CENTS && worst[0] > 3.0 * DOP_SNAP_WORST_CENTS,
                      "Doppler snapshots: the staircase target fails the same bounds with margin (the test can see the wobble)");
            }

            /* 2. A SOURCE THAT MOVES WITH A COMMITTED LISTENER KEEPS ITS DISTANCE. Both ride +x at
             *    10 m/s, the source 2 m ahead; both are read at one playout time, so the read
             *    delay must not move.
             *      mode 0: one commit per frame.
             *      mode 1: the source is committed, then the listener 20 us later (the Python and
             *              MATLAB layers commit on every write). The two share a snapshot.
             *      mode 2: the listener's commit comes 5 ms later: two snapshots, and the distance
             *              does move. This is the mode that shows the check can fail. */
            {
                float dev[3] = { 0, 0, 0 };
                for (int mode = 0; mode < 3; ++mode) {
                    RtCore* c = dop_core(SWD, 1, 2.f, &h);
                    if (!c) { CHECK(0, "rt_create (Doppler snapshots, rigid)"); continue; }
                    DopSched k = { 0.0, 0 }; double tf, pend = -1.0; float d0 = 0.f, pl[3] = { 0, 0, 0 };
                    const float q[4] = { 0.f, 0.f, 0.f, 1.f };
                    for (int b = 0; b < 282; ++b) {                      /* 1.5 s */
                        const double wall = dop_wall(b, 480u);
                        if (pend >= 0.0 && pend <= wall) { rt_set_listener(c, pl, q); dop_commit(c, pend); pend = -1.0; }
                        while (dop_frame_due(&k, wall, 0, &tf)) {
                            const float x = (float)(10.0 * tf);
                            const float lp[3] = { x, 1.2f, 0.f };
                            rt_source_set_pos(c, h, x + 2.f, 1.2f, 0.f);
                            if (mode == 0) rt_set_listener(c, lp, q);
                            dop_commit(c, tf);
                            if (mode == 1) { rt_set_listener(c, lp, q); dop_commit(c, tf + 20e-6); }
                            if (mode == 2) { memcpy(pl, lp, sizeof pl); pend = tf + 0.005;
                                             if (pend <= wall) { rt_set_listener(c, pl, q); dop_commit(c, pend); pend = -1.0; } }
                        }
                        rt_render(c, bus, N, &ts);
                        const float d = rt_doppler_delay(c, h);
                        if (b == 94) d0 = d;                             /* 0.5 s in */
                        if (b > 94 && fabsf(d - d0) > dev[mode]) dev[mode] = fabsf(d - d0);
                    }
                    rt_destroy(c);
                }
                printf("doppler snapshots: a source moving with the listener, read delay excursion in samples: "
                       "%.5f one commit, %.5f two commits 20 us apart, %.5f two commits 5 ms apart\n", dev[0], dev[1], dev[2]);
                CHECK(dev[0] < 0.02f, "Doppler snapshots: a source that moves with a committed listener keeps its delay");
                CHECK(dev[1] < 0.02f, "Doppler snapshots: source and listener committed back to back share one snapshot");
                CHECK(dev[2] > 0.2f,  "Doppler snapshots: committed 5 ms apart they do not (the rigid check can fail)");
            }

            /* 3. NOTHING IS EXTRAPOLATED. Each mode starts with 0.5 s of steady motion from 1 m, then
             *    renders 1 s more.
             *      mode 0: the commits STOP. The playout runs to the last snapshot and holds it: the
             *              delay lands on the last committed distance and never passes it.
             *      mode 1: the source TELEPORTS 3.5 m in one frame (210 m/s) and the commits stop:
             *              the delay glides to the new distance, never past it, and no faster
             *              than the staircase's own glide (a jump must not chirp worse than it
             *              did). */
            for (int mode = 0; mode < 2; ++mode) {
                double peak[2] = { 0, 0 }, want = 0; float dfin[2] = { 0, 0 }, dmax[2] = { 0, 0 }, dlast[2] = { 0, 0 };
                for (int sn = 0; sn < 2; ++sn) {
                    RtCore* c = dop_core(SWD, sn, 1.f, &h);
                    if (!c) { CHECK(0, "rt_create (Doppler snapshots, bounds)"); continue; }
                    DopSched k = { 0.0, 0 }; double tf, x_last = 1.0; float d = 0.f, dprev = 0.f;
                    int ev = 0;
                    for (int b = 0; b < 94 + 188; ++b) {
                        while (dop_frame_due(&k, dop_wall(b, 0u), 0, &tf)) {
                            if (tf < 0.5) x_last = 1.0 + V * tf;
                            else if (mode == 0) continue;                /* no more commits */
                            else { if (ev) continue; x_last += 3.5; ev = 1; }
                            rt_source_set_pos(c, h, (float)x_last, 1.2f, 0.f); dop_commit(c, tf);
                        }
                        rt_render(c, bus, N, &ts);
                        dprev = d; d = rt_doppler_delay(c, h);
                        if (d > dmax[sn]) dmax[sn] = d;
                        if (b > 94 && fabs((double)(d - dprev)) > peak[sn]) peak[sn] = fabs((double)(d - dprev));
                    }
                    want = x_last * FS; dfin[sn] = d; dlast[sn] = d - dprev;
                    rt_destroy(c);
                }
                printf("doppler snapshots, mode %d: final delay %.3f samples (want %.3f), peak %.3f, last step %.2g; "
                       "largest step over one block %.2f (staircase %.2f)\n", mode, dfin[1], want, dmax[1], (double)dlast[1], peak[1], peak[0]);
                if (mode == 0) CHECK(fabsf(dlast[1]) < 1e-4f, "Doppler snapshots: commits stop -> the target holds");
                /* 0.25 samples, not 0: each smoother pole stops moving once its step rounds to nothing
                 * in float, 0.02 to 0.05 samples short at these delays. One frame of extrapolation
                 * would be 7 samples. */
                CHECK(fabs(dfin[1] - want) < 0.25 && dmax[1] < want + 0.25,
                      mode == 0 ? "Doppler snapshots: commits stop -> the delay lands on the last committed distance, never past it"
                                : "Doppler snapshots: a teleport lands on the new distance, never past it");
                if (mode == 1) CHECK(peak[1] <= peak[0] && peak[0] > 20.0,
                                     "Doppler snapshots: a teleport glides no faster than it did on the staircase");
            }

            /* 4. A STILL SOURCE THROUGH A STOP AND A RESUME: the commits stop for a second and come
             *    back with the same positions. Not one bit of the read delay may move (the dead
             *    reckoning stepped 65 cents here). Then the client's stamps and the blocks are the
             *    only things that changed, so the output is bit-identical to the staircase's; a
             *    moving source's is not, which is what shows the comparison can fail. */
            {
                uint32_t ha = 0, hb = 0;
                RtCore* ca = dop_core(SWD, 0, 2.3f, &ha);
                RtCore* cb = dop_core(SWD, 1, 2.3f, &hb);
                static float busb[CH * N];
                if (ca && cb) {
                    DopSched k = { 0.0, 0 }; double tf; int same = 1, differs = 0, still = 1; float d0 = 0.f;
                    for (int b = 0; b < 600; ++b) {                      /* 3.2 s */
                        while (dop_frame_due(&k, dop_wall(b, 480u), 0, &tf)) {
                            if (tf > 0.8 && tf < 1.8) continue;          /* the stop */
                            const float sx = tf < 2.4 ? 2.3f : (float)(2.3 + V * (tf - 2.4));
                            rt_source_set_pos(ca, ha, sx, 1.2f, 0.f); rt_source_set_pos(cb, hb, sx, 1.2f, 0.f);
                            dop_commit(ca, tf); dop_commit(cb, tf);
                        }
                        rt_render(ca, bus, N, &ts); rt_render(cb, busb, N, &ts);
                        const int eq = memcmp(bus, busb, sizeof bus) == 0;
                        const float d = rt_doppler_delay(cb, hb);
                        if (b == 0) d0 = d;
                        if (b < 450) { if (!eq) same = 0; if (d != d0) still = 0; }
                        else if (!eq) differs = 1;
                    }
                    CHECK(still, "Doppler snapshots: a still source's delay does not move when the commits stop and resume");
                    CHECK(same, "Doppler snapshots: a scene where nothing moves renders bit-identical to the staircase");
                    CHECK(differs, "Doppler snapshots: a moving source does not (the bit-identity check can fail)");
                } else CHECK(0, "rt_create (Doppler snapshots, still)");
                if (ca) rt_destroy(ca);
                if (cb) rt_destroy(cb);
            }

            /* 5. NO STAMP (rt_commit: the manual sink, and every other test in this file). A commit's
             *    time is the block that drains it, which is exact for a caller who pumps the blocks
             *    himself. Committed every third block, the snapshots are three blocks apart, the
             *    playout runs exactly that plus the margin behind, and steady motion is on pitch.
             *    The staircase steps every third block and its pitch ripples at that period. */
            {
                double worst[2] = { 0, 0 }, lag = 0;
                for (int sn = 0; sn < 2; ++sn) {
                    RtCore* c = dop_core(SWD, sn, 1.f, &h);
                    if (!c) { CHECK(0, "rt_create (Doppler snapshots, no stamp)"); continue; }
                    float prev = 0.f; uint32_t starves = 0;
                    for (int b = 0; b < 400; ++b) {
                        if (b % 3 == 0) { rt_source_set_pos(c, h, (float)(1.0 + V * (double)b * N / RATE), 1.2f, 0.f); rt_commit(c); }
                        rt_render(c, bus, N, &ts);
                        const float d = rt_doppler_delay(c, h);
                        if (b > 250) { const double cents = fabs(dop_cents(d, prev, V)); if (cents > worst[sn]) worst[sn] = cents; }
                        prev = d;
                    }
                    if (sn) lag = rt_doppler_playout_lag(c, &starves);
                    rt_destroy(c);
                }
                printf("doppler snapshots, no stamp, a commit every third block: worst pitch error %.4f cents (staircase %.4f), playout %.1f frames behind\n",
                       worst[1], worst[0], lag);
                /* 0.05 cents, not 0. The read delay is a float: near 500 samples a step of 0.0087
                 * per sample is 286.5 of its ulps, and where the step sits on that tie the delay
                 * can run a few blocks at 286 flat (0.03 cents) before the smoother's lag pulls it
                 * back. Measured here: 0.001, and 0.15 on the staircase. */
                CHECK(worst[1] < 0.05, "Doppler snapshots: unstamped commits are on pitch");
                CHECK(worst[0] > 0.1, "Doppler snapshots: the staircase is not, committed every third block (the check can fail)");
                CHECK(fabs(lag - (3 * N + 0.002 * RATE)) < 1.0, "Doppler snapshots: unstamped commits play out one interval and the margin behind");
            }

            /* 5b. THE DELAY RE-AIMS SLOWLY. One 100 ms hitch at 1 s grows the playout delay; 4 s
             *    later the window forgets it and the delay comes back down. It does so inside a 1%
             *    change of the playout rate, which is 1% of the shift in pitch (0.04 cents at this
             *    speed), so the 83 ms take 8 s and nothing chirps. */
            {
                RtCore* c = dop_core(SWD, 1, 1.f, &h);
                if (c) {
                    DopSched k = { 0.0, 0 }; double tf, worst = 0, lag_hi = 0, lag_end = 0; float prev = 0.f; uint32_t st = 0;
                    for (int b = 0; b < 1500; ++b) {                     /* 8 s */
                        while (dop_frame_due(&k, dop_wall(b, 0u), 0, &tf)) {
                            rt_source_set_pos(c, h, (float)(1.0 + 0.8 * tf), 1.2f, 0.f); dop_commit(c, tf);
                            if (k.fc == 60) k.next += 0.1 - 1.0 / 60.0;
                        }
                        rt_render(c, bus, N, &ts);
                        const float d = rt_doppler_delay(c, h);
                        const double lag = rt_doppler_playout_lag(c, &st);
                        if (b == 375) lag_hi = lag;                      /* 2 s */
                        if (b > 375) { const double cents = fabs(dop_cents(d, prev, 0.8)); if (cents > worst) worst = cents; }
                        lag_end = lag; prev = d;
                    }
                    printf("doppler snapshots: playout delay %.1f ms after a hitch, %.1f ms 7 s later, worst pitch error on the way %.3f cents\n",
                           lag_hi / RATE * 1e3, lag_end / RATE * 1e3, worst);
                    CHECK(lag_hi > 0.100 * RATE && lag_end < lag_hi - 0.020 * RATE, "Doppler snapshots: the playout delay comes back down once the window forgets a hitch");
                    CHECK(worst < 0.15, "Doppler snapshots: the delay re-aims without a chirp");
                    rt_destroy(c);
                } else CHECK(0, "rt_create (Doppler snapshots, re-aim)");
            }

            /* 6. THE PLAYOUT DELAY LEARNS, AND IS BOUNDED. A 60 Hz client on time: about one frame
             *    plus one block behind. A 100 ms hitch runs the playout out of snapshots once and
             *    leaves the delay past 100 ms, so the second hitch does not run it out again.
             *    A 1 s stop is a gap, not a cadence: it is not learned, and the delay after it is
             *    the delay before it. Run 1 has a 149 ms hitch instead, which is learned and would
             *    ask for 154 ms: the delay stops at the 150 ms cap. */
            for (int run = 0; run < 2; ++run) {
                RtCore* c = dop_core(SWD, 1, 1.f, &h);
                if (c) {
                    const double hitch = run == 0 ? 0.100 : 0.149;
                    DopSched k = { 0.0, 0 }; double tf, lag_a = 0, lag_b = 0, lag_s = 0, lag_c = 0; uint32_t st = 0, st_a = 0, st_b = 0, st_c = 0;
                    for (int b = 0; b < 900; ++b) {                      /* 4.8 s */
                        while (dop_frame_due(&k, dop_wall(b, 0u), 0, &tf)) {
                            if (run == 0 && tf > 3.0 && tf < 4.0) continue;      /* the stop */
                            rt_source_set_pos(c, h, (float)(1.0 + 0.5 * tf), 1.2f, 0.f); dop_commit(c, tf);
                            if (k.fc == 60 || k.fc == 110) k.next += hitch - 1.0 / 60.0;   /* the hitches, at 1.0 s and 1.9 s */
                        }
                        rt_render(c, bus, N, &ts);
                        const double lag = rt_doppler_playout_lag(c, &st);
                        if (b == 170) { lag_a = lag; st_a = st; }        /* 0.9 s: before the first hitch */
                        if (b == 330) { lag_b = lag; st_b = st; }        /* 1.76 s: after it */
                        if (b == 520) { st_c = st; }                     /* 2.8 s: after the second */
                        if (b == 560) lag_s = lag;                       /* 2.99 s: before the stop */
                        if (b >= 760 && b < 800 && fabs(lag - lag_s) > lag_c) lag_c = fabs(lag - lag_s);  /* 4.05 s on: the first 0.2 s after it */
                    }
                    if (run == 0) {
                        printf("doppler snapshots: playout delay %.1f ms on a steady client (%u run-outs), %.1f ms after a 100 ms hitch (%u), "
                               "%u after a second hitch, %.1f ms before a 1 s stop and within %.2f ms of that after it\n",
                               lag_a / RATE * 1e3, st_a, lag_b / RATE * 1e3, st_b, st_c, lag_s / RATE * 1e3, lag_c / RATE * 1e3);
                        CHECK(lag_a > 0.017 * RATE && lag_a < 0.030 * RATE, "Doppler snapshots: a steady 60 Hz client plays out one frame and one block behind");
                        CHECK(st_b == st_a + 1 && lag_b > 0.100 * RATE && lag_b < 0.125 * RATE, "Doppler snapshots: a hitch runs the playout out once and the delay grows to cover it");
                        CHECK(st_c == st_b, "Doppler snapshots: the next hitch of that size plays through");
                        CHECK(lag_s > 0.100 * RATE && lag_c < 0.001 * RATE, "Doppler snapshots: a 1 s stop is not learned (the delay after it is the delay before it)");
                    } else {
                        printf("doppler snapshots: playout delay %.2f ms after a 149 ms hitch\n", lag_b / RATE * 1e3);
                        CHECK(lag_b > 0.1499 * RATE && lag_b < 0.1501 * RATE, "Doppler snapshots: the delay stops at the cap");
                    }
                    rt_destroy(c);
                } else CHECK(0, "rt_create (Doppler snapshots, delay)");
            }

            /* 7. AN ENABLE IN MID-FLIGHT IS ON PITCH AT ONCE. The source has been moving on stamped
             *    commits with Doppler off; switched on, the line starts on the motion (every voice
             *    keeps its snapshots) with the smoother already behind the ramp. The staircase starts
             *    at rest and glides to the pitch over a tenth of a second. */
            {
                double err[2] = { 0, 0 };
                for (int sn = 0; sn < 2; ++sn) {
                    RtCore* c = dop_core(SWD, sn, 1.f, &h);
                    if (!c) { CHECK(0, "rt_create (Doppler snapshots, enable)"); continue; }
                    rt_source_set_doppler(c, h, false);
                    DopSched k = { 0.0, 0 }; double tf; float prev = 0.f;
                    for (int b = 0; b < 130; ++b) {
                        while (dop_frame_due(&k, dop_wall(b, 0u), 0, &tf)) { rt_source_set_pos(c, h, (float)(1.0 + V * tf), 1.2f, 0.f); dop_commit(c, tf); }
                        if (b == 112) rt_source_set_doppler(c, h, true);     /* 0.6 s in */
                        rt_render(c, bus, N, &ts);
                        const float d = rt_doppler_delay(c, h);
                        if (b >= 113 && b < 118) { const double cents = fabs(dop_cents(d, prev, V)); if (cents > err[sn]) err[sn] = cents; }
                        prev = d;
                    }
                    rt_destroy(c);
                }
                printf("doppler snapshots: worst pitch error in the 27 ms after an enable in mid-flight, cents: staircase %.2f, snapshots %.3f\n", err[0], err[1]);
                CHECK(err[1] < 0.3, "Doppler snapshots: an enable in mid-flight starts on pitch");
                CHECK(err[0] > 5.0, "Doppler snapshots: the staircase glides there (the enable check can fail)");
            }

            /* 8. A PLAY STARTS WHERE ITS COMMIT PUTS THE SOURCE. A pooled source sits at 1 m, then in
             *    one frame it is moved to 4 m and played. That move is not a motion: the delay
             *    starts on 4 m and stays. (Kept snapshots would sweep it there over a frame, a chirp
             *    on every such play.) */
            {
                char e[128] = {0};
                RtCore* c = dop_core(SWD, 1, 1.f, &h);
                if (c) {
                    const uint32_t snd2 = rt_load_sound(c, SWD, e, sizeof e);
                    DopSched k = { 0.0, 0 }; double tf, peak = 0; float prev = 0.f, first = 0.f; int played = -1;
                    for (int b = 0; b < 150; ++b) {
                        while (dop_frame_due(&k, dop_wall(b, 0u), 0, &tf)) {
                            if (tf > 0.4 && played < 0) { rt_source_set_pos(c, h, 4.f, 1.2f, 0.f); rt_source_play(c, h, snd2, true); played = b; }
                            dop_commit(c, tf);
                        }
                        rt_render(c, bus, N, &ts);
                        const float d = rt_doppler_delay(c, h);
                        if (played >= 0 && b == played) first = d;
                        if (played >= 0 && b > played && fabs((double)(d - prev)) > peak) peak = fabs((double)(d - prev));
                        prev = d;
                    }
                    printf("doppler snapshots: a source moved 3 m and played in one frame: first delay %.3f samples (want %.3f), largest step after it %.5f\n",
                           first, 4.0 * FS, peak);
                    CHECK(played >= 0 && fabs(first - 4.0 * FS) < 0.01 && peak < 0.01, "Doppler snapshots: a play starts at its committed position with no sweep");
                    rt_destroy(c);
                } else CHECK(0, "rt_create (Doppler snapshots, play)");
            }

            /* 9. A TRACKED LISTENER STILL DRIVES THE DELAY. The tracker's pose moves per block,
             *    outside any commit, so it is not in the snapshots: it ramps from the last block's
             *    pose to this one. A listener walking at 1.5 m/s toward a still source. */
            {
                RtCore* c = dop_core(SWD, 1, 6.f, &h);
                if (c) {
                    static PoseSlot slot;                                /* single writer (this thread) */
                    memset(&slot, 0, sizeof slot);
                    const float q[4] = { 0.f, 0.f, 0.f, 1.f };
                    const float p0[3] = { 0.f, 1.2f, 0.f };
                    pose_write(&slot, p0, q);
                    rt_set_tracker(c, &slot);
                    double worst = 0; float prev = 0.f;
                    for (int b = 0; b < 300; ++b) {                      /* 1.6 s: 6 m in to 3.6 m */
                        const float p[3] = { (float)(1.5 * (double)b * N / RATE), 1.2f, 0.f };
                        pose_write(&slot, p, q);
                        if (b % 3 == 0) rt_commit(c);                    /* a client that commits, and no listener in it */
                        rt_render(c, bus, N, &ts);
                        const float d = rt_doppler_delay(c, h);
                        if (b > 120) { const double cents = fabs(dop_cents(d, prev, -1.5)); if (cents > worst) worst = cents; }
                        prev = d;
                    }
                    printf("doppler snapshots: tracked listener walking at 1.5 m/s, worst pitch error %.4f cents\n", worst);
                    /* measured 0.006; a ramp that accumulates per sample gives 0.035 (rt.c, the closed form) */
                    CHECK(worst < 0.02, "Doppler snapshots: a tracked listener's motion is on pitch");
                    rt_set_tracker(c, NULL);
                    rt_destroy(c);
                } else CHECK(0, "rt_create (Doppler snapshots, tracker)");
            }
            /* 10. A FAST CLIENT DOES NOT RUN THE RING OUT. 240 Hz commits and one 140 ms frame: the
             *    playout delay grows to 35 commit intervals, and the ring holds 16 snapshots. The
             *    ring thins itself to cover the delay, so the source still follows its path. The
             *    path swings 1.5 m along the line of sight once a second: positions are what the
             *    snapshots interpolate, so on a straight line at constant speed any chord is exact
             *    and only a path that turns can show one. The reference is the exact delay at the
             *    playout clock's own time through the same smoother, in doubles. A ring that fills
             *    and stretches one segment over the rest plays 90 ms chords here, samples off. */
            {
                RtCore* c = dop_core(SWD, 1, 4.f, &h);
                if (c) {
                    const double kk = 1.0 / (0.032 * RATE);              /* BWA_DOPPLER_TAU */
                    double next = 0.0, p1 = 0, p2 = 0, t1_prev = 0, worst = 0, lag = 0; int fc = 0; uint32_t st = 0;
                    for (int b = 0; b < 340; ++b) {                      /* 1.8 s */
                        while (dop_wall(b, 0u) >= next) {
                            rt_source_set_pos(c, h, (float)(4.0 + 1.5 * sin(6.283185307179586 * next)), 1.2f, 0.f); dop_commit(c, next);
                            next += ++fc == 48 ? 0.140 : 1.0 / 240.0;    /* the long frame, at 0.2 s */
                        }
                        rt_render(c, bus, N, &ts);
                        const double d = rt_doppler_delay(c, h);
                        lag = rt_doppler_playout_lag(c, &st);
                        const double t1 = (double)(b + 1) * N - lag;     /* the playout time at this block's end, frames */
                        if (b == 75) p1 = p2 = d;                        /* 0.4 s: start the reference on the engine */
                        if (b > 75) for (uint32_t i = 0; i < N; ++i) {
                            const double tt = (t1_prev + (t1 - t1_prev) * (double)i / N) / RATE;
                            p1 += ((4.0 + 1.5 * sin(6.283185307179586 * tt)) * FS - p1) * kk; p2 += (p1 - p2) * kk;
                        }
                        if (b > 131 && fabs(d - p2) > worst) worst = fabs(d - p2);    /* 0.7 s on: one full swing */
                        t1_prev = t1;
                    }
                    printf("doppler snapshots: 240 Hz client after a 140 ms frame, playout %.1f ms behind, read delay within %.3f samples of the exact path\n",
                           lag / RATE * 1e3, worst);
                    CHECK(lag > 0.130 * RATE, "Doppler snapshots: the fast client's delay grew past the ring's 16 intervals (the check has its premise)");
                    CHECK(worst < 0.5, "Doppler snapshots: a client faster than the ring is long still follows its path");
                    rt_destroy(c);
                } else CHECK(0, "rt_create (Doppler snapshots, fast client)");
            }

            /* 11. A TRACKER THAT IS ATTACHED AND SILENT IS NOT A TRACKED LISTENER. Until the slot has
             *    a pose (Motive not streaming, a wrong body id) the listener is the committed one,
             *    and it must be read from the snapshots like the source: the two ride together at
             *    10 m/s and the delay holds. */
            {
                RtCore* c = dop_core(SWD, 1, 2.f, &h);
                if (c) {
                    static PoseSlot silent;                              /* never written */
                    memset(&silent, 0, sizeof silent);
                    rt_set_tracker(c, &silent);
                    DopSched k = { 0.0, 0 }; double tf; float d0 = 0.f, dev = 0.f;
                    const float q[4] = { 0.f, 0.f, 0.f, 1.f };
                    for (int b = 0; b < 282; ++b) {                      /* 1.5 s */
                        while (dop_frame_due(&k, dop_wall(b, 480u), 0, &tf)) {
                            const float x = (float)(10.0 * tf);
                            const float lp[3] = { x, 1.2f, 0.f };
                            rt_source_set_pos(c, h, x + 2.f, 1.2f, 0.f); rt_set_listener(c, lp, q); dop_commit(c, tf);
                        }
                        rt_render(c, bus, N, &ts);
                        const float d = rt_doppler_delay(c, h);
                        if (b == 94) d0 = d;
                        if (b > 94 && fabsf(d - d0) > dev) dev = fabsf(d - d0);
                    }
                    printf("doppler snapshots: a silent tracker attached, source riding with the committed listener: read delay excursion %.5f samples\n", dev);
                    CHECK(dev < 0.02f, "Doppler snapshots: an attached tracker with no pose leaves the committed listener in the snapshots");
                    rt_set_tracker(c, NULL);
                    rt_destroy(c);
                } else CHECK(0, "rt_create (Doppler snapshots, silent tracker)");
            }
            /* 12. A CLIENT'S CLOCK MAY STEP, STOP OR CHANGE, AND THE PLAYOUT COMES BACK (bwa_commit_stamped:
             *    the stamps are the client's, and a client's clock is not the engine's monotonic one).
             *    A 60 Hz client on 256-frame blocks in 480-frame pulls, the source receding at 0.5 m/s
             *    throughout; at 1.5 s its clock (0) steps back 1000 s, (1) steps forward 1000 s,
             *    (2) stops for 1 s while the commits go on, (3) gives way to unstamped commits for
             *    0.5 s, (4) gives way to the ENGINE's stamps for 0.5 s (bwa_commit on a device sink:
             *    a monotonic clock that reads days where the client's reads its own offsets, and the
             *    one switch the step rule does not cover, because it is for client clocks only).
             *    One second after the clock is good again the playout is back at the steady
             *    delay and on pitch, and nothing on the way was a chirp (a restart moves the target by
             *    speed x delay, 12 mm here). Without the restart: (0) holds one snapshot for 1000 s,
             *    (1) sits at the 150 ms cap for 4 s, (2) holds the newest snapshot for 4 s.
             *    (2) restarts each time the standing clock is late past the cap twice running, and
             *    what the stamps drifted by since the last restart stays in the READING until the
             *    window forgets it (4 s): rt_doppler_playout_lag counts from the earliest stamp the
             *    window holds. It is on pitch and inside the cap. */
            for (int mode = 0; mode < 5; ++mode) {
                static const char* const what[5] = { "steps back 1000 s", "steps forward 1000 s", "stops for 1 s", "gives way to unstamped commits",
                                                     "gives way to the engine's stamps" };
                RtCore* c = dop_core(SWD, 1, 1.f, &h);
                if (c) {
                    DopSched k = { 0.25, 0 }; double tf, lag_a = 0, lag_z = 0, lag_m = 0, sq = 0, worst = 0, shift = 0.0; int nq = 0, finite = 1;
                    uint32_t st = 0; float prev = 0.f;
                    const double good = mode == 2 ? 2.5 : mode >= 3 ? 2.0 : 1.5;   /* when the clock is good again */
                    for (int b = 0; b < 750; ++b) {                      /* 4 s */
                        while (dop_frame_due(&k, dop_wall(b, 480u), 0, &tf)) {
                            rt_source_set_pos(c, h, (float)(1.0 + 0.5 * tf), 1.2f, 0.f);
                            if (tf >= 1.5 && shift == 0.0) shift = mode == 0 ? -1000.0 : mode == 1 ? 1000.0 : 0.0;
                            double t = tf + shift;
                            if (mode == 2 && tf >= 1.5) t = tf < 2.5 ? 1.5 : tf - 1.0;
                            if (mode == 3 && tf >= 1.5 && tf < 2.0) rt_commit(c);
                            else if (mode == 4 && tf >= 1.5 && tf < 2.0) rt_commit_stamped(c, 300000000000000ull + (uint64_t)llround(tf * 1e9));
                            else rt_commit_client(c, ((uint64_t)1 << 62) + (uint64_t)(int64_t)llround(t * 1e9), 7u);
                        }
                        rt_render(c, bus, N, &ts);
                        const float d = rt_doppler_delay(c, h);
                        const double lag = rt_doppler_playout_lag(c, &st);
                        if (!isfinite(d) || !isfinite(lag)) finite = 0;
                        if (b == 270) lag_a = lag;                       /* 1.44 s: before */
                        if (mode >= 3 && b == 350) lag_m = lag;          /* 1.87 s: on the other clock */
                        const double sec = (double)(b + 1) * N / RATE;
                        if (b > 0 && sec > 1.5 && sec < good + 1.0) { const double ce = fabs(dop_cents(d, prev, 0.5)); if (ce > worst) worst = ce; }
                        if (sec >= good + 1.0 && sec < good + 1.5) { const double ce = dop_cents(d, prev, 0.5); sq += ce * ce; ++nq; lag_z = lag; }
                        prev = d;
                    }
                    const double rms = sqrt(sq / (nq ? nq : 1));
                    printf("doppler client clock, %s: playout %.1f ms before, %.1f ms a second after; pitch %.3f cents rms there, worst on the way %.2f cents\n",
                           what[mode], lag_a / RATE * 1e3, lag_z / RATE * 1e3, rms, worst);
                    CHECK(finite, "Doppler client clock: the delay and the playout stay finite");
                    CHECK(lag_a > 0.017 * RATE && lag_a < 0.045 * RATE, "Doppler client clock: the steady delay before the event (the check has its premise)");
                    CHECK(lag_z > 0.017 * RATE && lag_z < (mode == 2 ? 0.160 : 0.045) * RATE,
                          mode == 2 ? "Doppler client clock: the playout is inside the cap a second after a stopped clock runs again"
                                    : "Doppler client clock: the playout is back at the steady delay a second later");
                    CHECK(rms < DOP_SNAP_RMS_CENTS, "Doppler client clock: and on pitch");
                    CHECK(worst < 3.0, "Doppler client clock: nothing on the way was a chirp");
                    if (mode >= 3) CHECK(lag_m > 0.017 * RATE && lag_m < 0.045 * RATE, "Doppler client clock: a change of clock restarts the playout (no stamp compares across it)");
                    rt_destroy(c);
                } else CHECK(0, "rt_create (Doppler client clock)");
            }

            /* 13. THE SAME CLOCK, STEPPING BY LESS THAN THE 150 ms CAP, STANDING STILL, AND A SLOW
             *    FRAME. The 1000 s steps above are far outside anything the window holds; these are
             *    inside it, and until 2026-12-08 the forward ones were not seen at all (100 ms: the
             *    delay at the cap for 8 s). Same client, the event at 2 s, the window warm. What is
             *    pinned is which events RESTART the playout (rt_doppler_restarts) and where the
             *    delay is a second after:
             *      forward 100, 140 ms          one restart, the steady delay
             *      forward 20 ms                under the margin (half the delay, or an interval
             *                                   and 2 ms): played through, the delay the step longer
             *      a restart, then forward      THE WAIT: on the next commit the window holds no
             *      100 ms                       interval yet and the step is played through (one
             *                                   restart, the delay 100 ms longer); a frame after
             *                                   that, or 0.3 s later, it is a second restart
             *      forward 25, 60 ms behind     the delay holds the pull (61 ms), so the margin is
             *      2048-frame pulls             31 ms: 25 is played through and 60 restarts, in
             *                                   every phase of the pull now that one drain is
             *                                   judged as a whole
             *      back 20, 100 ms              no restart (the stamps clamp until the clock catches
             *                                   up). The reading is the step longer for 4 s and the
             *                                   delay is not: rt_doppler_playout_lag counts from the
             *                                   earliest stamp the window holds, which is the old
             *                                   clock's. test_commit_stamped fits the real one.
             *      back 140 ms                  one restart: no room under the cap, and the delay
             *                                   would be squeezed for 4 s
             *      stands 50 ms, then true      no restart: it reads as a frame that took 50 ms,
             *                                   and the delay is that much longer
             *      stands 300 ms, then true     two restarts (late past the cap twice running,
             *                                   then early by the whole cap when it is true again),
             *                                   the steady delay
             *      a frame takes 100 ms to      the stamp is the frame's START, so the commit is
             *      reach its commit             100 ms late and the next stamp 100 ms on: one event.
             *                                   No restart, and the delay is the one the ENGINE's
             *                                   stamps (made at the commit) leave, within 5 ms.
             *    And a TRUE clock never restarts, whatever the client does. A restart is a teleport
             *    by speed x delay, so a rule that fires on a true clock is worse than the step it
             *    was written for. The clients that each tripped a rule tried on the way
             *    (test_doppler_fft --stamped is the full sweep, 0 in every cell). The last three came
             *    with the second review, which removed the start-up wait with every test green,
             *    because every client here committed its first frame exactly on time:
             *      60 fps behind 2048-frame pulls from the first frame: the first drain holds three
             *        frames, oldest first, so the window's first lateness is its LATEST (no wait
             *        fired on the second commit)
             *      5 commits a second: every interval is a gap, none is learned, and the margin
             *        was half a short delay (one restart in 30 to 60 s). No interval, no rule now.
             *      a 4 s pause: the window is empty when the commits resume, as after a restart
             *        (a wait counted from the last restart alone did not cover it)
             *      a slow first frame alone before a 4096-frame pull: one lateness in the window
             *        and no interval, and the next pull holds six frames (a wait that counted
             *        frames and milliseconds ended inside that pull)
             *      a slow frame behind 4096-frame pulls: the commit is 140 ms and most of a pull
             *        late, 218 ms, past the cap, once (a rule on "late by more than the cap" fired)
             *      a frame 0.1% shorter than the pull: the lateness climbs 85 us a frame and then
             *        falls a whole pull, 81 ms below the window's earliest (an early margin of
             *        half the delay fired)
             *      a frame 0.1% longer: it falls 85 us a frame and then rises a whole pull, and
             *        stays (a rule on "late twice running, past half the cap" fired)
             *      frames that reach their commit 12.5 ms in, for 2 s, then at once: early by
             *        10.7 ms, less than a frame and more than half the 18 ms delay. The frame is 3
             *        blocks and starts 2 ms into one, so the lateness is 14 ms and then 3.3 ms
             *        exactly and the row does not turn on where a frame falls in a block.
             *      commits 40 ms behind their frames for 2 s, then on time, and a device that
             *        drops 43 ms of audio: every later lateness is lower, as after a step, and no
             *        stamp jumped (judging one drain as a whole restarted both, so the rule asks
             *        for a stamp interval longer than any in the window as well)
             *      a slow frame, then a 100 ms dropout a second later: the jump is its own drain's
             *      a clock that stands until the restart, then a 200 ms frame: "late twice
             *        running" ends with the restart, and one late commit after it is a gap */
            {
                enum { E_FWD, E_BACK, E_STICK, E_BUSY, E_NONE, E_TRUE, E_JIT, E_SLOW1, E_MULTI, E_QUEUE, E_XRUN, E_HXRUN, E_SKIP, E_STOPH, E_PAUSE, E_FWD2, E_HITCH, E_HITCH_ENGINE };
                #define DOP_Q (4096.0 / RATE)                     /* an 85 ms device pull */
                static const struct { int ev; double v; const char* what; int rst_lo, rst_hi; double add_lo, add_hi; uint32_t dev; double period, t0; int blocks; double dt; } EV[] = {
                    { E_FWD,   0.100, "steps forward 100 ms",   1, 1, -0.010, 0.010, 480u, 1.0 / 60.0, 0.25, 940 },
                    { E_FWD,   0.140, "steps forward 140 ms",   1, 1, -0.010, 0.010, 480u, 1.0 / 60.0, 0.25, 940 },
                    { E_FWD,   0.020, "steps forward 20 ms",    0, 0,  0.010, 0.030, 480u, 1.0 / 60.0, 0.25, 940 },
                    { E_BACK,  0.020, "steps back 20 ms",       0, 0,  0.005, 0.030, 480u, 1.0 / 60.0, 0.25, 940 },
                    { E_BACK,  0.100, "steps back 100 ms",      0, 0,  0.085, 0.110, 480u, 1.0 / 60.0, 0.25, 940 },
                    { E_BACK,  0.140, "steps back 140 ms",      1, 1, -0.010, 0.010, 480u, 1.0 / 60.0, 0.25, 940 },
                    { E_STICK, 0.050, "stands for 50 ms",       0, 0,  0.030, 0.060, 480u, 1.0 / 60.0, 0.25, 940 },
                    { E_STICK, 0.300, "stands for 300 ms",      2, 2, -0.010, 0.010, 480u, 1.0 / 60.0, 0.25, 940 },
                    /* THE WAIT. A 200 ms step forward restarts the playout; a second step lands on a
                     * window that holds one lateness and no interval. On the next commit the rule is
                     * still waiting, so the step is played through and the delay grows by it. One
                     * commit on the window holds an interval, and the step is a second restart. */
                    { E_FWD2,  0.100, "restarts, then steps forward 100 ms on the next frame", 1, 1, 0.080, 0.120, 480u, 1.0 / 60.0, 0.25, 940, 0.020 },
                    { E_FWD2,  0.100, "restarts, then steps forward 100 ms two frames later", 2, 2, -0.010, 0.010, 480u, 1.0 / 60.0, 0.25, 940, 0.040 },
                    { E_FWD2,  0.100, "restarts, then steps forward 100 ms 0.3 s later",     2, 2, -0.010, 0.010, 480u, 1.0 / 60.0, 0.25, 940, 0.300 },
                    { E_HITCH, 0.100, "is true; a frame takes 100 ms to reach its commit", 0, 0, 0.060, 0.125, 480u, 1.0 / 60.0, 0.25, 940 },
                    { E_HITCH_ENGINE, 0.100, "is the engine's; a frame takes 100 ms to reach its commit", 0, 0, 0.060, 0.125, 480u, 1.0 / 60.0, 0.25, 940 },
                    /* true clocks: only the restart count is checked (add_lo = add_hi = 0) */
                    { E_HITCH, 0.140, "is true; a frame takes 140 ms behind 4096-frame pulls", 0, 0, 0.0, 0.0, 4096u, 1.0 / 60.0, 0.25, 940 },
                    { E_NONE,  0.0,   "is true; the frame is 0.1% shorter than the pull",      0, 0, 0.0, 0.0, 4096u, DOP_Q * 0.999, 3.0 * DOP_Q + 0.0051, 1900 },
                    { E_NONE,  0.0,   "is true; the frame is 0.1% longer than the pull",       0, 0, 0.0, 0.0, 4096u, DOP_Q * 1.001, 4.0 * DOP_Q - 0.0051, 1900 },
                    { E_BUSY,  0.0125, "is true; commits 12.5 ms into the frame, then at once", 0, 0, 0.0, 0.0, 0u,   3.0 * N / RATE, 48.0 * N / RATE + 0.002, 940 },
                    /* the same client with a stamp jump as well: at 2 s it skips a frame (a stamp
                     * interval of two frames) and commits at once from then on. Early by 10.7 ms with
                     * a jump: only the margin's interval floor says this is not a step. */
                    { E_SKIP,  0.0125, "is true; commits 12.5 ms into the frame, then skips a frame and commits at once", 0, 0, 0.0, 0.0, 0u,   3.0 * N / RATE, 48.0 * N / RATE + 0.002, 940 },
                    /* the start: the first drain behind a deep pull holds three frames, the oldest
                     * first, so the window's first lateness is its LATEST (no wait: restarts at once).
                     * The start time puts all three ahead of one pull boundary (256 ms); at 0.25 s the
                     * first frame landed alone and the row passed with the wait removed. */
                    { E_TRUE,  0.0,   "is true; 60 fps behind 2048-frame pulls, from the first frame", 0, 0, 0.0, 0.0, 2048u, 1.0 / 60.0, 0.2147, 940 },
                    /* and a commit that trails its frame by a varying 0 to v, from the first frame: the
                     * window's first lateness is as likely its latest as its earliest. Until
                     * 2026-12-08 every client here made its first commit exactly on time, and the
                     * wait could be deleted with the suite green. */
                    { E_JIT,   0.002, "is true; 60 fps behind 480-frame pulls, commits 0 to 2 ms late from the first frame", 0, 0, 0.0, 0.0, 480u, 1.0 / 60.0, 0.25, 940 },
                    { E_JIT,   0.005, "is true; 60 fps behind 2048-frame pulls, commits 0 to 5 ms late from the first frame", 0, 0, 0.0, 0.0, 2048u, 1.0 / 60.0, 0.2147, 940 },
                    { E_JIT,   0.004, "is true; 90 fps behind 4096-frame pulls, commits 0 to 4 ms late from the first frame", 0, 0, 0.0, 0.0, 4096u, 1.0 / 90.0, 0.26, 940 },
                    /* a slow FIRST frame that lands alone in its pull: the window's one lateness is 16 ms,
                     * the next pull's six frames run from 85 ms down to 2, and nothing in the window
                     * says yet how far apart frames are */
                    { E_SLOW1, 0.016, "is true; the first frame takes 16 ms and lands alone before a 4096-frame pull", 0, 0, 0.0, 0.0, 4096u, 1.0 / 60.0, 0.2395, 940 },
                    /* and the next pull holds a skipped frame as well: a stamp interval of two frames
                     * in the drain that teaches the first interval. The window's largest interval is
                     * taken when the drain starts (none yet), not as each commit teaches one. */
                    { E_SLOW1, 0.016, "is true; the first frame takes 16 ms and lands alone before a 4096-frame pull, and the fifth is skipped", 0, 0, 0.0, 0.0, 4096u, 1.0 / 60.0, 0.2395, 940, 3.5 / 60.0 },
                    /* four commits a frame, all with the frame's time: their stamp intervals are 0, so
                     * the first frame teaches no interval however many commits it makes */
                    { E_MULTI, 0.030, "is true; 10 fps, four commits a frame, 0 to 30 ms late from the first frame", 0, 0, 0.0, 0.0, 0u, 0.1, 0.25, 940 },
                    /* AN EARLY ARRIVAL IS NOT A STEPPED CLOCK. Two true clocks whose lateness falls for
                     * good, as a forward step's does: a queue between the frame and the commit that
                     * clears (commits 40 ms behind their frames for 2 s, then on time), and a device
                     * that drops 43 ms of audio (the frame count falls behind the wall clock). The
                     * stamps never jumped, the snapshots are as true as before, and the playout is
                     * only further behind than it needs to be: no restart. A dropout as long as the
                     * cap is the one that restarts ("earlier by the whole cap" asks for no jump). */
                    { E_QUEUE, 0.040, "is true; commits 40 ms behind their frames for 2 s, then on time", 0, 0, 0.0, 0.0, 480u, 1.0 / 60.0, 0.25, 940 },
                    { E_QUEUE, 0.040, "is true; commits 40 ms behind their frames behind 2048-frame pulls, then on time", 0, 0, 0.0, 0.0, 2048u, 1.0 / 60.0, 0.25, 940 },
                    /* a frame 1 ms longer than every one before it is not a jump: the 2 ms of slack */
                    { E_QUEUE, 0.040, "is true; commits 40 ms behind their frames, then one frame is 1 ms long and they are on time", 0, 0, 0.0, 0.0, 480u, 1.0 / 60.0, 0.25, 940, 0.001 },
                    { E_XRUN,  0.043, "is true; the device drops 43 ms of audio",  0, 0, 0.0, 0.0, 480u, 1.0 / 60.0, 0.25, 940 },
                    { E_XRUN,  0.200, "is true; the device drops 200 ms of audio", 1, 1, 0.0, 0.0, 480u, 1.0 / 60.0, 0.25, 940 },
                    /* the jump is this DRAIN's: a slow frame a second earlier (a stamp interval of 77
                     * ms) must not leave the rule armed for a dropout that comes later */
                    { E_HXRUN, 0.100, "is true; a frame takes 60 ms, and a second later the device drops 100 ms of audio", 0, 0, 0.0, 0.0, 480u, 1.0 / 60.0, 0.25, 940 },
                    /* "late twice running" ends with the restart it causes. The clock stands until the
                     * playout restarts (the harness reads the count), then runs on from where it
                     * stood, and the next frame takes 200 ms to reach its commit: one late commit
                     * past the cap on a new timeline is a gap, not a second restart. */
                    { E_STOPH, 0.200, "stands until the playout restarts, runs on behind, and the next frame takes 200 ms", 1, 1, 0.0, 0.0, 480u, 1.0 / 60.0, 0.25, 940 },
                    /* slower than the cap: every interval is a gap and none is learned, so the margin
                     * never arms */
                    /* (a frame every 9727 samples, one short of 38 blocks: the lateness climbs a
                     * sample a commit and falls a whole block once in 51 s, which is where the old
                     * margin, half of a short delay, fired) */
                    { E_TRUE,  0.0,   "is true; 4.93 commits a second for 60 s, beating against the block", 0, 0, 0.0, 0.0, 0u,   9727.0 / RATE, 0.25, 11300 },
                    /* a pause as long as the window empties it: the first lateness back stands alone,
                     * as after a restart. Two phases of the resume against the pull (two more that never
                     * failed on any rule were dropped). */
                    { E_PAUSE, 4.0,   "is true; stops committing for 4 s, then resumes (phase 1)", 0, 0, 0.0, 0.0, 512u, 1.0 / 60.0, 0.2500, 1500 },
                    { E_PAUSE, 4.0,   "is true; stops committing for 4 s, then resumes (phase 3)", 0, 0, 0.0, 0.0, 512u, 1.0 / 60.0, 0.2581, 1500 },
                    /* behind a deep pull the delay holds the pull (61 ms here), and the step the rule
                     * plays through is half of it: a restart there costs speed x 61 ms. Only the
                     * restart count is read (add_lo = add_hi = 0). */
                    /* (this one starts 3.3 ms later, so the stepped frame is the newest of its pull,
                     * 2 ms late: early by 23 ms, past an interval and 2 ms and under half the delay) */
                    { E_FWD,   0.025, "steps forward 25 ms behind 2048-frame pulls (under half the delay)", 0, 0, 0.0, 0.0, 2048u, 1.0 / 60.0, 0.2533, 940 },
                    { E_FWD,   0.045, "steps forward 45 ms behind 2048-frame pulls",                        1, 1, 0.0, 0.0, 2048u, 1.0 / 60.0, 0.25, 940 },
                    { E_FWD,   0.060, "steps forward 60 ms behind 2048-frame pulls",                        1, 1, 0.0, 0.0, 2048u, 1.0 / 60.0, 0.25, 940 },
                    { E_FWD,   0.040, "steps forward 40 ms behind 4096-frame pulls (under half the delay)", 0, 0, 0.0, 0.0, 4096u, 1.0 / 60.0, 0.25, 940 },
                };
                double hitch_lag[2] = { 0, 0 };
                for (size_t i = 0; i < sizeof EV / sizeof EV[0]; ++i) {
                    RtCore* c = dop_core(SWD, 1, 1.f, &h);
                    if (!c) { CHECK(0, "rt_create (Doppler client clock, under the cap)"); continue; }
                    const int ev = EV[i].ev; const double v = EV[i].v, T0 = 2.0, T = EV[i].period;
                    const int truth = EV[i].add_lo == 0.0 && EV[i].add_hi == 0.0;
                    const double good = ev == E_STICK ? T0 + v : T0;
                    uint32_t jl = 2463534242u;                           /* E_JIT's own LCG: the row must not move with the suite */
                    #define DOP_JIT() (jl = jl * 1664525u + 1013904223u, v * (double)(jl >> 8) / 16777216.0)
                    double next = EV[i].t0, made = next + (ev == E_BUSY || ev == E_SKIP || ev == E_JIT || ev == E_MULTI || ev == E_SLOW1 || ev == E_QUEUE ? v : 0.0), shift = 0.0, lag_a = 0, lag_z = 0, sq = 0;
                    int hitch = ev >= E_HITCH || ev == E_HXRUN ? 1 : 0, nq = 0, finite = 1, wraps = 0; double a_prev = -1.0, u_prev = -1.0, rel = -1.0;
                    const double HT = ev == E_HXRUN ? 1.0 : T0, HV = ev == E_HXRUN ? 0.060 : v;   /* the slow frame: when, and how slow */
                    uint32_t st = 0; float prev = 0.f;
                    for (int b = 0; b < EV[i].blocks; ++b) {             /* 5 s, or 10 */
                        /* E_XRUN: from T0 the wall clock is v ahead of the frames rendered */
                        const double wall = dop_wall(b, EV[i].dev) + ((ev == E_XRUN || ev == E_HXRUN) && (double)b * N / RATE >= T0 ? v : 0.0);
                        while (made <= wall) {
                            const double tf = next;
                            rt_source_set_pos(c, h, (float)(1.0 + 0.5 * tf), 1.2f, 0.f);
                            if (tf >= T0 && shift == 0.0) shift = ev == E_FWD ? v : ev == E_BACK ? -v : 0.0;
                            if (ev == E_FWD2) shift = tf >= T0 + EV[i].dt ? 0.2 + v : tf >= T0 ? 0.2 : 0.0;
                            double t = tf + shift;
                            if (ev == E_STICK && tf >= T0 && tf < T0 + v) t = T0;
                            if (ev == E_STOPH && tf >= T0) t = rel < 0.0 ? T0 : T0 + T + (tf - rel);
                            if (ev == E_HITCH_ENGINE) dop_commit(c, made);      /* the engine stamps when the commit is made */
                            else for (int rep = ev == E_MULTI ? 4 : 1; rep > 0; --rep)
                                rt_commit_client(c, ((uint64_t)1 << 62) + (uint64_t)(int64_t)llround(t * 1e9), 7u);
                            /* the premise of the two beat rows: the lateness did fall, or rise, by most of a pull */
                            if (ev == E_NONE && a_prev >= 0.0 && fabs((wall - tf) - u_prev) > 0.9 * DOP_Q) ++wraps;
                            a_prev = wall; u_prev = wall - tf;
                            next += T;
                            if (ev == E_PAUSE && tf < T0 && next >= T0) next += v;       /* the client stops committing; its clock runs on */
                            if (ev == E_SKIP && tf < T0 && next >= T0) next += T;        /* one frame is never drawn */
                            if (ev == E_SLOW1 && EV[i].dt > 0.0 && tf < EV[i].t0 + EV[i].dt && next >= EV[i].t0 + EV[i].dt) next += T;
                            if (ev == E_QUEUE && tf < T0 && next >= T0) next += EV[i].dt;   /* 0 in the plain rows */
                            made = next + ((ev == E_BUSY || ev == E_SKIP || ev == E_QUEUE) && next < T0 ? v : ev == E_JIT || ev == E_MULTI ? DOP_JIT() : 0.0);
                            if (hitch == 1 && next >= HT) { made = next + HV; hitch = 2; }
                            else if (hitch == 2) { next += HV - T; made = next; hitch = 0; }
                        }
                        rt_render(c, bus, N, &ts);
                        if (ev == E_STOPH && rel < 0.0 && rt_doppler_restarts(c) > 0u) { rel = next; made = next + HV; hitch = 2; }
                        const float d = rt_doppler_delay(c, h);
                        const double lag = rt_doppler_playout_lag(c, &st);
                        if (!isfinite(d) || !isfinite(lag)) finite = 0;
                        if (b == 365) lag_a = lag;                       /* 1.95 s: before */
                        const double sec = (double)(b + 1) * N / RATE;
                        if (sec >= good + 1.0 && sec < good + 1.5) { const double ce = dop_cents(d, prev, 0.5); sq += ce * ce; ++nq; lag_z = lag; }
                        prev = d;
                    }
                    const double rms = sqrt(sq / (nq ? nq : 1));
                    const int rst = (int)rt_doppler_restarts(c);
                    printf("doppler client clock, %s: playout %.1f ms before, %.1f ms a second after; %d restart%s; pitch %.3f cents rms there\n",
                           EV[i].what, lag_a / RATE * 1e3, lag_z / RATE * 1e3, rst, rst == 1 ? "" : "s", rms);
                    CHECK(finite, "Doppler client clock, under the cap: the delay and the playout stay finite");
                    if (rst < EV[i].rst_lo || rst > EV[i].rst_hi) { ++fails; printf("FAIL: Doppler client clock %s: %d restarts, expected %d to %d\n", EV[i].what, rst, EV[i].rst_lo, EV[i].rst_hi); }
                    if (ev == E_NONE) CHECK(wraps >= 1, "Doppler client clock: the frame beat against the pull and the lateness wrapped (the check has its premise)");
                    if (truth) { rt_destroy(c); continue; }
                    CHECK(lag_a > 0.017 * RATE && lag_a < 0.045 * RATE, "Doppler client clock, under the cap: the steady delay before the event (the check has its premise)");
                    if (lag_z < lag_a + EV[i].add_lo * RATE || lag_z > lag_a + EV[i].add_hi * RATE) {
                        ++fails; printf("FAIL: Doppler client clock %s: the playout a second after is %.1f ms from where it was, expected %.0f to %.0f\n",
                                        EV[i].what, (lag_z - lag_a) / RATE * 1e3, EV[i].add_lo * 1e3, EV[i].add_hi * 1e3);
                    }
                    CHECK(rms < DOP_SNAP_RMS_CENTS, "Doppler client clock, under the cap: on pitch a second after");
                    if (ev >= E_HITCH) hitch_lag[ev - E_HITCH] = lag_z;
                    rt_destroy(c);
                }
                CHECK(hitch_lag[0] > 0 && hitch_lag[0] < hitch_lag[1] + 0.005 * RATE,
                      "Doppler client clock: a slow frame is counted once (the delay it leaves is the engine's stamps' delay, within 5 ms)");
                #undef DOP_Q
                #undef DOP_JIT
            }

            remove(SWD);
        } else CHECK(0, "write 1k sine wav (Doppler snapshots)");
    }

    /* engine-wide speed of sound (rt_set_speed_of_sound): every propagation delay derives from c.
     * The 3.43 m Doppler-delayed impulse that arrives at ~480 samples in air (343 m/s) arrives at
     * ~111 in water (1480 m/s) and ~960 at half air speed (slow-motion). */
    {
        RtCore* cs = rt_create(8, 4, RATE, CH);
        CHECK(cs != NULL, "rt_create (speed of sound)");
        if (cs) {
            const char* IW2 = "bwa_rt_imp_sos.wav";
            enum { IMP0S = 300 };                            /* past the onset envelope, as above */
            if (write_impulse_at_wav(IW2, IMP0S, 16 * N)) {
                uint32_t si2 = rt_load_sound(cs, IW2, err, sizeof err);
                static float scap[8 * N];
                rt_set_speed_of_sound(cs, 1480.f);           /* underwater */
                uint32_t hw = rt_source_create(cs);
                rt_source_set_pos(cs, hw, 3.43f, LD.ref[1], 0.f);
                rt_source_set_doppler(cs, hw, true);
                rt_source_play(cs, hw, si2, false);
                rt_commit(cs);
                render_capture_mono(cs, scap, 4);
                int peak_w = argmax_abs(scap, 4 * N);
                printf("sos: underwater arrival %d samples (want ~111)\n", peak_w);
                CHECK(peak_w >= IMP0S + 105 && peak_w <= IMP0S + 118, "c = 1480 -> the propagation delay shrinks 4.3x");
                rt_source_destroy(cs, hw); rt_commit(cs);

                rt_set_speed_of_sound(cs, 171.5f);           /* half air speed: slow-motion */
                uint32_t hs = rt_source_create(cs);
                rt_source_set_pos(cs, hs, 3.43f, LD.ref[1], 0.f);
                rt_source_set_doppler(cs, hs, true);
                rt_source_play(cs, hs, si2, false);
                rt_commit(cs);
                render_capture_mono(cs, scap, 8);
                int peak_s = argmax_abs(scap, 8 * N);
                printf("sos: slow-motion arrival %d samples (want ~960)\n", peak_s);
                CHECK(peak_s >= IMP0S + 950 && peak_s <= IMP0S + 972, "c = 171.5 -> the propagation delay doubles");
                rt_source_destroy(cs, hs); rt_commit(cs);
                remove(IW2);
            } else CHECK(0, "write impulse wav (sos)");
            rt_destroy(cs);
        }
    }

    /* distance->reverb send: the per-source wet send scales with the level, and (in distance mode) with
     * range. Measured via the aux-send energy the bus tap reports (the bed itself needs the SDK). */
    {
        RtCore* cr = rt_create(8, 4, RATE, CH);
        CHECK(cr != NULL, "rt_create (reverb send)");
        if (cr) {
            uint32_t rsnd = rt_load_sound(cr, WAV, err, sizeof err);
            rt_set_bus_tap(cr, test_tap, NULL);
            uint32_t hr = rt_source_create(cr);
            rt_source_play(cr, hr, rsnd, true);
            rt_source_set_pos(cr, hr, 2.f, 0.f, 0.f);
            rt_source_set_reflections(cr, hr, true);             /* full send, no distance scaling */
            g_aux_energy = 0; rt_commit(cr); render2(cr);
            double aux_full = g_aux_energy;
            rt_source_set_reflection_send(cr, hr, 0.5f);         /* halve the send level */
            g_aux_energy = 0; rt_commit(cr); render2(cr);
            double aux_half = g_aux_energy;
            CHECK(aux_full > 0 && fabs(aux_half - aux_full * 0.5) < aux_full * 0.05, "reflection_send scales the wet send");

            rt_source_set_reflection_send(cr, hr, 1.0f);
            rt_source_set_reflection_distance(cr, hr, true);     /* near = drier, far = wetter */
            rt_source_set_pos(cr, hr, 0.5f, 0.f, 0.f);           /* near (< 1 m -> floor send) */
            g_aux_energy = 0; rt_commit(cr); render2(cr);
            double aux_near = g_aux_energy;
            rt_source_set_pos(cr, hr, 8.f, 0.f, 0.f);            /* far (> 6 m -> full send) */
            g_aux_energy = 0; rt_commit(cr); render2(cr);
            double aux_far = g_aux_energy;
            CHECK(aux_near > 0 && aux_far > aux_near * 2.0, "distance->reverb send: far sends more than near");

            /* replay after disabling reflections must not bleed a stale send burst (refl_g_cur reset on play) */
            rt_source_set_reflection_distance(cr, hr, false);
            rt_source_set_pos(cr, hr, 2.f, 0.f, 0.f);
            rt_commit(cr); render2(cr);                          /* send ramps up to full */
            rt_source_stop(cr, hr);
            rt_source_set_reflections(cr, hr, false);            /* disable while stopped */
            rt_commit(cr);
            rt_source_play(cr, hr, rsnd, true);                  /* replay -> refl_g_cur reset to 0 */
            g_aux_energy = -1.0; rt_commit(cr);
            { bwa_timestamp ts = { 0, 0 }; rt_render(cr, bus, N, &ts); }   /* first block after replay */
            CHECK(g_aux_energy == 0.0, "replay after disabling reflections sends no stale burst");
            rt_source_destroy(cr, hr); rt_commit(cr);
            rt_destroy(cr);
        }
    }

    /* dual-band panning: low band amplitude-normalized (Sigma|g|=gain), high band power (Sigma g^2=gain^2) */
    {
        RtCore* cdb = rt_create(8, 4, RATE, CH);
        CHECK(cdb != NULL, "rt_create (dual-band)");
        if (cdb) {
            const char* LW = "bwa_rt_lo.wav";
            if (write_sine_wav(LW, 200.0, 8 * N)) {              /* a tone below the 700 Hz crossover */
                uint32_t sl = rt_load_sound(cdb, LW, err, sizeof err);
                uint32_t hd = rt_source_create(cdb);
                rt_source_play(cdb, hd, sl, true);
                rt_source_set_pos(cdb, hd, 1.0f, 0.0f, 1.0f);    /* off-speaker -> spreads across channels */
                rt_set_dual_band(cdb, 0); rt_commit(cdb); render2(cdb);
                double l2_off = total_l2(); int amax_off = argmax_channel();
                rt_set_dual_band(cdb, 1); rt_commit(cdb); render2(cdb);
                double l2_on = total_l2(); int amax_on = argmax_channel();
                /* amplitude-norm gains have lower L2 than power-norm for a spread source (the LF relies on
                 * coherent summation at the listener), and the panning DIRECTION is unchanged. */
                CHECK(l2_off > 0 && l2_on < 0.85 * l2_off, "dual-band LF uses amplitude norm (lower per-channel power)");
                /* ...and RE-WEIGHTED, not removed. "Lower" alone also passes a mixer that drops the low
                 * band's gain row (it did: the ratio fell from 0.47 to 0.26 and every check stayed green),
                 * so bound it from below with margin on both sides. */
                CHECK(l2_on > 0.35 * l2_off, "dual-band LF re-weighted, not dropped (L2 ratio ~0.47)");
                CHECK(amax_on == amax_off, "dual-band preserves the localization direction");
                /* the A/B toggle CROSSFADES (invariant 4): the first block after enabling lands BETWEEN
                 * single and dual, not straight at dual — a hard switch would step the LF re-weight in
                 * one sample. (dual L2 < single L2, so a gradual transition sits above the settled dual.) */
                {
                    bwa_timestamp tsd = { 0, 0 };
                    rt_set_dual_band(cdb, 0); rt_commit(cdb); render2(cdb);        /* settle back to single */
                    rt_set_dual_band(cdb, 1); rt_commit(cdb);
                    rt_render(cdb, bus, N, &tsd);  double l2_trans = total_l2();   /* one block: crossfade in progress */
                    CHECK(l2_trans > l2_on * 1.02 && l2_trans <= l2_off * 1.02,
                          "dual-band toggle crossfades (transition block between dual and single, not a jump)");
                }
                /* a HIGH tone (above the crossover) is unaffected by dual-band: it stays in the power band */
                const char* HW = "bwa_rt_hi.wav";
                if (write_sine_wav(HW, 5000.0, 8 * N)) {
                    uint32_t sh = rt_load_sound(cdb, HW, err, sizeof err);
                    uint32_t hh = rt_source_create(cdb);
                    rt_source_play(cdb, hh, sh, true);
                    rt_source_set_pos(cdb, hh, 1.0f, 0.0f, 1.0f);
                    rt_set_dual_band(cdb, 0); rt_commit(cdb); render2(cdb); double h_off = total_l2();
                    rt_set_dual_band(cdb, 1); rt_commit(cdb); render2(cdb); double h_on = total_l2();
                    double lf_chg = (l2_off - l2_on) / l2_off, hf_chg = h_off > 0 ? fabs(h_on - h_off) / h_off : 1;
                    CHECK(hf_chg < lf_chg, "dual-band changes the LF band more than the HF band");
                    rt_source_destroy(cdb, hh); rt_commit(cdb); remove(HW);
                } else CHECK(0, "write 5 kHz sine");
                /* the LF (amplitude) band must still attenuate with distance like the HF — the renorm
                 * targets ||g|| (which carries atten), not bare gain (which would cancel it). */
                rt_set_dual_band(cdb, 1);
                rt_source_set_pos(cdb, hd, 1.0f, 0.f, 0.f); rt_commit(cdb); render2(cdb); double lf_near = total_l2();
                rt_source_set_pos(cdb, hd, 4.0f, 0.f, 0.f); rt_commit(cdb); render2(cdb); double lf_far = total_l2();
                CHECK(lf_near > 0 && lf_far < 0.5 * lf_near, "dual-band LF attenuates with distance (atten preserved)");
                rt_source_destroy(cdb, hd); rt_commit(cdb); remove(LW);
            } else CHECK(0, "write 200 Hz sine");
            rt_destroy(cdb);
        }
    }

    /* direct-binaural mode (BWA_PROFILE_BINAURAL's rt half): point voices leave the speaker bus
     * and land on the 16-ch SH accumulator (phonon monitor basis) at their true direction, carrying
     * the layout's distance curve; beds keep rendering to the speaker bus (the diffuse layer). */
    {
        RtCore* cd = rt_create(8, 4, RATE, CH);
        CHECK(cd != NULL, "rt_create (direct)");
        if (cd) {
            rt_set_direct_ambi(cd, 1);
            uint32_t sd = rt_load_sound(cd, WAV, err, sizeof err);
            uint32_t vd = rt_source_create(cd);
            rt_source_play(cd, vd, sd, true);
            /* 1 m to the room -x of the default listener (LD.ref) */
            rt_source_set_pos(cd, vd, LD.ref[0] - 1.f, LD.ref[1], LD.ref[2]);
            rt_commit(cd); render2(cd);
            const float* d = rt_direct_ambi(cd);
            CHECK(d != NULL, "direct: rt_direct_ambi exposes the accumulator");
            CHECK(total_energy() < 1e-9, "direct: the point voice leaves the speaker bus silent");
            /* settled W (ACN0) = source(1.0) * atten(dist) * Y00; the const source makes it exact */
            const double a1 = atten_curve(1.f, LD.atten_ref_m, LD.atten_rolloff, LD.atten_min_lin);
            const double w1 = d ? d[0 * N + (N - 1)] : 0.0;
            CHECK(d && fabs(w1 - a1 * 0.2820948) < 2e-3, "direct: W = atten * Y00 for a unit source");
            /* the master gain reaches the direct field. It used to scale the speaker bus alone, which
             * this profile does not use for point voices, so the knob was inert on headphones
             * (found from the web playground's slider, 2026-09-22). Two blocks: one ramps, one lands. */
            rt_set_master_gain(cd, 0.5f); render2(cd); render2(cd);
            const double w_half = d ? d[0 * N + (N - 1)] : 0.0;
            CHECK(d && fabs(w_half - 0.5 * a1 * 0.2820948) < 2e-3, "direct: master gain 0.5 halves the SH field");
            rt_set_master_gain(cd, 1.f); render2(cd); render2(cd);
            /* the first-order lateral channel carries the direction: |Y(ACN1)| = atten * Y1 (a pure
             * -x source has no front/up component; laterality itself is pinned in monitor_test /
             * steam_decode_test, which decode this exact basis) */
            const double y1 = d ? d[1 * N + (N - 1)] : 0.0;
            CHECK(d && fabs(fabs(y1) - a1 * 0.4886025) < 2e-3, "direct: the lateral SH channel carries the direction");
            /* distance: re-solve at 3 m — the field scales by the layout curve's ratio */
            rt_source_set_pos(cd, vd, LD.ref[0] - 3.f, LD.ref[1], LD.ref[2]);
            rt_commit(cd); render2(cd);
            const double a3 = atten_curve(3.f, LD.atten_ref_m, LD.atten_rolloff, LD.atten_min_lin);
            const double w3 = d ? d[0 * N + (N - 1)] : 0.0;
            CHECK(d && w1 > 0 && fabs(w3 / w1 - a3 / a1) < 1e-2,
                  "direct: distance attenuation follows the layout curve");
            rt_source_stop(cd, vd); render2(cd);
            /* a bed passes SH->SH into the direct FIELD (one diagonal per channel), not the
             * speaker bus: W keeps the orthonormal rescale, X (front) flips sign with the axis
             * change (canon front = room +z, phonon front = room -z). */
            const char* AMB = "bwa_rt_dir_amb.wav";
            if (write_ambix4_wav(AMB, 0.5f, 0.f, 0.f, 0.25f, 4 * N)) {   /* W + X (front) */
                uint32_t sb = rt_load_ambix(cd, AMB, err, sizeof err);
                uint32_t vb = rt_source_create(cd);
                rt_source_play(cd, vb, sb, true);
                rt_commit(cd); render2(cd);
                CHECK(total_energy() < 1e-9, "direct: the bed leaves the speaker bus silent");
                const double bw = d ? d[0 * N + (N - 1)] : 0.0;
                const double bx = d ? d[3 * N + (N - 1)] : 0.0;
                CHECK(d && fabs(bw - 0.5 * 0.2820948) < 2e-3, "direct: bed W passes with the orthonormal rescale");
                CHECK(d && fabs(bx - 0.25 * -0.4886025) < 2e-3, "direct: bed X passes with the axis-flip sign");
                remove(AMB);
            } else CHECK(0, "write direct-mode ambix wav");
            rt_destroy(cd);
        }
    }

    /* direct mode 2 (the per-voice point taps): a spread-0 voice rides its own mono slot
     * (slot = source x atten, published with its direction) and leaves the SH field empty;
     * at full spread the split flows the other way — the slot drains and the omni-tapered
     * field carries the energy. No path switch, just the solve. */
    {
        RtCore* c2 = rt_create(8, 4, RATE, CH);
        CHECK(c2 != NULL, "rt_create (direct mode 2)");
        if (c2) {
            rt_set_direct_ambi(c2, 2);
            uint32_t s2 = rt_load_sound(c2, WAV, err, sizeof err);
            uint32_t v2 = rt_source_create(c2);
            rt_source_play(c2, v2, s2, true);
            rt_source_set_pos(c2, v2, LD.ref[0] - 1.f, LD.ref[1], LD.ref[2]);
            rt_commit(c2); render2(c2);
            const RtDirectVoice* dv = NULL;
            uint32_t nv = rt_direct_voices(c2, &dv);
            CHECK(nv > 0 && dv != NULL, "mode2: rt_direct_voices exposes the view");
            const double a1 = atten_curve(1.f, LD.atten_ref_m, LD.atten_rolloff, LD.atten_min_lin);
            int vi = -1;
            for (uint32_t i = 0; i < nv; ++i) if (dv[i].active) { vi = (int)i; break; }
            CHECK(vi >= 0, "mode2: the point voice publishes a tap");
            if (vi >= 0) {
                CHECK(fabs(dv[vi].mono[N - 1] - a1) < 2e-3, "mode2: slot = source x atten at spread 0");
                CHECK(dv[vi].dir[0] < -0.9f, "mode2: the published dir points at room -x");
                /* the master gain reaches the per-voice point tap too (same defect as the SH field) */
                rt_set_master_gain(c2, 0.5f); render2(c2); render2(c2);
                CHECK(fabs(dv[vi].mono[N - 1] - 0.5 * a1) < 2e-3, "mode2: master gain 0.5 halves the point tap");
                rt_set_master_gain(c2, 1.f); render2(c2); render2(c2);
            }
            const float* fld = rt_direct_ambi(c2);
            double fe = 0; for (int k = 0; fld && k < 16 * N; ++k) fe += fabs(fld[k]);
            CHECK(fld && fe < 1e-6, "mode2: the SH field stays empty at spread 0");
            rt_source_set_spread(c2, v2, 1.f);
            rt_commit(c2); render2(c2); render2(c2);
            fe = 0; for (int k = 0; fld && k < 16 * N; ++k) fe += fabs(fld[k]);
            CHECK(vi >= 0 && fabs(dv[vi].mono[N - 1]) < 1e-4, "mode2: the slot drains at full spread");
            CHECK(fe > 1e-2, "mode2: the tapered field carries a fully-wide source");
            rt_destroy(c2);
        }
    }

    /* direct mode: the pathing accumulator (already phonon-basis SH) sums into the direct field;
     * the speaker-decode path tap is skipped entirely. Field ACN0 settles on dry W + indirect W. */
    {
        RtCore* c3 = rt_create(8, 4, RATE, CH);
        CHECK(c3 != NULL, "rt_create (direct path)");
        if (c3) {
            rt_set_direct_ambi(c3, 1);
            uint32_t s3 = rt_load_sound(c3, WAV, err, sizeof err);
            uint32_t v3 = rt_source_create(c3);
            rt_source_play(c3, v3, s3, true);
            rt_source_set_pos(c3, v3, LD.ref[0], LD.ref[1], LD.ref[2] + 2.f);
            rt_set_path_tap(c3, test_path_tap, NULL, 4);
            rt_source_set_pathing(c3, v3, true);
            const float want[4] = { 0.4f, 0.2f, -0.1f, 0.25f };
            rt_set_pathing(c3, v3, want, NULL, 4);
            g_path_calls = 0;
            rt_commit(c3); render2(c3);
            CHECK(g_path_calls == 0, "direct: the speaker path tap is skipped");
            const float* fld = rt_direct_ambi(c3);
            const double a2 = atten_curve(2.f, LD.atten_ref_m, LD.atten_rolloff, LD.atten_min_lin);
            CHECK(fld && fabs(fld[0 * N + (N - 1)] - (a2 * 0.2820948 + 0.4)) < 5e-3,
                  "direct: the indirect field sums into the direct field");
            rt_destroy(c3);
        }
    }

    /* An occlusion publish made straight after rt_source_create, before the audio thread has
     * drained the create. CMD_SRC_CREATE used to clear the publish slot, so the level was lost
     * until the caller changed it again, and every test that published before its first render
     * (the zero-band one below among them) ran with no occlusion at all. Two cores, same source,
     * one publishes 0.1: the levels must differ by about 20 dB. */
    {
        double en[2] = { 0, 0 };
        for (int k = 0; k < 2; ++k) {
            RtCore* co = rt_create(8, 4, RATE, CH);
            CHECK(co != NULL, "rt_create (occlusion before the first block)");
            if (!co) continue;
            rt_set_limiter(co, 0);
            uint32_t so = rt_load_sound(co, WAV, err, sizeof err);
            uint32_t vo = rt_source_create(co);
            if (k == 1) rt_set_occlusion(co, vo, 0.1f);      /* no render between create and publish */
            rt_source_play(co, vo, so, true);
            set_pos_spk(co, vo, 3);
            rt_commit(co);
            bwa_timestamp to = { 0, 0 };
            for (int b = 0; b < 8; ++b) rt_render(co, bus, N, &to);
            en[k] = total_energy();
            rt_destroy(co);
        }
        /* total_energy sums magnitudes, so a level of 0.1 reads as a ratio of 0.1 */
        CHECK(en[0] > 0.0 && en[1] > 0.05 * en[0] && en[1] < 0.2 * en[0],
              "occlusion published before the create is drained still applies (-20 dB)");
    }

    /* occlusion EQ at band gain EXACTLY 0: legal at the ABI ([0,1]), and the EQ_SLEW glide reaches
     * exact 0 under the FTZ mode rt_render sets — which used to make the RBJ peak design divide by
     * zero and emit NaN coefficients. The poison only appears once the glide has fully settled
     * (>200 blocks), and the limiter scrubs NaN to silence, so this renders LONG with the limiter
     * OFF and asserts the raw bus stays finite. */
    {
        RtCore* cz = rt_create(8, 4, RATE, CH);
        CHECK(cz != NULL, "rt_create (eq zero band)");
        if (cz) {
            rt_set_limiter(cz, 0);                       /* the limiter must not mask NaN as silence */
            uint32_t sz = rt_load_sound(cz, WAV, err, sizeof err);
            uint32_t vz = rt_source_create(cz);
            rt_source_play(cz, vz, sz, true);
            set_pos_spk(cz, vz, 3);
            const float zero_band[3] = { 1.f, 0.f, 1.f };   /* band 1 = the PEAK section: A=0 is the
                                                             * Inf*0=NaN design (the shelves only
                                                             * degrade to a marginal double pole) */
            rt_set_occlusion_eq(cz, vz, 1.0f, zero_band);
            rt_commit(cz);
            bwa_timestamp tz = { 0, 0 };
            int finite = 1;
            for (int b = 0; b < 400 && finite; ++b) {    /* well past the glide landing on exact 0 */
                rt_render(cz, bus, N, &tz);
                for (int i = 0; i < CH * N; ++i) if (!isfinite(bus[i])) { finite = 0; break; }
            }
            CHECK(finite, "a 0 band gain never reaches the biquad design (bus stays finite, limiter off)");
            CHECK(total_energy() > 0.0, "the floored band still renders the voice (not silenced)");
            rt_destroy(cz);
        }
        /* Unit pin: gain 0 into the shared RBJ design (the PEAK variant) must yield finite
         * coefficients — alpha/A at A=0 is Inf and the a0-normalize is Inf*0 = NaN. The render
         * above cannot pin this on every toolchain: whether the live glide REACHES exact 0 under
         * FTZ is codegen-dependent (an FMA-contracted build flushes to 0; plain mul/add stalls at
         * FLT_MIN), so the design-time floor gets its own deterministic check. */
        {
            float co[5];
            bwa_biquad_rbj(BWA_BIQUAD_PEAK, cos(0.33), sin(0.33) / (2.0 * 0.707), 0.0, co);
            int fin = 1;
            for (int k = 0; k < 5; ++k) if (!isfinite(co[k])) fin = 0;
            CHECK(fin, "RBJ peak design at gain 0 stays finite (the A floor)");
        }
    }

    /* rt_set_pathing fence: the sim thread is the untrusted producer here (same contract as
     * rt_set_direct). NaN/Inf shCoeffs must cleanse to 0, finite-but-absurd ones must cap at
     * BWA_MAX_GAIN, and a NaN/0 EQ band must not reach the biquad design. */
    {
        RtCore* cf = rt_create(8, 4, RATE, CH);
        CHECK(cf != NULL, "rt_create (path fence)");
        if (cf) {
            rt_set_limiter(cf, 0);
            uint32_t sf = rt_load_sound(cf, WAV, err, sizeof err);
            uint32_t vf = rt_source_create(cf);
            rt_source_play(cf, vf, sf, true);
            set_pos_spk(cf, vf, 2);
            rt_set_path_tap(cf, test_path_tap, NULL, 4);
            rt_source_set_pathing(cf, vf, true);
            const float bad_sh[4] = { NAN, INFINITY, 3e38f, 0.5f };
            const float bad_eq[3] = { NAN, 0.f, 1.f };
            rt_set_pathing(cf, vf, bad_sh, bad_eq, 4);
            rt_commit(cf);
            bwa_timestamp tf = { 0, 0 };
            int finite = 1;
            for (int b = 0; b < 32 && finite; ++b) {     /* settle the sh ramp + the EQ glide */
                rt_render(cf, bus, N, &tf);
                for (int i = 0; i < CH * N; ++i) if (!isfinite(bus[i])) { finite = 0; break; }
            }
            CHECK(finite, "NaN/Inf/absurd path publish never reaches the bus non-finite");
            int cap_ok = 1;
            for (int k = 0; k < 4; ++k)
                if (!isfinite(g_path_cap[k]) || fabsf(g_path_cap[k]) > BWA_MAX_GAIN * 1.01f) cap_ok = 0;
            CHECK(cap_ok, "published shCoeffs land cleansed (NaN/Inf -> 0) and magnitude-capped");
            rt_destroy(cf);
        }
    }

    /* DIRECT output-channel route (rt_source_set_channel): the psychophysics reference condition.
     * The observable is deliberately absolute, not relative: a constant-1.0 asset at gain 1 through a
     * one-hot vector must land at EXACTLY 1.0 on the routed channel (the default layout's trims are
     * unity), which simultaneously pins "no distance attenuation" — the panned solve at the same
     * position is well under 1. And the switch must RAMP: the first block after the command starts at
     * silence and lands on 1, which a jump would show as a full-level sample 0. */
    {
        RtCore* cd = rt_create(8, 4, RATE, CH);
        CHECK(cd != NULL, "rt_create (direct channel)");
        if (cd) {
            rt_set_limiter(cd, 0);                     /* a constant 1.0 would otherwise be pulled down */
            uint32_t ds = rt_load_sound(cd, WAV, err, sizeof err);
            uint32_t h  = rt_source_create(cd);
            rt_source_play(cd, h, ds, true);
            set_pos_spk(cd, h, 7);                     /* panned: speaker 7's position */
            rt_commit(cd);
            bwa_timestamp ts = { 0, 0 };
            rt_render(cd, bus, N, &ts); rt_render(cd, bus, N, &ts);
            CHECK(argmax_channel() == 7, "direct channel: panned baseline localizes to 7");
            const double panned7 = chan_energy(7) / (double)N;
            CHECK(panned7 < 0.9, "direct channel: the PANNED solve is attenuated (so the route's 1.0 means something)");

            rt_source_set_channel(cd, h, 3);           /* route to channel 3; no commit needed */
            rt_render(cd, bus, N, &ts);                /* the ramp block */
            const float first = fabsf(bus[(size_t)3 * N + 0]), last = fabsf(bus[(size_t)3 * N + N - 1]);
            CHECK(first < 0.05f && last > 0.95f,
                  "direct channel: switching IN ramps across the block (a jump would start at full level)");
            rt_render(cd, bus, N, &ts);                /* settled */
            const double e3 = chan_energy(3) / (double)N;
            double rest = 0;
            for (int k = 0; k < CH; ++k) if (k != 3) rest += chan_energy(k);
            CHECK(fabs(e3 - 1.0) < 0.01,
                  "direct channel: the routed channel carries the asset at unity (no attenuation, no spread)");
            CHECK(rest < 1e-6, "direct channel: every OTHER channel is silent");

            /* The suppressions the reference depends on. Each one chosen so it would MOVE this
             * constant-1.0 level if it ran: full spread would scatter energy onto the other channels,
             * the steep attenuation override would crush the level, occlusion multiplies it by 0.1,
             * and a dipole aimed straight away from the listener nulls it. (Air absorption and
             * Doppler are suppressed too but are deliberately NOT asserted here: a low-pass and a
             * delay are both identities on a constant signal, so the check could not fail.) */
            rt_source_set_spread(cd, h, 1.f);
            rt_source_set_attenuation(cd, h, 0.1f, 4.f, 0.f);   /* would crush a panned voice */
            rt_set_occlusion(cd, h, 0.1f);                      /* would take 20 dB off */
            {   const float* sp7 = LD.speakers[7].pos;
                float fx = LD.ref[0]-sp7[0], fy = LD.ref[1]-sp7[1], fz = LD.ref[2]-sp7[2];
                const float fl = sqrtf(fx*fx + fy*fy + fz*fz);
                const float fwd[3] = { -fx/fl, -fy/fl, -fz/fl };   /* points AWAY: cos = -1 */
                rt_source_set_directivity_manual(cd, h, fwd, 0.5f, 1.f);   /* |0.5 + 0.5cos| = 0 */
            }
            rt_commit(cd);
            for (int b = 0; b < 8; ++b) rt_render(cd, bus, N, &ts);
            double rest2 = 0;
            for (int k = 0; k < CH; ++k) if (k != 3) rest2 += chan_energy(k);
            CHECK(fabs(chan_energy(3) / (double)N - 1.0) < 0.01 && rest2 < 1e-6,
                  "direct channel: spread/attenuation/occlusion/directivity do not touch a routed voice");

            /* -1 (BWA_CHANNEL_AUTO) is the ONLY negative. Any other one is refused at the control
             * thread, so the route must SURVIVE it. Folding it into AUTO instead sends the voice
             * back to the panner: channel 3 would collapse and 7 would take over, which is exactly
             * the state the next stanza asserts, so this has a full-scale margin either way. */
            rt_source_set_channel(cd, h, -5);
            for (int b = 0; b < 4; ++b) rt_render(cd, bus, N, &ts);
            CHECK(fabs(chan_energy(3) / (double)N - 1.0) < 0.01 && argmax_channel() == 3,
                  "direct channel: a negative that is not AUTO is refused (the route holds)");

            rt_source_set_channel(cd, h, -1);                    /* BWA_CHANNEL_AUTO: back to the panner */
            rt_render(cd, bus, N, &ts);                          /* the ramp-out block */
            const float back0 = fabsf(bus[(size_t)3 * N + 0]), back1 = fabsf(bus[(size_t)3 * N + N - 1]);
            CHECK(back0 > 0.95f && back1 < 0.15f,
                  "direct channel: switching OUT ramps too (channel 3 decays across the block)");
            rt_source_set_spread(cd, h, 0.f);
            rt_source_set_attenuation(cd, h, 0.f, 0.f, 0.f);
            rt_set_occlusion(cd, h, 1.f);
            {   const float fwd[3] = { 0.f, 0.f, 1.f };
                rt_source_set_directivity_manual(cd, h, fwd, 0.f, 1.f); }   /* weight 0 = off */
            rt_commit(cd);
            for (int b = 0; b < 8; ++b) rt_render(cd, bus, N, &ts);
            CHECK(argmax_channel() == 7 && chan_energy(3) < chan_energy(7),
                  "direct channel: AUTO restores the spatial solve (position was remembered)");
            rt_destroy(cd);
        }
    }

    /* ONSET ENVELOPE (every play's 5 ms raised cosine) and its opt-out (rt_source_set_onset_ramp).
     * A constant-1.0 asset routed dry to one channel makes each output sample exactly the onset
     * gain, so the envelope reads off the bus directly. The reference is computed HERE in double
     * from the formula, not read from the engine's table, so a wrong table cannot agree with itself.
     * Run at two block sizes and three start offsets each: the envelope must be the same samples
     * whatever the block size and wherever the start falls in its block (the old onset was a linear
     * ramp from the start to the block end, so it failed both). Timestamps advance, so play_at
     * offsets land where they say (block_start comes from sample_pos). */
    {
        static float ob[CH * 512];                       /* one block, either size */
        static float ot[2 * 512];                        /* two consecutive blocks of one channel */
        const uint32_t OL = (uint32_t)lround(0.005 * RATE);   /* 240 at 48 kHz */
        #define ONSET_ENV(k) ((k) >= OL ? 1.0 : 0.5 - 0.5 * cos(3.14159265358979323846 * (double)(k) / (double)OL))
        const char* ZWAV = "bwa_rt_fzero.wav";
        CHECK(write_const_wav(ZWAV, 0.0f, 8 * N), "write zero wav (onset)");
        const uint32_t sizes[2] = { 256u, 512u };
        char msg[200];
        for (int si = 0; si < 2; ++si) {
            const uint32_t nb = sizes[si];
            RtCore* oc = rt_create(8, 4, RATE, CH);
            CHECK(oc != NULL, "rt_create (onset)");
            if (!oc) continue;
            rt_set_limiter(oc, 0);                       /* a constant 1.0 would otherwise be pulled down */
            const uint32_t one = rt_load_sound(oc, WAV, err, sizeof err);
            const uint32_t zero = rt_load_sound(oc, ZWAV, err, sizeof err);
            const uint32_t h = rt_source_create(oc);
            rt_source_set_channel(oc, h, 3);
            uint64_t pos = 0;
            /* render one block and append channel `ch` to ot at block index b */
            #define ONSET_BLOCK(ch, b) do { bwa_timestamp tso = { pos, 0 }; rt_render(oc, ob, nb, &tso); pos += nb; \
                                            memcpy(ot + (size_t)(b) * nb, ob + (size_t)(ch) * nb, nb * sizeof(float)); } while (0)
            const uint32_t offs[3] = { 0u, nb / 2u, nb - 1u };

            /* default ON: 0 before the start, the raised cosine from it, exactly 1 from k = L */
            for (int k = 0; k < 3; ++k) {
                const uint32_t off = offs[k];
                rt_source_play_at(oc, h, one, true, pos + off); rt_commit(oc);
                ONSET_BLOCK(3, 0); ONSET_BLOCK(3, 1);
                double worst = 0.0; int before_ok = 1;
                for (uint32_t i = 0; i < 2 * nb; ++i) {
                    if (i < off) { if (ot[i] != 0.f) before_ok = 0; continue; }
                    const double d = fabs((double)ot[i] - ONSET_ENV(i - off));
                    if (d > worst) worst = d;
                }
                snprintf(msg, sizeof msg, "onset ramp: block %u offset %u follows the 5 ms raised cosine (worst %.2g, first %.3g, at L %.7f)",
                         nb, off, worst, ot[off], ot[off + OL]);
                CHECK(before_ok && worst < 1e-6 && ot[off] == 0.f && ot[off + OL] == 1.f, msg);
            }
            /* a start two blocks out: skipped blocks are silent and the envelope still starts at k = 0 */
            {
                rt_source_play_at(oc, h, one, true, pos + 2 * nb + 37); rt_commit(oc);
                float pk = 0.f;
                for (int b = 0; b < 2; ++b) { ONSET_BLOCK(3, 0); for (uint32_t i = 0; i < nb; ++i) pk = fmaxf(pk, fabsf(ot[i])); }
                ONSET_BLOCK(3, 0); ONSET_BLOCK(3, 1);
                CHECK(pk == 0.f && ot[37] == 0.f && fabs(ot[37 + 100] - ONSET_ENV(100)) < 1e-6,
                      "onset ramp: a start two blocks ahead is silent until its block, then starts the envelope");
            }
            /* only the onset changed: a stop still ramps out linearly across its block */
            rt_source_stop(oc, h); rt_commit(oc);
            ONSET_BLOCK(3, 0);
            snprintf(msg, sizeof msg, "onset ramp: a stop still ramps out over a block (first %.3f mid %.3f last %.4f)",
                     ot[0], ot[nb / 2], ot[nb - 1]);
            CHECK(ot[0] > 0.99f && fabsf(ot[nb / 2] - 0.5f) < 0.01f && fabsf(ot[nb - 1]) < 0.01f, msg);

            /* OFF: the asset verbatim from the start sample. Every trial is a REPLAY of the same
             * source, so passing all three after one call is the "sticky across plays" pin. */
            rt_source_set_onset_ramp(oc, h, false);
            for (int k = 0; k < 3; ++k) {
                const uint32_t off = offs[k];
                rt_source_play_at(oc, h, one, true, pos + off); rt_commit(oc);
                ONSET_BLOCK(3, 0); ONSET_BLOCK(3, 1);
                int ok = 1;
                for (uint32_t i = 0; i < 2 * nb; ++i) if (ot[i] != (i < off ? 0.f : 1.f)) ok = 0;
                snprintf(msg, sizeof msg, "onset ramp off: block %u offset %u is verbatim from the start sample (start %.3f)",
                         nb, off, ot[off]);
                CHECK(ok, msg);
            }
            /* toggled after the play, before its first block renders: applies to that play (both ways) */
            rt_source_play_at(oc, h, one, true, pos + 11);
            rt_source_set_onset_ramp(oc, h, true);
            rt_commit(oc);
            ONSET_BLOCK(3, 0);
            CHECK(ot[11] == 0.f && fabs(ot[11 + 100] - ONSET_ENV(100)) < 1e-6,
                  "onset ramp: turned on after the play but before its first block, the play still ramps");
            rt_source_set_onset_ramp(oc, h, true);        /* ON going in, so the OFF below must take */
            rt_source_play_at(oc, h, one, true, pos + 11);
            rt_source_set_onset_ramp(oc, h, false);
            rt_commit(oc);
            ONSET_BLOCK(3, 0);
            CHECK(ot[10] == 0.f && ot[11] == 1.f,
                  "onset ramp: turned off after the play but before its first block, the play is verbatim");

            /* GATE-CLOSED first block (opt-out still OFF here). CMD_PLAY opens the pause gate, so a
             * scheduled start cancelled before it begins, or a play paused in the same frame, would
             * mix its first block with the gate closing 1 -> 0; with the gains at target and no
             * envelope that is a full-level onset. Such a play never sounds at all: the peak is
             * EXACTLY 0. Run under both settings. */
            for (int on = 0; on < 2; ++on) {
                rt_source_set_onset_ramp(oc, h, on != 0);
                float pk = 0.f;
                rt_source_play_at(oc, h, one, true, pos + nb + 100);   /* starts in the NEXT block */
                rt_source_stop(oc, h);                                 /* ...cancelled before it */
                rt_commit(oc);
                for (int b = 0; b < 3; ++b) { ONSET_BLOCK(3, 0); for (uint32_t i = 0; i < nb; ++i) pk = fmaxf(pk, fabsf(ot[i])); }
                snprintf(msg, sizeof msg, "onset ramp %s: a scheduled start stopped before it begins never sounds (peak %.3f, block %u)",
                         on ? "on" : "off", pk, nb);
                CHECK(pk == 0.f && !rt_source_is_playing(oc, h), msg);
                pk = 0.f;
                rt_source_play_at(oc, h, one, true, pos + 50);
                rt_source_set_paused(oc, h, true);                     /* paused in the same frame */
                rt_commit(oc);
                for (int b = 0; b < 2; ++b) { ONSET_BLOCK(3, 0); for (uint32_t i = 0; i < nb; ++i) pk = fmaxf(pk, fabsf(ot[i])); }
                snprintf(msg, sizeof msg, "onset ramp %s: a play paused in the same frame stays silent (peak %.3f, block %u)",
                         on ? "on" : "off", pk, nb);
                CHECK(pk == 0.f && rt_source_get_position(oc, h) == 0, msg);
                /* un-pause: the gate ramps in over the block, and the envelope runs with it EVEN
                 * WITH THE OPT-OUT, because this first mixed block does not have the gate open */
                rt_source_set_paused(oc, h, false); rt_commit(oc);
                ONSET_BLOCK(3, 0);
                double worst = 0.0;
                for (uint32_t i = 0; i < nb; ++i) {
                    const double d = fabs((double)ot[i] - ONSET_ENV(i) * ((double)i / (double)nb));
                    if (d > worst) worst = d;
                }
                snprintf(msg, sizeof msg, "onset ramp %s: the un-pause of a never-heard play is gate ramp x envelope (worst %.2g, block %u)",
                         on ? "on" : "off", worst, nb);
                CHECK(worst < 1e-5, msg);
            }
            rt_source_set_onset_ramp(oc, h, true);


            /* SCHEDULED STOPS near the start. A stop_at strictly AFTER the start sample is a short play,
             * not a cancel: it must sound (the envelope times the stop's one-block fade), and with the
             * opt-out too, because a first block whose gate is closing keeps the envelope. A stop_at at
             * or before the start sample is a cancel: silent. And the stop fires in the block that
             * CONTAINS stop_at, so one on the next block's first sample leaves this block whole. */
            for (int on = 1; on >= 0; --on) {
                rt_source_set_onset_ramp(oc, h, on != 0);
                /* (1) stop_at = start + 1: this block is envelope x (1 - k/nr), the next one silent */
                {
                    const uint32_t off = 10, nr = nb - off;
                    rt_source_play_at(oc, h, one, true, pos + off);
                    rt_source_stop_at(oc, h, pos + off + 1);
                    rt_commit(oc);
                    ONSET_BLOCK(3, 0); ONSET_BLOCK(3, 1);
                    double e = 0.0, worst = 0.0; int above = 0, before_ok = 1;
                    for (uint32_t i = 0; i < nb; ++i) {
                        if (i < off) { if (ot[i] != 0.f) before_ok = 0; continue; }
                        const uint32_t k = i - off;
                        e += (double)ot[i] * ot[i];
                        if ((double)ot[i] > ONSET_ENV(k) + 1e-6) above = 1;
                        const double d = fabs((double)ot[i] - ONSET_ENV(k) * (1.0 - (double)k / (double)nr));
                        if (d > worst) worst = d;
                    }
                    float pk1 = 0.f; for (uint32_t i = nb; i < 2 * nb; ++i) pk1 = fmaxf(pk1, fabsf(ot[i]));
                    snprintf(msg, sizeof msg, "onset ramp %s: stop_at = start + 1 still sounds as envelope x stop fade "
                             "(energy %.3g, worst %.2g, above-envelope %d, next block peak %.3g, block %u)",
                             on ? "on" : "off", e, worst, above, pk1, nb);
                    CHECK(e > 1.0 && !above && before_ok && worst < 1e-5 && pk1 == 0.f, msg);
                }
                /* (2) stop_at = the NEXT block's first sample: this block is untouched (envelope, or
                 * verbatim when opted out), the next block takes the fade. The old `>=` boundary fired
                 * it a block early, which put the fade on this block. */
                {
                    const uint32_t off = 10;
                    rt_source_play_at(oc, h, one, true, pos + off);
                    rt_source_stop_at(oc, h, pos + nb);
                    rt_commit(oc);
                    ONSET_BLOCK(3, 0); ONSET_BLOCK(3, 1);
                    int shape_ok = 1;
                    for (uint32_t i = off; i < nb; ++i) {
                        const double want = on ? ONSET_ENV(i - off) : 1.0;
                        if (fabs((double)ot[i] - want) > 1e-6) shape_ok = 0;
                    }
                    snprintf(msg, sizeof msg, "onset ramp %s: stop_at on the next block's first sample leaves the start block "
                             "whole and fades the next (end of block %.4f, next %.4f .. %.4f, block %u)",
                             on ? "on" : "off", ot[nb - 1], ot[nb], ot[2 * nb - 1], nb);
                    CHECK(shape_ok && ot[nb] > 0.99f && fabsf(ot[2 * nb - 1]) < 0.01f, msg);
                }
                /* (3) stop_at at, or before, the start sample: cancelled, never sounds */
                for (int at = 0; at < 2; ++at) {
                    const uint32_t off = 40;
                    rt_source_play_at(oc, h, one, true, pos + off);
                    rt_source_stop_at(oc, h, pos + off - (at ? 5u : 0u));
                    rt_commit(oc);
                    float pk = 0.f;
                    for (int b = 0; b < 2; ++b) { ONSET_BLOCK(3, 0); for (uint32_t i = 0; i < nb; ++i) pk = fmaxf(pk, fabsf(ot[i])); }
                    snprintf(msg, sizeof msg, "onset ramp %s: stop_at %s the start sample cancels the play (peak %.3g, block %u)",
                             on ? "on" : "off", at ? "before" : "at", pk, nb);
                    CHECK(pk == 0.f && !rt_source_is_playing(oc, h), msg);
                }
            }
            rt_source_set_onset_ramp(oc, h, true);
            rt_source_play(oc, h, one, true); rt_commit(oc);   /* playing again for the panned check below */

            /* A STREAM that has delivered nothing yet must not spend the envelope on underrun
             * silence. A push source is the deterministic case (an empty ring is an underrun by
             * construction), and it runs the same stream path a file stream does: render two blocks
             * with nothing pushed, then push, and the first real sample must meet k = 0. */
            {
                const uint32_t hp = rt_source_create_stream(oc, err, sizeof err);
                CHECK(hp != 0, err[0] ? err : "onset: push source");
                rt_source_set_channel(oc, hp, 4);
                rt_commit(oc);
                float pk = 0.f;
                for (int b = 0; b < 2; ++b) { ONSET_BLOCK(4, 0); for (uint32_t i = 0; i < nb; ++i) pk = fmaxf(pk, fabsf(ot[i])); }
                static float ones[1024];
                for (uint32_t i = 0; i < 2 * nb; ++i) ones[i] = 1.f;
                const uint32_t took = rt_source_push(oc, hp, ones, 2 * nb);
                ONSET_BLOCK(4, 0); ONSET_BLOCK(4, 1);
                double worst = 0.0;
                for (uint32_t i = 0; i < 2 * nb; ++i) {
                    const double d = fabs((double)ot[i] - ONSET_ENV(i));
                    if (d > worst) worst = d;
                }
                snprintf(msg, sizeof msg, "onset ramp: a stream's envelope waits for its first real sample "
                         "(underrun peak %.3g, pushed %u, first %.4f, worst %.2g, block %u)", pk, took, ot[0], worst, nb);
                CHECK(pk == 0.f && took == 2 * nb && worst < 1e-6, msg);
                rt_source_destroy(oc, hp); rt_commit(oc);
            }
            /* a PANNED voice: the onset on its loudest speaker is the envelope times the settled gain,
             * so the first block's gains start at target (no second, block-length ramp on top) */
            {
                rt_source_set_channel(oc, h, -1);
                set_pos_spk(oc, h, 7);
                rt_commit(oc);
                for (int b = 0; b < 2; ++b) ONSET_BLOCK(7, 0);
                const float settled = ot[nb - 1];
                rt_source_play_at(oc, h, one, true, pos + 100); rt_commit(oc);
                ONSET_BLOCK(7, 0); ONSET_BLOCK(7, 1);
                double worst = 0.0;
                for (uint32_t k = 0; k + 100 < 2 * nb; ++k) {
                    const double d = fabs((double)ot[100 + k] - (double)settled * ONSET_ENV(k));
                    if (d > worst) worst = d;
                }
                snprintf(msg, sizeof msg, "onset ramp: a panned voice's onset is envelope x settled gain (settled %.3f, worst %.2g)",
                         settled, worst);
                CHECK(settled > 0.05f && worst < 1e-5 && ot[99] == 0.f, msg);
            }
            /* a REPLAY must not leak the previous play's filter tail: gains start at target now, so
             * a stale air-absorption state would come out at full level. Charge the one-pole on the
             * constant asset, then replay a SILENT asset: every sample must be exactly 0. */
            {
                rt_source_set_air_absorption(oc, h, true);
                rt_source_set_pos(oc, h, 8.f, 1.5f, 0.f);              /* far: a low cutoff, a slow pole */
                rt_commit(oc);
                rt_source_play(oc, h, one, true); rt_commit(oc);
                for (int b = 0; b < 4; ++b) ONSET_BLOCK(7, 0);
                rt_source_play(oc, h, zero, true); rt_commit(oc);
                float pk = 0.f;
                for (int b = 0; b < 2; ++b) {
                    bwa_timestamp tso = { pos, 0 }; rt_render(oc, ob, nb, &tso); pos += nb;
                    for (uint32_t i = 0; i < (uint32_t)CH * nb; ++i) pk = fmaxf(pk, fabsf(ob[i]));
                }
                snprintf(msg, sizeof msg, "onset ramp: a replay does not leak the previous play's air-absorption tail (peak %.3g)", pk);
                CHECK(pk == 0.f, msg);
                rt_source_set_air_absorption(oc, h, false);
            }
            #undef ONSET_BLOCK
            rt_destroy(oc);
        }
        #undef ONSET_ENV
        remove(ZWAV);
    }


    /* REPLAY STATE RESET. A play's first block starts every gain at its target, so any per-voice
     * filter memory the previous play left behind would come out at full level on the new onset.
     * Each case charges one stage's state with noise, replays a SILENT asset on the same voice, and
     * requires exactly 0 everywhere (bus and pathing accumulator): the envelope times silence is 0,
     * so anything nonzero is the old play's tail. Air absorption is pinned in the section above.
     * Reachable here without the Steam SDK: the occlusion EQ (rt_set_occlusion_eq publishes a band
     * tilt the way the manual-occlusion call does), the pathing EQ (rt_set_pathing with a stub
     * tap), both LF shelves, and the spectral-spread splitter (cleared by the re-engage every play
     * forces, not by CMD_PLAY itself). */
    {
        const char* NWAV = "bwa_rt_fnoise.wav";
        const char* ZWAV2 = "bwa_rt_fzero2.wav";
        CHECK(write_noise_wav(NWAV, 8 * N) && write_const_wav(ZWAV2, 0.0f, 8 * N), "write replay-reset wavs");
        const char* names[5] = { "occlusion EQ", "pathing EQ", "loudness-comp shelf", "proximity shelf", "spectral-spread splitter" };
        for (int kase = 0; kase < 5; ++kase) {
            RtCore* rc = rt_create(8, 4, RATE, CH);
            CHECK(rc != NULL, "rt_create (replay reset)");
            if (!rc) continue;
            rt_set_limiter(rc, 0);
            const uint32_t noise = rt_load_sound(rc, NWAV, err, sizeof err);
            const uint32_t zero  = rt_load_sound(rc, ZWAV2, err, sizeof err);
            const uint32_t h = rt_source_create(rc);
            const float* L0 = LD.ref;
            switch (kase) {
            case 0:                                              /* a strong tilt, published below: the create
                                                                  * would clear a publish made before it lands */
                set_pos_spk(rc, h, 7);
                break;
            case 1: {
                const float sh[4] = { 0.5f, 0.25f, -0.1f, 0.3f }, eqt[3] = { 0.2f, 0.05f, 0.5f };
                rt_set_path_tap(rc, onset_path_tap, NULL, 4);
                rt_source_set_pathing(rc, h, true);
                rt_set_pathing(rc, h, sh, eqt, 4);
                set_pos_spk(rc, h, 7);
            } break;
            case 2:                                              /* far: attenuated, so the shelf boosts */
                rt_source_set_loudness_comp(rc, h, true);
                rt_source_set_pos(rc, h, L0[0] + 8.f, L0[1], L0[2]);
                break;
            case 3:                                              /* inside the 1 m proximity radius */
                rt_source_set_proximity(rc, h, true);
                rt_source_set_pos(rc, h, L0[0] + 0.3f, L0[1], L0[2]);
                break;
            case 4:                                              /* spectral spread engaged */
                rt_set_spread_mode(rc, 2);
                rt_source_set_spread(rc, h, 0.8f);
                set_pos_spk(rc, h, 7);
                break;
            }
            rt_source_play(rc, h, noise, true); rt_commit(rc);
            bwa_timestamp tsr = { 0, 0 };
            for (int b = 0; b < 24; ++b) {   /* charge (and let the EQ glides settle) */
                tsr.sample_pos = (uint64_t)b * N; rt_render(rc, bus, N, &tsr);
                if (b == 0 && kase == 0) { const float bands[3] = { 0.2f, 0.05f, 0.5f }; rt_set_occlusion_eq(rc, h, 0.8f, bands); }
            }
            double charged = 0.0; for (int i = 0; i < CH * N; ++i) charged += fabs(bus[i]);
            charged += g_onset_path_peak; g_onset_path_peak = 0.f;
            rt_source_play(rc, h, zero, true); rt_commit(rc);
            float pk = 0.f;
            for (int b = 24; b < 26; ++b) {
                tsr.sample_pos = (uint64_t)b * N; rt_render(rc, bus, N, &tsr);
                for (int i = 0; i < CH * N; ++i) pk = fmaxf(pk, fabsf(bus[i]));
            }
            pk = fmaxf(pk, g_onset_path_peak); g_onset_path_peak = 0.f;
            char msg[200];
            snprintf(msg, sizeof msg, "onset ramp: a replay does not leak the previous play's %s state (charged %.3g, leak peak %.3g)",
                     names[kase], charged, pk);
            CHECK(charged > 0.0 && pk == 0.f, msg);
            rt_destroy(rc);
        }
        remove(NWAV); remove(ZWAV2);
    }

    /* BED ONSET ENVELOPE: the point-source checks above, mirrored for an ambisonic bed. A constant
     * W-only bed decodes to the same constant on every speaker (section 12), so channel 3 reads
     * S x the onset gain, S being the settled decode measured on the same core. The envelope rides
     * the bed gain beside the gate, before the decode, so past it the samples are bit-identical to
     * the settled ones: k >= L compares with ==. The reference envelope is computed here in double,
     * not read from the engine's table. Streamed beds do not exist (a stream is mono), so the
     * point section's stream case has no bed twin. */
    {
        static float ob[CH * 512];
        static float ot[2 * 512];
        const uint32_t OL = (uint32_t)lround(0.005 * RATE);
        #define BENV(k) ((k) >= OL ? 1.0 : 0.5 - 0.5 * cos(3.14159265358979323846 * (double)(k) / (double)OL))
        const char* BC = "bwa_rt_bonset_const.wav", *BZ = "bwa_rt_bonset_zero.wav", *BF = "bwa_rt_bonset_front.wav";
        CHECK(write_ambix4_wav(BC, 0.5f, 0.f, 0.f, 0.f, 8 * N) && write_ambix4_wav(BZ, 0.f, 0.f, 0.f, 0.f, 8 * N) &&
              write_ambix4_wav(BF, 0.5f, 0.f, 0.f, 0.5f, 8 * N), "write bed onset wavs");
        const uint32_t sizes[2] = { 256u, 512u };
        char msg[220];
        for (int si = 0; si < 2; ++si) {
            const uint32_t nb = sizes[si];
            RtCore* oc = rt_create(8, 4, RATE, CH);
            CHECK(oc != NULL, "rt_create (bed onset)");
            if (!oc) continue;
            rt_set_limiter(oc, 0);
            const uint32_t bc = rt_load_ambix(oc, BC, err, sizeof err);
            CHECK(bc != 0, err[0] ? err : "load the constant bed");
            const uint32_t h = rt_source_create(oc);
            uint64_t pos = 0;
            #define BONSET_BLOCK(ch, b) do { bwa_timestamp tso = { pos, 0 }; rt_render(oc, ob, nb, &tso); pos += nb; \
                                             memcpy(ot + (size_t)(b) * nb, ob + (size_t)(ch) * nb, nb * sizeof(float)); } while (0)
            /* the settled decode S on channel 3 */
            rt_source_play(oc, h, bc, true); rt_commit(oc);
            for (int b = 0; b < 3; ++b) BONSET_BLOCK(3, 0);
            const float S = ot[nb - 1];
            rt_source_stop(oc, h); rt_commit(oc);
            BONSET_BLOCK(3, 0); BONSET_BLOCK(3, 0);
            CHECK(S > 0.01f && !rt_source_is_playing(oc, h), "bed onset: a settled constant W decode to measure against");
            const uint32_t offs[3] = { 0u, nb / 2u, nb - 1u };

            /* default ON: 0 before the start, S x the raised cosine from it, exactly S from k = L */
            for (int k = 0; k < 3; ++k) {
                const uint32_t off = offs[k];
                rt_source_play_at(oc, h, bc, true, pos + off); rt_commit(oc);
                BONSET_BLOCK(3, 0); BONSET_BLOCK(3, 1);
                double worst = 0.0; int before_ok = 1;
                for (uint32_t i = 0; i < 2 * nb; ++i) {
                    if (i < off) { if (ot[i] != 0.f) before_ok = 0; continue; }
                    const double d = fabs((double)ot[i] / S - BENV(i - off));
                    if (d > worst) worst = d;
                }
                snprintf(msg, sizeof msg, "bed onset: block %u offset %u follows the 5 ms raised cosine (worst %.2g, first %.3g, at L %.7f of %.7f)",
                         nb, off, worst, ot[off], ot[off + OL], S);
                CHECK(before_ok && worst < 1e-6 && ot[off] == 0.f && ot[off + OL] == S, msg);
            }
            /* a start two blocks out: silent until its block, then the envelope from k = 0 */
            {
                rt_source_play_at(oc, h, bc, true, pos + 2 * nb + 37); rt_commit(oc);
                float pk = 0.f;
                for (int b = 0; b < 2; ++b) { BONSET_BLOCK(3, 0); for (uint32_t i = 0; i < nb; ++i) pk = fmaxf(pk, fabsf(ot[i])); }
                BONSET_BLOCK(3, 0); BONSET_BLOCK(3, 1);
                CHECK(pk == 0.f && ot[37] == 0.f && fabs(ot[37 + 100] / S - BENV(100)) < 1e-6,
                      "bed onset: a start two blocks ahead is silent until its block, then starts the envelope");
            }
            /* a stop still ramps out linearly across its block */
            rt_source_stop(oc, h); rt_commit(oc);
            BONSET_BLOCK(3, 0);
            snprintf(msg, sizeof msg, "bed onset: a stop still ramps out over a block (first %.3f mid %.3f last %.4f of %.3f)",
                     ot[0], ot[nb / 2], ot[nb - 1], S);
            CHECK(ot[0] > 0.99f * S && fabsf(ot[nb / 2] - 0.5f * S) < 0.01f * S && fabsf(ot[nb - 1]) < 0.01f * S, msg);

            /* OFF: verbatim from the start sample, sticky across the three replays */
            rt_source_set_onset_ramp(oc, h, false);
            for (int k = 0; k < 3; ++k) {
                const uint32_t off = offs[k];
                rt_source_play_at(oc, h, bc, true, pos + off); rt_commit(oc);
                BONSET_BLOCK(3, 0); BONSET_BLOCK(3, 1);
                int ok = 1;
                for (uint32_t i = 0; i < 2 * nb; ++i) if (ot[i] != (i < off ? 0.f : S)) ok = 0;
                snprintf(msg, sizeof msg, "bed onset off: block %u offset %u is verbatim from the start sample (start %.4f of %.4f)",
                         nb, off, ot[off], S);
                CHECK(ok, msg);
            }
            /* toggled after the play, before its first block: applies to that play, both ways */
            rt_source_play_at(oc, h, bc, true, pos + 11);
            rt_source_set_onset_ramp(oc, h, true);
            rt_commit(oc);
            BONSET_BLOCK(3, 0);
            CHECK(ot[11] == 0.f && fabs(ot[11 + 100] / S - BENV(100)) < 1e-6,
                  "bed onset: turned on after the play but before its first block, the play still ramps");
            rt_source_play_at(oc, h, bc, true, pos + 11);
            rt_source_set_onset_ramp(oc, h, false);
            rt_commit(oc);
            BONSET_BLOCK(3, 0);
            CHECK(ot[10] == 0.f && ot[11] == S,
                  "bed onset: turned off after the play but before its first block, the play is verbatim");

            /* GATE-CLOSED first block, under both settings: a cancelled scheduled start and a play
             * paused in the same frame are EXACTLY silent; the un-pause is gate ramp x envelope even
             * with the opt-out */
            for (int on = 0; on < 2; ++on) {
                rt_source_set_onset_ramp(oc, h, on != 0);
                float pk = 0.f;
                rt_source_play_at(oc, h, bc, true, pos + nb + 100);
                rt_source_stop(oc, h);
                rt_commit(oc);
                for (int b = 0; b < 3; ++b) { BONSET_BLOCK(3, 0); for (uint32_t i = 0; i < nb; ++i) pk = fmaxf(pk, fabsf(ot[i])); }
                snprintf(msg, sizeof msg, "bed onset %s: a scheduled start stopped before it begins never sounds (peak %.3g, block %u)",
                         on ? "on" : "off", pk, nb);
                CHECK(pk == 0.f && !rt_source_is_playing(oc, h), msg);
                pk = 0.f;
                rt_source_play_at(oc, h, bc, true, pos + 50);
                rt_source_set_paused(oc, h, true);
                rt_commit(oc);
                for (int b = 0; b < 2; ++b) { BONSET_BLOCK(3, 0); for (uint32_t i = 0; i < nb; ++i) pk = fmaxf(pk, fabsf(ot[i])); }
                snprintf(msg, sizeof msg, "bed onset %s: a play paused in the same frame stays silent (peak %.3g, block %u)",
                         on ? "on" : "off", pk, nb);
                CHECK(pk == 0.f && rt_source_get_position(oc, h) == 0, msg);
                rt_source_set_paused(oc, h, false); rt_commit(oc);
                BONSET_BLOCK(3, 0);
                double worst = 0.0;
                for (uint32_t i = 0; i < nb; ++i) {
                    const double d = fabs((double)ot[i] / S - BENV(i) * ((double)i / (double)nb));
                    if (d > worst) worst = d;
                }
                snprintf(msg, sizeof msg, "bed onset %s: the un-pause of a never-heard play is gate ramp x envelope (worst %.2g, block %u)",
                         on ? "on" : "off", worst, nb);
                CHECK(worst < 1e-5, msg);
            }

            /* SCHEDULED STOPS near the start, under both settings */
            for (int on = 1; on >= 0; --on) {
                rt_source_set_onset_ramp(oc, h, on != 0);
                {   /* stop_at = start + 1: a short play, envelope x the stop's fade, then silence */
                    const uint32_t off = 10, nr = nb - off;
                    rt_source_play_at(oc, h, bc, true, pos + off);
                    rt_source_stop_at(oc, h, pos + off + 1);
                    rt_commit(oc);
                    BONSET_BLOCK(3, 0); BONSET_BLOCK(3, 1);
                    double e = 0.0, worst = 0.0; int above = 0, before_ok = 1;
                    for (uint32_t i = 0; i < nb; ++i) {
                        if (i < off) { if (ot[i] != 0.f) before_ok = 0; continue; }
                        const uint32_t k = i - off;
                        const double r = (double)ot[i] / S;
                        e += r * r;
                        if (r > BENV(k) + 1e-6) above = 1;
                        const double d = fabs(r - BENV(k) * (1.0 - (double)k / (double)nr));
                        if (d > worst) worst = d;
                    }
                    float pk1 = 0.f; for (uint32_t i = nb; i < 2 * nb; ++i) pk1 = fmaxf(pk1, fabsf(ot[i]));
                    snprintf(msg, sizeof msg, "bed onset %s: stop_at = start + 1 still sounds as envelope x stop fade "
                             "(energy %.3g, worst %.2g, above-envelope %d, next block peak %.3g, block %u)",
                             on ? "on" : "off", e, worst, above, pk1, nb);
                    CHECK(e > 1.0 && !above && before_ok && worst < 1e-5 && pk1 == 0.f, msg);
                }
                {   /* stop_at = the next block's first sample: this block whole, the next one fades */
                    const uint32_t off = 10;
                    rt_source_play_at(oc, h, bc, true, pos + off);
                    rt_source_stop_at(oc, h, pos + nb);
                    rt_commit(oc);
                    BONSET_BLOCK(3, 0); BONSET_BLOCK(3, 1);
                    int shape_ok = 1;
                    for (uint32_t i = off; i < nb; ++i) {
                        const double want = on ? BENV(i - off) : 1.0;
                        if (fabs((double)ot[i] / S - want) > 1e-6) shape_ok = 0;
                    }
                    snprintf(msg, sizeof msg, "bed onset %s: stop_at on the next block's first sample leaves the start block "
                             "whole and fades the next (end %.4f, next %.4f .. %.4f of %.4f, block %u)",
                             on ? "on" : "off", ot[nb - 1], ot[nb], ot[2 * nb - 1], S, nb);
                    CHECK(shape_ok && ot[nb] > 0.99f * S && fabsf(ot[2 * nb - 1]) < 0.01f * S, msg);
                }
                for (int at = 0; at < 2; ++at) {   /* stop_at at, or before, the start sample: a cancel */
                    const uint32_t off = 40;
                    rt_source_play_at(oc, h, bc, true, pos + off);
                    rt_source_stop_at(oc, h, pos + off - (at ? 5u : 0u));
                    rt_commit(oc);
                    float pk = 0.f;
                    for (int b = 0; b < 2; ++b) { BONSET_BLOCK(3, 0); for (uint32_t i = 0; i < nb; ++i) pk = fmaxf(pk, fabsf(ot[i])); }
                    snprintf(msg, sizeof msg, "bed onset %s: stop_at %s the start sample cancels the play (peak %.3g, block %u)",
                             on ? "on" : "off", at ? "before" : "at", pk, nb);
                    CHECK(pk == 0.f && !rt_source_is_playing(oc, h), msg);
                }
            }
            rt_source_set_onset_ramp(oc, h, true);

            /* the ORIENTATION starts at target too: a front plane wave yawed +90 deg before its first
             * play must not glide there at one turn per second (about 0.25 s) behind the envelope.
             * The post-envelope samples of the first block equal the field half a second later. */
            {
                const uint32_t bf = rt_load_ambix(oc, BF, err, sizeof err);
                CHECK(bf != 0, err[0] ? err : "load the front bed");
                const uint32_t hb = rt_source_create(oc);
                rt_bed_set_orientation(oc, hb, 1.5707963f, 0.f, 0.f);
                rt_commit(oc);
                int sx = -1;   /* the room +x speaker on the listener's plane: where +90 deg yaw puts the field */
                for (int s = 0; s < CH; ++s)
                    if (LD.speakers[s].pos[0] > 1.0f && fabsf(LD.speakers[s].pos[1] - LD.ref[1]) < 0.1f &&
                        fabsf(LD.speakers[s].pos[2]) < 0.1f) sx = s;
                rt_source_play_at(oc, hb, bf, true, pos); rt_commit(oc);
                BONSET_BLOCK(sx, 0);
                const float early = ot[nb - 1];
                double worst = 0.0;
                for (int b = 0; b < (int)(0.5 * RATE / nb); ++b) BONSET_BLOCK(sx, 1);
                const float late = ot[2 * nb - 1];
                for (uint32_t i = OL; i < nb; ++i) { const double d = fabs((double)ot[i] - late); if (d > worst) worst = d; }
                snprintf(msg, sizeof msg, "bed onset: the orientation starts at its target (first block %.5f, 0.5 s later %.5f, spk %d)",
                         early, late, sx);
                CHECK(sx >= 0 && late > 0.05f && worst < 1e-6 * late, msg);
                rt_source_destroy(oc, hb); rt_commit(oc);
            }
            #undef BONSET_BLOCK
            rt_destroy(oc);
        }

        /* REPLAY RESET for the parametric renderer's band splitter and field analysis (ParaBed).
         * Two cores run the same noise bed under the parametric renderer. At the same block, core A
         * REPLAYS a silent bed on the same voice; core B destroys that voice (a hard cut, like the
         * replay's) and plays the silent bed on a fresh one. The decorrelators are shared state and
         * ring out alike in both, so A must equal B bit for bit: anything else is the old play's
         * splitter or analysis leaking into the new onset at full level. */
        {
            const char* BNZ = "bwa_rt_bonset_noise.wav";
            CHECK(write_ambix4_noise_wav(BNZ, 1.f, 0.f, 0.f, 1.f, 8 * N), "write the noise bed (replay reset)");
            RtCore* ca = rt_create(8, 4, RATE, CH);
            RtCore* cb2 = rt_create(8, 4, RATE, CH);
            CHECK(ca && cb2, "rt_create (bed replay reset)");
            if (ca && cb2) {
                static float busa[CH * N], busb[CH * N];
                RtCore* cs[2] = { ca, cb2 };
                uint32_t hn[2] = { 0, 0 }, sz[2] = { 0, 0 }, sn[2] = { 0, 0 };
                for (int j = 0; j < 2; ++j) {
                    rt_set_limiter(cs[j], 0);
                    rt_set_bed_renderer(cs[j], 1);
                    sn[j] = rt_load_ambix(cs[j], BNZ, err, sizeof err);
                    sz[j] = rt_load_ambix(cs[j], BZ, err, sizeof err);
                    hn[j] = rt_source_create(cs[j]);
                    rt_source_play(cs[j], hn[j], sn[j], true); rt_commit(cs[j]);
                }
                bwa_timestamp tsr = { 0, 0 };
                double charged = 0.0;
                for (int b = 0; b < 16; ++b) {
                    tsr.sample_pos = (uint64_t)b * N;
                    rt_render(ca, busa, N, &tsr); rt_render(cb2, busb, N, &tsr);
                }
                for (int i = 0; i < CH * N; ++i) charged += fabs(busa[i]);
                rt_source_play(ca, hn[0], sz[0], true); rt_commit(ca);           /* A: replay on the same voice */
                rt_source_destroy(cb2, hn[1]);                                   /* B: hard cut + a fresh voice */
                const uint32_t hb2 = rt_source_create(cb2);
                rt_source_play(cb2, hb2, sz[1], true); rt_commit(cb2);
                double diff = 0.0;
                for (int b = 16; b < 20; ++b) {
                    tsr.sample_pos = (uint64_t)b * N;
                    rt_render(ca, busa, N, &tsr); rt_render(cb2, busb, N, &tsr);
                    for (int i = 0; i < CH * N; ++i) diff = fmax(diff, fabs((double)busa[i] - busb[i]));
                }
                snprintf(msg, sizeof msg, "bed onset: a parametric replay does not leak the previous play's splitter or analysis "
                         "(charged %.3g, max diff from a fresh voice %.3g)", charged, diff);
                CHECK(charged > 0.0 && diff == 0.0, msg);
            }
            if (ca) rt_destroy(ca);
            if (cb2) rt_destroy(cb2);
            remove(BNZ);
        }
        #undef BENV
        remove(BC); remove(BZ); remove(BF);
    }

    /* ONSET CANCEL PATHS the sections above do not reach, for a point voice (routed dry to channel 3)
     * and a bed, each with the envelope on and with the opt-out. Every case builds a fresh core and
     * issues the play and the cancel in the same command batch, so the play's first block sees both.
     *   engine pause, group pause: nothing sounds and the playhead holds; the un-pause then sounds.
     *   the same two with a seek issued with the play: still nothing, and the playhead sits on the
     *     seek target instead of running through the pause (pause_gate used to re-open the gate on
     *     the seek landing whenever the voice itself was not paused);
     *   a steal and an instant fade-out stop: nothing, and the voice ends;
     *   a seek with the play and no pause: the gate ramps in over the first block, times the envelope
     *     even with the opt-out (a gate-moving first block keeps it). */
    {
        const char* CB = "bwa_rt_cancel_bed.wav";
        CHECK(write_ambix4_wav(CB, 0.5f, 0.f, 0.f, 0.f, 8 * N), "write the cancel-path bed");
        const uint32_t OL = (uint32_t)lround(0.005 * RATE);
        #define CENV(k) ((k) >= OL ? 1.0 : 0.5 - 0.5 * cos(3.14159265358979323846 * (double)(k) / (double)OL))
        static const char* const cname[7] = { "engine pause", "engine pause + seek", "group pause",
                                              "group pause + seek", "steal", "instant fade-out stop",
                                              "seek with the play" };
        char msg[240];
        for (int bed = 0; bed < 2; ++bed)
        for (int on = 1; on >= 0; --on)
        for (int cs = 0; cs < 7; ++cs) {
            RtCore* cc = rt_create(8, 4, RATE, CH);
            CHECK(cc != NULL, "rt_create (cancel paths)");
            if (!cc) continue;
            rt_set_limiter(cc, 0);
            const uint32_t snd = bed ? rt_load_ambix(cc, CB, err, sizeof err) : rt_load_sound(cc, WAV, err, sizeof err);
            const uint32_t h = rt_source_create(cc);
            if (!bed) rt_source_set_channel(cc, h, 3);
            rt_source_set_onset_ramp(cc, h, on != 0);
            uint32_t fill[8] = { 0 };
            if (cs == 4) {                               /* fill the pool; the victim is the cheapest */
                for (int k = 0; k < 7; ++k) fill[k] = rt_source_create(cc);
                rt_source_set_priority(cc, h, 0);
            }
            if (cs == 2 || cs == 3) { rt_source_set_group(cc, h, 3); rt_group_set_paused(cc, 3, true); }
            if (cs == 0 || cs == 1) rt_set_all_paused(cc, 1);
            rt_commit(cc);
            bwa_timestamp tc = { 0, 0 };
            rt_render(cc, bus, N, &tc);                  /* the setup lands before the play */
            uint64_t pos = N;
            rt_source_play(cc, h, snd, true);
            if (cs == 1 || cs == 3 || cs == 6) rt_source_seek(cc, h, 100);
            if (cs == 4) fill[7] = rt_source_create(cc); /* steals h before its first block */
            if (cs == 5) rt_source_fade_to(cc, h, 0.f, 0.f, true);
            rt_commit(cc);
            if (cs == 6) {
                /* channel 3 of the first block against the settled value of a later one */
                static float first_blk[N];
                tc.sample_pos = pos; rt_render(cc, bus, N, &tc); pos += N;
                memcpy(first_blk, bus + 3 * N, sizeof first_blk);
                for (int b = 0; b < 3; ++b) { tc.sample_pos = pos; rt_render(cc, bus, N, &tc); pos += N; }
                const double S = bus[3 * N + N - 1];
                double worst = 0.0;
                for (uint32_t i = 0; i < (uint32_t)N; ++i) {
                    const double d = fabs((double)first_blk[i] / S - CENV(i) * ((double)i / (double)N));
                    if (d > worst) worst = d;
                }
                snprintf(msg, sizeof msg, "onset cancel (%s, envelope %s): %s ramps the gate in x the envelope (worst %.2g)",
                         bed ? "bed" : "point", on ? "on" : "off", cname[cs], worst);
                CHECK(S > 0.01 && worst < 1e-5, msg);
                rt_destroy(cc);
                continue;
            }
            float pk = 0.f;
            uint64_t ph[3] = { 0, 0, 0 };
            for (int b = 0; b < 3; ++b) {
                tc.sample_pos = pos; rt_render(cc, bus, N, &tc); pos += N;
                for (int i = 0; i < CH * N; ++i) pk = fmaxf(pk, fabsf(bus[i]));
                ph[b] = rt_source_get_position(cc, h);
            }
            int ok = pk == 0.f;
            if (cs <= 3) {                               /* paused: the playhead holds where it landed */
                const uint64_t want = (cs == 1 || cs == 3) ? 100u : 0u;
                ok = ok && ph[0] == want && ph[1] == want && ph[2] == want && rt_source_is_playing(cc, h);
                if (cs <= 1) rt_set_all_paused(cc, 0); else rt_group_set_paused(cc, 3, false);
                rt_commit(cc);
                float pk2 = 0.f;
                for (int b = 0; b < 2; ++b) {
                    tc.sample_pos = pos; rt_render(cc, bus, N, &tc); pos += N;
                    for (int i = 0; i < CH * N; ++i) pk2 = fmaxf(pk2, fabsf(bus[i]));
                }
                ok = ok && pk2 > 0.01f;                  /* and the resume does sound */
            } else {
                ok = ok && !rt_source_is_playing(cc, h);
            }
            snprintf(msg, sizeof msg, "onset cancel (%s, envelope %s): %s renders nothing "
                     "(peak %.3g, playhead %llu %llu %llu)", bed ? "bed" : "point", on ? "on" : "off", cname[cs],
                     pk, (unsigned long long)ph[0], (unsigned long long)ph[1], (unsigned long long)ph[2]);
            CHECK(ok, msg);
            rt_destroy(cc);
        }
        #undef CENV
        remove(CB);
    }

    /* The dry channel route must not filter: with air absorption on, a routed verbatim play is the
     * asset sample for sample (the route drives the air coefficient to an exact pass-through and the
     * first block snaps it there). A constant asset would hide a low-pass, so this plays noise, with
     * every other sample tiny so a pass-through that rounds (y + (s - y)) is caught too. */
    {
        const char* AN = "bwa_rt_route_air_noise.wav";
        CHECK(write_spiky_noise_wav(AN, 8 * N), "write the route/air noise");
        RtCore* ca = rt_create(8, 4, RATE, CH);
        CHECK(ca != NULL, "rt_create (route + air)");
        if (ca) {
            rt_set_limiter(ca, 0);
            const uint32_t sn = rt_load_sound(ca, AN, err, sizeof err);
            const uint32_t h = rt_source_create(ca);
            rt_source_set_channel(ca, h, 3);
            rt_source_set_air_absorption(ca, h, true);
            rt_source_set_pos(ca, h, 8.f, 1.5f, 0.f);    /* far: unrouted, this would be a low cutoff */
            rt_source_set_onset_ramp(ca, h, false);
            rt_commit(ca);
            bwa_timestamp ta = { 0, 0 };
            rt_render(ca, bus, N, &ta);
            static float ref[8 * N];
            {   /* what the asset holds: the same file read back through a plain verbatim route */
                RtCore* cr = rt_create(8, 4, RATE, CH);
                rt_set_limiter(cr, 0);
                const uint32_t sr = rt_load_sound(cr, AN, err, sizeof err);
                const uint32_t hr = rt_source_create(cr);
                rt_source_set_channel(cr, hr, 3);
                rt_source_set_onset_ramp(cr, hr, false);
                rt_source_play(cr, hr, sr, true); rt_commit(cr);
                for (int b = 0; b < 3; ++b) {
                    bwa_timestamp tr = { (uint64_t)b * N, 0 }; rt_render(cr, bus, N, &tr);
                    memcpy(ref + (size_t)b * N, bus + 3 * N, N * sizeof(float));
                }
                rt_destroy(cr);
            }
            rt_source_play(ca, h, sn, true); rt_commit(ca);
            int exact = 1; float d0 = 0.f;
            for (int b = 0; b < 3; ++b) {
                ta.sample_pos = (uint64_t)(b + 1) * N; rt_render(ca, bus, N, &ta);
                for (int i = 0; i < N; ++i) {
                    const float d = fabsf(bus[3 * N + i] - ref[(size_t)b * N + i]);
                    if (d != 0.f) exact = 0;
                    if (d > d0) d0 = d;
                }
            }
            char msg2[200];
            snprintf(msg2, sizeof msg2, "route + air: a verbatim routed play is sample-exact with air absorption on "
                     "(second %.4f, max diff %.3g)", (double)ref[1], (double)d0);
            CHECK(exact && ref[1] != 0.f, msg2);
            rt_destroy(ca);
        }
        remove(AN);
    }

    /* The BINAURAL half of the output-channel route (direct_channel_gains' other branch, which every
     * test above walked past). Under BWA_PROFILE_BINAURAL point voices never reach the speaker bus,
     * so "route to channel k" has to mean something else, and the header says what: render the voice
     * as a point source AT that speaker's surveyed position, dry. Both modes are pinned, because the
     * two headphone profiles have to agree with each other and with what cave_sim does to a bus
     * channel.
     *
     * TONES, never DC. This repo shipped a left/right mirror because a DC-driven laterality
     * assertion had the polarity backwards (CLAUDE.md, "Laterality checks must never drive DC"), and
     * these assertions are about direction. 3 kHz is exactly 16 cycles per 256-frame block, so a
     * settled block has an exact RMS and an exact mean-absolute value. */
    {
        const char* SINE = "bwa_rt_dirch_tone.wav";
        if (write_sine_wav(SINE, 3000.0, 8 * N)) {
            /* what the route must encode: the unit direction listener (LD.ref) -> speaker 3 */
            const float* s3 = LD.speakers[3].pos;
            float d3[3] = { s3[0]-LD.ref[0], s3[1]-LD.ref[1], s3[2]-LD.ref[2] };
            const float l3 = sqrtf(d3[0]*d3[0] + d3[1]*d3[1] + d3[2]*d3[2]);
            d3[0]/=l3; d3[1]/=l3; d3[2]/=l3;
            float y3[BWA_AMBI_CH]; ambi_encode_phonon(d3, y3);
            /* and speaker 7's, which is where the SOURCE sits: the route must ignore it */
            const float* s7 = LD.speakers[7].pos;
            float d7[3] = { s7[0]-LD.ref[0], s7[1]-LD.ref[1], s7[2]-LD.ref[2] };
            const float l7 = sqrtf(d7[0]*d7[0] + d7[1]*d7[1] + d7[2]*d7[2]);
            d7[0]/=l7; d7[1]/=l7; d7[2]/=l7;
            float y7[BWA_AMBI_CH]; ambi_encode_phonon(d7, y7);

            /* mode 1: the whole voice SH-encodes at the speaker's direction into the 16-ch field */
            RtCore* cb = rt_create(4, 4, RATE, CH);
            CHECK(cb != NULL, "rt_create (binaural route, mode 1)");
            if (cb) {
                rt_set_direct_ambi(cb, 1);
                uint32_t sb = rt_load_sound(cb, SINE, err, sizeof err);
                uint32_t hb = rt_source_create(cb);
                rt_source_play(cb, hb, sb, true);
                set_pos_spk(cb, hb, 7);                       /* the SOURCE is at speaker 7 ... */
                rt_source_set_channel(cb, hb, 3);             /* ... the ROUTE says speaker 3 */
                rt_commit(cb);
                for (int b = 0; b < 4; ++b) render2(cb);      /* settle the gain ramp */
                const float* f = rt_direct_ambi(cb);
                CHECK(f != NULL, "binaural route: the direct field exists");
                CHECK(total_energy() < 1e-9, "binaural route: a routed point voice leaves the speaker bus silent");
                double den = 0;
                for (int i = 0; i < N; ++i) { double w = f ? f[i] : 0.0; den += w * w; }
                /* dry and at unity: W = source x Y00, and a unit sine has RMS 1/sqrt(2). Speaker 3
                 * is meters away, so an attenuated route reads far under this. */
                CHECK(f && fabs(sqrt(den / (double)N) - 0.2820948 * 0.70710678) < 5e-3,
                      "binaural route: W = Y00 x the source, dry (the route takes no distance curve)");
                /* the DIRECTION. Every SH channel carries the same signal, so channel k projected on
                 * channel 0 is exactly y[k]/y[0]. A signed projection, not a magnitude, so a
                 * mirrored encode fails instead of passing on |.|. */
                int enc_ok = 1, differs = 0;
                for (int k = 1; k < BWA_AMBI_CH && f && den > 0; ++k) {
                    double num = 0;
                    for (int i = 0; i < N; ++i) num += (double)f[(size_t)k * N + i] * f[i];
                    const double got = num / den * y3[0];
                    if (fabs(got - y3[k]) > 5e-3) enc_ok = 0;
                    if (fabs(y7[k] - y3[k]) > 0.05) differs = 1;
                }
                CHECK(enc_ok, "binaural route: the field encodes the SPEAKER's direction, all 16 channels");
                CHECK(differs, "binaural route: ...and the source's own direction is a different encode "
                               "(so the check above can fail)");
                rt_destroy(cb);
            }

            /* mode 2: the whole voice rides its own per-voice HRTF point tap instead, publishing the
             * same direction. The field must be EMPTY, or the voice would render twice. */
            RtCore* c2 = rt_create(4, 4, RATE, CH);
            CHECK(c2 != NULL, "rt_create (binaural route, mode 2)");
            if (c2) {
                rt_set_direct_ambi(c2, 2);
                uint32_t s2 = rt_load_sound(c2, SINE, err, sizeof err);
                uint32_t h2 = rt_source_create(c2);
                rt_source_play(c2, h2, s2, true);
                set_pos_spk(c2, h2, 7);
                rt_source_set_channel(c2, h2, 3);
                rt_commit(c2);
                for (int b = 0; b < 4; ++b) render2(c2);
                const RtDirectVoice* dv = NULL;
                uint32_t nv = rt_direct_voices(c2, &dv);
                int vi = -1;
                for (uint32_t i = 0; i < nv && dv; ++i) if (dv[i].active) { vi = (int)i; break; }
                CHECK(vi >= 0, "binaural route (mode 2): the routed voice publishes a point tap");
                if (vi >= 0) {
                    double e = 0;
                    for (int i = 0; i < N; ++i) e += (double)dv[vi].mono[i] * dv[vi].mono[i];
                    CHECK(fabs(sqrt(e / (double)N) - 0.70710678) < 5e-3,
                          "binaural route (mode 2): the WHOLE voice rides the tap, dry (RMS = the source's)");
                    CHECK(fabs(dv[vi].dir[0] - d3[0]) < 1e-3 && fabs(dv[vi].dir[1] - d3[1]) < 1e-3 &&
                          fabs(dv[vi].dir[2] - d3[2]) < 1e-3,
                          "binaural route (mode 2): the published direction is the SPEAKER's");
                    CHECK(fabsf(d7[0] - d3[0]) + fabsf(d7[1] - d3[1]) + fabsf(d7[2] - d3[2]) > 0.1f,
                          "binaural route (mode 2): ...and speaker 7's differs (so that can fail)");
                }
                const float* fl = rt_direct_ambi(c2);
                double fe = 0;
                for (int k = 0; fl && k < BWA_AMBI_CH * N; ++k) fe += fabs(fl[k]);
                CHECK(fl && fe < 1e-6, "binaural route (mode 2): the SH field stays empty (no double render)");
                rt_destroy(c2);
            }

            /* The fs_on RETIRE that both branches share. A voice widened by SPECTRAL spread runs on a
             * per-band gain set that REPLACES the output stage, and compute_gains returns at the route
             * before fs_solve could run again - so without the retire the bands freeze on the last
             * spread solve and the "route" keeps scattering energy across the array forever.
             * Speaker bus only, and that is the whole reachable set: under direct mode compute_gains
             * returns at the direct branch before any spread mode is consulted, so fs_solve never
             * runs and the retire has no binaural case to cover. Driven with the 3 kHz tone because
             * spectral spread leaves band 0 (LF) on the source direction: a DC asset would sit
             * entirely in that band and never scatter, and the pre-check below could not fail. */
            RtCore* cs = rt_create(4, 4, RATE, CH);
            CHECK(cs != NULL, "rt_create (route retires spectral spread)");
            if (cs) {
                rt_set_limiter(cs, 0);
                rt_set_spread_mode(cs, 2);                    /* spectral */
                uint32_t ss = rt_load_sound(cs, SINE, err, sizeof err);
                uint32_t hs = rt_source_create(cs);
                rt_source_play(cs, hs, ss, true);
                set_pos_spk(cs, hs, 7);
                rt_source_set_spread(cs, hs, 1.f);            /* fully wide: fs_solve engages */
                rt_commit(cs);
                for (int b = 0; b < 6; ++b) render2(cs);
                double tot = total_energy();
                CHECK(tot > 1e-3 && chan_energy(7) < 0.5 * tot,
                      "route retire: spectral spread really engaged (the image left speaker 7)");
                rt_source_set_channel(cs, hs, 3);
                rt_commit(cs);
                for (int b = 0; b < 6; ++b) render2(cs);
                double rest = 0;
                for (int k = 0; k < CH; ++k) if (k != 3) rest += chan_energy(k);
                /* mean |sin| over whole cycles is 2/pi; chan_energy is that sum over the block */
                CHECK(fabs(chan_energy(3) / (double)N - 0.63661977) < 0.02,
                      "route retire: the routed channel lands on the raw source (bands handed back exactly)");
                CHECK(rest < 1e-6, "route retire: and every band left the other channels (none frozen wide)");
                rt_destroy(cs);
            }
            remove(SINE);
        } else CHECK(0, "write the 3 kHz route tone");
    }

    /* IMPORTED bed decoder (bwa_desc.bed_decoder = BWA_DECODE_LAYOUT; layout `bed_decode`).
     * (a) an imported single-band matrix EQUAL to the built-in AllRAD one renders bit-identically to
     *     AllRAD with max-rE OFF, while the imported core has max-rE and the split ON: the imported
     *     matrix is final, so the taper must not touch it (a double taper would show here);
     * (b) a two-band import splits at its own crossover with the AmbDec / OpenAL Soft phase-matched
     *     splitter: each band's level matches the ANALYTIC response from 1/4 to 8x the crossover, the
     *     LF leak at 2x the crossover is about -14 dB (a one-pole split leaks -7 dB), and LF == HF
     *     sums to an allpass (flat);
     * (c) a mixed-order FuMa bed picks the decoder for its own set, a full bed the full one;
     * (d) decoder 3 with no block falls back to AllRAD, and a live rt_set_layout installs the import;
     * (e) per-order full decoders: a bed takes its own order, else the lowest above, else the highest
     *     below (not exact = the engine's notice);
     * (f) a REPLAYED slot starts with clean band-split state (no ring of the previous bed). */
    {
        static Layout LI;                                  /* never a stack local */
        layout_default(&LI);
        BedDecoder* d0 = &LI.bed.dec[0];
        memset(d0, 0, sizeof *d0);
        d0->set = 0; d0->order = 3;                        /* full3 */
        CHECK(allrad_build_decode(&LI, d0->hf) == 1, "imported: AllRAD dump for the import");
        LI.bed.ndec = 1;
        float amp16[16];
        for (int k = 0; k < 16; ++k) amp16[k] = 0.7f / (float)(1 + k);    /* every order carries energy */
        const char* B16 = "bwa_rt_imp16.wav";
        if (write_bed_sine_wav(B16, 16, amp16, 1500.0, 8 * N)) {
            RtCore* ca = rt_create(8, 4, RATE, CH);
            RtCore* ci = rt_create(8, 4, RATE, CH);
            CHECK(ca && ci, "rt_create (imported a)");
            if (ca && ci) {
                rt_set_layout(ca, &LI); rt_set_bed_decoder(ca, 1);
                rt_set_max_re(ca, 0);
                rt_set_bed_decoder(ci, 3);                 /* no block yet: AllRAD underneath, not imported */
                CHECK(!rt_bed_imported(ci), "imported: decoder 3 with no block is not imported");
                rt_set_layout(ci, &LI);                    /* live layout change: the import installs */
                CHECK(rt_bed_imported(ci), "imported: rt_set_layout installs the layout's bed_decode");
                rt_set_max_re(ci, 1); rt_set_max_re_split(ci, 1);
                uint32_t sa = rt_load_ambix(ca, B16, err, sizeof err), si = rt_load_ambix(ci, B16, err, sizeof err);
                uint32_t va = rt_source_create(ca), vi = rt_source_create(ci);
                rt_source_play(ca, va, sa, true); rt_source_play(ci, vi, si, true);
                rt_commit(ca); rt_commit(ci);
                static float busa[CH * N];
                bwa_timestamp t1 = { 0, 0 }, t2 = { 0, 0 };
                double maxd = 0.0, tot = 0.0;
                for (int b = 0; b < 6; ++b) {
                    rt_render(ca, busa, N, &t1);
                    rt_render(ci, bus,  N, &t2);
                    for (int i = 0; i < CH * N; ++i) {
                        const double dd = fabs((double)busa[i] - bus[i]);
                        if (dd > maxd) maxd = dd;
                        tot += fabs(busa[i]);
                    }
                }
                printf("imported == AllRAD: max |diff| %.3g over %.3g total\n", maxd, tot);
                CHECK(tot > 1.0 && maxd == 0.0,
                      "imported: the AllRAD matrix, imported, renders bit-identically to AllRAD (max-rE has no effect on it)");
            }
            rt_destroy(ca); rt_destroy(ci);
            remove(B16);
        } else CHECK(0, "write the 16-ch imported bed");

        /* (b) two-band at 750 Hz: config X routes W's LF band to speaker 4 and its HF band to 21; config
         * Y routes both to speaker 4 (LF == HF, so speaker 4 hears LP + HP = the allpass). Every tone
         * is a whole number of cycles in the 8-block window (48000 * k / 2048 Hz), so the sum of
         * squares is the steady-state level with no window ripple. */
        {
            static const double tf[5] = { 187.5, 375.0, 750.0, 1500.0, 6000.0 };   /* 1/4 .. 8x the crossover */
            const float XO = 750.f;
            double sx4[5] = { 0 }, sx21[5] = { 0 }, sy4[5] = { 0 }, rest = 0;
            int wrote = 1;
            for (int cfg = 0; cfg < 2; ++cfg) {
                imp_route_w(d0, 0, 3, cfg ? 4 : 21, 4, XO);
                LI.bed.ndec = 1;
                RtCore* cb = rt_create(8, 8, RATE, CH);
                CHECK(cb != NULL, "rt_create (imported b)");
                if (!cb) break;
                rt_set_limiter(cb, 0);
                rt_set_layout(cb, &LI); rt_set_bed_decoder(cb, 3);
                for (int t = 0; t < 5; ++t) {
                    const char* BT = "bwa_rt_imp_tone.wav";
                    const float aw1[4] = { 1.f, 0.f, 0.f, 0.f };
                    if (!write_bed_sine_wav(BT, 4, aw1, tf[t], 16 * N)) { wrote = 0; break; }
                    uint32_t sb = rt_load_ambix(cb, BT, err, sizeof err);
                    remove(BT);
                    uint32_t vb = rt_source_create(cb);
                    rt_source_play(cb, vb, sb, true); rt_commit(cb);
                    for (int bl = 0; bl < 4; ++bl) render2(cb);          /* settle the splitter + the ramp */
                    for (int bl = 0; bl < 8; ++bl) {
                        bwa_timestamp tb = { 0, 0 }; rt_render(cb, bus, N, &tb);
                        if (cfg) sy4[t] += chan_sumsq(4);
                        else { sx4[t] += chan_sumsq(4); sx21[t] += chan_sumsq(21); }
                        for (int k = 0; k < CH; ++k) if (k != 4 && k != 21) rest += chan_sumsq(k);
                    }
                    rt_source_destroy(cb, vb); rt_commit(cb); render2(cb);
                    rt_unload_sound(cb, sb); rt_commit(cb); render2(cb);
                }
                rt_destroy(cb);
            }
            CHECK(wrote, "write the two-band tones");
            CHECK(rest < 1e-9, "imported two-band: no other speaker sounds");
            for (int t = 0; t < 5; ++t) {
                double lp2, hp2;
                splitter_resp(XO, tf[t], &lp2, &hp2);
                const double want = 10.0 * log10(lp2 / hp2);
                const double got  = (sx4[t] > 0 && sx21[t] > 0) ? 10.0 * log10(sx4[t] / sx21[t]) : -999.0;
                printf("imported two-band %6.1f Hz: LF/HF %+7.2f dB (analytic %+7.2f)\n", tf[t], got, want);
                char msg[160];
                snprintf(msg, sizeof msg, "imported two-band: LF/HF at %.1f Hz is the AmbDec splitter's (%.2f vs %.2f dB)",
                         tf[t], got, want);
                CHECK(fabs(got - want) < 0.3, msg);
            }
            CHECK(sx4[0] > 100.0 * sx21[0], "imported two-band: a tone at 1/4 the crossover follows the LF matrix");
            CHECK(sx21[4] > 1000.0 * sx4[4], "imported two-band: a tone at 8x the crossover follows the HF matrix");
            /* the LF leak at 2x the crossover, against the allpass level of the same tone: -14 dB for the
             * 12 dB/oct splitter, where the old one-pole low band leaked -7 dB */
            const double leak = (sy4[3] > 0) ? 10.0 * log10(sx4[3] / sy4[3]) : 0.0;
            printf("imported two-band: LF leak at 2x crossover %.2f dB\n", leak);
            CHECK(leak < -12.5 && leak > -15.5, "imported two-band: the LF band is down ~14 dB at 2x the crossover");
            /* LF == HF: LP + HP = the allpass, flat in magnitude at every tone (the input level is the
             * same 0.5-amplitude sine, so every sy4 is the same within the window's exactness) */
            int flat = 1;
            for (int t = 1; t < 5; ++t) if (sy4[0] <= 0 || fabs(10.0 * log10(sy4[t] / sy4[0])) > 0.05) flat = 0;
            printf("imported two-band LF==HF: %.4g %.4g %.4g %.4g %.4g\n", sy4[0], sy4[1], sy4[2], sy4[3], sy4[4]);
            CHECK(flat, "imported two-band: LF == HF sums to an allpass (flat within 0.05 dB from 1/4 to 8x)");
        }

        /* (c) a 3H1V decoder beside the full one: a FuMa 8-channel bed (W X Y Z U V P Q) takes it */
        imp_route_w(&LI.bed.dec[0], 0, 3, 4, -1, 0.f);                 /* full3: W -> speaker 4 */
        imp_route_w(&LI.bed.dec[1], 5 /* AMBI_SET_3H1V */, 3, 21, -1, 0.f);/* 3H1V: W -> speaker 21 */
        LI.bed.ndec = 2;
        const float ampf8[8] = { 1.f, 0, 0, 0, 0, 0, 0, 0 }, ampf4[4] = { 1.f, 0, 0, 0 }, ampf5[5] = { 1.f, 0, 0, 0, 0 };
        const char* F8 = "bwa_rt_imp_f8.wav", *F4 = "bwa_rt_imp_f4.wav", *F5 = "bwa_rt_imp_f5.wav";
        if (write_bed_sine_wav(F8, 8, ampf8, 1500.0, 8 * N) && write_bed_sine_wav(F4, 4, ampf4, 1500.0, 8 * N) &&
            write_bed_sine_wav(F5, 5, ampf5, 1500.0, 8 * N)) {
            RtCore* cc = rt_create(8, 8, RATE, CH);
            CHECK(cc != NULL, "rt_create (imported c)");
            if (cc) {
                rt_set_layout(cc, &LI); rt_set_bed_decoder(cc, 3);
                int ex = -1;
                CHECK(rt_bed_decoder_pick(cc, 5, 3, &ex) == 1 && ex == 1, "imported: a 3H1V bed picks the 3H1V decoder, exactly");
                CHECK(rt_bed_decoder_pick(cc, 2, 2, &ex) == 0 && ex == 0, "imported: a 2H bed picks full3, not exactly");
                const char* files[3] = { F8, F4, F5 };
                const int   want[3]  = { 21, 4, 4 };       /* 3H1V -> its own; full -> full; 2H (no decoder) -> full */
                for (int f = 0; f < 3; ++f) {
                    uint32_t sf = rt_load_fuma(cc, files[f], err, sizeof err);
                    CHECK(sf != 0, err[0] ? err : "imported: load the FuMa bed");
                    uint32_t vf = rt_source_create(cc);
                    rt_source_play(cc, vf, sf, true); rt_commit(cc);
                    for (int b = 0; b < 3; ++b) render2(cc);
                    const double tot = total_energy();
                    CHECK(tot > 1.0 && chan_energy(want[f]) > 0.999 * tot,
                          f == 0 ? "imported: a 3H1V FuMa bed decodes through the 3H1V decoder"
                          : f == 1 ? "imported: a full FuMa bed decodes through the full decoder"
                                   : "imported: a 2H bed with no 2H decoder falls back to the full one");
                    rt_source_destroy(cc, vf); rt_commit(cc); render2(cc);
                }
                rt_destroy(cc);
            }
            remove(F8); remove(F4); remove(F5);
        } else CHECK(0, "write the FuMa mixed-order beds");

        /* (e) per-order full decoders, W routed to a speaker per decoder: full1 -> 7, full3 -> 4. A
         * 1st-order (4-ch) and a 3rd-order (16-ch) AmbiX bed, each carrying W only, and a 3rd-order
         * bed carrying ONLY ACN 9 (3rd order) for the dropped-orders case. */
        {
            const float aw4[4] = { 1.f, 0, 0, 0 };
            float aw16[16] = { 1.f }, a9[16] = { 0 };
            a9[9] = 1.f;
            const char* E4 = "bwa_rt_imp_e4.wav", *E16 = "bwa_rt_imp_e16.wav", *E9 = "bwa_rt_imp_e9.wav";
            if (write_bed_sine_wav(E4, 4, aw4, 1500.0, 8 * N) && write_bed_sine_wav(E16, 16, aw16, 1500.0, 8 * N) &&
                write_bed_sine_wav(E9, 16, a9, 1500.0, 8 * N)) {
                /* which speaker carries a bed's W (or -1 when the bed is silent), on core `ce` */
                #define IMP_ROUTE(ce, path, out_spk) do {                                                   \
                    uint32_t s_ = rt_load_ambix((ce), (path), err, sizeof err);                            \
                    uint32_t v_ = rt_source_create(ce);                                                    \
                    rt_source_play((ce), v_, s_, true); rt_commit(ce);                                     \
                    for (int b_ = 0; b_ < 3; ++b_) render2(ce);                                            \
                    const double t_ = total_energy();                                                     \
                    (out_spk) = (t_ < 1e-9) ? -1 : (chan_energy(argmax_channel()) > 0.999 * t_ ? argmax_channel() : -2); \
                    rt_source_destroy((ce), v_); rt_commit(ce); render2(ce);                               \
                    rt_unload_sound((ce), s_); rt_commit(ce); render2(ce);                                 \
                } while (0)
                for (int cfg = 0; cfg < 3; ++cfg) {       /* 0 = full1 + full3, 1 = full3 only, 2 = full1 only */
                    LI.bed.ndec = 0;
                    if (cfg != 1) imp_route_w(&LI.bed.dec[LI.bed.ndec++], 0, 1, 7, -1, 0.f);
                    if (cfg != 2) {                       /* full3 carries ACN 9 too, so "dropped" is
                                                           * the decoder's order, not an empty column */
                        imp_route_w(&LI.bed.dec[LI.bed.ndec], 0, 3, 4, -1, 0.f);
                        LI.bed.dec[LI.bed.ndec++].hf[4][9] = 1.f;
                    }
                    RtCore* ce = rt_create(8, 8, RATE, CH);
                    CHECK(ce != NULL, "rt_create (imported e)");
                    if (!ce) break;
                    rt_set_layout(ce, &LI); rt_set_bed_decoder(ce, 3);
                    int ex1 = -1, ex3 = -1, r1 = -9, r3 = -9, r9 = -9;
                    rt_bed_decoder_pick(ce, 0, 1, &ex1);
                    rt_bed_decoder_pick(ce, 0, 3, &ex3);
                    if (cfg == 0) {                       /* a 2nd-order bed: the order ABOVE wins */
                        int ex2 = -1;
                        CHECK(rt_bed_decoder_pick(ce, 0, 2, &ex2) == 1 && ex2 == 0,
                              "imported: full1 + full3, a 2nd-order bed picks full3 (higher before lower), not exact");
                    }
                    IMP_ROUTE(ce, E4, r1);
                    IMP_ROUTE(ce, E16, r3);
                    IMP_ROUTE(ce, E9, r9);
                    printf("imported per-order cfg %d: 1st-order bed -> spk %d (exact %d), 3rd-order -> spk %d (exact %d), "
                           "ACN 9 only -> %d\n", cfg, r1, ex1, r3, ex3, r9);
                    if (cfg == 0) {
                        CHECK(r1 == 7 && ex1 == 1, "imported: full1 + full3, a 1st-order bed picks full1 (exact)");
                        CHECK(r3 == 4 && ex3 == 1, "imported: full1 + full3, a 3rd-order bed picks full3 (exact)");
                        CHECK(r9 == 4, "imported: full1 + full3, a 3rd-order bed's ACN 9 reaches full3's column");
                    } else if (cfg == 1) {
                        CHECK(r1 == 4 && ex1 == 0, "imported: full3 only, a 1st-order bed picks full3 and is flagged for the notice");
                        CHECK(r3 == 4 && ex3 == 1, "imported: full3 only, a 3rd-order bed is exact");
                        CHECK(r9 == 4, "imported: full3 only, a 3rd-order bed's ACN 9 sounds");
                    } else {
                        CHECK(r3 == 7 && ex3 == 0, "imported: full1 only, a 3rd-order bed picks full1 and is flagged for the notice");
                        CHECK(r9 == -1, "imported: full1 only, a 3rd-order bed's 3rd-order content is dropped (silent)");
                        CHECK(r1 == 7 && ex1 == 1, "imported: full1 only, a 1st-order bed is exact");
                    }
                    rt_destroy(ce);
                }
                #undef IMP_ROUTE
            } else CHECK(0, "write the per-order beds");
            remove(E4); remove(E16); remove(E9);
        }

        /* (f) the replayed slot: a strong LOW tone through a two-band import fills the splitter state;
         * stop it, then replay the SAME source handle (so the SAME voice slot) with a silent bed. The
         * new bed's input is all zeros, so its first block must be exactly silent: any output is the
         * old tone ringing out of stale low-pass / allpass state. */
        {
            imp_route_w(d0, 0, 3, 21, 4, 750.f);
            LI.bed.ndec = 1;
            const float aw[4] = { 1.f, 0, 0, 0 }, az[4] = { 0, 0, 0, 0 };
            const char* RL = "bwa_rt_imp_rl.wav", *RZ = "bwa_rt_imp_rz.wav";
            if (write_bed_sine_wav(RL, 4, aw, 187.5, 16 * N) && write_bed_sine_wav(RZ, 4, az, 187.5, 16 * N)) {
                RtCore* cr = rt_create(8, 8, RATE, CH);
                CHECK(cr != NULL, "rt_create (imported f)");
                if (cr) {
                    rt_set_layout(cr, &LI); rt_set_bed_decoder(cr, 3);
                    uint32_t sl = rt_load_ambix(cr, RL, err, sizeof err), sz = rt_load_ambix(cr, RZ, err, sizeof err);
                    uint32_t vr = rt_source_create(cr);
                    rt_source_play(cr, vr, sl, true); rt_commit(cr);
                    for (int b = 0; b < 3; ++b) render2(cr);
                    const double before = total_energy();
                    rt_source_stop(cr, vr); rt_commit(cr);
                    render2(cr);                                   /* the stop fade, then idle */
                    rt_source_play(cr, vr, sz, true); rt_commit(cr);   /* same handle: the same slot */
                    bwa_timestamp tr = { 0, 0 }; rt_render(cr, bus, N, &tr);
                    const double after = total_energy();
                    printf("imported replay: tone block %.3g, first block of the silent replay %.3g\n", before, after);
                    CHECK(before > 1.0, "imported replay: the tone sounded");
                    CHECK(after == 0.0, "imported replay: a replayed slot carries none of the previous bed's band-split state");
                    rt_destroy(cr);
                }
            } else CHECK(0, "write the replay beds");
            remove(RL); remove(RZ);
        }
    }

    remove(WAV);
    if (fails) { printf("rt_feature_test: %d FAILURES\n", fails); return 1; }
    printf("rt_feature_test OK (ambisonic-bed, reflection-tap, pathing+EQ, spread+MDAP+spectral+frame, "
           "tracked-room-EQ, static-room-EQ bypass (tracker + prediction), decorrelation, parametric-bed, pose-pred, near-spread, hole-spread, source-size, "
           "loudness-comp, proximity, manual-directivity, multi-listener, pitch, bed-rotation+orientation, "
           "max-rE+split, extent, asset-meta+attenuation, ISM early-reflections+ground+polarity, "
           "air+Doppler, Doppler-snapshots, Doppler-client-clock, speed-of-sound, reverb-send, dual-band, direct-binaural, direct-channel-route+binaural, onset-envelope+opt-out, "
           "imported-bed-decoder+two-band+mixed-order verified)\n");
    return 0;
}
