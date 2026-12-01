// Emitter.cs — a positional sound source. Attach to any GameObject; its transform drives the
// source position (and orientation, for directional sources) every frame via Engine's centralized
// push. Audio files live under StreamingAssets and are decoded by the engine (not Unity's AudioClip).
// The source-generic surface (lifecycle, gain/spread/occlusion/... knobs) lives on SourceBase —
// this class adds the clip/playback half: Play and its scheduled/looping/queued variants, pitch,
// seek, the play region, and the onFinished/onLoop events.
using System;
using UnityEngine;
using UnityEngine.Events;

namespace BwAudio
{
    public sealed class Emitter : SourceBase
    {
        [Header("Clip (under StreamingAssets)")]
        [Tooltip("A path relative to Assets/StreamingAssets, or an absolute path (a clip your code wrote " +
                 "to Application.temporaryCachePath). Empty plays nothing.")]
        [Clip] public string clip = "";
        public bool loop = true;
        [Tooltip("Play the clip when the component starts, and again on every re-enable. The first play " +
                 "waits for Start, so fields set right after AddComponent apply. A Play call before " +
                 "then takes its place.")]
        public bool playOnEnable = true;
        [Tooltip("Decode the clip on the engine's loader thread instead of blocking this one. Play() " +
                 "returns immediately and the source stays SILENT until the data lands, then starts from " +
                 "the top with nothing skipped. For content that appears MID-SESSION (a streamed-in level, " +
                 "a downloaded line). Leave OFF for the CAVE's normal path, which is load-time and " +
                 "synchronous. Queue and PlayOneShot cannot be held, so they refuse a clip that is still " +
                 "decoding and say so.")]
        public bool loadAsync = false;
        [Tooltip("Playback rate (1 = native). In-memory clips only — streamed clips ignore it.")]
        [Range(0.25f, 4f)] public float pitch = 1f;

        [Header("Events")]
        [Tooltip("Fires when the source stops producing audio: a non-looping clip finished, or an explicit " +
                 "stop (Stop, StopAt, FadeOut, Engine.StopGroup/StopAll) landed. Once per play.")]
        public UnityEvent onFinished = new UnityEvent();
        [Tooltip("Fires each time a LOOPING clip wraps back to its loop start. A looping voice never " +
                 "finishes on its own, so onFinished reports it only once you stop it — this is the " +
                 "event to pace experimental trials or cue visuals from. One call per wrap, so a loop " +
                 "shorter than a frame fires several times in one frame.")]
        public UnityEvent onLoop = new UnityEvent();

        // onFinished has ONE feed: the engine's ended event, which Engine drains with bwa_poll_ended
        // and routes here. The engine posts it for both ways a voice goes quiet - running out (a
        // non-loop clip, a drained queue or push feed) and an explicit stop landing - once per play,
        // so it cannot miss a clip shorter than a frame and cannot report one end twice. Do not add an
        // IsPlaying edge for stops on top of it: the event already covers them, and a second feed
        // needs a latch to keep one end from firing twice. A voice STEAL reports through the same
        // event once the stolen voice's fade lands.
        uint _pending;        // an async handle bound to this source but not yet decoded (0 = none)

        // ---- SourceBase hooks ------------------------------------------------------------------------

        protected override uint CreateSource(IntPtr eng) => Bwa.bwa_source_create(eng);

        // A recycled component never inherits a stale async watch.
        protected override void ResetPlaybackState() { _pending = 0; }

        // Pitch is a desc field, so the create-time bulk push carries it (SourceBase.TryInit) — there is
        // nothing left for this hook to do. The Pitch property is still the live, incremental path.
        protected override void WriteDesc(ref BwaSourceDesc d) { base.WriteDesc(ref d); d.pitch = pitch; }
        protected override void ReadDesc(in BwaSourceDesc d)   { base.ReadDesc(in d);    pitch = d.pitch; }

        protected override void OnSourceReady()
        {
            if (!playOnEnable) return;
            bool paused = _paused;           // Paused set before the voice existed: start paused
            Play();
            if (paused) Paused = true;
        }

        internal override void FrameSync() => Push();

        /// <summary>Called once per frame by Engine (before the listener + commit).</summary>
        public void Push()
        {
            if (!Live) return;
            SyncTransform();

            // While an async load is in flight the source is bound and silent, which looks exactly like
            // a decode that FAILED — a failure never becomes ready. Engine.WatchPendingLoad polls it
            // until it resolves one way or the other and returns 0 once it has, so the watch stops.
            _pending = Engine.WatchPendingLoad(_pending, this, "source");
        }

