/*
 * denormal_test.c: the software denormal guard (src/dsp/denorm.h), run with x86's flush-to-zero
 * mode turned OFF, so this box computes the filters the way WebAssembly does.
 *
 * Why a test of its own: with FTZ/DAZ on, every assertion here passes with the guard deleted. The
 * rt core therefore has a tests-only switch (rt_set_hw_denormal_flush) that makes rt_render clear
 * the mode, and the stages driven directly below run on this thread after the test cleared it.
 * Section 0 proves the floating-point environment really produces subnormals before anything
 * relies on that.
 *
 * What is asserted, per guarded stage:
 *   - no FP_SUBNORMAL sample on anything the stage hands downstream (bus, SH field, point taps);
 *   - no filter state left nonzero below the floor at a block boundary, where the state is
 *     reachable (the voice states through rt_denorm_state_count, HpEqState and DirStage directly).
 * Where a state is NOT reachable the section says so. Every counter reads BITS, not values, so the
 * answer does not depend on the FP mode the check itself runs in.
 *
 * Proven red on 2026-12-07 by building with -DBWA_DENORM_NO_SOFT (the guard compiled out): every
 * section fails (section 1: 21504 subnormal field samples, 2149 tap samples, 3103 sub-floor
 * states). Guards deleted ONE AT A TIME are recorded at the section that went red.
 *
 * What no section pins on its own, so nobody reads coverage into a green run:
 *   - the aux send's flush in rt_render;
 *   - the array-sim EQ's state snap (private states, hidden behind the output flush);
 *   - the room EQ's state snap in align_process, for the same reason: the Aligner is opaque, and
 *     since its rows are flushed a state ringing below the floor reaches nothing a test can read
 *     (sections 5 and 11 both stay green with the four bwa_snap calls deleted);
 *   - a state that is missing from VOICE_IIR_MONO / VOICE_IIR_BED: the guard and the probe
 *     (rt_denorm_state_count) share those lists, so the probe cannot see what the list lacks. Such
 *     a state shows only if it reaches an output as a subnormal.
 * The sections say which of their own checks could not be made to fail.
 * The speaker bus is all zeros in direct-binaural mode with no tap, so sections 1 and 2 print their
 * bus count and do not assert it.
 */
#include "rt_test_util.h"
#include "acoustics/fdn.h"
#include "binaural/arraysim.h"
#include "binaural/hpeq.h"
#include "spatial/dirstage.h"
#include "spatial/allrad.h"
#include "dsp/biquad.h"
#include "dsp/denorm.h"

#if defined(_M_X64) || defined(_M_AMD64) || defined(__SSE2__) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
  #include <xmmintrin.h>
  #include <pmmintrin.h>
  #define TEST_X86 1
#endif

static void hw_flush_off(void) {
#if defined(TEST_X86)
    _MM_SET_FLUSH_ZERO_MODE(_MM_FLUSH_ZERO_OFF);
    _MM_SET_DENORMALS_ZERO_MODE(_MM_DENORMALS_ZERO_OFF);
#endif
}

static uint32_t n_sub(const float* x, size_t n) {          /* subnormals: exponent 0, mantissa not */
    uint32_t k = 0;
    for (size_t i = 0; i < n; ++i) {
        uint32_t u; memcpy(&u, &x[i], sizeof u);
        if ((u & 0x7F800000u) == 0 && (u & 0x007FFFFFu) != 0) ++k;
    }
    return k;
}
static uint32_t n_low(const float* x, size_t n) {          /* nonzero and under the guard's floor */
    uint32_t fl, k = 0;
    const float f = BWA_DENORM_FLOOR;
    memcpy(&fl, &f, sizeof fl);
    for (size_t i = 0; i < n; ++i) {
        uint32_t u; memcpy(&u, &x[i], sizeof u);
        u &= 0x7FFFFFFFu;
        if (u != 0 && u < fl) ++k;
    }
    return k;
}
static double sumsq(const float* x, size_t n) { double e = 0; for (size_t i = 0; i < n; ++i) e += (double)x[i] * x[i]; return e; }

/* does a product that underflows come out subnormal (1) or flushed to zero (0)? */
static int fp_makes_subnormals(void) {
    volatile float a = 1e-30f, b = 1e-10f;
    volatile float p = a * b;
    float q = p;
    return n_sub(&q, 1) == 1;
}

/* One 2 ms Hann-windowed noise burst at the start of every `period` frames, EXACT zeros between:
 * the web playground's click stimulus, and the input every decaying filter needs to reach the
 * subnormals. */
static void click_fill(float* buf, uint32_t frames, uint32_t period) {
    const uint32_t burst = RATE / 500;
    uint32_t s = 12345u;
    for (uint32_t i = 0; i < frames; ++i) {
        const uint32_t k = i % period;
        buf[i] = 0.f;
        if (k == 0) s = 12345u;
        if (k < burst) {
            const float w = 0.5f - 0.5f * (float)cos(2.0 * 3.14159265358979 * k / (burst - 1));
            buf[i] = 0.25f * w * lcg_noise_next(&s);
        }
    }
}
static int write_click_wav(const char* path, uint32_t frames, uint32_t period) {
    drwav_data_format fmt = { drwav_container_riff, DR_WAVE_FORMAT_IEEE_FLOAT, 1, RATE, 32 };
    drwav wav;
    if (!drwav_init_file_write(&wav, path, &fmt, NULL)) return 0;
    float* buf = (float*)malloc((size_t)frames * sizeof(float));
    if (!buf) { drwav_uninit(&wav); return 0; }
    click_fill(buf, frames, period);
    drwav_uint64 wrote = drwav_write_pcm_frames(&wav, frames, buf);
    free(buf); drwav_uninit(&wav);
    return wrote == frames;
}

