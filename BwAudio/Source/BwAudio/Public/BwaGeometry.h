// BwaGeometry.h - the acoustic scene authored in the level: materials as data assets, and two
// components that mark an actor's static mesh as occluding and reflecting geometry.
//
// Keep acoustic meshes SIMPLE (tens to hundreds of triangles): the engine ray-traces them. By
// default a component takes the mesh's LAST LOD, the coarsest one. In a packaged build the mesh
// needs "Allow CPU Access" ticked, because Unreal otherwise frees the CPU copy of the vertex and
// index buffers after upload. A mesh that cannot be read is skipped with a warning. The editor
// never frees them, so nothing shows there: the Details panel, the map check and Check Project
// say it before a build is made (FBwaCpuAccess, in the editor module).
#pragma once

#include "CoreMinimal.h"
#include "Components/ActorComponent.h"
#include "Engine/DataAsset.h"
#include "BwaEngine.h"
#include "BwaGeometry.generated.h"

class UStaticMesh;
class UStaticMeshComponent;

UENUM(BlueprintType)
enum class EBwaMaterialSource : uint8
{
	Preset,
	Custom,
};

/** An acoustic material: one of the engine's presets, or custom 3-band coefficients. */
UCLASS(BlueprintType)
class BWAUDIO_API UBwaMaterial : public UDataAsset
{
	GENERATED_BODY()

public:
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Material")
	EBwaMaterialSource Source = EBwaMaterialSource::Preset;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Material", meta = (EditCondition = "Source == EBwaMaterialSource::Preset", EditConditionHides))
	EBwaMaterialPreset Preset = EBwaMaterialPreset::Concrete;

	/** Fraction absorbed on reflection, per band: X = low, Y = mid, Z = high. 0..1. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Material", meta = (EditCondition = "Source == EBwaMaterialSource::Custom", EditConditionHides, ClampMin = "0", ClampMax = "1"))
	FVector Absorption = FVector(0.1, 0.1, 0.1);

	/** Diffuse against specular reflection (surface roughness). 0..1. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Material", meta = (EditCondition = "Source == EBwaMaterialSource::Custom", EditConditionHides, ClampMin = "0", ClampMax = "1"))
	float Scattering = 0.5f;

	/** Fraction passing THROUGH the surface, per band: what makes a wall muffle, not just quieten. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Material", meta = (EditCondition = "Source == EBwaMaterialSource::Custom", EditConditionHides, ClampMin = "0", ClampMax = "1"))
	FVector Transmission = FVector(0.05, 0.05, 0.05);

	/** Mint this material into the engine. Go through ABwaEngine::ResolveMaterial, which caches:
	 *  the engine's material table has 64 slots. */
	uint32 Mint(bwa_engine* Engine) const;
};

/** Reads triangles out of a static mesh, and bakes them into room space. */
struct BWAUDIO_API FBwaMeshData
{
	TArray<FVector> Vertices;      // mesh-local, Unreal units
	TArray<int32> Indices;         // triangle list, Unreal winding

	/** False when the mesh has no readable CPU data. Lod < 0 = the last (coarsest) LOD. */
	bool Read(const UStaticMesh* Mesh, int32 Lod);

	/** Append this mesh to a room-space triangle soup, through LocalToWorld and the registration.
	 *  The index order is kept or swapped so the engine's counter-clockwise front normal is the
	 *  mesh's Unreal front normal (FBwaRoomFrame::ReversesWinding). */
	void AppendToRoom(const FTransform& LocalToWorld, const FBwaRoomFrame& Frame, uint32 Material,
	                  TArray<float>& Verts, TArray<int32>& Tris, TArray<bwa_material>& TriMaterial) const;

	/** For a dynamic mesh: the vertices in the mover's own room-handed local frame, with its scale
	 *  baked in and nothing else. The pose is pushed live. */
	void ToRoomLocal(const FVector& Scale, TArray<float>& Verts, TArray<int32>& Tris) const;
};

