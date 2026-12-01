// BwaViews.h - what you place to SEE the room: the Room Origin marker, the surveyed room
// (constraints.json), and a live speaker-activity view. None of it writes audio state. Deleting
// any of it changes nothing you can hear.
//
// Everything is drawn in room meters through the inverse of the coordinate seam
// (FBwaRoomFrame::FromRoom), so a wrong Room Origin puts the CAVE visibly in the wrong place,
// which is where you want to find out. The drawing is Unreal debug lines: they show in editor
// viewports, in PIE and in Development builds, and do not exist in a Shipping build.
#pragma once

#include "CoreMinimal.h"
#include "Components/ActorComponent.h"
#include "GameFramework/Actor.h"
#include "BwaEngine.h"
#include "BwaViews.generated.h"

/** An actor to put at the room-frame origin: the CAVE floor center, on the floor, with its
 *  forward (the red X arrow) along the layout's +z. Assign it to ABwaEngine::RoomOrigin. Any
 *  actor works as an origin; this one only adds an arrow you can see and grab. In an nDisplay
 *  level, attach it to the nDisplay root actor so the room travels with the stage. */
UCLASS(BlueprintType, HideCategories = (Rendering, Replication, Collision, Input, HLOD, Physics, Networking, Cooking))
class BWAUDIO_API ABwaRoomOrigin : public AActor
{
	GENERATED_BODY()

public:
	ABwaRoomOrigin();
};

USTRUCT()
struct FBwaConstraintBox
{
	GENERATED_BODY()
	FVector Min = FVector::ZeroVector;     // room meters
	FVector Max = FVector::ZeroVector;
	FString Label;
};

/** Draws the PHYSICAL room: the speaker truss you must stay inside (green), the keep-out volumes
 *  such as the screen cube (red), and the obstacles such as projectors (orange). It reads the
 *  SAME constraints.json the C++ tools do (bwa_layout_tool, bwa_playground), so the room has one
 *  source of truth. It needs no engine: it parses the JSON itself. */
UCLASS(ClassGroup = (BwAudio), meta = (BlueprintSpawnableComponent, DisplayName = "BwAudio Room Constraints"))
class BWAUDIO_API UBwaRoomConstraintsComponent : public UActorComponent
{
	GENERATED_BODY()

public:
	UBwaRoomConstraintsComponent();

	/** Relative to the BwAudio content folder. Room meters, floor-based origin. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio", meta = (BwaFile = "json"))
	FString ConstraintsFile = TEXT("constraints.json");
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio")
	bool bShowBounds = true;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio")
	bool bShowNogo = true;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio")
	bool bShowObstacles = true;
	/** Also draw in a running game (the Unity binding's RoomView), not only in editor viewports. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio")
	bool bDrawInGame = false;

	/** Parse the file (cached until the path changes). */
	UFUNCTION(BlueprintCallable, CallInEditor, Category = "BwAudio")
	void Reload();
	/** Why nothing is drawn. Empty when the file loaded. */
	UFUNCTION(BlueprintPure, Category = "BwAudio")
	FString GetLoadError() const { return LoadError; }
	/** "bounds yes, 2 keep-out, 3 obstacles": what the file actually loaded. */
	UFUNCTION(BlueprintPure, Category = "BwAudio")
	FString GetSummary() const;

	bool HasBounds() const { return bHasBounds; }
	const FBwaConstraintBox& GetBounds() const { return Bounds; }
	const TArray<FBwaConstraintBox>& GetNogo() const { return Nogo; }
	const TArray<FBwaConstraintBox>& GetObstacles() const { return Obstacles; }

	virtual void TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction) override;

private:
	void Load();
	FString LoadedFrom;
	FString LoadError;
	bool bLoaded = false;
	bool bHasBounds = false;
	FBwaConstraintBox Bounds;
	TArray<FBwaConstraintBox> Nogo;
	TArray<FBwaConstraintBox> Obstacles;
};

/** A LIVE view of speaker activity while the game runs: one marker per channel at the speaker's
 *  position, brightening and growing with that channel's output. Instant attack and a slow
 *  release, because the engine reports a per-block peak that strobes too fast to read raw. The
 *  levels are the SPEAKER BUS's: in Binaural, point sources and beds bypass the bus, so the
 *  markers stay dark under a dry source you can hear. On a node without audio the markers stand
 *  where the layout file puts them, unlit. */
UCLASS(ClassGroup = (BwAudio), meta = (BlueprintSpawnableComponent, DisplayName = "BwAudio Speaker View"))
class BWAUDIO_API UBwaSpeakerViewComponent : public UActorComponent
{
	GENERATED_BODY()

public:
	UBwaSpeakerViewComponent();

	/** Marker radius in meters. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio", meta = (ClampMin = "0.01", ClampMax = "0.5"))
	float Radius = 0.08f;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio")
	bool bScaleWithLevel = true;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio", meta = (ClampMin = "1", ClampMax = "3"))
	float MaxScale = 1.8f;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio")
	FLinearColor Idle = FLinearColor(0.10f, 0.22f, 0.35f);
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio")
	FLinearColor Hot = FLinearColor(1.00f, 0.60f, 0.15f);
	/** Peak-hold decay, in level units per second. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio", meta = (ClampMin = "0.5", ClampMax = "20"))
	float ReleasePerSecond = 3.f;

	/** How many markers the last frame drew: the channel count, or the layout file's. */
	UFUNCTION(BlueprintPure, Category = "BwAudio")
	int32 GetMarkerCount() const { return Shown.Num(); }
	/** The held level of one marker, 0..1. */
	UFUNCTION(BlueprintPure, Category = "BwAudio")
	float GetShownLevel(int32 Channel) const { return Shown.IsValidIndex(Channel) ? Shown[Channel] : 0.f; }

	virtual void TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction) override;

private:
	TArray<float> Shown;
};
