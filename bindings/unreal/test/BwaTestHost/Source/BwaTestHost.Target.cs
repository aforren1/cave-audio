using UnrealBuildTool;

public class BwaTestHostTarget : TargetRules
{
	public BwaTestHostTarget(TargetInfo Target) : base(Target)
	{
		Type = TargetType.Game;
		DefaultBuildSettings = BuildSettingsVersion.Latest;
		IncludeOrderVersion = EngineIncludeOrderVersion.Latest;
		ExtraModuleNames.Add("BwaTestHost");
	}
}