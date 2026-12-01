/*
 * layout.c — default speaker geometry + cave_layout.json loader (docs/layout-schema.md).
 * Control thread / load time only.
 */
#include "core/layout.h"
#include "core/rt.h"      /* BWA_MAX_COORD */
#include "core/sane.h"    /* bwa_finite3_bounded */
#include "spatial/ambiset.h" /* bed_decode channel sets */
#include "os/os.h"        /* os_fopen: UTF-8 paths on Windows */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"

static void set_err(char* err, size_t cap, const char* msg) {
    if (err && cap) { strncpy(err, msg, cap - 1); err[cap - 1] = 0; }
}

static float db_to_lin(double db) { return (float)pow(10.0, db / 20.0); }

/* ref's DEFAULT = the array centroid, the nominal listening point the world-locked decodes reference.
 * Computed from the positions, so it holds for any origin convention (floor or center). A declared
 * listening_point_m overwrites it after this runs, because a top-heavy array's centroid sits above
 * the ears. */
void layout_compute_ref(Layout* L) {
    double s[3] = { 0, 0, 0 };
    for (uint32_t k = 0; k < L->count; ++k)
        for (int i = 0; i < 3; ++i) s[i] += L->speakers[k].pos[i];
    for (int i = 0; i < 3; ++i) L->ref[i] = L->count ? (float)(s[i] / L->count) : 0.f;
}

void layout_default_aims(Layout* L) {
    for (uint32_t k = 0; k < L->count; ++k)
        unit_dir(L->speakers[k].pos, L->ref, L->speakers[k].aim);   /* degenerate -> (0,0,1) */
}

float directivity_off_axis_deg(const float pos[3], const float aim[3], const float p[3]) {
    float dx = p[0]-pos[0], dy = p[1]-pos[1], dz = p[2]-pos[2];
    float len = sqrtf(dx*dx + dy*dy + dz*dz);
    if (!(len > 1e-6f)) return 0.f;                    /* on the speaker (or NaN): call it on-axis */
    float c = (dx*aim[0] + dy*aim[1] + dz*aim[2]) / len;
    if (c >  1.f) c =  1.f;
    if (c < -1.f) c = -1.f;
    return acosf(c) * (180.f / 3.14159265358979f);
}

float layout_speaker_off_axis_deg(const Layout* L, uint32_t k, const float p[3]) {
    if (!L || k >= L->count) return 0.f;
    return directivity_off_axis_deg(L->speakers[k].pos, L->speakers[k].aim, p);
}

/* Power mean over a run of bands, in dB: the half-band curves are what a listener hears of the
 * loss over a band, and averaging in power (not dB) keeps one deep notch from dominating. */
static float dir_power_mean_db(const Directivity* d, int b0, int b1, int a) {
    if (b1 <= b0) return 0.f;
    double acc = 0.0;
    for (int b = b0; b < b1; ++b) acc += pow(10.0, (double)d->loss_db[b][a] / 10.0);
    return (float)(10.0 * log10(acc / (b1 - b0)));
}

void directivity_derive(Directivity* d) {
    if (!d || !d->nband) return;
    int split = 0;                                     /* first band at/above split_hz */
    while (split < d->nband && d->band_hz[split] < d->split_hz) ++split;
    for (int a = 0; a < d->nang; ++a) {
        /* no bands below the split: assume omni there (a table that starts above the split is a
         * treble-only measurement, and applying its loss as the broadband gain would boost the
         * bass by the treble's loss). No bands above it: the shelf reads 0 and the broadband half
         * carries the table. */
        d->lo_db[a] = split > 0        ? dir_power_mean_db(d, 0, split, a)         : 0.f;
        d->hi_db[a] = split < d->nband ? dir_power_mean_db(d, split, d->nband, a)  : d->lo_db[a];
    }
}

/* Piecewise-linear in angle over ang_deg; clamped at the table's ends. NaN angle reads 0 deg. */
static int dir_angle_seg(const Directivity* d, float ang, float* t) {
    if (!(ang > 0.f)) { *t = 0.f; return 0; }
    int last = d->nang - 1;
    if (ang >= d->ang_deg[last]) { *t = 1.f; return last - 1; }
    int i = 0;
    while (i < last - 1 && d->ang_deg[i + 1] <= ang) ++i;
    float span = d->ang_deg[i + 1] - d->ang_deg[i];
    *t = span > 0.f ? (ang - d->ang_deg[i]) / span : 0.f;
    return i;
}

void directivity_lookup(const Directivity* d, float angle_deg, float* lo_db, float* hi_db) {
    if (!d || d->nband == 0 || d->nang < 2) { if (lo_db) *lo_db = 0.f; if (hi_db) *hi_db = 0.f; return; }
    float t;
    int i = dir_angle_seg(d, angle_deg, &t);
    if (lo_db) *lo_db = d->lo_db[i] + (d->lo_db[i + 1] - d->lo_db[i]) * t;
    if (hi_db) *hi_db = d->hi_db[i] + (d->hi_db[i + 1] - d->hi_db[i]) * t;
}

/* the table at (angle segment i, blend t) and frequency f: linear in log f between band centers */
static double dir_loss_at_seg(const Directivity* d, int i, float t, double f) {
    int b = 0;
    while (b < d->nband - 1 && d->band_hz[b + 1] <= f) ++b;
    if (f <= d->band_hz[0] || b >= d->nband - 1) {
        int bb = f <= d->band_hz[0] ? 0 : d->nband - 1;
        return d->loss_db[bb][i] + (d->loss_db[bb][i + 1] - d->loss_db[bb][i]) * t;
    }
    double v0 = d->loss_db[b][i]     + (d->loss_db[b][i + 1]     - d->loss_db[b][i])     * t;
    double v1 = d->loss_db[b + 1][i] + (d->loss_db[b + 1][i + 1] - d->loss_db[b + 1][i]) * t;
    double u  = (log(f) - log(d->band_hz[b])) / (log(d->band_hz[b + 1]) - log(d->band_hz[b]));
    return v0 + (v1 - v0) * u;
}

float directivity_loss_db_at(const Directivity* d, float angle_deg, float f_hz) {
    if (!d || d->nband == 0 || d->nang < 2 || !(f_hz > 0.f)) return 0.f;
    float t;
    int i = dir_angle_seg(d, angle_deg, &t);
    return (float)dir_loss_at_seg(d, i, t, (double)f_hz);
}

