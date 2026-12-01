/*
 * smoke.c — lifecycle / link sanity against the public ABI (the DLL). Runs the full
 * control-side sequence for ALL THREE profiles (cave / binaural / both), so the
 * profile-specific device wiring — the headphone decodes and the 'cave_both' dual-sink
 * double-buffer handoff — is exercised end to end. Every desc forces the offline null
 * sink (.sink = BWA_SINK_NULL), so it needs no hardware. Asserts nothing about audio.
 */
#include "bw_audio.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "os/os.h"               /* os_sleep_ms */

static int run_profile(bwa_profile profile, const char* name) {
    bwa_desc cfg = {
        .profile     = profile,
        .layout_path = NULL,
        .hrtf_path   = NULL,
        .sample_rate = 48000,
        .block_size  = 256,
        .sink        = BWA_SINK_NULL,          /* hermetic: no real device */
    };
    bwa_engine* e = bwa_create(&cfg);
    if (!e) { fprintf(stderr, "FAIL[%s]: bwa_create returned NULL\n", name); return 1; }
    if (bwa_start(e) != 0) {
        const char* err = bwa_last_error(e);
        fprintf(stderr, "FAIL[%s]: bwa_start: %s\n", name, err ? err : "(no message)");
        bwa_destroy(e);
        return 1;
    }

    /* version + resolved-config readbacks: the DLL's version must match the header we compiled
     * against; the desc above was explicit, so the getters must echo it; and on the null sink the
     * resolved sink type is NULL (machine-readable side of bwa_get_audio_backend). */
    if (bwa_get_version() != BWA_VERSION) {
        fprintf(stderr, "FAIL[%s]: bwa_get_version %x != header %x\n", name, bwa_get_version(), BWA_VERSION);
        bwa_destroy(e); return 1;
    }
    if (bwa_get_sample_rate(e) != 48000 || bwa_get_block_size(e) != 256) {
        fprintf(stderr, "FAIL[%s]: resolved sample_rate/block_size readback\n", name); bwa_destroy(e); return 1;
    }
    if (bwa_get_sink_type(e) != BWA_SINK_NULL) {
        fprintf(stderr, "FAIL[%s]: bwa_get_sink_type is not NULL on the null sink\n", name); bwa_destroy(e); return 1;
    }

    /* bwa_get_speakers conventions: xyz=NULL -> the total (== channel count); with a buffer it
     * returns the count FILLED (min(cap, count) — the bwa_get_bus_levels convention). */
    {
        float xyz3[3 * 3];
        if (bwa_get_speakers(e, NULL, 0) != bwa_get_channel_count(e)) {
            fprintf(stderr, "FAIL[%s]: get_speakers(NULL) != channel count\n", name); bwa_destroy(e); return 1;
        }
        if (bwa_get_speakers(e, xyz3, 3) != 3) {
            fprintf(stderr, "FAIL[%s]: get_speakers must return the FILLED count under a small cap\n", name);
            bwa_destroy(e); return 1;
        }
    }

    bwa_sound  snd = bwa_load_sound(e, "footsteps.wav"); /* may be 0 if absent — fine here */
    bwa_source s   = bwa_source_create(e);
    if (s == 0) { fprintf(stderr, "FAIL[%s]: bwa_source_create returned 0\n", name); bwa_destroy(e); return 1; }

    /* asset metadata: an invalid handle reads 0/0; a real load reports mono + a nonzero length
     * (the exact values are pinned rt-side — this is the ABI surface) */
    if (bwa_sound_get_frames(e, 0) != 0 || bwa_sound_get_channels(e, 0) != 0) {
        fprintf(stderr, "FAIL[%s]: metadata of an invalid handle is not 0\n", name); bwa_destroy(e); return 1;
    }
    if (snd && (bwa_sound_get_frames(e, snd) == 0 || bwa_sound_get_channels(e, snd) != 1)) {
        fprintf(stderr, "FAIL[%s]: loaded-sound metadata\n", name); bwa_destroy(e); return 1;
    }

    /* ASIO enumeration: engine-free and load-nothing, so it must be consistent on ANY machine —
     * every index below the count yields a non-empty name, the count itself is out of range, and
     * a zero-cap buffer is refused (0 drivers on a machine with none installed is fine) */
    {
        char nm[64];
        uint32_t nd = bwa_get_asio_driver_count();
        for (uint32_t i = 0; i < nd && i < 4; ++i)
            if (!bwa_get_asio_driver_name(i, nm, sizeof nm) || !nm[0]) {
                fprintf(stderr, "FAIL[%s]: driver %u unreadable\n", name, i); bwa_destroy(e); return 1;
            }
        if (bwa_get_asio_driver_name(nd, nm, sizeof nm) ||
            bwa_get_asio_driver_name(0, nm, 0)) {
            fprintf(stderr, "FAIL[%s]: driver enumeration bounds\n", name); bwa_destroy(e); return 1;
        }
    }

    bwa_source_play(e, s, snd, /*loop*/ true);
    bwa_source_set_gain(e, s, 0.8f);
    bwa_source_set_pos(e, s, 1.0f, 0.0f, -0.5f);
    bwa_source_set_attenuation_override(e, s, 1.0f, 0.0f, 0.0f);   /* exercise the export (rt pins behavior) */
    bwa_source_set_attenuation_override(e, s, 0.0f, 0.0f, 0.0f);
    bwa_set_listener_pose(e, 0.f, 1.5f, 0.f, 0.f, 0.f, 0.f, 1.f);   /* the default grid's ear point */
    bwa_commit(e);
    /* The oneshot's return is its only signal (no handle to poll), so both directions are ABI:
     * a loaded asset is accepted, and a never-loaded handle reports the drop rather than
     * looking like it played. `snd` is legitimately 0 when footsteps.wav is absent — which is
     * itself the invalid-handle case, so the assertion follows the handle. */
    if (snd) {
        if (!bwa_play_oneshot(e, snd, 0.f, 1.f, 0.f, 1.0f)) {
            fprintf(stderr, "FAIL[%s]: bwa_play_oneshot dropped a valid oneshot: %s\n", name, bwa_last_error(e));
            bwa_destroy(e); return 1;
        }
    }
    if (bwa_play_oneshot(e, 0, 0.f, 1.f, 0.f, 1.0f)) {
        fprintf(stderr, "FAIL[%s]: bwa_play_oneshot accepted an invalid sound handle\n", name);
        bwa_destroy(e); return 1;
    }

    /* the bwa_bed_* facade forwards to the same per-voice machinery — exercise every export on a
     * live engine (no AmbiX asset here, so no bed_play; the rest is enqueue-only and must be safe
     * on an idle bed handle) */
    bwa_bed bed = bwa_bed_create(e);
    if (bed == 0) { fprintf(stderr, "FAIL[%s]: bwa_bed_create returned 0\n", name); bwa_destroy(e); return 1; }
    bwa_bed_set_gain(e, bed, 0.5f);
    bwa_bed_set_orientation(e, bed, 0.5f, 0.f, 0.f);
    bwa_bed_set_priority(e, bed, 255);
    bwa_bed_set_group(e, bed, 1);
    bwa_bed_fade_to(e, bed, 0.2f, 0.1f);
    bwa_bed_set_paused(e, bed, true);
    bwa_bed_set_paused(e, bed, false);
    bwa_bed_seek(e, bed, 0);
    if (bwa_bed_is_playing(e, bed)) { fprintf(stderr, "FAIL[%s]: idle bed reads as playing\n", name); bwa_destroy(e); return 1; }
    bwa_bed_fade_out(e, bed, 0.05f);
    bwa_bed_stop(e, bed);
    bwa_bed_destroy(e, bed);

    os_sleep_ms(30);                          /* let the audio thread(s) run several blocks */

    /* device clock pair + output latency through the full dll: the null sink stamps every block
     * with the platform monotonic clock, so a (sample, host-time) pair must exist, sit at/behind
     * the dsp clock, and advance with it; the null sink has no DAC, so its reported output latency
     * must be 0. */
    {
        uint64_t cs = 0, ct = 0;
        if (!bwa_get_clock(e, &cs, &ct) || ct == 0) {
            fprintf(stderr, "FAIL[%s]: bwa_get_clock has no pair after 30 ms of blocks\n", name);
            bwa_destroy(e); return 1;
        }
        if (cs > bwa_get_dsp_time_frames(e)) {   /* the pair is a rendered block's start — never ahead of the clock */
            fprintf(stderr, "FAIL[%s]: clock-pair sample runs ahead of the dsp clock\n", name);
            bwa_destroy(e); return 1;
        }
        os_sleep_ms(15);                        /* > 2 blocks at 256/48k: the pair must move */
        uint64_t cs2 = 0, ct2 = 0;
        if (!bwa_get_clock(e, &cs2, &ct2) || cs2 <= cs || ct2 <= ct) {
            fprintf(stderr, "FAIL[%s]: clock pair does not advance with rendered blocks\n", name);
            bwa_destroy(e); return 1;
        }
        if (bwa_get_output_latency_frames(e) != 0) {
            fprintf(stderr, "FAIL[%s]: null sink reports a nonzero output latency\n", name);
            bwa_destroy(e); return 1;
        }
        /* bwa_host_time_ns must be the SAME clock the stamps are on, which is the whole promise a
         * caller measures its own clock against. A fresh read therefore sits just after the last
         * stamp; an epoch or a scale error would show as a wild age rather than a small one. */
        const uint64_t now_ns = bwa_host_time_ns();
        if (now_ns < ct2 || now_ns - ct2 > 1000000000ull) {
            fprintf(stderr, "FAIL[%s]: bwa_host_time_ns %llu is not on the stamp's clock (stamp %llu)\n",
                    name, (unsigned long long)now_ns, (unsigned long long)ct2);
            bwa_destroy(e); return 1;
        }
    }

    /* device health through the full dll. The null sink has a real thread on a real deadline, so it
     * MEASURES — and a quiet 30 ms of blocks must come back clean. The point of asserting `measured`
     * is that a 0 xrun count is only meaningful once it is true. */
    {
        bwa_health h;
        if (!bwa_get_health(e, &h)) {
            fprintf(stderr, "FAIL[%s]: the null sink has a deadline, so health must be measured\n", name);
            bwa_destroy(e); return 1;
        }
        if (h.blocks == 0) {
            fprintf(stderr, "FAIL[%s]: health counted no blocks after 45 ms of audio\n", name);
            bwa_destroy(e); return 1;
        }
        if (h.xruns != 0 || h.dropped_frames != 0 || bwa_get_xruns(e) != 0) {
            fprintf(stderr, "FAIL[%s]: %llu xruns (%llu frames) on an idle null-sink run\n", name,
                    (unsigned long long)h.xruns, (unsigned long long)h.dropped_frames);
            bwa_destroy(e); return 1;
        }
        if (h.stream_starves != 0) {   /* nothing streamed here */
            fprintf(stderr, "FAIL[%s]: stream starves reported with no streamed voice\n", name);
            bwa_destroy(e); return 1;
        }
        if (!(h.peak_load > 0.f)) {    /* a rendered block always takes SOME time */
            fprintf(stderr, "FAIL[%s]: peak_load is zero after rendering blocks\n", name);
            bwa_destroy(e); return 1;
        }
    }

    bwa_source_stop(e, s);
    bwa_source_destroy(e, s);
    bwa_unload_sound(e, snd);
    bwa_stop(e);
    bwa_destroy(e);
    return 0;
}

/* ---- static room_eq: the audio-thread bypass (rt.c, room_eq_static_track) ----
 * A 26-speaker grid with the listening point OFF the origin, so a check against the origin instead
 * of the seat shows, and a glitch pose AT the origin is a real excursion (1.2 m). Every speaker
 * carries the same -12 dB cut at 100 Hz. A twin layout with no cuts renders the same panning, so the
 * per-block level RATIO of the two runs is the cut alone, whatever the pose does to the panning. */
#define RQ_SX     0.10f
#define RQ_SY     1.20f
#define RQ_SZ     0.00f
#define RQ_FAR_DZ 1.0f          /* the far pose: 1 m ahead of the seat, still inside the array */
#define RQ_NF     256
#define RQ_MAXB   520
/* 0.5 s at 48 kHz is 24000 frames = 93.75 blocks of 256, so the 94th block in a row flips: a
 * condition that starts at block b0 shows in the health read after block b0 + RQ_FLIP. */
