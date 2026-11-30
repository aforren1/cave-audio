// BwaSettingsTests.cpp - which machine settings an engine runs with: the project's, the level's
// own when it overrides, and the -Bwa switches of the command line over both. The rule is a pure
// function (FBwaCommandLine::Parse, FBwaEffectiveSettings::Resolve), so the first two tests ask it
// every case without a process or a world. The others run it through a real bring-up, with the
// command line staged through FBwaTestSeams::CommandLine. The real command line, with real
// quoting, is run_unreal_tests.cmake's cluster probe.
#include "BwaTestHarness.h"
#include "BwaEditorTools.h"
#include "HAL/FileManager.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"

using namespace BwaTest;

namespace
{
	const TCHAR* const NoDevice = TEXT("bwa_test_no_such_device");
	const TCHAR* const NoLayout = TEXT("bwa_test_no_such_layout.json");

	FString Joined(const TArray<FString>& Lines) { return FString::Join(Lines, TEXT("\n")); }
}

BWA_TEST(FBwaCommandLineParse, "Settings.CommandLineSwitchesAreReadWholeOrRefused")
bool FBwaCommandLineParse::RunTest(const FString&)
{
	auto Parse = [](const TCHAR* Line) { return FBwaCommandLine::Parse(Line); };
	{
		const FBwaCommandLine C = Parse(TEXT("\"C:/My Games/Game.uproject\" /Game/BwaMaps/Entry -game -nosound BwaProfile=Cave -abslog=\"C:/a b/BwaLog.log\""));
		TestTrue(TEXT("a command line without a -Bwa switch sets nothing and is not an error"),
			!C.Profile.IsSet() && !C.Sink.IsSet() && !C.Device.IsSet() && !C.Layout.IsSet() && !C.bDeskFallback && C.Errors.Num() == 0);
		TestTrue(TEXT("and so do no command line and an empty one"), Parse(nullptr).Errors.Num() == 0 && Parse(TEXT("")).Errors.Num() == 0 && !Parse(TEXT("")).Profile.IsSet());
	}
	{
		const FBwaCommandLine C = Parse(TEXT("-game -BwaProfile=CaveSim -BwaSink=Wasapi -BwaDevice=Headphones -BwaLayout=rig/trims.json -BwaDeskFallback -RenderOffscreen"));
		TestTrue(TEXT("the five switches"), C.Errors.Num() == 0 && C.Profile == EBwaProfile::CaveSim && C.Sink == EBwaSink::Wasapi &&
			C.Device.IsSet() && *C.Device == TEXT("Headphones") && C.Layout.IsSet() && *C.Layout == TEXT("rig/trims.json") && C.bDeskFallback);
		const FBwaCommandLine L = Parse(TEXT("-bwaprofile=caveboth -BWASINK=asio -bwadeskfallback"));
		TestTrue(TEXT("names and enum values ignore case"), L.Errors.Num() == 0 && L.Profile == EBwaProfile::CaveBoth && L.Sink == EBwaSink::Asio && L.bDeskFallback);
	}
	{
		// The two ways a value with spaces is quoted. Unreal's Windows launcher turns the second
		// into the first, and a test seam or another platform may hand over either.
		const FBwaCommandLine A = Parse(TEXT("-game -BwaDevice=\"Digiface Dante (64)\" -BwaLayout=\"C:/My Rig/trims v2.json\" -nosplash"));
		TestTrue(TEXT("-Key=\"a b\""), A.Errors.Num() == 0 && A.Device.IsSet() && A.Device->Equals(TEXT("Digiface Dante (64)"), ESearchCase::CaseSensitive) &&
			A.Layout.IsSet() && A.Layout->Equals(TEXT("C:/My Rig/trims v2.json"), ESearchCase::CaseSensitive));
		const FBwaCommandLine B = Parse(TEXT("-game \"-BwaDevice=Digiface Dante (64)\" \"-BwaLayout=C:/My Rig/trims v2.json\" -nosplash"));
		TestTrue(TEXT("\"-Key=a b\""), B.Errors.Num() == 0 && B.Device.IsSet() && B.Device->Equals(TEXT("Digiface Dante (64)"), ESearchCase::CaseSensitive) &&
			B.Layout.IsSet() && B.Layout->Equals(TEXT("C:/My Rig/trims v2.json"), ESearchCase::CaseSensitive));
		// FParse::Value, the usual way to read a switch, stops an unquoted value at a comma or a
		// closing parenthesis. A device name has both.
		const FBwaCommandLine U = Parse(TEXT("-BwaDevice=Speakers(Realtek,HD) -game"));
		TestTrue(TEXT("an unquoted value runs to the next space"), U.Errors.Num() == 0 && U.Device.IsSet() && *U.Device == TEXT("Speakers(Realtek,HD)"));
		const FBwaCommandLine E = Parse(TEXT("-BwaLayout=a=b.json"));
		TestTrue(TEXT("and only the first equals sign splits"), E.Layout.IsSet() && *E.Layout == TEXT("a=b.json"));
		// A Windows path: to this parser a backslash is a character of the value, the one before
		// the closing quote too. (On a real Windows launch, Unreal's own argument split comes
		// first and reads \" as an escaped quote. A file name does not end in a backslash.)
		const FBwaCommandLine W = Parse(TEXT("-BwaLayout=\"C:\\My Rig\\trims v2.json\" -BwaDevice=\"a\\\" -game"));
		TestTrue(TEXT("backslashes are kept"), W.Errors.Num() == 0 && W.Layout.IsSet() && W.Layout->Equals(TEXT("C:\\My Rig\\trims v2.json"), ESearchCase::CaseSensitive) &&
			W.Device.IsSet() && W.Device->Equals(TEXT("a\\"), ESearchCase::CaseSensitive));
	}
	{
		const FBwaCommandLine C = Parse(TEXT("-BwaDevice=default -BwaLayout=Default"));
		TestTrue(TEXT("'default' is the backend's default device and the built-in grid: set, and empty"),
			C.Errors.Num() == 0 && C.Device.IsSet() && C.Device->IsEmpty() && C.Layout.IsSet() && C.Layout->IsEmpty());
	}
	// Everything below is refused, and what is refused is not half applied.
	auto Refused = [&](const TCHAR* Line, const TCHAR* Why) -> bool
	{
		const FBwaCommandLine C = Parse(Line);
		const bool bOk = C.Errors.Num() == 1 && C.Errors[0].Contains(Why);
		if (!bOk) AddError(FString::Printf(TEXT("'%s' should be refused with one error holding '%s', and gave: %s"), Line, Why, *Joined(C.Errors)));
		return bOk;
	};
	TestTrue(TEXT("a profile that is none names the four that are"), Refused(TEXT("-BwaProfile=Cav"), TEXT("-BwaProfile=Cav is not a profile. Accepted: Cave, Binaural, CaveSim, CaveBoth.")));
	TestFalse(TEXT("and sets none"), Parse(TEXT("-BwaProfile=Cav")).Profile.IsSet());
	TestTrue(TEXT("the generated enum sentinel is not a value"), Refused(TEXT("-BwaProfile=EBwaProfile_MAX"), TEXT("is not a profile")));
	TestTrue(TEXT("a number is not a profile"), Refused(TEXT("-BwaProfile=1"), TEXT("is not a profile")));
	TestTrue(TEXT("a sink that is none names the nine that are"), Refused(TEXT("-BwaSink=Dante"), TEXT("-BwaSink=Dante is not a sink. Accepted: Auto, Asio, Null, Manual, Wasapi, CoreAudio, Alsa, AAudio, Jack.")));
	// What an unset variable in a launch script leaves: -BwaDevice=%RIG_DEVICE%.
	TestTrue(TEXT("an empty device is not the default device"), Refused(TEXT("-game -BwaDevice= -nosplash"), TEXT("-BwaDevice has no value")));
	TestFalse(TEXT("and sets none"), Parse(TEXT("-game -BwaDevice= -nosplash")).Device.IsSet());
	TestTrue(TEXT("an empty layout is not the default grid"), Refused(TEXT("-BwaLayout= trims.json"), TEXT("-BwaLayout has no value")));
	TestTrue(TEXT("an empty quoted value neither"), Refused(TEXT("-BwaLayout=\"\""), TEXT("-BwaLayout has no value")));
	TestTrue(TEXT("a value switch with no equals sign"), Refused(TEXT("-BwaProfile Cave"), TEXT("-BwaProfile has no value")));
	TestTrue(TEXT("a misspelled switch is not ignored"), Refused(TEXT("-BwaProfle=Cave"), TEXT("-BwaProfle is not a BwAudio switch. Accepted: -BwaProfile=, -BwaSink=, -BwaDevice=, -BwaLayout=, -BwaDeskFallback.")));
	TestTrue(TEXT("nor one that only starts like a known one"), Refused(TEXT("-BwaDeskFallbackNow"), TEXT("is not a BwAudio switch")));
	TestTrue(TEXT("the opt-in takes no value"), Refused(TEXT("-BwaDeskFallback=1"), TEXT("-BwaDeskFallback takes no value")));
	TestFalse(TEXT("and is then not on"), Parse(TEXT("-BwaDeskFallback=1")).bDeskFallback);
	TestTrue(TEXT("a quote that never closes"), Refused(TEXT("-BwaDevice=\"Digiface"), TEXT("opening quote and no closing quote")));
	TestTrue(TEXT("one switch with two values"), Refused(TEXT("-BwaLayout=a.json -game -BwaLayout=b.json"), TEXT("-BwaLayout is on the command line twice with different values ('a.json' and 'b.json')")));
	TestTrue(TEXT("the same for an enum"), Refused(TEXT("-BwaSink=Null -BwaSink=Asio"), TEXT("twice with different values ('Null' and 'Asio')")));
	{
		const FBwaCommandLine C = Parse(TEXT("-BwaSink=Null -BwaLayout=a.json -bwasink=null -BwaLayout=a.json"));
		TestTrue(TEXT("the same switch twice with the same value is not a conflict"), C.Errors.Num() == 0 && C.Sink == EBwaSink::Null && *C.Layout == TEXT("a.json"));
		const FBwaCommandLine Two = Parse(TEXT("-BwaProfile=Nope -BwaSink=Null -BwaWhat"));
		TestTrue(TEXT("every bad switch is reported, and the good one beside them is still read"), Two.Errors.Num() == 2 && Two.Sink == EBwaSink::Null);
	}
	return true;
}