float directivity_loss_lin(const Directivity* d, float angle_deg, float f_lo, float f_hi) {
    if (!d || d->nband == 0 || d->nang < 2) return 1.f;
    if (!(f_hi > f_lo) || !(f_lo > 0.f)) return 1.f;
    float t;
    int i = dir_angle_seg(d, angle_deg, &t);
    /* the band curve at this angle, then the same uniform-in-frequency mean of |H| that
     * measure.c's `level` takes over its sweep band (band_mean), 256 samples of it */
    double acc = 0.0;
    const int NS = 256;
    for (int n = 0; n < NS; ++n) {
        double f = f_lo + (f_hi - f_lo) * (n + 0.5) / NS;
        acc += pow(10.0, dir_loss_at_seg(d, i, t, f) / 20.0);
    }
    return (float)(acc / NS);
}

float directivity_on_axis_db_at(const Directivity* d, float f_hz) {
    if (!d || !d->nband || !d->has_on_axis || !(f_hz > 0.f)) return 0.f;
    const double f = (double)f_hz;
    int b = 0;
    while (b < d->nband - 1 && d->band_hz[b + 1] <= f) ++b;
    if (f <= d->band_hz[0])    return d->on_axis_db[0];
    if (b >= d->nband - 1)     return d->on_axis_db[d->nband - 1];
    const double u = (log(f) - log(d->band_hz[b])) / (log(d->band_hz[b + 1]) - log(d->band_hz[b]));
    return (float)(d->on_axis_db[b] + (d->on_axis_db[b + 1] - d->on_axis_db[b]) * u);
}

float directivity_on_axis_lin(const Directivity* d, float f_lo, float f_hi) {
    if (!d || !d->nband || !d->has_on_axis) return 1.f;
    if (!(f_hi > f_lo) || !(f_lo > 0.f)) return 1.f;
    /* the same 256-point uniform-in-frequency mean as directivity_loss_lin, relative to the first
     * band so an absolute SPL of 80 dB does not ride through as a factor of 10^4 */
    double acc = 0.0;
    const int NS = 256;
    for (int n = 0; n < NS; ++n) {
        const float f = (float)(f_lo + (f_hi - f_lo) * (n + 0.5) / NS);
        acc += pow(10.0, ((double)directivity_on_axis_db_at(d, f) - d->on_axis_db[0]) / 20.0);
    }
    return (float)(acc / NS);
}

/* The array's own angular scale (see layout.h): mean nearest-neighbor angle between speaker
 * directions seen from ref. Two features derive from it — SPCAP's lobe width (below) and the
 * hole-aware spread floor's knee (hole.c) — so it lives here once. */
float layout_mean_speaker_spacing(const Layout* L) {
    const uint32_t N = L ? L->count : 0;
    if (N < 2) return 0.f;                         /* nothing to measure a separation against */
    double sum = 0.0;
    uint32_t used = 0;
    for (uint32_t k = 0; k < N; ++k) {
        float dk[3];
        unit_dir(L->ref, L->speakers[k].pos, dk);
        double best = -2.0;                        /* largest cos = smallest angle = nearest neighbor */
        for (uint32_t j = 0; j < N; ++j) {
            if (j == k) continue;
            float dj[3];
            unit_dir(L->ref, L->speakers[j].pos, dj);
            double c = (double)dk[0]*dj[0] + (double)dk[1]*dj[1] + (double)dk[2]*dj[2];
            if (c > best) best = c;
        }
        if (best <= -2.0) continue;
        if (best >  1.0) best =  1.0;
        if (best < -1.0) best = -1.0;
        sum += acos(best); ++used;
    }
    return used ? (float)(sum / used) : 0.f;
}

/* SPCAP focus from the geometry (see layout.h): the mean nearest-neighbor speaker angle above, then
 * the -6 dB-at-that-angle lobe exponent. Sanity: 30 deg -> ~20, 45 deg -> ~8.8, 60 deg -> ~4.8; the
 * default 26-speaker cube grid -> ~12.7. */
float layout_derive_spcap_focus(const Layout* L) {
    const double delta = layout_mean_speaker_spacing(L);
    /* co-located speakers (delta ~ 0) blow the log up; an antipodal-only array (delta ~ pi) sends the
     * denominator to -inf. Both are degenerate surveys (as is a < 2 speaker one, which reads 0
     * here) — keep the historical constant. */
    if (delta < 1e-3 || delta > 3.1) return 12.0f;
    const double denom = log(0.5 * (1.0 + cos(delta)));
    if (!(denom < -1e-9)) return 12.0f;
    double n = log(0.25) / denom;
    if (n < 1.0) n = 1.0; else if (n > 64.0) n = 64.0;
    return (float)n;
}

void layout_default(Layout* out) {
    Layout* const L = out;
    memset(L, 0, sizeof *L);
    const float ax[3] = { -1.5f, 0.0f, 1.5f };  /* x/z: centered on the room */
    const float ay[3] = {  0.0f, 1.5f, 3.0f };  /* y: FLOOR origin, Motive-style */
    uint32_t k = 0;
    for (int yi = 0; yi < 3; ++yi)              /* 3x3x3 boundary grid minus the center = 26 */
        for (int xi = 0; xi < 3; ++xi)
            for (int zi = 0; zi < 3; ++zi) {
                if (ax[xi] == 0.0f && ay[yi] == 1.5f && ax[zi] == 0.0f) continue;
                L->speakers[k].pos[0] = ax[xi];
                L->speakers[k].pos[1] = ay[yi];
                L->speakers[k].pos[2] = ax[zi];
                L->speakers[k].gain_lin = 1.0f;
                L->speakers[k].delay_samples = 0;
                ++k;
            }
    L->count             = k;                    /* 26 */
    layout_compute_ref(L);                            /* (0, 1.5, 0) — the cube's center */
    layout_default_aims(L);                           /* every speaker faces the center */
    L->rolloff_r         = 0.5f;
    L->spcap_focus       = layout_derive_spcap_focus(L);   /* ~12.7 on this grid (37.5 deg spacing) */
    L->spcap_density     = BWA_SPCAP_DENSITY_DEFAULT;
    L->atten_ref_m       = 1.0f;
    L->atten_rolloff     = 1.0f;
    L->atten_min_lin     = db_to_lin(-40.0);
    L->max_delay_samples = 0;
}

