// BwaEngine.h - the manager. ONE ABwaEngine per world. It owns the native engine handle, loads
// assets, and runs the CENTRALIZED per-frame push: every source, then the listener, then one
// bwa_commit, so every block the audio thread sees is internally consistent. Components never
// push or commit by themselves. See docs/integration.md, "Unreal".
//
// The shape, and why:
//
//   ABwaEngine      a level-placed actor. The settings are per level (they name actors in it: the
//                   Room Origin, the listener), they show in the Details panel, and they can be
//                   edited live in PIE. It owns the native engine from its bring-up to its EndPlay.
//   UBwaSubsystem   a world subsystem: the locator (the Unity binding's Engine.Instance, per world
//                   instead of per process), the room registration, the list of components waiting
//                   for an engine, and the frame hook.
//
// BRING-UP runs in UBwaSubsystem::OnWorldBeginPlay, which Unreal calls before any actor's
// BeginPlay. So a level's components find the engine running in their own BeginPlay, whatever
// order Unreal begins the actors in. An engine that arrives later (spawned, or streamed in) comes
// up in its own BeginPlay, and components that began play before it are told when it has decided.
//
// THE FRAME HOOK is FWorldDelegates::OnWorldPostActorTick. UWorld::Tick (LevelTick.cpp) runs the
// tick groups TG_PrePhysics..TG_PostPhysics, then timers and tickables, then
// APlayerController::UpdateCameraManager, then TG_PostUpdateWork and TG_LastDemotable, and only
// then broadcasts it. Every actor has moved and the player camera is final for the frame. A tick
// function in any tick group would run before something. A paused world broadcasts no
// post-actor-tick, so OnWorldTickEnd runs the same pump then: still one commit per frame.
//
// TEARDOWN: EndPlay (PIE end, level unload, actor destroyed, editor exit) tells every component
// the engine is gone, then bwa_stop and bwa_destroy. Components never touch a handle after that:
// their handles are valid only under the engine that minted them (a new engine mints colliding
// ones).
#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "Subsystems/WorldSubsystem.h"
#include "BwaNative.h"
#include "BwaRoom.h"
#include "BwaTypes.h"
#include "BwaEngine.generated.h"

class ABwaEngine;
class UBwaAcousticGeometryComponent;
class UBwaAmbisonicBedComponent;
class UBwaMaterial;
class UBwaSourceComponent;
class UStaticMesh;

/** What a component implements to follow the engine's life. The subsystem holds these raw, so a
 *  client removes itself in EndPlay. */
class BWAUDIO_API FBwaClient
{
public:
	virtual ~FBwaClient() = default;
	/** The world's engine finished its bring-up: running, declined (not the owner), or failed.
	 *  Create native objects now if Engine->IsReady(). */
	virtual void BwaEngineDecided(ABwaEngine* Engine) = 0;
	/** The engine is about to be destroyed. Forget every handle. Do not call the ABI. */
	virtual void BwaEngineGone() = 0;
};

UCLASS()
class BWAUDIO_API UBwaSubsystem : public UWorldSubsystem
{
	GENERATED_BODY()

public:
	static UBwaSubsystem* Get(const UObject* WorldContext);

	/** The world's engine actor, running or not. Null when the level has none. */
	UFUNCTION(BlueprintPure, Category = "BwAudio")
	ABwaEngine* GetEngine() const { return Engine.Get(); }

	/** The engine a component may create native objects under, or null. */
	ABwaEngine* GetReadyEngine() const;

	/** The registration every component converts through. Identity with no Room Origin. */
	const FBwaRoomFrame& GetRoomFrame() const { return RoomFrame; }
	/** Counts registration changes. Whatever baked the frame compares it to know when to redo. */
	int32 GetRoomRevision() const { return RoomRevision; }
	bool SetRoomFrame(const FBwaRoomFrame& Frame);

	void AddClient(FBwaClient* Client);
	void RemoveClient(FBwaClient* Client);

	void AddStaticGeometry(UBwaAcousticGeometryComponent* Geometry);
	void RemoveStaticGeometry(UBwaAcousticGeometryComponent* Geometry);
	const TArray<TWeakObjectPtr<UBwaAcousticGeometryComponent>>& GetStaticGeometry() const { return StaticGeometry; }

	// ---- called by ABwaEngine ----
	bool ClaimEngine(ABwaEngine* InEngine);
	void ReleaseEngine(ABwaEngine* InEngine);
	void NotifyDecided(ABwaEngine* InEngine);
	void NotifyGone();

	virtual void Initialize(FSubsystemCollectionBase& Collection) override;
	virtual void Deinitialize() override;
	virtual void OnWorldBeginPlay(UWorld& InWorld) override;

protected:
	virtual bool DoesSupportWorldType(const EWorldType::Type WorldType) const override;

private:
	void HandleTickStart(UWorld* World, ELevelTick TickType, float DeltaSeconds);
	void HandlePostActorTick(UWorld* World, ELevelTick TickType, float DeltaSeconds);
	void HandleTickEnd(UWorld* World, ELevelTick TickType, float DeltaSeconds);