        /// <summary>The engine reported this source's voice as ENDED (Engine drained it from
        /// bwa_poll_ended after the commit), whether it ran out or a stop landed.</summary>
        internal override void NotifyEnded() => onFinished.Invoke();

        /// <summary>The engine reported this source's voice as having WRAPPED at a loop point (Engine
        /// drained it from bwa_poll_looped after the commit). Called once per wrap.</summary>
        internal override void NotifyLooped() => onLoop.Invoke();

        // The clip handle for a play: async when opted in, which returns immediately and lets the engine
        // hold the play until the data lands. `held` is true when the handle is not playable YET, which
        // is fine for the play calls (they are held) and refused by Queue/PlayOneShot (they are not).
        uint Resolve(string clipOverride, out bool held)
        {
            held = false;
            var engine = Engine.Instance;
            if (!engine) return 0;
            string c = clipOverride ?? clip;
            if (!loadAsync) return engine.Load(c);
            uint snd = engine.AcquireAsync(c);
            if (snd != 0) held = !engine.IsSoundReady(snd, out _);
            return snd;
        }

        // ---- the clip/playback surface ---------------------------------------------------------------

        /// <summary>Play `clip` (or an override), loading it on demand — AudioSource.Play equivalent.
        /// With `loadAsync` on this returns immediately and the sound starts, from its first frame, on the
        /// block its data lands.</summary>
        public void Play(string clipOverride = null)
        {
            if (!Live) { DeferToEngineStart(() => Play(clipOverride), true); return; }
            ReplaceAutoPlay();
            uint snd = Resolve(clipOverride, out bool held);
            if (snd == 0) return;
            Bwa.bwa_source_play(Eng, _src, snd, loop);
            _paused = false;                                  // play restarts un-paused
            _pending = held ? snd : 0;      // a READY play supersedes a still-pending earlier one
        }

        /// <summary>Sample-accurate scheduled play — AudioSource.PlayScheduled equivalent, on the
        /// engine's dsp clock instead of AudioSettings.dspTime: output begins exactly when
        /// Engine.DspTimeFrames reaches `startSample`. Schedule with margin (at least a block; e.g.
        /// <c>PlayAt(engine.DspTimeFrames + engine.sampleRate / 2)</c> starts half a second out); a start
        /// already in the past plays immediately. Keep the startSample you passed —
        /// <c>DspTimeFrames - startSample</c> is the sync clock for driving visuals (or poll PlayheadFrames).
        /// <para>With `loadAsync` on, the schedule is only as good as the decode: a start time that
        /// arrives before the data does plays as soon as the data lands, not at `startSample`.</para></summary>
        public void PlayAt(ulong startSample, string clipOverride = null)
        {
            if (!Live) { DeferToEngineStart(() => PlayAt(startSample, clipOverride), true); return; }
            ReplaceAutoPlay();
            uint snd = Resolve(clipOverride, out bool held);
            if (snd == 0) return;
            Bwa.bwa_source_play_at(Eng, _src, snd, loop, startSample);
            _paused = false;
            _pending = held ? snd : 0;      // a READY play supersedes a still-pending earlier one
        }

        /// <summary>Scheduled play against a HOST time instead of a dsp sample: the sound is HEARD when
        /// the video frame whose buffer swap happens at <paramref name="swapHostTimeNs"/> is SEEN.
        /// Nanoseconds on <see cref="Engine.HostTimeNs"/>'s clock. The Engine converts it
        /// (<see cref="Engine.TryDspTimeFramesForHostTime"/>): plus Engine.displayLatencySeconds,
        /// minus the device's output latency, then <see cref="PlayAt"/>.
        /// <para>For a cluster, where every node draws the flash on a synchronized frame and only
        /// this node has the sample clock: predict that frame's swap time, call this on the node
        /// that owns audio. Schedule ahead by more than the output latency plus a block, or the
        /// start is already past and the sound plays at once, late.</para>
        /// <para>False, and nothing plays, while the engine has no clock yet (the first blocks after
        /// Start) and on a node that does not own audio. True means the play was scheduled; a clip
        /// that does not load still reports through its own warning.</para></summary>
        public bool PlayAtHostTime(ulong swapHostTimeNs, string clipOverride = null)
        {
            var engine = Engine.Instance;
            if (!engine || !Live || !engine.TryDspTimeFramesForHostTime(swapHostTimeNs, out ulong start)) return false;
            PlayAt(start, clipOverride);
            return true;
        }

