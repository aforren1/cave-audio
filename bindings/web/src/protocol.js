/**
 * protocol.js - the page/control-Worker contract, in one file so both halves cannot disagree.
 *
 * TWO CHANNELS, and the split is the whole design.
 *
 * 1. `postMessage` for everything that happens once: create the engine, load an asset, make a
 *    source, start, stop, read the health struct. Request and reply carry an id; the client
 *    returns a Promise.
 *
 * 2. A SHARED FRAME SLAB for everything that happens every frame: the listener pose and N source
 *    positions. The page writes it directly and posts ONE tiny message per frame. Why not a
 *    message per call, which is the obvious design and the one this replaced: a frame with a pose
 *    and 32 sources is 33 structured clones at 60 Hz, and every one of them lands on the Worker's
 *    task queue in its own turn, so the writes of one visual frame arrive spread across several
 *    audio blocks. That is exactly the incoherence `CMD_COMMIT` exists to prevent (invariant 6).
 *    Batched, the whole frame is one `engine.frame()` on the Worker side and therefore ONE commit,
 *    and the per-frame allocation on the page side is zero: the slab is written in place.
 *
 * The slab is a SharedArrayBuffer, which the design already requires (docs/web.md, "Hosting": no
 * cross-origin isolation, no engine). A page that is not isolated must fail loudly rather than
 * fall back, so there is deliberately no copied-ArrayBuffer path here.
 *
 * THE FRAME'S TIME rides the slab too, when the page opted in (`engine.frameTime`, off by
 * default), as one f64: the page's own time for the frame it just animated, which the control
 * side hands to `bwa_commit_stamped`. It has to come from the page.
 * The Worker's clock reads when the MESSAGE was handled, which is the page's frame timing plus the
 * task queue's jitter, and that jitter is pitch on a Doppler source.
 *
 * SEQ, and why a burst collapses. The page bumps `SEQ` on every write; the Worker remembers the
 * last seq it applied and skips a message whose seq it has already seen. So if the page posts
 * three frames while the Worker was busy, the Worker applies the NEWEST state once instead of
 * three stale ones. The slab holds state, not events, which is what makes that correct.
 *
 * SEQ IS A SEQLOCK, because "the newest state" is being written while the Worker reads it. The
 * page is one frame ahead whenever the Worker is behind, and a read that started on frame N's
 * positions can finish on frame N+1's: a pose from one frame under a time from the next, or half
 * of a double. So SEQ is ODD while the page writes and even when a frame is whole
 * (`slabWriteBegin` / `slabWriteEnd`), and the Worker COPIES the frame out and keeps the copy only
 * if SEQ was even and is unchanged afterward (`slabRead`). It tries a few times and then gives
 * up. Nothing ever waits.
 *
 * ACK, because a frame is a DELTA. The slab carries only what changed (the sources that moved,
 * the pose when it did), so a frame the control side never applies is a move it never hears of:
 * a seqlock give-up, or the page writing frame N+1 before frame N was read. A source that moved
 * once and then stood still stayed at its old place for good. So the control side publishes the
 * seq of the last frame it applied (`SLAB_ACK`), and the page keeps an entry in its frames until
 * a seq at or after the one that carried it is acknowledged (`slabAcked`). A skipped frame then
 * costs a frame of latency on those entries and nothing else.
 *
 * VERSION. Both halves must speak the same slab: a page from before the seqlock publishes seq
 * 1, 2, 3..., and this control side would read every odd one as "in mid-write" and drop half the
 * frames in silence. `PROTOCOL_VERSION` rides INIT in both directions and a mismatch throws.
 */

/** 1: seq counts 1, 2, 3 (releases through 0.25). 2: the seqlock (even = whole) and the ack. */
export const PROTOCOL_VERSION = 2;

/** Throws unless `theirs` is this file's version. `who` names the other half in the message. */
export function checkProtocol(theirs, who) {
  if (theirs === PROTOCOL_VERSION) return;
  throw new Error(`bw_audio: ${who} speaks frame protocol ${theirs ?? 1} and this half speaks ` +
                  `${PROTOCOL_VERSION}. client.js and host.js (worker.js) come from different builds: ship them together.`);
}

/* u32 indices into the slab header. The header is 16 slots so the entries start 64-byte aligned. */
export const SLAB_FLAGS = 0;      /* bit 0: the pose fields are valid this frame */
export const SLAB_COUNT = 1;      /* how many source entries follow              */
export const SLAB_SEQ = 2;        /* odd while the page writes, even when whole  */
export const SLAB_ACK = 3;        /* the seq of the last frame the control side applied (IT writes this one) */
export const SLAB_POSE = 4;       /* f32[4..10]: px py pz qx qy qz qw            */
export const SLAB_TIME = 12;      /* f64 over u32[12..13]: the frame's time, s   */
export const SLAB_HEADER = 16;    /* u32/f32 slots before the first entry        */
export const SLAB_STRIDE = 4;     /* per entry: u32 handle, f32 x, f32 y, f32 z  */

