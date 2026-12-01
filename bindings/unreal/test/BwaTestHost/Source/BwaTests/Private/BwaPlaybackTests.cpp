// BwaPlaybackTests.cpp - completion and loop events, dropped events, the play region and seek,
// bed events, the channel route and scheduled onsets. The intent of the Unity suite's
// CompletionTests, DroppedEventTests, RegionSeekTests, BedEventTests, ChannelRouteTests and
// OnsetSyncTests. Where Unity turns its Engine component off to stop the pump, these render
// blocks without ticking the world, which is the same thing on the manual sink.
#include "BwaTestHarness.h"

using namespace BwaTest;

namespace
{
	// The first sample index, on the dsp clock, at which one output channel is not silent. Renders
	// up to MaxBlocks more blocks. -1 when it stays silent.
	int64 FirstAudible(FWorld& W, int32 Channel, int32 MaxBlocks)
	{
		for (int32 b = 0; b < MaxBlocks; ++b)
		{
			uint32 Ch = 0, N = 0;
			const float* Out = W.Engine->RenderBlock(1, &Ch, &N);
			++W.BlocksRendered;
			if (!Out || (uint32)Channel >= Ch) return -1;
			const int64 BlockStart = W.Engine->GetDspTimeFrames();
			for (uint32 i = 0; i < N; ++i) if (Out[Channel * N + i] != 0.f) return BlockStart + i;
		}
		return -1;
	}
}

// ---- completion ---------------------------------------------------------------------------------

BWA_TEST(FBwaSubFrameFinished, "Completion.SubFrameClipFiresFinishedExactlyOnce")
bool FBwaSubFrameFinished::RunTest(const FString&)
{
	FWorld W;
	W.SpawnEngine();
	UBwaEmitterComponent* Em = W.Emitter(SubFrame, false);
	int32 Finished = 0;
	Bind(Em->OnFinished, Finished);
	W.Run(3);
	TestEqual(TEXT("the fixture is a quarter of a block"), W.Engine->GetClipFrames(SubFrame), (int64)SubFrameFrames);
	// The clip starts and ends with no world frame in between: an is-playing poll can never see it.
	Em->Play();
	W.Render(8);
	TestEqual(TEXT("nothing fires without a frame"), Finished, 0);
	TestFalse(TEXT("and the voice is already over"), Em->IsPlaying());
	W.Tick(1);
	TestEqual(TEXT("the one frame reports it"), Finished, 1);
	W.Run(20);
	TestEqual(TEXT("exactly once"), Finished, 1);
	return true;
}

// The voice is SEEN playing for two frames first, where an is-playing edge detector would arm if
// one came back. Then the clip ends with the pump off. One frame, exactly one callback.
BWA_TEST(FBwaNaturalEnd, "Completion.NaturalEndSeenPlayingFiresOnce")
bool FBwaNaturalEnd::RunTest(const FString&)
{
	FWorld W;
	W.SpawnEngine();
	UBwaEmitterComponent* Em = W.Emitter(Short, false);
	int32 Finished = 0;
	Bind(Em->OnFinished, Finished);
	Em->Play();
	TestTrue(TEXT("an enqueued play reads as playing at once"), Em->IsPlaying());
	W.Run(2);
	W.Render(60);                       // 48 blocks of clip: it ends with the pump off
	TestEqual(TEXT("not yet"), Finished, 0);
	W.Tick(1);
	TestEqual(TEXT("one end, one event"), Finished, 1);
	W.Run(20);
	TestEqual(TEXT("once"), Finished, 1);
	return true;
}

// The engine reports an explicit stop through the same event as a natural end, once its fade
// lands. A stop's report must not cost the next play its own.
BWA_TEST(FBwaExplicitStop, "Completion.ExplicitStopFiresFinishedOnceAndTheNextEndArrives")
bool FBwaExplicitStop::RunTest(const FString&)
{
	FWorld W;
	ABwaEngine* E = W.SpawnEngine();
	UBwaEmitterComponent* Em = W.Emitter(Long, false);
	int32 Finished = 0;
	Bind(Em->OnFinished, Finished);
	Em->Play();
	W.Run(2);
	TestEqual(TEXT("still playing"), Finished, 0);
	Em->Stop();
	W.Run(10);
	TestEqual(TEXT("the stop is reported"), Finished, 1);
	W.Run(20);
	TestEqual(TEXT("once"), Finished, 1);
	Em->Clip = SubFrame;
	Em->Play();
	W.Render(8);
	W.Tick(1);
	TestEqual(TEXT("the next end still arrives"), Finished, 2);

	// A looping voice ends only when it is stopped, and then it reports too. A group stop is a stop.
	UBwaEmitterComponent* Loop = W.Emitter(Short, true);
	int32 LoopFinished = 0;
	Bind(Loop->OnFinished, LoopFinished);
	Loop->Play();
	W.Run(3);
	TestTrue(TEXT("the loop plays"), Loop->IsPlaying() && LoopFinished == 0);
	E->StopAll();
	W.Run(10);
	TestEqual(TEXT("a stopped loop reports"), LoopFinished, 1);
	W.Run(20);
	TestTrue(TEXT("once, and the stopped emitter is not reported again"), LoopFinished == 1 && Finished == 2);
	return true;
}

