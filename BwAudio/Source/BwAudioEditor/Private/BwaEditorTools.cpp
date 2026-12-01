#include "BwaEditorTools.h"
#include "BwaCluster.h"
#include "BwaEngine.h"
#include "BwaGeometry.h"
#include "BwaSource.h"
#include "BwaStatics.h"
#include "BwaViews.h"
#include "Editor.h"
#include "Engine/Engine.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "HAL/FileManager.h"
#include "Interfaces/IPluginManager.h"
#include "Interfaces/IProjectManager.h"
#include "Logging/MessageLog.h"
#include "Logging/TokenizedMessage.h"
#include "Misc/Paths.h"
#include "Misc/UObjectToken.h"
#include "ScopedTransaction.h"
#include "Settings/ProjectPackagingSettings.h"

#define LOCTEXT_NAMESPACE "BwAudioEditor"

namespace
{
	// The file's own spelling: the field is used on case-sensitive platforms too.
	FString OnDiskName(const FString& Dir, const FString& Wanted)
	{
		TArray<FString> Files;
		IFileManager::Get().FindFiles(Files, *FPaths::Combine(Dir, TEXT("*")), true, false);
		for (const FString& F : Files) if (F.Equals(Wanted, ESearchCase::IgnoreCase)) return F;
		return FString();
	}

	// Only in the level the editor is showing: a script may build a rig in a world of its own.
	void SelectInEditor(AActor* Actor)
	{
		if (!GEditor || Actor->GetWorld() != GEditor->GetEditorWorldContext().World()) return;
		GEditor->SelectNone(false, true);
		GEditor->SelectActor(Actor, true, true);
	}

	// A level can hold an nDisplay root actor while the companion plugin that understands it is
	// not enabled. Found by class name, because this module links no nDisplay.
	AActor* FindNDisplayRootByName(UWorld* World)
	{
		for (TActorIterator<AActor> It(World); It; ++It)
		{
			for (const UClass* C = It->GetClass(); C; C = C->GetSuperClass())
			{
				if (C->GetName() == TEXT("DisplayClusterRootActor")) return *It;
			}
		}
		return nullptr;
	}
}

// ---- FBwaCaveRig --------------------------------------------------------------------------------

FString FBwaCaveRig::PickLayoutFile(const FString& Dir)
{
	// Only the top of the folder: a layout in a subfolder is a deliberate choice, made by hand.
	for (const TCHAR* Candidate : { TEXT("trims.json"), TEXT("cave_layout.json") })
	{
		const FString Found = OnDiskName(Dir, Candidate);
		if (!Found.IsEmpty()) return Found;
	}
	return FString();
}

bool FBwaCaveRig::AdoptLayoutFile(const FString& Dir, bool bSave)
{
	UBwaSettings* Settings = GetMutableDefault<UBwaSettings>();
	const FString Current = Settings->Machine.LayoutFile;
	const FString Pick = PickLayoutFile(Dir);
	const bool bCurrentExists = !Current.IsEmpty() && FPaths::FileExists(UBwaStatics::ResolveAssetPath(Current));
	if (Pick.IsEmpty())
	{
		if (!bCurrentExists)
		{
			UE_LOG(LogBwAudio, Warning, TEXT("[bw_audio] CAVE Rig: no trims.json or cave_layout.json at the top of '%s' (subfolders are not "
				"searched), and the project's Layout File is %s. The array profiles do not run your room without a layout. Put the "
				"calibrated layout there, or set Project Settings > Plugins > BwAudio > Machine > Layout File."), *Dir,
				Current.IsEmpty() ? TEXT("empty, which is the built-in default grid") : *FString::Printf(TEXT("'%s', which is not there either"), *Current));
		}
		return false;
	}
	if (Pick.Equals(Current, ESearchCase::CaseSensitive)) return false;
	// The surveyed file gives way to the calibrated one, as PickLayoutFile orders them. Any other
	// name that exists is somebody's decision.
	const bool bSuperseded = Current.Equals(TEXT("cave_layout.json"), ESearchCase::IgnoreCase) && Pick.Equals(TEXT("trims.json"), ESearchCase::IgnoreCase);
	if (bCurrentExists && !bSuperseded && !Pick.Equals(Current, ESearchCase::IgnoreCase))
	{
		UE_LOG(LogBwAudio, Log, TEXT("[bw_audio] CAVE Rig: the project's Layout File stays '%s' (Project Settings > Plugins > BwAudio)."), *Current);
		return false;
	}
	Settings->Machine.LayoutFile = Pick;
	const bool bSaved = bSave && Settings->TryUpdateDefaultConfigFile();
	if (bSave && !bSaved)
	{
		UE_LOG(LogBwAudio, Warning, TEXT("[bw_audio] CAVE Rig: the project's Layout File is now '%s', but DefaultGame.ini could not be saved (is "
			"it read-only?), so that holds for this editor session only. Set it in Project Settings > Plugins > BwAudio > Machine."), *Pick);
	}
	else
	{
		UE_LOG(LogBwAudio, Log, TEXT("[bw_audio] CAVE Rig: the project's Layout File is now '%s' (it was %s). Every BwAudio Engine of the "
			"project that does not override the project settings uses it.%s"), *Pick,
			Current.IsEmpty() ? TEXT("empty") : *FString::Printf(TEXT("'%s'"), *Current), bSaved ? TEXT(" Saved to DefaultGame.ini.") : TEXT(""));
	}
	return true;
}

