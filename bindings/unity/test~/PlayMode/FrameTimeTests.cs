// FrameTimeTests.cs: the time each frame's commit carries. By DEFAULT it carries none: the commit is
// a plain bwa_commit. Engine.stampFrameTime opts in to Unity's UNSCALED frame time
// (bwa_commit_stamped), so a Doppler source's pitch does not follow where in the frame LateUpdate
// happened to run. A static Engine.FrameTimeProvider is an opt-in by itself: its time is used
// whatever the switch says.
//
// What is observable from here is Engine.LastFrameTime, the value the commit was made with (NaN =
// none, and the Engine then calls bwa_commit). That pins the default and the binding's choice of
// clock. What the native engine does with a time is the C suite's (test_commit_stamped); this
// suite's null sink gives no rendered audio to measure.
//
// WHAT THIS DOES NOT COVER: which of the two native calls was made. LastFrameTime is the Engine's
// own record, written on the line above the P/Invoke, so an Engine that computed the time and then
// called plain bwa_commit would pass every test here. Nothing public tells the two commits apart
// without rendered audio (only a Doppler source's pitch hears the time), and no call was added to
// the ABI or the Engine for a test's sake. The call site is one line: Engine.LateUpdate.
using System;
using System.Collections;
using NUnit.Framework;
using UnityEngine;
using UnityEngine.TestTools;

namespace BwAudio.Tests
{
    /// <summary>Reads the frame clocks in the same frame the Engine does. The Engine's LateUpdate
    /// order is -100, so order 100 runs after it and sees that frame's commit.</summary>
    [DefaultExecutionOrder(100)]
    public sealed class FrameTimeProbe : MonoBehaviour
    {
        public Engine engine;
        public int frames;
        public double carried, unscaled, scaled;
        void LateUpdate()
        {
            if (!engine || !engine.Ready) return;
            carried = engine.LastFrameTime;
            unscaled = Time.unscaledTimeAsDouble;
            scaled = Time.timeAsDouble;
            frames++;
        }
    }

    public class FrameTimeTests
    {
        Engine _eng;
        FrameTimeProbe _probe;
        int _savedFrameRate;
        float _savedTimeScale;

        [SetUp]
        public void SetUp()
        {
            _savedFrameRate = Application.targetFrameRate;
            _savedTimeScale = Time.timeScale;
            Application.targetFrameRate = Harness.TargetFrameRate;
        }

        [TearDown]
        public void TearDown()
        {
            Engine.FrameTimeProvider = null;
            Time.timeScale = _savedTimeScale;
            if (_probe) UnityEngine.Object.DestroyImmediate(_probe.gameObject);
            Harness.DestroyEngine(_eng); _eng = null;
            Application.targetFrameRate = _savedFrameRate;
        }

        IEnumerator BringUp()
        {
            _eng = Harness.CreateEngine();
            yield return Harness.Started(_eng);
            Assert.IsTrue(_eng.Ready, "the engine did not start");
            _probe = new GameObject("bwa_test_frame_time_probe").AddComponent<FrameTimeProbe>();
            _probe.engine = _eng;
            yield return Harness.Frames(3);
            Assert.Greater(_probe.frames, 0, "the probe never ran after the Engine");
        }

        [UnityTest]
        public IEnumerator ByDefaultTheCommitCarriesNoTime()
        {
            yield return BringUp();
            Assert.IsFalse(_eng.stampFrameTime, "stampFrameTime must default to off");
            Assert.IsNull(Engine.FrameTimeProvider, "no provider is set by default");
            Assert.IsTrue(double.IsNaN(_probe.carried), "with nothing set the commit must carry no time");
            yield return Harness.Frames(5);
            Assert.IsTrue(double.IsNaN(_probe.carried), "with nothing set the commit must carry no time, on every frame");
            Assert.IsTrue(_eng.Ready, "a commit with no time must still be a commit");
        }