	TWeakObjectPtr<ABwaEngine> Engine;
	FBwaRoomFrame RoomFrame;
	int32 RoomRevision = 0;
	TArray<FBwaClient*> Clients;
	TArray<TWeakObjectPtr<UBwaAcousticGeometryComponent>> StaticGeometry;
	bool bPumpedThisTick = false;
	FDelegateHandle TickStartHandle, PostActorTickHandle, TickEndHandle;
};

UCLASS(BlueprintType, Blueprintable, HideCategories = (Rendering, Replication, Collision, Input, HLOD, Physics, Networking, LevelInstance, Cooking, DataLayers, WorldPartition))
class BWAUDIO_API ABwaEngine : public AActor
{
	GENERATED_BODY()

public:
	ABwaEngine();

	/** The world's engine actor, or null. It may not be running: check IsReady. */
	UFUNCTION(BlueprintPure, Category = "BwAudio", meta = (WorldContext = "WorldContextObject"))
	static ABwaEngine* GetBwaEngine(const UObject* WorldContextObject);

	// ---- Cluster -------------------------------------------------------------------------------

	/** Whether this process opens the audio device. Off: the engine applies Room Origin and does
	 *  nothing else. It creates no native engine and every BwAudio component is a silent no-op.
	 *  In an nDisplay cluster leave this on and enable the BwAudioNDisplay plugin: the primary
	 *  node owns audio. Read once, at bring-up. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Cluster")
	bool bOwnsAudio = true;

	/** Bring the native engine up when the world begins play. Off: nothing starts until StartNow
	 *  is called, for a toolkit that learns the node's role later than that. Calls made in the
	 *  meantime are not held. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Cluster")
	bool bAutoStart = true;

	/** With Room Origin or Listener empty, take them from the cluster integration: the nDisplay
	 *  root actor is the room origin, and on a cluster node its view origin is the listener. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Cluster")
	bool bUseClusterFrame = true;

	/** The per-engine half of the ownership decision, asked once at bring-up. The default asks
	 *  FBwaCluster (an explicit predicate, else the cluster integration, else yes). */
	UFUNCTION(BlueprintNativeEvent, Category = "BwAudio|Cluster")
	bool ShouldOwnAudio();

	// ---- Engine --------------------------------------------------------------------------------

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Engine")
	EBwaProfile Profile = EBwaProfile::Binaural;