        /// <summary>Play with an intro→loop region: the intro <c>[0, loopBeg)</c> plays once, then the
        /// body <c>[loopBeg, loopEnd)</c> loops forever (wraps at loopEnd back to loopBeg, not the clip
        /// end). Frames are engine-rate (seconds × Engine.sampleRate). loopEnd 0 = the clip end. Always
        /// loops (ignores this.loop). In-memory clips only. Author the loop points on matched endpoints —
        /// the seam is a hard wrap.</summary>
        public void PlayLoop(ulong loopBeg, ulong loopEnd, string clipOverride = null)
        {
            if (!Live) { DeferToEngineStart(() => PlayLoop(loopBeg, loopEnd, clipOverride), true); return; }
            ReplaceAutoPlay();
            uint snd = Resolve(clipOverride, out bool held);
            if (snd == 0) return;
            Bwa.bwa_source_play_loop(Eng, _src, snd, loopBeg, loopEnd);
            _paused = false;
            _pending = held ? snd : 0;      // a READY play supersedes a still-pending earlier one
        }

        /// <summary>Schedule a click-free stop on the engine's dsp clock: when Engine.DspTimeFrames reaches
        /// stopSample the source fades out over one block and ends — never a hard cut, so it can't pop.
        /// Block-granular (silence lands within ~one block of stopSample); a stopSample in the past
        /// stops now; a later Play/PlayAt/PlayLoop clears it. Same time base as PlayAt.</summary>
        public void StopAt(ulong stopSample) { if (LiveForPlayback()) Bwa.bwa_source_stop_at(Eng, _src, stopSample); }

        /// <summary>Stop, and drop any async load this source was waiting on. The engine cancels a held
        /// play on stop, so the decode can no longer start this source; watching it further would only
        /// warn later that the source "stays silent", which by then is what you asked for. Matches
        /// AmbisonicBed.Stop.</summary>
        public override void Stop() { base.Stop(); _pending = 0; }   // after: a pre-Start auto-play may set it

        /// <summary>Gapless chaining: queue `clip` (or an override) to play the instant the current sound
        /// ends — no gap at the seam. Queue several for a sequence; a queued clip with loopTerminal = true
        /// is the looping tail (e.g. Play(intro, one-shot) then Queue(body, loopTerminal: true) for an
        /// intro→loop across two files). Up to 7 pending. Queue AFTER Play (Play restarts and clears the
        /// queue); nothing chains after a looping or stopped sound. In-memory mono clips only.
        /// <para>A queue entry resolves to its asset at bind time, so it cannot be held for an async
        /// decode: with `loadAsync` on, queueing a clip that is still decoding is refused (and warns)
        /// rather than silently dropping the chain.</para></summary>
        public void Queue(string clipOverride = null, bool loopTerminal = false)
        {
            if (!LiveForPlayback()) return;
            uint snd = Resolve(clipOverride, out bool held);
            if (snd == 0) return;
            if (held)
            {
                Debug.LogWarning("[Emitter] Queue on " + name + " skipped: '" + (clipOverride ?? clip) +
                                 "' is still decoding, and a queue entry cannot be held. Wait for the " +
                                 "load (Engine.IsSoundReady) or turn Load Async off.");
                return;
            }
            Bwa.bwa_source_queue(Eng, _src, snd, loopTerminal);
        }

        /// <summary>Drop the pending gapless chain queued with Queue.</summary>
        public void ClearQueue() { if (LiveForPlayback()) Bwa.bwa_source_clear_queue(Eng, _src); }

        /// <summary>Jump to <c>frame</c> (engine-rate frames) into the clip — AudioSource.timeSamples-set
        /// equivalent, click-free (ramp-out → jump → ramp-in). In-memory clips only; streamed clips
        /// ignore it. Past-the-end wraps a looping clip and ends a one-shot.
        /// <para>Named for its unit: <c>AudioSource.time</c> is SECONDS, so a bare Seek would read as
        /// seconds to anyone coming from Unity's own API, and the two spellings differ by a factor of
        /// the sample rate. Same reason as <see cref="SetRegionFrames"/> below.</para></summary>
        public void SeekFrames(ulong frame) { if (LiveForPlayback()) Bwa.bwa_source_seek(Eng, _src, frame); }

