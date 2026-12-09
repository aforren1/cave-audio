// BwaLifecycleTests.cpp - bring-up order, held plays, teardown, the listener, the room origin and
// the frame hook. The intent of the Unity suite's LifecycleTests, StartOrderTests,
// ListenerBindTests and RoomOriginTests (the engine half), in Unreal's lifecycle.
#include "BwaTestHarness.h"
#include "BwaMinimalOrbit.h"
#include "BwaViews.h"
#include "GameFramework/PlayerController.h"
#include "GameFramework/PlayerState.h"
#include "GameFramework/WorldSettings.h"
#include <limits>
#include "Camera/PlayerCameraManager.h"

using namespace BwaTest;

BWA_TEST(FBwaNativeLoads, "Native.LibraryLoadsAndMatchesTheHeader")
bool FBwaNativeLoads::RunTest(const FString&)
{
	TestTrue(TEXT("bw_audio.dll loaded and passed the ABI check"), UBwaStatics::IsNativeLibraryReady());
	TestEqual(TEXT("the DLL is the header's version"), UBwaStatics::GetNativeVersion(), FBwaNative::VersionString(BWA_VERSION));
	TestTrue(TEXT("the host clock runs"), UBwaStatics::GetHostTimeNs() > 0);
	// Relative paths resolve under the content folder, absolute ones pass through untouched.
	TestTrue(TEXT("relative"), UBwaStatics::ResolveAssetPath(TEXT("sfx/a.wav")).EndsWith(TEXT("/Content/BwAudio/sfx/a.wav")));
	TestEqual(TEXT("absolute"), UBwaStatics::ResolveAssetPath(TEXT("C:/tmp/a.wav")), FString(TEXT("C:/tmp/a.wav")));
	TestEqual(TEXT("empty"), UBwaStatics::ResolveAssetPath(FString()), FString());
	return true;
}

// The decision to turn Unreal's own audio off, asked for every case. The effect on a real process
// is the runner's to check (the cluster probe and the packaged game are launched without
// -nosound): this process is an editor, where the plugin must leave Unreal's audio alone.
BWA_TEST(FBwaUnrealAudioDecision, "Native.UnrealAudioIsTurnedOffInGameProcessesOnly")
bool FBwaUnrealAudioDecision::RunTest(const FString&)
{
	TestTrue(TEXT("a game process with a plain command line"), FBwaNative::WantsUnrealAudioOff(false, false, TEXT("Project.uproject -game -log"), true));
	TestTrue(TEXT("an empty command line"), FBwaNative::WantsUnrealAudioOff(false, false, TEXT(""), true));
	TestFalse(TEXT("never the editor"), FBwaNative::WantsUnrealAudioOff(true, false, TEXT("Project.uproject"), true));
	TestFalse(TEXT("not a commandlet"), FBwaNative::WantsUnrealAudioOff(false, true, TEXT("Project.uproject -run=cook"), true));
	TestFalse(TEXT("the setting turns it off"), FBwaNative::WantsUnrealAudioOff(false, false, TEXT("Project.uproject -game"), false));
	TestFalse(TEXT("-nosound has done it already"), FBwaNative::WantsUnrealAudioOff(false, false, TEXT("Project.uproject -game -NoSound"), true));
	TestFalse(TEXT("-enablesound wins"), FBwaNative::WantsUnrealAudioOff(false, false, TEXT("Project.uproject -game -enablesound"), true));
	// A switch that only starts with the same letters is another switch.
	TestTrue(TEXT("-nosoundcues is not -nosound"), FBwaNative::WantsUnrealAudioOff(false, false, TEXT("Project.uproject -game -nosoundcues"), true));
	TestTrue(TEXT("the setting is on by default"), GetDefault<UBwaSettings>()->bTurnOffUnrealAudio);

	// The lever itself. An engine version without this console variable cannot be turned off this
	// way, and the plugin then only warns: find that out here and not on the rig.
	IConsoleVariable* Module = IConsoleManager::Get().FindConsoleVariable(TEXT("au.AudioMixerModuleName"));
	if (!TestNotNull(TEXT("Unreal has the console variable the plugin sets"), Module)) return false;
	TestFalse(TEXT("this editor process was left alone"), FBwaNative::TurnedUnrealAudioOff());
	TestTrue(TEXT("and its audio module is the configured one"), Module->GetString().IsEmpty());
	return true;
}

// The level's own engine comes up before any actor's BeginPlay, so a component that was in the
// level from the start finds it running, whatever order the actors begin in.
BWA_TEST(FBwaLevelEngineFirst, "StartOrder.LevelEngineIsUpBeforeAnyBeginPlay")
bool FBwaLevelEngineFirst::RunTest(const FString&)
{
	FLogCapture Log;
	FWorld W(false);
	// The emitter is spawned BEFORE the engine, so its actor begins play first.
	UBwaEmitterComponent* Em = W.Emitter(Long, true, FVector(200, 0, 150), true);
	UBwaAmbisonicBedComponent* Bed = W.Bed(BedLong, true, true);
	ABwaEngine* E = W.SpawnEngine();
	TestFalse(TEXT("claimed, not decided, before the world begins play"), E->IsDecided());
	TestTrue(TEXT("the subsystem knows it already"), ABwaEngine::GetBwaEngine(W.World) == E);
	TestFalse(TEXT("no native engine yet"), E->IsReady());
	W.BeginPlay();
	TestTrue(TEXT("decided, owns audio, running"), E->IsDecided() && E->OwnsAudio() && E->IsReady());
	TestTrue(TEXT("the emitter auto-played in its own BeginPlay"), Em->IsPlaying());
	W.Run(3);
	TestTrue(TEXT("the bed plays"), Bed->GetPlayheadFrames() > 0);
	TestEqual(TEXT("one bring-up"), Log.Count(TEXT("[bw_audio] started")), 1);
	TestEqual(TEXT("clean log"), Log.Problems(), FString());
	return true;
}

