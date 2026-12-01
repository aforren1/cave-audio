/*
 * rt_core_test.c — the concurrency / lifecycle SPINE of rt.c, driven off the RT path
 * (single-threaded, deterministic). This is the "is rt.c's machinery correct" half of the
 * old rt_test monolith: the command rings + commit snapshot + generation-gated handles, voice
 * lifecycle (create/destroy/steal/priority), scheduling (play_at / stop_at / loop regions /
 * gapless queue), streaming + push sources, pause/seek, fades + master gain + groups, the output
 * limiter, the clock / playhead / bus-meter readbacks, and occlusion level/EQ/directivity (kept
 * here as the generation-gating and slot-recycling vehicle, sections 8-11). The other
 * spatial-feature DSP toggles live in rt_feature_test.c. Shared harness (layout, probes, wav
 * writers, taps, CHECK) is rt_test_util.h.
 *
 * The routing still goes through real DBAP, so the spine's observable is "a source at speaker k's
 * surveyed position makes channel k dominate"; the panner/DBAP properties themselves live in
 * dsp_test.c and rt_feature_test.c.
 */
#include "rt_test_util.h"
#include "core/sound.h"        /* SoundData, for the async-staging (rt_sound_publish) section */

/* A decoded asset built by hand, so the async-staging section can publish a KIND of its choosing
 * into a reserved slot without a file behind it. rt_sound_publish takes ownership of the pcm and
 * frees it through the ordinary retire path, so it must be malloc'd. */
static SoundData make_test_pcm(uint16_t channels, uint32_t frames, float value) {
    SoundData d;
    memset(&d, 0, sizeof d);
    d.pcm = (float*)malloc((size_t)frames * channels * sizeof(float));
    if (d.pcm) for (uint32_t i = 0; i < frames * channels; ++i) d.pcm[i] = value;
    d.frames = frames; d.sample_rate = RATE; d.channels = channels;
    d.order = (channels == 4) ? 1 : (channels == 9) ? 2 : (channels == 16) ? 3 : 0;
    return d;
}

/* Commit (the drain that files completions), then poll: how many of the reported handles are `h`,
 * and how many were reported in all. Counting `h` rather than trusting n == 1 is what lets a check
 * tell "reported once" from "reported once, plus somebody else's". */
static uint32_t ended_of(RtCore* c, uint32_t h, uint32_t* total) {
    rt_commit(c);
    uint32_t ev[64];
    const uint32_t n = rt_poll_ended(c, ev, 64, NULL);
    uint32_t k = 0;
    for (uint32_t i = 0; i < n; ++i) if (ev[i] == h) ++k;
    if (total) *total = n;
    return k;
}
static uint64_t g_clock;                 /* dsp clock for render_n, so a stop_at can come due */
static void render_n(RtCore* c, int blocks) {
    for (int b = 0; b < blocks; ++b) {
        bwa_timestamp ts = { g_clock, 0 };
        rt_render(c, bus, N, &ts);
        g_clock += N;
    }
}