BWA_TEST(FBwaSettingsPrecedence, "Settings.PrecedenceIsCommandLineThenLevelThenProject")
bool FBwaSettingsPrecedence::RunTest(const FString&)
{
	FBwaMachineSettings Project;
	Project.Profile = EBwaProfile::Cave; Project.Sink = EBwaSink::Asio; Project.Device = TEXT("rig device"); Project.SinkFlags = 2;
	Project.LayoutFile = TEXT("rig.json"); Project.FallbackProfile = EBwaFallbackProfile::CaveSim; Project.FallbackDevice = TEXT("desk phones");
	Project.NatNetServer = TEXT("10.0.0.5"); Project.NatNetDataPort = 1611;
	FBwaMachineSettings Level;
	Level.Profile = EBwaProfile::Binaural; Level.Sink = EBwaSink::Wasapi; Level.Device = TEXT("level device");
	Level.LayoutFile.Reset(); Level.NatNetRigidBody = TEXT("head");
	using S = EBwaSettingSource;
	auto Sources = [](const FBwaEffectiveSettings& E, S Profile, S Sink, S Device, S Layout)
	{
		return E.ProfileFrom == Profile && E.SinkFrom == Sink && E.DeviceFrom == Device && E.LayoutFrom == Layout;
	};
	{
		const FBwaEffectiveSettings E = FBwaEffectiveSettings::Resolve(Project, false, nullptr, TEXT("-game"));
		TestTrue(TEXT("nothing else: the project's, all of it"), E.IsValid() && E.Base == S::Project && Sources(E, S::Project, S::Project, S::Project, S::Project) &&
			E.Values.Profile == EBwaProfile::Cave && E.Values.Sink == EBwaSink::Asio && E.Values.Device == TEXT("rig device") && E.Values.SinkFlags == 2 &&
			E.Values.LayoutFile == TEXT("rig.json") && E.Values.FallbackProfile == EBwaFallbackProfile::CaveSim && E.Values.NatNetServer == TEXT("10.0.0.5") && E.Values.NatNetDataPort == 1611);
		const FString D = E.Describe();
		TestTrue(TEXT("and the line says so for each"), D.Contains(TEXT("profile=Cave [project], sink=Asio [project], device='rig device' [project], sink flags=2 [project], layout='rig.json' [project]")) &&
			D.Contains(TEXT("fallback=CaveSim on sink Auto, device 'desk phones', sink flags 0, dev builds only [project]")) &&
			D.Contains(TEXT("fallback on a cluster node=no [project]")) && D.Contains(TEXT("natnet server='10.0.0.5', body=(first), interface=(engine decides), group=(default), ports=1611/0 [project]")));
	}
	{
		// The level replaces the project as a whole. Its empty layout is the default grid, and its
		// empty NatNet server is no server: neither falls through to the project's value.
		const FBwaEffectiveSettings E = FBwaEffectiveSettings::Resolve(Project, false, &Level, TEXT(""));
		TestTrue(TEXT("a level that overrides: the level's, all of it"), E.IsValid() && E.Base == S::Level && Sources(E, S::Level, S::Level, S::Level, S::Level) &&
			E.Values.Profile == EBwaProfile::Binaural && E.Values.Sink == EBwaSink::Wasapi && E.Values.Device == TEXT("level device") && E.Values.SinkFlags == 0 &&
			E.Values.LayoutFile.IsEmpty() && E.Values.FallbackProfile == EBwaFallbackProfile::None && E.Values.NatNetServer.IsEmpty() && E.Values.NatNetRigidBody == TEXT("head"));
		const FString D = E.Describe();
		TestTrue(TEXT("and the line says level"), D.Contains(TEXT("profile=Binaural [level], sink=Wasapi [level], device='level device' [level], sink flags=0 [level], layout=(built-in default grid) [level], fallback=None [level]")) &&
			D.Contains(TEXT("body='head'")) && D.EndsWith(TEXT("[level]")));
	}
	// Each switch by itself, over the project and over the level: it wins, and nothing else moves.
	for (const FBwaMachineSettings* Under : { static_cast<const FBwaMachineSettings*>(nullptr), static_cast<const FBwaMachineSettings*>(&Level) })
	{
		const FBwaMachineSettings& Base = Under ? *Under : Project;
		const S From = Under ? S::Level : S::Project;
		const FBwaEffectiveSettings P = FBwaEffectiveSettings::Resolve(Project, false, Under, TEXT("-BwaProfile=CaveBoth"));
		TestTrue(TEXT("-BwaProfile"), P.IsValid() && P.Values.Profile == EBwaProfile::CaveBoth && Sources(P, S::CommandLine, From, From, From) &&
			P.Values.Sink == Base.Sink && P.Values.Device == Base.Device && P.Values.LayoutFile == Base.LayoutFile && P.Base == From);
		const FBwaEffectiveSettings K = FBwaEffectiveSettings::Resolve(Project, false, Under, TEXT("-BwaSink=Null"));
		TestTrue(TEXT("-BwaSink"), K.IsValid() && K.Values.Sink == EBwaSink::Null && Sources(K, From, S::CommandLine, From, From) &&
			K.Values.Profile == Base.Profile && K.Values.Device == Base.Device && K.Values.LayoutFile == Base.LayoutFile);
		const FBwaEffectiveSettings D = FBwaEffectiveSettings::Resolve(Project, false, Under, TEXT("-BwaDevice=\"desk device\""));
		TestTrue(TEXT("-BwaDevice"), D.IsValid() && D.Values.Device == TEXT("desk device") && Sources(D, From, From, S::CommandLine, From) &&
			D.Values.Profile == Base.Profile && D.Values.Sink == Base.Sink && D.Values.LayoutFile == Base.LayoutFile);
		const FBwaEffectiveSettings Dd = FBwaEffectiveSettings::Resolve(Project, false, Under, TEXT("-BwaDevice=default"));
		TestTrue(TEXT("-BwaDevice=default clears a device the base names"), Dd.IsValid() && Dd.Values.Device.IsEmpty() && Dd.DeviceFrom == S::CommandLine && Dd.Describe().Contains(TEXT("device=(default) [command line]")));
		const FBwaEffectiveSettings L = FBwaEffectiveSettings::Resolve(Project, false, Under, TEXT("-BwaLayout=desk.json"));
		TestTrue(TEXT("-BwaLayout"), L.IsValid() && L.Values.LayoutFile == TEXT("desk.json") && Sources(L, From, From, From, S::CommandLine) &&
			L.Values.Profile == Base.Profile && L.Values.Sink == Base.Sink && L.Values.Device == Base.Device);
		// What the command line cannot set keeps the base's value and source.
		TestTrue(TEXT("the rest stays the base's"), L.Values.FallbackProfile == Base.FallbackProfile && L.Values.NatNetServer == Base.NatNetServer && L.Values.SinkFlags == Base.SinkFlags);
	}
	{
		const FBwaEffectiveSettings E = FBwaEffectiveSettings::Resolve(Project, false, &Level, TEXT("-game -BwaSink=Manual \"-BwaLayout=my rig/trims.json\" -BwaDeskFallback"));
		TestTrue(TEXT("all three sources in one resolution"), E.IsValid() && Sources(E, S::Level, S::CommandLine, S::Level, S::CommandLine) &&
			E.Values.Profile == EBwaProfile::Binaural && E.Values.Sink == EBwaSink::Manual && E.Values.Device == TEXT("level device") && E.Values.LayoutFile == TEXT("my rig/trims.json"));
		TestTrue(TEXT("and one line that names each"), E.Describe().Contains(TEXT("profile=Binaural [level], sink=Manual [command line], device='level device' [level], sink flags=0 [level], layout='my rig/trims.json' [command line]")) &&
			E.Describe().Contains(TEXT("fallback on a cluster node=allowed [command line]")));
	}
	{
		// The rehearsal opt-in has two sources and no third: the struct a level holds has no such field.
		TestTrue(TEXT("off by default"), !FBwaEffectiveSettings::Resolve(Project, false, &Level, TEXT("")).bDeskFallbackOnCluster);
		const FBwaEffectiveSettings P = FBwaEffectiveSettings::Resolve(Project, true, nullptr, TEXT(""));
		TestTrue(TEXT("from the project"), P.bDeskFallbackOnCluster && P.DeskFallbackOnClusterFrom == S::Project && P.Describe().Contains(TEXT("fallback on a cluster node=allowed [project]")));
		const FBwaEffectiveSettings C = FBwaEffectiveSettings::Resolve(Project, false, &Level, TEXT("-BwaDeskFallback"));
		TestTrue(TEXT("from the command line"), C.bDeskFallbackOnCluster && C.DeskFallbackOnClusterFrom == S::CommandLine);
	}
	{
		// A switch that cannot be read is carried as an error, and changes nothing.
		const FBwaEffectiveSettings E = FBwaEffectiveSettings::Resolve(Project, false, &Level, TEXT("-BwaProfile=Cav -BwaSink=Null"));
		TestTrue(TEXT("invalid, with the reason"), !E.IsValid() && E.Errors.Num() == 1 && E.Errors[0].Contains(TEXT("Accepted: Cave, Binaural, CaveSim, CaveBoth")));
		TestTrue(TEXT("the profile is still the level's"), E.Values.Profile == EBwaProfile::Binaural && E.ProfileFrom == S::Level);
	}
	return true;
}

