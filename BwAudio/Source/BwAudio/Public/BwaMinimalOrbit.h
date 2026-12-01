// BwaMinimalOrbit.h - the minimal example, the same demo every binding of this engine ships
// (https://github.com/aforren1/cave-audio/blob/4a388da49198/docs/integration.md, "The minimal example"; examples/minimal.c is the reference copy). A click
// orbits the listener's head at ear height, 2 m out, one lap in 6 s, in the binaural profile.
// With headphones on it travels: in front, past the LEFT ear, behind, past the right ear.
//
// Drop the actor into an empty level and press Play. With no ABwaEngine in the level it spawns
// one (Binaural, no layout file) and makes itself the listener, so the demo needs nothing else.
// It synthesizes its own stimulus and feeds it to a push emitter, so it needs no audio file.
//
// The orbit is written in ROOM coordinates and placed through FBwaRoomFrame::FromRoom. A
// trajectory written in Unreal coordinates would mirror, and a mirrored orbit still sounds like
// an orbit. There is no commit call here, and there should not be one: ABwaEngine commits.
#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "BwaTypes.h"
#include "BwaMinimalOrbit.generated.h"

class UBwaPushEmitterComponent;
class USceneComponent;

UCLASS(BlueprintType, meta = (DisplayName = "BwAudio Minimal Orbit"))
class BWAUDIO_API ABwaMinimalOrbit : public AActor
{
	GENERATED_BODY()

public:
	ABwaMinimalOrbit();

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio")
	float RadiusMeters = 2.f;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio")
	float EarHeightMeters = 1.5f;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio")
	float LapSeconds = 6.f;
	/** Stop feeding after one lap. The voice ends once its ring drains. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio")
	bool bOneLap = true;
	/** With no BwAudio Engine in the level, spawn one for the demo and be its listener. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio")
	bool bSpawnEngineIfMissing = true;
	/** The output policy of the engine the demo spawns. Auto opens the default stereo output. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio")
	EBwaSink SpawnedEngineSink = EBwaSink::Auto;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "BwAudio")
	TObjectPtr<UBwaPushEmitterComponent> Emitter;
	/** The demo's head: room (0, EarHeight, 0), facing room +z. */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "BwAudio")
	TObjectPtr<USceneComponent> Head;

	/** One 250 ms period: a 2 ms Hann-windowed noise burst at -12 dBFS peak, then silence. The
	 *  noise is a written-out 32-bit LCG, not a library generator, so every binding synthesizes
	 *  the same samples. */
	static TArray<float> ClickPeriod(int32 SampleRate);

	/** Where the source is at orbit time T, in room meters: it starts in front (+z) and moves
	 *  toward +x, the listener's left. */
	FVector RoomPositionAt(double T) const;

	bool IsDone() const { return bDone; }
	double GetOrbitTime() const { return OrbitTime; }
	int64 GetFramesPushed() const { return FramesPushed; }

	virtual void BeginPlay() override;
	virtual void Tick(float DeltaSeconds) override;

private:
	TArray<float> Period;
	double OrbitTime = 0.0;
	int64 FramesPushed = 0;
	bool bDone = false;
};
