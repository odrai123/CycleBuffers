#include "CycleBuffers.h"

#include "Buildables/FGBuildableGeneratorFuel.h"
#include "Buildables/FGBuildableGeneratorNuclear.h"
#include "Buildables/FGBuildableManufacturer.h"
#include "CycleBuffersExperimentalCategory.h"
#include "EngineUtils.h"
#include "FGFactoryConnectionComponent.h"
#include "FGInventoryComponent.h"
#include "FGRecipe.h"
#include "ItemAmount.h"
#include "Module/GameInstanceModule.h"
#include "Patching/NativeHookManager.h"
#include "Registry/SessionSettingsRegistry.h"
#include "Resources/FGItemDescriptor.h"
#include "SessionSettings/SessionSettingsManager.h"

DEFINE_LOG_CATEGORY_STATIC(LogCycleBuffers, Log, All);
#define LOCTEXT_NAMESPACE "FCycleBuffersModule"

namespace
{
	static const FString InputSettingId = TEXT("CycleBuffers.InputBufferCycles");
	static const FString OutputSettingId = TEXT("CycleBuffers.OutputBufferCycles");
	static const FString EnableMachineBuffersSettingId = TEXT("CycleBuffers.EnableMachineBuffers");
	static const FString EnableStackBypassSettingId = TEXT("CycleBuffers.EnableStackBypass");
	static const FString EnableGeneratorBuffersSettingId = TEXT("CycleBuffers.EnableGeneratorBuffers");
	static const FString GeneratorBufferCyclesSettingId = TEXT("CycleBuffers.GeneratorBufferCycles");
	static const FString RequireSufficientInputBeltsConnectedSettingId =
		TEXT("CycleBuffers.RequireSufficientInputBeltsConnected");

	struct FCachedItemLimit
	{
		TSubclassOf<UFGItemDescriptor> ItemClass;
		int32 BufferLimit = 0;
	};

	struct FCachedRecipeLimits
	{
		TArray<FCachedItemLimit> Inputs;
		TArray<FCachedItemLimit> Outputs;
	};

	using FManufacturerInventoryChangedSignature = void (AFGBuildableManufacturer::*)(
		TSubclassOf<UFGItemDescriptor>,
		const int32,
		UFGInventoryComponent*);

	class FManufacturerCacheAccessor : public AFGBuildableManufacturer
	{
	public:
		static auto GetCachedIngredientDataMember()
		{
			return &FManufacturerCacheAccessor::mCachedIngredientData;
		}

		inline static constexpr FManufacturerInventoryChangedSignature InvalidateInputItemAddedPtr =
			static_cast<FManufacturerInventoryChangedSignature>(
				&FManufacturerCacheAccessor::InvalidateCacheCanProduce_InputItemAdded);

		inline static constexpr FManufacturerInventoryChangedSignature InvalidateOutputItemAddedPtr =
			static_cast<FManufacturerInventoryChangedSignature>(
				&FManufacturerCacheAccessor::InvalidateCacheCanProduce_OutputItemAdded);

		inline static constexpr FManufacturerInventoryChangedSignature InvalidateOutputItemRemovedPtr =
			static_cast<FManufacturerInventoryChangedSignature>(
				&FManufacturerCacheAccessor::InvalidateCacheCanProduce_OutputItemRemoved);
	};

	using FFactoryCollectFuelSignature = void (AFGBuildableGeneratorFuel::*)(float);
	using FFactoryCollectSupplementalSignature = void (AFGBuildableGeneratorFuel::*)(float);

	class FGeneratorFuelAccessor : public AFGBuildableGeneratorFuel
	{
	public:
		inline static constexpr FFactoryCollectFuelSignature FactoryCollectFuelPtr =
			static_cast<FFactoryCollectFuelSignature>(&FGeneratorFuelAccessor::Factory_CollectFuel);

		inline static constexpr FFactoryCollectSupplementalSignature FactoryCollectSupplementalPtr =
			static_cast<FFactoryCollectSupplementalSignature>(
				&FGeneratorFuelAccessor::Factory_CollectSupplementalResource);

		static auto GetFuelLoadAmountMember()
		{
			return &FGeneratorFuelAccessor::mFuelLoadAmount;
		}

		static auto GetUsesFluidsAsFuelMember()
		{
			return &FGeneratorFuelAccessor::mUsesFluidsAsFuel;
		}

		static auto GetSupplementalToPowerRatioMember()
		{
			return &FGeneratorFuelAccessor::mSupplementalToPowerRatio;
		}
	};

	TWeakObjectPtr<UWorld> CachedWorld;
	TMap<TSubclassOf<UFGRecipe>, FCachedRecipeLimits> RecipeLimitCache;
	TMap<TWeakObjectPtr<AFGBuildableGeneratorFuel>, int32> NativeWaterSlotSizeCache;

	int32 CachedInputBufferCycles = INDEX_NONE;
	int32 CachedOutputBufferCycles = INDEX_NONE;
	bool CachedMachineBuffersEnabled = true;
	bool CachedStackBypassEnabled = false;
	bool CachedGeneratorBuffersEnabled = true;
	int32 CachedGeneratorBufferCycles = 3;
	bool CachedRequireSufficientInputBeltsConnected = false;
	bool bInputBeltHeuristicSettingRegistered = false;

	TWeakObjectPtr<USessionSettingsManager> SubscribedSessionSettingsManager;
	FOnOptionUpdated SessionSettingsUpdatedDelegate;

	void ApplyCycleBuffers(AFGBuildableManufacturer* Manufacturer);
	void ApplyGeneratorBuffers(AFGBuildableGeneratorFuel* Generator);

	void NotifyManufacturerInputCapacityChanged(
		AFGBuildableManufacturer* Manufacturer,
		TSubclassOf<UFGItemDescriptor> ItemClass,
		const int32 OldCapacity,
		const int32 NewCapacity)
	{
		if (!IsValid(Manufacturer) || OldCapacity == NewCapacity)
		{
			return;
		}

		/*
		 * Input inventory contents have not changed, but changing their capacity can
		 * affect the manufacturer's next collection/production decision. The normal
		 * input-item notification invalidates the manufacturer's cached CanProduce
		 * state; use it here so live setting changes are reconsidered immediately.
		 *
		 * Use the "item added" invalidation path for either direction. We only want
		 * the cache refresh, not to imply that ingredients were actually removed.
		 */
		(Manufacturer->*FManufacturerCacheAccessor::InvalidateInputItemAddedPtr)(
			ItemClass,
			1,
			nullptr);
	}

