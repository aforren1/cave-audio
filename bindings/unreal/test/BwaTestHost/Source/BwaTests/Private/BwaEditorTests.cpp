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
#include "Interfaces/IProjectManager.h"
#include "Logging/MessageLog.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Modules/ModuleManager.h"
#include "ProjectDescriptor.h"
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
	ABwaEngine* E = W.SpawnEngine([](ABwaEngine& X) { X.Machine.LayoutFile = Layout4; X.bLimiter = false; });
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

	// The machine settings struct, on the engine actor and in Project Settings: four groups, where
	// the struct's default layout is one flat list of twenty members with none.
	auto HasNode = [&](UObject* Object, const TCHAR* Name) -> bool
	{
		const TSharedRef<IPropertyRowGenerator> Generator = PropertyEditor.CreatePropertyRowGenerator(FPropertyRowGeneratorArgs());
		Generator->SetObjects({ Object });
		TArray<TSharedRef<IDetailTreeNode>> Open = Generator->GetRootTreeNodes();
		while (Open.Num() > 0)
		{
			const TSharedRef<IDetailTreeNode> Node = Open.Pop();
			if (Node->GetNodeName() == FName(Name)) return true;
			TArray<TSharedRef<IDetailTreeNode>> Children;
			Node->GetChildren(Children);
			Open.Append(Children);
		}
		return false;
	};
	Engine->bOverrideProjectSettings = true;
	for (const TCHAR* Group : { TEXT("Output"), TEXT("Desk Fallback"), TEXT("Tracker"), TEXT("AV Sync") })
	{
		TestTrue(FString::Printf(TEXT("the engine's own machine settings have the group '%s'"), Group), HasNode(Engine, Group));
		TestTrue(FString::Printf(TEXT("and so have the project's, in Project Settings: '%s'"), Group), HasNode(GetMutableDefault<UBwaSettings>(), Group));
	}
	TestFalse(TEXT("a name that is no group is not found, so the search can fail"), HasNode(Engine, TEXT("No Such Group")));
	Engine->bOverrideProjectSettings = false;

	TestEqual(TEXT("an object the plugin does not customize has no status category"), RowsIn(W.World->SpawnActor<AStaticMeshActor>(), Status), -1);
	TestEqual(TEXT("the engine: the status text and the meters"), RowsIn(Engine, Status), 2);
	TestEqual(TEXT("the emitter: the status text"), RowsIn(Em, Status), 1);
	TestEqual(TEXT("static geometry: the status text and the Allow CPU Access row"), RowsIn(OnMine, Status), 2);
	TestEqual(TEXT("dynamic geometry on an engine mesh: the status text, and no button for a fix that is not ours"), RowsIn(Dynamic, Status), 1);

	Package->SetDirtyFlag(false);
	Mine->ClearFlags(RF_Public | RF_Standalone);
	return true;
}

// ---- nDisplay without the companion plugin ------------------------------------------------------