// The stop's report is the ENGINE's event and not an is-playing read. The stop lands with the pump
// off, so no frame ever sees the voice go quiet, and one frame must still deliver it, once.
BWA_TEST(FBwaStopWithPumpOff, "Completion.StopWithThePumpOffFiresOnceFromTheEvent")
bool FBwaStopWithPumpOff::RunTest(const FString&)
{
	FWorld W;
	W.SpawnEngine();
	UBwaEmitterComponent* Em = W.Emitter(Long, false);
	int32 Finished = 0;
	Bind(Em->OnFinished, Finished);
	Em->Play();
	W.Run(2);
	TestTrue(TEXT("mid-clip"), Em->IsPlaying() && Finished == 0);
	Em->Stop();
	W.Render(8);                        // far past the one-block fade, and nobody reading
	TestEqual(TEXT("nothing fires without a frame"), Finished, 0);
	TestFalse(TEXT("and the voice is already quiet"), Em->IsPlaying());
	W.Tick(1);
	TestEqual(TEXT("the one frame reports it"), Finished, 1);
	W.Run(20);
	TestEqual(TEXT("once"), Finished, 1);

	// A play issued before the stopped play's report is drained drops that report: the source is
	// playing again, so "finished" would be false. Only the new play's own end is reported.
	Em->Play();
	W.Run(2);
	Em->Stop();
	Em->Play();                         // the same frame, before any commit
	W.Run(10);
	TestTrue(TEXT("the replaced play's stop is not reported"), Em->IsPlaying() && Finished == 1);
	Em->Stop();
	W.Run(10);
	TestEqual(TEXT("the new play's stop is"), Finished, 2);
	return true;
}
BWA_TEST(FBwaStopOnFinalBlock, "Completion.StopOnTheFinalBlockFiresOnce")
bool FBwaStopOnFinalBlock::RunTest(const FString&)
{
	FWorld W;
	W.SpawnEngine();
	UBwaEmitterComponent* Em = W.Emitter(Short, false);
	int32 Finished = 0;
	Bind(Em->OnFinished, Finished);
	W.Run(3);
	// A stop that lands on the block the clip runs out in: a stop whose fade meets the natural end
	// is ONE end, whichever path reaches it.
	const int64 T0 = W.Engine->GetDspTimeFrames() + 2400;
	Em->PlayAt(T0);
	Em->StopAt(T0 + ShortFrames - 1);
	TestTrue(TEXT("it ends"), W.RunUntil([&]() { return Finished > 0; }, 60));
	TestEqual(TEXT("once"), Finished, 1);
	W.Run(30);
	TestEqual(TEXT("still once"), Finished, 1);
	return true;
}

// A stop, then a play HELD on an async decode whose clip comes and goes unseen: two ends, and
// each fires once.
BWA_TEST(FBwaHeldPlayBinds, "Completion.StopThenHeldAsyncPlayBothFire")
bool FBwaHeldPlayBinds::RunTest(const FString&)
{
	FWorld W;
	ABwaEngine* E = W.SpawnEngine();
	UBwaEmitterComponent* Em = W.Emitter(Long, false);
	int32 Finished = 0;
	Bind(Em->OnFinished, Finished);
	Em->Play();
	W.Run(2);
	Em->Stop();
	W.Run(10);
	TestEqual(TEXT("the stop is reported"), Finished, 1);

	// An async play of a clip this engine has not seen: held on the loader thread's decode.
	Em->bLoadAsync = true;
	Em->Clip = SubFrame;
	Em->Play();
	// Find is a pump point that adopts a finished decode. No world frame runs meanwhile.
	bool bBound = false;
	for (int32 i = 0; i < 300 && !bBound; ++i) { FPlatformProcess::Sleep(0.01f); E->Find(SubFrame); bBound = Em->IsPlaying(); }
	TestTrue(TEXT("the decode landed and the held play bound"), bBound);
	W.Render(8);
	TestEqual(TEXT("its end waits for a frame"), Finished, 1);
	W.Tick(1);
	TestEqual(TEXT("and is not swallowed with the earlier stop"), Finished, 2);
	W.Run(20);
	TestEqual(TEXT("once"), Finished, 2);
	return true;
}

