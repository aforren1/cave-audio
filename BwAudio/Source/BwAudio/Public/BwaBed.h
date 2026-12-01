// BwaBed.h - a world-locked ambisonic soundfield (room tone, ambience, a music bed), decoded
// straight to the speakers. NOT a positional source: it has no position, which is why this is an
// actor component and not a scene component. Its orientation is in scene terms and follows a
// moved Room Origin. Wraps bwa_bed_*.
//
// The clip must be a MULTICHANNEL B-format file (4 / 9 / 16 channels = order 1 / 2 / 3). A mono
// file is refused by the engine. AmbiX by default; tick FuMa for legacy recordings.
#pragma once

#include "CoreMinimal.h"
#include "Components/ActorComponent.h"
#include "BwaEngine.h"
#include "BwaSource.h"
#include "BwaBed.generated.h"

UCLASS(ClassGroup = (BwAudio), meta = (BlueprintSpawnableComponent, DisplayName = "BwAudio Ambisonic Bed"))
class BWAUDIO_API UBwaAmbisonicBedComponent : public UActorComponent, public FBwaClient
{
	GENERATED_BODY()

public:
	UBwaAmbisonicBedComponent();

	/** A path relative to the BwAudio content folder, or an absolute path. Empty plays nothing. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Clip", meta = (BwaFile = "wav,flac,amb"))
	FString Clip;
	/** The clip is legacy FuMa B-format (WXYZ order, MaxN, W -3 dB). Converted at load. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Clip")
	bool bFumaClip = false;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Clip")
	bool bLoop = true;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Clip")
	bool bAutoPlay = true;
	/** Decode on the engine's loader thread. Beds are the biggest assets in a level. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Clip")
	bool bLoadAsync = false;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Bed", meta = (ClampMin = "0", UIMax = "1"))
	float Gain = 1.f;
	/** Turn the field about the vertical axis, in degrees, in SCENE terms: 0 puts the field's
	 *  front along Unreal world +X, like an actor with no rotation, whatever Room Origin says, and
	 *  positive turns it to the right, like FRotator::Yaw. Glides to the target. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Bed", meta = (ClampMin = "-180", ClampMax = "180"))
	float YawDegrees = 0.f;
	/** Positive tilts the field's front upward. Applied roll, then pitch, then yaw. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Bed", meta = (ClampMin = "-90", ClampMax = "90"))
	float PitchDegrees = 0.f;
	/** Positive tilts the field's top toward the scene's right. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio|Bed", meta = (ClampMin = "-180", ClampMax = "180"))
	float RollDegrees = 0.f;

	UPROPERTY(BlueprintAssignable, Category = "BwAudio")
	FBwaSourceEvent OnFinished;
	UPROPERTY(BlueprintAssignable, Category = "BwAudio")
	FBwaSourceEvent OnLoop;

	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void Play(const FString& ClipOverride = TEXT(""));
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void PlayAt(int64 StartSample, const FString& ClipOverride = TEXT(""));
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	bool PlayAtHostTime(int64 SwapHostTimeNs, const FString& ClipOverride = TEXT(""));
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void PlayLoop(int64 LoopBegFrames, int64 LoopEndFrames, const FString& ClipOverride = TEXT(""));
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void Stop();
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void StopAt(int64 StopSample);
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void FadeTo(float Target, float Seconds);
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void FadeOut(float Seconds);
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void SeekFrames(int64 Frame);
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void SetRegionFrames(int64 StartFrame, int64 EndFrame);
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void SetRegionSeconds(double StartSeconds, double EndSeconds);
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void SetPaused(bool bInPaused);
	UFUNCTION(BlueprintPure, Category = "BwAudio")
	bool IsPaused() const { return bPaused; }
	/** The 5 ms onset envelope (default on), the source component's rules: every play fades the whole
	 *  field in over a fixed raised cosine. Off = verbatim playback of the bed's channels from the
	 *  start sample. Survives a play; kept when there is no voice yet. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void SetOnsetRamp(bool bOn);
	UFUNCTION(BlueprintPure, Category = "BwAudio")
	bool GetOnsetRamp() const { return bOnsetRamp; }
	UFUNCTION(BlueprintPure, Category = "BwAudio")
	bool IsPlaying() const;
	UFUNCTION(BlueprintPure, Category = "BwAudio")
	int64 GetPlayheadFrames() const;
	UFUNCTION(BlueprintPure, Category = "BwAudio")
	double GetPlayheadSeconds() const;
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void SetGain(float Linear);
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void SetOrientationDegrees(float Yaw, float Pitch, float Roll);
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void SetPriority(int32 Priority);
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void SetGroup(int32 Group);

	uint32 GetNativeHandle() const { return Bed; }

	// ---- driven by ABwaEngine ----
	void PostCommit();
	void NotifyEnded();
	void NotifyLooped();

	virtual void BwaEngineDecided(ABwaEngine* Engine) override;
	virtual void BwaEngineGone() override;
	virtual void BeginPlay() override;
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;
#if WITH_EDITOR
	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
#endif

private:
	bool TryInit();
	void DestroyVoice(bool bCallAbi);
	void AutoPlayOnce();
	void ApplyOrientation();
	bool Resolve(const FString& ClipOverride, uint32& OutSnd);
	bool Defer(TFunction<void()> Call, bool bIsPlay);
	bool Exists() const { return bCreated && Bed != 0 && Owner.IsValid() && Owner->IsReady(); }
	bwa_engine* Eng() const { return Exists() ? Owner->GetHandle() : nullptr; }

	uint32 Bed = 0;
	bool bCreated = false;
	bool bPaused = false;
	bool bOnsetRamp = true;
	bool bAutoPlayDone = false;
	uint32 Pending = 0;
	int32 RoomRevision = -1;
	TWeakObjectPtr<ABwaEngine> Owner;
};