// A component that began play before a late engine waits for it, and plays when it arrives.
BWA_TEST(FBwaLateEngine, "StartOrder.ComponentBeforeALateEngineWaitsForIt")
bool FBwaLateEngine::RunTest(const FString&)
{
	FWorld W;
	UBwaAmbisonicBedComponent* Bed = W.Bed(BedLong, true, true);
	UBwaEmitterComponent* Em = W.Emitter(Long, true, FVector(200, 0, 150), true);
	W.Tick(3);
	TestFalse(TEXT("nothing plays with no engine"), Em->IsPlaying());
	W.SpawnEngine();
	TestTrue(TEXT("the waiting emitter was told and auto-played"), Em->IsPlaying());
	W.Run(3);
	TestTrue(TEXT("the waiting bed plays"), Bed->GetPlayheadFrames() > 0);
	return true;
}

// Plays made while an engine is claimed and about to start are held, and run at the end of its
// bring-up. The window is real for a streamed-in level, whose actors begin play one by one. Here
// it is staged: the engine is finished with Auto Start off (claimed, not started), then Auto
// Start is turned on, which is the state it is in between its claim and its own BeginPlay.
BWA_TEST(FBwaHeldPlays, "StartOrder.PlaysBeforeTheBringUpAreHeld")
bool FBwaHeldPlays::RunTest(const FString&)
{
	FWorld W;
	ABwaEngine* E = W.SpawnEngine([](ABwaEngine& X) { X.bAutoStart = false; });
	UBwaEmitterComponent* Played = W.Emitter(Short, false);
	UBwaEmitterComponent* Auto = W.Emitter(Long, true, FVector(200, 0, 150), true);     // auto-play, then a held Stop
	UBwaEmitterComponent* Replaced = W.Emitter(Long, false, FVector(200, 0, 150), true); // a held Play replaces the auto-play
	UBwaEmitterComponent* Gone = W.Emitter(Short, false);
	int32 Finished = 0, ReplacedFinished = 0, GoneFinished = 0;
	Bind(Played->OnFinished, Finished);
	Bind(Replaced->OnFinished, ReplacedFinished);
	Bind(Gone->OnFinished, GoneFinished);

	// Not held while the engine does not start by itself: the call is the no-op it is with no engine.
	Played->Play();
	E->bAutoStart = true;
	Played->Play();
	Auto->Stop();
	Replaced->Play(Short);
	Gone->Play();
	Gone->GetOwner()->Destroy();        // a held call whose component is gone is dropped
	TestFalse(TEXT("nothing yet"), E->IsDecided() || Played->IsPlaying());
	E->StartNow();
	TestTrue(TEXT("running"), E->IsReady());
	TestTrue(TEXT("the held play ran"), Played->IsPlaying());
	W.Render(2);                        // a stop is read back once a block has run it
	TestFalse(TEXT("the held stop came after the auto-play"), Auto->IsPlaying());
	W.RunUntil([&]() { return Finished > 0 && ReplacedFinished > 0; }, 30);
	TestEqual(TEXT("the held play finished once, not twice"), Finished, 1);
	// 256 ms, not the 2 s auto-play it replaced.
	TestEqual(TEXT("the replacing play is the one that ran"), ReplacedFinished, 1);
	TestEqual(TEXT("the dropped call never played"), GoneFinished, 0);
	return true;
}

BWA_TEST(FBwaEarlyCalls, "StartOrder.EngineCallsBeforeTheBringUpWarnOnce")
bool FBwaEarlyCalls::RunTest(const FString&)
{
	FLogCapture Log;
	FWorld W;
	ABwaEngine* E = W.SpawnEngine([](ABwaEngine& X) { X.bAutoStart = false; });
	E->SetPaused(true);                 // standing state: kept, and applied at the start
	TestFalse(TEXT("a load before the bring-up fails"), E->Preload(Short));
	E->SetGroupGain(0, 0.5f);
	E->StopAll();
	TestEqual(TEXT("one warning for the three"), Log.Count(TEXT("before the engine's bring-up")), 1);
	E->StartNow();
	const bwa_engine* Handle = E->GetHandle();
	E->StartNow();                      // runs once
	TestTrue(TEXT("the second StartNow did nothing"), E->GetHandle() == Handle && Log.Count(TEXT("[bw_audio] started")) == 1);
	TestTrue(TEXT("a load after it works"), E->Preload(Short));
	TestEqual(TEXT("no further warning"), Log.Count(TEXT("before the engine's bring-up")), 1);

	// The pause set before the start reached the engine: the playhead holds.
	UBwaEmitterComponent* Em = W.Emitter(Long, true);
	Em->Play();
	W.Run(5);
	const int64 Held = Em->GetPlayheadFrames();
	W.Run(5);
	TestEqual(TEXT("paused from the first block"), Em->GetPlayheadFrames(), Held);
	E->SetPaused(false);
	W.Run(5);
	TestTrue(TEXT("and resumes"), Em->GetPlayheadFrames() > Held + 4800);
	return true;
}