ABwaEngine* FBwaCaveRig::Create(UWorld* World, bool& bOutCreated, bool bSaveProjectSettings)
{
	bOutCreated = false;
	if (!World) return nullptr;
	if (World->IsGameWorld())
	{
		UE_LOG(LogBwAudio, Log, TEXT("[bw_audio] CAVE Rig: not while the game runs. The engine would start before it is configured, and "
			"the rig would be gone when play ends. Stop, then run it again."));
		return nullptr;
	}
	for (TActorIterator<ABwaEngine> It(World); It; ++It)
	{
		UE_LOG(LogBwAudio, Log, TEXT("[bw_audio] CAVE Rig: there is already a BwAudio Engine ('%s') in this level. One engine per world, "
			"so nothing was created. The existing one is selected."), *It->GetActorLabel());
		SelectInEditor(*It);
		return *It;
	}

	const FScopedTransaction Transaction(LOCTEXT("CreateCaveRig", "Create CAVE Rig"));
	FActorSpawnParameters Params;
	Params.ObjectFlags = RF_Transactional;
	ABwaEngine* Engine = World->SpawnActor<ABwaEngine>(ABwaEngine::StaticClass(), FTransform::Identity, Params);
	if (!Engine) return nullptr;
	Engine->SetActorLabel(TEXT("BwAudio"));

	// The engine stays on the project's machine settings, so every level of the project runs one
	// rig. What a new rig used to fill in on the actor, the layout, goes to the project.
	const FString ContentDir = UBwaStatics::GetContentDir();
	AdoptLayoutFile(ContentDir, bSaveProjectSettings);

	ABwaRoomOrigin* Origin = World->SpawnActor<ABwaRoomOrigin>(ABwaRoomOrigin::StaticClass(), FTransform::Identity, Params);
	Origin->SetActorLabel(TEXT("Room Origin"));
	Engine->RoomOrigin = Origin;

	const IBwaClusterProvider* Provider = FBwaCluster::GetProvider();
	AActor* Stage = Provider ? Provider->FindRoomOriginActor(World) : nullptr;
	AActor* UnboundStage = Stage ? nullptr : FindNDisplayRootByName(World);
	if (Stage)
	{
		// The nDisplay root actor is the physical-space origin, and its view origin is the head.
		// Parented to it with a zero relative transform, Room Origin is that frame exactly, and
		// stays it when the stage is moved through the level.
		Origin->AttachToActor(Stage, FAttachmentTransformRules::SnapToTargetNotIncludingScale);
		UE_LOG(LogBwAudio, Log, TEXT("[bw_audio] CAVE Rig: Room Origin is attached to the %s stage '%s', so the room frame is the "
			"stage's frame: its origin is the room origin and its forward (+X) is room +z. If the layout's +z is the stage's back, turn "
			"Room Origin 180 degrees about Z. Do not move the stage to fix it."), *Provider->GetProviderName(), *Stage->GetActorLabel());
	}
	else
	{
		Origin->AttachToActor(Engine, FAttachmentTransformRules::KeepRelativeTransform);
		if (UnboundStage)
		{
			UE_LOG(LogBwAudio, Warning, TEXT("[bw_audio] CAVE Rig: this level has an nDisplay root actor ('%s'), but the BwAudioNDisplay "
				"plugin is not enabled. Without it every cluster node opens the audio device, and the stage is not used as the room "
				"frame. Enable BwAudioNDisplay, delete this rig, and run the item again."), *UnboundStage->GetActorLabel());
		}
	}

	// The listener is not assigned: with nothing set the engine follows the cluster's view origin
	// on a cluster node, and the player camera everywhere else. Neither exists in a saved level.
	if (!OnDiskName(ContentDir, TEXT("constraints.json")).IsEmpty())
	{
		UBwaRoomConstraintsComponent* Room = NewObject<UBwaRoomConstraintsComponent>(Engine, TEXT("Room"), RF_Transactional);
		Room->ConstraintsFile = OnDiskName(ContentDir, TEXT("constraints.json"));
		Engine->AddInstanceComponent(Room);
		Room->RegisterComponent();
	}

	SelectInEditor(Engine);
	bOutCreated = true;
	UE_LOG(LogBwAudio, Log, TEXT("[bw_audio] CAVE Rig created. Next: move 'Room Origin' to the CAVE floor center, on the floor. Its red "
		"arrow (+X) is the layout's front (+z). If the layout's front is the CAVE's back wall, turn it 180 degrees about Z. The speaker "
		"array is drawn in the editor; tick Draw In Game on the engine to see it while playing."));
	return Engine;
}

