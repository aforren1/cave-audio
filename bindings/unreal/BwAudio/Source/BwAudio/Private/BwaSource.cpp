#include "BwaSource.h"
#include "BwaStatics.h"
#include "Engine/World.h"

namespace
{
	// Every time-valued argument reaches the C ABI unsigned, so a negative does not fail there:
	// -1 frames is 1.8e19, a start scheduled for never and a voice that reads as playing and
	// stays silent. A call that refuses an argument says so.
	bool NonNegative(const UActorComponent* C, const TCHAR* Call, const TCHAR* Arg, double Value)
	{
		if (Value >= 0.0) return true;
		UE_LOG(LogBwAudio, Warning, TEXT("[bw_audio] %s on %s refused: %s is %g, and it cannot be negative. Nothing was changed."),
			Call, *GetNameSafe(C->GetOwner()), Arg, Value);
		return false;
	}
}

// ---- UBwaSourceComponent ------------------------------------------------------------------------

UBwaSourceComponent::UBwaSourceComponent()
{
	// No tick: ABwaEngine pulls every source once per frame, before the listener and the commit.
	PrimaryComponentTick.bCanEverTick = false;
}

void UBwaSourceComponent::BeginPlay()
{
	Super::BeginPlay();
	if (UBwaSubsystem* Sub = UBwaSubsystem::Get(this))
	{
		Sub->AddClient(this);
		TryInit();
	}
}

void UBwaSourceComponent::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	if (UBwaSubsystem* Sub = UBwaSubsystem::Get(this)) Sub->RemoveClient(this);
	DestroyVoice(true);
	bPaused = false;                    // a component that begins play again starts un-paused
	Super::EndPlay(EndPlayReason);
}

void UBwaSourceComponent::BwaEngineDecided(ABwaEngine* Engine)
{
	if (HasBegunPlay()) TryInit();
}

void UBwaSourceComponent::BwaEngineGone()
{
	// The engine is mid-teardown and bwa_destroy takes every voice with it. A new engine mints
	// colliding handles (a fresh engine's first source is slot 0, generation 1 again), so the
	// stale one must never reach a successor.
	DestroyVoice(false);
}

void UBwaSourceComponent::DestroyVoice(bool bCallAbi)
{
	if (bCreated && Owner.IsValid())
	{
		Owner->UnregisterSource(this);
		if (bCallAbi && Src != 0 && Owner->IsReady()) bwa_source_destroy(Owner->GetHandle(), Src);
	}
	bCreated = false;
	Src = 0;
	Owner.Reset();
	bAutoPlayDone = false;              // the next create auto-plays again
	ResetPlaybackState();
}

// Create the source and apply the settings. Create CAN fail (0 = a full voice pool or command
// ring): it is logged, and every call below then no-ops until the component begins play again.
bool UBwaSourceComponent::TryInit()
{
	if (bCreated) return true;
	UBwaSubsystem* Sub = UBwaSubsystem::Get(this);
	ABwaEngine* Engine = Sub ? Sub->GetReadyEngine() : nullptr;
	if (!Engine) return false;
	Owner = Engine;
	Src = CreateSource(Engine->GetHandle());
	bCreated = true;
	ResetPlaybackState();
	if (Src == 0)
	{
		UE_LOG(LogBwAudio, Warning, TEXT("[bw_audio] %s: source create failed on %s: %s"), *GetClass()->GetName(),
			*GetNameSafe(GetOwner()), *FBwaNative::LastError(Engine->GetHandle()));
		return true;
	}

	// ONE bwa_source_apply for the whole property set. The engine packs the audio-thread knobs
	// into a single ring command, where one setter per property was fifteen commands per spawn.
	// The standing script-set state (extent, the attenuation override) rides in the desc.
	ApplySettings();
	if (Channel != BWA_CHANNEL_AUTO) bwa_source_set_channel(Engine->GetHandle(), Src, Channel);
	SyncTransform();
	if (bPaused) bwa_source_set_paused(Engine->GetHandle(), Src, true);
	Engine->RegisterSource(this);
	AutoPlay();
	return true;
}

