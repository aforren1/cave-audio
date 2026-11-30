/*
 * steam_scene.c — materials occlusion, off-thread half. See steam_scene.h.
 *
 * Build-only-with-SDK (BWA_WITH_STEAMAUDIO). phonon has no world-axis convention of its own — it is
 * right-handed like the room and takes explicit basis vectors (IPLCoordinateSpace3) wherever
 * orientation matters — so room-space positions pass through unchanged. (The ROOM's identity
 * listener faces +z; identity_cs below uses phonon's identity basis, ahead = -z — see its note for
 * why that difference is harmless here.) A dedicated sim thread owns all phonon objects; the
 * control thread only writes a locked shadow (mesh + per-source enable/pos), and the audio thread
 * only reads the published occlusion float (rt_set_occlusion).
 */
#include "acoustics/steam_scene.h"
#include "core/frame.h"         /* BWA_ROOM_AHEAD (default source forward) */
#include "core/profile.h"

#include <phonon.h>

#include "os/os.h"
#include <stdatomic.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SIM_HZ 30
#define BWA_MAX_DYN_MESH 32       /* movable-occluder capacity (IPLInstancedMesh slots) */

/* One movable occluder/reflector: a sub-scene (its own geometry + BVH, built once) placed in the main
 * scene by an instanced mesh with a rigid transform. Moving it is a cheap main-scene BVH refit, not a
 * geometry rebuild. All phonon objects here are sim-thread-owned; the control thread only writes the
 * shadow (dyn_shadow) below. */
typedef struct {
    IPLScene         sub;        /* OWNED sub-scene */
    IPLStaticMesh    sub_mesh;   /* OWNED mesh in the sub-scene */
    IPLInstancedMesh inst;       /* OWNED instance in the main scene */
    IPLVector3*      verts;      /* kept alive for sub_mesh's lifetime (phonon may reference, not copy) */
    IPLTriangle*     tris;
    IPLint32*        mi;
    IPLMaterial*     mat;
    int              live;       /* instance built + added to the main scene */
} DynMesh;

/* The static scene is the UNION of two independently-set parts, each its own IPLStaticMesh in the
 * one IPLScene: the caller's geometry (bwa_scene_set_mesh_mat) and the engine-held room
 * (bwa_scene_set_box's walls or bwa_scene_set_ground's quad). Two meshes rather than one
 * concatenation, so setting either part never needs a copy of the other: phonon builds a BVH per
 * static mesh at create time, so a change re-meshes only its own part, and one iplSceneCommit
 * publishes it. Each part also keeps its OWN material array, snapshotted at its set time, so a token
 * released and reused after one part was set cannot recolor that part when the other one changes. */
enum { MESH_USER = 0, MESH_ROOM = 1, MESH_PARTS = 2 };

typedef struct {
    /* staged: written by the control thread, claimed by an applier, both under `lock` */
    int           dirty;
    int           clear;          /* the staged change is an explicit CLEAR, not a replacement */
    uint32_t      gen;            /* generation of the latest staged change to THIS part */
    uint32_t      applied;        /* raised to a claimed gen once it is COMMITTED: steam_scene_flush
                                   * waits on it, so "flushed" means "committed" even when the sim
                                   * thread claimed the change first */
    IPLVector3*   pv; int pnv;
    IPLTriangle*  pt; int pnt;
    IPLMaterial*  pm; int pnm;
    IPLint32*     pmi;
    /* committed: touched only by an applier holding the exclusive scene lock */
    IPLStaticMesh mesh;           /* NULL = this part contributes nothing */
    IPLVector3*   verts;          /* kept alive for the mesh's lifetime (phonon may reference, not copy) */
    IPLTriangle*  tris;
    IPLint32*     mi;
    IPLMaterial*  mats;
} MeshPart;

struct SteamScene {
    IPLContext    context;
    IPLScene      scene;
    IPLSimulator  simulator;
    IPLEmbreeDevice embree;        /* Embree ray tracer (NULL unless opted in + available); released last */
    IPLSceneType  scene_type;      /* DEFAULT or EMBREE; the reflection sim must match it (shares this scene) */
    RtCore*       rt;
    uint32_t      voice_cap;

    os_rwlock     scene_srw;       /* guards the COMMITTED scene: exclusive around iplSceneCommit (this
                                    * thread), shared around a borrowing sim's ray trace (steam_scene_ray_lock) */
    os_mutex      lock;
    /* shadow: written by the control thread under lock, snapshotted by the sim thread. `features` is
     * a per-slot bitmask (occlusion and/or directivity) so a source can be directional WITHOUT being
     * occluded; an IPLSource exists iff features != 0. fwd is the source's forward axis (unit). */
    struct { uint32_t handle; float pos[3]; uint8_t features;
             float dir_weight, dir_power, fwd[3]; } *shadow;          /* [voice_cap] by voice slot */
    MeshPart      part[MESH_PARTS];
    uint32_t      mesh_gen;        /* bumped per staged change to ANY part (under `lock`); one counter so
                                    * every part's generations stay comparable */

    IPLSource*    srcs;            /* [voice_cap], sim-thread-only IPLSource per slot (NULL = none) */

    /* dynamic (instanced) movers. dyn is sim-thread-only (the phonon objects); dyn_shadow is the
     * control thread's DESIRED state, reconciled by the sim thread each tick (like the IPLSources). */
    DynMesh*      dyn;             /* [BWA_MAX_DYN_MESH] */
    struct { int want;            /* control thread: 1 = this mover should exist */
             int live_ack;        /* sim thread: phonon objects currently exist for this slot */
             IPLVector3*  verts; int nverts;    /* pending-add geometry (heap; ownership -> sim on build) */
             IPLTriangle* tris;  int ntris;
             IPLMaterial  mat;
             IPLMatrix4x4 xform; int xform_dirty; } *dyn_shadow;   /* [BWA_MAX_DYN_MESH], under `lock` */

    os_thread     thread;
    _Atomic int   stop;
};

static IPLMatrix4x4 mat_identity(void) {
    IPLMatrix4x4 m; memset(&m, 0, sizeof m);
    m.elements[0][0] = m.elements[1][1] = m.elements[2][2] = m.elements[3][3] = 1.f;
    return m;
}

enum { FEAT_OCC = 1, FEAT_DIR = 2 };
#define EQ_BAND_FLOOR 0.0625f   /* -24 dB per-band floor (matches Steam's normalizeGains): the broadband
                                 * attenuation rides the level scalar, so the EQ tilt never fully silences a band */