	void NotifyManufacturerOutputCapacityChanged(
		AFGBuildableManufacturer* Manufacturer,
		TSubclassOf<UFGItemDescriptor> ItemClass,
		const int32 OldCapacity,
		const int32 NewCapacity)
	{
		if (!IsValid(Manufacturer) || OldCapacity == NewCapacity)
		{
			return;
		}

		/*
		 * AFGBuildableManufacturer caches whether its output has room. Changing an
		 * arbitrary slot size does not fire the normal inventory add/remove callbacks,
		 * so that cache can otherwise remain stale until an item physically moves.
		 *
		 * Mimic the equivalent inventory-direction notification:
		 *   capacity decreased -> output effectively became fuller
		 *   capacity increased -> output effectively gained space
		 *
		 * The callback arguments are only used as inventory-change context by the
		 * manufacturer; the inventory contents themselves are not modified.
		 */
		if (NewCapacity < OldCapacity)
		{
			(Manufacturer->*FManufacturerCacheAccessor::InvalidateOutputItemAddedPtr)(
				ItemClass,
				1,
				nullptr);
		}
		else
		{
			(Manufacturer->*FManufacturerCacheAccessor::InvalidateOutputItemRemovedPtr)(
				ItemClass,
				1,
				nullptr);
		}
	}

	int32 CalculateCycleCap(const int32 AmountPerCycle, const int32 NumberOfCycles)
	{
		return FMath::Max(1, AmountPerCycle * NumberOfCycles);
	}

	const FCachedItemLimit* FindCachedLimit(
		const TArray<FCachedItemLimit>& Limits,
		TSubclassOf<UFGItemDescriptor> ItemClass)
	{
		if (!ItemClass)
		{
			return nullptr;
		}

		return Limits.FindByPredicate(
			[ItemClass](const FCachedItemLimit& Entry)
			{
				return Entry.ItemClass == ItemClass;
			});
	}

	int32 ClampToEffectiveStackSize(
		const TSubclassOf<UFGItemDescriptor> ItemClass,
		const int32 RequestedLimit,
		const bool AllowStackBypass)
	{
		const int32 SafeRequestedLimit = FMath::Max(1, RequestedLimit);

		if (AllowStackBypass || !ItemClass)
		{
			return SafeRequestedLimit;
		}

		const int32 EffectiveStackSize = UFGItemDescriptor::GetStackSize(ItemClass);
		if (EffectiveStackSize <= 0)
		{
			return SafeRequestedLimit;
		}

		return FMath::Min(SafeRequestedLimit, EffectiveStackSize);
	}

	int32 GetGeneratorFuelLoadAmount(AFGBuildableGeneratorFuel* Generator)
	{
		if (!IsValid(Generator))
		{
			return 1;
		}

		auto Member = FGeneratorFuelAccessor::GetFuelLoadAmountMember();
		return FMath::Max(1, static_cast<int32>(Generator->*Member));
	}

	bool GeneratorUsesFluidFuel(AFGBuildableGeneratorFuel* Generator)
	{
		if (!IsValid(Generator))
		{
			return false;
		}

		auto Member = FGeneratorFuelAccessor::GetUsesFluidsAsFuelMember();
		return Generator->*Member;
	}

	float GetGeneratorSupplementalToPowerRatio(AFGBuildableGeneratorFuel* Generator)
	{
		if (!IsValid(Generator))
		{
			return 0.0f;
		}

		auto Member = FGeneratorFuelAccessor::GetSupplementalToPowerRatioMember();
		return Generator->*Member;
	}

	int32 CalculateGeneratorFuelLimit(AFGBuildableGeneratorFuel* Generator)
	{
		return CalculateCycleCap(GetGeneratorFuelLoadAmount(Generator), CachedGeneratorBufferCycles);
	}

	/*
	 * Supplemental resources in the vanilla generators are water.
	 * mSupplementalToPowerRatio is the raw supplemental quantity consumed per
	 * MW-second of generated energy. Fuel energy is also expressed in MW-seconds
	 * (MJ), so their product is the raw water amount consumed by one fuel item.
	 *
	 * Coal sanity check: 300 MJ * 10 L/MW-s = 3000 L = 3 m3 per coal.
	 * Nuclear sanity check: one rod resolves to 1,200,000 L = 1200 m3.
	 */
	int32 CalculateGeneratorWaterLimit(AFGBuildableGeneratorFuel* Generator)
	{
		if (!IsValid(Generator))
		{
			return INDEX_NONE;
		}

		const TSubclassOf<UFGItemDescriptor> FuelClass = Generator->GetCurrentFuelClass();
		if (!FuelClass)
		{
			/* Assume Coal until the first fuel item is known. Keep a 6.4 m3 minimum
			 * so a first Compacted Coal burn can always start. */
			const int32 CoalBasedLimit = 3000 * CachedGeneratorBufferCycles;
			return FMath::Max(6400, CoalBasedLimit);
		}

		const float FuelEnergyMJ = UFGItemDescriptor::GetEnergyValue(FuelClass);
		const float SupplementalToPowerRatio = GetGeneratorSupplementalToPowerRatio(Generator);
		if (FuelEnergyMJ <= 0.0f || SupplementalToPowerRatio <= 0.0f)
		{
			return INDEX_NONE;
		}

		const float RawWaterPerFuel = FuelEnergyMJ * SupplementalToPowerRatio;
		const float RawWaterLimit = RawWaterPerFuel * static_cast<float>(CachedGeneratorBufferCycles);
		return FMath::Max(1, FMath::CeilToInt(RawWaterLimit));
	}

	void ResetRecipeCache()
	{
		RecipeLimitCache.Empty();
		CachedInputBufferCycles = INDEX_NONE;
		CachedOutputBufferCycles = INDEX_NONE;
	}

	void UnsubscribeFromSessionSettings()
	{
		if (SessionSettingsUpdatedDelegate.IsBound())
		{
			if (USessionSettingsManager* Manager = SubscribedSessionSettingsManager.Get())
			{
				Manager->UnsubscribeToAllOptionUpdates(SessionSettingsUpdatedDelegate);
			}
		}

		SubscribedSessionSettingsManager.Reset();
		SessionSettingsUpdatedDelegate.Unbind();
	}