// ---- FBwaProjectCheck ---------------------------------------------------------------------------

bool FBwaProjectCheck::IsContentFolderStaged()
{
	const UBwaSettings* S = GetDefault<UBwaSettings>();
	const UProjectPackagingSettings* P = GetDefault<UProjectPackagingSettings>();
	for (const FDirectoryPath& D : P->DirectoriesToAlwaysStageAsNonUFS)
	{
		if (D.Path.Equals(S->ContentSubfolder, ESearchCase::IgnoreCase)) return true;
	}
	return false;
}

bool FBwaProjectCheck::StageContentFolder()
{
	if (IsContentFolderStaged()) return true;
	UProjectPackagingSettings* P = GetMutableDefault<UProjectPackagingSettings>();
	FDirectoryPath D;
	D.Path = GetDefault<UBwaSettings>()->ContentSubfolder;
	P->DirectoriesToAlwaysStageAsNonUFS.Add(D);
	return P->TryUpdateDefaultConfigFile();
}

const TCHAR* const FBwaProjectCheck::CompanionName = TEXT("BwAudioNDisplay");
const TCHAR* const FBwaProjectCheck::CompanionFriendlyName = TEXT("BwAudio for nDisplay");
TFunction<bool(const FString&)> FBwaProjectCheck::PluginEnabledCheck;

namespace
{
	bool IsPluginEnabled(const TCHAR* Name)
	{
		if (FBwaProjectCheck::PluginEnabledCheck) return FBwaProjectCheck::PluginEnabledCheck(Name);
		const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(Name);
		return Plugin.IsValid() && Plugin->IsEnabled();
	}
}

bool FBwaProjectCheck::IsCompanionMissing(bool bNDisplayEnabled, bool bCompanionEnabled, bool bOtherAnswer)
{
	return bNDisplayEnabled && !bCompanionEnabled && !bOtherAnswer;
}

bool FBwaProjectCheck::IsCompanionMissing()
{
	// The same two things the run-time error on a cluster node looks for, asked in the editor,
	// where there is still time to do something about it.
	const bool bOtherAnswer = FBwaCluster::GetProvider() != nullptr || static_cast<bool>(FBwaCluster::OwnsAudioPredicate);
	return IsCompanionMissing(IsPluginEnabled(TEXT("nDisplay")), IsPluginEnabled(CompanionName), bOtherAnswer);
}

bool FBwaProjectCheck::IsCompanionInstalled()
{
	return IPluginManager::Get().FindPlugin(CompanionName).IsValid();
}

FString FBwaProjectCheck::CompanionMissingText()
{
	if (!IsCompanionInstalled())
	{
		return FString::Printf(TEXT("nDisplay is enabled in this project, and the %s plugin is not installed. On a cluster, EVERY node then opens "
			"the audio device, and the nDisplay root actor is not used as the room frame. Put the %s folder of the BwAudio release into the "
			"project's Plugins folder beside BwAudio, restart the editor, then tick '%s' in Edit > Plugins."),
			CompanionName, CompanionName, CompanionFriendlyName);
	}
	return FString::Printf(TEXT("nDisplay is enabled in this project, and the %s plugin is not. On a cluster, EVERY node then opens the audio "
		"device, and the nDisplay root actor is not used as the room frame. Tick '%s' in Edit > Plugins (category Audio) and restart the "
		"editor, or run Tools > BwAudio > Check Project, which does it. By hand: add { \"Name\": \"%s\", \"Enabled\": true } to the Plugins "
		"list of the .uproject."), CompanionName, CompanionFriendlyName, CompanionName);
}

bool FBwaProjectCheck::EnableCompanion(FString& OutFailReason)
{
	OutFailReason.Reset();
	if (!IsCompanionInstalled())
	{
		OutFailReason = FString::Printf(TEXT("the %s plugin is not in a plugin folder of this project"), CompanionName);
		return false;
	}
	// The two calls the Plugins window and Unreal's own asset guidelines make. The first edits the
	// project descriptor in memory, the second writes the .uproject. Nothing is loaded now: a
	// plugin with a module cannot be mounted into a running editor.
	FText Fail;
	IProjectManager& Projects = IProjectManager::Get();
	if (!Projects.SetPluginEnabled(CompanionName, true, Fail) || !Projects.SaveCurrentProjectToDisk(Fail))
	{
		OutFailReason = Fail.ToString();
		return false;
	}
	UE_LOG(LogBwAudio, Log, TEXT("[bw_audio] enabled the %s plugin in '%s'. Restart the editor: the plugin loads at the next start."),
		CompanionName, *FPaths::GetProjectFilePath());
	return true;
}

