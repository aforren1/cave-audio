// GlideTests.cs: SourceBase.glide, the per-source switch behind bwa_source_set_glide.
//
// Off (the default), a position lands on the block after its commit. On, the engine places the
// source along its commits, about one commit interval late. Three things are pinned here:
//
//   1. The struct. glide sits at byte 65 of bwa_source_desc, in what was padding, so the C#
//      mirror must keep its size (84) and keep the reserved words at 68. A bool without
//      [MarshalAs(I1)] there marshals as 4 bytes and moves both.
//   2. The field and the property reach the engine's STORED DESC: TryGetDesc reads
//      bwa_source_get_desc, the record the engine keeps on the control thread. That is neither
//      the component's field nor the voice; only (3) shows the voice got the switch.
//   3. What the switch DOES. This is the one place in the suite that renders. The Engine runs on
//      BWA_SINK_MANUAL (no audio thread) and the test pumps bwa_render_block through its own
//      P/Invoke, because Bwa.cs does not bind that call. A DC push source steps 1 m in one commit:
//      with glide off the block after the commit's block already holds the final gains, and with
//      glide on that takes several blocks. A Glide setter that stored the field and made no call
//      would pass (2) only if TryGetDesc lied, and cannot pass (3).
//
// The render loop is synchronous, inside one Unity frame, so Engine.LateUpdate commits nothing
// in the middle of it and the commit cadence is the test's own (one every third block).
using System;
using System.Collections;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using NUnit.Framework;
using UnityEngine;
using UnityEngine.TestTools;

namespace BwAudio.Tests
{
    public class GlideTests
    {
        // The manual-sink pump. Test-only: the package leaves it unbound on purpose (a game never
        // renders its own blocks), and this suite is the one caller that needs the samples.
        [DllImport("bw_audio", CallingConvention = CallingConvention.Cdecl)]
        static extern IntPtr bwa_render_block(IntPtr e, out uint channels, out uint nframes);

        Engine _eng;
        readonly List<GameObject> _made = new List<GameObject>();
        int _savedFrameRate;

        [OneTimeSetUp]
        public void OneTimeSetUp() => Harness.WriteFixtures();

        [SetUp]
        public void SetUp()
        {
            _savedFrameRate = Application.targetFrameRate;
            Application.targetFrameRate = Harness.TargetFrameRate;
            Assert.IsTrue(Engine.Instance == null, "an earlier test left an Engine behind");
        }

        [TearDown]
        public void TearDown()
        {
            foreach (var go in _made) if (go) UnityEngine.Object.DestroyImmediate(go);
            _made.Clear();
            Harness.DestroyEngine(_eng); _eng = null;
            Application.targetFrameRate = _savedFrameRate;
        }

        GameObject Make(string name) { var go = new GameObject(name); _made.Add(go); return go; }

        void StartEngine(Action<Engine> configure = null)
        {
            _eng = Harness.CreateStartedEngine(configure);
            Assert.IsTrue(_eng.Ready, "engine did not start: " + Bwa.LastError(_eng.Handle));
        }

        // ---- 1. the struct ---------------------------------------------------------------------------

        // bwa_source_preset is pure, so this needs no engine. The offsets are the C struct's: fourteen
        // 4-byte fields (0..55), nine bools (56..64), glide (65), two bytes of padding, reserved[4].
        [Test]
        public void TheDescMirrorKeepsItsSizeAndGlideSitsInTheOldPadding()
        {
            Assert.AreEqual(84, Marshal.SizeOf<BwaSourceDesc>(), "BwaSourceDesc changed size");
            Assert.AreEqual(84u, Bwa.SourcePreset(BwaSourceKind.Default).structSize,
                            "the engine's bwa_source_desc is not 84 bytes: this test's numbers are stale");
            Assert.AreEqual(56, (int)Marshal.OffsetOf<BwaSourceDesc>("doppler"));
            Assert.AreEqual(64, (int)Marshal.OffsetOf<BwaSourceDesc>("pathing"));
            Assert.AreEqual(65, (int)Marshal.OffsetOf<BwaSourceDesc>("glide"), "glide is not where the engine reads it");
            Assert.AreEqual(68, (int)Marshal.OffsetOf<BwaSourceDesc>("r0"), "the reserved words moved");
            foreach (BwaSourceKind kind in Enum.GetValues(typeof(BwaSourceKind)))
                Assert.IsFalse(Bwa.SourcePreset(kind).glide, "glide is on in the " + kind + " preset");
        }

        // ---- 2. the field and the property reach the stored desc -----------------------------------

        [UnityTest]
        public IEnumerator GlideIsOffByDefaultAndTheFieldRidesTheCreate()
        {
            StartEngine();
            var plain = Harness.CreateEmitter(Harness.Long, loop: false); _made.Add(plain.gameObject);
            var go = Make("glider"); go.SetActive(false);
            var glider = go.AddComponent<PushEmitter>();
            glider.glide = true;                                  // a desc field: read at create
            go.SetActive(true);
            yield return Harness.Frames(3);

            Assert.IsFalse(plain.glide, "the component's default is not off");
            Assert.IsTrue(plain.TryGetDesc(out var d), "no live source to read back");
            Assert.IsFalse(d.glide, "a default source glides");
            Assert.IsTrue(glider.TryGetDesc(out d), "no live push source to read back");
            Assert.IsTrue(d.glide, "the glide field set before the create is not in the stored desc");
        }