	void ReapplyAllManufacturers(UWorld* World)
	{
		if (!IsValid(World))
		{
			return;
		}

		for (TActorIterator<AFGBuildableManufacturer> It(World); It; ++It)
		{
			if (AFGBuildableManufacturer* Manufacturer = *It; IsValid(Manufacturer))
			{
				ApplyCycleBuffers(Manufacturer);
			}
		}
	}

	void ReapplyAllGenerators(UWorld* World)
	{
		if (!IsValid(World))
		{
			return;
		}

		for (TActorIterator<AFGBuildableGeneratorFuel> It(World); It; ++It)
		{
			if (AFGBuildableGeneratorFuel* Generator = *It; IsValid(Generator))
			{
				ApplyGeneratorBuffers(Generator);
			}
		}
	}

	void GetGeneratorBufferSettings(UObject* WorldContext, bool& OutEnabled, int32& OutGeneratorCycles)
	{
		OutEnabled = true;
		OutGeneratorCycles = 3;

		if (!IsValid(WorldContext))
		{
			return;
		}

		UWorld* World = WorldContext->GetWorld();
		if (!IsValid(World))
		{
			return;
		}

		USessionSettingsManager* SessionSettings = World->GetSubsystem<USessionSettingsManager>();
		if (!IsValid(SessionSettings))
		{
			return;
		}

		OutEnabled = SessionSettings->GetBoolOptionValue(EnableGeneratorBuffersSettingId);
		OutGeneratorCycles = SessionSettings->GetIntOptionValue(GeneratorBufferCyclesSettingId);
		if (OutGeneratorCycles < 1)
		{
			OutGeneratorCycles = 3;
		}
	}

	void RefreshGeneratorSettings(UObject* WorldContext)
	{
		bool Enabled = true;
		int32 GeneratorCycles = 3;
		GetGeneratorBufferSettings(WorldContext, Enabled, GeneratorCycles);
		CachedGeneratorBuffersEnabled = Enabled;
		CachedGeneratorBufferCycles = GeneratorCycles;
	}

	void HandleSessionSettingUpdated(const FString SettingId, const FVariant Value)
	{
		const bool ManufacturerSettingChanged =
			SettingId == EnableMachineBuffersSettingId ||
			SettingId == EnableStackBypassSettingId ||
			SettingId == RequireSufficientInputBeltsConnectedSettingId ||
			SettingId == InputSettingId ||
			SettingId == OutputSettingId;
		const bool GeneratorSettingChanged =
			SettingId == EnableGeneratorBuffersSettingId || SettingId == GeneratorBufferCyclesSettingId;

		if (!ManufacturerSettingChanged && !GeneratorSettingChanged)
		{
			return;
		}

		UWorld* World = CachedWorld.Get();
		if (!IsValid(World))
		{
			return;
		}

		if (ManufacturerSettingChanged)
		{
			ResetRecipeCache();
			UE_LOG(LogCycleBuffers, Log, TEXT("Manufacturer buffer settings changed - reapplying limits."));
			ReapplyAllManufacturers(World);
		}

		if (GeneratorSettingChanged)
		{
			RefreshGeneratorSettings(World);
			UE_LOG(LogCycleBuffers, Log, TEXT("Generator buffer settings changed - reapplying limits."));
			ReapplyAllGenerators(World);
		}
	}

	void SubscribeToSessionSettings(UWorld* World)
	{
		if (!IsValid(World))
		{
			return;
		}

		USessionSettingsManager* Manager = World->GetSubsystem<USessionSettingsManager>();
		if (!IsValid(Manager))
		{
			return;
		}

		if (SubscribedSessionSettingsManager.Get() == Manager && SessionSettingsUpdatedDelegate.IsBound())
		{
			return;
		}

		UnsubscribeFromSessionSettings();
		SessionSettingsUpdatedDelegate = FOnOptionUpdated::CreateStatic(&HandleSessionSettingUpdated);
		Manager->SubscribeToAllOptionUpdates(SessionSettingsUpdatedDelegate);
		SubscribedSessionSettingsManager = Manager;
	}

	void EnsureCorrectWorld(UObject* WorldContext)
	{
		if (!IsValid(WorldContext))
		{
			return;
		}

		UWorld* CurrentWorld = WorldContext->GetWorld();
		if (!IsValid(CurrentWorld))
		{
			return;
		}

		if (CachedWorld.Get() != CurrentWorld)
		{
			UnsubscribeFromSessionSettings();
			NativeWaterSlotSizeCache.Empty();
			CachedWorld = CurrentWorld;
			ResetRecipeCache();
			SubscribeToSessionSettings(CurrentWorld);
			RefreshGeneratorSettings(CurrentWorld);
		}
		else if (!SubscribedSessionSettingsManager.IsValid())
		{
			SubscribeToSessionSettings(CurrentWorld);
		}
	}

	void GetCycleBufferSettings(
		UObject* WorldContext,
		bool& OutEnabled,
		bool& OutAllowStackBypass,
		bool& OutRequireSufficientInputBeltsConnected,
		int32& OutInputCycles,
		int32& OutOutputCycles)
	{
		OutEnabled = true;
		OutAllowStackBypass = false;
		OutRequireSufficientInputBeltsConnected = false;
		OutInputCycles = 3;
		OutOutputCycles = 10;

		if (!IsValid(WorldContext))
		{
			return;
		}

		UWorld* World = WorldContext->GetWorld();
		if (!IsValid(World))
		{
			return;
		}

		USessionSettingsManager* SessionSettings = World->GetSubsystem<USessionSettingsManager>();
		if (!IsValid(SessionSettings))
		{
			return;
		}

		OutEnabled = SessionSettings->GetBoolOptionValue(EnableMachineBuffersSettingId);
		OutAllowStackBypass = SessionSettings->GetBoolOptionValue(EnableStackBypassSettingId);
		OutRequireSufficientInputBeltsConnected =
			SessionSettings->GetBoolOptionValue(RequireSufficientInputBeltsConnectedSettingId);
		OutInputCycles = SessionSettings->GetIntOptionValue(InputSettingId);
		OutOutputCycles = SessionSettings->GetIntOptionValue(OutputSettingId);

		if (OutInputCycles < 1)
		{
			OutInputCycles = 3;
		}
		if (OutOutputCycles < 1)
		{
			OutOutputCycles = 10;
		}
	}

	void CheckForConfigurationChange(
		const int32 InputCycles,
		const int32 OutputCycles,
		const bool AllowStackBypass)
	{
		if (
			InputCycles == CachedInputBufferCycles &&
			OutputCycles == CachedOutputBufferCycles &&
			AllowStackBypass == CachedStackBypassEnabled)
		{
			return;
		}

		RecipeLimitCache.Empty();
		CachedInputBufferCycles = InputCycles;
		CachedOutputBufferCycles = OutputCycles;
		CachedStackBypassEnabled = AllowStackBypass;
	}