#define RQ_FLIP   93

enum { RQL_PLAIN, RQL_CUTS, RQL_POINT, RQL_EQ_ROOM, RQL_EQ_SPK };
static int write_rq_layout(const char* path, int kind) {
    FILE* f = fopen(path, "wb");
    if (!f) return 0;
    const float ax[3] = { -1.5f, 0.f, 1.5f }, ay[3] = { 0.f, 1.5f, 3.f };
    fprintf(f, "{ \"listening_point_m\": [%g, %g, %g],\n", RQ_SX, RQ_SY, RQ_SZ);
    if (kind == RQL_POINT)   /* the cuts were measured at the FAR pose, not at the seat */
        fprintf(f, "  \"room_eq_point_m\": [%g, %g, %g],\n", RQ_SX, RQ_SY, RQ_SZ + RQ_FAR_DZ);
    if (kind == RQL_EQ_ROOM || kind == RQL_EQ_SPK)
        fprintf(f, "  \"eq_source\": \"%s\",\n", kind == RQL_EQ_ROOM ? "room" : "speaker");
    fprintf(f, "  \"speakers\": [\n");
    int k = 0;
    for (int yi = 0; yi < 3; ++yi) for (int xi = 0; xi < 3; ++xi) for (int zi = 0; zi < 3; ++zi) {
        if (xi == 1 && yi == 1 && zi == 1) continue;
        fprintf(f, "  {\"index\":%d,\"position\":[%g,%g,%g]%s%s}%s\n", k, ax[xi], ay[yi], ax[zi],
                (kind == RQL_CUTS || kind == RQL_POINT) ? ",\"room_eq\":[{\"fc\":100,\"gain_db\":-12.0,\"q\":2.0}]" : "",
                (kind == RQL_EQ_ROOM || kind == RQL_EQ_SPK) ? ",\"eq\":[1.0]" : "",
                (k == 25) ? "" : ",");
        ++k;
    }
    fprintf(f, "] }\n");
    fclose(f);
    return k == 26;
}

enum { RQS_STAY, RQS_FAR, RQS_WALKIN, RQS_GLITCH, RQS_REFUSED, RQS_MULTI, RQS_EXTRA, RQS_RESTART };
typedef struct {
    double   lev[RQ_MAXB];    /* per-block L2 over every output channel */
    double   step[RQ_MAXB];   /* largest sample-to-sample step in the block, seams included */
    uint32_t byp[RQ_MAXB];    /* bwa_health.room_eq_bypassed after the block */
    uint64_t count;           /* room_eq_bypasses after the last block */
    uint32_t eq_room;         /* eq_room_measured */
    uint32_t byp_restart;     /* after bwa_stop + bwa_start: the state stays ... */
    uint64_t count_restart;   /* ... and the count restarts */
} RqRun;
static RqRun rq_r[16];   /* [14] is the restart run */

static void rq_pose(bwa_engine* e, float x, float y, float z) { bwa_set_listener_pose(e, x, y, z, 0.f, 0.f, 0.f, 1.f); }

/* One manual-sink engine on `lay` with a 100 Hz push voice (integer-periodic in 48000, so the feed
 * is phase-continuous), the listener driven by scenario `scen`: every block sets its pose(s) and
 * commits before the block renders. */
static int rq_run(const char* lay, bwa_profile prof, int scen, int nblk, RqRun* r) {
    bwa_desc cfg = { .profile = prof, .layout_path = lay, .sample_rate = 48000,
                     .block_size = RQ_NF, .sink = BWA_SINK_MANUAL };
    int rc = 1;
    uint64_t phase = 0;
    float prev[64] = { 0 };
    memset(r, 0, sizeof *r);
    bwa_engine* e = bwa_create(&cfg);
    if (!e) { fprintf(stderr, "FAIL[room_eq]: bwa_create\n"); return 1; }
    bwa_source s = bwa_source_create_push(e);
    if (!s) { fprintf(stderr, "FAIL[room_eq]: push source: %s\n", bwa_last_error(e)); goto done; }
    bwa_source_set_pos(e, s, -1.5f, 1.5f, 1.5f);
    bwa_commit(e);
    /* the default panner is DBAP, and nothing refuses a room_eq layout at start any more */
    if (bwa_start(e) != BWA_OK) { fprintf(stderr, "FAIL[room_eq]: start refused: %s\n", bwa_last_error(e)); goto done; }
    for (int b = 0; b < nblk; ++b) {
        const float sx = RQ_SX, sy = RQ_SY, sz = RQ_SZ, fz = RQ_SZ + RQ_FAR_DZ;
        switch (scen) {
        case RQS_STAY:   rq_pose(e, sx, sy, sz); break;
        case RQS_FAR:    rq_pose(e, sx, sy, fz); break;
        case RQS_WALKIN: rq_pose(e, sx, sy, b < 200 ? fz : sz); break;
        case RQS_GLITCH:                                   /* one origin frame, then 93 far, then 94 */
            if (b == 40)                                rq_pose(e, 0.f, 0.f, 0.f);
            else if ((b >= 100 && b < 100 + RQ_FLIP) ||
                     (b >= 300 && b < 300 + RQ_FLIP + 1)) rq_pose(e, sx, sy, fz);
            else                                        rq_pose(e, sx, sy, sz);
            break;
        case RQS_REFUSED:                                  /* after block 20 only refused poses arrive */
            if (b < 20) rq_pose(e, sx, sy, sz);
            else {
                rq_pose(e, NAN, sy, fz);
                rq_pose(e, 3e38f, sy, sz);                 /* finite but absurd: past BWA_MAX_COORD */
                bwa_set_listener_pose(e, sx, sy, fz, NAN, 0.f, 0.f, 1.f);   /* far, with a bad quaternion */
            }
            break;
        case RQS_MULTI:                                    /* two poses per commit: only the LAST counts */
            if (b < 150) { rq_pose(e, sx, sy, fz); rq_pose(e, sx, sy, sz); }
            else         { rq_pose(e, sx, sy, sz); rq_pose(e, sx, sy, fz); }
            break;
        case RQS_RESTART:                                  /* far throughout, a stop + start at block 60 */
            if (b == 60 && (bwa_stop(e) != BWA_OK || bwa_start(e) != BWA_OK)) {
                fprintf(stderr, "FAIL[room_eq]: mid-run restart\n"); goto done; }
            rq_pose(e, sx, sy, fz);
            break;
        case RQS_EXTRA:
            rq_pose(e, sx, sy, sz);
            if (b == 20)  { const float xl[3] = { sx + 1.f, sy, sz }; bwa_set_extra_listeners(e, xl, 1); }
            if (b == 200) bwa_set_extra_listeners(e, NULL, 0);
            break;
        }
        bwa_commit(e);
        float buf[1024];
        while (bwa_source_push_space(e, s) >= 1024) {
            for (int i = 0; i < 1024; ++i)
                buf[i] = 0.1f * sinf(6.2831853f * 100.0f * (float)((phase + (uint64_t)i) % 48000u) / 48000.0f);
            phase += 1024;
            if (bwa_source_push(e, s, buf, 1024) == 0) break;
        }
        uint32_t ch = 0, nf = 0;
        const float* p = bwa_render_block(e, &ch, &nf);
        if (!p || ch == 0 || ch > 64 || nf != RQ_NF) { fprintf(stderr, "FAIL[room_eq]: render_block\n"); goto done; }
        double a = 0, m = 0;
        for (uint32_t k = 0; k < ch; ++k)
            for (uint32_t i = 0; i < nf; ++i) {
                const float v = p[k * nf + i];
                a += (double)v * v;
                const double d = fabs((double)v - (i ? p[k * nf + i - 1] : prev[k]));
                if (b && d > m) m = d;
            }
        for (uint32_t k = 0; k < ch; ++k) prev[k] = p[k * nf + nf - 1];
        r->lev[b] = sqrt(a); r->step[b] = m;
        bwa_health h;
        bwa_get_health(e, &h);
        r->byp[b] = h.room_eq_bypassed;
        r->count = h.room_eq_bypasses;
        r->eq_room = h.eq_room_measured;
    }
    if (bwa_stop(e) != BWA_OK || bwa_start(e) != BWA_OK) { fprintf(stderr, "FAIL[room_eq]: restart\n"); goto done; }
    {
        bwa_health h;
        bwa_get_health(e, &h);
        r->byp_restart = h.room_eq_bypassed; r->count_restart = h.room_eq_bypasses;
    }
    rc = 0;
done:
    bwa_destroy(e);
    return rc;
}
/* the cut alone, in dB: the room_eq run's level against the plain run's, block for block */
static double rq_ratio_db(const RqRun* cut, const RqRun* plain, int b) {
    return 20.0 * log10(cut->lev[b] / plain->lev[b]);
}
/* every block's bypass flag against the expected one: bypassed from `on` (inclusive) until `off`
 * (exclusive); -1 = never */
static int rq_expect(const char* what, const RqRun* r, int nblk, int on, int off) {
    for (int b = 0; b < nblk; ++b) {
        const uint32_t want = (on >= 0 && b >= on && (off < 0 || b < off)) ? 1u : 0u;
        if (r->byp[b] != want) {
            fprintf(stderr, "FAIL[room_eq]: %s: block %d reads %s, expected %s (bypass from %d to %d)\n", what, b,
                    r->byp[b] ? "bypassed" : "engaged", want ? "bypassed" : "engaged", on, off);
            return 1;
        }
    }
    return 0;
}
/* the glide: the cut's ratio never jumps a block, and it reaches its new side in about 0.5 s
 * (12 dB at 24 dB/s is 94 blocks) */
static int rq_check_glide(const char* what, const RqRun* cut, const RqRun* plain, int nblk, int flip_out, int flip_in) {
    double worst = 0;
    for (int b = 10; b < nblk; ++b) {
        const double d = fabs(rq_ratio_db(cut, plain, b) - rq_ratio_db(cut, plain, b - 1));
        if (d > worst) worst = d;
    }
    int out_at = -1, in_at = -1;
    for (int b = flip_out; b < nblk && out_at < 0; ++b) if (rq_ratio_db(cut, plain, b) > -1.0)  out_at = b - flip_out;
    if (flip_in >= 0)
        for (int b = flip_in; b < nblk && in_at < 0; ++b) if (rq_ratio_db(cut, plain, b) < -11.0) in_at = b - flip_in;
    printf("smoke[room_eq] %s: engaged %.2f dB, bypassed %.2f dB, worst block step %.3f dB, glide out %d / in %d blocks\n",
           what, rq_ratio_db(cut, plain, flip_out - 2), rq_ratio_db(cut, plain, flip_out + 100), worst, out_at, in_at);
    if (!(rq_ratio_db(cut, plain, flip_out - 2) < -11.0)) { fprintf(stderr, "FAIL[room_eq]: %s: the cut is not engaged before the bypass\n", what); return 1; }
    if (!(rq_ratio_db(cut, plain, flip_out + 100) > -0.5)) { fprintf(stderr, "FAIL[room_eq]: %s: the bypass did not lift the cut\n", what); return 1; }
    if (!(worst < 0.5)) { fprintf(stderr, "FAIL[room_eq]: %s: a block stepped %.3f dB\n", what, worst); return 1; }
    if (!(out_at >= 60 && out_at <= 120)) { fprintf(stderr, "FAIL[room_eq]: %s: the bypass took %d blocks, not a ~0.5 s glide\n", what, out_at); return 1; }
    if (flip_in >= 0 && !(in_at >= 60 && in_at <= 120)) {
        fprintf(stderr, "FAIL[room_eq]: %s: the re-engage took %d blocks, not a ~0.5 s glide\n", what, in_at); return 1; }
    return 0;
}

/* Static room_eq is room correction at ONE point. The audio thread bypasses it while the rendered
 * listener is more than 0.25 m from that point (or an extra listener is set) and re-engages it under
 * 0.15 m, each after 0.5 s continuously, gliding both ways. Nothing refuses the layout up front. */
