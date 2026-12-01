#include "BwaViews.h"
#include "BwaStatics.h"
#include "Components/ArrowComponent.h"
#include "Dom/JsonObject.h"
#include "DrawDebugHelpers.h"
#include "Engine/World.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"

// ---- ABwaRoomOrigin -----------------------------------------------------------------------------

ABwaRoomOrigin::ABwaRoomOrigin()
{
	PrimaryActorTick.bCanEverTick = false;
	RootComponent = CreateDefaultSubobject<USceneComponent>(TEXT("Root"));
#if WITH_EDITORONLY_DATA
	// The arrow is the room's front: Unreal forward (+X) is room +z.
	if (UArrowComponent* Arrow = CreateEditorOnlyDefaultSubobject<UArrowComponent>(TEXT("RoomFront")))
	{
		Arrow->SetupAttachment(RootComponent);
		Arrow->ArrowColor = FColor(64, 128, 255);
		Arrow->ArrowSize = 1.5f;
		Arrow->bIsScreenSizeScaled = false;
	}
#endif
}

// ---- UBwaRoomConstraintsComponent ---------------------------------------------------------------

namespace
{
	// min and max are three numbers straight from the JSON. A malformed box is skipped.
	bool ReadBox(const TSharedPtr<FJsonObject>& Obj, FBwaConstraintBox& Out)
	{
		const TArray<TSharedPtr<FJsonValue>>* Min = nullptr;
		const TArray<TSharedPtr<FJsonValue>>* Max = nullptr;
		if (!Obj.IsValid() || !Obj->TryGetArrayField(TEXT("min"), Min) || !Obj->TryGetArrayField(TEXT("max"), Max)) return false;
		if (!Min || !Max || Min->Num() < 3 || Max->Num() < 3) return false;
		Out.Min = FVector((*Min)[0]->AsNumber(), (*Min)[1]->AsNumber(), (*Min)[2]->AsNumber());
		Out.Max = FVector((*Max)[0]->AsNumber(), (*Max)[1]->AsNumber(), (*Max)[2]->AsNumber());
		Obj->TryGetStringField(TEXT("label"), Out.Label);
		return true;
	}

	void ReadBoxes(const TSharedPtr<FJsonObject>& Root, const TCHAR* Field, TArray<FBwaConstraintBox>& Out)
	{
		const TArray<TSharedPtr<FJsonValue>>* Arr = nullptr;
		if (!Root->TryGetArrayField(Field, Arr) || !Arr) return;
		for (const TSharedPtr<FJsonValue>& V : *Arr)
		{
			const TSharedPtr<FJsonObject>* O = nullptr;
			FBwaConstraintBox B;
			if (V.IsValid() && V->TryGetObject(O) && O && ReadBox(*O, B)) Out.Add(B);
		}
	}

	// A room-space box by its 12 edges, each corner through the seam. Line topology has no
	// winding, so this is correct for any registration.
	void DrawRoomBox(const UWorld* World, const FBwaRoomFrame& Frame, const FBwaConstraintBox& B, const FColor& Color, float Thickness)
	{
#if ENABLE_DRAW_DEBUG
		const FVector& A = B.Min; const FVector& Z = B.Max;
		const FVector C[8] = { {A.X, A.Y, A.Z}, {Z.X, A.Y, A.Z}, {Z.X, A.Y, Z.Z}, {A.X, A.Y, Z.Z},
		                       {A.X, Z.Y, A.Z}, {Z.X, Z.Y, A.Z}, {Z.X, Z.Y, Z.Z}, {A.X, Z.Y, Z.Z} };
		static const int32 Edges[24] = { 0,1, 1,2, 2,3, 3,0, 4,5, 5,6, 6,7, 7,4, 0,4, 1,5, 2,6, 3,7 };
		for (int32 i = 0; i < 24; i += 2) DrawDebugLine(World, Frame.FromRoom(C[Edges[i]]), Frame.FromRoom(C[Edges[i + 1]]), Color, false, -1.f, 0, Thickness);
#endif
	}
}

UBwaRoomConstraintsComponent::UBwaRoomConstraintsComponent()
{
	PrimaryComponentTick.bCanEverTick = true;
	bTickInEditor = true;
}

void UBwaRoomConstraintsComponent::Reload()
{
	bLoaded = false;
	Load();
}

