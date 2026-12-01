// BwaNative.h - bw_audio.h for Unreal C++. Include this, not the C header directly: it is the one
// place the third-party include guards live. There is no generated wrapper layer: the binding
// calls the C ABI from the class that owns each handle, and game code may do the same.
//
// THREADING: every bwa_* call comes from the game thread. The engine's command ring is
// single-producer. Nothing from an async task, the render thread, an audio mixer callback or a
// worker thread, and that includes generating PCM for bwa_source_push.
//
// bwa_set_output_capture is deliberately not wrapped anywhere in this plugin: its callback runs
// on the engine's audio thread, where a UObject, an allocation or a lock is a dropout. To read
// rendered blocks, use the manual sink and ABwaEngine::RenderBlock.
#pragma once

#include "CoreMinimal.h"

THIRD_PARTY_INCLUDES_START
#include "bw_audio.h"
THIRD_PARTY_INCLUDES_END

struct BWAUDIO_API FBwaNative
{
	/** bw_audio.dll is loaded and its major.minor matches BWA_VERSION. No bwa_* call may be made
	 *  while this is false: the import is delay-loaded, and a missing DLL is a crash at the call. */
	static bool IsReady();

	/** Why IsReady() is false, for a log line. Empty when ready. */
	static const FString& GetLoadError();

	/** const char* (UTF-8, may be null) -> FString. */
	static FString Str(const char* Utf8) { return Utf8 ? FString(UTF8_TO_TCHAR(Utf8)) : FString(); }

	/** bwa_last_error as text, "none given" when the engine has nothing to say. */
	static FString LastError(bwa_engine* Engine);

	/** Whether the plugin should turn Unreal's own audio off in a process with this command line.
	 *  Not in the editor or a commandlet, not when the project turned the setting off, not when
	 *  -nosound has done it already, and not against -enablesound, which asks for Unreal's audio.
	 *  Pure, so a test can ask every case. */
	static bool WantsUnrealAudioOff(bool bIsEditor, bool bIsCommandlet, const TCHAR* CommandLine, bool bSettingOn);

	/** The plugin turned Unreal's own audio off in this process when it loaded
	 *  (UBwaSettings::bTurnOffUnrealAudio, BwAudioModule.cpp). */
	static bool TurnedUnrealAudioOff();

	static FString VersionString(uint32 Version)
	{
		return FString::Printf(TEXT("%u.%u.%u"), (Version >> 16) & 0xff, (Version >> 8) & 0xff, Version & 0xff);
	}
};