static int run_room_eq_guard(void) {
    const char* LP = "bwa_smoke_rq_plain.json", *LC = "bwa_smoke_rq_cuts.json", *LT = "bwa_smoke_rq_point.json",
              * LR = "bwa_smoke_rq_eqroom.json", *LS = "bwa_smoke_rq_eqspk.json";
    int rc = 1;
    if (!write_rq_layout(LP, RQL_PLAIN) || !write_rq_layout(LC, RQL_CUTS) || !write_rq_layout(LT, RQL_POINT) ||
        !write_rq_layout(LR, RQL_EQ_ROOM) || !write_rq_layout(LS, RQL_EQ_SPK)) {
        fprintf(stderr, "FAIL[room_eq]: cannot write layouts\n"); goto done;
    }

    /* (1) walk in, then sit: bypassed on the 94th far block (93 is not enough), engaged again on the
     * 94th seated block, gliding both ways; the count counts one trip and restarts with the engine,
     * while the state itself survives the restart */
    {
        RqRun* cut = &rq_r[0], *plain = &rq_r[1];
        if (rq_run(LC, BWA_PROFILE_CAVE, RQS_WALKIN, 500, cut) || rq_run(LP, BWA_PROFILE_CAVE, RQS_WALKIN, 500, plain)) goto done;
        if (rq_expect("walk-in", cut, 500, RQ_FLIP, 200 + RQ_FLIP)) goto done;
        if (rq_check_glide("walk-in (cave)", cut, plain, 500, RQ_FLIP, 200 + RQ_FLIP)) goto done;
        if (!(rq_ratio_db(cut, plain, 499) < -11.0)) { fprintf(stderr, "FAIL[room_eq]: seated again, the cut did not come back\n"); goto done; }
        /* a glide is a coefficient ramp, so it can never put a sample step past the uncut signal's */
        double sc = 0, sp = 0;
        for (int b = RQ_FLIP; b < 500; ++b) { if (cut->step[b] > sc) sc = cut->step[b]; if (plain->step[b] > sp) sp = plain->step[b]; }
        if (!(sc <= 1.02 * sp)) { fprintf(stderr, "FAIL[room_eq]: a sample step in the glides (%.4f against %.4f uncut)\n", sc, sp); goto done; }
        if (cut->count != 1) { fprintf(stderr, "FAIL[room_eq]: walk-in counted %llu bypasses\n", (unsigned long long)cut->count); goto done; }
        if (plain->count != 0 || plain->byp[150]) { fprintf(stderr, "FAIL[room_eq]: a layout without cuts reports a bypass\n"); goto done; }
    }
    /* (2) a single glitch frame (the origin, 1.2 m off) and a 93-block excursion change nothing; the
     * next excursion, 94 blocks, does. The run ends bypassed, which the restart then keeps. */
    {
        RqRun* r = &rq_r[2];
        if (rq_run(LC, BWA_PROFILE_CAVE, RQS_GLITCH, 420, r)) goto done;
        if (rq_expect("glitch", r, 420, 300 + RQ_FLIP, -1)) goto done;
        if (r->byp_restart != 1 || r->count_restart != 0 || r->count != 1) {
            fprintf(stderr, "FAIL[room_eq]: restart: state %u (want 1), count %llu before / %llu after (want 1 / 0)\n",
                    r->byp_restart, (unsigned long long)r->count, (unsigned long long)r->count_restart); goto done; }
    }
    /* (2b) "continuously" means within one run: a stop + start at block 60 restarts the hold, so the
     * far pose flips 93 blocks after the restart, not 93 after the run began */
    if (rq_run(LC, BWA_PROFILE_CAVE, RQS_RESTART, 170, &rq_r[14]) ||
        rq_expect("hold across a restart", &rq_r[14], 170, 60 + RQ_FLIP, -1)) goto done;
    /* (3) refused poses (NaN, past BWA_MAX_COORD, a far position with a NaN quaternion) never reach
     * the renderer, so they move nothing */
    if (rq_run(LC, BWA_PROFILE_CAVE, RQS_REFUSED, 200, &rq_r[3]) || rq_expect("refused poses", &rq_r[3], 200, -1, -1)) goto done;
    /* (4) several poses before one commit: only the committed (last) one is judged */
    if (rq_run(LC, BWA_PROFILE_CAVE, RQS_MULTI, 260, &rq_r[4]) || rq_expect("two poses per commit", &rq_r[4], 260, 150 + RQ_FLIP, -1)) goto done;
    /* (5) an extra listener bypasses the cuts with the primary on the seat; clearing it re-engages */
    if (rq_run(LC, BWA_PROFILE_CAVE, RQS_EXTRA, 320, &rq_r[5]) || rq_expect("extra listener", &rq_r[5], 320, 20 + RQ_FLIP, 200 + RQ_FLIP)) goto done;
    /* (6) a recorded measurement point overrides the listening point: the seat is 1 m off it, the far
     * pose is on it */
    if (rq_run(LT, BWA_PROFILE_CAVE, RQS_STAY, 120, &rq_r[6]) || rq_expect("room_eq_point_m, at the seat", &rq_r[6], 120, RQ_FLIP, -1)) goto done;
    if (rq_run(LT, BWA_PROFILE_CAVE, RQS_FAR,  120, &rq_r[7]) || rq_expect("room_eq_point_m, at the point", &rq_r[7], 120, -1, -1)) goto done;
    /* (7) the sim profiles run the align stage, so the bypass reaches what they render too */
    {
        static const struct { bwa_profile p; const char* name; } sims[2] = {
            { BWA_PROFILE_CAVE_SIM, "walk-in (cave_sim)" }, { BWA_PROFILE_CAVE_BOTH, "walk-in (cave_both)" } };
        for (int i = 0; i < 2; ++i) {
            RqRun* cut = &rq_r[8], *plain = &rq_r[9];
            if (rq_run(LC, sims[i].p, RQS_WALKIN, 400, cut) || rq_run(LP, sims[i].p, RQS_WALKIN, 400, plain)) goto done;
            if (rq_expect(sims[i].name, cut, 400, RQ_FLIP, 200 + RQ_FLIP)) goto done;
            if (rq_check_glide(sims[i].name, cut, plain, 400, RQ_FLIP, 200 + RQ_FLIP)) goto done;
        }
    }
    /* (8) BINAURAL never applies room_eq (no align stage), so nothing is ever reported bypassed */
    if (rq_run(LC, BWA_PROFILE_BINAURAL, RQS_WALKIN, 150, &rq_r[10]) || rq_expect("binaural", &rq_r[10], 150, -1, -1)) goto done;
    if (rq_r[10].count != 0) { fprintf(stderr, "FAIL[room_eq]: binaural counted a bypass\n"); goto done; }
    /* (9) eq_room_measured: set for a room-tagged eq filter where the align stage runs, and only there */
    {
        if (rq_run(LR, BWA_PROFILE_CAVE,     RQS_STAY, 2, &rq_r[11]) || rq_run(LS, BWA_PROFILE_CAVE, RQS_STAY, 2, &rq_r[12]) ||
            rq_run(LR, BWA_PROFILE_BINAURAL, RQS_STAY, 2, &rq_r[13])) goto done;
        if (rq_r[11].eq_room != 1 || rq_r[12].eq_room != 0 || rq_r[13].eq_room != 0 || rq_r[0].eq_room != 0) {
            fprintf(stderr, "FAIL[room_eq]: eq_room_measured room/speaker/binaural/none = %u/%u/%u/%u, want 1/0/0/0\n",
                    rq_r[11].eq_room, rq_r[12].eq_room, rq_r[13].eq_room, rq_r[0].eq_room); goto done; }
    }
    rc = 0;
done:
    remove(LP); remove(LC); remove(LT); remove(LR); remove(LS);
    return rc;
}

/* the push-API kind guards, at the ABI: pushing to a live NON-push source must accept nothing AND
 * report (a bare 0 reads exactly like ring backpressure), a real push must work, and a pending play
 * must read as playing before the first rendered block (the poll-then-destroy window). */
/* the strict-layout guard: an EXPLICIT layout_path that fails to load must leave bwa_create
 * usable (fallback grid, reason in bwa_last_error, readable immediately) but refuse bwa_start
 * with BWA_ERR_LAYOUT — a named layout must never silently run as the 26-grid default. Also
 * covers the zero-default resolution (sample_rate/block_size 0 -> 48000/256). */
static int run_layout_strict(void) {
    bwa_desc cfg = {
        .profile     = BWA_PROFILE_CAVE,
        .layout_path = "bwa_smoke_no_such_layout.json",   /* deliberately nonexistent */
        .sink        = BWA_SINK_NULL,                     /* rate/block 0: resolve to defaults */
    };
    bwa_engine* e = bwa_create(&cfg);
    if (!e) { fprintf(stderr, "FAIL[layout]: create must survive a failed layout load\n"); return 1; }
    if (!bwa_last_error(e)) {
        fprintf(stderr, "FAIL[layout]: failed layout load must be readable after create\n");
        bwa_destroy(e); return 1;
    }
    if (bwa_get_sample_rate(e) != 48000 || bwa_get_block_size(e) != 256) {
        fprintf(stderr, "FAIL[layout]: zero desc fields must resolve to 48000/256\n");
        bwa_destroy(e); return 1;
    }
    if (bwa_get_channel_count(e) != BWA_DEFAULT_GRID) {   /* the engine sits on the fallback grid... */
        fprintf(stderr, "FAIL[layout]: fallback channel count is not 26\n");
        bwa_destroy(e); return 1;
    }
    for (int i = 0; i < 2; ++i) {           /* ...but must refuse to start, repeatably */
        if (bwa_start(e) != BWA_ERR_LAYOUT || !bwa_last_error(e)) {
            fprintf(stderr, "FAIL[layout]: start #%d must fail BWA_ERR_LAYOUT with a reason\n", i + 1);
            bwa_destroy(e); return 1;
        }
    }
    bwa_destroy(e);
    return 0;
}

static int run_push_guard(void) {
    bwa_desc cfg = {
        .profile     = BWA_PROFILE_CAVE,
        .sample_rate = 48000,
        .block_size  = 256,
        .sink        = BWA_SINK_NULL,          /* hermetic: no real device */
    };
    int rc = 1;
    float blk[64] = {0};
    bwa_engine* e = bwa_create(&cfg);
    if (!e) { fprintf(stderr, "FAIL[push]: bwa_create returned NULL\n"); return 1; }
    if (bwa_start(e) != 0) { fprintf(stderr, "FAIL[push]: bwa_start: %s\n", bwa_last_error(e)); goto done; }
    {
        bwa_source plain = bwa_source_create(e);
        bwa_source push  = bwa_source_create_push(e);
        if (!plain || !push) { fprintf(stderr, "FAIL[push]: source create\n"); goto done; }
        if (!bwa_source_is_playing(e, push)) { fprintf(stderr, "FAIL[push]: pending play must read as playing\n"); goto done; }
        if (bwa_source_push(e, plain, blk, 64) != 0 || !bwa_last_error(e)) {
            fprintf(stderr, "FAIL[push]: push on a non-push source must accept nothing AND set bwa_last_error\n"); goto done;
        }
        if (bwa_source_push_space(e, plain) != 0) { fprintf(stderr, "FAIL[push]: push_space on a non-push source\n"); goto done; }
        if (bwa_source_push(e, push, blk, 64) != 64) { fprintf(stderr, "FAIL[push]: push source refused frames\n"); goto done; }
        bwa_source_destroy(e, push);
        bwa_source_destroy(e, plain);
    }
    bwa_stop(e);
    rc = 0;
done:
    bwa_destroy(e);
    remove("bwa_ergo_tone.wav");
    return rc;
}

/* binaural laterality through the REAL dll, end to end: bwa_create's own construction (layout,
 * monitor at the sink block size), render_binaural on the sink thread, whichever monitor the build
 * carries (steam HRTF or simple-pan — same convention either way). The null sink's test tap
 * observes the device-bound stereo the sink otherwise discards. The room frame is RH, +y up,
 * +z ahead: the identity listener's RIGHT ear is at -x (bw_audio.h BWA_ROOM_RIGHT), so a source
 * at (-1.5, 1.5, 0) must reach device channel 1 (R) — and channel 0 (L) after a 180-degree turn. */
/* Declared here rather than through sink.h, so this test stays a PUBLIC-ABI consumer; the hook
 * itself is internal (sink.h). Off Windows it needs no import decoration, only the definition's
 * default visibility. */
