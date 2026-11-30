// BwaRoomTests.cpp - the coordinate seam on known vectors. These need no engine and no world:
// FBwaRoomFrame is plain math. The expected values are the room frame's own basis from
// bw_audio.h (BWA_ROOM_AHEAD / _UP / _RIGHT), not numbers re-derived here.
#include "BwaTestHarness.h"
#include "BwaNative.h"
#include "BwaRoom.h"
#include "Engine/StaticMesh.h"

namespace
{
	FVector V3(const float* F) { return FVector(F[0], F[1], F[2]); }
	const FVector Ahead = V3(BWA_ROOM_AHEAD), Up = V3(BWA_ROOM_UP), Right = V3(BWA_ROOM_RIGHT);

	// The Unity suite's origin, in Unreal terms: 1 m to the right, 2 m ahead, on the floor.
	const FVector At(200.0, 100.0, 0.0);
	FBwaRoomFrame OriginAt(const FVector& Location, const FRotator& Rotation, const FVector& Scale = FVector::OneVector)
	{
		return FBwaRoomFrame::FromOrigin(FTransform(Rotation, Location, Scale));
	}
}

BWA_TEST(FBwaRoomAxes, "Room.UnrealAxesLandOnTheRoomBasis")
bool FBwaRoomAxes::RunTest(const FString&)
{
	const FBwaRoomFrame F;
	TestTrue(TEXT("forward (+X, 1 m) is room ahead"), F.Pos(FVector(100, 0, 0)).Equals(Ahead, 0.0));
	TestTrue(TEXT("right (+Y, 1 m) is room right"), F.Pos(FVector(0, 100, 0)).Equals(Right, 0.0));
	TestTrue(TEXT("up (+Z, 1 m) is room up"), F.Pos(FVector(0, 0, 100)).Equals(Up, 0.0));
	TestTrue(TEXT("a direction keeps its length"), F.Dir(FVector(1, 0, 0)).Equals(Ahead, 0.0));
	TestTrue(TEXT("centimeters become meters"), F.Pos(FVector(125, -50, 300)).Equals(FVector(0.5, 3.0, 1.25), 0.0));
	// The room frame is right-handed: right x up = -ahead there, and the map must agree.
	TestTrue(TEXT("the room basis is right-handed"), FVector::CrossProduct(-Right, Up).Equals(Ahead, 1e-12));
	return true;
}

BWA_TEST(FBwaRoomRoundTrip, "Room.RoundTripIsExact")
bool FBwaRoomRoundTrip::RunTest(const FString&)
{
	const FBwaRoomFrame F;
	const FVector P(125.0, -50.0, 300.0);
	TestTrue(TEXT("FromRoom(Pos(p)) == p, bit for bit"), F.FromRoom(F.Pos(P)) == P);
	const FQuat Q = FRotator(25.0, -140.0, 35.0).Quaternion();
	const FQuat Back = F.RotFromRoom(F.Rot(Q));
	TestTrue(TEXT("RotFromRoom(Rot(q)) == q, bit for bit"), Back.X == Q.X && Back.Y == Q.Y && Back.Z == Q.Z && Back.W == Q.W);
	TestTrue(TEXT("DirFromRoom(Dir(d)) == d"), F.DirFromRoom(F.Dir(FVector(0.3, -0.4, 0.5))) == FVector(0.3, -0.4, 0.5));

	const FBwaRoomFrame G = OriginAt(FVector(-300, 50, 400), FRotator(10, 73, -20));
	TestTrue(TEXT("round trip under an arbitrary origin"), BwaTest::Near(G.FromRoom(G.Pos(P)), P, 1e-9));
	const FQuat Back2 = G.RotFromRoom(G.Rot(Q));
	TestTrue(TEXT("rotation round trip under an arbitrary origin"), Back2.Equals(Q, 1e-12));
	return true;
}