static IPLVector3 vec3(const float p[3]) { IPLVector3 v = { p[0], p[1], p[2] }; return v; }
/* phonon's identity basis (ahead = -z) at `origin` — NOT the room's listener identity (+z ahead).
 * Deliberate and harmless: every DIRECT-sim output consumed here (occlusion, transmission,
 * directivity) depends on positions and the SOURCE frame only, never on which way the listener
 * faces. If an orientation-sensitive output is ever consumed, pass the real head basis instead
 * (steam_decode.c's head_basis is the reference). */
static void identity_cs(IPLCoordinateSpace3* cs, const float origin[3]) {
    cs->right = (IPLVector3){ 1, 0, 0 }; cs->up = (IPLVector3){ 0, 1, 0 };
    cs->ahead = (IPLVector3){ 0, 0, -1 }; cs->origin = vec3(origin);
}

/* Build an orthonormal source frame whose `ahead` is `fwd` (the dipole axis); right/up are
 * synthesized (the weighted-dipole pattern is rotationally symmetric about ahead, so they only need
 * to be orthonormal). origin is the source position. */
static void oriented_cs(IPLCoordinateSpace3* cs, const float origin[3], const float fwd[3]) {
    float ax = fwd[0], ay = fwd[1], az = fwd[2];
    float m = sqrtf(ax*ax + ay*ay + az*az);
    if (m < 1e-6f) { identity_cs(cs, origin); return; }
    ax /= m; ay /= m; az /= m;
    float ux = 0.f, uy = 1.f, uz = 0.f;                  /* reference up; swap if ahead is ~vertical */
    if (fabsf(ay) > 0.99f) { ux = 0.f; uy = 0.f; uz = 1.f; }
    float rx = uy*az - uz*ay, ry = uz*ax - ux*az, rz = ux*ay - uy*ax;   /* right = up x ahead */
    float rm = sqrtf(rx*rx + ry*ry + rz*rz); rx /= rm; ry /= rm; rz /= rm;
    float vx = ay*rz - az*ry, vy = az*rx - ax*rz, vz = ax*ry - ay*rx;   /* up = ahead x right */
    cs->right = (IPLVector3){ rx, ry, rz }; cs->up = (IPLVector3){ vx, vy, vz };
    cs->ahead = (IPLVector3){ ax, ay, az }; cs->origin = vec3(origin);
}

/* Commit the MAIN scene under the exclusive scene lock, so the commit's BVH rebuild can't race a
 * borrowing sim's ray trace (steam_scene_ray_lock holds it shared). The whole mutation BATCH — the
 * iplStaticMesh/InstancedMesh add/remove/update calls AND the iplSceneCommit that applies them — is
 * held exclusive as one region, so a reader can never observe a partially-mutated scene (phonon queues
 * the add/remove/update and applies them at commit, but we don't rely on that being lock-free vs a
 * concurrent trace). Held only while there is real work, never on an idle tick. */
static void scene_w_lock(SteamScene* s)   { os_rwlock_lock(&s->scene_srw); }
static void scene_w_unlock(SteamScene* s) { os_rwlock_unlock(&s->scene_srw); }

/* One applier's take of the staged parts: everything that was dirty at claim time, with ownership
 * of the staged buffers. */
typedef struct {
    int          take, clear;
    uint32_t     gen;
    IPLVector3*  v; int nv;
    IPLTriangle* t; int nt;
    IPLMaterial* m; int nm;
    IPLint32*    mi;
} MeshClaim;

/* (caller holds s->lock) Move every dirty part's staged change into `c`. Two appliers claim
 * independently (the sim thread's tick and steam_scene_flush), so a change is applied exactly once,
 * by whichever thread takes it first. Returns 1 if anything was taken. */
static int claim_parts(SteamScene* s, MeshClaim c[MESH_PARTS]) {
    int any = 0;
    for (int k = 0; k < MESH_PARTS; ++k) {
        MeshPart* p = &s->part[k];
        memset(&c[k], 0, sizeof c[k]);
        if (!p->dirty) continue;
        c[k].take = 1; c[k].clear = p->clear; c[k].gen = p->gen;
        c[k].v = p->pv; c[k].nv = p->pnv; c[k].t = p->pt; c[k].nt = p->pnt;
        c[k].m = p->pm; c[k].nm = p->pnm; c[k].mi = p->pmi;
        p->dirty = 0; p->clear = 0;
        p->pv = NULL; p->pt = NULL; p->pm = NULL; p->pmi = NULL;
        any = 1;
    }
    return any;
}

static void claim_free(MeshClaim* c) {
    free(c->v); free(c->t); free(c->m); free(c->mi);
    c->v = NULL; c->t = NULL; c->m = NULL; c->mi = NULL;
}

/* (sim thread or steam_scene_flush) Apply a claim: every taken part is swapped (or dropped, for a
 * clear) and the scene is committed ONCE, all under the exclusive scene lock, so a borrowing sim never
 * traces a half-swapped scene. Rare by design (a static-geometry change), so holding the lock across
 * the BVH build is fine.
 *
 * Generation order is per PART. A preempted sim tick can hold an OLD claim while steam_scene_flush
 * commits a newer one; the old claim must then be dropped, or it would commit stale geometry after
 * the bakes traced the new one. But only for the part the newer claim touched: a claim of the user
 * mesh says nothing about the room, so one global "a newer commit landed" test would throw away a
 * room change that nothing else carries. Race-free because every commit marks its generations before
 * releasing the scene lock (scene_w_lock -> s->lock nesting is the established order here; see
 * reconcile_dynamic's live_ack updates). */