/** Shared by the two geometry components: which mesh, which material. */
UCLASS(Abstract, ClassGroup = (BwAudio))
class BWAUDIO_API UBwaGeometryComponentBase : public UActorComponent
{
	GENERATED_BODY()

public:
	/** Material for every triangle. None = the engine's default material. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio")
	TObjectPtr<UBwaMaterial> Material;

	/** A low-poly acoustic mesh. Empty: the mesh of the owner's first static mesh component. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio")
	TObjectPtr<UStaticMesh> MeshOverride;

	/** Which LOD to read. -1 = the last one, the coarsest. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio", meta = (ClampMin = "-1"))
	int32 Lod = -1;

	/** The component whose transform places the mesh: the owner's first static mesh component, or
	 *  its root when it has none. */
	USceneComponent* ResolveTransformSource() const;
	UStaticMesh* ResolveMesh() const;
	FTransform ResolveTransform() const;

#if WITH_EDITOR
	/** What the editor's map check runs for each of these components. The BwAudioEditor module
	 *  sets it: the check offers a fix that edits an asset, and that is editor code. */
	static TFunction<void(const UBwaGeometryComponentBase*)> MapCheckHook;
	virtual void CheckForErrors() override;
#endif
};

/** STATIC acoustic geometry. The engine bakes every registered one into a single mesh:
 *  at start, and once per frame in which any of them appears or disappears. Moving one does
 *  nothing until the next rebuild, and a rebuild is a BVH rebuild: give anything that moves or
 *  toggles often the dynamic component instead. */
UCLASS(ClassGroup = (BwAudio), meta = (BlueprintSpawnableComponent, DisplayName = "BwAudio Acoustic Geometry"))
class BWAUDIO_API UBwaAcousticGeometryComponent : public UBwaGeometryComponentBase
{
	GENERATED_BODY()

public:
	UBwaAcousticGeometryComponent();

	/** Take this piece out of the acoustic scene (or put it back) without destroying it. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio")
	void SetOccluding(bool bInOccluding);
	UFUNCTION(BlueprintPure, Category = "BwAudio")
	bool IsOccluding() const { return bOccluding && bInScene; }

	virtual void OnRegister() override;
	virtual void OnUnregister() override;

private:
	void Join();
	void Leave();
	bool bOccluding = true;
	bool bInScene = false;
};

/** MOVABLE acoustic geometry: a rigid instance whose position and rotation are pushed every frame
 *  (throttled), so occlusion and real-time reflections track a door or a lift. Moving it is a
 *  cheap refit, not a rebuild. Scale is captured once, when the voice of the mesh is registered.
 *  Needs the Steam Audio build. */
UCLASS(ClassGroup = (BwAudio), meta = (BlueprintSpawnableComponent, DisplayName = "BwAudio Dynamic Acoustic Geometry"))
class BWAUDIO_API UBwaDynamicAcousticGeometryComponent : public UBwaGeometryComponentBase, public FBwaClient
{
	GENERATED_BODY()

public:
	UBwaDynamicAcousticGeometryComponent();

	/** Only push a new pose when it moved more than this many centimeters. 0 = every frame. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio", meta = (ClampMin = "0"))
	float PositionEpsilon = 0.2f;
	/** Only push a new pose when it rotated more than this many degrees. 0 = every frame. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "BwAudio", meta = (ClampMin = "0"))
	float AngleEpsilon = 0.25f;

	bool IsRegistered() const { return MeshHandle >= 0; }

	virtual void BwaEngineDecided(ABwaEngine* Engine) override;
	virtual void BwaEngineGone() override;
	virtual void BeginPlay() override;
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;
	virtual void TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction) override;

private:
	bool TryRegister();
	// A plain index with NO generation: on a destroyed and recreated engine a stale one silently
	// addresses a foreign mesh. It is valid only under the engine that returned it.
	int32 MeshHandle = -1;
	TWeakObjectPtr<ABwaEngine> Owner;
	FVector LastPos = FVector::ZeroVector;
	FQuat LastRot = FQuat::Identity;
	int32 LastRoomRevision = -1;
};
