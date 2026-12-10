#include "BwaStatics.h"
#include "BwaCluster.h"
#include "BwaNative.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"

// The Blueprint enums are cast straight to the C enums, so pin every value.
static_assert((int)EBwaProfile::Cave == BWA_PROFILE_CAVE && (int)EBwaProfile::Binaural == BWA_PROFILE_BINAURAL &&
              (int)EBwaProfile::CaveSim == BWA_PROFILE_CAVE_SIM && (int)EBwaProfile::CaveBoth == BWA_PROFILE_CAVE_BOTH, "bwa_profile");
static_assert((int)EBwaFallbackProfile::Binaural == BWA_PROFILE_BINAURAL && (int)EBwaFallbackProfile::CaveSim == BWA_PROFILE_CAVE_SIM, "fallback profile");
static_assert((int)EBwaSink::Auto == BWA_SINK_AUTO && (int)EBwaSink::Asio == BWA_SINK_ASIO && (int)EBwaSink::Null == BWA_SINK_NULL &&
              (int)EBwaSink::Manual == BWA_SINK_MANUAL && (int)EBwaSink::Wasapi == BWA_SINK_WASAPI &&
              (int)EBwaSink::CoreAudio == BWA_SINK_COREAUDIO && (int)EBwaSink::Alsa == BWA_SINK_ALSA &&
              (int)EBwaSink::AAudio == BWA_SINK_AAUDIO && (int)EBwaSink::Jack == BWA_SINK_JACK, "bwa_sink_type");
static_assert((uint32)EBwaSinkFlags::Exclusive == BWA_SINK_FLAG_EXCLUSIVE && (uint32)EBwaSinkFlags::ExactRate == BWA_SINK_FLAG_EXACT_RATE &&
              (uint32)EBwaSinkFlags::TightBuffer == BWA_SINK_FLAG_TIGHT_BUFFER && (uint32)EBwaSinkFlags::DeepBuffer == BWA_SINK_FLAG_DEEP_BUFFER, "sink flags");
static_assert((int)EBwaPanner::Dbap == BWA_PAN_DBAP && (int)EBwaPanner::Spcap == BWA_PAN_SPCAP && (int)EBwaPanner::Vbap == BWA_PAN_VBAP, "bwa_panner");
static_assert((int)EBwaSpreadMode::Lobe == BWA_SPREAD_LOBE && (int)EBwaSpreadMode::Mdap == BWA_SPREAD_MDAP && (int)EBwaSpreadMode::Spectral == BWA_SPREAD_SPECTRAL, "bwa_spread_mode");
static_assert((int)EBwaBedDecoder::Default == BWA_DECODE_DEFAULT && (int)EBwaBedDecoder::AllRad == BWA_DECODE_ALLRAD &&
              (int)EBwaBedDecoder::Epad == BWA_DECODE_EPAD && (int)EBwaBedDecoder::Layout == BWA_DECODE_LAYOUT, "bwa_bed_decoder");
static_assert((int)EBwaBedRenderer::Matrix == BWA_BED_MATRIX && (int)EBwaBedRenderer::Parametric == BWA_BED_PARAMETRIC, "bwa_bed_renderer");
static_assert((int)EBwaSetup::Default == BWA_SETUP_DEFAULT && (int)EBwaSetup::Seated == BWA_SETUP_SEATED && (int)EBwaSetup::Roaming == BWA_SETUP_ROAMING, "bwa_setup");
static_assert((int)EBwaMaterialPreset::Generic == BWA_MAT_GENERIC && (int)EBwaMaterialPreset::Brick == BWA_MAT_BRICK &&
              (int)EBwaMaterialPreset::Concrete == BWA_MAT_CONCRETE && (int)EBwaMaterialPreset::Ceramic == BWA_MAT_CERAMIC &&
              (int)EBwaMaterialPreset::Gravel == BWA_MAT_GRAVEL && (int)EBwaMaterialPreset::Carpet == BWA_MAT_CARPET &&
              (int)EBwaMaterialPreset::Glass == BWA_MAT_GLASS && (int)EBwaMaterialPreset::Plaster == BWA_MAT_PLASTER &&
              (int)EBwaMaterialPreset::Wood == BWA_MAT_WOOD && (int)EBwaMaterialPreset::Metal == BWA_MAT_METAL &&
              (int)EBwaMaterialPreset::Rock == BWA_MAT_ROCK, "bwa_material_type");
