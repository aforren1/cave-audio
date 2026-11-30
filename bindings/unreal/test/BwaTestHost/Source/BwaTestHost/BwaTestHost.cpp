// The throwaway host project's runtime module. It gives the project a game target to build and
// package, and it carries the PROBE: with -BwaProbe on the command line it puts a BwAudio Engine
// (offline sink) into the game world the way a level would, lets it run for a second, logs one
// line that starts with BWA_PROBE, and quits. run_unreal_tests.cmake uses it to check the binding
// in processes the automation suite cannot be: a packaged game, and a node of an nDisplay cluster.
#include "BwaEngine.h"
#include "BwaSource.h"
#include "BwaStatics.h"
#include "Containers/Ticker.h"
#include "Engine/World.h"
#include "Misc/CommandLine.h"
#include "Misc/CoreDelegates.h"
#include "Misc/Parse.h"
#include "Modules/ModuleManager.h"

class FBwaTestHostModule : public FDefaultGameModuleImpl
{
public:
	virtual void StartupModule() override
	{
		if (!FParse::Param(FCommandLine::Get(), TEXT("BwaProbe"))) return;
		InitHandle = FWorldDelegates::OnWorldInitializedActors.AddRaw(this, &FBwaTestHostModule::OnActorsInitialized);
	}

	virtual void ShutdownModule() override
	{
		FWorldDelegates::OnWorldInitializedActors.Remove(InitHandle);
		FTSTicker::GetCoreTicker().RemoveTicker(TickHandle);
	}

private:
	// After the level's actors are initialized and before the world begins play: where a rig
	// saved in the level is when UBwaSubsystem::OnWorldBeginPlay brings it up.
	void OnActorsInitialized(const FActorsInitializedParams& Params)
	{
		UWorld* World = Params.World;
		if (!World || !World->IsGameWorld() || Engine.IsValid()) return;
		ABwaEngine* E = World->SpawnActorDeferred<ABwaEngine>(ABwaEngine::StaticClass(), FTransform::Identity);
		E->Profile = EBwaProfile::Cave;
		E->Sink = EBwaSink::Null;                   // never a real device from a probe
		E->LayoutFile = TEXT("probe_layout.json");  // a loose file: the packaged build must find it
		E->FallbackProfile = EBwaFallbackProfile::Binaural;
		E->FallbackSink = EBwaSink::Null;
		E->FinishSpawning(FTransform::Identity);
		Engine = E;
		AActor* Holder = World->SpawnActor<AActor>();
		Emitter = NewObject<UBwaEmitterComponent>(Holder);
		Emitter->Clip = TEXT("probe_click.wav");
		Emitter->bLoop = true;
		Holder->SetRootComponent(Emitter.Get());
		Emitter->RegisterComponent();
		TickHandle = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateRaw(this, &FBwaTestHostModule::Tick), 0.f);
		Started = FPlatformTime::Seconds();
	}

	bool Tick(float)
	{
		const ABwaEngine* E = Engine.Get();
		if (E && E->IsDecided() && FPlatformTime::Seconds() - Started < 3.0) return true;
		// A cluster node that quits takes the other nodes down with it, and they do not all reach
		// this line at the same moment. So a node logs, then LINGERS (-BwaProbeLinger=seconds)
		// before it quits, long enough for the slowest node to have logged too.
		if (bLogged)
		{
			if (FPlatformTime::Seconds() - LoggedAt < Linger) return true;
			FPlatformMisc::RequestExit(false);
			return false;
		}
		bLogged = true;
		LoggedAt = FPlatformTime::Seconds();
		FParse::Value(FCommandLine::Get(), TEXT("BwaProbeLinger="), Linger);
		const UBwaEmitterComponent* Em = Emitter.Get();
		UE_LOG(LogBwAudio, Display, TEXT("BWA_PROBE decided=%d owns=%d ready=%d fallback=%d backend=%s channels=%d playing=%d playhead=%lld dsp=%lld origin=%s listener=%s content=%s"),
			E && E->IsDecided(), E && E->OwnsAudio(), E && E->IsReady(), E && E->IsUsingFallback(), E ? *E->GetBackend() : TEXT("-"),
			E ? E->GetChannelCount() : 0, Em && Em->IsPlaying(), Em ? Em->GetPlayheadFrames() : 0, E ? E->GetDspTimeFrames() : 0,
			E && E->ResolveRoomOriginActor() ? *E->ResolveRoomOriginActor()->GetClass()->GetName() : TEXT("none"),
			E && E->GetBoundListener() ? *E->GetBoundListener()->GetClass()->GetName() : TEXT("none"), *UBwaStatics::GetContentDir());
		return true;
	}

	TWeakObjectPtr<ABwaEngine> Engine;
	TWeakObjectPtr<UBwaEmitterComponent> Emitter;
	FDelegateHandle InitHandle;
	FTSTicker::FDelegateHandle TickHandle;
	double Started = 0.0;
	double LoggedAt = 0.0;
	double Linger = 0.5;
	bool bLogged = false;
};

IMPLEMENT_PRIMARY_GAME_MODULE(FBwaTestHostModule, BwaTestHost, "BwaTestHost");