TArray<FString> FBwaProjectCheck::Run(bool bFix, bool bFixCpuAccess, UWorld* World, bool bEnableCompanion)
{
	TArray<FString> Out;
	if (!World && GEditor) World = GEditor->GetEditorWorldContext().World();
	const FString Folder = GetDefault<UBwaSettings>()->ContentSubfolder;
	if (IsContentFolderStaged())
	{
		Out.Add(FString::Printf(TEXT("Packaging: Content/%s is staged as loose files. OK."), *Folder));
	}
	else if (bFix && StageContentFolder())
	{
		Out.Add(FString::Printf(TEXT("Packaging: added Content/%s to 'Additional Non-Asset Directories To Copy' (DefaultGame.ini)."), *Folder));
	}
	else
	{
		Out.Add(FString::Printf(TEXT("Packaging: Content/%s is NOT in 'Additional Non-Asset Directories To Copy'. A packaged build will "
			"not find the layout or any audio file: the native engine cannot open a file inside a .pak."), *Folder));
	}
	if (!FPaths::DirectoryExists(UBwaStatics::GetContentDir()))
	{
		Out.Add(FString::Printf(TEXT("Files: '%s' does not exist yet. Create it and put the layout and the audio files there."), *UBwaStatics::GetContentDir()));
	}
	// The acoustic meshes of the level that is open. Only that level: a geometry component lives
	// in a level, and a level that is not loaded cannot be asked.
	TArray<FString> Fixed, Fixable, NotOurs;
	for (UStaticMesh* Mesh : FBwaCpuAccess::FindInWorld(World))
	{
		if (!FBwaCpuAccess::CanFix(Mesh)) NotOurs.Add(Mesh->GetPathName());
		else if (bFixCpuAccess && FBwaCpuAccess::Fix(Mesh)) Fixed.Add(Mesh->GetPathName());
		else Fixable.Add(Mesh->GetPathName());
	}
	if (Fixed.Num() > 0)
	{
		Out.Add(FString::Printf(TEXT("Acoustic geometry: ticked Allow CPU Access on %d static mesh(es): %s. Save them (File > Save All)."),
			Fixed.Num(), *FString::Join(Fixed, TEXT(", "))));
	}
	if (Fixable.Num() > 0)
	{
		Out.Add(FString::Printf(TEXT("Acoustic geometry: %d static mesh(es) in this level do NOT have Allow CPU Access: %s. A packaged build "
			"frees their CPU buffers, so the BwAudio geometry components that read them are left out of the acoustic scene. Tick Allow CPU "
			"Access on each mesh, or run this check again and let it do so."), Fixable.Num(), *FString::Join(Fixable, TEXT(", "))));
	}
	if (NotOurs.Num() > 0)
	{
		Out.Add(FString::Printf(TEXT("Acoustic geometry: %d engine static mesh(es) in this level do NOT have Allow CPU Access: %s. A packaged "
			"build frees their CPU buffers, so the BwAudio geometry components that read them are left out of the acoustic scene. An "
			"engine asset is not the project's to change: copy the mesh into the project and tick Allow CPU Access on the copy, or give "
			"the component a Mesh Override that has it."), NotOurs.Num(), *FString::Join(NotOurs, TEXT(", "))));
	}
	if (World && Fixed.Num() + Fixable.Num() + NotOurs.Num() == 0)
	{
		Out.Add(TEXT("Acoustic geometry: every static mesh the open level's BwAudio geometry reads has Allow CPU Access, or the level has "
			"none. OK. Levels that are not loaded are not checked: each has the same check under Build > Map Check."));
	}
	if (GetDefault<UBwaSettings>()->bTurnOffUnrealAudio)
	{
		Out.Add(TEXT("Unreal audio: the plugin turns Unreal's own audio off in the game and on every nDisplay node when it loads, so the "
			"bw_audio engine is the only thing that opens an audio device there. OK. The editor keeps its own audio."));
	}
	else
	{
		Out.Add(TEXT("Unreal audio: Turn Off Unreal Audio In Game is OFF (Project Settings > Plugins > BwAudio). Unreal then opens its own "
			"audio device in the game and on every nDisplay node, unless each is launched with -nosound."));
	}
	if (IsCompanionMissing())
	{
		FString Why;
		if (bEnableCompanion && EnableCompanion(Why))
		{
			Out.Add(FString::Printf(TEXT("nDisplay: enabled the %s plugin in the project file. RESTART the editor now: the plugin loads at the "
				"next start, and Unreal asks to compile it."), CompanionName));
		}
		else
		{
			Out.Add(TEXT("nDisplay: ") + CompanionMissingText() + (Why.IsEmpty() ? FString() : FString::Printf(TEXT(" (It could not be enabled from here: %s.)"), *Why)));
		}
	}
	else if (IsPluginEnabled(TEXT("nDisplay")))
	{
		Out.Add(TEXT("nDisplay: enabled, and something answers for the cluster (the BwAudioNDisplay plugin, or the project's own "
			"FBwaCluster provider or predicate). OK."));
	}
	const FBwaCommandLine& Switches = FBwaCommandLine::OfProcess();
	for (const FString& Problem : Switches.Errors)
	{
		Out.Add(FString::Printf(TEXT("Command line: %s No BwAudio Engine starts in this editor session."), *Problem));
	}
	if (!UBwaStatics::IsNativeLibraryReady()) Out.Add(TEXT("Engine library: NOT loaded. See the log for the reason. Nothing will start."));
	return Out;
}