static_assert((int)EBwaDirectivity::Omni == BWA_DIR_OMNI && (int)EBwaDirectivity::Cardioid == BWA_DIR_CARDIOID && (int)EBwaDirectivity::Figure8 == BWA_DIR_FIGURE8, "bwa_directivity");
static_assert((int)EBwaSourceKind::Default == BWA_SRC_DEFAULT && (int)EBwaSourceKind::Prop == BWA_SRC_PROP && (int)EBwaSourceKind::Voice == BWA_SRC_VOICE &&
              (int)EBwaSourceKind::Ambience == BWA_SRC_AMBIENCE && (int)EBwaSourceKind::Ui == BWA_SRC_UI, "bwa_source_kind");
static_assert((int)EBwaTestKind::Off == BWA_TEST_OFF && (int)EBwaTestKind::Sine == BWA_TEST_SINE && (int)EBwaTestKind::Noise == BWA_TEST_NOISE, "bwa_test_kind");
static_assert((int)EBwaTrackerState::Disconnected == BWA_TRACKER_DISCONNECTED && (int)EBwaTrackerState::NoData == BWA_TRACKER_NO_DATA &&
              (int)EBwaTrackerState::NoBody == BWA_TRACKER_NO_BODY && (int)EBwaTrackerState::Live == BWA_TRACKER_LIVE, "bwa_tracker_state");

// ---- FBwaCluster --------------------------------------------------------------------------------

TFunction<bool()> FBwaCluster::OwnsAudioPredicate;
TFunction<USceneComponent*(UWorld*)> FBwaCluster::ListenerProvider;
TFunction<double(UWorld*)> FBwaCluster::FrameTimeProvider;
static IBwaClusterProvider* GClusterProvider = nullptr;

void FBwaCluster::SetProvider(IBwaClusterProvider* Provider) { GClusterProvider = Provider; }
IBwaClusterProvider* FBwaCluster::GetProvider() { return GClusterProvider; }

bool FBwaCluster::AskOwnsAudio(FString& OutWhy)
{
	if (OwnsAudioPredicate)
	{
		const bool bOwns = OwnsAudioPredicate();
		OutWhy = TEXT("FBwaCluster::OwnsAudioPredicate");
		return bOwns;
	}
	if (GClusterProvider && GClusterProvider->IsClusterSession())
	{
		const bool bOwns = GClusterProvider->OwnsAudio();
		OutWhy = GClusterProvider->GetProviderName() + TEXT(": ") + GClusterProvider->DescribeNode();
		return bOwns;
	}
	OutWhy = TEXT("no cluster session");
	return true;
}

void FBwaCluster::ResetOverrides()
{
	OwnsAudioPredicate = nullptr;
	ListenerProvider = nullptr;
	FrameTimeProvider = nullptr;
}

// ---- FBwaCommandLine ----------------------------------------------------------------------------

namespace
{
	const TCHAR* const DefaultWord = TEXT("default");

	// The generated _MAX entry is the last one and is not a value anybody may ask for.
	template <typename TEnum>
	FString AcceptedNames()
	{
		const UEnum* Enum = StaticEnum<TEnum>();
		TArray<FString> Names;
		for (int32 i = 0; i < Enum->NumEnums() - 1; ++i) Names.Add(Enum->GetNameStringByIndex(i));
		return FString::Join(Names, TEXT(", "));
	}