#if defined(_WIN32)
__declspec(dllimport)
#endif
extern void (*bwa_null_sink_tap)(const float* bus, unsigned channels, unsigned block_size);
static double tap_sum[2];
static void stereo_tap(const float* bus, unsigned channels, unsigned n) {
    if (channels != 2) return;
    for (unsigned i = 0; i < n; ++i) { tap_sum[0] += fabs(bus[i]); tap_sum[1] += fabs(bus[n + i]); }
}
/* the PUBLIC capture path (bwa_set_output_capture) — fires per block in render_binaural with the same
 * final device-bound stereo, planar. Same accumulation as the tap; asserted to carry the laterality. */
static double cap_sum[2];
static void capture_probe(void* user, const float* planar, uint32_t channels, uint32_t n) {
    (void)user;
    if (channels != 2) return;
    for (uint32_t i = 0; i < n; ++i) { cap_sum[0] += fabs(planar[i]); cap_sum[1] += fabs(planar[n + i]); }
}
/* Runs for BOTH headphone profiles: BINAURAL exercises the direct per-source render (the SH
 * encode + the cardioid fallback decode, or the phonon decode with the SDK), CAVE_SIM the
 * virtual-speaker audition. Same physics, same assertions. */
static int run_binaural_laterality(bwa_profile profile, const char* name) {
    bwa_desc cfg = {
        .profile     = profile,
        .sample_rate = 48000,
        .block_size  = 256,
        .sink        = BWA_SINK_NULL,
    };
    int rc = 1;
    bwa_engine* e = bwa_create(&cfg);
    if (!e) { fprintf(stderr, "FAIL[lat:%s]: bwa_create returned NULL\n", name); return 1; }
    {
        bwa_source s = bwa_source_create_push(e);
        if (!s) { fprintf(stderr, "FAIL[lat]: create_stream: %s\n", bwa_last_error(e)); goto done; }
        /* a TONE, never DC: the HRTF's per-ear DC gains are laterally opposite its audible ILD, so a
         * DC-driven laterality check passes exactly when the image is MIRRORED (steam_decode.c 2b) */
        float blk[4096];
        for (int k = 0; k < 16; ++k) {
            for (int i = 0; i < 4096; ++i)
                blk[i] = 0.25f * sinf(6.2831853f * 660.0f * (float)(k * 4096 + i) / 48000.0f);
            bwa_source_push(e, s, blk, 4096);                            /* ~1.4 s of signal */
        }
        bwa_source_set_pos(e, s, -1.5f, 1.5f, 0.0f);        /* the identity listener's RIGHT (-x) */
        bwa_set_listener_pose(e, 0.f, 1.5f, 0.f, 0.f, 0.f, 0.f, 1.f);
        bwa_commit(e);
        bwa_null_sink_tap = stereo_tap;
        bwa_set_output_capture(e, capture_probe, NULL);     /* the public capture path, alongside the test tap */
        tap_sum[0] = tap_sum[1] = 0.0;
        cap_sum[0] = cap_sum[1] = 0.0;
        if (bwa_start(e) != 0) { fprintf(stderr, "FAIL[lat]: bwa_start: %s\n", bwa_last_error(e)); goto done; }
        char backend[96];
        snprintf(backend, sizeof backend, "%s", bwa_get_audio_backend(e));   /* read while the sink is open */
        os_sleep_ms(400);
        bwa_stop(e);                                        /* sink thread joined: tap_sum is safe to read */
        printf("smoke[lat] %s: -x ident L=%.3g R=%.3g\n", backend, tap_sum[0], tap_sum[1]);
        if (!(tap_sum[1] > tap_sum[0] * 1.1)) {
            fprintf(stderr, "FAIL[lat]: a -x source must reach the RIGHT device channel at identity\n"); goto done;
        }
        printf("smoke[cap] bwa_set_output_capture: L=%.3g R=%.3g\n", cap_sum[0], cap_sum[1]);
        if (!(cap_sum[0] > 0.0) || !(cap_sum[1] > cap_sum[0] * 1.1)) {   /* fired + carried the final stereo */
            fprintf(stderr, "FAIL[cap]: bwa_set_output_capture must deliver the final binaural output (right-biased for a -x source)\n"); goto done;
        }
        bwa_set_listener_pose(e, 0.f, 1.5f, 0.f, 0.f, 1.f, 0.f, 0.f);   /* yaw 180: -x is now the LEFT */
        bwa_commit(e);
        tap_sum[0] = tap_sum[1] = 0.0;
        if (bwa_start(e) != 0) { fprintf(stderr, "FAIL[lat]: restart: %s\n", bwa_last_error(e)); goto done; }
        os_sleep_ms(400);
        bwa_stop(e);
        printf("smoke[lat] yaw180: L=%.3g R=%.3g\n", tap_sum[0], tap_sum[1]);
        if (!(tap_sum[0] > tap_sum[1] * 1.1)) {
            fprintf(stderr, "FAIL[lat]: after a 180-degree turn the -x source must reach the LEFT channel\n"); goto done;
        }
    }
    rc = 0;
done:
    bwa_null_sink_tap = NULL;
    bwa_destroy(e);
    return rc;
}

/* headphone correction EQ (bwa_load_headphone_eq): parse an AutoEq fixture and verify the
 * correction actually shapes the headphone stereo — a deep PK notch at the tone frequency plus
 * the preamp must drop the output by roughly their combined gain (~ -24 dB); the ramped A/B
 * restores the dry level; a garbage file fails loudly and KEEPS the working EQ. The MANUAL sink
 * makes the pump deterministic (and single-threaded, so no ack waits). */
static uint64_t hp_phase;
static void hp_topup(bwa_engine* eng, bwa_source s) {   /* keep the push ring fed, phase-continuous
                                                         * (660 Hz is integer-periodic in 48000) */
    float b[1024];
    while (bwa_source_push_space(eng, s) >= 1024) {
        for (int i = 0; i < 1024; ++i)
            b[i] = 0.25f * sinf(6.2831853f * 660.0f * (float)((hp_phase + (uint64_t)i) % 48000u) / 48000.0f);
        hp_phase += 1024;
        if (bwa_source_push(eng, s, b, 1024) == 0) break;
    }
}
static double hp_blocks(bwa_engine* eng, bwa_source s, int nblocks) {   /* pump + sum |stereo| */
    double sum = 0;
    for (int b = 0; b < nblocks; ++b) {
        hp_topup(eng, s);
        uint32_t ch = 0, nf = 0;
        const float* p = bwa_render_block(eng, &ch, &nf);
        if (!p || ch != 2) return -1.0;
        for (uint32_t i = 0; i < 2 * nf; ++i) sum += fabs(p[i]);
    }
    return sum;
}
static int run_headphone_eq(void) {
    const char* EQF = "bwa_hpeq_test.txt";
    const char* BAD = "bwa_hpeq_bad.txt";
    { FILE* f = fopen(EQF, "wb");
      if (!f) { fprintf(stderr, "FAIL[hpeq]: fixture write\n"); return 1; }
      fputs("Preamp: -6.0 dB\nFilter 1: ON PK Fc 660 Hz Gain -18.0 dB Q 4.00\n", f);
      fclose(f); }
    { FILE* f = fopen(BAD, "wb"); if (f) { fputs("not an eq file\n", f); fclose(f); } }

    bwa_desc cfg = { .profile = BWA_PROFILE_CAVE_SIM, .sample_rate = 48000, .block_size = 256,
                     .sink = BWA_SINK_MANUAL };
    int rc = 1;
    bwa_engine* eng = bwa_create(&cfg);
    if (!eng) { fprintf(stderr, "FAIL[hpeq]: bwa_create\n"); return 1; }
    {
        bwa_source s = bwa_source_create_push(eng);
        if (!s) { fprintf(stderr, "FAIL[hpeq]: push source: %s\n", bwa_last_error(eng)); goto done; }
        hp_phase = 0;
        bwa_source_set_pos(eng, s, -1.5f, 1.5f, 0.0f);
        bwa_set_listener_pose(eng, 0.f, 1.5f, 0.f, 0.f, 0.f, 0.f, 1.f);
        bwa_commit(eng);
        if (bwa_start(eng) != BWA_OK) { fprintf(stderr, "FAIL[hpeq]: start: %s\n", bwa_last_error(eng)); goto done; }
        hp_blocks(eng, s, 4);                              /* voice ramp-in */
        double e_dry = hp_blocks(eng, s, 8);
        if (e_dry <= 0) { fprintf(stderr, "FAIL[hpeq]: no baseline output\n"); goto done; }

        if (bwa_load_headphone_eq(eng, EQF) != BWA_OK) {
            fprintf(stderr, "FAIL[hpeq]: load: %s\n", bwa_last_error(eng)); goto done; }
        hp_blocks(eng, s, 3);                              /* adopt + the one-block ramp-in + settle */
        double e_eq = hp_blocks(eng, s, 8);
        double ratio = e_eq / e_dry;                       /* -6 dB preamp x -18 dB notch ~ -24 dB */
        printf("smoke[hpeq] dry=%.4g eq=%.4g ratio=%.4f\n", e_dry, e_eq, ratio);
        if (!(ratio > 0.01 && ratio < 0.20)) {
            fprintf(stderr, "FAIL[hpeq]: corrected/dry ratio %.4f outside the ~-24 dB bounds\n", ratio); goto done; }

        bwa_set_headphone_eq(eng, false);                  /* the ramped A/B back to dry */
        hp_blocks(eng, s, 3);
        double e_off = hp_blocks(eng, s, 8);
        if (!(e_off > 0.8 * e_dry && e_off < 1.2 * e_dry)) {
            fprintf(stderr, "FAIL[hpeq]: disable did not restore the dry level (%.4g vs %.4g)\n", e_off, e_dry); goto done; }

        if (bwa_load_headphone_eq(eng, BAD) != BWA_ERR_CONFIG || !bwa_last_error(eng)) {
            fprintf(stderr, "FAIL[hpeq]: a garbage file must fail with BWA_ERR_CONFIG + a reason\n"); goto done; }
        bwa_set_headphone_eq(eng, true);                   /* the failed load kept the working EQ */
        hp_blocks(eng, s, 3);
        double e_back = hp_blocks(eng, s, 8);
        if (!(e_back < 0.2 * e_dry)) {
            fprintf(stderr, "FAIL[hpeq]: the previous EQ must survive a failed load\n"); goto done; }
    }
    printf("smoke[hpeq] load/correct/A-B/keep-on-failure OK\n");
    rc = 0;
done:
    bwa_destroy(eng);
    remove(EQF); remove(BAD);
    return rc;
}

/* the material table's fill / release / reuse contract: define fills the 64-slot table, release frees a
 * slot, and the NEXT define reuses that exact slot instead of overflowing — the churn escape hatch. */
static int run_material_release(void) {
    bwa_desc cfg; memset(&cfg, 0, sizeof cfg);
    cfg.profile = BWA_PROFILE_CAVE; cfg.sample_rate = 48000; cfg.block_size = 256; cfg.sink = BWA_SINK_NULL;
    bwa_engine* e = bwa_create(&cfg);
    if (!e) { fprintf(stderr, "FAIL[mat]: bwa_create\n"); return 1; }
    int rc = 1;
    const float a[3] = { 0.1f, 0.1f, 0.1f }, t[3] = { 0.05f, 0.05f, 0.05f };

    bwa_material tok[128]; int n = 0;
    for (int i = 0; i < 128; ++i) { bwa_material m = bwa_material_define(e, a, 0.5f, t); if (m == 0) break; tok[n++] = m; }
    /* slot 0 is the reserved default, so a 64-slot table mints 63 custom tokens, then it's full */
    if (n != 63)                                  { fprintf(stderr, "FAIL[mat]: expected 63 tokens, got %d\n", n); goto done; }
    if (bwa_material_define(e, a, 0.5f, t) != 0)  { fprintf(stderr, "FAIL[mat]: full table should return 0\n"); goto done; }

    bwa_material freed = tok[20];
    bwa_material_release(e, freed);
    bwa_material reused = bwa_material_define(e, a, 0.5f, t);   /* must reuse the freed slot, not overflow */
    if (reused != freed)                          { fprintf(stderr, "FAIL[mat]: reuse gave %u, expected the freed %u\n", reused, freed); goto done; }

    bwa_material_release(e, 0);                    /* refused: token 0 is the default */
    if (bwa_last_error(e) == NULL)                { fprintf(stderr, "FAIL[mat]: releasing token 0 must set an error\n"); goto done; }

    printf("smoke[mat] 63 tokens, release+reuse hit slot %u, token-0 release refused\n", freed);
    rc = 0;
done:
    bwa_destroy(e);
    return rc;
}