	/** The surveyed speaker geometry, relative to the BwAudio content folder. EMPTY runs the
	 *  engine's built-in 26-speaker grid, the only way to opt into it. A non-empty path MUST load:
	 *  on a failed load the engine logs the reason and REFUSES to start, so a session never pans
	 *  over geometry that is not the one in the room. Binaural is the exception: it drives no
	 *  speakers, so a missing file there runs the default grid with one log line. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Engine", meta = (BwaFile = "json"))
	FString LayoutFile = TEXT("cave_layout.json");

	/** Hz. 48000 is the validated rate. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Engine", meta = (ClampMin = "8000"))
	int32 SampleRate = 48000;

	/** The render quantum in frames, and the device period hint. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Engine", meta = (ClampMin = "16"))
	int32 BlockSize = 256;

	/** Auto: a headphone profile tries WASAPI then ASIO, the array tries ASIO, and either falls
	 *  back to the SILENT offline sink. Naming a backend is a demand: a missing device fails the
	 *  start loudly. Null forces the offline sink. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Engine")
	EBwaSink Sink = EBwaSink::Auto;

	/** The device to open: the exact friendly name or stable id from UBwaStatics::GetDevices.
	 *  Empty = the backend's default. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Engine")
	FString Device;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Engine", meta = (Bitmask, BitmaskEnum = "/Script/BwAudio.EBwaSinkFlags"))
	int32 SinkFlags = 0;

	// ---- Desk fallback -------------------------------------------------------------------------

	/** What to run when the primary device above is NOT on this machine: a rig level opened at a
	 *  desk. Decided once, before the engine is created, from the device LISTS. A listed device
	 *  that fails to open still fails the start (or runs silent under Auto). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Desk Fallback")
	EBwaFallbackProfile FallbackProfile = EBwaFallbackProfile::None;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Desk Fallback", meta = (EditCondition = "FallbackProfile != EBwaFallbackProfile::None"))
	EBwaSink FallbackSink = EBwaSink::Auto;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Desk Fallback", meta = (EditCondition = "FallbackProfile != EBwaFallbackProfile::None"))
	FString FallbackDevice;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Desk Fallback", meta = (Bitmask, BitmaskEnum = "/Script/BwAudio.EBwaSinkFlags", EditCondition = "FallbackProfile != EBwaFallbackProfile::None"))
	int32 FallbackSinkFlags = 0;

	/** On: the fallback is taken only in the editor (PIE included) and in non-shipping builds. A
	 *  Shipping build then behaves as if Fallback Profile were None. It is never taken on a node
	 *  of a running cluster, whatever this says: a cluster node is the rig. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Desk Fallback", meta = (EditCondition = "FallbackProfile != EBwaFallbackProfile::None"))
	bool bFallbackOnlyInDevBuilds = true;

	// ---- Room registration ---------------------------------------------------------------------

	/** Where the physical room sits in this level. Put an actor at the room-frame origin (the CAVE
	 *  floor center, on the floor) with its forward (the red X arrow) along the layout's +z, and
	 *  assign it. The listener, every source, the geometry and the debug views are then relative
	 *  to it. It must match the tracker's frame. Followed every frame; its scale is ignored.
	 *  Empty: the cluster integration's origin (the nDisplay root actor) when Use Cluster Frame is
	 *  on and the level has one, else the Unreal world frame. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Room")
	TObjectPtr<AActor> RoomOrigin;

	// ---- Listener ------------------------------------------------------------------------------

	/** Unreal feeds the head pose. Off: the engine reads NatNet itself (the CAVE's normal path). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Listener")
	bool bFeedListener = true;

	/** The tracked head. Empty: Listener Tag, then the cluster's view origin (on a cluster node),
	 *  then the player camera. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Listener", meta = (EditCondition = "bFeedListener || FallbackProfile != EBwaFallbackProfile::None"))
	TObjectPtr<AActor> Listener;

	/** Find the listener by actor tag while Listener is empty: for a head a VR toolkit spawns at
	 *  run time. Looked up a few times a second until an actor has the tag, and again if that
	 *  actor is destroyed. FBwaCluster::ListenerProvider is the code route and is tried first. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Listener", meta = (EditCondition = "bFeedListener || FallbackProfile != EBwaFallbackProfile::None"))
	FName ListenerTag;

	/** With nothing else to follow, follow the first local player's camera, as updated by the
	 *  player camera manager this frame. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Listener", meta = (EditCondition = "bFeedListener || FallbackProfile != EBwaFallbackProfile::None"))
	bool bListenerFromPlayerCamera = true;

	/** Internal tracking only (Feed Listener off): the Motive host IP, for the command handshake
	 *  and rigid-body names. Empty = multicast only. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Listener", meta = (EditCondition = "!bFeedListener"))
	FString NatNetServer;

	/** Internal tracking only: the rigid body to follow, a numeric streaming id or a name (names
	 *  need the server above). Empty = the first rigid body in the frame. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Listener", meta = (EditCondition = "!bFeedListener"))
	FString NatNetRigidBody;

	/** Internal tracking only: the IP address of THIS machine's network adapter that receives the
	 *  NatNet stream, for a machine with several (Dante, Wi-Fi, a VPN). Empty = the engine decides:
	 *  the adapter that routes to NatNet Server, else the operating system's default. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Listener", meta = (EditCondition = "!bFeedListener", DisplayName = "NatNet Local Interface"))
	FString NatNetLocalInterface;

	/** Internal tracking only: the multicast group Motive streams to (Motive: Streaming > Multicast
	 *  Interface). Empty = 239.255.42.99, the NatNet default. With NatNet Server set, the engine
	 *  follows the group and port Motive reports. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Listener", meta = (EditCondition = "!bFeedListener", DisplayName = "NatNet Multicast Group"))
	FString NatNetMulticastGroup;

	/** Internal tracking only: the UDP port the stream arrives on. 0 = 1511, the NatNet default. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, AdvancedDisplay, Category = "BwAudio|Listener", meta = (EditCondition = "!bFeedListener", ClampMin = "0", ClampMax = "65535", DisplayName = "NatNet Data Port"))
	int32 NatNetDataPort = 0;

	/** Internal tracking only: Motive's command port, for the handshake. 0 = 1510, the NatNet default. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, AdvancedDisplay, Category = "BwAudio|Listener", meta = (EditCondition = "!bFeedListener", ClampMin = "0", ClampMax = "65535", DisplayName = "NatNet Command Port"))
	int32 NatNetCommandPort = 0;

	/** Internal tracking only: lead the tracked position by the measured motion-to-ears latency,
	 *  in seconds. 0 = off. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Listener", meta = (EditCondition = "!bFeedListener", ClampMin = "0", ClampMax = "0.2"))
	float PosePredictionSeconds = 0.f;

	/** Other occupants (up to 3). Panning becomes the per-speaker energy mean of everyone's solve. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Listener")
	TArray<TObjectPtr<AActor>> ExtraListeners;

	// ---- AV sync -------------------------------------------------------------------------------

	/** The MEASURED time from a frame's buffer swap to its light leaving the display, in seconds.
	 *  PlayAtHostTime adds it. 0 = unknown, treated as none. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|AV Sync", meta = (ClampMin = "0"))
	float DisplayLatencySeconds = 0.f;

	// ---- Output --------------------------------------------------------------------------------

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Output", meta = (ClampMin = "0", ClampMax = "2"))
	float MasterGain = 1.f;

	/** Output protection limiter. Linked across channels. Not a mastering limiter. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Output")
	bool bLimiter = true;

	/** A LINEAR peak amplitude in (0..1]. 0.891251 = -1 dBFS. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Output", meta = (ClampMin = "0.001", ClampMax = "1", EditCondition = "bLimiter"))
	float LimiterCeiling = 0.891251f;

	// ---- Panning (all live: edit in PIE, or set and call ApplyLiveSettings) ----------------------

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Panning")
	EBwaPanner Panner = EBwaPanner::Dbap;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Panning")
	bool bDualBand = false;
	/** Needs Dual Band. Corrects the low band's interaural time difference for head orientation. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Panning", meta = (EditCondition = "bDualBand"))
	bool bDualBandCap = false;
	/** SPCAP only: lobe sharpness. 0 or less = derived from the array's speaker spacing. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Panning")
	float SpcapFocus = 0.f;
	/** SPCAP only. 0 or less = the 2.0 default. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Panning")
	float SpcapDensity = 0.f;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Panning")
	EBwaSpreadMode SpreadMode = EBwaSpreadMode::Lobe;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Panning")
	bool bDecorrelation = false;
	/** Widen sources that come close to the head. Meters; 0 = off. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Panning", meta = (ClampMin = "0"))
	float NearSpreadRadius = 0.f;
	/** Widen sources aimed where the array has no speaker. 1 = the honest width; 0 = off. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Panning", meta = (ClampMin = "0", ClampMax = "2"))
	float HoleSpread = 0.f;
	/** m/s. 343 = air, 1480 = underwater. Doppler and reflection delays glide to a change. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Panning")
	float SpeedOfSound = 343.f;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Panning")
	bool bTrackedRoomEq = true;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Panning")
	bool bTrackedDirectivity = true;
	/** Re-align the array's arrival times on the tracked listener. Off by default: it resamples. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Panning")
	bool bTrackedAlign = false;
	/** Meters. 0 = the 5 cm default. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Panning", meta = (ClampMin = "0", ClampMax = "0.5"))
	float TrackedAlignDeadZone = 0.f;
	/** Audio frames per second. 0 = the default (about 63 at 48 kHz). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Panning", meta = (ClampMin = "0"))
	float TrackedAlignSlewFramesPerSecond = 0.f;
	/** A starting point for the knobs above. ApplySituation overwrites them. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Panning")
	EBwaSetup Situation = EBwaSetup::Default;

	// ---- Diffuse beds --------------------------------------------------------------------------

	/** Load-time. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Beds")
	EBwaBedDecoder BedDecoder = EBwaBedDecoder::Default;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Beds")
	EBwaBedRenderer BedRenderer = EBwaBedRenderer::Matrix;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Beds")
	bool bMaxRe = true;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Beds", meta = (EditCondition = "bMaxRe"))
	bool bMaxReSplit = false;

	// ---- Reflections ---------------------------------------------------------------------------

	/** Level of the per-source image-source wall bounces. Needs the Room Box. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Reflections", meta = (ClampMin = "0", ClampMax = "2"))
	float EarlyReflectionGain = 1.f;
	/** The Steam Audio reflection bed. Load-time. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Reflections")
	bool bEnableReflections = false;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Reflections", meta = (ClampMin = "0.1", ClampMax = "3", EditCondition = "bEnableReflections"))
	float ReverbSeconds = 1.f;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Reflections", meta = (ClampMin = "1", ClampMax = "2", EditCondition = "bEnableReflections"))
	int32 ReflectionOrder = 1;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Reflections", meta = (EditCondition = "bEnableReflections"))
	bool bBakeReflections = false;
	/** The wet level of whichever reverb bed owns the tap. Live. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Reflections", meta = (ClampMin = "0", ClampMax = "2"))
	float ReverbGain = 1.f;
	/** A feedback-delay-network reverb. Takes the reverb tap INSTEAD of the Steam bed. Load-time. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Reflections")
	bool bEnableFdnReverb = false;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Reflections", meta = (ClampMin = "0.1", ClampMax = "8", EditCondition = "bEnableFdnReverb"))
	float FdnRt60LowSeconds = 1.2f;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Reflections", meta = (ClampMin = "0.1", ClampMax = "8", EditCondition = "bEnableFdnReverb"))
	float FdnRt60HighSeconds = 0.7f;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Reflections", meta = (EditCondition = "bEnableFdnReverb"))
	float FdnCrossoverHz = 2000.f;
	/** Anisotropic decay toward this WORLD direction. Zero = uniform. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Reflections", meta = (EditCondition = "bEnableFdnReverb"))
	FVector FdnDecayDirection = FVector::ZeroVector;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Reflections", meta = (ClampMin = "0.1", ClampMax = "2", EditCondition = "bEnableFdnReverb"))
	float FdnDecayFactor = 1.f;
	/** Run the sound-pathing sim. Load-time; needs Steam Audio and scene geometry. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Reflections")
	bool bEnablePathing = false;

	// ---- Room box ------------------------------------------------------------------------------

	/** A shoebox enclosure for occlusion and reflections. FLOOR-BASED, in room meters: centered on
	 *  the room origin in x/z, from y = 0 up to its height. Load-time. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Room")
	bool bEnableRoomBox = false;
	/** Room meters: x = width (left-right), y = height, z = depth (front-back). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Room", meta = (EditCondition = "bEnableRoomBox"))
	FVector RoomSizeMeters = FVector(3.0, 3.0, 3.0);
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Room", meta = (EditCondition = "bEnableRoomBox"))
	EBwaMaterialPreset RoomMaterial = EBwaMaterialPreset::Concrete;

	// ---- Debug view ----------------------------------------------------------------------------

	/** Draw the speaker array, the room box and the room axes with debug lines. Stopped, the
	 *  speakers come from the layout FILE. Playing, they come from the ENGINE and light up with
	 *  each channel's output. Debug lines do not exist in a Shipping build. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Debug View")
	bool bShowSpeakers = true;
	/** Meters. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Debug View", meta = (ClampMin = "0.02", ClampMax = "0.5"))
	float SpeakerRadius = 0.12f;
	/** Also draw in a running game, not only in editor viewports. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Debug View")
	bool bDrawInGame = false;

	// ---- state ---------------------------------------------------------------------------------

	/** The native engine is running. */
	UFUNCTION(BlueprintPure, Category = "BwAudio")
	bool IsReady() const { return Handle != nullptr; }
	/** The bring-up has run: the engine is up, declined, or failed. Until then a false IsReady
	 *  means "not yet". */
	UFUNCTION(BlueprintPure, Category = "BwAudio")
	bool IsDecided() const { return bDecided; }
	/** The ownership decision the bring-up made. False on a node that leaves the device to another. */
	UFUNCTION(BlueprintPure, Category = "BwAudio")
	bool OwnsAudio() const { return bOwnsAudioDecision; }
	UFUNCTION(BlueprintPure, Category = "BwAudio")
	bool IsUsingFallback() const { return bFallbackTaken && IsReady(); }
	/** The cluster integration had not named its origin when the engine came up, and the engine is
	 *  still waiting for it: no registration line is logged and no cluster listener is bound yet.
	 *  It ends in the first frame on an nDisplay node, and after a few seconds at the latest. */
	UFUNCTION(BlueprintPure, Category = "BwAudio")
	bool IsClusterFramePending() const { return bClusterFrameHeld; }
	/** The profile the native engine was created with: Profile, or the fallback while it runs. */
	UFUNCTION(BlueprintPure, Category = "BwAudio")
	EBwaProfile GetActiveProfile() const { return bFallbackTaken ? ActiveProfile : Profile; }
	/** Whether a fallback set on this engine may run in this process. */
	UFUNCTION(BlueprintPure, Category = "BwAudio")
	bool IsFallbackAllowed() const;
	/** "asio:Digiface Dante", "wasapi:Headphones (steam HRTF direct)", "null", "none". For logs. */
	UFUNCTION(BlueprintPure, Category = "BwAudio")
	FString GetBackend() const;

