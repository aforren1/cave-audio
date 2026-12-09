// BwaSource.h - the positional sources. UBwaSourceComponent is the source-generic half (the voice
// lifecycle, the per-frame transform push, and every bwa_source_* setting that applies to any
// voice). UBwaEmitterComponent adds clip playback, UBwaPushEmitterComponent a PCM feed. The same
// split as the Unity binding's SourceBase / Emitter / PushEmitter and Godot's BwaSource.
//
// A component's world transform drives the source position (and, for a directional source, its
// orientation) once per frame, from ABwaEngine's centralized push. A component never commits.
//
// The voice lives from BeginPlay to EndPlay. Set the properties before the component begins play
// (NewObject, set, RegisterComponent) and the first play uses them. A component that begins play
// before the engine is up waits for it; on a node that does not own audio it stays a silent no-op.
#pragma once

#include "CoreMinimal.h"
#include "Components/SceneComponent.h"
#include "BwaEngine.h"
#include "BwaSource.generated.h"

DECLARE_DYNAMIC_MULTICAST_DELEGATE(FBwaSourceEvent);

UCLASS(Abstract, ClassGroup = (BwAudio), HideCategories = (Rendering, Physics, Collision, LOD, Cooking, HLOD, Navigation, Mobile, RayTracing, AssetUserData))
class BWAUDIO_API UBwaSourceComponent : public USceneComponent, public FBwaClient
{
	GENERATED_BODY()

public:
	UBwaSourceComponent();