// ---- FBwaCpuAccess ------------------------------------------------------------------------------

UStaticMesh* FBwaCpuAccess::MeshWithout(const UBwaGeometryComponentBase* Geometry)
{
	UStaticMesh* Mesh = Geometry ? Geometry->ResolveMesh() : nullptr;
	return Mesh && !Mesh->bAllowCPUAccess ? Mesh : nullptr;
}

bool FBwaCpuAccess::CanFix(const UStaticMesh* Mesh, FString* OutWhyNot)
{
	if (!Mesh) return false;
	const FString Package = Mesh->GetOutermost()->GetName();
	if (Package.StartsWith(TEXT("/Engine/")))
	{
		if (OutWhyNot)
		{
			*OutWhyNot = TEXT("It is an engine asset, so the change would be made in the engine install and not in the project. Copy the "
				"mesh into the project and tick Allow CPU Access on the copy, or assign a Mesh Override that has it.");
		}
		return false;
	}
	return true;
}

bool FBwaCpuAccess::Fix(UStaticMesh* Mesh)
{
	if (!CanFix(Mesh)) return false;
	if (Mesh->bAllowCPUAccess) return true;
	// The steps a tick in the mesh's own Details panel takes. The flag decides how the mesh is
	// built for a target platform, so PostEditChangeProperty rebuilds it: setting the bit alone
	// would leave the render data that PreEditChange released.
	FProperty* Flag = FindFProperty<FProperty>(UStaticMesh::StaticClass(), TEXT("bAllowCPUAccess"));
	const FScopedTransaction Transaction(LOCTEXT("AllowCpuAccess", "Allow CPU Access"));
	Mesh->SetFlags(RF_Transactional);       // an asset nobody has opened is not recorded for undo without it
	Mesh->Modify();
	Mesh->PreEditChange(Flag);
	Mesh->bAllowCPUAccess = true;
	FPropertyChangedEvent Event(Flag, EPropertyChangeType::ValueSet);
	Mesh->PostEditChangeProperty(Event);
	Mesh->MarkPackageDirty();
	UE_LOG(LogBwAudio, Log, TEXT("[bw_audio] ticked Allow CPU Access on '%s'. The asset is not saved yet."), *Mesh->GetPathName());
	return true;
}

TArray<UStaticMesh*> FBwaCpuAccess::FindInWorld(const UWorld* World)
{
	TArray<UStaticMesh*> Out;
	if (!World) return Out;
	for (TActorIterator<AActor> It(World); It; ++It)
	{
		TInlineComponentArray<UBwaGeometryComponentBase*> Pieces(*It);
		for (const UBwaGeometryComponentBase* G : Pieces)
		{
			if (UStaticMesh* Mesh = MeshWithout(G)) Out.AddUnique(Mesh);
		}
	}
	return Out;
}