static void apply_parts(SteamScene* s, MeshClaim c[MESH_PARTS]) {
    scene_w_lock(s);
    int changed = 0;
    for (int k = 0; k < MESH_PARTS; ++k) {
        if (!c[k].take) continue;
        MeshPart* p = &s->part[k];
        os_mutex_lock(&s->lock);
        const int stale = (int32_t)(c[k].gen - p->applied) <= 0;
        os_mutex_unlock(&s->lock);
        if (stale) { claim_free(&c[k]); continue; }
        const int complete = c[k].v && c[k].t && c[k].m && c[k].mi;
        if (!c[k].clear && !complete) { claim_free(&c[k]); continue; }   /* partial set: keep the old part */
        if (p->mesh) { iplStaticMeshRemove(p->mesh, s->scene); iplStaticMeshRelease(&p->mesh); p->mesh = NULL; changed = 1; }
        free(p->verts); free(p->tris); free(p->mi); free(p->mats);
        p->verts = NULL; p->tris = NULL; p->mi = NULL; p->mats = NULL;
        if (c[k].clear) { claim_free(&c[k]); continue; }
        p->verts = c[k].v; p->tris = c[k].t; p->mi = c[k].mi; p->mats = c[k].m;   /* ownership -> the part */
        c[k].v = NULL; c[k].t = NULL; c[k].mi = NULL; c[k].m = NULL;
        IPLStaticMeshSettings ms; memset(&ms, 0, sizeof ms);
        ms.numVertices = c[k].nv; ms.numTriangles = c[k].nt; ms.numMaterials = c[k].nm;
        ms.vertices = p->verts; ms.triangles = p->tris; ms.materialIndices = p->mi; ms.materials = p->mats;
        if (iplStaticMeshCreate(s->scene, &ms, &p->mesh) == IPL_STATUS_SUCCESS) {
            iplStaticMeshAdd(p->mesh, s->scene);
            changed = 1;
        } else {
            p->mesh = NULL;
        }
    }
    if (changed) iplSceneCommit(s->scene);
    /* Mark AFTER the commit and under the scene lock: flush's wait means COMMITTED, and no older
     * applier can slip in past the mark. A dropped stale or partial claim is marked too, so flush
     * never waits on a generation nothing will apply. */
    os_mutex_lock(&s->lock);
    for (int k = 0; k < MESH_PARTS; ++k)
        if (c[k].take && (int32_t)(c[k].gen - s->part[k].applied) > 0) s->part[k].applied = c[k].gen;
    os_mutex_unlock(&s->lock);
    scene_w_unlock(s);
}

/* (sim thread) Build slot d's sub-scene + mesh + instance and ADD the instance to the main scene
 * (queued — the caller commits the main scene once for the whole batch). Takes ownership of verts/tris
 * on success; leaves them to the caller on failure. Returns 1 on success. */
static int build_dyn(SteamScene* s, DynMesh* d, IPLVector3* verts, int nverts, IPLTriangle* tris, int ntris,
                     const IPLMaterial* mat, const IPLMatrix4x4* xform) {
    memset(d, 0, sizeof *d);
    IPLMaterial* m  = (IPLMaterial*)malloc(sizeof(IPLMaterial));
    IPLint32*    mi = (IPLint32*)calloc((size_t)ntris, sizeof(IPLint32));   /* all triangles -> material 0 */
    if (!m || !mi) { free(m); free(mi); return 0; }
    *m = *mat;

    IPLSceneSettings sc; memset(&sc, 0, sizeof sc); sc.type = s->scene_type; sc.embreeDevice = s->embree;
    if (iplSceneCreate(s->context, &sc, &d->sub) != IPL_STATUS_SUCCESS) { free(m); free(mi); return 0; }

    IPLStaticMeshSettings ms; memset(&ms, 0, sizeof ms);
    ms.numVertices = nverts; ms.numTriangles = ntris; ms.numMaterials = 1;
    ms.vertices = verts; ms.triangles = tris; ms.materialIndices = mi; ms.materials = m;
    if (iplStaticMeshCreate(d->sub, &ms, &d->sub_mesh) != IPL_STATUS_SUCCESS) {
        iplSceneRelease(&d->sub); free(m); free(mi); return 0;
    }
    iplStaticMeshAdd(d->sub_mesh, d->sub);
    iplSceneCommit(d->sub);                 /* sub-scene isn't reachable by readers yet: no lock */

    IPLInstancedMeshSettings is; memset(&is, 0, sizeof is);
    is.subScene = d->sub; is.transform = *xform;
    if (iplInstancedMeshCreate(s->scene, &is, &d->inst) != IPL_STATUS_SUCCESS) {
        iplStaticMeshRelease(&d->sub_mesh); iplSceneRelease(&d->sub); free(m); free(mi); return 0;
    }
    iplInstancedMeshAdd(d->inst, s->scene);  /* queued; caller commits the main scene */
    d->verts = verts; d->tris = tris; d->mi = mi; d->mat = m; d->live = 1;
    return 1;
}

/* (sim thread) release a torn-down slot's phonon objects + geometry. MUST run AFTER the main-scene
 * commit that removed the instance (the instance references the sub-scene until then). */
static void release_dyn(DynMesh* d) {
    if (d->inst)     iplInstancedMeshRelease(&d->inst);
    if (d->sub_mesh) iplStaticMeshRelease(&d->sub_mesh);
    if (d->sub)      iplSceneRelease(&d->sub);
    free(d->verts); free(d->tris); free(d->mi); free(d->mat);
    memset(d, 0, sizeof *d);
}

/* (sim thread) reconcile the instanced movers to the control thread's shadow: build pending adds,
 * apply transform updates, tear down removes — all queued, then ONE main-scene commit, then release
 * torn-down slots' objects (after the commit that unlinked them). */