/* bwa_bed_gains_batch (the public offline bed evaluation, no engine handle): drives the REAL
 * AllRAD/EPAD builds over a caller layout. A cube layout's gains for an upward plane wave must
 * carry energy and favor the upper speakers; a clustered (hull-degenerate) layout must still
 * decode finitely via the sampling fallback rather than fail. */
static int run_bed_batch(void) {
    float pos[8 * 3]; int k = 0;
    for (int ix = -1; ix <= 1; ix += 2)               /* a 2 m cube of speakers about (0, 1.4, 0) */
        for (int iy = -1; iy <= 1; iy += 2)
            for (int iz = -1; iz <= 1; iz += 2) {
                pos[k*3] = (float)ix; pos[k*3+1] = 1.4f + (float)iy; pos[k*3+2] = (float)iz; ++k;
            }
    float g[8];
    const float up[3] = { 0.f, 1.f, 0.f };            /* room axes: straight up */
    if (bwa_bed_gains_batch(BWA_DECODE_ALLRAD, false, pos, 8, up, 1, g) != 1u) {
        fprintf(stderr, "FAIL[bed]: AllRAD batch did not return ndir\n"); return 1; }
    float e = 0.f, e_up = 0.f; int fin = 1;
    for (int s = 0; s < 8; ++s) {
        fin &= isfinite(g[s]) ? 1 : 0;
        e += g[s] * g[s];
        if (pos[s*3+1] > 1.4f) e_up += g[s] * g[s];
    }
    if (!fin || e <= 1e-6f) { fprintf(stderr, "FAIL[bed]: AllRAD gains empty or non-finite\n"); return 1; }
    if (e_up <= 0.5f * e)   { fprintf(stderr, "FAIL[bed]: an upward wave must favor the upper speakers\n"); return 1; }
    if (bwa_bed_gains_batch(BWA_DECODE_EPAD, true, pos, 8, up, 1, g) != 1u) {
        fprintf(stderr, "FAIL[bed]: EPAD + max-rE batch did not return ndir\n"); return 1; }
    e = 0.f; for (int s = 0; s < 8; ++s) e += g[s] * g[s];
    if (e <= 1e-6f) { fprintf(stderr, "FAIL[bed]: EPAD + max-rE gains carry no energy\n"); return 1; }
    float clus[4 * 3];                                /* all ~one direction: defeats the hull */
    for (int s = 0; s < 4; ++s) {
        clus[s*3] = 2.f; clus[s*3+1] = 1.4f + 0.01f * (float)s; clus[s*3+2] = 0.01f * (float)s;
    }
    if (bwa_bed_gains_batch(BWA_DECODE_ALLRAD, false, clus, 4, up, 1, g) != 1u) {
        fprintf(stderr, "FAIL[bed]: degenerate layout must fall back, not fail\n"); return 1; }
    e = 0.f; fin = 1;
    for (int s = 0; s < 4; ++s) { fin &= isfinite(g[s]) ? 1 : 0; e += g[s] * g[s]; }
    if (!fin || e <= 1e-9f) { fprintf(stderr, "FAIL[bed]: fallback gains empty or non-finite\n"); return 1; }
    printf("smoke[bed] AllRAD/EPAD/max-rE batch + degenerate fallback OK\n");
    return 0;
}


/* bwa_bed_gains_layout + BWA_DECODE_LAYOUT (the imported bed_decode): the file-based grading
 * reads the imported matrix (band 0 = HF, 1 = LF) and refuses each bad argument with a reason; an
 * engine asked for LAYOUT on a layout without the block creates but will not start, and starts with
 * it. The imported decoder carries only W (ACN 0) and Z (ACN 2), so a wave from straight up (ambi z:
 * SN3D Y = 1 at ACN 0, 2, 6, 12) has closed-form gains: HF W + Z, LF W. */
static int write_cube_layout(const char* path, int with_bed) {
    FILE* f = fopen(path, "wb");
    if (!f) return 0;
    fprintf(f, "{ \"speakers\": [\n");
    int k = 0;
    for (int ix = -1; ix <= 1; ix += 2)
        for (int iy = -1; iy <= 1; iy += 2)
            for (int iz = -1; iz <= 1; iz += 2, ++k)
                fprintf(f, "  {\"index\":%d,\"position\":[%d,%g,%d]}%s\n", k, ix, 1.4 + iy, iz, k < 7 ? "," : "");
    fprintf(f, "]");
    if (with_bed == 2) {
        fprintf(f, ", \"bed_decode\": { \"source\": \"smoke\", \"decoders\": [] }");   /* malformed: 0 decoders */
    } else if (with_bed) {
        fprintf(f, ", \"bed_decode\": { \"source\": \"smoke\", \"decoders\": [ { \"channels\": \"full1\", \"xover_hz\": 400");
        for (int band = 0; band < 2; ++band) {
            fprintf(f, ", \"%s\": [", band ? "lf" : "hf");
            k = 0;
            for (int ix = -1; ix <= 1; ix += 2)
                for (int iy = -1; iy <= 1; iy += 2)
                    for (int iz = -1; iz <= 1; iz += 2, ++k) {
                        fprintf(f, "%s{\"index\":%d,\"gains\":[%g,0,%g", k ? "," : "", k,
                                band ? 0.3 : 0.1, band ? 0.0 : 0.2 * iy);
                        for (int c = 3; c < 16; ++c) fprintf(f, ",0");
                        fprintf(f, "]}");
                    }
            fprintf(f, "]");
        }
        fprintf(f, " } ] }");
    }
    fprintf(f, " }\n");
    fclose(f);
    return 1;
}
/* A 16-bit PCM wav of `nch` channels, W (channel 0) a 440 Hz tone and the rest silent: enough for a
 * bed whose ORDER is what the test is about. */
