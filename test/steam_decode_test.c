/*
 * steam_decode_test.c — the production HRTF monitor decode runs and spatializes (with-SDK only).
 *
 * The 26->stereo Steam Audio HRTF decode (steam_decode.c) was the one phonon path with no test: it was
 * built + linked but exercised by no assertion. This closes that gap, mirroring monitor_test's checks
 * (which cover the simple-pan fallback in binaural.c) for the phonon path: build the monitor, drive one
 * hard-side speaker, and assert the decode (a) runs and produces finite, audible stereo and (b)
 * preserves laterality — right speaker -> right ear, left -> left, and a 180-degree head turn flips it.
 * It does NOT judge HRTF *quality* (that stays the by-ear check); it proves the decode actually works.
 */
#include "binaural/steam_decode.h"
#include "core/layout.h"
#include "core/rt.h"            /* the live-composition probe drives the real DBAP bus + pose plumbing */
#include "sink/sink.h"          /* BWA_DEFAULT_GRID (from bw_audio.h) */
#include "os/os.h"              /* os_fopen: the fixture path is UTF-8 */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define N 1024u            /* device block == phonon frameSize */

static float* bus;         /* BWA_DEFAULT_GRID * N */
static float* out;         /* 2 * N (L at [0,N), R at [N,2N)) */
static int    fails = 0;
#define CHECK(cond, msg) do { if (!(cond)) { printf("FAIL: %s\n", (msg)); ++fails; } } while (0)

static double e_left(void)  { double e = 0; for (uint32_t i = 0; i < N; ++i) e += fabs(out[i]);     return e; }
static double e_right(void) { double e = 0; for (uint32_t i = 0; i < N; ++i) e += fabs(out[N + i]); return e; }

/* Where b's response arrives against a's, in samples (+ = b later): cross-correlation over +/-maxlag,
 * refined by a parabola through the peak. */
static double arrival_lag(const float* a, const float* b, int n, int maxlag) {
    double c[2 * 40 + 1], best = -1e300; int bl = 0;
    if (maxlag > 40) maxlag = 40;
    for (int d = -maxlag; d <= maxlag; ++d) {
        double s = 0.0;
        for (int i = 0; i < n; ++i) { const int j = i + d; if (j >= 0 && j < n) s += (double)a[i] * b[j]; }
        c[d + maxlag] = s;
        if (s > best) { best = s; bl = d; }
    }
    double frac = 0.0;
    if (bl > -maxlag && bl < maxlag) {
        const double y0 = c[bl + maxlag - 1], y1 = c[bl + maxlag], y2 = c[bl + maxlag + 1], den = y0 - 2.0 * y1 + y2;
        if (den != 0.0) frac = 0.5 * (y0 - y2) / den;
    }
    return bl + frac;
}

static void decode_channel(SteamMonitor* m, int ch, const float q[4]) {
    const float p[3] = { 0, 1.5f, 0 };   /* the default grid's ear point (floor origin) */
    memset(bus, 0, sizeof(float) * (size_t)BWA_DEFAULT_GRID * N);
    /* Drive a TONE in the hearing band, never DC: the default HRTF's per-ear DC gains are laterally
     * OPPOSITE its audible ILD, so a DC-driven laterality assertion passes exactly when the field is
     * mirrored (that trap shipped a mirrored decode once — see steam_decode.c CONVENTION 2b). */
    for (uint32_t i = 0; i < N; ++i)
        bus[(size_t)ch * N + i] = sinf(6.2831853f * 660.0f * (float)i / 48000.0f);
    /* phonon crossfades an orientation CHANGE across one block (AmbisonicsRotateEffect keeps the
     * previous rotation and interpolates), so the first block after a new q is a smear of old and
     * new. Render twice and measure the settled block. (The old head convention masked this: its
     * identity equalled phonon's initial internal rotation, so block 1 happened to be pure.) */
    steam_monitor_process(m, bus, NULL, NULL, 0, p, q, out, N);
    steam_monitor_process(m, bus, NULL, NULL, 0, p, q, out, N);
}