	const FCachedRecipeLimits* GetOrCreateRecipeLimits(AFGBuildableManufacturer* Manufacturer)
	{
		if (!IsValid(Manufacturer))
		{
			return nullptr;
		}

		EnsureCorrectWorld(Manufacturer);

		const TSubclassOf<UFGRecipe> Recipe = Manufacturer->GetCurrentRecipe();
		if (!Recipe)
		{
			return nullptr;
		}

		bool Enabled = true;
		bool AllowStackBypass = false;
		bool RequireSufficientInputBeltsConnected = false;
		int32 InputCycles = 3;
		int32 OutputCycles = 10;
		GetCycleBufferSettings(
			Manufacturer,
			Enabled,
			AllowStackBypass,
			RequireSufficientInputBeltsConnected,
			InputCycles,
			OutputCycles);
		CachedMachineBuffersEnabled = Enabled;
		CachedRequireSufficientInputBeltsConnected = RequireSufficientInputBeltsConnected;
		CheckForConfigurationChange(InputCycles, OutputCycles, AllowStackBypass);

		if (const FCachedRecipeLimits* Existing = RecipeLimitCache.Find(Recipe))
		{
			return Existing;
		}

		FCachedRecipeLimits NewLimits;
		const TArray<FItemAmount> Ingredients = UFGRecipe::GetIngredients(Manufacturer, Recipe);
		const TArray<FItemAmount> Products = UFGRecipe::GetProducts(Recipe);
		NewLimits.Inputs.Reserve(Ingredients.Num());
		NewLimits.Outputs.Reserve(Products.Num());

		for (const FItemAmount& Ingredient : Ingredients)
		{
			if (!Ingredient.ItemClass)
			{
				continue;
			}

			FCachedItemLimit& Limit = NewLimits.Inputs.AddDefaulted_GetRef();
			Limit.ItemClass = Ingredient.ItemClass;
			Limit.BufferLimit = ClampToEffectiveStackSize(
				Ingredient.ItemClass,
				CalculateCycleCap(Ingredient.Amount, InputCycles),
				AllowStackBypass);
		}

		for (const FItemAmount& Product : Products)
		{
			if (!Product.ItemClass)
			{
				continue;
			}

			FCachedItemLimit& Limit = NewLimits.Outputs.AddDefaulted_GetRef();
			Limit.ItemClass = Product.ItemClass;
			Limit.BufferLimit = ClampToEffectiveStackSize(
				Product.ItemClass,
				CalculateCycleCap(Product.Amount, OutputCycles),
				AllowStackBypass);
		}

		return &RecipeLimitCache.Add(Recipe, MoveTemp(NewLimits));
	}

	void RestoreManufacturerBuffers(AFGBuildableManufacturer* Manufacturer)
	{
		if (!IsValid(Manufacturer) || !Manufacturer->GetCurrentRecipe())
		{
			return;
		}

		UFGInventoryComponent* InputInventory = Manufacturer->GetInputInventory();
		UFGInventoryComponent* OutputInventory = Manufacturer->GetOutputInventory();

		if (IsValid(InputInventory))
		{
			for (int32 SlotIndex = 0; SlotIndex < InputInventory->GetSizeLinear(); ++SlotIndex)
			{
				const int32 OldCapacity = InputInventory->GetSlotSize(SlotIndex);

				TSubclassOf<UFGItemDescriptor> ItemClass = InputInventory->GetAllowedItemOnIndex(SlotIndex);
				if (!ItemClass)
				{
					FInventoryStack Stack;
					if (InputInventory->GetStackFromIndex(SlotIndex, Stack) && Stack.HasItems())
					{
						ItemClass = Stack.Item.GetItemClass();
					}
				}

				InputInventory->RemoveArbitrarySlotSize(SlotIndex);

				const int32 NewCapacity = InputInventory->GetSlotSize(SlotIndex);
				NotifyManufacturerInputCapacityChanged(
					Manufacturer,
					ItemClass,
					OldCapacity,
					NewCapacity);
			}
		}

		if (IsValid(OutputInventory))
		{
			for (int32 SlotIndex = 0; SlotIndex < OutputInventory->GetSizeLinear(); ++SlotIndex)
			{
				const int32 OldCapacity = OutputInventory->GetSlotSize(SlotIndex);

				TSubclassOf<UFGItemDescriptor> ItemClass = OutputInventory->GetAllowedItemOnIndex(SlotIndex);
				if (!ItemClass)
				{
					FInventoryStack Stack;
					if (OutputInventory->GetStackFromIndex(SlotIndex, Stack) && Stack.HasItems())
					{
						ItemClass = Stack.Item.GetItemClass();
					}
				}

				OutputInventory->RemoveArbitrarySlotSize(SlotIndex);

				const int32 NewCapacity = OutputInventory->GetSlotSize(SlotIndex);
				NotifyManufacturerOutputCapacityChanged(
					Manufacturer,
					ItemClass,
					OldCapacity,
					NewCapacity);
			}
		}

		auto CachedIngredientDataMember = FManufacturerCacheAccessor::GetCachedIngredientDataMember();
		TArray<FSimpleIngredientData>& CachedIngredientData = Manufacturer->*CachedIngredientDataMember;
		const TArray<FItemAmount> Ingredients =
			UFGRecipe::GetIngredients(Manufacturer, Manufacturer->GetCurrentRecipe());

		// mCachedIngredientData is not guaranteed to use the same cross-form ordering
		// as the recipe ingredient array. Only solid entries need touching here:
		// native belt admission uses their cached StackSize, while fluid/gas inputs
		// are governed by the inventory slot-size override itself.
		int32 NextSolidIngredient = 0;
		for (FSimpleIngredientData& CachedIngredient : CachedIngredientData)
		{
			if (CachedIngredient.Form != EResourceForm::RF_SOLID)
			{
				continue;
			}

			while (NextSolidIngredient < Ingredients.Num())
			{
				const FItemAmount& Ingredient = Ingredients[NextSolidIngredient++];
				if (Ingredient.ItemClass &&
					UFGItemDescriptor::GetForm(Ingredient.ItemClass) == EResourceForm::RF_SOLID)
				{
					CachedIngredient.StackSize =
						UFGItemDescriptor::GetStackSize(Ingredient.ItemClass);
					break;
				}
			}
		}
	}