void UBwaSourceComponent::AutoPlay()
{
	if (bAutoPlayDone) return;
	bAutoPlayDone = true;
	OnSourceReady();
}

bool UBwaSourceComponent::DeferToEngineStart(TFunction<void()> Call, bool bIsPlay)
{
	if (!HasBegunPlay()) return false;
	TWeakObjectPtr<UBwaSourceComponent> Weak(this);
	// A held play takes the auto-play's place only when it RUNS. The engine drops a held call
	// whose component is gone by then.
	return ABwaEngine::DeferToStart(this, [Weak, Call = MoveTemp(Call), bIsPlay]()
	{
		if (UBwaSourceComponent* Self = Weak.Get())
		{
			if (bIsPlay) Self->ReplaceAutoPlay();
			Self->TryInit();
			Call();
		}
	});
}

void UBwaSourceComponent::SyncTransform()
{
	if (!Exists()) return;
	const FBwaRoomFrame Frame = ABwaEngine::GetRoomFrameFor(this);
	const FVector P = Frame.Pos(GetComponentLocation());
	bwa_source_set_pos(Eng(), Src, (float)P.X, (float)P.Y, (float)P.Z);
	if (Directivity != EBwaDirectivity::Omni)
	{
		const FQuat Q = Frame.Rot(GetComponentQuat());        // the component's forward drives the lobe
		bwa_source_set_orientation(Eng(), Src, (float)Q.X, (float)Q.Y, (float)Q.Z, (float)Q.W);
	}
}

void UBwaSourceComponent::FrameSync() { SyncTransform(); }

bool UBwaSourceComponent::IsPlaying() const { return Exists() && bwa_source_is_playing(Eng(), Src); }

void UBwaSourceComponent::Stop()
{
	if (Exists()) { AutoPlay(); bwa_source_stop(Eng(), Src); }
	else DeferToEngineStart([this]() { Stop(); }, false);
}

void UBwaSourceComponent::SetGain(float Linear)
{
	Gain = Linear;
	if (Exists()) bwa_source_set_gain(Eng(), Src, Linear);
}

void UBwaSourceComponent::FadeTo(float Target, float Seconds)
{
	Gain = Target;                      // keep the property truthful about where the fade lands
	if (Exists()) bwa_source_fade_to(Eng(), Src, Target, Seconds);
}

void UBwaSourceComponent::FadeOut(float Seconds) { if (Exists()) bwa_source_fade_out(Eng(), Src, Seconds); }

void UBwaSourceComponent::SetSpread(float Amount)
{
	Spread = Amount;
	Extent = FVector2D::ZeroVector;     // spread and extent are one knob: the last call wins
	if (Exists()) bwa_source_set_spread(Eng(), Src, Amount);
}

void UBwaSourceComponent::SetExtent(float Width, float Height)
{
	Extent = FVector2D(Width, Height);
	if (Exists()) bwa_source_set_extent(Eng(), Src, Width, Height);
}

void UBwaSourceComponent::SetSizeMeters(float RadiusMeters)
{
	SizeMeters = RadiusMeters;
	if (Exists()) bwa_source_set_size(Eng(), Src, RadiusMeters);
}

void UBwaSourceComponent::SetAttenuationOverride(float RefDistMeters, float Rolloff, float MinGain)
{
	// Mirrored: standing per-source state, replayed at every create.
	bAttSet = RefDistMeters > 0.f;
	AttRef = RefDistMeters; AttRolloff = Rolloff; AttMin = MinGain;
	if (Exists()) bwa_source_set_attenuation_override(Eng(), Src, RefDistMeters, Rolloff, MinGain);
}

void UBwaSourceComponent::SetPriority(int32 InPriority)
{
	Priority = InPriority;
	if (Exists()) bwa_source_set_priority(Eng(), Src, InPriority);
}

void UBwaSourceComponent::SetGroup(int32 InGroup)
{
	Group = FMath::Clamp(InGroup, 0, BWA_GROUPS - 1);
	if (Exists()) bwa_source_set_group(Eng(), Src, (uint32)Group);
}