	template <typename TEnum>
	bool ParseEnum(const FString& Text, TEnum& Out)
	{
		const UEnum* Enum = StaticEnum<TEnum>();
		for (int32 i = 0; i < Enum->NumEnums() - 1; ++i)
		{
			if (Enum->GetNameStringByIndex(i).Equals(Text, ESearchCase::IgnoreCase))
			{
				Out = static_cast<TEnum>(Enum->GetValueByIndex(i));
				return true;
			}
		}
		return false;
	}

	template <typename TEnum>
	FString EnumName(TEnum Value) { return StaticEnum<TEnum>()->GetNameStringByValue(static_cast<int64>(Value)); }

	// The same switch twice is an error only when the two disagree: a launcher may add a switch
	// the script already has, and then nothing is ambiguous.
	template <typename T>
	void SetOnce(TOptional<T>& Slot, const T& Value, const TCHAR* Switch, const FString& Shown, TArray<FString>& Errors, TMap<FString, FString>& Seen)
	{
		if (const FString* Before = Seen.Find(Switch))
		{
			if (!(Slot.IsSet() && Slot.GetValue() == Value))
			{
				Errors.Add(FString::Printf(TEXT("-%s is on the command line twice with different values ('%s' and '%s'). Give it once."), Switch, **Before, *Shown));
			}
			return;
		}
		Seen.Add(Switch, Shown);
		Slot = Value;
	}
}

FBwaCommandLine FBwaCommandLine::Parse(const TCHAR* CommandLine)
{
	FBwaCommandLine Out;
	if (!CommandLine) return Out;
	TMap<FString, FString> Seen;
	const TCHAR* Cursor = CommandLine;
	FString Token;
	// FParse::Token and not FParse::Value: Value stops an unquoted value at a comma or a closing
	// parenthesis, which device names have, and it does not see a switch inside a quoted
	// argument at all. Token gives whole arguments, with -Key="a b" kept together.
	while (FParse::Token(Cursor, Token, false))
	{
		if (!Token.StartsWith(TEXT("-Bwa"), ESearchCase::IgnoreCase)) continue;
		FString Key = Token.Mid(1), Value;
		const bool bHasValue = Token.Mid(1).Split(TEXT("="), &Key, &Value);
		// Exact for the device and the layout: a trailing space typed inside the quotes is part
		// of a name that then matches nothing, and the start fails with that name in the log.
		bool bOpenQuote = false;
		if (Value.StartsWith(TEXT("\"")))
		{
			bOpenQuote = Value.Len() < 2 || !Value.EndsWith(TEXT("\""));
			if (!bOpenQuote) Value = Value.Mid(1, Value.Len() - 2);
		}
		if (bOpenQuote)
		{
			Out.Errors.Add(FString::Printf(TEXT("-%s= has an opening quote and no closing quote."), *Key));
			continue;
		}

		auto NeedsValue = [&](const TCHAR* Accepted) -> bool
		{
			if (bHasValue && !Value.IsEmpty()) return true;
			// An empty value is what an unset variable in a launch script leaves behind, so it is
			// never read as "the default".
			Out.Errors.Add(FString::Printf(TEXT("-%s has no value. Accepted: %s."), *Key, Accepted));
			return false;
		};
		if (Key.Equals(TEXT("BwaProfile"), ESearchCase::IgnoreCase))
		{
			const FString Accepted = AcceptedNames<EBwaProfile>();
			EBwaProfile P;
			if (!NeedsValue(*Accepted)) continue;
			if (!ParseEnum(Value, P)) { Out.Errors.Add(FString::Printf(TEXT("-BwaProfile=%s is not a profile. Accepted: %s."), *Value, *Accepted)); continue; }
			SetOnce(Out.Profile, P, TEXT("BwaProfile"), EnumName(P), Out.Errors, Seen);
		}
		else if (Key.Equals(TEXT("BwaSink"), ESearchCase::IgnoreCase))
		{
			const FString Accepted = AcceptedNames<EBwaSink>();
			EBwaSink S;
			if (!NeedsValue(*Accepted)) continue;
			if (!ParseEnum(Value, S)) { Out.Errors.Add(FString::Printf(TEXT("-BwaSink=%s is not a sink. Accepted: %s."), *Value, *Accepted)); continue; }
			SetOnce(Out.Sink, S, TEXT("BwaSink"), EnumName(S), Out.Errors, Seen);
		}
		else if (Key.Equals(TEXT("BwaDevice"), ESearchCase::IgnoreCase))
		{
			if (!NeedsValue(TEXT("a device name or id as UBwaStatics::GetDevices lists it, or 'default' for the backend's default device"))) continue;
			SetOnce(Out.Device, Value.Equals(DefaultWord, ESearchCase::IgnoreCase) ? FString() : Value, TEXT("BwaDevice"), Value, Out.Errors, Seen);
		}
		else if (Key.Equals(TEXT("BwaLayout"), ESearchCase::IgnoreCase))
		{
			if (!NeedsValue(TEXT("a layout file under the BwAudio content folder or an absolute path, or 'default' for the built-in default grid"))) continue;
			SetOnce(Out.Layout, Value.Equals(DefaultWord, ESearchCase::IgnoreCase) ? FString() : Value, TEXT("BwaLayout"), Value, Out.Errors, Seen);
		}
		else if (Key.Equals(TEXT("BwaDeskFallback"), ESearchCase::IgnoreCase))
		{
			if (bHasValue) Out.Errors.Add(FString::Printf(TEXT("-BwaDeskFallback takes no value, and the command line has '%s'."), *Token));
			else Out.bDeskFallback = true;
		}
		else
		{
			Out.Errors.Add(FString::Printf(TEXT("-%s is not a BwAudio switch. Accepted: -BwaProfile=, -BwaSink=, -BwaDevice=, -BwaLayout=, -BwaDeskFallback."), *Key));
		}
	}
	return Out;
}

