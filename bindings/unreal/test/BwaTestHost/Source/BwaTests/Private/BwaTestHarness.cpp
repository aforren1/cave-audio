#include "BwaTestHarness.h"
#include "Engine/Engine.h"
#include "GameFramework/WorldSettings.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "UObject/StrongObjectPtr.h"

namespace BwaTest
{
	void WriteTone(const FString& FullPath, int32 Frames, int32 Channels, bool bFront, bool bDc)
	{
		// 16-bit PCM RIFF/WAVE. The tone goes to channel 0 (W), and to channel 3 (X, ACN 3) for a
		// plane wave from the field's front. Everything else is silent.
		TArray<uint8> Bytes;
		const int32 DataBytes = Frames * Channels * 2;
		auto Put32 = [&](uint32 V) { Bytes.Append((const uint8*)&V, 4); };
		auto Put16 = [&](uint16 V) { Bytes.Append((const uint8*)&V, 2); };
		Bytes.Append((const uint8*)"RIFF", 4); Put32(36 + DataBytes);
		Bytes.Append((const uint8*)"WAVEfmt ", 8); Put32(16); Put16(1); Put16((uint16)Channels);
		Put32(Rate); Put32(Rate * Channels * 2); Put16((uint16)(Channels * 2)); Put16(16);
		Bytes.Append((const uint8*)"data", 4); Put32(DataBytes);
		for (int32 i = 0; i < Frames; ++i)
		{
			const double S = bDc ? 0.5 : FMath::Sin(2.0 * PI * 440.0 * i / Rate) * 0.5;
			const int16 V = (int16)(S * 32767.0);
			for (int32 c = 0; c < Channels; ++c) Put16((uint16)((c == 0 || (bFront && c == 3)) ? V : 0));
		}
		IFileManager::Get().MakeDirectory(*FPaths::GetPath(FullPath), true);
		FFileHelper::SaveArrayToFile(Bytes, *FullPath);
	}

	void WriteFixtures()
	{
		static bool bDone = false;
		if (bDone) return;
		bDone = true;
		const FString Dir = UBwaStatics::GetContentDir();
		WriteTone(Dir / SubFrame, SubFrameFrames, 1);
		WriteTone(Dir / Short, ShortFrames, 1);
		WriteTone(Dir / Long, LongFrames, 1);
		WriteTone(Dir / Dc, ShortFrames, 1, false, true);
		WriteTone(Dir / BedShort, SubFrameFrames, 4);
		WriteTone(Dir / BedLong, ShortFrames, 4);
		WriteTone(Dir / BedFront, ShortFrames, 4, true);
		FFileHelper::SaveStringToFile(TEXT("{\"speakers\":[{\"index\":0,\"position\":[1,1.5,1]},{\"index\":1,\"position\":[-1,1.5,1]},"
			"{\"index\":2,\"position\":[1,1.5,-1]},{\"index\":3,\"position\":[-1,1.5,-1]}]}"), *(Dir / Layout4));
	}

	static TArray<TStrongObjectPtr<UBwaTestCounter>> GCounters;

	UBwaTestCounter* NewCounter(int32& Target)
	{
		UBwaTestCounter* C = NewObject<UBwaTestCounter>();
		C->Target = &Target;
		GCounters.Emplace(C);
		return C;
	}

	// ---- FLogCapture ----

	FLogCapture::FLogCapture() { if (GLog) GLog->AddOutputDevice(this); }
	FLogCapture::~FLogCapture() { if (GLog) GLog->RemoveOutputDevice(this); }

	void FLogCapture::Serialize(const TCHAR* V, ELogVerbosity::Type Verbosity, const FName& Category)
	{
		if (Category != TEXT("LogBwAudio")) return;
		const TCHAR* Level = Verbosity == ELogVerbosity::Error ? TEXT("Error") : Verbosity == ELogVerbosity::Warning ? TEXT("Warning") : TEXT("Log");
		FScopeLock Scope(&Lock);
		Lines.Add(FString::Printf(TEXT("%s: %s"), Level, V));
	}

	int32 FLogCapture::Count(const TCHAR* Needle) const
	{
		FScopeLock Scope(&Lock);
		int32 N = 0;
		for (const FString& L : Lines) if (L.Contains(Needle)) ++N;
		return N;
	}

	FString FLogCapture::Problems() const
	{
		FScopeLock Scope(&Lock);
		FString Out;
		for (const FString& L : Lines) if (!L.StartsWith(TEXT("Log: "))) Out += L + TEXT("\n");
		return Out;
	}

	// ---- FWorld ----

	FWorld::FWorld(bool bBeginPlayNow)
	{
		WriteFixtures();
		FBwaCluster::ResetOverrides();
		FBwaTestSeams::Reset();
		World = UWorld::CreateWorld(EWorldType::Game, false, TEXT("BwaTestWorld"));
		FWorldContext& Context = GEngine->CreateNewWorldContext(EWorldType::Game);
		Context.SetCurrentWorld(World);
		World->InitializeActorsForPlay(FURL());
		if (bBeginPlayNow) BeginPlay();
	}