static int write_bed_wav(const char* path, uint32_t nch, uint32_t frames) {
    FILE* f = fopen(path, "wb");
    if (!f) return 0;
    const uint32_t rate = 48000u, data = frames * 2u * nch;
    uint32_t u; uint16_t w;
    fwrite("RIFF", 1, 4, f); u = 36u + data; fwrite(&u, 4, 1, f);
    fwrite("WAVEfmt ", 1, 8, f);
    u = 16;              fwrite(&u, 4, 1, f);
    w = 1;               fwrite(&w, 2, 1, f);      /* PCM */
    w = (uint16_t)nch;   fwrite(&w, 2, 1, f);
    u = rate;            fwrite(&u, 4, 1, f);
    u = rate * 2u * nch; fwrite(&u, 4, 1, f);
    w = (uint16_t)(2u * nch); fwrite(&w, 2, 1, f);
    w = 16;              fwrite(&w, 2, 1, f);
    fwrite("data", 1, 4, f); fwrite(&data, 4, 1, f);
    for (uint32_t i = 0; i < frames; ++i)
        for (uint32_t c = 0; c < nch; ++c) {
            int16_t v = c ? 0 : (int16_t)(6000.0 * sin(6.2831853 * 440.0 * (double)i / (double)rate));
            fwrite(&v, 2, 1, f);
        }
    fclose(f);
    return 1;
}
static int run_bed_layout(void) {
    const char* LB = "smoke_bed_layout.json", *LN = "smoke_nobed_layout.json";
    if (!write_cube_layout(LB, 1) || !write_cube_layout(LN, 0)) { fprintf(stderr, "FAIL[bedL]: write layouts\n"); return 1; }
    int rc = 1;
    char err[256];
    float g[8];
    const float up[3] = { 0.f, 1.f, 0.f };
    do {
        if (bwa_bed_gains_layout(LB, BWA_DECODE_LAYOUT, NULL, false, 0, NULL, 0, NULL, 0, err, sizeof err) != 8u) {
            fprintf(stderr, "FAIL[bedL]: size query did not return the speaker count: %s\n", err); break; }
        if (bwa_bed_gains_layout(LB, BWA_DECODE_LAYOUT, "full1", true, 0, up, 1, g, 8, err, sizeof err) != 8u) {
            fprintf(stderr, "FAIL[bedL]: HF grading failed: %s\n", err); break; }
        int okh = 1;
        for (int s = 0; s < 8; ++s) {                 /* index s: iy = -1 for s&2 == 0 (the loop order) */
            const float want = 0.1f + 0.2f * ((s & 2) ? 1.f : -1.f);   /* max_re true: NO effect on an import */
            if (fabsf(g[s] - want) > 1e-5f) okh = 0;
        }
        if (!okh) { fprintf(stderr, "FAIL[bedL]: HF gains are not W + Z of the imported rows\n"); break; }
        if (bwa_bed_gains_layout(LB, BWA_DECODE_LAYOUT, NULL, false, 1, up, 1, g, 8, err, sizeof err) != 8u ||
            fabsf(g[0] - 0.3f) > 1e-5f || fabsf(g[7] - 0.3f) > 1e-5f) {
            fprintf(stderr, "FAIL[bedL]: band 1 did not read the LF matrix\n"); break; }
        if (bwa_bed_gains_layout(LB, BWA_DECODE_ALLRAD, "3H1V", true, 0, up, 1, g, 8, err, sizeof err) != 8u) {
            fprintf(stderr, "FAIL[bedL]: the built-in grading of a mixed set failed: %s\n", err); break; }
        /* refusals, each with a reason */
        struct { const char* path; bwa_bed_decoder d; const char* ch; uint32_t band; const float* dirs;
                 uint32_t ndir; uint32_t cap; const char* why; } bad[] = {
            { NULL, BWA_DECODE_ALLRAD, NULL, 0, up, 1, 8, "NULL layout_path" },
            { LB, BWA_DECODE_ALLRAD, NULL, 2, up, 1, 8, "band" },
            { LB, BWA_DECODE_ALLRAD, "4H", 0, up, 1, 8, "channels" },
            { LB, BWA_DECODE_ALLRAD, "full", 0, up, 1, 8, "channels" },      /* a full set names its order */
            { LB, BWA_DECODE_ALLRAD, NULL, 0, NULL, 1, 8, "dirs" },
            { LB, BWA_DECODE_ALLRAD, NULL, 0, up, 0, 8, "dirs" },
            { LB, BWA_DECODE_ALLRAD, NULL, 0, up, 1, 7, "too small" },
            { LN, BWA_DECODE_LAYOUT, NULL, 0, up, 1, 8, "no bed_decode" },
            { "smoke_no_such_layout.json", BWA_DECODE_ALLRAD, NULL, 0, up, 1, 8, "layout" },
        };
        int okb = 1;
        for (size_t i = 0; i < sizeof bad / sizeof bad[0]; ++i) {
            err[0] = 0;
            if (bwa_bed_gains_layout(bad[i].path, bad[i].d, bad[i].ch, false, bad[i].band, bad[i].dirs, bad[i].ndir,
                                     g, bad[i].cap, err, sizeof err) != 0 || !strstr(err, bad[i].why)) {
                fprintf(stderr, "FAIL[bedL]: bad case %u not refused with '%s' (err: %s)\n", (unsigned)i, bad[i].why, err);
                okb = 0;
            }
        }
        if (!okb) break;
        /* the SIZE QUERY (out = NULL) refuses what the full call refuses, with the same reason: it
         * used to return N for LAYOUT on a file with no bed_decode, where the header promises 0 */
        struct { const char* path; bwa_bed_decoder d; const char* ch; uint32_t band; const char* why; } badq[] = {
            { LN, BWA_DECODE_LAYOUT, NULL, 0, "no bed_decode" },
            { LB, BWA_DECODE_ALLRAD, "4H", 0, "channels" },
            { LB, BWA_DECODE_ALLRAD, NULL, 2, "band" },
            { "smoke_no_such_layout.json", BWA_DECODE_ALLRAD, NULL, 0, "layout" },
        };
        for (size_t i = 0; i < sizeof badq / sizeof badq[0]; ++i) {
            err[0] = 0;
            if (bwa_bed_gains_layout(badq[i].path, badq[i].d, badq[i].ch, false, badq[i].band, NULL, 0, NULL, 0,
                                     err, sizeof err) != 0 || !strstr(err, badq[i].why)) {
                fprintf(stderr, "FAIL[bedL]: size query %u not refused with '%s' (err: %s)\n", (unsigned)i, badq[i].why, err);
                okb = 0;
            }
        }
        if (!okb) break;
        if (bwa_bed_gains_layout(LN, BWA_DECODE_ALLRAD, NULL, false, 0, NULL, 0, NULL, 0, err, sizeof err) != 8u) {
            fprintf(stderr, "FAIL[bedL]: a built-in decoder's size query on a file with no bed_decode must return N: %s\n", err);
            break; }
        if (bwa_bed_gains_layout(NULL, BWA_DECODE_ALLRAD, NULL, false, 0, up, 1, g, 8, NULL, 0) != 0) {
            fprintf(stderr, "FAIL[bedL]: a NULL err buffer must still refuse\n"); break; }
        if (bwa_bed_gains_batch(BWA_DECODE_LAYOUT, false, (const float*)g, 1, up, 1, g) != 0) {
            fprintf(stderr, "FAIL[bedL]: the positions batch must refuse BWA_DECODE_LAYOUT\n"); break; }

        /* bwa_bed_decode_matrix: the imported rows come back as written, and a built-in decode's
         * matrix reproduces bwa_bed_gains_layout. full1 keeps the encode closed-form (SN3D order 1
         * in the AmbiX frame is [1, room x, room y, room z]), which pins the documented frame too. */
        float M[8 * 16];
        if (bwa_bed_decode_matrix(LB, BWA_DECODE_LAYOUT, NULL, false, 0, NULL, 0, err, sizeof err) != 8u) {
            fprintf(stderr, "FAIL[bedM]: size query did not return the speaker count: %s\n", err); break; }
        if (bwa_bed_decode_matrix(LB, BWA_DECODE_LAYOUT, "full1", false, 0, M, 8 * 16, err, sizeof err) != 8u) {
            fprintf(stderr, "FAIL[bedM]: imported readback failed: %s\n", err); break; }
        int okm = 1;
        for (int s = 0; s < 8; ++s)
            for (int k = 0; k < 16; ++k) {
                const float want = k == 0 ? 0.1f : k == 2 ? 0.2f * ((s & 2) ? 1.f : -1.f) : 0.f;
                if (fabsf(M[s * 16 + k] - want) > 1e-6f) okm = 0;
            }
        if (!okm) { fprintf(stderr, "FAIL[bedM]: imported matrix is not the file's HF rows\n"); break; }
        if (bwa_bed_decode_matrix(LB, BWA_DECODE_ALLRAD, "full1", true, 0, M, 8 * 16, err, sizeof err) != 8u) {
            fprintf(stderr, "FAIL[bedM]: AllRAD readback failed: %s\n", err); break; }
        const float probe[3][3] = { { 0.f, 1.f, 0.f }, { 0.6f, 0.f, 0.8f }, { -0.48f, 0.6f, -0.64f } };
        for (int i = 0; i < 3 && okm; ++i) {
            if (bwa_bed_gains_layout(LB, BWA_DECODE_ALLRAD, "full1", true, 0, probe[i], 1, g, 8, err, sizeof err) != 8u) {
                okm = 0; break; }
            for (int s = 0; s < 8; ++s) {
                const float* r = &M[s * 16];
                const float mg = r[0] + r[1] * probe[i][0] + r[2] * probe[i][1] + r[3] * probe[i][2];
                if (fabsf(mg - g[s]) > 1e-5f) okm = 0;
                for (int k = 4; k < 16; ++k) if (r[k] != 0.f) okm = 0;     /* outside full1: zeroed */
            }
        }
        if (!okm) { fprintf(stderr, "FAIL[bedM]: AllRAD matrix x Y(dir) does not match bwa_bed_gains_layout\n"); break; }
        /* the taper is IN the matrix, checked against closed-form order-1 max-rE weights (sqrt 2 on
         * W, sqrt 2/3 on the dipoles), not against bwa_bed_gains_layout, which shares the builder and
         * would stay equal with the fold deleted from both */
        float M0[8 * 16];
        if (bwa_bed_decode_matrix(LB, BWA_DECODE_ALLRAD, "full1", false, 0, M0, 8 * 16, err, sizeof err) != 8u) {
            fprintf(stderr, "FAIL[bedM]: untapered readback failed: %s\n", err); break; }
        int nchk = 0;
        for (int s = 0; s < 8; ++s)
            for (int k = 0; k < 4; ++k) {
                if (fabsf(M0[s * 16 + k]) < 1e-4f) continue;
                const float want = k == 0 ? 1.4142136f : 0.8164966f;
                if (fabsf(M[s * 16 + k] / M0[s * 16 + k] - want) > 1e-4f) okm = 0;
                ++nchk;
            }
        if (!okm || nchk < 8) {
            fprintf(stderr, "FAIL[bedM]: max-rE taper not folded into the matrix (%d entries checked)\n", nchk); break; }
        struct { const char* path; bwa_bed_decoder d; uint32_t band; uint32_t cap; const char* why; } badm[] = {
            { NULL, BWA_DECODE_ALLRAD, 0, 8 * 16, "NULL layout_path" },
            { LB, BWA_DECODE_ALLRAD, 2, 8 * 16, "band" },
            { LB, BWA_DECODE_ALLRAD, 0, 8 * 16 - 1, "too small" },
            { LN, BWA_DECODE_LAYOUT, 0, 8 * 16, "no bed_decode" },
        };
        for (size_t i = 0; i < sizeof badm / sizeof badm[0]; ++i) {
            err[0] = 0;
            if (bwa_bed_decode_matrix(badm[i].path, badm[i].d, NULL, false, badm[i].band, M, badm[i].cap,
                                      err, sizeof err) != 0 || !strstr(err, badm[i].why)
                || !strstr(err, "bwa_bed_decode_matrix")) {
                fprintf(stderr, "FAIL[bedM]: bad case %u not refused with '%s' (err: %s)\n", (unsigned)i, badm[i].why, err);
                okm = 0;
            }
        }
        if (!okm) break;

        /* the engine: LAYOUT without the block creates (reason readable) but refuses to start */
        bwa_desc d; memset(&d, 0, sizeof d);
        d.profile = BWA_PROFILE_CAVE; d.sink = BWA_SINK_MANUAL; d.block_size = 256;
        d.bed_decoder = BWA_DECODE_LAYOUT; d.layout_path = LN;
        bwa_engine* e = bwa_create(&d);
        if (!e) { fprintf(stderr, "FAIL[bedL]: create with LAYOUT and no block returned NULL\n"); break; }
        const char* le = bwa_last_error(e);
        const int has_reason = le && strstr(le, "bed_decode") != NULL;
        const bwa_result r = bwa_start(e);
        bwa_destroy(e);
        if (!has_reason || r != BWA_ERR_LAYOUT) {
            fprintf(stderr, "FAIL[bedL]: LAYOUT without bed_decode: reason %d, start %d (want BWA_ERR_LAYOUT)\n", has_reason, (int)r);
            break; }
        d.layout_path = LB;
        e = bwa_create(&d);
        if (!e || bwa_start(e) != BWA_OK) {
            fprintf(stderr, "FAIL[bedL]: LAYOUT with a bed_decode must start: %s\n", e && bwa_last_error(e) ? bwa_last_error(e) : "");
            if (e) bwa_destroy(e);
            break; }
        /* the order notice: the file carries only full1, so a 1st-order bed is an exact match (no
         * note) and a 3rd-order one plays through it with its orders above 1 dropped (one note) */
        {
            const char* W4 = "smoke_bed4.wav", *W16 = "smoke_bed16.wav";
            int okn = write_bed_wav(W4, 4, 4800) && write_bed_wav(W16, 16, 4800);
            bwa_sound s4 = okn ? bwa_load_ambix(e, W4) : 0, s16 = okn ? bwa_load_ambix(e, W16) : 0;
            bwa_bed b4 = bwa_bed_create(e), b16 = bwa_bed_create(e);
            if (!s4 || !s16 || !b4 || !b16) okn = 0;
            if (okn) {
                bwa_bed_play(e, b4, s4, true);
                const char* m1 = bwa_last_error(e);
                if (m1 && strstr(m1, "decodes through")) { fprintf(stderr, "FAIL[bedL]: an exact bed drew a notice: %s\n", m1); okn = 0; }
                bwa_bed_play(e, b16, s16, true);
                const char* m2 = bwa_last_error(e);
                if (!m2 || !strstr(m2, "full3 bed decodes through the imported full1") || !strstr(m2, "DROPPED")) {
                    fprintf(stderr, "FAIL[bedL]: a 3rd-order bed through full1 drew no notice (got: %s)\n", m2 ? m2 : "(null)");
                    okn = 0;
                }
                for (int i = 0; i < 3; ++i) { uint32_t ch_ = 0, nf_ = 0; bwa_render_block(e, &ch_, &nf_); }
            } else fprintf(stderr, "FAIL[bedL]: the order-notice beds did not load\n");
            remove(W4); remove(W16);
            if (!okn) { bwa_destroy(e); break; }
        }
        bwa_destroy(e);
        rc = 0;
    } while (0);
    remove(LB); remove(LN);
    if (!rc) printf("smoke[bedL] bed_gains_layout (HF/LF, refusals, size-query refusals) + LAYOUT start guard + order notice OK\n");
    return rc;
}

/* bwa_get_layout_error: the stable answer to "will bwa_start refuse this for a layout reason". It
 * must agree with the start it predicts, both ways, and must survive the calls that overwrite
 * bwa_last_error, which is the whole reason it exists. */
static int layout_error_case(const char* path, bwa_bed_decoder dec, const char* want, const char* tag) {
    bwa_desc d; memset(&d, 0, sizeof d);
    d.profile = BWA_PROFILE_CAVE; d.sink = BWA_SINK_MANUAL; d.block_size = 256;
    d.layout_path = path; d.bed_decoder = dec;
    bwa_engine* e = bwa_create(&d);
    if (!e) { fprintf(stderr, "FAIL[layoutErr:%s]: create returned NULL\n", tag); return 1; }
    int rc = 1;
    const char* le = bwa_get_layout_error(e);
    char before[256];
    snprintf(before, sizeof before, "%s", le ? le : "");
    if (!want) {
        if (le) { fprintf(stderr, "FAIL[layoutErr:%s]: a good layout reports '%s'\n", tag, le); goto done; }
        if (bwa_start(e) != BWA_OK) {
            fprintf(stderr, "FAIL[layoutErr:%s]: NULL layout error but start failed: %s\n", tag,
                    bwa_last_error(e) ? bwa_last_error(e) : "");
            goto done;
        }
        if (bwa_get_layout_error(e)) { fprintf(stderr, "FAIL[layoutErr:%s]: non-NULL after a good start\n", tag); goto done; }
        rc = 0;
        goto done;
    }
    if (!le || !strstr(le, want)) {
        fprintf(stderr, "FAIL[layoutErr:%s]: want a reason naming '%s', got '%s'\n", tag, want, le ? le : "(null)");
        goto done;
    }
    if (bwa_get_channel_count(e) != (strcmp(tag, "nobed") == 0 ? 8u : (uint32_t)BWA_DEFAULT_GRID)) {
        fprintf(stderr, "FAIL[layoutErr:%s]: channel count %u\n", tag, bwa_get_channel_count(e)); goto done;
    }
    /* a failing load-class call overwrites bwa_last_error; the layout reason must not move */
    if (bwa_load_sound(e, "smoke_layout_err_no_such.wav") != 0) {
        fprintf(stderr, "FAIL[layoutErr:%s]: a missing wav loaded\n", tag); goto done;
    }
    if (!bwa_get_layout_error(e) || strcmp(bwa_get_layout_error(e), before) != 0) {
        fprintf(stderr, "FAIL[layoutErr:%s]: the reason changed after an unrelated failure\n", tag); goto done;
    }
    for (int i = 0; i < 2; ++i) {
        if (bwa_start(e) != BWA_ERR_LAYOUT) {
            fprintf(stderr, "FAIL[layoutErr:%s]: a reported layout error did not refuse start #%d\n", tag, i + 1); goto done;
        }
        if (!bwa_last_error(e) || strcmp(bwa_last_error(e), before) != 0) {
            fprintf(stderr, "FAIL[layoutErr:%s]: start's reason '%s' differs from the getter's '%s'\n", tag,
                    bwa_last_error(e) ? bwa_last_error(e) : "(null)", before);
            goto done;
        }
        if (!bwa_get_layout_error(e) || strcmp(bwa_get_layout_error(e), before) != 0) {
            fprintf(stderr, "FAIL[layoutErr:%s]: the reason changed across start #%d\n", tag, i + 1); goto done;
        }
    }
    rc = 0;
done:
    bwa_destroy(e);
    return rc;
}