BWA_TEST(FBwaRoomRot, "Room.RotationsAgreeWithDirections")
bool FBwaRoomRot::RunTest(const FString&)
{
	const FBwaRoomFrame F;
	const FQuat Id = F.Rot(FQuat::Identity);
	TestTrue(TEXT("identity maps to identity"), Id.X == 0 && Id.Y == 0 && Id.Z == 0 && Id.W == 1);
	// A yaw to the right faces room right (-x): the handedness flip reverses the sense.
	const FQuat YawRight = F.Rot(FRotator(0, 90, 0).Quaternion());
	TestTrue(TEXT("yaw right faces room right"), BwaTest::Near(YawRight.RotateVector(Ahead), Right, 1e-9));
	// Pitch up tilts the nose toward room up.
	TestTrue(TEXT("pitch up faces room up"), BwaTest::Near(F.Rot(FRotator(90, 0, 0).Quaternion()).RotateVector(Ahead), Up, 1e-9));

	// For any rotation and any origin, rotating the room basis by Rot(q) is the same as sending
	// q's Unreal axes through Dir(). If the quaternion swizzle and the vector map disagreed, a
	// directional source would aim somewhere its position math does not.
	for (const FBwaRoomFrame& G : { F, OriginAt(FVector(-300, 50, 400), FRotator(10, 73, -20)) })
	{
		const FQuat Q = FRotator(25.0, -140.0, 35.0).Quaternion();
		const FQuat R = G.Rot(Q);
		TestTrue(TEXT("forward"), BwaTest::Near(R.RotateVector(Ahead), G.Dir(Q.GetForwardVector()), 1e-9));
		TestTrue(TEXT("right"), BwaTest::Near(R.RotateVector(Right), G.Dir(Q.GetRightVector()), 1e-9));
		TestTrue(TEXT("up"), BwaTest::Near(R.RotateVector(Up), G.Dir(Q.GetUpVector()), 1e-9));
		TestTrue(TEXT("unit"), FMath::IsNearlyEqual(R.Size(), 1.0, 1e-12));
	}
	return true;
}

BWA_TEST(FBwaRoomHalfTurn, "Room.HalfTurnOriginTurnsTheRoomAround")
bool FBwaRoomHalfTurn::RunTest(const FString&)
{
	const FBwaRoomFrame F = OriginAt(At, FRotator(0, 180, 0));
	TestTrue(TEXT("the origin is room zero"), BwaTest::Near(F.Pos(At), FVector::ZeroVector));
	TestTrue(TEXT("world forward is room back"), BwaTest::Near(F.Pos(At + FVector(100, 0, 0)), -Ahead));
	TestTrue(TEXT("world right is room left"), BwaTest::Near(F.Pos(At + FVector(0, 100, 0)), -Right));
	TestTrue(TEXT("height passes through"), BwaTest::Near(F.Pos(At + FVector(0, 0, 150)), Up * 1.5));
	TestTrue(TEXT("Dir has no offset"), BwaTest::Near(F.Dir(FVector(1, 0, 0)), -Ahead));
	TestTrue(TEXT("an unrotated actor faces room back"), BwaTest::Near(F.Rot(FQuat::Identity).RotateVector(Ahead), -Ahead));
	TestTrue(TEXT("FromRoom inverts it"), BwaTest::Near(F.FromRoom(-Ahead), At + FVector(100, 0, 0)));
	return true;
}

BWA_TEST(FBwaRoomQuarterTurn, "Room.QuarterTurnOriginSeparatesTheRotationFromItsInverse")
bool FBwaRoomQuarterTurn::RunTest(const FString&)
{
	// A half turn is its own inverse, so it cannot tell a registration from its inverse. A
	// quarter turn can: the origin faces world right.
	const FBwaRoomFrame F = OriginAt(At, FRotator(0, 90, 0));
	TestTrue(TEXT("origin"), BwaTest::Near(F.Pos(At), FVector::ZeroVector));
	TestTrue(TEXT("world right is room ahead"), BwaTest::Near(F.Pos(At + FVector(0, 100, 0)), Ahead));
	TestTrue(TEXT("world forward is room left"), BwaTest::Near(F.Pos(At + FVector(100, 0, 0)), -Right));
	TestTrue(TEXT("world back is room right"), BwaTest::Near(F.Pos(At + FVector(-100, 0, 0)), Right));
	TestTrue(TEXT("an unrotated actor faces room left"), BwaTest::Near(F.Rot(FQuat::Identity).RotateVector(Ahead), -Right));
	TestTrue(TEXT("an actor yawed with the origin faces room ahead"), BwaTest::Near(F.Rot(FRotator(0, 90, 0).Quaternion()).RotateVector(Ahead), Ahead));
	TestTrue(TEXT("FromRoom"), BwaTest::Near(F.FromRoom(Ahead), At + FVector(0, 100, 0)));
	return true;
}