int layout_json_keep_plan(struct cJSON* sp) {
    if (!cJSON_IsObject(sp)) return -1;
    if (cJSON_GetObjectItemCaseSensitive(sp, "plan_position")) return 0;   /* recorded once, never again */
    cJSON* p = cJSON_GetObjectItemCaseSensitive(sp, "position");
    if (!cJSON_IsArray(p) || cJSON_GetArraySize(p) != 3) return -1;
    cJSON* pp = cJSON_Duplicate(p, 1);
    if (!pp) return -1;
    cJSON_AddItemToObject(sp, "plan_position", pp);
    /* the record's aim travels with it, so the plan stays whole even when only the position is
     * overwritten now and the aim later; no aim = the default (toward the listening point), which is
     * exactly what an absent plan_aim means */
    cJSON_DeleteItemFromObjectCaseSensitive(sp, "plan_aim");   /* a stray one (the loader refuses it) */
    cJSON* a = cJSON_GetObjectItemCaseSensitive(sp, "aim");
    if (a) {
        cJSON* pa = cJSON_Duplicate(a, 1);
        if (pa) cJSON_AddItemToObject(sp, "plan_aim", pa);
    }
    return 1;
}

static char* read_file(const char* path, char* err, size_t errcap) {
    FILE* f = os_fopen(path, "rb");
    if (!f) { set_err(err, errcap, "layout: cannot open file"); return NULL; }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 0) { fclose(f); set_err(err, errcap, "layout: cannot size file"); return NULL; }
    char* buf = (char*)malloc((size_t)n + 1);
    if (!buf) { fclose(f); set_err(err, errcap, "layout: out of memory"); return NULL; }
    size_t rd = fread(buf, 1, (size_t)n, f);
    fclose(f);
    buf[rd] = 0;
    return buf;
}

/* One matrix of a bed_decode decoder (`hf` or `lf`): exactly one row per speaker, keyed by `index`
 * (never by array position: a writer or a hand edit may reorder the records), 16 finite, bounded
 * gains per row, and zeros outside the decoder's channel set (a nonzero column there means the set
 * or order is mislabeled: a mixed bed never feeds it, and a "full1" carrying 2nd-order gains is a
 * 2nd-order decoder that the selection would hand to the wrong beds). */
static bool parse_bed_matrix(cJSON* rows, int nspk, uint16_t mask, float m[BWA_CHANNELS][BWA_BED_SH],
                             const char* what, char* err, size_t errcap) {
    char msg[160];
    if (!cJSON_IsArray(rows) || cJSON_GetArraySize(rows) != nspk) {
        snprintf(msg, sizeof msg, "layout: bed_decode %s needs exactly one row per speaker", what);
        set_err(err, errcap, msg); return false;
    }
    bool seen[BWA_CHANNELS];
    memset(seen, 0, sizeof seen);
    for (int r = 0; r < nspk; ++r) {
        cJSON* row = cJSON_GetArrayItem(rows, r);
        cJSON* ij  = cJSON_IsObject(row) ? cJSON_GetObjectItemCaseSensitive(row, "index") : NULL;
        cJSON* gj  = cJSON_IsObject(row) ? cJSON_GetObjectItemCaseSensitive(row, "gains") : NULL;
        if (!cJSON_IsNumber(ij) || !cJSON_IsArray(gj) || cJSON_GetArraySize(gj) != BWA_BED_SH) {
            snprintf(msg, sizeof msg, "layout: bed_decode %s row needs a numeric index and gains[16] (ACN/SN3D)", what);
            set_err(err, errcap, msg); return false;
        }
        const int idx = ij->valueint;
        if ((double)idx != ij->valuedouble || idx < 0 || idx >= nspk || seen[idx]) {
            snprintf(msg, sizeof msg, "layout: bed_decode %s row index out of range or duplicated", what);
            set_err(err, errcap, msg); return false;
        }
        seen[idx] = true;
        for (int k = 0; k < BWA_BED_SH; ++k) {
            cJSON* v = cJSON_GetArrayItem(gj, k);
            /* a range check, not just finiteness (CLAUDE.md): this matrix scales the bus */
            const float g = cJSON_IsNumber(v) ? (float)v->valuedouble : NAN;
            if (!cJSON_IsNumber(v) || !bwa_finite_bounded(g, BWA_MAX_GAIN) || fabs(v->valuedouble) > BWA_MAX_GAIN) {
                snprintf(msg, sizeof msg, "layout: bed_decode %s gain non-numeric, non-finite, or outside +/-1e4", what);
                set_err(err, errcap, msg); return false;
            }
            if (g != 0.f && !(mask & (1u << k))) {
                snprintf(msg, sizeof msg, "layout: bed_decode %s has a nonzero gain in ACN %d, outside its channel set", what, k);
                set_err(err, errcap, msg); return false;
            }
            m[idx][k] = g;
        }
    }
    return true;
}

/* Optional `bed_decode` block (layout.h BedImport). Absent = ndec 0. Present but malformed rejects
 * the whole file, like `directivity`: a decode the runtime would apply wrongly is worse than none. */
