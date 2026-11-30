// The throwaway host project's runtime module. It gives the project a game target to build and
// package, and it carries the PROBE: with -HostProbe on the command line it puts a BwAudio Engine
// into the game world the way a level would, lets it run for a second, logs one line that starts
// with BWA_PROBE, and quits. run_unreal_tests.cmake uses it to check the binding in processes the
// automation suite cannot be: a packaged game, and a node of an nDisplay cluster.
//
// The probe's engine sets NO machine settings. It runs on the project's, from this project's
// Config/DefaultGame.ini (the offline sink, and a layout file that does not exist), plus whatever
// -Bwa switches the runner puts on the command line. So a probe that starts at all has read the
// ini AND a command-line override: with either one lost, the layout does not load and the array
// profile refuses to start.
//
// The switches are -HostProbe, not -BwaProbe: every switch that starts with -Bwa belongs to the
// plugin, and it refuses one it does not know.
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
		if (!FParse::Param(FCommandLine::Get(), TEXT("HostProbe"))) return;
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
		// -HostProbeTracked: the level of a rig, whose engine reads the tracker itself. On the
		// desk fallback the pose must come from Unreal all the same.
		E->bFeedListener = !FParse::Param(FCommandLine::Get(), TEXT("HostProbeTracked"));
		// Never a real device from a probe. The sink used to be set here. Now it comes from the
		// ini and the command line, and an ini that was not read would mean the struct's default:
		// Auto, the machine's real output. So the probe looks at what is in effect, and an engine
		// that could open a device is told that it does not own audio. The runner then fails on
		// owns=0. A named ASIO device is allowed only when it is the one that cannot exist.
		const FBwaMachineSettings& Use = E->GetSettings().Values;
		auto Offline = [](EBwaSink S) { return S == EBwaSink::Null || S == EBwaSink::Manual; };
		const bool bNoSuchDevice = Use.Sink == EBwaSink::Asio && Use.Device.StartsWith(TEXT("bwa probe no such device"));
		if (!(Offline(Use.Sink) || bNoSuchDevice) || !(Use.FallbackProfile == EBwaFallbackProfile::None || Offline(Use.FallbackSink)))
		{
			UE_LOG(LogBwAudio, Error, TEXT("BWA_PROBE_UNSAFE: the settings in effect could open a real audio device, so the probe's engine "
				"will not start: %s"), *E->GetSettings().Describe());
			E->bOwnsAudio = false;
		}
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
		// this line at the same moment. So a node logs, then LINGERS (-HostProbeLinger=seconds)
		// before it quits, long enough for the slowest node to have logged too.
		if (bLogged)
		{
			if (FPlatformTime::Seconds() - LoggedAt < Linger) return true;
			FPlatformMisc::RequestExit(false);
			return false;
		}
		bLogged = true;
		LoggedAt = FPlatformTime::Seconds();
		FParse::Value(FCommandLine::Get(), TEXT("HostProbeLinger="), Linger);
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