BWA_TEST(FBwaDuplicateEngine, "StartOrder.SecondEngineStaysInert")
bool FBwaDuplicateEngine::RunTest(const FString&)
{
	AddExpectedError(TEXT("a second BwAudio Engine"), EAutomationExpectedErrorFlags::Contains, 1);
	FWorld W;
	ABwaEngine* First = W.SpawnEngine();
	AActor* Origin = W.SpawnActor(FVector(100, 200, 0), FRotator(0, 90, 0));
	ABwaEngine* Second = W.SpawnEngine([&](ABwaEngine& X) { X.RoomOrigin = Origin; });
	TestTrue(TEXT("the first still runs"), First->IsReady() && ABwaEngine::GetBwaEngine(W.World) == First);
	TestFalse(TEXT("the second never decided"), Second->IsDecided() || Second->IsReady());
	Second->StartNow();
	TestFalse(TEXT("StartNow on it does nothing"), Second->IsReady());
	W.Tick(2);
	TestTrue(TEXT("and it did not take the registration"), UBwaSubsystem::Get(W.World)->GetRoomFrame().IsIdentity());
	Second->Destroy();
	W.Tick(1);
	TestTrue(TEXT("destroying it leaves the first alone"), First->IsReady());
	return true;
}

// Teardown: ending play destroys the native engine, and a component that outlives its engine
// never touches the old handles. A second engine in the same world mints colliding ones.
BWA_TEST(FBwaTeardown, "Lifecycle.EngineGoneThenAnotherIsSafe")
bool FBwaTeardown::RunTest(const FString&)
{
	FLogCapture Log;
	FWorld W;
	ABwaEngine* First = W.SpawnEngine();
	UBwaEmitterComponent* Em = W.Emitter(Long, true, FVector(200, 0, 150), true);
	UBwaPushEmitterComponent* Push = W.AddComponent<UBwaPushEmitterComponent>(W.SpawnActor());
	UBwaAmbisonicBedComponent* Bed = W.Bed(BedLong, true, true);
	W.Run(3);
	TestTrue(TEXT("playing"), Em->IsPlaying() && Bed->IsPlaying() && Push->GetPushSpace() > 0);
	const uint32 OldHandle = Em->GetNativeHandle();

	First->Destroy();
	TestFalse(TEXT("the engine is down"), First->IsReady());
	TestTrue(TEXT("no engine in the world"), ABwaEngine::GetBwaEngine(W.World) == nullptr);
	TestTrue(TEXT("components forgot their handles"), Em->GetNativeHandle() == 0 && Bed->GetNativeHandle() == 0);
	TestFalse(TEXT("and are silent no-ops"), Em->IsPlaying() || Bed->IsPlaying());
	Em->Stop(); Em->SetGain(0.5f); Bed->Stop(); Push->PushEnd();
	TestEqual(TEXT("a push into nothing accepts nothing"), Push->Push({ 0.f, 0.f }), 0);
	W.Tick(3);

	W.Engine = nullptr;
	ABwaEngine* Second = W.SpawnEngine();
	TestTrue(TEXT("a new engine runs"), Second->IsReady());
	TestTrue(TEXT("the emitter re-created its voice and auto-played again"), Em->IsPlaying() && Em->GetNativeHandle() != 0);
	TestEqual(TEXT("a fresh engine mints the same handle value, which is why the old one had to be forgotten"), Em->GetNativeHandle(), OldHandle);
	W.Run(3);
	TestTrue(TEXT("the bed too"), Bed->GetPlayheadFrames() > 0);
	TestEqual(TEXT("clean log"), Log.Problems(), FString());
	return true;
}

BWA_TEST(FBwaComponentFields, "Lifecycle.FieldsSetBeforeRegisterAreTheOnesThatPlay")
bool FBwaComponentFields::RunTest(const FString&)
{
	FLogCapture Log;
	FWorld W;
	W.SpawnEngine();
	int32 Finished = 0;
	UBwaEmitterComponent* Em = W.AddComponent<UBwaEmitterComponent>(W.SpawnActor(FVector(200, 0, 150)), [](UBwaEmitterComponent& C)
	{
		C.Clip = Short; C.bLoop = false; C.Gain = 0.25f; C.Pitch = 1.5f; C.Priority = 200; C.Group = 3; C.bDoppler = true; C.bGlide = true;
		C.Directivity = EBwaDirectivity::Cardioid; C.DirectivityPower = 2.f;
	});
	Bind(Em->OnFinished, Finished);
	bwa_source_desc D;
	TestTrue(TEXT("the engine has the source"), Em->GetEngineDesc(D));
	TestTrue(TEXT("gain, pitch, priority, group"), D.gain == 0.25f && D.pitch == 1.5f && D.priority == 200 && D.group == 3u);
	TestTrue(TEXT("doppler and a cardioid of power 2"), D.doppler && D.directivity_weight == 0.5f && D.directivity_power == 2.f);
	TestTrue(TEXT("glide set before the register rides the create"), D.glide);
	TestTrue(TEXT("it finishes"), W.RunUntil([&]() { return Finished > 0; }, 40));

	// Defaults are silent, and say nothing.
	UBwaEmitterComponent* Quiet = W.AddComponent<UBwaEmitterComponent>(W.SpawnActor());
	TestTrue(TEXT("glide is off by default, in the property and in the stored desc"), !Quiet->bGlide && Quiet->GetEngineDesc(D) && !D.glide);
	UBwaAmbisonicBedComponent* QuietBed = W.AddComponent<UBwaAmbisonicBedComponent>(W.SpawnActor());
	W.Run(5);
	TestFalse(TEXT("an empty clip plays nothing"), Quiet->IsPlaying() || QuietBed->GetPlayheadFrames() > 0);

	// A preset fills the properties and the engine in one call, and is the reset.
	Em->ApplyPreset(EBwaSourceKind::Default);
	TestTrue(TEXT("the reset reached the properties"), Em->Gain == 1.f && Em->Priority == 128 && !Em->bDoppler && !Em->bGlide);
	TestTrue(TEXT("and the stored desc"), Em->GetEngineDesc(D) && D.gain == 1.f && D.priority == 128 && !D.doppler && !D.glide);

	// SetGlide is the live path. GetEngineDesc reads bwa_source_get_desc, the desc the engine
	// stores on the control thread, so this fails on a setter that stores the property and makes
	// no call, and not on a call that never reaches the voice. Nothing here renders: what glide
	// does to the audio is pinned in the native, Python, MATLAB, Unity, Godot and web suites.
	Em->SetGlide(true);
	TestTrue(TEXT("SetGlide(true) reached the property and the stored desc"), Em->bGlide && Em->GetEngineDesc(D) && D.glide);
	Em->SetGlide(false);
	TestTrue(TEXT("SetGlide(false) too"), !Em->bGlide && Em->GetEngineDesc(D) && !D.glide);
	TestEqual(TEXT("clean log"), Log.Problems(), FString());
	return true;
}

