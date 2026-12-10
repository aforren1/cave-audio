#include "BwaEngine.h"
#include "BwaBed.h"
#include "BwaCluster.h"
#include "BwaGeometry.h"
#include "BwaSource.h"
#include "BwaStatics.h"
#include "Camera/PlayerCameraManager.h"
#include "Components/SceneComponent.h"
#include "Dom/JsonObject.h"
#include "DrawDebugHelpers.h"
#include "Engine/Engine.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "GameFramework/PlayerController.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include <limits>

namespace
{
	// One native engine per process. Two PIE clients in one editor process are two worlds, and the
	// second must not open the device again.
	TWeakObjectPtr<ABwaEngine> GActiveEngine;

	const double ListenerSearchEveryS = 0.25;
	const double ListenerSearchSlowEveryS = 1.0;
	const double ListenerMarginM = 1.0;
	const double ListenerWarnEveryS = 30.0;
	const double ListenerGraceS = 5.0;

	bool InEditor() { return FBwaTestSeams::EditorCheck ? FBwaTestSeams::EditorCheck() : GIsEditor; }
	bool IsDevBuild()
	{
		if (InEditor()) return true;
#if UE_BUILD_SHIPPING
		const bool bDev = false;
#else
		const bool bDev = true;
#endif
		return FBwaTestSeams::DevBuildCheck ? FBwaTestSeams::DevBuildCheck() : bDev;
	}

	FString DeviceText(const FString& D) { return D.IsEmpty() ? FString(TEXT("(default)")) : FString::Printf(TEXT("'%s'"), *D); }
	FString EnumText(EBwaProfile P) { return StaticEnum<EBwaProfile>()->GetNameStringByValue((int64)P); }
	FString EnumText(EBwaSink S) { return StaticEnum<EBwaSink>()->GetNameStringByValue((int64)S); }
	FString VecText(const FVector& V) { return FString::Printf(TEXT("(%.3f, %.3f, %.3f)"), V.X, V.Y, V.Z); }

	double OutsideBy(const FVector& P, const FVector& Lo, const FVector& Hi)
	{
		return FVector(FMath::Max3(Lo.X - P.X, P.X - Hi.X, 0.0), FMath::Max3(Lo.Y - P.Y, P.Y - Hi.Y, 0.0),
		               FMath::Max3(Lo.Z - P.Z, P.Z - Hi.Z, 0.0)).Size();
	}
}

// ---- UBwaSubsystem ------------------------------------------------------------------------------

UBwaSubsystem* UBwaSubsystem::Get(const UObject* WorldContext)
{
	const UWorld* World = WorldContext ? WorldContext->GetWorld() : nullptr;
	return World ? World->GetSubsystem<UBwaSubsystem>() : nullptr;
}

bool UBwaSubsystem::DoesSupportWorldType(const EWorldType::Type WorldType) const
{
	// The editor world gets none: nothing may open an audio device because a level was opened.
	return WorldType == EWorldType::Game || WorldType == EWorldType::PIE;
}

void UBwaSubsystem::Initialize(FSubsystemCollectionBase& Collection)
{
	Super::Initialize(Collection);
	TickStartHandle = FWorldDelegates::OnWorldTickStart.AddUObject(this, &UBwaSubsystem::HandleTickStart);
	PostActorTickHandle = FWorldDelegates::OnWorldPostActorTick.AddUObject(this, &UBwaSubsystem::HandlePostActorTick);
	TickEndHandle = FWorldDelegates::OnWorldTickEnd.AddUObject(this, &UBwaSubsystem::HandleTickEnd);
}

void UBwaSubsystem::Deinitialize()
{
	FWorldDelegates::OnWorldTickStart.Remove(TickStartHandle);
	FWorldDelegates::OnWorldPostActorTick.Remove(PostActorTickHandle);
	FWorldDelegates::OnWorldTickEnd.Remove(TickEndHandle);
	// The engine actor's EndPlay normally ran first. A world destroyed without one must still not
	// leave a device open.
	if (ABwaEngine* E = Engine.Get()) E->TearDown();
	Clients.Reset();
	Super::Deinitialize();
}

void UBwaSubsystem::OnWorldBeginPlay(UWorld& InWorld)
{
	Super::OnWorldBeginPlay(InWorld);
	// Before any actor's BeginPlay, so a level's components find the engine running in theirs.
	if (ABwaEngine* E = Engine.Get())
	{
		if (E->bAutoStart) E->StartNow();
	}
}

void UBwaSubsystem::HandleTickStart(UWorld* World, ELevelTick, float)
{
	if (World == GetWorld()) bPumpedThisTick = false;
}

void UBwaSubsystem::HandlePostActorTick(UWorld* World, ELevelTick, float)
{
	if (World != GetWorld()) return;
	bPumpedThisTick = true;
	if (ABwaEngine* E = Engine.Get()) E->Pump();
}

void UBwaSubsystem::HandleTickEnd(UWorld* World, ELevelTick, float)
{
	// A paused world ticks no actors and broadcasts no post-actor-tick. The commit and the event
	// drains still have to run: sounds end while the game is paused.
	if (World != GetWorld() || bPumpedThisTick) return;
	bPumpedThisTick = true;
	if (ABwaEngine* E = Engine.Get()) E->Pump();
}

ABwaEngine* UBwaSubsystem::GetReadyEngine() const
{
	ABwaEngine* E = Engine.Get();
	return E && E->IsDecided() && E->IsReady() ? E : nullptr;
}

bool UBwaSubsystem::SetRoomFrame(const FBwaRoomFrame& Frame)
{
	if (Frame.Equals(RoomFrame)) return false;
	RoomFrame = Frame;
	++RoomRevision;
	return true;
}

void UBwaSubsystem::AddClient(FBwaClient* Client) { if (Client) Clients.AddUnique(Client); }
void UBwaSubsystem::RemoveClient(FBwaClient* Client) { Clients.Remove(Client); }

void UBwaSubsystem::AddStaticGeometry(UBwaAcousticGeometryComponent* Geometry)
{
	StaticGeometry.AddUnique(Geometry);
	if (ABwaEngine* E = Engine.Get()) E->StaticGeometryChanged(Geometry, true);
}

void UBwaSubsystem::RemoveStaticGeometry(UBwaAcousticGeometryComponent* Geometry)
{
	StaticGeometry.Remove(Geometry);
	if (ABwaEngine* E = Engine.Get()) E->StaticGeometryChanged(Geometry, false);
}

bool UBwaSubsystem::ClaimEngine(ABwaEngine* InEngine)
{
	if (Engine.IsValid() && Engine.Get() != InEngine) return false;
	Engine = InEngine;
	return true;
}

void UBwaSubsystem::ReleaseEngine(ABwaEngine* InEngine)
{
	if (Engine.Get() != InEngine) return;
	Engine.Reset();
	SetRoomFrame(FBwaRoomFrame());      // the registration belongs to the engine actor
}

void UBwaSubsystem::NotifyDecided(ABwaEngine* InEngine)
{
	// A copy: a client may create or destroy components, which add and remove clients.
	const TArray<FBwaClient*> Copy = Clients;
	for (FBwaClient* C : Copy) if (Clients.Contains(C)) C->BwaEngineDecided(InEngine);
}

void UBwaSubsystem::NotifyGone()
{
	const TArray<FBwaClient*> Copy = Clients;
	for (FBwaClient* C : Copy) if (Clients.Contains(C)) C->BwaEngineGone();
}

// ---- ABwaEngine: lifecycle ----------------------------------------------------------------------

ABwaEngine::ABwaEngine()
{
	// The tick only draws the debug view. The audio frame is the subsystem's hook, not this.
	PrimaryActorTick.bCanEverTick = true;
	PrimaryActorTick.bStartWithTickEnabled = true;
	RootComponent = CreateDefaultSubobject<USceneComponent>(TEXT("Root"));
}

ABwaEngine* ABwaEngine::GetBwaEngine(const UObject* WorldContextObject)
{
	UBwaSubsystem* Sub = UBwaSubsystem::Get(WorldContextObject);
	return Sub ? Sub->GetEngine() : nullptr;
}

bool ABwaEngine::ShouldOwnAudio_Implementation()
{
	FString Why;
	const bool bOwns = FBwaCluster::AskOwnsAudio(Why);
	UE_LOG(LogBwAudio, Log, TEXT("[bw_audio] audio ownership: %s (%s)"), bOwns ? TEXT("this process") : TEXT("another node"), *Why);
	return bOwns;
}

// The claim and the room, and nothing else: every node of a cluster draws through the
// registration from the first frame, so it must not depend on who owns audio or wait for the
// answer. The ownership decision and the native engine are StartNow's.
void ABwaEngine::PostInitializeComponents()
{
	Super::PostInitializeComponents();
	UBwaSubsystem* Sub = UBwaSubsystem::Get(this);
	if (!Sub) return;
	if (!Sub->ClaimEngine(this))
	{
		bDuplicate = true;
		UE_LOG(LogBwAudio, Error, TEXT("[bw_audio] a second BwAudio Engine ('%s') in a world that already has '%s'. One engine "
			"per world: this one stays inert, and the first keeps its layout and Room Origin."), *GetName(), *GetNameSafe(Sub->GetEngine()));
		return;
	}
	ApplyRoomOrigin();
}

void ABwaEngine::BeginPlay()
{
	Super::BeginPlay();
	// The level's own engine came up in UBwaSubsystem::OnWorldBeginPlay. This is for one that
	// arrived later: spawned at run time, or streamed in.
	if (bAutoStart) StartNow();
}

void ABwaEngine::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	TearDown();
	Super::EndPlay(EndPlayReason);
}

void ABwaEngine::StartNow()
{
	if (bDuplicate || bBringUpBegun) return;
	UBwaSubsystem* Sub = UBwaSubsystem::Get(this);
	if (!Sub || Sub->GetEngine() != this) return;
	bBringUpBegun = true;
	// Before the bring-up, which looks for the listener: a cluster integration that has not named
	// its origin yet can only offer a guess, and a head bound to the wrong stage stays bound.
	bClusterFrameHeld = ClusterFrameUnknown();
	ClusterFrameHeldSince = FPlatformTime::Seconds();
	BringUp();
	bDecided = true;
	// A fallback that did not start is not in use: GetActiveProfile reads as Profile again.
	if (!IsReady()) bFallbackTaken = false;
	// On every node, the ones without audio included: they all draw with this registration. A
	// held one is logged by SettleClusterFrame, once it says where the room really is.
	if (!bClusterFrameHeld) LogRegistration();
	RunDeferred();
	Sub->NotifyDecided(this);
}

