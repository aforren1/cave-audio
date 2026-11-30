// BwaNDisplayTests.cpp - the nDisplay integration, compiled only in the suite's nDisplay
// configuration (BwaTests.Build.cs). These run in the editor, where nDisplay is NOT a cluster, so
// they cover the provider's registration, the editor and PIE answers, and the frame. The cluster
// answers (the primary owns audio, the view origin is the listener) cannot be staged in an editor
// process: the fake provider in BwaRigTests covers that logic, and run_unreal_tests.cmake's
// cluster probe covers the real thing on one node.
#include "BwaTestHarness.h"

#if WITH_BWA_NDISPLAY

#include "BwaEditorTools.h"
#include "BwaNDisplay.h"
#include "BwaViews.h"
#include "DisplayClusterRootActor.h"
#include "IDisplayCluster.h"

using namespace BwaTest;

BWA_TEST(FBwaNDisplayProviderTest, "NDisplay.ProviderIsRegisteredAndTheEditorIsNotACluster")
bool FBwaNDisplayProviderTest::RunTest(const FString&)
{
	const IBwaClusterProvider* Provider = FBwaCluster::GetProvider();
	if (!TestNotNull(TEXT("BwAudioNDisplay registered a provider at module load"), Provider)) return false;
	TestEqual(TEXT("it is nDisplay's"), Provider->GetProviderName(), FString(TEXT("nDisplay")));
	TestTrue(TEXT("nDisplay is loaded, and this process is not a cluster node"), IDisplayCluster::IsAvailable() && !FBwaNDisplay::IsClusterNode() && !FBwaNDisplay::IsPrimaryNode());
	TestFalse(TEXT("so the provider reports no cluster session"), Provider->IsClusterSession());

	// Not a cluster: this process owns audio, and the desk fallback is allowed as in any editor.
	FLogCapture Log;
	FWorld W;
	ABwaEngine* E = W.SpawnEngine([](ABwaEngine& X) { X.Machine.FallbackProfile = EBwaFallbackProfile::Binaural; });
	TestTrue(TEXT("the editor owns audio with nDisplay enabled"), E->OwnsAudio() && E->IsReady());
	TestTrue(TEXT("and may take a desk fallback"), E->IsFallbackAllowed());
	// Only a cluster node waits for nDisplay to name its root actor. Here nothing is pending, so
	// the registration line is logged in the bring-up. The cluster side of this is the probe in
	// run_unreal_tests.cmake, which requires exactly one registration line per node, on the stage.
	TestTrue(TEXT("outside a cluster no root actor is pending"), !Provider->IsRoomOriginPending(W.World) && !FBwaNDisplay::IsRootActorPending(W.World) && !E->IsClusterFramePending());
	TestEqual(TEXT("so the registration line is logged at once"), Log.Count(TEXT("[bw_audio] registration:")), 1);
	return true;
}