	/*
	 * Whether Manufacturer has enough belt inputs connected to satisfy the
	 * insufficient-input-belts heuristic, given Limits' recipe requirements.
	 * True if the connected input-belt count meets or exceeds the number of
	 * distinct solid ingredients required, or if the recipe needs none.
	 */
	bool HasSufficientConnectedInputBelts(AFGBuildableManufacturer* Manufacturer, const FCachedRecipeLimits* Limits)
	{
		if (!IsValid(Manufacturer) || Limits == nullptr)
		{
			return true;
		}

		int32 RequiredSolidInputCount = 0;
		for (const FCachedItemLimit& Limit : Limits->Inputs)
		{
			if (Limit.ItemClass && UFGItemDescriptor::GetForm(Limit.ItemClass) == EResourceForm::RF_SOLID)
			{
				++RequiredSolidInputCount;
			}
		}

		if (RequiredSolidInputCount <= 0)
		{
			return true;
		}

		TArray<UFGFactoryConnectionComponent*> Connectors;
		Manufacturer->GetComponents<UFGFactoryConnectionComponent>(Connectors);

		int32 ConnectedInputCount = 0;
		for (UFGFactoryConnectionComponent* Connector : Connectors)
		{
			if (IsValid(Connector) &&
				Connector->GetDirection() == EFactoryConnectionDirection::FCD_INPUT &&
				Connector->IsConnected())
			{
				++ConnectedInputCount;
			}
		}

		return ConnectedInputCount >= RequiredSolidInputCount;
	}

	void ApplyCycleBuffers(AFGBuildableManufacturer* Manufacturer)
	{
		if (!IsValid(Manufacturer) || !Manufacturer->GetCurrentRecipe())
		{
			return;
		}

		EnsureCorrectWorld(Manufacturer);

		bool Enabled = true;
		bool AllowStackBypass = false;
		bool RequireSufficientInputBeltsConnected = false;
		int32 InputCycles = 3;
		int32 OutputCycles = 10;
		GetCycleBufferSettings(
			Manufacturer,
			Enabled,
			AllowStackBypass,
			RequireSufficientInputBeltsConnected,
			InputCycles,
			OutputCycles);
		CachedMachineBuffersEnabled = Enabled;
		CachedRequireSufficientInputBeltsConnected = RequireSufficientInputBeltsConnected;
		CheckForConfigurationChange(InputCycles, OutputCycles, AllowStackBypass);

		if (!CachedMachineBuffersEnabled)
		{
			RestoreManufacturerBuffers(Manufacturer);
			return;
		}

		UFGInventoryComponent* InputInventory = Manufacturer->GetInputInventory();
		UFGInventoryComponent* OutputInventory = Manufacturer->GetOutputInventory();
		if (!IsValid(InputInventory) || !IsValid(OutputInventory))
		{
			return;
		}

		const FCachedRecipeLimits* Limits = GetOrCreateRecipeLimits(Manufacturer);
		if (Limits == nullptr)
		{
			return;
		}

		if (CachedRequireSufficientInputBeltsConnected && !HasSufficientConnectedInputBelts(Manufacturer, Limits))
		{
			RestoreManufacturerBuffers(Manufacturer);
			return;
		}

		/*
		 * Apply the stored-slot limit using the actual item where available, falling
		 * back to the inventory filter while empty. Fluid pull capacity is handled
		 * separately by the GetSlotSize hook below because the native manufacturer
		 * code may query a different pipe access index before depositing into the
		 * recipe ingredient slot.
		 */
		for (int32 SlotIndex = 0; SlotIndex < InputInventory->GetSizeLinear(); ++SlotIndex)
		{
			TSubclassOf<UFGItemDescriptor> ItemClass = nullptr;

			FInventoryStack Stack;
			if (InputInventory->GetStackFromIndex(SlotIndex, Stack) && Stack.HasItems())
			{
				ItemClass = Stack.Item.GetItemClass();
			}
			else
			{
				ItemClass = InputInventory->GetAllowedItemOnIndex(SlotIndex);
			}

			if (const FCachedItemLimit* Limit = FindCachedLimit(Limits->Inputs, ItemClass))
			{
				const int32 OldCapacity = InputInventory->GetSlotSize(SlotIndex);

				InputInventory->AddArbitrarySlotSize(SlotIndex, Limit->BufferLimit);

				const int32 NewCapacity = InputInventory->GetSlotSize(SlotIndex);
				NotifyManufacturerInputCapacityChanged(
					Manufacturer,
					ItemClass,
					OldCapacity,
					NewCapacity);
			}
		}

		const int32 OutputEntriesToApply =
			FMath::Min(OutputInventory->GetSizeLinear(), Limits->Outputs.Num());
		for (int32 SlotIndex = 0; SlotIndex < OutputEntriesToApply; ++SlotIndex)
		{
			const FCachedItemLimit& OutputLimit = Limits->Outputs[SlotIndex];
			const int32 OldCapacity = OutputInventory->GetSlotSize(SlotIndex);

			OutputInventory->AddArbitrarySlotSize(
				SlotIndex,
				OutputLimit.BufferLimit);

			const int32 NewCapacity = OutputInventory->GetSlotSize(SlotIndex);
			NotifyManufacturerOutputCapacityChanged(
				Manufacturer,
				OutputLimit.ItemClass,
				OldCapacity,
				NewCapacity);
		}

		auto CachedIngredientDataMember = FManufacturerCacheAccessor::GetCachedIngredientDataMember();
		TArray<FSimpleIngredientData>& CachedIngredientData = Manufacturer->*CachedIngredientDataMember;

		// Do not map this cache to recipe inputs by raw array index. Blenders can
		// order fluid/gas/solid cached entries differently from UFGRecipe::GetIngredients().
		// We only need to change solid cached StackSize values for native belt admission.
		int32 NextSolidLimit = 0;
		for (FSimpleIngredientData& CachedIngredient : CachedIngredientData)
		{
			if (CachedIngredient.Form != EResourceForm::RF_SOLID)
			{
				continue;
			}

			while (NextSolidLimit < Limits->Inputs.Num())
			{
				const FCachedItemLimit& Limit = Limits->Inputs[NextSolidLimit++];
				if (Limit.ItemClass &&
					UFGItemDescriptor::GetForm(Limit.ItemClass) == EResourceForm::RF_SOLID)
				{
					CachedIngredient.StackSize = Limit.BufferLimit;
					break;
				}
			}
		}
	}