void ABwaEngine::TearDown()
{
	UBwaSubsystem* Sub = UBwaSubsystem::Get(this);
	const bool bMine = Sub && Sub->GetEngine() == this;
	// Components first: they forget their handles without calling the ABI, and bwa_destroy below
	// takes every voice, bed and mesh with it.
	if (bMine && Handle) Sub->NotifyGone();
	if (Handle)
	{
		bwa_engine* Dead = Handle;
		Handle = nullptr;
		if (bStarted) bwa_stop(Dead);
		bwa_destroy(Dead);
		UE_LOG(LogBwAudio, Log, TEXT("[bw_audio] stopped"));
	}
	bStarted = false;
	bFallbackTaken = false;
	bClusterFrameHeld = false;
	bSettingsFrozen = false;
	Sources.Reset(); Beds.Reset(); SourcesByHandle.Reset(); BedsByHandle.Reset();
	Deferred.Reset(); LoadFailed.Reset(); MaterialCache.Reset(); PresetCache.Reset();
	BakedGeometry.Reset(); SpeakerCache.Reset();
	bHasStaticMesh = bStaticHasGeometry = bRebakeStatic = bGroundSet = bSceneSizeLogged = false;
	if (GActiveEngine.Get() == this) GActiveEngine.Reset();
	if (bMine) Sub->ReleaseEngine(this);
}

const FBwaEffectiveSettings& ABwaEngine::GetSettings() const
{
	if (!bSettingsFrozen)
	{
		const UBwaSettings* Project = GetDefault<UBwaSettings>();
		Effective.Assign(Project->Machine, Project->bDeskFallbackOnCluster, bOverrideProjectSettings ? &Machine : nullptr, FBwaCommandLine::OfProcess());
	}
	return Effective;
}

EBwaProfile ABwaEngine::GetActiveProfile() const { return bFallbackTaken ? ActiveProfile : GetSettings().Values.Profile; }

bool ABwaEngine::IsFallbackAllowed() const
{
	const FBwaEffectiveSettings& S = GetSettings();
	if (S.Values.FallbackProfile == EBwaFallbackProfile::None) return false;
	// A node of a running cluster is the rig. A device missing there is a fault to see, never a
	// reason to play to somebody's headphones. The one exception is asked for by name: a cluster
	// rehearsed on a workstation. It holds for the node that owns audio only, and never in a
	// Shipping build, whatever Fallback Only In Dev Builds says: that switch is the level's or
	// the project's, and neither may arm this on the rig.
	const IBwaClusterProvider* Provider = FBwaCluster::GetProvider();
	if (Provider && Provider->IsClusterSession()) return S.bDeskFallbackOnCluster && bOwnsAudioDecision && IsDevBuild();
	return !S.Values.bFallbackOnlyInDevBuilds || IsDevBuild();
}

FString ABwaEngine::GetBackend() const
{
	return Handle ? FBwaNative::Str(bwa_get_audio_backend(Handle)) : FString(TEXT("none"));
}

void ABwaEngine::BringUp()
{
	const UWorld* World = GetWorld();
	if (World && World->GetNetMode() == NM_DedicatedServer)
	{
		UE_LOG(LogBwAudio, Log, TEXT("[bw_audio] dedicated server: no audio engine."));
		return;
	}
	// Which machine settings this engine runs with, decided once and logged on every node, the
	// ones without audio included: a log then shows why a machine did what it did, and a bad
	// switch is reported wherever the operator looks.
	GetSettings();
	bSettingsFrozen = true;
	const FBwaMachineSettings& Use = Effective.Values;
	UE_LOG(LogBwAudio, Log, TEXT("[bw_audio] settings: %s"), *Effective.Describe());
	for (const FString& Problem : Effective.Errors) UE_LOG(LogBwAudio, Error, TEXT("[bw_audio] command line: %s"), *Problem);
	// An nDisplay node with nothing to tell it its role: every node would open the device.
	if (!FBwaCluster::GetProvider() && !FBwaCluster::OwnsAudioPredicate && FParse::Param(FCommandLine::Get(), TEXT("dc_cluster")))
	{
		UE_LOG(LogBwAudio, Error, TEXT("[bw_audio] this process is an nDisplay cluster node (-dc_cluster), but the BwAudioNDisplay plugin is not "
			"enabled and no FBwaCluster::OwnsAudioPredicate is set, so EVERY node opens the audio device. Enable BwAudioNDisplay: tick "
			"'BwAudio for nDisplay' in Edit > Plugins, or run Tools > BwAudio > Check Project in the editor."));
	}
	bOwnsAudioDecision = bOwnsAudio && ShouldOwnAudio();
	if (bOwnsAudioDecision && GActiveEngine.IsValid() && GActiveEngine.Get() != this)
	{
		UE_LOG(LogBwAudio, Warning, TEXT("[bw_audio] another world in this process already runs the native engine ('%s'), so "
			"this one does not own audio. A second PIE client is the usual cause."), *GActiveEngine->GetPathName());
		bOwnsAudioDecision = false;
	}
	if (!bOwnsAudioDecision)
	{
		UE_LOG(LogBwAudio, Log, TEXT("[bw_audio] this process does not own audio: no device opened, no native engine. Room Origin still applies."));
		return;
	}
	// The one check the rule itself cannot make, because it reads the disk. A layout named for
	// this launch that is not there is a typo. The array profiles would refuse it further down,
	// but Binaural tolerates a missing layout and would run the default grid in its place. Only
	// on the node that owns audio: a launcher gives every node the same switches, and the file
	// may be on the audio machine alone.
	if (Effective.LayoutFrom == EBwaSettingSource::CommandLine && !Use.LayoutFile.IsEmpty() && !FPaths::FileExists(UBwaStatics::ResolveAssetPath(Use.LayoutFile)))
	{
		Effective.Errors.Add(FString::Printf(TEXT("-BwaLayout=%s names '%s', which does not exist."), *Use.LayoutFile, *UBwaStatics::ResolveAssetPath(Use.LayoutFile)));
		UE_LOG(LogBwAudio, Error, TEXT("[bw_audio] command line: %s"), *Effective.Errors.Last());
	}
	if (!Effective.IsValid())
	{
		// Not with the values that did parse, and not with the project's: a launch that asked for
		// something this could not read must not run something else in its place.
		UE_LOG(LogBwAudio, Error, TEXT("[bw_audio] NO AUDIO: the command line has %d BwAudio switch(es) that cannot be used (above). Refusing to "
			"start. Correct the command line and launch again."), Effective.Errors.Num());
		return;
	}
	if (!FBwaNative::IsReady())
	{
		UE_LOG(LogBwAudio, Error, TEXT("[bw_audio] the engine library is not usable (%s). Refusing to start."), *FBwaNative::GetLoadError());
		return;
	}

	// The desk fallback, decided here: after the ownership decision (a node that does not own
	// audio never reaches this line) and before bwa_create, from the device lists. Never after a
	// failed bwa_start: a device that is present and will not open is a rig fault.
	EBwaProfile UseProfile = Use.Profile;
	EBwaSink UseSink = Use.Sink;
	FString UseDevice = Use.Device;
	int32 UseFlags = Use.SinkFlags;
	bFallbackTaken = false;
	const bool bAllowed = IsFallbackAllowed();
	if (bAllowed && !(FBwaTestSeams::PresentCheck ? FBwaTestSeams::PresentCheck() : UBwaStatics::IsDevicePresent(Use.Profile, Use.Sink, Use.Device)))
	{
		UseProfile = static_cast<EBwaProfile>(Use.FallbackProfile);
		UseSink = Use.FallbackSink;
		UseDevice = Use.FallbackDevice;
		UseFlags = Use.FallbackSinkFlags;
		bFallbackTaken = true;
		ActiveProfile = UseProfile;
		const FString Msg = FString::Printf(TEXT("[bw_audio] DESK FALLBACK: the primary device is not on this machine (profile %s, sink %s, "
			"device %s). Running profile %s on sink %s, device %s instead."), *EnumText(Use.Profile), *EnumText(Use.Sink), *DeviceText(Use.Device),
			*EnumText(UseProfile), *EnumText(UseSink), *DeviceText(UseDevice));
		const IBwaClusterProvider* Cluster = FBwaCluster::GetProvider();
		if (Cluster && Cluster->IsClusterSession())
		{
			// Always an error, whatever the build: the one place where a cluster node plays to a
			// desk output, and the line an operator must not miss if this is the rig after all.
			UE_LOG(LogBwAudio, Error, TEXT("%s This is a CLUSTER REHEARSAL: the fallback runs on this %s cluster node only because %s allows it. "
				"If this machine is the rig, remove that, and check Device and the driver."), *Msg, *Cluster->GetProviderName(),
				Effective.DeskFallbackOnClusterFrom == EBwaSettingSource::CommandLine ? TEXT("-BwaDeskFallback on the command line")
				: TEXT("Project Settings > Plugins > BwAudio > Desk Fallback On A Cluster Node"));
		}
		// In a packaged build this is a development build that may be standing on the rig, where
		// the same line means a typo in Device or a driver that is not installed.
		else if (InEditor()) { UE_LOG(LogBwAudio, Warning, TEXT("%s"), *Msg); }
		else { UE_LOG(LogBwAudio, Error, TEXT("%s This is a development build: if this machine is the rig, check Device and the driver."), *Msg); }
	}

	// Empty maps to layout_path = NULL, the ABI's only way to run the default grid.
	FString LayoutFull = Use.LayoutFile.IsEmpty() ? FString() : UBwaStatics::ResolveAssetPath(Use.LayoutFile);
	// Binaural drives no speakers: the layout only places the virtual speakers the diffuse bed
	// decodes through, and the default grid serves that. A file that exists still has to load.
	if (!LayoutFull.IsEmpty() && UseProfile == EBwaProfile::Binaural && !FPaths::FileExists(LayoutFull))
	{
		UE_LOG(LogBwAudio, Log, TEXT("[bw_audio] Binaural: no layout at '%s', so the diffuse bed decodes through the built-in default grid. "
			"The array profiles need the file."), *LayoutFull);
		LayoutFull.Reset();
	}

	const FTCHARToUTF8 LayoutUtf8(*LayoutFull);
	const FTCHARToUTF8 DeviceUtf8(*UseDevice);
	bwa_desc Cfg;
	FMemory::Memzero(Cfg);
	Cfg.profile = static_cast<bwa_profile>(UseProfile);
	Cfg.layout_path = LayoutFull.IsEmpty() ? nullptr : LayoutUtf8.Get();
	Cfg.sample_rate = (uint32)FMath::Max(Use.SampleRate, 0);
	Cfg.block_size = (uint32)FMath::Max(Use.BlockSize, 0);
	Cfg.sink = static_cast<bwa_sink_type>(UseSink);
	Cfg.device = UseDevice.IsEmpty() ? nullptr : DeviceUtf8.Get();
	Cfg.sink_flags = (uint32)UseFlags;
	Cfg.enable_pathing = bEnablePathing;
	Cfg.bed_decoder = static_cast<bwa_bed_decoder>(BedDecoder);
	Handle = bwa_create(&Cfg);
	if (!Handle)
	{
		UE_LOG(LogBwAudio, Error, TEXT("[bw_audio] bwa_create failed"));
		return;
	}

	// The layout resolves inside bwa_create, so the channel count is known here, and it is the
	// LAYOUT's speaker count. A failed EXPLICIT load leaves bwa_create usable on the default grid,
	// and bwa_start then REFUSES the session. Report it HERE, where the message can name the file.
	// bwa_get_layout_error and not bwa_last_error: the same refusal covers Bed Decoder = Layout on
	// a layout with no bed_decode block, where the file DID load (or there is no file), and "did
	// not load" would send the user to the wrong fix.
	Channels = bwa_get_channel_count(Handle);
	EngineRate = bwa_get_sample_rate(Handle);
	if (const char* LayoutErr = bwa_get_layout_error(Handle))
	{
		UE_LOG(LogBwAudio, Error, TEXT("[bw_audio] %s cannot run this session, so bwa_start will REFUSE it (BWA_ERR_LAYOUT). %s%s. Reason: %s"),
			LayoutFull.IsEmpty() ? TEXT("the built-in default speaker grid") : *FString::Printf(TEXT("layout '%s'"), *LayoutFull),
			LayoutFull.IsEmpty() ? TEXT("Set a Layout File that has a bed_decode block")
				: TEXT("Fix the file, or clear Layout File to run the built-in default speaker grid deliberately"),
			BedDecoder == EBwaBedDecoder::Layout ? TEXT(", or pick another Bed Decoder") : TEXT(""), UTF8_TO_TCHAR(LayoutErr));
	}

	ApplyLoadTimeSettings();
	SetupScene();

	if (bwa_start(Handle) != BWA_OK)
	{
		UE_LOG(LogBwAudio, Error, TEXT("[bw_audio] bwa_start failed: %s"), *FBwaNative::LastError(Handle));
		bwa_destroy(Handle);
		Handle = nullptr;
		return;
	}
	bStarted = true;
	GActiveEngine = this;
	// Paused is standing state with no property behind it, so no settings push carries it.
	if (bPaused) bwa_set_paused(Handle, true);

	// The fallback was set and allowed, the device lists said the primary is here, and Auto still
	// ended on the offline sink: the device is listed and did not open. The check cannot see
	// that, so the level is silent, and that must not pass quietly.
	const bool bLandedOnNull = bwa_get_sink_type(Handle) == BWA_SINK_NULL;
	if (bAllowed && !bFallbackTaken && Use.Sink != EBwaSink::Null && Use.Sink != EBwaSink::Manual && bLandedOnNull)
	{
		UE_LOG(LogBwAudio, Error, TEXT("[bw_audio] NO AUDIO, and the desk fallback did NOT trigger: the primary device (profile %s, sink %s, "
			"device %s) is listed on this machine but did not open, so the engine runs the silent offline sink. Reason: %s. The check reads "
			"device lists: an installed driver with its hardware unplugged, too few channels, a busy device or a wrong rate all read as "
			"present. On the rig: fix the device. At a desk: launch this machine with -BwaProfile=%s -BwaSink=Auto -BwaDevice=default."),
			*EnumText(Use.Profile), *EnumText(Use.Sink), *DeviceText(Use.Device), *FBwaNative::LastError(Handle),
			*EnumText(static_cast<EBwaProfile>(Use.FallbackProfile)));
	}
	// The other silent ending: the fallback was taken and IT did not open.
	if (bFallbackTaken && UseSink != EBwaSink::Null && UseSink != EBwaSink::Manual && bLandedOnNull)
	{
		UE_LOG(LogBwAudio, Error, TEXT("[bw_audio] DESK FALLBACK has NO AUDIO either: the fallback (profile %s, sink %s, device %s) did not "
			"open, so the engine runs the silent offline sink. Reason: %s. Connect headphones or another output, or set Fallback Device to "
			"a device this machine has (UBwaStatics::GetDevices lists them; empty is the default output)."),
			*EnumText(UseProfile), *EnumText(UseSink), *DeviceText(UseDevice), *FBwaNative::LastError(Handle));
	}

	if (FeedsListener()) ResolveListener(true);

	if (!bFeedListener && bFallbackTaken)
	{
		// The fallback with internal tracking: the tracker is the rig's Motive, which a desk does
		// not have, and a connect toward it would open a socket and report success. Feed the pose
		// from Unreal instead.
		FVector P; FQuat Q; FString Name;
		const bool bHas = ReadListenerPose(P, Q, Name);
		// A cluster node binds the cluster's view origin, and not before the integration has
		// named its origin. What ReadListenerPose finds until then is not what will be followed.
		const bool bViewOriginComing = bClusterFrameHeld && !ListenerOverride.IsValid() && !IsValid(Listener) && ListenerExpected();
		UE_LOG(LogBwAudio, Warning, TEXT("[bw_audio] DESK FALLBACK: Feed Listener is off, but the tracker is not connected on the fallback. "
			"The listener follows %s."), bViewOriginComing ? TEXT("the cluster's view origin, as soon as the cluster integration has named its origin")
			: bHas ? *Name : TEXT("the Listener actor, the Listener Tag or the player camera once one exists; until then it stays at the array centroid"));
	}
	else if (!bFeedListener)
	{
		// Internal tracking: connect the engine to the NatNet stream itself. Not fatal: the engine
		// keeps rendering from the committed pose, loudly.
		const FBwaTrackerRequest Request(Use);
		if (bwa_tracker_connect(Handle, &Request.Desc) != BWA_OK)
		{
			UE_LOG(LogBwAudio, Error, TEXT("[bw_audio] tracker connect failed (listener stays at the committed pose): %s"), *FBwaNative::LastError(Handle));
		}
	}

	UE_LOG(LogBwAudio, Log, TEXT("[bw_audio] started, profile=%s, backend=%s, channels=%u"), *EnumText(UseProfile), *GetBackend(), Channels);

	// Feeding the pose from Unreal with nothing to feed it FROM is a silent no-op: the listener
	// stays at the array centroid and every source is panned for a head that never moves.
	if (bFeedListener && !IsValid(Listener) && !ListenerOverride.IsValid() && !ListenerExpected() && !bListenerFromPlayerCamera)
	{
		UE_LOG(LogBwAudio, Warning, TEXT("[bw_audio] Feed Listener is on but there is no listener: no Listener actor, no Listener Tag, and "
			"Listener From Player Camera is off. The listener will never move from the array centroid. Assign the tracked head, or turn "
			"Feed Listener off to let the engine read NatNet itself."));
	}

	// The plugin turns Unreal's audio off in a game process by itself (BwAudioModule.cpp). A
	// device that is open all the same has one of three causes, and each has a different remedy.
	if (!InEditor() && GEngine && GEngine->UseSound())
	{
		const TCHAR* Why = TEXT("Turn on Project Settings > Plugins > BwAudio > Turn Off Unreal Audio In Game, or launch with -nosound.");
		if (FParse::Param(FCommandLine::Get(), TEXT("enablesound"))) Why = TEXT("The command line has -enablesound, which asks for it.");
		else if (FBwaNative::TurnedUnrealAudioOff()) Why = TEXT("The plugin turned it off and something chose an audio module all the same: "
			"on an editor executable that is Editor Preferences > Audio > Platform Audio API, or -DeterministicAudio. Launch with -nosound.");
		UE_LOG(LogBwAudio, Warning, TEXT("[bw_audio] Unreal's own audio device is open too. It wastes CPU, can contend for the monitor's "
			"output device, and plays any stray Unreal sound the wrong way. %s"), Why);
	}
}