void UBwaSourceComponent::SetReflectionSend(float Level)
{
	ReflectionSend = Level;
	if (Exists()) bwa_source_set_reverb_send(Eng(), Src, Level);
}

void UBwaSourceComponent::SetAirAbsorption(bool bOn)
{
	bAirAbsorption = bOn;
	if (Exists()) bwa_source_set_air_absorption(Eng(), Src, bOn);
}

void UBwaSourceComponent::SetPaused(bool bInPaused)
{
	// Kept when there is no voice yet, and applied at the create.
	bPaused = bInPaused;
	if (Exists()) bwa_source_set_paused(Eng(), Src, bInPaused);
}

void UBwaSourceComponent::SetChannel(int32 InChannel)
{
	// Range-check HERE and keep the old route on a refusal, so GetChannel never reports a route
	// the voice is not on. The engine refuses out of range too, but into bwa_last_error, where
	// nothing reading the getter would see it. A negative is bad with no channel count, so it is
	// refused even before the voice exists. A too-large one needs the count.
	if (InChannel != BWA_CHANNEL_AUTO && InChannel < 0)
	{
		UE_LOG(LogBwAudio, Warning, TEXT("[bw_audio] SetChannel %d on %s refused: the only negative that means anything is -1 "
			"(BWA_CHANNEL_AUTO), which restores spatial panning. The source stays on channel %d."), InChannel, *GetNameSafe(GetOwner()), Channel);
		return;
	}
	if (Exists() && InChannel >= Owner->GetChannelCount())
	{
		UE_LOG(LogBwAudio, Warning, TEXT("[bw_audio] SetChannel %d on %s is out of range (0 to %d, or -1). The source stays on channel %d."),
			InChannel, *GetNameSafe(GetOwner()), Owner->GetChannelCount() - 1, Channel);
		return;
	}
	Channel = InChannel;
	if (Exists()) bwa_source_set_channel(Eng(), Src, InChannel);
}

void UBwaSourceComponent::SetOcclusionManual(float Level, FVector Bands)
{
	if (bOcclusion)
	{
		UE_LOG(LogBwAudio, Warning, TEXT("[bw_audio] SetOcclusionManual on %s, which has Occlusion ticked, so the sim overwrites it."), *GetNameSafe(GetOwner()));
		return;
	}
	const float B[3] = { (float)Bands.X, (float)Bands.Y, (float)Bands.Z };
	if (Exists()) bwa_source_set_occlusion_manual(Eng(), Src, Level, B);
}

float UBwaSourceComponent::GetOcclusion() const { return Exists() ? bwa_source_get_occlusion(Eng(), Src) : 1.f; }

int64 UBwaSourceComponent::GetPlayheadFrames() const
{
	return Exists() ? static_cast<int64>(bwa_source_get_playhead_frames(Eng(), Src)) : 0;
}

double UBwaSourceComponent::GetPlayheadSeconds() const
{
	return Exists() ? GetPlayheadFrames() / static_cast<double>(Owner->GetEngineSampleRate()) : 0.0;
}

bwa_source_desc UBwaSourceComponent::BuildDesc() const
{
	// Never build one from zero: its zero is not its default (gain 0, pitch 0).
	bwa_source_desc D;
	FMemory::Memzero(D);
	if (FBwaNative::IsReady()) bwa_source_preset(BWA_SRC_DEFAULT, &D);
	WriteDesc(D);
	return D;
}

bool UBwaSourceComponent::ApplySettings()
{
	if (!Exists()) return false;
	const bwa_source_desc D = BuildDesc();
	if (bwa_source_apply(Eng(), Src, &D)) return true;
	UE_LOG(LogBwAudio, Warning, TEXT("[bw_audio] source apply refused on %s: %s"), *GetNameSafe(GetOwner()), *FBwaNative::LastError(Eng()));
	return false;
}

bool UBwaSourceComponent::GetEngineDesc(bwa_source_desc& Out) const
{
	return Exists() && bwa_source_get_desc(Eng(), Src, &Out);
}