BWA_TEST(FBwaLoopEvents, "Completion.LoopingSourceFiresLoopNeverFinished")
bool FBwaLoopEvents::RunTest(const FString&)
{
	FWorld W;
	ABwaEngine* E = W.SpawnEngine();
	UBwaEmitterComponent* Em = W.Emitter(Short, true);
	int32 Finished = 0, Looped = 0;
	Bind(Em->OnFinished, Finished);
	Bind(Em->OnLoop, Looped);
	Em->Play();
	W.Run(50);                          // 300 blocks: 6.25 passes of a 48-block clip
	TestEqual(TEXT("one event per wrap"), Looped, 6);
	TestEqual(TEXT("a loop never finishes"), Finished, 0);
	TestTrue(TEXT("still playing"), Em->IsPlaying());
	TestTrue(TEXT("nothing dropped while pumped"), E->GetLoopEventsDropped() == 0 && E->GetEndedEventsDropped() == 0);
	return true;
}

// ---- dropped events -----------------------------------------------------------------------------

BWA_TEST(FBwaDroppedEvents, "DroppedEvents.CountersRiseWhenNothingReadsTheRings")
bool FBwaDroppedEvents::RunTest(const FString&)
{
	FLogCapture Log;
	FWorld W;
	ABwaEngine* E = W.SpawnEngine();
	UBwaEmitterComponent* Loop = W.Emitter(Short, true);
	Loop->Play();
	Loop->SetRegionFrames(0, 64);       // four wraps a block
	W.Run(5);
	TestEqual(TEXT("nothing dropped while the world ticks"), E->GetLoopEventsDropped(), (int64)0);
	W.Render(2000);                     // 8000 wraps and nobody reading
	W.Tick(3);
	TestTrue(TEXT("the loop ring dropped its oldest"), E->GetLoopEventsDropped() > 100);
	TestEqual(TEXT("and said so once"), Log.Count(TEXT("loop-boundary events were dropped")), 1);
	Loop->Stop();
	W.Run(3);

	TArray<UBwaEmitterComponent*> Many;
	for (int32 i = 0; i < 40; ++i) Many.Add(W.Emitter(SubFrame, false));
	W.Run(3);
	TestEqual(TEXT("no ended events dropped yet"), E->GetEndedEventsDropped(), (int64)0);
	for (int32 Round = 0; Round < 45; ++Round)
	{
		for (UBwaEmitterComponent* Em : Many) Em->Play();
		W.Render(2);
	}
	W.Tick(3);
	TestTrue(TEXT("the ended ring dropped its oldest"), E->GetEndedEventsDropped() > 100);
	TestEqual(TEXT("and said so once"), Log.Count(TEXT("voice-completion events were dropped")), 1);
	return true;
}

// ---- region and seek ----------------------------------------------------------------------------

BWA_TEST(FBwaRegion, "RegionSeek.RegionConfinesALoopAndEndsAOneShotEarly")
bool FBwaRegion::RunTest(const FString&)
{
	FWorld W;
	W.SpawnEngine();
	UBwaEmitterComponent* Em = W.Emitter(Long, true);
	int32 Finished = 0, Looped = 0;
	Bind(Em->OnFinished, Finished);
	Bind(Em->OnLoop, Looped);
	Em->Play();
	Em->SetRegionFrames(24000, 48000);
	TestTrue(TEXT("it reaches the region's end and wraps"), W.RunUntil([&]() { return Looped >= 1; }, 60));
	int64 Lo = MAX_int64, Hi = 0;
	for (int32 i = 0; i < 40; ++i)
	{
		W.Run(1);
		const int64 Ph = Em->GetPlayheadFrames();
		Lo = FMath::Min(Lo, Ph); Hi = FMath::Max(Hi, Ph);
	}
	TestTrue(TEXT("the playhead stays in [24000, 48000]"), Lo >= 24000 && Hi <= 48000);
	TestTrue(TEXT("and covers most of it"), Hi > 36000);
	TestTrue(TEXT("each wrap is an event"), Looped >= 2 && Finished == 0);

	UBwaEmitterComponent* One = W.Emitter(Long, false);
	int32 OneFinished = 0;
	Bind(One->OnFinished, OneFinished);
	One->Play();
	One->SetRegionFrames(0, 4800);      // 19 blocks of a 2 s clip
	W.Run(6);
	TestEqual(TEXT("a one-shot ends at the region's end"), OneFinished, 1);
	return true;
}