// One line that makes a wrong Room Origin visible in the log: where the room frame sits in the
// level, and where that puts the head. Printed once the bring-up has decided, on every node, and
// each time a late-bound listener binds.
void ABwaEngine::LogRegistration()
{
	const AActor* O = ResolveRoomOriginActor();
	const FString Origin = O
		? FString::Printf(TEXT("Room Origin '%s' at world %s cm, yaw %.1f deg"), *O->GetName(), *VecText(O->GetActorLocation()), O->GetActorRotation().Yaw)
		: FString(TEXT("no Room Origin (the room frame is the Unreal world: room x = -Y, y = Z, z = X, in meters)"));
	FString Where;
	FVector P; FQuat Q; FString Name;
	if (!IsReady()) Where = TEXT("no listener is fed on this node");
	else if (!FeedsListener()) Where = TEXT("listener from the tracker");
	else if (ReadListenerPose(P, Q, Name)) Where = FString::Printf(TEXT("listener %s at room %s"), *Name, *VecText(P));
	else Where = TEXT("no listener yet");
	UE_LOG(LogBwAudio, Log, TEXT("[bw_audio] registration: %s; %s."), *Origin, *Where);
}

// Empty and 0 are passed on as NULL and 0, never replaced here by the NatNet defaults: the engine
// owns those, and its default for the interface is a decision it makes per connect (the adapter
// that routes to the server), which a value filled in here would take away from it.
FBwaTrackerRequest::FBwaTrackerRequest(const FBwaMachineSettings& Settings)
	: Server(*Settings.NatNetServer.TrimStartAndEnd())
	, Body(*Settings.NatNetRigidBody.TrimStartAndEnd())
	, Multicast(*Settings.NatNetMulticastGroup.TrimStartAndEnd())
	, LocalInterface(*Settings.NatNetLocalInterface.TrimStartAndEnd())
{
	FMemory::Memzero(Desc);
	auto OrNull = [](const FTCHARToUTF8& Text) -> const char* { return Text.Length() > 0 ? Text.Get() : nullptr; };
	Desc.server = OrNull(Server);
	Desc.multicast = OrNull(Multicast);
	Desc.local_iface = OrNull(LocalInterface);
	Desc.data_port = (uint16)FMath::Clamp(Settings.NatNetDataPort, 0, 65535);
	Desc.command_port = (uint16)FMath::Clamp(Settings.NatNetCommandPort, 0, 65535);
	const FString BodyText = Settings.NatNetRigidBody.TrimStartAndEnd();
	if (BodyText.IsNumeric()) Desc.rigid_body_id = FCString::Atoi(*BodyText);
	else Desc.rigid_body_name = OrNull(Body);
}

bool ABwaEngine::DeferToStart(UActorComponent* Component, TFunction<void()> Call)
{
	UBwaSubsystem* Sub = UBwaSubsystem::Get(Component);
	ABwaEngine* E = Sub ? Sub->GetEngine() : nullptr;
	// An engine that does not start by itself can wait minutes for StartNow, and calls held that
	// long would all replay in one frame. There they stay the no-ops they are with no engine.
	if (!E || E->bDecided || E->bDuplicate || !E->bAutoStart) return false;
	E->Deferred.Emplace(Component, MoveTemp(Call));
	return true;
}

void ABwaEngine::RunDeferred()
{
	TArray<TPair<TWeakObjectPtr<UActorComponent>, TFunction<void()>>> Calls = MoveTemp(Deferred);
	Deferred.Reset();
	for (auto& C : Calls)
	{
		if (!IsReady()) break;                          // a call may destroy the engine
		const UActorComponent* Comp = C.Key.Get();
		if (!Comp || !Comp->HasBegunPlay()) continue; // dropped: its component is gone
		C.Value();
	}
}

bool ABwaEngine::ReadyFor(const TCHAR* Call)
{
	if (IsReady()) return true;
	if (!bDecided && !bEarlyCallWarned)
	{
		bEarlyCallWarned = true;
		UE_LOG(LogBwAudio, Warning, TEXT("[bw_audio] ABwaEngine::%s was called before the engine's bring-up, so it did nothing. Call it "
			"from BeginPlay or later, or call StartNow first. (Warns once.)"), Call);
	}
	return false;
}

// ---- settings -----------------------------------------------------------------------------------

