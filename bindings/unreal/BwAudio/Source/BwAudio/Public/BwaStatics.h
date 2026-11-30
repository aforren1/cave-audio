// BwaStatics.h - the engine-free calls (no ABwaEngine needed), project settings, the rule that
// decides which machine settings an engine runs with, and the test seams. Everything here is
// game-thread only, like every other bw_audio call.
#pragma once

#include "CoreMinimal.h"
#include "Engine/DeveloperSettings.h"
#include "Kismet/BlueprintFunctionLibrary.h"
#include "BwaTypes.h"
#include "BwaStatics.generated.h"

/** Project Settings > Plugins > BwAudio. */
UCLASS(config = Game, defaultconfig, meta = (DisplayName = "BwAudio"))
class BWAUDIO_API UBwaSettings : public UDeveloperSettings
{
	GENERATED_BODY()

public:
	/** The folder under the project's Content directory that holds everything the native engine
	 *  opens by itself: speaker layouts, constraints.json and the audio files. The engine decodes
	 *  .wav/.flac/.mp3 with its own decoder, so these are raw files, not imported assets. Every
	 *  relative path on a BwAudio component is relative to this folder. A packaged build must
	 *  stage it as loose files: add it to Project Settings > Packaging > "Additional Non-Asset
	 *  Directories To Copy" (Tools > BwAudio > Check Project does that). */
	UPROPERTY(config, EditAnywhere, Category = "Files")
	FString ContentSubfolder = TEXT("BwAudio");

	/** Keep Unreal's own audio device closed in game processes: the packaged game, a -game launch
	 *  and every nDisplay node. Unreal has no setting for that, only the -nosound switch, so the
	 *  plugin makes Unreal's audio start-up fail when it loads (the log then has the warning
	 *  "Audio Device Manager Initialization Failed!"). The bw_audio engine is then the only thing
	 *  that opens an audio device. Never in the editor, PIE included: the editor keeps its audio.
	 *  To keep Unreal's audio for one launch, add -enablesound to the command line. The change
	 *  takes effect at the next launch. */
	UPROPERTY(config, EditAnywhere, Category = "Unreal Audio", meta = (DisplayName = "Turn Off Unreal Audio In Game", ConfigRestartRequired = true))
	bool bTurnOffUnrealAudio = true;

	/** The machine and rig settings of every BwAudio Engine in the project: the output, the
	 *  speaker layout, the desk fallback and the tracker connection. An engine uses these unless
	 *  its own Override Project Settings is on. The command line wins over both for one launch:
	 *  -BwaProfile=, -BwaSink=, -BwaDevice=, -BwaLayout=. Read when an engine starts. */
	UPROPERTY(config, EditAnywhere, Category = "Machine")
	FBwaMachineSettings Machine;

	/** Allow the desk fallback on the node of a running cluster that OWNS audio, to rehearse a
	 *  cluster on a workstation. Off: a cluster node never takes the fallback, because on the rig
	 *  a missing device is a fault to see. Non-Shipping builds only. Leave it off in a project
	 *  that runs on the rig, and use the command-line switch -BwaDeskFallback for a rehearsal. */
	UPROPERTY(config, EditAnywhere, Category = "Machine", meta = (DisplayName = "Desk Fallback On A Cluster Node (Rehearsal)"))
	bool bDeskFallbackOnCluster = false;

	virtual FName GetCategoryName() const override { return TEXT("Plugins"); }
};

/** Where an effective setting comes from. */
enum class EBwaSettingSource : uint8
{
	Project,        // UBwaSettings (Project Settings > Plugins > BwAudio)
	Level,          // the ABwaEngine's own values, with its Override Project Settings on
	CommandLine,    // a -Bwa switch of this launch
};