const FBwaCommandLine& FBwaCommandLine::OfProcess()
{
	// The Details panel and the debug view ask every frame, and the answer changes only when a
	// test swaps the seam or a module appends to the command line.
	static FString Seen;
	static FBwaCommandLine Parsed;
	static bool bParsed = false;
	const TCHAR* Now = FBwaTestSeams::CommandLine.IsSet() ? **FBwaTestSeams::CommandLine : FCommandLine::Get();
	if (!bParsed || FCString::Strcmp(*Seen, Now) != 0)
	{
		Seen = Now;
		Parsed = Parse(Now);
		bParsed = true;
	}
	return Parsed;
}

// ---- FBwaEffectiveSettings ----------------------------------------------------------------------

const TCHAR* FBwaEffectiveSettings::SourceText(EBwaSettingSource Source)
{
	switch (Source)
	{
	case EBwaSettingSource::Level: return TEXT("level");
	case EBwaSettingSource::CommandLine: return TEXT("command line");
	default: return TEXT("project");
	}
}

void FBwaEffectiveSettings::Assign(const FBwaMachineSettings& Project, bool bProjectDeskFallbackOnCluster,
                                   const FBwaMachineSettings* Level, const FBwaCommandLine& CommandLine)
{
	// The level replaces the project as a whole. A per-value mix would leave nobody able to say
	// which device goes with which layout.
	Values = Level ? *Level : Project;
	Base = Level ? EBwaSettingSource::Level : EBwaSettingSource::Project;
	ProfileFrom = SinkFrom = DeviceFrom = LayoutFrom = Base;
	if (CommandLine.Profile.IsSet()) { Values.Profile = CommandLine.Profile.GetValue(); ProfileFrom = EBwaSettingSource::CommandLine; }
	if (CommandLine.Sink.IsSet()) { Values.Sink = CommandLine.Sink.GetValue(); SinkFrom = EBwaSettingSource::CommandLine; }
	if (CommandLine.Device.IsSet()) { Values.Device = CommandLine.Device.GetValue(); DeviceFrom = EBwaSettingSource::CommandLine; }
	if (CommandLine.Layout.IsSet()) { Values.LayoutFile = CommandLine.Layout.GetValue(); LayoutFrom = EBwaSettingSource::CommandLine; }
	// Never from the level: a saved level that turned this on would turn it on at the rig too.
	bDeskFallbackOnCluster = bProjectDeskFallbackOnCluster || CommandLine.bDeskFallback;
	DeskFallbackOnClusterFrom = CommandLine.bDeskFallback ? EBwaSettingSource::CommandLine : EBwaSettingSource::Project;
	Errors = CommandLine.Errors;
}