BWA_TEST(FBwaAbsoluteClip, "Lifecycle.AbsoluteClipPathPlays")
bool FBwaAbsoluteClip::RunTest(const FString&)
{
	const FString Full = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("bwa_test_generated.wav"));
	WriteTone(Full, ShortFrames, 1);
	TestFalse(TEXT("the path is absolute"), FPaths::IsRelative(Full));
	FWorld W;
	W.SpawnEngine();
	UBwaEmitterComponent* Em = W.Emitter(*Full, false);
	int32 Finished = 0;
	Bind(Em->OnFinished, Finished);
	Em->Play();
	TestTrue(TEXT("it plays to its end"), W.RunUntil([&]() { return Finished > 0; }, 40));
	TestEqual(TEXT("its length is the file's"), W.Engine->GetClipFrames(Full), (int64)ShortFrames);
	return true;
}

// ---- the frame hook -----------------------------------------------------------------------------

// The push runs after every tick group and after the camera manager's update. An actor that moves
// in the LAST tick group, and a player camera that follows it, must both be in the commit of the
// same frame. A hook in any tick group would read one of them a frame late.
BWA_TEST(FBwaTickOrder, "Frame.PushRunsAfterTheLastTickGroupAndTheCameraUpdate")
bool FBwaTickOrder::RunTest(const FString&)
{
	FWorld W;
	ABwaEngine* E = W.SpawnEngine([](ABwaEngine& X) { X.Listener = nullptr; X.bListenerFromPlayerCamera = true; });
	APlayerController* Pc = W.World->SpawnActor<APlayerController>();
	if (!TestNotNull(TEXT("a player camera manager"), Pc->PlayerCameraManager.Get())) return false;
	// This controller has no local player, and a camera manager only updates for one unless told
	// otherwise. Without this line the camera never moves and the check below is vacuous.
	Pc->PlayerCameraManager->bUseClientSideCameraUpdates = false;
	AActor* Mover = W.SpawnActor(FVector(0, 0, 150));
	Pc->SetViewTarget(Mover);
	// The mover steps inside UWorld::Tick, in TG_LastDemotable. There is nothing later.
	struct FStep : public FTickFunction
	{
		AActor* Target = nullptr;
		virtual void ExecuteTick(float, ELevelTick, ENamedThreads::Type, const FGraphEventRef&) override { Target->AddActorWorldOffset(FVector(100, 0, 0)); }
		virtual FString DiagnosticMessage() override { return TEXT("BwaTestStep"); }
	} Step;
	Step.Target = Mover;
	Step.TickGroup = TG_LastDemotable;
	Step.bCanEverTick = true;
	Step.RegisterTickFunction(W.World->PersistentLevel);

	bool bOk = true;
	for (int32 i = 1; i <= 4; ++i)
	{
		W.Tick(1);
		W.Render(1);        // the committed pose is read back once a block has rendered with it
		const FVector Want = FBwaRoomFrame().Pos(Mover->GetActorLocation());
		// The camera manager updates BEFORE TG_LastDemotable, so the camera is one step behind the
		// mover within the frame. The listener must be exactly where the camera is NOW.
		const FVector Camera = FBwaRoomFrame().Pos(Pc->PlayerCameraManager->GetCameraLocation());
		bOk &= Near(W.ListenerRoom(), Camera, 1e-3);
		TestTrue(TEXT("the camera follows its target, one step behind the last tick group"), Near(Camera, FVector(0, 1.5, (double)(i - 1)), 1e-3));
		TestTrue(TEXT("the mover moved this frame"), Near(Want, FVector(0, 1.5, (double)i)));
	}
	TestTrue(TEXT("the listener is this frame's camera"), bOk);

	// And after the last tick group: following the mover itself, the listener is where the mover
	// is at the END of the frame, not where it was when the tick groups started.
	E->SetListenerComponent(Mover->GetRootComponent());
	for (int32 i = 5; i <= 7; ++i)
	{
		W.Tick(1);
		W.Render(1);
		TestTrue(TEXT("the listener is the mover after its last-tick-group step"), Near(W.ListenerRoom(), FVector(0, 1.5, (double)i), 1e-3));
	}
	Step.UnRegisterTickFunction();
	return true;
}