static int run_layout_error(void) {
    const char* LB = "smoke_lerr_bed.json", *LN = "smoke_lerr_nobed.json", *LM = "smoke_lerr_badbed.json";
    if (!write_cube_layout(LB, 1) || !write_cube_layout(LN, 0) || !write_cube_layout(LM, 2)) {
        fprintf(stderr, "FAIL[layoutErr]: write layouts\n"); return 1;
    }
    int rc = 0;
    if (bwa_get_layout_error(NULL) != NULL) { fprintf(stderr, "FAIL[layoutErr]: NULL engine\n"); rc = 1; }
    rc |= layout_error_case(NULL, BWA_DECODE_DEFAULT, NULL, "default grid");
    rc |= layout_error_case(LN, BWA_DECODE_DEFAULT, NULL, "good");
    rc |= layout_error_case(LB, BWA_DECODE_LAYOUT, NULL, "good imported");
    rc |= layout_error_case("smoke_lerr_no_such_layout.json", BWA_DECODE_DEFAULT, "layout", "missing");
    rc |= layout_error_case(LM, BWA_DECODE_DEFAULT, "bed_decode", "malformed bed_decode");
    rc |= layout_error_case(LN, BWA_DECODE_LAYOUT, "bed_decode", "nobed");
    remove(LB); remove(LN); remove(LM);
    if (!rc) printf("smoke[layoutErr] bwa_get_layout_error: good/missing/malformed/no-bed, stable, agrees with start OK\n");
    return rc;
}

/* ---- situation tuning (bwa_tuning_preset / bwa_apply_tuning) -------------------------------------
 * Three things worth pinning: the preset is PURE and deterministic, apply REFUSES a zero-initialized
 * struct (this struct's zero is not its default - the whole reason struct_size exists), and SEATED
 * and ROAMING differ in exactly the fields the header says they do. That last one is the guard
 * against a preset quietly growing opinions nobody measured. */
static int run_tuning(void) {
    bwa_tuning a, b, seated, roaming, dflt;

    bwa_tuning_preset(BWA_SETUP_SEATED, &a);
    bwa_tuning_preset(BWA_SETUP_SEATED, &b);
    if (memcmp(&a, &b, sizeof a) != 0) { printf("smoke[tuning] preset is not deterministic\n"); return 1; }
    if (a.struct_size != (uint32_t)sizeof(bwa_tuning)) { printf("smoke[tuning] struct_size unset\n"); return 1; }

    bwa_tuning_preset(BWA_SETUP_SEATED,  &seated);
    bwa_tuning_preset(BWA_SETUP_ROAMING, &roaming);
    bwa_tuning_preset(BWA_SETUP_DEFAULT, &dflt);
    if (memcmp(&dflt, &roaming, sizeof dflt) != 0) {
        printf("smoke[tuning] DEFAULT should resolve to ROAMING\n"); return 1; }

    /* exactly three fields may differ, and they are named in the header */
    if (!(seated.panner == BWA_PAN_SPCAP && roaming.panner == BWA_PAN_DBAP)) {
        printf("smoke[tuning] panner does not follow the setup\n"); return 1; }
    if (!(seated.dual_band && !roaming.dual_band)) {
        printf("smoke[tuning] dual_band does not follow the setup\n"); return 1; }
    if (!(seated.dual_band_cap && !roaming.dual_band_cap)) {
        printf("smoke[tuning] dual_band_cap does not follow the setup\n"); return 1; }
    /* CAP is inert without dual-band, so a preset must never ship the one without the other */
    if (seated.dual_band_cap && !seated.dual_band) {
        printf("smoke[tuning] cap enabled without dual_band\n"); return 1; }
    /* and everything else must agree, or an unmeasured opinion has crept in */
    seated.panner = roaming.panner;
    seated.dual_band = roaming.dual_band;
    seated.dual_band_cap = roaming.dual_band_cap;
    if (memcmp(&seated, &roaming, sizeof seated) != 0) {
        printf("smoke[tuning] setups differ in a field beyond the documented three\n"); return 1; }

    /* the measured ones, asserted so a silent regression in the table is caught */
    if (!roaming.max_re)                              { printf("smoke[tuning] max_re should be on\n");        return 1; }
    if (roaming.decorrelation)                        { printf("smoke[tuning] decorrelation should be off\n");return 1; }
    if (roaming.spread_mode != BWA_SPREAD_LOBE)       { printf("smoke[tuning] spread_mode should be LOBE\n"); return 1; }
    if (roaming.tracked_align)                        { printf("smoke[tuning] tracked_align should be off\n");return 1; }

    bwa_desc d = { 0 };
    d.profile = BWA_PROFILE_CAVE; d.sink = BWA_SINK_NULL; d.block_size = 256;
    bwa_engine* e = bwa_create(&d);
    if (!e) { printf("smoke[tuning] create failed\n"); return 1; }

    bwa_tuning zero;                       /* the footgun: zero-init must be REFUSED, not applied */
    memset(&zero, 0, sizeof zero);
    if (bwa_apply_tuning(e, &zero))  { printf("smoke[tuning] zero-init was accepted\n"); bwa_destroy(e); return 1; }
    if (bwa_apply_tuning(e, NULL))   { printf("smoke[tuning] NULL was accepted\n");      bwa_destroy(e); return 1; }
    if (!bwa_last_error(e))          { printf("smoke[tuning] refusal set no error\n");   bwa_destroy(e); return 1; }
    if (!bwa_apply_tuning(e, &seated)) { printf("smoke[tuning] apply failed\n");         bwa_destroy(e); return 1; }
    bwa_destroy(e);
    printf("smoke[tuning] preset pure + DEFAULT==ROAMING + 3 situational fields + zero-init refused OK\n");
    return 0;
}


/* A minimal 16-bit mono PCM wav, so a test can own a sound that actually FINISHES. */
static int write_mono_wav(const char* path, uint32_t frames) {
    FILE* f = fopen(path, "wb");
    if (!f) return 0;
    const uint32_t rate = 48000u, data = frames * 2u;
    uint32_t u; uint16_t w;
    fwrite("RIFF", 1, 4, f); u = 0; fwrite(&u, 4, 1, f);
    fwrite("WAVEfmt ", 1, 8, f);
    u = 16;      fwrite(&u, 4, 1, f);
    w = 1;       fwrite(&w, 2, 1, f);      /* PCM */
    w = 1;       fwrite(&w, 2, 1, f);      /* mono */
    u = rate;    fwrite(&u, 4, 1, f);
    u = rate*2u; fwrite(&u, 4, 1, f);
    w = 2;       fwrite(&w, 2, 1, f);
    w = 16;      fwrite(&w, 2, 1, f);
    fwrite("data", 1, 4, f); fwrite(&data, 4, 1, f);
    for (uint32_t i = 0; i < frames; ++i) {
        int16_t v = (int16_t)(6000.0 * sin(6.2831853 * 440.0 * (double)i / (double)rate));
        fwrite(&v, 2, 1, f);
    }
    long end = ftell(f);
    u = (uint32_t)(end - 8); fseek(f, 4, SEEK_SET); fwrite(&u, 4, 1, f);
    fclose(f);
    return 1;
}

/* ---- ergonomics: completion events, the re-play window, tuning readback, the box mesh ----------
 * All four came out of an API-usability review. The re-play case is the regression that matters:
 * bwa_source_is_playing used to answer from the published block state alone, which cannot tell "not
 * playing, BEFORE your play" from "after it" (same generation, same 0 bit), so a re-play on a handle
 * whose voice had already ended read false until the next rendered block. Every client had built a
 * state machine or a sleep around that. */