	int32 GetOrCacheNativeWaterSlotSize(AFGBuildableGeneratorFuel* Generator)
	{
		if (!IsValid(Generator))
		{
			return INDEX_NONE;
		}

		const TWeakObjectPtr<AFGBuildableGeneratorFuel> Key(Generator);
		if (const int32* CachedSize = NativeWaterSlotSizeCache.Find(Key))
		{
			return *CachedSize;
		}

		UFGInventoryComponent* FuelInventory = Generator->GetFuelInventory();
		if (!IsValid(FuelInventory))
		{
			return INDEX_NONE;
		}

		const int32 WaterIndex = Generator->GetSupplementalResourceInventoryIndex();
		if (WaterIndex < 0 || WaterIndex >= FuelInventory->GetSizeLinear())
		{
			return INDEX_NONE;
		}

		const int32 NativeSlotSize = FuelInventory->GetSlotSize(WaterIndex);
		if (NativeSlotSize <= 0)
		{
			return INDEX_NONE;
		}

		NativeWaterSlotSizeCache.Add(Key, NativeSlotSize);
		return NativeSlotSize;
	}

	void RemoveGeneratorFuelOverride(AFGBuildableGeneratorFuel* Generator)
	{
		if (!IsValid(Generator))
		{
			return;
		}

		UFGInventoryComponent* FuelInventory = Generator->GetFuelInventory();
		if (!IsValid(FuelInventory))
		{
			return;
		}

		const int32 FuelIndex = Generator->GetFuelInventoryIndex();
		if (FuelIndex >= 0 && FuelIndex < FuelInventory->GetSizeLinear())
		{
			FuelInventory->RemoveArbitrarySlotSize(FuelIndex);
		}
	}

	void RemoveGeneratorWaterOverride(AFGBuildableGeneratorFuel* Generator)
	{
		if (!IsValid(Generator))
		{
			return;
		}

		UFGInventoryComponent* FuelInventory = Generator->GetFuelInventory();
		if (!IsValid(FuelInventory))
		{
			return;
		}

		const int32 WaterIndex = Generator->GetSupplementalResourceInventoryIndex();
		if (
			!Generator->IsA<AFGBuildableGeneratorNuclear>() &&
			WaterIndex >= 0 &&
			WaterIndex < FuelInventory->GetSizeLinear())
		{
			FuelInventory->RemoveArbitrarySlotSize(WaterIndex);
		}
	}

	bool ApplyGeneratorWaterLimitIfReady(AFGBuildableGeneratorFuel* Generator, int32& OutWaterLimit)
	{
		if (!IsValid(Generator) || Generator->IsA<AFGBuildableGeneratorNuclear>())
		{
			OutWaterLimit = INDEX_NONE;
			return false;
		}


		const int32 CalculatedWaterLimit = CalculateGeneratorWaterLimit(Generator);
		if (CalculatedWaterLimit <= 0)
		{
			OutWaterLimit = INDEX_NONE;
			return false;
		}

		UFGInventoryComponent* FuelInventory = Generator->GetFuelInventory();
		if (!IsValid(FuelInventory))
		{
			OutWaterLimit = INDEX_NONE;
			return false;
		}

		const int32 WaterIndex = Generator->GetSupplementalResourceInventoryIndex();
		if (WaterIndex < 0 || WaterIndex >= FuelInventory->GetSizeLinear())
		{
			OutWaterLimit = INDEX_NONE;
			return false;
		}

		const int32 NativeWaterSlotSize = GetOrCacheNativeWaterSlotSize(Generator);
		if (NativeWaterSlotSize <= 0)
		{
			OutWaterLimit = INDEX_NONE;
			return false;
		}

		OutWaterLimit = FMath::Min(CalculatedWaterLimit, NativeWaterSlotSize);

		/*
		 * Supplemental water uses GetSlotSize() before pulling from the pipe.
		 * Clamp the cycle-based target to this generator's original native water
		 * capacity so CycleBuffers can shrink the buffer, but never enlarge it.
		 */
		if (FuelInventory->GetSlotSize(WaterIndex) != OutWaterLimit)
		{
			FuelInventory->RemoveArbitrarySlotSize(WaterIndex);
			FuelInventory->AddArbitrarySlotSize(WaterIndex, OutWaterLimit);
		}

		return true;
	}

	void ApplyGeneratorBuffers(AFGBuildableGeneratorFuel* Generator)
	{
		if (!IsValid(Generator))
		{
			return;
		}

		EnsureCorrectWorld(Generator);
		RefreshGeneratorSettings(Generator);

		UFGInventoryComponent* FuelInventory = Generator->GetFuelInventory();
		if (!IsValid(FuelInventory))
		{
			return;
		}

		const int32 FuelIndex = Generator->GetFuelInventoryIndex();
		const int32 WaterIndex = Generator->GetSupplementalResourceInventoryIndex();

		if (FuelIndex >= 0 && FuelIndex < FuelInventory->GetSizeLinear())
		{
			FuelInventory->RemoveArbitrarySlotSize(FuelIndex);
		}
		if (
			!Generator->IsA<AFGBuildableGeneratorNuclear>() &&
			WaterIndex >= 0 &&
			WaterIndex < FuelInventory->GetSizeLinear())
		{
			FuelInventory->RemoveArbitrarySlotSize(WaterIndex);

			/* Capture the unmodified/native water capacity before applying our cap. */
			const TWeakObjectPtr<AFGBuildableGeneratorFuel> Key(Generator);
			if (!NativeWaterSlotSizeCache.Contains(Key))
			{
				const int32 NativeSlotSize = FuelInventory->GetSlotSize(WaterIndex);
				if (NativeSlotSize > 0)
				{
					NativeWaterSlotSizeCache.Add(Key, NativeSlotSize);
				}
			}
		}

		if (!CachedGeneratorBuffersEnabled)
		{
			return;
		}

		/* Fluid/gas fuels natively honour GetSlotSize(). Solid fuels use the pre-hook. */
		if (
			FuelIndex >= 0 &&
			FuelIndex < FuelInventory->GetSizeLinear() &&
			GeneratorUsesFluidFuel(Generator))
		{
			FuelInventory->AddArbitrarySlotSize(FuelIndex, CalculateGeneratorFuelLimit(Generator));
		}

		/* Fuel may not yet be known at BeginPlay; the supplemental hook retries lazily. */
		int32 IgnoredWaterLimit = INDEX_NONE;
		ApplyGeneratorWaterLimitIfReady(Generator, IgnoredWaterLimit);
	}