// The same rule through a real bring-up. Each engine here would fail to start, or would start as
// something else, on the settings that must NOT be in effect.
BWA_TEST(FBwaSettingsOnTheEngine, "Settings.EngineRunsTheProjectSettingsUnlessItOverrides")
bool FBwaSettingsOnTheEngine::RunTest(const FString&)
{
	const TCHAR* const Line = TEXT("[bw_audio] settings: ");
	FProjectMachine Project;
	Project.Machine = FBwaMachineSettings();
	Project.Machine.Profile = EBwaProfile::Cave;
	Project.Machine.Sink = EBwaSink::Manual;
	Project.Machine.LayoutFile = Layout4;
	Project.Machine.BlockSize = 128;
	// What a level's own values hold while its switch is off: junk that must not be read.
	auto Junk = [](ABwaEngine& X)
	{
		X.Machine.Profile = EBwaProfile::CaveSim; X.Machine.Sink = EBwaSink::Asio; X.Machine.Device = NoDevice; X.Machine.LayoutFile = NoLayout;
		X.Machine.SampleRate = 44100; X.Machine.BlockSize = 512;
	};
	{
		FLogCapture Log;
		FWorld W;
		ABwaEngine* E = W.SpawnEngine([&](ABwaEngine& X) { Junk(X); X.bOverrideProjectSettings = false; });
		TestTrue(TEXT("switch off: the project's sink, profile and layout"), E->IsReady() && E->GetBackend() == TEXT("manual") && E->GetActiveProfile() == EBwaProfile::Cave && E->GetChannelCount() == 4);
		uint32 Frames = 0;
		E->RenderBlock(1, nullptr, &Frames);
		TestTrue(TEXT("and the project's rate and block size"), E->GetEngineSampleRate() == 48000 && Frames == 128);
		TestEqual(TEXT("one settings line at start"), Log.Count(Line), 1);
		TestEqual(TEXT("which names each value and its source"), Log.Count(TEXT("settings: profile=Cave [project], sink=Manual [project], device=(default) [project], sink flags=0 [project], layout='bwa_test_layout4.json' [project]")), 1);
		TestEqual(TEXT("the rate, the block size and the latencies too"), Log.Count(TEXT("rate=48000 Hz, block=128, pose prediction=0 s, display latency=0 s [project]")), 1);
		const FString Status = Joined(FBwaEditorChecks::EngineProblems(E));
		TestTrue(TEXT("the Details status says whose settings these are"), Status.Contains(TEXT("Machine settings: the PROJECT's")) && Status.Contains(TEXT("In effect: profile=Cave [project]")));
		// Frozen at bring-up: an edit during play does not change what the engine says it runs on.
		Project.Machine.LayoutFile = NoLayout;
		E->bOverrideProjectSettings = true;
		TestTrue(TEXT("the running engine keeps what it started with"), E->GetSettings().Values.LayoutFile == Layout4 && E->GetSettings().Base == EBwaSettingSource::Project && E->GetActiveProfile() == EBwaProfile::Cave);
		Project.Machine.LayoutFile = Layout4;
	}
	{
		FLogCapture Log;
		FWorld W;
		// The harness's own engine: switch on, Manual, Cave, the default grid.
		ABwaEngine* E = W.SpawnEngine();
		TestTrue(TEXT("switch on: the level's layout, not the project's"), E->IsReady() && E->GetChannelCount() == 26 && E->GetSettings().Base == EBwaSettingSource::Level);
		TestEqual(TEXT("and the line says level"), Log.Count(TEXT("settings: profile=Cave [level], sink=Manual [level], device=(default) [level], sink flags=0 [level], layout=(built-in default grid) [level]")), 1);
		TestTrue(TEXT("and so does the Details status"), Joined(FBwaEditorChecks::EngineProblems(E)).Contains(TEXT("Machine settings: THIS ENGINE's own")));
	}
	{
		FLogCapture Log;
		FWorld W;
		FBwaTestSeams::CommandLine = FString(TEXT("-game -BwaProfile=CaveSim -BwaLayout=default -nosplash"));
		ABwaEngine* E = W.SpawnEngine([&](ABwaEngine& X) { Junk(X); X.Machine.Profile = EBwaProfile::Binaural; X.bOverrideProjectSettings = false; });
		TestTrue(TEXT("the command line over the project"), E->IsReady() && E->GetActiveProfile() == EBwaProfile::CaveSim && E->GetBackend().StartsWith(TEXT("manual")) &&
			E->GetBackend().EndsWith(TEXT("sim)")) && E->GetChannelCount() == 26);
		TestEqual(TEXT("each value with the source it really has"), Log.Count(TEXT("settings: profile=CaveSim [command line], sink=Manual [project], device=(default) [project], sink flags=0 [project], layout=(built-in default grid) [command line]")), 1);
		const FString Status = Joined(FBwaEditorChecks::EngineProblems(E));
		TestTrue(TEXT("the Details status names the switches"), Status.Contains(TEXT("The command line of this editor has -BwaProfile, -BwaLayout, which wins over both")));
	}
	{
		FLogCapture Log;
		FWorld W;
		FBwaTestSeams::CommandLine = FString(TEXT("-BwaLayout=\"bwa_test_layout4.json\""));
		ABwaEngine* E = W.SpawnEngine();
		TestTrue(TEXT("the command line over the level"), E->IsReady() && E->GetChannelCount() == 4 && E->GetSettings().LayoutFrom == EBwaSettingSource::CommandLine && E->GetSettings().SinkFrom == EBwaSettingSource::Level);
		TestEqual(TEXT("in the line too"), Log.Count(TEXT("sink=Manual [level], device=(default) [level], sink flags=0 [level], layout='bwa_test_layout4.json' [command line]")), 1);
	}
	{
		// Before the bring-up, and in a stopped editor, the answer follows every edit: it is what
		// the Details panel and the debug view of the speaker array read.
		FWorld W(false);
		ABwaEngine* E = W.SpawnEngine([&](ABwaEngine& X) { Junk(X); X.Machine.LayoutFile.Reset(); X.bOverrideProjectSettings = false; });
		TestTrue(TEXT("the project's"), E->GetActiveProfile() == EBwaProfile::Cave && E->GetSettings().Values.Sink == EBwaSink::Manual);
		TestEqual(TEXT("the debug view draws the project's layout file"), E->GetSpeakerPositionsRoom().Num(), 4);
		Project.Machine.Profile = EBwaProfile::CaveBoth;
		TestTrue(TEXT("an edit of the project setting is seen"), E->GetActiveProfile() == EBwaProfile::CaveBoth);
		E->bOverrideProjectSettings = true;
		TestTrue(TEXT("and so is the switch"), E->GetActiveProfile() == EBwaProfile::CaveSim && E->GetSettings().Base == EBwaSettingSource::Level);
		TestEqual(TEXT("the level's layout is the default grid, which has no file to draw"), E->GetSpeakerPositionsRoom().Num(), 0);
		FBwaTestSeams::CommandLine = FString(TEXT("-BwaProfile=Binaural"));
		TestTrue(TEXT("and so is the command line"), E->GetActiveProfile() == EBwaProfile::Binaural && E->GetSettings().ProfileFrom == EBwaSettingSource::CommandLine);
		Project.Machine.Profile = EBwaProfile::Cave;
	}
	return true;
}