export const FLAG_POSE = 1;
export const FLAG_TIME = 2;       /* SLAB_TIME is valid: commit with it           */

/**
 * The page's frame-time rule, pure so the node tests can pin it (client.js's pushFrame is its one
 * caller). `policy` is the client's `frameTime`: false (the default) = none, true = the frame's
 * own time, a function = the page's own clock in SECONDS. Returns seconds, or NaN for "commit
 * with no time".
 * @param {boolean | ((frameTimeMs: number) => number)} policy
 * @param {number} frameTimeMs the pushFrame argument, or the clock's reading when it had none
 */
export function frameTimeSeconds(policy, frameTimeMs) {
  if (!policy) return NaN;
  const t = typeof policy === "function" ? policy(frameTimeMs) : frameTimeMs / 1000;
  return Number.isFinite(t) ? t : NaN;
}

/** Bytes a slab needs for `maxSources` entries. */
export function slabBytes(maxSources) {
  return (SLAB_HEADER + maxSources * SLAB_STRIDE) * 4;
}

/** The page, before it writes a frame: SEQ goes odd. One writer only. */
export function slabWriteBegin(u32) {
  Atomics.store(u32, SLAB_SEQ, Atomics.load(u32, SLAB_SEQ) | 1);
}

/** The page, after the last field: SEQ goes to the next even value, which publishes the frame. */
export function slabWriteEnd(u32) {
  Atomics.store(u32, SLAB_SEQ, (Atomics.load(u32, SLAB_SEQ) | 1) + 1);     /* the array wraps it at 2^32 */
}

/** True when a frame published as `seq` has been applied: `ack` is at or after it (u32, wraps). */
export function slabAcked(ack, seq) {
  return ((ack - seq) | 0) >= 0;
}

export const SLAB_READ_TRIES = 4;

/**
 * The control side: copy one whole frame out of the slab. Returns the frame's seq, or -1 when
 * there is nothing new or the page was writing on every try. The tries have no pause between
 * them, so against one long write they are one try; what makes a miss harmless is the ack (the
 * page keeps the entries in its next frame) and the message that follows every write.
 *
 * The second read of SEQ is a compare-exchange, not a load, and that is the memory model, not
 * style (Boehm 2012, "Can seqlocks get along with programming language memory models?", the
 * reason src/tracking/pose.h is written the way it is). The page's field writes are plain stores.
 * A load of SEQ after the copy orders nothing about the plain reads before it: on ARM64 (every
 * headset) they may complete after it, having seen the next frame's fields. A read-modify-write
 * is a write as well as a read, so the page's next `slabWriteBegin` (which loads SEQ) is ordered
 * after it, and so are the plain stores that follow.
 * @param {Uint32Array} u32 the shared slab
 * @param {Uint32Array} snap a private array as long as the slab; read the frame from it
 * @param {number} [lastSeq] the seq of the frame applied last
 */
export function slabRead(u32, snap, lastSeq) {
  const room = ((snap.length - SLAB_HEADER) / SLAB_STRIDE) | 0;
  for (let tries = 0; tries < SLAB_READ_TRIES; ++tries) {
    const seq = Atomics.load(u32, SLAB_SEQ);
    if (seq === lastSeq) return -1;
    if (seq & 1) continue;
    /* a count read in mid-write can be anything: bound the copy before trusting it */
    const n = Math.min(u32[SLAB_COUNT], room);
    const len = SLAB_HEADER + n * SLAB_STRIDE;
    for (let i = 0; i < len; ++i) snap[i] = u32[i];
    if (Atomics.compareExchange(u32, SLAB_SEQ, seq, seq) === seq) { snap[SLAB_COUNT] = n; return seq; }
  }
  return -1;
}

/** The ops the control Worker answers. Everything else is `invoke` or `raw`. */
export const OPS = Object.freeze({
  INIT: "init",           /* { protocol, wasmUrl, engine, slab }   -> info (with .protocol) */
  CREATE: "create",       /* { kind: "source" | "push" | "bed" }   -> handle              */
  PUSH: "push",           /* { handle, data: Float32Array }        -> frames accepted     */
  HEALTH: "health",       /* {}                                    -> the health object   */
  INFO: "info",           /* {}                                    -> the info object     */
  INVOKE: "invoke",       /* { name, args } -> engine.invoke(name, ...args)               */
  INVOKE_BUF: "invokebuf",/* { name, args } with BUFFER arguments; see host.js's invokeBuf  */
  RAW: "raw",             /* { name, args } -> raw[name](...args); no engine pointer      */
  START: "start",
  STOP: "stop",
  DESTROY: "destroy",
  RENDER: "render",       /* manual sink only: pump one block -> Float32Array (a COPY)    */
  FRAME: "frame",         /* the slab apply + one commit. No reply, by design.            */
  WRITE_FILE: "writefile",/* { path, data: Uint8Array } -> bytes written into the wasm FS */
});