static void reconcile_dynamic(SteamScene* s) {
    /* idle fast-path: one lock + a cheap scan. The vast majority of installs never add a dynamic mesh,
     * so skip the whole per-slot loop (and never touch the exclusive scene lock) when nothing is live. */
    os_mutex_lock(&s->lock);
    int any = 0;
    for (int i = 0; i < BWA_MAX_DYN_MESH; ++i)
        if (s->dyn_shadow[i].want || s->dyn_shadow[i].live_ack || s->dyn_shadow[i].verts) { any = 1; break; }
    os_mutex_unlock(&s->lock);
    if (!any) return;

    char torn[BWA_MAX_DYN_MESH]; memset(torn, 0, sizeof torn);
    int main_dirty = 0, excl = 0;   /* excl: acquired lazily before the first main-scene mutation, held to commit */
    for (int i = 0; i < BWA_MAX_DYN_MESH; ++i) {
        /* snapshot this slot's desire under the lock; take ownership of pending-add geometry */
        os_mutex_lock(&s->lock);
        int want = s->dyn_shadow[i].want, ack = s->dyn_shadow[i].live_ack;
        int have_geo = (s->dyn_shadow[i].verts != NULL);
        IPLMatrix4x4 xform = s->dyn_shadow[i].xform; int xdirty = s->dyn_shadow[i].xform_dirty;
        IPLVector3* bv = NULL; IPLTriangle* bt = NULL; int bnv = 0, bnt = 0; IPLMaterial bm; memset(&bm, 0, sizeof bm);
        int op = 0;   /* 1=build, 2=update, 3=teardown, 4=free-unbuilt */
        if (want && !ack && have_geo) {
            op = 1; bv = s->dyn_shadow[i].verts; bnv = s->dyn_shadow[i].nverts;
            bt = s->dyn_shadow[i].tris; bnt = s->dyn_shadow[i].ntris; bm = s->dyn_shadow[i].mat;
            s->dyn_shadow[i].verts = NULL; s->dyn_shadow[i].tris = NULL;   /* ownership -> sim */
            s->dyn_shadow[i].xform_dirty = 0;
        } else if (!want && ack) {
            op = 3;
        } else if (!want && !ack && have_geo) {                            /* added then removed before any build */
            op = 4; bv = s->dyn_shadow[i].verts; bt = s->dyn_shadow[i].tris;
            s->dyn_shadow[i].verts = NULL; s->dyn_shadow[i].tris = NULL;
        } else if (want && ack && xdirty) {
            op = 2; s->dyn_shadow[i].xform_dirty = 0;
        }
        os_mutex_unlock(&s->lock);

        /* Every main-scene mutation below runs under the exclusive scene lock, acquired on the FIRST
         * one and held through the commit — so the whole add/remove/update+commit batch is atomic vs a
         * borrowing sim's ray trace (which holds the lock shared). Acquiring it also guarantees no
         * reader is inside RunReflections/RunPathing while build_dyn's phonon calls run. */
        if (op == 1) {
            if (!excl) { scene_w_lock(s); excl = 1; }
            if (build_dyn(s, &s->dyn[i], bv, bnv, bt, bnt, &bm, &xform)) {
                main_dirty = 1;
                os_mutex_lock(&s->lock); s->dyn_shadow[i].live_ack = 1; os_mutex_unlock(&s->lock);
            } else {                                                       /* build failed: drop the request */
                free(bv); free(bt);
                os_mutex_lock(&s->lock); s->dyn_shadow[i].want = 0; os_mutex_unlock(&s->lock);
            }
        } else if (op == 2 && s->dyn[i].live) {
            if (!excl) { scene_w_lock(s); excl = 1; }
            iplInstancedMeshUpdateTransform(s->dyn[i].inst, s->scene, xform);   /* queued; committed below */
            main_dirty = 1;
        } else if (op == 3) {
            if (!excl) { scene_w_lock(s); excl = 1; }
            if (s->dyn[i].inst) iplInstancedMeshRemove(s->dyn[i].inst, s->scene);
            torn[i] = 1; main_dirty = 1;
        } else if (op == 4) {
            free(bv); free(bt);
        }
    }
    if (main_dirty) iplSceneCommit(s->scene);   /* under excl */
    if (excl) scene_w_unlock(s);
    for (int i = 0; i < BWA_MAX_DYN_MESH; ++i) if (torn[i]) {              /* after the unlinking commit */
        release_dyn(&s->dyn[i]);                                          /* instance already unlinked: no lock needed */
        os_mutex_lock(&s->lock); s->dyn_shadow[i].live_ack = 0; os_mutex_unlock(&s->lock);
    }
}

