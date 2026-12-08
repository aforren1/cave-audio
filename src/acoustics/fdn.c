/*
 * fdn.c — see fdn.h. Structure per sample:
 *
 *   read each line's delayed sample -> per-line 2-band decay filter (one-pole crossover between the
 *   low/high band gains, both derived from that line's length + its DIRECTION-scaled decay times)
 *   -> line outputs y[16] -> bus += gain * Dcomb[channels][16] * y (each line rendered as a plane wave
 *   from its Fibonacci-sphere direction) -> Householder feedback (I - 2/N J, orthogonal = lossless
 *   prototype; the decay filters are the only loss) + the aux input (alternating-sign injection)
 *   -> write back into the delay lines.
 *
 * Line lengths are co-prime-ish (odd, spread 23..90 ms) so modes don't stack. Everything is sized
 * at create; the tap does no allocation. Cost ~ (16 filters + 32 feedback ops + 26x16 render MACs)
 * per sample ~= 0.5 MAC/sample/output-channel — comparable to one voice.
 */
#include "acoustics/fdn.h"
#include "spatial/allrad.h"
#include "spatial/epad.h"
#include "spatial/ambisonics.h"
#include "core/bits.h"          /* bwa_pow2_ge */
#include "dsp/denorm.h"         /* bwa_snap: the tail must not circulate below the floor */

#include <math.h>
#include <stdatomic.h>     /* wet gain: control thread writes it live, the tap reads it (like steam_reflect) */
#include <stdlib.h>
#include <string.h>

#define FDN_N 16

static const float fdn_ms[FDN_N] = {   /* line delays (ms); odd-sample rounding keeps them co-prime-ish */
    23.0f, 27.7f, 31.9f, 36.7f, 41.3f, 46.1f, 50.9f, 55.1f,
    59.3f, 63.1f, 67.9f, 71.3f, 76.7f, 81.1f, 85.7f, 89.9f
};

struct Fdn {
    uint32_t channels, sample_rate;
    uint32_t len[FDN_N];          /* delay in samples (odd) */
    uint32_t rlen[FDN_N], rmask[FDN_N];
    float*   ring[FDN_N];         /* one slice each of `mem` */
    float*   mem;
    uint32_t w;                   /* shared sample counter (each ring indexes it modulo its own pow2) */
    float    dir[FDN_N][3];       /* line directions, room axes (Fibonacci sphere) */
    float    dcomb[BWA_CHANNELS][FDN_N];   /* line -> speaker render (bed decode of each line's plane wave) */
    float    dcomb_re[BWA_CHANNELS][FDN_N];/* the same render with max-rE tapered encodes (fdn_set_max_re) */
    _Atomic int max_re;           /* live A/B target; the tap crossfades re_cur toward it */
    float    re_cur;              /* audio-thread crossfade state (0 = dcomb .. 1 = dcomb_re) */
    float    in_g[FDN_N];         /* aux injection gains (alternating sign, 1/sqrt(N)) */
    /* per-line decay filter: y = g_hf*x + (g_lf - g_hf)*lp, lp += a*(x - lp) */
    float    g_lf[FDN_N], g_hf[FDN_N], lp[FDN_N], xa;
    /* design parameters (kept to re-derive the gains when either setter runs) */
    float    rt_low, rt_high, xover_hz;
    float    ddir[3], dfactor;    /* anisotropy: decay-time scale toward ddir */
    /* LIVE decay retune (fdn_set_decay while the tap runs): the setter stages the three parameters
     * atomically + bumps decay_seq; the tap re-derives target gains on a seq change and ramps
     * g_lf/g_hf/xa there across ONE block (per-sample steps, landing exactly — invariant 4; the
     * loss gains scale the tail signal directly, so a raw step would step the output). The plain
     * fields above stay the LOAD-TIME view (create / set_decay_direction, never read by the tap). */
    _Atomic float    rt_low_st, rt_high_st, xover_st;
    _Atomic uint32_t decay_seq;
    uint32_t decay_seen;          /* audio-thread-only */
    float    glf_t[FDN_N], ghf_t[FDN_N], xa_t;   /* audio-thread ramp targets (derived on seq change) */
    _Atomic float gain;           /* wet return level target (written live by the control thread) */
    float    gain_cur;            /* per-block ramp state (audio-thread-only) */
};

/* Line directions use the shared fib_sphere_dir (ambisonics.h) — same float construction as allrad.c. */

/* derive every line's band gains from (rt_low, rt_high, xover) x the direction scale:
 * g = 10^(-3 * len / (rt60_eff * fs)), the standard FDN loss for a target decay. Writes into
 * caller-supplied arrays so the load-time path fills the live gains and the tap fills its ramp
 * targets from the same math. */
