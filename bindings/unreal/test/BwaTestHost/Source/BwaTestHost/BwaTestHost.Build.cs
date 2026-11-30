using UnrealBuildTool;

public class BwaTestHost : ModuleRules
{
	public BwaTestHost(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
		PublicDependencyModuleNames.AddRange(new string[] { "Core", "CoreUObject", "Engine", "BwAudio" });
	}
}