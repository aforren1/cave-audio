// BwaEditorTests.cpp - what the editor module adds to the Details panels, the map check and Check
// Project: the Allow CPU Access check on acoustic meshes, the Emitter's preset row and the engine's
// level meters. The intent of the Unity suite's EditMode tests for EmitterEditor and EngineEditor,
// which draw the same things. The Slate rows themselves are built here and never painted: a
// headless editor has no window. What a row DOES goes through the plain functions these tests call.
#include "BwaTestHarness.h"
#include "BwaEditorTools.h"
#include "BwaViews.h"
#include "Components/StaticMeshComponent.h"
#include "Editor.h"
#include "Engine/Engine.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshActor.h"
#include "IDetailTreeNode.h"
#include "IPropertyRowGenerator.h"
#include "Logging/MessageLog.h"
#include "Modules/ModuleManager.h"
#include "PropertyEditorModule.h"
#include "StaticMeshResources.h"
#include "UObject/Package.h"
#include "Widgets/SWidget.h"

using namespace BwaTest;

namespace
{
	// An editor world, as the level editor holds one: no subsystem, no native engine.
	struct FEditorWorld
	{
		UWorld* World = nullptr;
		FEditorWorld()
		{
			WriteFixtures();
			World = UWorld::CreateWorld(EWorldType::Editor, false, TEXT("BwaEditorTestWorld"));
			GEngine->CreateNewWorldContext(EWorldType::Editor).SetCurrentWorld(World);
		}
		~FEditorWorld()
		{
			GEngine->DestroyWorldContext(World);
			World->DestroyWorld(false);
		}
		template <typename T>
		T* Add(AActor* Actor)
		{
			// Transactional, as a component added in the editor is: an undo has to find it.
			T* C = NewObject<T>(Actor, NAME_None, RF_Transactional);
			if (USceneComponent* Scene = Cast<USceneComponent>(C)) { if (!Actor->GetRootComponent()) Actor->SetRootComponent(Scene); }
			Actor->AddInstanceComponent(C);
			C->RegisterComponent();
			return C;
		}
		AStaticMeshActor* MeshActor(UStaticMesh* Mesh)
		{
			AStaticMeshActor* A = World->SpawnActor<AStaticMeshActor>();
			A->GetStaticMeshComponent()->SetStaticMesh(Mesh);
			return A;
		}
	};

	int32 CountWidgets(const TSharedRef<SWidget>& Root, const FName Type)
	{
		int32 N = Root->GetType() == Type ? 1 : 0;
		FChildren* Children = Root->GetChildren();
		for (int32 i = 0; Children && i < Children->Num(); ++i) N += CountWidgets(Children->GetChildAt(i), Type);
		return N;
	}

	FString Joined(const TArray<FString>& Lines) { return FString::Join(Lines, TEXT("\n")); }
}

// ---- Allow CPU Access ---------------------------------------------------------------------------