BWA_TEST(FBwaRoomHeightScale, "Room.HeightUsesTheOriginHeightOnlyAndScaleIsIgnored")
bool FBwaRoomHeightScale::RunTest(const FString&)
{
	TestEqual(TEXT("no registration"), FBwaRoomFrame().Height(200.0), 2.0);
	TestEqual(TEXT("origin half a meter up"), OriginAt(FVector(100, 200, 50), FRotator(0, 90, 0)).Height(200.0), 1.5);
	TestEqual(TEXT("a tilt does not change it"), OriginAt(FVector(100, 200, 50), FRotator(20, 90, 0)).Height(200.0), 1.5);
	const FBwaRoomFrame Rigid = OriginAt(At, FRotator(0, 40, 0));
	TestTrue(TEXT("a scaled origin is the same registration"), OriginAt(At, FRotator(0, 40, 0), FVector(2, 3, 0.5)).Equals(Rigid));
	TestTrue(TEXT("the default frame is identity"), FBwaRoomFrame().IsIdentity() && !Rigid.IsIdentity());
	return true;
}

BWA_TEST(FBwaRoomYaw, "Room.BedYawReversesItsSense")
bool FBwaRoomYaw::RunTest(const FString&)
{
	const FBwaRoomFrame F;
	TestTrue(TEXT("0 is 0"), FMath::IsNearlyZero(F.YawRad(0.f), 1e-6f));
	// The engine's positive yaw turns the field from room +z toward room +x, which is LEFT. An
	// Unreal yaw of +90 turns right. Handing the angle over unchanged spins the field backwards.
	TestTrue(TEXT("+90 deg right is -pi/2"), FMath::IsNearlyEqual(F.YawRad(90.f), -HALF_PI, 1e-5f));
	TestTrue(TEXT("-90 deg is +pi/2"), FMath::IsNearlyEqual(F.YawRad(-90.f), HALF_PI, 1e-5f));
	// World +X under an origin turned 90 degrees right is room left: +pi/2.
	TestTrue(TEXT("the registration yaw is folded in"), FMath::IsNearlyEqual(OriginAt(At, FRotator(0, 90, 0)).YawRad(0.f), HALF_PI, 1e-5f));
	TestTrue(TEXT("and cancels when the bed turns with the origin"), FMath::IsNearlyZero(OriginAt(At, FRotator(0, 90, 0)).YawRad(90.f), 1e-5f));
	return true;
}

