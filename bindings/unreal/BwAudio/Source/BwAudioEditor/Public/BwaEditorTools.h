// BwaEditorTools.h - the editor tooling as plain functions, so the menu items, the Details panel
// and the tests all run the same code.
#pragma once

#include "CoreMinimal.h"

class ABwaEngine;
class SWidget;
class UBwaGeometryComponentBase;
class UBwaSourceComponent;
class UStaticMesh;
class UWorld;
enum class EBwaSourceKind : uint8;

/** Tools > BwAudio > Create CAVE Rig. A menu item and not a Blueprint or a level template: a
 *  plugin with no content has nothing to keep in sync, and the rig is three actors. */
struct BWAUDIOEDITOR_API FBwaCaveRig
{
	/** Build the rig in an editor world. Returns the level's engine: the new one, or the one that
	 *  was already there (bOutCreated false; one engine per world). Null when it refuses: a
	 *  running game world, where the engine would start before it is configured. One undo removes
	 *  the rig. No dialog, so a test or a setup script can call it.
	 *
	 *    BwAudio (ABwaEngine)          Layout File pre-filled; a Room Constraints component when
	 *                                  constraints.json exists
	 *    Room Origin (ABwaRoomOrigin)  assigned to the engine's Room Origin. In a level with an
	 *                                  nDisplay root actor it is attached to that actor with a zero
	 *                                  relative transform, so it IS the nDisplay origin until you
	 *                                  turn it, and it travels with the stage. Otherwise it is
	 *                                  attached to the engine actor, at the world origin. */
	static ABwaEngine* Create(UWorld* World, bool& bOutCreated);

	/** trims.json (calibrated) if the top of Dir has one, else cave_layout.json (surveyed), else
	 *  empty. Case-insensitive, and the result is the file's on-disk spelling. */
	static FString PickLayoutFile(const FString& Dir);
};

/** Tools > BwAudio > Check Project. */
struct BWAUDIOEDITOR_API FBwaProjectCheck
{
	/** Whether Project Settings > Packaging stages the BwAudio content folder as loose files. The
	 *  native engine opens files itself, and it cannot open one inside a .pak. */
	static bool IsContentFolderStaged();
	/** Add the folder to "Additional Non-Asset Directories To Copy" and save DefaultGame.ini. */
	static bool StageContentFolder();
	/** Every finding, one per line. With bFix, the packaging entry is added when missing. With
	 *  bFixCpuAccess, Allow CPU Access is ticked on every acoustic mesh of World that lacks it and
	 *  is the project's to change. World is the level to look through for those meshes: null means
	 *  the level the editor has open. Levels that are not loaded are not looked at. Unreal's own
	 *  audio is reported, not fixed: the plugin keeps it off in a game process unless the project
	 *  turned that setting off (UBwaSettings::bTurnOffUnrealAudio). */
	static TArray<FString> Run(bool bFix, bool bFixCpuAccess = false, UWorld* World = nullptr);
};

/** Allow CPU Access on the static meshes the acoustic geometry reads. In a packaged build Unreal
 *  frees a static mesh's CPU buffers after upload unless the mesh asset has that flag, and the
 *  geometry component then has nothing to read: the piece is left out of the acoustic scene, with
 *  a warning at run time. The editor keeps the buffers, so the mistake cannot be heard there.
 *  These are the checks that say it in the editor: the component's Details panel, the map check
 *  and Check Project all go through them. */
struct BWAUDIOEDITOR_API FBwaCpuAccess
{
	/** The mesh a geometry component reads, when a packaged build could not read it. Null for a
	 *  component with no mesh and for a mesh that has the flag. */
	static UStaticMesh* MeshWithout(const UBwaGeometryComponentBase* Geometry);
	/** Whether setting the flag on this asset is the right fix. Not for an engine asset: the change
	 *  would live in the engine install, outside the project, and the next machine would not have
	 *  it. OutWhyNot then says what to do instead. */
	static bool CanFix(const UStaticMesh* Mesh, FString* OutWhyNot = nullptr);
	/** Tick Allow CPU Access the way the mesh's own Details panel does, as one undo step. The asset
	 *  is left dirty for the user to save. False when CanFix refuses. */
	static bool Fix(UStaticMesh* Mesh);
	/** Every mesh in a world that MeshWithout reports, each one once. */
	static TArray<UStaticMesh*> FindInWorld(const UWorld* World);
	/** One component's line in the map check, with the fix as its action when CanFix allows it. */
	static void MapCheck(const UBwaGeometryComponentBase* Geometry);
};

/** The Emitter's preset row: fill every source property from one of the engine's presets. */
struct BWAUDIOEDITOR_API FBwaSourcePreset
{
	/** ApplyPreset on every source among Objects, as one undo step. Returns how many it changed:
	 *  0 when the engine library is not loaded, and then nothing was touched. */
	static int32 Apply(const TArray<TWeakObjectPtr<UObject>>& Objects, EBwaSourceKind Kind);
};

/** The Details panel's own widgets, made here so a test can build one without a Details view. */
struct BWAUDIOEDITOR_API FBwaEditorWidgets
{
	/** The engine actor's level meters: a caption, and one bar per speaker-bus channel while the
	 *  engine runs. It reads FBwaEditorChecks::BusMeters once per tick. */
	static TSharedRef<SWidget> MakeBusMeters(const ABwaEngine* Engine);
};

/** What the Details panel says about the mistakes the engine survives quietly. */
struct BWAUDIOEDITOR_API FBwaEditorChecks
{
	static TArray<FString> EngineProblems(const ABwaEngine* Engine);
	static TArray<FString> SourceProblems(const UBwaSourceComponent* Source);
	static TArray<FString> GeometryProblems(const UBwaGeometryComponentBase* Geometry);
	/** The engine actor's meters: last block's peak per speaker-bus channel, clamped to 0..1, in
	 *  channel order. False, and Out empty, while the engine is not running. */
	static bool BusMeters(const ABwaEngine* Engine, TArray<float>& Out);
	/** Files under the BwAudio content folder with one of the comma-separated extensions, as
	 *  forward-slash paths relative to it, sorted. Subfolders are included. */
	static TArray<FString> ListFiles(const FString& Extensions);
	/** What a file property's value means: "" for a file that is there, else why it is not. An
	 *  absolute path that exists is a supported value and is not flagged. */
	static FString DescribeFile(const FString& Value);
};