BWA_TEST(FBwaSeek, "RegionSeek.SecondsMatchFramesAndNegativesAreRefused")
bool FBwaSeek::RunTest(const FString&)
{
	FLogCapture Log;
	FWorld W;
	W.SpawnEngine();
	UBwaEmitterComponent* Em = W.Emitter(Long, true);
	Em->Play();
	auto SeekPausedTo = [&](int64 Frame) { Em->SetPaused(true); W.Run(3); Em->SeekFrames(Frame); W.Run(3); return Em->GetPlayheadFrames(); };
	TestEqual(TEXT("a paused seek lands exactly"), SeekPausedTo(48000), (int64)48000);
	Em->SeekFrames(0);
	W.Run(3);
	TestEqual(TEXT("back to the top"), Em->GetPlayheadFrames(), (int64)0);
	Em->SeekSeconds(1.0);
	W.Run(3);
	TestEqual(TEXT("one second is 48000 frames"), Em->GetPlayheadFrames(), (int64)48000);

	// A negative reaches the C ABI as 1.8e19. The binding refuses it and says so.
	Em->SeekFrames(-1);
	Em->PlayAt(-5);
	Em->SetRegionFrames(-1, 100);
	W.Run(3);
	TestEqual(TEXT("three refusals, three warnings"), Log.Count(TEXT("it cannot be negative")), 3);
	TestEqual(TEXT("and nothing moved"), Em->GetPlayheadFrames(), (int64)48000);

	// The region in frames and in seconds is the same region.
	Em->SetPaused(false);
	Em->Play();
	Em->SetRegionFrames(24000, 48000);
	const int64 BegByFrames = SeekPausedTo(0);          // a seek below the region clamps up to its start
	Em->SeekFrames(60000);
	W.Run(3);
	const int64 WrapByFrames = Em->GetPlayheadFrames();
	TestEqual(TEXT("clamps to the region start"), BegByFrames, (int64)24000);
	TestEqual(TEXT("a seek past the end wraps into the region"), WrapByFrames, (int64)36000);
	Em->SetPaused(false);
	Em->Play();                         // a play resets the region
	Em->SetRegionSeconds(0.5, 1.0);
	TestEqual(TEXT("seconds: start"), SeekPausedTo(0), BegByFrames);
	Em->SeekFrames(60000);
	W.Run(3);
	TestEqual(TEXT("seconds: wrap"), Em->GetPlayheadFrames(), WrapByFrames);
	return true;
}

// ---- beds ---------------------------------------------------------------------------------------

BWA_TEST(FBwaBedEvents, "BedEvents.BedFiresFinishedAndLoopAndDoesNotCrossWithSources")
bool FBwaBedEvents::RunTest(const FString&)
{
	FWorld W;
	ABwaEngine* E = W.SpawnEngine();
	const uint32 Snd = E->Acquire(BedShort, BWA_LOAD_AMBIX);
	TestTrue(TEXT("the fixture is a first-order soundfield"), Snd != 0 && bwa_sound_get_channels(E->GetHandle(), Snd) == 4 && bwa_sound_get_frames(E->GetHandle(), Snd) == 64);

	UBwaAmbisonicBedComponent* Bed = W.Bed(BedShort, false);
	UBwaEmitterComponent* Em = W.Emitter(SubFrame, false);
	int32 BedFinished = 0, BedLooped = 0, SrcFinished = 0;
	Bind(Bed->OnFinished, BedFinished);
	Bind(Bed->OnLoop, BedLooped);
	Bind(Em->OnFinished, SrcFinished);
	W.Run(3);
	Bed->Play();
	W.Render(8);
	TestEqual(TEXT("a sub-frame bed waits for a frame"), BedFinished, 0);
	W.Tick(1);
	TestTrue(TEXT("the bed's end goes to the bed only"), BedFinished == 1 && SrcFinished == 0);
	W.Run(20);
	TestEqual(TEXT("once"), BedFinished, 1);
	Em->Play();
	W.Render(8);
	W.Tick(1);
	TestTrue(TEXT("the source's end goes to the source only"), SrcFinished == 1 && BedFinished == 1);

	UBwaAmbisonicBedComponent* Loop = W.Bed(BedLong, true);
	int32 LoopFinished = 0, Looped = 0;
	Bind(Loop->OnFinished, LoopFinished);
	Bind(Loop->OnLoop, Looped);
	Loop->Play();
	W.Run(50);
	TestTrue(TEXT("a looping bed wraps and never finishes"), Looped == 6 && LoopFinished == 0);

	// A mono file is not a bed: the engine refuses it at the load.
	UBwaAmbisonicBedComponent* Mono = W.Bed(Short, false);
	Mono->Play();
	W.Run(2);
	TestFalse(TEXT("a mono clip does not play as a bed"), Mono->IsPlaying());
	return true;
}