int main(void) {
    static Layout L; layout_default(&L);
    bus = (float*)calloc((size_t)BWA_DEFAULT_GRID * N, sizeof(float));
    out = (float*)calloc((size_t)2 * N, sizeof(float));
    if (!bus || !out) { printf("FAIL: alloc\n"); return 1; }

    SteamMonitor* m = steam_monitor_create(&L, 48000, N, NULL, 8, 0);   /* built-in HRTF + a small
                                                                      * per-voice fleet (mode 2) */
    CHECK(m != NULL, "steam_monitor_create (built-in HRTF)");
    if (!m) { printf("steam_decode_test: %d FAILURES\n", fails); return 1; }
    CHECK(steam_monitor_pervoice(m), "per-voice fleet created");

    int right = -1, left = -1;     /* pure-lateral speakers (y,z ~ 0) so the HRTF L/R isn't diluted by elevation */
    for (int k = 0; k < (int)BWA_DEFAULT_GRID; ++k) {     /* identity faces +z, so the listener's right is -x */
        float x = L.speakers[k].pos[0], y = L.speakers[k].pos[1], z = L.speakers[k].pos[2];
        if (fabsf(y - 1.5f) > 0.01f || fabsf(z) > 0.01f) continue;   /* lateral = at ear height */
        if (x < -1.0f) right = k;
        if (x >  1.0f) left  = k;
    }
    CHECK(right >= 0 && left >= 0, "default layout has pure-lateral right (-x) and left (+x) speakers");

    const float ident[4]  = { 0, 0, 0, 1 };          /* head facing forward (+z) */
    const float yaw180[4] = { 0, 1, 0, 0 };          /* head turned 180 about +y */

    /* 1. the decode runs + is finite + audible */
    decode_channel(m, right, ident);
    CHECK(isfinite(e_left()) && isfinite(e_right()) && (e_left() + e_right()) > 1e-6,
          "HRTF decode runs: finite + audible stereo");

    /* 2. laterality: right speaker -> right ear, left -> left */
    double rL = e_left(), rR = e_right();
    printf("right speaker: L=%.4g R=%.4g\n", rL, rR);
    CHECK(rR > rL * 1.1, "right speaker favors the right ear");
    decode_channel(m, left, ident);
    printf("left speaker:  L=%.4g R=%.4g\n", e_left(), e_right());
    CHECK(e_left() > e_right() * 1.1, "left speaker favors the left ear");

    /* 3. a 180-degree head turn flips the right speaker to the left ear */
    decode_channel(m, right, yaw180);
    printf("right + 180:   L=%.4g R=%.4g\n", e_left(), e_right());
    CHECK(e_left() > e_right() * 1.1, "head turned 180: the right speaker now favors the left ear");

    /* 4. the LIVE composition (render_binaural minus the device): a source rendered through the real
     * rt core — DBAP gains, commit snapshot, pose plumbing — into the 26-ch bus, then this decode.
     * Checks 1-3 drive single bus channels directly, so the rt×monitor seam (bus channel order vs
     * layout positions, committed pose vs decode orientation) was unpinned — exactly where a live
     * mirror could hide while every direct-drive check stays green. Source at room +x = the identity
     * listener's LEFT (the room frame is RH, +y up, +z ahead: right ear at -x, bw_audio.h). */
    {
        RtCore* c = rt_create(4, 4, 48000, BWA_DEFAULT_GRID);
        CHECK(c != NULL, "live: rt_create");
        if (c) {
            rt_set_layout(c, &L);
            char perr[256] = {0};
            uint32_t h = rt_source_create_stream(c, perr, sizeof perr);
            CHECK(h != 0, "live: push source");
            float* blk = (float*)malloc(sizeof(float) * 4 * N);
            for (uint32_t i = 0; i < 4 * N; ++i)   /* a tone, not DC (see decode_channel) */
                blk[i] = 0.5f * sinf(6.2831853f * 660.0f * (float)i / 48000.0f);
            rt_source_push(c, h, blk, 4 * N);
            rt_source_set_pos(c, h, 1.5f, 1.5f, 0.f);        /* the playground's spawn side: room +x */
            const float pl[3] = { 0.f, 1.5f, 0.f };          /* listener at the ear point */
            const float qi[4] = { 0, 0, 0, 1 };
            rt_set_listener(c, pl, qi);
            rt_commit(c);
            bwa_timestamp ts = { 0, 0 };
            float pg[3], qg[4];                              /* the decode gets its pose the way
                                                              * render_binaural does: rt_get_listener */
            rt_render(c, bus, N, &ts);                       /* block 1: gains ramp in */
            rt_render(c, bus, N, &ts);                       /* settled */
            rt_get_listener(c, pg, qg);
            steam_monitor_process(m, bus, NULL, NULL, 0, pg, qg, out, N);   /* twice: phonon smears an orientation */
            steam_monitor_process(m, bus, NULL, NULL, 0, pg, qg, out, N);   /* change across its first block */
            printf("live +x, ident: L=%.4g R=%.4g\n", e_left(), e_right());
            CHECK(e_left() > e_right() * 1.1, "live: +x source (listener's LEFT) favors the left ear");
            const float q180[4] = { 0, 1, 0, 0 };
            rt_set_listener(c, pl, q180);                    /* array gains ignore orientation; the decode doesn't */
            rt_commit(c);
            rt_render(c, bus, N, &ts);
            rt_get_listener(c, pg, qg);
            steam_monitor_process(m, bus, NULL, NULL, 0, pg, qg, out, N);
            steam_monitor_process(m, bus, NULL, NULL, 0, pg, qg, out, N);
            printf("live +x, yaw180: L=%.4g R=%.4g\n", e_left(), e_right());
            CHECK(e_right() > e_left() * 1.1, "live: head turned 180 - the +x source now favors the right ear");
            free(blk);
            rt_destroy(c);
        }
    }

    /* 5. the live DIRECT composition (BWA_PROFILE_BINAURAL minus the device): the same scene through
     * rt's direct mode — the per-voice SH encode (ambi_encode_phonon at the true direction) summed
     * into the decode alongside the (silent) bus. Pins the rt-direct × phonon seam: encode basis,
     * ACN order, and the decode-side orientation, live. */
    {
        RtCore* c = rt_create(4, 4, 48000, BWA_DEFAULT_GRID);
        CHECK(c != NULL, "direct: rt_create");
        if (c) {
            rt_set_direct_ambi(c, 1);
            rt_set_layout(c, &L);
            char perr[256] = {0};
            uint32_t h = rt_source_create_stream(c, perr, sizeof perr);
            CHECK(h != 0, "direct: push source");
            float* blk = (float*)malloc(sizeof(float) * 4 * N);
            for (uint32_t i = 0; i < 4 * N; ++i)             /* a tone, not DC (see decode_channel) */
                blk[i] = 0.5f * sinf(6.2831853f * 660.0f * (float)i / 48000.0f);
            rt_source_push(c, h, blk, 4 * N);
            rt_source_set_pos(c, h, 1.5f, 1.5f, 0.f);        /* room +x = the identity listener's LEFT */
            const float pl[3] = { 0.f, 1.5f, 0.f };
            const float qi[4] = { 0, 0, 0, 1 };
            rt_set_listener(c, pl, qi);
            rt_commit(c);
            bwa_timestamp ts = { 0, 0 };
            float pg[3], qg[4];
            rt_render(c, bus, N, &ts);
            rt_render(c, bus, N, &ts);
            const float* direct = rt_direct_ambi(c);
            CHECK(direct != NULL, "direct: rt_direct_ambi returns the SH field");
            {   /* the direct field carries the voice; the speaker bus does NOT (it kept the diffuse layer) */
                double de = 0, be = 0;
                for (uint32_t i = 0; i < 16 * N && direct; ++i) de += fabs(direct[i]);
                for (uint32_t i = 0; i < (uint32_t)BWA_DEFAULT_GRID * N; ++i) be += fabs(bus[i]);
                CHECK(de > 1e-3, "direct: the SH field is audible");
                CHECK(be < 1e-9, "direct: the point voice stays OFF the speaker bus");
            }
            rt_get_listener(c, pg, qg);
            steam_monitor_process(m, bus, direct, NULL, 0, pg, qg, out, N);
            steam_monitor_process(m, bus, direct, NULL, 0, pg, qg, out, N);
            printf("direct +x, ident: L=%.4g R=%.4g\n", e_left(), e_right());
            CHECK(e_left() > e_right() * 1.1, "direct: +x source (listener's LEFT) favors the left ear");
            const float q180[4] = { 0, 1, 0, 0 };
            rt_set_listener(c, pl, q180);
            rt_commit(c);
            rt_render(c, bus, N, &ts);
            direct = rt_direct_ambi(c);
            rt_get_listener(c, pg, qg);
            steam_monitor_process(m, bus, direct, NULL, 0, pg, qg, out, N);
            steam_monitor_process(m, bus, direct, NULL, 0, pg, qg, out, N);
            printf("direct +x, yaw180: L=%.4g R=%.4g\n", e_left(), e_right());
            CHECK(e_right() > e_left() * 1.1, "direct: head turned 180 - the +x source now favors the right ear");
            free(blk);
            rt_destroy(c);
        }
    }

    /* 6. the live MODE-2 composition (per-voice IPLBinauralEffect): the same scene through rt's
     * per-voice point taps — a spread-0 voice leaves the SH field ~empty, rides its own mono slot,
     * and the per-voice HRTF convolution carries the laterality (and flips with the head). Pins the
     * whole mode-2 chain: the point/field power split, the slot render, the dv_view publish, the
     * room->head-local direction handoff, and the effect fleet. */
    {
        RtCore* c = rt_create(4, 4, 48000, BWA_DEFAULT_GRID);
        CHECK(c != NULL, "mode2: rt_create");
        if (c) {
            rt_set_direct_ambi(c, 2);
            rt_set_layout(c, &L);
            char perr[256] = {0};
            uint32_t h = rt_source_create_stream(c, perr, sizeof perr);
            CHECK(h != 0, "mode2: push source");
            float* blk = (float*)malloc(sizeof(float) * 6 * N);
            for (uint32_t i = 0; i < 6 * N; ++i)
                blk[i] = 0.5f * sinf(6.2831853f * 660.0f * (float)i / 48000.0f);
            rt_source_push(c, h, blk, 6 * N);
            rt_source_set_pos(c, h, 1.5f, 1.5f, 0.f);        /* room +x = the identity listener's LEFT */
            const float pl[3] = { 0.f, 1.5f, 0.f };
            const float qi[4] = { 0, 0, 0, 1 };
            rt_set_listener(c, pl, qi);
            rt_commit(c);
            bwa_timestamp ts = { 0, 0 };
            float pg[3], qg[4];
            rt_render(c, bus, N, &ts);
            rt_render(c, bus, N, &ts);
            const float* direct = rt_direct_ambi(c);
            const RtDirectVoice* dvs = NULL;
            uint32_t ndv = rt_direct_voices(c, &dvs);
            CHECK(ndv > 0 && dvs != NULL, "mode2: rt_direct_voices exposes the point taps");
            {   /* spread 0: the voice rides its slot; the SH field stays ~empty (sqrt(0) share) */
                int found = 0; double fe = 0, se = 0;
                for (uint32_t i = 0; i < ndv; ++i)
                    if (dvs[i].active && dvs[i].mono) {
                        ++found;
                        for (uint32_t s = 0; s < N; ++s) se += fabs(dvs[i].mono[s]);
                        CHECK(dvs[i].dir[0] > 0.9f, "mode2: the published dir points at room +x");
                    }
                for (uint32_t i = 0; direct && i < 16 * N; ++i) fe += fabs(direct[i]);
                CHECK(found == 1, "mode2: exactly one active point tap");
                CHECK(se > 1e-3, "mode2: the point slot carries the voice");
                CHECK(fe < 1e-6 * (1.0 + se), "mode2: the SH field stays empty at spread 0");
            }
            rt_get_listener(c, pg, qg);
            steam_monitor_process(m, bus, direct, dvs, ndv, pg, qg, out, N);
            steam_monitor_process(m, bus, direct, dvs, ndv, pg, qg, out, N);
            printf("mode2 +x, ident: L=%.4g R=%.4g\n", e_left(), e_right());
            CHECK(e_left() > e_right() * 1.1, "mode2: +x source (listener's LEFT) favors the left ear");
            const float q180[4] = { 0, 1, 0, 0 };
            rt_set_listener(c, pl, q180);
            rt_commit(c);
            rt_render(c, bus, N, &ts);
            direct = rt_direct_ambi(c);
            ndv = rt_direct_voices(c, &dvs);
            rt_get_listener(c, pg, qg);
            steam_monitor_process(m, bus, direct, dvs, ndv, pg, qg, out, N);
            steam_monitor_process(m, bus, direct, dvs, ndv, pg, qg, out, N);
            printf("mode2 +x, yaw180: L=%.4g R=%.4g\n", e_left(), e_right());
            CHECK(e_right() > e_left() * 1.1, "mode2: head turned 180 - the +x source now favors the right ear");
            free(blk);
            rt_destroy(c);
        }
    }

    /* 6b. the per-voice convolution carries an INTERAURAL TIME DIFFERENCE. Everything above
     * measures level, and level cannot see this: phonon's NEON float4::round did not round, which
     * set every bin of the bilinear-interpolated HRTF to a phase of +/- pi, so on every ARM and
     * wasm build both ears peaked on the same sample while the level difference stayed correct
     * and every check above passed (third_party/patches/phonon-neon-round.patch). An impulse on a
     * hand-made point tap 85 degrees to the listener's left, then right: the far ear must peak
     * later, by a head's worth. It is asserted 5 degrees ahead of the interaural axis because the
     * axis itself is a singular direction: phonon's interaural elevation there is atan2(0, 0), the
     * built-in set has no data past 80 degrees of interaural azimuth, and the exact pole renders an
     * elevation picked by that zero (6.5 dB away from its half-degree neighbors before the patches,
     * 7.0 after). The pole is printed, not asserted. Measured on the axis before
     * phonon-hrtf-interpolation.patch: 0.65 ms with the NEON patch (ARM), 0.00 without it, 0.54 on
     * x86. That patch takes this path off wrapPhase, so the NEON defect no longer reaches it; what
     * this guards now is the delay the interpolation puts back. On x86: 0.65 ms (left) and 0.60
     * (right) at 85 degrees, 0.60 and 0.58 on the axis; with the delay rotation removed, 0.02 and
     * -0.04, and this goes red. */
    {
        SteamMonitor* mi = steam_monitor_create(&L, 48000, N, NULL, 2, 0);
        CHECK(mi != NULL && steam_monitor_pervoice(mi), "itd: monitor with a per-voice fleet");
        if (mi && steam_monitor_pervoice(mi)) {
            static float imp[N];
            const float pl[3] = { 0.f, 1.5f, 0.f };
            const float qi[4] = { 0, 0, 0, 1 };
            const double off = 85.0 * 3.14159265358979323846 / 180.0;
            memset(bus, 0, sizeof(float) * (size_t)BWA_DEFAULT_GRID * N);
            for (int t = 0; t < 4; ++t) {
                const int side = t & 1, pole = t >> 1;       /* side 0: room +x (left), 1: room -x (right) */
                RtDirectVoice dv; memset(&dv, 0, sizeof dv);
                dv.active = 1; dv.gen = 1u + (uint32_t)t; dv.mono = imp;
                dv.dir[0] = (float)((side ? -1.0 : 1.0) * (pole ? 1.0 : sin(off)));
                dv.dir[2] = (float)(pole ? 0.0 : cos(off));
                memset(imp, 0, sizeof imp); imp[0] = 1.f;
                steam_monitor_process(mi, bus, NULL, &dv, 1, pl, qi, out, N);
                int kl = 0, kr = 0;
                for (uint32_t i = 0; i < N; ++i) {
                    if (fabsf(out[i])     > fabsf(out[kl]))     kl = (int)i;
                    if (fabsf(out[N + i]) > fabsf(out[N + kr])) kr = (int)i;
                }
                const double itd_ms = (side ? kl - kr : kr - kl) * 1000.0 / 48000.0;   /* far minus near */
                printf("itd %s, %s: L peak @%d, R peak @%d, far ear lags %.2f ms%s\n", side ? "right" : "left",
                       pole ? "on the interaural axis" : "85 degrees", kl, kr, itd_ms, pole ? " (not asserted)" : "");
                if (!pole)
                    CHECK(itd_ms > 0.4 && itd_ms < 0.9,
                          side ? "itd: a source 85 degrees right reaches the left ear 0.4 to 0.9 ms later"
                               : "itd: a source 85 degrees left reaches the right ear 0.4 to 0.9 ms later");
                memset(imp, 0, sizeof imp);                  /* flush the convolution tail */
                steam_monitor_process(mi, bus, NULL, &dv, 1, pl, qi, out, N);
            }
        }
        if (mi) steam_monitor_destroy(mi);
    }

    /* 6c. BETWEEN two measured directions the per-voice HRTF is not in antiphase with both. phonon
     * interpolated the unwrapped phase of its neighbors, and two neighbors unwrapped onto different
     * turns average to half a turn off: where both said +30 degrees the midpoint said -150. A moving
     * source then gets a full turn of phase per grid cell, which a tone carries as sidebands (a SOFA
     * set with a late onset: -3 dBc on a 1 kHz fly-by; third_party/patches/
     * phonon-hrtf-interpolation.patch). Level cannot see it and neither can 6b, which sits on one
     * direction. Impulses on a hand-made tap along rows of the built-in set's grid (25 lateral angles
     * x 50 elevations, interaural-polar), each grid direction and each midpoint. Only bins where the
     * answer is known are counted: both neighbors loud, within 60 degrees of each other, and their
     * responses together by cross-correlation (to 16 kHz) or one sample apart (to 8 kHz), so that
     * the agreement is not two different delays meeting by chance. Measured: 0 of 44580 such bins
     * with the patch, 2464 of 44489 without it, nearly all of them above 8 kHz on this set.
     * Two more rows run along elevation at +/-80 degrees, the outermost lateral angle, where the far
     * ear's two paths around the head arrive about as strong as each other. There each midpoint's
     * arrival, per ear, must lie between its two neighbors' (within 10 us): the interpolated delay
     * comes from neighbors whose delays agree. Measured: 0.07 us at most (36 us without the patch).
     * The delay is read at 30% of the low-passed peak; read at 90% (nearer the peak, which flips
     * between the two paths) it put a midpoint 149 us outside its neighbors at +80. The rows at
     * +/-80 add 9341 known bins to the count above (0 of 53921 with the patch). */
    {
        enum { IR0 = 224, IRN = 384, NF = 63, MAXP = 99, LAGS = 6 };
        SteamMonitor* mi = steam_monitor_create(&L, 48000, N, NULL, 2, 0);
        CHECK(mi != NULL && steam_monitor_pervoice(mi), "midpoint: monitor with a per-voice fleet");
        static float  ir[MAXP][2][IRN];
        static double hre[MAXP][2][NF], him[MAXP][2][NF], hpk[MAXP][2];
        static float  imp[N];
        const float pl[3] = { 0.f, 1.5f, 0.f };
        const float qi[4] = { 0, 0, 0, 1 };
        const double deg = 3.14159265358979323846 / 180.0;
        uint32_t gen = 100u;
        long known = 0, wrong = 0;
        double outside = 0.0, outside_az = 0.0, outside_el = 0.0;
        memset(bus, 0, sizeof(float) * (size_t)BWA_DEFAULT_GRID * N);
        for (int row = 0; mi && steam_monitor_pervoice(mi) && row < 16; ++row) {
            /* rows 0..6: one lateral angle, every elevation. rows 7..13: one elevation, the front 19
             * lateral angles (the grid is 5 degrees apart only between -45 and 45). rows 14, 15: +80
             * and -80, every elevation. */
            const int along_el = row < 7 || row >= 14;
            const int npts = along_el ? 2 * 50 - 1 : 2 * 19 - 1;      /* grid points + midpoints */
            for (int p = 0; p < npts; ++p) {
                const double az = row >= 14 ? (row == 14 ? 80.0 : -80.0) : along_el ? -45.0 + 15.0 * row : -45.0 + 2.5 * p;
                const double el = along_el ? -45.0 + 2.8125 * p : -45.0 + 5.625 * (8 * (row - 7));
                RtDirectVoice dv; memset(&dv, 0, sizeof dv);
                dv.active = 1; dv.gen = gen++; dv.mono = imp;         /* a new gen: no blend from the last direction */
                dv.dir[0] = (float)-sin(az * deg);                    /* the listener's right is room -x */
                dv.dir[1] = (float)(cos(az * deg) * sin(el * deg));
                dv.dir[2] = (float)(cos(az * deg) * cos(el * deg));
                memset(imp, 0, sizeof imp); imp[0] = 1.f;
                steam_monitor_process(mi, bus, NULL, &dv, 1, pl, qi, out, N);
                for (int e = 0; e < 2; ++e) {
                    memcpy(ir[p][e], out + (size_t)e * N + IR0, sizeof(float) * IRN);
                    hpk[p][e] = 0.0;
                    for (int f = 0; f < NF; ++f) {
                        const double w = 2.0 * 3.14159265358979323846 * (500.0 + 250.0 * f) / 48000.0;
                        double re = 0.0, im = 0.0;
                        for (int i = 0; i < IRN; ++i) { re += ir[p][e][i] * cos(w * i); im -= ir[p][e][i] * sin(w * i); }
                        hre[p][e][f] = re; him[p][e][f] = im;
                        const double a = sqrt(re * re + im * im);
                        if (a > hpk[p][e]) hpk[p][e] = a;
                    }
                }
                memset(imp, 0, sizeof imp);                           /* flush the convolution tail */
                steam_monitor_process(mi, bus, NULL, &dv, 1, pl, qi, out, N);
            }
            for (int p = 0; row >= 14 && p + 2 < npts; p += 2) {
                for (int e = 0; e < 2; ++e) {               /* + = that neighbor later than the midpoint */
                    const double la = arrival_lag(ir[p + 1][e], ir[p][e], IRN, 40);
                    const double lb = arrival_lag(ir[p + 1][e], ir[p + 2][e], IRN, 40);
                    const double lo = la < lb ? la : lb, hi = la < lb ? lb : la;
                    const double us = (lo > 0.0 ? lo : hi < 0.0 ? -hi : 0.0) * 1e6 / 48000.0;
                    if (us > outside) { outside = us; outside_az = row == 14 ? 80.0 : -80.0; outside_el = -45.0 + 2.8125 * (p + 1); }
                }
            }
            for (int p = 0; p + 2 < npts; p += 2) {
                for (int e = 0; e < 2; ++e) {
                    int lag = 0; double best = -1e30;
                    for (int d = -LAGS; d <= LAGS; ++d) {
                        double c = 0.0;
                        for (int i = LAGS; i < IRN - LAGS; ++i) c += (double)ir[p][e][i] * ir[p + 2][e][i + d];
                        if (c > best) { best = c; lag = d; }
                    }
                    if (lag < -1 || lag > 1) continue;
                    const int nf = lag ? 31 : NF;             /* a sample apart: to 8 kHz. Together: to 16 */
                    for (int f = 0; f < nf; ++f) {
                        const double ar = hre[p][e][f], ai = him[p][e][f], br = hre[p + 2][e][f], bi = him[p + 2][e][f];
                        const double am = sqrt(ar * ar + ai * ai), bm = sqrt(br * br + bi * bi);
                        if (am < 0.1 * hpk[p][e] || bm < 0.1 * hpk[p + 2][e]) continue;
                        if ((ar * br + ai * bi) < 0.5 * am * bm) continue;            /* neighbors within 60 degrees */
                        const double ur = ar / am + br / bm, ui = ai / am + bi / bm;  /* where both point */
                        ++known;
                        if (hre[p + 1][e][f] * ur + him[p + 1][e][f] * ui < 0.0) ++wrong;
                    }
                }
            }
        }
        printf("midpoint: %ld of %ld bins in antiphase with two agreeing neighbors\n", wrong, known);
        printf("midpoint at +/-80: an arrival lies at most %.2f us outside its neighbors' (az %+.0f, el %+.1f)\n",
               outside, outside_az, outside_el);
        CHECK(outside <= 10.0, "midpoint: at +/-80 degrees each midpoint arrives between its neighbors (within 10 us)");
        CHECK(known > 5000, "midpoint: the sweep found bins where the answer is known");
        CHECK(wrong * 200 <= known, "midpoint: an interpolated HRTF is on its neighbors' side of the circle (under 0.5% of bins)");
        if (mi) steam_monitor_destroy(mi);
    }

    /* 6d. A MOVING source is not stepped at the block rate. phonon rendered one HRTF per frame and
     * blended neighbors only over a quarter-frame overlap, so a direction that changes every block
     * was a staircase, and a tone carried lines at multiples of the block rate (187.5 Hz at 256
     * frames; third_party/patches/phonon-binaural-crossfade.patch crossfades the old and the new
     * filter across the whole frame). A 937.5 Hz tone (five times the block rate, so the lines and
     * the carrier sit on bins of an 8192-point transform) passes 0.8 m ahead at 7.8 m/s with a new
     * direction every block. The power within 12 Hz of the first four lines either side, against
     * the carrier: measured -35.3 dBc without the patch, -60.2 with it. */
    {
        enum { B = 256, WARM = 16, NB = 32, LEN = B * NB };
        SteamMonitor* mi = steam_monitor_create(&L, 48000, B, NULL, 2, 0);
        CHECK(mi != NULL && steam_monitor_pervoice(mi), "block rate: monitor with a per-voice fleet");
        if (mi && steam_monitor_pervoice(mi)) {
            static float tone[B], rec[2][LEN];
            const float pl[3] = { 0.f, 1.5f, 0.f };
            const float qi[4] = { 0, 0, 0, 1 };
            const double pi = 3.14159265358979323846;
            memset(bus, 0, sizeof(float) * (size_t)BWA_DEFAULT_GRID * N);
            RtDirectVoice dv; memset(&dv, 0, sizeof dv);
            dv.active = 1; dv.gen = 7u; dv.mono = tone;
            for (int b = -WARM; b < NB; ++b) {
                const double t = ((b - NB / 2) * B + B / 2) / 48000.0;    /* closest approach mid-window */
                const double x = 7.8 * t, r = sqrt(x * x + 0.8 * 0.8);
                dv.dir[0] = (float)(x / r); dv.dir[1] = 0.f; dv.dir[2] = (float)(0.8 / r);
                for (int i = 0; i < B; ++i)
                    tone[i] = (float)sin(2.0 * pi * 937.5 * (double)((b + WARM) * B + i) / 48000.0);
                steam_monitor_process(mi, bus, NULL, &dv, 1, pl, qi, out, B);
                if (b >= 0) {
                    memcpy(rec[0] + (size_t)b * B, out, sizeof(float) * B);
                    memcpy(rec[1] + (size_t)b * B, out + B, sizeof(float) * B);
                }
            }
            double worst = -1e9;
            for (int e = 0; e < 2; ++e) {
                double carrier = 0.0, lines = 0.0;
                for (int k = -4; k <= 4; ++k) {
                    for (int o = (k ? -2 : -5); o <= (k ? 2 : 5); ++o) {  /* 5.86 Hz bins: +/-12 Hz, carrier +/-29 */
                        const double w = 2.0 * pi * (160 + 32 * k + o) / (double)LEN;
                        double re = 0.0, im = 0.0;
                        for (int i = 0; i < LEN; ++i) {
                            const double a = 2.0 * pi * i / (double)(LEN - 1);    /* 4-term Blackman-Harris */
                            const double win = 0.35875 - 0.48829 * cos(a) + 0.14128 * cos(2 * a) - 0.01168 * cos(3 * a);
                            re += win * rec[e][i] * cos(w * i); im -= win * rec[e][i] * sin(w * i);
                        }
                        if (k) lines += re * re + im * im; else carrier += re * re + im * im;
                    }
                }
                const double dbc = 10.0 * log10(lines / (carrier > 0.0 ? carrier : 1e-30) + 1e-30);
                printf("block rate, %s ear: lines at multiples of 187.5 Hz %.1f dBc\n", e ? "right" : "left", dbc);
                CHECK(carrier > 1e-6, "block rate: the tone reaches the ear");
                if (dbc > worst) worst = dbc;
            }
            CHECK(worst < -48.0, "block rate: a source that moves every block leaves no lines at the block rate (under -48 dBc)");
        }
        if (mi) steam_monitor_destroy(mi);
    }

    /* 6e. UNDER THE HEAD. The built-in HRTF (CIPIC 124) has no data from 45 degrees below ahead to
     * 50.6 below behind, and stock phonon CLAMPED a direction there to one end ring, flipping ends
     * straight down: crossing the frontal plane under the head stepped 10 to 15 dB per band within
     * 2 degrees (third_party/patches/phonon-hrtf-elevation-wrap.patch). Sweep that gap at two
     * interaural azimuths in 2-degree steps, from 4 degrees of DATA ahead of it to 4 degrees behind:
     *   (a) every tone (never DC) on every ear changes by less than the data's OWN largest 2-degree
     *       change, measured here on the 2-degree steps of the same sweep that lie wholly in data
     *       (4 ahead of the gap, 8 behind it), times 1.25; and no 2-degree step inside the gap
     *       carries more than a quarter of the change between the two edge rings (a blend spreads it
     *       over 42 steps: 0.03 measured, 0.12 with phonon-hrtf-interpolation.patch; the clamp put
     *       0.95 of it in the one step straight down). A flip, or a blend that steps at an edge or
     *       mid-gap, fails one or the other.
     *   (b) the ITD, read from an IMPULSE by cross-correlating the two ears (a level check cannot see
     *       a time difference), moves by at most 12 us per 2 degrees anywhere in the gap. The data's
     *       own ends differ by 30 us over 84 degrees; the stock clamp jumped 29 us at once. Blending
     *       the two ends WITHOUT phonon-hrtf-interpolation.patch interpolates unwrapped phase across 84
     *       degrees and tears it mid-gap: this sweep then reads ITD jumps of 79 us (+30) and 82 us
     *       (-30) per 2 degrees, and up to 53 percent of the bins from 500 Hz to 16 kHz sit in
     *       antiphase with both ends (the worse ear at -30, each response's own delay taken out). */
    {
        SteamMonitor* mg = steam_monitor_create(&L, 48000, N, NULL, 2, 0);
        CHECK(mg != NULL && steam_monitor_pervoice(mg), "gap: monitor with a per-voice fleet");
        if (mg && steam_monitor_pervoice(mg)) {
            static float sig[N];
            static const double tones[] = { 500.0, 1000.0, 2000.0, 3150.0, 5000.0, 6300.0, 8000.0, 10000.0, 12500.0 };
            enum { NT = (int)(sizeof tones / sizeof tones[0]), NE = 55 };
            const float pl[3] = { 0.f, 1.5f, 0.f };
            const float qi[4] = { 0, 0, 0, 1 };
            const double phis[2] = { 30.0, -30.0 };          /* interaural azimuth, + = listener's right (room -x) */
            static double lev[2][NE][NT][2];                  /* phi, elevation, tone, ear: dB */
            static double itd[2][NE];
            double elev[NE];
            for (int k = 0; k < NE; ++k) elev[k] = -37.0 - 2.0 * k;   /* CIPIC elevation, -37 .. -145 */
            memset(bus, 0, sizeof(float) * (size_t)BWA_DEFAULT_GRID * N);
            uint64_t clock = 0;                               /* one tone phase across calls */
            for (int a = 0; a < 2; ++a) {
                for (int k = 0; k < NE; ++k) {
                    const double p = phis[a] * 3.14159265358979 / 180.0, t = elev[k] * 3.14159265358979 / 180.0;
                    RtDirectVoice dv; memset(&dv, 0, sizeof dv);
                    dv.active = 1; dv.gen = 1u; dv.mono = sig;
                    dv.dir[0] = (float)(-sin(p)); dv.dir[1] = (float)(cos(p) * sin(t)); dv.dir[2] = (float)(cos(p) * cos(t));
                    for (int f = 0; f < NT; ++f) {
                        for (int b = 0; b < 3; ++b) {         /* the third block is settled (tail, crossfade) */
                            for (uint32_t i = 0; i < N; ++i, ++clock)
                                sig[i] = 0.25f * (float)sin(6.283185307179586 * tones[f] * (double)clock / 48000.0);
                            steam_monitor_process(mg, bus, NULL, &dv, 1, pl, qi, out, N);
                        }
                        double el = 0, er = 0;
                        for (uint32_t i = 0; i < N; ++i) { el += (double)out[i] * out[i]; er += (double)out[N + i] * out[N + i]; }
                        lev[a][k][f][0] = 10.0 * log10(el / N + 1e-30);
                        lev[a][k][f][1] = 10.0 * log10(er / N + 1e-30);
                    }
                    memset(sig, 0, sizeof sig);               /* the impulse: settle on silence, then one */
                    steam_monitor_process(mg, bus, NULL, &dv, 1, pl, qi, out, N);
                    steam_monitor_process(mg, bus, NULL, &dv, 1, pl, qi, out, N);
                    sig[0] = 1.f;
                    steam_monitor_process(mg, bus, NULL, &dv, 1, pl, qi, out, N);
                    sig[0] = 0.f;
                    double best = -1e300; int bl = 0; double c[121];
                    for (int lag = -60; lag <= 60; ++lag) {   /* + = left ear lags */
                        double s = 0;
                        for (int i = 0; i < (int)N; ++i) { const int j = i - lag; if (j >= 0 && j < (int)N) s += (double)out[i] * out[N + j]; }
                        c[lag + 60] = s;
                        if (s > best) { best = s; bl = lag; }
                    }
                    double frac = 0;
                    if (bl > -60 && bl < 60) {
                        const double y0 = c[bl + 59], y1 = c[bl + 60], y2 = c[bl + 61], den = y0 - 2 * y1 + y2;
                        if (den != 0) frac = 0.5 * (y0 - y2) / den;
                    }
                    itd[a][k] = (bl + frac) * 1e6 / 48000.0;
                    steam_monitor_process(mg, bus, NULL, &dv, 1, pl, qi, out, N);   /* flush the tail */
                }
                /* the data's own 2-degree change: steps wholly outside the gap (edges -45 and -129) */
                double data_step = 0, gap_step = 0, gap_at = 0, itd_jump = 0, itd_at = 0;
                for (int k = 0; k + 1 < NE; ++k) {
                    const int in_data = (elev[k + 1] >= -45.0) || (elev[k] <= -129.0);
                    for (int f = 0; f < NT; ++f)
                        for (int e = 0; e < 2; ++e) {
                            const double d = fabs(lev[a][k + 1][f][e] - lev[a][k][f][e]);
                            if (in_data) { if (d > data_step) data_step = d; }
                            else if (d > gap_step) { gap_step = d; gap_at = elev[k]; }
                        }
                    if (!in_data && fabs(itd[a][k + 1] - itd[a][k]) > itd_jump) { itd_jump = fabs(itd[a][k + 1] - itd[a][k]); itd_at = elev[k]; }
                }
                /* how much of the END-TO-END difference (edge ring -45 against edge ring -129) any one
                 * 2-degree step inside the gap carries: a blend spreads it over 42 steps (2.4 percent
                 * each), a clamp puts all of it in one */
                double worst_share = 0, ws_step = 0, ws_ends = 0;
                for (int f = 0; f < NT; ++f)
                    for (int e = 0; e < 2; ++e) {
                        const double ends = fabs(lev[a][46][f][e] - lev[a][4][f][e]);
                        for (int k = 4; k < 46; ++k) {
                            const double d = fabs(lev[a][k + 1][f][e] - lev[a][k][f][e]);
                            const double share = d / (ends + 1.0);    /* + 1 dB: a tone whose ends agree */
                            if (share > worst_share) { worst_share = share; ws_step = d; ws_ends = ends; }
                        }
                    }
                printf("gap phi %+.0f: largest share of the end-to-end change in one 2-deg step %.3f (%.2f dB of %.2f dB)\n",
                       phis[a], worst_share, ws_step, ws_ends);
                CHECK(worst_share <= 0.25,
                      a == 0 ? "gap (+30): no 2-degree step carries more than a quarter of the gap's end-to-end change"
                             : "gap (-30): no 2-degree step carries more than a quarter of the gap's end-to-end change");
                printf("gap phi %+.0f: largest 2-deg tone change in data %.2f dB, in or across the gap %.2f dB (at %.0f); "
                       "ITD %+.0f us at -45, %+.0f at -89, %+.0f at -129, largest 2-deg ITD jump in the gap %.1f us (at %.0f)\n",
                       phis[a], data_step, gap_step, gap_at, itd[a][4], itd[a][26], itd[a][46], itd_jump, itd_at);
                CHECK(gap_step < 1.25 * data_step,
                      a == 0 ? "gap (+30): no 2-degree step under the head larger than the data's own"
                             : "gap (-30): no 2-degree step under the head larger than the data's own");
                CHECK(itd_jump <= 12.0,
                      a == 0 ? "gap (+30): the ITD moves at most 12 us per 2 degrees across the gap"
                             : "gap (-30): the ITD moves at most 12 us per 2 degrees across the gap");
            }
        }
        if (mg) steam_monitor_destroy(mg);
    }

    /* 6f. A SOFA SET, loaded through the same path a caller's file takes (steam_monitor_create's
     * hrtf_path). test/hrtf/synth.sofa (test/hrtf/gen_fixture.py writes it) is 218 directions of
     * rigid-sphere pulses, 15 degrees apart, mirror-symmetric, each ear at its sphere delay, and the
     * near ear of a lateral direction starting at sample 0. An impulse at every degree of the
     * horizon, the ITD read by cross-correlating the ears:
     *   (a) the seam: 0.5 degrees left of ahead renders as the mirror image of 0.5 right. phonon's
     *       SOFA lookup read a query just short of 360 degrees as 359 degrees past its nearest
     *       measurement at 0 and blended the neighbor across the median plane
     *       (third_party/patches/phonon-sofa-azimuth-seam.patch): 1.1 of the peak apart without it.
     *       On the +15 degree ring the fixture stores the measurement ahead at 359.9999 degrees, so
     *       there the query LEFT of ahead (0.5) is the one that must be unwrapped, the patch's
     *       other branch: 1.34 of the peak apart with that branch removed.
     *   (b) within 30 degrees of either side the far ear lags by 0.35 to 0.8 ms (the sphere: 0.49 to
     *       0.66). A delay search that wrapped around the circular transform read the filter's
     *       ringing ahead of sample 0 as the onset and put the NEAR ear a whole window late
     *       (phonon-hrtf-interpolation.patch, removeDelays): the ITD changed sign.
     *   (c) the ITD moves at most 20 us per degree anywhere on the horizon. The sphere's own largest
     *       change is 8.9 us per degree; 10.4 measured. With every delay estimate 0, neighbors 3.2
     *       samples apart sum in antiphase from 7.5 kHz up and it moved 66 us. */
    int sofa_ran = 0;                /* the final line says so: a skipped 6f must not read as coverage */
#ifdef BWA_TEST_SOFA
    {
        /* SKIPPED, with a line saying so, in two cases. On Android and wasm the fixture is a path on
         * the build host: tools/android/run-tests.ps1 pushes the binaries and not test/hrtf/, wasmtime
         * maps only the working directory, and Emscripten's file system is in memory. And on Windows
         * when the checkout path is not ASCII: phonon hands hrtf_path to mysofa, which opens it with
         * the C runtime's narrow fopen in the ANSI code page, so the load would fail however the
         * probe below opened it. */
        FILE* probe = os_fopen(BWA_TEST_SOFA, "rb");
#if defined(__ANDROID__) || defined(__EMSCRIPTEN__) || defined(__wasi__)
        if (!probe) printf("sofa: %s is not on this target, skipped\n", BWA_TEST_SOFA);
#else
#if defined(_WIN32)
        int ascii = 1;
        for (const char* c = BWA_TEST_SOFA; *c; ++c) if ((unsigned char)*c >= 0x80) ascii = 0;
        if (!ascii) {
            printf("sofa: the fixture path is not ASCII and phonon opens it in the ANSI code page, skipped\n");
            if (probe) fclose(probe);
            probe = NULL;
        } else
#endif
        CHECK(probe != NULL, "sofa: the fixture " BWA_TEST_SOFA " is readable");
#endif
        SteamMonitor* ms = probe ? steam_monitor_create(&L, 48000, N, BWA_TEST_SOFA, 2, 0) : NULL;
        if (probe) {
            fclose(probe);
            sofa_ran = 1;
            CHECK(ms != NULL && steam_monitor_pervoice(ms), "sofa: monitor on the fixture with a per-voice fleet");
        }
        if (ms && steam_monitor_pervoice(ms)) {
            enum { NA = 360, LAG = 60 };
            static float imp[N], ir_l[N], ir_r[N];
            static double itd[NA];
            const float pl[3] = { 0.f, 1.5f, 0.f };
            const float qi[4] = { 0, 0, 0, 1 };
            const double deg = 3.14159265358979323846 / 180.0;
            uint32_t gen = 1000u;
            memset(bus, 0, sizeof(float) * (size_t)BWA_DEFAULT_GRID * N);
            /* azimuth counterclockwise from ahead, as SOFA: + is the listener's left, room +x.
             * Directions 0 to 3 are the seam's two halves, -0.5 and +0.5, on the horizon and on the
             * +15 degree ring; then every degree of the horizon. */
            for (int k = 0; k < 4 + NA; ++k) {
                const double az = (k < 4) ? ((k & 1) ? 0.5 : -0.5) : (double)(k - 4);
                const double el = (k == 2 || k == 3) ? 15.0 * deg : 0.0;
                RtDirectVoice dv; memset(&dv, 0, sizeof dv);
                dv.active = 1; dv.gen = gen++; dv.mono = imp;
                dv.dir[0] = (float)(sin(az * deg) * cos(el)); dv.dir[1] = (float)sin(el); dv.dir[2] = (float)(cos(az * deg) * cos(el));
                memset(imp, 0, sizeof imp); imp[0] = 1.f;
                steam_monitor_process(ms, bus, NULL, &dv, 1, pl, qi, out, N);
                if (k == 0 || k == 2) { memcpy(ir_l, out, sizeof ir_l); memcpy(ir_r, out + N, sizeof ir_r); }
                if (k == 1 || k == 3) {
                    double diff = 0.0, peak = 0.0;
                    for (uint32_t i = 0; i < N; ++i) {           /* left ear at +0.5 against right at -0.5 */
                        diff = fmax(diff, fmax(fabs((double)out[i] - ir_r[i]), fabs((double)out[N + i] - ir_l[i])));
                        peak = fmax(peak, fabs((double)out[i]));
                    }
                    printf("sofa seam, %s: +0.5 against the mirror of -0.5, largest difference %.3g of the peak%s\n",
                           k == 1 ? "horizon" : "+15 ring", peak > 0.0 ? diff / peak : 0.0, diff == 0.0 ? " (bit-identical)" : "");
                    CHECK(peak > 0.0 && diff <= 1e-4 * peak,
                          k == 1 ? "sofa: 0.5 degrees left of ahead renders as the mirror of 0.5 right (horizon)"
                                 : "sofa: 0.5 degrees left of ahead renders as the mirror of 0.5 right (+15 ring, ahead stored at 359.9999)");
                }
                if (k >= 4) {
                    double best = -1e300, c[2 * LAG + 1]; int bl = 0;
                    for (int lag = -LAG; lag <= LAG; ++lag) {   /* + = the right ear later */
                        double s = 0.0;
                        for (int i = 0; i < (int)N; ++i) { const int j = i + lag; if (j >= 0 && j < (int)N) s += (double)out[i] * out[N + j]; }
                        c[lag + LAG] = s;
                        if (s > best) { best = s; bl = lag; }
                    }
                    double frac = 0.0;
                    if (bl > -LAG && bl < LAG) {
                        const double y0 = c[bl + LAG - 1], y1 = c[bl + LAG], y2 = c[bl + LAG + 1], den = y0 - 2.0 * y1 + y2;
                        if (den != 0.0) frac = 0.5 * (y0 - y2) / den;
                    }
                    itd[k - 4] = (bl + frac) * 1e6 / 48000.0;
                }
                memset(imp, 0, sizeof imp);                       /* flush the convolution tail */
                steam_monitor_process(ms, bus, NULL, &dv, 1, pl, qi, out, N);
            }
            double lat_lo = 1e9, lat_hi = -1e9, step = 0.0; int step_at = 0;
            for (int k = 0; k < NA; ++k) {
                const double d = fabs(itd[(k + 1) % NA] - itd[k]);
                if (d > step) { step = d; step_at = k; }
                if (abs(k - 90) <= 30 || abs(k - 270) <= 30) {
                    const double far_lag = (k < 180) ? itd[k] : -itd[k];   /* left source: the right ear is far */
                    if (far_lag < lat_lo) lat_lo = far_lag;
                    if (far_lag > lat_hi) lat_hi = far_lag;
                }
            }
            printf("sofa horizon: far ear lags %.0f to %.0f us within 30 degrees of either side; largest ITD change %.1f us per degree (at %d)\n",
                   lat_lo, lat_hi, step, step_at);
            CHECK(lat_lo >= 350.0 && lat_hi <= 800.0, "sofa: within 30 degrees of either side the far ear lags by 0.35 to 0.8 ms");
            CHECK(step <= 20.0, "sofa: the ITD moves at most 20 us per degree around the horizon");
        }
        if (ms) steam_monitor_destroy(ms);
    }
#else
    printf("sofa: built without BWA_TEST_SOFA, the SOFA checks did not run\n");
#endif

    /* 7. PARALLAX (the array audition: cave_sim, cave_both). A tone on the median FRONT speaker,
     * through two monitors on the same layout, one encoding every virtual speaker from the live
     * listener position (parallax, the sim profiles) and one from ref (BWA_PROFILE_BINAURAL). At ref
     * the two are the same matrix, bit for bit. Then the listener steps 1 m to their RIGHT (-x): the
     * real speaker is now ahead-LEFT of them, so the parallax monitor must favor the left ear, while
     * the fixed monitor must not notice the step at all (same input, same head, bit-identical output
     * to a run that never moved). With the parallax branch reading the fixed matrix, the "image
     * moves" check went red. */
    {
        SteamMonitor* mp = steam_monitor_create(&L, 48000, N, NULL, 0, 1);
        SteamMonitor* mf = steam_monitor_create(&L, 48000, N, NULL, 0, 0);
        SteamMonitor* mr = steam_monitor_create(&L, 48000, N, NULL, 0, 0);   /* the fixed one, never moved */
        CHECK(mp && mf && mr, "parallax: steam_monitor_create (parallax on / off)");
        int front = -1;
        for (int k = 0; k < (int)BWA_DEFAULT_GRID; ++k)
            if (fabsf(L.speakers[k].pos[0]) < 0.01f && fabsf(L.speakers[k].pos[1] - 1.5f) < 0.01f &&
                L.speakers[k].pos[2] > 1.0f) front = k;
        CHECK(front >= 0, "parallax: the default layout has a median front speaker");
        if (mp && mf && mr && front >= 0) {
            static float o_par[2 * N], o_fix[2 * N], o_ref[2 * N];
            const float q[4] = { 0, 0, 0, 1 };
            const float at_ref[3] = { L.ref[0], L.ref[1], L.ref[2] };
            const float moved[3]  = { L.ref[0] - 1.0f, L.ref[1], L.ref[2] };   /* 1 m to the listener's right */
            memset(bus, 0, sizeof(float) * (size_t)BWA_DEFAULT_GRID * N);
            for (uint32_t i = 0; i < N; ++i)                  /* a tone, never DC (decode_channel says why) */
                bus[(size_t)front * N + i] = sinf(6.2831853f * 660.0f * (float)i / 48000.0f);
            for (int b = 0; b < 3; ++b) {
                steam_monitor_process(mp, bus, NULL, NULL, 0, at_ref, q, o_par, N);
                steam_monitor_process(mf, bus, NULL, NULL, 0, at_ref, q, o_fix, N);
                steam_monitor_process(mr, bus, NULL, NULL, 0, at_ref, q, o_ref, N);
            }
            CHECK(!memcmp(o_par, o_fix, sizeof o_par), "parallax: at ref the parallax encode IS the fixed one, bit for bit");
            double l0 = 0, r0 = 0;
            for (uint32_t i = 0; i < N; ++i) { l0 += fabs(o_par[i]); r0 += fabs(o_par[N + i]); }
            double qa = 0, qb = 0;                            /* the ramp block's first / last quarter L/R */
            for (int b = 0; b < 3; ++b) {                     /* one block ramps the encode, phonon settles */
                steam_monitor_process(mp, bus, NULL, NULL, 0, moved, q, o_par, N);
                steam_monitor_process(mf, bus, NULL, NULL, 0, moved, q, o_fix, N);
                steam_monitor_process(mr, bus, NULL, NULL, 0, at_ref, q, o_ref, N);
                if (b == 0) {
                    double la = 0, ra = 0, lb = 0, rb = 0;
                    for (uint32_t i = 0; i < N / 4; ++i)         { la += fabs(o_par[i]); ra += fabs(o_par[N + i]); }
                    for (uint32_t i = 3 * N / 4; i < N; ++i)     { lb += fabs(o_par[i]); rb += fabs(o_par[N + i]); }
                    qa = ra > 0 ? la / ra : 0; qb = rb > 0 ? lb / rb : 0;
                }
            }
            double l1 = 0, r1 = 0;
            for (uint32_t i = 0; i < N; ++i) { l1 += fabs(o_par[i]); r1 += fabs(o_par[N + i]); }
            printf("parallax front speaker: at ref L=%.4g R=%.4g; stepped 1 m right L=%.4g R=%.4g\n", l0, r0, l1, r1);
            printf("parallax ramp block: L/R first quarter %.4f, last quarter %.4f (ref %.4f, settled %.4f)\n",
                   qa, qb, l0 / r0, l1 / r1);
            /* invariant 4 on the re-encode: the move RAMPS across its block. The decode's latency hides
             * the first quarter either way, but the last quarter sat 67% of the way from the at-ref
             * ratio to the settled one with the ramp and 104% with the coefficients stepped to the
             * target, which every check above also passed. */
            {
                const double f = (qb - l0 / r0) / (l1 / r1 - l0 / r0);
                CHECK(f > 0.3 && f < 0.85, "parallax: the re-encode ramps across the block (no coefficient step)");
            }
            CHECK(fabs(l0 - r0) < 0.1 * (l0 + r0), "parallax: at ref the front speaker is centered");
            /* 34 deg left at 660 Hz is about a 2 dB ILD on the default HRTF: demand the image MOVED
             * (the L/R ratio grew by 1.15 over its value at ref), not just that it leans */
            CHECK(l1 > r1 * 1.15 && (l1 / r1) > 1.15 * (l0 / r0),
                  "parallax: after a step to the right the front speaker's image moves LEFT (cave_sim)");
            CHECK(!memcmp(o_fix, o_ref, sizeof o_fix), "parallax: the fixed encode (binaural) ignores the step, bit for bit");
        }
        steam_monitor_destroy(mp); steam_monitor_destroy(mf); steam_monitor_destroy(mr);
    }

    steam_monitor_destroy(m);
    free(bus); free(out);
    if (fails) { printf("steam_decode_test: %d FAILURES\n", fails); return 1; }
    printf("steam_decode_test OK (HRTF decode runs + preserves laterality: virtual-speaker, direct field, per-voice; "
           "parallax follows the listener in the sim profiles only)%s\n",
           sofa_ran ? "" : "; the SOFA section 6f was NOT RUN");
    return 0;
}