	/** Make the ownership decision and bring the native engine up now. Runs once. Check IsReady
	 *  afterwards: the node may not own audio, or the start may have failed. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void StartNow();

	/** The native handle, null unless IsReady. Game thread only. bw_audio.h is the reference. */
	bwa_engine* GetHandle() const { return Handle; }

	// ---- mix -----------------------------------------------------------------------------------

	UFUNCTION(BlueprintCallable, Category = "BwAudio|Mix")
	void SetMasterGain(float Linear);
	/** Global pause: every voice ramps out and freezes; resume continues exactly. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio|Mix")
	void SetPaused(bool bInPaused);
	UFUNCTION(BlueprintPure, Category = "BwAudio|Mix")
	bool IsPaused() const { return bPaused; }
	/** Mix groups 0..7. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio|Mix")
	void SetGroupGain(int32 Group, float Linear);
	UFUNCTION(BlueprintCallable, Category = "BwAudio|Mix")
	void SetGroupPaused(int32 Group, bool bInPaused);
	/** Stop every voice in one group, click-free. Group gains and pauses are untouched. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio|Mix")
	void StopGroup(int32 Group);
	/** Stop every voice in the engine, beds included. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio|Mix")
	void StopAll();
	UFUNCTION(BlueprintCallable, Category = "BwAudio|Mix")
	void SetReverbGain(float Linear);
	UFUNCTION(BlueprintCallable, Category = "BwAudio|Mix")
	void SetEarlyReflectionGain(float Linear);
	UFUNCTION(BlueprintCallable, Category = "BwAudio|Mix")
	void SetSpeedOfSound(float MetersPerSecond);
	/** Retune the FDN's decay live. Values <= 0 keep the current setting. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio|Mix")
	void FdnSetDecay(float Rt60LowSeconds, float Rt60HighSeconds, float CrossoverHz);
	/** Push every live property (Output, Panning, Beds, the gains) to the engine as it stands. The
	 *  Details panel does this on every edit in PIE. From code: set the properties, then call it. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio|Mix")
	void ApplyLiveSettings();
	/** Overwrite the live panning knobs from a preset and push them. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio|Mix")
	bool ApplySituation(EBwaSetup Setup);
	/** What the ENGINE has, read back. */
	bool GetEngineTuning(bwa_tuning& Out) const;
	/** Drive ONE raw output channel with a test tone: a wiring check, not a spatial path. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio|Mix")
	void TestSignal(int32 Channel, EBwaTestKind Kind, float Gain);

	// ---- assets --------------------------------------------------------------------------------

	/** Load a clip through the engine's shared (path, flags) cache. 0 on failure. Assets live for
	 *  the engine's lifetime. `Flags` is bwa_load_flags. */
	uint32 Acquire(const FString& Clip, uint32 Flags = 0);
	/** The async twin: the handle comes back at once and the decode runs on the loader thread. */
	uint32 AcquireAsync(const FString& Clip, uint32 Flags = 0);
	/** Has an async clip's data landed? OutError is empty while it is in flight and carries the
	 *  decoder's reason once it FAILED. */
	bool IsSoundReady(uint32 Sound, FString& OutError);
	/** The handle of a clip that is already resident, or 0. Never loads. */
	uint32 Find(const FString& Clip, uint32 Flags = 0) const;
	/** Decode a clip now, so its first Play does not block. False when it did not load. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio|Assets")
	bool Preload(const FString& Clip);
	/** Length in engine-rate frames. Loads the clip on demand. 0 for a failed clip. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio|Assets")
	int64 GetClipFrames(const FString& Clip);
	UFUNCTION(BlueprintCallable, Category = "BwAudio|Assets")
	int32 GetClipChannels(const FString& Clip);

	// ---- readback ------------------------------------------------------------------------------

	/** The layout's speaker count (4..64). Never a constant. */
	UFUNCTION(BlueprintPure, Category = "BwAudio|Readback")
	int32 GetChannelCount() const { return static_cast<int32>(Channels); }
	/** The engine's resolved sample rate in Hz, or the SampleRate property before it runs. */
	UFUNCTION(BlueprintPure, Category = "BwAudio|Readback")
	int32 GetEngineSampleRate() const;
	/** Last block's peak per channel of the SPEAKER BUS (linear). In Binaural the bus carries only
	 *  the reverb taps, so this reads zero under an audible dry source. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio|Readback")
	TArray<float> GetBusLevels() const;
	/** Speaker positions in ROOM meters, channel order. With no native engine: the layout file. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio|Readback")
	TArray<FVector> GetSpeakerPositionsRoom() const;
	/** The same positions in Unreal world space, through the registration. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio|Readback")
	TArray<FVector> GetSpeakerPositionsWorld() const;
	UFUNCTION(BlueprintPure, Category = "BwAudio|Readback")
	int32 GetActiveVoices() const;
	UFUNCTION(BlueprintPure, Category = "BwAudio|Readback")
	EBwaTrackerState GetTrackerStatus() const;
	UFUNCTION(BlueprintCallable, Category = "BwAudio|Readback")
	FBwaHealth GetHealth() const;
	UFUNCTION(BlueprintCallable, Category = "BwAudio|Readback")
	FBwaClockModel GetClockModel() const;
	/** Voice-completion events the engine dropped because nothing read them in time. Each one is
	 *  an OnFinished that never fired. It should stay 0. */
	UFUNCTION(BlueprintPure, Category = "BwAudio|Readback")
	int64 GetEndedEventsDropped() const { return static_cast<int64>(EndedDropped); }
	UFUNCTION(BlueprintPure, Category = "BwAudio|Readback")
	int64 GetLoopEventsDropped() const { return static_cast<int64>(LoopedDropped); }
	/** The listener pose the engine renders with, in room space. */
	bool GetListenerPoseRoom(FVector& OutPos, FQuat& OutRot) const;
	/** How many times the static acoustic mesh has been rebuilt. It should move on a door. */
	UFUNCTION(BlueprintPure, Category = "BwAudio|Readback")
	int32 GetStaticRebuilds() const { return StaticRebuilds; }
	/** How many times the late-bound listener search has run. */
	int32 GetListenerSearches() const { return ListenerSearches; }
	/** The component the fed listener is bound to right now, or null (the player camera, or none). */
	USceneComponent* GetBoundListener() const { return BoundListener.Get(); }
	/** Follow this component as the listener, ahead of every other source. Null clears it. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio|Listener")
	void SetListenerComponent(USceneComponent* Component);

	// ---- clock ---------------------------------------------------------------------------------

	/** The engine's dsp-sample clock in FRAMES. Add to it to schedule a sample-accurate start. */
	UFUNCTION(BlueprintPure, Category = "BwAudio|Clock")
	int64 GetDspTimeFrames() const;
	UFUNCTION(BlueprintPure, Category = "BwAudio|Clock")
	double GetDspTimeSeconds() const;
	/** The (dsp sample, host time ns) pair stamped in the last block. False until one rendered. */
	bool GetClock(uint64& OutDspSample, uint64& OutHostTimeNs) const;
	UFUNCTION(BlueprintPure, Category = "BwAudio|Clock")
	int32 GetOutputLatencyFrames() const;
	UFUNCTION(BlueprintPure, Category = "BwAudio|Clock")
	double GetOutputLatencySeconds() const;
	/** The dsp sample to start a sound on so it is heard when the frame swapped at
	 *  SwapHostTimeNs is seen: plus DisplayLatencySeconds, minus the output latency. False while
	 *  the engine has no clock, and always on a node that does not own audio. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio|Clock")
	bool TryDspTimeFramesForHostTime(int64 SwapHostTimeNs, int64& OutStartSample) const;
	/** Map an FPlatformTime::Seconds() moment to the dsp-sample clock, to land a sound on a visual
	 *  event. The offset between the two clocks is measured on each call, not estimated. Falls
	 *  back to block-granular pairing while the engine has no host-stamped block. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio|Clock")
	int64 DspTimeFramesAtPlatformSeconds(double PlatformSeconds) const;
	/** The inverse: the FPlatformTime::Seconds() moment at which a dsp sample is rendered. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio|Clock")
	double PlatformSecondsAtDspSample(int64 DspSample) const;

	// ---- offline render (Sink = Manual) ----------------------------------------------------------

	/** Render Blocks blocks on the manual sink and return the last one (planar, engine-owned,
	 *  valid until the next call). Null unless the sink is Manual. Tests and golden renders. */
	const float* RenderBlock(int32 Blocks = 1, uint32* OutChannels = nullptr, uint32* OutFrames = nullptr);