BWA_TEST(FBwaBedPause, "BedEvents.PausedBedReadsPlayingAndHoldsItsPlayhead")
bool FBwaBedPause::RunTest(const FString&)
{
	FWorld W;
	ABwaEngine* E = W.SpawnEngine();
	UBwaAmbisonicBedComponent* Bed = W.Bed(BedLong, true);
	int32 Finished = 0;
	Bind(Bed->OnFinished, Finished);
	TestFalse(TEXT("idle"), Bed->IsPlaying() || Bed->IsPaused());
	Bed->Play();
	TestTrue(TEXT("playing at once"), Bed->IsPlaying());
	W.Run(3);
	Bed->SetPaused(true);
	W.Run(3);
	const int64 Held = Bed->GetPlayheadFrames();
	W.Run(5);
	TestTrue(TEXT("its own pause holds the playhead and still reads playing"), Bed->GetPlayheadFrames() == Held && Bed->IsPlaying() && Bed->IsPaused());
	Bed->SetPaused(false);
	W.Run(3);
	TestTrue(TEXT("resumes"), Bed->GetPlayheadFrames() != Held);
	E->SetPaused(true);                 // the global pause does the same to every voice
	W.Run(3);
	const int64 Held2 = Bed->GetPlayheadFrames();
	W.Run(5);
	TestTrue(TEXT("the engine's pause holds it too"), Bed->GetPlayheadFrames() == Held2 && Bed->IsPlaying());
	E->SetPaused(false);
	Bed->SetPaused(true);
	Bed->Play();
	TestFalse(TEXT("a play restarts un-paused"), Bed->IsPaused());
	Bed->Stop();
	W.Run(10);
	TestTrue(TEXT("a stop is reported once"), !Bed->IsPlaying() && Finished == 1);

	// Paused before the bed exists: kept, and the auto-play starts paused.
	UBwaAmbisonicBedComponent* Early = W.AddComponent<UBwaAmbisonicBedComponent>(W.SpawnActor(), [](UBwaAmbisonicBedComponent& C)
	{
		C.Clip = BedLong; C.SetPaused(true);
	});
	W.Run(5);
	const int64 H0 = Early->GetPlayheadFrames();
	W.Run(5);
	TestTrue(TEXT("starts paused"), Early->IsPaused() && Early->IsPlaying() && Early->GetPlayheadFrames() == H0);
	return true;
}

// ---- the mixer ----------------------------------------------------------------------------------

BWA_TEST(FBwaGroups, "Mix.GroupsPushOneShotsAndStopAll")
bool FBwaGroups::RunTest(const FString&)
{
	FLogCapture Log;
	FWorld W;
	ABwaEngine* E = W.SpawnEngine();
	UBwaEmitterComponent* A = W.AddComponent<UBwaEmitterComponent>(W.SpawnActor(FVector(200, 0, 150)), [](UBwaEmitterComponent& C) { C.Clip = Long; C.Group = 2; C.bAutoPlay = false; });
	UBwaEmitterComponent* B = W.Emitter(Long, true);
	int32 AFinished = 0, BFinished = 0;
	Bind(A->OnFinished, AFinished);
	Bind(B->OnFinished, BFinished);
	A->Play(); B->Play();
	W.Run(3);
	E->SetGroupPaused(2, true);
	W.Run(3);
	const int64 Held = A->GetPlayheadFrames();
	const int64 Moving = B->GetPlayheadFrames();
	W.Run(5);
	TestTrue(TEXT("a paused group freezes its members only"), A->GetPlayheadFrames() == Held && B->GetPlayheadFrames() != Moving);
	E->SetGroupPaused(2, false);
	E->StopGroup(2);
	W.Run(10);
	TestTrue(TEXT("a group stop stops its members and is reported"), !A->IsPlaying() && AFinished == 1 && B->IsPlaying() && BFinished == 0);
	E->StopAll();
	W.Run(10);
	TestTrue(TEXT("StopAll stops the rest"), !B->IsPlaying() && BFinished == 1);
	TestEqual(TEXT("no active voices"), E->GetActiveVoices(), 0);

	TestTrue(TEXT("a one-shot is accepted"), A->PlayOneShot(Short));
	W.Run(2);
	TestEqual(TEXT("and is a voice"), E->GetActiveVoices(), 1);
	TestFalse(TEXT("a missing clip is not"), A->PlayOneShot(TEXT("bwa_test_missing.wav")));
	TestFalse(TEXT("and fails once, not on every call"), A->PlayOneShot(TEXT("bwa_test_missing.wav")));
	TestEqual(TEXT("one load warning"), Log.Count(TEXT("load failed: bwa_test_missing.wav")), 1);

	// A push voice: the ring takes what fits, the engine consumes it, and PushEnd ends it.
	UBwaPushEmitterComponent* Push = W.AddComponent<UBwaPushEmitterComponent>(W.SpawnActor(FVector(200, 0, 150)));
	int32 PushFinished = 0;
	Bind(Push->OnFinished, PushFinished);
	TArray<float> Pcm;
	Pcm.Init(0.25f, 4096);
	const int32 Space = Push->GetPushSpace();
	TestEqual(TEXT("the ring is 65536 frames"), Space, 65536);
	TestEqual(TEXT("a push is accepted whole"), Push->Push(Pcm), 4096);
	TestEqual(TEXT("and takes its space"), Push->GetPushSpace(), Space - 4096);
	W.Run(2);
	TestEqual(TEXT("the playhead counts frames consumed"), Push->GetPlayheadFrames(), (int64)(12 * Block));
	Push->PushEnd();
	TestTrue(TEXT("it ends once the ring drains"), W.RunUntil([&]() { return PushFinished > 0; }, 20));
	TestEqual(TEXT("further pushes are refused"), Push->Push(Pcm), 0);
	return true;
}

