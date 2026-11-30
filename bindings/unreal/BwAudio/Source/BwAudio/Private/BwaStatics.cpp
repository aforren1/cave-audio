#include "BwaStatics.h"
#include "BwaCluster.h"
#include "BwaNative.h"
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
}

// ---- FBwaTestSeams ------------------------------------------------------------------------------

TFunction<bool()> FBwaTestSeams::EditorCheck;
TFunction<bool()> FBwaTestSeams::DevBuildCheck;
TFunction<bool()> FBwaTestSeams::PresentCheck;
TFunction<uint32()> FBwaTestSeams::OutputLatencyCheck;
double FBwaTestSeams::ListenerSearchWarnSeconds = 10.0;
double FBwaTestSeams::ClusterFrameWaitSeconds = 2.0;
TFunction<void()> FBwaTestSeams::AfterDrain;

void FBwaTestSeams::Reset()
{
	EditorCheck = nullptr;
	DevBuildCheck = nullptr;
	PresentCheck = nullptr;
	OutputLatencyCheck = nullptr;
	AfterDrain = nullptr;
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