BWA_TEST(FBwaCpuAccessTest, "Editor.AcousticMeshWithoutCpuAccessIsFoundAndFixed")
bool FBwaCpuAccessTest::RunTest(const FString&)
{
	UStaticMesh* Cube = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
	if (!TestTrue(TEXT("the engine's cube does not have Allow CPU Access, which is what this test stands on"), Cube && !Cube->bAllowCPUAccess)) return false;

	// A mesh of the project's: a copy of the cube in a /Game package that is never saved.
	UPackage* Package = CreatePackage(TEXT("/Game/BwaTest/BwaTestCube"));
	UStaticMesh* Mine = DuplicateObject<UStaticMesh>(Cube, Package, TEXT("BwaTestCube"));
	if (!TestNotNull(TEXT("a project mesh"), Mine)) return false;
	Mine->bAllowCPUAccess = false;
	Package->SetDirtyFlag(false);

	FEditorWorld W;
	AStaticMeshActor* EngineActor = W.MeshActor(Cube);
	AStaticMeshActor* MineActor = W.MeshActor(Mine);
	AActor* Bare = W.World->SpawnActor<AActor>();
	const UBwaAcousticGeometryComponent* OnEngineMesh = W.Add<UBwaAcousticGeometryComponent>(EngineActor);
	// The movable kind reads the mesh the same way, and through the override here.
	UBwaDynamicAcousticGeometryComponent* OnMine = W.Add<UBwaDynamicAcousticGeometryComponent>(Bare);
	OnMine->MeshOverride = Mine;
	const UBwaAcousticGeometryComponent* AlsoOnMine = W.Add<UBwaAcousticGeometryComponent>(MineActor);
	const UBwaAcousticGeometryComponent* NoMesh = W.Add<UBwaAcousticGeometryComponent>(W.World->SpawnActor<AActor>());

	TestTrue(TEXT("each component reports the mesh it reads"), FBwaCpuAccess::MeshWithout(OnEngineMesh) == Cube && FBwaCpuAccess::MeshWithout(OnMine) == Mine && FBwaCpuAccess::MeshWithout(AlsoOnMine) == Mine);
	TestNull(TEXT("no mesh is a different problem"), FBwaCpuAccess::MeshWithout(NoMesh));
	FString WhyNot;
	TestTrue(TEXT("an engine asset is not the project's to change, and the reason says what to do"), !FBwaCpuAccess::CanFix(Cube, &WhyNot) && WhyNot.Contains(TEXT("engine asset")) && WhyNot.Contains(TEXT("Mesh Override")));
	TestTrue(TEXT("a project mesh is"), FBwaCpuAccess::CanFix(Mine));
	TestTrue(TEXT("the fix refuses the engine mesh and leaves it alone"), !FBwaCpuAccess::Fix(Cube) && !Cube->bAllowCPUAccess);
	const TArray<UStaticMesh*> Found = FBwaCpuAccess::FindInWorld(W.World);
	TestTrue(TEXT("the level's meshes, each once though two components read one of them"), Found.Num() == 2 && Found.Contains(Cube) && Found.Contains(Mine));

	// The Details panel's status.
	TestTrue(TEXT("the Details status warns and offers the button"), Joined(FBwaEditorChecks::GeometryProblems(OnMine)).Contains(TEXT("does not have Allow CPU Access")) && Joined(FBwaEditorChecks::GeometryProblems(OnMine)).Contains(TEXT("The button below")));
	TestTrue(TEXT("for an engine mesh it says what to do instead"), Joined(FBwaEditorChecks::GeometryProblems(OnEngineMesh)).Contains(TEXT("engine asset")) && !Joined(FBwaEditorChecks::GeometryProblems(OnEngineMesh)).Contains(TEXT("The button below")));
	TestTrue(TEXT("and no mesh at all is said too"), Joined(FBwaEditorChecks::GeometryProblems(NoMesh)).Contains(TEXT("no static mesh")));

	// The map check: one warning per component that reads such a mesh.
	FMessageLog MapCheck("MapCheck");
	const int32 Before = MapCheck.NumMessages(EMessageSeverity::Warning);
	MineActor->CheckForErrors();
	TestEqual(TEXT("the map check warns for the component on the project mesh"), MapCheck.NumMessages(EMessageSeverity::Warning), Before + 1);
	EngineActor->CheckForErrors();
	TestEqual(TEXT("and for the one on the engine mesh"), MapCheck.NumMessages(EMessageSeverity::Warning), Before + 2);

	// Check Project: says it, then fixes what is the project's.
	const FString Report = Joined(FBwaProjectCheck::Run(false, false, W.World));
	TestTrue(TEXT("Check Project names the project mesh as fixable"), Report.Contains(TEXT("1 static mesh(es) in this level do NOT have Allow CPU Access: ") + Mine->GetPathName()));
	TestTrue(TEXT("and the engine mesh as not the project's"), Report.Contains(TEXT("1 engine static mesh(es) in this level do NOT have Allow CPU Access: ") + Cube->GetPathName()));
	TestTrue(TEXT("a report does not change anything"), !Mine->bAllowCPUAccess && !Package->IsDirty());

	const FString Fixed = Joined(FBwaProjectCheck::Run(false, true, W.World));
	TestTrue(TEXT("with the fix asked for, it ticks the flag and says so"), Mine->bAllowCPUAccess && Fixed.Contains(TEXT("ticked Allow CPU Access on 1 static mesh(es): ") + Mine->GetPathName()));
	TestTrue(TEXT("the asset is dirty, for the user to save"), Package->IsDirty());
	TestTrue(TEXT("the mesh still renders after the rebuild the edit runs"), Mine->GetRenderData() && Mine->GetRenderData()->LODResources.Num() > 0);
	TestTrue(TEXT("the engine mesh is still reported, and still untouched"), Fixed.Contains(TEXT("1 engine static mesh(es)")) && !Cube->bAllowCPUAccess);
	TestTrue(TEXT("nothing reads an unfixed project mesh now"), FBwaCpuAccess::MeshWithout(OnMine) == nullptr && FBwaCpuAccess::FindInWorld(W.World).Num() == 1);
	TestFalse(TEXT("the Details status is quiet"), Joined(FBwaEditorChecks::GeometryProblems(OnMine)).Contains(TEXT("WARNING")));
	const int32 After = MapCheck.NumMessages(EMessageSeverity::Warning);
	MineActor->CheckForErrors();
	TestEqual(TEXT("and so is the map check"), MapCheck.NumMessages(EMessageSeverity::Warning), After);

	// One undo step takes it back.
	TestTrue(TEXT("undo"), GEditor && GEditor->UndoTransaction());
	TestTrue(TEXT("the flag is off again"), !Mine->bAllowCPUAccess && FBwaCpuAccess::MeshWithout(OnMine) == Mine);

	Package->SetDirtyFlag(false);
	Mine->ClearFlags(RF_Public | RF_Standalone);
	return true;
}

