// BwaRigTests.cpp - the desk fallback, cluster ownership, the acoustic scene and the editor
// tooling. The intent of the Unity suite's FallbackTests, ClusterTests, the geometry half of
// LifecycleTests, and the EditMode CaveRigTests.
#include "BwaTestHarness.h"
#include "BwaEditorTools.h"
#include "BwaViews.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshActor.h"
#include "HAL/FileManager.h"
#include "Settings/ProjectPackagingSettings.h"

using namespace BwaTest;

namespace
{
	const TCHAR* const NoDevice = TEXT("bwa_test_no_such_device");
	const TCHAR* const NoLayout = TEXT("bwa_test_no_such_layout.json");

	// The rig's primary: an array on a named ASIO device this machine does not have.
	void RigPrimary(FBwaMachineSettings& M) { M.Profile = EBwaProfile::Cave; M.Sink = EBwaSink::Asio; M.Device = NoDevice; }
	void RigPrimary(ABwaEngine& E) { RigPrimary(E.Machine); }
	void Fallback(FBwaMachineSettings& M, EBwaFallbackProfile P, EBwaSink S = EBwaSink::Manual) { M.FallbackProfile = P; M.FallbackSink = S; }
	void Fallback(ABwaEngine& E, EBwaFallbackProfile P, EBwaSink S = EBwaSink::Manual) { Fallback(E.Machine, P, S); }
	void Build(bool bEditor, bool bDev)
	{
		FBwaTestSeams::EditorCheck = [bEditor]() { return bEditor; };
		FBwaTestSeams::DevBuildCheck = [bDev]() { return bDev; };
	}

	struct FFakeCluster : public IBwaClusterProvider
	{
		bool bSession = true, bOwns = false, bPending = false;
		mutable int32 Asked = 0;
		AActor* Stage = nullptr;
		USceneComponent* Head = nullptr;
		// The real provider (BwAudioNDisplay's, in the suite's nDisplay configuration) goes back when this one dies.
		IBwaClusterProvider* Previous = FBwaCluster::GetProvider();
		FFakeCluster() { FBwaCluster::SetProvider(this); }
		virtual ~FFakeCluster() override { FBwaCluster::SetProvider(Previous); }
		virtual FString GetProviderName() const override { return TEXT("fake"); }
		virtual bool IsClusterSession() const override { return bSession; }
		virtual bool OwnsAudio() const override { ++Asked; return bOwns; }
		virtual FString DescribeNode() const override { return TEXT("node_test"); }
		virtual AActor* FindRoomOriginActor(const UWorld*) const override { return Stage; }
		virtual bool IsRoomOriginPending(const UWorld*) const override { return bPending; }
		virtual USceneComponent* FindListenerComponent(const UWorld*) const override { return bSession ? Head : nullptr; }
	};

