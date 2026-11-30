// BwaTestHarness.h - a game world, the real components and the real bw_audio.dll, with no audio
// device. The Unreal counterpart of the Unity binding's test~/PlayMode/Harness.cs.
//
// THE SINK IS MANUAL, where the Unity suite uses Null. Unity's binding cannot pump the manual
// sink (it does not bind bwa_render_block), so it runs a real audio thread on the offline sink and
// waits in wall time. This binding calls the C ABI directly, so the suite pumps blocks itself:
// audio time advances only when a test renders, and world time only when a test ticks. That is
// what makes "a clip shorter than a frame fires OnFinished exactly once" decidable instead of a
// race: play, render past the clip's end with no world tick, then tick once. The command ring,
// the event rings and the commit are the shipping ones; only the device thread is the test's.
// BwaNullSinkTests runs the same components on the Null sink, for the real audio thread.
#pragma once

#include "CoreMinimal.h"
#include "BwaBed.h"
#include "BwaCluster.h"
#include "BwaEngine.h"
#include "BwaGeometry.h"
#include "BwaSource.h"
#include "BwaStatics.h"
#include "BwaTestCounter.h"
#include "Engine/World.h"
#include "Misc/AutomationTest.h"
#include "Misc/OutputDevice.h"

namespace BwaTest
{
	const int32 Rate = 48000;
	const int32 Block = 256;
	const float FrameDt = 1.f / 30.f;

	// Fixtures, written into the host project's BwAudio content folder. A 440 Hz tone at 0.5.
	const TCHAR* const SubFrame = TEXT("bwa_test_subframe.wav");   // mono, 64 frames: 1.33 ms, a quarter block
	const TCHAR* const Short = TEXT("bwa_test_short.wav");         // mono, 12288 frames: 48 blocks
	const TCHAR* const Long = TEXT("bwa_test_long.wav");           // mono, 96000 frames: 2 s
	const TCHAR* const Dc = TEXT("bwa_test_dc.wav");               // mono, 12288 frames of a constant 0.5: an onset you can find
	const TCHAR* const BedShort = TEXT("bwa_test_bed_short.wav");  // 4-ch AmbiX, 64 frames
	const TCHAR* const BedLong = TEXT("bwa_test_bed_long.wav");    // 4-ch AmbiX, 12288 frames
	const TCHAR* const BedFront = TEXT("bwa_test_bed_front.wav");  // 4-ch AmbiX, a plane wave from the field's front
	const TCHAR* const Layout4 = TEXT("bwa_test_layout4.json");
	const int32 SubFrameFrames = 64, ShortFrames = 12288, LongFrames = 96000;

	void WriteFixtures();
	void WriteTone(const FString& FullPath, int32 Frames, int32 Channels, bool bFront = false, bool bDc = false);

	/** Captures LogBwAudio while it lives. */
	struct FLogCapture : public FOutputDevice
	{
		TArray<FString> Lines;          // "Warning: text"
		FLogCapture();
		virtual ~FLogCapture() override;
		virtual void Serialize(const TCHAR* V, ELogVerbosity::Type Verbosity, const FName& Category) override;
		// Both true: GLog then calls Serialize at the log call, not from its buffer a frame later,
		// so a test can count a line straight after the call that logs it.
		virtual bool CanBeUsedOnAnyThread() const override { return true; }
		virtual bool CanBeUsedOnMultipleThreads() const override { return true; }
		mutable FCriticalSection Lock;
		int32 Count(const TCHAR* Needle) const;
		/** Every warning and error, joined. Empty when the log is clean. */
		FString Problems() const;
	};

	/** One game world. Destroying it ends play, which is the engine's teardown path. */
	struct FWorld
	{
		UWorld* World = nullptr;
		ABwaEngine* Engine = nullptr;
		int64 BlocksRendered = 0;

		explicit FWorld(bool bBeginPlayNow = true);
		~FWorld();

		void BeginPlay();
		/** Spawn the engine actor: Manual sink, Cave profile, the default grid, 48 kHz / 256, and
		 *  itself as the listener. Those machine settings are the ACTOR's (Override Project
		 *  Settings on), so the host project's ini cannot change a test. Configure runs before the
		 *  actor is finished, so before any bring-up. In a world that has begun play the bring-up
		 *  runs inside this call. */
		ABwaEngine* SpawnEngine(TFunctionRef<void(ABwaEngine&)> Configure = [](ABwaEngine&) {});
		AActor* SpawnActor(const FVector& Location = FVector::ZeroVector, const FRotator& Rotation = FRotator::ZeroRotator, const TCHAR* Label = nullptr);
		template <typename T>
		T* AddComponent(AActor* Actor, TFunctionRef<void(T&)> Configure = [](T&) {})
		{
			T* C = NewObject<T>(Actor);
			Configure(*C);
			if (USceneComponent* S = Cast<USceneComponent>(C)) S->SetupAttachment(Actor->GetRootComponent());
			Actor->AddInstanceComponent(C);
			C->RegisterComponent();     // begins play at once in a world that has begun play
			return C;
		}
		UBwaEmitterComponent* Emitter(const TCHAR* Clip, bool bLoop, const FVector& Location = FVector(200.0, 0.0, 150.0), bool bAutoPlay = false);
		UBwaAmbisonicBedComponent* Bed(const TCHAR* Clip, bool bLoop, bool bAutoPlay = false);

		/** World frames: each one is one engine pump (push, commit, both drains, post-commit). */
		void Tick(int32 Frames = 1);
		/** Audio blocks, with no world tick: the "pump off" stretch. */
		void Render(int32 Blocks);
		/** Frames of interleaved render and tick, six blocks to a frame (32 ms of audio). */
		void Run(int32 Frames, int32 BlocksPerFrame = 6);
		/** Run until Condition holds or MaxFrames pass. */
		bool RunUntil(TFunctionRef<bool()> Condition, int32 MaxFrames = 200, int32 BlocksPerFrame = 6);
		/** Wall-clock version, for the engine's own threads (the acoustics sim, the async loader). */
		bool WaitUntil(TFunctionRef<bool()> Condition, double Seconds = 3.0);
		FVector ListenerRoom() const;
	};

	/** The project's machine settings (Project Settings > Plugins > BwAudio) for the life of a
	 *  scope. In memory only: nothing is saved, and the destructor puts back what was there. */
	struct FProjectMachine
	{
		UBwaSettings* Settings = GetMutableDefault<UBwaSettings>();
		const FBwaMachineSettings Saved = Settings->Machine;
		const bool bSavedOnCluster = Settings->bDeskFallbackOnCluster;
		FBwaMachineSettings& Machine = Settings->Machine;
		~FProjectMachine() { Settings->Machine = Saved; Settings->bDeskFallbackOnCluster = bSavedOnCluster; }
	};

	/** Count a component's dynamic delegate into an int. The counter lives until the next FWorld dies. */
	UBwaTestCounter* NewCounter(int32& Target);
	template <typename TDelegate>
	void Bind(TDelegate& Delegate, int32& Target) { Delegate.AddDynamic(NewCounter(Target), &UBwaTestCounter::Hit); }

	inline bool Near(const FVector& A, const FVector& B, double Tol = 1e-4) { return FVector::Dist(A, B) < Tol; }
}

#define BWA_TEST(Class, Name) IMPLEMENT_SIMPLE_AUTOMATION_TEST(Class, "BwAudio." Name, EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
