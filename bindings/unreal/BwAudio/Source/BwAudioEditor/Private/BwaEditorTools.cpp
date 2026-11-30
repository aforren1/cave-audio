#include "BwaEditorTools.h"
#include "BwaCluster.h"
#include "BwaEngine.h"
#include "BwaSource.h"
#include "BwaStatics.h"
#include "BwaViews.h"
#include "Editor.h"
#include "Engine/Engine.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "HAL/FileManager.h"
#include "Misc/Paths.h"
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

ABwaEngine* FBwaCaveRig::Create(UWorld* World, bool& bOutCreated)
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

	const FString ContentDir = UBwaStatics::GetContentDir();
	Engine->LayoutFile = PickLayoutFile(ContentDir);
	if (Engine->LayoutFile.IsEmpty())
	{
		UE_LOG(LogBwAudio, Warning, TEXT("[bw_audio] CAVE Rig: no trims.json or cave_layout.json at the top of '%s' (subfolders are not "
			"searched), so Layout File is empty and the engine runs its built-in default grid, not your room. Put the calibrated layout "
			"there, or pick a file with the engine's Layout File."), *ContentDir);
	}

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

TArray<FString> FBwaProjectCheck::Run(bool bFix)
{
	TArray<FString> Out;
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
	Out.Add(TEXT("Unreal audio: Unreal has no project setting that turns its own audio off. Launch the game (and every nDisplay node) "
		"with -nosound, so the bw_audio engine is the only thing that opens an audio device."));
	if (!UBwaStatics::IsNativeLibraryReady()) Out.Add(TEXT("Engine library: NOT loaded. See the log for the reason. Nothing will start."));
	return Out;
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

	if (!A->LayoutFile.IsEmpty())
	{
		const FString Full = UBwaStatics::ResolveAssetPath(A->LayoutFile);
		if (!FPaths::FileExists(Full))
		{
			if (A->Profile == EBwaProfile::Binaural)
			{
				Out.Add(FString::Printf(TEXT("No speaker layout at:\n%s\nBinaural drives no speakers, so the engine runs its built-in default grid "
					"for the diffuse bed. Cave, CaveSim and CaveBoth need the file, and refuse to start without it."), *Full));
			}
			else if (A->FallbackProfile == EBwaFallbackProfile::Binaural)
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
	if (A->FallbackProfile != EBwaFallbackProfile::None)
	{
		const bool bArray = A->Profile == EBwaProfile::Cave || A->Profile == EBwaProfile::CaveBoth;
		if (bArray && A->Device.IsEmpty() && A->Sink != EBwaSink::Null)
		{
			Out.Add(TEXT("WARNING: a fallback is set, but Device is empty on an array profile. The check then only asks whether the backend "
				"lists ANY device (any installed ASIO driver), which cannot tell a desk from the rig. Put the rig's device name in Device."));
		}
		// Device lists are read once per (profile, sink, device): this text is rebuilt every frame.
		static FString Key;
		static bool bPresent = true;
		const FString Now = FString::Printf(TEXT("%d|%d|%s"), (int32)A->Profile, (int32)A->Sink, *A->Device);
		if (Now != Key) { Key = Now; bPresent = UBwaStatics::IsDevicePresent(A->Profile, A->Sink, A->Device); }
		if (!bPresent && !A->IsReady())
		{
			Out.Add(FString::Printf(TEXT("The primary device %s is not listed on this machine, so playing here takes the desk fallback."),
				A->Device.IsEmpty() ? TEXT("") : *FString::Printf(TEXT("'%s'"), *A->Device)));
		}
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
	if (A->Profile != EBwaProfile::Cave && !A->bEnableRoomBox && A->bEnableReflections)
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
			case EBwaTrackerState::NoData: Out.Add(TEXT("LIVE: tracker NO DATA. No frames arriving: check Motive is streaming, the network, and the port.")); break;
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

#undef LOCTEXT_NAMESPACE