/* the same click on every channel of an nch-channel bed, scaled by amp[k] */
static int write_click_bed_wav(const char* path, int nch, const float* amp, uint32_t frames, uint32_t period) {
    drwav_data_format fmt = { drwav_container_riff, DR_WAVE_FORMAT_IEEE_FLOAT, (drwav_uint32)nch, RATE, 32 };
    drwav wav;
    if (!drwav_init_file_write(&wav, path, &fmt, NULL)) return 0;
    float* mono = (float*)malloc((size_t)frames * sizeof(float));
    float* buf  = (float*)malloc((size_t)frames * nch * sizeof(float));
    if (!mono || !buf) { free(mono); free(buf); drwav_uninit(&wav); return 0; }
    click_fill(mono, frames, period);
    for (uint32_t i = 0; i < frames; ++i)
        for (int k = 0; k < nch; ++k) buf[(size_t)i * nch + k] = amp[k] * mono[i];
    drwav_uint64 wrote = drwav_write_pcm_frames(&wav, frames, buf);
    free(mono); free(buf); drwav_uninit(&wav);
    return wrote == frames;
}

#define NBIG 1024                              /* the largest block the fast-filter sections render */
static float big[CH * NBIG];
static const uint32_t BLOCKS3[3] = { 256, 512, 1024 };

typedef struct { uint32_t sub_bus, sub_field, sub_tap, low_state; double energy, tail_energy; } Tally;

/* render `blocks` blocks of n frames into buf (CH * n), tallying subnormals on every output and
 * sub-floor voice states at each block boundary; tail_energy is the bus energy of the last `tail`
 * blocks */
static void run_core_n(RtCore* c, int blocks, int tail, uint32_t n, float* buf, Tally* t) {
    bwa_timestamp ts = { 0, 0 };
    memset(t, 0, sizeof *t);
    for (int b = 0; b < blocks; ++b) {
        rt_render(c, buf, n, &ts);
        t->sub_bus += n_sub(buf, (size_t)CH * n);
        const double e = sumsq(buf, (size_t)CH * n);
        const float* field = rt_direct_ambi(c);
        if (field) { t->sub_field += n_sub(field, (size_t)BWA_AMBI_CH * n); t->energy += sumsq(field, (size_t)BWA_AMBI_CH * n); }
        const RtDirectVoice* dv = NULL;
        const uint32_t nv = rt_direct_voices(c, &dv);
        for (uint32_t i = 0; i < nv; ++i)
            if (dv[i].active && dv[i].mono) { t->sub_tap += n_sub(dv[i].mono, n); t->energy += sumsq(dv[i].mono, n); }
        t->low_state += rt_denorm_state_count(c);
        t->energy += e;
        if (b >= blocks - tail) t->tail_energy += e;
    }
}
static void run_core(RtCore* c, int blocks, int tail, Tally* t) { run_core_n(c, blocks, tail, N, bus, t); }

/* path tap: what the pathing accumulator hands the indirect decode */
static uint32_t g_path_sub;
static double   g_path_e;
static void dn_path_tap(void* ud, float* b, uint32_t n, const float* lp, const float* lq, const float* ambi, uint32_t ambi_ch) {
    (void)ud; (void)b; (void)lp; (void)lq;
    g_path_sub += n_sub(ambi, (size_t)ambi_ch * n);
    g_path_e   += sumsq(ambi, (size_t)ambi_ch * n);
}