// BwAudioNDisplay is off until a project enables it. An nDisplay project that forgets it finds out
// on the rig, where every node opens the device. The editor has to say it first. One host project
// has nDisplay on or off for the whole process, so "on, and the companion off" is staged through
// FBwaProjectCheck::PluginEnabledCheck, and the real plugin manager is asked for what this
// process really is.
BWA_TEST(FBwaCompanionCheckTest, "Editor.NDisplayWithoutTheCompanionIsReported")
bool FBwaCompanionCheckTest::RunTest(const FString&)
{
	const TCHAR* const Warning = TEXT("WARNING: nDisplay is enabled in this project, and the BwAudioNDisplay plugin is not.");
	const TCHAR* const Finding = TEXT("nDisplay: nDisplay is enabled in this project, and the BwAudioNDisplay plugin is not.");
	const TCHAR* const WhatToTick = TEXT("Tick 'BwAudio for nDisplay' in Edit > Plugins");

	TestTrue(TEXT("the rule: nDisplay on, the companion off, nothing else answering"), FBwaProjectCheck::IsCompanionMissing(true, false, false));
	TestFalse(TEXT("the companion on"), FBwaProjectCheck::IsCompanionMissing(true, true, false));
	TestFalse(TEXT("no nDisplay, with or without the companion"), FBwaProjectCheck::IsCompanionMissing(false, false, false) || FBwaProjectCheck::IsCompanionMissing(false, true, false));
	TestFalse(TEXT("a project with its own cluster answer"), FBwaProjectCheck::IsCompanionMissing(true, false, true));

	FEditorWorld W;
	ABwaEngine* Engine = W.World->SpawnActor<ABwaEngine>();
	auto Status = [&]() { return Joined(FBwaEditorChecks::EngineProblems(Engine)); };
	auto Check = [&]() { return Joined(FBwaProjectCheck::Run(false, false, W.World)); };

	// This process, asked for real. Both configurations of the suite are fine as they are: the
	// plain one has no nDisplay, and the other has the companion. So neither may warn.
	TestTrue(TEXT("the companion is in the Plugins folder of both configurations, as a release unzips it"), FBwaProjectCheck::IsCompanionInstalled());
	TestFalse(TEXT("this project, as the plugin manager has it, is not missing the companion"), FBwaProjectCheck::IsCompanionMissing());
	TestFalse(TEXT("so the status does not warn"), Status().Contains(Warning));
	TestFalse(TEXT("and neither does Check Project"), Check().Contains(Finding));
#if WITH_BWA_NDISPLAY
	TestTrue(TEXT("with nDisplay on, Check Project says who answers"), Check().Contains(TEXT("nDisplay: enabled, and something answers for the cluster")));
#else
	TestFalse(TEXT("without nDisplay, Check Project has no nDisplay line at all"), Check().Contains(TEXT("nDisplay:")));
#endif

	// Staged: nDisplay enabled, the companion not, and nobody registered to answer.
	IBwaClusterProvider* const Real = FBwaCluster::GetProvider();
	ON_SCOPE_EXIT
	{
		FBwaProjectCheck::PluginEnabledCheck = nullptr;
		FBwaCluster::SetProvider(Real);
		FBwaCluster::ResetOverrides();
	};
	FBwaCluster::SetProvider(nullptr);
	FBwaCluster::ResetOverrides();
	FBwaProjectCheck::PluginEnabledCheck = [](const FString& Name) { return Name == TEXT("nDisplay"); };
	TestTrue(TEXT("nDisplay without the companion is missing it"), FBwaProjectCheck::IsCompanionMissing());
	TestTrue(TEXT("the engine's Details status warns, and says what to tick"), Status().Contains(Warning) && Status().Contains(WhatToTick) && Status().Contains(TEXT("EVERY node then opens the audio device")));
	TestTrue(TEXT("Check Project reports it, and says what to tick"), Check().Contains(Finding) && Check().Contains(WhatToTick));

	// The project decides ownership itself: the run-time error does not fire then, and this must not either.
	FBwaCluster::OwnsAudioPredicate = []() { return true; };
	TestTrue(TEXT("a project with its own predicate is not warned"), !FBwaProjectCheck::IsCompanionMissing() && !Status().Contains(Warning) && !Check().Contains(Finding));
	FBwaCluster::ResetOverrides();
	TestTrue(TEXT("without it the warning is back"), Status().Contains(Warning));

	FBwaProjectCheck::PluginEnabledCheck = [](const FString&) { return true; };
	TestTrue(TEXT("with the companion enabled there is nothing to report"), !FBwaProjectCheck::IsCompanionMissing() && !Status().Contains(Warning) && Check().Contains(TEXT("nDisplay: enabled, and something answers")));
	FBwaProjectCheck::PluginEnabledCheck = [](const FString&) { return false; };
	TestTrue(TEXT("and a project without nDisplay is never asked for it"), !FBwaProjectCheck::IsCompanionMissing() && !Status().Contains(Warning) && !Check().Contains(TEXT("nDisplay:")));
	return true;
}

