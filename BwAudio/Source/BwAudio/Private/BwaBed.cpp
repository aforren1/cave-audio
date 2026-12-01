#include "BwaBed.h"
#include "Engine/World.h"

UBwaAmbisonicBedComponent::UBwaAmbisonicBedComponent()
{
	PrimaryComponentTick.bCanEverTick = false;      // ABwaEngine's post-commit pass drives it
}

void UBwaAmbisonicBedComponent::BeginPlay()
{
	Super::BeginPlay();
	if (UBwaSubsystem* Sub = UBwaSubsystem::Get(this))
	{
		Sub->AddClient(this);
		TryInit();
	}
}

void UBwaAmbisonicBedComponent::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	if (UBwaSubsystem* Sub = UBwaSubsystem::Get(this)) Sub->RemoveClient(this);
	DestroyVoice(true);
	bPaused = false;
	Super::EndPlay(EndPlayReason);
}

void UBwaAmbisonicBedComponent::BwaEngineDecided(ABwaEngine* Engine) { if (HasBegunPlay()) TryInit(); }

// Bed handles are slot + generation like source handles, so a destroyed and recreated engine
// mints colliding ones. A stale handle must never drive, or destroy, a successor's bed.
void UBwaAmbisonicBedComponent::BwaEngineGone() { DestroyVoice(false); }

void UBwaAmbisonicBedComponent::DestroyVoice(bool bCallAbi)
{
	if (bCreated && Owner.IsValid())
	{
		Owner->UnregisterBed(this);
		if (bCallAbi && Bed != 0 && Owner->IsReady()) bwa_bed_destroy(Owner->GetHandle(), Bed);
	}
	bCreated = false;
	Bed = 0;
	Owner.Reset();
	Pending = 0;
	bAutoPlayDone = false;
}

bool UBwaAmbisonicBedComponent::TryInit()
{
	if (bCreated) return true;
	UBwaSubsystem* Sub = UBwaSubsystem::Get(this);
	ABwaEngine* Engine = Sub ? Sub->GetReadyEngine() : nullptr;
	if (!Engine) return false;
	Owner = Engine;
	Bed = bwa_bed_create(Engine->GetHandle());
	bCreated = true;
	if (Bed == 0)
	{
		UE_LOG(LogBwAudio, Warning, TEXT("[bw_audio] bed create failed on %s: %s"), *GetNameSafe(GetOwner()), *FBwaNative::LastError(Engine->GetHandle()));
		return true;
	}
	bwa_bed_set_gain(Engine->GetHandle(), Bed, Gain);
	ApplyOrientation();                 // always: yaw 0 is world +X, which a turned origin moves
	if (bPaused) bwa_bed_set_paused(Engine->GetHandle(), Bed, true);
	if (!bOnsetRamp) bwa_bed_set_onset_ramp(Engine->GetHandle(), Bed, false);
	Engine->RegisterBed(this);
	AutoPlayOnce();
	return true;
}

void UBwaAmbisonicBedComponent::AutoPlayOnce()
{
	if (bAutoPlayDone) return;
	bAutoPlayDone = true;
	if (!bAutoPlay) return;
	const bool bWasPaused = bPaused;
	Play();
	if (bWasPaused) SetPaused(true);
}

bool UBwaAmbisonicBedComponent::Defer(TFunction<void()> Call, bool bIsPlay)
{
	if (!HasBegunPlay()) return false;
	TWeakObjectPtr<UBwaAmbisonicBedComponent> Weak(this);
	return ABwaEngine::DeferToStart(this, [Weak, Call = MoveTemp(Call), bIsPlay]()
	{
		if (UBwaAmbisonicBedComponent* Self = Weak.Get())
		{
			if (bIsPlay) Self->bAutoPlayDone = true;
			Self->TryInit();
			Call();
		}
	});
}

// The one feed of OnFinished (see UBwaEmitterComponent::NotifyEnded).
void UBwaAmbisonicBedComponent::NotifyEnded() { OnFinished.Broadcast(); }

void UBwaAmbisonicBedComponent::NotifyLooped() { OnLoop.Broadcast(); }