/** The -Bwa switches of one command line. Every switch that starts with -Bwa belongs to this
 *  plugin, so one that is not in the list below is an error and not ignored: a misspelled switch
 *  on the rig must not run the default in silence.
 *
 *    -BwaProfile=Cave|Binaural|CaveSim|CaveBoth
 *    -BwaSink=Auto|Asio|Null|Manual|Wasapi|CoreAudio|Alsa|AAudio|Jack
 *    -BwaDevice=<name or id>     "default" = the backend's default device
 *    -BwaLayout=<file>           "default" = the built-in default grid
 *    -BwaDeskFallback            allow the desk fallback on the cluster node that owns audio
 *
 *  A value with spaces is quoted the Unreal way, -BwaDevice="Digiface Dante", or as one whole
 *  argument, "-BwaDevice=Digiface Dante". Names and enum values ignore case. */
struct BWAUDIO_API FBwaCommandLine
{
	TOptional<EBwaProfile> Profile;
	TOptional<EBwaSink> Sink;
	TOptional<FString> Device;      // set and empty: the backend's default device
	TOptional<FString> Layout;      // set and empty: the built-in default grid
	bool bDeskFallback = false;
	/** One entry per switch that cannot be used. Not empty: no engine starts. */
	TArray<FString> Errors;

	/** Pure: the same string gives the same answer in any process. */
	static FBwaCommandLine Parse(const TCHAR* CommandLine);
	/** This process's command line, parsed once and again only when it changes. */
	static const FBwaCommandLine& OfProcess();
};

/** The machine settings one engine runs with, and where each came from. Precedence: the command
 *  line, then the level's own values when its override switch is on, then the project's. */
struct BWAUDIO_API FBwaEffectiveSettings
{
	FBwaMachineSettings Values;
	/** The rehearsal opt-in: the desk fallback may run on the cluster node that owns audio. */
	bool bDeskFallbackOnCluster = false;

	/** Project or Level: the source of every value the command line did not set. */
	EBwaSettingSource Base = EBwaSettingSource::Project;
	EBwaSettingSource ProfileFrom = EBwaSettingSource::Project;
	EBwaSettingSource SinkFrom = EBwaSettingSource::Project;
	EBwaSettingSource DeviceFrom = EBwaSettingSource::Project;
	EBwaSettingSource LayoutFrom = EBwaSettingSource::Project;
	/** Project or CommandLine. A level cannot turn this on. */
	EBwaSettingSource DeskFallbackOnClusterFrom = EBwaSettingSource::Project;

	/** The command line's errors. ABwaEngine adds one of its own at bring-up, on the node that
	 *  owns audio, which this rule cannot find because it reads no disk: a -BwaLayout file that
	 *  does not exist. Not empty: the engine must not start. */
	TArray<FString> Errors;
	bool IsValid() const { return Errors.Num() == 0; }

	/** Every value with its source, on one line: what ABwaEngine logs at start. */
	FString Describe() const;

	/** Pure. Level is null for an engine that does not override the project. */
	static FBwaEffectiveSettings Resolve(const FBwaMachineSettings& Project, bool bProjectDeskFallbackOnCluster,
	                                     const FBwaMachineSettings* Level, const FBwaCommandLine& CommandLine)
	{
		FBwaEffectiveSettings Out;
		Out.Assign(Project, bProjectDeskFallbackOnCluster, Level, CommandLine);
		return Out;
	}
	static FBwaEffectiveSettings Resolve(const FBwaMachineSettings& Project, bool bProjectDeskFallbackOnCluster,
	                                     const FBwaMachineSettings* Level, const TCHAR* CommandLine)
	{
		return Resolve(Project, bProjectDeskFallbackOnCluster, Level, FBwaCommandLine::Parse(CommandLine));
	}
	/** The same rule, written into this object. The editor asks every frame for every engine in
	 *  the level (the Details status, the debug view), and assigning in place keeps the strings'
	 *  storage where a fresh object would allocate each one again. */
	void Assign(const FBwaMachineSettings& Project, bool bProjectDeskFallbackOnCluster,
	            const FBwaMachineSettings* Level, const FBwaCommandLine& CommandLine);

	static const TCHAR* SourceText(EBwaSettingSource Source);
};

UCLASS()
class BWAUDIO_API UBwaStatics : public UBlueprintFunctionLibrary
{
	GENERATED_BODY()

public:
	/** The absolute folder relative paths resolve against: <Project>/Content/<ContentSubfolder>. */
	UFUNCTION(BlueprintPure, Category = "BwAudio|Files")
	static FString GetContentDir();