void FBwaCpuAccess::MapCheck(const UBwaGeometryComponentBase* Geometry)
{
	UStaticMesh* Mesh = MeshWithout(Geometry);
	if (!Mesh) return;
	FString WhyNot;
	const bool bCanFix = CanFix(Mesh, &WhyNot);
	TSharedRef<FTokenizedMessage> Message = FMessageLog("MapCheck").Warning();
	Message->AddToken(FUObjectToken::Create(Geometry->GetOwner()));
	Message->AddToken(FTextToken::Create(LOCTEXT("CpuAccessReads", "BwAudio acoustic geometry reads static mesh")));
	Message->AddToken(FUObjectToken::Create(Mesh));
	FString Why = TEXT("which does not have Allow CPU Access. A packaged build frees the mesh's CPU buffers, and this piece is then left "
		"out of the acoustic scene.");
	if (!bCanFix) Why += TEXT(" ") + WhyNot;
	Message->AddToken(FTextToken::Create(FText::FromString(Why)));
	if (bCanFix)
	{
		const TWeakObjectPtr<UStaticMesh> Weak(Mesh);
		Message->AddToken(FActionToken::Create(LOCTEXT("CpuAccessFix", "Allow CPU Access"),
			LOCTEXT("CpuAccessFixTip", "Tick Allow CPU Access on this static mesh. The asset is left for you to save."),
			FOnActionTokenExecuted::CreateLambda([Weak]() { if (UStaticMesh* M = Weak.Get()) FBwaCpuAccess::Fix(M); }), true));
	}
}

// ---- FBwaSourcePreset ---------------------------------------------------------------------------

int32 FBwaSourcePreset::Apply(const TArray<TWeakObjectPtr<UObject>>& Objects, EBwaSourceKind Kind)
{
	// The preset table lives in the engine library. Without it ApplyPreset changes nothing, and a
	// transaction that changed nothing would still be an entry in the undo history.
	if (!UBwaStatics::IsNativeLibraryReady())
	{
		UE_LOG(LogBwAudio, Warning, TEXT("[bw_audio] source presets need the engine library, which is not loaded. The properties were left alone."));
		return 0;
	}
	const FScopedTransaction Transaction(LOCTEXT("ApplySourcePreset", "Apply Source Preset"));
	int32 Changed = 0;
	for (const TWeakObjectPtr<UObject>& Object : Objects)
	{
		UBwaSourceComponent* Source = Cast<UBwaSourceComponent>(Object.Get());
		if (!Source) continue;
		Source->ApplyPreset(Kind);          // records itself for undo, and pushes to a live voice
		++Changed;
	}
	return Changed;
}

// ---- FBwaEditorChecks ---------------------------------------------------------------------------

TArray<FString> FBwaEditorChecks::ListFiles(const FString& Extensions)
{
	TArray<FString> Exts;
	Extensions.ParseIntoArray(Exts, TEXT(","));
	const FString Root = UBwaStatics::GetContentDir();
	TArray<FString> All, Out;
	IFileManager::Get().FindFilesRecursive(All, *Root, TEXT("*.*"), true, false);
	for (FString& F : All)
	{
		if (!Exts.ContainsByPredicate([&](const FString& E) { return FPaths::GetExtension(F).Equals(E.TrimStartAndEnd(), ESearchCase::IgnoreCase); })) continue;
		FPaths::MakePathRelativeTo(F, *(Root + TEXT("/")));
		Out.Add(F);
	}
	Out.Sort();
	return Out;
}

FString FBwaEditorChecks::DescribeFile(const FString& Value)
{
	if (Value.IsEmpty()) return FString();
	const FString Full = UBwaStatics::ResolveAssetPath(Value);
	if (FPaths::FileExists(Full)) return FString();
	return FString::Printf(TEXT("not found: %s"), *Full);
}