	// ---- acoustic scene ------------------------------------------------------------------------

	/** One horizontal mirror plane at an Unreal world height (cm): the ground bounce. Replaces the
	 *  room box. Live-safe. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio|Scene")
	void SceneSetGround(float WorldZ, UBwaMaterial* Material = nullptr, bool bPressureRelease = false);
	/** Flag room-box faces whose image-source reflection inverts. Bit f = face -x,+x,-y,+y,-z,+z. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio|Scene")
	void SceneSetPressureRelease(int32 FaceMask);
	/** Mint a material once and reuse the token for the engine's lifetime. Null = token 0. */
	uint32 ResolveMaterial(UBwaMaterial* Material);
	uint32 ResolvePreset(EBwaMaterialPreset Preset);
	void ReleaseMaterial(UBwaMaterial* Material);
	/** Register a movable occluder. -1 on failure. Usually driven by the dynamic geometry component. */
	int32 AddDynamicMesh(UStaticMesh* Mesh, int32 Lod, const FTransform& WorldTransform, UBwaMaterial* Material);
	void SetDynamicTransform(int32 MeshHandle, const FTransform& WorldTransform);
	void RemoveDynamicMesh(int32 MeshHandle);
	void StaticGeometryChanged(UBwaAcousticGeometryComponent* Geometry, bool bEnabled);