	/** Where the engine reads a clip or layout path from. A relative path is relative to
	 *  GetContentDir(). An ABSOLUTE path is used as it is: write a generated clip anywhere and
	 *  pass its full path. That is a contract. Empty stays empty. */
	UFUNCTION(BlueprintPure, Category = "BwAudio|Files")
	static FString ResolveAssetPath(const FString& Path);

	/** Whether the device a (profile, sink, device) request would open is LISTED on this machine:
	 *  bwa_device_present. It opens nothing. The desk fallback asks this before the engine is
	 *  created. Listed is not attached: an installed ASIO driver with no hardware reads true. */
	UFUNCTION(BlueprintPure, Category = "BwAudio|Devices")
	static bool IsDevicePresent(EBwaProfile Profile, EBwaSink Sink, const FString& Device);

	/** Every device a backend offers, in enumeration order: the exact strings Device accepts.
	 *  Auto, Null and Manual list nothing. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio|Devices")
	static TArray<FString> GetDevices(EBwaSink Backend);

	/** The stable ids of the same devices. Prefer an id when you persist a choice. */
	UFUNCTION(BlueprintCallable, Category = "BwAudio|Devices")
	static TArray<FString> GetDeviceIds(EBwaSink Backend);

	/** The engine's host clock, nanoseconds: QPC on Windows. Only differences mean anything. */
	UFUNCTION(BlueprintPure, Category = "BwAudio|Clock")
	static int64 GetHostTimeNs();

	/** "0.23.3": the loaded engine library's version, or empty when it did not load. */
	UFUNCTION(BlueprintPure, Category = "BwAudio")
	static FString GetNativeVersion();

	/** Whether bw_audio.dll loaded and matches the header this plugin was compiled against. When
	 *  false no ABwaEngine starts, and the log says why. */
	UFUNCTION(BlueprintPure, Category = "BwAudio")
	static bool IsNativeLibraryReady();

	/** The dsp sample to start a sound on so that it is HEARD when a video frame is SEEN, given
	 *  the host time of that frame's buffer swap:
	 *    pairDsp + (swapNs + displayLatency - pairNs) * rate - outputLatency
	 *  rounded to the nearest sample and clamped at 0. (PairDspSample, PairHostTimeNs) is an
	 *  ABwaEngine::GetClock pair. A display latency that is negative or not a number counts as 0,
	 *  one above MaxDisplayLatencySeconds as that. A rate that is not positive and finite gives 0. */
	static uint64 DspTimeFramesForHostTime(uint64 PairDspSample, uint64 PairHostTimeNs, double RateHz,
	                                       uint64 SwapHostTimeNs, double DisplayLatencySeconds,
	                                       uint32 OutputLatencyFrames);

	/** A larger display latency is a unit error (milliseconds typed as seconds). */
	static constexpr double MaxDisplayLatencySeconds = 10.0;
};

/** Test seams, all unset in use. They stand in for facts no test machine can stage: the build
 *  kind, a primary device that is listed and does not open, a device with an output latency, the
 *  command line of the process. */
struct BWAUDIO_API FBwaTestSeams
{
	static TFunction<bool()> EditorCheck;        // stands in for GIsEditor
	static TFunction<bool()> DevBuildCheck;      // stands in for !UE_BUILD_SHIPPING
	static TFunction<bool()> PresentCheck;       // replaces the device-list answer at bring-up
	static TOptional<FString> CommandLine;       // stands in for FCommandLine::Get() where the -Bwa switches are read
	static TFunction<uint32()> OutputLatencyCheck;
	static double ListenerSearchWarnSeconds;     // 10 in use
	static double ClusterFrameWaitSeconds;       // 2 in use: how long a cluster origin that is not named yet is waited for
	// Runs inside the pump, between the event drains and the post-commit pass: the window in
	// which a real audio thread can end a voice after its event was looked for and before its
	// is-playing flag is read. A test renders a block there to stage that race on purpose.
	static TFunction<void()> AfterDrain;
	static void Reset();
};