TArray<FString> FBwaEditorChecks::EngineProblems(const ABwaEngine* A)
{
	TArray<FString> Out;
	if (!A) return Out;
	if (!UBwaStatics::IsNativeLibraryReady()) Out.Add(TEXT("ERROR: the engine library did not load, so this engine will not start. See the log."));

	// Which machine settings this engine runs with. The actor shows its own only while it
	// overrides, so without this block nothing in the panel would say what the device is.
	const FBwaEffectiveSettings& Effective = A->GetSettings();
	const FBwaMachineSettings& S = Effective.Values;
	{
		FString From = Effective.Base == EBwaSettingSource::Level
			? TEXT("Machine settings: THIS ENGINE's own (Override Project Settings is on). The project's are not used in this level.")
			: TEXT("Machine settings: the PROJECT's (Project Settings > Plugins > BwAudio). To give this level its own, turn on Override Project Settings.");
		TArray<FString> Switches;
		if (Effective.ProfileFrom == EBwaSettingSource::CommandLine) Switches.Add(TEXT("-BwaProfile"));
		if (Effective.SinkFrom == EBwaSettingSource::CommandLine) Switches.Add(TEXT("-BwaSink"));
		if (Effective.DeviceFrom == EBwaSettingSource::CommandLine) Switches.Add(TEXT("-BwaDevice"));
		if (Effective.LayoutFrom == EBwaSettingSource::CommandLine) Switches.Add(TEXT("-BwaLayout"));
		if (Effective.DeskFallbackOnClusterFrom == EBwaSettingSource::CommandLine) Switches.Add(TEXT("-BwaDeskFallback"));
		if (Switches.Num() > 0)
		{
			From += FString::Printf(TEXT(" The command line of this editor has %s, which wins over both until the editor is closed."), *FString::Join(Switches, TEXT(", ")));
		}
		Out.Add(From + TEXT("\nIn effect: ") + Effective.Describe());
	}
	for (const FString& Problem : Effective.Errors)
	{
		Out.Add(FString::Printf(TEXT("ERROR: the command line of this editor has a BwAudio switch that cannot be used, so this engine will NOT start. %s"), *Problem));
	}
	if (FBwaProjectCheck::IsCompanionMissing()) Out.Add(TEXT("WARNING: ") + FBwaProjectCheck::CompanionMissingText());

	if (!S.LayoutFile.IsEmpty())
	{
		const FString Full = UBwaStatics::ResolveAssetPath(S.LayoutFile);
		if (!FPaths::FileExists(Full))
		{
			if (S.Profile == EBwaProfile::Binaural)
			{
				Out.Add(FString::Printf(TEXT("No speaker layout at:\n%s\nBinaural drives no speakers, so the engine runs its built-in default grid "
					"for the diffuse bed. Cave, CaveSim and CaveBoth need the file, and refuse to start without it."), *Full));
			}
			else if (S.FallbackProfile == EBwaFallbackProfile::Binaural)
			{
				Out.Add(FString::Printf(TEXT("WARNING: speaker layout not found. The engine will look for it here:\n%s\nOn the primary device this "
					"level will NOT start (BWA_ERR_LAYOUT). The Binaural desk fallback runs without the file, on the default grid."), *Full));
			}
			else
			{
				Out.Add(FString::Printf(TEXT("ERROR: speaker layout not found. The engine will look for it here:\n%s\nAn explicit layout MUST load, "
					"so this level will start with NO AUDIO. Put the layout there, or clear Layout File to run the built-in default "
					"26-speaker grid deliberately."), *Full));
			}
		}
		else Out.Add(FString::Printf(TEXT("Layout: %s"), *Full));
	}
	if (S.FallbackProfile != EBwaFallbackProfile::None)
	{
		const bool bArray = S.Profile == EBwaProfile::Cave || S.Profile == EBwaProfile::CaveBoth;
		if (bArray && S.Device.IsEmpty() && S.Sink != EBwaSink::Null)
		{
			Out.Add(TEXT("WARNING: a fallback is set, but Device is empty on an array profile. The check then only asks whether the backend "
				"lists ANY device (any installed ASIO driver), which cannot tell a desk from the rig. Put the rig's device name in Device."));
		}
		// Device lists are read once per (profile, sink, device): this text is rebuilt every frame.
		static FString Key;
		static bool bPresent = true;
		const FString Now = FString::Printf(TEXT("%d|%d|%s"), (int32)S.Profile, (int32)S.Sink, *S.Device);
		if (Now != Key) { Key = Now; bPresent = UBwaStatics::IsDevicePresent(S.Profile, S.Sink, S.Device); }
		if (!bPresent && !A->IsReady())
		{
			Out.Add(FString::Printf(TEXT("The primary device %s is not listed on this machine, so playing here takes the desk fallback."),
				S.Device.IsEmpty() ? TEXT("") : *FString::Printf(TEXT("'%s'"), *S.Device)));
		}
	}
	if (Effective.bDeskFallbackOnCluster)
	{
		Out.Add(FString::Printf(TEXT("WARNING: the desk fallback is allowed on a cluster node (%s). That is for a cluster rehearsal at a desk. On the "
			"rig it turns a missing device into headphone audio with one log line: turn it off before the project goes to the rig."),
			Effective.DeskFallbackOnClusterFrom == EBwaSettingSource::CommandLine ? TEXT("-BwaDeskFallback on this editor's command line")
			: TEXT("Project Settings > Plugins > BwAudio > Desk Fallback On A Cluster Node")));
	}
	if (A->bEnableReflections && A->bEnableFdnReverb)
	{
		Out.Add(TEXT("WARNING: both reverb beds are enabled, and they share ONE reverb tap. The FDN takes it and the Steam Audio bed is ignored. Tick only one."));
	}
	if (A->bFeedListener && !A->Listener && A->ListenerTag.IsNone() && !A->bListenerFromPlayerCamera && !FBwaCluster::ListenerProvider &&
	    !(A->bUseClusterFrame && FBwaCluster::GetProvider()))
	{
		Out.Add(TEXT("WARNING: Feed Listener is on but there is nothing to follow, so the listener will never move from the array centroid. "
			"Assign Listener, set a Listener Tag, or turn Listener From Player Camera on."));
	}
	if (S.Profile != EBwaProfile::Cave && !A->bEnableRoomBox && A->bEnableReflections)
	{
		Out.Add(TEXT("Reflections are on but there may be no acoustic geometry: add a Room Box, or Acoustic Geometry components. With nothing to reflect off, the bed stays silent."));
	}
	const AActor* Origin = A->ResolveRoomOriginActor();
	Out.Add(Origin ? FString::Printf(TEXT("Room Origin: '%s'%s"), *Origin->GetActorLabel(), A->RoomOrigin ? TEXT("") : TEXT(" (from the cluster integration)"))
	               : FString(TEXT("Room Origin: none. The room frame is the Unreal world frame.")));

	if (A->IsDecided() && !A->OwnsAudio())
	{
		Out.Add(TEXT("LIVE: this process does not own audio. No device is open and every BwAudio component is silent. Room Origin still applies."));
	}
	if (A->IsReady())
	{
		if (A->IsUsingFallback()) Out.Add(TEXT("LIVE: DESK FALLBACK. The primary device is not on this machine. This is not the rig's render."));
		const FString Backend = A->GetBackend();
		Out.Add(FString::Printf(TEXT("LIVE: backend %s%s, %d channels, %d active voices"), *Backend,
			Backend.StartsWith(TEXT("null")) || Backend.StartsWith(TEXT("manual")) ? TEXT(" (SILENT: no audio device)") : TEXT(""),
			A->GetChannelCount(), A->GetActiveVoices()));
		if (!A->bFeedListener && !A->IsUsingFallback())
		{
			switch (A->GetTrackerStatus())
			{
			case EBwaTrackerState::Live: Out.Add(TEXT("LIVE: tracker LIVE. Head pose is arriving and current.")); break;
			case EBwaTrackerState::NoData: Out.Add(TEXT("LIVE: tracker NO DATA. No frames arriving: check Motive is streaming, the network, and the port. "
				"On a machine with several network adapters, set NatNet Local Interface to the address of the one on Motive's network.")); break;
			case EBwaTrackerState::NoBody: Out.Add(TEXT("LIVE: tracker NO BODY. Frames arrive but the followed rigid body has no pose.")); break;
			default: Out.Add(TEXT("LIVE: tracker DISCONNECTED. The NatNet connect did not succeed (see the log).")); break;
			}
		}
	}
	return Out;
}