        [UnityTest]
        public IEnumerator TheGlidePropertyPushesLiveAndAPresetClearsIt()
        {
            StartEngine();
            var em = Harness.CreateEmitter(Harness.Long, loop: false); _made.Add(em.gameObject);
            yield return Harness.Frames(3);

            em.Glide = true;
            Assert.IsTrue(em.glide, "the property did not write the field");
            Assert.IsTrue(em.TryGetDesc(out var d) && d.glide, "Glide = true did not reach the stored desc");
            em.Glide = false;
            Assert.IsTrue(em.TryGetDesc(out d) && !d.glide, "Glide = false did not reach the stored desc");

            em.Glide = true;
            em.ApplyPreset(BwaSourceKind.Default);                // every preset has it off
            Assert.IsFalse(em.glide, "the preset reset did not clear the field");
            Assert.IsTrue(em.TryGetDesc(out d) && !d.glide, "the preset reset did not clear glide in the stored desc");
        }

        // ---- 3. what it does -------------------------------------------------------------------------

        const int StepAt = 180;       // blocks; a multiple of the 3-block commit cadence
        const int Tail = 40;

        enum How { Off, Property, Field }

        // A DC push source on a 3-block commit cadence steps 1 m in one commit. Yields how many blocks
        // after that commit the first block comes that holds the final gains from its first sample to
        // its last. 1 is "it landed on the next block": the block the commit reaches ramps to the new
        // place and the one after it holds. Same probe as the Python suite's
        // _blocks_until_a_step_lands, so the two bindings are held to one number.
        IEnumerator BlocksUntilAStepLands(How how, Action<int> result)
        {
            var head = Make("head");
            head.transform.position = new Vector3(0f, 1.5f, 0f);
            StartEngine(e => { e.sink = BwaSinkType.Manual; e.listener = head.transform; });

            var go = Make("push"); go.SetActive(false);
            go.transform.position = new Vector3(-0.5f, 1.5f, 1f);
            var push = go.AddComponent<PushEmitter>();
            if (how == How.Field) push.glide = true;
            go.SetActive(true);
            yield return Harness.Frames(3);                       // Start mints the voice; LateUpdate commits pose + position
            if (how == How.Property) push.Glide = true;

            IntPtr h = _eng.Handle;
            var dc = new float[Harness.BlockSize];
            for (int i = 0; i < dc.Length; i++) dc[i] = 0.25f;
            var blocks = new List<float[]>();
            for (int b = 0; b < StepAt + Tail; b++)
            {
                if (b > 0 && b % 3 == 0)
                {
                    if (b == StepAt)
                    {
                        go.transform.position = new Vector3(0.5f, 1.5f, 1f);
                        push.SyncTransform();                     // the Engine's own per-frame push
                    }
                    Bwa.bwa_commit(h);
                }
                Assert.AreEqual(dc.Length, push.Push(dc), "the push ring refused a block");
                IntPtr p = bwa_render_block(h, out uint ch, out uint n);
                Assert.AreNotEqual(IntPtr.Zero, p, "bwa_render_block returned nothing: the sink is not manual");
                var blk = new float[ch * n];
                Marshal.Copy(p, blk, 0, blk.Length);
                blocks.Add(blk);
            }

            float[] final = blocks[blocks.Count - 1];
            double sum = 0;
            foreach (float v in final) sum += Math.Abs(v);
            Assert.Greater(sum, 1.0, "the source is silent");
            Assert.IsFalse(Same(blocks[StepAt - 1], final), "the step moved nothing");
            int landed = -1;
            for (int b = StepAt; b < blocks.Count && landed < 0; b++)
                if (Same(blocks[b], final)) landed = b - StepAt;
            result(landed);

            UnityEngine.Object.DestroyImmediate(go);
            UnityEngine.Object.DestroyImmediate(head);
            Harness.DestroyEngine(_eng); _eng = null;
            yield return null;
        }

        static bool Same(float[] a, float[] b)
        {
            if (a.Length != b.Length) return false;
            for (int i = 0; i < a.Length; i++) if (Math.Abs(a[i] - b[i]) > 1e-6f) return false;
            return true;
        }

        [UnityTest]
        public IEnumerator AStepLandsOnTheNextBlockUnlessTheSourceGlides()
        {
            int off = -2, prop = -2, field = -2;
            yield return BlocksUntilAStepLands(How.Off, v => off = v);
            Assert.AreEqual(1, off, "with glide off a committed step must land on the next block");

            // 1 m in one 16 ms commit is 62 m/s, under the 100 m/s jump line: it glides for about one
            // placement delay (21 ms of interval plus 2 ms here: 5 blocks).
            yield return BlocksUntilAStepLands(How.Property, v => prop = v);
            Harness.Note("glide on: the step landed " + prop + " blocks after its commit");
            Assert.IsTrue(prop >= 3 && prop <= 12, "a glide source landed a 1 m step " + prop +
                          " blocks after its commit: Glide = true did not reach the audio thread");

            yield return BlocksUntilAStepLands(How.Field, v => field = v);
            Assert.AreEqual(prop, field, "the glide field at create and the Glide property disagree");
        }
    }
}
