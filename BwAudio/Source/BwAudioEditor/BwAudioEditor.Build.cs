using UnrealBuildTool;

public class BwAudioEditor : ModuleRules
{
	public BwAudioEditor(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
		PublicDependencyModuleNames.AddRange(new string[] { "Core", "CoreUObject", "Engine", "BwAudio" });
		PrivateDependencyModuleNames.AddRange(new string[] {
			"UnrealEd", "Slate", "SlateCore", "PropertyEditor", "ToolMenus", "DeveloperToolSettings", "DesktopPlatform", "InputCore", "Projects"
		});
	}
}
