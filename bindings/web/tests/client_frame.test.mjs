/*
 * client_frame.test.mjs - the page-side client's pushFrame, and the time it puts on the slab.
 *
 * render.test.mjs writes the slab by hand, so it pins the control side only. This file drives
 * client.js itself, through the "main" topology with a module handed in, which needs no Worker,
 * no Window and no AudioContext, so node can run it. What it pins is the rule a page relies on
 * without reading it: a frame's commit carries NO time unless `frameTime` was turned on.
 *
 * The spy sits on the raw layer, so "plain" here means bwa_commit was the C call made and
 * "stamped" means bwa_commit_stamped was.
 */
import { test, before, after } from "node:test";
import assert from "node:assert/strict";
import { haveModule, loadModule, loadSrc } from "./helper.mjs";

if (!haveModule) {
  console.log("bw_audio.mjs not built; run tools/wasm/build-web.sh");
  process.exit(77);
}

const SINK_MANUAL = 3;
const PROFILE_BINAURAL = 1;

let engine, seen;

before(async () => {
  const M = await loadModule();
  const { BwaEngine } = await loadSrc("client.js");
  engine = await BwaEngine.create({
    topology: "main", module: M, profile: PROFILE_BINAURAL, sink: SINK_MANUAL, blockSize: 256,
    maxSources: 8,
  });
  await engine.start();
  const raw = engine._host.raw;
  const real = { commit: raw.commit, commit_stamped: raw.commit_stamped };
  seen = { plain: 0, stamped: [] };
  raw.commit = (p) => { seen.plain++; return real.commit(p); };
  raw.commit_stamped = (p, t) => { seen.stamped.push(t); return real.commit_stamped(p, t); };
});

after(async () => { try { await engine.destroy(); } catch { /* already gone */ } });

function frame(x, ...args) {
  seen.plain = 0; seen.stamped.length = 0;
  engine.listener.setPose(x, 0, 0, 0, 0, 0, 1);
  engine.pushFrame(...args);
  return { plain: seen.plain, stamped: [...seen.stamped] };
}

test("by default pushFrame makes the plain commit, with a frame time handed in or not", () => {
  assert.equal(engine.frameTime, false, "the frame time is OFF by default");
  assert.deepEqual(frame(1, 86400000.5), { plain: 1, stamped: [] });
  assert.deepEqual(frame(1.5), { plain: 1, stamped: [] });
});

test("frameTime = true stamps the commit with the frame time it was given", () => {
  engine.frameTime = true;
  try {
    /* a requestAnimationFrame timestamp is milliseconds; the engine takes seconds */
    assert.deepEqual(frame(2, 86400000.5), { plain: 0, stamped: [86400.0005] });
  } finally { engine.frameTime = false; }
});

test("frameTime = true and no argument stamps with the page's clock", () => {
  engine.frameTime = true;
  try {
    const t0 = performance.now() / 1000;
    const r = frame(3);
    const t1 = performance.now() / 1000;
    assert.equal(r.plain, 0);
    assert.equal(r.stamped.length, 1);
    assert.ok(r.stamped[0] >= t0 && r.stamped[0] <= t1, `${r.stamped[0]} is outside [${t0}, ${t1}]`);
  } finally { engine.frameTime = false; }
});

test("frameTime as a function is an opt-in by itself, and a bad reading is no stamp", () => {
  try {
    engine.frameTime = (ms) => ms / 1000 + 500;
    assert.deepEqual(frame(4, 2000), { plain: 0, stamped: [502] });
    engine.frameTime = () => NaN;
    assert.deepEqual(frame(5, 2000), { plain: 1, stamped: [] });
  } finally { engine.frameTime = false; }
  assert.deepEqual(frame(6, 2000), { plain: 1, stamped: [] }, "off again: the plain commit");
});

test("a frame with nothing staged sends nothing, time or no time", () => {
  seen.plain = 0; seen.stamped.length = 0;
  engine.pushFrame(3000);
  assert.deepEqual({ plain: seen.plain, stamped: [...seen.stamped] }, { plain: 0, stamped: [] });
});

/* A frame is a DELTA, so a frame the control side never applies must not lose what it carried.
 * The skipped frame here is the Worker being a frame behind: the page writes frame N+1 over
 * frame N before N was read. The source moves ONCE; nothing would ever send it again. */
test("a source moved once in a frame the control side skipped still arrives", async () => {
  const proto = await loadSrc("protocol.js");
  const host = engine._host;
  const src = await engine.createSource();
  const other = await engine.createSource();
  const raw = host.raw;
  const realPos = raw.source_set_pos;
  const got = [];
  raw.source_set_pos = (p, h, x, y, z) => { got.push([h, x, y, z]); return realPos(p, h, x, y, z); };
  const realPose = raw.set_listener_pose;
  const poses = [];
  raw.set_listener_pose = (p, ...a) => { poses.push(a[0]); return realPose(p, ...a); };
  const realApply = host.applyFrame;
  try {
    src.setPosition(3, 4, 5);
    engine.listener.setPose(9, 0, 0, 0, 0, 0, 1);
    host.applyFrame = () => {};                      /* the control side misses this frame */
    engine.pushFrame(1000);
    host.applyFrame = realApply;
    assert.equal(got.length, 0, "the skipped frame was applied after all");
    seen.plain = 0; seen.stamped.length = 0;
    other.setPosition(1, 1, 1);                      /* the next frame: only `other` moved */
    engine.pushFrame(1016);
    assert.deepEqual(got.find((g) => g[0] === src.handle), [src.handle, 3, 4, 5],
                     "the move made in the skipped frame never reached the engine");
    assert.ok(got.some((g) => g[0] === other.handle));
    assert.deepEqual(poses, [9], "the pose staged in the skipped frame never reached the engine");
    /* and once acknowledged it is a delta again: the next frame does not resend it */
    got.length = 0;
    other.setPosition(2, 2, 2);
    engine.pushFrame(1032);
    assert.deepEqual(got.map((g) => g[0]), [other.handle], "an acknowledged entry was sent again");
    /* nothing staged and everything acknowledged: no frame at all */
    seen.plain = 0; seen.stamped.length = 0;
    engine.pushFrame(1048);
    assert.equal(seen.plain + seen.stamped.length, 0);
    assert.equal(Atomics.load(engine._u32, proto.SLAB_ACK), Atomics.load(engine._u32, proto.SLAB_SEQ));
  } finally {
    host.applyFrame = realApply;
    raw.source_set_pos = realPos;
    raw.set_listener_pose = realPose;
  }
});

test("the two halves name their frame protocol, and a half from another build is refused", async () => {
  const proto = await loadSrc("protocol.js");
  assert.equal(engine.info.protocol, proto.PROTOCOL_VERSION);
  /* what a worker.js from before the version existed answers INIT with: no protocol at all */
  assert.throws(() => proto.checkProtocol(undefined, "the control side"), /frame protocol 1 /);
  assert.throws(() => proto.checkProtocol(proto.PROTOCOL_VERSION + 1, "the control side"), /different builds/);
  proto.checkProtocol(proto.PROTOCOL_VERSION, "the control side");
});
