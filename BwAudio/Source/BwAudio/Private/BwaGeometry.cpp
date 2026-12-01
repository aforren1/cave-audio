#include "BwaGeometry.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "StaticMeshResources.h"

// ---- UBwaMaterial -------------------------------------------------------------------------------

uint32 UBwaMaterial::Mint(bwa_engine* Engine) const
{
	if (!Engine) return 0;
	if (Source == EBwaMaterialSource::Preset) return bwa_material_preset(Engine, static_cast<bwa_material_type>(Preset));
	const float A[3] = { (float)Absorption.X, (float)Absorption.Y, (float)Absorption.Z };
	const float T[3] = { (float)Transmission.X, (float)Transmission.Y, (float)Transmission.Z };
	return bwa_material_define(Engine, A, Scattering, T);
}

// ---- FBwaMeshData -------------------------------------------------------------------------------

bool FBwaMeshData::Read(const UStaticMesh* Mesh, int32 Lod)
{
	Vertices.Reset();
	Indices.Reset();
	if (!Mesh) return false;
#if !WITH_EDITOR
	// A cooked mesh keeps its CPU buffers only when asked to. Reading freed ones is a crash.
	if (!Mesh->bAllowCPUAccess) return false;
#endif
	const FStaticMeshRenderData* RenderData = Mesh->GetRenderData();
	if (!RenderData || RenderData->LODResources.Num() == 0) return false;
	const int32 Last = RenderData->LODResources.Num() - 1;
	int32 L = Lod < 0 ? Last : FMath::Min(Lod, Last);
	L = FMath::Max(L, (int32)RenderData->CurrentFirstLODIdx);       // a streamed-out LOD has no data
	const FStaticMeshLODResources& Res = RenderData->LODResources[L];
	const FPositionVertexBuffer& Positions = Res.VertexBuffers.PositionVertexBuffer;
	const int32 NumVerts = (int32)Positions.GetNumVertices();
	const int32 NumIndices = Res.IndexBuffer.GetNumIndices();
	if (NumVerts == 0 || NumIndices < 3 || !Res.IndexBuffer.GetAllowCPUAccess()) return false;

	Vertices.SetNumUninitialized(NumVerts);
	for (int32 i = 0; i < NumVerts; ++i) Vertices[i] = FVector(Positions.VertexPosition(i));
	const FIndexArrayView View = Res.IndexBuffer.GetArrayView();
	Indices.SetNumUninitialized(NumIndices - NumIndices % 3);
	for (int32 i = 0; i < Indices.Num(); ++i) Indices[i] = (int32)View[i];
	return true;
}

void FBwaMeshData::AppendToRoom(const FTransform& LocalToWorld, const FBwaRoomFrame& Frame, uint32 Material,
                                TArray<float>& Verts, TArray<int32>& Tris, TArray<bwa_material>& TriMaterial) const
{
	const int32 Base = Verts.Num() / 3;
	for (const FVector& V : Vertices)
	{
		const FVector P = Frame.Pos(LocalToWorld.TransformPosition(V));
		Verts.Add((float)P.X); Verts.Add((float)P.Y); Verts.Add((float)P.Z);
	}
	const bool bReverse = FBwaRoomFrame::ReversesWinding(LocalToWorld);
	for (int32 i = 0; i + 2 < Indices.Num(); i += 3)
	{
		Tris.Add(Base + Indices[i]);
		Tris.Add(Base + Indices[bReverse ? i + 2 : i + 1]);
		Tris.Add(Base + Indices[bReverse ? i + 1 : i + 2]);
		TriMaterial.Add(Material);
	}
}

void FBwaMeshData::ToRoomLocal(const FVector& Scale, TArray<float>& Verts, TArray<int32>& Tris) const
{
	// The axis map and the unit change, through an identity registration: the registration's
	// rotation rides the per-frame quaternion (FBwaRoomFrame::Rot), so it is not baked here.
	const FBwaRoomFrame Identity;
	Verts.Reset(Vertices.Num() * 3);
	for (const FVector& V : Vertices)
	{
		const FVector P = Identity.Pos(V * Scale);
		Verts.Add((float)P.X); Verts.Add((float)P.Y); Verts.Add((float)P.Z);
	}
	const bool bReverse = FBwaRoomFrame::ReversesWinding(FTransform(FQuat::Identity, FVector::ZeroVector, Scale));
	Tris.Reset(Indices.Num());
	for (int32 i = 0; i + 2 < Indices.Num(); i += 3)
	{
		Tris.Add(Indices[i]);
		Tris.Add(Indices[bReverse ? i + 2 : i + 1]);
		Tris.Add(Indices[bReverse ? i + 1 : i + 2]);
	}
}

// ---- UBwaGeometryComponentBase ------------------------------------------------------------------

USceneComponent* UBwaGeometryComponentBase::ResolveTransformSource() const
{
	const AActor* A = GetOwner();
	if (!A) return nullptr;
	if (UStaticMeshComponent* Smc = A->FindComponentByClass<UStaticMeshComponent>()) return Smc;
	return A->GetRootComponent();
}

UStaticMesh* UBwaGeometryComponentBase::ResolveMesh() const
{
	if (MeshOverride) return MeshOverride;
	const AActor* A = GetOwner();
	const UStaticMeshComponent* Smc = A ? A->FindComponentByClass<UStaticMeshComponent>() : nullptr;
	return Smc ? Smc->GetStaticMesh() : nullptr;
}

