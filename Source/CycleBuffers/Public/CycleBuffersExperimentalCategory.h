// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "Settings/FGUserSettingCategory.h"
#include "CycleBuffersExperimentalCategory.generated.h"

/** Sub-category for settings not yet promoted out of experimental status, kept separate from the core Machine Cycles settings. */
UCLASS()
class CYCLEBUFFERS_API UCycleBuffersExperimentalCategory : public UFGUserSettingCategory
{
	GENERATED_BODY()

public:
	UCycleBuffersExperimentalCategory();
};