FString FBwaEffectiveSettings::Describe() const
{
	auto Text = [](const FString& S, const TCHAR* WhenEmpty) { return S.IsEmpty() ? FString(WhenEmpty) : FString::Printf(TEXT("'%s'"), *S); };
	const FBwaMachineSettings& V = Values;
	FString Fallback = TEXT("None");
	if (V.FallbackProfile != EBwaFallbackProfile::None)
	{
		Fallback = FString::Printf(TEXT("%s on sink %s, device %s, sink flags %d, %s"), *EnumName(V.FallbackProfile), *EnumName(V.FallbackSink),
			*Text(V.FallbackDevice, TEXT("(default)")), V.FallbackSinkFlags, V.bFallbackOnlyInDevBuilds ? TEXT("dev builds only") : TEXT("any build"));
	}
	return FString::Printf(TEXT("profile=%s [%s], sink=%s [%s], device=%s [%s], sink flags=%d [%s], layout=%s [%s], fallback=%s [%s], "
		"fallback on a cluster node=%s [%s], natnet server=%s, body=%s, interface=%s, group=%s, ports=%d/%d [%s], "
		"rate=%d Hz, block=%d, pose prediction=%g s, display latency=%g s [%s]"),
		*EnumName(V.Profile), SourceText(ProfileFrom), *EnumName(V.Sink), SourceText(SinkFrom), *Text(V.Device, TEXT("(default)")), SourceText(DeviceFrom),
		V.SinkFlags, SourceText(Base), *Text(V.LayoutFile, TEXT("(built-in default grid)")), SourceText(LayoutFrom), *Fallback, SourceText(Base),
		bDeskFallbackOnCluster ? TEXT("allowed") : TEXT("no"), SourceText(DeskFallbackOnClusterFrom),
		*Text(V.NatNetServer, TEXT("(none)")), *Text(V.NatNetRigidBody, TEXT("(first)")), *Text(V.NatNetLocalInterface, TEXT("(engine decides)")),
		*Text(V.NatNetMulticastGroup, TEXT("(default)")), V.NatNetDataPort, V.NatNetCommandPort, SourceText(Base),
		V.SampleRate, V.BlockSize, V.PosePredictionSeconds, V.DisplayLatencySeconds, SourceText(Base));
}

// ---- FBwaTestSeams ------------------------------------------------------------------------------

TFunction<bool()> FBwaTestSeams::EditorCheck;
TFunction<bool()> FBwaTestSeams::DevBuildCheck;
TFunction<bool()> FBwaTestSeams::PresentCheck;
TOptional<FString> FBwaTestSeams::CommandLine;
TFunction<uint32()> FBwaTestSeams::OutputLatencyCheck;
double FBwaTestSeams::ListenerSearchWarnSeconds = 10.0;
double FBwaTestSeams::ClusterFrameWaitSeconds = 2.0;

void FBwaTestSeams::Reset()
{
	EditorCheck = nullptr;
	DevBuildCheck = nullptr;
	PresentCheck = nullptr;
	CommandLine.Reset();
	OutputLatencyCheck = nullptr;
	ListenerSearchWarnSeconds = 10.0;
	ClusterFrameWaitSeconds = 2.0;
}

// ---- UBwaStatics --------------------------------------------------------------------------------

FString UBwaStatics::GetContentDir()
{
	const UBwaSettings* S = GetDefault<UBwaSettings>();
	return FPaths::ConvertRelativePathToFull(FPaths::Combine(FPaths::ProjectContentDir(), S ? S->ContentSubfolder : FString(TEXT("BwAudio"))));
}

