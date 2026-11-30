// BwAudioLibrary - the native bw_audio engine as an external module: the header, the import
// library and the DLL. None of the three is committed. The CMake build stages them after every
// build of the bw_audio target (root CMakeLists.txt, "stage the engine into the Unreal plugin"),
// and tools/unreal/stage.ps1 stages a release download the same way.
//
//   Source/ThirdParty/BwAudioLibrary/include/bw_audio.h        the ABI the binding compiles against
//   Source/ThirdParty/BwAudioLibrary/<Platform>/bw_audio.lib   the import library
//   Binaries/ThirdParty/BwAudioLibrary/<Platform>/bw_audio.dll the engine (Steam Audio is linked in)
//
// The DLL is delay-loaded: Unreal loads plugin modules before it knows this folder, so the BwAudio
// module loads it by full path in StartupModule (BwAudioModule.cpp), then checks its version
// against the header. RuntimeDependencies is what puts it in a packaged build.
using System.IO;
using UnrealBuildTool;

public class BwAudioLibrary : ModuleRules
{
	public BwAudioLibrary(ReadOnlyTargetRules Target) : base(Target)
	{
		Type = ModuleType.External;

		string IncludeDir = Path.Combine(ModuleDirectory, "include");
		if (!File.Exists(Path.Combine(IncludeDir, "bw_audio.h")))
		{
			throw new BuildException("BwAudio: " + Path.Combine(IncludeDir, "bw_audio.h") + " is missing. " +
				"The engine header and binaries are build output: build the bw_audio CMake target, " +
				"or run tools/unreal/stage.ps1 against a release download.");
		}
		PublicSystemIncludePaths.Add(IncludeDir);

		// One block per platform. Only Win64 is staged and tested so far: the other desktops need
		// their own library name (libbw_audio.so / .dylib), an rpath instead of a delay load, and
		// a line in BwAudioModule.cpp's library path.
		if (Target.Platform == UnrealTargetPlatform.Win64)
		{
			string Lib = Path.Combine(ModuleDirectory, "Win64", "bw_audio.lib");
			string Dll = Path.Combine(PluginDirectory, "Binaries", "ThirdParty", "BwAudioLibrary", "Win64", "bw_audio.dll");
			if (!File.Exists(Lib) || !File.Exists(Dll))
			{
				throw new BuildException("BwAudio: the staged engine is incomplete. Expected " + Lib +
					" and " + Dll + ". Build the bw_audio CMake target, or run tools/unreal/stage.ps1.");
			}
			PublicAdditionalLibraries.Add(Lib);
			PublicDelayLoadDLLs.Add("bw_audio.dll");
			RuntimeDependencies.Add("$(PluginDir)/Binaries/ThirdParty/BwAudioLibrary/Win64/bw_audio.dll");
		}
	}
}
