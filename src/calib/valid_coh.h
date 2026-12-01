/* valid_coh.h - the COHERENT point model of what the ZM-1 measurement reports: the kernel behind
 * valid_coh_proxy (valid.c) and the layout tool's opt-in `proxy=coherent` score.
 *
 * The energy-vector proxies (valid_re_proxy, the layout tool's ear_view) add speaker POWERS. The
 * measurement adds pressures: at one point the speakers' copies of the same signal interfere, and
 * the active-intensity direction the ZM-1 reads follows that sum. This kernel is that sum at the
 * array CENTER: speaker i arrives with amplitude a_i / dl_i and phase -w (dl_i / c + delay_i), and
 * per tone
 *     p = sum_i A_i e^{-j w tau_i},   u = sum_i A_i e^{-j w tau_i} n_i   (n_i = unit, toward speaker i)
 *     I = sum over tones of Re{ conj(p) u }
 * With every tau equal the cross terms all add and I is the velocity vector (amplitude weights);
 * with the phases scrambled across the band they average out and I is the energy vector. A real
 * array sits in between, cell by cell, which is why neither gain-domain vector ranks the
 * measurement on every layout (docs/validation.md).
 *
 * It models the INSTRUMENT (first order, 400-1200 Hz, one point, anechoic), not hearing: no head,
 * no precedence, no room. Use it to predict what bwa_validate will print, not what a listener hears.
 *
 * Header-only and include-light so the layout tool compiles it without valid.c (which carries the
 * engine core). Control side only. No allocation: the view is caller-owned, about 26 KB.
 *
 * Two steps, because the phase factors depend on the speakers and the mic and NOT on the gains: a
 * score evaluates hundreds of gain vectors at one listener position, so the trig is paid once per
 * position (valid_coh_view) and each gain vector costs multiply-accumulates over contiguous
 * per-tone rows (valid_coh_eval). */
#ifndef BWA_VALID_COH_H
#define BWA_VALID_COH_H

#include "bw_audio.h"

#include <math.h>
#include <stdint.h>

/* The measurement's broadband stimulus (valid.c's valid_stimulus reads the same three numbers). */
#define VALID_NTONES 24        /* broadband enough to average the intensity over many bins */
#define VALID_F_LO   420.0     /* inside zylia_intensity_doa's 400-1200 band, clear of its edges */
#define VALID_F_HI   1150.0

static inline double valid_tone_hz(int k) {
    return VALID_F_LO + (VALID_F_HI - VALID_F_LO) * (double)k / (double)(VALID_NTONES - 1);
}

typedef struct ValidCohView {
    uint32_t n;                                    /* speakers */
    int      nt;                                   /* tones */
    double   dir[3][BWA_MAX_CHANNELS];             /* unit, mic -> speaker, one row per axis */
    double   inv_dl[BWA_MAX_CHANNELS];             /* 1 / max(dl, 5 cm): the 1/r every proxy shares */
    double   cr[VALID_NTONES][BWA_MAX_CHANNELS];   /* cos(-w_k tau_i), tone-major */
    double   ci[VALID_NTONES][BWA_MAX_CHANNELS];   /* sin(-w_k tau_i) */
} ValidCohView;

/* pos3 = [n][3] speaker positions (meters), delay_s = per-speaker alignment delay in seconds (NULL =
 * none), freq = nt tone frequencies in Hz (nt clamps to VALID_NTONES), c = speed of sound. */
static inline void valid_coh_view(const float* pos3, const double* delay_s, uint32_t n,
                                  const float mic[3], const double* freq, int nt, double c,
                                  ValidCohView* v) {
    if (n > (uint32_t)BWA_MAX_CHANNELS) n = (uint32_t)BWA_MAX_CHANNELS;
    if (nt > VALID_NTONES) nt = VALID_NTONES;
    if (nt < 0) nt = 0;
    v->n = n; v->nt = nt;
    for (uint32_t i = 0; i < n; ++i) {
        double dx = (double)pos3[i*3]   - (double)mic[0];
        double dy = (double)pos3[i*3+1] - (double)mic[1];
        double dz = (double)pos3[i*3+2] - (double)mic[2];
        double dl = sqrt(dx*dx + dy*dy + dz*dz);
        if (dl < 0.05) dl = 0.05;                  /* the same floor valid_field and valid_re_proxy use */
        v->dir[0][i] = dx / dl; v->dir[1][i] = dy / dl; v->dir[2][i] = dz / dl;
        v->inv_dl[i] = 1.0 / dl;
        /* THE PHASE TERM. Without it (tau = 0) this whole model collapses to the velocity vector
         * and loses what the measurement sees; test_valid's "coherent proxy" block pins it. */
        const double tau = dl / c + (delay_s ? delay_s[i] : 0.0);
        for (int k = 0; k < nt; ++k) {
            const double ph = -6.283185307179586 * freq[k] * tau;
            v->cr[k][i] = cos(ph);
            v->ci[k][i] = sin(ph);
        }
    }
}

/* amp[i] = what speaker i is driven with (bus gain x the layout's linear trim). Writes the unit
 * active-intensity direction (mic -> image) and |I| / sum |p|^2 clamped to [0,1]. Returns 0 when
 * nothing reaches the mic or the intensity has no direction. */
static inline int valid_coh_eval(const ValidCohView* v, const float* amp, double dir[3], double* mag) {
    double a[BWA_MAX_CHANNELS];
    const uint32_t n = v->n;
    for (uint32_t i = 0; i < n; ++i) a[i] = (double)amp[i] * v->inv_dl[i];
    double I[3] = { 0, 0, 0 }, esum = 0.0;
    for (int k = 0; k < v->nt; ++k) {
        const double* cr = v->cr[k];
        const double* ci = v->ci[k];
        double pr = 0, pi = 0, ur[3] = { 0, 0, 0 }, ui[3] = { 0, 0, 0 };
        for (uint32_t i = 0; i < n; ++i) {
            const double r = a[i] * cr[i], q = a[i] * ci[i];
            pr += r; pi += q;
            ur[0] += r * v->dir[0][i]; ur[1] += r * v->dir[1][i]; ur[2] += r * v->dir[2][i];
            ui[0] += q * v->dir[0][i]; ui[1] += q * v->dir[1][i]; ui[2] += q * v->dir[2][i];
        }
        for (int d = 0; d < 3; ++d) I[d] += pr * ur[d] + pi * ui[d];
        esum += pr * pr + pi * pi;
    }
    const double il = sqrt(I[0]*I[0] + I[1]*I[1] + I[2]*I[2]);
    if (!(il > 1e-15) || !(esum > 1e-15)) return 0;
    if (dir) { dir[0] = I[0] / il; dir[1] = I[1] / il; dir[2] = I[2] / il; }
    if (mag) *mag = il / esum > 1.0 ? 1.0 : il / esum;
    return 1;
}

#endif
