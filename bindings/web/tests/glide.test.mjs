/*
 * glide.test.mjs - the per-source glide switch, heard on the bus.
 *
 * Off (the default), a position lands on the block after its commit. On, the engine places the
 * source along its commits, about one commit interval late. A setter that stored a flag and made
 * no call would pass any read-back this binding could offer (JS lays out no structs, so there is
 * no `get_desc` to read), so the pin is what the switch DOES: a DC push source on a 3-block
 * commit cadence steps 1 m in one commit, and the test counts the blocks until the bus holds the
 * final gains from a block's first sample to its last. It is the Python suite's
 * `_blocks_until_a_step_lands`, so the bindings are held to one number.
 *
 * Both ways in are driven: the page-side `ClientSource.setGlide` (client.js, an `invoke` message)
 * and the control-side `Source.setGlide` (engine.js). The "main" topology with a module handed in
 * needs no Worker and no AudioContext, so node can run it, and its calls land synchronously.
 *
 * DC is right HERE, against helper.mjs's rule: that rule is about laterality on the headphone
 * decode. This reads gain MOTION on the speaker bus (profile CAVE), where a constant input makes
 * a settled block a constant.
 */
import { test, before } from "node:test";
import assert from "node:assert/strict";
import { haveModule, loadModule, loadSrc } from "./helper.mjs";

if (!haveModule) {
  console.log("bw_audio.mjs not built; run tools/wasm/build-web.sh");
  process.exit(77);
}

const SINK_MANUAL = 3;
const PROFILE_CAVE = 0;
const STEP_AT = 180;          /* blocks; a multiple of the 3-block commit cadence */
const TAIL = 40;

let M, BwaEngine;

before(async () => {
  M = await loadModule();
  ({ BwaEngine } = await loadSrc("client.js"));
});

function same(a, b) {
  if (a.length !== b.length) return false;
  for (let i = 0; i < a.length; ++i) if (Math.abs(a[i] - b[i]) > 1e-6) return false;
  return true;
}

/**
 * @param {"off"|"page"|"control"|"on-off"} how which setter turns glide on, if any
 * @returns {Promise<number>} blocks from the step's commit to the first settled block. 1 is "it
 *   landed on the next block": the block the commit reaches ramps there and the one after holds.
 */
async function blocksUntilAStepLands(how) {
  /* An engine per run, on the one module. The placement delay is learned from the commit
   * cadence of the last 4 s, so a second run on a used engine starts from the first run's
   * seam (a 10-block gap between two 3-block cadences read 10 blocks here, not 4). */
  const engine = await BwaEngine.create({
    topology: "main", module: M, profile: PROFILE_CAVE, sink: SINK_MANUAL, blockSize: 256,
    maxSources: 8,
  });
  try {
    return await stepOn(engine, how);
  } finally {
    await engine.destroy();
  }
}

async function stepOn(engine, how) {
  const host = engine._host;
  const dc = new Float32Array(engine.info.blockSize).fill(0.25);
  engine.listener.setPose(0, 1.5, 0, 0, 0, 0, 1);
  const src = await engine.createPushSource();
  if (how === "page") await src.setGlide(true);
  if (how === "control") host.handles.get(src.handle).setGlide(true);
  if (how === "on-off") { await src.setGlide(true); await src.setGlide(false); }
  src.setPosition(-0.5, 1.5, 1.0);
  engine.pushFrame();
  await engine.start();
  const blocks = [];
  for (let b = 0; b < STEP_AT + TAIL; ++b) {
    if (b && b % 3 === 0) {
      if (b === STEP_AT) {
        src.setPosition(0.5, 1.5, 1.0);
        engine.pushFrame();                       /* the slab frame: one position, one commit */
      } else {
        /* pushFrame sends nothing when nothing moved, and glide reads the commit CADENCE, so the
         * frames between are plain commits, as a page that moves something else would make. */
        await engine.invoke("commit");
      }
    }
    assert.equal(await src.push(dc), dc.length, "the push ring refused a block");
    const r = await engine.renderBlock();
    assert.ok(r, "the manual sink returned no block");
    blocks.push(r.data);
  }

  const final = blocks[blocks.length - 1];
  let level = 0;
  for (const v of final) level += Math.abs(v);
  assert.ok(level > 1, "the source is silent");
  assert.ok(!same(blocks[STEP_AT - 1], final), "the step moved nothing");
  for (let b = STEP_AT; b < blocks.length; ++b) if (same(blocks[b], final)) return b - STEP_AT;
  return -1;
}

test("glide is off by default: a committed step lands on the next block", async () => {
  assert.equal(await blocksUntilAStepLands("off"), 1);
});

test("ClientSource.setGlide(true) makes the step a path, and Source.setGlide agrees", async () => {
  /* 1 m in one 16 ms commit is 62 m/s, under the 100 m/s jump line: it glides for about one
   * placement delay (21 ms of interval plus 2 ms here: 4 or 5 blocks). */
  const page = await blocksUntilAStepLands("page");
  assert.ok(page >= 3 && page <= 12,
            `a glide source landed a 1 m step ${page} blocks after its commit: setGlide did not reach the audio thread`);
  const control = await blocksUntilAStepLands("control");
  assert.equal(control, page, "engine.js's Source.setGlide and client.js's disagree");
});

test("setGlide(false) puts a glide source back on its commits", async () => {
  assert.equal(await blocksUntilAStepLands("on-off"), 1);
});