	// ---- component plumbing --------------------------------------------------------------------

	void RegisterSource(UBwaSourceComponent* Source);
	void UnregisterSource(UBwaSourceComponent* Source);
	void RegisterBed(UBwaAmbisonicBedComponent* Bed);
	void UnregisterBed(UBwaAmbisonicBedComponent* Bed);
	/** Hold a call until the bring-up has the native engine. False when there is nothing to hold
	 *  it for: no engine, one that has decided, or one that does not start by itself. */
	static bool DeferToStart(UActorComponent* Component, TFunction<void()> Call);
	/** The registration for any world: the subsystem's in a game world, else computed from the
	 *  level's engine actor (the editor), else identity. */
	static FBwaRoomFrame GetRoomFrameFor(const UObject* WorldContextObject);
	/** The frame hook. The subsystem calls it once per world tick, after everything moved. */
	void Pump();
	/** Recompute the registration from Room Origin. True when it changed. */
	bool ApplyRoomOrigin();
	/** The origin the registration follows right now: Room Origin, else the cluster's, else null. */
	AActor* ResolveRoomOriginActor() const;

	virtual void PostInitializeComponents() override;
	virtual void BeginPlay() override;
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;
	virtual void Tick(float DeltaSeconds) override;
	virtual bool ShouldTickIfViewportsOnly() const override { return true; }
#if WITH_EDITOR
	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
#endif

private:
	friend class UBwaSubsystem;
	void BringUp();
	void TearDown();
	void LogRegistration();
	void RunDeferred();
	bool ReadyFor(const TCHAR* Call);
	void ApplyLoadTimeSettings();
	void OnRegistrationChanged();
	void CheckOriginShape(const AActor* Origin);
	bool FeedsListener() const { return bFeedListener || bFallbackTaken; }
	bool ListenerExpected() const;
	bool ClusterFrameUnknown() const;
	void SettleClusterFrame();
	bool ResolveListener(bool bForce);
	bool ReadListenerPose(FVector& OutPos, FQuat& OutRot, FString& OutName);
	void CheckListenerPlacement(const FVector& RoomPos, const FString& Name);
	void PushExtraListeners();
	void DrainEvents(bool bLooped);
	void SetupScene();
	void RebuildSceneMesh();
	void ClearStaticMesh();
	void DrawDebugView();
	TArray<FVector> LayoutFileSpeakers() const;
	uint32 AcquireImpl(const FString& Clip, uint32 Flags, bool bAsync);

