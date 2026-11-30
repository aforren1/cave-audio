using System.IO;
using UnrealBuildTool;

public class BwaTests : ModuleRules
{
	public BwaTests(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
		PrivateDependencyModuleNames.AddRange(new string[] {
			"Core", "CoreUObject", "Engine", "UnrealEd", "DeveloperToolSettings", "BwAudio", "BwAudioEditor", "BwAudioLibrary",
			"Slate", "SlateCore", "PropertyEditor", "Projects"
		});

		// run_unreal_tests.cmake writes this marker when it stages the nDisplay configuration (the
		// nDisplay and BwAudioNDisplay plugins enabled). Without it the suite links no nDisplay,
		// which is the other half of the proof: BwAudio builds and runs in a project without it.
		bool bNDisplay = Target.ProjectFile != null && File.Exists(Path.Combine(Target.ProjectFile.Directory.FullName, "ndisplay.enabled"));
		PrivateDefinitions.Add("WITH_BWA_NDISPLAY=" + (bNDisplay ? "1" : "0"));
		if (bNDisplay)
		{
			PrivateDependencyModuleNames.AddRange(new string[] { "BwAudioNDisplay", "DisplayCluster" });
		}
	}
}