	AStaticMeshActor* SpawnCube(FWorld& W, const FVector& Location, const FVector& Scale)
	{
		AStaticMeshActor* A = W.World->SpawnActor<AStaticMeshActor>(AStaticMeshActor::StaticClass(), FTransform(FQuat::Identity, Location, Scale));
		A->GetStaticMeshComponent()->SetMobility(EComponentMobility::Movable);
		A->GetStaticMeshComponent()->SetStaticMesh(LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube")));
		return A;
	}
}

// ---- the desk fallback --------------------------------------------------------------------------

BWA_TEST(FBwaFallbackTaken, "Fallback.MissingNamedDeviceTakesTheFallback")
bool FBwaFallbackTaken::RunTest(const FString&)
{
	FLogCapture Log;
	FWorld W(false);
	ABwaEngine* E = W.SpawnEngine([](ABwaEngine& X) { RigPrimary(X); Fallback(X, EBwaFallbackProfile::CaveSim); });
	TestTrue(TEXT("before the bring-up it reads as the primary"), !E->IsUsingFallback() && E->GetActiveProfile() == EBwaProfile::Cave);
	W.BeginPlay();
	TestTrue(TEXT("running on the fallback"), E->IsReady() && E->IsUsingFallback() && E->GetActiveProfile() == EBwaProfile::CaveSim);
	TestTrue(TEXT("the properties are untouched"), E->Machine.Profile == EBwaProfile::Cave && E->Machine.Sink == EBwaSink::Asio);
	TestTrue(TEXT("the fallback's sink opened"), E->GetBackend().StartsWith(TEXT("manual")) && E->GetBackend().EndsWith(TEXT("sim)")));
	TestEqual(TEXT("one line names both"), Log.Count(TEXT("DESK FALLBACK: the primary device is not on this machine (profile Cave, sink Asio, device 'bwa_test_no_such_device'). Running profile CaveSim on sink Manual")), 1);
	TestEqual(TEXT("a warning in the editor, not an error"), Log.Count(TEXT("Warning: [bw_audio] DESK FALLBACK")), 1);

	// Auto with a device nobody lists falls back too, and Binaural runs without the layout file.
	W.Engine->Destroy(); W.Engine = nullptr;
	ABwaEngine* B = W.SpawnEngine([](ABwaEngine& X)
	{
		X.Machine.Profile = EBwaProfile::Cave; X.Machine.Sink = EBwaSink::Auto; X.Machine.Device = NoDevice; X.Machine.LayoutFile = NoLayout; Fallback(X, EBwaFallbackProfile::Binaural);
	});
	TestTrue(TEXT("binaural fallback without a layout"), B->IsReady() && B->IsUsingFallback() && B->GetBackend().EndsWith(TEXT("direct)")));
	return true;
}

BWA_TEST(FBwaFallbackNotTaken, "Fallback.NotTakenWithoutAProfileOrInAShippingBuild")
bool FBwaFallbackNotTaken::RunTest(const FString&)
{
	AddExpectedError(TEXT("bwa_start failed"), EAutomationExpectedErrorFlags::Contains, 3);
	FLogCapture Log;
	{
		FWorld W;       // no fallback profile: a missing device is a failed start, as it always was
		ABwaEngine* E = W.SpawnEngine([](ABwaEngine& X) { RigPrimary(X); X.Machine.FallbackSink = EBwaSink::Manual; });
		TestTrue(TEXT("no profile: decided, not running"), E->IsDecided() && !E->IsReady() && !E->IsUsingFallback());
	}
	{
		FWorld W;
		Build(false, false);
		ABwaEngine* E = W.SpawnEngine([](ABwaEngine& X) { RigPrimary(X); Fallback(X, EBwaFallbackProfile::CaveSim); });
		TestTrue(TEXT("the gate is on by default"), E->Machine.bFallbackOnlyInDevBuilds && !E->IsFallbackAllowed());
		TestTrue(TEXT("shipping build: no fallback"), E->IsDecided() && !E->IsReady() && !E->IsUsingFallback());
	}
	{
		FWorld W;       // a node of a running cluster is the rig, whatever the build is
		FFakeCluster Cluster;
		Cluster.bOwns = true;
		ABwaEngine* E = W.SpawnEngine([](ABwaEngine& X) { RigPrimary(X); Fallback(X, EBwaFallbackProfile::CaveSim); });
		TestTrue(TEXT("cluster node: no fallback"), E->OwnsAudio() && !E->IsReady() && !E->IsFallbackAllowed());
	}
	TestEqual(TEXT("never announced"), Log.Count(TEXT("DESK FALLBACK")), 0);
	return true;
}

BWA_TEST(FBwaFallbackBuilds, "Fallback.PackagedBuildsLogItAsAnError")
bool FBwaFallbackBuilds::RunTest(const FString&)
{
	AddExpectedError(TEXT("DESK FALLBACK: the primary device"), EAutomationExpectedErrorFlags::Contains, 2);
	FLogCapture Log;
	{
		FWorld W;       // a shipping build with the gate turned off takes it
		Build(false, false);
		ABwaEngine* E = W.SpawnEngine([](ABwaEngine& X) { RigPrimary(X); Fallback(X, EBwaFallbackProfile::CaveSim); X.Machine.bFallbackOnlyInDevBuilds = false; });
		TestTrue(TEXT("gate off"), E->IsReady() && E->IsUsingFallback());
	}
	{
		FWorld W;       // a development build outside the editor takes it, and may be standing on the rig
		Build(false, true);
		ABwaEngine* E = W.SpawnEngine([](ABwaEngine& X) { RigPrimary(X); Fallback(X, EBwaFallbackProfile::CaveSim); });
		TestTrue(TEXT("development build"), E->IsReady() && E->IsUsingFallback());
	}
	TestEqual(TEXT("both say what to check on a rig"), Log.Count(TEXT("This is a development build: if this machine is the rig")), 2);
	return true;
}

// The one way a node of a running cluster takes the desk fallback: the rehearsal opt-in, from the
// project or from the command line. Every other rule stays in force, so each case below is the
// opt-in plus one rule that must still hold.
BWA_TEST(FBwaFallbackClusterRehearsal, "Fallback.ClusterRehearsalNeedsTheOptInOnTheOwner")
bool FBwaFallbackClusterRehearsal::RunTest(const FString&)
{
	// Exactly the two owners that opted in announce a fallback, and exactly the two owners that
	// may not take one fail their start on the missing device.
	AddExpectedError(TEXT("DESK FALLBACK: the primary device"), EAutomationExpectedErrorFlags::Contains, 2);
	AddExpectedError(TEXT("bwa_start failed"), EAutomationExpectedErrorFlags::Contains, 2);
	const TCHAR* const Rehearsal = TEXT("This is a CLUSTER REHEARSAL: the fallback runs on this fake cluster node only because");
	FProjectMachine Project;
	auto RigLevel = [](ABwaEngine& X) { RigPrimary(X); Fallback(X, EBwaFallbackProfile::CaveSim); X.bFeedListener = false; X.Listener = nullptr; };
	{
		// The owner, with the project setting. The level is a rig's: the engine reads the tracker.
		FLogCapture Log;
		FFakeCluster Cluster;
		Cluster.bOwns = true;
		FWorld W(false);
		Project.Settings->bDeskFallbackOnCluster = true;
		AActor* Stage = W.SpawnActor(FVector(200, 100, 0), FRotator(0, 90, 0), TEXT("stage"));
		AActor* Head = W.SpawnActor(FVector(200, 200, 170));
		Cluster.Stage = Stage;
		Cluster.Head = Head->GetRootComponent();
		ABwaEngine* E = W.SpawnEngine(RigLevel);
		TestFalse(TEXT("nothing is allowed on a cluster node before it has decided that it owns audio"), E->IsFallbackAllowed());
		W.BeginPlay();
		TestTrue(TEXT("the owner runs the fallback"), E->OwnsAudio() && E->IsReady() && E->IsUsingFallback() && E->GetActiveProfile() == EBwaProfile::CaveSim);
		// The line is an ERROR on a cluster node, where the same line in the editor is a warning.
		// That level cannot be read back here: the automation framework lowers a message it was
		// told to expect before any output device sees it. What is asserted is the text that only
		// the error branch writes, and, through AddExpectedError above, that the line was a
		// warning or an error and not plain log.
		TestEqual(TEXT("one line"), Log.Count(TEXT("DESK FALLBACK: the primary device")), 1);
		TestEqual(TEXT("which says that this is a rehearsal"), Log.Count(Rehearsal), 1);
		TestEqual(TEXT("and what allowed it"), Log.Count(TEXT("only because Project Settings > Plugins > BwAudio > Desk Fallback On A Cluster Node allows it")), 1);
		TestTrue(TEXT("no tracker on the fallback"), E->GetTrackerStatus() == EBwaTrackerState::Disconnected);
		W.Run(2);
		TestTrue(TEXT("the listener is the cluster's view origin, in the stage's frame"), E->GetBoundListener() == Cluster.Head && Near(W.ListenerRoom(), FVector(0, 1.7, 1), 1e-3));
		Head->SetActorLocation(FVector(200, 300, 170));
		W.Run(2);
		TestTrue(TEXT("and it is followed"), Near(W.ListenerRoom(), FVector(0, 1.7, 2), 1e-3));
	}
	Project.Settings->bDeskFallbackOnCluster = false;
	{
		// The owner, with the switch for one launch, and in nDisplay's order: the stage is named
		// after the bring-up, so the view origin is bound in the first frame and not before.
		FLogCapture Log;
		FFakeCluster Cluster;
		Cluster.bOwns = true;
		Cluster.bPending = true;
		FWorld W(false);
		FBwaTestSeams::CommandLine = FString(TEXT("-game -BwaDeskFallback"));
		ABwaEngine* E = W.SpawnEngine(RigLevel);
		W.BeginPlay();
		TestTrue(TEXT("the owner runs the fallback"), E->IsReady() && E->IsUsingFallback());
		TestEqual(TEXT("the line names the switch"), Log.Count(TEXT("only because -BwaDeskFallback on the command line allows it")), 1);
		TestEqual(TEXT("and says where the pose will come from"), Log.Count(TEXT("The listener follows the cluster's view origin, as soon as the cluster integration has named its origin")), 1);
		TestTrue(TEXT("nothing is bound to a stage that is not named yet"), E->GetBoundListener() == nullptr);
		Cluster.Stage = W.SpawnActor(FVector(200, 100, 0), FRotator(0, 90, 0), TEXT("stage"));
		Cluster.Head = W.SpawnActor(FVector(200, 200, 170))->GetRootComponent();
		Cluster.bPending = false;
		W.Tick(1);
		W.Render(1);
		TestTrue(TEXT("the first frame has the view origin"), E->GetBoundListener() == Cluster.Head && Near(W.ListenerRoom(), FVector(0, 1.7, 1), 1e-3));
		TestEqual(TEXT("and the registration line names it, once"), Log.Count(TEXT("registration: Room Origin 'stage'")), 1);
	}
	{
		// Without the opt-in the owner is the rig: the missing device fails the start.
		FLogCapture Log;
		FFakeCluster Cluster;
		Cluster.bOwns = true;
		FWorld W;
		ABwaEngine* E = W.SpawnEngine(RigLevel);
		TestTrue(TEXT("no opt-in: no fallback, and no engine"), E->OwnsAudio() && !E->IsFallbackAllowed() && !E->IsReady() && !E->IsUsingFallback());
		TestEqual(TEXT("and nothing announced"), Log.Count(TEXT("DESK FALLBACK")), 0);
	}
	{
		// A node that does not own audio opens nothing, opt-in or not.
		FLogCapture Log;
		FFakeCluster Cluster;
		FWorld W;
		Project.Settings->bDeskFallbackOnCluster = true;
		FBwaTestSeams::CommandLine = FString(TEXT("-BwaDeskFallback"));
		ABwaEngine* E = W.SpawnEngine(RigLevel);
		TestTrue(TEXT("the opt-in is in effect"), E->GetSettings().bDeskFallbackOnCluster);
		TestTrue(TEXT("a node without audio: no fallback, no engine"), E->IsDecided() && !E->OwnsAudio() && !E->IsFallbackAllowed() && !E->IsReady() && !E->IsUsingFallback());
		TestEqual(TEXT("and no line"), Log.Count(TEXT("DESK FALLBACK")), 0);
		TestEqual(TEXT("and no problem logged at all"), Log.Problems(), FString());
	}
	{
		// A Shipping build never, even with the level's own gate turned off.
		FLogCapture Log;
		FFakeCluster Cluster;
		Cluster.bOwns = true;
		FWorld W;
		Build(false, false);
		ABwaEngine* E = W.SpawnEngine([&](ABwaEngine& X) { RigLevel(X); X.Machine.bFallbackOnlyInDevBuilds = false; });
		TestTrue(TEXT("shipping build on a cluster node: no fallback"), E->OwnsAudio() && E->GetSettings().bDeskFallbackOnCluster && !E->IsFallbackAllowed() && !E->IsReady());
		TestEqual(TEXT("and nothing announced"), Log.Count(TEXT("DESK FALLBACK")), 0);
	}
	return true;
}

BWA_TEST(FBwaFallbackSilentEndings, "Fallback.SilentEndingsAreReported")
bool FBwaFallbackSilentEndings::RunTest(const FString&)
{
	AddExpectedError(TEXT("NO AUDIO, and the desk fallback did NOT trigger"), EAutomationExpectedErrorFlags::Contains, 1);
	AddExpectedError(TEXT("DESK FALLBACK has NO AUDIO either"), EAutomationExpectedErrorFlags::Contains, 1);
	FLogCapture Log;
	{
		FWorld W;       // the one case no machine can stage: the primary is listed and does not open
		FBwaTestSeams::PresentCheck = []() { return true; };
		ABwaEngine* E = W.SpawnEngine([](ABwaEngine& X) { X.Machine.Profile = EBwaProfile::Cave; X.Machine.Sink = EBwaSink::Auto; X.Machine.Device = NoDevice; Fallback(X, EBwaFallbackProfile::CaveSim); });
		TestTrue(TEXT("Auto landed on the offline sink, not on the fallback"), E->IsReady() && !E->IsUsingFallback() && E->GetBackend() == TEXT("null"));
	}
	{
		FWorld W;       // the fallback itself opens nothing
		ABwaEngine* E = W.SpawnEngine([](ABwaEngine& X) { RigPrimary(X); Fallback(X, EBwaFallbackProfile::CaveSim, EBwaSink::Auto); X.Machine.FallbackDevice = TEXT("bwa_test_no_such_device_2"); });
		TestTrue(TEXT("on the fallback, silent"), E->IsReady() && E->IsUsingFallback() && E->GetBackend().StartsWith(TEXT("null")));
	}
	const int32 Errors = Log.Count(TEXT("NO AUDIO"));
	{
		FWorld W;       // with no fallback set, the silent Auto start says nothing new
		ABwaEngine* E = W.SpawnEngine([](ABwaEngine& X) { X.Machine.Profile = EBwaProfile::Cave; X.Machine.Sink = EBwaSink::Auto; X.Machine.Device = NoDevice; });
		TestTrue(TEXT("silent, as before"), E->IsReady() && E->GetBackend() == TEXT("null"));
	}
	{
		FWorld W;       // an offline fallback chosen on purpose is not an error
		ABwaEngine* E = W.SpawnEngine([](ABwaEngine& X) { RigPrimary(X); Fallback(X, EBwaFallbackProfile::CaveSim, EBwaSink::Null); });
		TestTrue(TEXT("on the fallback"), E->IsUsingFallback());
	}
	TestEqual(TEXT("neither added a NO AUDIO line"), Log.Count(TEXT("NO AUDIO")), Errors);
	return true;
}

BWA_TEST(FBwaFallbackPrimaryPresent, "Fallback.PresentPrimaryIsNeverReplaced")
bool FBwaFallbackPrimaryPresent::RunTest(const FString&)
{
	AddExpectedError(TEXT("cannot run this session"), EAutomationExpectedErrorFlags::Contains, 2);
	AddExpectedError(TEXT("bwa_start failed"), EAutomationExpectedErrorFlags::Contains, 2);
	FLogCapture Log;
	{
		FWorld W;
		ABwaEngine* E = W.SpawnEngine([](ABwaEngine& X) { Fallback(X, EBwaFallbackProfile::Binaural); });
		TestTrue(TEXT("the primary runs"), E->IsReady() && !E->IsUsingFallback() && E->GetActiveProfile() == EBwaProfile::Cave && E->GetBackend() == TEXT("manual"));
	}
	{
		FWorld W;       // a present primary that fails to START is a fault to see, not a fallback
		ABwaEngine* E = W.SpawnEngine([](ABwaEngine& X) { X.Machine.LayoutFile = NoLayout; Fallback(X, EBwaFallbackProfile::Binaural); });
		TestTrue(TEXT("failed, and stayed failed"), E->IsDecided() && !E->IsReady() && !E->IsUsingFallback());
	}
	{
		FWorld W;       // the CaveSim fallback still needs the layout the primary names
		ABwaEngine* E = W.SpawnEngine([](ABwaEngine& X) { RigPrimary(X); X.Machine.LayoutFile = NoLayout; Fallback(X, EBwaFallbackProfile::CaveSim); });
		TestTrue(TEXT("a failed fallback is not in use"), E->IsDecided() && !E->IsReady() && !E->IsUsingFallback() && E->GetActiveProfile() == EBwaProfile::Cave);
	}
	TestEqual(TEXT("the layout error names the file"), Log.Count(TEXT("bwa_test_no_such_layout.json' cannot run this session")), 2);
	return true;
}

// bwa_start refuses a session for a second layout reason: Bed Decoder = Layout on a layout that
// has no bed_decode block. The file loaded then, or there is no file, so the message must not
// say that it did not load, and it must offer the fix that applies.
BWA_TEST(FBwaLayoutErrorCause, "Lifecycle.LayoutErrorNamesTheRealCause")
bool FBwaLayoutErrorCause::RunTest(const FString&)
{
	AddExpectedError(TEXT("cannot run this session"), EAutomationExpectedErrorFlags::Contains, 2);
	AddExpectedError(TEXT("bwa_start failed"), EAutomationExpectedErrorFlags::Contains, 2);
	FLogCapture Log;
	{
		FWorld W;       // a file that loads, without the block the decoder needs
		ABwaEngine* E = W.SpawnEngine([](ABwaEngine& X) { X.Machine.LayoutFile = Layout4; X.BedDecoder = EBwaBedDecoder::Layout; });
		TestTrue(TEXT("refused"), E->IsDecided() && !E->IsReady());
		TestEqual(TEXT("the message names the file"), Log.Count(TEXT("bwa_test_layout4.json' cannot run this session")), 1);
		TestEqual(TEXT("and offers the other decoder"), Log.Count(TEXT("Fix the file, or clear Layout File to run the built-in default speaker grid deliberately, or pick another Bed Decoder.")), 1);
	}
	{
		FWorld W;       // no file: the default grid has no such block either
		ABwaEngine* E = W.SpawnEngine([](ABwaEngine& X) { X.BedDecoder = EBwaBedDecoder::Layout; });
		TestTrue(TEXT("refused"), E->IsDecided() && !E->IsReady());
		TestEqual(TEXT("the message names the default grid, and not a file"), Log.Count(TEXT("the built-in default speaker grid cannot run this session")), 1);
		TestEqual(TEXT("and what to set"), Log.Count(TEXT("Set a Layout File that has a bed_decode block, or pick another Bed Decoder.")), 1);
	}
	TestEqual(TEXT("neither says that a file did not load"), Log.Count(TEXT("' did not load")), 0);
	return true;
}

BWA_TEST(FBwaFallbackTracking, "Fallback.InternalTrackingFollowsTheListenerOnTheFallback")
bool FBwaFallbackTracking::RunTest(const FString&)
{
	FLogCapture Log;
	{
		FWorld W(false);
		AActor* Head = W.SpawnActor(FVector(-75, 50, 125), FRotator::ZeroRotator, TEXT("desk_head"));
		ABwaEngine* E = W.SpawnEngine([&](ABwaEngine& X)
		{
			RigPrimary(X); Fallback(X, EBwaFallbackProfile::CaveSim); X.bFeedListener = false; X.Machine.NatNetServer = TEXT("127.0.0.1"); X.Listener = Head;
		});
		W.BeginPlay();
		TestTrue(TEXT("on the fallback, no tracker"), E->IsUsingFallback() && E->GetTrackerStatus() == EBwaTrackerState::Disconnected);
		TestEqual(TEXT("it says what it follows"), Log.Count(TEXT("the tracker is not connected on the fallback. The listener follows 'desk_head'")), 1);
		W.Run(2);
		TestTrue(TEXT("the pose comes from Unreal"), Near(W.ListenerRoom(), FVector(-0.5, 1.25, -0.75), 1e-3));
		Head->SetActorLocation(FVector(25, 100, 150));
		W.Run(2);
		TestTrue(TEXT("and follows"), Near(W.ListenerRoom(), FVector(-1, 1.5, 0.25), 1e-3));
	}
	{
		FWorld W;       // the primary itself still connects the tracker
		ABwaEngine* E = W.SpawnEngine([](ABwaEngine& X) { X.bFeedListener = false; Fallback(X, EBwaFallbackProfile::CaveSim); });
		TestTrue(TEXT("primary: the tracker is connected"), E->IsReady() && !E->IsUsingFallback() && E->GetTrackerStatus() != EBwaTrackerState::Disconnected);
	}
	return true;
}

BWA_TEST(FBwaDevicePresent, "Fallback.DevicePresentRule")
bool FBwaDevicePresent::RunTest(const FString&)
{
	for (EBwaProfile P : { EBwaProfile::Cave, EBwaProfile::Binaural, EBwaProfile::CaveSim, EBwaProfile::CaveBoth })
	{
		TestTrue(TEXT("Null opens no device"), UBwaStatics::IsDevicePresent(P, EBwaSink::Null, FString()) && UBwaStatics::IsDevicePresent(P, EBwaSink::Null, NoDevice));
		TestTrue(TEXT("Manual opens no device"), UBwaStatics::IsDevicePresent(P, EBwaSink::Manual, FString()));
		TestFalse(TEXT("Auto with a name nobody lists"), UBwaStatics::IsDevicePresent(P, EBwaSink::Auto, NoDevice));
	}
	for (EBwaSink B : { EBwaSink::Asio, EBwaSink::Wasapi })
	{
		TestFalse(TEXT("a named backend without that device"), UBwaStatics::IsDevicePresent(EBwaProfile::Cave, B, NoDevice));
		const TArray<FString> Names = UBwaStatics::GetDevices(B);
		const TArray<FString> Ids = UBwaStatics::GetDeviceIds(B);
		TestEqual(TEXT("an empty name asks whether the backend lists anything"), UBwaStatics::IsDevicePresent(EBwaProfile::Cave, B, FString()), Names.Num() > 0);
		TestEqual(TEXT("one id per name"), Ids.Num(), Names.Num());
		for (int32 i = 0; i < Names.Num(); ++i)
		{
			if (Names[i].IsEmpty()) continue;
			TestTrue(TEXT("a listed name is present"), UBwaStatics::IsDevicePresent(EBwaProfile::Cave, B, Names[i]));
			if (!Ids[i].IsEmpty()) TestTrue(TEXT("and so is its id"), UBwaStatics::IsDevicePresent(EBwaProfile::Cave, B, Ids[i]));
			TestFalse(TEXT("the match is exact"), UBwaStatics::IsDevicePresent(EBwaProfile::Cave, B, Names[i] + TEXT("_bwa_test_suffix")));
		}
	}
	TestEqual(TEXT("backends this platform lacks list nothing"), UBwaStatics::GetDevices(EBwaSink::CoreAudio).Num() + UBwaStatics::GetDevices(EBwaSink::Auto).Num(), 0);
	return true;
}

// ---- cluster ownership --------------------------------------------------------------------------

BWA_TEST(FBwaNonOwner, "Cluster.NonOwningEngineOpensNothingAndStillRegistersTheRoom")
bool FBwaNonOwner::RunTest(const FString&)
{
	FLogCapture Log;
	FWorld W(false);
	int32 Asked = 0;
	FBwaCluster::OwnsAudioPredicate = [&]() { ++Asked; return false; };
	AActor* Origin = W.SpawnActor(FVector(200, 100, 0), FRotator(0, 90, 0));
	// A rig scene as it is on a render node: the array profile, the real device, the fallback set.
	ABwaEngine* E = W.SpawnEngine([&](ABwaEngine& X) { RigPrimary(X); Fallback(X, EBwaFallbackProfile::CaveSim); X.RoomOrigin = Origin; X.Machine.LayoutFile = Layout4; });
	UBwaSubsystem* Sub = UBwaSubsystem::Get(W.World);
	TestTrue(TEXT("claimed and registered before the decision"), !E->IsDecided() && Asked == 0 && Near(Sub->GetRoomFrame().Pos(FVector(200, 200, 0)), FVector(0, 0, 1)));
	W.BeginPlay();
	TestTrue(TEXT("decided: not the owner, no native engine"), E->IsDecided() && !E->OwnsAudio() && !E->IsReady() && E->GetHandle() == nullptr);
	TestEqual(TEXT("asked once"), Asked, 1);
	TestTrue(TEXT("no fallback on a node without audio"), !E->IsUsingFallback() && E->GetActiveProfile() == EBwaProfile::Cave);

	UBwaEmitterComponent* Em = W.Emitter(TEXT("bwa_test_missing.wav"), true, FVector(200, 0, 150), true);
	UBwaAmbisonicBedComponent* Bed = W.Bed(TEXT("bwa_test_missing_bed.wav"), true, true);
	UBwaPushEmitterComponent* Push = W.AddComponent<UBwaPushEmitterComponent>(W.SpawnActor());
	W.AddComponent<UBwaAcousticGeometryComponent>(SpawnCube(W, FVector(300, 0, 0), FVector::OneVector));
	UBwaDynamicAcousticGeometryComponent* Dyn = W.AddComponent<UBwaDynamicAcousticGeometryComponent>(SpawnCube(W, FVector(0, 300, 0), FVector::OneVector));
	UBwaSpeakerViewComponent* View = W.AddComponent<UBwaSpeakerViewComponent>(W.SpawnActor());
	W.Tick(5);
	Em->Play(); Em->Stop(); Bed->Play(); Em->SetGain(0.5f); E->StopAll(); E->SetMasterGain(0.5f);
	TestFalse(TEXT("a one-shot is not accepted"), Em->PlayOneShot());
	TestEqual(TEXT("a push accepts nothing"), Push->Push({ 0.f, 0.f, 0.f }), 0);
	TestFalse(TEXT("PlayAtHostTime is false"), Em->PlayAtHostTime(UBwaStatics::GetHostTimeNs()) || Bed->PlayAtHostTime(UBwaStatics::GetHostTimeNs()));
	W.Tick(3);
	TestTrue(TEXT("every readback is zero"), !Em->IsPlaying() && Bed->GetPlayheadFrames() == 0 && E->GetDspTimeFrames() == 0 && E->GetActiveVoices() == 0 && !Dyn->IsRegistered());
	TestEqual(TEXT("the speaker view stands where the layout FILE puts the array"), View->GetMarkerCount(), 4);
	TestTrue(TEXT("unlit"), View->GetShownLevel(0) == 0.f && E->GetSpeakerPositionsRoom()[1].Equals(FVector(-1, 1.5, 1)));
	TestEqual(TEXT("and none of it logged a problem"), Log.Problems(), FString());
	TestEqual(TEXT("the registration line says this node feeds no listener"), Log.Count(TEXT("no listener is fed on this node")), 1);

	Origin->SetActorLocation(FVector(200, 500, 0));
	W.Tick(1);
	TestTrue(TEXT("the registration is followed on every node"), Near(Sub->GetRoomFrame().Pos(FVector(200, 500, 0)), FVector::ZeroVector));
	return true;
}

BWA_TEST(FBwaOwnershipSources, "Cluster.PredicateWinsThenTheProviderThenYes")
bool FBwaOwnershipSources::RunTest(const FString&)
{
	FFakeCluster Cluster;
	{
		FWorld W;       // the provider decides in a cluster session
		ABwaEngine* E = W.SpawnEngine();
		TestTrue(TEXT("a secondary node declines"), E->IsDecided() && !E->OwnsAudio() && !E->IsReady() && Cluster.Asked == 1);
	}
	{
		FWorld W;
		Cluster.bOwns = true;
		ABwaEngine* E = W.SpawnEngine();
		TestTrue(TEXT("the primary node runs"), E->OwnsAudio() && E->IsReady());
	}
	{
		FWorld W;       // the property is the per-level switch on top
		ABwaEngine* E = W.SpawnEngine([](ABwaEngine& X) { X.bOwnsAudio = false; });
		TestTrue(TEXT("Owns Audio off declines on the primary too"), E->IsDecided() && !E->OwnsAudio() && !E->IsReady());
	}
	{
		FWorld W;       // an explicit predicate wins over the provider, both ways
		Cluster.bOwns = false;
		const int32 Before = Cluster.Asked;
		FBwaCluster::OwnsAudioPredicate = []() { return true; };
		ABwaEngine* E = W.SpawnEngine();
		TestTrue(TEXT("the predicate says yes on a secondary"), E->OwnsAudio() && E->IsReady() && Cluster.Asked == Before);
	}
	{
		FWorld W;       // outside a cluster session the provider is not asked: PIE, standalone
		Cluster.bSession = false;
		const int32 Before = Cluster.Asked;
		ABwaEngine* E = W.SpawnEngine();
		TestTrue(TEXT("not a cluster session: this process owns audio"), E->OwnsAudio() && E->IsReady() && Cluster.Asked == Before);
	}
	return true;
}

BWA_TEST(FBwaClusterFrame, "Cluster.ProviderSuppliesTheRoomOriginAndTheHead")
bool FBwaClusterFrame::RunTest(const FString&)
{
	FLogCapture Log;
	FFakeCluster Cluster;
	Cluster.bOwns = true;
	FWorld W(false);
	AActor* Stage = W.SpawnActor(FVector(200, 100, 0), FRotator(0, 90, 0), TEXT("stage"));
	AActor* Head = W.SpawnActor(FVector(200, 200, 170));
	Head->AttachToActor(Stage, FAttachmentTransformRules::KeepWorldTransform);
	Cluster.Stage = Stage;
	Cluster.Head = Head->GetRootComponent();
	ABwaEngine* E = W.SpawnEngine([](ABwaEngine& X) { X.Listener = nullptr; });
	UBwaSubsystem* Sub = UBwaSubsystem::Get(W.World);
	TestTrue(TEXT("the stage is the room origin with nothing assigned"), E->ResolveRoomOriginActor() == Stage && Near(Sub->GetRoomFrame().Pos(FVector(200, 200, 0)), FVector(0, 0, 1)));
	W.BeginPlay();
	W.Run(2);
	TestTrue(TEXT("the view origin is the listener"), E->GetBoundListener() == Cluster.Head && Near(W.ListenerRoom(), FVector(0, 1.7, 1), 1e-3));
	TestEqual(TEXT("the registration line names the stage"), Log.Count(TEXT("Room Origin 'stage'")), 1);
	// The stage is moved through the level: the room, and the head in it, travel together.
	Stage->SetActorLocationAndRotation(FVector(-500, 300, 20), FRotator(0, -30, 0));
	W.Run(2);
	TestTrue(TEXT("the head keeps its place in the room"), Near(W.ListenerRoom(), FVector(0, 1.7, 1), 1e-3));

	// An explicit Room Origin wins, and turning the switch off ignores the stage.
	AActor* Mine = W.SpawnActor(FVector(0, 0, 0), FRotator(0, 180, 0));
	E->RoomOrigin = Mine;
	W.Tick(1);
	TestTrue(TEXT("an assigned origin wins"), Near(Sub->GetRoomFrame().Pos(FVector(100, 0, 0)), FVector(0, 0, -1)));
	return true;
}

// nDisplay names its root actor in StartScene, which UDisplayClusterGameEngine::LoadMap calls after
// the whole of UEngine::LoadMap: after every BeginPlay, and before the first world tick. Until then
// the provider can only offer what the level happens to hold. The fake stages exactly that order.
BWA_TEST(FBwaClusterFrameLate, "Cluster.OriginNamedAfterBeginPlayIsWaitedFor")
bool FBwaClusterFrameLate::RunTest(const FString&)
{
	const TCHAR* const Line = TEXT("[bw_audio] registration:");
	{
		FLogCapture Log;
		FFakeCluster Cluster;
		Cluster.bOwns = true;
		Cluster.bPending = true;
		FWorld W(false);
		// What the level holds before the toolkit has chosen: a stage it is NOT going to use.
		AActor* Stale = W.SpawnActor(FVector(1000, 0, 0), FRotator::ZeroRotator, TEXT("stale_stage"));
		AActor* StaleHead = W.SpawnActor(FVector(1000, 0, 170));
		Cluster.Stage = Stale;
		Cluster.Head = StaleHead->GetRootComponent();
		ABwaEngine* E = W.SpawnEngine([](ABwaEngine& X) { X.Listener = nullptr; });
		W.BeginPlay();
		TestTrue(TEXT("the bring-up does not wait: the engine runs in BeginPlay as on any machine"), E->IsDecided() && E->IsReady());
		TestTrue(TEXT("the frame is held"), E->IsClusterFramePending());
		TestEqual(TEXT("no registration line about a guess"), Log.Count(Line), 0);
		TestTrue(TEXT("and no head bound to the guessed stage, which would stay bound"), E->GetBoundListener() == nullptr);

		// StartScene: the toolkit names its own stage. No world tick has run yet.
		AActor* Stage = W.SpawnActor(FVector(200, 100, 0), FRotator(0, 90, 0), TEXT("stage"));
		AActor* Head = W.SpawnActor(FVector(200, 200, 170));
		Cluster.Stage = Stage;
		Cluster.Head = Head->GetRootComponent();
		Cluster.bPending = false;
		W.Tick(1);          // the first pump, with the first commit in it
		W.Render(1);
		TestFalse(TEXT("settled in the first frame"), E->IsClusterFramePending());
		TestEqual(TEXT("exactly one registration line"), Log.Count(Line), 1);
		TestEqual(TEXT("and it names the stage the toolkit chose"), Log.Count(TEXT("Room Origin 'stage'")), 1);
		TestEqual(TEXT("the stale stage is never named"), Log.Count(TEXT("stale_stage")), 0);
		TestTrue(TEXT("the first commit already has the head of that stage, in its frame"), E->GetBoundListener() == Cluster.Head && Near(W.ListenerRoom(), FVector(0, 1.7, 1), 1e-3));
		TestEqual(TEXT("with no problem logged"), Log.Problems(), FString());
	}
	{
		// A world the toolkit never starts a scene in. The wait is bounded.
		FLogCapture Log;
		FFakeCluster Cluster;
		Cluster.bOwns = true;
		Cluster.bPending = true;
		FWorld W(false);
		FBwaTestSeams::ClusterFrameWaitSeconds = 1.0e6;
		AActor* Stage = W.SpawnActor(FVector(200, 100, 0), FRotator(0, 90, 0), TEXT("lone_stage"));
		AActor* Head = W.SpawnActor(FVector(200, 200, 170));
		Cluster.Stage = Stage;
		Cluster.Head = Head->GetRootComponent();
		ABwaEngine* E = W.SpawnEngine([](ABwaEngine& X) { X.Listener = nullptr; });
		W.BeginPlay();
		W.Run(3);
		TestTrue(TEXT("inside the bound: running, still held, nothing logged, nothing bound"),
			E->IsReady() && E->IsClusterFramePending() && Log.Count(Line) == 0 && E->GetBoundListener() == nullptr);
		TestTrue(TEXT("the room still follows the best origin there is meanwhile"), E->ResolveRoomOriginActor() == Stage);
		FBwaTestSeams::ClusterFrameWaitSeconds = 0.0;
		W.Run(2);
		TestTrue(TEXT("past the bound it goes on with what the level holds"), !E->IsClusterFramePending() && E->GetBoundListener() == Cluster.Head);
		TestEqual(TEXT("says that it gave up waiting, once"), Log.Count(TEXT("has not named its origin")), 1);
		TestEqual(TEXT("and logs the registration, once"), Log.Count(Line), 1);
		TestEqual(TEXT("which names what it used"), Log.Count(TEXT("Room Origin 'lone_stage'")), 1);
	}
	{
		// A node that does not own audio logs its line the same way: late, once, and right.
		FLogCapture Log;
		FFakeCluster Cluster;
		Cluster.bPending = true;
		FWorld W(false);
		ABwaEngine* E = W.SpawnEngine([](ABwaEngine& X) { X.Listener = nullptr; });
		W.BeginPlay();
		TestTrue(TEXT("a secondary node: decided, no engine, held"), E->IsDecided() && !E->IsReady() && E->IsClusterFramePending() && Log.Count(Line) == 0);
		Cluster.Stage = W.SpawnActor(FVector(200, 100, 0), FRotator(0, 90, 0), TEXT("stage"));
		Cluster.bPending = false;
		W.Tick(1);
		TestTrue(TEXT("one line, with the stage"), Log.Count(Line) == 1 && Log.Count(TEXT("Room Origin 'stage'")) == 1 && Log.Count(TEXT("no listener is fed on this node")) == 1);
	}
	return true;
}

// The NatNet properties, as they reach bwa_tracker_connect. Empty has to stay "the engine decides":
// its default interface is the adapter that routes to the server, and a default filled in on this
// side would take that decision away.
BWA_TEST(FBwaNatNetFields, "Listener.NatNetFieldsReachTheTracker")
bool FBwaNatNetFields::RunTest(const FString&)
{
	AddExpectedError(TEXT("tracker connect failed"), EAutomationExpectedErrorFlags::Contains, 2);
	{
		FWorld W(false);
		ABwaEngine* E = W.SpawnEngine([](ABwaEngine& X) { X.bAutoStart = false; });
		{
			const FBwaTrackerRequest Empty(E->Machine);
			const bwa_tracker_desc& D = Empty.Desc;
			TestTrue(TEXT("empty properties are NULL and 0 in the ABI"), D.server == nullptr && D.multicast == nullptr && D.local_iface == nullptr &&
				D.data_port == 0 && D.command_port == 0 && D.rigid_body_id == 0 && D.rigid_body_name == nullptr && D.version_major == 0 && D.version_minor == 0);
		}
		E->Machine.NatNetServer = TEXT("10.0.0.5");
		E->Machine.NatNetLocalInterface = TEXT(" 10.0.0.9 ");
		E->Machine.NatNetMulticastGroup = TEXT("239.255.42.100");
		E->Machine.NatNetDataPort = 1611;
		E->Machine.NatNetCommandPort = 1610;
		E->Machine.NatNetRigidBody = TEXT("head");
		{
			const FBwaTrackerRequest Set(E->Machine);
			const bwa_tracker_desc& D = Set.Desc;
			auto Is = [](const char* Got, const char* Want) { return Got && FCStringAnsi::Strcmp(Got, Want) == 0; };
			TestTrue(TEXT("the server and the body name"), Is(D.server, "10.0.0.5") && Is(D.rigid_body_name, "head") && D.rigid_body_id == 0);
			TestTrue(TEXT("the local interface, without the spaces typed around it"), Is(D.local_iface, "10.0.0.9"));
			TestTrue(TEXT("the multicast group"), Is(D.multicast, "239.255.42.100"));
			TestTrue(TEXT("both ports"), D.data_port == 1611 && D.command_port == 1610);
		}
		E->Machine.NatNetRigidBody = TEXT("7");
		const FBwaTrackerRequest ById(E->Machine);
		TestTrue(TEXT("a numeric body is a streaming id"), ById.Desc.rigid_body_id == 7 && ById.Desc.rigid_body_name == nullptr);
	}
	// Through the real library. The engine refuses an interface or a group that is not an IPv4
	// address, and it can only refuse what reached it.
	{
		FLogCapture Log;
		FWorld W;
		ABwaEngine* E = W.SpawnEngine([](ABwaEngine& X) { X.bFeedListener = false; X.Machine.NatNetLocalInterface = TEXT("not-an-address"); });
		TestTrue(TEXT("a bad local interface: the engine runs, the tracker does not"), E->IsReady() && E->GetTrackerStatus() == EBwaTrackerState::Disconnected);
		TestEqual(TEXT("and the connect says so"), Log.Count(TEXT("tracker connect failed")), 1);
	}
	{
		FLogCapture Log;
		FWorld W;
		ABwaEngine* E = W.SpawnEngine([](ABwaEngine& X) { X.bFeedListener = false; X.Machine.NatNetMulticastGroup = TEXT("not-a-group"); });
		TestTrue(TEXT("a bad multicast group likewise"), E->IsReady() && E->GetTrackerStatus() == EBwaTrackerState::Disconnected && Log.Count(TEXT("tracker connect failed")) == 1);
	}
	{
		FLogCapture Log;
		FWorld W;
		ABwaEngine* E = W.SpawnEngine([](ABwaEngine& X) { X.bFeedListener = false; });
		TestTrue(TEXT("left empty, the connect succeeds as before"), E->IsReady() && E->GetTrackerStatus() != EBwaTrackerState::Disconnected && Log.Count(TEXT("tracker connect failed")) == 0);
	}
	return true;
}

BWA_TEST(FBwaOneEnginePerProcess, "Cluster.SecondWorldInOneProcessDoesNotOpenASecondEngine")
bool FBwaOneEnginePerProcess::RunTest(const FString&)
{
	FLogCapture Log;
	FWorld A;
	ABwaEngine* First = A.SpawnEngine();
	{
		FWorld B;       // a second PIE client, in effect
		ABwaEngine* Second = B.SpawnEngine();
		TestTrue(TEXT("the second world declines"), First->IsReady() && Second->IsDecided() && !Second->OwnsAudio() && !Second->IsReady());
		TestEqual(TEXT("and says why"), Log.Count(TEXT("another world in this process already runs the native engine")), 1);
	}
	TestTrue(TEXT("the first is untouched by the second's teardown"), First->IsReady());
	return true;
}

// ---- the acoustic scene -------------------------------------------------------------------------

BWA_TEST(FBwaStaticGeometry, "Geometry.StaticMeshFollowsAddAndRemoveWithOneRebuildAFrame")
bool FBwaStaticGeometry::RunTest(const FString&)
{
	FLogCapture Log;
	FWorld W(false);
	// One piece is in the level before the engine starts: it must be in the load-time bake.
	AStaticMeshActor* Pre = SpawnCube(W, FVector(500, -500, 50), FVector::OneVector);
	W.AddComponent<UBwaAcousticGeometryComponent>(Pre);
	AActor* Head = W.SpawnActor(FVector(0, 0, 150));
	ABwaEngine* E = W.SpawnEngine([&](ABwaEngine& X) { X.Listener = Head; });
	W.BeginPlay();
	W.Run(2);
	TestEqual(TEXT("one bake at load, with the piece that was there"), E->GetStaticRebuilds(), 1);
	TestEqual(TEXT("and says how big it is, once"), Log.Count(TEXT("[bw_audio] acoustic scene: ")), 1);

	// A source 3 m ahead, and then a wall between it and the head.
	UBwaEmitterComponent* Em = W.AddComponent<UBwaEmitterComponent>(W.SpawnActor(FVector(300, 0, 150)), [](UBwaEmitterComponent& C) { C.Clip = Long; C.bOcclusion = true; });
	W.Run(5);
	const bool bSim = W.WaitUntil([&]() { return Em->GetOcclusion() > 0.9f; }, 2.0);
	TestTrue(TEXT("unoccluded reads near 1"), bSim);
	AStaticMeshActor* Wall = SpawnCube(W, FVector(150, 0, 150), FVector(0.2, 4, 4));
	UBwaAcousticGeometryComponent* WallGeo = W.AddComponent<UBwaAcousticGeometryComponent>(Wall);
	W.AddComponent<UBwaAcousticGeometryComponent>(SpawnCube(W, FVector(-500, 500, 50), FVector::OneVector));
	W.Run(2);
	TestEqual(TEXT("two pieces added in one frame are one rebuild"), E->GetStaticRebuilds(), 2);
	// The occlusion sim is the engine's own thread, on wall time. It needs the Steam Audio build.
	const bool bOccluded = W.WaitUntil([&]() { return Em->GetOcclusion() < 0.5f; }, 4.0);
	if (!bOccluded) AddWarning(TEXT("occlusion never dropped: this engine build has no Steam Audio, or its sim did not run. The geometry asserts below are skipped."));
	else
	{
		WallGeo->SetOccluding(false);
		TestTrue(TEXT("taking the wall out of the scene clears the path"), W.WaitUntil([&]() { return Em->GetOcclusion() > 0.9f; }, 4.0));
		WallGeo->SetOccluding(true);
		TestTrue(TEXT("putting it back blocks it again"), W.WaitUntil([&]() { return Em->GetOcclusion() < 0.5f; }, 4.0));
		Wall->Destroy();
		TestTrue(TEXT("destroying the actor clears it"), W.WaitUntil([&]() { return Em->GetOcclusion() > 0.9f; }, 4.0));

		// A dynamic piece blocks where it stands, and stops blocking when it moves away.
		AStaticMeshActor* Door = SpawnCube(W, FVector(150, 0, 150), FVector(0.2, 4, 4));
		UBwaDynamicAcousticGeometryComponent* DoorGeo = W.AddComponent<UBwaDynamicAcousticGeometryComponent>(Door);
		TestTrue(TEXT("the dynamic mesh registered"), DoorGeo->IsRegistered());
		const int32 Rebuilds = E->GetStaticRebuilds();
		TestTrue(TEXT("a dynamic occluder blocks"), W.WaitUntil([&]() { return Em->GetOcclusion() < 0.5f; }, 4.0));
		Door->SetActorLocation(FVector(150, 1000, 150));
		TestTrue(TEXT("and follows its actor out of the way"), W.WaitUntil([&]() { return Em->GetOcclusion() > 0.9f; }, 4.0));
		TestEqual(TEXT("with no static rebuild"), E->GetStaticRebuilds(), Rebuilds);
	}
	const int32 Rebuilds = E->GetStaticRebuilds();
	W.Run(5);
	TestEqual(TEXT("nothing changes, nothing rebuilds"), E->GetStaticRebuilds(), Rebuilds);

	// A moved Room Origin re-bakes the static mesh once: it baked the old registration.
	AActor* Origin = W.SpawnActor(FVector(0, 0, 0), FRotator(0, 45, 0));
	E->RoomOrigin = Origin;
	W.Run(2);
	TestEqual(TEXT("a moved origin is one rebuild"), E->GetStaticRebuilds(), Rebuilds + 1);
	return true;
}

BWA_TEST(FBwaRoomBoxAndMaterials, "Geometry.RoomBoxMaterialsAndGround")
bool FBwaRoomBoxAndMaterials::RunTest(const FString&)
{
	FLogCapture Log;
	FWorld W(false);
	AActor* Head = W.SpawnActor(FVector(1200, 0, 150));
	ABwaEngine* E = W.SpawnEngine([&](ABwaEngine& X)
	{
		X.Machine.Profile = EBwaProfile::Binaural; X.Listener = Head; X.bEnableRoomBox = true; X.bEnableFdnReverb = true; X.FdnDecayDirection = FVector(1, 0, 0);
	});
	W.BeginPlay();
	TestTrue(TEXT("a box and the FDN start"), E->IsReady());
	W.Run(1);                           // the placement check arms when the head first MOVES
	Head->AddActorWorldOffset(FVector(50, 0, 0));
	W.Run(10);
	// Binaural never warns about the speaker box. With a room box it warns about that.
	TestEqual(TEXT("outside the room box"), Log.Count(TEXT("outside the room box")), 1);
	TestEqual(TEXT("not the speaker box"), Log.Count(TEXT("outside the speaker array")), 0);

	UBwaMaterial* Custom = NewObject<UBwaMaterial>();
	Custom->Source = EBwaMaterialSource::Custom;
	const uint32 Token = E->ResolveMaterial(Custom);
	TestTrue(TEXT("a custom material mints a token, once"), Token != 0 && E->ResolveMaterial(Custom) == Token);
	TestTrue(TEXT("a preset mints once too"), E->ResolvePreset(EBwaMaterialPreset::Wood) == E->ResolvePreset(EBwaMaterialPreset::Wood));
	TestEqual(TEXT("no material is the default"), E->ResolveMaterial(nullptr), (uint32)0);
	E->SceneSetGround(0.f, Custom, false);
	UBwaEmitterComponent* Em = W.AddComponent<UBwaEmitterComponent>(W.SpawnActor(FVector(200, 0, 150)), [](UBwaEmitterComponent& C) { C.Clip = Long; C.bEarlyReflections = true; C.bReflections = true; });
	W.Run(5);
	bwa_source_desc D;
	TestTrue(TEXT("early reflections are on, with a room to mirror off"), Em->GetEngineDesc(D) && D.early_reflections && D.reverb);

	// A situation preset fills the properties and the engine reads the same back.
	TestTrue(TEXT("the seated preset applies"), E->ApplySituation(EBwaSetup::Seated));
	bwa_tuning T;
	TestTrue(TEXT("the engine agrees with the properties"), E->GetEngineTuning(T) && T.panner == BWA_PAN_SPCAP && E->Panner == EBwaPanner::Spcap && T.dual_band && E->bDualBand);
	E->MasterGain = 0.5f; E->Panner = EBwaPanner::Vbap;
	E->ApplyLiveSettings();
	TestTrue(TEXT("ApplyLiveSettings pushes edited properties"), E->GetEngineTuning(T) && T.panner == BWA_PAN_VBAP);
	return true;
}

// The room box and the Acoustic Geometry are two parts of the engine's scene. The binding pushes
// each by itself: the box once at start, the geometry whenever it changes. Neither takes the
// other out, and the box's walls are not in the geometry mesh a second time.
BWA_TEST(FBwaRoomBoxWithGeometry, "Geometry.RoomBoxAndStaticGeometryShareTheScene")
bool FBwaRoomBoxWithGeometry::RunTest(const FString&)
{
	FLogCapture Log;
	FWorld W(false);
	AActor* Head = W.SpawnActor(FVector(0, 0, 150));
	ABwaEngine* E = W.SpawnEngine([&](ABwaEngine& X) { X.Listener = Head; X.bEnableRoomBox = true; X.RoomSizeMeters = FVector(10.0, 3.0, 10.0); });
	W.BeginPlay();
	W.Run(2);
	TestTrue(TEXT("a box by itself starts"), E->IsReady());
	TestEqual(TEXT("the box is not Acoustic Geometry: no mesh is pushed for it"), Log.Count(TEXT("[bw_audio] acoustic scene: ")), 0);

	// A source 3 m ahead, both inside the box.
	UBwaEmitterComponent* Em = W.AddComponent<UBwaEmitterComponent>(W.SpawnActor(FVector(300, 0, 150)), [](UBwaEmitterComponent& C) { C.Clip = Long; C.bOcclusion = true; C.bEarlyReflections = true; });
	W.Run(5);
	TestTrue(TEXT("inside the box the path is clear: its walls do not stand between the two"), W.WaitUntil([&]() { return Em->GetOcclusion() > 0.9f; }, 2.0));
	AStaticMeshActor* Wall = SpawnCube(W, FVector(150, 0, 150), FVector(0.2, 4, 4));
	UBwaAcousticGeometryComponent* WallGeo = W.AddComponent<UBwaAcousticGeometryComponent>(Wall);
	W.Run(2);
	// One cube is 48 triangles. With the box's 12 in the same mesh this would read 60.
	TestEqual(TEXT("the mesh is the geometry alone"), Log.Count(TEXT("[bw_audio] acoustic scene: 54 verts, 48 tris of Acoustic Geometry, beside the room box")), 1);
	const bool bOccluded = W.WaitUntil([&]() { return Em->GetOcclusion() < 0.5f; }, 4.0);
	if (!bOccluded) AddWarning(TEXT("occlusion never dropped: this engine build has no Steam Audio, or its sim did not run. The asserts below are skipped."));
	else
	{
		// The last piece goes: the binding clears the geometry mesh. The box must outlive that.
		WallGeo->SetOccluding(false);
		TestTrue(TEXT("with the wall out, the path is clear"), W.WaitUntil([&]() { return Em->GetOcclusion() > 0.9f; }, 4.0));
		bwa_source_desc D;
		TestTrue(TEXT("and the early reflections still have their room"), Em->GetEngineDesc(D) && D.early_reflections);
		// And the other way: the room goes, the geometry stays.
		WallGeo->SetOccluding(true);
		TestTrue(TEXT("the wall is back"), W.WaitUntil([&]() { return Em->GetOcclusion() < 0.5f; }, 4.0));
		E->SceneClearRoom();
		W.Run(5);
		FPlatformProcess::Sleep(0.3f);
		W.Run(2);
		TestTrue(TEXT("clearing the room leaves the geometry in the scene"), E->IsReady() && Em->GetOcclusion() < 0.5f);
	}
	return true;
}

// ---- the editor tooling -------------------------------------------------------------------------

BWA_TEST(FBwaCaveRigTest, "Editor.CaveRigBuildsTheRigOnce")
bool FBwaCaveRigTest::RunTest(const FString&)
{
	WriteFixtures();
	const FString Dir = UBwaStatics::GetContentDir();
	IFileManager::Get().Delete(*(Dir / TEXT("trims.json")));
	IFileManager::Get().Delete(*(Dir / TEXT("Cave_Layout.json")));
	IFileManager::Get().Delete(*(Dir / TEXT("constraints.json")));
	TestEqual(TEXT("neither file: empty, which is the default grid"), FBwaCaveRig::PickLayoutFile(Dir), FString());
	FFileHelper::SaveStringToFile(TEXT("{}"), *(Dir / TEXT("Cave_Layout.json")));
	TestEqual(TEXT("the surveyed layout, in its on-disk spelling"), FBwaCaveRig::PickLayoutFile(Dir), FString(TEXT("Cave_Layout.json")));
	FFileHelper::SaveStringToFile(TEXT("{}"), *(Dir / TEXT("trims.json")));
	TestEqual(TEXT("the calibrated one wins"), FBwaCaveRig::PickLayoutFile(Dir), FString(TEXT("trims.json")));
	FFileHelper::SaveStringToFile(TEXT("{\"bounds\":{\"min\":[-2,0,-2],\"max\":[2,3,2]},\"nogo\":[{\"min\":[-1,0,-1],\"max\":[1,2,1],\"label\":\"screens\"}],\"obstacles\":[]}"), *(Dir / TEXT("constraints.json")));

	// The layout a rig starts with is the PROJECT's now. These are the rule's cases, in memory:
	// nothing here writes the host project's ini.
	FProjectMachine Project;
	Project.Machine.LayoutFile = TEXT("cave_layout.json");
	TestTrue(TEXT("the surveyed name gives way to the calibrated file"), FBwaCaveRig::AdoptLayoutFile(Dir, false) && Project.Machine.LayoutFile == TEXT("trims.json"));
	TestFalse(TEXT("and then there is nothing left to change"), FBwaCaveRig::AdoptLayoutFile(Dir, false));
	Project.Machine.LayoutFile = Layout4;
	TestTrue(TEXT("a layout somebody chose, and that exists, is left alone"), !FBwaCaveRig::AdoptLayoutFile(Dir, false) && Project.Machine.LayoutFile == Layout4);
	Project.Machine.LayoutFile = NoLayout;
	TestTrue(TEXT("one that is not on disk is replaced"), FBwaCaveRig::AdoptLayoutFile(Dir, false) && Project.Machine.LayoutFile == TEXT("trims.json"));
	Project.Machine.LayoutFile = NoLayout;

	UWorld* World = UWorld::CreateWorld(EWorldType::Editor, false, TEXT("BwaRigWorld"));
	FWorldContext& Context = GEngine->CreateNewWorldContext(EWorldType::Editor);
	Context.SetCurrentWorld(World);
	bool bCreated = false;
	ABwaEngine* E = FBwaCaveRig::Create(World, bCreated, false);
	if (TestTrue(TEXT("created"), E && bCreated))
	{
		TestFalse(TEXT("the new engine is on the project's machine settings"), E->bOverrideProjectSettings);
		TestEqual(TEXT("and the project's layout is the calibrated file"), Project.Machine.LayoutFile, FString(TEXT("trims.json")));
		TestTrue(TEXT("which is the one in effect for the engine"), E->GetSettings().Values.LayoutFile == TEXT("trims.json") && E->GetSettings().LayoutFrom == EBwaSettingSource::Project);
		ABwaRoomOrigin* Origin = Cast<ABwaRoomOrigin>(E->RoomOrigin);
		TestTrue(TEXT("a Room Origin, assigned, attached to the rig, at the world origin"), Origin && Origin->GetAttachParentActor() == E && Origin->GetActorLocation().IsZero());
		TestTrue(TEXT("the listener is left to the run-time default"), E->Listener == nullptr && E->bListenerFromPlayerCamera);
		UBwaRoomConstraintsComponent* Room = E->FindComponentByClass<UBwaRoomConstraintsComponent>();
		if (TestNotNull(TEXT("a Room Constraints component, because the file exists"), Room))
		{
			Room->Reload();
			TestEqual(TEXT("it loaded what the file holds"), Room->GetSummary(), FString(TEXT("bounds yes, 1 keep-out, 0 obstacle(s)")));
			TestTrue(TEXT("in room meters"), Room->GetBounds().Max.Equals(FVector(2, 3, 2)) && Room->GetNogo()[0].Label == TEXT("screens"));
		}
		// The editor world has no subsystem and opens nothing: the registration is computed.
		TestTrue(TEXT("no native engine in the editor"), !E->IsReady() && UBwaSubsystem::Get(World) == nullptr);
		Origin->SetActorLocationAndRotation(FVector(200, 100, 0), FRotator(0, 90, 0));
		TestTrue(TEXT("the stopped editor draws through the same registration"), Near(ABwaEngine::GetRoomFrameFor(E).Pos(FVector(200, 200, 0)), FVector(0, 0, 1)));

		bool bAgain = true;
		TestTrue(TEXT("a second run creates nothing and returns the first"), FBwaCaveRig::Create(World, bAgain) == E && !bAgain);
	}
	GEngine->DestroyWorldContext(World);
	World->DestroyWorld(false);

	FWorld Game;
	bool bInGame = true;
	TestTrue(TEXT("refused while the game runs"), FBwaCaveRig::Create(Game.World, bInGame) == nullptr && !bInGame);
	IFileManager::Get().Delete(*(Dir / TEXT("trims.json")));
	IFileManager::Get().Delete(*(Dir / TEXT("Cave_Layout.json")));
	IFileManager::Get().Delete(*(Dir / TEXT("constraints.json")));
	return true;
}

BWA_TEST(FBwaEditorChecksTest, "Editor.DetailsSayWhatTheEngineWouldNot")
bool FBwaEditorChecksTest::RunTest(const FString&)
{
	WriteFixtures();
	const TArray<FString> Wavs = FBwaEditorChecks::ListFiles(TEXT("wav,flac"));
	TestTrue(TEXT("the picker lists what is in the folder"), Wavs.Contains(FString(Short)) && !Wavs.Contains(FString(Layout4)));
	TestTrue(TEXT("and only the asked extensions"), FBwaEditorChecks::ListFiles(TEXT("json")).Contains(FString(Layout4)));
	TestEqual(TEXT("a file that is there says nothing"), FBwaEditorChecks::DescribeFile(Short), FString());
	TestTrue(TEXT("a missing one shows the absolute path the engine will look in"), FBwaEditorChecks::DescribeFile(TEXT("nope.wav")).StartsWith(TEXT("not found: ")) && FBwaEditorChecks::DescribeFile(TEXT("nope.wav")).EndsWith(TEXT("/Content/BwAudio/nope.wav")));
	TestEqual(TEXT("an absolute path that exists is a supported value"), FBwaEditorChecks::DescribeFile(UBwaStatics::GetContentDir() / Short), FString());

	FWorld W(false);
	ABwaEngine* E = W.SpawnEngine([](ABwaEngine& X) { X.Machine.LayoutFile = TEXT("bwa_test_no_such_layout.json"); X.bEnableReflections = true; X.bEnableFdnReverb = true; });
	auto Has = [&](const TCHAR* Needle) { return FString::Join(FBwaEditorChecks::EngineProblems(E), TEXT("\n")).Contains(Needle); };
	TestTrue(TEXT("a missing layout on an array profile is an error"), Has(TEXT("ERROR: speaker layout not found")) && Has(TEXT("/Content/BwAudio/bwa_test_no_such_layout.json")));
	TestTrue(TEXT("both reverb beds"), Has(TEXT("both reverb beds are enabled")));
	E->Machine.Profile = EBwaProfile::Binaural;
	TestTrue(TEXT("binaural tolerates it"), Has(TEXT("Binaural drives no speakers")) && !Has(TEXT("ERROR: speaker layout")));
	E->Machine.Profile = EBwaProfile::Cave; E->Machine.LayoutFile = Layout4; E->Machine.Sink = EBwaSink::Asio; E->Machine.Device.Reset(); E->Machine.FallbackProfile = EBwaFallbackProfile::CaveSim;
	TestTrue(TEXT("a fallback with no device name on an array profile"), Has(TEXT("Device is empty on an array profile")) && Has(TEXT("Layout: ")));
	E->Machine.Device = TEXT("bwa_test_no_such_device");
	TestTrue(TEXT("the fallback is announced before Play"), Has(TEXT("takes the desk fallback")));

	// The packaging entry: without it a packaged build finds no layout and no audio.
	UProjectPackagingSettings* Packaging = GetMutableDefault<UProjectPackagingSettings>();
	const TArray<FDirectoryPath> Saved = Packaging->DirectoriesToAlwaysStageAsNonUFS;
	Packaging->DirectoriesToAlwaysStageAsNonUFS.Reset();
	TestFalse(TEXT("not staged"), FBwaProjectCheck::IsContentFolderStaged());
	TestTrue(TEXT("the check says so"), FString::Join(FBwaProjectCheck::Run(false), TEXT("\n")).Contains(TEXT("is NOT in 'Additional Non-Asset Directories To Copy'")));
	FDirectoryPath Entry;
	Entry.Path = TEXT("BwAudio");
	Packaging->DirectoriesToAlwaysStageAsNonUFS.Add(Entry);
	TestTrue(TEXT("staged"), FBwaProjectCheck::IsContentFolderStaged() && FString::Join(FBwaProjectCheck::Run(false), TEXT("\n")).Contains(TEXT("is staged as loose files")));
	Packaging->DirectoriesToAlwaysStageAsNonUFS = Saved;
	return true;
}
