// BwaEditorTools.h - the editor tooling as plain functions, so the menu items, the Details panel
// and the tests all run the same code.
#pragma once

#include "CoreMinimal.h"

class ABwaEngine;
class UBwaSourceComponent;
class UWorld;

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
	/** Every finding, one per line. With bFix, the packaging entry is added when missing. Unreal
	 *  has no project setting that turns its own audio off, so that one is advice: -nosound. */
	static TArray<FString> Run(bool bFix);
};

/** What the Details panel says about the mistakes the engine survives quietly. */
struct BWAUDIOEDITOR_API FBwaEditorChecks
{
	static TArray<FString> EngineProblems(const ABwaEngine* Engine);
	static TArray<FString> SourceProblems(const UBwaSourceComponent* Source);
	/** Files under the BwAudio content folder with one of the comma-separated extensions, as
	 *  forward-slash paths relative to it, sorted. Subfolders are included. */
	static TArray<FString> ListFiles(const FString& Extensions);
	/** What a file property's value means: "" for a file that is there, else why it is not. An
	 *  absolute path that exists is a supported value and is not flagged. */
	static FString DescribeFile(const FString& Value);
};