static void fdn_derive(const Fdn* f, float rt_low, float rt_high, float xover_hz,
                       float* glf, float* ghf, float* xa) {
    for (int l = 0; l < FDN_N; ++l) {
        float wdir = 0.5f + 0.5f * (f->dir[l][0]*f->ddir[0] + f->dir[l][1]*f->ddir[1] + f->dir[l][2]*f->ddir[2]);
        float scale = 1.f + (f->dfactor - 1.f) * wdir;          /* 1 away from ddir .. factor toward it */
        float rlo = rt_low  * scale, rhi = rt_high * scale;
        glf[l] = powf(10.f, -3.f * (float)f->len[l] / (rlo * (float)f->sample_rate));
        ghf[l] = powf(10.f, -3.f * (float)f->len[l] / (rhi * (float)f->sample_rate));
    }
    *xa = 1.f - expf(-6.2831853f * xover_hz / (float)f->sample_rate);
}

static void fdn_gains(Fdn* f) { fdn_derive(f, f->rt_low, f->rt_high, f->xover_hz, f->g_lf, f->g_hf, &f->xa); }

Fdn* fdn_create(const Layout* L, uint32_t sample_rate, uint32_t channels, int bed_decoder) {
    if (!L || sample_rate == 0 || channels == 0 || channels > BWA_CHANNELS) return NULL;
    Fdn* f = (Fdn*)calloc(1, sizeof *f);
    if (!f) return NULL;
    f->channels = channels; f->sample_rate = sample_rate;
    size_t total = 0;
    for (int l = 0; l < FDN_N; ++l) {
        uint32_t len = (uint32_t)(fdn_ms[l] * 1e-3f * (float)sample_rate) | 1u;   /* odd */
        f->len[l] = len;
        uint32_t rl = bwa_pow2_ge(len + 1);
        f->rlen[l] = rl; f->rmask[l] = rl - 1;
        total += rl;
    }
    f->mem = (float*)calloc(total, sizeof(float));
    if (!f->mem) { free(f); return NULL; }
    size_t at = 0;
    for (int l = 0; l < FDN_N; ++l) { f->ring[l] = f->mem + at; at += f->rlen[l]; }

    /* line -> speaker render: each line is a plane wave from its direction, decoded through the
     * layout's bed decode. `bed_decoder` is the rt-internal id engine.c maps from the public enum:
     * 2 = EPAD renders the lines through the same energy-preserving decode the beds use; 3 = the
     * layout's IMPORTED full decoder a 3rd-order bed would get (the lines encode at 3rd order; its HF
     * matrix: a diffuse tail has no low-band image to
     * velocity-match), and since that matrix is FINAL its max-rE "render" is the same matrix, so
     * fdn_set_max_re cannot taper it a second time; anything else keeps the FDN's house AllRAD
     * (the sampling form below is only the non-triangulable fallback, mirroring rt.c's
     * build_bed_decode fallback — not selectable). */
    float dec[BWA_CHANNELS][BWA_AMBI_CH];
    float rw[BWA_AMBI_CH];
    ambi_max_re_weights(BWA_AMBI_ORDER, rw);                    /* the lines encode at full order */
    int built = 0;
    const BedDecoder* imp = (bed_decoder == 3) ? layout_bed_decoder_for(&L->bed, 0 /* full */, BWA_AMBI_ORDER, NULL) : NULL;
    if (imp) {
        memcpy(dec, imp->hf, sizeof dec);
        built = 1;
    }
    if (!built && bed_decoder == 2) built = epad_build_decode(L, dec);
    if (!built)           built = allrad_build_decode(L, dec);
    if (!built) ambi_sad_decode(L, L->count, dec);              /* shared sampling decode (degenerate-array fallback) */
    for (int l = 0; l < FDN_N; ++l) {
        fib_sphere_dir(l, FDN_N, f->dir[l]);
        float ad[3]; room_to_ambi(f->dir[l], ad);                     /* room -> ambi (z,x,y) */
        float y[BWA_AMBI_CH]; ambi_encode_sn3d(ad, y);
        for (uint32_t s = 0; s < channels; ++s) {
            float acc = 0.f, acr = 0.f;
            for (int k = 0; k < BWA_AMBI_CH; ++k) { acc += dec[s][k] * y[k]; acr += dec[s][k] * y[k] * rw[k]; }
            f->dcomb[s][l]    = acc;
            /* the max-rE render of the same line. An imported matrix is final, so its "tapered" render
             * IS the plain one: copied, because a weight of 1 does not make the two sums equal where the
             * compiler fuses one multiply-add and not the other (clang on arm64 does) */
            f->dcomb_re[s][l] = imp ? acc : acr;
        }
        f->in_g[l] = ((l & 1) ? 1.f : -1.f) * 0.25f;            /* 1/sqrt(N), alternating sign */
    }

    f->rt_low = 1.2f; f->rt_high = 0.7f; f->xover_hz = 2000.f;
    f->ddir[0] = f->ddir[1] = f->ddir[2] = 0.f; f->dfactor = 1.f;   /* uniform until configured */
    atomic_store_explicit(&f->gain, 1.f, memory_order_relaxed);
    f->gain_cur = 1.f;
    atomic_store_explicit(&f->rt_low_st,  f->rt_low,   memory_order_relaxed);
    atomic_store_explicit(&f->rt_high_st, f->rt_high,  memory_order_relaxed);
    atomic_store_explicit(&f->xover_st,   f->xover_hz, memory_order_relaxed);
    fdn_gains(f);
    return f;
}