// The fix Check Project offers: the two calls a tick in Edit > Plugins makes. It is run for real on
// the scratch project's own .uproject, and the file is put back as it was.
BWA_TEST(FBwaCompanionEnableTest, "Editor.CheckProjectEnablesTheCompanionInTheProjectFile")
bool FBwaCompanionEnableTest::RunTest(const FString&)
{
	const FString ProjectFile = FPaths::ConvertRelativePathToFull(FPaths::GetProjectFilePath());
	FString Before;
	if (!TestTrue(TEXT("the project file is readable"), FFileHelper::LoadFileToString(Before, *ProjectFile))) return false;
	// What the file ON DISK says about the companion: 1 enabled, 0 listed and disabled, -1 not listed.
	auto OnDisk = [&]() -> int32
	{
		FProjectDescriptor Descriptor;
		FText Fail;
		if (!Descriptor.Load(ProjectFile, Fail)) return -2;
		for (const FPluginReferenceDescriptor& Plugin : Descriptor.Plugins)
		{
			if (Plugin.Name == FBwaProjectCheck::CompanionName) return Plugin.bEnabled ? 1 : 0;
		}
		return -1;
	};
	const int32 Original = OnDisk();
	IProjectManager& Projects = IProjectManager::Get();
	IBwaClusterProvider* const Real = FBwaCluster::GetProvider();
	ON_SCOPE_EXIT
	{
		// The project descriptor in memory first, then the file byte for byte: the next launch
		// of this scratch project reads it.
		FText Fail;
		Projects.SetPluginEnabled(FBwaProjectCheck::CompanionName, Original == 1, Fail);
		FFileHelper::SaveStringToFile(Before, *ProjectFile, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
		FBwaProjectCheck::PluginEnabledCheck = nullptr;
		FBwaCluster::SetProvider(Real);
		FBwaCluster::ResetOverrides();
	};
#if WITH_BWA_NDISPLAY
	TestEqual(TEXT("this configuration's project file enables the companion"), Original, 1);
#else
	TestEqual(TEXT("this configuration's project file does not list the companion"), Original, -1);
#endif

	// Start from a project file that does not enable it, in both configurations.
	FText Fail;
	TestTrue(TEXT("the companion can be turned off in the project file"), Projects.SetPluginEnabled(FBwaProjectCheck::CompanionName, false, Fail) && Projects.SaveCurrentProjectToDisk(Fail));
	if (!TestTrue(TEXT("on disk it is not enabled"), OnDisk() == 0 || OnDisk() == -1)) return false;

	FBwaCluster::SetProvider(nullptr);
	FBwaCluster::ResetOverrides();
	FBwaProjectCheck::PluginEnabledCheck = [](const FString& Name) { return Name == TEXT("nDisplay"); };
	FEditorWorld W;
	const FString Report = Joined(FBwaProjectCheck::Run(false, false, W.World));
	TestTrue(TEXT("a report does not change the file"), Report.Contains(TEXT("the BwAudioNDisplay plugin is not")) && OnDisk() != 1);

	const FString Fixed = Joined(FBwaProjectCheck::Run(false, false, W.World, true));
	TestEqual(TEXT("with the fix asked for, the file on disk enables the companion"), OnDisk(), 1);
	TestTrue(TEXT("and the report says to restart"), Fixed.Contains(TEXT("nDisplay: enabled the BwAudioNDisplay plugin in the project file. RESTART the editor now")));
	FString After;
	FFileHelper::LoadFileToString(After, *ProjectFile);
	TestTrue(TEXT("the rest of the project file is still there"), After.Contains(TEXT("\"BwaTestHost\"")) && After.Contains(TEXT("\"BwAudio\"")));
	return true;
}