	bwa_engine* Handle = nullptr;
	bool bStarted = false;
	bool bBringUpBegun = false;
	bool bDecided = false;
	bool bDuplicate = false;
	bool bOwnsAudioDecision = false;
	bool bFallbackTaken = false;
	bool bPaused = false;
	bool bEarlyCallWarned = false;
	bool bClusterFrameHeld = false;
	double ClusterFrameHeldSince = 0.0;
	EBwaProfile ActiveProfile = EBwaProfile::Binaural;
	uint32 Channels = 0;
	uint32 EngineRate = 0;

	TArray<TWeakObjectPtr<UBwaSourceComponent>> Sources;
	TArray<TWeakObjectPtr<UBwaAmbisonicBedComponent>> Beds;
	TMap<uint32, TWeakObjectPtr<UBwaSourceComponent>> SourcesByHandle;
	TMap<uint32, TWeakObjectPtr<UBwaAmbisonicBedComponent>> BedsByHandle;
	TArray<TWeakObjectPtr<UBwaSourceComponent>> SourceSnapshot;
	TArray<TWeakObjectPtr<UBwaAmbisonicBedComponent>> BedSnapshot;
	TArray<TPair<TWeakObjectPtr<UActorComponent>, TFunction<void()>>> Deferred;

	// A SYNCHRONOUS acquire that fails inserts no cache entry, so without this a missing clip
	// would re-open the file and re-log the warning on every Play. Keys are "<flags>|<clip>".
	TSet<FString> LoadFailed;
	// Material tokens live in a fixed 64-slot engine table, so mint each asset and preset once.
	TMap<TWeakObjectPtr<UBwaMaterial>, uint32> MaterialCache;
	TMap<uint8, uint32> PresetCache;