// Everything the engine wants set BEFORE bwa_start (the reverb beds; the bed decoder and pathing
// ride bwa_desc), plus the live knobs, so the level STARTS in the state the Details panel shows.
void ABwaEngine::ApplyLoadTimeSettings()
{
	if (bEnableReflections && bEnableFdnReverb)
	{
		UE_LOG(LogBwAudio, Warning, TEXT("[bw_audio] both reverb beds enabled, and they share ONE reverb tap. Using the FDN (it takes the "
			"tap) and ignoring the Steam bed. Tick only one."));
	}
	if (bEnableFdnReverb)
	{
		const UBwaSubsystem* Sub = UBwaSubsystem::Get(this);
		const FVector D = FdnDecayDirection.IsNearlyZero() || !Sub ? FVector::ZeroVector
			: Sub->GetRoomFrame().Dir(FdnDecayDirection.GetSafeNormal());      // a direction: no registration offset
		bwa_fdn_desc Fc;
		FMemory::Memzero(Fc);
		Fc.enabled = 1;
		Fc.rt60_low_s = FdnRt60LowSeconds;
		Fc.rt60_high_s = FdnRt60HighSeconds;
		Fc.xover_hz = FdnCrossoverHz;
		Fc.decay_dir[0] = (float)D.X; Fc.decay_dir[1] = (float)D.Y; Fc.decay_dir[2] = (float)D.Z;
		Fc.decay_factor = FdnDecayFactor;
		bwa_fdn_config(Handle, &Fc);
	}
	else if (bEnableReflections)
	{
		bwa_reflections_desc Rc;
		FMemory::Memzero(Rc);
		Rc.ir_seconds = ReverbSeconds;
		Rc.order = (uint32)ReflectionOrder;
		Rc.enabled = 1;
		Rc.bake = bBakeReflections ? 1 : 0;
		bwa_reflections_config(Handle, &Rc);
	}
	ApplyLiveSettings();
}

// The live A/B surface: safe to re-push at any time (each call is atomic or ramped engine-side).
void ABwaEngine::ApplyLiveSettings()
{
	if (!Handle) return;
	LimiterCeiling = FMath::Clamp(LimiterCeiling, 0.001f, 1.f);     // the engine IGNORES <= 0
	bwa_set_panner(Handle, static_cast<bwa_panner>(Panner));
	bwa_set_dual_band(Handle, bDualBand);
	bwa_set_dual_band_cap(Handle, bDualBandCap);
	bwa_set_spcap_focus(Handle, SpcapFocus, SpcapDensity);
	bwa_set_dbap_direction_exponent(Handle, DbapDirectionExponent);
	bwa_set_spread_mode(Handle, static_cast<bwa_spread_mode>(SpreadMode));
	bwa_set_decorrelation(Handle, bDecorrelation);
	bwa_set_near_spread(Handle, NearSpreadRadius);
	bwa_set_hole_spread(Handle, HoleSpread);
	bwa_set_speed_of_sound(Handle, SpeedOfSound);
	bwa_set_bed_renderer(Handle, static_cast<bwa_bed_renderer>(BedRenderer));
	bwa_set_max_re(Handle, bMaxRe);
	bwa_set_max_re_split(Handle, bMaxReSplit);
	bwa_set_tracked_room_eq(Handle, bTrackedRoomEq);
	bwa_set_tracked_directivity(Handle, bTrackedDirectivity);
	bwa_set_tracked_align_guards(Handle, TrackedAlignDeadZone, TrackedAlignSlewFramesPerSecond);
	bwa_set_tracked_align(Handle, bTrackedAlign);
	bwa_set_master_gain(Handle, MasterGain);
	bwa_set_reverb_gain(Handle, ReverbGain);         // valid before start: seeds whichever bed bwa_start creates
	bwa_set_early_reflections_gain(Handle, EarlyReflectionGain);
	bwa_set_limiter(Handle, bLimiter);
	bwa_set_limiter_ceiling(Handle, LimiterCeiling);
	// Internal tracking only. A machine setting, so the value is the one the bring-up froze.
	bwa_set_pose_prediction(Handle, FeedsListener() ? 0.f : GetSettings().Values.PosePredictionSeconds);
}

// A preset seeds THE PROPERTIES, then re-pushes them. It deliberately does not call
// bwa_apply_tuning: the properties are the single source of truth, and an engine configured
// behind their back would show stale values and be reverted by the next edit.
bool ABwaEngine::ApplySituation(EBwaSetup Setup)
{
	if (!FBwaNative::IsReady()) return false;
	bwa_tuning T;
	FMemory::Memzero(T);
	bwa_tuning_preset(static_cast<bwa_setup>(Setup), &T);
	if (T.struct_size == 0) return false;
	Situation = Setup;
	Panner = static_cast<EBwaPanner>(T.panner);
	SpcapFocus = T.spcap_focus;
	SpcapDensity = T.spcap_density;
	bDualBand = T.dual_band;
	bDualBandCap = T.dual_band_cap;
	SpreadMode = static_cast<EBwaSpreadMode>(T.spread_mode);
	bDecorrelation = T.decorrelation;
	NearSpreadRadius = T.near_spread;
	HoleSpread = T.hole_spread;
	bMaxRe = T.max_re;
	bMaxReSplit = T.max_re_split;
	BedRenderer = static_cast<EBwaBedRenderer>(T.bed_renderer);
	bTrackedRoomEq = T.tracked_room_eq;
	bTrackedDirectivity = T.tracked_directivity;
	bTrackedAlign = T.tracked_align;
	TrackedAlignDeadZone = T.align_dead_zone_m;
	TrackedAlignSlewFramesPerSecond = T.align_slew_frames_per_s;
	ApplyLiveSettings();
	return true;
}

bool ABwaEngine::GetEngineTuning(bwa_tuning& Out) const { return Handle && bwa_get_tuning(Handle, &Out); }

void ABwaEngine::SetMasterGain(float Linear) { MasterGain = Linear; if (Handle) bwa_set_master_gain(Handle, Linear); }
void ABwaEngine::SetReverbGain(float Linear) { ReverbGain = Linear; if (Handle) bwa_set_reverb_gain(Handle, Linear); }
void ABwaEngine::SetEarlyReflectionGain(float Linear) { EarlyReflectionGain = Linear; if (Handle) bwa_set_early_reflections_gain(Handle, Linear); }
void ABwaEngine::SetSpeedOfSound(float MetersPerSecond) { SpeedOfSound = MetersPerSecond; if (Handle) bwa_set_speed_of_sound(Handle, MetersPerSecond); }
void ABwaEngine::SetPaused(bool bInPaused) { bPaused = bInPaused; if (Handle) bwa_set_paused(Handle, bInPaused); }
void ABwaEngine::SetGroupGain(int32 Group, float Linear) { if (ReadyFor(TEXT("SetGroupGain")) && Group >= 0) bwa_group_set_gain(Handle, (uint32)Group, Linear); }
void ABwaEngine::SetGroupPaused(int32 Group, bool bInPaused) { if (ReadyFor(TEXT("SetGroupPaused")) && Group >= 0) bwa_group_set_paused(Handle, (uint32)Group, bInPaused); }
void ABwaEngine::StopGroup(int32 Group) { if (ReadyFor(TEXT("StopGroup")) && Group >= 0) bwa_group_stop(Handle, (uint32)Group); }
void ABwaEngine::StopAll() { if (ReadyFor(TEXT("StopAll"))) bwa_stop_all(Handle); }

void ABwaEngine::FdnSetDecay(float Rt60LowSeconds, float Rt60HighSeconds, float CrossoverHz)
{
	if (Rt60LowSeconds > 0.f) FdnRt60LowSeconds = Rt60LowSeconds;
	if (Rt60HighSeconds > 0.f) FdnRt60HighSeconds = Rt60HighSeconds;
	if (CrossoverHz > 0.f) FdnCrossoverHz = CrossoverHz;
	if (Handle) bwa_fdn_set_decay(Handle, Rt60LowSeconds, Rt60HighSeconds, CrossoverHz);
}

void ABwaEngine::TestSignal(int32 Channel, EBwaTestKind Kind, float Gain)
{
	if (ReadyFor(TEXT("TestSignal")) && Channel >= 0) bwa_set_test_signal(Handle, (uint32)Channel, static_cast<bwa_test_kind>(Kind), Gain);
}

#if WITH_EDITOR
// Details-panel edits take effect live in PIE: that IS the workflow for the A/B knobs. The
// load-time properties (the reverb beds, the bed decoder, the room box) need a restart.
void ABwaEngine::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);
	LayoutCacheFrom.Reset();
	if (UBwaSubsystem::Get(this))
	{
		ApplyRoomOrigin();
		if (IsReady()) ApplyLiveSettings();
	}
}
#endif

// ---- assets -------------------------------------------------------------------------------------

uint32 ABwaEngine::AcquireImpl(const FString& Clip, uint32 Flags, bool bAsync)
{
	if (!ReadyFor(bAsync ? TEXT("AcquireAsync") : TEXT("Acquire")) || Clip.IsEmpty()) return 0;
	const FString Key = FString::Printf(TEXT("%u|%s"), Flags, *Clip);
	if (LoadFailed.Contains(Key)) return 0;             // already logged: do not hit the disk again
	const FTCHARToUTF8 Path(*UBwaStatics::ResolveAssetPath(Clip));
	const uint32 S = bAsync ? bwa_sound_acquire_async(Handle, Path.Get(), Flags) : bwa_sound_acquire(Handle, Path.Get(), Flags);
	if (S == 0)
	{
		LoadFailed.Add(Key);
		UE_LOG(LogBwAudio, Warning, TEXT("[bw_audio] load failed: %s (%s)"), *Clip, *FBwaNative::LastError(Handle));
	}
	return S;
}

uint32 ABwaEngine::Acquire(const FString& Clip, uint32 Flags) { return AcquireImpl(Clip, Flags, false); }
uint32 ABwaEngine::AcquireAsync(const FString& Clip, uint32 Flags) { return AcquireImpl(Clip, Flags, true); }

bool ABwaEngine::IsSoundReady(uint32 Sound, FString& OutError)
{
	OutError.Reset();
	if (!Handle || Sound == 0) return false;
	if (bwa_sound_is_ready(Handle, Sound)) return true;
	if (const char* E = bwa_last_error(Handle)) OutError = UTF8_TO_TCHAR(E);     // set by that call ONLY on a failed decode
	return false;
}

uint32 ABwaEngine::Find(const FString& Clip, uint32 Flags) const
{
	if (!Handle || Clip.IsEmpty()) return 0;
	const FTCHARToUTF8 Path(*UBwaStatics::ResolveAssetPath(Clip));
	return bwa_sound_find(Handle, Path.Get(), Flags);
}

bool ABwaEngine::Preload(const FString& Clip) { return Acquire(Clip, 0) != 0; }

int64 ABwaEngine::GetClipFrames(const FString& Clip)
{
	// Probe the cache first, so asking a resident clip its length costs no reference.
	uint32 S = Find(Clip, 0);
	if (S == 0) S = Acquire(Clip, 0);
	return S != 0 ? (int64)bwa_sound_get_frames(Handle, S) : 0;
}

int32 ABwaEngine::GetClipChannels(const FString& Clip)
{
	uint32 S = Find(Clip, 0);
	if (S == 0) S = Find(Clip, BWA_LOAD_AMBIX);
	if (S == 0) S = Acquire(Clip, 0);
	return S != 0 ? (int32)bwa_sound_get_channels(Handle, S) : 0;
}

