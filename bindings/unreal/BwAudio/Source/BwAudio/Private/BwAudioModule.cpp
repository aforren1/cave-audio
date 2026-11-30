// BwAudioModule.cpp - loads the native engine and refuses a mismatched one.
#include "BwaNative.h"
#include "BwaCluster.h"
#include "BwaStatics.h"
#include "BwaTypes.h"
#include "HAL/PlatformProcess.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"

DEFINE_LOG_CATEGORY(LogBwAudio);

namespace
{
	void* GDllHandle = nullptr;
	bool GNativeReady = false;
	FString GLoadError;
}

bool FBwaNative::IsReady() { return GNativeReady; }
const FString& FBwaNative::GetLoadError() { return GLoadError; }

FString FBwaNative::LastError(bwa_engine* Engine)
{
	const char* E = Engine ? bwa_last_error(Engine) : nullptr;
	return E ? FString(UTF8_TO_TCHAR(E)) : FString(TEXT("none given"));
}

class FBwAudioModule : public IModuleInterface
{
public:
	virtual void StartupModule() override
	{
		// The import is delay-loaded (BwAudioLibrary.Build.cs), so the DLL must be in the process
		// before the first bwa_* call resolves. Unreal does not search a plugin's ThirdParty
		// folder, so load it by full path. The same relative path holds in a packaged build,
		// where RuntimeDependencies staged the file.
		TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("BwAudio"));
		const FString BaseDir = Plugin.IsValid() ? Plugin->GetBaseDir() : FString();
#if PLATFORM_WINDOWS
		const FString DllPath = FPaths::ConvertRelativePathToFull(
			FPaths::Combine(BaseDir, TEXT("Binaries/ThirdParty/BwAudioLibrary/Win64/bw_audio.dll")));
#else
		const FString DllPath;
#endif
		if (DllPath.IsEmpty() || !FPaths::FileExists(DllPath))
		{
			GLoadError = FString::Printf(TEXT("the engine library is not staged at '%s'"), *DllPath);
		}
		else
		{
			GDllHandle = FPlatformProcess::GetDllHandle(*DllPath);
			if (!GDllHandle) GLoadError = FString::Printf(TEXT("'%s' did not load (a dependency is missing?)"), *DllPath);
		}

		if (GDllHandle)
		{
			// ABI guard, before any struct crosses the boundary. A stale DLL after an ABI break
			// runs with mismatched enum values and struct layouts: silent corruption, not a
			// crash. The header guarantees compatibility within a major.minor (bw_audio.h,
			// BWA_VERSION), so refuse on that. A patch difference passes.
			const uint32 Dll = bwa_get_version();
			if ((Dll >> 8) != (static_cast<uint32>(BWA_VERSION) >> 8))
			{
				GLoadError = FString::Printf(TEXT("ABI version mismatch: bw_audio.dll is %s, this plugin was compiled against %s"),
					*FBwaNative::VersionString(Dll), *FBwaNative::VersionString(BWA_VERSION));
			}
			else
			{
				// The struct-layout half of the same guard: bwa_source_preset is pure and writes
				// the DLL's own sizeof into struct_size.
				bwa_source_desc D;
				FMemory::Memzero(D);
				bwa_source_preset(BWA_SRC_DEFAULT, &D);
				bwa_tuning T;
				FMemory::Memzero(T);
				bwa_tuning_preset(BWA_SETUP_DEFAULT, &T);
				if (D.struct_size != sizeof(bwa_source_desc) || T.struct_size != sizeof(bwa_tuning))
				{
					GLoadError = FString::Printf(TEXT("struct layout mismatch: the DLL's bwa_source_desc is %u bytes (header %u), bwa_tuning %u (header %u)"),
						D.struct_size, static_cast<uint32>(sizeof(bwa_source_desc)), T.struct_size, static_cast<uint32>(sizeof(bwa_tuning)));
				}
			}
		}

		GNativeReady = GDllHandle != nullptr && GLoadError.IsEmpty();
		if (GNativeReady)
		{
			UE_LOG(LogBwAudio, Log, TEXT("[bw_audio] engine library %s loaded (header %s)"),
				*FBwaNative::VersionString(bwa_get_version()), *FBwaNative::VersionString(BWA_VERSION));
		}
		else
		{
			UE_LOG(LogBwAudio, Error, TEXT("[bw_audio] NO AUDIO ENGINE: %s. No BwAudio Engine will start. Restage the "
				"engine (build the bw_audio CMake target, or tools/unreal/stage.ps1) so the DLL matches this plugin."), *GLoadError);
		}
	}

	virtual void ShutdownModule() override
	{
		// Every ABwaEngine is gone by now: worlds are torn down before modules unload.
		GNativeReady = false;
		FBwaCluster::SetProvider(nullptr);
		FBwaCluster::ResetOverrides();
		FBwaTestSeams::Reset();
		if (GDllHandle)
		{
			FPlatformProcess::FreeDllHandle(GDllHandle);
			GDllHandle = nullptr;
		}
	}
};

IMPLEMENT_MODULE(FBwAudioModule, BwAudio)