	const FCachedItemLimit* GetManufacturerFluidInputLimit(
		const UFGInventoryComponent* Inventory,
		TSubclassOf<UFGItemDescriptor> ItemClass)
	{
		if (!IsValid(Inventory) || !ItemClass || !CachedMachineBuffersEnabled)
		{
			return nullptr;
		}

		const EResourceForm Form = UFGItemDescriptor::GetForm(ItemClass);
		if (Form != EResourceForm::RF_LIQUID && Form != EResourceForm::RF_GAS)
		{
			return nullptr;
		}

		AFGBuildableManufacturer* Manufacturer =
			Cast<AFGBuildableManufacturer>(Inventory->GetOwner());
		if (!IsValid(Manufacturer) ||
			Manufacturer->GetInputInventory() != Inventory ||
			!Manufacturer->GetCurrentRecipe())
		{
			return nullptr;
		}

		const TSubclassOf<UFGRecipe> Recipe = Manufacturer->GetCurrentRecipe();
		const FCachedRecipeLimits* Limits = RecipeLimitCache.Find(Recipe);
		if (Limits == nullptr)
		{
			Limits = GetOrCreateRecipeLimits(Manufacturer);
		}

		return Limits != nullptr
			? FindCachedLimit(Limits->Inputs, ItemClass)
			: nullptr;
	}

	bool ShouldBlockGeneratorFuelCollection(AFGBuildableGeneratorFuel* Generator)
	{
		if (!IsValid(Generator) || !CachedGeneratorBuffersEnabled)
		{
			return false;
		}

		UFGInventoryComponent* FuelInventory = Generator->GetFuelInventory();
		if (!IsValid(FuelInventory))
		{
			return false;
		}

		const int32 FuelIndex = Generator->GetFuelInventoryIndex();
		if (FuelIndex < 0 || FuelIndex >= FuelInventory->GetSizeLinear())
		{
			return false;
		}

		FInventoryStack FuelStack;
		if (!FuelInventory->GetStackFromIndex(FuelIndex, FuelStack))
		{
			return false;
		}

		return FuelStack.NumItems >= CalculateGeneratorFuelLimit(Generator);
	}

	bool ShouldBlockGeneratorSupplementalCollection(AFGBuildableGeneratorFuel* Generator)
	{
		if (!IsValid(Generator) || !CachedGeneratorBuffersEnabled)
		{
			return false;
		}

		UFGInventoryComponent* FuelInventory = Generator->GetFuelInventory();
		if (!IsValid(FuelInventory))
		{
			return false;
		}

		const int32 WaterIndex = Generator->GetSupplementalResourceInventoryIndex();
		if (WaterIndex < 0 || WaterIndex >= FuelInventory->GetSizeLinear())
		{
			return false;
		}

		int32 WaterLimit = INDEX_NONE;
		if (!ApplyGeneratorWaterLimitIfReady(Generator, WaterLimit))
		{
			/* No current fuel yet: leave vanilla collection untouched until the ratio is calculable. */
			return false;
		}

		FInventoryStack WaterStack;
		if (!FuelInventory->GetStackFromIndex(WaterIndex, WaterStack))
		{
			return false;
		}

		return WaterStack.NumItems >= WaterLimit;
	}

	/*
	 * Re-applies buffer sizing for Connector's owning manufacturer after its
	 * connection state changes; no-ops for non-input or non-manufacturer
	 * connectors. ApplyCycleBuffers recomputes from live state, so no
	 * separate restore path is needed here.
	 */
	void ReevaluateManufacturerConnector(UFGFactoryConnectionComponent* Connector)
	{
		if (!IsValid(Connector) || Connector->GetDirection() != EFactoryConnectionDirection::FCD_INPUT)
		{
			return;
		}

		if (AFGBuildableManufacturer* Manufacturer = Cast<AFGBuildableManufacturer>(Connector->GetOwner()))
		{
			ApplyCycleBuffers(Manufacturer);
		}
	}

	/*
	 * Registers the insufficient-input-belts checkbox on GameInstanceModule's
	 * game instance, under the Experimental sub-category rather than Machine
	 * Cycles, since this heuristic hasn't been promoted to a core setting.
	 * No-ops if already registered or if GameInstanceModule isn't ready yet.
	 */
	void RegisterInputBeltHeuristicSetting(UGameInstanceModule* GameInstanceModule)
	{
		if (bInputBeltHeuristicSettingRegistered || !IsValid(GameInstanceModule))
		{
			return;
		}

		UGameInstance* GameInstance = GameInstanceModule->GetGameInstance();
		if (!IsValid(GameInstance))
		{
			return;
		}

		USMLSessionSettingsRegistry* Registry = GameInstance->GetSubsystem<USMLSessionSettingsRegistry>();
		if (!IsValid(Registry))
		{
			return;
		}

		UClass* CategoryClass =
			LoadClass<UFGUserSettingCategory>(nullptr, TEXT("/CycleBuffers/SSC_CycleBuffers.SSC_CycleBuffers_C"));
		UClass* SubCategoryClass = UCycleBuffersExperimentalCategory::StaticClass();
		if (!CategoryClass)
		{
			UE_LOG(LogCycleBuffers, Warning,
				TEXT("Failed to load %s category class - skipping registration."),
				*RequireSufficientInputBeltsConnectedSettingId);
			return;
		}

		USMLSessionSetting* NewSetting = NewObject<USMLSessionSetting>(Registry);
		NewSetting->StrId = RequireSufficientInputBeltsConnectedSettingId;
		NewSetting->DisplayName =
			LOCTEXT("RequireSufficientInputBeltsConnected_DisplayName", "Opt-Out Buildings With Insufficient Input Belts");
		NewSetting->ToolTip = LOCTEXT("RequireSufficientInputBeltsConnected_ToolTip",
			"Only shrink a machine's input buffers once enough belt inputs are connected to cover every solid "
			"ingredient its current recipe requires -- it's the count that matters, not which specific ports. "
			"Newly-placed or partially-wired machines keep their normal buffer size, so hand-feeding stays easy "
			"while a factory line is still being built. Fluid/pipe inputs are never counted, since liquids can't "
			"be hand-fed.");
		NewSetting->IsSettingSessionWide = true;

		UFGUserSetting_CheckBox* CheckBox = NewObject<UFGUserSetting_CheckBox>(NewSetting);
		CheckBox->DefaultCheckBoxValue = false;
		NewSetting->ValueSelector = CheckBox;

		FSettingsWidgetLocationDescriptor Location;
		Location.CategoryClass = CategoryClass;
		Location.SubCategoryClass = SubCategoryClass;
		NewSetting->WidgetsToCreate.Add(Location);

		Registry->RegisterSessionSetting(TEXT("CycleBuffers"), NewSetting);
		bInputBeltHeuristicSettingRegistered = true;

		UE_LOG(LogCycleBuffers, Log, TEXT("Registered %s session setting."), *RequireSufficientInputBeltsConnectedSettingId);
	}
}