	FWorld::~FWorld()
	{
		// The route PIE end takes: every actor ends play (the engine tears down there), then the
		// world and its subsystems go.
		if (World)
		{
			if (World->HasBegunPlay()) World->EndPlay(EEndPlayReason::EndPlayInEditor);
			GEngine->DestroyWorldContext(World);
			World->DestroyWorld(false);
			World = nullptr;
		}
		for (TStrongObjectPtr<UBwaTestCounter>& C : GCounters) C->Target = nullptr;
		GCounters.Reset();
		FBwaCluster::ResetOverrides();
		FBwaTestSeams::Reset();
	}

	void FWorld::BeginPlay()
	{
		// UWorld::BeginPlay tells the subsystems first (the engine's bring-up), and with no game
		// mode in this world the actors are begun by hand, the way AGameStateBase does it.
		World->BeginPlay();
		World->GetWorldSettings()->NotifyBeginPlay();
	}

	ABwaEngine* FWorld::SpawnEngine(TFunctionRef<void(ABwaEngine&)> Configure)
	{
		ABwaEngine* E = World->SpawnActorDeferred<ABwaEngine>(ABwaEngine::StaticClass(), FTransform::Identity);
		// Its own machine settings, so that no test depends on what the host project's ini holds.
		// A test of the project's settings turns this off again in Configure.
		E->bOverrideProjectSettings = true;
		E->Machine.Sink = EBwaSink::Manual;
		E->Machine.Profile = EBwaProfile::Cave; // straight to the 26-channel bus, no HRTF
		E->Machine.LayoutFile.Reset();          // the default grid
		E->Machine.SampleRate = Rate;
		E->Machine.BlockSize = Block;
		E->bFeedListener = true;
		E->Listener = E;
		E->bListenerFromPlayerCamera = false;
		Configure(*E);
		E->FinishSpawning(FTransform::Identity);
		if (!Engine) Engine = E;
		return E;
	}

	AActor* FWorld::SpawnActor(const FVector& Location, const FRotator& Rotation, const TCHAR* Label)
	{
		FActorSpawnParameters P;
		if (Label) { P.Name = FName(Label); P.NameMode = FActorSpawnParameters::ESpawnActorNameMode::Requested; }
		AActor* A = World->SpawnActor<AActor>(AActor::StaticClass(), FTransform(Rotation, Location), P);
		USceneComponent* Root = NewObject<USceneComponent>(A, TEXT("Root"));
		A->SetRootComponent(Root);
		Root->RegisterComponent();
		A->SetActorLocationAndRotation(Location, Rotation);
		return A;
	}

	UBwaEmitterComponent* FWorld::Emitter(const TCHAR* Clip, bool bLoop, const FVector& Location, bool bAutoPlay)
	{
		return AddComponent<UBwaEmitterComponent>(SpawnActor(Location), [&](UBwaEmitterComponent& C)
		{
			C.Clip = Clip; C.bLoop = bLoop; C.bAutoPlay = bAutoPlay;
		});
	}

	UBwaAmbisonicBedComponent* FWorld::Bed(const TCHAR* Clip, bool bLoop, bool bAutoPlay)
	{
		return AddComponent<UBwaAmbisonicBedComponent>(SpawnActor(), [&](UBwaAmbisonicBedComponent& C)
		{
			C.Clip = Clip; C.bLoop = bLoop; C.bAutoPlay = bAutoPlay;
		});
	}

	void FWorld::Tick(int32 Frames)
	{
		for (int32 i = 0; i < Frames; ++i)
		{
			World->Tick(LEVELTICK_All, FrameDt);
			++GFrameCounter;
		}
	}

	void FWorld::Render(int32 Blocks)
	{
		if (Engine && Engine->IsReady() && Engine->RenderBlock(Blocks)) BlocksRendered += Blocks;
	}

	void FWorld::Run(int32 Frames, int32 BlocksPerFrame)
	{
		for (int32 i = 0; i < Frames; ++i) { Render(BlocksPerFrame); Tick(1); }
	}

	bool FWorld::RunUntil(TFunctionRef<bool()> Condition, int32 MaxFrames, int32 BlocksPerFrame)
	{
		for (int32 i = 0; i < MaxFrames; ++i)
		{
			if (Condition()) return true;
			Run(1, BlocksPerFrame);
		}
		return Condition();
	}

	bool FWorld::WaitUntil(TFunctionRef<bool()> Condition, double Seconds)
	{
		const double End = FPlatformTime::Seconds() + Seconds;
		while (FPlatformTime::Seconds() < End)
		{
			if (Condition()) return true;
			Run(1, 2);
			FPlatformProcess::Sleep(0.01f);
		}
		return Condition();
	}

	FVector FWorld::ListenerRoom() const
	{
		FVector P = FVector::ZeroVector; FQuat Q;
		if (Engine) Engine->GetListenerPoseRoom(P, Q);
		return P;
	}
}