BWA_TEST(FBwaPausedWorld, "Frame.PausedWorldStillCommitsAndDrains")
bool FBwaPausedWorld::RunTest(const FString&)
{
	FWorld W;
	W.SpawnEngine();
	APlayerState* Pauser = W.World->SpawnActor<APlayerState>();
	UBwaEmitterComponent* Em = W.Emitter(SubFrame, false);
	int32 Finished = 0;
	Bind(Em->OnFinished, Finished);
	W.Run(2);
	W.World->GetWorldSettings()->SetPauserPlayerState(Pauser);      // the world ticks no actors
	Em->Play();
	W.Render(4);
	W.Tick(1);
	TestEqual(TEXT("the end still arrives while paused"), Finished, 1);
	TestTrue(TEXT("the world was paused"), W.World->IsPaused());
	W.World->GetWorldSettings()->SetPauserPlayerState(nullptr);
	return true;
}

// ---- the listener -------------------------------------------------------------------------------

BWA_TEST(FBwaListenerFollows, "Listener.FollowsTheActorThroughTheRegistration")
bool FBwaListenerFollows::RunTest(const FString&)
{
	FLogCapture Log;
	FWorld W(false);
	AActor* Origin = W.SpawnActor(FVector(200, 100, 0), FRotator(0, 90, 0), TEXT("bwa_test_origin"));
	AActor* Head = W.SpawnActor(FVector(200, 200, 150), FRotator::ZeroRotator, TEXT("bwa_test_head"));
	ABwaEngine* E = W.SpawnEngine([&](ABwaEngine& X) { X.RoomOrigin = Origin; X.Listener = Head; });
	W.BeginPlay();
	W.Run(2);
	// 1 m to the world's right of an origin that faces world right: 1 m ahead in the room.
	TestTrue(TEXT("room position"), Near(W.ListenerRoom(), FVector(0, 1.5, 1), 1e-3));
	FVector P; FQuat Q;
	E->GetListenerPoseRoom(P, Q);
	TestTrue(TEXT("an unrotated head faces room left under that origin"), Near(Q.RotateVector(FVector(0, 0, 1)), FVector(1, 0, 0), 1e-3));
	TestEqual(TEXT("one registration line"), Log.Count(TEXT("[bw_audio] registration: ")), 1);
	TestEqual(TEXT("it names the origin and the head's room position"),
		Log.Count(TEXT("Room Origin 'bwa_test_origin' at world (200.000, 100.000, 0.000) cm, yaw 90.0 deg; listener 'bwa_test_head' at room (")), 1);
	Head->SetActorLocation(FVector(100, 100, 120));
	W.Run(2);
	TestTrue(TEXT("it follows"), Near(W.ListenerRoom(), FVector(-1, 1.2, 0), 1e-3));
	return true;
}

BWA_TEST(FBwaListenerLateBound, "Listener.TagAndProviderBindLate")
bool FBwaListenerLateBound::RunTest(const FString&)
{
	FLogCapture Log;
	FWorld W;
	int32 Asked = 0;
	USceneComponent* Provided = nullptr;
	FBwaCluster::ListenerProvider = [&](UWorld*) { ++Asked; return Provided; };
	FBwaTestSeams::ListenerSearchWarnSeconds = 0.3;
	ABwaEngine* E = W.SpawnEngine([](ABwaEngine& X) { X.Listener = nullptr; X.ListenerTag = TEXT("bwa_test_late_head"); });
	W.Run(3);
	TestTrue(TEXT("nothing bound, and it was asked"), E->GetBoundListener() == nullptr && Asked > 0);
	TestEqual(TEXT("no start warning while something is expected"), Log.Count(TEXT("there is no listener")), 0);
	TestEqual(TEXT("the registration line says so"), Log.Count(TEXT("no listener yet")), 1);

	// The search is on a timer, four times a second, not every frame.
	const int32 Searches = E->GetListenerSearches();
	W.Tick(20);
	TestTrue(TEXT("twenty frames in a few milliseconds add at most one search"), E->GetListenerSearches() <= Searches + 1);

	// Nothing turns up: one warning, and the search slows down.
	TestTrue(TEXT("warns once"), W.WaitUntil([&]() { return Log.Count(TEXT("no listener after")) > 0; }, 3.0));
	TestEqual(TEXT("it names both routes"), Log.Count(TEXT("FBwaCluster::ListenerProvider returns null and no actor has the tag 'bwa_test_late_head'")), 1);

	// The tagged actor appears: bound, and followed.
	AActor* Tagged = W.SpawnActor(FVector(-25, 50, 140), FRotator::ZeroRotator, TEXT("tagged_head"));
	Tagged->Tags.Add(TEXT("bwa_test_late_head"));
	TestTrue(TEXT("binds by tag"), W.WaitUntil([&]() { return E->GetBoundListener() == Tagged->GetRootComponent(); }, 3.0));
	W.Run(2);
	TestTrue(TEXT("follows it"), Near(W.ListenerRoom(), FVector(-0.5, 1.4, -0.25), 1e-3));
	TestEqual(TEXT("the bind is logged with its room position"), Log.Count(TEXT("listener 'tagged_head' at room (-0.500, 1.400, -0.250)")), 1);
	const int32 After = E->GetListenerSearches();
	FPlatformProcess::Sleep(0.3f);
	W.Run(3);
	TestEqual(TEXT("no more searching once bound"), E->GetListenerSearches(), After);
	TestEqual(TEXT("still one warning"), Log.Count(TEXT("no listener after")), 1);

	// The bound head dies: the search starts again, and the provider wins over the tag.
	AActor* Other = W.SpawnActor(FVector(50, -25, 160));
	Other->Tags.Add(TEXT("bwa_test_late_head"));
	AActor* ProvidedHead = W.SpawnActor(FVector(100, 75, 120));
	Provided = ProvidedHead->GetRootComponent();
	Tagged->Destroy();
	TestTrue(TEXT("re-binds to the provider's head"), W.WaitUntil([&]() { return E->GetBoundListener() == Provided; }, 3.0));
	W.Run(2);
	TestTrue(TEXT("and follows that one"), Near(W.ListenerRoom(), FVector(-0.75, 1.2, 1), 1e-3));
	return true;
}

