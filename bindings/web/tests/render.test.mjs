/*
 * render.test.mjs - the MANUAL sink through the binding, and the frame slab that feeds it.
 *
 * The manual sink is the offline path this binding offers in place of bwa_set_output_capture: no
 * thread, no device, the caller pumps and gets the planar bus back. It is also the only way to
 * assert what the engine actually RENDERED from JavaScript, so the two things worth pinning here
 * are pinned against real samples:
 *
 *   - the batched frame message really moves a source, under ONE commit;
 *   - a source on the right sounds right, on the left sounds left.
 *
 * TONES, never DC. The CLAUDE.md trap: a DC-driven laterality assertion reads the HRTF's per-ear
 * DC gains, which oppose its audible ILD, and that mistake shipped a left/right mirror once.
 */
import { test, before, after } from "node:test";
import assert from "node:assert/strict";
import { haveModule, loadModule, loadSrc, tone } from "./helper.mjs";

if (!haveModule) {
  console.log("bw_audio.mjs not built; run tools/wasm/build-web.sh");
  process.exit(77);
}

const SINK_MANUAL = 3;
const PROFILE_BINAURAL = 1;

let Host, host, proto, slab, u32, f32;

before(async () => {
  const M = await loadModule();
  ({ Host } = await loadSrc("host.js"));
  proto = await loadSrc("protocol.js");
  slab = new SharedArrayBuffer(proto.slabBytes(8));
  u32 = new Uint32Array(slab);
  f32 = new Float32Array(slab);
  host = new Host();
  await host.init({
    moduleFactory: async () => M,
    engine: { profile: PROFILE_BINAURAL, sink: SINK_MANUAL, blockSize: 256 },
    slab, protocol: proto.PROTOCOL_VERSION,
  });
  host.handle("start", {});
});

test("a page that speaks another frame protocol is refused at init, before anything is built", async () => {
  const { Host } = await loadSrc("host.js");
  const s2 = new SharedArrayBuffer(proto.slabBytes(4));
  let built = 0;
  const factory = async () => { built++; throw new Error("the module was built"); };
  /* no version at all is what a released client.js (protocol 1: seq 1, 2, 3) sends */
  await assert.rejects(new Host().init({ moduleFactory: factory, engine: {}, slab: s2 }), /frame protocol 1 /);
  await assert.rejects(new Host().init({ moduleFactory: factory, engine: {}, slab: s2, protocol: proto.PROTOCOL_VERSION + 1 }),
                       /frame protocol 3 /);
  assert.equal(built, 0, "a refused init still built the module");
  assert.equal(host.info().protocol, proto.PROTOCOL_VERSION, "info() does not say which protocol the control side speaks");
});

after(() => { try { host.handle("destroy", {}); } catch { /* already gone */ } });

/** Push a tone and pump `blocks` blocks, returning the summed |sample| per channel. */
function energy(push, blocks) {
  const e = host.engine;
  const rate = e.sampleRate;
  let channels = 0;
  let sum = null;
  for (let b = 0; b < blocks; ++b) {
    const chunk = tone(e.blockSize, rate, 440);
    push(chunk);
    const r = host.handle("render", {});
    assert.ok(r, "the manual sink returned no block");
    if (!sum) { channels = r.channels; sum = new Float64Array(channels); }
    for (let c = 0; c < channels; ++c)
      for (let i = 0; i < r.nframes; ++i) sum[c] += Math.abs(r.data[c * r.nframes + i]);
  }
  return sum;
}

test("render_block hands back a planar block of the sink's width", () => {
  const src = host.engine.createPushSource();
  src.push(tone(host.engine.blockSize, host.engine.sampleRate));
  const r = host.handle("render", {});
  assert.ok(r, "no block");
  assert.equal(r.nframes, host.engine.blockSize);
  assert.ok(r.channels >= 2, `expected at least a stereo bus, got ${r.channels}`);
  assert.equal(r.data.length, r.channels * r.nframes);
  src.destroy();
});

