// A UObject for the components' dynamic delegates to call: it counts into an int the test owns.
#pragma once

#include "CoreMinimal.h"
#include "UObject/Object.h"
#include "BwaTestCounter.generated.h"

UCLASS()
class UBwaTestCounter : public UObject
{
	GENERATED_BODY()

public:
	int32* Target = nullptr;

	UFUNCTION()
	void Hit() { if (Target) ++*Target; }
};