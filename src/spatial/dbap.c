/*
 * dbap.c — listener-relative DBAP. For each speaker we combine (a) DBAP proximity to the
 * source, blurred by r to control spread, with (b) a directional weight toward the
 * source's bearing *from the listener* so off-center listeners still get a correct
 * distribution; then normalize for constant power and scale by user gain and the
 * source->listener distance attenuation. The exponents/r/curve are tuning knobs to dial
 * against the real array (docs/spatialization.md). This is the M4 first cut.
 */
#include "spatial/dbap.h"

#include <math.h>

static float dist2(const float a[3], const float b[3]) {
    float dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
    return dx * dx + dy * dy + dz * dz;
}

/* (1 + cos)/2 between the source's bearing sd (unit) and speaker spk, both seen from lis. In [0, 1]:
 * cos is clamped to [-1, 1], and 0.5f*c is exact, so the sum cannot round below 0. */
static inline float dir_weight(const float spk[3], const float lis[3], float sdx, float sdy, float sdz) {
    float kx = spk[0] - lis[0], ky = spk[1] - lis[1], kz = spk[2] - lis[2];
    float kl = sqrtf(kx * kx + ky * ky + kz * kz);
    float cosang = (kl > 1e-6f) ? (sdx * kx + sdy * ky + sdz * kz) / kl : 1.f;
    if (cosang < -1.f) cosang = -1.f; else if (cosang > 1.f) cosang = 1.f;
    return 0.5f + 0.5f * cosang;                        /* toward the source's bearing, never < 0 */
}

void dbap_gains(const float src[3], const float lis[3], const Layout* L,
                float user_gain, float* out) {
    dbap_gains_dir(src, lis, L, user_gain, 1.0f, out);
}

void dbap_gains_dir(const float src[3], const float lis[3], const Layout* L,
                    float user_gain, float dir_exp, float* out) {
    /* out-of-range falls back to the first-order cardioid rather than to something sharper or
     * flatter than the caller asked for; NaN fails both compares */
    if (!(dir_exp > 0.f && dir_exp <= 64.f)) dir_exp = 1.f;
    const uint32_t N = L->count;
    const float r2 = L->rolloff_r * L->rolloff_r;
    const float a  = 2.0f;                              /* DBAP rolloff exponent: gain ~ 1/d^a */

    /* source bearing from the listener */
    float sx = src[0] - lis[0], sy = src[1] - lis[1], sz = src[2] - lis[2];
    float ds = sqrtf(sx * sx + sy * sy + sz * sz);
    int   have_dir = ds > 1e-6f;
    float sdx = 0.f, sdy = 0.f, sdz = 0.f;
    if (have_dir) { float inv = 1.f / ds; sdx = sx * inv; sdy = sy * inv; sdz = sz * inv; }

    /* p != 1 raises each weight RELATIVE to the largest: (w/wmax)^p rather than w^p. Only a constant
     * factor differs, which the constant-power scale removes, but w^p at a large p underflows for
     * every speaker of a wide array at once, and then norm2 = 0 and the source goes silent. The
     * best-aligned speaker keeps a factor of exactly 1, so the vector can never vanish. */
    float wmax = 1.f;
    if (have_dir && dir_exp != 1.f) {
        wmax = 0.f;
        for (uint32_t k = 0; k < N; ++k) {
            float w = dir_weight(L->speakers[k].pos, lis, sdx, sdy, sdz);
            if (w > wmax) wmax = w;
        }
        if (!(wmax > 0.f)) wmax = 1.f;                  /* every speaker dead behind: all weights 0 anyway */
    }

    float norm2 = 0.f;
    for (uint32_t k = 0; k < N; ++k) {
        const float* spk = L->speakers[k].pos;
        float d2 = dist2(src, spk) + r2;                /* blurred source->speaker distance^2 */
        if (d2 < 1e-8f) d2 = 1e-8f;                     /* layout floors rolloff_r, but a caller-built
                                                         * Layout may not: 1/powf(0,a) is Inf, and one
                                                         * Inf makes the whole normalized vector NaN */
        float dk = sqrtf(d2);
        float g  = 1.f / powf(dk, a);                   /* proximity weight */
        if (have_dir) {
            float w = dir_weight(spk, lis, sdx, sdy, sdz);
            /* p = 1 skips powf so the live path stays bit-identical to the first-order cardioid. The
             * base w/wmax is in [0, 1] (dir_weight's range), so a non-integer p cannot meet the powf
             * negative-base NaN (CLAUDE.md) and needs no clamp here. */
            if (dir_exp != 1.f) w = powf(w / wmax, dir_exp);
            g *= w;
        }
        out[k] = g;
        norm2 += g * g;
    }

    float scale = (norm2 > 0.f) ? 1.f / sqrtf(norm2) : 0.f;   /* constant power */

    float atten = atten_curve(ds, L->atten_ref_m, L->atten_rolloff, L->atten_min_lin);   /* source->listener distance attenuation */

    float s = user_gain * atten * scale;
    for (uint32_t k = 0; k < N; ++k) out[k] *= s;
}