void UBwaAmbisonicBedComponent::PostCommit()
{
	if (!Exists()) return;

	// A moved Room Origin turns the scene inside the room, so a world-locked field turns with it.
	if (UBwaSubsystem* Sub = UBwaSubsystem::Get(this))
	{
		if (RoomRevision != Sub->GetRoomRevision()) ApplyOrientation();
	}

	// A bed has no per-frame push, so the async watch rides this pass.
	if (Pending != 0)
	{
		FString Error;
		if (Owner->IsSoundReady(Pending, Error)) Pending = 0;
		else if (!Error.IsEmpty())
		{
			UE_LOG(LogBwAudio, Warning, TEXT("[bw_audio] async load failed on %s, the bed stays silent: %s"), *GetNameSafe(GetOwner()), *Error);
			Pending = 0;
		}
	}
}

// Unreal degrees -> the engine's room-frame radians. Yaw goes through FBwaRoomFrame::YawRad: the
// handedness flip reverses its sense, and it folds in any registration yaw. Pitch and roll keep
// their sense: FRotator pitch is nose-up and roll is top-to-the-right, which is what the engine
// means by them, and neither touches the mirrored axis.
void UBwaAmbisonicBedComponent::ApplyOrientation()
{
	if (!Exists()) return;
	UBwaSubsystem* Sub = UBwaSubsystem::Get(this);
	if (!Sub) return;
	RoomRevision = Sub->GetRoomRevision();
	bwa_bed_set_orientation(Eng(), Bed, Sub->GetRoomFrame().YawRad(YawDegrees),
		FMath::DegreesToRadians(PitchDegrees), FMath::DegreesToRadians(RollDegrees));
}

// The one play path. The load flags ARE the bed's kind: the engine judges an async play against
// them, and a handle acquired mono would be refused by bwa_bed_play.
bool UBwaAmbisonicBedComponent::Resolve(const FString& ClipOverride, uint32& OutSnd)
{
	OutSnd = 0;
	if (!Exists()) return false;
	bAutoPlayDone = true;
	const FString& Path = ClipOverride.IsEmpty() ? Clip : ClipOverride;
	const uint32 Flags = bFumaClip ? (uint32)BWA_LOAD_FUMA : (uint32)BWA_LOAD_AMBIX;
	bool bHeld = false;
	if (bLoadAsync)
	{
		OutSnd = Owner->AcquireAsync(Path, Flags);
		FString Unused;
		if (OutSnd != 0) bHeld = !Owner->IsSoundReady(OutSnd, Unused);
	}
	else OutSnd = Owner->Acquire(Path, Flags);
	if (OutSnd == 0) return false;
	bPaused = false;                    // a play restarts un-paused
	Pending = bHeld ? OutSnd : 0;
	return true;
}

void UBwaAmbisonicBedComponent::Play(const FString& ClipOverride)
{
	if (!Exists() && Defer([this, ClipOverride]() { Play(ClipOverride); }, true)) return;
	uint32 Snd;
	if (Resolve(ClipOverride, Snd)) bwa_bed_play(Eng(), Bed, Snd, bLoop);
}

void UBwaAmbisonicBedComponent::PlayAt(int64 StartSample, const FString& ClipOverride)
{
	if (StartSample < 0) { UE_LOG(LogBwAudio, Warning, TEXT("[bw_audio] bed PlayAt refused: StartSample is negative.")); return; }
	if (!Exists() && Defer([this, StartSample, ClipOverride]() { PlayAt(StartSample, ClipOverride); }, true)) return;
	uint32 Snd;
	if (Resolve(ClipOverride, Snd)) bwa_bed_play_at(Eng(), Bed, Snd, bLoop, (uint64)StartSample);
}

bool UBwaAmbisonicBedComponent::PlayAtHostTime(int64 SwapHostTimeNs, const FString& ClipOverride)
{
	int64 Start = 0;
	if (!Exists() || !Owner->TryDspTimeFramesForHostTime(SwapHostTimeNs, Start)) return false;
	PlayAt(Start, ClipOverride);
	return true;
}

void UBwaAmbisonicBedComponent::PlayLoop(int64 LoopBegFrames, int64 LoopEndFrames, const FString& ClipOverride)
{
	if (LoopBegFrames < 0 || LoopEndFrames < 0) { UE_LOG(LogBwAudio, Warning, TEXT("[bw_audio] bed PlayLoop refused: a loop bound is negative.")); return; }
	if (!Exists() && Defer([this, LoopBegFrames, LoopEndFrames, ClipOverride]() { PlayLoop(LoopBegFrames, LoopEndFrames, ClipOverride); }, true)) return;
	uint32 Snd;
	if (Resolve(ClipOverride, Snd)) bwa_bed_play_loop(Eng(), Bed, Snd, (uint64)LoopBegFrames, (uint64)LoopEndFrames);
}

