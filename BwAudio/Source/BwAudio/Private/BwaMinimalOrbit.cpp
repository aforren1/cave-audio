#include "BwaMinimalOrbit.h"
#include "BwaEngine.h"
#include "BwaSource.h"
#include "Engine/World.h"

ABwaMinimalOrbit::ABwaMinimalOrbit()
{
	PrimaryActorTick.bCanEverTick = true;
	RootComponent = CreateDefaultSubobject<USceneComponent>(TEXT("Root"));
	Head = CreateDefaultSubobject<USceneComponent>(TEXT("Head"));
	Head->SetupAttachment(RootComponent);
	Head->SetUsingAbsoluteLocation(true);
	Head->SetUsingAbsoluteRotation(true);
	Emitter = CreateDefaultSubobject<UBwaPushEmitterComponent>(TEXT("Emitter"));
	Emitter->SetupAttachment(RootComponent);
	Emitter->SetUsingAbsoluteLocation(true);
	Emitter->Gain = 0.8f;
}

TArray<float> ABwaMinimalOrbit::ClickPeriod(int32 SampleRate)
{
	const int32 PeriodFrames = FMath::RoundToInt32(0.25 * SampleRate);
	const int32 BurstFrames = FMath::RoundToInt32(0.002 * SampleRate);
	const double ClickPeak = 0.251189;                  // -12 dBFS
	TArray<double> Burst;
	Burst.SetNumZeroed(BurstFrames);
	uint32 State = 12345u;
	double Peak = 0.0;
	for (int32 i = 0; i < BurstFrames; ++i)
	{
		State = State * 1664525u + 1013904223u;
		const double U = (double)((State >> 8) & 0xFFFFFFu) / 8388608.0 - 1.0;      // [-1, 1)
		const double W = 0.5 - 0.5 * FMath::Cos(6.283185307179586 * i / (BurstFrames - 1));
		Burst[i] = W * U;
		Peak = FMath::Max(Peak, FMath::Abs(Burst[i]));
	}
	const double Scale = Peak > 0.0 ? ClickPeak / Peak : 0.0;                     // exactly -12 dBFS at the crest
	TArray<float> Out;
	Out.SetNumZeroed(PeriodFrames);
	for (int32 i = 0; i < BurstFrames && i < PeriodFrames; ++i) Out[i] = (float)(Burst[i] * Scale);
	return Out;
}

FVector ABwaMinimalOrbit::RoomPositionAt(double T) const
{
	const double A = 6.283185307179586 * T / FMath::Max((double)LapSeconds, 0.001);
	return FVector(RadiusMeters * FMath::Sin(A), EarHeightMeters, RadiusMeters * FMath::Cos(A));
}

void ABwaMinimalOrbit::BeginPlay()
{
	// Before Super: the components begin play inside it, and the emitter wants a running engine.
	UWorld* World = GetWorld();
	if (bSpawnEngineIfMissing && World && !ABwaEngine::GetBwaEngine(this))
	{
		ABwaEngine* Engine = World->SpawnActorDeferred<ABwaEngine>(ABwaEngine::StaticClass(), FTransform::Identity);
		if (Engine)
		{
			// Its own settings, not the project's: the demo is the same click on headphones in
			// every project, a rig project included.
			Engine->bOverrideProjectSettings = true;
			Engine->Machine.Profile = EBwaProfile::Binaural;
			Engine->Machine.Sink = SpawnedEngineSink;
			Engine->Machine.LayoutFile.Reset();
			Engine->SetListenerComponent(Head);
			Engine->FinishSpawning(FTransform::Identity);
		}
	}
	Super::BeginPlay();
}

void ABwaMinimalOrbit::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);
	const ABwaEngine* Engine = ABwaEngine::GetBwaEngine(this);
	if (!Engine || !Engine->IsReady() || bDone) return;
	if (Period.Num() == 0) Period = ClickPeriod(Engine->GetEngineSampleRate());

	// Room coordinates, placed through the seam, so the orbit means the same thing under any
	// Room Origin.
	const FBwaRoomFrame Frame = ABwaEngine::GetRoomFrameFor(this);
	Head->SetWorldLocationAndRotation(Frame.FromRoom(FVector(0.0, EarHeightMeters, 0.0)), Frame.RotFromRoom(FQuat::Identity));
	Emitter->SetWorldLocation(Frame.FromRoom(RoomPositionAt(OrbitTime)));

	// The ring holds 65536 frames and a period is 12000, so a whole one always fits, and pushing
	// whole periods keeps the click grid aligned however the frame rate jitters.
	while (Emitter->GetPushSpace() >= Period.Num())
	{
		const int32 Accepted = Emitter->PushFrames(Period.GetData(), Period.Num());
		FramesPushed += Accepted;
		if (Accepted < Period.Num()) break;
	}

	OrbitTime += DeltaSeconds;
	if (bOneLap && OrbitTime >= LapSeconds)
	{
		Emitter->PushEnd();             // the voice ends once the ring drains; one-way
		bDone = true;
		UE_LOG(LogBwAudio, Log, TEXT("[bw_audio] minimal orbit: lap finished, xruns=%lld"), Engine->GetHealth().Xruns);
	}
}