        /// <summary>The seconds twin of <see cref="SeekFrames"/> (converted at the engine's sample
        /// rate). A negative position is ignored.</summary>
        public void SeekSeconds(double seconds)
        {
            if (!Live || seconds < 0.0) return;
            double rate = Engine.Instance ? Engine.Instance.sampleRate : 0;
            if (rate <= 0.0) return;
            SeekFrames((ulong)(seconds * rate));
        }

        /// <summary>Bound playback to the region <c>[startFrame, endFrame)</c> of the clip, in engine-rate
        /// frames; <c>endFrame</c> 0 means the clip end. A looping clip wraps back to <c>startFrame</c>
        /// (and raises <see cref="onLoop"/>); a one-shot ENDS at <c>endFrame</c> exactly as it would at
        /// the clip end (and raises <see cref="onFinished"/>). So a loop region and a truncated one-shot
        /// are one call.
        /// <para>Call it AFTER a Play: the bounds resolve against the bound clip, and any
        /// Play/PlayAt/PlayLoop resets the region. It does not move the playhead, so a region set
        /// mid-play takes effect at the next boundary. In-memory clips only; streamed clips ignore it.
        /// An <c>endFrame</c> at or below <c>startFrame</c> (and not 0) is refused.</para>
        /// <para>Named for its unit, like <see cref="PlayLoop"/>'s frames and the frames/seconds pair
        /// below: a bare SetRegion would read as seconds to anyone coming from AudioSource.time, and the
        /// two spellings differ by a factor of the sample rate.</para></summary>
        public void SetRegionFrames(ulong startFrame, ulong endFrame)
        {
            if (LiveForPlayback()) Bwa.bwa_source_set_region(Eng, _src, startFrame, endFrame);
        }

        /// <summary>The seconds twin of <see cref="SetRegionFrames"/> (converted at the engine's sample
        /// rate). <c>endSeconds</c> 0 means the clip end, matching the frames form; a negative bound is
        /// ignored.</summary>
        public void SetRegionSeconds(double startSeconds, double endSeconds)
        {
            if (!Live || startSeconds < 0.0 || endSeconds < 0.0) return;
            double rate = Engine.Instance ? Engine.Instance.sampleRate : 0;
            if (rate <= 0.0) return;
            SetRegionFrames((ulong)(startSeconds * rate), (ulong)(endSeconds * rate));
        }

        /// <summary>Playback rate (1 = native, clamped [0.25, 4]); the rate GLIDES, so a change bends the
        /// pitch rather than stepping it. In-memory clips only — streamed clips ignore it.</summary>
        public float Pitch
        {
            get => pitch;
            set { pitch = value; if (Live) Bwa.bwa_source_set_pitch(Eng, _src, value); }
        }

        /// <summary>Fire a one-shot at this transform (transient voice; no handle held).
        /// Returns whether it was ACCEPTED — false means the clip never loaded, or the voice pool
        /// or command ring was momentarily full and it was dropped. There is no handle to poll,
        /// so this is the only signal; Bwa.LastError says which it was.</summary>
        public bool PlayOneShot(string oneShotClip = null)
        {
            // A one-shot owns no voice of this source's, so it needs only the live engine, not this
            // source's create (which waits for Start).
            var engine = Engine.ForComponent(out _);
            if (!engine) return false;
            var eng = engine.Handle;
            uint snd = Resolve(oneShotClip, out bool held);
            if (snd == 0) return false;
            // A one-shot owns no handle you could start later, so the engine refuses a not-ready one
            // rather than holding it. Report it here, where the caller's false has a reason.
            if (held)
            {
                Debug.LogWarning("[Emitter] PlayOneShot on " + name + " skipped: '" + (oneShotClip ?? clip) +
                                 "' is still decoding, and a one-shot cannot be held. Wait for the load " +
                                 "(Engine.IsSoundReady) or turn Load Async off.");
                return false;
            }
            var p = Room.Pos(transform.position);
            return Bwa.bwa_play_oneshot(eng, snd, p.x, p.y, p.z, gain);
        }

        // The shared OnValidate re-pushes every source-generic knob; pitch is the clip-only extra.
        protected override void OnValidate()
        {
            base.OnValidate();
            if (!Application.isPlaying || !Exists) return;
            Bwa.bwa_source_set_pitch(Eng, _src, pitch);
        }
    }
}