void UBwaSourceComponent::ApplyPreset(EBwaSourceKind Kind)
{
	if (!FBwaNative::IsReady()) return;
	bwa_source_desc D;
	FMemory::Memzero(D);
	bwa_source_preset(static_cast<bwa_source_kind>(Kind), &D);
	Modify();
	ReadDesc(D);                        // keep the properties truthful about what the engine runs
	if (Exists()) bwa_source_apply(Eng(), Src, &D);
}

void UBwaSourceComponent::WriteDesc(bwa_source_desc& D) const
{
	D.gain = Gain;
	D.priority = Priority;
	D.group = (uint32)FMath::Clamp(Group, 0, BWA_GROUPS - 1);
	// A script-set anisotropic extent wins over the isotropic property, the engine's own
	// last-call-wins rule between set_spread and set_extent.
	if (Extent.X > 0.0 || Extent.Y > 0.0) { D.spread = (float)Extent.X; D.extent_height = (float)Extent.Y; }
	else { D.spread = Spread; D.extent_height = -1.f; }
	D.size_m = SizeMeters;
	D.reverb_send = ReflectionSend;
	if (bAttSet) { D.atten_ref_dist = AttRef; D.atten_rolloff = AttRolloff; D.atten_min_gain = AttMin; }
	// The mapping bwa_source_set_directivity_preset uses: omni = weight 0, cardioid 0.5, figure-8 1.
	D.directivity_weight = Directivity == EBwaDirectivity::Omni ? 0.f : Directivity == EBwaDirectivity::Cardioid ? 0.5f : 1.f;
	D.directivity_power = Directivity == EBwaDirectivity::Omni ? 1.f : DirectivityPower;
	D.doppler = bDoppler;
	D.air_absorption = bAirAbsorption;
	D.loudness_comp = bLoudnessComp;
	D.proximity = bProximity;
	D.occlusion = bOcclusion;
	D.early_reflections = bEarlyReflections;
	D.reverb = bReflections;
	D.reverb_distance = bReflectionDistance;
	D.pathing = bPathing;
}

void UBwaSourceComponent::ReadDesc(const bwa_source_desc& D)
{
	Gain = D.gain;
	Priority = D.priority;
	Group = (int32)D.group;
	Spread = D.spread;
	Extent = D.extent_height >= 0.f ? FVector2D(D.spread, D.extent_height) : FVector2D::ZeroVector;
	SizeMeters = D.size_m;
	ReflectionSend = D.reverb_send;
	bAttSet = D.atten_ref_dist > 0.f;
	AttRef = D.atten_ref_dist; AttRolloff = D.atten_rolloff; AttMin = D.atten_min_gain;
	Directivity = D.directivity_weight <= 0.f ? EBwaDirectivity::Omni
	            : D.directivity_weight >= 0.99f ? EBwaDirectivity::Figure8 : EBwaDirectivity::Cardioid;
	if (Directivity != EBwaDirectivity::Omni) DirectivityPower = D.directivity_power;
	bDoppler = D.doppler;
	bAirAbsorption = D.air_absorption;
	bLoudnessComp = D.loudness_comp;
	bProximity = D.proximity;
	bOcclusion = D.occlusion;
	bEarlyReflections = D.early_reflections;
	bReflections = D.reverb;
	bReflectionDistance = D.reverb_distance;
	bPathing = D.pathing;
}

#if WITH_EDITOR
// Details-panel edits take effect live in PIE. Without this, dragging Gain during play changes
// the property and nothing else, which reads as "the slider is broken".
void UBwaSourceComponent::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);
	if (Exists()) ApplySettings();
}
#endif

// ---- UBwaEmitterComponent -----------------------------------------------------------------------

uint32 UBwaEmitterComponent::CreateSource(bwa_engine* InEng) { return bwa_source_create(InEng); }

void UBwaEmitterComponent::ResetPlaybackState() { bWasPlaying = false; bEndFired = false; Pending = 0; }

