#include "BwaNDisplay.h"
#include "BwaCluster.h"
#include "BwaTypes.h"
#include "Async/Async.h"
#include "Cluster/IDisplayClusterClusterManager.h"
#include "Components/SceneComponent.h"
#include "DisplayClusterRootActor.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "Game/IDisplayClusterGameManager.h"
#include "IDisplayCluster.h"
#include "IDisplayClusterCallbacks.h"
#include "Modules/ModuleManager.h"

bool FBwaNDisplay::IsClusterNode()
{
	return IDisplayCluster::IsAvailable() && IDisplayCluster::Get().GetOperationMode() == EDisplayClusterOperationMode::Cluster;
}

bool FBwaNDisplay::IsPrimaryNode()
{
	if (!IsClusterNode()) return false;
	const IDisplayClusterClusterManager* Cluster = IDisplayCluster::Get().GetClusterMgr();
	return Cluster && Cluster->IsPrimary();
}

ADisplayClusterRootActor* FBwaNDisplay::FindRootActor(const UWorld* World)
{
	if (!World || !IDisplayCluster::IsAvailable()) return nullptr;
	// A cluster node has one active root actor, the one its viewports render through.
	if (IsClusterNode())
	{
		const IDisplayClusterGameManager* Game = IDisplayCluster::Get().GetGameMgr();
		ADisplayClusterRootActor* Active = Game ? Game->GetRootActor() : nullptr;
		if (Active && Active->GetWorld() == World) return Active;
	}
	ADisplayClusterRootActor* First = nullptr;
	for (TActorIterator<ADisplayClusterRootActor> It(World); It; ++It)
	{
		if (It->IsPrimaryRootActor()) return *It;
		if (!First) First = *It;
	}
	return First;
}

bool FBwaNDisplay::IsRootActorPending(const UWorld* World)
{
	if (!World || !IsClusterNode()) return false;
	const IDisplayClusterGameManager* Game = IDisplayCluster::Get().GetGameMgr();
	const ADisplayClusterRootActor* Active = Game ? Game->GetRootActor() : nullptr;
	return !Active || Active->GetWorld() != World;
}

USceneComponent* FBwaNDisplay::FindViewOrigin(const UWorld* World)
{
	const ADisplayClusterRootActor* Root = FindRootActor(World);
	return Root ? Root->GetCommonViewPoint() : nullptr;
}

namespace
{
	class FBwaNDisplayProvider : public IBwaClusterProvider
	{
	public:
		virtual FString GetProviderName() const override { return TEXT("nDisplay"); }
		virtual bool IsClusterSession() const override { return FBwaNDisplay::IsClusterNode(); }
		virtual bool OwnsAudio() const override { return FBwaNDisplay::IsPrimaryNode(); }

		virtual FString DescribeNode() const override
		{
			const IDisplayClusterClusterManager* Cluster = IDisplayCluster::IsAvailable() ? IDisplayCluster::Get().GetClusterMgr() : nullptr;
			if (!Cluster) return TEXT("no cluster manager");
			return FString::Printf(TEXT("node '%s' is %s, the primary is '%s', %u node(s)"), *Cluster->GetNodeId(),
				Cluster->IsPrimary() ? TEXT("PRIMARY") : Cluster->IsBackup() ? TEXT("backup") : TEXT("secondary"),
				*Cluster->GetPrimaryNodeId(), Cluster->GetNodesAmount());
		}

		// In every mode: the level has the same root actor in the editor, in PIE and on a node.
		virtual AActor* FindRoomOriginActor(const UWorld* World) const override { return FBwaNDisplay::FindRootActor(World); }

		// UDisplayClusterGameEngine::LoadMap runs the whole of UEngine::LoadMap, every BeginPlay
		// included, and only then StartScene, which picks the level's root actor or spawns one at
		// the first player start. Until then the game manager has none, and FindRootActor can only
		// guess among the level's own.
		virtual bool IsRoomOriginPending(const UWorld* World) const override { return FBwaNDisplay::IsRootActorPending(World); }

		// On a cluster node only. At a desk the picture comes from the player camera, and the
		// view origin sits wherever the configuration left it.
		virtual USceneComponent* FindListenerComponent(const UWorld* World) const override
		{
			return FBwaNDisplay::IsClusterNode() ? FBwaNDisplay::FindViewOrigin(World) : nullptr;
		}
	};
}

class FBwAudioNDisplayModule : public IModuleInterface
{
public:
	virtual void StartupModule() override
	{
		FBwaCluster::SetProvider(&Provider);
		if (IDisplayCluster::IsAvailable())
		{
			// Called from any thread. Nothing here touches bw_audio: it only says what happened.
			FailoverHandle = IDisplayCluster::Get().GetCallbacks().OnDisplayClusterFailoverPrimaryNodeChanged().AddLambda([](const FString& NewPrimary)
			{
				AsyncTask(ENamedThreads::GameThread, [NewPrimary]()
				{
					UE_LOG(LogBwAudio, Error, TEXT("[bw_audio] the nDisplay primary node changed to '%s'. Audio ownership does NOT follow a "
						"failover: it was decided once, when each node started. If the old primary owned audio, the session is now "
						"silent. Restart the cluster."), *NewPrimary);
				});
			});
		}
	}

	virtual void ShutdownModule() override
	{
		if (FailoverHandle.IsValid() && IDisplayCluster::IsAvailable())
		{
			IDisplayCluster::Get().GetCallbacks().OnDisplayClusterFailoverPrimaryNodeChanged().Remove(FailoverHandle);
		}
		if (FBwaCluster::GetProvider() == &Provider) FBwaCluster::SetProvider(nullptr);
	}

private:
	FBwaNDisplayProvider Provider;
	FDelegateHandle FailoverHandle;
};

IMPLEMENT_MODULE(FBwAudioNDisplayModule, BwAudioNDisplay)