	// ---- Source ----
	/** Linear gain. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Source", meta = (ClampMin = "0", UIMax = "1"))
	float Gain = 1.f;
	/** Voice-steal priority: a full voice pool steals the LOWEST. 255 = protected. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Mixing", meta = (ClampMin = "0", ClampMax = "255"))
	int32 Priority = 128;
	/** Mix group 0..7. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Mixing", meta = (ClampMin = "0", ClampMax = "7"))
	int32 Group = 0;

	// ---- Spatial ----
	/** Geometry between the source and the listener attenuates it (Steam Audio). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Spatial")
	bool bOcclusion = false;
	/** Image-source early reflections: six wall bounces panned as point sources. Needs a room box. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Spatial")
	bool bEarlyReflections = false;
	/** Contribute to the shared reverb bed. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Spatial")
	bool bReflections = false;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Spatial", meta = (ClampMin = "0", ClampMax = "2", EditCondition = "bReflections"))
	float ReflectionSend = 1.f;
	/** Scale the reverb send by distance: near is drier, far is wetter. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Spatial", meta = (EditCondition = "bReflections"))
	bool bReflectionDistance = false;
	/** Route a blocked source around occluders. Needs geometry and the engine's Enable Pathing. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Spatial")
	bool bPathing = false;
	/** The radiation pattern. The lobe points along the component's forward (+X). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Spatial")
	EBwaDirectivity Directivity = EBwaDirectivity::Omni;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Spatial", meta = (ClampMin = "1", ClampMax = "8", EditCondition = "Directivity != EBwaDirectivity::Omni"))
	float DirectivityPower = 1.f;

	// ---- Width ----
	/** Angular width: 0 = a point, 1 = wide. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Width", meta = (ClampMin = "0", ClampMax = "1"))
	float Spread = 0.f;
	/** Physical radius in METERS (0 = point). The source keeps its real size as the listener
	 *  walks. Floors Spread: the larger of the two wins. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Width", meta = (ClampMin = "0"))
	float SizeMeters = 0.f;

	// ---- Propagation ----
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Propagation")
	bool bDoppler = false;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Propagation")
	bool bAirAbsorption = false;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Propagation")
	bool bLoudnessComp = false;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Propagation")
	bool bProximity = false;
	/** For a source that moves every frame. Off, a new position lands on the next audio block
	 *  and the source stands still until the next frame. On, the engine places it between your
	 *  frames, about one frame late (24 ms at 60 Hz). A move faster than 100 m/s in one frame
	 *  still lands at once. Change it at run time with SetGlide. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Propagation")
	bool bGlide = false;

	// ---- the source-generic control surface ----

	/** Is this source still producing audio? Paused still reads as playing. For "it ended", use
	 *  the emitter's OnFinished: a sound shorter than a frame is never seen playing. */
	UFUNCTION(BlueprintPure, Category = "BwAudio")
	bool IsPlaying() const;
	/** Stop, click-free. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	virtual void Stop();
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void SetGain(float Linear);
	/** Glide the gain to Target over Seconds, on the audio thread. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void FadeTo(float Target, float Seconds);
	/** Fade to silence over Seconds, then stop the voice. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void FadeOut(float Seconds);
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void SetSpread(float Amount);
	/** Anisotropic extent: width and height, each 0..1. SetSpread resets it to isotropic. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void SetExtent(float Width, float Height);
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void SetSizeMeters(float RadiusMeters);
	/** Override the layout's distance curve: clamp((Ref / max(d, Ref))^Rolloff, MinGain, 1).
	 *  RefDistMeters <= 0 clears the override. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void SetAttenuationOverride(float RefDistMeters, float Rolloff, float MinGain);
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void SetPriority(int32 InPriority);
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void SetGroup(int32 InGroup);
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void SetReflectionSend(float Level);
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void SetAirAbsorption(bool bOn);
	/** Glide on or off, live. To jump a glide source on purpose, call this with false and then
	 *  true in the frame of the move: the new position then lands on the next block. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void SetGlide(bool bOn);
	/** Pause in place, click-free. A paused source still reads as playing. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void SetPaused(bool bInPaused);
	UFUNCTION(BlueprintPure, Category = "BwAudio")
	bool IsPaused() const { return bPaused; }
	/** Send this source out of exactly ONE output channel with no spatial processing: the
	 *  one-real-speaker reference condition. -1 (BWA_CHANNEL_AUTO) restores panning. An
	 *  out-of-range value is refused with a warning and the old route stays. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void SetChannel(int32 InChannel);
	UFUNCTION(BlueprintPure, Category = "BwAudio")
	int32 GetChannel() const { return Channel; }
	/** The 5 ms onset envelope (default on): every play fades in over a fixed raised cosine from
	 *  its start sample, the same at any block size or start offset. Off = verbatim playback, the
	 *  asset's samples exactly from the start sample; an asset that does not begin at zero clicks.
	 *  Onset only; stop, pause, seek and fades still ramp. The first block uses the position
	 *  committed before the play: pair verbatim playback with SetChannel, or PlayAt a few blocks
	 *  ahead. Survives a play; kept when there is no voice yet. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void SetOnsetRamp(bool bOn);
	UFUNCTION(BlueprintPure, Category = "BwAudio")
	bool GetOnsetRamp() const { return bOnsetRamp; }
	/** Drive occlusion from game logic: Level 1 = clear .. 0 = blocked, with a low/mid/high tilt.
	 *  Do not also tick Occlusion: the sim would overwrite it. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void SetOcclusionManual(float Level, FVector Bands = FVector(1.0, 1.0, 1.0));
	/** The current occlusion factor, 1 = clear. */
	UFUNCTION(BlueprintPure, Category = "BwAudio")
	float GetOcclusion() const;
	/** The content playhead in engine-rate frames. Freezes while paused. */
	UFUNCTION(BlueprintPure, Category = "BwAudio")
	int64 GetPlayheadFrames() const;
	UFUNCTION(BlueprintPure, Category = "BwAudio")
	double GetPlayheadSeconds() const;
	/** Fill every property from one of the engine's source presets and push them in one call.
	 *  ApplyPreset(Default) is the source reset. */
	UFUNCTION(BlueprintCallable, CallInEditor, Category = "BwAudio")
	void ApplyPreset(EBwaSourceKind Kind);
	/** Push every property to the engine in ONE call. The Details panel does this on each edit in
	 *  PIE. From code: set the properties, then call it. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	bool ApplySettings();

	/** This component's whole configuration, starting from the engine's own defaults. */
	bwa_source_desc BuildDesc() const;
	/** What the ENGINE has this source configured at. False for a source that is not live. */
	bool GetEngineDesc(bwa_source_desc& Out) const;
	/** The native source handle. 0 when there is none. Valid only under the engine that made it. */
	uint32 GetNativeHandle() const { return Src; }