test("the batched frame message moves a source, and laterality follows it", () => {
  const e = host.engine;
  const src = e.createPushSource();
  src.setGain(1.0);
  src.play(0);                 /* a push source plays what is pushed; no sound handle needed */

  /* Write the slab the way client.pushFrame does, then let the control side apply it. This is the
   * per-frame path under test: one pose, one position, one commit. */
  const setPos = (x, y, z) => {
    u32[proto.SLAB_FLAGS] = 1;                                  /* FLAG_POSE */
    u32[proto.SLAB_COUNT] = 1;
    f32[proto.SLAB_POSE + 0] = 0; f32[proto.SLAB_POSE + 1] = 0; f32[proto.SLAB_POSE + 2] = 0;
    f32[proto.SLAB_POSE + 3] = 0; f32[proto.SLAB_POSE + 4] = 0; f32[proto.SLAB_POSE + 5] = 0;
    f32[proto.SLAB_POSE + 6] = 1;                               /* identity: ahead is +Z */
    const o = proto.SLAB_HEADER;
    u32[o] = src.handle;
    f32[o + 1] = x; f32[o + 2] = y; f32[o + 3] = z;
    proto.slabWriteEnd(u32);
    host.handle("frame", {});
  };

  /* BWA_ROOM_RIGHT is -X (bw_audio.h). Settle the gain ramps first: they interpolate across a
   * block by design (invariant 4), so the first blocks after a jump are a crossfade. */
  setPos(-3, 0, 0);
  energy((c) => src.push(c), 24);
  const right = energy((c) => src.push(c), 24);

  setPos(3, 0, 0);
  energy((c) => src.push(c), 24);
  const left = energy((c) => src.push(c), 24);

  assert.ok(right[0] + right[1] > 1, "the render was silent: nothing to compare");

  /* A ratio with a real margin, not "one is bigger": both sides landing near zero when the
   * mechanism breaks is the coin flip CLAUDE.md warns about. */
  const rRight = right[1] / right[0];
  const rLeft = left[1] / left[0];
  assert.ok(rRight > 1.15, `a source on the right gave R/L = ${rRight.toFixed(3)}`);
  assert.ok(rLeft < 0.87, `a source on the left gave R/L = ${rLeft.toFixed(3)}`);

  src.destroy();
});

test("a repeated seq is skipped, so a burst of frame messages collapses", () => {
  const e = host.engine;
  const src = e.createSource();
  u32[proto.SLAB_FLAGS] = 0;
  u32[proto.SLAB_COUNT] = 1;
  const o = proto.SLAB_HEADER;
  u32[o] = src.handle;
  f32[o + 1] = 1; f32[o + 2] = 0; f32[o + 3] = 0;
  Atomics.store(u32, proto.SLAB_SEQ, 12346);
  host.handle("frame", {});
  /* The first half of the assertion, and it is the half that stops this test from being one that
   * cannot fail: a frame path that never ran would leave lastSeq where it was, and the "a repeat
   * changed nothing" check below would then pass for the wrong reason. */
  assert.equal(host.lastSeq, 12346, "the frame was not applied at all");
  host.handle("frame", {});
  host.handle("frame", {});
  assert.equal(host.lastSeq, 12346, "the same seq was applied more than once");
  src.destroy();
});

test("a frame the page is still writing (an odd seq) is not applied, and is once it is whole", () => {
  const e = host.engine;
  const src = e.createSource();
  const before = host.lastSeq;
  proto.slabWriteBegin(u32);
  assert.equal(Atomics.load(u32, proto.SLAB_SEQ) & 1, 1, "slabWriteBegin did not leave the seq odd");
  u32[proto.SLAB_FLAGS] = 0;
  u32[proto.SLAB_COUNT] = 1;
  const o = proto.SLAB_HEADER;
  u32[o] = src.handle;
  f32[o + 1] = 2; f32[o + 2] = 0; f32[o + 3] = 0;
  let seen = spyCommits(() => host.handle("frame", {}));
  assert.equal(seen.plain + seen.stamped.length, 0, "a half-written frame was committed");
  assert.equal(host.lastSeq, before, "a half-written frame was taken as applied");
  proto.slabWriteEnd(u32);
  seen = spyCommits(() => host.handle("frame", {}));
  assert.equal(seen.plain + seen.stamped.length, 1, "the whole frame was not committed once");
  assert.equal(host.lastSeq, Atomics.load(u32, proto.SLAB_SEQ));
  assert.equal(host.lastSeq & 1, 0);
  src.destroy();
});