BWA_TEST(FBwaRoomWinding, "Room.WindingKeepsTheFrontFace")
bool FBwaRoomWinding::RunTest(const FString&)
{
	TestFalse(TEXT("an unmirrored mesh keeps its index order"), FBwaRoomFrame::ReversesWinding(FTransform::Identity));
	TestTrue(TEXT("a mirrored one swaps it"), FBwaRoomFrame::ReversesWinding(FTransform(FQuat::Identity, FVector::ZeroVector, FVector(1, -1, 1))));
	TestFalse(TEXT("two mirrors cancel"), FBwaRoomFrame::ReversesWinding(FTransform(FQuat::Identity, FVector::ZeroVector, FVector(-1, -2, 1))));

	// The rule itself: after the bake, the engine's counter-clockwise normal must be the mesh's
	// Unreal front normal, carried into the room. One triangle, three transforms, two origins.
	FBwaMeshData Tri;
	Tri.Vertices = { FVector(0, 0, 0), FVector(100, 0, 0), FVector(0, 100, 0) };
	Tri.Indices = { 0, 1, 2 };
	const FVector LocalNormal = FBwaRoomFrame::UnrealTriangleNormal(Tri.Vertices[0], Tri.Vertices[1], Tri.Vertices[2]);
	for (const FBwaRoomFrame& Frame : { FBwaRoomFrame(), OriginAt(At, FRotator(15, 110, -5)) })
	{
		for (const FVector& Scale : { FVector(1, 1, 1), FVector(1, -1, 1), FVector(2, 1, -3) })
		{
			const FTransform T(FRotator(30, 45, 60).Quaternion(), FVector(50, 60, 70), Scale);
			TArray<float> V; TArray<int32> I; TArray<bwa_material> M;
			Tri.AppendToRoom(T, Frame, 7, V, I, M);
			auto P = [&](int32 k) { return FVector(V[I[k] * 3], V[I[k] * 3 + 1], V[I[k] * 3 + 2]); };
			const FVector RoomNormal = FBwaRoomFrame::RoomTriangleNormal(P(0), P(1), P(2));
			// A normal transforms by the inverse transpose, which for a scale is 1 / scale.
			const FVector WorldNormal = T.GetRotation().RotateVector(LocalNormal / Scale).GetSafeNormal();
			TestTrue(*FString::Printf(TEXT("front face kept for scale %s"), *Scale.ToString()),
				FVector::DotProduct(RoomNormal, Frame.Dir(WorldNormal)) > 0.999);
			TestEqual(TEXT("one material per triangle"), M.Num(), 1);
		}
	}
	return true;
}

BWA_TEST(FBwaRoomCube, "Room.EngineCubeFacesOutwardInTheRoom")
bool FBwaRoomCube::RunTest(const FString&)
{
	// The empirical pin for Unreal's winding convention: every triangle of the engine's own cube,
	// baked into room space, must have its counter-clockwise normal pointing away from the
	// cube's center. If Unreal's front-face rule were the other one, every normal would point in.
	UStaticMesh* Cube = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
	if (!TestNotNull(TEXT("the engine cube loads"), Cube)) return false;
	FBwaMeshData Data;
	if (!TestTrue(TEXT("the cube's triangles are readable"), Data.Read(Cube, -1))) return false;
	const FTransform T(FRotator(0, 30, 0).Quaternion(), FVector(100, 200, 300), FVector(2, 1, 1));
	const FBwaRoomFrame Frame;
	TArray<float> V; TArray<int32> I; TArray<bwa_material> M;
	Data.AppendToRoom(T, Frame, 0, V, I, M);
	const FVector Center = Frame.Pos(T.GetLocation());
	TestTrue(TEXT("the cube has triangles, one material each"), I.Num() >= 36 && I.Num() % 3 == 0 && M.Num() == I.Num() / 3);
	int32 Outward = 0;
	for (int32 t = 0; t + 2 < I.Num(); t += 3)
	{
		auto P = [&](int32 k) { return FVector(V[I[t + k] * 3], V[I[t + k] * 3 + 1], V[I[t + k] * 3 + 2]); };
		const FVector N = FBwaRoomFrame::RoomTriangleNormal(P(0), P(1), P(2));
		if (FVector::DotProduct(N, (P(0) + P(1) + P(2)) / 3.0 - Center) > 0.0) ++Outward;
	}
	TestEqual(TEXT("every face points out"), Outward, I.Num() / 3);

	// A dynamic mesh bakes the same triangles in the mover's own frame, scale included.
	TArray<float> LV; TArray<int32> LI;
	Data.ToRoomLocal(FVector(2, 1, 1), LV, LI);
	double MaxX = 0, MaxZ = 0;
	for (int32 v = 0; v + 2 < LV.Num(); v += 3) { MaxX = FMath::Max(MaxX, (double)FMath::Abs(LV[v])); MaxZ = FMath::Max(MaxZ, (double)FMath::Abs(LV[v + 2])); }
	TestTrue(TEXT("a 1 m cube scaled 2 along Unreal X is 2 m along room z"), FMath::IsNearlyEqual(MaxZ, 1.0, 1e-4) && FMath::IsNearlyEqual(MaxX, 0.5, 1e-4));
	return true;
}
