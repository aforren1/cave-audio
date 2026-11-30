// BwaTypes.h - the Blueprint-facing mirrors of the bw_audio.h enums and readback structs. The
// VALUES are the C enum values (BwaTypes.cpp static_asserts each one), so a cast is the whole
// conversion. bw_audio.h stays the contract: C++ code may use the C types directly.
#pragma once

#include "CoreMinimal.h"
#include "BwaTypes.generated.h"

BWAUDIO_API DECLARE_LOG_CATEGORY_EXTERN(LogBwAudio, Log, All);

/** What the engine renders, fixed at start. */
UENUM(BlueprintType)
enum class EBwaProfile : uint8
{
	/** The speaker array. Listener position only. */
	Cave = 0,
	/** Direct per-source binaural to a stereo device. Full head pose. */
	Binaural = 1,
	/** The array render auditioned as virtual speakers on headphones. */
	CaveSim = 2,
	/** The array, plus the CaveSim monitor on the default stereo device. */
	CaveBoth = 3,
};

/** A headphone profile to run when the primary device is not on this machine. */
UENUM(BlueprintType)
enum class EBwaFallbackProfile : uint8
{
	None = 0,
	Binaural = 1,
	CaveSim = 2,
};

/** Output-device policy. Naming a backend is a demand: a missing device fails the start. */
UENUM(BlueprintType)
enum class EBwaSink : uint8
{
	Auto = 0,
	Asio = 1 UMETA(DisplayName = "ASIO"),
	Null = 2 UMETA(DisplayName = "Null (silent)"),
	/** No device and no audio thread: C++ pumps blocks with ABwaEngine::RenderBlock. Tests. */
	Manual = 3 UMETA(DisplayName = "Manual (offline render)"),
	Wasapi = 4 UMETA(DisplayName = "WASAPI"),
	CoreAudio = 5,
	Alsa = 6 UMETA(DisplayName = "ALSA"),
	AAudio = 7,
	Jack = 8 UMETA(DisplayName = "JACK"),
};

UENUM(BlueprintType, meta = (Bitflags, UseEnumValuesAsMaskValuesInEditor = "true"))
enum class EBwaSinkFlags : uint8
{
	None = 0 UMETA(Hidden),
	/** Take the endpoint from every other application (WASAPI exclusive). */
	Exclusive = 1,
	/** Fail the open rather than let the OS resample. */
	ExactRate = 2,
	/** The smallest device buffer the backend can take. */
	TightBuffer = 4,
	/** Browser sink only. */
	DeepBuffer = 8,
};
ENUM_CLASS_FLAGS(EBwaSinkFlags);

UENUM(BlueprintType)
enum class EBwaPanner : uint8
{
	/** Listener-relative, for a moving observer: the CAVE case. */
	Dbap = 0 UMETA(DisplayName = "DBAP"),
	Spcap = 1 UMETA(DisplayName = "SPCAP"),
	Vbap = 2 UMETA(DisplayName = "VBAP"),
};

UENUM(BlueprintType)
enum class EBwaSpreadMode : uint8
{
	Lobe = 0,
	Mdap = 1 UMETA(DisplayName = "MDAP"),
	Spectral = 2,
};

UENUM(BlueprintType)
enum class EBwaBedDecoder : uint8
{
	Default = 0,
	AllRad = 1 UMETA(DisplayName = "AllRAD"),
	Epad = 2 UMETA(DisplayName = "EPAD"),
	/** The layout file's imported bed_decode block. */
	Layout = 3,
};

UENUM(BlueprintType)
enum class EBwaBedRenderer : uint8
{
	Matrix = 0,
	Parametric = 1,
};

/** How the listener uses the install: a starting point for the live rendering knobs. */
UENUM(BlueprintType)
enum class EBwaSetup : uint8
{
	Default = 0,
	Seated = 1,
	Roaming = 2,
};

/** The engine's built-in acoustic materials. */
UENUM(BlueprintType)
enum class EBwaMaterialPreset : uint8
{
	Generic = 0,
	Brick,
	Concrete,
	Ceramic,
	Gravel,
	Carpet,
	Glass,
	Plaster,
	Wood,
	Metal,
	Rock,
};

UENUM(BlueprintType)
enum class EBwaDirectivity : uint8
{
	Omni = 0,
	Cardioid = 1,
	Figure8 = 2 UMETA(DisplayName = "Figure 8"),
};

/** What a source IS: the engine fills a complete configuration for each. */
UENUM(BlueprintType)
enum class EBwaSourceKind : uint8
{
	Default = 0,
	Prop = 1,
	Voice = 2,
	Ambience = 3,
	Ui = 4 UMETA(DisplayName = "UI"),
};

UENUM(BlueprintType)
enum class EBwaTestKind : uint8
{
	Off = 0,
	Sine = 1,
	Noise = 2,
};

UENUM(BlueprintType)
enum class EBwaTrackerState : uint8
{
	/** No tracker connected, or no engine. */
	Disconnected = 0,
	/** Connected, no frames arriving: check the stream, the network, the port. */
	NoData = 1,
	/** Frames arrive, the followed rigid body has no pose: check its id or name. */
	NoBody = 2,
	Live = 3,
};

/** bwa_health: was the device callback starved, and by whom. */
USTRUCT(BlueprintType)
struct FBwaHealth
{
	GENERATED_BODY()

	/** False: this configuration cannot observe a dropout, so the counts mean nothing. */
	UPROPERTY(BlueprintReadOnly, Category = "BwAudio") bool bValid = false;
	UPROPERTY(BlueprintReadOnly, Category = "BwAudio") int64 Blocks = 0;
	UPROPERTY(BlueprintReadOnly, Category = "BwAudio") int64 Xruns = 0;
	UPROPERTY(BlueprintReadOnly, Category = "BwAudio") int64 DroppedFrames = 0;
	UPROPERTY(BlueprintReadOnly, Category = "BwAudio") int64 DriverResyncs = 0;
	UPROPERTY(BlueprintReadOnly, Category = "BwAudio") int64 LateBlocks = 0;
	UPROPERTY(BlueprintReadOnly, Category = "BwAudio") int64 StreamStarves = 0;
	UPROPERTY(BlueprintReadOnly, Category = "BwAudio") float PeakLoad = 0.f;
	UPROPERTY(BlueprintReadOnly, Category = "BwAudio") bool bDeviceLost = false;
};

/** bwa_clock_model: how fast the device clock runs against the host clock. */
USTRUCT(BlueprintType)
struct FBwaClockModel
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadOnly, Category = "BwAudio") bool bValid = false;
	UPROPERTY(BlueprintReadOnly, Category = "BwAudio") double Ppm = 0.0;
	UPROPERTY(BlueprintReadOnly, Category = "BwAudio") double PpmSigma = 0.0;
	UPROPERTY(BlueprintReadOnly, Category = "BwAudio") double RateHz = 0.0;
	UPROPERTY(BlueprintReadOnly, Category = "BwAudio") double SpanSeconds = 0.0;
	UPROPERTY(BlueprintReadOnly, Category = "BwAudio") double JitterNs = 0.0;
	UPROPERTY(BlueprintReadOnly, Category = "BwAudio") int32 Stamps = 0;
};