        [UnityTest]
        public IEnumerator OptedInTheCommitCarriesUnityUnscaledFrameTime()
        {
            yield return BringUp();
            _eng.stampFrameTime = true;                 // read every frame
            yield return Harness.Frames(2);
            Assert.AreEqual(_probe.unscaled, _probe.carried,
                            "the commit did not carry Time.unscaledTimeAsDouble for its frame");

            // Half speed. The scaled clock now runs at half the unscaled one's rate, so over ten
            // frames the two part by several frames' worth, and the commit must follow the unscaled.
            Time.timeScale = 0.5f;
            yield return Harness.Frames(2);
            double c0 = _probe.carried, u0 = _probe.unscaled, s0 = _probe.scaled;
            yield return Harness.Frames(10);
            double dc = _probe.carried - c0, du = _probe.unscaled - u0, ds = _probe.scaled - s0;
            Assert.Greater(du, 0.05, "ten frames at 30 Hz did not advance the unscaled clock");
            Assert.Less(ds, 0.75 * du, "Time.timeScale did not slow the scaled clock, so this test tells nothing");
            Assert.AreEqual(du, dc, 1e-9, "under Time.timeScale 0.5 the commit's time left the unscaled clock");

            _eng.stampFrameTime = false;
            yield return Harness.Frames(2);
            Assert.IsTrue(double.IsNaN(_probe.carried), "turning stampFrameTime off should stop the time on the next frame");
        }

        // The rule all four bindings share: setting a provider IS the opt-in. The switch stays off
        // for the first half of this test and the provider's time must reach the commit anyway.
        [UnityTest]
        public IEnumerator AProviderIsAnOptInByItselfAndNaNTurnsItOff()
        {
            yield return BringUp();
            Assert.IsFalse(_eng.stampFrameTime, "this test needs the switch off");
            int asked = 0;
            Engine.FrameTimeProvider = () => { asked++; return 1234.5; };
            int f0 = _probe.frames;
            yield return Harness.Frames(3);
            Assert.AreEqual(1234.5, _probe.carried, "the provider's time did not reach the commit");
            Assert.AreEqual(_probe.frames - f0, asked, "the provider is asked once per frame");

            Engine.FrameTimeProvider = () => double.NaN;
            yield return Harness.Frames(2);
            Assert.IsTrue(double.IsNaN(_probe.carried), "NaN should commit with no time");
            Assert.IsTrue(_eng.Ready, "a commit with no time must still be a commit");

            // A provider that throws: logged once, read as no time, and the frame still commits.
            LogAssert.Expect(LogType.Exception, new System.Text.RegularExpressions.Regex("frame time provider broke"));
            Engine.FrameTimeProvider = () => throw new InvalidOperationException("frame time provider broke");
            yield return Harness.Frames(3);
            Assert.IsTrue(double.IsNaN(_probe.carried), "a throwing provider should read as no time");

            Engine.FrameTimeProvider = null;
            yield return Harness.Frames(2);
            Assert.IsTrue(double.IsNaN(_probe.carried), "clearing the provider with the switch off should give no time back");

            // With the switch on, the provider still wins, and clearing it gives Unity's clock.
            _eng.stampFrameTime = true;
            Engine.FrameTimeProvider = () => 77.25;
            yield return Harness.Frames(2);
            Assert.AreEqual(77.25, _probe.carried, "a provider must win over the built-in clock");
            Engine.FrameTimeProvider = null;
            yield return Harness.Frames(2);
            Assert.AreEqual(_probe.unscaled, _probe.carried, "clearing the provider with the switch on should give Unity's clock");
        }

        // The log is once per PROVIDER, not once per Engine. Each Expect below takes exactly one
        // line: a provider that logged every frame fails as an unexpected exception, and a second
        // provider that inherited the first one's silence leaves its Expect unmet.
        [UnityTest]
        public IEnumerator ANewProviderThatThrowsIsLoggedAgain()
        {
            yield return BringUp();
            LogAssert.Expect(LogType.Exception, new System.Text.RegularExpressions.Regex("first provider broke"));
            Engine.FrameTimeProvider = () => throw new InvalidOperationException("first provider broke");
            yield return Harness.Frames(3);
            Assert.IsTrue(double.IsNaN(_probe.carried), "a throwing provider should read as no time");

            LogAssert.Expect(LogType.Exception, new System.Text.RegularExpressions.Regex("second provider broke"));
            Engine.FrameTimeProvider = () => throw new InvalidOperationException("second provider broke");
            yield return Harness.Frames(3);

            // The same delegate assigned again is an assignment too (what Godot's setter does).
            Func<double> again = () => throw new InvalidOperationException("third provider broke");
            LogAssert.Expect(LogType.Exception, new System.Text.RegularExpressions.Regex("third provider broke"));
            Engine.FrameTimeProvider = again;
            yield return Harness.Frames(3);
            LogAssert.Expect(LogType.Exception, new System.Text.RegularExpressions.Regex("third provider broke"));
            Engine.FrameTimeProvider = again;
            yield return Harness.Frames(3);
            Assert.IsTrue(_eng.Ready, "a commit with no time must still be a commit");
        }
    }
}