FString UBwaStatics::ResolveAssetPath(const FString& Path)
{
	if (Path.IsEmpty()) return Path;
	if (!FPaths::IsRelative(Path)) return Path;                 // absolute: used as it is
	return FPaths::ConvertRelativePathToFull(FPaths::Combine(GetContentDir(), Path));
}

bool UBwaStatics::IsDevicePresent(EBwaProfile Profile, EBwaSink Sink, const FString& Device)
{
	if (!FBwaNative::IsReady()) return false;
	const FTCHARToUTF8 Dev(*Device);
	return bwa_device_present(static_cast<bwa_profile>(Profile), static_cast<bwa_sink_type>(Sink), Device.IsEmpty() ? nullptr : Dev.Get());
}

static TArray<FString> ListDevices(EBwaSink Backend, bool bIds)
{
	TArray<FString> Out;
	if (!FBwaNative::IsReady()) return Out;
	const bwa_sink_type B = static_cast<bwa_sink_type>(Backend);
	const uint32 N = bwa_get_device_count(B);
	char Buf[512];
	for (uint32 i = 0; i < N; ++i)
	{
		Buf[0] = 0;
		const bool bOk = bIds ? bwa_get_device_id(B, i, Buf, sizeof(Buf)) : bwa_get_device_name(B, i, Buf, sizeof(Buf));
		Out.Add(bOk ? FString(UTF8_TO_TCHAR(Buf)) : FString());
	}
	return Out;
}

TArray<FString> UBwaStatics::GetDevices(EBwaSink Backend) { return ListDevices(Backend, false); }
TArray<FString> UBwaStatics::GetDeviceIds(EBwaSink Backend) { return ListDevices(Backend, true); }

int64 UBwaStatics::GetHostTimeNs()
{
	return FBwaNative::IsReady() ? static_cast<int64>(bwa_host_time_ns()) : 0;
}

FString UBwaStatics::GetNativeVersion()
{
	return FBwaNative::IsReady() ? FBwaNative::VersionString(bwa_get_version()) : FString();
}

bool UBwaStatics::IsNativeLibraryReady() { return FBwaNative::IsReady(); }

// The one place a (pair sample, frames ahead of it) becomes a dsp sample: round to nearest and
// clamp at sample 0. Two helpers that rounded differently would name different samples for the
// same instant.
static uint64 AdvanceDsp(uint64 PairDspSample, double AheadFrames)
{
	if (!(FMath::Abs(AheadFrames) < 9e18)) return PairDspSample;           // NaN or absurd: no move
	if (AheadFrames >= 0.0) return PairDspSample + static_cast<uint64>(AheadFrames + 0.5);
	const uint64 Back = static_cast<uint64>(-AheadFrames + 0.5);
	return Back < PairDspSample ? PairDspSample - Back : 0;
}

uint64 UBwaStatics::DspTimeFramesForHostTime(uint64 PairDspSample, uint64 PairHostTimeNs, double RateHz,
                                             uint64 SwapHostTimeNs, double DisplayLatencySeconds,
                                             uint32 OutputLatencyFrames)
{
	// Written as negations so NaN fails each test.
	if (!(RateHz > 0.0) || !FMath::IsFinite(RateHz)) return 0;
	if (!(DisplayLatencySeconds >= 0.0)) DisplayLatencySeconds = 0.0;
	if (DisplayLatencySeconds > MaxDisplayLatencySeconds) DisplayLatencySeconds = MaxDisplayLatencySeconds;
	// The stamps are subtracted as integers, so the span is exact at any uptime, and the sign is
	// taken by hand because the target may precede the pair.
	const double AheadNs = SwapHostTimeNs >= PairHostTimeNs ? static_cast<double>(SwapHostTimeNs - PairHostTimeNs)
	                                                        : -static_cast<double>(PairHostTimeNs - SwapHostTimeNs);
	return AdvanceDsp(PairDspSample, (AheadNs * 1e-9 + DisplayLatencySeconds) * RateHz - OutputLatencyFrames);
}