// ---- readback -----------------------------------------------------------------------------------

int32 ABwaEngine::GetEngineSampleRate() const { return EngineRate > 0 ? (int32)EngineRate : GetSettings().Values.SampleRate; }

TArray<float> ABwaEngine::GetBusLevels() const
{
	TArray<float> Out;
	if (!Handle) return Out;
	Out.SetNumZeroed(Channels);
	bwa_get_bus_levels(Handle, Out.GetData(), Channels);
	return Out;
}

TArray<FVector> ABwaEngine::GetSpeakerPositionsRoom() const
{
	// No engine (a node that does not own audio, or a failed start): the layout FILE, so every
	// render node can still show the array. Empty for the default grid, which has no file.
	if (!Handle) return LayoutFileSpeakers();
	if (SpeakerCache.Num() != (int32)Channels)
	{
		TArray<float> Xyz;
		Xyz.SetNumZeroed(Channels * 3);
		bwa_get_speakers(Handle, Xyz.GetData(), Channels);
		SpeakerCache.SetNum(Channels);
		for (uint32 i = 0; i < Channels; ++i) SpeakerCache[i] = FVector(Xyz[i * 3], Xyz[i * 3 + 1], Xyz[i * 3 + 2]);
	}
	return SpeakerCache;
}

TArray<FVector> ABwaEngine::GetSpeakerPositionsWorld() const
{
	const FBwaRoomFrame Frame = GetRoomFrameFor(this);
	TArray<FVector> Out = GetSpeakerPositionsRoom();
	for (FVector& P : Out) P = Frame.FromRoom(P);
	return Out;
}

// The layout as authored, for when the engine is not up to ask. Only the speaker POSITIONS.
TArray<FVector> ABwaEngine::LayoutFileSpeakers() const
{
	// The layout in effect, which may be the project's or the command line's, not this actor's.
	const FString& LayoutFile = GetSettings().Values.LayoutFile;
	if (LayoutCacheFrom == LayoutFile) return LayoutCache;
	LayoutCacheFrom = LayoutFile;
	LayoutCache.Reset();
	if (LayoutFile.IsEmpty()) return LayoutCache;
	FString Text;
	TSharedPtr<FJsonObject> Root;
	if (!FFileHelper::LoadFileToString(Text, *UBwaStatics::ResolveAssetPath(LayoutFile))) return LayoutCache;
	if (!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Root) || !Root.IsValid()) return LayoutCache;
	const TArray<TSharedPtr<FJsonValue>>* Speakers = nullptr;
	if (!Root->TryGetArrayField(TEXT("speakers"), Speakers) || !Speakers) return LayoutCache;
	// Speakers are stored BY INDEX (the channel), not by array order.
	LayoutCache.SetNumZeroed(Speakers->Num());
	for (const TSharedPtr<FJsonValue>& V : *Speakers)
	{
		const TSharedPtr<FJsonObject>* S = nullptr;
		const TArray<TSharedPtr<FJsonValue>>* Pos = nullptr;
		int32 Index = -1;
		if (!V.IsValid() || !V->TryGetObject(S) || !S || !(*S)->TryGetNumberField(TEXT("index"), Index)) continue;
		if (!(*S)->TryGetArrayField(TEXT("position"), Pos) || !Pos || Pos->Num() < 3 || !LayoutCache.IsValidIndex(Index)) continue;
		LayoutCache[Index] = FVector((*Pos)[0]->AsNumber(), (*Pos)[1]->AsNumber(), (*Pos)[2]->AsNumber());
	}
	return LayoutCache;
}

int32 ABwaEngine::GetActiveVoices() const { return Handle ? (int32)bwa_get_active_voices(Handle) : 0; }

EBwaTrackerState ABwaEngine::GetTrackerStatus() const
{
	return Handle ? static_cast<EBwaTrackerState>(bwa_tracker_status(Handle)) : EBwaTrackerState::Disconnected;
}

FBwaHealth ABwaEngine::GetHealth() const
{
	FBwaHealth Out;
	bwa_health H;
	FMemory::Memzero(H);
	if (!Handle) return Out;
	Out.bValid = bwa_get_health(Handle, &H);
	Out.Blocks = (int64)H.blocks; Out.Xruns = (int64)H.xruns; Out.DroppedFrames = (int64)H.dropped_frames;
	Out.DriverResyncs = (int64)H.driver_resyncs; Out.LateBlocks = (int64)H.late_blocks; Out.StreamStarves = (int64)H.stream_starves;
	Out.PeakLoad = H.peak_load; Out.bDeviceLost = H.device_lost != 0;
	Out.bRoomEqBypassed = H.room_eq_bypassed != 0; Out.RoomEqBypasses = (int64)H.room_eq_bypasses;
	Out.bEqRoomMeasured = H.eq_room_measured != 0;
	return Out;
}

FBwaClockModel ABwaEngine::GetClockModel() const
{
	FBwaClockModel Out;
	bwa_clock_model M;
	FMemory::Memzero(M);
	if (!Handle || !bwa_get_clock_model(Handle, &M)) return Out;
	Out.bValid = true; Out.Ppm = M.ppm; Out.PpmSigma = M.ppm_sigma; Out.RateHz = M.rate_hz;
	Out.SpanSeconds = M.span_s; Out.JitterNs = M.jitter_ns; Out.Stamps = (int32)M.stamps;
	return Out;
}

bool ABwaEngine::GetListenerPoseRoom(FVector& OutPos, FQuat& OutRot) const
{
	if (!Handle) return false;
	float P[3], Q[4];
	bwa_get_listener_pose(Handle, P, Q);
	OutPos = FVector(P[0], P[1], P[2]);
	OutRot = FQuat(Q[0], Q[1], Q[2], Q[3]);
	return true;
}

// ---- clock --------------------------------------------------------------------------------------

int64 ABwaEngine::GetDspTimeFrames() const { return Handle ? (int64)bwa_get_dsp_time_frames(Handle) : 0; }
double ABwaEngine::GetDspTimeSeconds() const { return GetDspTimeFrames() / (double)GetEngineSampleRate(); }

bool ABwaEngine::GetClock(uint64& OutDspSample, uint64& OutHostTimeNs) const
{
	OutDspSample = 0; OutHostTimeNs = 0;
	return Handle && bwa_get_clock(Handle, &OutDspSample, &OutHostTimeNs);
}

int32 ABwaEngine::GetOutputLatencyFrames() const { return Handle ? (int32)bwa_get_output_latency_frames(Handle) : 0; }
double ABwaEngine::GetOutputLatencySeconds() const { return GetOutputLatencyFrames() / (double)GetEngineSampleRate(); }

bool ABwaEngine::TryDspTimeFramesForHostTime(int64 SwapHostTimeNs, int64& OutStartSample) const
{
	OutStartSample = 0;
	uint64 Cs, Ct;
	if (SwapHostTimeNs < 0 || !GetClock(Cs, Ct)) return false;
	// The manual sink's stamps are SYNTHESIZED from the sample position, so once it is pumped this
	// returns true and the mapping means nothing against a real host time: arithmetic tests only.
	const uint32 Lat = FBwaTestSeams::OutputLatencyCheck ? FBwaTestSeams::OutputLatencyCheck() : bwa_get_output_latency_frames(Handle);
	OutStartSample = (int64)UBwaStatics::DspTimeFramesForHostTime(Cs, Ct, (double)GetEngineSampleRate(), (uint64)SwapHostTimeNs, GetSettings().Values.DisplayLatencySeconds, Lat);
	return true;
}

// FPlatformTime::Seconds and the engine's host clock are both QPC on Windows, on different
// epochs. Sandwich one read of the host clock between two of Unreal's: the offset is then a
// measurement with a visible error bound, not an estimate that has to converge.
static double MeasurePlatformToHostOffset()
{
	const double A = FPlatformTime::Seconds();
	const uint64 H = bwa_host_time_ns();
	const double B = FPlatformTime::Seconds();
	return (double)H * 1e-9 - (A + B) * 0.5;
}

int64 ABwaEngine::DspTimeFramesAtPlatformSeconds(double PlatformSeconds) const
{
	if (!Handle) return 0;
	const double Rate = GetEngineSampleRate();
	uint64 Cs, Ct;
	if (!GetClock(Cs, Ct))
	{
		// No device stamp: pair the block counter with now. Good to about one block.
		const double Ahead = (PlatformSeconds - FPlatformTime::Seconds()) * Rate;
		return FMath::Max<int64>(0, GetDspTimeFrames() + (int64)FMath::RoundToDouble(Ahead));
	}
	const double HostSeconds = PlatformSeconds + MeasurePlatformToHostOffset();
	const double Ahead = (HostSeconds - (double)Ct * 1e-9) * Rate;
	return FMath::Max<int64>(0, (int64)Cs + (int64)FMath::RoundToDouble(Ahead));
}

double ABwaEngine::PlatformSecondsAtDspSample(int64 DspSample) const
{
	if (!Handle) return 0.0;
	const double Rate = GetEngineSampleRate();
	uint64 Cs, Ct;
	if (!GetClock(Cs, Ct)) return FPlatformTime::Seconds() + (double)(DspSample - GetDspTimeFrames()) / Rate;
	return (double)Ct * 1e-9 + (double)(DspSample - (int64)Cs) / Rate - MeasurePlatformToHostOffset();
}

const float* ABwaEngine::RenderBlock(int32 Blocks, uint32* OutChannels, uint32* OutFrames)
{
	if (!Handle || bwa_get_sink_type(Handle) != BWA_SINK_MANUAL) return nullptr;
	const float* Last = nullptr;
	for (int32 i = 0; i < Blocks; ++i) Last = bwa_render_block(Handle, OutChannels, OutFrames);
	return Last;
}

// ---- room registration --------------------------------------------------------------------------

AActor* ABwaEngine::ResolveRoomOriginActor() const
{
	// IsValid, not a null test: a destroyed actor is still a non-null pointer until the next GC.
	if (IsValid(RoomOrigin)) return RoomOrigin;
	if (bUseClusterFrame)
	{
		if (const IBwaClusterProvider* Provider = FBwaCluster::GetProvider()) return Provider->FindRoomOriginActor(GetWorld());
	}
	return nullptr;
}

FBwaRoomFrame ABwaEngine::GetRoomFrameFor(const UObject* WorldContextObject)
{
	if (const UBwaSubsystem* Sub = UBwaSubsystem::Get(WorldContextObject)) return Sub->GetRoomFrame();
	// The editor world has no subsystem: compute it from the level, so the debug views are right
	// while the editor is stopped.
	const UWorld* World = WorldContextObject ? WorldContextObject->GetWorld() : nullptr;
	if (World)
	{
		for (TActorIterator<ABwaEngine> It(World); It; ++It)
		{
			if (const AActor* O = It->ResolveRoomOriginActor()) return FBwaRoomFrame::FromOrigin(O->GetActorTransform());
			break;
		}
	}
	return FBwaRoomFrame();
}

