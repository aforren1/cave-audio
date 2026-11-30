// BwaNullSinkTests.cpp - the same components on the Null sink: the shipping topology minus the
// device. A real audio thread on a real clock, so these wait in wall time, as the Unity suite
// does throughout. They are the check that nothing in the binding depends on the manual sink's
// lockstep: the command ring is crossed by two threads here.
#include "BwaTestHarness.h"
#include "HAL/PlatformProcess.h"

using namespace BwaTest;

namespace
{
	bool WaitWall(FWorld& W, TFunctionRef<bool()> Condition, double Seconds)
	{
		const double End = FPlatformTime::Seconds() + Seconds;
		while (FPlatformTime::Seconds() < End)
		{
			if (Condition()) return true;
			W.Tick(1);
			FPlatformProcess::Sleep(0.005f);
		}
		return Condition();
	}
}

BWA_TEST(FBwaNullSinkCompletion, "NullSink.CompletionLoopAndTeardownOnARealAudioThread")
bool FBwaNullSinkCompletion::RunTest(const FString&)
{
	FLogCapture Log;
	FWorld W;
	ABwaEngine* E = W.SpawnEngine([](ABwaEngine& X) { X.Machine.Sink = EBwaSink::Null; });
	TestTrue(TEXT("running on the offline sink"), E->IsReady() && E->GetBackend() == TEXT("null"));
	TestTrue(TEXT("RenderBlock is the manual sink's alone"), E->RenderBlock(1) == nullptr);

	UBwaEmitterComponent* Sub = W.Emitter(SubFrame, false);
	UBwaEmitterComponent* One = W.Emitter(Short, false);
	UBwaEmitterComponent* Loop = W.Emitter(Short, true);
	int32 SubFinished = 0, OneFinished = 0, Looped = 0, LoopFinished = 0;
	Bind(Sub->OnFinished, SubFinished);
	Bind(One->OnFinished, OneFinished);
	Bind(Loop->OnLoop, Looped);
	Bind(Loop->OnFinished, LoopFinished);
	W.Tick(2);

	// A clip of 1.33 ms, with no world frame for 100 ms: it is long over when the next one comes.
	Sub->Play();
	FPlatformProcess::Sleep(0.1f);
	TestEqual(TEXT("nothing fires between frames"), SubFinished, 0);
	W.Tick(1);
	TestEqual(TEXT("the next frame reports it"), SubFinished, 1);

	One->Play();
	Loop->Play();
	TestTrue(TEXT("a 256 ms clip finishes"), WaitWall(W, [&]() { return OneFinished > 0; }, 3.0));
	TestTrue(TEXT("a looping one wraps"), WaitWall(W, [&]() { return Looped >= 3; }, 3.0));
	W.Tick(10);
	TestTrue(TEXT("each exactly once, and the loop never finishes"), SubFinished == 1 && OneFinished == 1 && LoopFinished == 0);
	TestTrue(TEXT("the dsp clock runs by itself"), E->GetDspTimeFrames() > 4800);
	TestEqual(TEXT("nothing dropped"), E->GetEndedEventsDropped() + E->GetLoopEventsDropped(), (int64)0);

	// Teardown with a voice playing and the audio thread running.
	E->Destroy();
	TestTrue(TEXT("down, and the components let go"), !E->IsReady() && !Loop->IsPlaying() && Loop->GetNativeHandle() == 0);
	W.Tick(3);
	TestEqual(TEXT("clean log"), Log.Problems(), FString());
	return true;
}

BWA_TEST(FBwaNullSinkClock, "NullSink.HostTimeAndPlatformSecondsHelpersAgree")
bool FBwaNullSinkClock::RunTest(const FString&)
{
	FWorld W;
	ABwaEngine* E = W.SpawnEngine([](ABwaEngine& X) { X.Machine.Sink = EBwaSink::Null; });
	uint64 Cs = 0, Ct = 0;
	if (!TestTrue(TEXT("a host-stamped block"), WaitWall(W, [&]() { return E->GetClock(Cs, Ct); }, 3.0))) return false;
	// The offline sink stamps with the real host clock, so the two routes to "400 ms from now"
	// must name the same sample: one through Unreal's clock, one through the engine's.
	const double A = FPlatformTime::Seconds();
	const int64 Host = UBwaStatics::GetHostTimeNs();
	const double B = FPlatformTime::Seconds();
	const int64 ByPlatform = E->DspTimeFramesAtPlatformSeconds((A + B) * 0.5 + 0.4);
	int64 ByHost = 0;
	TestTrue(TEXT("the host-time route"), E->TryDspTimeFramesForHostTime(Host + 400000000ll, ByHost));
	TestTrue(*FString::Printf(TEXT("within 5 ms: %lld against %lld"), ByPlatform, ByHost), FMath::Abs(ByPlatform - ByHost) <= 240);
	TestTrue(TEXT("and it is in the future"), ByHost > E->GetDspTimeFrames() + 4800);

	// A scheduled play lands near that sample, read back through the playhead.
	UBwaEmitterComponent* Em = W.Emitter(Long, false);
	TestTrue(TEXT("scheduled"), Em->PlayAtHostTime(Host + 400000000ll));
	TestEqual(TEXT("silent until then"), Em->GetPlayheadFrames(), (int64)0);
	if (!TestTrue(TEXT("it starts"), WaitWall(W, [&]() { return Em->GetPlayheadFrames() > 0; }, 3.0))) return false;
	int64 Start = -1;
	for (int32 Try = 0; Try < 50 && Start < 0; ++Try)
	{
		// The playhead is as of the END of the block the dsp clock names the start of. Read both
		// inside one block, or try again.
		const int64 D0 = E->GetDspTimeFrames();
		const int64 Ph = Em->GetPlayheadFrames();
		if (E->GetDspTimeFrames() == D0) Start = D0 + Block - Ph;
	}
	TestTrue(*FString::Printf(TEXT("started at %lld, scheduled %lld"), Start, ByHost), Start >= 0 && FMath::Abs(Start - ByHost) <= 4 * Block);
	return true;
}