void UBwaAmbisonicBedComponent::Stop()
{
	Pending = 0;                        // the engine cancels a held play on stop
	if (Exists()) bwa_bed_stop(Eng(), Bed);
	else Defer([this]() { Stop(); }, false);
}

void UBwaAmbisonicBedComponent::StopAt(int64 StopSample)
{
	if (StopSample < 0) { UE_LOG(LogBwAudio, Warning, TEXT("[bw_audio] bed StopAt refused: StopSample is negative.")); return; }
	if (Exists()) bwa_bed_stop_at(Eng(), Bed, (uint64)StopSample);
}

void UBwaAmbisonicBedComponent::FadeTo(float Target, float Seconds)
{
	Gain = Target;
	if (Exists()) bwa_bed_fade_to(Eng(), Bed, Target, Seconds);
}

void UBwaAmbisonicBedComponent::FadeOut(float Seconds) { if (Exists()) bwa_bed_fade_out(Eng(), Bed, Seconds); }

void UBwaAmbisonicBedComponent::SeekFrames(int64 Frame)
{
	if (Frame < 0) { UE_LOG(LogBwAudio, Warning, TEXT("[bw_audio] bed SeekFrames refused: Frame is negative.")); return; }
	if (Exists()) bwa_bed_seek(Eng(), Bed, (uint64)Frame);
}

void UBwaAmbisonicBedComponent::SetRegionFrames(int64 StartFrame, int64 EndFrame)
{
	if (StartFrame < 0 || EndFrame < 0) { UE_LOG(LogBwAudio, Warning, TEXT("[bw_audio] bed SetRegionFrames refused: a bound is negative.")); return; }
	if (Exists()) bwa_bed_set_region(Eng(), Bed, (uint64)StartFrame, (uint64)EndFrame);
}

void UBwaAmbisonicBedComponent::SetRegionSeconds(double StartSeconds, double EndSeconds)
{
	if (!Exists() || StartSeconds < 0.0 || EndSeconds < 0.0) return;
	// 0 seconds means the asset end here too, and 0 * rate is 0, so the sentinel survives.
	const double Rate = Owner->GetEngineSampleRate();
	SetRegionFrames((int64)(StartSeconds * Rate), (int64)(EndSeconds * Rate));
}

void UBwaAmbisonicBedComponent::SetPaused(bool bInPaused)
{
	bPaused = bInPaused;
	if (Exists()) bwa_bed_set_paused(Eng(), Bed, bInPaused);
}

void UBwaAmbisonicBedComponent::SetOnsetRamp(bool bOn)
{
	// Kept when there is no voice yet, and applied at the create, like the source component's.
	bOnsetRamp = bOn;
	if (Exists()) bwa_bed_set_onset_ramp(Eng(), Bed, bOn);
}

bool UBwaAmbisonicBedComponent::IsPlaying() const { return Exists() && bwa_bed_is_playing(Eng(), Bed); }

int64 UBwaAmbisonicBedComponent::GetPlayheadFrames() const
{
	return Exists() ? (int64)bwa_bed_get_playhead_frames(Eng(), Bed) : 0;
}

double UBwaAmbisonicBedComponent::GetPlayheadSeconds() const
{
	return Exists() ? GetPlayheadFrames() / (double)Owner->GetEngineSampleRate() : 0.0;
}

void UBwaAmbisonicBedComponent::SetGain(float Linear)
{
	Gain = Linear;
	if (Exists()) bwa_bed_set_gain(Eng(), Bed, Linear);
}

void UBwaAmbisonicBedComponent::SetOrientationDegrees(float Yaw, float Pitch, float Roll)
{
	YawDegrees = Yaw; PitchDegrees = Pitch; RollDegrees = Roll;
	ApplyOrientation();
}

void UBwaAmbisonicBedComponent::SetPriority(int32 Priority) { if (Exists()) bwa_bed_set_priority(Eng(), Bed, Priority); }
void UBwaAmbisonicBedComponent::SetGroup(int32 Group) { if (Exists()) bwa_bed_set_group(Eng(), Bed, (uint32)FMath::Clamp(Group, 0, BWA_GROUPS - 1)); }

#if WITH_EDITOR
void UBwaAmbisonicBedComponent::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);
	if (Exists())
	{
		bwa_bed_set_gain(Eng(), Bed, Gain);
		ApplyOrientation();
	}
}
#endif