void UBwaRoomConstraintsComponent::Load()
{
	if (bLoaded && LoadedFrom == ConstraintsFile) return;
	bLoaded = true;
	LoadedFrom = ConstraintsFile;
	LoadError.Reset();
	bHasBounds = false;
	Nogo.Reset();
	Obstacles.Reset();
	if (ConstraintsFile.IsEmpty()) { LoadError = TEXT("no file set"); return; }
	const FString Path = UBwaStatics::ResolveAssetPath(ConstraintsFile);
	FString Text;
	if (!FFileHelper::LoadFileToString(Text, *Path)) { LoadError = TEXT("not found: ") + Path; return; }
	TSharedPtr<FJsonObject> Root;
	if (!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Root) || !Root.IsValid())
	{
		LoadError = TEXT("could not parse ") + ConstraintsFile;
		return;
	}
	const TSharedPtr<FJsonObject>* B = nullptr;
	if (Root->TryGetObjectField(TEXT("bounds"), B) && B) bHasBounds = ReadBox(*B, Bounds);
	ReadBoxes(Root, TEXT("nogo"), Nogo);
	ReadBoxes(Root, TEXT("obstacles"), Obstacles);
}

FString UBwaRoomConstraintsComponent::GetSummary() const
{
	if (!LoadError.IsEmpty()) return LoadError;
	return FString::Printf(TEXT("bounds %s, %d keep-out, %d obstacle(s)"), bHasBounds ? TEXT("yes") : TEXT("no"), Nogo.Num(), Obstacles.Num());
}

void UBwaRoomConstraintsComponent::TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction)
{
	Super::TickComponent(DeltaTime, TickType, ThisTickFunction);
	const UWorld* World = GetWorld();
	if (!World || (World->IsGameWorld() && !bDrawInGame)) return;
	Load();
	if (!LoadError.IsEmpty()) return;
	const FBwaRoomFrame Frame = ABwaEngine::GetRoomFrameFor(this);
	// The colors of the native tools: green truss, red keep-out, orange obstacles.
	if (bShowBounds && bHasBounds) DrawRoomBox(World, Frame, Bounds, FColor(90, 200, 120), 1.5f);
	if (bShowNogo) for (const FBwaConstraintBox& Bx : Nogo) DrawRoomBox(World, Frame, Bx, FColor(235, 90, 90), 1.5f);
	if (bShowObstacles) for (const FBwaConstraintBox& Bx : Obstacles) DrawRoomBox(World, Frame, Bx, FColor(245, 165, 70), 3.f);
}

// ---- UBwaSpeakerViewComponent -------------------------------------------------------------------

UBwaSpeakerViewComponent::UBwaSpeakerViewComponent()
{
	PrimaryComponentTick.bCanEverTick = true;
	PrimaryComponentTick.TickGroup = TG_PostUpdateWork;
}

void UBwaSpeakerViewComponent::TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction)
{
	Super::TickComponent(DeltaTime, TickType, ThisTickFunction);
	const UBwaSubsystem* Sub = UBwaSubsystem::Get(this);
	ABwaEngine* Engine = Sub ? Sub->GetEngine() : nullptr;
	// Until the bring-up has decided, a not-ready engine is still coming up, and the layout file
	// is not what it will pan over.
	if (!Engine || !Engine->IsDecided()) { Shown.Reset(); return; }
	const TArray<FVector> Xyz = Engine->GetSpeakerPositionsRoom();
	const TArray<float> Peaks = Engine->GetBusLevels();     // empty without a native engine: the markers idle
	if (Shown.Num() != Xyz.Num()) Shown.Init(0.f, Xyz.Num());
	const float Decay = ReleasePerSecond * DeltaTime;
	for (int32 i = 0; i < Xyz.Num(); ++i)
	{
		const float Peak = Peaks.IsValidIndex(i) ? FMath::Clamp(Peaks[i], 0.f, 1.f) : 0.f;
		Shown[i] = FMath::Max(Peak, Shown[i] - Decay);      // instant attack, linear release
#if ENABLE_DRAW_DEBUG
		const float Grow = bScaleWithLevel ? FMath::Lerp(1.f, MaxScale, Shown[i]) : 1.f;
		const FLinearColor Col = FMath::Lerp(Idle, Hot, Shown[i]);
		DrawDebugSphere(GetWorld(), Sub->GetRoomFrame().FromRoom(Xyz[i]), Radius * Grow * FBwaRoomFrame::CmPerMeter, 10, Col.ToFColor(true), false, -1.f, 0, 1.f + 2.f * Shown[i]);
#endif
	}
}
