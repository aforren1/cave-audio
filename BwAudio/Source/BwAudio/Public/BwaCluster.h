// BwaCluster.h - who owns the audio device, and where a cluster toolkit says the room and the
// head are. A cluster runs the same level on several nodes, and exactly one of them may open the
// device. The other nodes create no native engine, and every BwAudio component there is a silent
// no-op (ABwaEngine::OwnsAudio).
//
// BwAudio links no cluster toolkit. The decision has three sources, asked in this order by
// ABwaEngine at bring-up, once per engine:
//
//   1. FBwaCluster::OwnsAudioPredicate   an explicit override, set by project code. It wins.
//   2. the registered IBwaClusterProvider, when it reports a cluster session. The companion
//      plugin BwAudioNDisplay registers one for nDisplay (the primary node owns audio).
//   3. otherwise this process owns audio.
//
// ABwaEngine::bOwnsAudio is the per-level switch on top: an engine owns audio only when it and
// the answer above both say yes. A Blueprint subclass can override ABwaEngine::ShouldOwnAudio.
//
// These are process-wide statics because the cluster role is a fact about the process, and the
// code that knows the toolkit runs before any level exists (a game module's StartupModule).
#pragma once

#include "CoreMinimal.h"

class AActor;
class USceneComponent;
class UWorld;

/** What a cluster toolkit integration answers. Game thread only. */
class BWAUDIO_API IBwaClusterProvider
{
public:
	virtual ~IBwaClusterProvider() = default;

	/** A short name for log lines: "nDisplay". */
	virtual FString GetProviderName() const = 0;

	/** True when this process is one node of a running cluster. False in the editor, in PIE and in
	 *  a standalone run, where the questions below about ownership are not asked. */
	virtual bool IsClusterSession() const = 0;

	/** Whether this node opens the audio device. Asked only when IsClusterSession() is true. */
	virtual bool OwnsAudio() const = 0;

	/** One line that names this node and its role, for the bring-up log. */
	virtual FString DescribeNode() const { return FString(); }

	/** The actor at the physical-space origin in this world (nDisplay: the root actor), or null.
	 *  ABwaEngine uses it as the Room Origin when its own RoomOrigin is empty. Asked in every
	 *  mode, the editor included, because the level has the same actor in all of them. */
	virtual AActor* FindRoomOriginActor(const UWorld* World) const { return nullptr; }

	/** True while the toolkit has not yet named the origin it will use in this world, so the two
	 *  Find calls here answer with a guess or with nothing. nDisplay picks its root actor, or spawns
	 *  one, after the world has begun play. ABwaEngine then holds its registration log line and
	 *  the listener binding until this reads false, for a bounded time. */
	virtual bool IsRoomOriginPending(const UWorld* World) const { return false; }

	/** The tracked head in this world (nDisplay: the root actor's view origin), or null. Used as
	 *  the fed listener when nothing more specific is set. A provider should return it only in a
	 *  cluster session: at a desk the picture comes from the player camera, and so must the ears. */
	virtual USceneComponent* FindListenerComponent(const UWorld* World) const { return nullptr; }
};

struct BWAUDIO_API FBwaCluster
{
	/** The explicit override: null means "ask the provider". Set it before the level loads, from a
	 *  game module's StartupModule. It is asked once per engine, at bring-up, on the game thread.
	 *  The owner does not have to be the cluster's primary node: when the audio interface hangs
	 *  off another machine, ask for the device instead, with UBwaStatics::IsDevicePresent. */
	static TFunction<bool()> OwnsAudioPredicate;

	/** A source for the listener, for a head that does not exist when the level is saved. Return
	 *  null for "not yet". Tried before ABwaEngine::ListenerTag. Asked only on the node that owns
	 *  audio, and only while Unreal feeds the pose. */
	static TFunction<USceneComponent*(UWorld*)> ListenerProvider;

	/** Install or remove (null) the toolkit integration. One at a time: the last call wins. The
	 *  caller keeps ownership and must clear it before the object dies. */
	static void SetProvider(IBwaClusterProvider* Provider);
	static IBwaClusterProvider* GetProvider();

	/** The process-wide answer (sources 1 to 3 above). OutWhy says which source decided. */
	static bool AskOwnsAudio(FString& OutWhy);

	/** Clear both overrides. Tests call it; a project sets its overrides once per process. */
	static void ResetOverrides();
};
