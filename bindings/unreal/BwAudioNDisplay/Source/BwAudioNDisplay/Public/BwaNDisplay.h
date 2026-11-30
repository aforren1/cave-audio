// BwaNDisplay.h - what nDisplay knows that BwAudio needs. The module registers an
// IBwaClusterProvider at startup, so there is nothing to call in normal use: enable the plugin.
//
// WHO OWNS AUDIO. In a cluster (-dc_cluster) the PRIMARY node creates the native engine and opens
// the device. Every other node runs the same level with every BwAudio component a silent no-op.
// nDisplay assigns the role in UDisplayClusterGameEngine::Init, before any world exists, so the
// answer is there when ABwaEngine asks, at its bring-up. In the editor, in PIE and in a
// standalone run nDisplay is not a cluster and this process owns audio.
//
// The decision is made ONCE. nDisplay can promote another node when the primary dies (failover).
// Audio ownership does not follow: the new primary has no native engine and does not start one,
// because the audio interface is cabled to one machine and a second engine opening mid-show is
// not a recovery. The module logs an error on every node when the primary changes. Restart the
// cluster.
//
// THE FRAME. The nDisplay root actor (ADisplayClusterRootActor) is the physical-space origin, and
// its view origin component is the tracked head. With ABwaEngine::RoomOrigin empty and Use
// Cluster Frame on, the root actor IS the room origin: its location is room (0, 0, 0), its
// forward (+X) is room +z, its right (+Y) is room right (-x), and its up (+Z) is room up (+y). So
// author the nDisplay configuration with its origin on the floor at the tracking origin, facing
// the layout's +z. Where that is not so (Motive's +z often points at the back wall), attach a
// Room Origin actor to the root actor, turn it, and assign that: the CAVE Rig menu item does it.
#pragma once

#include "CoreMinimal.h"

class ADisplayClusterRootActor;
class USceneComponent;
class UWorld;

struct BWAUDIONDISPLAY_API FBwaNDisplay
{
	/** This process is a node of a running nDisplay cluster (operation mode Cluster). */
	static bool IsClusterNode();
	/** This node is the cluster's primary. False outside a cluster. */
	static bool IsPrimaryNode();
	/** The root actor in a world: the active one on a cluster node, else the level's (the
	 *  primary root actor when the level has several). */
	static ADisplayClusterRootActor* FindRootActor(const UWorld* World);
	/** The root actor's common view point: the tracked head. */
	static USceneComponent* FindViewOrigin(const UWorld* World);
};