// A typo on the rig must not run a default in silence: no engine, on any value.
BWA_TEST(FBwaSettingsBadCommandLine, "Settings.BadCommandLineValueRefusesTheStart")
bool FBwaSettingsBadCommandLine::RunTest(const FString&)
{
	AddExpectedError(TEXT("command line: -Bwa"), EAutomationExpectedErrorFlags::Contains, 7);
	AddExpectedError(TEXT("NO AUDIO: the command line has"), EAutomationExpectedErrorFlags::Contains, 5);
	const TCHAR* const Refusal = TEXT("NO AUDIO: the command line has");
	{
		FWorld W;       // the control: the same engine with nothing on the command line runs
		ABwaEngine* E = W.SpawnEngine();
		TestTrue(TEXT("with a clean command line this engine starts"), E->IsReady());
	}
	auto Refuses = [&](const TCHAR* CommandLine, const TCHAR* Why, int32 Problems) -> bool
	{
		FLogCapture Log;
		FWorld W;
		FBwaTestSeams::CommandLine = FString(CommandLine);
		ABwaEngine* E = W.SpawnEngine();
		const bool bNoEngine = E->IsDecided() && E->OwnsAudio() && !E->IsReady() && E->GetHandle() == nullptr && !E->IsUsingFallback();
		// These are errors, and the two AddExpectedError lines above hold them to that: a line
		// logged below warning level would leave an expected error unmet. The capture cannot show
		// the level, because the framework lowers an expected message before a device sees it.
		const bool bSaid = Log.Count(Why) == 1 && Log.Count(TEXT("[bw_audio] command line: ")) == Problems && Log.Count(Refusal) == 1;
		const FString Status = Joined(FBwaEditorChecks::EngineProblems(E));
		const bool bStatus = Status.Contains(TEXT("ERROR: the command line of this editor has a BwAudio switch that cannot be used, so this engine will NOT start.")) && Status.Contains(Why);
		if (!bNoEngine || !bSaid || !bStatus)
		{
			AddError(FString::Printf(TEXT("'%s': no engine %d, said so %d, status %d. Logged:\n%s"), CommandLine, bNoEngine, bSaid, bStatus, *FString::Join(Log.Lines, TEXT("\n"))));
		}
		return bNoEngine && bSaid && bStatus;
	};
	TestTrue(TEXT("a profile that does not parse, with the accepted ones named"), Refuses(TEXT("-game -BwaProfile=Cav"), TEXT("-BwaProfile=Cav is not a profile. Accepted: Cave, Binaural, CaveSim, CaveBoth."), 1));
	TestTrue(TEXT("a misspelled switch"), Refuses(TEXT("-BwaSnk=Null"), TEXT("-BwaSnk is not a BwAudio switch"), 1));
	TestTrue(TEXT("an empty value"), Refuses(TEXT("-BwaDevice= -nosplash"), TEXT("-BwaDevice has no value"), 1));
	// Not with the values that did parse either: Manual and the default grid here would start.
	TestTrue(TEXT("a good switch beside two bad ones does not rescue the launch"), Refuses(TEXT("-BwaSink=Manual -BwaLayout=default -BwaProfile=Nope -BwaSink=Null"), TEXT("-BwaProfile=Nope is not a profile"), 2));
	{
		// A layout file that is not there. Binaural is the case that needs the check: it tolerates
		// a missing layout that a level or the project names, and runs the default grid.
		FWorld W;
		ABwaEngine* E = W.SpawnEngine([](ABwaEngine& X) { X.Machine.Profile = EBwaProfile::Binaural; X.Machine.LayoutFile = NoLayout; });
		TestTrue(TEXT("Binaural with a missing layout from the level runs, as it always did"), E->IsReady() && E->GetActiveProfile() == EBwaProfile::Binaural);
	}
	TestTrue(TEXT("the same missing layout named on the command line refuses the start"),
		Refuses(TEXT("-BwaProfile=Binaural -BwaLayout=bwa_test_no_such_layout.json"), TEXT("-BwaLayout=bwa_test_no_such_layout.json names"), 1));
	{
		// A node without audio reports the switch too, and has no start to refuse.
		FLogCapture Log;
		FWorld W;
		FBwaCluster::OwnsAudioPredicate = []() { return false; };
		FBwaTestSeams::CommandLine = FString(TEXT("-BwaSink=Dante -BwaLayout=bwa_test_no_such_layout.json"));
		ABwaEngine* E = W.SpawnEngine();
		TestTrue(TEXT("a node that does not own audio"), E->IsDecided() && !E->OwnsAudio() && !E->IsReady());
		TestTrue(TEXT("logs the bad switch, and no refusal"), Log.Count(TEXT("command line: -BwaSink=Dante is not a sink")) == 1 && Log.Count(Refusal) == 0);
		// A launcher gives every node the same switches, and the layout may be on the audio
		// machine alone. So a node without audio does not look for the file.
		TestEqual(TEXT("and does not look for the layout file"), Log.Count(TEXT("-BwaLayout=bwa_test_no_such_layout.json names")), 0);
	}
	return true;
}