	// ---- driven by ABwaEngine ----
	virtual void FrameSync();          // before the commit
	virtual void NotifyEnded() {}      // from the drains, after the commit
	virtual void NotifyLooped() {}

	virtual void BwaEngineDecided(ABwaEngine* Engine) override;
	virtual void BwaEngineGone() override;

	virtual void BeginPlay() override;
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;
#if WITH_EDITOR
	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
#endif

protected:
	/** Mint the native voice. 0 = failed. */
	virtual uint32 CreateSource(bwa_engine* Eng) PURE_VIRTUAL(UBwaSourceComponent::CreateSource, return 0;);
	virtual void ResetPlaybackState() {}
	/** Runs once the fresh voice is configured and positioned: the auto-play. */
	virtual void OnSourceReady() {}
	virtual void WriteDesc(bwa_source_desc& D) const;
	virtual void ReadDesc(const bwa_source_desc& D);

	/** Create the voice if the world's engine is ready. */
	bool TryInit();
	void DestroyVoice(bool bCallAbi);
	void SyncTransform();
	/** The voice exists and its engine is still the one that made it. */
	bool Exists() const { return bCreated && Src != 0 && Owner.IsValid() && Owner->IsReady(); }
	bwa_engine* Eng() const { return Exists() ? Owner->GetHandle() : nullptr; }
	void AutoPlay();
	void ReplaceAutoPlay() { bAutoPlayDone = true; }
	/** Hold a play or stop made before the engine's bring-up finished. */
	bool DeferToEngineStart(TFunction<void()> Call, bool bIsPlay);

	uint32 Src = 0;
	bool bCreated = false;
	bool bPaused = false;
	bool bAutoPlayDone = false;
	TWeakObjectPtr<ABwaEngine> Owner;

private:
	FVector2D Extent = FVector2D::ZeroVector;
	float AttRef = 0.f, AttRolloff = 0.f, AttMin = 0.f;
	bool bAttSet = false;
	int32 Channel = -1;
	bool bOnsetRamp = true;
};

/** A positional sound source that plays a file. */
UCLASS(ClassGroup = (BwAudio), meta = (BlueprintSpawnableComponent, DisplayName = "BwAudio Emitter"))
class BWAUDIO_API UBwaEmitterComponent : public UBwaSourceComponent
{
	GENERATED_BODY()

public:
	/** A path relative to the BwAudio content folder, or an absolute path. Empty plays nothing. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Clip", meta = (BwaFile = "wav,flac,mp3"))
	FString Clip;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Clip")
	bool bLoop = true;
	/** Play the clip when the voice is created. A Play call made before then takes its place. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Clip")
	bool bAutoPlay = true;
	/** Stream the file from disk instead of decoding it into memory: for long music or ambience.
	 *  One voice at a time, no seek, no pitch, no region. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Clip")
	bool bStreaming = false;
	/** Decode on the engine's loader thread. Play returns at once and the source stays silent
	 *  until the data lands. For content that appears mid-session. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Clip")
	bool bLoadAsync = false;
	/** Playback rate, 1 = native. In-memory clips only. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Clip", meta = (ClampMin = "0.25", ClampMax = "4"))
	float Pitch = 1.f;

	/** Fires when the source stops producing audio: a non-looping clip finished, or it was stopped. */
	UPROPERTY(BlueprintAssignable, Category = "BwAudio")
	FBwaSourceEvent OnFinished;
	/** Fires each time a LOOPING clip wraps. One call per wrap. */
	UPROPERTY(BlueprintAssignable, Category = "BwAudio")
	FBwaSourceEvent OnLoop;