/* Count the two commit calls at the raw layer, the way bindings/python's tests spy on _bwa. */
function spyCommits(fn) {
  const raw = host.raw;
  const real = { commit: raw.commit, commit_stamped: raw.commit_stamped };
  const seen = { plain: 0, stamped: [] };
  raw.commit = (p) => { seen.plain++; return real.commit(p); };
  raw.commit_stamped = (p, t) => { seen.stamped.push(t); return real.commit_stamped(p, t); };
  try { fn(); } finally { raw.commit = real.commit; raw.commit_stamped = real.commit_stamped; }
  return seen;
}

test("a frame message with a time commits with bwa_commit_stamped, and the time is a double", () => {
  const e = host.engine;
  const src = e.createPushSource();
  src.setGain(1.0);
  src.play(0);
  const f64 = new Float64Array(slab);
  /* a clock reading that a float32 cannot hold: 2^24 seconds and a quarter */
  const T = 16777216.25;
  const send = (x, flags, t) => {
    u32[proto.SLAB_FLAGS] = flags;
    u32[proto.SLAB_COUNT] = 1;
    for (let i = 0; i < 6; ++i) f32[proto.SLAB_POSE + i] = 0;
    f32[proto.SLAB_POSE + 6] = 1;
    f64[proto.SLAB_TIME >> 1] = t;
    const o = proto.SLAB_HEADER;
    u32[o] = src.handle;
    f32[o + 1] = x; f32[o + 2] = 0; f32[o + 3] = 0;
    proto.slabWriteEnd(u32);
    host.handle("frame", {});
  };

  let seen = spyCommits(() => send(-3, proto.FLAG_POSE | proto.FLAG_TIME, T));
  assert.deepEqual(seen.stamped, [T], "the frame's time did not reach bwa_commit_stamped intact");
  assert.equal(seen.plain, 0, "a timed frame also made a plain commit");
  energy((c) => src.push(c), 24);
  const right = energy((c) => src.push(c), 24);

  /* the time schedules nothing: an hour ahead still lands at the next block */
  seen = spyCommits(() => send(3, proto.FLAG_POSE | proto.FLAG_TIME, T + 3600));
  assert.deepEqual(seen.stamped, [T + 3600]);
  energy((c) => src.push(c), 24);
  const left = energy((c) => src.push(c), 24);
  assert.ok(right[1] / right[0] > 1.15 && left[1] / left[0] < 0.87,
            `a stamped frame did not move the source: R/L ${(right[1] / right[0]).toFixed(3)} then ${(left[1] / left[0]).toFixed(3)}`);

  /* no FLAG_TIME: the slab's stale time must not be used */
  seen = spyCommits(() => send(-3, proto.FLAG_POSE, T + 7200));
  assert.equal(seen.plain, 1, "a frame with no time did not make a plain commit");
  assert.deepEqual(seen.stamped, [], "a frame with no time flag was stamped with the slab's old time");
  src.destroy();
});

test("the engine layer's commit and frame take an optional time", () => {
  const e = host.engine;
  const src = e.createSource();
  let seen = spyCommits(() => { src.setPosition(1, 0, 0); });
  assert.equal(seen.plain, 1, "an autocommitted write is a plain commit: nothing is stamped for you");
  assert.deepEqual(seen.stamped, []);
  seen = spyCommits(() => { e.commit(2.5); e.commit(); });
  assert.deepEqual(seen.stamped, [2.5]);
  assert.equal(seen.plain, 1);
  seen = spyCommits(() => {
    e.frame(() => {
      e.frame(() => { src.setPosition(2, 0, 0); }, 9.0);       /* the outermost time wins */
      e.commit();                                               /* a bare commit inside takes the frame's */
      src.setPosition(3, 0, 0);
    }, 4.0);
    e.frame(() => { src.setPosition(1, 0, 0); });               /* and it does not outlive the frame */
  });
  assert.deepEqual(seen.stamped, [4.0, 4.0]);
  assert.equal(seen.plain, 1);
  src.destroy();
});

test("the page's frame-time rule: the frame's own time, off, or a clock of the page's", () => {
  const f = proto.frameTimeSeconds;
  assert.equal(f(true, 16500), 16.5, "true = the frame time, ms to seconds");
  assert.ok(Number.isNaN(f(false, 16500)), "false = no time");
  assert.equal(f((ms) => ms / 1000 + 100, 2000), 102, "a function = the page's own clock, in seconds");
  assert.ok(Number.isNaN(f(() => Infinity, 1)), "a clock that is not finite is no time");
  assert.ok(Number.isNaN(f(true, NaN)), "a frame time that is not finite is no time");
});