static void sim_thread(void* arg) {
    SteamScene* s = (SteamScene*)arg;
    const uint32_t cap = s->voice_cap;
    uint32_t* snap_h    = (uint32_t*)malloc(cap * sizeof(uint32_t));
    float*    snap_p    = (float*)malloc(cap * 3 * sizeof(float));
    uint8_t*  snap_feat = (uint8_t*)malloc(cap * sizeof(uint8_t));
    float*    snap_dw   = (float*)malloc(cap * sizeof(float));        /* directivity weight */
    float*    snap_dp   = (float*)malloc(cap * sizeof(float));        /* directivity power */
    float*    snap_fwd  = (float*)malloc(cap * 3 * sizeof(float));    /* source forward axis */
    if (!snap_h || !snap_p || !snap_feat || !snap_dw || !snap_dp || !snap_fwd) {
        free(snap_h); free(snap_p); free(snap_feat); free(snap_dw); free(snap_dp); free(snap_fwd); return;
    }
    BWA_THREAD_NAME("bw-sim (occlusion)");
    os_thread_lower_priority();  /* never preempt the audio callback */

    while (!atomic_load_explicit(&s->stop, memory_order_acquire)) {
        /* 1. snapshot the shadow + take the pending mesh parts */
        MeshClaim claim[MESH_PARTS];
        os_mutex_lock(&s->lock);
        const int got = claim_parts(s, claim);
        os_mutex_unlock(&s->lock);
        /* Chunked snapshot: this thread runs BELOW_NORMAL, so holding the CS across the whole
         * shadow while preempted stalls the control thread's per-frame set_pos (a priority
         * inversion measured as a frame hitch on a loaded machine). Each SLOT is still copied
         * whole under the lock (no torn pos/fwd); cross-chunk skew between slots is harmless —
         * everything republishes at SIM_HZ and the audio thread ramps every output. */
        for (uint32_t i0 = 0; i0 < cap; i0 += 32) {
            uint32_t i1 = i0 + 32 < cap ? i0 + 32 : cap;
            os_mutex_lock(&s->lock);
            for (uint32_t i = i0; i < i1; ++i) {
                snap_h[i]    = s->shadow[i].handle;
                snap_feat[i] = s->shadow[i].features;
                snap_dw[i]   = s->shadow[i].dir_weight;
                snap_dp[i]   = s->shadow[i].dir_power;
                snap_p[i*3+0]   = s->shadow[i].pos[0]; snap_p[i*3+1]   = s->shadow[i].pos[1]; snap_p[i*3+2]   = s->shadow[i].pos[2];
                snap_fwd[i*3+0] = s->shadow[i].fwd[0]; snap_fwd[i*3+1] = s->shadow[i].fwd[1]; snap_fwd[i*3+2] = s->shadow[i].fwd[2];
            }
            os_mutex_unlock(&s->lock);
        }

        /* 2. apply geometry change: the static mesh parts, then reconcile the instanced movers. Both
         * mutate + commit the main scene under the exclusive scene lock (scene_w_lock/unlock). */
        if (got) apply_parts(s, claim);
        reconcile_dynamic(s);

        /* 3. reconcile IPLSources against the snapshot: a source exists iff it has any feature. */
        int changed = 0;
        for (uint32_t i = 0; i < cap; ++i) {
            if (snap_feat[i] && !s->srcs[i]) {
                IPLSourceSettings ss; memset(&ss, 0, sizeof ss); ss.flags = IPL_SIMULATIONFLAGS_DIRECT;
                IPLSource src = NULL;
                if (iplSourceCreate(s->simulator, &ss, &src) == IPL_STATUS_SUCCESS) {
                    iplSourceAdd(src, s->simulator); s->srcs[i] = src; changed = 1;
                }
            } else if (!snap_feat[i] && s->srcs[i]) {
                iplSourceRemove(s->srcs[i], s->simulator); iplSourceRelease(&s->srcs[i]); s->srcs[i] = NULL;
                changed = 1;
                rt_set_occlusion(s->rt, snap_h[i], 1.0f);   /* clear on disable, so it doesn't stay attenuated */
            }
        }
        if (changed) iplSimulatorCommit(s->simulator);

        /* 4. shared (listener) + per-source inputs. directFlags follow each source's feature mask:
         * occlusion+transmission (needs geometry) and/or directivity (orientation only). */
        float lp[3], lq[4]; rt_read_pose(s->rt, lp, lq); (void)lq;
        IPLSimulationSharedInputs shared; memset(&shared, 0, sizeof shared);
        identity_cs(&shared.listener, lp);
        iplSimulatorSetSharedInputs(s->simulator, IPL_SIMULATIONFLAGS_DIRECT, &shared);

        for (uint32_t i = 0; i < cap; ++i) {
            if (!s->srcs[i]) continue;
            IPLSimulationInputs in; memset(&in, 0, sizeof in);
            in.flags = IPL_SIMULATIONFLAGS_DIRECT;
            int df = 0;
            if (snap_feat[i] & FEAT_OCC) df |= IPL_DIRECTSIMULATIONFLAGS_OCCLUSION | IPL_DIRECTSIMULATIONFLAGS_TRANSMISSION;
            if (snap_feat[i] & FEAT_DIR) df |= IPL_DIRECTSIMULATIONFLAGS_DIRECTIVITY;
            in.directFlags = (IPLDirectSimulationFlags)df;
            oriented_cs(&in.source, &snap_p[i*3], &snap_fwd[i*3]);   /* dipole axis = the source forward */
            in.occlusionType = IPL_OCCLUSIONTYPE_VOLUMETRIC;   /* smooth partial occlusion */
            in.occlusionRadius = 0.3f;
            in.numOcclusionSamples = 16;
            in.numTransmissionRays = 1;                        /* single occluding surface (our wall) */
            if (snap_feat[i] & FEAT_DIR) { in.directivity.dipoleWeight = snap_dw[i]; in.directivity.dipolePower = snap_dp[i]; }
            iplSourceSetInputs(s->srcs[i], IPL_SIMULATIONFLAGS_DIRECT, &in);
        }

        /* 5. run + publish each source's (level, 3-band tilt, directivity). Direct sim computes
         * occlusion (clear if no geometry) and directivity (orientation only) — run it whenever a
         * source is active. Occlusion split (matching Steam Audio): raw = occlusion +
         * (1-occlusion)*transmission[b]; the broadband LEVEL is max(raw), the normalized tilt raw/max
         * (floored) is the EQ. Each output is read only for the features that asked for it. */
        int any_src = 0;
        for (uint32_t i = 0; i < cap; ++i) if (s->srcs[i]) { any_src = 1; break; }
        if (any_src) {
            BWA_ZONE_BEGIN(zs, "occlusion ray-trace");
            /* shared scene lock: RunDirect ray-traces the committed scene, and commits no longer
             * come only from this thread (steam_scene_flush commits from the control thread) —
             * every trace holds the lock shared, every commit holds it exclusive. */
            os_rwlock_lock_shared(&s->scene_srw);
            iplSimulatorRunDirect(s->simulator);
            os_rwlock_unlock_shared(&s->scene_srw);
            BWA_ZONE_END(zs);
        }
        for (uint32_t i = 0; i < cap; ++i) {
            if (!s->srcs[i]) continue;
            IPLSimulationOutputs out; memset(&out, 0, sizeof out);
            iplSourceGetOutputs(s->srcs[i], IPL_SIMULATIONFLAGS_DIRECT, &out);
            const IPLDirectEffectParams* d = &out.direct;
            float level = 1.f, bands[3] = { 1.f, 1.f, 1.f }, dir = 1.f;
            if (snap_feat[i] & FEAT_OCC) {
                float raw[3], maxg = 0.f;
                for (int b = 0; b < 3; ++b) {
                    raw[b] = d->occlusion + (1.0f - d->occlusion) * d->transmission[b];
                    if (raw[b] > maxg) maxg = raw[b];
                }
                if (maxg <= 1e-6f) level = 0.f;          /* fully blocked: silence via level, flat bands */
                else { level = maxg; for (int b = 0; b < 3; ++b) { bands[b] = raw[b] / maxg; if (bands[b] < EQ_BAND_FLOOR) bands[b] = EQ_BAND_FLOOR; } }
            }
            if (snap_feat[i] & FEAT_DIR) dir = d->directivity;
            rt_set_direct(s->rt, snap_h[i], level, bands, dir);
        }

        os_sleep_ms(1000 / SIM_HZ);
    }
    free(snap_h); free(snap_p); free(snap_feat); free(snap_dw); free(snap_dp); free(snap_fwd);
}

