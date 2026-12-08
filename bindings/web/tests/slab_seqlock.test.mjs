/*
 * slab_seqlock.test.mjs - the frame slab under a page that writes while the control side reads.
 *
 * In the "worker" topology the page writes frame N+1 into the slab while the Worker may still be
 * reading frame N, so the read is a seqlock (protocol.js, SEQ IS A SEQLOCK). render.test.mjs pins
 * the two deterministic halves on one thread: an odd seq is not applied, a repeated one is
 * skipped. This file is the half one thread cannot show: a real second thread writes frames as
 * fast as it can, every field of frame k derived from k, and every frame `slabRead` hands back
 * must be ONE frame.
 *
 * It needs no wasm module, only protocol.js.
 *
 * WHAT THIS CANNOT PROMISE. A torn read needs the two threads to really overlap, which is up to
 * the machine. So the test also reads the slab the old way (the seq once, then the fields in
 * place) and counts the torn frames THAT sees. When it sees none, the seqlock assertion could not
 * have failed in this run, and the test says so instead of implying it checked.
 */
import { test } from "node:test";
import assert from "node:assert/strict";
import { Worker } from "node:worker_threads";
import { pathToFileURL } from "node:url";
import { resolve } from "node:path";
import { SRC, loadSrc } from "./helper.mjs";

const MAX_SOURCES = 64;

/* The writer: frame k has flags = 3, count = MAX_SOURCES, pose = k seven times, time = k + 0.5,
 * and every entry (k, k, k, k). k stays under 2^24 so a float32 holds it. */
const WRITER = `
const { workerData } = require("node:worker_threads");
(async () => {
  const p = await import(workerData.proto);
  const u32 = new Uint32Array(workerData.slab), f32 = new Float32Array(workerData.slab), f64 = new Float64Array(workerData.slab);
  const stop = new Int32Array(workerData.stop);
  let k = 0;
  while (!Atomics.load(stop, 0)) {
    k = (k % 16000000) + 1;
    p.slabWriteBegin(u32);
    for (let i = 0; i < 7; ++i) f32[p.SLAB_POSE + i] = k;
    for (let n = 0; n < workerData.max; ++n) {
      const o = p.SLAB_HEADER + n * p.SLAB_STRIDE;
      u32[o] = k; f32[o + 1] = k; f32[o + 2] = k; f32[o + 3] = k;
    }
    f64[p.SLAB_TIME >> 1] = k + 0.5;
    u32[p.SLAB_FLAGS] = 3;
    u32[p.SLAB_COUNT] = workerData.max;
    p.slabWriteEnd(u32);
    Atomics.add(stop, 1, 1);
    /* a page does not write back to back: leave the frame whole for about as long as it took to
     * write, so the reader's count has a margin and does not hang on how two threads interleave */
    for (let j = 0; j < 300; ++j) Atomics.load(stop, 0);
  }
})();
`;

/* 0 when the views hold one whole frame, else 1 */
function torn(p, u32, f32, f64) {
  const k = u32[p.SLAB_HEADER];
  if (u32[p.SLAB_FLAGS] !== 3 || u32[p.SLAB_COUNT] !== MAX_SOURCES) return 1;
  if (f64[p.SLAB_TIME >> 1] !== k + 0.5) return 1;
  for (let i = 0; i < 7; ++i) if (f32[p.SLAB_POSE + i] !== k) return 1;
  for (let n = 0; n < MAX_SOURCES; ++n) {
    const o = p.SLAB_HEADER + n * p.SLAB_STRIDE;
    if (u32[o] !== k || f32[o + 1] !== k || f32[o + 2] !== k || f32[o + 3] !== k) return 1;
  }
  return 0;
}

test("every frame slabRead returns is one whole frame, while another thread writes", async (t) => {
  const p = await loadSrc("protocol.js");
  const slab = new SharedArrayBuffer(p.slabBytes(MAX_SOURCES));
  const stopBuf = new SharedArrayBuffer(8);
  const stop = new Int32Array(stopBuf);
  const u32 = new Uint32Array(slab), f32 = new Float32Array(slab), f64 = new Float64Array(slab);
  const snapBuf = new ArrayBuffer(slab.byteLength);
  const snap = new Uint32Array(snapBuf), snapF32 = new Float32Array(snapBuf), snapF64 = new Float64Array(snapBuf);

  const w = new Worker(WRITER, {
    eval: true,
    workerData: { slab, stop: stopBuf, max: MAX_SOURCES, proto: pathToFileURL(resolve(SRC, "protocol.js")).href },
  });
  const failed = new Promise((_, reject) => w.once("error", reject));
  try {
    /* wait for the writer to be up */
    const t0 = Date.now();
    while (Atomics.load(stop, 1) < 10) {
      if (Date.now() - t0 > 20000) assert.fail("the writer thread did not start");
      await Promise.race([new Promise((r) => setTimeout(r, 5)), failed]);
    }

    let whole = 0, bad = 0, none = 0, naiveTorn = 0, naive = 0, last;
    const until = Date.now() + 3000;
    while (Date.now() < until) {
      for (let i = 0; i < 2000; ++i) {
        const seq = p.slabRead(u32, snap, last);
        if (seq < 0) { none++; } else {
          last = seq;
          whole++;
          bad += torn(p, snap, snapF32, snapF64);
          if (seq & 1) bad++;
        }
        /* the read this replaced: the seq once, then the fields where they lie */
        Atomics.load(u32, p.SLAB_SEQ);
        naive++;
        naiveTorn += torn(p, u32, f32, f64);
      }
      await new Promise((r) => setImmediate(r));
    }
    const writes = Atomics.load(stop, 1);
    t.diagnostic(`${writes} frames written; slabRead: ${whole} whole frames, ${none} times nothing new or mid-write, ${bad} torn; ` +
                 `reading in place: ${naiveTorn} torn of ${naive}`);
    assert.ok(whole > 100, `slabRead returned only ${whole} frames in 3 s: the reader starved`);
    assert.equal(bad, 0, "slabRead returned a frame that mixes two writes");
    if (naiveTorn === 0) {
      t.diagnostic("NOT EXERCISED: reading in place saw no torn frame either, so the threads never overlapped " +
                   "on this machine and the check above could not have failed");
    }
  } finally {
    Atomics.store(stop, 0, 1);
    await w.terminate();
  }
});

test("slabRead gives up after a bounded number of tries and copies no more than the snapshot holds", async () => {
  const p = await loadSrc("protocol.js");
  const slab = new SharedArrayBuffer(p.slabBytes(4));
  const u32 = new Uint32Array(slab);
  const snap = new Uint32Array(slab.byteLength / 4);
  p.slabWriteBegin(u32);                                   /* a writer that never finishes */
  assert.equal(p.slabRead(u32, snap, undefined), -1);
  p.slabWriteEnd(u32);
  u32[p.SLAB_COUNT] = 1000000;                             /* a count from a torn read, or a hostile page */
  const seq = p.slabRead(u32, snap, undefined);
  assert.equal(seq, 2);
  assert.equal(snap[p.SLAB_COUNT], 4, "the count was not bounded to the entries the slab has");
  assert.equal(p.slabRead(u32, snap, seq), -1, "a seq already applied was returned again");
});
