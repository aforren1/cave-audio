using UnrealBuildTool;

public class BwAudio : ModuleRules
{
	public BwAudio(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;

		// BwAudioLibrary is public: bw_audio.h is the authoritative contract, and C++ game code may
		// call any bwa_* function directly on ABwaEngine::GetHandle() (game thread only).
		PublicDependencyModuleNames.AddRange(new string[] { "Core", "CoreUObject", "Engine", "BwAudioLibrary" });
		PrivateDependencyModuleNames.AddRange(new string[] { "Projects", "DeveloperSettings", "Json" });
	}
}
