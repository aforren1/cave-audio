// BwaRoom.cpp - see BwaRoom.h for the derivation. Nothing outside this file may negate an axis,
// divide by 100, or swizzle a quaternion.
#include "BwaRoom.h"

FBwaRoomFrame FBwaRoomFrame::FromOrigin(const FTransform& OriginWorld)
{
	FBwaRoomFrame F;
	F.OriginRotation = OriginWorld.GetRotation().GetNormalized();
	F.OriginLocation = OriginWorld.GetLocation();
	return F;
}

FVector FBwaRoomFrame::Pos(const FVector& World) const
{
	const FVector Local = OriginRotation.UnrotateVector(World - OriginLocation);
	return AxesToRoom(Local) / CmPerMeter;
}

FVector FBwaRoomFrame::Dir(const FVector& WorldDir) const
{
	return AxesToRoom(OriginRotation.UnrotateVector(WorldDir));
}

FQuat FBwaRoomFrame::Rot(const FQuat& World) const
{
	// Into the origin's frame first (FQuat A * B applies B, then A), then the axis map with the
	// angle reversed: the vector part is -M(v), and M(x, y, z) = (-y, z, x).
	const FQuat L = OriginRotation.Inverse() * World;
	return FQuat(L.Y, -L.Z, -L.X, L.W);
}

float FBwaRoomFrame::YawRad(float UnrealYawDegrees) const
{
	const FQuat Room = Rot(FRotator(0.0, UnrealYawDegrees, 0.0).Quaternion());
	const FVector Ahead = Room.RotateVector(FVector(0.0, 0.0, 1.0));   // room +Z, turned
	return static_cast<float>(FMath::Atan2(Ahead.X, Ahead.Z));
}

FVector FBwaRoomFrame::FromRoom(const FVector& Room) const
{
	return OriginLocation + OriginRotation.RotateVector(AxesFromRoom(Room) * CmPerMeter);
}

FVector FBwaRoomFrame::DirFromRoom(const FVector& RoomDir) const
{
	return OriginRotation.RotateVector(AxesFromRoom(RoomDir));
}

FQuat FBwaRoomFrame::RotFromRoom(const FQuat& Room) const
{
	// The inverse of the swizzle in Rot(): room (a, b, c, w) came from local (-c, a, -b, w).
	return OriginRotation * FQuat(-Room.Z, Room.X, -Room.Y, Room.W);
}

bool FBwaRoomFrame::ReversesWinding(const FTransform& LocalToWorld)
{
	// The registration is a rotation (determinant +1) and Pos() mirrors once, which is exactly
	// the difference between the two normal rules. What is left is the object's own scale.
	return LocalToWorld.GetDeterminant() < 0.0;
}