// The subsystem holds the registration, and this engine is its owner while it lives. An origin
// that goes away DURING play keeps the last registration: a streamed-out level must not turn the
// room around mid-session.
bool ABwaEngine::ApplyRoomOrigin()
{
	UBwaSubsystem* Sub = UBwaSubsystem::Get(this);
	if (!Sub || bDuplicate || Sub->GetEngine() != this) return false;
	bool bChanged = false;
	if (AActor* Origin = ResolveRoomOriginActor())
	{
		const bool bFresh = OriginSeen.Get() != Origin;
		if (bFresh)                                     // a new origin gets its own warnings
		{
			OriginSeen = Origin;
			bOriginLostWarned = bOriginScaleWarned = bOriginTiltWarned = false;
		}
		bOriginHeld = true;
		bChanged = Sub->SetRoomFrame(FBwaRoomFrame::FromOrigin(Origin->GetActorTransform()));
		if (bChanged || bFresh) CheckOriginShape(Origin);
	}
	else if (bOriginHeld)
	{
		if (!bOriginLostWarned)
		{
			bOriginLostWarned = true;
			UE_LOG(LogBwAudio, Warning, TEXT("[bw_audio] Room Origin is gone (destroyed with its level, or cleared). Keeping the last "
				"registration until a new origin is assigned."));
		}
		return false;
	}
	else
	{
		OriginSeen.Reset();
		bChanged = Sub->SetRoomFrame(FBwaRoomFrame());
	}
	if (bChanged && IsReady() && bStarted) OnRegistrationChanged();
	return bChanged;
}

void ABwaEngine::CheckOriginShape(const AActor* Origin)
{
	const FVector Scale = Origin->GetActorTransform().GetScale3D();
	if (!bOriginScaleWarned && !Scale.Equals(FVector::OneVector, 1e-3))
	{
		bOriginScaleWarned = true;
		UE_LOG(LogBwAudio, Warning, TEXT("[bw_audio] Room Origin '%s' has a scale of %s. The scale is ignored: room meters are Unreal meters."),
			*Origin->GetName(), *Scale.ToString());
	}
	const double Tilt = FMath::RadiansToDegrees(FMath::Acos(FMath::Clamp(FVector::DotProduct(Origin->GetActorUpVector(), FVector::UpVector), -1.0, 1.0)));
	if (!bOriginTiltWarned && Tilt > 1.0)
	{
		bOriginTiltWarned = true;
		UE_LOG(LogBwAudio, Warning, TEXT("[bw_audio] Room Origin '%s' is tilted %.1f degrees from level. A CAVE floor origin should be level. "
			"Positions and directions follow the tilt, but SceneSetGround uses the origin's height only."), *Origin->GetName(), Tilt);
	}
}

// The registration moved while the engine runs. Positions follow by themselves (they are pushed
// every frame). These are the things that BAKED the old one. Not the room box: it is authored in
// room meters.
void ABwaEngine::OnRegistrationChanged()
{
	if (bStaticHasGeometry) bRebakeStatic = true;       // one BVH rebuild, this frame
	if (bGroundSet)
	{
		const UBwaSubsystem* Sub = UBwaSubsystem::Get(this);
		bwa_scene_set_ground(Handle, (float)Sub->GetRoomFrame().Height(GroundWorldZ), ResolveMaterial(GroundMaterial.Get()), bGroundPressureRelease);
	}
	// The FDN's decay direction rides bwa_fdn_config, which is load-time: the ABI has no live call.
	if (bEnableFdnReverb && !FdnDecayDirection.IsNearlyZero() && !bFdnDirectionWarned)
	{
		bFdnDirectionWarned = true;
		UE_LOG(LogBwAudio, Warning, TEXT("[bw_audio] %s. The FDN decay direction is load-time and keeps the room direction it had at start."),
			bClusterFrameHeld ? TEXT("The cluster integration named its origin after the engine started") : TEXT("Room Origin moved after start"));
	}
}

// ---- the listener -------------------------------------------------------------------------------

bool ABwaEngine::ListenerExpected() const
{
	if (FBwaCluster::ListenerProvider || !ListenerTag.IsNone()) return true;
	const IBwaClusterProvider* Provider = FBwaCluster::GetProvider();
	return bUseClusterFrame && Provider && Provider->IsClusterSession();
}

void ABwaEngine::SetListenerComponent(USceneComponent* Component)
{
	ListenerOverride = Component;
	bListenerSeen = bListenerArmed = false;
}

// The late-bound listener: a head that a VR toolkit spawns after the level starts. While nothing
// is assigned the engine asks FBwaCluster::ListenerProvider, then looks ListenerTag up, then asks
// the cluster integration for its view origin, on a timer: walking every actor is too slow for
// every frame and fast enough for four times a second. Once the warning has fired the tag is
// probably wrong, so it drops to once a second. A destroyed listener reads as empty again, so the
// same search re-binds it after a toolkit rebuilds its rig. True when this call bound one.
bool ABwaEngine::ResolveListener(bool bForce)
{
	if (ListenerOverride.IsValid() || IsValid(Listener) || BoundListener.IsValid()) { ListenerSearchSince = -1.0; return false; }
	if (!ListenerExpected()) return false;
	const double Now = FPlatformTime::Seconds();
	if (ListenerSearchSince < 0.0) { ListenerSearchSince = Now; bListenerSearchWarned = false; bForce = true; }
	if (!bForce && Now < ListenerSearchNext) return false;
	ListenerSearchNext = Now + (bListenerSearchWarned ? ListenerSearchSlowEveryS : ListenerSearchEveryS);
	++ListenerSearches;

	UWorld* World = GetWorld();
	USceneComponent* Found = FBwaCluster::ListenerProvider ? FBwaCluster::ListenerProvider(World) : nullptr;
	if (!Found && !ListenerTag.IsNone() && World)
	{
		for (TActorIterator<AActor> It(World); It; ++It)
		{
			if (It->ActorHasTag(ListenerTag) && It->GetRootComponent()) { Found = It->GetRootComponent(); break; }
		}
	}
	// Not while the cluster's origin is held: a binding lasts until its component dies, so a
	// view origin taken from a guessed stage would be followed for the whole session.
	if (!Found && bUseClusterFrame && !bClusterFrameHeld)
	{
		if (const IBwaClusterProvider* Provider = FBwaCluster::GetProvider()) Found = Provider->FindListenerComponent(World);
	}
	if (Found)
	{
		BoundListener = Found;
		ListenerSearchSince = -1.0;
		bListenerSeen = bListenerArmed = false;         // a new head gets its own placement grace
		return true;
	}
	if (!bListenerSearchWarned && Now - ListenerSearchSince > FBwaTestSeams::ListenerSearchWarnSeconds)
	{
		bListenerSearchWarned = true;
		UE_LOG(LogBwAudio, Warning, TEXT("[bw_audio] no listener after %.0f s: %s%s%s. The listener %s. Still looking, once a second."),
			FBwaTestSeams::ListenerSearchWarnSeconds,
			FBwaCluster::ListenerProvider ? TEXT("FBwaCluster::ListenerProvider returns null") : TEXT(""),
			FBwaCluster::ListenerProvider && !ListenerTag.IsNone() ? TEXT(" and ") : TEXT(""),
			!ListenerTag.IsNone() ? *FString::Printf(TEXT("no actor has the tag '%s'"), *ListenerTag.ToString())
			                      : (FBwaCluster::ListenerProvider ? TEXT("") : TEXT("the cluster integration has no view origin in this level")),
			bListenerFromPlayerCamera ? TEXT("follows the player camera meanwhile") : TEXT("stays at the array centroid"));
	}
	return false;
}

bool ABwaEngine::ClusterFrameUnknown() const
{
	const IBwaClusterProvider* Provider = bUseClusterFrame ? FBwaCluster::GetProvider() : nullptr;
	return Provider && Provider->IsRoomOriginPending(GetWorld());
}

// The cluster integration had not named its origin when this engine came up. nDisplay does it
// after the world's BeginPlay and before the first tick, so this normally ends in the first pump,
// ahead of the first commit: no source is ever committed through the guessed frame. The wait is
// bounded for a world nDisplay never starts a scene in (seamless travel), where the guess is all
// there will be.
void ABwaEngine::SettleClusterFrame()
{
	const bool bUnknown = ClusterFrameUnknown();
	const double Waited = FPlatformTime::Seconds() - ClusterFrameHeldSince;
	if (bUnknown && Waited < FBwaTestSeams::ClusterFrameWaitSeconds) return;
	bClusterFrameHeld = false;
	if (bUnknown)
	{
		const IBwaClusterProvider* Provider = FBwaCluster::GetProvider();
		UE_LOG(LogBwAudio, Warning, TEXT("[bw_audio] the %s integration has not named its origin %.0f s after the engine started. Going on "
			"with what the level holds. If the registration line below is wrong, assign Room Origin and Listener on the engine."),
			Provider ? *Provider->GetProviderName() : TEXT("cluster"), Waited);
	}
	if (IsReady() && FeedsListener()) ResolveListener(true);
	LogRegistration();
}

bool ABwaEngine::ReadListenerPose(FVector& OutPos, FQuat& OutRot, FString& OutName)
{
	const UBwaSubsystem* Sub = UBwaSubsystem::Get(this);
	if (!Sub) return false;
	FVector WorldPos; FQuat WorldRot;
	if (const USceneComponent* C = ListenerOverride.Get())
	{
		WorldPos = C->GetComponentLocation(); WorldRot = C->GetComponentQuat();
		OutName = FString::Printf(TEXT("'%s'"), *GetNameSafe(C->GetOwner()));
	}
	else if (IsValid(Listener))
	{
		WorldPos = Listener->GetActorLocation(); WorldRot = Listener->GetActorQuat();
		OutName = FString::Printf(TEXT("'%s'"), *Listener->GetName());
	}
	else if (const USceneComponent* B = BoundListener.Get())
	{
		WorldPos = B->GetComponentLocation(); WorldRot = B->GetComponentQuat();
		OutName = FString::Printf(TEXT("'%s'"), *GetNameSafe(B->GetOwner()));
	}
	else
	{
		// The player camera as the camera manager left it THIS frame: the pump runs after
		// APlayerController::UpdateCameraManager.
		const UWorld* World = GetWorld();
		const APlayerController* Pc = bListenerFromPlayerCamera && World ? World->GetFirstPlayerController() : nullptr;
		if (!Pc || !Pc->PlayerCameraManager) return false;
		WorldPos = Pc->PlayerCameraManager->GetCameraLocation();
		WorldRot = Pc->PlayerCameraManager->GetCameraRotation().Quaternion();
		OutName = TEXT("the player camera");
	}
	OutPos = Sub->GetRoomFrame().Pos(WorldPos);
	OutRot = Sub->GetRoomFrame().Rot(WorldRot);
	return true;
}