// ---- the Emitter's preset row -------------------------------------------------------------------

BWA_TEST(FBwaPresetRowTest, "Editor.SourcePresetFillsThePropertiesInOneUndoStep")
bool FBwaPresetRowTest::RunTest(const FString&)
{
	if (!TestTrue(TEXT("the engine library is loaded: the preset table is in it"), UBwaStatics::IsNativeLibraryReady())) return false;
	bwa_source_desc Voice, Ambience;
	bwa_source_preset(BWA_SRC_VOICE, &Voice);
	bwa_source_preset(BWA_SRC_AMBIENCE, &Ambience);

	FEditorWorld W;
	UBwaEmitterComponent* Em = W.Add<UBwaEmitterComponent>(W.World->SpawnActor<AActor>());
	UBwaPushEmitterComponent* Push = W.Add<UBwaPushEmitterComponent>(W.World->SpawnActor<AActor>());
	// Values no preset has, so a preset that did nothing cannot pass for one that did.
	Em->Gain = 0.4f; Em->Priority = 7; Em->Spread = 0.3f; Em->Pitch = 1.5f; Em->bOcclusion = !Voice.occlusion; Em->bReflections = !Voice.reverb;
	Push->Spread = 0.2f; Push->Priority = 9;
	if (!TestTrue(TEXT("the presets differ from that start, or this test proves nothing"), Voice.priority != 7 && Voice.gain != 0.4f && Ambience.spread != 0.3f && Ambience.spread != 0.2f)) return false;

	TArray<TWeakObjectPtr<UObject>> One;
	One.Add(Em);
	TestEqual(TEXT("one source changed"), FBwaSourcePreset::Apply(One, EBwaSourceKind::Voice), 1);
	TestTrue(TEXT("the properties are the engine's Voice preset"), Em->Priority == Voice.priority && Em->Gain == Voice.gain && Em->Spread == Voice.spread &&
		Em->Pitch == Voice.pitch && Em->bOcclusion == Voice.occlusion && Em->bReflections == Voice.reverb && Em->bReflectionDistance == Voice.reverb_distance);
	TestTrue(TEXT("the other source is not touched"), Push->Spread == 0.2f && Push->Priority == 9);
	TestTrue(TEXT("undo"), GEditor && GEditor->UndoTransaction());
	TestTrue(TEXT("one undo step restores every property"), Em->Priority == 7 && Em->Gain == 0.4f && Em->Spread == 0.3f && Em->Pitch == 1.5f && Em->bOcclusion == !Voice.occlusion && Em->bReflections == !Voice.reverb);

	// Several selected: all of them, in one step.
	TArray<TWeakObjectPtr<UObject>> Both = One;
	Both.Add(Push);
	Both.Add(W.World);          // a stray object in the selection is skipped
	TestEqual(TEXT("two sources changed"), FBwaSourcePreset::Apply(Both, EBwaSourceKind::Ambience), 2);
	TestTrue(TEXT("both are wide now"), Em->Spread == Ambience.spread && Push->Spread == Ambience.spread && Push->Priority == Ambience.priority);
	TestTrue(TEXT("undo"), GEditor->UndoTransaction());
	TestTrue(TEXT("and one undo step restores both"), Em->Spread == 0.3f && Push->Spread == 0.2f && Push->Priority == 9);
	return true;
}

// ---- the engine's level meters ------------------------------------------------------------------