SteamScene* steam_scene_create(RtCore* rt, uint32_t sample_rate, uint32_t frame_size, uint32_t voice_cap,
                               int use_embree) {
    if (!rt || voice_cap == 0) return NULL;
    SteamScene* s = (SteamScene*)calloc(1, sizeof *s);
    if (!s) return NULL;
    s->rt = rt; s->voice_cap = voice_cap;
    s->shadow = calloc(voice_cap, sizeof *s->shadow);
    s->srcs   = calloc(voice_cap, sizeof *s->srcs);
    s->dyn        = calloc(BWA_MAX_DYN_MESH, sizeof *s->dyn);
    s->dyn_shadow = calloc(BWA_MAX_DYN_MESH, sizeof *s->dyn_shadow);
    if (!s->shadow || !s->srcs || !s->dyn || !s->dyn_shadow) {
        free(s->shadow); free(s->srcs); free(s->dyn); free(s->dyn_shadow); free(s); return NULL;
    }
    os_mutex_init(&s->lock);
    os_rwlock_init(&s->scene_srw);

    IPLContextSettings cs; memset(&cs, 0, sizeof cs); cs.version = STEAMAUDIO_VERSION;
    if (iplContextCreate(&cs, &s->context) != IPL_STATUS_SUCCESS) goto fail;

    /* Ray tracer: default to Steam Audio's built-in, opt into Embree (faster CPU ray tracing) via
     * bwa_desc.embree. If the device can't be created (phonon built without Embree, or no runtime),
     * fall back to default so the flag is always safe. The reflection sim borrows this scene, so it
     * must use the same scene type — exposed via steam_scene_ipl_scenetype. */
    s->scene_type = IPL_SCENETYPE_DEFAULT;
    if (use_embree) {
        if (iplEmbreeDeviceCreate(s->context, NULL, &s->embree) == IPL_STATUS_SUCCESS) {
            s->scene_type = IPL_SCENETYPE_EMBREE;
            fprintf(stderr, "bw_audio: Steam Audio ray tracing on Embree (bwa_desc.embree)\n");
        } else {
            fprintf(stderr, "bw_audio: embree requested but unavailable; using the default ray tracer\n");
        }
    }

    IPLSceneSettings sc; memset(&sc, 0, sizeof sc);
    sc.type = s->scene_type;
    sc.embreeDevice = s->embree;                /* ignored unless type == EMBREE */
    if (iplSceneCreate(s->context, &sc, &s->scene) != IPL_STATUS_SUCCESS) goto fail;

    IPLSimulationSettings ss; memset(&ss, 0, sizeof ss);
    ss.flags = IPL_SIMULATIONFLAGS_DIRECT;
    ss.sceneType = s->scene_type;
    ss.maxNumOcclusionSamples = 32;
    ss.maxNumSources = (IPLint32)voice_cap;
    ss.samplingRate = (IPLint32)sample_rate;
    ss.frameSize = (IPLint32)frame_size;
    if (iplSimulatorCreate(s->context, &ss, &s->simulator) != IPL_STATUS_SUCCESS) goto fail;
    iplSimulatorSetScene(s->simulator, s->scene);
    iplSimulatorCommit(s->simulator);

    if (os_thread_create(&s->thread, sim_thread, s) != 0) goto fail;
    return s;

fail:
    steam_scene_destroy(s);
    return NULL;
}

/* Copy the caller's geometry + materials into freshly-allocated pending buffers and publish them to
 * the sim thread under the lock, as part `k`'s next change. nmat materials come as flat float arrays;
 * tri_material may be NULL (all triangles -> material 0) and out-of-range indices clamp to 0.
 * All-or-nothing: a partial allocation frees what it got and leaves the prior part in place. */
static void set_mesh_internal(SteamScene* s, int k, const float* verts, int nverts, const int* tris, int ntris,
                              int nmat, const float* absorption, const float* scattering,
                              const float* transmission, const int* tri_material) {
    if (!s) return;
    MeshPart* p = &s->part[k];
    /* Explicit CLEAR: no vertices, no triangles, no arrays. Distinguished from a malformed partial set
     * (dropped intact below) by requiring BOTH pointers null AND both counts non-positive. */
    if (!verts && !tris && nverts <= 0 && ntris <= 0) {
        os_mutex_lock(&s->lock);
        free(p->pv); free(p->pt); free(p->pm); free(p->pmi);
        p->pv = NULL; p->pt = NULL; p->pm = NULL; p->pmi = NULL;
        p->pnv = p->pnt = p->pnm = 0;
        p->clear = 1; p->dirty = 1; p->gen = ++s->mesh_gen;
        os_mutex_unlock(&s->lock);
        return;
    }
    if (nverts <= 0 || ntris <= 0 || nmat <= 0) return;
    if (!verts || !tris || !absorption || !scattering || !transmission) return;   /* tri_material may be NULL */
    IPLVector3*  v  = (IPLVector3*)malloc((size_t)nverts * sizeof(IPLVector3));
    IPLTriangle* t  = (IPLTriangle*)malloc((size_t)ntris  * sizeof(IPLTriangle));
    IPLMaterial* m  = (IPLMaterial*)malloc((size_t)nmat   * sizeof(IPLMaterial));
    IPLint32*    mi = (IPLint32*)   malloc((size_t)ntris  * sizeof(IPLint32));
    if (!v || !t || !m || !mi) { free(v); free(t); free(m); free(mi); return; }
    for (int i = 0; i < nverts; ++i) v[i] = (IPLVector3){ verts[i*3+0], verts[i*3+1], verts[i*3+2] };
    for (int i = 0; i < ntris;  ++i) { t[i].indices[0] = tris[i*3+0]; t[i].indices[1] = tris[i*3+1]; t[i].indices[2] = tris[i*3+2]; }
    for (int j = 0; j < nmat;   ++j) {
        memset(&m[j], 0, sizeof m[j]);
        for (int b = 0; b < 3; ++b) { m[j].absorption[b] = absorption[j*3+b]; m[j].transmission[b] = transmission[j*3+b]; }
        m[j].scattering = scattering[j];
    }
    for (int i = 0; i < ntris;  ++i) {
        int idx = tri_material ? tri_material[i] : 0;
        mi[i] = (idx >= 0 && idx < nmat) ? (IPLint32)idx : 0;
    }

    os_mutex_lock(&s->lock);
    free(p->pv); free(p->pt); free(p->pm); free(p->pmi);   /* drop an un-consumed prior change */
    p->pv = v;   p->pnv = nverts;
    p->pt = t;   p->pnt = ntris;
    p->pm = m;   p->pnm = nmat;
    p->pmi = mi; p->dirty = 1;
    p->clear = 0;                                  /* a real set SUPERSEDES a staged clear; leaving the
                                                    * flag set would clear this very mesh instead */
    p->gen = ++s->mesh_gen;                        /* steam_scene_flush waits for THIS gen to commit */
    os_mutex_unlock(&s->lock);
}