BWA_TEST(FBwaNDisplayFrameTest, "NDisplay.RootActorIsTheRoomOrigin")
bool FBwaNDisplayFrameTest::RunTest(const FString&)
{
	FWorld W(false);
	ADisplayClusterRootActor* Root = W.World->SpawnActor<ADisplayClusterRootActor>(ADisplayClusterRootActor::StaticClass(), FTransform(FRotator(0, 90, 0), FVector(200, 100, 0)));
	if (!TestNotNull(TEXT("an nDisplay root actor in the level"), Root)) return false;
	TestTrue(TEXT("found"), FBwaNDisplay::FindRootActor(W.World) == Root);
	USceneComponent* View = FBwaNDisplay::FindViewOrigin(W.World);
	TestTrue(TEXT("its common view point is a component of the root actor"), View && View->GetOwner() == Root);
	TestTrue(TEXT("the listener is NOT taken from it outside a cluster"), FBwaCluster::GetProvider()->FindListenerComponent(W.World) == nullptr);

	AActor* Head = W.SpawnActor(FVector(200, 200, 170));
	ABwaEngine* E = W.SpawnEngine([&](ABwaEngine& X) { X.Listener = Head; });
	UBwaSubsystem* Sub = UBwaSubsystem::Get(W.World);
	TestTrue(TEXT("with Room Origin empty the root actor is the origin, from the claim on"), E->ResolveRoomOriginActor() == Root);
	// The root's own frame is the room frame: its forward (+X) is room +z, its right (+Y) is room
	// right (-x), its up is room up, and its location is the room origin.
	TestTrue(TEXT("root forward is room ahead"), Near(Sub->GetRoomFrame().Pos(Root->GetActorLocation() + Root->GetActorForwardVector() * 100.0), FVector(0, 0, 1)));
	TestTrue(TEXT("root right is room right"), Near(Sub->GetRoomFrame().Pos(Root->GetActorLocation() + Root->GetActorRightVector() * 100.0), FVector(-1, 0, 0)));
	TestTrue(TEXT("root up is room up"), Near(Sub->GetRoomFrame().Pos(Root->GetActorLocation() + FVector(0, 0, 100)), FVector(0, 1, 0)));
	W.BeginPlay();
	W.Run(2);
	TestTrue(TEXT("a head 1 m in front of the stage is 1 m ahead in the room"), Near(W.ListenerRoom(), FVector(0, 1.7, 1), 1e-3));
	// The stage is moved through the level: the room goes with it.
	Root->SetActorLocationAndRotation(FVector(-400, 0, 0), FRotator(0, 0, 0));
	W.Tick(1);
	TestTrue(TEXT("followed"), Near(Sub->GetRoomFrame().Pos(FVector(-300, 0, 0)), FVector(0, 0, 1)));

	E->bUseClusterFrame = false;
	W.Tick(1);
	// The origin was held, so turning the switch off reads as "the origin is gone": the last
	// registration stays. A level that does not want the stage's frame says so before play.
	TestTrue(TEXT("Use Cluster Frame off stops following"), E->ResolveRoomOriginActor() == nullptr);
	return true;
}

BWA_TEST(FBwaNDisplayRigTest, "NDisplay.CaveRigAttachesTheRoomOriginToTheStage")
bool FBwaNDisplayRigTest::RunTest(const FString&)
{
	UWorld* World = UWorld::CreateWorld(EWorldType::Editor, false, TEXT("BwaNDisplayRigWorld"));
	FWorldContext& Context = GEngine->CreateNewWorldContext(EWorldType::Editor);
	Context.SetCurrentWorld(World);
	ADisplayClusterRootActor* Root = World->SpawnActor<ADisplayClusterRootActor>(ADisplayClusterRootActor::StaticClass(), FTransform(FRotator(0, 90, 0), FVector(200, 100, 0)));
	bool bCreated = false;
	ABwaEngine* E = FBwaCaveRig::Create(World, bCreated);
	if (TestTrue(TEXT("created"), E && bCreated && Root))
	{
		AActor* Origin = E->RoomOrigin;
		TestTrue(TEXT("Room Origin is a child of the nDisplay root actor"), Origin && Origin->GetAttachParentActor() == Root);
		TestTrue(TEXT("with a zero relative transform: it IS the stage's frame"), Origin && Origin->GetActorTransform().Equals(Root->GetActorTransform(), 1e-6));
		TestTrue(TEXT("and the stopped editor's registration is the stage's"), Near(ABwaEngine::GetRoomFrameFor(E).Pos(FVector(200, 200, 0)), FVector(0, 0, 1)));
		// The layout's front is the stage's back: turn the Room Origin, not the stage.
		Origin->SetActorRelativeRotation(FRotator(0, 180, 0));
		TestTrue(TEXT("a half turn of the Room Origin turns the room and leaves the stage"), Near(ABwaEngine::GetRoomFrameFor(E).Pos(FVector(200, 200, 0)), FVector(0, 0, -1)) && Root->GetActorRotation().Equals(FRotator(0, 90, 0), 1e-4));
		Root->SetActorLocation(FVector(0, 0, 0));
		TestTrue(TEXT("and it travels with the stage"), Near(ABwaEngine::GetRoomFrameFor(E).Pos(FVector(0, 100, 0)), FVector(0, 0, -1)));
	}
	GEngine->DestroyWorldContext(World);
	World->DestroyWorld(false);
	return true;
}

#endif // WITH_BWA_NDISPLAY