void UBwaEmitterComponent::WriteDesc(bwa_source_desc& D) const { Super::WriteDesc(D); D.pitch = Pitch; }
void UBwaEmitterComponent::ReadDesc(const bwa_source_desc& D) { Super::ReadDesc(D); Pitch = D.pitch; }

void UBwaEmitterComponent::OnSourceReady()
{
	if (!bAutoPlay) return;
	const bool bWasPaused = bPaused;    // paused before the voice existed: start paused
	Play();
	if (bWasPaused) SetPaused(true);
}

void UBwaEmitterComponent::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	bWasPlaying = false;
	bEndFired = false;
	Super::EndPlay(EndPlayReason);
}

void UBwaEmitterComponent::FrameSync()
{
	if (!Exists()) return;
	SyncTransform();
	// While an async load is in flight the source is bound and silent, which looks exactly like a
	// decode that FAILED. Poll until it resolves one way or the other.
	if (Pending != 0)
	{
		FString Error;
		if (Owner->IsSoundReady(Pending, Error))
		{
			// This probe is a pump point: it adopted the decode and released the held play into
			// the engine, so this is the moment the play BINDS.
			Pending = 0;
			bEndFired = false;
		}
		else if (!Error.IsEmpty())
		{
			UE_LOG(LogBwAudio, Warning, TEXT("[bw_audio] async load failed on %s, the source stays silent: %s"), *GetNameSafe(GetOwner()), *Error);
			Pending = 0;
		}
	}
}

void UBwaEmitterComponent::NotifyEnded()
{
	// The halt fallback runs a hair earlier in the frame than the event describing the same end
	// can be drained, so ONE end can reach both feeds. Whichever reports first wins; this latch
	// eats the straggler.
	if (bEndFired) { bEndFired = false; return; }
	bWasPlaying = false;
	OnFinished.Broadcast();
}

void UBwaEmitterComponent::NotifyLooped()
{
	// No latch: a wrap is not an end, and the voice is still playing.
	OnLoop.Broadcast();
}

void UBwaEmitterComponent::PostCommit()
{
	if (!Exists()) return;
	// The explicit-halt fallback. Reading AFTER the drain keeps a natural end from being reported
	// twice: NotifyEnded has already cleared bWasPlaying by the time this runs.
	const bool bNow = bwa_source_is_playing(Eng(), Src);
	if (bNow) bWasPlaying = true;
	else if (bWasPlaying) { bWasPlaying = false; bEndFired = true; OnFinished.Broadcast(); }
}

// The clip handle for a play: async when opted in. bOutHeld is true when the handle is not
// playable YET, which is fine for the play calls (the engine holds them) and refused by Queue
// and PlayOneShot.
uint32 UBwaEmitterComponent::Resolve(const FString& ClipOverride, bool& bOutHeld)
{
	bOutHeld = false;
	UBwaSubsystem* Sub = UBwaSubsystem::Get(this);
	ABwaEngine* Engine = Sub ? Sub->GetReadyEngine() : nullptr;
	if (!Engine) return 0;
	const FString& C = ClipOverride.IsEmpty() ? Clip : ClipOverride;
	const uint32 Flags = bStreaming ? (uint32)BWA_LOAD_STREAM : 0u;
	if (!bLoadAsync) return Engine->Acquire(C, Flags);
	const uint32 Snd = Engine->AcquireAsync(C, Flags);
	FString Unused;
	if (Snd != 0) bOutHeld = !Engine->IsSoundReady(Snd, Unused);
	return Snd;
}

void UBwaEmitterComponent::AfterPlay(uint32 Snd, bool bHeld)
{
	bPaused = false;                    // a play restarts un-paused
	if (!bHeld) bEndFired = false;      // only a play that BINDS voids the previous end's suppression
	Pending = bHeld ? Snd : 0;          // a READY play supersedes a still-pending earlier one
}