FTransform UBwaGeometryComponentBase::ResolveTransform() const
{
	const USceneComponent* C = ResolveTransformSource();
	return C ? C->GetComponentTransform() : FTransform::Identity;
}

#if WITH_EDITOR
TFunction<void(const UBwaGeometryComponentBase*)> UBwaGeometryComponentBase::MapCheckHook;

void UBwaGeometryComponentBase::CheckForErrors()
{
	Super::CheckForErrors();
	if (MapCheckHook) MapCheckHook(this);
}
#endif

// ---- UBwaAcousticGeometryComponent --------------------------------------------------------------

UBwaAcousticGeometryComponent::UBwaAcousticGeometryComponent()
{
	PrimaryComponentTick.bCanEverTick = false;
}

// Registration, not BeginPlay: a level's components are registered before the world begins play,
// so a piece that is in the level is in the engine's load-time bake, which runs before any
// BeginPlay. The editor world has no subsystem, so nothing joins there.
void UBwaAcousticGeometryComponent::OnRegister()
{
	Super::OnRegister();
	if (bOccluding) Join();
}

void UBwaAcousticGeometryComponent::OnUnregister()
{
	Leave();
	Super::OnUnregister();
}

void UBwaAcousticGeometryComponent::SetOccluding(bool bInOccluding)
{
	bOccluding = bInOccluding;
	if (!IsRegistered()) return;
	if (bOccluding) Join(); else Leave();
}

// Tell the subsystem, which tells the engine. The engine compares against what it last baked and
// rebuilds once, in its next frame, however many pieces changed.
void UBwaAcousticGeometryComponent::Join()
{
	if (bInScene) return;
	if (UBwaSubsystem* Sub = UBwaSubsystem::Get(this)) { Sub->AddStaticGeometry(this); bInScene = true; }
}

void UBwaAcousticGeometryComponent::Leave()
{
	if (!bInScene) return;
	bInScene = false;
	if (UBwaSubsystem* Sub = UBwaSubsystem::Get(this)) Sub->RemoveStaticGeometry(this);
}

// ---- UBwaDynamicAcousticGeometryComponent -------------------------------------------------------

UBwaDynamicAcousticGeometryComponent::UBwaDynamicAcousticGeometryComponent()
{
	// The pose is not commit-gated, so it does not have to ride the engine's push. A late tick
	// group so that the owner has moved first.
	PrimaryComponentTick.bCanEverTick = true;
	PrimaryComponentTick.TickGroup = TG_PostUpdateWork;
}

void UBwaDynamicAcousticGeometryComponent::BeginPlay()
{
	Super::BeginPlay();
	if (UBwaSubsystem* Sub = UBwaSubsystem::Get(this))
	{
		Sub->AddClient(this);
		TryRegister();
	}
}

void UBwaDynamicAcousticGeometryComponent::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	if (UBwaSubsystem* Sub = UBwaSubsystem::Get(this)) Sub->RemoveClient(this);
	if (MeshHandle >= 0 && Owner.IsValid() && Owner->IsReady()) Owner->RemoveDynamicMesh(MeshHandle);
	MeshHandle = -1;
	Owner.Reset();
	Super::EndPlay(EndPlayReason);
}

void UBwaDynamicAcousticGeometryComponent::BwaEngineDecided(ABwaEngine* Engine) { if (HasBegunPlay()) TryRegister(); }

void UBwaDynamicAcousticGeometryComponent::BwaEngineGone()
{
	// The mesh died with its engine. Never remove a successor's mesh by index.
	MeshHandle = -1;
	Owner.Reset();
}

bool UBwaDynamicAcousticGeometryComponent::TryRegister()
{
	if (MeshHandle >= 0) return true;
	UBwaSubsystem* Sub = UBwaSubsystem::Get(this);
	ABwaEngine* Engine = Sub ? Sub->GetReadyEngine() : nullptr;
	if (!Engine) return false;
	UStaticMesh* Mesh = ResolveMesh();
	if (!Mesh)
	{
		UE_LOG(LogBwAudio, Warning, TEXT("[bw_audio] Dynamic Acoustic Geometry with no mesh: %s"), *GetNameSafe(GetOwner()));
		return true;
	}
	const FTransform T = ResolveTransform();
	MeshHandle = Engine->AddDynamicMesh(Mesh, Lod, T, Material);
	if (MeshHandle >= 0)
	{
		Owner = Engine;
		LastPos = T.GetLocation();
		LastRot = T.GetRotation();
		LastRoomRevision = Sub->GetRoomRevision();
	}
	return true;
}

void UBwaDynamicAcousticGeometryComponent::TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction)
{
	Super::TickComponent(DeltaTime, TickType, ThisTickFunction);
	if (MeshHandle < 0 || !Owner.IsValid() || !Owner->IsReady()) return;
	UBwaSubsystem* Sub = UBwaSubsystem::Get(this);
	const FTransform T = ResolveTransform();
	// A moved Room Origin moves every instance in room space, whether or not the object moved.
	const bool bFrameMoved = Sub && Sub->GetRoomRevision() != LastRoomRevision;
	if (!bFrameMoved && FVector::Dist(T.GetLocation(), LastPos) <= PositionEpsilon &&
	    FMath::RadiansToDegrees(T.GetRotation().AngularDistance(LastRot)) <= AngleEpsilon) return;
	Owner->SetDynamicTransform(MeshHandle, T);
	LastPos = T.GetLocation();
	LastRot = T.GetRotation();
	if (Sub) LastRoomRevision = Sub->GetRoomRevision();
}