BWA_TEST(FBwaMetersTest, "Editor.BusMetersFollowTheEngine")
bool FBwaMetersTest::RunTest(const FString&)
{
	static const FName Bar(TEXT("SProgressBar"));
	TArray<float> Levels;
	Levels.Add(0.5f);
	TestTrue(TEXT("no engine: no meters, and the array is emptied"), !FBwaEditorChecks::BusMeters(nullptr, Levels) && Levels.Num() == 0);

	FWorld W(false);
	ABwaEngine* E = W.SpawnEngine([](ABwaEngine& X) { X.LayoutFile = Layout4; X.bLimiter = false; });
	const TSharedRef<SWidget> Meters = FBwaEditorWidgets::MakeBusMeters(E);
	auto TickMeters = [&]() { Meters->Tick(FGeometry(), 0.0, 0.f); return CountWidgets(Meters, Bar); };
	TestTrue(TEXT("before the engine runs there is nothing to show"), !FBwaEditorChecks::BusMeters(E, Levels) && TickMeters() == 0);

	W.BeginPlay();
	UBwaEmitterComponent* Em = W.Emitter(Dc, true);     // a constant 0.5
	Em->SetChannel(2);
	Em->Play();
	W.Run(3);
	TestTrue(TEXT("one level per channel of the layout"), FBwaEditorChecks::BusMeters(E, Levels) && Levels.Num() == 4);
	if (Levels.Num() == 4)
	{
		TestTrue(TEXT("the routed channel reads the clip, below full scale"), Levels[2] > 0.1f && Levels[2] < 1.f);
		TestTrue(TEXT("and the other channels read nothing"), Levels[0] == 0.f && Levels[1] == 0.f && Levels[3] == 0.f);
	}
	TestEqual(TEXT("the widget draws one bar per channel"), TickMeters(), 4);

	// Past full scale the bar is full, not longer.
	Em->SetGain(16.f);
	W.Run(3);
	const TArray<float> Raw = E->GetBusLevels();
	TestTrue(TEXT("the bus really is past full scale"), Raw.Num() == 4 && Raw[2] > 1.f);
	TestTrue(TEXT("and the meter clamps it to a full bar"), FBwaEditorChecks::BusMeters(E, Levels) && Levels.Num() == 4 && Levels[2] == 1.f);

	E->Destroy();       // the route PIE end takes for the engine
	TestTrue(TEXT("the engine is gone: no meters, no bars"), !FBwaEditorChecks::BusMeters(E, Levels) && Levels.Num() == 0 && TickMeters() == 0);
	return true;
}

// ---- the Details panels -------------------------------------------------------------------------

// The customization runs for every class it is registered on, and adds the rows it should. This
// builds the rows the way a Details panel does and reads their tree. It does not paint them.
BWA_TEST(FBwaDetailsRowsTest, "Editor.DetailsPanelsGetTheirRows")
bool FBwaDetailsRowsTest::RunTest(const FString&)
{
	FPropertyEditorModule& PropertyEditor = FModuleManager::LoadModuleChecked<FPropertyEditorModule>(TEXT("PropertyEditor"));
	// Rows directly under a category of an object's Details. -1 when the category is not there.
	auto RowsIn = [&](UObject* Object, const TCHAR* Category) -> int32
	{
		const TSharedRef<IPropertyRowGenerator> Generator = PropertyEditor.CreatePropertyRowGenerator(FPropertyRowGeneratorArgs());
		Generator->SetObjects({ Object });
		for (const TSharedRef<IDetailTreeNode>& Node : Generator->GetRootTreeNodes())
		{
			if (Node->GetNodeName() != FName(Category)) continue;
			TArray<TSharedRef<IDetailTreeNode>> Children;
			Node->GetChildren(Children);
			return Children.Num();
		}
		return -1;
	};
	const TCHAR* const Status = TEXT("BwAudio Status");

	UStaticMesh* Cube = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
	UPackage* Package = CreatePackage(TEXT("/Game/BwaTest/BwaTestRowsCube"));
	UStaticMesh* Mine = DuplicateObject<UStaticMesh>(Cube, Package, TEXT("BwaTestRowsCube"));
	if (!TestTrue(TEXT("two meshes without Allow CPU Access"), Cube && Mine && !Cube->bAllowCPUAccess)) return false;
	Mine->bAllowCPUAccess = false;

	FEditorWorld W;
	ABwaEngine* Engine = W.World->SpawnActor<ABwaEngine>();
	UBwaEmitterComponent* Em = W.Add<UBwaEmitterComponent>(W.World->SpawnActor<AActor>());
	UBwaAcousticGeometryComponent* OnMine = W.Add<UBwaAcousticGeometryComponent>(W.MeshActor(Mine));
	UBwaDynamicAcousticGeometryComponent* Dynamic = W.Add<UBwaDynamicAcousticGeometryComponent>(W.MeshActor(Cube));

	TestEqual(TEXT("an object the plugin does not customize has no status category"), RowsIn(W.World->SpawnActor<AStaticMeshActor>(), Status), -1);
	TestEqual(TEXT("the engine: the status text and the meters"), RowsIn(Engine, Status), 2);
	TestEqual(TEXT("the emitter: the status text"), RowsIn(Em, Status), 1);
	TestEqual(TEXT("static geometry: the status text and the Allow CPU Access row"), RowsIn(OnMine, Status), 2);
	TestEqual(TEXT("dynamic geometry on an engine mesh: the status text, and no button for a fix that is not ours"), RowsIn(Dynamic, Status), 1);

	Package->SetDirtyFlag(false);
	Mine->ClearFlags(RF_Public | RF_Standalone);
	return true;
}