/* Synchronously drive every STAGED static-mesh part through to a committed scene, from the CALLING
 * thread. For create-time consumers that ray-trace the scene immediately (probe generation, the
 * reflection/path bakes): without this they'd race the sim thread's deferred commit, or trace the
 * room before it exists (a set_box -> bwa_start gap smaller than one 33 ms sim tick). Safe alongside
 * the running sim thread: the staged changes are claimed under the shadow lock (each is applied
 * exactly once, by whichever thread takes it first) and the commit runs under the exclusive scene
 * lock like every other commit. If the sim thread claimed a part first, this WAITS until that commit
 * lands (bounded by ~one sim tick), so on return the latest staged change to EVERY part is committed
 * either way. Dynamic (instanced) movers stay sim-thread-owned and are not flushed: bakes don't track
 * them anyway (docs/materials.md). Control thread; may block briefly (load-time use). */
void steam_scene_flush(SteamScene* s) {
    if (!s) return;
    MeshClaim claim[MESH_PARTS];
    uint32_t target[MESH_PARTS];
    os_mutex_lock(&s->lock);
    for (int k = 0; k < MESH_PARTS; ++k) target[k] = s->part[k].gen;
    const int got = claim_parts(s, claim);
    os_mutex_unlock(&s->lock);
    /* A staged CLEAR carries null buffers and is applied here like any other change. Leaving it to
     * the wait below blocks on a generation the sim thread can no longer apply (the claim just
     * consumed it), which hung bwa_start outright. */
    if (got) apply_parts(s, claim);
    for (;;) {                                     /* the sim thread claimed some part: wait for its commit */
        int done = 1;
        os_mutex_lock(&s->lock);
        for (int k = 0; k < MESH_PARTS; ++k)
            if ((int32_t)(s->part[k].applied - target[k]) < 0) done = 0;
        os_mutex_unlock(&s->lock);
        if (done) break;
        os_sleep_ms(1);
    }
}

void steam_scene_set_mesh_mat(SteamScene* s, const float* verts, int nverts, const int* tris, int ntris,
                              int nmat, const float* absorption, const float* scattering,
                              const float* transmission, const int* tri_material) {
    set_mesh_internal(s, MESH_USER, verts, nverts, tris, ntris, nmat, absorption, scattering, transmission, tri_material);
}

void steam_scene_set_room_mesh_mat(SteamScene* s, const float* verts, int nverts, const int* tris, int ntris,
                                   int nmat, const float* absorption, const float* scattering,
                                   const float* transmission, const int* tri_material) {
    set_mesh_internal(s, MESH_ROOM, verts, nverts, tris, ntris, nmat, absorption, scattering, transmission, tri_material);
}

/* (caller holds s->lock) adopt `handle` as the slot's occupant; if it changed (slot reused, or first
 * touch before any feature was set) reset its features/params so a new occupant never inherits the
 * prior one's occlusion/directivity. This is what makes set_pos-before-set_occlusion land correctly
 * and a recycled slot start clean. */
static void shadow_adopt(SteamScene* s, uint16_t idx, uint32_t handle) {
    if (s->shadow[idx].handle != handle) {
        s->shadow[idx].handle     = handle;
        s->shadow[idx].features   = 0;
        s->shadow[idx].dir_weight = 0.f; s->shadow[idx].dir_power = 1.f;
        s->shadow[idx].fwd[0] = BWA_ROOM_AHEAD[0]; s->shadow[idx].fwd[1] = BWA_ROOM_AHEAD[1];      /* default ahead = the room */
        s->shadow[idx].fwd[2] = BWA_ROOM_AHEAD[2];                                                /* frame's identity forward */
        s->shadow[idx].pos[0] = 0.f; s->shadow[idx].pos[1] = 0.f; s->shadow[idx].pos[2] = 0.f;   /* origin until set_pos lands */
    }
}

void steam_scene_set_occlusion(SteamScene* s, uint32_t handle, int on) {
    if (!s) return;
    uint16_t idx = BWA_H_IDX(handle);
    if (idx >= s->voice_cap) return;
    os_mutex_lock(&s->lock);
    shadow_adopt(s, idx, handle);
    if (on) s->shadow[idx].features |= FEAT_OCC; else s->shadow[idx].features &= (uint8_t)~FEAT_OCC;
    os_mutex_unlock(&s->lock);
}

/* weight 0 = omni (no directivity); 0.5 = cardioid; 1 = figure-8. power >= 1 sharpens the lobe. */
void steam_scene_set_directivity(SteamScene* s, uint32_t handle, float weight, float power) {
    if (!s) return;
    uint16_t idx = BWA_H_IDX(handle);
    if (idx >= s->voice_cap) return;
    if (weight < 0.f) weight = 0.f; if (weight > 1.f) weight = 1.f;
    if (power  < 1.f) power  = 1.f;
    os_mutex_lock(&s->lock);
    shadow_adopt(s, idx, handle);
    if (weight > 0.f) { s->shadow[idx].features |= FEAT_DIR; s->shadow[idx].dir_weight = weight; s->shadow[idx].dir_power = power; }
    else              { s->shadow[idx].features &= (uint8_t)~FEAT_DIR; }
    os_mutex_unlock(&s->lock);
}

void steam_scene_set_orientation(SteamScene* s, uint32_t handle, float fx, float fy, float fz) {
    if (!s) return;
    uint16_t idx = BWA_H_IDX(handle);
    if (idx >= s->voice_cap) return;
    os_mutex_lock(&s->lock);
    shadow_adopt(s, idx, handle);
    s->shadow[idx].fwd[0] = fx; s->shadow[idx].fwd[1] = fy; s->shadow[idx].fwd[2] = fz;
    os_mutex_unlock(&s->lock);
}

void steam_scene_set_pos(SteamScene* s, uint32_t handle, float x, float y, float z) {
    if (!s) return;
    uint16_t idx = BWA_H_IDX(handle);
    if (idx >= s->voice_cap) return;
    os_mutex_lock(&s->lock);
    shadow_adopt(s, idx, handle);
    s->shadow[idx].pos[0] = x; s->shadow[idx].pos[1] = y; s->shadow[idx].pos[2] = z;
    os_mutex_unlock(&s->lock);
}

/* On bwa_source_destroy: clear ALL features so the sim tears the IPLSource down and stops simulating
 * the slot (else a recycled slot inherits stale state). */
void steam_scene_source_gone(SteamScene* s, uint32_t handle) {
    if (!s) return;
    uint16_t idx = BWA_H_IDX(handle);
    if (idx >= s->voice_cap) return;
    os_mutex_lock(&s->lock);
    if (s->shadow[idx].handle == handle) s->shadow[idx].features = 0;
    os_mutex_unlock(&s->lock);
}

