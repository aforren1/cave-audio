using UnrealBuildTool;

public class BwAudioNDisplay : ModuleRules
{
	public BwAudioNDisplay(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
		PublicDependencyModuleNames.AddRange(new string[] { "Core", "CoreUObject", "Engine", "BwAudio" });
		// The one place nDisplay is linked. It is a separate PLUGIN, not a module of BwAudio,
		// because a plugin's modules are all built whenever the plugin is enabled: a module that
		// names DisplayCluster would drag nDisplay into every project that wants audio.
		PrivateDependencyModuleNames.AddRange(new string[] { "DisplayCluster" });
	}
}