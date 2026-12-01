// BwaRoom.h - the coordinate seam. Every position, direction, quaternion, yaw, mesh vertex and
// triangle winding that crosses between Unreal and the engine goes through FBwaRoomFrame, and
// through nothing else. Getting this wrong silently ruins spatial audio (a mirrored or rotated
// scene still sounds like spatial audio), so it lives in one place and BwaRoomTests pins it.
//
// The two frames:
//
//   Unreal   left-handed, centimeters, +X forward, +Y right, +Z up.
//   Room     right-handed, meters, +Z ahead, +Y up, origin on the floor. An identity quaternion
//            faces +Z, so the listener's right ear is at -X (bw_audio.h, BWA_ROOM_AHEAD / _UP /
//            _RIGHT). This is OptiTrack/Motive's streamed frame, so tracked poses pass through.
//
// The axis map, for a point in the Room Origin's LOCAL frame (Unreal axes, centimeters):
//
//   room.x = -local.Y / 100      Unreal right  (+Y) -> room right (-X)
//   room.y =  local.Z / 100      Unreal up     (+Z) -> room up    (+Y)
//   room.z =  local.X / 100      Unreal forward(+X) -> room ahead (+Z)
//
// Its determinant is -1: that is the handedness flip, and it is the only one. For a quaternion
// (x, y, z, w) the same map applied to the axis, with the angle reversed because a reflection
// reverses the sense of rotation, gives
//
//   room q = ( local.Y, -local.Z, -local.X, local.W )
//
// so an Unreal identity (facing +X) is a room identity (facing +Z), and a yaw to the right in
// Unreal is a turn toward room -X.
//
// The REGISTRATION is where the room sits in the level: the Room Origin's world rotation and
// location (ABwaEngine::RoomOrigin). Scale is never part of it: room meters are Unreal meters, and
// a scaled origin would stretch the room. World -> origin local is a rigid inverse, then the axis
// map above. With no origin the registration is identity and the room frame is the Unreal world
// frame under the axis map.
#pragma once

#include "CoreMinimal.h"

struct BWAUDIO_API FBwaRoomFrame
{
	/** The Room Origin's world rotation. The origin's forward (+X, the red arrow) is room +Z. */
	FQuat OriginRotation = FQuat::Identity;
	/** The Room Origin's world location, centimeters. Room (0, 0, 0): the floor center. */
	FVector OriginLocation = FVector::ZeroVector;

	static constexpr double CmPerMeter = 100.0;

	/** The registration for an origin placed in the level. Rotation and location only. */
	static FBwaRoomFrame FromOrigin(const FTransform& OriginWorld);

	/** Exact compare, so a still origin never counts as a change. */
	bool Equals(const FBwaRoomFrame& Other) const
	{
		return OriginRotation.X == Other.OriginRotation.X && OriginRotation.Y == Other.OriginRotation.Y &&
		       OriginRotation.Z == Other.OriginRotation.Z && OriginRotation.W == Other.OriginRotation.W &&
		       OriginLocation.X == Other.OriginLocation.X && OriginLocation.Y == Other.OriginLocation.Y &&
		       OriginLocation.Z == Other.OriginLocation.Z;
	}
	bool IsIdentity() const { return Equals(FBwaRoomFrame()); }

	// ---- the axis map by itself (no registration, no unit change) ----
	static FVector AxesToRoom(const FVector& Local) { return FVector(-Local.Y, Local.Z, Local.X); }
	static FVector AxesFromRoom(const FVector& Room) { return FVector(Room.Z, -Room.X, Room.Y); }

	// ---- Unreal world -> room ----
	/** World position (cm) -> room position (m). */
	FVector Pos(const FVector& World) const;
	/** World direction -> room direction. No translation and no unit change: for axes and normals. */
	FVector Dir(const FVector& WorldDir) const;
	/** World rotation -> room quaternion (x, y, z, w as the ABI takes them). */
	FQuat Rot(const FQuat& World) const;
	/** World height (cm) of a HORIZONTAL plane -> room height (m). The origin's height only: a
	 *  level Unreal plane has no single room height under a tilted registration. */
	double Height(double WorldZ) const { return (WorldZ - OriginLocation.Z) / CmPerMeter; }
	/** Unreal yaw in degrees (positive turns right, FRotator::Yaw) -> the room yaw in radians that
	 *  bwa_bed_set_orientation takes (positive turns from room +Z toward room +X, which is LEFT).
	 *  The handedness flip reverses the sense, and any yaw in the registration is folded in. */
	float YawRad(float UnrealYawDegrees) const;

	// ---- room -> Unreal world (for drawing what the engine reports in room coordinates) ----
	FVector FromRoom(const FVector& Room) const;
	FVector DirFromRoom(const FVector& RoomDir) const;
	FQuat RotFromRoom(const FQuat& Room) const;

	/** Whether a triangle's index order must be swapped when its vertices go through Pos().
	 *  The engine takes counter-clockwise triangles in its right-handed frame: the front normal is
	 *  (b - a) x (c - a). Unreal's is (c - a) x (b - a), the reverse cross product in a left-handed
	 *  frame. The handedness flip in Pos() turns one into the other, so a mesh keeps its index
	 *  order, and only a mirrored transform (a negative scale) swaps it. */
	static bool ReversesWinding(const FTransform& LocalToWorld);

	/** Unreal's front normal for a triangle, the rule ReversesWinding is written against. */
	static FVector UnrealTriangleNormal(const FVector& A, const FVector& B, const FVector& C)
	{
		return FVector::CrossProduct(C - A, B - A).GetSafeNormal();
	}
	/** The engine's front normal for a triangle (right-hand rule, counter-clockwise). */
	static FVector RoomTriangleNormal(const FVector& A, const FVector& B, const FVector& C)
	{
		return FVector::CrossProduct(B - A, C - A).GetSafeNormal();
	}
};