int main(void) {
    char err[256];
    layout_default(&LD);
    hw_flush_off();
    const char* CLK = "bwa_dn_click.wav";         /* a click every 250 ms: the web stimulus */
    const char* ONE = "bwa_dn_one.wav";           /* one click, then 3 s of silence */
    if (!write_click_wav(CLK, RATE, RATE / 4) || !write_click_wav(ONE, 3 * RATE, 3 * RATE)) {
        printf("FAIL: write click wavs\n"); return 1;
    }
    const float qid[4] = { 0, 0, 0, 1 };

    /* 0. The switch works, and this environment produces subnormals with it off. Without this,
     *    every section below could pass because the hardware flushed for it. */
    {
        RtCore* c = rt_create(8, 4, RATE, CH);
        CHECK(c != NULL, "rt_create (switch)");
        if (c) {
            bwa_timestamp ts = { 0, 0 };
#if defined(TEST_X86)
            rt_render(c, bus, N, &ts);
            CHECK(!fp_makes_subnormals(), "x86: rt_render sets flush-to-zero by default");
#endif
            rt_set_hw_denormal_flush(c, 0);
            rt_render(c, bus, N, &ts);
            CHECK(fp_makes_subnormals(), "with the hardware flush off, an underflowing product is a subnormal");
            rt_destroy(c);
        }
    }

    /* 1. The reported case (web playground, medium boundary scene): a click train through the
     *    occlusion bands {1.0, 0.2, 0.033} at spread 0.8, direct-binaural mode 2. The spread share
     *    lands in the 16-channel SH field and the point share in the voice's tap, which are what
     *    the HRTF decode convolves. Two seconds, eight clicks.
     *    The two voice guards are pinned SEPARATELY here, and both are needed. With only the row
     *    flush deleted (states still snapped): 491 subnormal field samples and 51 on the tap,
     *    because the tail crosses the floor inside a block. With only voice_snap_states deleted:
     *    the outputs stay clean and 3533 states sit below the floor. */
    {
        RtCore* c = rt_create(8, 4, RATE, CH);
        CHECK(c != NULL, "rt_create (scene)");
        if (c) {
            rt_set_hw_denormal_flush(c, 0);
            rt_set_direct_ambi(c, 2);
            rt_set_listener(c, LD.ref, qid);
            const uint32_t snd = rt_load_sound(c, CLK, err, sizeof err);
            const uint32_t h = rt_source_create(c);
            const float bands[3] = { 1.0f, 0.2f, 0.033f };
            rt_source_set_pos(c, h, LD.ref[0], LD.ref[1] + 0.9f, LD.ref[2] - 2.2f);
            rt_source_set_spread(c, h, 0.8f);
            rt_source_set_doppler(c, h, true);
            rt_set_occlusion_eq(c, h, 0.03f, bands);  /* straight after the create, as a client does */
            rt_source_play(c, h, snd, true);
            rt_commit(c);
            Tally t; run_core(c, 376, 0, &t);
            printf("scene (occlusion + spread, binaural): energy %.3g, subnormals field %u tap %u bus %u, sub-floor states %u\n",
                   t.energy, t.sub_field, t.sub_tap, t.sub_bus, t.low_state);
            CHECK(snd && t.energy > 0.0, "scene: the click train renders");
            CHECK(t.sub_field == 0 && t.sub_tap == 0, "scene: no subnormal reaches the SH field or the point tap");
            CHECK(t.low_state == 0, "scene: no voice filter state is left below the floor at a block boundary");
            rt_destroy(c);
        }
    }

    /* 2. The same path with all three bands at the floor (the fastest poles the EQ can have) and
     *    the broadband level open. Red the same two ways as section 1 (36 subnormal field samples
     *    without the row flush, 598 sub-floor states without the state snap). */
    {
        RtCore* c = rt_create(8, 4, RATE, CH);
        CHECK(c != NULL, "rt_create (fast tail)");
        if (c) {
            rt_set_hw_denormal_flush(c, 0);
            rt_set_direct_ambi(c, 2);
            rt_set_listener(c, LD.ref, qid);
            const uint32_t snd = rt_load_sound(c, CLK, err, sizeof err);
            const uint32_t h = rt_source_create(c);
            const float bands[3] = { 0.f, 0.f, 0.f };
            rt_source_set_pos(c, h, LD.ref[0] + 1.f, LD.ref[1], LD.ref[2] - 2.f);
            rt_source_set_spread(c, h, 0.8f);
            rt_set_occlusion_eq(c, h, 1.0f, bands);
            rt_source_play(c, h, snd, true);
            rt_commit(c);
            Tally t; run_core(c, 376, 0, &t);
            printf("fast tail: energy %.3g, subnormals field %u tap %u bus %u, sub-floor states %u\n",
                   t.energy, t.sub_field, t.sub_tap, t.sub_bus, t.low_state);
            CHECK(snd && t.energy > 0.0, "fast tail: the click train renders");
            CHECK(t.sub_field == 0 && t.sub_tap == 0, "fast tail: a tail that crosses the floor inside a block is flushed from the rows");
            CHECK(t.low_state == 0, "fast tail: states cleared at the block boundary");
            rt_destroy(c);
        }
    }

    /* 3. The other per-voice filters on the speaker path: air absorption, the image sources' wall
     *    damping, the loudness shelf, the dual-band crossover on one voice and the spectral band
     *    splitter on another, Doppler on both. One click, then 2.5 s of zeros through a voice that
     *    keeps playing. Red without voice_snap_states (states stick; subnormals on the bus). */
    {
        RtCore* c = rt_create(8, 4, RATE, CH);
        CHECK(c != NULL, "rt_create (voice filters)");
        if (c) {
            rt_set_hw_denormal_flush(c, 0);
            rt_set_listener(c, LD.ref, qid);
            IsmRoom room; memset(&room, 0, sizeof room);
            room.w = 12.f; room.h = 6.f; room.d = 12.f; room.valid = 1;
            for (int f = 0; f < ISM_FACES; ++f) for (int b = 0; b < 3; ++b) room.absorb[f][b] = 0.1f + 0.3f * (float)b;
            rt_set_ism_room(c, &room);
            rt_set_dual_band(c, 1);
            rt_set_spread_mode(c, 2);
            const uint32_t snd = rt_load_sound(c, ONE, err, sizeof err);
            for (int k = 0; k < 2; ++k) {
                const uint32_t h = rt_source_create(c);
                rt_source_set_pos(c, h, LD.ref[0] + (k ? -3.f : 3.f), LD.ref[1], LD.ref[2] + 2.f);
                rt_source_set_air_absorption(c, h, true);
                rt_source_set_loudness_comp(c, h, true);
                rt_source_set_doppler(c, h, true);
                rt_source_set_ism(c, h, true);
                if (k) rt_source_set_spread(c, h, 0.5f);
                rt_source_play(c, h, snd, true);
            }
            rt_commit(c);
            Tally t; run_core(c, 470, 0, &t);
            printf("voice filters (air, ISM, shelf, crossover, band split): energy %.3g, bus subnormals %u, sub-floor states %u\n",
                   t.energy, t.sub_bus, t.low_state);
            CHECK(snd && t.energy > 0.0, "voice filters: the click renders");
            CHECK(t.sub_bus == 0, "voice filters: no subnormal on the bus");
            CHECK(t.low_state == 0, "voice filters: no state left below the floor");
            rt_destroy(c);
        }
    }

    /* 4. The FDN, through the aux send, at a short decay (RT60 0.1 s low, 0.05 s high) so the tail
     *    passes the floor about a second after the click. Its state is seconds of delay line and
     *    is not reachable from here, so the checks are on the bus: no subnormal, and the tail
     *    ends in EXACT silence (the last 0.5 s). Red without the two bwa_snap calls in fdn_tap
     *    (300882 subnormal bus samples). The exact-silence check did NOT go red with them: on this
     *    box the unguarded tail also reaches zero in the end. It stays as a check that the guard
     *    leaves nothing circulating. */
    {
        RtCore* c = rt_create(8, 4, RATE, CH);
        Fdn* f = fdn_create(&LD, RATE, CH, 1);
        CHECK(c != NULL && f != NULL, "rt_create + fdn_create");
        if (c && f) {
            rt_set_hw_denormal_flush(c, 0);
            rt_set_listener(c, LD.ref, qid);
            fdn_set_decay(f, 0.1f, 0.05f, 2000.f);
            rt_set_bus_tap(c, fdn_tap, f);
            const uint32_t snd = rt_load_sound(c, ONE, err, sizeof err);
            const uint32_t h = rt_source_create(c);
            rt_source_set_pos(c, h, LD.ref[0] + 2.f, LD.ref[1], LD.ref[2]);
            rt_source_set_reflections(c, h, true);
            rt_source_play(c, h, snd, false);
            rt_commit(c);
            Tally t; run_core(c, 540, 94, &t);
            printf("FDN: energy %.3g, bus subnormals %u, energy of the last 0.5 s %.3g\n", t.energy, t.sub_bus, t.tail_energy);
            CHECK(snd && t.energy > 0.0, "FDN: the tail renders");
            CHECK(t.sub_bus == 0, "FDN: no subnormal on the bus while the tail dies");
            CHECK(t.tail_energy == 0.0, "FDN: the tail ends in exact silence");
            rt_set_bus_tap(c, NULL, NULL);
        }
        if (c) rt_destroy(c);
        if (f) fdn_destroy(f);
    }

    /* 5. The align stage's room EQ: a -12 dB cut at 100 Hz, Q 2, on every speaker, the listener on
     *    the seat so the static filter is engaged. NOT pinned any more: this section went red
     *    without the bwa_snap calls in align_process while the row was unflushed (the unguarded
     *    ring-out was still 1.8e-81 in the last 0.5 s). The row flush that section 11 pins now
     *    hides the states, the Aligner is opaque, and this pole is too slow to cross from the
     *    floor inside a block, so with EITHER guard deleted alone this section stays green. It is
     *    kept as the slow-filter case; a state probe on the Aligner is what would pin the snap. */
    {
        RtCore* c = rt_create(8, 4, RATE, CH);
        CHECK(c != NULL, "rt_create (room EQ)");
        if (c) {
            static Layout S; layout_default(&S);
            for (uint32_t k = 0; k < S.count; ++k) {
                S.speakers[k].room_eq_count = 1;
                S.speakers[k].room_eq[0].fc = 100.f; S.speakers[k].room_eq[0].gain_db = -12.f; S.speakers[k].room_eq[0].q = 2.f;
            }
            CHECK(rt_set_layout(c, &S), "rt_set_layout (room EQ)");
            rt_set_hw_denormal_flush(c, 0);
            rt_set_listener(c, S.ref, qid);
            const uint32_t snd = rt_load_sound(c, ONE, err, sizeof err);
            const uint32_t h = rt_source_create(c);
            rt_source_set_pos(c, h, S.ref[0] + 2.f, S.ref[1], S.ref[2] + 1.f);
            rt_source_play(c, h, snd, true);
            rt_commit(c);
            Tally t; run_core(c, 470, 94, &t);
            printf("room EQ: energy %.3g, bus subnormals %u, energy of the last 0.5 s %.3g\n", t.energy, t.sub_bus, t.tail_energy);
            CHECK(snd && t.energy > 0.0, "room EQ: the click renders");
            CHECK(t.sub_bus == 0, "room EQ: no subnormal on the bus while the cut rings out");
            CHECK(t.tail_energy == 0.0, "room EQ: the ring-out ends in exact silence");
            rt_destroy(c);
        }
    }

    /* 6. An ambisonic bed through the matrix decode with the band-split max-rE taper, so the
     *    taper's crossover one-pole (re_lp) runs on every SH channel. Eight clicks.
     *    Red without bed_snap_states (1436 sub-floor states, the bus clean). NOT pinned here: the
     *    row flush beside it. The 700 Hz pole falls 10 decades in a 256-frame chunk, so from the
     *    floor it cannot reach the subnormals before the state snap clears it; with the vec_snap
     *    calls deleted this section stays green. Section 7 is what pins those calls. */
    const char* BED4 = "bwa_dn_bed4.wav";
    const float a4[4] = { 1.f, 0.5f, 0.25f, 0.7f };
    const int have_bed4 = write_click_bed_wav(BED4, 4, a4, RATE, RATE / 4);
    CHECK(have_bed4, "write the 4-channel click bed");
    {
        RtCore* c = rt_create(8, 4, RATE, CH);
        CHECK(c != NULL, "rt_create (bed, max-rE split)");
        if (c && have_bed4) {
            rt_set_hw_denormal_flush(c, 0);
            rt_set_listener(c, LD.ref, qid);
            rt_set_max_re(c, 1); rt_set_max_re_split(c, 1);
            const uint32_t snd = rt_load_ambix(c, BED4, err, sizeof err);
            const uint32_t h = rt_source_create(c);
            rt_source_play(c, h, snd, true);
            rt_commit(c);
            Tally t; run_core(c, 376, 0, &t);
            printf("bed, max-rE split: energy %.3g, bus subnormals %u, sub-floor states %u\n", t.energy, t.sub_bus, t.low_state);
            CHECK(snd && t.energy > 0.0, "bed, max-rE split: the click bed renders");
            CHECK(t.sub_bus == 0, "bed, max-rE split: no subnormal on the bus");
            CHECK(t.low_state == 0, "bed, max-rE split: no taper state left below the floor");
        }
        if (c) rt_destroy(c);
    }

    /* 7. The imported two-band decoder at the top of its legal crossover range (4 kHz): the
     *    splitter's poles sit at 0.58, so a tail crosses from the floor to the subnormals in about
     *    80 samples, well inside a chunk. That is what the bed's ROW flush is for. A third-order
     *    bed, so imp_lz1 / imp_lz2 / imp_ap run on all 16 channels.
     *    Red without either vec_snap in mix_bed, each deleted alone (5155 subnormal bus samples
     *    without the HF rows' flush, 4972 without the LF rows'), and red without bed_snap_states
     *    (17834 sub-floor states, the bus clean). */
    {
        static Layout LI; layout_default(&LI);
        BedDecoder* d0 = &LI.bed.dec[0];
        memset(d0, 0, sizeof *d0);
        d0->set = 0; d0->order = 3;                                 /* full3 */
        CHECK(allrad_build_decode(&LI, d0->hf) == 1, "imported bed: AllRAD matrix for the import");
        d0->two_band = 1; d0->xover_hz = 4000.f;
        for (int k = 0; k < CH; ++k) for (int j = 0; j < BWA_AMBI_CH; ++j) d0->dlf[k][j] = 0.25f * d0->hf[k][j];
        LI.bed.ndec = 1;
        const char* BED16 = "bwa_dn_bed16.wav";
        float a16[16];
        for (int k = 0; k < 16; ++k) a16[k] = 0.7f / (float)(1 + k);
        RtCore* c = rt_create(8, 4, RATE, CH);
        CHECK(c != NULL && write_click_bed_wav(BED16, 16, a16, RATE, RATE / 4), "rt_create + click bed (imported two-band)");
        if (c) {
            rt_set_layout(c, &LI); rt_set_bed_decoder(c, 3);
            CHECK(rt_bed_imported(c), "imported bed: the two-band decoder is in use");
            rt_set_hw_denormal_flush(c, 0);
            rt_set_listener(c, LI.ref, qid);
            const uint32_t snd = rt_load_ambix(c, BED16, err, sizeof err);
            const uint32_t h = rt_source_create(c);
            rt_source_play(c, h, snd, true);
            rt_commit(c);
            Tally t; run_core(c, 376, 0, &t);
            printf("bed, imported two-band at 4 kHz: energy %.3g, bus subnormals %u, sub-floor states %u\n", t.energy, t.sub_bus, t.low_state);
            CHECK(snd && t.energy > 0.0, "imported bed: the click bed renders");
            CHECK(t.sub_bus == 0, "imported bed: the splitter's tail is flushed from the rows");
            CHECK(t.low_state == 0, "imported bed: no splitter state left below the floor");
            rt_destroy(c);
        }
        remove(BED16);
    }

    /* 8. The parametric bed renderer: its three band-split one-poles (ParaBed.lp) per B-format
     *    channel. The path has no private row to flush (the loop is sample-major into the shared
     *    buses), so the state snap at the end of the parametric loop is its whole guard, and both
     *    checks pin it: without it, 250224 subnormal bus samples and 4221 sub-floor states. With
     *    it the bus count measures 0, these poles being too slow to cross inside a chunk. */
    {
        RtCore* c = rt_create(8, 4, RATE, CH);
        CHECK(c != NULL, "rt_create (parametric bed)");
        if (c && have_bed4) {
            rt_set_hw_denormal_flush(c, 0);
            rt_set_listener(c, LD.ref, qid);
            rt_set_max_re(c, 0);
            rt_set_bed_renderer(c, 1);
            const uint32_t snd = rt_load_ambix(c, BED4, err, sizeof err);
            const uint32_t h = rt_source_create(c);
            rt_source_play(c, h, snd, true);
            rt_commit(c);
            Tally t; run_core(c, 376, 0, &t);
            printf("bed, parametric: energy %.3g, bus subnormals %u, sub-floor states %u\n", t.energy, t.sub_bus, t.low_state);
            CHECK(snd && t.energy > 0.0, "parametric bed: the click bed renders");
            CHECK(t.low_state == 0, "parametric bed: no band-split state left below the floor");
            CHECK(t.sub_bus == 0, "parametric bed: no subnormal on the bus");
        }
        if (c) rt_destroy(c);
    }
    remove(BED4);

    /* 9. The near-field shelf (nf_lp) and the pathing EQ (path_eq), which section 3 does not run:
     *    a source 0.25 m from the head with proximity on, and an indirect field published with the
     *    scene's bands, read back through a path tap. Each proven alone, with the probe left
     *    whole (the entry kept in the list, its value saved and restored around the snap): nf_lp
     *    unsnapped leaves 340 sub-floor states, path_eq 3533. Without the pathing row's vec_snap
     *    in mix_voice: 372 subnormal samples in the path field. NOT pinned: a subnormal on the
     *    BUS from the near-field shelf, its 300 Hz pole being too slow to cross inside a chunk. */
    {
        RtCore* c = rt_create(8, 4, RATE, CH);
        CHECK(c != NULL, "rt_create (near field + pathing EQ)");
        if (c) {
            rt_set_hw_denormal_flush(c, 0);
            rt_set_listener(c, LD.ref, qid);
            const uint32_t snd = rt_load_sound(c, CLK, err, sizeof err);
            const uint32_t h = rt_source_create(c);
            rt_source_set_pos(c, h, LD.ref[0] + 0.25f, LD.ref[1], LD.ref[2]);
            rt_source_set_proximity(c, h, true);
            rt_set_path_tap(c, dn_path_tap, NULL, 4);
            rt_source_set_pathing(c, h, true);
            const float shc[4] = { 0.5f, 0.25f, -0.1f, 0.3f };
            const float peq[3] = { 1.0f, 0.2f, 0.033f };
            rt_set_pathing(c, h, shc, peq, 4);
            rt_source_play(c, h, snd, true);
            rt_commit(c);
            g_path_sub = 0; g_path_e = 0.0;
            Tally t; run_core(c, 376, 0, &t);
            printf("near field + pathing EQ: energy %.3g, path energy %.3g, subnormals bus %u path %u, sub-floor states %u\n",
                   t.energy, g_path_e, t.sub_bus, g_path_sub, t.low_state);
            CHECK(snd && t.energy > 0.0 && g_path_e > 0.0, "near field + pathing EQ: the click renders on the bus and in the path field");
            CHECK(t.sub_bus == 0 && g_path_sub == 0, "near field + pathing EQ: no subnormal on the bus or in the path field");
            CHECK(t.low_state == 0, "near field + pathing EQ: no state left below the floor");
            rt_set_path_tap(c, NULL, NULL, 0);
            rt_destroy(c);
        }
    }

    /* 10. A voice routed to one channel with Doppler on: its delay target becomes 0 and the two
     *     32 ms poles glide the read delay down to it, which is the reason dop_dtgt and dop_delay
     *     are in the state list. Unguarded, the delay sticks at a subnormal for good and every
     *     sample pays for it. The delay is a state, not a signal, so only the state checks can see
     *     it. Five seconds: the glide needs about 1.7 s to reach the floor from 420 samples.
     *     Red with the two entries unsnapped (probe left whole, as in section 9): the delay rests
     *     at 2.15e-42 samples and 1232 sub-floor states are counted. */
    {
        RtCore* c = rt_create(8, 4, RATE, CH);
        CHECK(c != NULL, "rt_create (routed Doppler)");
        if (c) {
            rt_set_hw_denormal_flush(c, 0);
            rt_set_listener(c, LD.ref, qid);
            const uint32_t snd = rt_load_sound(c, CLK, err, sizeof err);
            const uint32_t h = rt_source_create(c);
            rt_source_set_pos(c, h, LD.ref[0] + 3.f, LD.ref[1], LD.ref[2]);
            rt_source_set_doppler(c, h, true);
            rt_source_play(c, h, snd, true);
            rt_commit(c);
            Tally t0; run_core(c, 20, 0, &t0);
            const float before = rt_doppler_delay(c, h);
            rt_source_set_channel(c, h, 3);
            Tally t; run_core(c, 940, 0, &t);
            const float after = rt_doppler_delay(c, h);
            printf("routed Doppler: delay %.1f samples before the route, %.3g after 5 s, sub-floor states %u\n",
                   before, after, t0.low_state + t.low_state);
            CHECK(snd && t.energy > 0.0 && before > 100.f, "routed Doppler: the voice renders with a real delay before the route");
            CHECK(t0.low_state + t.low_state == 0, "routed Doppler: the glide never rests below the floor");
            CHECK(after == 0.f, "routed Doppler: the glide lands on exactly 0");
            rt_destroy(c);
        }
    }

    /* 11. The room EQ again with a FAST section, at three block sizes: a -6 dB cut at 1 kHz, Q 1
     *     (the top of the layout's legal range). Section 5's 100 Hz cut is too slow to cross from
     *     the floor to the subnormals inside a block, so it cannot see a missing output flush; this
     *     one does. Red without the vec_snap in align_process's room-EQ loop at 512 frames (1348
     *     subnormal bus samples) and at 1024 (33427). The 256-frame run did NOT go red (0): one
     *     block is too short for this pole, so only the larger two pin the call. The state snap
     *     beside it is not pinned by anything, see section 5. */
    for (int q = 0; q < 3; ++q) {
        const uint32_t n = BLOCKS3[q];
        RtCore* c = rt_create(8, 4, RATE, CH);
        CHECK(c != NULL, "rt_create (fast room EQ)");
        if (c) {
            static Layout S; layout_default(&S);
            for (uint32_t k = 0; k < S.count; ++k) {
                S.speakers[k].room_eq_count = 1;
                S.speakers[k].room_eq[0].fc = 1000.f; S.speakers[k].room_eq[0].gain_db = -6.f; S.speakers[k].room_eq[0].q = 1.f;
            }
            CHECK(rt_set_layout(c, &S), "rt_set_layout (fast room EQ)");
            rt_set_hw_denormal_flush(c, 0);
            rt_set_listener(c, S.ref, qid);
            const uint32_t snd = rt_load_sound(c, CLK, err, sizeof err);
            const uint32_t h = rt_source_create(c);
            rt_source_set_pos(c, h, S.ref[0] + 2.f, S.ref[1], S.ref[2] + 1.f);
            rt_source_play(c, h, snd, true);
            rt_commit(c);
            Tally t; run_core_n(c, (int)(2 * RATE / n), 0, n, big, &t);
            printf("room EQ, 1 kHz cut, %u-frame blocks: energy %.3g, bus subnormals %u\n", n, t.energy, t.sub_bus);
            CHECK(snd && t.energy > 0.0, "fast room EQ: the click train renders");
            CHECK(t.sub_bus == 0, "fast room EQ: a tail that crosses the floor inside a block is flushed from the bus");
            rt_destroy(c);
        }
    }

    /* The stages below are not reached through rt_render, so they run on this thread directly;
     * rt_render left the mode off (section 0 showed it), and it is cleared again to be sure. */
    hw_flush_off();
    CHECK(fp_makes_subnormals(), "the direct sections run with the hardware flush off");

    /* 12. The directivity comp's shelf (dirstage.c): -6 dB at 1 kHz on every channel, a click once
     *    the gain glide has landed, then silence. Red without the bwa_snap calls at its state
     *    write-back (states and bus). */
    {
        static DirStage ds;
        static float sh[CH];
        static float clk[N];
        click_fill(clk, N, N);
        CHECK(dirstage_init(&ds, CH, 1000.f, RATE, 24.f), "dirstage_init");
        for (int k = 0; k < CH; ++k) sh[k] = -6.f - 0.05f * (float)k;
        dirstage_targets(&ds, NULL, sh, 6.f, 10.f);
        uint32_t sub = 0, low = 0; double e = 0;
        for (int b = 0; b < 300; ++b) {
            memset(bus, 0, sizeof bus);
            if (b == 100) for (int k = 0; k < CH; ++k) memcpy(&bus[(size_t)k * N], clk, sizeof clk);
            dirstage_process(&ds, bus, N);
            sub += n_sub(bus, (size_t)CH * N);
            low += n_low(ds.x1, CH) + n_low(ds.x2, CH) + n_low(ds.y1, CH) + n_low(ds.y2, CH);
            e += sumsq(bus, (size_t)CH * N);
        }
        printf("directivity shelf: energy %.3g, bus subnormals %u, sub-floor states %u\n", e, sub, low);
        CHECK(e > 0.0 && sub == 0 && low == 0, "directivity shelf: no subnormal on the bus, no state below the floor");
    }

    /* 13. The same shelf at 2.9 kHz (the 4410A's crossover), at three block sizes, under a click
     *     train. The 1 kHz shelf above is slow enough that the state snap alone keeps its rows
     *     clean up to 1024 frames; this one crosses inside a block. Red without the vec_snap in
     *     dirstage_process's copy-back at all three sizes (2216, 16704 and 67264 subnormal bus
     *     samples over the 26 channels), and red without the state snap alone (states only: 19084,
     *     9568 and 4784 counted). */
    for (int q = 0; q < 3; ++q) {
        const uint32_t n = BLOCKS3[q];
        static DirStage ds;
        static float sh[CH];
        static float sig[2 * RATE];
        click_fill(sig, 2 * RATE, RATE / 4);
        CHECK(dirstage_init(&ds, CH, 2900.f, RATE, 24.f), "dirstage_init (2.9 kHz)");
        for (int k = 0; k < CH; ++k) sh[k] = -6.f - 0.05f * (float)k;
        dirstage_targets(&ds, NULL, sh, 6.f, 10.f);
        const int pre = (int)(RATE / n), run = (int)(2 * RATE / n);   /* 1 s of zeros lands the glide */
        uint32_t sub = 0, low = 0, pos = 0; double e = 0;
        for (int b = 0; b < pre + run; ++b) {
            memset(big, 0, (size_t)CH * n * sizeof(float));
            if (b >= pre) { for (int k = 0; k < CH; ++k) memcpy(&big[(size_t)k * n], sig + pos, (size_t)n * sizeof(float)); pos += n; }
            dirstage_process(&ds, big, n);
            sub += n_sub(big, (size_t)CH * n);
            low += n_low(ds.x1, CH) + n_low(ds.x2, CH) + n_low(ds.y1, CH) + n_low(ds.y2, CH);
            e += sumsq(big, (size_t)CH * n);
        }
        printf("directivity shelf, 2.9 kHz, %u-frame blocks: energy %.3g, bus subnormals %u, sub-floor states %u\n", n, e, sub, low);
        CHECK(e > 0.0 && sub == 0, "fast directivity shelf: a tail that crosses the floor inside a block is flushed from the bus");
        CHECK(low == 0, "fast directivity shelf: no state below the floor");
    }

    /* 14. The headphone EQ cascade (hpeq.c): a narrow LF cut, a peak and a shelf. Red without the
     *    bwa_snap_n calls in hpeq_apply (states and output). */
    {
        static HpEqDesign d; static HpEqState st;
        static float st2[2 * N];
        static float clk[N];
        click_fill(clk, N, N);
        memset(&d, 0, sizeof d);
        d.preamp = 0.7f; d.nsec = 3;
        bwa_biquad_rbj_hz(BWA_BIQUAD_PEAK,      100.f,  4.f,   -6.f, (double)RATE, d.sec[0]);
        bwa_biquad_rbj_hz(BWA_BIQUAD_PEAK,      3000.f, 2.f,    4.f, (double)RATE, d.sec[1]);
        bwa_biquad_rbj_hz(BWA_BIQUAD_HIGHSHELF, 8000.f, 0.707f, -3.f, (double)RATE, d.sec[2]);
        hpeq_state_reset(&st); st.mix = 1.f;
        uint32_t sub = 0, low = 0; double e = 0;
        for (int b = 0; b < 500; ++b) {
            memset(st2, 0, sizeof st2);
            if (b == 2) { memcpy(st2, clk, sizeof clk); memcpy(st2 + N, clk, sizeof clk); }
            hpeq_apply(&d, &st, st2, N, 1.f);
            sub += n_sub(st2, 2 * N);
            for (int ch = 0; ch < 2; ++ch)
                low += n_low(st.x1[ch], 3) + n_low(st.x2[ch], 3) + n_low(st.y1[ch], 3) + n_low(st.y2[ch], 3);
            e += sumsq(st2, 2 * N);
        }
        printf("headphone EQ: energy %.3g, output subnormals %u, sub-floor states %u\n", e, sub, low);
        CHECK(e > 0.0 && sub == 0 && low == 0, "headphone EQ: no subnormal out, no state below the floor");
    }

    /* 15. The cascade with FAST sections only (a 3 kHz peak at Q 0.7 and an 8 kHz shelf), at three
     *     block sizes, under a click train: the narrow 100 Hz cut above rings too slowly to cross
     *     inside a block. Red without the vec_snap on hpeq_apply's output rows at all three
     *     sizes (316, 580 and 616 subnormal output samples), and red without the state snap alone
     *     (states only: 60, 24 and 12 counted). */
    for (int q = 0; q < 3; ++q) {
        const uint32_t n = BLOCKS3[q];
        static HpEqDesign d; static HpEqState st;
        static float st2[2 * NBIG];
        static float sig[2 * RATE];
        click_fill(sig, 2 * RATE, RATE / 4);
        memset(&d, 0, sizeof d);
        d.preamp = 0.7f; d.nsec = 2;
        bwa_biquad_rbj_hz(BWA_BIQUAD_PEAK,      3000.f, 0.7f,   -6.f, (double)RATE, d.sec[0]);
        bwa_biquad_rbj_hz(BWA_BIQUAD_HIGHSHELF, 8000.f, 0.707f, -3.f, (double)RATE, d.sec[1]);
        hpeq_state_reset(&st); st.mix = 1.f;
        uint32_t sub = 0, low = 0, pos = 0; double e = 0;
        for (int b = 0; b < (int)(2 * RATE / n); ++b) {
            memcpy(st2, sig + pos, (size_t)n * sizeof(float)); memcpy(st2 + n, sig + pos, (size_t)n * sizeof(float)); pos += n;
            hpeq_apply(&d, &st, st2, n, 1.f);
            sub += n_sub(st2, (size_t)2 * n);
            for (int ch = 0; ch < 2; ++ch)
                low += n_low(st.x1[ch], 2) + n_low(st.x2[ch], 2) + n_low(st.y1[ch], 2) + n_low(st.y2[ch], 2);
            e += sumsq(st2, (size_t)2 * n);
        }
        printf("headphone EQ, fast sections, %u-frame blocks: energy %.3g, output subnormals %u, sub-floor states %u\n", n, e, sub, low);
        CHECK(e > 0.0 && sub == 0, "fast headphone EQ: a tail that crosses the floor inside a block is flushed from the output");
        CHECK(low == 0, "fast headphone EQ: no state below the floor");
    }

    /* 16. The array-sim room (arraysim.c): a two-band directivity model, the listener off the seat
     *    so the graphic EQ engages, a click on every channel, then silence. The EQ states are
     *    private, and the output flush hides them from this check: with the state snap deleted the
     *    section stays green (the cost would be assists inside the EQ, which no assertion here can
     *    see). What it does pin is the output flush: red without the vec_snap loop in
     *    arraysim_apply. */
    {
        static Layout DL; DL = LD;
        DL.dir.nband = 2; DL.dir.nang = 5; DL.dir.split_hz = 1000.f;
        DL.dir.band_hz[0] = 250.f; DL.dir.band_hz[1] = 4000.f;
        const float ang[5] = { 0.f, 30.f, 60.f, 90.f, 180.f };
        for (int a = 0; a < 5; ++a) {
            DL.dir.ang_deg[a] = ang[a];
            DL.dir.loss_db[0][a] = -0.1f * ang[a];
            DL.dir.loss_db[1][a] = -0.3f * ang[a];
        }
        ArraySim* as = arraysim_create(&DL, RATE, N);
        CHECK(as != NULL, "arraysim_create");
        if (as) {
            static float clk[N];
            click_fill(clk, N, N);
            const float p[3] = { DL.ref[0] + 1.0f, DL.ref[1], DL.ref[2] + 0.5f };
            uint32_t sub = 0; double e = 0;
            for (int b = 0; b < 400; ++b) {
                memset(bus, 0, sizeof bus);
                if (b == 100) for (int k = 0; k < CH; ++k) memcpy(&bus[(size_t)k * N], clk, sizeof clk);
                const float* out = arraysim_apply(as, bus, p, 343.f, N);
                sub += n_sub(out, (size_t)CH * N);
                e += sumsq(out, (size_t)CH * N);
            }
            printf("array-sim room: bands %u, energy %.3g, output subnormals %u\n", arraysim_eq_bands(as, NULL), e, sub);
            CHECK(arraysim_eq_bands(as, NULL) > 0 && e > 0.0, "array-sim room: the EQ is built and the click renders");
            CHECK(sub == 0, "array-sim room: no subnormal leaves the stage");
            arraysim_destroy(as);
        }
    }

    remove(CLK); remove(ONE);
    printf("%s\n", fails ? "FAIL: denormal guard" : "PASS: no subnormal on any guarded path with the hardware flush off");
    return fails ? 1 : 0;
}