void UBwaEmitterComponent::Play(const FString& ClipOverride)
{
	if (!Exists()) { DeferToEngineStart([this, ClipOverride]() { Play(ClipOverride); }, true); return; }
	ReplaceAutoPlay();
	bool bHeld = false;
	const uint32 Snd = Resolve(ClipOverride, bHeld);
	if (Snd == 0) return;
	bwa_source_play(Eng(), Src, Snd, bLoop);
	AfterPlay(Snd, bHeld);
}

void UBwaEmitterComponent::PlayAt(int64 StartSample, const FString& ClipOverride)
{
	if (!NonNegative(this, TEXT("PlayAt"), TEXT("StartSample"), (double)StartSample)) return;
	if (!Exists()) { DeferToEngineStart([this, StartSample, ClipOverride]() { PlayAt(StartSample, ClipOverride); }, true); return; }
	ReplaceAutoPlay();
	bool bHeld = false;
	const uint32 Snd = Resolve(ClipOverride, bHeld);
	if (Snd == 0) return;
	bwa_source_play_at(Eng(), Src, Snd, bLoop, (uint64)StartSample);
	AfterPlay(Snd, bHeld);
}

bool UBwaEmitterComponent::PlayAtHostTime(int64 SwapHostTimeNs, const FString& ClipOverride)
{
	int64 Start = 0;
	if (!Exists() || !Owner->TryDspTimeFramesForHostTime(SwapHostTimeNs, Start)) return false;
	PlayAt(Start, ClipOverride);
	return true;
}

void UBwaEmitterComponent::PlayLoop(int64 LoopBegFrames, int64 LoopEndFrames, const FString& ClipOverride)
{
	if (!NonNegative(this, TEXT("PlayLoop"), TEXT("LoopBegFrames"), (double)LoopBegFrames) ||
	    !NonNegative(this, TEXT("PlayLoop"), TEXT("LoopEndFrames"), (double)LoopEndFrames)) return;
	if (!Exists()) { DeferToEngineStart([this, LoopBegFrames, LoopEndFrames, ClipOverride]() { PlayLoop(LoopBegFrames, LoopEndFrames, ClipOverride); }, true); return; }
	ReplaceAutoPlay();
	bool bHeld = false;
	const uint32 Snd = Resolve(ClipOverride, bHeld);
	if (Snd == 0) return;
	bwa_source_play_loop(Eng(), Src, Snd, (uint64)LoopBegFrames, (uint64)LoopEndFrames);
	AfterPlay(Snd, bHeld);
}

void UBwaEmitterComponent::StopAt(int64 StopSample)
{
	if (!NonNegative(this, TEXT("StopAt"), TEXT("StopSample"), (double)StopSample)) return;
	if (Exists()) bwa_source_stop_at(Eng(), Src, (uint64)StopSample);
}

void UBwaEmitterComponent::Stop()
{
	Super::Stop();
	Pending = 0;                        // the engine cancels a held play on stop: stop watching it
}

void UBwaEmitterComponent::Queue(const FString& ClipOverride, bool bLoopTerminal)
{
	if (!Exists()) return;
	bool bHeld = false;
	const uint32 Snd = Resolve(ClipOverride, bHeld);
	if (Snd == 0) return;
	if (bHeld)
	{
		UE_LOG(LogBwAudio, Warning, TEXT("[bw_audio] Queue on %s skipped: '%s' is still decoding, and a queue entry cannot be held. "
			"Wait for the load or turn Load Async off."), *GetNameSafe(GetOwner()), ClipOverride.IsEmpty() ? *Clip : *ClipOverride);
		return;
	}
	bwa_source_queue(Eng(), Src, Snd, bLoopTerminal);
}

void UBwaEmitterComponent::ClearQueue() { if (Exists()) bwa_source_clear_queue(Eng(), Src); }

void UBwaEmitterComponent::SeekFrames(int64 Frame)
{
	if (!NonNegative(this, TEXT("SeekFrames"), TEXT("Frame"), (double)Frame)) return;
	if (Exists()) bwa_source_seek(Eng(), Src, (uint64)Frame);
}

void UBwaEmitterComponent::SeekSeconds(double Seconds)
{
	if (!NonNegative(this, TEXT("SeekSeconds"), TEXT("Seconds"), Seconds) || !Exists()) return;
	SeekFrames((int64)(Seconds * Owner->GetEngineSampleRate()));
}