BWA_TEST(FBwaListenerNone, "Listener.NothingToFollowWarnsAtStart")
bool FBwaListenerNone::RunTest(const FString&)
{
	FLogCapture Log;
	FWorld W;
	ABwaEngine* E = W.SpawnEngine([](ABwaEngine& X) { X.Listener = nullptr; });
	TestEqual(TEXT("the start warning"), Log.Count(TEXT("Feed Listener is on but there is no listener")), 1);
	W.Run(5);
	TestEqual(TEXT("and no search"), E->GetListenerSearches(), 0);
	return true;
}

BWA_TEST(FBwaListenerFar, "Listener.FarFromTheArrayWarnsOnce")
bool FBwaListenerFar::RunTest(const FString&)
{
	FLogCapture Log;
	FWorld W;
	AActor* Head = W.SpawnActor(FVector(1200, 0, 150));         // the default grid spans +/- 1.5 m
	ABwaEngine* E = W.SpawnEngine([&](ABwaEngine& X) { X.Listener = Head; });
	W.Run(10);
	TestEqual(TEXT("no warning before the head first moves"), Log.Count(TEXT("outside")), 0);
	Head->AddActorWorldOffset(FVector(50, 0, 0));
	W.Run(10);
	TestEqual(TEXT("one warning for the excursion"), Log.Count(TEXT("outside the speaker array's bounding box")), 1);
	TestTrue(TEXT("engine still runs"), E->IsReady());
	return true;
}

// ---- the room origin ----------------------------------------------------------------------------

BWA_TEST(FBwaOriginFollowed, "RoomOrigin.EngineFollowsItAndReleasesOnDestroy")
bool FBwaOriginFollowed::RunTest(const FString&)
{
	FLogCapture Log;
	FWorld W;
	UBwaSubsystem* Sub = UBwaSubsystem::Get(W.World);
	ABwaEngine* E = W.SpawnEngine();
	W.Tick(1);
	TestTrue(TEXT("no origin: identity"), Sub->GetRoomFrame().IsIdentity());
	AActor* Origin = W.SpawnActor(FVector(200, 100, 0), FRotator(0, 180, 0));
	E->RoomOrigin = Origin;
	W.Tick(1);
	TestTrue(TEXT("applied on the next frame"), Near(Sub->GetRoomFrame().Pos(FVector(300, 100, 0)), FVector(0, 0, -1)));
	const int32 Rev = Sub->GetRoomRevision();
	W.Tick(3);
	TestEqual(TEXT("a still origin is not a change"), Sub->GetRoomRevision(), Rev);
	Origin->SetActorLocation(FVector(200, 500, 0));
	W.Tick(1);
	TestTrue(TEXT("a moved origin is followed"), Near(Sub->GetRoomFrame().Pos(FVector(200, 500, 0)), FVector::ZeroVector) && Sub->GetRoomRevision() == Rev + 1);
	Origin->SetActorScale3D(FVector(2, 2, 2));
	Origin->SetActorLocation(FVector(200, 500, 10));
	W.Tick(1);
	TestEqual(TEXT("a scaled origin warns once"), Log.Count(TEXT("The scale is ignored")), 1);
	Origin->Destroy();
	W.Tick(2);
	TestEqual(TEXT("a lost origin warns once"), Log.Count(TEXT("Room Origin is gone")), 1);
	TestTrue(TEXT("and the last registration is kept"), Near(Sub->GetRoomFrame().Pos(FVector(200, 500, 10)), FVector::ZeroVector));
	E->Destroy();
	TestTrue(TEXT("the registration dies with the engine"), Sub->GetRoomFrame().IsIdentity());
	return true;
}

BWA_TEST(FBwaOriginBeforeStart, "RoomOrigin.AppliedAtTheClaimBeforeTheBringUp")
bool FBwaOriginBeforeStart::RunTest(const FString&)
{
	FWorld W(false);
	AActor* Origin = W.SpawnActor(FVector(200, 100, 0), FRotator(0, 90, 0));
	ABwaEngine* E = W.SpawnEngine([&](ABwaEngine& X) { X.RoomOrigin = Origin; });
	TestFalse(TEXT("not decided"), E->IsDecided());
	TestTrue(TEXT("registered already"), Near(UBwaSubsystem::Get(W.World)->GetRoomFrame().Pos(FVector(200, 200, 0)), FVector(0, 0, 1)));
	return true;
}

