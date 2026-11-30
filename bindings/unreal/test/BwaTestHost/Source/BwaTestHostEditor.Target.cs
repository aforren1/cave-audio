using UnrealBuildTool;

public class BwaTestHostEditorTarget : TargetRules
{
	public BwaTestHostEditorTarget(TargetInfo Target) : base(Target)
	{
		Type = TargetType.Editor;
		DefaultBuildSettings = BuildSettingsVersion.Latest;
		IncludeOrderVersion = EngineIncludeOrderVersion.Latest;
		ExtraModuleNames.Add("BwaTestHost");
		ExtraModuleNames.Add("BwaTests");
	}
}