// ---- the channel route --------------------------------------------------------------------------

BWA_TEST(FBwaChannelRoute, "ChannelRoute.RefusesOutOfRangeAndRoutesToOneChannel")
bool FBwaChannelRoute::RunTest(const FString&)
{
	FLogCapture Log;
	FWorld W;
	ABwaEngine* E = W.SpawnEngine();
	UBwaEmitterComponent* Em = W.Emitter(Dc, true);
	const int32 Count = E->GetChannelCount();
	TestEqual(TEXT("the default grid"), Count, BWA_DEFAULT_GRID);
	Em->SetChannel(1);
	TestEqual(TEXT("in range is taken"), Em->GetChannel(), 1);
	Em->SetChannel(Count + 500);
	TestTrue(TEXT("out of range is refused and the old route stays"), Em->GetChannel() == 1 && Log.Count(TEXT("is out of range")) == 1);
	Em->SetChannel(-5);
	TestTrue(TEXT("a negative that is not AUTO is refused"), Em->GetChannel() == 1 && Log.Count(TEXT("the only negative that means anything")) == 1);

	// The route is real: the source's samples reach that channel and no other.
	Em->SetChannel(7);
	Em->Play();
	W.Run(3);
	uint32 Ch = 0, N = 0;
	const float* Out = E->RenderBlock(1, &Ch, &N);
	TArray<float> Peak;
	Peak.Init(0.f, Ch);
	for (uint32 c = 0; Out && c < Ch; ++c) for (uint32 i = 0; i < N; ++i) Peak[c] = FMath::Max(Peak[c], FMath::Abs(Out[c * N + i]));
	bool bOnlySeven = Peak.IsValidIndex(7) && Peak[7] > 0.1f;
	for (int32 c = 0; c < Peak.Num(); ++c) if (c != 7 && Peak[c] != 0.f) bOnlySeven = false;
	TestTrue(TEXT("channel 7 carries it and every other channel is silent"), bOnlySeven);
	Em->SetChannel(BWA_CHANNEL_AUTO);
	TestEqual(TEXT("AUTO restores panning"), Em->GetChannel(), BWA_CHANNEL_AUTO);
	W.Run(3);
	Out = E->RenderBlock(1, &Ch, &N);
	int32 Lit = 0;
	for (uint32 c = 0; Out && c < Ch; ++c) for (uint32 i = 0; i < N; ++i) if (Out[c * N + i] != 0.f) { ++Lit; break; }
	TestTrue(TEXT("a panned source is on more than one speaker"), Lit > 1);

	// The route is standing state: a voice created later gets it.
	UBwaEmitterComponent* Early = W.AddComponent<UBwaEmitterComponent>(W.SpawnActor(), [](UBwaEmitterComponent& C) { C.Clip = Dc; C.bAutoPlay = false; C.SetChannel(3); });
	TestEqual(TEXT("set before the voice exists, kept"), Early->GetChannel(), 3);
	return true;
}

// ---- scheduled onsets ---------------------------------------------------------------------------