// A bed's yaw is in scene terms and follows the origin: 0 puts the field's front along world +X.
// The fixture is a plane wave from the field's front, so the speakers on that side of the default
// grid (nine at room z = +1.5, nine at -1.5) carry more of it.
BWA_TEST(FBwaBedYaw, "RoomOrigin.BedYawIsInSceneTermsAndFollowsTheOrigin")
bool FBwaBedYaw::RunTest(const FString&)
{
	FWorld W;
	AActor* Origin = W.SpawnActor(FVector::ZeroVector, FRotator(0, 180, 0));
	ABwaEngine* E = W.SpawnEngine([&](ABwaEngine& X) { X.RoomOrigin = Origin; });
	UBwaAmbisonicBedComponent* Bed = W.Bed(BedFront, true, true);
	auto Sides = [&](int32 Axis, double& Plus, double& Minus)
	{
		// The orientation glides at about one turn a second: let it settle, then average.
		W.Run(60);
		const TArray<FVector> Xyz = E->GetSpeakerPositionsRoom();
		Plus = Minus = 0.0;
		for (int32 f = 0; f < 20; ++f)
		{
			W.Run(1);
			const TArray<float> Lv = E->GetBusLevels();
			for (int32 i = 0; i < Xyz.Num() && i < Lv.Num(); ++i)
			{
				if (Xyz[i][Axis] > 0.5) Plus += Lv[i]; else if (Xyz[i][Axis] < -0.5) Minus += Lv[i];
			}
		}
		return Plus + Minus > 0.0;
	};
	double Front, Back, Left, Rt;
	TestTrue(TEXT("the bed is audible"), Sides(2, Front, Back));
	TestTrue(TEXT("origin turned around: the field's front is room back"), Back > 1.5 * Front);
	Origin->SetActorRotation(FRotator::ZeroRotator);
	Sides(2, Front, Back);
	TestTrue(TEXT("origin level with the world: room front"), Front > 1.5 * Back);
	Origin->SetActorRotation(FRotator(0, 90, 0));
	Sides(0, Left, Rt);
	TestTrue(TEXT("origin facing world right: world +X is room left (+x)"), Left > 1.5 * Rt);
	// And the bed's own yaw turns right for a positive angle, like FRotator::Yaw.
	Origin->SetActorRotation(FRotator::ZeroRotator);
	Bed->SetOrientationDegrees(90.f, 0.f, 0.f);
	Sides(0, Left, Rt);
	TestTrue(TEXT("bed yaw +90: the front is room right (-x)"), Rt > 1.5 * Left);
	return true;
}

// ---- the minimal example ------------------------------------------------------------------------

BWA_TEST(FBwaMinimalOrbitTest, "Sample.MinimalOrbitSelfCheck")
bool FBwaMinimalOrbitTest::RunTest(const FString&)
{
	// The stimulus is the reference one: a 12000-frame period, a 96-frame burst, -12 dBFS at the
	// crest, silence after it.
	const TArray<float> P = ABwaMinimalOrbit::ClickPeriod(48000);
	TestEqual(TEXT("period"), P.Num(), 12000);
	float Peak = 0.f;
	int32 LastNonZero = 0;
	for (int32 i = 0; i < P.Num(); ++i) { Peak = FMath::Max(Peak, FMath::Abs(P[i])); if (P[i] != 0.f) LastNonZero = i; }
	TestTrue(TEXT("-12 dBFS peak"), FMath::IsNearlyEqual(Peak, 0.251189f, 1e-6f));
	TestTrue(TEXT("a 2 ms burst"), LastNonZero < 96 && LastNonZero > 80);
	// The first sample of the reference: the LCG's first state, under a Hann window that starts at 0.
	TestEqual(TEXT("the window starts at zero"), P[0], 0.f);

	FWorld W;
	ABwaMinimalOrbit* Orbit = W.World->SpawnActorDeferred<ABwaMinimalOrbit>(ABwaMinimalOrbit::StaticClass(), FTransform::Identity);
	Orbit->LapSeconds = 1.f;            // 30 frames at the harness frame time
	Orbit->SpawnedEngineSink = EBwaSink::Manual;    // the sample's default is the real output: not from a test
	Orbit->FinishSpawning(FTransform::Identity);
	ABwaEngine* E = ABwaEngine::GetBwaEngine(W.World);
	if (!TestNotNull(TEXT("the sample spawned its own engine"), E)) return false;
	W.Engine = E;
	TestTrue(TEXT("binaural, running"), E->IsReady() && E->GetActiveProfile() == EBwaProfile::Binaural);

	int32 Finished = 0;
	Bind(Orbit->Emitter->OnFinished, Finished);
	TestTrue(TEXT("starts in front"), Near(Orbit->RoomPositionAt(0.0), FVector(0, 1.5, 2)));
	TestTrue(TEXT("a quarter lap later it is at the LEFT ear (+x)"), Near(Orbit->RoomPositionAt(0.25), FVector(2, 1.5, 0), 1e-6));
	TestTrue(TEXT("then behind"), Near(Orbit->RoomPositionAt(0.5), FVector(0, 1.5, -2), 1e-6));

	float OutPeak = 0.f;
	for (int32 f = 0; f < 15; ++f)
	{
		W.Tick(1);
		for (int32 b = 0; b < 6; ++b)
		{
			uint32 Ch = 0, N = 0;
			const float* Out = E->RenderBlock(1, &Ch, &N);
			for (uint32 i = 0; Out && i < Ch * N; ++i) OutPeak = FMath::Max(OutPeak, FMath::Abs(Out[i]));
		}
	}
	TestTrue(TEXT("the head is at room (0, 1.5, 0)"), Near(W.ListenerRoom(), FVector(0, 1.5, 0), 1e-3));
	TestTrue(TEXT("the emitter is on the orbit, in Unreal space"), Near(FBwaRoomFrame().Pos(Orbit->Emitter->GetComponentLocation()), Orbit->RoomPositionAt(Orbit->GetOrbitTime() - FrameDt), 1e-3));
	TestTrue(TEXT("whole periods were pushed"), Orbit->GetFramesPushed() >= 12000 && Orbit->GetFramesPushed() % 12000 == 0);
	TestTrue(TEXT("the click reaches the stereo output"), OutPeak > 0.01f);
	TestTrue(TEXT("the lap ends"), W.RunUntil([&]() { return Orbit->IsDone(); }, 60));
	TestTrue(TEXT("and the voice ends once the ring drains"), W.RunUntil([&]() { return Finished > 0; }, 400, 12));
	TestEqual(TEXT("once"), Finished, 1);
	return true;
}