// A listener far from the speakers is not an error to the engine: it pans for wherever the head
// is. That is the symptom of a wrong Listener or Room Origin, so say it once per excursion, at
// most every 30 s. The array profiles test the speakers' bounding box; any profile with the room
// box on tests the box. Not armed until the listener first moves or a grace period passes: a
// head parked at the floor origin until tracking connects is not a misconfiguration.
void ABwaEngine::CheckListenerPlacement(const FVector& P, const FString& Name)
{
	const double Now = FPlatformTime::Seconds();
	if (!bListenerArmed)
	{
		if (!bListenerSeen) { bListenerSeen = true; ListenerFirstPos = P; ListenerFirstSeenAt = Now; }
		bListenerArmed = FVector::DistSquared(P, ListenerFirstPos) > 1e-4 || Now - ListenerFirstSeenAt > ListenerGraceS;
		if (!bListenerArmed) return;
	}
	const TCHAR* What = nullptr;
	double By = 0.0;
	if (GetActiveProfile() != EBwaProfile::Binaural)
	{
		if (!bSpeakerBoxValid)
		{
			const TArray<FVector> Xyz = GetSpeakerPositionsRoom();       // fixed for the engine's lifetime
			FBox Box(ForceInit);
			for (const FVector& S : Xyz) Box += S;
			SpeakerLo = Box.Min; SpeakerHi = Box.Max;
			bSpeakerBoxValid = Xyz.Num() > 0;
		}
		if (bSpeakerBoxValid) { By = OutsideBy(P, SpeakerLo, SpeakerHi); if (By > ListenerMarginM) What = TEXT("the speaker array's bounding box"); }
	}
	if (!What && bEnableRoomBox)
	{
		const FVector Half(RoomSizeMeters.X * 0.5, 0.0, RoomSizeMeters.Z * 0.5);
		By = OutsideBy(P, -Half, Half + FVector(0.0, RoomSizeMeters.Y, 0.0));
		if (By > ListenerMarginM) What = TEXT("the room box");
	}
	const bool bOutside = What != nullptr;
	if (bOutside && !bListenerOutside && Now >= ListenerWarnAfter)
	{
		ListenerWarnAfter = Now + ListenerWarnEveryS;
		UE_LOG(LogBwAudio, Warning, TEXT("[bw_audio] Listener %s is at room (%.2f, %.2f, %.2f), %.1f m outside %s. Every source is panned "
			"for a head that is not in the room. Check the engine's Listener and Room Origin."), *Name, P.X, P.Y, P.Z, By, What);
	}
	bListenerOutside = bOutside;
}

// The other occupants, for compromise panning. Commit-gated like the primary pose. Count 0
// restores single-listener panning, so clearing the array turns it off.
void ABwaEngine::PushExtraListeners()
{
	float Buf[BWA_EXTRA_LIS * 3];
	int32 N = 0;
	const UBwaSubsystem* Sub = UBwaSubsystem::Get(this);
	for (int32 i = 0; Sub && i < ExtraListeners.Num() && N < BWA_EXTRA_LIS; ++i)
	{
		const AActor* A = ExtraListeners[i];
		if (!IsValid(A)) continue;
		const FVector P = Sub->GetRoomFrame().Pos(A->GetActorLocation());
		Buf[N * 3] = (float)P.X; Buf[N * 3 + 1] = (float)P.Y; Buf[N * 3 + 2] = (float)P.Z;
		++N;
	}
	if (N == 0 && ExtraPushed == 0) return;             // the common case: nobody else in the room
	bwa_set_extra_listeners(Handle, Buf, (uint32)N);
	ExtraPushed = N;
}

// ---- the frame ----------------------------------------------------------------------------------

void ABwaEngine::RegisterSource(UBwaSourceComponent* Source)
{
	if (!Source) return;
	Sources.AddUnique(Source);
	if (Source->GetNativeHandle() != 0) SourcesByHandle.Add(Source->GetNativeHandle(), Source);
}

void ABwaEngine::UnregisterSource(UBwaSourceComponent* Source)
{
	if (!Source) return;
	Sources.Remove(Source);
	// Removing the route here keeps the map from misrouting: the engine bumps a slot's generation
	// before reissuing it, so a later source never mints this key.
	const TWeakObjectPtr<UBwaSourceComponent>* Cur = SourcesByHandle.Find(Source->GetNativeHandle());
	if (Cur && Cur->Get() == Source) SourcesByHandle.Remove(Source->GetNativeHandle());
}

// Beds register in a second registry. A bed is a voice, and the engine reports its handle through
// the same two event rings, but a bed has no position and the source registry exists to push
// one. Bed and source handles come out of ONE pool, so a handle is a source's or a bed's.
void ABwaEngine::RegisterBed(UBwaAmbisonicBedComponent* Bed)
{
	if (!Bed) return;
	Beds.AddUnique(Bed);
	if (Bed->GetNativeHandle() != 0) BedsByHandle.Add(Bed->GetNativeHandle(), Bed);
}

void ABwaEngine::UnregisterBed(UBwaAmbisonicBedComponent* Bed)
{
	if (!Bed) return;
	Beds.Remove(Bed);
	const TWeakObjectPtr<UBwaAmbisonicBedComponent>* Cur = BedsByHandle.Find(Bed->GetNativeHandle());
	if (Cur && Cur->Get() == Bed) BedsByHandle.Remove(Bed->GetNativeHandle());
}

// The time a frame's commit carries: WHEN the transforms it commits were sampled. NaN, which is
// the default, means none: the frame time is opt-in (bStampFrameTime, or a
// FBwaCluster::FrameTimeProvider, which is an opt-in by itself).
//
// The world's REAL time is the one Unreal clock that fits. It is the sum of the frame deltas the
// world was ticked with before time dilation and the delta clamp, so it is the time the frame's
// motion is smooth in (an actor moves by velocity x DeltaSeconds, and DeltaSeconds is that same
// delta dilated), and it runs at one second per second like the audio does. It also keeps running
// through a pause, where the positions hold still and the right Doppler shift is none.
// GetTimeSeconds fails the second half: under a dilation of 0.5 the actors really do cross the
// room at half speed, and a dilated clock would hide that from the Doppler shift.
// FPlatformTime::Seconds() fails the first: the pump runs after every tick group, so "now" is the
// frame's start plus however long the tick took, which is the jitter the time exists to remove.
double ABwaEngine::FrameTimeSeconds() const
{
	UWorld* World = GetWorld();
	if (FBwaCluster::FrameTimeProvider) return FBwaCluster::FrameTimeProvider(World);
	return bStampFrameTime && World ? World->GetRealTimeSeconds() : std::numeric_limits<double>::quiet_NaN();
}

void ABwaEngine::Pump()
{
	check(IsInGameThread());
	ApplyRoomOrigin();          // before the ready check: a node without audio still follows the origin
	if (bClusterFrameHeld) SettleClusterFrame();    // after it, so the line it logs has the origin
	if (!IsReady() || !bStarted) return;
	if (bRebakeStatic) RebuildSceneMesh();

	// A snapshot: a handler fired from the drains below may destroy components, which unregister.
	SourceSnapshot = Sources;
	for (const TWeakObjectPtr<UBwaSourceComponent>& S : SourceSnapshot)
	{
		if (UBwaSourceComponent* Src = S.Get()) Src->FrameSync();           // all sources first...
	}
	if (FeedsListener())
	{
		if (ResolveListener(false)) LogRegistration();
		FVector P; FQuat Q; FString Name;
		if (ReadListenerPose(P, Q, Name))                                   // ...then the listener...
		{
			bwa_set_listener_pose(Handle, (float)P.X, (float)P.Y, (float)P.Z, (float)Q.X, (float)Q.Y, (float)Q.Z, (float)Q.W);
			CheckListenerPlacement(P, Name);
		}
	}
	PushExtraListeners();                                                   // ...the other occupants...
	// ...then ONE atomic snapshot. With no frame time (the default) it is the plain bwa_commit,
	// spelled out so a reader does not have to know what the stamped call does with a NaN.
	LastFrameTime = FrameTimeSeconds();
	if (FMath::IsNaN(LastFrameTime)) bwa_commit(Handle);
	else                             bwa_commit_stamped(Handle, LastFrameTime);

	// Only THEN the event drains: bwa_commit runs the pass that fills both rings, so polling
	// before it reads a frame-old picture. The drains are the only feed of OnFinished and OnLoop.
	DrainEvents(false);
	DrainEvents(true);
	if (!IsReady()) return;                                                 // a handler destroyed the engine
	// The beds' post-commit pass: a bed has no per-frame push, so its async watch and its turn
	// with a moved Room Origin ride here.
	BedSnapshot = Beds;
	for (const TWeakObjectPtr<UBwaAmbisonicBedComponent>& B : BedSnapshot)
	{
		if (UBwaAmbisonicBedComponent* Bed = B.Get()) Bed->PostCommit();
		if (!IsReady()) return;
	}
}

// Every handle bwa_poll_ended / bwa_poll_looped reports, routed to the component that owns it.
// THIS is the one place those calls may be made from: both drains are engine-wide and
// destructive, so a second caller anywhere would eat events that belong to somebody else's
// sources. One callback per wrap: a short loop region can wrap several times in one block.
void ABwaEngine::DrainEvents(bool bLooped)
{
	bwa_source Buf[64];
	for (;;)
	{
		if (!IsReady()) return;                         // a handler below may have destroyed the engine
		uint64 Dropped = 0;
		const uint32 N = bLooped ? bwa_poll_looped(Handle, Buf, 64, &Dropped) : bwa_poll_ended(Handle, Buf, 64, &Dropped);
		uint64& Total = bLooped ? LoopedDropped : EndedDropped;
		bool& bWarned = bLooped ? bLoopedDropWarned : bEndedDropWarned;
		if (Dropped != Total)
		{
			Total = Dropped;
			if (!bWarned)
			{
				bWarned = true;
				if (bLooped)
				{
					UE_LOG(LogBwAudio, Warning, TEXT("[bw_audio] %llu loop-boundary events were dropped before they could be read, so that many "
						"OnLoop events never fired. The engine's loop ring is bounded and drops the OLDEST: either the world stopped "
						"ticking, or a loop region is short enough to wrap faster than the frame rate reads it. (Warns once.)"), Dropped);
				}
				else
				{
					UE_LOG(LogBwAudio, Warning, TEXT("[bw_audio] %llu voice-completion events were dropped before they could be read, so that "
						"many OnFinished events never fired. The engine's ended ring is bounded and drops the OLDEST: something stalled "
						"the world tick. (Warns once.)"), Dropped);
				}
			}
		}
		for (uint32 i = 0; i < N; ++i)
		{
			// A handle with no route is normal: the component was destroyed after its voice ended
			// and before this drain.
			if (const TWeakObjectPtr<UBwaSourceComponent>* S = SourcesByHandle.Find(Buf[i]))
			{
				if (UBwaSourceComponent* Src = S->Get()) { if (bLooped) Src->NotifyLooped(); else Src->NotifyEnded(); }
			}
			else if (const TWeakObjectPtr<UBwaAmbisonicBedComponent>* B = BedsByHandle.Find(Buf[i]))
			{
				if (UBwaAmbisonicBedComponent* Bed = B->Get()) { if (bLooped) Bed->NotifyLooped(); else Bed->NotifyEnded(); }
			}
			if (!IsReady()) return;
		}
		if (N < 64) break;
	}
}

// ---- the acoustic scene -------------------------------------------------------------------------

uint32 ABwaEngine::ResolveMaterial(UBwaMaterial* Material)
{
	if (!Material || !Handle) return 0;
	if (const uint32* T = MaterialCache.Find(TWeakObjectPtr<UBwaMaterial>(Material))) return *T;
	const uint32 Token = Material->Mint(Handle);
	MaterialCache.Add(TWeakObjectPtr<UBwaMaterial>(Material), Token);
	return Token;
}