BWA_TEST(FBwaHostTimeArithmetic, "OnsetSync.HostTimeArithmeticIsExactAndRefusesBadInput")
bool FBwaHostTimeArithmetic::RunTest(const FString&)
{
	const uint64 Dsp = 1000000, Ns = 5000000000ull;
	auto F = [](uint64 PairDsp, uint64 PairNs, double Hz, uint64 Host, double Display, uint32 Output)
	{
		return UBwaStatics::DspTimeFramesForHostTime(PairDsp, PairNs, Hz, Host, Display, Output);
	};
	TestEqual(TEXT("half a second ahead"), F(Dsp, Ns, 48000, Ns + 500000000ull, 0, 0), Dsp + 24000);
	TestEqual(TEXT("the display latency moves the target later"), F(Dsp, Ns, 48000, Ns + 500000000ull, 0.010, 0), Dsp + 24000 + 480);
	TestEqual(TEXT("the output latency moves the start earlier"), F(Dsp, Ns, 48000, Ns + 500000000ull, 0, 300), Dsp + 24000 - 300);
	TestEqual(TEXT("both"), F(Dsp, Ns, 48000, Ns + 500000000ull, 0.010, 300), Dsp + 24000 + 480 - 300);
	TestEqual(TEXT("a target before the pair"), F(Dsp, Ns, 48000, Ns - 1000000000ull, 0, 0), Dsp - 48000);
	TestEqual(TEXT("clamps at sample 0"), F(100, Ns, 48000, Ns - 1000000000ull, 0, 0), (uint64)0);
	TestEqual(TEXT("clamps at sample 0 on the latency too"), F(100, Ns, 48000, Ns, 0, 300), (uint64)0);
	const uint64 Big = 1000000000000000123ull;      // exact at any uptime: the stamps subtract as integers
	TestEqual(TEXT("exact at a large uptime"), F(Dsp, Big, 48000, Big + 1000000ull, 0, 0), Dsp + 48);
	TestEqual(TEXT("another rate"), F(Dsp, Ns, 44100, Ns + 1000000000ull, 0, 300), Dsp + 44100 - 300);

	const uint64 Swap = Ns + 500000000ull, Plain = Dsp + 24000 - 300;
	const double Nan = FMath::Sqrt(-1.0), Inf = 1e300 * 1e300;
	TestEqual(TEXT("a NaN display latency counts as 0"), F(Dsp, Ns, 48000, Swap, Nan, 300), Plain);
	TestEqual(TEXT("a negative one counts as 0"), F(Dsp, Ns, 48000, Swap, -0.25, 300), Plain);
	TestEqual(TEXT("an absurd one is clamped"), F(Dsp, Ns, 48000, Swap, 1e9, 300), Plain + (uint64)(UBwaStatics::MaxDisplayLatencySeconds * 48000));
	TestEqual(TEXT("an infinite one is clamped"), F(Dsp, Ns, 48000, Swap, Inf, 300), Plain + (uint64)(UBwaStatics::MaxDisplayLatencySeconds * 48000));
	for (double Hz : { 0.0, -48000.0, Nan, Inf }) TestEqual(TEXT("a bad rate schedules nothing"), F(Dsp, Ns, Hz, Swap, 0.010, 300), (uint64)0);
	return true;
}

// The manual sink makes the onset measurable on the SAMPLE: the test renders the blocks itself
// and reads the device-bound output. The source is routed to one channel, so what arrives is the
// clip's samples times a ramp, with no panning in the way.
BWA_TEST(FBwaPlayAtOnset, "OnsetSync.PlayAtStartsOnTheScheduledSample")
bool FBwaPlayAtOnset::RunTest(const FString&)
{
	FWorld W;
	ABwaEngine* E = W.SpawnEngine();
	UBwaEmitterComponent* Em = W.Emitter(Dc, false);
	Em->SetChannel(0);
	W.Run(3);
	TestEqual(TEXT("the dsp clock counts rendered frames"), E->GetDspTimeFrames(), (W.BlocksRendered - 1) * Block);
	// Mid-block on purpose: 9.4 blocks from now.
	const int64 Start = E->GetDspTimeFrames() + 10 * Block + 100;
	Em->PlayAt(Start);
	TestEqual(TEXT("silent until then"), Em->GetPlayheadFrames(), (int64)0);
	const int64 Heard = FirstAudible(W, 0, 40);
	// The onset envelope is exactly 0 on the start sample, so the first non-zero one is the next.
	TestTrue(*FString::Printf(TEXT("first audible sample %lld, scheduled %lld"), Heard, Start), Heard >= Start && Heard <= Start + 1);

	// A start in the past plays at once.
	UBwaEmitterComponent* Late = W.Emitter(Dc, false);
	Late->SetChannel(1);
	W.Tick(1);
	Late->PlayAt(1);
	const int64 Now = E->GetDspTimeFrames();
	const int64 LateHeard = FirstAudible(W, 1, 4);
	TestTrue(TEXT("a past start plays in the next block"), LateHeard >= Now + Block && LateHeard <= Now + Block + 1);
	return true;
}