void steam_scene_ray_lock(SteamScene* s)   { if (s) os_rwlock_lock_shared(&s->scene_srw); }
void steam_scene_ray_unlock(SteamScene* s) { if (s) os_rwlock_unlock_shared(&s->scene_srw); }

/* Allocate a dynamic-mesh slot and stash its geometry + a single material for the sim thread to build.
 * The verts/tris are copied into heap arrays (ownership passes to the sim thread on build). A slot is
 * free only once fully torn down (want==0 && live_ack==0 && no pending geometry). Returns the slot
 * index, or -1 on bad input / a full table. */
int steam_scene_add_dynamic_mesh(SteamScene* s, const float* verts, int nverts, const int* tris, int ntris,
                                 const float absorption[3], float scattering, const float transmission[3]) {
    if (!s || nverts <= 0 || ntris <= 0 || !verts || !tris) return -1;
    IPLVector3*  v = (IPLVector3*)malloc((size_t)nverts * sizeof(IPLVector3));
    IPLTriangle* t = (IPLTriangle*)malloc((size_t)ntris  * sizeof(IPLTriangle));
    if (!v || !t) { free(v); free(t); return -1; }
    for (int i = 0; i < nverts; ++i) v[i] = (IPLVector3){ verts[i*3+0], verts[i*3+1], verts[i*3+2] };
    for (int i = 0; i < ntris;  ++i) { t[i].indices[0] = tris[i*3+0]; t[i].indices[1] = tris[i*3+1]; t[i].indices[2] = tris[i*3+2]; }
    IPLMaterial m; memset(&m, 0, sizeof m);
    for (int b = 0; b < 3; ++b) { m.absorption[b] = absorption ? absorption[b] : 0.1f; m.transmission[b] = transmission ? transmission[b] : 0.05f; }
    m.scattering = scattering;

    os_mutex_lock(&s->lock);
    int slot = -1;
    for (int i = 0; i < BWA_MAX_DYN_MESH; ++i)
        if (!s->dyn_shadow[i].want && !s->dyn_shadow[i].live_ack && !s->dyn_shadow[i].verts) { slot = i; break; }
    if (slot >= 0) {
        s->dyn_shadow[slot].want  = 1;
        s->dyn_shadow[slot].verts = v; s->dyn_shadow[slot].nverts = nverts;
        s->dyn_shadow[slot].tris  = t; s->dyn_shadow[slot].ntris  = ntris;
        s->dyn_shadow[slot].mat   = m;
        s->dyn_shadow[slot].xform = mat_identity();   /* until set_dynamic_transform */
        s->dyn_shadow[slot].xform_dirty = 0;
    }
    os_mutex_unlock(&s->lock);
    if (slot < 0) { free(v); free(t); return -1; }
    return slot;
}

void steam_scene_set_dynamic_transform(SteamScene* s, int handle, const float m16[16]) {
    if (!s || handle < 0 || handle >= BWA_MAX_DYN_MESH || !m16) return;
    os_mutex_lock(&s->lock);
    if (s->dyn_shadow[handle].want) {                 /* ignore updates to a removed/unallocated slot */
        for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) s->dyn_shadow[handle].xform.elements[r][c] = m16[r*4+c];
        s->dyn_shadow[handle].xform_dirty = 1;
    }
    os_mutex_unlock(&s->lock);
}

void steam_scene_remove_dynamic_mesh(SteamScene* s, int handle) {
    if (!s || handle < 0 || handle >= BWA_MAX_DYN_MESH) return;
    os_mutex_lock(&s->lock);
    s->dyn_shadow[handle].want = 0;                   /* the sim tears down + clears live_ack */
    os_mutex_unlock(&s->lock);
}

void* steam_scene_ipl_context(SteamScene* s) { return s ? (void*)s->context : NULL; }
void* steam_scene_ipl_scene  (SteamScene* s) { return s ? (void*)s->scene   : NULL; }
int   steam_scene_ipl_scenetype(SteamScene* s) { return s ? (int)s->scene_type : 0; }  /* IPLSceneType; reflect sim matches it */

void steam_scene_destroy(SteamScene* s) {
    if (!s) return;
    atomic_store_explicit(&s->stop, 1, memory_order_release);
    os_thread_join(&s->thread);
    for (uint32_t i = 0; i < s->voice_cap; ++i)
        if (s->srcs && s->srcs[i]) { iplSourceRemove(s->srcs[i], s->simulator); iplSourceRelease(&s->srcs[i]); }
    /* dynamic movers: unlink every live instance, commit once so the scene drops its references, then
     * release each instance + sub-scene. The sim thread is joined, so no lock is needed. */
    if (s->dyn) {
        int any = 0;
        for (int i = 0; i < BWA_MAX_DYN_MESH; ++i) if (s->dyn[i].inst) { iplInstancedMeshRemove(s->dyn[i].inst, s->scene); any = 1; }
        if (any && s->scene) iplSceneCommit(s->scene);
        for (int i = 0; i < BWA_MAX_DYN_MESH; ++i) release_dyn(&s->dyn[i]);
    }
    if (s->dyn_shadow)
        for (int i = 0; i < BWA_MAX_DYN_MESH; ++i) { free(s->dyn_shadow[i].verts); free(s->dyn_shadow[i].tris); }
    for (int k = 0; k < MESH_PARTS; ++k)
        if (s->part[k].mesh) iplStaticMeshRelease(&s->part[k].mesh);
    if (s->simulator) iplSimulatorRelease(&s->simulator);
    if (s->scene)     iplSceneRelease(&s->scene);
    if (s->embree)    iplEmbreeDeviceRelease(&s->embree);   /* after the scene that referenced it */
    if (s->context)   iplContextRelease(&s->context);
    os_mutex_destroy(&s->lock);
    os_rwlock_destroy(&s->scene_srw);
    for (int k = 0; k < MESH_PARTS; ++k) {
        MeshPart* p = &s->part[k];
        free(p->verts); free(p->tris); free(p->mi); free(p->mats);
        free(p->pv); free(p->pt); free(p->pm); free(p->pmi);
    }
    free(s->dyn); free(s->dyn_shadow);
    free(s->shadow); free(s->srcs);
    free(s);
}