	bool bRebakeStatic = false;
	bool bStaticHasGeometry = false;
	bool bHasStaticMesh = false;
	int32 StaticRebuilds = 0;
	TSet<TWeakObjectPtr<UBwaAcousticGeometryComponent>> BakedGeometry;
	bool bGroundSet = false, bGroundPressureRelease = false;
	float GroundWorldZ = 0.f;
	TWeakObjectPtr<UBwaMaterial> GroundMaterial;

	TWeakObjectPtr<AActor> OriginSeen;
	bool bOriginHeld = false, bOriginLostWarned = false, bOriginScaleWarned = false, bOriginTiltWarned = false, bFdnDirectionWarned = false;

	TWeakObjectPtr<USceneComponent> ListenerOverride;
	TWeakObjectPtr<USceneComponent> BoundListener;
	int32 ListenerSearches = 0;
	double ListenerSearchNext = 0.0, ListenerSearchSince = -1.0;
	bool bListenerSearchWarned = false;
	bool bListenerOutside = false, bSpeakerBoxValid = false, bListenerArmed = false, bListenerSeen = false;
	double ListenerWarnAfter = 0.0, ListenerFirstSeenAt = 0.0;
	FVector SpeakerLo = FVector::ZeroVector, SpeakerHi = FVector::ZeroVector, ListenerFirstPos = FVector::ZeroVector;
	int32 ExtraPushed = 0;

	uint64 EndedDropped = 0, LoopedDropped = 0;
	bool bEndedDropWarned = false, bLoopedDropWarned = false;

	mutable TArray<FVector> SpeakerCache;
	mutable FString LayoutCacheFrom;
	mutable TArray<FVector> LayoutCache;
};

/** An engine's NatNet properties as bwa_tracker_connect takes them. An empty string stays NULL and
 *  a port of 0 stays 0, which are the ABI's "let the engine decide": the default group and ports,
 *  and the adapter that routes to the server. Desc points into this object, so keep it alive for
 *  the call. */
struct BWAUDIO_API FBwaTrackerRequest
{
	explicit FBwaTrackerRequest(const ABwaEngine& Engine);
	bwa_tracker_desc Desc;

private:
	FTCHARToUTF8 Server, Body, Multicast, LocalInterface;
};