static bool parse_bed_decode(cJSON* root, int nspk, BedImport* b, char* err, size_t errcap) {
    memset(b, 0, sizeof *b);
    cJSON* bj = cJSON_GetObjectItemCaseSensitive(root, "bed_decode");
    if (!bj) return true;
    if (!cJSON_IsObject(bj)) { set_err(err, errcap, "layout: bed_decode must be an object"); return false; }
    cJSON* src = cJSON_GetObjectItemCaseSensitive(bj, "source");
    if (src && !cJSON_IsString(src)) { set_err(err, errcap, "layout: bed_decode source must be a string"); return false; }
    cJSON* decs = cJSON_GetObjectItemCaseSensitive(bj, "decoders");
    if (!cJSON_IsArray(decs)) { set_err(err, errcap, "layout: bed_decode needs a decoders[] array"); return false; }
    const int nd = cJSON_GetArraySize(decs);
    if (nd < 1 || nd > BWA_BED_DEC_MAX) {
        set_err(err, errcap, "layout: bed_decode decoders must have 1..9 entries (one per channel set)"); return false;
    }
    int have_full = 0;
    for (int d = 0; d < nd; ++d) {
        cJSON* dj = cJSON_GetArrayItem(decs, d);
        if (!cJSON_IsObject(dj)) { set_err(err, errcap, "layout: bed_decode decoder is not an object"); return false; }
        cJSON* cj = cJSON_GetObjectItemCaseSensitive(dj, "channels");
        int set = -1, order = 0;
        if (!cJSON_IsString(cj) || !ambi_chan_parse(cj->valuestring, &set, &order)) {
            set_err(err, errcap, (cJSON_IsString(cj) && strcmp(cj->valuestring, "full") == 0)
                ? "layout: bed_decode channels \"full\" must name its order: full1, full2 or full3 (a decoder's "
                  "order gains fit one order)"
                : "layout: bed_decode channels must be full1, full2, full3 or one of 1H, 2H, 2H1V, 3H, 3H1V, 3H2V");
            return false;
        }
        for (int e = 0; e < d; ++e)
            if (b->dec[e].set == set && b->dec[e].order == order) {
                set_err(err, errcap, "layout: bed_decode has two decoders for one channel set"); return false;
            }
        BedDecoder* D = &b->dec[d];
        D->set = (uint8_t)set;
        D->order = (uint8_t)order;
        if (set == AMBI_SET_FULL) have_full = 1;
        const uint16_t mask = ambi_set_mask_for(set, order);
        if (!parse_bed_matrix(cJSON_GetObjectItemCaseSensitive(dj, "hf"), nspk, mask, D->hf, "hf", err, errcap))
            return false;
        cJSON* lf = cJSON_GetObjectItemCaseSensitive(dj, "lf");
        cJSON* xo = cJSON_GetObjectItemCaseSensitive(dj, "xover_hz");
        if (lf) {
            /* dlf holds LF first, then becomes LF - HF below */
            if (!parse_bed_matrix(lf, nspk, mask, D->dlf, "lf", err, errcap)) return false;
            if (!cJSON_IsNumber(xo) || !(xo->valuedouble >= 100.0 && xo->valuedouble <= 4000.0)) {
                set_err(err, errcap, "layout: bed_decode two-band decoder needs xover_hz in [100, 4000]"); return false;
            }
            D->xover_hz = (float)xo->valuedouble;
            D->two_band = 1;
            for (int s = 0; s < nspk; ++s)
                for (int k = 0; k < BWA_BED_SH; ++k) D->dlf[s][k] -= D->hf[s][k];
        } else if (xo) {
            set_err(err, errcap, "layout: bed_decode xover_hz without an lf matrix (a single-band decoder has no crossover)");
            return false;
        }
    }
    if (!have_full) {
        set_err(err, errcap, "layout: bed_decode needs a full-order decoder (full1, full2 or full3)"); return false;
    }
    b->ndec = (uint8_t)nd;
    return true;
}