int main(void) {
    layout_default(&LD);                         /* listener stays at the default (the array center, LD.ref) */
    const char* WAV = "bwa_rt_const.wav";
    if (!write_const_wav(WAV, 1.0f, 8 * N)) { printf("FAIL: write wav\n"); return 1; }

    CHECK(rt_create(1000, 1000, RATE, CH) == NULL, "rt_create rejects caps that could overflow the event ring");

    RtCore* c = rt_create(64, 8, RATE, CH);
    CHECK(c != NULL, "rt_create");
    if (!c) { remove(WAV); return 1; }
    char err[256] = {0};
    uint32_t snd = rt_load_sound(c, WAV, err, sizeof err);
    CHECK(snd != 0, err[0] ? err : "load wav");

    /* 1. a source at speaker 7's position localizes to channel 7 */
    uint32_t h = rt_source_create(c);
    CHECK(h != 0, "source_create returns a valid handle");
    rt_source_play(c, h, snd, true);
    set_pos_spk(c, h, 7);
    rt_commit(c);
    render2(c);
    CHECK(argmax_channel() == 7, "DBAP localizes a source at speaker 7 to channel 7");

    /* 2. commit snapshot: an uncommitted move does NOT relocate the voice */
    set_pos_spk(c, h, 13);
    render2(c);
    CHECK(argmax_channel() == 7, "uncommitted move: still localized to 7");
    rt_commit(c);
    render2(c);
    CHECK(argmax_channel() == 13, "committed move: now localized to 13");

    /* 3. set_gain scales total power (constant-power DBAP, constant 1.0 source) */
    rt_source_set_gain(c, h, 1.0f); rt_commit(c); render2(c);
    double e_full = total_energy();
    rt_source_set_gain(c, h, 0.5f); rt_commit(c); render2(c);
    double e_half = total_energy();
    CHECK(e_full > 0.0 && fabs(e_half / e_full - 0.5) < 0.02, "set_gain(0.5) ~ half the total energy");

    /* 4. stop silences */
    rt_source_stop(c, h);
    render2(c);
    CHECK(total_energy() == 0.0, "stopped voice is silent");

    /* 5. generation handles: destroy + recreate reuses the slot; a stale set is dropped */
    uint32_t old = h;
    rt_source_destroy(c, old);
    render2(c);
    CHECK(total_energy() == 0.0, "destroyed voice is silent");
    uint32_t h2 = rt_source_create(c);
    CHECK(BWA_H_IDX(h2) == BWA_H_IDX(old), "destroyed slot is reused");
    CHECK(BWA_H_GEN(h2) != BWA_H_GEN(old), "generation is bumped on reuse");
    set_pos_spk(c, old, 2);                          /* STALE handle -> must be dropped */
    rt_source_play(c, h2, snd, true);
    set_pos_spk(c, h2, 9);                           /* valid */
    rt_commit(c);
    render2(c);
    CHECK(argmax_channel() == 9, "new voice localizes to 9 (valid set applied)");

    /* 6. double-destroy is idempotent (free-list not corrupted) */
    rt_source_destroy(c, h2);
    rt_source_destroy(c, h2);
    render2(c);
    uint32_t h3 = rt_source_create(c);
    CHECK(h3 != 0, "create after double-destroy still works");
    rt_source_play(c, h3, snd, true);
    set_pos_spk(c, h3, 4);
    rt_commit(c); render2(c);
    CHECK(argmax_channel() == 4, "voice after double-destroy localizes correctly");

    /* 7. non-finite inputs rejected at the boundary (no NaN reaches the audio thread) */
    rt_source_set_pos(c, h3, NAN, 0, 0);
    rt_source_set_gain(c, h3, INFINITY);
    rt_commit(c); render2(c);
    double e4 = total_energy();
    CHECK(e4 > 0.0 && isfinite(e4) && argmax_channel() == 4, "voice unmoved and bus finite after NaN/Inf inputs");

    /* 8. occlusion attenuates the mono signal pre-pan (ramped), fed via rt_set_occlusion */
    double e_clear = e4;                              /* h3 un-occluded, at channel 4 */
    rt_set_occlusion(c, h3, 0.5f); render2(c);
    CHECK(fabs(total_energy() / e_clear - 0.5) < 0.05, "occlusion 0.5 ~ half energy");
    rt_set_occlusion(c, h3, 0.0f); render2(c);
    CHECK(total_energy() < e_clear * 0.02, "occlusion 0 ~ silent");
    rt_set_occlusion(c, h3, 1.0f); render2(c);
    CHECK(fabs(total_energy() / e_clear - 1.0) < 0.02, "occlusion restored to 1 ~ full");
    uint32_t stale_occ = BWA_MK_H(BWA_H_IDX(h3), (uint16_t)(BWA_H_GEN(h3) + 7));
    rt_set_occlusion(c, stale_occ, 0.0f); render2(c);
    CHECK(total_energy() > e_clear * 0.5, "occlusion on a stale handle is dropped");

    /* 9. slot recycling clears occlusion: a publish for the prior occupant never attenuates the
     *    voice that reuses its slot (the audio thread gates the publish on its own generation). */
    rt_set_occlusion(c, h3, 0.0f); render2(c);
    CHECK(total_energy() < e_clear * 0.02, "h3 fully occluded before recycling");
    rt_source_destroy(c, h3); render2(c);
    uint32_t h4 = rt_source_create(c);
    CHECK(BWA_H_IDX(h4) == BWA_H_IDX(h3) && h4 != h3, "occlusion: slot reused with a bumped generation");
    rt_source_play(c, h4, snd, true); set_pos_spk(c, h4, 4); rt_commit(c); render2(c);
    CHECK(total_energy() > e_clear * 0.5, "recycled voice is clear despite the prior occupant's occlusion");

    /* 10. per-band transmission EQ: a low-band cut darkens the (DC) test signal; flat restores it.
     *     The const wav is DC, which sits in the low-shelf band, so band[0] sets its level. */
    double e4b = total_energy();                          /* h4 clear at channel 4 */
    const float lo_cut[3] = { 0.0625f, 1.f, 1.f };        /* kill the low band, keep mid/high */
    rt_set_occlusion_eq(c, h4, 1.0f, lo_cut);
    for (int k = 0; k < 12; ++k) render2(c);             /* let the band-gain glide settle */
    CHECK(total_energy() < e4b * 0.1, "low-band EQ cut darkens the DC signal (level held at 1.0)");
    const float flat[3] = { 1.f, 1.f, 1.f };
    rt_set_occlusion_eq(c, h4, 1.0f, flat);
    for (int k = 0; k < 12; ++k) render2(c);
    CHECK(fabs(total_energy() / e4b - 1.0) < 0.02, "flat EQ restores full level (bypass re-engaged)");

    /* 11. directivity rides its own pre-pan gain ramp (the dir term of rt_set_direct). */
    rt_set_direct(c, h4, 1.0f, flat, 0.5f);
    for (int k = 0; k < 4; ++k) render2(c);
    CHECK(fabs(total_energy() / e4b - 0.5) < 0.05, "directivity 0.5 ~ half (same linear scale as occlusion)");
    rt_set_direct(c, h4, 1.0f, flat, 1.0f);
    for (int k = 0; k < 4; ++k) render2(c);
    CHECK(fabs(total_energy() / e4b - 1.0) < 0.02, "directivity restored to 1 ~ full energy");

    /* 12. the dead-handle window on the SIM's publish slot (rt_get_occlusion, and the occ branch of
     *     rt_get_directivity). Nothing ever rewrites occ_val/occ_dir on a destroy, so an ungated
     *     readback reports the dead voice's last publish forever, not merely until the next block.
     *     Read WITHOUT rendering after the destroy, and arm both words at 0 first so the margin is
     *     unmistakable: a readback that trusts the publish reports ~0, a correct one reports the
     *     neutral 1 (clear / on-axis). */
    rt_set_direct(c, h4, 0.0f, flat, 0.0f);
    CHECK(rt_get_occlusion(c, h4)   < 0.01f, "live handle reads the sim's blocked publish");
    CHECK(rt_get_directivity(c, h4) < 0.01f, "live handle reads the sim's null publish");
    rt_source_destroy(c, h4);                  /* no render: occ_handle still names h4 */
    CHECK(fabsf(rt_get_occlusion(c, h4)   - 1.f) < 1e-6f,
          "a destroyed handle reads clear occlusion BEFORE the next block");
    CHECK(fabsf(rt_get_directivity(c, h4) - 1.f) < 1e-6f,
          "a destroyed handle reads omni directivity BEFORE the next block");
    /* and a hand-picked handle that was never allocated reads neutral too, not whatever the last
     * publisher left in that slot's word. */
    uint32_t never = BWA_MK_H(BWA_H_IDX(h4), 0);
    rt_set_direct(c, never, 0.0f, flat, 0.0f);
    CHECK(fabsf(rt_get_occlusion(c, never)   - 1.f) < 1e-6f, "an unallocated handle reads clear");
    CHECK(fabsf(rt_get_directivity(c, never) - 1.f) < 1e-6f, "an unallocated handle reads omni");

    rt_destroy(c);

    /* channel test signal: drives a raw output channel (after align), only that channel */
    {
        RtCore* cs = rt_create(8, 4, RATE, CH);
        CHECK(cs != NULL, "rt_create (test signal)");
        if (cs) {
            bwa_timestamp ts = { 0, 0 };
            rt_test_signal(cs, 5, 1, 0.5f);      /* sine on channel 5 (drained + injected in one render) */
            rt_render(cs, bus, N, &ts);
            double e5 = chan_energy(5);
            CHECK(e5 > 0.1 && (total_energy() - e5) < 1e-6, "test signal drives only its channel");
            rt_test_signal(cs, 5, 0, 0.0f);      /* off */
            rt_render(cs, bus, N, &ts);
            CHECK(chan_energy(5) < 1e-6, "test signal off -> channel silent");
            rt_destroy(cs);
        }
    }

    /* QoL batch: master gain, mix groups (gain + pause), global pause, timed fades, voice gauge.
     * Two voices in different groups at different speakers, so per-group effects read per-channel. */
    {
        RtCore* cq = rt_create(8, 4, RATE, CH);
        CHECK(cq != NULL, "rt_create (qol)");
        if (cq) {
            uint32_t sq = rt_load_sound(cq, WAV, err, sizeof err);
            uint32_t h1 = rt_source_create(cq), h2 = rt_source_create(cq);
            rt_source_play(cq, h1, sq, true); set_pos_spk(cq, h1, 3);  rt_source_set_group(cq, h1, 1);
            rt_source_play(cq, h2, sq, true); set_pos_spk(cq, h2, 20); rt_source_set_group(cq, h2, 2);
            rt_commit(cq); render2(cq);
            CHECK(rt_active_voices(cq) == 2, "active-voice gauge reads 2");
            double e3 = chan_energy(3), e20 = chan_energy(20), l2_base = total_l2();
            CHECK(e3 > 0.1 && e20 > 0.1, "both group voices render");

            rt_set_master_gain(cq, 0.5f);                      /* master: -6 dB over everything */
            render2(cq); render2(cq);
            CHECK(fabs(20.0*log10(total_l2()/l2_base) + 6.02) < 0.3, "master gain scales the whole mix");
            rt_set_master_gain(cq, 1.f); render2(cq); render2(cq);

            rt_group_set_gain(cq, 1, 0.25f);                   /* group 1: -12 dB; group 2 untouched */
            render2(cq); render2(cq);
            CHECK(fabs(20.0*log10(chan_energy(3)/e3) + 12.04) < 0.8, "group gain scales its members");
            CHECK(fabs(20.0*log10(chan_energy(20)/e20)) < 0.3,       "other groups untouched");
            rt_group_set_gain(cq, 1, 1.f); render2(cq); render2(cq);

            rt_group_set_paused(cq, 2, true);                  /* group pause: silent, frozen, still 'playing' */
            render2(cq); render2(cq);
            CHECK(chan_energy(20) < e20 * 0.02, "paused group is silent (only voice-1's DBAP leakage remains)");
            CHECK(chan_energy(3) > 0.1, "unpaused group keeps playing");
            CHECK(rt_source_is_playing(cq, h2), "a group-paused voice still reads as playing");
            rt_group_set_paused(cq, 2, false); render2(cq);
            CHECK(chan_energy(20) > 0.05, "group resume");

            rt_set_all_paused(cq, 1);                          /* global pause: everything out, everything back */
            render2(cq); render2(cq);
            CHECK(total_energy() < 1e-6, "global pause silences the mix");
            rt_set_all_paused(cq, 0); render2(cq);
            CHECK(total_energy() > 0.1, "global resume");

            rt_source_fade_to(cq, h1, 0.25f, 0.1f, false);     /* timed fade: glide to -12 dB over 0.1 s */
            for (int b = 0; b < 5; ++b) render2(cq);           /* ~0.053 s: mid-fade */
            double e_mid = chan_energy(3);
            for (int b = 0; b < 10; ++b) render2(cq);          /* well past the landing */
            double e_end = chan_energy(3);
            CHECK(e_mid < e3 * 0.95 && e_mid > e_end * 1.1, "fade glides through intermediate levels");
            CHECK(fabs(20.0*log10(e_end/e3) + 12.04) < 0.8,   "fade lands on its target");

            rt_source_fade_to(cq, h2, 0.f, 0.05f, true);       /* fade-out-and-stop */
            for (int b = 0; b < 15; ++b) render2(cq);
            CHECK(!rt_source_is_playing(cq, h2), "fade_out stops the voice once landed");
            CHECK(chan_energy(20) < e20 * 0.02, "faded-out voice is silent (only leakage remains)");
            CHECK(rt_active_voices(cq) == 1, "the gauge tracks the stop");

            rt_source_destroy(cq, h1); rt_source_destroy(cq, h2); rt_commit(cq);
            rt_destroy(cq);
        }
    }

    /* group STOP + stop-all (rt_group_stop / rt_stop_all): the scene-transition pair. Both take the
     * SAME click-free one-block fade rt_source_stop takes, so the assertions are (a) only the
     * addressed group went quiet, (b) the fade is a RAMP and not a cut — no sample-to-sample step
     * bigger than the ramp itself, which is exact here because the default layout's trims are unity
     * gain / zero delay. Three voices in three groups at three speakers, so (a) reads per-channel. */
    {
        RtCore* cg = rt_create(8, 4, RATE, CH);
        CHECK(cg != NULL, "rt_create (group stop)");
        if (cg) {
            uint32_t sg = rt_load_sound(cg, WAV, err, sizeof err);
            uint32_t g1 = rt_source_create(cg), g2 = rt_source_create(cg), g0 = rt_source_create(cg);
            rt_source_play(cg, g1, sg, true); set_pos_spk(cg, g1, 3);  rt_source_set_group(cg, g1, 1);
            rt_source_play(cg, g2, sg, true); set_pos_spk(cg, g2, 20); rt_source_set_group(cg, g2, 2);
            rt_source_play(cg, g0, sg, true); set_pos_spk(cg, g0, 10); /* left in group 0, the default */
            rt_source_set_gain(cg, g1, 0.5f); rt_source_set_gain(cg, g2, 0.5f); rt_source_set_gain(cg, g0, 0.5f);
            rt_commit(cg);
            bwa_timestamp tg = { 0, 0 };
            for (int b = 0; b < 4; ++b) rt_render(cg, bus, N, &tg);   /* gains settled: a flat block */
            double b3 = chan_energy(3), b20 = chan_energy(20), b10 = chan_energy(10);
            CHECK(b3 > 0.1 && b20 > 0.1 && b10 > 0.1, "group stop: all three voices render");

            rt_group_stop(cg, 9999u);                    /* out of range: ignored, as group gain/pause are */
            rt_render(cg, bus, N, &tg);
            CHECK(chan_energy(3) > b3 * 0.9 && chan_energy(20) > b20 * 0.9 && chan_energy(10) > b10 * 0.9,
                  "group stop: an out-of-range group id is ignored");

            /* THE fade block. Keep the previous block's last sample so the block SEAM is covered too:
             * a hard cut would show up as one step of the full level, at i = 0 or anywhere inside. */
            float  prev_last = bus[(size_t)3 * N + (N - 1)];
            double peak = 0;
            for (int i = 0; i < N; ++i) { double a = fabs(bus[(size_t)3 * N + i]); if (a > peak) peak = a; }
            rt_group_stop(cg, 1);
            rt_render(cg, bus, N, &tg);
            double step_max = fabs(bus[(size_t)3 * N + 0] - prev_last);
            for (int i = 1; i < N; ++i) {
                double s = fabs(bus[(size_t)3 * N + i] - bus[(size_t)3 * N + i - 1]);
                if (s > step_max) step_max = s;
            }
            CHECK(peak > 1e-3 && step_max < 4.0 * peak / (double)N,
                  "group stop: the stop is a one-block ramp, no discontinuity (invariant 4)");
            CHECK(chan_energy(3) > b3 * 0.2 && chan_energy(3) < b3 * 0.9,
                  "group stop: the fade block is a partial level, not a hard cut");

            rt_render(cg, bus, N, &tg);                  /* the fade has landed */
            CHECK(chan_energy(3) < b3 * 0.10, "group stop: the addressed group is silent");
            CHECK(chan_energy(20) > b20 * 0.9 && chan_energy(10) > b10 * 0.9,
                  "group stop: the other groups are untouched");
            CHECK(!rt_source_is_playing(cg, g1), "group stop: the member's voice ended");
            CHECK(rt_source_is_playing(cg, g2) && rt_source_is_playing(cg, g0),
                  "group stop: non-members keep playing");

            rt_source_play(cg, g1, sg, true);            /* a stopped handle stays VALID: re-play works */
            rt_commit(cg);
            for (int b = 0; b < 4; ++b) rt_render(cg, bus, N, &tg);
            CHECK(chan_energy(3) > b3 * 0.9, "group stop: a stopped source handle re-plays");

            rt_stop_all(cg);
            rt_render(cg, bus, N, &tg);
            CHECK(total_energy() > 1e-3, "stop_all: the fade block is still audible (not a hard cut)");
            rt_render(cg, bus, N, &tg);
            CHECK(total_energy() < 1e-6, "stop_all: everything is silent");
            CHECK(!rt_source_is_playing(cg, g1) && !rt_source_is_playing(cg, g2)
                  && !rt_source_is_playing(cg, g0), "stop_all: every voice ended, whatever its group");
            /* The gauge is the PREVIOUS block's count, taken at the top of the mix loop, and the
             * stop finalizes inside pause_gate partway through that same block. So the dying voices
             * are still counted for the block they die in (true of bwa_source_stop too); the gauge
             * reads 0 one block later. */
            rt_render(cg, bus, N, &tg);
            CHECK(rt_active_voices(cg) == 0, "stop_all: the active-voice gauge drops to 0");

            rt_group_stop(NULL, 0); rt_stop_all(NULL);   /* NULL core: safe no-ops (bwa_* NULL: abuse_test) */

            /* a stop is not a mixer reset: group gain / pause survive it, so a re-played scene comes
             * back at the levels the client dialed rather than silently at unity */
            rt_group_set_gain(cg, 1, 0.25f);
            rt_stop_all(cg); rt_render(cg, bus, N, &tg); rt_render(cg, bus, N, &tg);
            rt_source_play(cg, g1, sg, true); rt_commit(cg);
            for (int b = 0; b < 4; ++b) rt_render(cg, bus, N, &tg);
            CHECK(fabs(20.0 * log10(chan_energy(3) / b3) + 12.04) < 0.8,
                  "stop_all: group gain survives the stop (a stop is not a mixer reset)");

            rt_source_destroy(cg, g1); rt_source_destroy(cg, g2); rt_source_destroy(cg, g0);
            rt_commit(cg);
            rt_destroy(cg);
        }
    }

    /* group stop vs the HELD plays (the ones still waiting on an async decode). A group stop that
     * swept only VOICES left a held play in that group to start BY ITSELF the moment its decode
     * landed - a sound beginning after the caller told the group to stop. rt_stop_all always did
     * drop them; a group needed the control-side group mirror (RtCore.group), because a held play
     * has no voice to read a group from.
     *
     * DETERMINISM BY ORDERING, NOT TIMING: a reserved slot stays reserved until this test calls
     * rt_sound_publish, so every play below is GUARANTEED held and the window stays open for as
     * long as the assertions need. Nothing here waits on a decode or a clock.
     *
     * BOTH ARMS MATTER. The negative arm alone would also pass an implementation that dropped
     * EVERY held play unconditionally, so the kept group is asserted in the same publish. */
    {
        RtCore* cs = rt_create(8, 8, RATE, CH);
        CHECK(cs != NULL, "rt_create (group stop vs held plays)");
        if (cs) {
            bwa_timestamp th = { 0, 0 };
            uint32_t r1 = rt_sound_reserve(cs, err, sizeof err);   /* the stopped group's asset */
            uint32_t r2 = rt_sound_reserve(cs, err, sizeof err);   /* the kept group's asset */
            uint32_t hs = rt_source_create(cs), hk = rt_source_create(cs);
            CHECK(r1 && r2 && hs && hk, "held group: two reserved slots + two sources");
            set_pos_spk(cs, hs, 3);  rt_source_set_group(cs, hs, 1);   /* the group that gets stopped */
            set_pos_spk(cs, hk, 20); rt_source_set_group(cs, hk, 2);   /* the group that does not */
            rt_source_play(cs, hs, r1, true);      /* HELD: r1 is still an empty reserved slot */
            rt_source_play(cs, hk, r2, true);      /* HELD too */
            rt_commit(cs); render2(cs);
            /* A PRECONDITION, not coverage: it makes the level baseline below mean something. The
             * behavior it states (a held play is silent) is asserted for its own sake in the async
             * staging section further down. */
            CHECK(total_energy() < 1e-9, "held group: both plays are silent while held");

            /* An out-of-range id is ignored for held plays exactly as it is for voices. 258 is the
             * id that makes that OBSERVABLE: its low byte is 2, the KEPT group, so a range check
             * moved below the sweep (or dropped) takes hk's held play here and the positive arm
             * below goes red. An id whose low byte matched no live group could not tell. */
            rt_group_stop(cs, 258u);
            rt_group_stop(cs, 1);                  /* THE stop the held play has to obey */

            SoundData p1 = make_test_pcm(1, 8 * N, 0.5f);
            SoundData p2 = make_test_pcm(1, 8 * N, 0.5f);
            CHECK(rt_sound_publish(cs, r1, &p1), "held group: publish the stopped group's asset");
            CHECK(rt_sound_publish(cs, r2, &p2), "held group: publish the kept group's asset");
            rt_commit(cs);
            for (int b = 0; b < 4; ++b) rt_render(cs, bus, N, &th);   /* the block the decode lands in */
            const double e3_stopped = chan_energy(3);
            CHECK(!rt_source_is_playing(cs, hs),
                  "held group: the stopped group's held play never starts");
            /* the POSITIVE control, in the same publish: without it, dropping every held play
             * whatever its group would pass every assertion above */
            CHECK(rt_source_is_playing(cs, hk),
                  "held group: a held play in ANOTHER group is untouched and starts");
            CHECK(chan_energy(20) > 0.1, "held group: ...and is audible");

            /* ...and not later either. Keep pumping well past the adoption: the held table is
             * scanned at every publish, and a re-issue on any later pump would show up here.
             * is_playing is the exact reading, so there is no energy twin of this line: an energy
             * comparison against e3_stopped can only go red for a LATE start, which is the case
             * this very assertion already decides. */
            for (int b = 0; b < 8; ++b) { rt_commit(cs); rt_render(cs, bus, N, &th); }
            CHECK(!rt_source_is_playing(cs, hs), "held group: ...and it does not start later either");

            /* Calibrate the silence. A stopped source handle stays valid, so re-play the SAME
             * source on the SAME asset: channel 3 lighting up now is what proves it was really
             * silent above rather than merely aimed somewhere channel 3 cannot hear. The re-play
             * line itself is a PRECONDITION - if it failed, the reference below would be junk. */
            rt_source_stop(cs, hk);
            rt_source_play(cs, hs, r1, true);
            rt_commit(cs);
            for (int b = 0; b < 4; ++b) rt_render(cs, bus, N, &th);
            const double e3_replay = chan_energy(3);
            CHECK(rt_source_is_playing(cs, hs) && e3_replay > 0.1,
                  "held group: the same source re-plays the same asset");
            CHECK(e3_stopped < e3_replay * 0.15,
                  "held group: ...so the dropped play really was silent, not just quiet");

            /* A RECYCLED slot must not inherit its predecessor's group, or a group stop would sweep
             * held plays the new owner never put in that group. The free-list is LIFO, so the
             * destroy below hands this exact slot straight back. */
            rt_source_set_group(cs, hs, 5);
            rt_source_destroy(cs, hs);
            uint32_t hn = rt_source_create(cs);
            CHECK(hn != 0 && BWA_H_IDX(hn) == BWA_H_IDX(hs), "held group: the recycled slot came back");
            set_pos_spk(cs, hn, 3);                /* left in group 0: never told a group at all */
            uint32_t r3 = rt_sound_reserve(cs, err, sizeof err);
            rt_source_play(cs, hn, r3, true);      /* HELD */
            rt_commit(cs); render2(cs);
            rt_group_stop(cs, 5);                  /* the PREVIOUS occupant's group */
            SoundData p3 = make_test_pcm(1, 8 * N, 0.5f);
            CHECK(rt_sound_publish(cs, r3, &p3), "held group: publish for the recycled slot");
            rt_commit(cs);
            for (int b = 0; b < 4; ++b) rt_render(cs, bus, N, &th);
            CHECK(rt_source_is_playing(cs, hn),
                  "held group: a recycled slot does not inherit its predecessor's group");

            /* The group also travels inside rt_source_apply_cfg (bwa_source_apply, the bulk path
             * every binding uses at create), so the mirror has to move there too. Otherwise a
             * source configured in bulk is invisible to the held-play sweep while its VOICE stops
             * normally - the worst shape of this bug, since it only shows on async assets. */
            uint32_t ha = rt_source_create(cs);
            CHECK(ha != 0, "held group: apply_cfg source");
            RtSrcCfg acfg; memset(&acfg, 0, sizeof acfg);
            acfg.gain = 1.f; acfg.pitch = 1.f; acfg.group = 3;
            rt_source_apply_cfg(cs, ha, &acfg);
            set_pos_spk(cs, ha, 3);
            uint32_t r4 = rt_sound_reserve(cs, err, sizeof err);
            rt_source_play(cs, ha, r4, true);      /* HELD */
            rt_commit(cs); render2(cs);
            rt_group_stop(cs, 3);
            SoundData p4 = make_test_pcm(1, 8 * N, 0.5f);
            CHECK(rt_sound_publish(cs, r4, &p4), "held group: publish for the apply_cfg source");
            rt_commit(cs);
            for (int b = 0; b < 4; ++b) rt_render(cs, bus, N, &th);
            CHECK(!rt_source_is_playing(cs, ha),
                  "held group: a group set through rt_source_apply_cfg is swept too");

            rt_source_destroy(cs, ha);
            rt_source_destroy(cs, hn); rt_source_destroy(cs, hk);
            rt_commit(cs);
            rt_destroy(cs);
        }
    }

    /* ROLLBACK on a full command ring. rt_group_stop pushes FIRST and only then drops the held
     * plays, for the reason rt_stop_all states: a refused push means the stop never reaches the
     * audio thread, and clearing first would leave a half-effect (voices still playing, pending
     * plays silently gone) that the caller has no way to see. So a refused group stop is a whole
     * no-op, held plays included. */
    {
        RtCore* cf = rt_create(8, 8, RATE, CH);
        CHECK(cf != NULL, "rt_create (group stop, full ring)");
        if (cf) {
            bwa_timestamp tf = { 0, 0 };
            uint32_t rf = rt_sound_reserve(cf, err, sizeof err);
            uint32_t hf = rt_source_create(cf);
            CHECK(rf && hf, "full ring: reserve + source");
            set_pos_spk(cf, hf, 3);
            rt_source_set_group(cf, hf, 1);
            rt_source_play(cf, hf, rf, true);      /* HELD */
            rt_commit(cf); render2(cf);            /* drained: the ring starts empty */

            /* Fill it. The count is deliberately past any plausible RING_CAP, and the refusal is
             * then CHECKED rather than assumed - a ring that silently grew would turn the whole
             * block into a test of the ordinary path. rt_source_create_stream reports a full ring
             * before it touches anything else, so the probe costs nothing. */
            for (int i = 0; i < 6000; ++i) rt_source_set_gain(cf, hf, 0.5f);
            CHECK(rt_source_create_stream(cf, err, sizeof err) == 0, "full ring: the ring really is full");

            rt_group_stop(cf, 1);                  /* refused: CMD_GROUP_STOP cannot be pushed */

            for (int b = 0; b < 2; ++b) rt_render(cf, bus, N, &tf);   /* drain, so the bind can land */
            SoundData pf = make_test_pcm(1, 8 * N, 0.5f);
            CHECK(rt_sound_publish(cf, rf, &pf), "full ring: publish under the held play");
            rt_commit(cf);
            for (int b = 0; b < 4; ++b) rt_render(cf, bus, N, &tf);
            CHECK(rt_source_is_playing(cf, hf),
                  "full ring: a refused group stop drops no held play (no half-effect)");
            CHECK(chan_energy(3) > 0.1, "full ring: ...and the play is audible");

            rt_source_destroy(cf, hf);
            rt_commit(cf);
            rt_destroy(cf);
        }
    }

    /* oneshot + stop_all: a oneshot's transient handle is engine-internal, so ONLY an
     * EVT_VOICE_ENDED ever recycles its slot. Before rt_stop_all no public call could stop one; the
     * voice-table sweep can, so the stop path has to free the slot exactly as a natural end does.
     * Fill the pool with oneshots, stop them all, and check every slot came back. */
    {
        RtCore* co = rt_create(4, 4, RATE, CH);
        CHECK(co != NULL, "rt_create (oneshot stop_all)");
        if (co && write_const_wav("bwa_rt_oneshot.wav", 0.5f, 64 * N)) {   /* long: only the stop ends it */
            uint32_t so = rt_load_sound(co, "bwa_rt_oneshot.wav", err, sizeof err);
            bwa_timestamp to = { 0, 0 };
            for (int k = 0; k < 4; ++k) CHECK(rt_play_oneshot(co, so, 1.f, 1.5f, 1.f, 0.25f), "oneshot fires");
            rt_commit(co);
            rt_render(co, bus, N, &to); rt_render(co, bus, N, &to);
            CHECK(rt_active_voices(co) == 4, "oneshot stop_all: four transient voices playing");
            rt_stop_all(co);
            rt_render(co, bus, N, &to);                  /* fade block */
            rt_render(co, bus, N, &to);                  /* finalize: slots freed, EVT_VOICE_ENDED posted */
            CHECK(total_energy() < 1e-6, "oneshot stop_all: silent");
            rt_render(co, bus, N, &to);                  /* the gauge lags one block (see stop_all above) */
            CHECK(rt_active_voices(co) == 0, "oneshot stop_all: no voice left playing");
            rt_commit(co);                               /* drains the events -> recycles the slots */
            /* the pool is free again only if every stopped oneshot acked; a leak fails this */
            for (int k = 0; k < 4; ++k) CHECK(rt_play_oneshot(co, so, 1.f, 1.5f, 1.f, 0.25f),
                                              "oneshot stop_all: the slot was recycled, not leaked");
            rt_commit(co);
            rt_destroy(co);
            remove("bwa_rt_oneshot.wav");
        } else if (co) { CHECK(0, "write oneshot wav"); rt_destroy(co); }
    }

    /* runtime channel count: a 24-speaker layout drives a 24-channel core end to end — point panning,
     * a bed decode, meters — and a canary proves NOTHING writes beyond the active channel count into
     * a capacity-sized buffer (the exact overrun class the BWA_CHANNELS->count migration must prevent). */
    {
        RtCore* c24 = rt_create(8, 4, RATE, 24);
        CHECK(c24 != NULL, "rt_create (24 ch)");
        if (c24) {
            static Layout L24; layout_default(&L24);
            L24.count = 24;                              /* the first 24 grid speakers, indices 0..23 */
            layout_compute_ref(&L24);
            rt_set_layout(c24, &L24);
            uint32_t s24 = rt_load_sound(c24, WAV, err, sizeof err);
            uint32_t h24 = rt_source_create(c24);
            rt_source_play(c24, h24, s24, true);
            rt_source_set_pos(c24, h24, L24.speakers[5].pos[0], L24.speakers[5].pos[1], L24.speakers[5].pos[2]);
            rt_commit(c24);
            static float b24[BWA_MAX_CHANNELS * N];   /* CAPACITY-sized, so the canary covers every unused plane */
            for (int i = 24 * (int)N; i < BWA_MAX_CHANNELS * (int)N; ++i) b24[i] = 123.f;   /* canary beyond channel 24 */
            bwa_timestamp t24 = { 0, 0 };
            rt_render(c24, b24, N, &t24); rt_render(c24, b24, N, &t24);
            int best = 0; double bm = -1;
            for (int ch = 0; ch < 24; ++ch) {            /* 24-wide PLANAR indexing */
                double e = 0; for (int i = 0; i < (int)N; ++i) e += fabs(b24[(size_t)ch * N + i]);
                if (e > bm) { bm = e; best = ch; }
            }
            CHECK(best == 5, "24-ch: a source at speaker 5 localizes to channel 5");
            float pk[CH];
            CHECK(rt_bus_peaks(c24, pk, CH) == 24, "24-ch: the meter readback reports 24 channels");
            const char* B24 = "bwa_rt_bed24.wav";         /* a bed too: SH->24 decode, same canary */
            if (write_ambix4_noise_wav(B24, 1.f, 0.f, 0.f, 1.f, 4 * N)) {
                uint32_t sb5 = rt_load_ambix(c24, B24, err, sizeof err);
                uint32_t hb5 = rt_source_create(c24);
                rt_source_play(c24, hb5, sb5, true);
                rt_commit(c24);
                rt_render(c24, b24, N, &t24); rt_render(c24, b24, N, &t24);
                double etot = 0; for (int i = 0; i < 24 * (int)N; ++i) etot += fabs(b24[i]);
                CHECK(etot > 0.1, "24-ch: the bed decodes onto the 24 active channels");
                rt_source_destroy(c24, hb5); rt_commit(c24);
                remove(B24);
            } else CHECK(0, "write 24-ch bed");
            int canary_ok = 1;
            for (int i = 24 * (int)N; i < BWA_MAX_CHANNELS * (int)N; ++i) if (b24[i] != 123.f) canary_ok = 0;
            CHECK(canary_ok, "24-ch: nothing writes beyond the active channel count");
            rt_source_destroy(c24, h24); rt_commit(c24);
            rt_destroy(c24);
        }
    }

    /* the channel count is fixed at rt_create: rt_set_layout REFUSES a layout of any other count and
     * keeps the old one. Without the guard an 8-ch core would take the 26-grid and pan across 8
     * of its speakers (and a 64-ch core would mix 38 zeroed speakers at the origin). */
    {
        RtCore* c8 = rt_create(8, 4, RATE, 8);
        CHECK(c8 != NULL, "rt_create (8 ch)");
        if (c8) {
            CHECK(rt_channels(c8) == 8, "8-ch: rt_channels reports the create-time count");
            static Layout L8; layout_default(&L8);
            L8.count = 8;                                /* the first 8 grid speakers */
            layout_compute_ref(&L8);
            CHECK(rt_set_layout(c8, &L8), "8-ch: an 8-speaker layout is accepted");
            static Layout L26; layout_default(&L26);
            CHECK(!rt_set_layout(c8, &L26), "8-ch: a 26-speaker layout is refused");
            CHECK(rt_channels(c8) == 8, "8-ch: the channel count is unchanged after the refusal");
            /* proof the OLD layout survived: rt_set_layout re-centers the listener on the layout's
             * ref, and L8's (the floor-level centroid, y = 0) differs from the grid's (y = 1.5). */
            float p[3] = { 0 }, q[4] = { 0 };
            rt_read_pose(c8, p, q);
            CHECK(fabsf(p[0] - L8.ref[0]) < 1e-5f && fabsf(p[1] - L8.ref[1]) < 1e-5f &&
                  fabsf(p[2] - L8.ref[2]) < 1e-5f,
                  "8-ch: the listener still sits at the 8-speaker layout's ref (old layout kept)");
            rt_destroy(c8);
        }
    }

    /* voice priority + stealing: a create on a full pool stops the lowest-priority active source */
    {
        RtCore* cs = rt_create(4, 4, RATE, CH);
        CHECK(cs != NULL, "rt_create (steal)");
        if (cs) {
            uint32_t ss = rt_load_sound(cs, WAV, err, sizeof err);
            uint32_t hh[4];
            for (int i = 0; i < 4; ++i) {
                hh[i] = rt_source_create(cs);
                rt_source_play(cs, hh[i], ss, true);
                rt_source_set_priority(cs, hh[i], i == 2 ? 10 : 200);   /* hh[2] is the expendable one */
            }
            rt_commit(cs); render2(cs);
            CHECK(rt_source_is_playing(cs, hh[2]) && rt_source_is_playing(cs, hh[0]), "4 voices fill the pool");
            uint32_t h5 = rt_source_create(cs);                        /* pool full -> steal hh[2] (priority 10) */
            CHECK(h5 != 0, "create on a full pool succeeds by stealing");
            rt_source_play(cs, h5, ss, true);
            rt_commit(cs); render2(cs);
            CHECK(!rt_source_is_playing(cs, hh[2]), "the lowest-priority voice was stolen");
            CHECK(rt_source_is_playing(cs, hh[0]) && rt_source_is_playing(cs, h5), "higher-priority + new voices survive");
            rt_destroy(cs);
        }
    }

    /* voice-steal is CLICK-FREE: the stolen voice fades out over one block on its own slot (the new
     * source starts on a reserve slot), instead of a hard cut. Pool of 1 isolates it; the stealing
     * source is created but NOT played, so the steal block contains only the victim's fade. */
    {
        RtCore* cf = rt_create(1, 4, RATE, CH);
        if (cf) {
            bwa_timestamp ts0 = { 0, 0 };
            uint32_t sf = rt_load_sound(cf, WAV, err, sizeof err);   /* WAV = constant 1.0 */
            uint32_t a = rt_source_create(cf);
            rt_source_play(cf, a, sf, true);
            rt_source_set_priority(cf, a, 10);
            rt_commit(cf); render2(cf);
            double e_full = total_energy();
            CHECK(e_full > 1e-6, "steal fade: baseline voice audible");
            uint32_t b = rt_source_create(cf);                       /* pool full (1) -> steal a; leave b unplayed */
            CHECK(b != 0, "steal fade: create-on-full succeeds by stealing");
            rt_commit(cf);
            rt_render(cf, bus, N, &ts0);  double e_fade  = total_energy();   /* the steal block: a fades */
            rt_render(cf, bus, N, &ts0);  double e_after = total_energy();   /* next block: a gone, b silent */
            CHECK(e_fade > 0.05 * e_full, "steal fade: the stolen voice fades, not a hard cut to silence");
            CHECK(e_fade < e_full,        "steal fade: fading DOWN, not still full");
            CHECK(e_after < 1e-6,         "steal fade: silent the block after the fade completes");
            rt_destroy(cf);
        }
    }

    /* sample-accurate scheduled play: a voice is held silent until its start_sample, then fires */
    {
        RtCore* cp = rt_create(4, 4, RATE, CH);
        CHECK(cp != NULL, "rt_create (schedule)");
        if (cp) {
            uint32_t sp = rt_load_sound(cp, WAV, err, sizeof err);
            uint32_t h  = rt_source_create(cp);
            rt_source_set_pos(cp, h, 1.f, 0.f, 1.f);
            rt_source_play_at(cp, h, sp, true, (uint64_t)3 * N);    /* start at the 4th block */
            rt_commit(cp);
            double pre = 0; uint64_t pos = 0;
            for (int blk = 0; blk < 3; ++blk) {                    /* blocks spanning [0, 3N): held silent */
                bwa_timestamp ts = { pos, 0 };
                rt_render(cp, bus, N, &ts);
                pre += total_l2();
                pos += N;
            }
            CHECK(pre < 1e-6, "scheduled voice is silent before its start_sample");
            CHECK(rt_source_get_position(cp, h) == 0, "position reads 0 while the scheduled start holds");
            bwa_timestamp ts3 = { pos, 0 };                          /* pos == 3N: the voice fires here */
            rt_render(cp, bus, N, &ts3);
            CHECK(total_l2() > 1e-3, "scheduled voice fires at its start_sample");
            CHECK(rt_source_get_position(cp, h) == (uint64_t)N, "position starts counting at the scheduled start");
            CHECK(rt_dsp_time(cp) == (uint64_t)3 * N, "rt_dsp_time tracks the device sample clock");
            /* device clock pair (rt_get_clock): every render above carried system_time_ns == 0
             * (no host stamp), so no pair exists yet; a stamped block publishes exactly its
             * (sample, time); an unstamped one KEEPS the last valid pair rather than clobbering it */
            uint64_t cs = 1, ct = 1;
            CHECK(!rt_get_clock(cp, &cs, &ct), "no clock pair before a host-stamped block renders");
            bwa_timestamp tsc = { (uint64_t)4 * N, 123456789ull };
            rt_render(cp, bus, N, &tsc);
            CHECK(rt_get_clock(cp, &cs, &ct) && cs == (uint64_t)4 * N && ct == 123456789ull,
                  "the clock pair publishes the sink's (sample, host-time) stamp");
            bwa_timestamp tsc2 = { (uint64_t)5 * N, 0 };            /* driver dropped kSystemTimeValid */
            rt_render(cp, bus, N, &tsc2);
            CHECK(rt_get_clock(cp, &cs, &ct) && cs == (uint64_t)4 * N && ct == 123456789ull,
                  "an unstamped block keeps the last valid pair");
            bwa_timestamp tsc3 = { (uint64_t)6 * N, 223456789ull };
            rt_render(cp, bus, N, &tsc3);
            CHECK(rt_get_clock(cp, &cs, &ct) && cs == (uint64_t)6 * N && ct == 223456789ull,
                  "the pair tracks each stamped block");
            rt_destroy(cp);
        }
    }

    /* clock drift model (rt_get_clock_model): the device-vs-host SLOPE, fitted over the same block
     * stamps. Drive a host clock deliberately out of step with the sample clock and the fit must
     * recover the ppm — this is what makes a minutes-long extrapolation hold instead of walking off
     * at the nominal rate. `drift` is extra host seconds per sample, so the device runs SLOW against
     * the host and ppm comes out negative: rate_hz = RATE / (1 + drift). */
    {
        RtCore* cd = rt_create(4, 4, RATE, CH);
        CHECK(cd != NULL, "rt_create (clock model)");
        if (cd) {
            const double   drift = 1e-5;                  /* -9.9999 ppm */
            const uint64_t epoch = 1000000000ull;         /* nonzero host epoch (time 0 reads as unstamped) */
            RtClockFit f;
            CHECK(!rt_get_clock_model(cd, &f), "no clock model before a stamped block renders");

            uint64_t k = 0;
            #define STAMP_BLOCK(cc, kk, dd) do {                                                  \
                bwa_timestamp t_;                                                                 \
                t_.sample_pos     = (kk) * N;                                                     \
                t_.system_time_ns = epoch + (uint64_t)((double)((kk) * N) / (double)RATE          \
                                                       * (1.0 + (dd)) * 1e9 + 0.5);               \
                rt_render((cc), bus, N, &t_);                                                     \
            } while (0)

            for (; k < 100; ++k) STAMP_BLOCK(cd, k, drift);          /* ~0.53 s: under the min span */
            CHECK(!rt_get_clock_model(cd, &f), "clock model withholds a slope until it has ~1 s of span");
            for (; k < 1200; ++k) STAMP_BLOCK(cd, k, drift);         /* ~6.4 s */

            CHECK(rt_get_clock_model(cd, &f), "clock model publishes once the fit has span");
            CHECK(fabs(f.ppm + 9.9999) < 0.05, "clock model recovers the drift in ppm");
            CHECK(fabs(f.rate_hz - (double)RATE / (1.0 + drift)) < 0.01, "clock model fits the device rate");
            CHECK(f.ppm_sigma > 0.0 && f.ppm_sigma < 0.5, "clock model reports a tight standard error on clean stamps");
            CHECK(f.jitter_ns >= 0.0 && f.jitter_ns < 5.0, "clock model reports near-zero jitter on clean stamps");
            CHECK(f.span_s > 5.0 && f.span_s < 7.0, "clock model reports its accumulated span");
            CHECK(f.stamps > 1000, "clock model counts the stamps behind the fit");

            /* a restart re-bases the device sample position while the host clock runs on: fitting a
             * line through that jump would report fiction, so the fit reseeds and goes quiet */
            bwa_timestamp restart = { 0, epoch + 20000000000ull };
            rt_render(cd, bus, N, &restart);
            CHECK(!rt_get_clock_model(cd, &f), "a re-based sample position reseeds the fit");

            /* ...and it re-converges on the new run's slope, not a blend with the old one */
            const double drift2 = 2e-5;                              /* -19.9996 ppm */
            for (k = 0; k < 1200; ++k) {
                bwa_timestamp t2;
                t2.sample_pos     = k * N;
                t2.system_time_ns = epoch + 20000000000ull
                                  + (uint64_t)((double)(k * N) / (double)RATE * (1.0 + drift2) * 1e9 + 0.5);
                rt_render(cd, bus, N, &t2);
            }
            CHECK(rt_get_clock_model(cd, &f) && fabs(f.ppm + 19.9996) < 0.05,
                  "the reseeded fit converges on the new run's drift");

            /* jitter_ns is a real measurement, not a rounding artifact: hold the rate at nominal and
             * dither the host stamp by a 4 us square wave (rms 2 us about its mean). The slope must
             * survive it — white stamp noise averages out over a thousand blocks — while jitter_ns
             * reports it. This is the assertion the closed-form residual could not pass. */
            const uint64_t ep3 = epoch + 40000000000ull;
            bwa_timestamp restart2 = { 0, ep3 };
            rt_render(cd, bus, N, &restart2);
            for (k = 0; k < 1200; ++k) {
                bwa_timestamp t3;
                t3.sample_pos     = k * N;
                t3.system_time_ns = ep3 + (uint64_t)((double)(k * N) / (double)RATE * 1e9 + 0.5)
                                  + ((k & 1) ? 4000ull : 0ull);
                rt_render(cd, bus, N, &t3);
            }
            CHECK(rt_get_clock_model(cd, &f), "clock model publishes through stamp jitter");
            CHECK(fabs(f.jitter_ns - 2000.0) < 200.0, "jitter_ns measures the injected stamp jitter");
            CHECK(fabs(f.ppm) < 0.5, "the slope survives white stamp jitter");
            #undef STAMP_BLOCK
            rt_destroy(cd);
        }
    }

    /* streaming: a streamed sound feeds the mixer through the background ring (the standalone ring
     * mechanics are covered by stream_test; here we verify the rt integration produces audio). */
    {
        RtCore* cst = rt_create(4, 4, RATE, CH);
        CHECK(cst != NULL, "rt_create (stream)");
        if (cst) {
            uint32_t ss = rt_load_sound_streaming(cst, WAV, err, sizeof err);
            CHECK(ss != 0, err[0] ? err : "rt_load_sound_streaming");
            if (ss) {
                uint32_t h = rt_source_create(cst);
                rt_source_set_pos(cst, h, 1.f, 0.f, 1.f);
                rt_source_play(cst, h, ss, true);   /* loop a short file */
                rt_commit(cst);
                os_sleep_ms(60);                          /* let the streaming thread fill the ring */
                double e = 0;
                for (int blk = 0; blk < 30; ++blk) { render2(cst); e += total_l2(); }
                CHECK(e > 1e-3, "streamed voice produces audio through the mixer");
            }
            rt_destroy(cst);
        }
    }

    /* push (procedural) source: caller-pushed PCM plays through the full mix path; an underrun
     * renders silence WITHOUT ending the voice or losing the caller's place; push_end drains then
     * ends; the internal sound slot retires with the source handle (cycles don't exhaust tables). */
    {
        RtCore* cps = rt_create(4, 4, RATE, CH);
        CHECK(cps != NULL, "rt_create (push)");
        if (cps) {
            char perr[256] = {0};
            uint32_t h = rt_source_create_stream(cps, perr, sizeof perr);
            CHECK(h != 0, perr[0] ? perr : "rt_source_create_stream");
            CHECK(rt_source_is_push(cps, h), "push source reads as push");
            /* the play is still queued (no render yet) — a pending play must READ as playing, or the
             * documented create->push->push_end->poll->destroy flow drops the clip in the first-block
             * window (the poll sees false, the caller destroys early) */
            CHECK(rt_source_is_playing(cps, h), "push: pending play reads as playing before the first block");
            rt_source_set_pos(cps, h, 1.f, 0.f, 1.f);
            rt_commit(cps);
            render2(cps);                                       /* binds + consumes an EMPTY ring */
            CHECK(total_l2() < 1e-9, "push: silent before any data (underrun, not garbage)");
            CHECK(rt_source_is_playing(cps, h), "push: an empty ring does not end the voice");
            CHECK(rt_source_get_position(cps, h) == 0, "push: position 0 before any data arrives");

            float pblk[2 * N];
            for (int i = 0; i < 2 * N; ++i) pblk[i] = 0.5f;
            uint32_t space = rt_source_push_space(cps, h);
            CHECK(space >= 2 * N, "push: space available");
            CHECK(rt_source_push(cps, h, pblk, 2 * N) == 2 * N, "push accepts two blocks");
            CHECK(rt_source_push_space(cps, h) == space - 2 * N, "push: space accounts for the pushed frames");
            render2(cps);                                       /* consumes both pushed blocks */
            CHECK(total_l2() > 1e-3, "pushed audio reaches the bus");
            bwa_timestamp pts = { 0, 0 };
            rt_render(cps, bus, N, &pts);
            CHECK(total_l2() < 1e-9, "underrun after the pushed data: silence again");
            CHECK(rt_source_is_playing(cps, h), "underrun does not end the voice");
            CHECK(rt_source_get_position(cps, h) == (uint64_t)2 * N,
                  "push: position counts frames CONSUMED — an underrun slips it, never advances it");
            /* That silence is a STARVE, and it has to be countable: it sounds identical to the end
               of an asset, which is exactly why bwa_health separates the two. The empty-ring render
               above is one too, so the count is simply nonzero rather than pinned. */
            CHECK(rt_stream_starves(cps) > 0, "an empty ring counts as a stream starve");

            /* data-driven clock: audio pushed after an underrun still plays (nothing was skipped) */
            CHECK(rt_source_push(cps, h, pblk, N) == N, "push after an underrun");
            rt_source_push_end(cps, h);
            CHECK(rt_source_push(cps, h, pblk, N) == 0, "push after push_end is refused");
            CHECK(rt_source_push_space(cps, h) == 0, "space is 0 after push_end");
            rt_render(cps, bus, N, &pts);                       /* the tail drains this block */
            CHECK(total_l2() > 1e-3, "the tail pushed after the underrun still plays");
            rt_render(cps, bus, N, &pts);
            CHECK(!rt_source_is_playing(cps, h), "voice ends once the pushed data drains");

            /* rebinding a push source to a loaded asset is refused (the ring is the content) */
            uint32_t sq = rt_load_sound(cps, WAV, err, sizeof err);
            CHECK(sq != 0, "push: load asset for the rebind-refusal check");   /* sq==0 would pass vacuously */
            rt_source_play(cps, h, sq, true);
            render2(cps);
            CHECK(total_l2() < 1e-9, "rt_source_play on a push source is refused");

            /* handle death retires the internal sound: 8 create/destroy cycles through a 4-slot
             * sound table only pass if each destroy recycles its slot (retire-ack per cycle) */
            rt_source_destroy(cps, h);
            CHECK(rt_source_push(cps, h, pblk, N) == 0, "push on a destroyed handle is dropped");
            CHECK(!rt_source_is_playing(cps, h), "destroyed push handle reads not playing");
            render2(cps); rt_commit(cps);                       /* retire lands; the ack drains on commit */
            for (int k = 0; k < 8; ++k) {
                uint32_t hk = rt_source_create_stream(cps, perr, sizeof perr);
                CHECK(hk != 0, "push sound slots recycle across create/destroy cycles");
                if (!hk) break;
                rt_source_destroy(cps, hk);
                render2(cps); rt_commit(cps);
            }

            /* stop ENDS a push source one-way (like push_end): a stopped push voice cannot re-arm
             * (play is refused), so pushes must be refused too — not silently swallowed forever */
            uint32_t hst = rt_source_create_stream(cps, perr, sizeof perr);
            CHECK(hst != 0, "push: create for the stop test");
            if (hst) {
                CHECK(rt_source_push(cps, hst, pblk, N) == N, "push: feed before stop");
                rt_source_stop(cps, hst);
                CHECK(rt_source_push(cps, hst, pblk, N) == 0, "push after stop is refused (stop ends the stream)");
                CHECK(rt_source_push_space(cps, hst) == 0, "push: no space after stop");
                render2(cps);
                CHECK(!rt_source_is_playing(cps, hst), "stop finalizes the push voice");
                rt_source_destroy(cps, hst);
                render2(cps); rt_commit(cps);
            }
            rt_destroy(cps);
        }
    }

    /* steal reaps a DRAINED push source (playing=false after push_end, handle still held — every push
     * source's normal terminal state): the steal must finalize + ack immediately (there is no fade to
     * wait for), recycling the voice slot AND retiring the internal sound. Without that the control
     * side waits forever (stealing[] sticks) and the sound/stream slots leak. */
    {
        RtCore* cs = rt_create(4, 4, RATE, CH);
        CHECK(cs != NULL, "rt_create (steal-push)");
        if (cs) {
            char perr[256] = {0};
            float blk[N]; for (int i = 0; i < N; ++i) blk[i] = 0.25f;
            uint32_t hs[4] = {0};
            for (int i = 0; i < 4; ++i) {
                hs[i] = rt_source_create_stream(cs, perr, sizeof perr);
                CHECK(hs[i] != 0, "steal-push: fill the pool");
                if (!hs[i]) break;
                rt_source_push(cs, hs[i], blk, N);
                rt_source_push_end(cs, hs[i]);
            }
            render2(cs); render2(cs);                       /* bind, play the block, drain, end */
            for (int i = 0; i < 4; ++i) CHECK(!rt_source_is_playing(cs, hs[i]), "steal-push: victim drained");
            /* the user pool (4) is full of drained-but-held push sources: this create must steal one */
            uint32_t hn = rt_source_create(cs);
            CHECK(hn != 0, "steal-push: create steals a drained victim");
            render2(cs);                                    /* CMD_SRC_STEAL -> immediate EVT (victim silent) */
            rt_commit(cs);                                  /* ack: victim recycles, its internal sound retires */
            render2(cs); rt_commit(cs);                     /* retire-ack: the ring closes, the slot frees */
            int live = 0; for (int i = 0; i < 4; ++i) live += rt_source_is_push(cs, hs[i]) ? 1 : 0;
            CHECK(live == 3, "steal-push: exactly one drained victim recycled");
            /* the victim's sound slot must be free again: a new push source fits the 4-slot table
             * (it steals another drained victim for the VOICE and needs the freed SOUND slot) */
            uint32_t hp2 = rt_source_create_stream(cs, perr, sizeof perr);
            CHECK(hp2 != 0, "steal-push: the steal retired the internal sound (slot reusable)");
            rt_destroy(cs);
        }
    }

    /* steal of a PLAYING push source rides the fade path: stopping=2 -> fade -> EVT_VOICE_ENDED ->
     * push_sound_release. Same contract as the drained case, different audio-side route. */
    {
        RtCore* cp = rt_create(4, 4, RATE, CH);
        CHECK(cp != NULL, "rt_create (steal-playing-push)");
        if (cp) {
            char perr[256] = {0};
            float blk[N]; for (int i = 0; i < N; ++i) blk[i] = 0.25f;
            uint32_t hs[4] = {0};
            for (int i = 0; i < 4; ++i) {
                hs[i] = rt_source_create_stream(cp, perr, sizeof perr);
                CHECK(hs[i] != 0, "steal-playing: fill the pool");
                if (!hs[i]) break;
                for (int k = 0; k < 16; ++k) rt_source_push(cp, hs[i], blk, N);   /* deep buffer: stays playing */
            }
            render2(cp);                                    /* bind + consume; everything still playing */
            for (int i = 0; i < 4; ++i) CHECK(rt_source_is_playing(cp, hs[i]), "steal-playing: victims live");
            uint32_t hn = rt_source_create(cp);             /* full pool: steals a PLAYING push source */
            CHECK(hn != 0, "steal-playing: create steals");
            render2(cp);                                    /* block 1 fades the victim, block 2 finalizes + EVT */
            rt_commit(cp);                                  /* ack: recycle + internal sound retires */
            render2(cp); rt_commit(cp);                     /* retire-ack: ring closes, slot frees */
            int live = 0; for (int i = 0; i < 4; ++i) live += rt_source_is_push(cp, hs[i]) ? 1 : 0;
            CHECK(live == 3, "steal-playing: exactly one victim recycled through the fade");
            uint32_t hp3 = rt_source_create_stream(cp, perr, sizeof perr);
            CHECK(hp3 != 0, "steal-playing: the faded steal retired the internal sound");
            rt_destroy(cp);
        }
    }

    /* a push-source death whose internal CMD_SOUND_RETIRE hits a FULL command ring must park the
     * retire and re-try at drain_events — not drop it (the handle is internal; nobody else can retry,
     * so a drop leaks the sound slot + stream ring for the engine's lifetime). The pad sweep walks the
     * ring fill across the boundary (RING_CAP = 4096 in rt.c; create_stream = 2 cmds, destroy = 1, the
     * retire is the +1 that lands on the full ring at one pad in the sweep). */
    {
        RtCore* cf = rt_create(4, 4, RATE, CH);
        CHECK(cf != NULL, "rt_create (parked retire)");
        if (cf) {
            char perr[256] = {0};
            for (int pad = 4090; pad <= 4098; ++pad) {
                uint32_t hp = rt_source_create_stream(cf, perr, sizeof perr);
                CHECK(hp != 0, "parked retire: create_stream");
                if (!hp) break;
                for (int i = 0; i < pad; ++i) rt_source_set_pos(cf, hp, 0.f, 0.f, 1.f);
                rt_source_destroy(cf, hp);                  /* one pad lands the retire on a full ring */
                render2(cf); rt_commit(cf);                 /* drain; a parked retire re-enqueues here */
                render2(cf); rt_commit(cf);                 /* retire-ack: ring closes, sound slot frees */
                if (rt_source_is_push(cf, hp)) {            /* ring was dead-full: the DESTROY itself was
                                                             * dropped (documented no-op) — retry it */
                    rt_source_destroy(cf, hp);
                    render2(cf); rt_commit(cf); render2(cf); rt_commit(cf);
                }
            }
            /* nothing leaked across the sweep: all 4 sound slots must be allocatable AT ONCE */
            uint32_t hk[4] = {0};
            for (int k = 0; k < 4; ++k) {
                hk[k] = rt_source_create_stream(cf, perr, sizeof perr);
                CHECK(hk[k] != 0, "parked retire: no sound/stream slot leaked across the sweep");
            }
            for (int k = 0; k < 4; ++k) if (hk[k]) rt_source_destroy(cf, hk[k]);
            render2(cf); rt_commit(cf); render2(cf); rt_commit(cf);
            rt_destroy(cf);
        }
    }

    /* pause/resume + seek: the gate ramps to silence, the playhead freezes, seeks land click-free */
    {
        RtCore* cq = rt_create(4, 4, RATE, CH);
        CHECK(cq != NULL, "rt_create (pause/seek)");
        if (cq && write_const_wav("bwa_rt_seek.wav", 0.8f, 5 * N)) {   /* finite, non-loop: 5 blocks of content */
            uint32_t sq = rt_load_sound(cq, "bwa_rt_seek.wav", err, sizeof err);
            uint32_t h  = rt_source_create(cq);
            rt_source_set_pos(cq, h, 1.f, 0.f, 1.f);
            bwa_timestamp ts = { 0, 0 };
            rt_source_play(cq, h, sq, false);
            rt_commit(cq);
            rt_render(cq, bus, N, &ts);                    /* block 1 of 5 plays */
            CHECK(total_l2() > 1e-3, "voice audible before pause");
            CHECK(rt_source_get_position(cq, h) == (uint64_t)N, "position tracks the playhead");
            rt_source_set_paused(cq, h, true);
            rt_render(cq, bus, N, &ts);                    /* ramp-out block (consumes block 2) */
            rt_render(cq, bus, N, &ts);
            CHECK(total_l2() < 1e-9, "paused voice is silent");
            CHECK(rt_source_is_playing(cq, h), "a paused voice still reads as playing");
            CHECK(rt_source_get_position(cq, h) == (uint64_t)2 * N, "position freezes where the pause ramp landed");
            for (int b = 0; b < 10; ++b) rt_render(cq, bus, N, &ts);   /* 10N frames >> the 3N remaining */
            CHECK(rt_source_get_position(cq, h) == (uint64_t)2 * N, "position stays frozen across paused blocks");
            rt_source_set_paused(cq, h, false);
            rt_render(cq, bus, N, &ts);                    /* ramp back in: block 3 of 5 */
            CHECK(total_l2() > 1e-3, "resume continues from the frozen position (nothing consumed while paused)");
            CHECK(rt_source_get_position(cq, h) == (uint64_t)3 * N, "position resumes from the frozen point");
            rt_source_seek(cq, h, (uint64_t)4 * N);        /* jump to the last block of content */
            rt_render(cq, bus, N, &ts);                    /* ramp-out */
            rt_render(cq, bus, N, &ts);                    /* seek lands: plays [4N, 5N) ramping in */
            CHECK(total_l2() > 1e-3, "seek lands and plays the target region");
            CHECK(rt_source_get_position(cq, h) == (uint64_t)5 * N, "position followed the seek through the target region");
            rt_render(cq, bus, N, &ts);                    /* past the end: the non-loop voice ends */
            CHECK(total_l2() < 1e-9, "silence after the seeked tail");
            CHECK(!rt_source_is_playing(cq, h), "seeking near the end ends the non-loop voice on time");
            CHECK(rt_source_get_position(cq, h) == (uint64_t)5 * N, "a finished voice keeps its final position");
            /* loop wrap + stale handle: 6N frames through a 5N looped sound lands one block past the seam */
            uint32_t h2 = rt_source_create(cq);
            rt_source_set_pos(cq, h2, 1.f, 0.f, 1.f);
            rt_source_play(cq, h2, sq, true);
            rt_commit(cq);
            for (int b = 0; b < 6; ++b) rt_render(cq, bus, N, &ts);
            CHECK(rt_source_get_position(cq, h2) == (uint64_t)N, "a looped position wraps at the sound length");
            rt_source_destroy(cq, h2);
            rt_render(cq, bus, N, &ts);
            CHECK(rt_source_get_position(cq, h2) == 0, "a destroyed handle's position reads 0");

            /* The same destroy WITHOUT an intervening block. The assertion just above renders first,
             * so the audio thread has already consumed CMD_SRC_DESTROY and republished a zero — it
             * cannot see a readback that trusts the stale publish, and for that reason it passed
             * against the bug. Here the last published word still names this handle and still
             * carries its generation, so only the control-side liveness gate can answer.
             * The voice is driven 3 blocks in first so the margin is real: a readback that trusts
             * the publish reports 3N, never a 0 it arrived at by accident. */
            uint32_t h3 = rt_source_create(cq);
            rt_source_set_pos(cq, h3, 1.f, 0.f, 1.f);
            rt_source_play(cq, h3, sq, true);          /* looping, so it cannot end on its own */
            rt_commit(cq);
            for (int b = 0; b < 3; ++b) rt_render(cq, bus, N, &ts);
            CHECK(rt_source_get_position(cq, h3) == (uint64_t)3 * N,
                  "a live voice's position advances with the rendered blocks");
            CHECK(rt_source_is_playing(cq, h3), "...and that live voice reads as playing");
            rt_source_destroy(cq, h3);                 /* no render: the publish still names h3 */
            CHECK(rt_source_get_position(cq, h3) == 0,
                  "a destroyed handle's position reads 0 BEFORE the next block");
            CHECK(!rt_source_is_playing(cq, h3),
                  "a destroyed handle reads not-playing before the next block");
            CHECK(!rt_source_is_playing(cq, h3) && rt_source_get_position(cq, h3) == 0,
                  "the two readbacks agree about a dead handle");
            rt_render(cq, bus, N, &ts);                /* let the audio thread retire the slot */

            /* The contract the gate must NOT break: a voice that ENDED naturally still owns its
             * handle, so it keeps reporting its final cursor. Same read with no render in between,
             * to prove the gate lets a live-but-finished handle through rather than passing only
             * because a block happened to run. 5N of content, non-loop. */
            uint32_t h4 = rt_source_create(cq);
            rt_source_set_pos(cq, h4, 1.f, 0.f, 1.f);
            rt_source_play(cq, h4, sq, false);
            rt_commit(cq);
            for (int b = 0; b < 7; ++b) rt_render(cq, bus, N, &ts);   /* 7N > the 5N of content */
            CHECK(!rt_source_is_playing(cq, h4), "the non-loop voice ended");
            CHECK(rt_source_get_position(cq, h4) == (uint64_t)5 * N,
                  "a voice that ENDED but was not destroyed keeps reporting its final position");
            rt_source_destroy(cq, h4);
            CHECK(rt_source_get_position(cq, h4) == 0,
                  "...and reads 0 once that same handle is destroyed");
            rt_render(cq, bus, N, &ts);
            rt_destroy(cq);
            remove("bwa_rt_seek.wav");
        } else if (cq) { CHECK(0, "write seek wav"); rt_destroy(cq); }
    }

    /* loop REGION (rt_source_play_loop / the intro->loop pattern): playback starts at 0, plays the
     * intro once, then wraps at loop_end back to loop_beg — NOT to 0 and NOT at the clip end. A 5N
     * const sound, body region [N, 3N). */
    {
        RtCore* cr = rt_create(4, 4, RATE, CH);
        CHECK(cr != NULL, "rt_create (loop region)");
        if (cr && write_const_wav("bwa_rt_loopreg.wav", 0.7f, 5 * N)) {
            uint32_t sr = rt_load_sound(cr, "bwa_rt_loopreg.wav", err, sizeof err);
            uint32_t h  = rt_source_create(cr);
            rt_source_set_pos(cr, h, 1.f, 0.f, 1.f);
            bwa_timestamp ts = { 0, 0 };
            rt_source_play_loop(cr, h, sr, (uint64_t)N, (uint64_t)(3 * N));   /* body loops [N, 3N) */
            rt_commit(cr);
            rt_render(cr, bus, N, &ts);                                       /* intro: cursor 0 -> N */
            CHECK(rt_source_get_position(cr, h) == (uint64_t)N, "region: intro plays from frame 0");
            rt_render(cr, bus, N, &ts);                                       /* N -> 2N */
            rt_render(cr, bus, N, &ts);                                       /* 2N -> 3N (reaches loop_end) */
            CHECK(rt_source_get_position(cr, h) == (uint64_t)(3 * N), "region: cursor reaches loop_end");
            rt_render(cr, bus, N, &ts);                                       /* wraps to loop_beg (N), then N -> 2N */
            CHECK(rt_source_get_position(cr, h) == (uint64_t)(2 * N),
                  "region: wraps to loop_beg (=> 2N), not to 0 (would read N) nor to the clip end");
            for (int b = 0; b < 20; ++b) rt_render(cr, bus, N, &ts);         /* many wraps: stays confined */
            uint64_t p = rt_source_get_position(cr, h);
            CHECK(p >= (uint64_t)N && p <= (uint64_t)(3 * N), "region: cursor never leaves [loop_beg, loop_end]");
            CHECK(rt_source_is_playing(cr, h), "region: a looped region never ends");
            rt_destroy(cr);
            remove("bwa_rt_loopreg.wav");
        } else if (cr) { CHECK(0, "write loop-region wav"); rt_destroy(cr); }
    }

    /* PLAY REGION (rt_source_set_region), set on an already-playing voice. Same two fields the
     * play-time loop region resolves into, so the tests sit together: a NON-looping voice must END at
     * the region end (early, and reported like any completion), a LOOPING one must wrap to the region
     * start, a seek must land INSIDE the region, and a degenerate pair must be refused rather than
     * reinterpreted. A 5N const sound throughout, so an end is only ever the region doing it. */
    {
        RtCore* cg = rt_create(4, 4, RATE, CH);
        CHECK(cg != NULL, "rt_create (play region)");
        if (cg && write_const_wav("bwa_rt_region.wav", 0.6f, 5 * N)) {
            uint32_t sg = rt_load_sound(cg, "bwa_rt_region.wav", err, sizeof err);
            bwa_timestamp ts = { 0, 0 };
            /* (a) non-looping: the region end ends the voice, three blocks early. The control voice
             *     (same asset, no region) is what makes this a real assertion rather than a race. */
            uint32_t h  = rt_source_create(cg);
            uint32_t hc = rt_source_create(cg);
            rt_source_set_pos(cg, h,  1.f, 0.f, 1.f);
            rt_source_set_pos(cg, hc, 1.f, 0.f, 1.f);
            rt_source_play(cg, h,  sg, false);
            rt_source_play(cg, hc, sg, false);
            rt_source_set_region(cg, h, 0, (uint64_t)(2 * N));
            rt_commit(cg);
            rt_render(cg, bus, N, &ts);
            rt_render(cg, bus, N, &ts);
            CHECK(rt_source_is_playing(cg, h), "region: still playing through the region");
            rt_render(cg, bus, N, &ts);                          /* cursor hit 2N: ends here */
            CHECK(!rt_source_is_playing(cg, h), "region: a non-looping voice ENDS at end_frame");
            CHECK(rt_source_is_playing(cg, hc), "region: the un-regioned control voice plays on (5N asset)");
            rt_commit(cg);
            uint32_t ev[16]; uint64_t drop = 0;
            uint32_t ne = rt_poll_ended(cg, ev, 16, &drop);
            CHECK(ne == 1 && ev[0] == h, "region: the early end reports through rt_poll_ended");

            /* (b) looping: a region set mid-play wraps the cursor to start_frame, not to 0 */
            uint32_t h2 = rt_source_create(cg);
            rt_source_set_pos(cg, h2, 1.f, 0.f, 1.f);
            rt_source_play(cg, h2, sg, true);
            rt_commit(cg);
            rt_render(cg, bus, N, &ts);                          /* 0 -> N */
            rt_source_set_region(cg, h2, (uint64_t)N, (uint64_t)(3 * N));
            rt_commit(cg);
            rt_render(cg, bus, N, &ts);                          /* N -> 2N */
            rt_render(cg, bus, N, &ts);                          /* 2N -> 3N (the region end) */
            rt_render(cg, bus, N, &ts);                          /* wraps to N, then N -> 2N */
            CHECK(rt_source_get_position(cg, h2) == (uint64_t)(2 * N),
                  "region: a looping voice wraps to start_frame (=> 2N), not to 0 (would read N)");

            /* (c) a seek below the region start clamps UP into the region */
            rt_source_seek(cg, h2, 0);
            rt_commit(cg);
            rt_render(cg, bus, N, &ts);                          /* gate ramps out */
            rt_render(cg, bus, N, &ts);                          /* seek lands at N, then N -> 2N */
            CHECK(rt_source_get_position(cg, h2) == (uint64_t)(2 * N),
                  "region: seek(0) clamps to start_frame (=> 2N; unclamped would read N)");

            /* (d) a degenerate end <= start is refused, so the region above still holds */
            rt_source_set_region(cg, h2, (uint64_t)(3 * N), (uint64_t)N);
            rt_commit(cg);
            /* "inside [N, 3N]" alone would be a coin flip: had the pair been ACCEPTED, the region
             * would resolve to [0, N) and every block would land the cursor on exactly N, which is
             * inside. So also demand a position ABOVE N, which only the untouched [N, 3N) produces. */
            int inside = 1, above = 0;
            for (int b = 0; b < 24; ++b) {
                rt_render(cg, bus, N, &ts);
                uint64_t pp = rt_source_get_position(cg, h2);
                if (pp < (uint64_t)N || pp > (uint64_t)(3 * N)) inside = 0;
                if (pp > (uint64_t)N) above = 1;
            }
            CHECK(inside && above, "region: a degenerate end <= start is refused (the live region is untouched)");

            /* (e) a BED honors the same region. mix_bed resolves the identical loop_beg/loop_end
             *     fields, so bwa_bed_set_region is an alias and not a new mechanism - but the mixer
             *     dispatches on the ASSET's channel count, so every assertion above ran through
             *     mix_voice and none of them would notice mix_bed losing the region. Same block
             *     schedule as (b), so the same 2N answer means the same thing; a bed that ignored
             *     the region would loop the whole 5N clip and read 4N. */
            uint32_t rbed = rt_sound_reserve(cg, err, sizeof err);
            SoundData bed4 = make_test_pcm(4, 5 * N, 0.25f);
            CHECK(rbed != 0 && rt_sound_publish(cg, rbed, &bed4), "region: publish a 4-ch bed asset");
            uint32_t hb = rt_source_create(cg);
            rt_bed_play(cg, hb, rbed, true);                     /* looping bed, whole clip */
            rt_commit(cg);
            rt_render(cg, bus, N, &ts);                          /* 0 -> N */
            rt_source_set_region(cg, hb, (uint64_t)N, (uint64_t)(3 * N));
            rt_commit(cg);
            rt_render(cg, bus, N, &ts);                          /* N -> 2N */
            rt_render(cg, bus, N, &ts);                          /* 2N -> 3N (the region end) */
            rt_render(cg, bus, N, &ts);                          /* wraps to N, then N -> 2N */
            CHECK(rt_source_get_position(cg, hb) == (uint64_t)(2 * N),
                  "region: a looping BED wraps to start_frame (=> 2N); ignoring it would read 4N");

            rt_destroy(cg);
            remove("bwa_rt_region.wav");
        } else if (cg) { CHECK(0, "write region wav"); rt_destroy(cg); }
    }

    /* REGION CATCH-UP: a region set with the cursor FAR past the new end. Before rt_source_set_region
     * existed the cursor could only ever sit a few frames past the seam (pitch overshoot), so the
     * mixer walked the skip one span at a time and that walk was bounded. A region change breaks the
     * bound: the walk becomes (cursor - start) / span iterations inside ONE bufferSwitch, each
     * posting a loop notice. An hour-long loop at 48k re-regioned to one frame is order 1e8 of them,
     * which is seconds of stall on the audio thread plus millions of fabricated wrap events.
     *
     * The failure is a stall and a flood, not a wrong sample, so the two OBSERVABLE consequences are
     * what get pinned: where the cursor lands, and how many wraps the catch-up reports.
     *
     * Read the cursor assertion honestly. The modulo IS the walk's answer, so for mix_voice it holds
     * either way and only guards the rewrite. It is a real discriminator for mix_bed, which used to
     * slam the cursor to start_frame and throw the remainder away - the two mixers now answer the
     * same call the same way. The EVENT count is the assertion that goes red against the old walk. */
    {
        RtCore* cf = rt_create(4, 4, RATE, CH);
        CHECK(cf != NULL, "rt_create (region catch-up)");
        if (cf) {
            bwa_timestamp ts = { 0, 0 };
            const uint32_t LONG = 120000u;          /* 2.5 s: 400+ spans of headroom past the park */
            const uint32_t PARK = 100000u;
            const uint32_t SPAN = 300u;             /* > one block, so ordinary playback adds <= 2 wraps */
            uint32_t ev[32]; uint64_t d0 = 0, d1 = 0;

            /* (a) point source */
            uint32_t rl = rt_sound_reserve(cf, err, sizeof err);
            SoundData lp = make_test_pcm(1, LONG, 0.5f);
            CHECK(rl != 0 && lp.pcm != NULL && rt_sound_publish(cf, rl, &lp),
                  "catch-up: publish the long mono asset");
            uint32_t hv = rt_source_create(cf);
            set_pos_spk(cf, hv, 7);
            rt_source_play(cf, hv, rl, true);       /* looping, whole clip */
            rt_source_seek(cf, hv, (uint64_t)PARK); /* park the cursor deep, without rendering 390 blocks */
            rt_commit(cf);
            rt_render(cf, bus, N, &ts);             /* gate ramps out */
            rt_render(cf, bus, N, &ts);             /* the seek lands, then plays on */
            const uint64_t parked = rt_source_get_position(cf, hv);
            CHECK(parked >= (uint64_t)PARK, "catch-up: the cursor really is parked deep in the asset");
            rt_commit(cf);
            rt_poll_looped(cf, ev, 32, &d0);        /* clear the slate; d0 = the running dropped total */

            rt_source_set_region(cf, hv, 0, (uint64_t)SPAN);
            rt_commit(cf);
            rt_render(cf, bus, N, &ts);             /* THE catch-up block */
            rt_commit(cf);
            uint32_t nf = rt_poll_looped(cf, ev, 32, &d1);
            const uint64_t posted = (uint64_t)nf + (d1 - d0);   /* drained + everything the rings refused,
                                                                 * so a flood cannot hide in a drop counter */
            const uint32_t r  = (uint32_t)(parked % SPAN);
            const uint32_t xp = ((r + (N - 1)) % SPAN) + 1;     /* wrap once, then advance the block */
            printf("region catch-up: %llu wrap notice(s) for a %llu-span skip\n",
                   (unsigned long long)posted, (unsigned long long)(parked / SPAN));
            CHECK(posted >= 1 && posted <= 3,
                  "catch-up: the skip reports ONE wrap (+ <= 2 from real playback), not one per span");
            CHECK(rt_source_get_position(cf, hv) == (uint64_t)xp,
                  "catch-up: the cursor lands on start + (cursor - start) mod span");

            /* (b) the same call on a BED. mix_bed used to answer it differently (cursor = start_frame,
             *     remainder discarded), which is only visible here: in ordinary playback a bed lands
             *     exactly on the region end and the remainder is 0. */
            uint32_t rb2 = rt_sound_reserve(cf, err, sizeof err);
            SoundData bp = make_test_pcm(4, LONG, 0.25f);
            CHECK(rb2 != 0 && bp.pcm != NULL && rt_sound_publish(cf, rb2, &bp),
                  "catch-up: publish the long bed asset");
            uint32_t hb2 = rt_source_create(cf);
            rt_bed_play(cf, hb2, rb2, true);
            rt_source_seek(cf, hb2, (uint64_t)PARK);
            rt_commit(cf);
            rt_render(cf, bus, N, &ts);
            rt_render(cf, bus, N, &ts);
            const uint64_t bparked = rt_source_get_position(cf, hb2);
            CHECK(bparked >= (uint64_t)PARK, "catch-up: the bed cursor is parked deep too");
            rt_source_set_region(cf, hb2, 0, (uint64_t)SPAN);
            rt_commit(cf);
            rt_render(cf, bus, N, &ts);
            const uint32_t br = (uint32_t)(bparked % SPAN);
            const uint32_t bxp = ((br + (N - 1)) % SPAN) + 1;
            CHECK(br != 0, "catch-up: the bed park leaves a non-zero remainder (else this cannot fail)");
            CHECK(rt_source_get_position(cf, hb2) == (uint64_t)bxp,
                  "catch-up: a BED keeps the remainder too (discarding it would read N)");
            rt_destroy(cf);
        }
    }

    /* The other side of that bound: ordinary playback still reports EVERY wrap. At the pitch ceiling
     * (4.0) the cursor advances 4 frames per sample, so a 1-frame region genuinely wraps 4 times
     * between two seam tests and bwa_poll_looped owes all 4. This is the case the catch-up collapse
     * must not swallow, and it is the only place the per-sample bound is exercised (the 100-frame
     * region above wraps at most once per crossing whatever the pitch). */
    {
        RtCore* cp = rt_create(4, 4, RATE, CH);
        CHECK(cp != NULL, "rt_create (per-wrap at pitch)");
        if (cp) {
            bwa_timestamp ts = { 0, 0 };
            uint32_t rp = rt_sound_reserve(cp, err, sizeof err);
            SoundData pp = make_test_pcm(1, 8 * N, 0.5f);
            CHECK(rp != 0 && pp.pcm != NULL && rt_sound_publish(cp, rp, &pp), "per-wrap: publish the asset");
            uint32_t hp = rt_source_create(cp);
            set_pos_spk(cp, hp, 7);
            rt_source_play(cp, hp, rp, true);
            rt_source_set_pitch(cp, hp, 4.f);                  /* the clamp ceiling: 4 frames per sample */
            rt_source_set_region(cp, hp, 0, 1);                /* the shortest legal region: span 1 */
            rt_commit(cp);
            rt_render(cp, bus, N, &ts);                        /* the pitch glide settles within one block */
            rt_render(cp, bus, N, &ts);
            rt_commit(cp);
            uint32_t ev[32]; uint64_t d0 = 0, d1 = 0;
            rt_poll_looped(cp, ev, 32, &d0);
            rt_render(cp, bus, N, &ts);                        /* one settled block at pitch 4 */
            rt_commit(cp);
            uint32_t np = rt_poll_looped(cp, ev, 32, &d1);
            const uint64_t posted = (uint64_t)np + (d1 - d0);
            printf("per-wrap at pitch 4: %llu notices in one %d-frame block over a 1-frame region\n",
                   (unsigned long long)posted, N);
            /* 4 per sample over 256 samples = 1024. Both sides: coalescing to one per crossing reads
             * 256, and collapsing the whole block reads 1, so the floor is what carries the test;
             * the ceiling catches a runaway that stopped being bounded at all. */
            CHECK(posted >= 900 && posted <= 1100,
                  "per-wrap: pitch 4 over a 1-frame region reports ~4 wraps per sample, not 1");
            rt_destroy(cp);
        }
    }

    /* LOOP-BOUNDARY EVENT (rt_poll_looped). The gap it fills: a looping voice never ends, so
     * rt_poll_ended reports it exactly never. The load-bearing property is that the notice is PER
     * WRAP, not per block or per poll - the region here is 100 frames inside a 256-frame block, so
     * one block must produce TWO wraps. Per-block coalescing would read 1 and this goes red. */
    {
        RtCore* cl = rt_create(4, 4, RATE, CH);
        CHECK(cl != NULL, "rt_create (loop events)");
        if (cl && write_const_wav("bwa_rt_loopev.wav", 0.5f, 5 * N)) {
            uint32_t sl = rt_load_sound(cl, "bwa_rt_loopev.wav", err, sizeof err);
            bwa_timestamp ts = { 0, 0 };
            uint32_t h  = rt_source_create(cl);
            uint32_t hn = rt_source_create(cl);                  /* a NON-looping control voice */
            rt_source_set_pos(cl, h,  1.f, 0.f, 1.f);
            rt_source_set_pos(cl, hn, 1.f, 0.f, 1.f);
            rt_source_play_loop(cl, h, sl, 0, 100);              /* region [0, 100): 2 wraps per block */
            rt_source_play(cl, hn, sl, false);
            rt_commit(cl);
            rt_render(cl, bus, N, &ts);
            rt_commit(cl);                                       /* the drain rt_poll_looped reads from */
            uint32_t ev[16]; uint64_t drop = 99;
            uint32_t n1 = rt_poll_looped(cl, ev, 16, &drop);
            printf("loop events: %u wrap(s) in one 256-frame block over a 100-frame region\n", n1);
            CHECK(n1 == 2, "loop event: TWO wraps in one block are reported as two events (not coalesced)");
            CHECK(n1 > 0 && ev[0] == h, "loop event: the handle comes back as the caller knows it");
            CHECK(drop == 0, "loop event: nothing dropped at this depth");
            CHECK(rt_poll_looped(cl, ev, 16, NULL) == 0, "loop event: a drained queue reads empty");
            CHECK(rt_poll_ended(cl, ev, 16, NULL) == 0, "loop event: a wrap is NOT a completion (poll_ended empty)");

            /* cap 0 / NULL out must not DRAIN, exactly like rt_poll_ended */
            rt_render(cl, bus, N, &ts);
            rt_commit(cl);
            CHECK(rt_poll_looped(cl, ev, 0, &drop) == 0 && rt_poll_looped(cl, NULL, 16, NULL) == 0,
                  "loop event: cap 0 / NULL out read nothing");
            CHECK(rt_poll_looped(cl, ev, 16, NULL) >= 2,   /* 3 here; the count is block-phase dependent */
                  "loop event: and did not consume the events");

            /* the non-looping control voice runs to its natural end and reports a COMPLETION, never
             * a wrap - so the two events cannot be the same event wearing two names */
            for (int b = 0; b < 8; ++b) rt_render(cl, bus, N, &ts);
            rt_commit(cl);
            uint32_t nl = rt_poll_looped(cl, ev, 16, NULL);
            int saw_hn = 0;
            for (uint32_t i = 0; i < nl; ++i) if (ev[i] == hn) saw_hn = 1;
            CHECK(!saw_hn, "loop event: a non-looping voice never reports a wrap");
            uint32_t ne2 = rt_poll_ended(cl, ev, 16, NULL);
            int saw_end = 0;
            for (uint32_t i = 0; i < ne2; ++i) if (ev[i] == hn) saw_end = 1;
            CHECK(saw_end, "loop event: the non-looping voice reported its completion instead");

            /* a REGION loop wraps at the region out-point and must fire the same event */
            uint32_t h3 = rt_source_create(cl);
            rt_source_set_pos(cl, h3, 1.f, 0.f, 1.f);
            rt_source_play(cl, h3, sl, true);
            rt_commit(cl);
            rt_render(cl, bus, N, &ts);
            rt_commit(cl);
            rt_poll_looped(cl, ev, 16, NULL);                    /* clear whatever the 5N asset owes */
            rt_source_set_region(cl, h3, 0, 120);                /* wrap at 120, well inside a block */
            rt_commit(cl);
            rt_render(cl, bus, N, &ts);
            rt_commit(cl);
            uint32_t nr = rt_poll_looped(cl, ev, 16, NULL);
            int saw_h3 = 0;
            for (uint32_t i = 0; i < nr; ++i) if (ev[i] == h3) saw_h3 = 1;
            CHECK(saw_h3, "loop event: a set_region loop wraps at the region out-point and fires");
            rt_destroy(cl);
            remove("bwa_rt_loopev.wav");
        } else if (cl) { CHECK(0, "write loop-event wav"); rt_destroy(cl); }
    }

    /* scheduled STOP (rt_source_stop_at): when the dsp clock reaches stop_at the voice takes the
     * click-free one-block fade (the same path as rt_source_stop) and ends — audible through the
     * fade block, silent after, is_playing flips off on schedule. A looping const sound so only the
     * schedule stops it; the dsp clock advances via the block-start timestamp (as the schedule test). */
    {
        RtCore* cs = rt_create(4, 4, RATE, CH);
        CHECK(cs != NULL, "rt_create (stop_at)");
        if (cs && write_const_wav("bwa_rt_stopat.wav", 0.8f, 64 * N)) {
            uint32_t ss = rt_load_sound(cs, "bwa_rt_stopat.wav", err, sizeof err);
            uint32_t h  = rt_source_create(cs);
            rt_source_set_pos(cs, h, 1.f, 0.f, 1.f);
            rt_source_play(cs, h, ss, true);                                  /* loop: only the schedule stops it */
            rt_commit(cs);
            uint64_t pos = 0;
            bwa_timestamp t0 = { pos, 0 }; rt_render(cs, bus, N, &t0); pos += N;   /* [0, N) */
            CHECK(total_l2() > 1e-3 && rt_source_is_playing(cs, h), "stop_at: audible before the schedule");
            rt_source_stop_at(cs, h, (uint64_t)(2 * N + N / 2));              /* a stop inside [2N, 3N): its block fades */
            bwa_timestamp t1 = { pos, 0 }; rt_render(cs, bus, N, &t1); pos += N;   /* [N, 2N): armed, not yet reached */
            CHECK(rt_source_is_playing(cs, h), "stop_at: still playing before stop_at");
            bwa_timestamp t2 = { pos, 0 }; rt_render(cs, bus, N, &t2); pos += N;   /* [2N, 3N): the fade block */
            CHECK(total_l2() > 1e-3, "stop_at: the stop is a one-block fade, not a hard cut (fade block audible)");
            CHECK(rt_source_is_playing(cs, h), "stop_at: still playing during the fade block");
            bwa_timestamp t3 = { pos, 0 }; rt_render(cs, bus, N, &t3); pos += N;   /* [3N, 4N): finalized */
            CHECK(total_l2() < 1e-9, "stop_at: silent after the fade lands");
            CHECK(!rt_source_is_playing(cs, h), "stop_at: the voice ended on schedule");
            /* a fresh play clears a stale schedule: schedule far out, replay, run past it, still playing */
            uint32_t h2 = rt_source_create(cs);
            rt_source_set_pos(cs, h2, 1.f, 0.f, 1.f);
            rt_source_play(cs, h2, ss, true); rt_commit(cs);
            rt_source_stop_at(cs, h2, (uint64_t)(pos + 2 * N));
            rt_source_play(cs, h2, ss, true);                                 /* replay cancels the pending stop */
            rt_commit(cs);
            for (int b = 0; b < 6; ++b) { bwa_timestamp t = { pos, 0 }; rt_render(cs, bus, N, &t); pos += N; }
            CHECK(rt_source_is_playing(cs, h2), "stop_at: a fresh play cancels a pending scheduled stop");
            rt_destroy(cs);
            remove("bwa_rt_stopat.wav");
        } else if (cs) { CHECK(0, "write stop_at wav"); rt_destroy(cs); }
    }

    /* gapless CHAINING (rt_source_queue): a queued sound plays the instant the current one ends, with
     * no silence at the seam. A = one block, non-loop; B = looping terminal. Chaining keeps the voice
     * alive past A's end (a non-queued A ends and goes silent — the negative control h2). */
    {
        RtCore* cc = rt_create(4, 4, RATE, CH);
        CHECK(cc != NULL, "rt_create (chain)");
        if (cc && write_const_wav("bwa_rt_chainA.wav", 0.5f, N)          /* A: exactly one block */
               && write_const_wav("bwa_rt_chainB.wav", 0.5f, 4 * N)) {   /* B: the looping body */
            uint32_t sa = rt_load_sound(cc, "bwa_rt_chainA.wav", err, sizeof err);
            uint32_t sb = rt_load_sound(cc, "bwa_rt_chainB.wav", err, sizeof err);
            uint32_t h  = rt_source_create(cc);
            uint32_t h2 = rt_source_create(cc);                          /* negative control: A alone */
            rt_source_set_pos(cc, h,  1.f, 0.f, 1.f);
            rt_source_set_pos(cc, h2, 1.f, 0.f, 1.f);
            bwa_timestamp ts = { 0, 0 };
            rt_source_play (cc, h,  sa, false);
            rt_source_queue(cc, h,  sb, true);                           /* chain: A -> looping B */
            rt_source_play (cc, h2, sa, false);                          /* no queue */
            rt_commit(cc);
            rt_render(cc, bus, N, &ts);                                  /* block 1: A plays on both */
            CHECK(rt_source_is_playing(cc, h) && rt_source_is_playing(cc, h2), "chain: A playing (both)");
            rt_render(cc, bus, N, &ts);                                  /* block 2: h chains to B; h2's A ends */
            CHECK(rt_source_is_playing(cc, h),  "chain: the queued voice keeps playing past A's end");
            CHECK(!rt_source_is_playing(cc, h2), "chain: the un-queued voice ends at A's end (control)");
            CHECK(rt_source_get_position(cc, h) == (uint64_t)N, "chain: the playhead restarts on the chained sound");
            for (int b = 0; b < 8; ++b) rt_render(cc, bus, N, &ts);     /* B is the looping terminal */
            CHECK(rt_source_is_playing(cc, h), "chain: the looping terminal item plays on");
            rt_destroy(cc);
            remove("bwa_rt_chainA.wav"); remove("bwa_rt_chainB.wav");
        } else if (cc) { CHECK(0, "write chain wavs"); rt_destroy(cc); }
    }

    /* chain seam is gapless WITHIN a block: A spans 1.5 blocks, so A ends mid-block-2 and B fills the
     * rest — block 2 must stay a full block (not half). And clear_queue drops the pending chain. */
    {
        RtCore* cg = rt_create(4, 4, RATE, CH);
        CHECK(cg != NULL, "rt_create (chain seam)");
        if (cg && write_const_wav("bwa_rt_seamA.wav", 0.5f, N + N / 2)   /* A: 1.5 blocks */
               && write_const_wav("bwa_rt_seamB.wav", 0.5f, 4 * N)) {
            uint32_t sa = rt_load_sound(cg, "bwa_rt_seamA.wav", err, sizeof err);
            uint32_t sb = rt_load_sound(cg, "bwa_rt_seamB.wav", err, sizeof err);
            uint32_t h  = rt_source_create(cg);
            rt_source_set_pos(cg, h, 1.f, 0.f, 1.f);
            bwa_timestamp ts = { 0, 0 };
            rt_source_play (cg, h, sa, false);
            rt_source_queue(cg, h, sb, true);
            rt_commit(cg);
            rt_render(cg, bus, N, &ts);                                  /* block 1: A (fade-in) */
            rt_render(cg, bus, N, &ts); double e2 = total_l2();          /* block 2: A ends at N/2, B fills the rest */
            rt_render(cg, bus, N, &ts); double e3 = total_l2();          /* block 3: pure B, a full reference block */
            CHECK(e3 > 1e-3 && e2 > 0.7 * e3,                            /* e3 real (B chained in) AND block 2 full */
                  "chain: no gap at a mid-block seam (the spanning block stays full)");
            /* clear_queue drops the pending chain: a fresh A with the queue cleared ends alone */
            uint32_t h3 = rt_source_create(cg);
            rt_source_set_pos(cg, h3, 1.f, 0.f, 1.f);
            rt_source_play (cg, h3, sa, false);
            rt_source_queue(cg, h3, sb, true);
            rt_source_clear_queue(cg, h3);
            rt_commit(cg);
            for (int b = 0; b < 3; ++b) rt_render(cg, bus, N, &ts);      /* A (1.5 blocks) ends, nothing chained */
            CHECK(!rt_source_is_playing(cg, h3), "chain: clear_queue drops the pending chain (A ends alone)");
            rt_destroy(cg);
            remove("bwa_rt_seamA.wav"); remove("bwa_rt_seamB.wav");
        } else if (cg) { CHECK(0, "write chain-seam wavs"); rt_destroy(cg); }
    }

    /* a stopping voice must NOT chain: a scheduled stop landing in the block where the current sound
     * ends has to end the voice, not start the queued one (the seam's !stopping guard). */
    {
        RtCore* cx = rt_create(4, 4, RATE, CH);
        CHECK(cx != NULL, "rt_create (chain vs stop)");
        if (cx && write_const_wav("bwa_rt_csA.wav", 0.5f, N)            /* A: one block */
               && write_const_wav("bwa_rt_csB.wav", 0.5f, 4 * N)) {     /* B: would-be looping chain */
            uint32_t sa = rt_load_sound(cx, "bwa_rt_csA.wav", err, sizeof err);
            uint32_t sb = rt_load_sound(cx, "bwa_rt_csB.wav", err, sizeof err);
            uint32_t h  = rt_source_create(cx);
            rt_source_set_pos(cx, h, 1.f, 0.f, 1.f);
            rt_source_play (cx, h, sa, false);
            rt_source_queue(cx, h, sb, true);
            rt_source_stop_at(cx, h, (uint64_t)(N + N / 2));            /* inside block 2 [N, 2N), where A ends: it fires there */
            rt_commit(cx);
            uint64_t pos = 0;
            bwa_timestamp t0 = { pos, 0 }; rt_render(cx, bus, N, &t0); pos += N;   /* block 1: A */
            CHECK(rt_source_is_playing(cx, h), "chain-vs-stop: playing during A");
            bwa_timestamp t1 = { pos, 0 }; rt_render(cx, bus, N, &t1); pos += N;   /* block 2: A ends AND stop fires */
            CHECK(!rt_source_is_playing(cx, h), "chain-vs-stop: a scheduled stop ends the voice, it does NOT chain into B");
            rt_destroy(cx);
            remove("bwa_rt_csA.wav"); remove("bwa_rt_csB.wav");
        } else if (cx) { CHECK(0, "write chain-vs-stop wavs"); rt_destroy(cx); }
    }

    /* output protection limiter: a linked gain caps the peak without shifting inter-channel balance.
     * The test signal is injected after align, so it hits the limiter (the final stage) directly. */
    {
        RtCore* cl = rt_create(4, 4, RATE, CH);
        CHECK(cl != NULL, "rt_create (limiter)");
        if (cl) {
            bwa_timestamp ts = { 0, 0 };
            /* Assert the state under test rather than inheriting it. The limiter happens to default
             * ON, but a test that leans on that measures nothing the day the default moves - which is
             * exactly how the max-rE tests came to read 0.056 -> 0.056 and pass. */
            rt_set_limiter(cl, 1);
            rt_test_signal(cl, 0, 1, 2.0f);                /* sine, peak 2.0 — over the -1 dBFS ceiling */
            rt_test_signal(cl, 1, 1, 0.5f);                /* the same waveform at 1/4 the level */
            for (int b = 0; b < 20; ++b) rt_render(cl, bus, N, &ts);   /* settle the envelope */
            rt_render(cl, bus, N, &ts);
            float p0 = 0, p1 = 0;
            for (int i = 0; i < N; ++i) {
                float a0 = fabsf(bus[0 * N + i]), a1 = fabsf(bus[1 * N + i]);
                if (a0 > p0) p0 = a0;
                if (a1 > p1) p1 = a1;
            }
            CHECK(p0 <= 0.8915f && p0 > 0.80f, "limiter holds the hot channel at the -1 dBFS ceiling");
            CHECK(fabsf(p1 / p0 - 0.25f) < 0.02f, "linked limiting preserves inter-channel balance");
            /* the output meter publishes exactly this block's post-limiter per-channel peaks */
            float mtr[CH] = { 0 };
            CHECK(rt_bus_peaks(cl, mtr, CH) == CH, "bus meter reports the channel count");
            CHECK(fabsf(mtr[0] - p0) < 1e-6f && fabsf(mtr[1] - p1) < 1e-6f,
                  "bus meter matches the rendered block's peaks");
            CHECK(mtr[2] == 0.f, "a silent channel meters zero");
            rt_set_limiter_ceiling(cl, 0.5f);
            for (int b = 0; b < 20; ++b) rt_render(cl, bus, N, &ts);
            rt_render(cl, bus, N, &ts);
            p0 = 0; for (int i = 0; i < N; ++i) { float a = fabsf(bus[0 * N + i]); if (a > p0) p0 = a; }
            CHECK(p0 <= 0.5001f, "limiter ceiling is adjustable");
            rt_set_limiter(cl, 0);
            rt_render(cl, bus, N, &ts); rt_render(cl, bus, N, &ts);
            p0 = 0; for (int i = 0; i < N; ++i) { float a = fabsf(bus[0 * N + i]); if (a > p0) p0 = a; }
            CHECK(p0 > 1.5f, "limiter off passes the raw signal");
            rt_destroy(cl);
        }
    }

    /* async staging: the KIND re-check at rt_sound_publish. A RESERVED slot reports 0 channels, so
     * a play held against it was accepted on trust; when the decode lands, a play issued as a point
     * source must not be bound to a bed (or the reverse), because the mixer dispatches on the
     * ASSET's channel count and would render the caller's point source as a soundfield. engine.c
     * refuses the mismatch at the call itself (the asset cache knows the load flags); this is the
     * backstop under that, so it is driven straight at rt where a mismatch can be constructed. */
    {
        RtCore* ck = rt_create(8, 8, RATE, CH);   /* one voice per case below; a full pool would STEAL */
        CHECK(ck != NULL, "rt_create (async kind)");
        if (ck) {
            bwa_timestamp ts = { 0, 0 };
            const uint64_t drops0 = rt_held_kind_drops(ck);

            /* 1. a point-source play whose asset lands as a 4-channel bed: dropped, not bound */
            uint32_t rb = rt_sound_reserve(ck, err, sizeof err);
            uint32_t hb = rt_source_create(ck);
            CHECK(rb != 0 && hb != 0, "async kind: reserve + source");
            set_pos_spk(ck, hb, 7);
            rt_source_play(ck, hb, rb, true);              /* held: the slot is still empty */
            rt_commit(ck); render2(ck);
            CHECK(total_energy() < 1e-9, "async kind: a held play is silent before the publish");
            SoundData bed4 = make_test_pcm(4, 4 * N, 0.25f);
            CHECK(rt_sound_publish(ck, rb, &bed4), "async kind: publish the bed into the reserved slot");
            rt_commit(ck); render2(ck);
            CHECK(rt_held_kind_drops(ck) == drops0 + 1, "async kind: a bed published under a point-source play is counted");
            CHECK(!rt_source_is_playing(ck, hb), "async kind: ...and the play is dropped, not bound");
            CHECK(total_energy() < 1e-9, "async kind: ...so nothing renders");

            /* 2. a bed play whose asset lands as mono: dropped the same way */
            uint32_t rm = rt_sound_reserve(ck, err, sizeof err);
            uint32_t hm = rt_source_create(ck);
            CHECK(rm != 0 && hm != 0, "async kind: reserve + bed voice");
            rt_bed_play(ck, hm, rm, true);
            SoundData mono = make_test_pcm(1, 4 * N, 0.5f);
            CHECK(rt_sound_publish(ck, rm, &mono), "async kind: publish mono into the reserved slot");
            rt_commit(ck); render2(ck);
            CHECK(rt_held_kind_drops(ck) == drops0 + 2, "async kind: mono published under a bed play is counted");
            CHECK(!rt_source_is_playing(ck, hm), "async kind: ...and that play is dropped too");

            /* 3. the matching kinds still bind: mono to a point source, a bed to rt_bed_play */
            uint32_t rok = rt_sound_reserve(ck, err, sizeof err);
            uint32_t hok = rt_source_create(ck);
            set_pos_spk(ck, hok, 7);
            rt_source_play(ck, hok, rok, true);
            SoundData ok1 = make_test_pcm(1, 4 * N, 0.5f);
            CHECK(rt_sound_publish(ck, rok, &ok1), "async kind: publish mono for the point source");
            rt_commit(ck); render2(ck);
            CHECK(rt_held_kind_drops(ck) == drops0 + 2, "async kind: a matching publish drops nothing");
            CHECK(rt_source_is_playing(ck, hok), "async kind: mono on a point source binds and plays");
            CHECK(argmax_channel() == 7, "async kind: ...through the ordinary panner");

            uint32_t rok2 = rt_sound_reserve(ck, err, sizeof err);
            uint32_t hok2 = rt_source_create(ck);
            rt_bed_play(ck, hok2, rok2, true);
            SoundData ok4 = make_test_pcm(4, 4 * N, 0.25f);
            CHECK(rt_sound_publish(ck, rok2, &ok4), "async kind: publish a bed for the bed voice");
            rt_commit(ck);
            rt_render(ck, bus, N, &ts); rt_render(ck, bus, N, &ts);
            CHECK(rt_held_kind_drops(ck) == drops0 + 2, "async kind: a matching bed publish drops nothing");
            CHECK(rt_source_is_playing(ck, hok2), "async kind: a bed on a bed voice binds and plays");

            /* 4. rt_bed_play_loop carries the kind too. The region play used to hardcode POINT
             *    SOURCE, so a bed region issued against a still-decoding asset would land here as a
             *    mismatch and be dropped - silently, and only in the async case. */
            uint32_t rok3 = rt_sound_reserve(ck, err, sizeof err);
            uint32_t hok3 = rt_source_create(ck);
            rt_bed_play_loop(ck, hok3, rok3, 0, (uint64_t)(2 * N));
            SoundData ok4b = make_test_pcm(4, 4 * N, 0.25f);
            CHECK(rt_sound_publish(ck, rok3, &ok4b), "async kind: publish a bed for the bed REGION play");
            rt_commit(ck);
            rt_render(ck, bus, N, &ts); rt_render(ck, bus, N, &ts);
            CHECK(rt_held_kind_drops(ck) == drops0 + 2, "async kind: a held bed REGION play is not a kind mismatch");
            CHECK(rt_source_is_playing(ck, hok3), "async kind: ...and it binds and plays");

            /* 5. a REGION set while the play is still HELD. Every layer documents the order "play,
             *    THEN set the region" (the bounds resolve against the bound asset), but a held play
             *    has not reached the audio thread: the command would be consumed against a voice
             *    with no sound bound, and the adoption's bind would then reset both fields from the
             *    play call. So the region has to ride with the held play.
             *    Deterministic by construction, not by timing: the slot stays reserved until
             *    rt_sound_publish runs on this very line, so the play below is GUARANTEED held. */
            uint32_t rr = rt_sound_reserve(ck, err, sizeof err);
            uint32_t hr = rt_source_create(ck);
            CHECK(rr != 0 && hr != 0, "held region: reserve + source");
            set_pos_spk(ck, hr, 7);
            rt_source_play(ck, hr, rr, true);                     /* HELD: the slot is still empty */
            rt_source_set_region(ck, hr, 0, (uint64_t)(2 * N));    /* the documented order */
            SoundData ok1b = make_test_pcm(1, 8 * N, 0.5f);
            CHECK(rt_sound_publish(ck, rr, &ok1b), "held region: publish mono under the held play");
            rt_commit(ck);
            rt_render(ck, bus, N, &ts);                           /* 0 -> N */
            rt_render(ck, bus, N, &ts);                           /* N -> 2N, the region end */
            rt_render(ck, bus, N, &ts);                           /* wraps to 0, then 0 -> N */
            CHECK(rt_source_is_playing(ck, hr), "held region: the held play bound and runs");
            CHECK(rt_source_get_position(ck, hr) == (uint64_t)N,
                  "held region: the region survives the adoption (=> N; a lost region reads 3N)");

            /* 6. a SEEK issued against a held play had the same hole and takes the same route: it
             *    replays after the bind, so the audio thread sees exactly the ring order a
             *    synchronous play-then-seek produces. */
            uint32_t rs2 = rt_sound_reserve(ck, err, sizeof err);
            uint32_t hs2 = rt_source_create(ck);
            CHECK(rs2 != 0 && hs2 != 0, "held seek: reserve + source");
            set_pos_spk(ck, hs2, 7);
            rt_source_play(ck, hs2, rs2, true);                   /* HELD */
            rt_source_seek(ck, hs2, (uint64_t)(4 * N));
            SoundData ok1c = make_test_pcm(1, 8 * N, 0.5f);
            CHECK(rt_sound_publish(ck, rs2, &ok1c), "held seek: publish mono under the held play");
            rt_commit(ck);
            /* The play has not sounded yet, so its first block starts the gate SHUT (seek pending)
             * rather than fading new content out: the seek lands at once, then 4N -> 5N. */
            rt_render(ck, bus, N, &ts);
            CHECK(rt_source_get_position(ck, hs2) == (uint64_t)(5 * N),
                  "held seek: the seek survives the adoption (=> 5N; a lost seek reads N)");
            rt_destroy(ck);
        }
    }

    /* AN EXPLICIT STOP IS A COMPLETION. Every stop path (stop, stop_at, a fade-out stop, group stop,
     * stop-all) reports through rt_poll_ended exactly once, when the fade LANDS, with the same
     * play_seq / generation gate as a natural end. Steals, oneshots and destroyed sources stay
     * unreported. A looping asset is used wherever only the stop may end the voice, so a report
     * cannot be a natural end in disguise. */
    {
        RtCore* cx = rt_create(8, 8, RATE, CH);
        CHECK(cx != NULL, "rt_create (stop reports)");
        const char* SW  = "bwa_rt_stoprep.wav";       /* 8N const */
        const char* SW2 = "bwa_rt_stoprep_short.wav"; /* 2.5N const: ends inside block 3 */
        const char* SB  = "bwa_rt_stoprep_bed.wav";
        if (cx && write_const_wav(SW, 0.5f, 8 * N) && write_const_wav(SW2, 0.5f, 2 * N + N / 2)
               && write_ambix4_noise_wav(SB, 1.f, 0.f, 0.f, 1.f, 8 * N)) {
            const uint32_t sl  = rt_load_sound(cx, SW,  err, sizeof err);
            const uint32_t ssh = rt_load_sound(cx, SW2, err, sizeof err);
            CHECK(sl && ssh, "stop reports: load");
            uint32_t tot = 0;

            /* (a) stop reports ONCE, and only after the fade block: the stop's block ramps the gate
             *     to 0, the NEXT block finalizes. A report on the fade block would announce "ended"
             *     while the voice is still audible. */
            uint32_t h = rt_source_create(cx);
            rt_source_set_pos(cx, h, 1.f, 0.f, 1.f);
            rt_source_play(cx, h, sl, true);
            rt_commit(cx);
            render_n(cx, 2);
            CHECK(ended_of(cx, h, &tot) == 0 && tot == 0, "stop: nothing reported before the stop");
            rt_source_stop(cx, h);
            render_n(cx, 1);                                  /* the fade block */
            CHECK(total_l2() > 1e-3, "stop: the fade block is still audible");
            CHECK(ended_of(cx, h, NULL) == 0, "stop: NOT reported while the fade is still sounding");
            render_n(cx, 1);                                  /* finalize */
            CHECK(ended_of(cx, h, &tot) == 1 && tot == 1, "stop: reported once the fade lands");
            render_n(cx, 4);
            CHECK(ended_of(cx, h, NULL) == 0, "stop: reported exactly once, not again");
            /* a second stop on a voice that already stopped adds nothing */
            rt_source_stop(cx, h);
            render_n(cx, 3);
            CHECK(ended_of(cx, h, NULL) == 0, "stop: stopping a stopped voice reports nothing");
            /* a stop on a source that never played adds nothing either */
            uint32_t hn = rt_source_create(cx);
            rt_source_stop(cx, hn);
            render_n(cx, 3);
            CHECK(ended_of(cx, hn, &tot) == 0 && tot == 0, "stop: a never-played source reports nothing");
            rt_source_destroy(cx, hn);

            /* (b) fade-out stop: reported after the fade AND its stop ramp, never mid-fade */
            rt_source_play(cx, h, sl, true);
            rt_commit(cx);
            render_n(cx, 2);
            rt_source_fade_to(cx, h, 0.f, (float)(6 * N) / (float)RATE, true);
            render_n(cx, 4);                                  /* well inside the 6-block fade */
            CHECK(rt_source_is_playing(cx, h), "fade-out: still playing mid-fade");
            CHECK(ended_of(cx, h, NULL) == 0, "fade-out: NOT reported mid-fade");
            render_n(cx, 6);
            CHECK(!rt_source_is_playing(cx, h), "fade-out: the fade stopped the voice");
            CHECK(ended_of(cx, h, &tot) == 1 && tot == 1, "fade-out: reported once, after the fade");

            /* (c) natural end, THEN a stop: one report, not two */
            rt_source_play(cx, h, ssh, false);
            rt_commit(cx);
            render_n(cx, 4);                                  /* 2.5N asset: ended */
            CHECK(!rt_source_is_playing(cx, h), "end+stop: the asset ran out");
            rt_source_stop(cx, h);
            render_n(cx, 3);
            CHECK(ended_of(cx, h, &tot) == 1 && tot == 1, "end+stop: a natural end then a stop reports ONCE");

            /* (d) a stop whose fade block holds the natural end: the mix seam's end posts, and the
             *     stop finalize never runs for a voice that already stopped playing. One report. */
            rt_source_play(cx, h, ssh, false);
            rt_commit(cx);
            render_n(cx, 2);                                  /* cursor at 2N of 2.5N */
            CHECK(rt_source_is_playing(cx, h), "same-block: still playing before the last block");
            rt_source_stop(cx, h);
            render_n(cx, 4);                                  /* fade block = end block */
            CHECK(ended_of(cx, h, &tot) == 1 && tot == 1, "same-block: a stop meeting the natural end reports ONCE");

            /* (e) stop, then a RE-PLAY before the drain: the stale report is dropped, and the
             *     re-play's own later stop reports. */
            rt_source_play(cx, h, sl, true);
            rt_commit(cx);
            render_n(cx, 2);
            rt_source_stop(cx, h);
            render_n(cx, 2);                                  /* DONE is in the ring, undrained */
            rt_source_play(cx, h, sl, true);                  /* bumps the seq before the drain */
            CHECK(ended_of(cx, h, &tot) == 0 && tot == 0, "re-play: the superseded stop report is dropped");
            render_n(cx, 2);
            CHECK(rt_source_is_playing(cx, h), "re-play: the new play runs");
            rt_source_stop(cx, h);
            render_n(cx, 2);
            CHECK(ended_of(cx, h, NULL) == 1, "re-play: the re-play's own stop reports");
            /* stop and re-play inside one block: the stop never lands, so nothing reports */
            rt_source_play(cx, h, sl, true);
            rt_commit(cx);
            render_n(cx, 2);
            rt_source_stop(cx, h);
            rt_source_play(cx, h, sl, true);
            rt_commit(cx);
            render_n(cx, 3);
            CHECK(rt_source_is_playing(cx, h), "stop+play same block: the play wins");
            CHECK(ended_of(cx, h, &tot) == 0 && tot == 0, "stop+play same block: no report");
            rt_source_stop(cx, h);
            render_n(cx, 2);
            ended_of(cx, h, NULL);

            /* (f) stop_at reports once it lands */
            rt_source_play(cx, h, sl, true);
            rt_commit(cx);
            render_n(cx, 1);
            rt_source_stop_at(cx, h, g_clock + 2 * N);
            render_n(cx, 1);
            CHECK(ended_of(cx, h, NULL) == 0, "stop_at: nothing before the schedule");
            render_n(cx, 4);
            CHECK(ended_of(cx, h, &tot) == 1 && tot == 1, "stop_at: reported once it lands");

            /* (g) a paused voice that is stopped is already silent: it reports on the next block */
            rt_source_play(cx, h, sl, true);
            rt_commit(cx);
            render_n(cx, 2);
            rt_source_set_paused(cx, h, true);
            render_n(cx, 2);
            rt_source_stop(cx, h);
            render_n(cx, 1);
            CHECK(ended_of(cx, h, &tot) == 1 && tot == 1, "paused: stopping a paused voice reports");

            /* (h) a stop does NOT chain the queue, and reports the play once */
            rt_source_play(cx, h, sl, false);
            rt_source_queue(cx, h, ssh, false);
            rt_commit(cx);
            render_n(cx, 2);
            rt_source_stop(cx, h);
            render_n(cx, 12);                                 /* past where A + B would both have ended */
            CHECK(!rt_source_is_playing(cx, h), "queue: a stop does not chain the queued sound");
            CHECK(ended_of(cx, h, &tot) == 1 && tot == 1, "queue: the stopped chain reports once");

            /* (i) group stop and stop-all: every swept voice reports, nothing outside the sweep */
            uint32_t g1 = rt_source_create(cx), g0 = rt_source_create(cx);
            rt_source_set_pos(cx, g1, 1.f, 0.f, 1.f);
            rt_source_set_pos(cx, g0, 1.f, 0.f, 1.f);
            rt_source_set_group(cx, g1, 1);
            rt_source_play(cx, g1, sl, true);
            rt_source_play(cx, g0, sl, true);
            rt_commit(cx);
            render_n(cx, 2);
            rt_group_stop(cx, 1);
            render_n(cx, 2);
            {
                rt_commit(cx);
                uint32_t ev[16]; const uint32_t n = rt_poll_ended(cx, ev, 16, NULL);
                CHECK(n == 1 && ev[0] == g1, "group stop: the group's voice reports, the other does not");
            }
            CHECK(rt_source_is_playing(cx, g0), "group stop: the group-0 voice plays on");
            rt_source_play(cx, g1, sl, true);
            rt_commit(cx);
            render_n(cx, 2);
            rt_stop_all(cx);
            render_n(cx, 2);
            {
                rt_commit(cx);
                uint32_t ev[16]; const uint32_t n = rt_poll_ended(cx, ev, 16, NULL);
                int s1 = 0, s0 = 0;
                for (uint32_t i = 0; i < n; ++i) { if (ev[i] == g1) ++s1; if (ev[i] == g0) ++s0; }
                CHECK(n == 2 && s1 == 1 && s0 == 1, "stop-all: every playing voice reports once");
            }

            /* (j) a oneshot stopped by stop-all is NOT reported (it has no caller handle) */
            CHECK(rt_play_oneshot(cx, sl, 1.f, 0.f, 1.f, 1.f), "oneshot: accepted");
            rt_commit(cx);
            render_n(cx, 2);
            rt_stop_all(cx);
            render_n(cx, 3);
            CHECK(ended_of(cx, 0, &tot) == 0 && tot == 0, "oneshot: a stopped oneshot is not reported");

            /* (k) a source destroyed after its stop landed but before the drain is not reported:
             *     its handle is dead */
            uint32_t hd = rt_source_create(cx);
            rt_source_set_pos(cx, hd, 1.f, 0.f, 1.f);
            rt_source_play(cx, hd, sl, true);
            rt_commit(cx);
            render_n(cx, 2);
            rt_source_stop(cx, hd);
            render_n(cx, 2);                                  /* DONE in the ring, undrained */
            rt_source_destroy(cx, hd);
            CHECK(ended_of(cx, hd, &tot) == 0 && tot == 0, "destroy: a destroyed source's stop is not reported");

            /* (l) streamed voice: a stop reports */
            const uint32_t sst = rt_load_sound_streaming(cx, SW, err, sizeof err);
            CHECK(sst != 0, err[0] ? err : "stop reports: streaming load");
            if (sst) {
                uint32_t hs = rt_source_create(cx);
                rt_source_set_pos(cx, hs, 1.f, 0.f, 1.f);
                rt_source_play(cx, hs, sst, true);
                rt_commit(cx);
                os_sleep_ms(60);                              /* let the streaming thread fill the ring */
                render_n(cx, 2);
                CHECK(rt_source_is_playing(cx, hs), "stream: playing before the stop");
                rt_source_stop(cx, hs);
                render_n(cx, 2);
                CHECK(ended_of(cx, hs, &tot) == 1 && tot == 1, "stream: a stopped streamed voice reports once");
                rt_source_destroy(cx, hs);
                rt_commit(cx);
            }

            /* (m) push source: a stop reports once, and so (as before) does a drained push_end */
            {
                char perr[256] = {0};
                float pblk[4 * N];
                for (int i = 0; i < 4 * N; ++i) pblk[i] = 0.5f;
                uint32_t hp = rt_source_create_stream(cx, perr, sizeof perr);
                CHECK(hp != 0, perr[0] ? perr : "push: create");
                if (hp) {
                    rt_source_set_pos(cx, hp, 1.f, 0.f, 1.f);
                    CHECK(rt_source_push(cx, hp, pblk, 4 * N) == 4 * N, "push: feed");
                    rt_commit(cx);
                    render_n(cx, 1);
                    rt_source_stop(cx, hp);
                    render_n(cx, 2);
                    CHECK(ended_of(cx, hp, &tot) == 1 && tot == 1, "push: a stopped push source reports once");
                    rt_source_destroy(cx, hp);
                    render_n(cx, 1);
                    rt_commit(cx);
                }
                uint32_t hq = rt_source_create_stream(cx, perr, sizeof perr);
                if (hq) {
                    rt_source_set_pos(cx, hq, 1.f, 0.f, 1.f);
                    rt_source_push(cx, hq, pblk, N);
                    rt_source_push_end(cx, hq);
                    rt_commit(cx);
                    render_n(cx, 3);
                    CHECK(ended_of(cx, hq, &tot) == 1 && tot == 1, "push: a drained push_end reports once");
                    rt_source_stop(cx, hq);
                    render_n(cx, 2);
                    CHECK(ended_of(cx, hq, NULL) == 0, "push: a stop after the drain adds nothing");
                    rt_source_destroy(cx, hq);
                    render_n(cx, 1);
                    rt_commit(cx);
                }
            }

            /* (n) bed: a stop reports through the same drain */
            const uint32_t sb = rt_load_ambix(cx, SB, err, sizeof err);
            CHECK(sb != 0, err[0] ? err : "bed: load");
            if (sb) {
                uint32_t hb = rt_source_create(cx);
                rt_bed_play(cx, hb, sb, true);
                rt_commit(cx);
                render_n(cx, 2);
                CHECK(rt_source_is_playing(cx, hb), "bed: playing before the stop");
                rt_source_stop(cx, hb);
                render_n(cx, 1);
                CHECK(ended_of(cx, hb, NULL) == 0, "bed: not reported on the fade block");
                render_n(cx, 1);
                CHECK(ended_of(cx, hb, &tot) == 1 && tot == 1, "bed: a stopped bed reports once");
                rt_source_destroy(cx, hb);
                rt_commit(cx);
            }
        } else if (cx) CHECK(0, "stop reports: write fixtures");
        if (cx) rt_destroy(cx);
        remove(SW); remove(SW2); remove(SB);
    }

    /* (o) a STEAL is a completion: the stolen voice reports once its fade lands, under the handle
     *     the caller held, before the ownership ack recycles the slot. Pool of 1 so the create must
     *     steal. */
    {
        RtCore* cv = rt_create(1, 4, RATE, CH);
        CHECK(cv != NULL, "rt_create (steal reported)");
        if (cv) {
            const uint32_t sv = rt_load_sound(cv, WAV, err, sizeof err);
            uint32_t a = rt_source_create(cv);
            rt_source_set_pos(cv, a, 1.f, 0.f, 1.f);
            rt_source_play(cv, a, sv, true);
            rt_source_set_priority(cv, a, 10);
            rt_commit(cv);
            render_n(cv, 2);
            uint32_t b = rt_source_create(cv);                /* pool full: steals a */
            CHECK(b != 0, "steal: create-on-full steals");
            rt_commit(cv);
            render_n(cv, 3);
            uint32_t tot = 0;
            CHECK(ended_of(cv, a, &tot) == 1 && tot == 1, "steal: a stolen voice reports once, as itself");
            render_n(cv, 3);
            CHECK(ended_of(cv, a, &tot) == 0 && tot == 0, "steal: and only once");
            rt_destroy(cv);
        }
    }

    /* (p) the HARD-CUT steal (fade reserve exhausted) recycles the victim at once, so its report comes
     *     from the control side: once for a play that never reported, never for one that already did.
     *     Pool of 2: the victim `a` (priority 50) plus fillers at priority 20 that the first
     *     BWA_FADE_RESERVE creates steal one after another, each taking a reserve slot. The last
     *     filler is protected, so the next create has to cut `a`. */
    for (int already_ended = 0; already_ended < 2; ++already_ended) {
        RtCore* ch = rt_create(2, 4, RATE, CH);
        CHECK(ch != NULL, "rt_create (hard-cut steal)");
        if (!ch) continue;
        const uint32_t sh = rt_load_sound(ch, WAV, err, sizeof err);
        uint32_t a = rt_source_create(ch);
        rt_source_set_pos(ch, a, 1.f, 0.f, 1.f);
        rt_source_set_priority(ch, a, 50);
        rt_source_play(ch, a, sh, !already_ended);        /* the WAV is 8 blocks: a one-shot run ends */
        uint32_t f = rt_source_create(ch);
        rt_source_set_priority(ch, f, 20);
        rt_commit(ch);
        render_n(ch, already_ended ? 12 : 2);
        uint32_t tot = 0;
        CHECK(ended_of(ch, a, &tot) == (uint32_t)already_ended, "hard-cut: setup (natural end reported or not)");
        for (int i = 0; i < BWA_FADE_RESERVE; ++i) {      /* no render: every fade steal keeps its reserve slot */
            uint32_t bi = rt_source_create(ch);
            CHECK(bi != 0, "hard-cut: a fade steal takes a reserve slot");
            rt_source_set_priority(ch, bi, i + 1 < BWA_FADE_RESERVE ? 20 : 255);
        }
        uint32_t cut = rt_source_create(ch);              /* reserve gone: hard-cuts a */
        CHECK(cut != 0, "hard-cut: the create still succeeds");
        CHECK(!rt_source_is_playing(ch, a), "hard-cut: a was the victim");
        CHECK(ended_of(ch, a, &tot) == (uint32_t)!already_ended,
              already_ended ? "hard-cut: an already-reported play is not reported again"
                            : "hard-cut: an unreported play reports once, as itself");
        render_n(ch, 4);
        CHECK(ended_of(ch, a, &tot) == 0, "hard-cut: nothing in flight reports it a second time");
        rt_destroy(ch);
    }

    remove(WAV);
    if (fails) { printf("rt_core_test: %d FAILURES\n", fails); return 1; }
    printf("rt_core_test OK (rt_create bound, DBAP+commit+gen-drop, gain, occlusion/EQ/directivity, "
           "channel-test, master+groups+fades+global-pause, runtime-channel-count, voice-steal+priority, "
           "scheduled-play, clock-pair, streaming, push-sources+steal+parked-retire, pause/seek, "
           "loop-region, play-region, region-catch-up, loop-boundary-events, scheduled-stop, gapless-chaining, "
           "position-readback, limiter, bus-meter, held-play region+seek verified)\n");
    return 0;
}