uint32 ABwaEngine::ResolvePreset(EBwaMaterialPreset Preset)
{
	if (!Handle) return 0;
	if (const uint32* T = PresetCache.Find((uint8)Preset)) return *T;
	const uint32 Token = bwa_material_preset(Handle, static_cast<bwa_material_type>(Preset));
	PresetCache.Add((uint8)Preset, Token);
	return Token;
}

void ABwaEngine::ReleaseMaterial(UBwaMaterial* Material)
{
	uint32 Token = 0;
	if (Handle && Material && MaterialCache.RemoveAndCopyValue(TWeakObjectPtr<UBwaMaterial>(Material), Token)) bwa_material_release(Handle, Token);
}

void ABwaEngine::SceneSetGround(float WorldZ, UBwaMaterial* Material, bool bPressureRelease)
{
	if (!ReadyFor(TEXT("SceneSetGround"))) return;
	// Kept so a moved Room Origin can push the plane again.
	bGroundSet = true; GroundWorldZ = WorldZ; GroundMaterial = Material; bGroundPressureRelease = bPressureRelease;
	const UBwaSubsystem* Sub = UBwaSubsystem::Get(this);
	bwa_scene_set_ground(Handle, (float)Sub->GetRoomFrame().Height(WorldZ), ResolveMaterial(Material), bPressureRelease);
}

void ABwaEngine::SceneClearRoom()
{
	if (!ReadyFor(TEXT("SceneClearRoom"))) return;
	bGroundSet = false;                 // a moved Room Origin must not push the plane back
	bwa_scene_clear_room(Handle);
}

void ABwaEngine::SceneSetPressureRelease(int32 FaceMask)
{
	if (ReadyFor(TEXT("SceneSetPressureRelease"))) bwa_scene_set_pressure_release(Handle, (uint32)FaceMask);
}

void ABwaEngine::StaticGeometryChanged(UBwaAcousticGeometryComponent* Geometry, bool bEnabled)
{
	// An enable the last bake already holds is skipped. Before the load-time bake this only
	// marks, and that bake collects everything present by then.
	if (BakedGeometry.Contains(TWeakObjectPtr<UBwaAcousticGeometryComponent>(Geometry)) != bEnabled) bRebakeStatic = true;
}

// The load-time scene. bwa_scene_set_box is the whole room in one call: the image-source
// early-reflection shoebox AND its walls in the ray-traced scene. The engine holds those walls
// apart from the static mesh RebuildSceneMesh pushes, so neither call touches the other, in
// either order. The box is authored in room meters, so a moved Room Origin leaves it alone.
void ABwaEngine::SetupScene()
{
	if (bEnableRoomBox)
	{
		const bwa_material M = ResolvePreset(RoomMaterial);
		const bwa_material Faces[6] = { M, M, M, M, M, M };
		bwa_scene_set_box(Handle, (float)RoomSizeMeters.X, (float)RoomSizeMeters.Y, (float)RoomSizeMeters.Z, Faces);
	}
	RebuildSceneMesh();
}

// Collect the static Acoustic Geometry into ONE mesh and push it. The room box is NOT in it: its
// walls are a separate part of the engine's scene, and adding them here would put them in twice.
// Rare by design: at load, when a piece appears or disappears, and on a moved Room Origin. The
// BVH rebuild runs on the engine's sim thread; the copy here is the game-thread cost.
void ABwaEngine::RebuildSceneMesh()
{
	bRebakeStatic = false;
	BakedGeometry.Reset();
	const UBwaSubsystem* Sub = UBwaSubsystem::Get(this);
	if (!Sub || !Handle) return;
	TArray<float> Verts;
	TArray<int32> Tris;
	TArray<bwa_material> TriMat;
	int32 Pieces = 0;
	FBwaMeshData Data;
	for (const TWeakObjectPtr<UBwaAcousticGeometryComponent>& W : Sub->GetStaticGeometry())
	{
		UBwaAcousticGeometryComponent* G = W.Get();
		if (!G) continue;
		BakedGeometry.Add(TWeakObjectPtr<UBwaAcousticGeometryComponent>(G));
		++Pieces;
		if (!Data.Read(G->ResolveMesh(), G->Lod))
		{
			UE_LOG(LogBwAudio, Warning, TEXT("[bw_audio] Acoustic Geometry on %s has no readable mesh. Assign a static mesh, and in a "
				"packaged build tick Allow CPU Access on it."), *GetNameSafe(G->GetOwner()));
			continue;
		}
		Data.AppendToRoom(G->ResolveTransform(), Sub->GetRoomFrame(), ResolveMaterial(G->Material), Verts, Tris, TriMat);
	}
	bStaticHasGeometry = Pieces > 0;
	++StaticRebuilds;
	if (Tris.Num() == 0) { ClearStaticMesh(); return; }
	bwa_scene_set_mesh_mat(Handle, Verts.GetData(), Verts.Num() / 3, Tris.GetData(), Tris.Num() / 3, TriMat.GetData());
	bHasStaticMesh = true;
	// Once, for the first mesh that holds anything: a level that starts with the room box alone
	// and streams its geometry in later still gets the line.
	if (!bSceneSizeLogged)
	{
		bSceneSizeLogged = true;
		UE_LOG(LogBwAudio, Log, TEXT("[bw_audio] acoustic scene: %d verts, %d tris of Acoustic Geometry%s"), Verts.Num() / 3, Tris.Num() / 3,
			bEnableRoomBox ? TEXT(", beside the room box") : TEXT(""));
	}
}

// NULL arrays with zero counts are the ABI's documented clear. It leaves the room box's walls.
void ABwaEngine::ClearStaticMesh()
{
	if (!bHasStaticMesh) return;
	bwa_scene_set_mesh_mat(Handle, nullptr, 0, nullptr, 0, nullptr);
	bHasStaticMesh = false;
}

int32 ABwaEngine::AddDynamicMesh(UStaticMesh* Mesh, int32 Lod, const FTransform& WorldTransform, UBwaMaterial* Material)
{
	if (!ReadyFor(TEXT("AddDynamicMesh")) || !Mesh) return -1;
	FBwaMeshData Data;
	if (!Data.Read(Mesh, Lod))
	{
		UE_LOG(LogBwAudio, Warning, TEXT("[bw_audio] AddDynamicMesh: '%s' has no readable CPU data (tick Allow CPU Access for a packaged build)."), *Mesh->GetName());
		return -1;
	}
	TArray<float> Verts;
	TArray<int32> Tris;
	Data.ToRoomLocal(WorldTransform.GetScale3D(), Verts, Tris);
	const int32 H = bwa_scene_add_dynamic_mesh(Handle, Verts.GetData(), Verts.Num() / 3, Tris.GetData(), Tris.Num() / 3, ResolveMaterial(Material));
	if (H >= 0) SetDynamicTransform(H, WorldTransform);                     // place it at its current pose
	else UE_LOG(LogBwAudio, Warning, TEXT("[bw_audio] AddDynamicMesh failed: %s"), *FBwaNative::LastError(Handle));
	return H;
}

void ABwaEngine::SetDynamicTransform(int32 MeshHandle, const FTransform& WorldTransform)
{
	const UBwaSubsystem* Sub = UBwaSubsystem::Get(this);
	if (!Handle || MeshHandle < 0 || !Sub) return;
	const FVector P = Sub->GetRoomFrame().Pos(WorldTransform.GetLocation());
	const FQuat Q = Sub->GetRoomFrame().Rot(WorldTransform.GetRotation());
	bwa_scene_set_dynamic_transform(Handle, MeshHandle, (float)P.X, (float)P.Y, (float)P.Z, (float)Q.X, (float)Q.Y, (float)Q.Z, (float)Q.W);
}

void ABwaEngine::RemoveDynamicMesh(int32 MeshHandle)
{
	if (Handle && MeshHandle >= 0) bwa_scene_remove_dynamic_mesh(Handle, MeshHandle);
}

// ---- the debug view -----------------------------------------------------------------------------
// Everything here is drawn in ROOM meters through the inverse of the coordinate seam, so a wrong
// Room Origin puts the array and the box visibly in the wrong place. That is the cheapest check on
// the one setting that silently ruins spatial audio.

void ABwaEngine::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);
	const UWorld* World = GetWorld();
	if (!World || bDuplicate) return;
	if (World->IsGameWorld() && !bDrawInGame) return;
	DrawDebugView();
}

void ABwaEngine::DrawDebugView()
{
#if ENABLE_DRAW_DEBUG
	const UWorld* World = GetWorld();
	const FBwaRoomFrame Frame = GetRoomFrameFor(this);
	const float Life = -1.f;

	// The room frame at its origin: blue = the layout's +z (front), red = room right, which is -x.
	// Lifted off the floor so a ground plane does not hide it.
	if (ResolveRoomOriginActor())
	{
		const FVector O = Frame.FromRoom(FVector(0.0, 0.02, 0.0));
		DrawDebugDirectionalArrow(World, O, Frame.FromRoom(FVector(0.0, 0.02, 0.6)), 12.f, FColor(64, 128, 255), false, Life, 0, 1.f);
		DrawDebugLine(World, O, Frame.FromRoom(FVector(-0.36, 0.02, 0.0)), FColor(255, 76, 76), false, Life, 0, 1.f);
	}
	if (bEnableRoomBox)
	{
		// Floor-based: y from 0 up. The box is drawn by its 12 edges, each through the seam.
		const double W = RoomSizeMeters.X * 0.5, H = RoomSizeMeters.Y, D = RoomSizeMeters.Z * 0.5;
		const FVector C[8] = { {-W, 0, -D}, {W, 0, -D}, {W, 0, D}, {-W, 0, D}, {-W, H, -D}, {W, H, -D}, {W, H, D}, {-W, H, D} };
		static const int32 Edges[24] = { 0,1, 1,2, 2,3, 3,0, 4,5, 5,6, 6,7, 7,4, 0,4, 1,5, 2,6, 3,7 };
		for (int32 i = 0; i < 24; i += 2) DrawDebugLine(World, Frame.FromRoom(C[Edges[i]]), Frame.FromRoom(C[Edges[i + 1]]), FColor(255, 230, 76), false, Life);
	}
	if (bShowSpeakers)
	{
		// Stopped: the layout FILE. Running: the ENGINE's own readback, lit by each channel's level.
		const TArray<FVector> Xyz = GetSpeakerPositionsRoom();
		const TArray<float> Peaks = GetBusLevels();
		for (int32 i = 0; i < Xyz.Num(); ++i)
		{
			const float Lvl = Peaks.IsValidIndex(i) ? FMath::Clamp(Peaks[i], 0.f, 1.f) : 0.f;
			const FLinearColor Col = IsReady() ? FLinearColor(0.25f + 0.75f * Lvl, 0.35f + 0.35f * Lvl, 0.45f - 0.25f * Lvl)
			                                   : FLinearColor(0.35f, 0.75f, 0.95f);
			DrawDebugSphere(World, Frame.FromRoom(Xyz[i]), SpeakerRadius * FBwaRoomFrame::CmPerMeter, 8, Col.ToFColor(true), false, Life);
		}
	}
#endif
}
