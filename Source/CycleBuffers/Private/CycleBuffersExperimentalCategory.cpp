// Copyright Epic Games, Inc. All Rights Reserved.

#include "CycleBuffersExperimentalCategory.h"

#define LOCTEXT_NAMESPACE "FCycleBuffersModule"

UCycleBuffersExperimentalCategory::UCycleBuffersExperimentalCategory()
{
	mDisplayName = LOCTEXT("CycleBuffersExperimentalCategory_DisplayName", "Experimental");
	mMenuPriority = 100.0f;
}

#undef LOCTEXT_NAMESPACE
