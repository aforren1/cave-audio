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
	/** The default. All three panners re-solve at the tracked listener every block. */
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

/** The settings that describe the MACHINE or the RIG, and not a level: what the engine renders
 *  and to which device, at which rate and block size, the speaker layout, the desk fallback,
 *  where the tracker is, and the two measured latencies (motion to ears, swap to light). One
 *  struct in two places: the project's (UBwaSettings::Machine, Project Settings > Plugins >
 *  BwAudio, DefaultGame.ini) and a level's own (ABwaEngine::Machine, used only while that
 *  engine's Override Project Settings is on). The command line wins over both for one launch:
 *  FBwaEffectiveSettings (BwaStatics.h) is the rule. Everything here is read once, at bring-up. */
USTRUCT(BlueprintType)
struct BWAUDIO_API FBwaMachineSettings
{
	GENERATED_BODY()

	// ---- Output --------------------------------------------------------------------------------

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Output")
	EBwaProfile Profile = EBwaProfile::Binaural;

	/** The surveyed speaker geometry, relative to the BwAudio content folder. EMPTY runs the
	 *  engine's built-in 26-speaker grid, the only way to opt into it. A non-empty path MUST load:
	 *  on a failed load the engine logs the reason and REFUSES to start, so a session never pans
	 *  over geometry that is not the one in the room. Binaural is the exception: it drives no
	 *  speakers, so a missing file there runs the default grid with one log line. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Output", meta = (BwaFile = "json"))
	FString LayoutFile = TEXT("cave_layout.json");

	/** Auto: a headphone profile tries WASAPI then ASIO, the array tries ASIO, and either falls
	 *  back to the SILENT offline sink. Naming a backend is a demand: a missing device fails the
	 *  start loudly. Null forces the offline sink. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Output")
	EBwaSink Sink = EBwaSink::Auto;

	/** The device to open: the exact friendly name or stable id from UBwaStatics::GetDevices.
	 *  Empty = the backend's default. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Output")
	FString Device;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Output", meta = (Bitmask, BitmaskEnum = "/Script/BwAudio.EBwaSinkFlags"))
	int32 SinkFlags = 0;

	/** Hz. 48000 is the validated rate. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Output", meta = (ClampMin = "8000"))
	int32 SampleRate = 48000;

	/** The render quantum in frames, and the device period hint. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Output", meta = (ClampMin = "16"))
	int32 BlockSize = 256;

	// ---- Desk fallback -------------------------------------------------------------------------

	/** What to run when the primary device above is NOT on this machine: a rig level opened at a
	 *  desk. Decided once, before the engine is created, from the device LISTS. A listed device
	 *  that fails to open still fails the start (or runs silent under Auto). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Desk Fallback")
	EBwaFallbackProfile FallbackProfile = EBwaFallbackProfile::None;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Desk Fallback", meta = (EditCondition = "FallbackProfile != EBwaFallbackProfile::None"))
	EBwaSink FallbackSink = EBwaSink::Auto;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Desk Fallback", meta = (EditCondition = "FallbackProfile != EBwaFallbackProfile::None"))
	FString FallbackDevice;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Desk Fallback", meta = (Bitmask, BitmaskEnum = "/Script/BwAudio.EBwaSinkFlags", EditCondition = "FallbackProfile != EBwaFallbackProfile::None"))
	int32 FallbackSinkFlags = 0;

	/** On: the fallback is taken only in the editor (PIE included) and in non-shipping builds. A
	 *  Shipping build then behaves as if Fallback Profile were None. On a node of a running
	 *  cluster the fallback needs the rehearsal opt-in as well (UBwaSettings::
	 *  bDeskFallbackOnCluster, or -BwaDeskFallback), and never runs in a Shipping build there,
	 *  whatever this says: a cluster node is the rig. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Desk Fallback", meta = (EditCondition = "FallbackProfile != EBwaFallbackProfile::None"))
	bool bFallbackOnlyInDevBuilds = true;

	// ---- Tracker (used only while the engine's Feed Listener is off) ----------------------------

	/** The Motive host IP, for the command handshake and rigid-body names. Empty = multicast only. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Tracker", meta = (DisplayName = "NatNet Server"))
	FString NatNetServer;

	/** The rigid body to follow, a numeric streaming id or a name (names need the server above).
	 *  Empty = the first rigid body in the frame. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Tracker", meta = (DisplayName = "NatNet Rigid Body"))
	FString NatNetRigidBody;

	/** The IP address of THIS machine's network adapter that receives the NatNet stream, for a
	 *  machine with several (Dante, Wi-Fi, a VPN). Empty = the engine decides: the adapter that
	 *  routes to NatNet Server, else the operating system's default. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Tracker", meta = (DisplayName = "NatNet Local Interface"))
	FString NatNetLocalInterface;

	/** The multicast group Motive streams to (Motive: Streaming > Multicast Interface). Empty =
	 *  239.255.42.99, the NatNet default. With NatNet Server set, the engine follows the group and
	 *  port Motive reports. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Tracker", meta = (DisplayName = "NatNet Multicast Group"))
	FString NatNetMulticastGroup;

	/** The UDP port the stream arrives on. 0 = 1511, the NatNet default. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Tracker", meta = (ClampMin = "0", ClampMax = "65535", DisplayName = "NatNet Data Port"))
	int32 NatNetDataPort = 0;

	/** Motive's command port, for the handshake. 0 = 1510, the NatNet default. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Tracker", meta = (ClampMin = "0", ClampMax = "65535", DisplayName = "NatNet Command Port"))
	int32 NatNetCommandPort = 0;

	/** Lead the tracked position by the measured motion-to-ears latency, in seconds. 0 = off. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Tracker", meta = (ClampMin = "0", ClampMax = "0.2"))
	float PosePredictionSeconds = 0.f;

	// ---- AV sync -------------------------------------------------------------------------------

	/** The MEASURED time from a frame's buffer swap to its light leaving the display, in seconds.
	 *  PlayAtHostTime adds it. 0 = unknown, treated as none. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "AV Sync", meta = (ClampMin = "0"))
	float DisplayLatencySeconds = 0.f;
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
	/** The static room_eq cuts are bypassed now: the listener is off their one measurement point, or
	 *  an extra listener is set. Filled whatever bValid says. */
	UPROPERTY(BlueprintReadOnly, Category = "BwAudio") bool bRoomEqBypassed = false;
	/** Times the static room_eq cuts went to bypass since start. */
	UPROPERTY(BlueprintReadOnly, Category = "BwAudio") int64 RoomEqBypasses = 0;
	/** The layout's eq filters are room-measured (--room-eq): room correction at one point, never bypassed. */
	UPROPERTY(BlueprintReadOnly, Category = "BwAudio") bool bEqRoomMeasured = false;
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