	/** Play Clip, or ClipOverride when it is not empty. Restarts an already playing source. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void Play(const FString& ClipOverride = TEXT(""));
	/** Sample-accurate scheduled play: output begins exactly when the engine's dsp clock
	 *  (ABwaEngine::GetDspTimeFrames) reaches StartSample. A start in the past plays at once. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void PlayAt(int64 StartSample, const FString& ClipOverride = TEXT(""));
	/** Scheduled play against a HOST time: heard when the frame swapped at that time is seen.
	 *  False, and nothing plays, while the engine has no clock and on a node without audio. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	bool PlayAtHostTime(int64 SwapHostTimeNs, const FString& ClipOverride = TEXT(""));
	/** Intro then loop: frames [0, LoopBeg) play once, then [LoopBeg, LoopEnd) repeats.
	 *  LoopEnd 0 = the clip end. Always loops. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void PlayLoop(int64 LoopBegFrames, int64 LoopEndFrames, const FString& ClipOverride = TEXT(""));
	/** Schedule a click-free stop on the dsp clock. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void StopAt(int64 StopSample);
	virtual void Stop() override;
	/** Gapless chaining: play this clip the instant the current one ends. Queue AFTER Play. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void Queue(const FString& ClipOverride = TEXT(""), bool bLoopTerminal = false);
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void ClearQueue();
	/** Jump to a frame of the clip, click-free. In-memory clips only. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void SeekFrames(int64 Frame);
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void SeekSeconds(double Seconds);
	/** Bound playback to [StartFrame, EndFrame) of the clip; EndFrame 0 = the clip end. A looping
	 *  clip wraps to StartFrame (OnLoop), a one-shot ends at EndFrame (OnFinished). Call it AFTER
	 *  a Play: any play resets the region. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void SetRegionFrames(int64 StartFrame, int64 EndFrame);
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void SetRegionSeconds(double StartSeconds, double EndSeconds);
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void SetPitch(float Rate);
	/** Fire a one-shot at this transform on a transient voice. False means it was not accepted:
	 *  the clip did not load, or the voice pool was full. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	bool PlayOneShot(const FString& ClipOverride = TEXT(""));

	virtual void FrameSync() override;
	virtual void NotifyEnded() override;
	virtual void NotifyLooped() override;

protected:
	virtual uint32 CreateSource(bwa_engine* Eng) override;
	virtual void ResetPlaybackState() override;
	virtual void OnSourceReady() override;
	virtual void WriteDesc(bwa_source_desc& D) const override;
	virtual void ReadDesc(const bwa_source_desc& D) override;

private:
	uint32 Resolve(const FString& ClipOverride, bool& bOutHeld);
	void AfterPlay(uint32 Snd, bool bHeld);

	// OnFinished has ONE feed: the engine's ended event, which ABwaEngine drains after the commit
	// and routes to NotifyEnded. The engine posts it for both ways a voice goes quiet, running out
	// and an explicit stop landing, once per play. Do not add an is-playing edge for stops on top
	// of it: the event covers them, and a second feed needs a latch to keep one end from firing
	// twice.
	uint32 Pending = 0;        // an async handle bound to this source, not yet decoded
};

/** A positional source you feed mono float PCM at the engine rate: procedural audio. The engine
 *  refuses play, seek and pitch on a push voice, so they do not exist here. The voice consumes
 *  from its creation; an underrun renders silence without losing your place. The ring holds
 *  65536 frames. Push from the game thread only, a frame or so ahead. PushEnd is one-way. */
UCLASS(ClassGroup = (BwAudio), meta = (BlueprintSpawnableComponent, DisplayName = "BwAudio Push Emitter"))
class BWAUDIO_API UBwaPushEmitterComponent : public UBwaSourceComponent
{
	GENERATED_BODY()

public:
	/** Fires when the voice ends: the ring drained after PushEnd, or it was stopped. */
	UPROPERTY(BlueprintAssignable, Category = "BwAudio")
	FBwaSourceEvent OnFinished;

	/** Feed frames. Returns the count ACCEPTED, less than the array when the ring is full. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	int32 Push(const TArray<float>& Pcm);
	/** The C++ form, without a copy. */
	int32 PushFrames(const float* Pcm, int32 Count);
	/** Frames of headroom in the ring right now. 0 while there is no voice. */
	UFUNCTION(BlueprintPure, Category = "BwAudio")
	int32 GetPushSpace() const;
	/** End of data: the voice ends once the ring drains, and further pushes are refused. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void PushEnd();

	virtual void NotifyEnded() override;

protected:
	virtual uint32 CreateSource(bwa_engine* Eng) override;
};