TArray<FString> FBwaEditorChecks::SourceProblems(const UBwaSourceComponent* S)
{
	TArray<FString> Out;
	if (!S) return Out;
	if (S->Spread > 0.f && S->SizeMeters > 0.f)
	{
		Out.Add(TEXT("Spread and Size are both set. They do not add up: the engine takes the WIDER of the two, and Size usually wins as the listener gets close. Pick one."));
	}
	if (const UBwaEmitterComponent* E = Cast<UBwaEmitterComponent>(S))
	{
		const FString Why = DescribeFile(E->Clip);
		if (!Why.IsEmpty()) Out.Add(TEXT("WARNING: clip ") + Why);
	}
	if (S->HasBegunPlay()) Out.Add(FString::Printf(TEXT("LIVE: playing %s, unoccluded %.2f"), S->IsPlaying() ? TEXT("yes") : TEXT("no"), S->GetOcclusion()));
	return Out;
}

TArray<FString> FBwaEditorChecks::GeometryProblems(const UBwaGeometryComponentBase* G)
{
	TArray<FString> Out;
	if (!G) return Out;
	const UStaticMesh* Mesh = G->ResolveMesh();
	if (!Mesh)
	{
		Out.Add(TEXT("WARNING: no static mesh. Give the owner a static mesh component, or assign a Mesh Override. With neither, this piece adds "
			"nothing to the acoustic scene."));
		return Out;
	}
	Out.Add(FString::Printf(TEXT("Mesh: %s"), *Mesh->GetPathName()));
	if (FBwaCpuAccess::MeshWithout(G))
	{
		FString WhyNot;
		const bool bCanFix = FBwaCpuAccess::CanFix(Mesh, &WhyNot);
		Out.Add(FString::Printf(TEXT("WARNING: this mesh does not have Allow CPU Access. It works in the editor. In a packaged build Unreal "
			"frees the mesh's CPU buffers, and this piece is then left out of the acoustic scene with a warning in the log. %s"),
			bCanFix ? TEXT("The button below ticks it on the mesh asset.") : *WhyNot));
	}
	return Out;
}

bool FBwaEditorChecks::BusMeters(const ABwaEngine* Engine, TArray<float>& Out)
{
	Out.Reset();
	if (!Engine || !Engine->IsReady()) return false;
	Out = Engine->GetBusLevels();
	// A bar is full at 0 dBFS. A peak past it is the limiter's business, not the meter's.
	for (float& Level : Out) Level = FMath::Clamp(Level, 0.f, 1.f);
	return true;
}

#undef LOCTEXT_NAMESPACE