void FCycleBuffersModule::StartupModule()
{
	UE_LOG(LogCycleBuffers, Log, TEXT("CycleBuffers loaded."));

	if (!WITH_EDITOR)
	{
		SUBSCRIBE_METHOD_VIRTUAL_AFTER(
			AFGBuildableManufacturer::BeginPlay,
			GetDefault<AFGBuildableManufacturer>(),
			[](AFGBuildableManufacturer* Manufacturer)
			{
				ApplyCycleBuffers(Manufacturer);
			});

		SUBSCRIBE_METHOD_AFTER(
			AFGBuildableManufacturer::SetRecipe,
			[](AFGBuildableManufacturer* Manufacturer, TSubclassOf<UFGRecipe> Recipe)
			{
				ApplyCycleBuffers(Manufacturer);
			});

		/*
		 * Manufacturer fluid pulling asks GetSlotSize using the ingredient class but
		 * may use a pipe access index that differs from the recipe ingredient/storage
		 * index. Override the queried capacity by item class so the correct cycle cap
		 * is returned regardless of physical pipe-port ordering.
		 */
		SUBSCRIBE_METHOD(
			UFGInventoryComponent::GetSlotSize,
			[](auto& Scope,
				const UFGInventoryComponent* Inventory,
				int32 Index,
				TSubclassOf<UFGItemDescriptor> ItemDesc)
			{
				if (const FCachedItemLimit* Limit =
					GetManufacturerFluidInputLimit(Inventory, ItemDesc))
				{
					Scope.Override(Limit->BufferLimit);
				}
			});

		SUBSCRIBE_METHOD_VIRTUAL_AFTER(
			AFGBuildableGeneratorFuel::BeginPlay,
			GetDefault<AFGBuildableGeneratorFuel>(),
			[](AFGBuildableGeneratorFuel* Generator)
			{
				ApplyGeneratorBuffers(Generator);
			});

		/* DispatchLifecycleEvent fires for every installed mod's root module, not just ours -- the ModReference check is required, not incidental. */
		SUBSCRIBE_METHOD_VIRTUAL_AFTER(
			UGameInstanceModule::DispatchLifecycleEvent,
			GetDefault<UGameInstanceModule>(),
			[](UGameInstanceModule* GameInstanceModule, ELifecyclePhase Phase)
			{
				if (Phase == ELifecyclePhase::INITIALIZATION &&
					GameInstanceModule->GetOwnerModReference() == FName(TEXT("CycleBuffers")))
				{
					RegisterInputBeltHeuristicSetting(GameInstanceModule);
				}
			});

		/* Hologram preview never calls SetConnection/ClearConnection on a real connector; these only fire on actual placement/removal. */
		SUBSCRIBE_METHOD_AFTER(
			UFGFactoryConnectionComponent::SetConnection,
			[](UFGFactoryConnectionComponent* Connector, UFGFactoryConnectionComponent* ToComponent)
			{
				ReevaluateManufacturerConnector(Connector);
				ReevaluateManufacturerConnector(ToComponent);
			});

		SUBSCRIBE_METHOD(
			UFGFactoryConnectionComponent::ClearConnection,
			[](auto& Scope, UFGFactoryConnectionComponent* Connector)
			{
				// ClearConnection() clears both ends but only exposes `this` --
				// capture the other side before it's cleared.
				UFGFactoryConnectionComponent* Other =
					IsValid(Connector) ? Connector->GetConnection() : nullptr;

				Scope(Connector);

				ReevaluateManufacturerConnector(Connector);
				ReevaluateManufacturerConnector(Other);
			});

		using FFactoryCollectFuelHook = HookInvoker<
			FFactoryCollectFuelSignature,
			FGeneratorFuelAccessor::FactoryCollectFuelPtr>;

		Invoke(
			[&]()
			{
				FFactoryCollectFuelHook::InstallHook(TEXT("AFGBuildableGeneratorFuel::Factory_CollectFuel"));
				return FFactoryCollectFuelHook::AddHandlerBefore(
					FFactoryCollectFuelHook::Handler(
						[](auto& Scope, AFGBuildableGeneratorFuel* Generator, float dt)
						{
							if (ShouldBlockGeneratorFuelCollection(Generator))
							{
								Scope.Cancel();
							}
						}));
			});

		using FFactoryCollectSupplementalHook = HookInvoker<
			FFactoryCollectSupplementalSignature,
			FGeneratorFuelAccessor::FactoryCollectSupplementalPtr>;

		Invoke(
			[&]()
			{
				FFactoryCollectSupplementalHook::InstallHook(
					TEXT("AFGBuildableGeneratorFuel::Factory_CollectSupplementalResource"));
				return FFactoryCollectSupplementalHook::AddHandlerBefore(
					FFactoryCollectSupplementalHook::Handler(
						[](auto& Scope, AFGBuildableGeneratorFuel* Generator, float dt)
						{
							if (ShouldBlockGeneratorSupplementalCollection(Generator))
							{
								Scope.Cancel();
							}
						}));
			});
	}
}

void FCycleBuffersModule::ShutdownModule()
{
	UWorld* World = CachedWorld.Get();
	if (IsValid(World))
	{
		for (TActorIterator<AFGBuildableGeneratorFuel> It(World); It; ++It)
		{
			AFGBuildableGeneratorFuel* Generator = *It;
			if (!IsValid(Generator))
			{
				continue;
			}

			RemoveGeneratorFuelOverride(Generator);
			RemoveGeneratorWaterOverride(Generator);
		}
	}

	UnsubscribeFromSessionSettings();
	RecipeLimitCache.Empty();
	NativeWaterSlotSizeCache.Empty();
	CachedWorld.Reset();

	UE_LOG(LogCycleBuffers, Log, TEXT("CycleBuffers unloaded."));
}

#undef LOCTEXT_NAMESPACE
IMPLEMENT_MODULE(FCycleBuffersModule, CycleBuffers)