bool layout_load(const char* path, uint32_t sample_rate, Layout* out, char* err, size_t errcap) {
    layout_default(out);            /* keep sane defaults for any dbap fields the file omits */
    if (!path)        { set_err(err, errcap, "layout: null path"); return false; }
    if (sample_rate == 0) { set_err(err, errcap, "layout: zero sample rate"); return false; }

    char* text = read_file(path, err, errcap);
    if (!text) return false;
    cJSON* root = cJSON_Parse(text);
    free(text);
    if (!root) { set_err(err, errcap, "layout: JSON parse error"); return false; }

    bool ok = false;
    cJSON* speakers = cJSON_GetObjectItemCaseSensitive(root, "speakers");
    if (!cJSON_IsArray(speakers)) { set_err(err, errcap, "layout: missing 'speakers' array"); goto done; }
    /* the layout's speaker count IS the engine's channel count: 4..BWA_CHANNELS (the compile-time
     * CAPACITY — collaborator arrays with fewer speakers load into the same binary) */
    const int nspk = cJSON_GetArraySize(speakers);
    if (nspk < 4 || nspk > (int)BWA_CHANNELS) {
        if (err && errcap)
            snprintf(err, errcap, "layout: 'speakers' must have 4..%d entries (%d = BWA_MAX_CHANNELS cap), got %d",
                     (int)BWA_MAX_CHANNELS, (int)BWA_MAX_CHANNELS, nspk);
        goto done;
    }

    bool have_rolloff = false;
    cJSON* dbap = cJSON_GetObjectItemCaseSensitive(root, "dbap");
    if (cJSON_IsObject(dbap)) {
        cJSON* rr = cJSON_GetObjectItemCaseSensitive(dbap, "rolloff_r");
        if (cJSON_IsNumber(rr)) {
            if (!(rr->valuedouble > 0.0)) { set_err(err, errcap, "layout: dbap.rolloff_r must be > 0"); goto done; }
            out->rolloff_r = (float)rr->valuedouble;
            /* 1 mm floor: below any audible blur, but r^2 can no longer underflow to 0 in the DBAP
             * solve (a tiny r with a source ON a speaker made 1/d^2 overflow into a sticky NaN gain). */
            if (out->rolloff_r < 0.001f) out->rolloff_r = 0.001f;
            have_rolloff = true;
        }
        cJSON* da = cJSON_GetObjectItemCaseSensitive(dbap, "distance_attenuation");
        if (cJSON_IsObject(da)) {
            cJSON* ref = cJSON_GetObjectItemCaseSensitive(da, "reference_distance_m");
            if (cJSON_IsNumber(ref)) {
                if (!(ref->valuedouble > 0.0)) { set_err(err, errcap, "layout: reference_distance_m must be > 0"); goto done; }
                out->atten_ref_m = (float)ref->valuedouble;
            }
            cJSON* ro = cJSON_GetObjectItemCaseSensitive(da, "rolloff");
            if (cJSON_IsNumber(ro)) {
                if (!(ro->valuedouble > 0.0)) { set_err(err, errcap, "layout: distance_attenuation.rolloff must be > 0"); goto done; }
                out->atten_rolloff = (float)ro->valuedouble;
            }
            cJSON* mg = cJSON_GetObjectItemCaseSensitive(da, "min_gain_db");
            if (cJSON_IsNumber(mg)) {
                if (mg->valuedouble > 0.0) { set_err(err, errcap, "layout: min_gain_db must be <= 0"); goto done; }
                out->atten_min_lin = db_to_lin(mg->valuedouble);
            }
        }
    }

    bool seen[BWA_CHANNELS];
    memset(seen, 0, sizeof seen);
    uint32_t maxdelay = 0;
    for (int i = 0; i < nspk; ++i) {
        cJSON* sp = cJSON_GetArrayItem(speakers, i);
        if (!cJSON_IsObject(sp)) { set_err(err, errcap, "layout: speaker entry is not an object"); goto done; }
        cJSON* idxj = cJSON_GetObjectItemCaseSensitive(sp, "index");
        cJSON* posj = cJSON_GetObjectItemCaseSensitive(sp, "position");
        if (!cJSON_IsNumber(idxj) || !cJSON_IsArray(posj) || cJSON_GetArraySize(posj) != 3) {
            set_err(err, errcap, "layout: bad speaker record (need numeric index + position[3])"); goto done;
        }
        int idx = idxj->valueint;
        if (idx < 0 || idx >= nspk || seen[idx]) {   /* indices must be a complete permutation of 0..N-1 */
            set_err(err, errcap, "layout: speaker index out of range or duplicated"); goto done;
        }
        seen[idx] = true;
        Speaker* spk = &out->speakers[idx];
        for (int c = 0; c < 3; ++c) {
            cJSON* v = cJSON_GetArrayItem(posj, c);
            if (!cJSON_IsNumber(v)) { set_err(err, errcap, "layout: non-numeric position component"); goto done; }
            if (!isfinite(v->valuedouble) || fabs(v->valuedouble) > 1000.0) {   /* NaN/inf/absurd -> NaN gains on the bus */
                set_err(err, errcap, "layout: position component non-finite or out of range (+/-1000 m)"); goto done;
            }
            spk->pos[c] = (float)v->valuedouble;
        }
        /* optional acoustic-axis direction (the directivity model reads it). A zero or non-finite
         * vector is rejected rather than defaulted: an authored aim that silently became "toward
         * ref" would compensate the wrong angle. Missing = toward ref, filled in after ref is final. */
        spk->aim[0] = spk->aim[1] = spk->aim[2] = 0.f;
        cJSON* aimj = cJSON_GetObjectItemCaseSensitive(sp, "aim");
        if (aimj) {
            float v[3] = { NAN, NAN, NAN };
            if (cJSON_IsArray(aimj) && cJSON_GetArraySize(aimj) == 3)
                for (int c = 0; c < 3; ++c) {
                    cJSON* e = cJSON_GetArrayItem(aimj, c);
                    if (cJSON_IsNumber(e)) v[c] = (float)e->valuedouble;
                }
            float len2 = v[0]*v[0] + v[1]*v[1] + v[2]*v[2];
            if (!bwa_finite3_bounded(v, 1e6f) || !(len2 > 1e-12f)) {
                set_err(err, errcap, "layout: aim must be [x, y, z], finite and non-zero"); goto done;
            }
            float inv = 1.f / sqrtf(len2);
            spk->aim[0] = v[0] * inv; spk->aim[1] = v[1] * inv; spk->aim[2] = v[2] * inv;
        }
        /* optional plan (the tools' target; the engine never reads it): the same checks as position and
         * aim, because a garbage plan sends an installer to the wrong place as surely as a garbage
         * position. plan_aim without plan_position is refused: an absent plan_aim means "toward the
         * listening point from plan_position", so on its own it has nothing to hang from. */
        spk->has_plan = 0;
        spk->plan_aim[0] = spk->plan_aim[1] = spk->plan_aim[2] = 0.f;
        cJSON* ppj = cJSON_GetObjectItemCaseSensitive(sp, "plan_position");
        cJSON* paj = cJSON_GetObjectItemCaseSensitive(sp, "plan_aim");
        if (paj && !ppj) { set_err(err, errcap, "layout: plan_aim needs plan_position in the same speaker record"); goto done; }
        if (ppj) {
            float v[3] = { NAN, NAN, NAN };
            if (cJSON_IsArray(ppj) && cJSON_GetArraySize(ppj) == 3)
                for (int c = 0; c < 3; ++c) {
                    cJSON* e = cJSON_GetArrayItem(ppj, c);
                    if (cJSON_IsNumber(e)) v[c] = (float)e->valuedouble;
                }
            if (!bwa_finite3_bounded(v, 1000.f)) {   /* position's bound, not BWA_MAX_COORD's */
                set_err(err, errcap, "layout: plan_position must be [x, y, z], finite, within +/-1000 m"); goto done;
            }
            memcpy(spk->plan_pos, v, sizeof v);
            spk->has_plan = 1;
        }
        if (paj) {
            float v[3] = { NAN, NAN, NAN };
            if (cJSON_IsArray(paj) && cJSON_GetArraySize(paj) == 3)
                for (int c = 0; c < 3; ++c) {
                    cJSON* e = cJSON_GetArrayItem(paj, c);
                    if (cJSON_IsNumber(e)) v[c] = (float)e->valuedouble;
                }
            float len2 = v[0]*v[0] + v[1]*v[1] + v[2]*v[2];
            if (!bwa_finite3_bounded(v, 1e6f) || !(len2 > 1e-12f)) {
                set_err(err, errcap, "layout: plan_aim must be [x, y, z], finite and non-zero"); goto done;
            }
            float inv = 1.f / sqrtf(len2);
            spk->plan_aim[0] = v[0] * inv; spk->plan_aim[1] = v[1] * inv; spk->plan_aim[2] = v[2] * inv;
        }
        cJSON* gj = cJSON_GetObjectItemCaseSensitive(sp, "gain_db");
        if (cJSON_IsNumber(gj)) {
            double db = gj->valuedouble;
            if (!(db >= -100.0 && db <= 24.0)) { set_err(err, errcap, "layout: gain_db out of range [-100, 24]"); goto done; }
            spk->gain_lin = db_to_lin(db);
        } else {
            spk->gain_lin = 1.0f;
        }
        cJSON* dj = cJSON_GetObjectItemCaseSensitive(sp, "delay_ms");
        double dms = 0.0;
        if (cJSON_IsNumber(dj)) {
            dms = dj->valuedouble;
            if (dms < 0.0) dms = 0.0;
            if (dms > 1000.0) { set_err(err, errcap, "layout: delay_ms too large (> 1000 ms)"); goto done; }
        }
        uint32_t dsamp = (uint32_t)(dms * 1e-3 * (double)sample_rate + 0.5);
        spk->delay_samples = dsamp;
        if (dsamp > maxdelay) maxdelay = dsamp;

        spk->eq_len = 0;                            /* optional per-speaker correction FIR (calibrate writes it) */
        cJSON* eqj = cJSON_GetObjectItemCaseSensitive(sp, "eq");
        if (cJSON_IsArray(eqj)) {
            int m = cJSON_GetArraySize(eqj);
            if (m > BWA_EQ_TAPS) {   /* reject rather than silently truncate the kernel mid-tap (a discontinuity) */
                set_err(err, errcap, "layout: eq FIR longer than BWA_EQ_TAPS (512)"); goto done;
            }
            for (int t = 0; t < m; ++t) {
                cJSON* v = cJSON_GetArrayItem(eqj, t);
                /* the magnitude bound matters as much as isfinite: the check is on the DOUBLE but the
                 * store is a FLOAT, so 1e300 passes isfinite and the cast overflows to Inf — and a
                 * finite 1e30 tap overflows the bus the first time the FIR runs (a correction kernel's
                 * taps are O(1); 100 is generous) */
                if (!cJSON_IsNumber(v) || !isfinite(v->valuedouble) || fabs(v->valuedouble) > 100.0) {
                    set_err(err, errcap, "layout: eq tap non-numeric, non-finite, or out of range (+/-100)"); goto done;
                }
                spk->eq[t] = (float)v->valuedouble;
            }
            spk->eq_len = (uint16_t)m;
        }

        spk->room_eq_count = 0;                     /* optional LF modal cuts (calibrate --room-eq writes them) */
        cJSON* rqj = cJSON_GetObjectItemCaseSensitive(sp, "room_eq");
        if (cJSON_IsArray(rqj)) {
            int m = cJSON_GetArraySize(rqj);
            if (m > BWA_ROOM_EQ_MAX) { set_err(err, errcap, "layout: room_eq has more than BWA_ROOM_EQ_MAX (8) sections"); goto done; }
            for (int t = 0; t < m; ++t) {
                cJSON* o  = cJSON_GetArrayItem(rqj, t);
                cJSON* fj = cJSON_IsObject(o) ? cJSON_GetObjectItemCaseSensitive(o, "fc")      : NULL;
                cJSON* gj2= cJSON_IsObject(o) ? cJSON_GetObjectItemCaseSensitive(o, "gain_db") : NULL;
                cJSON* qj = cJSON_IsObject(o) ? cJSON_GetObjectItemCaseSensitive(o, "q")       : NULL;
                if (!cJSON_IsNumber(fj) || !cJSON_IsNumber(gj2) || !cJSON_IsNumber(qj)) {
                    set_err(err, errcap, "layout: bad room_eq section (need numeric fc/gain_db/q)"); goto done;
                }
                double fc = fj->valuedouble, g = gj2->valuedouble, q = qj->valuedouble;
                if (!(fc >= 10.0 && fc <= 1000.0)) { set_err(err, errcap, "layout: room_eq fc out of range [10, 1000]"); goto done; }
                if (!(g >= -24.0 && g <= 0.0))     { set_err(err, errcap, "layout: room_eq gain_db out of range [-24, 0] (cuts only)"); goto done; }
                if (!(q >= 0.25 && q <= 24.0))     { set_err(err, errcap, "layout: room_eq q out of range [0.25, 24]"); goto done; }
                spk->room_eq[spk->room_eq_count].fc      = (float)fc;
                spk->room_eq[spk->room_eq_count].gain_db = (float)g;
                spk->room_eq[spk->room_eq_count].q       = (float)q;
                ++spk->room_eq_count;
            }
        }
    }
    for (int i = 0; i < nspk; ++i)
        if (!seen[i]) { set_err(err, errcap, "layout: missing a speaker index in 0..count-1"); goto done; }

    /* optional tracked-room-EQ grid (bwa_calibrate --room-eq-grid writes it; see layout.h). Every
     * position must carry the SAME per-speaker fc/q ladder — only the depths vary — because the
     * runtime interpolates depths by ladder index; a mismatched ladder would blend unrelated modes. */
    cJSON* grid = cJSON_GetObjectItemCaseSensitive(root, "room_eq_grid");
    if (cJSON_IsArray(grid)) {
        int np = cJSON_GetArraySize(grid);
        if (np < 1 || np > (int)BWA_RQ_GRID_MAX) {
            set_err(err, errcap, "layout: room_eq_grid must have 1..16 positions"); goto done;
        }
        for (int p = 0; p < np; ++p) {
            cJSON* ent  = cJSON_GetArrayItem(grid, p);
            cJSON* posj = cJSON_IsObject(ent) ? cJSON_GetObjectItemCaseSensitive(ent, "position") : NULL;
            cJSON* spks = cJSON_IsObject(ent) ? cJSON_GetObjectItemCaseSensitive(ent, "speakers") : NULL;
            if (!cJSON_IsArray(posj) || cJSON_GetArraySize(posj) != 3 ||
                !cJSON_IsArray(spks) || cJSON_GetArraySize(spks) != nspk) {
                set_err(err, errcap, "layout: room_eq_grid entry needs position[3] + one speakers entry per speaker"); goto done;
            }
            for (int c = 0; c < 3; ++c) {
                cJSON* v = cJSON_GetArrayItem(posj, c);
                if (!cJSON_IsNumber(v) || !isfinite(v->valuedouble) || fabs(v->valuedouble) > 1000.0) {
                    set_err(err, errcap, "layout: room_eq_grid position component non-finite or out of range"); goto done;
                }
                out->rq_grid.pos[p][c] = (float)v->valuedouble;
            }
            for (int s = 0; s < nspk; ++s) {
                cJSON* secs = cJSON_GetArrayItem(spks, s);
                if (!cJSON_IsArray(secs)) { set_err(err, errcap, "layout: room_eq_grid speaker entry is not an array"); goto done; }
                int m = cJSON_GetArraySize(secs);
                if (m > BWA_ROOM_EQ_MAX) { set_err(err, errcap, "layout: room_eq_grid has more than 8 sections for a speaker"); goto done; }
                if (p == 0) out->rq_grid.nsec[s] = (uint8_t)m;
                else if (m != (int)out->rq_grid.nsec[s]) {
                    set_err(err, errcap, "layout: room_eq_grid positions disagree on a speaker's section count"); goto done;
                }
                for (int t = 0; t < m; ++t) {
                    cJSON* o  = cJSON_GetArrayItem(secs, t);
                    cJSON* fj = cJSON_IsObject(o) ? cJSON_GetObjectItemCaseSensitive(o, "fc")      : NULL;
                    cJSON* gj2= cJSON_IsObject(o) ? cJSON_GetObjectItemCaseSensitive(o, "gain_db") : NULL;
                    cJSON* qj = cJSON_IsObject(o) ? cJSON_GetObjectItemCaseSensitive(o, "q")       : NULL;
                    if (!cJSON_IsNumber(fj) || !cJSON_IsNumber(gj2) || !cJSON_IsNumber(qj)) {
                        set_err(err, errcap, "layout: bad room_eq_grid section (need numeric fc/gain_db/q)"); goto done;
                    }
                    double fc = fj->valuedouble, g = gj2->valuedouble, q = qj->valuedouble;
                    if (!(fc >= 10.0 && fc <= 1000.0)) { set_err(err, errcap, "layout: room_eq_grid fc out of range [10, 1000]"); goto done; }
                    if (!(g >= -24.0 && g <= 0.0))     { set_err(err, errcap, "layout: room_eq_grid gain_db out of range [-24, 0] (cuts only)"); goto done; }
                    if (!(q >= 0.25 && q <= 24.0))     { set_err(err, errcap, "layout: room_eq_grid q out of range [0.25, 24]"); goto done; }
                    if (p == 0) {
                        out->rq_grid.fc[s][t] = (float)fc;
                        out->rq_grid.q [s][t] = (float)q;
                    } else if (fabs(fc - out->rq_grid.fc[s][t]) > 0.005 * out->rq_grid.fc[s][t] ||
                               fabs(q  - out->rq_grid.q [s][t]) > 0.005 * out->rq_grid.q [s][t]) {
                        set_err(err, errcap, "layout: room_eq_grid positions disagree on the fc/q ladder"); goto done;
                    }
                    out->rq_grid.gain_db[p][s][t] = (float)g;
                }
            }
        }
        out->rq_grid.npos = (uint8_t)np;
        for (int s = 0; s < nspk; ++s)               /* one room-correction scheme at a time */
            if (out->speakers[s].room_eq_count) {
                set_err(err, errcap, "layout: carries both room_eq (static) and room_eq_grid (tracked) - pick one"); goto done;
            }
    }

    /* a loaded layout with fewer than BWA_CHANNELS speakers leaves the tail entries at the default
     * grid's values (zeroed past BWA_DEFAULT_GRID) — harmless: count gates every consumer, and the engine's channel count follows it */
    out->count             = (uint32_t)nspk;
    out->max_delay_samples = maxdelay;
    layout_compute_ref(out);                  /* nominal listening point = the surveyed array's centroid */
    {   /* ...unless the file declares one. The centroid is only the listening point of a SYMMETRIC
         * array: a top-heavy one (a floor-cut dome, a rig with more overhead speakers) puts it above
         * the ears. Set BEFORE the blur and SPCAP derivations below, because both describe the
         * array as heard from the listening point. */
        cJSON* lp = cJSON_GetObjectItemCaseSensitive(root, "listening_point_m");
        if (lp) {
            float v[3] = { NAN, NAN, NAN };
            if (cJSON_IsArray(lp) && cJSON_GetArraySize(lp) == 3)
                for (int i = 0; i < 3; ++i) {
                    cJSON* c = cJSON_GetArrayItem(lp, i);
                    if (cJSON_IsNumber(c)) v[i] = (float)c->valuedouble;
                }
            if (!bwa_finite3_bounded(v, BWA_MAX_COORD)) {
                set_err(err, errcap, "layout: listening_point_m must be [x, y, z], finite, within +/-1e6 m");
                goto done;
            }
            memcpy(out->ref, v, sizeof v);
        }
    }
    {   /* optional room_eq measurement point (bwa_calibrate --room-eq --mic writes it). The same
         * bound as listening_point_m: rt.c squares its difference from the listener. */
        cJSON* rp = cJSON_GetObjectItemCaseSensitive(root, "room_eq_point_m");
        if (rp) {
            float v[3] = { NAN, NAN, NAN };
            if (cJSON_IsArray(rp) && cJSON_GetArraySize(rp) == 3)
                for (int i = 0; i < 3; ++i) {
                    cJSON* c = cJSON_GetArrayItem(rp, i);
                    if (cJSON_IsNumber(c)) v[i] = (float)c->valuedouble;
                }
            if (!bwa_finite3_bounded(v, BWA_MAX_COORD)) {
                set_err(err, errcap, "layout: room_eq_point_m must be [x, y, z], finite, within +/-1e6 m");
                goto done;
            }
            memcpy(out->room_eq_point, v, sizeof v);
            out->has_room_eq_point = 1;
        }
        /* optional eq provenance: an unknown word is refused rather than read as "unknown", so a
         * typo cannot hide a room-measured filter */
        cJSON* es = cJSON_GetObjectItemCaseSensitive(root, "eq_source");
        if (es) {
            if      (cJSON_IsString(es) && !strcmp(es->valuestring, "speaker")) out->eq_source = LAYOUT_EQ_SPEAKER;
            else if (cJSON_IsString(es) && !strcmp(es->valuestring, "room"))    out->eq_source = LAYOUT_EQ_ROOM;
            else { set_err(err, errcap, "layout: eq_source must be \"speaker\" or \"room\""); goto done; }
        } else {
            /* An untagged file predates the tag. Only --room-eq writes static room_eq cuts AND eq
             * filters into one file, and its filter is room-windowed: read that pair as ROOM, so an
             * old seated file still raises eq_room_measured in a roaming session. */
            int cuts = 0, fir = 0;
            for (int i = 0; i < nspk; ++i) {
                if (out->speakers[i].room_eq_count) cuts = 1;
                if (out->speakers[i].eq_len)        fir  = 1;
            }
            if (cuts && fir) out->eq_source = LAYOUT_EQ_ROOM;
        }
    }
    /* speakers with no `aim` face the listening point, now that it is final */
    for (int i = 0; i < nspk; ++i) {
        float* a = out->speakers[i].aim;
        if (a[0] == 0.f && a[1] == 0.f && a[2] == 0.f) unit_dir(out->speakers[i].pos, out->ref, a);
        /* ...and a plan with no plan_aim faces it from the plan position */
        float* pa = out->speakers[i].plan_aim;
        if (out->speakers[i].has_plan && pa[0] == 0.f && pa[1] == 0.f && pa[2] == 0.f)
            unit_dir(out->speakers[i].plan_pos, out->ref, pa);
    }
    /* optional speaker directivity model (tools/directivity/clf_to_json.py writes it; layout.h). A
     * malformed block rejects the file: a table the runtime would index wrongly is worse than none. */
    memset(&out->dir, 0, sizeof out->dir);
    cJSON* dj = cJSON_GetObjectItemCaseSensitive(root, "directivity");
    if (dj) {
        if (!cJSON_IsObject(dj)) { set_err(err, errcap, "layout: directivity must be an object"); goto done; }
        cJSON* bands = cJSON_GetObjectItemCaseSensitive(dj, "bands_hz");
        cJSON* angs  = cJSON_GetObjectItemCaseSensitive(dj, "angles_deg");
        cJSON* loss  = cJSON_GetObjectItemCaseSensitive(dj, "loss_db");
        if (!cJSON_IsArray(bands) || !cJSON_IsArray(angs) || !cJSON_IsArray(loss)) {
            set_err(err, errcap, "layout: directivity needs bands_hz[], angles_deg[] and loss_db[][]"); goto done;
        }
        int nb = cJSON_GetArraySize(bands), na = cJSON_GetArraySize(angs);
        if (nb < 1 || nb > BWA_DIR_MAX_BANDS) { set_err(err, errcap, "layout: directivity bands_hz must have 1..32 entries"); goto done; }
        if (na < 2 || na > BWA_DIR_MAX_ANGLES) { set_err(err, errcap, "layout: directivity angles_deg must have 2..37 entries"); goto done; }
        if (cJSON_GetArraySize(loss) != nb) { set_err(err, errcap, "layout: directivity loss_db needs one row per band"); goto done; }
        double prev = 0.0;
        for (int b = 0; b < nb; ++b) {
            cJSON* v = cJSON_GetArrayItem(bands, b);
            if (!cJSON_IsNumber(v) || !(v->valuedouble > prev) || v->valuedouble > 1e6) {
                set_err(err, errcap, "layout: directivity bands_hz must be positive, ascending, <= 1e6"); goto done;
            }
            prev = v->valuedouble;
            out->dir.band_hz[b] = (float)prev;
        }
        prev = -1.0;
        for (int a = 0; a < na; ++a) {
            cJSON* v = cJSON_GetArrayItem(angs, a);
            if (!cJSON_IsNumber(v) || !(v->valuedouble > prev) || v->valuedouble > 180.0 || (a == 0 && v->valuedouble != 0.0)) {
                set_err(err, errcap, "layout: directivity angles_deg must start at 0, ascend, and stay <= 180"); goto done;
            }
            prev = v->valuedouble;
            out->dir.ang_deg[a] = (float)prev;
        }
        for (int b = 0; b < nb; ++b) {
            cJSON* row = cJSON_GetArrayItem(loss, b);
            if (!cJSON_IsArray(row) || cJSON_GetArraySize(row) != na) {
                set_err(err, errcap, "layout: directivity loss_db row length must equal angles_deg"); goto done;
            }
            for (int a = 0; a < na; ++a) {
                cJSON* v = cJSON_GetArrayItem(row, a);
                /* the bound is a range check, not just finiteness (CLAUDE.md): a +100 dB "loss" would
                 * be a 100 dB boost request the clamp downstream has to catch every block */
                if (!cJSON_IsNumber(v) || !(v->valuedouble >= -80.0 && v->valuedouble <= 12.0)) {
                    set_err(err, errcap, "layout: directivity loss_db entry non-numeric, non-finite, or outside [-80, 12]"); goto done;
                }
                out->dir.loss_db[b][a] = (float)v->valuedouble;
            }
        }
        /* optional absolute on-axis response, one value per band (clf_to_json.py exports it when
         * the vendor file carries it). Present but malformed rejects the file like the rest. */
        cJSON* oa = cJSON_GetObjectItemCaseSensitive(dj, "on_axis_db");
        if (oa) {
            if (!cJSON_IsArray(oa) || cJSON_GetArraySize(oa) != nb) {
                set_err(err, errcap, "layout: directivity on_axis_db needs one value per band"); goto done;
            }
            for (int b = 0; b < nb; ++b) {
                cJSON* v = cJSON_GetArrayItem(oa, b);
                /* a range check, not just finiteness: dB SPL on a speaker's axis, or a relative
                 * curve; nothing real sits outside +/-200 */
                if (!cJSON_IsNumber(v) || !(v->valuedouble >= -200.0 && v->valuedouble <= 200.0)) {
                    set_err(err, errcap, "layout: directivity on_axis_db entry non-numeric, non-finite, or outside [-200, 200]"); goto done;
                }
                out->dir.on_axis_db[b] = (float)v->valuedouble;
            }
            out->dir.has_on_axis = 1;
        }
        out->dir.split_hz = 1000.f;
        cJSON* sp = cJSON_GetObjectItemCaseSensitive(dj, "split_hz");
        if (cJSON_IsNumber(sp)) {
            if (!(sp->valuedouble >= 20.0 && sp->valuedouble <= 20000.0)) {
                set_err(err, errcap, "layout: directivity split_hz out of range [20, 20000]"); goto done;
            }
            out->dir.split_hz = (float)sp->valuedouble;
        }
        out->dir.nband = (uint8_t)nb;
        out->dir.nang  = (uint8_t)na;
        directivity_derive(&out->dir);
    }
    if (!parse_bed_decode(root, nspk, &out->bed, err, errcap)) goto done;
    if (!have_rolloff) {
        /* file omits the blur: derive it from the geometry, r = 0.25 x the mean ref->speaker
         * distance (Sundstrom 2021 recommends 0.2-0.5 of it; docs/spatialization.md). An explicit
         * value in the file always wins; layout_default's constant only covers the no-file grid. */
        double s = 0.0;
        for (int i = 0; i < nspk; ++i) {
            double dx = out->speakers[i].pos[0] - out->ref[0];
            double dy = out->speakers[i].pos[1] - out->ref[1];
            double dz = out->speakers[i].pos[2] - out->ref[2];
            s += sqrt(dx * dx + dy * dy + dz * dz);
        }
        out->rolloff_r = (float)(0.25 * s / nspk);
        if (out->rolloff_r < 0.05f) out->rolloff_r = 0.05f;   /* keep the >0 invariant on a degenerate survey */
    }
    /* SPCAP's lobe width follows the survey the same way: the file never carries it (it is a
     * perceptual knob, not a measured quantity), so it is always derived here. */
    out->spcap_focus   = layout_derive_spcap_focus(out);
    out->spcap_density = BWA_SPCAP_DENSITY_DEFAULT;
    ok = true;
done:
    cJSON_Delete(root);
    return ok;
}