static int run_ergonomics(void) {
    bwa_desc cfg = { .profile = BWA_PROFILE_CAVE, .sample_rate = 48000, .block_size = 256,
                     .sink = BWA_SINK_MANUAL };
    bwa_engine* e = bwa_create(&cfg);
    if (!e) { printf("smoke[ergo] create failed\n"); return 1; }
    int rc = 1;
    if (bwa_start(e) != 0) { printf("smoke[ergo] start: %s\n", bwa_last_error(e)); goto done; }

    /* A finite in-memory sound. A push source underruns to SILENCE without ending, and an explicit
     * stop is not a completion, so natural end is the only path that posts EVT_VOICE_DONE. */
    const char* WAV = "bwa_ergo_tone.wav";
    if (!write_mono_wav(WAV, 512)) { printf("smoke[ergo] wav fixture\n"); goto done; }
    uint32_t snd = bwa_load_sound(e, WAV);
    if (!snd) { printf("smoke[ergo] load: %s\n", bwa_last_error(e)); goto done; }
    bwa_source s = bwa_source_create(e);
    if (!s) { printf("smoke[ergo] source\n"); goto done; }
    bwa_source_play(e, s, snd, false);
    bwa_commit(e);
    if (!bwa_source_is_playing(e, s)) { printf("smoke[ergo] fresh play should read playing\n"); goto done; }

    /* --- get_tuning: the readback half of apply_tuning --- */
    {
        bwa_tuning t, back;
        bwa_tuning_preset(BWA_SETUP_SEATED, &t);
        if (!bwa_apply_tuning(e, &t)) { printf("smoke[ergo] apply_tuning\n"); goto done; }
        if (!bwa_get_tuning(e, &back)) { printf("smoke[ergo] get_tuning\n"); goto done; }
        if (memcmp(&t, &back, sizeof t) != 0) {
            printf("smoke[ergo] get_tuning did not round-trip apply_tuning\n"); goto done; }
        /* and an INDIVIDUAL setter must reach the same shadow, or the two writer paths drift */
        bwa_set_hole_spread(e, 1.5f);
        bwa_set_panner(e, BWA_PAN_VBAP);
        if (!bwa_get_tuning(e, &back)) { printf("smoke[ergo] get_tuning 2\n"); goto done; }
        if (back.hole_spread != 1.5f || back.panner != BWA_PAN_VBAP) {
            printf("smoke[ergo] an individual setter did not reach the tuning shadow\n"); goto done; }
        if (!bwa_get_tuning(e, &back) || back.struct_size != (uint32_t)sizeof(bwa_tuning)) {
            printf("smoke[ergo] get_tuning must fill struct_size so it can be fed back\n"); goto done; }
        bwa_tuning_preset(BWA_SETUP_DEFAULT, &t); bwa_apply_tuning(e, &t);   /* back to defaults */
    }

    /* --- run it dry so the voice ends, then poll for the completion EVENT --- */
    for (int b = 0; b < 8; ++b) { uint32_t ch = 0, nf = 0; bwa_render_block(e, &ch, &nf); }
    bwa_commit(e);
    {
        bwa_source ended[8]; uint64_t dropped = 0;
        uint32_t n = bwa_poll_ended(e, ended, 8, &dropped);
        if (n != 1 || ended[0] != s) {
            printf("smoke[ergo] poll_ended reported %u handles, wanted the one that ended\n", n); goto done; }
        if (bwa_poll_ended(e, ended, 8, &dropped) != 0) {
            printf("smoke[ergo] poll_ended must DRAIN, not repeat\n"); goto done; }
        if (dropped != 0) { printf("smoke[ergo] nothing should have been dropped\n"); goto done; }
    }

    /* --- THE REGRESSION: re-play on a handle whose voice already ended reads playing at once --- */
    {
        /* The SAME handle, replayed after its voice ended. A plain source is not recycled on end, so
         * the published word still carries this generation with a 0 playing bit: exactly the state the
         * old code could not tell apart from "your play has not landed yet". */
        if (bwa_source_is_playing(e, s)) { printf("smoke[ergo] voice should have ended\n"); goto done; }
        bwa_source_play(e, s, snd, false);
        bwa_commit(e);
        if (!bwa_source_is_playing(e, s)) {
            printf("smoke[ergo] a RE-play must read playing BEFORE the next block\n"); goto done; }
        for (int b = 0; b < 8; ++b) { uint32_t ch = 0, nf = 0; bwa_render_block(e, &ch, &nf); }
        bwa_commit(e);
        { bwa_source ended2[4]; uint32_t n2 = bwa_poll_ended(e, ended2, 4, NULL);
          if (n2 != 1 || ended2[0] != s) {
              printf("smoke[ergo] the re-play's completion should report too (%u)\n", n2); goto done; } }
    }

    /* --- a completion superseded by a RE-play must not be reported ---
     * Between the audio thread posting the notice and the drain, the caller can already have
     * re-played the handle. Announcing the old play's end while the new one is audible is how a
     * client frees or re-triggers the wrong thing, so the notice carries its play sequence and a
     * superseded one is dropped. */
    {
        bwa_source_play(e, s, snd, false);
        bwa_commit(e);
        for (int b = 0; b < 8; ++b) { uint32_t ch = 0, nf = 0; bwa_render_block(e, &ch, &nf); }
        /* the voice has ended and its notice is in the ring, but NOT yet drained; re-play first */
        bwa_source_play(e, s, snd, false);
        bwa_commit(e);
        bwa_source sup[4];
        uint32_t ns = bwa_poll_ended(e, sup, 4, NULL);
        if (ns != 0) {
            printf("smoke[ergo] a superseded completion was reported (%u)\n", ns); goto done; }
        if (!bwa_source_is_playing(e, s)) {
            printf("smoke[ergo] the re-play should still be playing\n"); goto done; }
        for (int b = 0; b < 8; ++b) { uint32_t ch = 0, nf = 0; bwa_render_block(e, &ch, &nf); }
        bwa_commit(e);
        if (bwa_poll_ended(e, sup, 4, NULL) != 1) {
            printf("smoke[ergo] the re-play's own completion should report\n"); goto done; }
    }

    /* --- a finished ONESHOT is NOT reported at all ---
     * bwa_play_oneshot hands back no handle, so there is nothing for a caller to match a completion
     * against; the header says so. This asserted "exactly once" at first, which was still wrong:
     * the oneshot's DONE carried seq 0 and the drain's seq gate let 0 == 0 through, so a handle the
     * caller never held was surfacing. Oneshots post no completion now. */
    {
        if (!bwa_play_oneshot(e, snd, 0.f, 1.5f, 0.f, 1.f)) {
            printf("smoke[ergo] oneshot rejected: %s\n", bwa_last_error(e)); goto done; }
        bwa_commit(e);
        for (int b = 0; b < 8; ++b) { uint32_t ch = 0, nf = 0; bwa_render_block(e, &ch, &nf); }
        bwa_commit(e);
        bwa_source ended3[8];
        uint32_t n3 = bwa_poll_ended(e, ended3, 8, NULL);
        if (n3 != 0) { printf("smoke[ergo] a oneshot reported %u times, wanted 0\n", n3); goto done; }
    }

    /* --- a completion must not cross a voice generation ---
     * Seq alone is per-SLOT. Leave a completion undrained, destroy the source, create a new one on
     * the same slot and play it: both plays are seq 1, so a seq-only gate reported the DESTROYED
     * handle to a caller that had already freed it. */
    {
        bwa_source a = bwa_source_create(e);
        bwa_source_play(e, a, snd, false);
        bwa_commit(e);
        for (int b = 0; b < 8; ++b) { uint32_t ch = 0, nf = 0; bwa_render_block(e, &ch, &nf); }
        /* a has ended; its notice is in the ring, undrained. Destroy and re-create on that slot. */
        bwa_source_destroy(e, a);
        bwa_commit(e);
        bwa_source b2 = bwa_source_create(e);
        bwa_source_play(e, b2, snd, false);
        bwa_commit(e);
        bwa_source got[8];
        uint32_t ng = bwa_poll_ended(e, got, 8, NULL);
        for (uint32_t i = 0; i < ng; ++i)
            if (got[i] == a) { printf("smoke[ergo] a destroyed handle was reported as ended\n"); goto done; }
        for (int b = 0; b < 8; ++b) { uint32_t ch = 0, nf = 0; bwa_render_block(e, &ch, &nf); }
        bwa_commit(e);
        bwa_poll_ended(e, got, 8, NULL);
        bwa_source_destroy(e, b2); bwa_commit(e);
    }

    /* --- the readback reports what the engine RENDERS, not the raw argument ---
     * rt clamps these; a readback whose job is to stop an inspector lying must not itself report an
     * unsanitized value. */
    {
        bwa_tuning t;
        bwa_set_tracked_align_guards(e, 5.0f, 999999.f);   /* both far past rt's clamps */
        bwa_set_hole_spread(e, 99.f);
        bwa_set_panner(e, (bwa_panner)7);                  /* out of range -> DBAP */
        if (!bwa_get_tuning(e, &t)) { printf("smoke[ergo] get_tuning 3\n"); goto done; }
        if (t.align_dead_zone_m > 0.5f || t.align_slew_frames_per_s > 4096.f ||
            t.hole_spread > 2.f || t.panner != BWA_PAN_DBAP) {
            printf("smoke[ergo] get_tuning reported unsanitized values (%.2f %.0f %.2f %d)\n",
                   t.align_dead_zone_m, t.align_slew_frames_per_s, t.hole_spread, (int)t.panner);
            goto done; }
        bwa_tuning d; bwa_tuning_preset(BWA_SETUP_DEFAULT, &d); bwa_apply_tuning(e, &d);
    }

    /* --- box mesh: 12 triangles, and every normal faces the interior --- */
    {
        float v[24]; int tri[36]; bwa_material m[12];
        if (!bwa_box_mesh(4.f, 3.f, 5.f, NULL, v, tri, m)) { printf("smoke[ergo] box_mesh\n"); goto done; }
        if (bwa_box_mesh(0.f, 3.f, 5.f, NULL, v, tri, m)) { printf("smoke[ergo] box_mesh took w=0\n"); goto done; }
        const float ctr[3] = { 0.f, 1.5f, 0.f };
        for (int t = 0; t < 12; ++t) {
            const float *a = &v[tri[t*3+0]*3], *b = &v[tri[t*3+1]*3], *c = &v[tri[t*3+2]*3];
            float e1[3], e2[3], nrm[3], mid[3], to_ctr[3];
            for (int k = 0; k < 3; ++k) { e1[k] = b[k]-a[k]; e2[k] = c[k]-a[k];
                                          mid[k] = (a[k]+b[k]+c[k])/3.f; to_ctr[k] = ctr[k]-mid[k]; }
            nrm[0] = e1[1]*e2[2]-e1[2]*e2[1]; nrm[1] = e1[2]*e2[0]-e1[0]*e2[2]; nrm[2] = e1[0]*e2[1]-e1[1]*e2[0];
            if (nrm[0]*to_ctr[0] + nrm[1]*to_ctr[1] + nrm[2]*to_ctr[2] <= 0.f) {
                printf("smoke[ergo] box triangle %d faces outward\n", t); goto done; }
        }
    }

    /* --- clearing the static mesh must not need a fake triangle --- */
    bwa_scene_set_box(e, 4.f, 3.f, 5.f, NULL);
    bwa_scene_set_mesh_mat(e, NULL, 0, NULL, 0, NULL);      /* the clear; no-op without the SDK */
    for (int b = 0; b < 4; ++b) { uint32_t ch = 0, nf = 0; bwa_render_block(e, &ch, &nf); }

    printf("smoke[ergo] poll_ended drains + re-play reads playing + get_tuning round-trips + box mesh faces inward OK\n");
    rc = 0;
done:
    bwa_destroy(e);
    return rc;
}

/* the playgrounds' default array, through the public ABI: examples/dome_24.json must create a
 * 24-channel engine whose bwa_get_speakers readback is the generator's geometry (every speaker
 * 2.0 m from (0, 1.5, 0), none below the floor). ctest passes the file's SOURCE-TREE path; a run
 * that cannot see that tree (an Android device, a wasm runtime) says so and skips. */
static int run_dome_layout(const char* path) {
    FILE* probe = path ? fopen(path, "rb") : NULL;
    if (!probe) { printf("note: dome layout '%s' not reachable; dome check skipped\n", path ? path : "(none)"); return 0; }
    fclose(probe);
    bwa_desc cfg = {
        .profile     = BWA_PROFILE_CAVE,
        .layout_path = path,
        .sink        = BWA_SINK_NULL,
    };
    bwa_engine* e = bwa_create(&cfg);
    if (!e) { fprintf(stderr, "FAIL[dome]: bwa_create returned NULL\n"); return 1; }
    int rc = 1;
    float xyz[3 * BWA_MAX_CHANNELS];
    const uint32_t n = bwa_get_speakers(e, xyz, BWA_MAX_CHANNELS);
    if (bwa_get_channel_count(e) != 24 || n != 24) {
        const char* err = bwa_last_error(e);
        fprintf(stderr, "FAIL[dome]: %s loaded %u speakers (channels %u), want 24: %s\n", path, n,
                bwa_get_channel_count(e), err ? err : "(no error)");
        goto done;
    }
    for (uint32_t k = 0; k < n; ++k) {
        const float* q = xyz + 3 * k;
        const double dy = q[1] - 1.5, r = sqrt((double)q[0] * q[0] + dy * dy + (double)q[2] * q[2]);
        if (q[1] < 0.f || fabs(r - 2.0) > 1e-3) {
            fprintf(stderr, "FAIL[dome]: speaker %u at (%g, %g, %g): y must be >= 0 and |p - (0,1.5,0)| = 2 m, got %g\n",
                    k, q[0], q[1], q[2], r);
            goto done;
        }
    }
    if (bwa_start(e) != 0) { fprintf(stderr, "FAIL[dome]: bwa_start: %s\n", bwa_last_error(e)); goto done; }
    bwa_stop(e);
    rc = 0;
done:
    bwa_destroy(e);
    return rc;
}

int main(int argc, char** argv) {
    /* Engine-free, so it has to answer before any bwa_create, and it has to be a real ns clock. */
    {
        const uint64_t h0 = bwa_host_time_ns();
        os_sleep_ms(20);
        const uint64_t h1 = bwa_host_time_ns();
        const uint64_t d  = h1 - h0;
        if (h0 == 0 || h1 < h0 || d < 15000000ull || d > 500000000ull) {
            fprintf(stderr, "FAIL: bwa_host_time_ns over a 20 ms sleep read %llu ns\n",
                    (unsigned long long)d);
            return 1;
        }
    }
    if (run_profile(BWA_PROFILE_CAVE,      "cave"))      return 1;
    if (run_profile(BWA_PROFILE_BINAURAL,  "binaural"))  return 1;
    if (run_profile(BWA_PROFILE_CAVE_SIM,  "cave_sim"))  return 1;
    if (run_profile(BWA_PROFILE_CAVE_BOTH, "cave_both")) return 1;
    if (run_room_eq_guard())                          return 1;
    if (run_layout_strict())                          return 1;
    if (run_dome_layout(argc > 1 ? argv[1] : NULL))  return 1;
    if (run_push_guard())                             return 1;
    if (run_binaural_laterality(BWA_PROFILE_BINAURAL, "binaural")) return 1;   /* the direct render */
    if (run_binaural_laterality(BWA_PROFILE_CAVE_SIM, "cave_sim")) return 1;   /* the array audition */
    if (run_headphone_eq())                           return 1;
    if (run_material_release())                       return 1;
    if (run_bed_batch())                              return 1;
    if (run_bed_layout())                             return 1;
    if (run_layout_error())                           return 1;
    if (run_tuning())                                 return 1;
    if (run_ergonomics())                             return 1;
    printf("smoke OK (cave, binaural, cave_sim, cave_both lifecycles; static room_eq bypass + re-engage; dome layout; push kind guards; binaural + cave_sim laterality; headphone EQ; material release/reuse; bed gains batch; bed gains layout + LAYOUT guard; situation tuning; completion events + tuning readback + box mesh)\n");
    return 0;
}