// The frame time is OPT-IN: with nothing set, a commit carries none. A provider is an opt-in by
// itself, whatever the switch says.
// NOT covered, here or in the next test: WHICH commit was made. GetLastFrameTime is ABwaEngine's
// own record of the time it computed, so an engine that made the other bwa_commit would pass all
// of this. Nothing public tells the two commits apart without rendered audio (only a Doppler
// source's pitch hears the time), and no call was added for a test's sake. The call site is one
// branch in ABwaEngine's pump (BwaEngine.cpp).
BWA_TEST(FBwaFrameTimeDefault, "Frame.CommitCarriesNoTimeByDefault")
bool FBwaFrameTimeDefault::RunTest(const FString&)
{
	FWorld W;
	ABwaEngine* E = W.SpawnEngine();
	TestFalse(TEXT("the switch defaults to off"), E->bStampFrameTime);
	TestTrue(TEXT("no provider by default"), !FBwaCluster::FrameTimeProvider);
	W.Run(3);
	TestTrue(TEXT("by default a commit carries no time"), FMath::IsNaN(E->GetLastFrameTime()));

	FBwaCluster::FrameTimeProvider = [](UWorld*) { return 77.25; };
	W.Run(1);
	TestTrue(TEXT("a provider is an opt-in by itself, switch off"), E->GetLastFrameTime() == 77.25);
	FBwaCluster::FrameTimeProvider = nullptr;
	W.Run(1);
	TestTrue(TEXT("provider cleared and the switch off: no time again"), FMath::IsNaN(E->GetLastFrameTime()));
	return true;
}

// The time each frame's commit carries once bStampFrameTime is on (bwa_commit_stamped): the
// world's REAL time, which this harness advances by FrameDt per Tick whatever the dilation, so it
// is checked exactly.
BWA_TEST(FBwaFrameTime, "Frame.CommitCarriesTheFrameTime")
bool FBwaFrameTime::RunTest(const FString&)
{
	FWorld W;
	ABwaEngine* E = W.SpawnEngine();
	TestTrue(TEXT("no commit yet, no time"), FMath::IsNaN(E->GetLastFrameTime()));
	E->bStampFrameTime = true;      // read at every commit, so it takes on the next frame
	W.Run(2);
	const double T0 = E->GetLastFrameTime();
	TestTrue(TEXT("a commit carries the world's real time"), T0 == W.World->GetRealTimeSeconds());

	// Half speed: the game clock slows, the frame time must not.
	W.World->GetWorldSettings()->SetTimeDilation(0.5f);
	const double Game0 = W.World->GetTimeSeconds();
	W.Run(6);
	const double Real = E->GetLastFrameTime() - T0, Game = W.World->GetTimeSeconds() - Game0;
	TestTrue(TEXT("the harness really dilated the game clock"), FMath::IsNearlyEqual(Game, 3.0 * FrameDt, 1e-4));
	TestTrue(TEXT("six frames are six frame steps of real time under a dilation of 0.5"), FMath::IsNearlyEqual(Real, 6.0 * FrameDt, 1e-4));
	W.World->GetWorldSettings()->SetTimeDilation(1.f);

	// The override: a clock of the project's, then off, then back to the built-in clock.
	int32 Asked = 0;
	FBwaCluster::FrameTimeProvider = [&](UWorld*) { ++Asked; return 1234.5; };
	W.Run(2);
	TestTrue(TEXT("the provider's time reaches the commit"), E->GetLastFrameTime() == 1234.5);
	TestEqual(TEXT("asked once per frame"), Asked, 2);
	FBwaCluster::FrameTimeProvider = [](UWorld*) { return std::numeric_limits<double>::quiet_NaN(); };
	W.Run(1);
	TestTrue(TEXT("NaN turns the frame time off"), FMath::IsNaN(E->GetLastFrameTime()));
	FBwaCluster::FrameTimeProvider = nullptr;
	W.Run(1);
	TestTrue(TEXT("and the built-in clock comes back"), E->GetLastFrameTime() == W.World->GetRealTimeSeconds());
	E->bStampFrameTime = false;
	W.Run(1);
	TestTrue(TEXT("the switch off again: no time"), FMath::IsNaN(E->GetLastFrameTime()));
	return true;
}