void fdn_destroy(Fdn* f) { if (f) { free(f->mem); free(f); } }

/* LIVE-safe (control thread, any time): stages the clamped parameters atomically and bumps the
 * seq; the TAP re-derives + ramps the loss gains on its next block (one-block transition — the
 * decay morphs in ~5 ms with no step in the tail). The plain fields are updated too, but only for
 * the load-time paths (fdn_set_decay_direction's re-derive) — the tap never reads them, and
 * fdn_gains is NOT called here (its direct g_lf/g_hf write would race a running tap). */
void fdn_set_decay(Fdn* f, float rt60_low_s, float rt60_high_s, float xover_hz) {
    if (!f) return;
    /* NaN-safe two-sided clamps: `x < lo` is false for NaN, so the plain form passed it through
     * into the decay coefficients and the tail went non-finite. */
    f->rt_low   = !(rt60_low_s  > 0.05f) ? 0.05f : (rt60_low_s  > 30.f ? 30.f : rt60_low_s);
    f->rt_high  = !(rt60_high_s > 0.05f) ? 0.05f : (rt60_high_s > 30.f ? 30.f : rt60_high_s);
    f->xover_hz = !(xover_hz > 100.f) ? 100.f : (xover_hz > 0.4f * (float)f->sample_rate ? 0.4f * (float)f->sample_rate : xover_hz);
    atomic_store_explicit(&f->rt_low_st,  f->rt_low,   memory_order_relaxed);
    atomic_store_explicit(&f->rt_high_st, f->rt_high,  memory_order_relaxed);
    atomic_store_explicit(&f->xover_st,   f->xover_hz, memory_order_relaxed);
    atomic_fetch_add_explicit(&f->decay_seq, 1u, memory_order_release);
}

void fdn_set_decay_direction(Fdn* f, const float dir[3], float factor) {
    if (!f || !dir) return;
    float n = sqrtf(dir[0]*dir[0] + dir[1]*dir[1] + dir[2]*dir[2]);
    /* NaN-safe forms, matching fdn_set_decay above: `n < 1e-6f` is false for a NaN direction, so
     * the plain test took the normalize branch and NaN/NaN went into the per-line loss gains —
     * a FEEDBACK network, so the tail is NaN for the rest of the session. */
    if (!(n > 1e-6f)) { f->ddir[0] = f->ddir[1] = f->ddir[2] = 0.f; f->dfactor = 1.f; }
    else {
        f->ddir[0] = dir[0]/n; f->ddir[1] = dir[1]/n; f->ddir[2] = dir[2]/n;
        f->dfactor = !(factor > 0.25f) ? 0.25f : (factor > 4.f ? 4.f : factor);
    }
    fdn_gains(f);
}

void fdn_set_gain(Fdn* f, float gain) {
    if (f) atomic_store_explicit(&f->gain, !(gain > 0.f) ? 0.f : gain, memory_order_relaxed);   /* NaN-safe */
}

void fdn_set_max_re(Fdn* f, int on) {
    if (f) atomic_store_explicit(&f->max_re, on ? 1 : 0, memory_order_relaxed);
}