BWA_TEST(FBwaPlayAtHostTime, "OnsetSync.PlayAtHostTimeStartsOnThePredictedSample")
bool FBwaPlayAtHostTime::RunTest(const FString&)
{
	FWorld W;
	ABwaEngine* E = W.SpawnEngine([](ABwaEngine& X) { X.Machine.DisplayLatencySeconds = 0.1f; });
	// The offline sinks report no output latency, and 0 would leave the subtraction unexercised.
	FBwaTestSeams::OutputLatencyCheck = []() { return 2400u; };
	UBwaEmitterComponent* Em = W.Emitter(Dc, false);
	UBwaAmbisonicBedComponent* Bed = W.Bed(BedLong, false);
	Em->SetChannel(0);
	int64 Asked = 0;
	TestFalse(TEXT("no clock before the first block"), E->TryDspTimeFramesForHostTime(UBwaStatics::GetHostTimeNs(), Asked) || Em->PlayAtHostTime(UBwaStatics::GetHostTimeNs()));
	W.Run(3);
	uint64 Cs = 0, Ct = 0;
	if (!TestTrue(TEXT("a stamped block"), E->GetClock(Cs, Ct))) return false;
	// The manual sink synthesizes its host stamps from the sample position, so a host time 400 ms
	// past the pair is exactly 19200 frames past it: plus 4800 of display, minus 2400 of output.
	const int64 Swap = (int64)Ct + 400000000ll;
	const int64 Want = (int64)Cs + 19200 + 4800 - 2400;
	TestTrue(TEXT("the conversion"), E->TryDspTimeFramesForHostTime(Swap, Asked) && Asked == Want);
	TestTrue(TEXT("scheduled"), Em->PlayAtHostTime(Swap) && Bed->PlayAtHostTime(Swap));
	TestEqual(TEXT("silent until then"), Em->GetPlayheadFrames(), (int64)0);
	const int64 Heard = FirstAudible(W, 0, 120);
	TestTrue(*FString::Printf(TEXT("the source: heard %lld, predicted %lld"), Heard, Want), Heard >= Want && Heard <= Want + 1);
	// The bed has no single channel to listen on. Its playhead is as of the END of the block the
	// dsp clock names the start of, so the start sample is dsp + block - playhead.
	W.Render(2);
	const int64 BedStart = E->GetDspTimeFrames() + Block - Bed->GetPlayheadFrames();
	TestEqual(TEXT("the bed started on the same sample"), BedStart, Want);

	// The latency is a machine setting, frozen at bring-up: an edit during play changes nothing.
	int64 AfterEdit = 0;
	E->Machine.DisplayLatencySeconds = 0.f;
	TestTrue(TEXT("the running engine keeps the latency it started with"), E->TryDspTimeFramesForHostTime(Swap, AfterEdit) && AfterEdit == Want);

	// A NaN in the setting schedules as 0, not as an unspecified sample. The rule is the pure
	// function the engine calls, asked here with the engine's own clock pair.
	const double EngineRate = E->GetEngineSampleRate();
	const uint64 Zero = UBwaStatics::DspTimeFramesForHostTime(Cs, Ct, EngineRate, (uint64)Swap, 0.0, 2400u);
	const uint64 FromNan = UBwaStatics::DspTimeFramesForHostTime(Cs, Ct, EngineRate, (uint64)Swap, FMath::Sqrt(-1.f), 2400u);
	TestTrue(TEXT("NaN display latency"), FromNan == Zero && (int64)Zero == Want - 4800);
	return true;
}

BWA_TEST(FBwaPlatformClock, "OnsetSync.PlatformSecondsHelperRoundTrips")
bool FBwaPlatformClock::RunTest(const FString&)
{
	FWorld W;
	ABwaEngine* E = W.SpawnEngine();
	W.Run(3);
	// On the manual sink the host stamps are not wall time, so only the arithmetic is checked:
	// a moment half a second later is 24000 frames later, and the inverse returns the moment.
	const double T = FPlatformTime::Seconds();
	const int64 A = E->DspTimeFramesAtPlatformSeconds(T);
	const int64 B = E->DspTimeFramesAtPlatformSeconds(T + 0.5);
	TestTrue(TEXT("half a second is 24000 frames"), FMath::Abs((B - A) - 24000) <= 96);
	TestTrue(TEXT("the inverse"), FMath::Abs(E->PlatformSecondsAtDspSample(B) - E->PlatformSecondsAtDspSample(A) - 0.5) < 1e-6);
	return true;
}