void UBwaEmitterComponent::SetRegionFrames(int64 StartFrame, int64 EndFrame)
{
	if (!NonNegative(this, TEXT("SetRegionFrames"), TEXT("StartFrame"), (double)StartFrame) ||
	    !NonNegative(this, TEXT("SetRegionFrames"), TEXT("EndFrame"), (double)EndFrame)) return;
	if (Exists()) bwa_source_set_region(Eng(), Src, (uint64)StartFrame, (uint64)EndFrame);
}

void UBwaEmitterComponent::SetRegionSeconds(double StartSeconds, double EndSeconds)
{
	if (!NonNegative(this, TEXT("SetRegionSeconds"), TEXT("StartSeconds"), StartSeconds) ||
	    !NonNegative(this, TEXT("SetRegionSeconds"), TEXT("EndSeconds"), EndSeconds) || !Exists()) return;
	const double Rate = Owner->GetEngineSampleRate();
	SetRegionFrames((int64)(StartSeconds * Rate), (int64)(EndSeconds * Rate));
}

void UBwaEmitterComponent::SetPitch(float Rate)
{
	Pitch = Rate;
	if (Exists()) bwa_source_set_pitch(Eng(), Src, Rate);
}

bool UBwaEmitterComponent::PlayOneShot(const FString& ClipOverride)
{
	// A one-shot owns no voice of this source's, so it needs only the running engine.
	UBwaSubsystem* Sub = UBwaSubsystem::Get(this);
	ABwaEngine* Engine = Sub ? Sub->GetReadyEngine() : nullptr;
	if (!Engine) return false;
	bool bHeld = false;
	const uint32 Snd = Resolve(ClipOverride, bHeld);
	if (Snd == 0) return false;
	if (bHeld)
	{
		UE_LOG(LogBwAudio, Warning, TEXT("[bw_audio] PlayOneShot on %s skipped: '%s' is still decoding, and a one-shot cannot be held. "
			"Wait for the load or turn Load Async off."), *GetNameSafe(GetOwner()), ClipOverride.IsEmpty() ? *Clip : *ClipOverride);
		return false;
	}
	const FVector P = Sub->GetRoomFrame().Pos(GetComponentLocation());
	return bwa_play_oneshot(Engine->GetHandle(), Snd, (float)P.X, (float)P.Y, (float)P.Z, Gain);
}

// ---- UBwaPushEmitterComponent -------------------------------------------------------------------

uint32 UBwaPushEmitterComponent::CreateSource(bwa_engine* InEng) { return bwa_source_create_push(InEng); }

int32 UBwaPushEmitterComponent::Push(const TArray<float>& Pcm) { return PushFrames(Pcm.GetData(), Pcm.Num()); }

int32 UBwaPushEmitterComponent::PushFrames(const float* Pcm, int32 Count)
{
	// Game thread only, like every bwa_* call. Generate on a worker if you must, hand the buffer
	// over, and push it from here.
	if (!Exists() || !Pcm || Count <= 0) return 0;
	check(IsInGameThread());
	return (int32)bwa_source_push(Eng(), Src, Pcm, (uint32)Count);
}

int32 UBwaPushEmitterComponent::GetPushSpace() const { return Exists() ? (int32)bwa_source_push_space(Eng(), Src) : 0; }

void UBwaPushEmitterComponent::PushEnd() { if (Exists()) bwa_source_push_end(Eng(), Src); }

void UBwaPushEmitterComponent::NotifyEnded()
{
	if (bEndFired) { bEndFired = false; return; }
	bWasPlaying = false;
	OnFinished.Broadcast();
}

void UBwaPushEmitterComponent::PostCommit()
{
	if (!Exists()) return;
	const bool bNow = bwa_source_is_playing(Eng(), Src);
	if (bNow) bWasPlaying = true;
	else if (bWasPlaying) { bWasPlaying = false; bEndFired = true; OnFinished.Broadcast(); }
}