void fdn_tap(void* ud, float* bus, uint32_t n, const float* lp_, const float* lq, const float* aux) {
    (void)lp_; (void)lq;
    Fdn* f = (Fdn*)ud;
    if (!f || !aux || n == 0) return;
    /* read the live target ONCE: the ramp must aim at and land on the same value (invariant 4 —
     * a second read racing a control-thread store would step the next block's first sample) */
    const float g_tgt  = atomic_load_explicit(&f->gain, memory_order_relaxed);
    const float g_step = (g_tgt - f->gain_cur) / (float)n;
    float g = f->gain_cur;
    /* max-rE render pair: settled picks ONE matrix; mid-crossfade renders both and lerps per sample
     * (the same aim-and-land single read as the gain — invariant 4). */
    const float re_tgt  = atomic_load_explicit(&f->max_re, memory_order_relaxed) ? 1.f : 0.f;
    const float re_step = (re_tgt - f->re_cur) / (float)n;
    float re = f->re_cur;
    const int   re_fade = (re_tgt != f->re_cur);
    float (*dc_set)[FDN_N] = (f->re_cur >= 1.f) ? f->dcomb_re : f->dcomb;   /* settled matrix */
    /* LIVE decay retune: on a seq change, re-derive the per-line loss-gain targets from the staged
     * parameters and ramp g_lf/g_hf/xa there across THIS block, landing exactly (invariant 4 —
     * the loss gains scale the tail signal directly). Settled blocks pay nothing. The three staged
     * params are separate atomics, so a tap racing the setter can pair one block's low with the
     * next's high — transient by construction, corrected on the next seq check. */
    int dfade = 0;
    float glf_step[FDN_N], ghf_step[FDN_N], xa_step = 0.f;
    {
        const uint32_t dseq = atomic_load_explicit(&f->decay_seq, memory_order_acquire);
        if (dseq != f->decay_seen) {
            f->decay_seen = dseq;
            fdn_derive(f, atomic_load_explicit(&f->rt_low_st,  memory_order_relaxed),
                          atomic_load_explicit(&f->rt_high_st, memory_order_relaxed),
                          atomic_load_explicit(&f->xover_st,   memory_order_relaxed),
                       f->glf_t, f->ghf_t, &f->xa_t);
            dfade = 1;
            for (int l = 0; l < FDN_N; ++l) {
                glf_step[l] = (f->glf_t[l] - f->g_lf[l]) / (float)n;
                ghf_step[l] = (f->ghf_t[l] - f->g_hf[l]) / (float)n;
            }
            xa_step = (f->xa_t - f->xa) / (float)n;
        }
    }
    uint32_t w = f->w;
    for (uint32_t i = 0; i < n; ++i) {
        float y[FDN_N], sum = 0.f;
        for (int l = 0; l < FDN_N; ++l) {                       /* delayed read -> 2-band decay filter */
            float x = f->ring[l][(w - f->len[l]) & f->rmask[l]];
            /* Denormal guard (dsp/denorm.h), PER SAMPLE here and nowhere else: the state is seconds
             * of delay line, so there is no end-of-block pass that could clear it, and a tail that
             * reaches the subnormals circulates there for seconds (or sticks) while every sample
             * costs sixteen filters and channels x 16 render MACs. Snapping the filter output
             * keeps the rings at zero or above the floor; the one-pole is snapped too because it
             * keeps decaying after its input has gone to zero. */
            const float lp = bwa_snap(f->lp[l] + f->xa * (x - f->lp[l]));
            f->lp[l] = lp;
            float yl = bwa_snap(f->g_hf[l] * x + (f->g_lf[l] - f->g_hf[l]) * lp);
            y[l] = yl;
            sum += yl;
        }
        const float in = aux[i];
        const float h = sum * (2.f / (float)FDN_N);
        for (int l = 0; l < FDN_N; ++l)                         /* Householder feedback + input */
            f->ring[l][w & f->rmask[l]] = y[l] - h + f->in_g[l] * in;
        if (!re_fade) {
            for (uint32_t s = 0; s < f->channels; ++s) {        /* render each line as its plane wave */
                const float* dc = dc_set[s];
                float acc = 0.f;
                for (int l = 0; l < FDN_N; ++l) acc += dc[l] * y[l];
                bus[(size_t)s * n + i] += g * acc;
            }
        } else {
            for (uint32_t s = 0; s < f->channels; ++s) {        /* A/B crossfade: both renders, lerped */
                const float* d0 = f->dcomb[s];
                const float* d1 = f->dcomb_re[s];
                float a0 = 0.f, a1 = 0.f;
                for (int l = 0; l < FDN_N; ++l) { a0 += d0[l] * y[l]; a1 += d1[l] * y[l]; }
                bus[(size_t)s * n + i] += g * (a0 + re * (a1 - a0));
            }
            re += re_step;
        }
        if (dfade) {                                            /* decay retune: advance the loss gains per sample */
            for (int l = 0; l < FDN_N; ++l) { f->g_lf[l] += glf_step[l]; f->g_hf[l] += ghf_step[l]; }
            f->xa += xa_step;
        }
        g += g_step;
        ++w;
    }
    f->gain_cur = g_tgt;                                        /* land exactly (same local) */
    f->re_cur   = re_tgt;
    if (dfade) {                                                /* land the retune exactly */
        for (int l = 0; l < FDN_N; ++l) { f->g_lf[l] = f->glf_t[l]; f->g_hf[l] = f->ghf_t[l]; }
        f->xa = f->xa_t;
    }
    f->w = w;
}