// The project's settings are a struct in DefaultGame.ini. Written the way Project Settings writes
// them, and typed by hand with only some of the members.
BWA_TEST(FBwaSettingsIni, "Settings.ProjectSettingsRoundTripThroughAnIniFile")
bool FBwaSettingsIni::RunTest(const FString&)
{
	FProjectMachine Project;
	UBwaSettings* Settings = Project.Settings;
	const FString Ini = FConfigCacheIni::NormalizeConfigIniPath(FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("BwaTest/settings_roundtrip.ini")));
	IFileManager::Get().Delete(*Ini);

	FBwaMachineSettings Want;
	Want.Profile = EBwaProfile::CaveBoth; Want.Sink = EBwaSink::Asio; Want.Device = TEXT("Digiface Dante (64), \"A\""); Want.SinkFlags = 6;
	Want.LayoutFile = TEXT("rig/trims v2.json"); Want.FallbackProfile = EBwaFallbackProfile::CaveSim; Want.FallbackSink = EBwaSink::Wasapi;
	Want.FallbackDevice = TEXT("Headphones"); Want.bFallbackOnlyInDevBuilds = false; Want.NatNetServer = TEXT("10.0.0.5"); Want.NatNetRigidBody = TEXT("head");
	Want.NatNetLocalInterface = TEXT("10.0.0.9"); Want.NatNetMulticastGroup = TEXT("239.255.42.100"); Want.NatNetDataPort = 1611; Want.NatNetCommandPort = 1610;
	Want.SampleRate = 44100; Want.BlockSize = 512; Want.PosePredictionSeconds = 0.125f; Want.DisplayLatencySeconds = 0.25f;
	auto Same = [](const FBwaMachineSettings& A, const FBwaMachineSettings& B)
	{
		return A.Profile == B.Profile && A.Sink == B.Sink && A.Device.Equals(B.Device, ESearchCase::CaseSensitive) && A.SinkFlags == B.SinkFlags &&
			A.LayoutFile.Equals(B.LayoutFile, ESearchCase::CaseSensitive) && A.FallbackProfile == B.FallbackProfile && A.FallbackSink == B.FallbackSink &&
			A.FallbackDevice == B.FallbackDevice && A.FallbackSinkFlags == B.FallbackSinkFlags && A.bFallbackOnlyInDevBuilds == B.bFallbackOnlyInDevBuilds &&
			A.NatNetServer == B.NatNetServer && A.NatNetRigidBody == B.NatNetRigidBody && A.NatNetLocalInterface == B.NatNetLocalInterface &&
			A.NatNetMulticastGroup == B.NatNetMulticastGroup && A.NatNetDataPort == B.NatNetDataPort && A.NatNetCommandPort == B.NatNetCommandPort &&
			A.SampleRate == B.SampleRate && A.BlockSize == B.BlockSize && A.PosePredictionSeconds == B.PosePredictionSeconds && A.DisplayLatencySeconds == B.DisplayLatencySeconds;
	};

	Settings->Machine = Want;
	Settings->bDeskFallbackOnCluster = true;
	// An empty file first: the config cache writes into a file it can find, and this one is new.
	FFileHelper::SaveStringToFile(FString(), *Ini);
	Settings->SaveConfig(CPF_Config, *Ini);
	GConfig->Flush(false, Ini);
	FString Text;
	TestTrue(TEXT("the file was written"), FFileHelper::LoadFileToString(Text, *Ini));
	TestTrue(TEXT("under the section the README names, as one Machine=(...) value"), Text.Contains(TEXT("[/Script/BwAudio.BwaSettings]")) && Text.Contains(TEXT("Machine=(Profile=CaveBoth,")) && Text.Contains(TEXT("bDeskFallbackOnCluster=True")));
	UE_LOG(LogBwAudio, Log, TEXT("[bw_audio] test: the settings as Unreal writes them:\n%s"), *Text);

	// Forget it everywhere, then read it from the file on disk.
	GConfig->UnloadFile(Ini);
	Settings->Machine = FBwaMachineSettings();
	Settings->bDeskFallbackOnCluster = false;
	Settings->LoadConfig(UBwaSettings::StaticClass(), *Ini);
	TestTrue(TEXT("every member comes back, quotes, comma and parentheses in a device name included"), Same(Settings->Machine, Want) && Settings->bDeskFallbackOnCluster);

	// By hand: a few members, the rest left at their defaults.
	GConfig->UnloadFile(Ini);
	FFileHelper::SaveStringToFile(TEXT("[/Script/BwAudio.BwaSettings]\r\nMachine=(Profile=Cave,Sink=Asio,Device=\"ASIO Digiface USB\",LayoutFile=\"trims.json\",FallbackProfile=CaveSim)\r\n"), *Ini);
	Settings->Machine = FBwaMachineSettings();
	Settings->bDeskFallbackOnCluster = false;
	Settings->LoadConfig(UBwaSettings::StaticClass(), *Ini);
	FBwaMachineSettings ByHand;
	ByHand.Profile = EBwaProfile::Cave; ByHand.Sink = EBwaSink::Asio; ByHand.Device = TEXT("ASIO Digiface USB"); ByHand.LayoutFile = TEXT("trims.json"); ByHand.FallbackProfile = EBwaFallbackProfile::CaveSim;
	TestTrue(TEXT("a hand-written value with some members sets those and leaves the defaults"), Same(Settings->Machine, ByHand) && !Settings->bDeskFallbackOnCluster);

	GConfig->UnloadFile(Ini);
	IFileManager::Get().Delete(*Ini);
	return true;
}
