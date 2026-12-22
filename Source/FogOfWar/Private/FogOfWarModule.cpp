// Copyright Epic Games, Inc. All Rights Reserved.
// Winyunq commercial integration: see COMMERCIAL_FEATURE_LICENSE.md.

#include "FogOfWarModule.h"
#include "Processors/MassBattleHostMonoProcessor.h"
#include "Subsystems/MassBattleFogRenderSubsystem.h"
#include "MassBattleFogVisionSourceFragment.h"
#include "MassAPISubsystem.h"
#include "Fragments/Team.h"
#include "Fragments/Attack.h"

#include "MassBattleFogAgentRenderProcessor.h"
#include "MassEntitySettings.h"
#include "MassProcessingPhaseManager.h"
#include "Processors/MassBattleAgentRenderProcessor.h"
#include "Engine/Engine.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/CoreDelegates.h"
#include "Misc/Paths.h"
#include "ShaderCore.h"
#include "UObject/UnrealType.h"

#define LOCTEXT_NAMESPACE "FFogOfWarModule"
DEFINE_LOG_CATEGORY(LogFogOfWar);

namespace UE::FogOfWar::Private
{
	constexpr const TCHAR* AutoRegisterPropertyName = TEXT("bAutoRegisterWithProcessingPhases");
	constexpr const TCHAR* OriginalRenderSection = TEXT("/Script/MassBattle.MassBattleAgentRenderProcessor");
	constexpr const TCHAR* FogRenderSection = TEXT("/Script/FogOfWar.MassBattleFogAgentRenderProcessor");

	bool ReadDesiredRegistrationValue(
		const FConfigFile& PluginMassConfig,
		const TCHAR* ConfigSection)
	{
		bool bAutoRegister = false;
		if (!PluginMassConfig.GetBool(ConfigSection, AutoRegisterPropertyName, bAutoRegister))
		{
			UE_LOG(
				LogFogOfWar,
				Error,
				TEXT("FogOfWar DefaultMass.ini is missing required setting %s.%s."),
				ConfigSection,
				AutoRegisterPropertyName);
		}
		return bAutoRegister;
	}

	void ApplyProcessorCDORegistrationValue(
		const TCHAR* ConfigSection,
		UClass* ProcessorClass,
		const bool bAutoRegister)
	{
		UObject* ProcessorCDO = ProcessorClass ? ProcessorClass->GetDefaultObject() : nullptr;
		FBoolProperty* AutoRegisterProperty = ProcessorClass
			? FindFProperty<FBoolProperty>(ProcessorClass, AutoRegisterPropertyName)
			: nullptr;
		if (!ProcessorCDO || !AutoRegisterProperty)
		{
			UE_LOG(LogFogOfWar, Error, TEXT("FogOfWar could not apply processor registration config for %s."), ConfigSection);
			return;
		}

		AutoRegisterProperty->SetPropertyValue_InContainer(ProcessorCDO, bAutoRegister);
	}

	bool IsProcessorClassInPhaseList(
		const TConstArrayView<FMassProcessingPhaseConfig> PhaseConfigs,
		const UClass* ProcessorClass)
	{
		for (const FMassProcessingPhaseConfig& PhaseConfig : PhaseConfigs)
		{
			for (const UMassProcessor* ProcessorCDO : PhaseConfig.ProcessorCDOs)
			{
				if (ProcessorCDO && ProcessorCDO->GetClass() == ProcessorClass)
				{
					return true;
				}
			}
		}
		return false;
	}
}

void FFogOfWarModule::StartupModule()
{
	UMassBattleHostMonoProcessor::MakeFxVisibility = [](UWorld* World) -> UMassBattleHostMonoProcessor::FFxVisibility
	{
		const auto* Fog = World->GetSubsystem<UMassBattleFogRenderSubsystem>();
		if (!Fog || !Fog->IsConfiguredActive()) return {};
		return [Fog](UMassAPISubsystem& MA, FMassEntityHandle Parent, const FVector& Location)
		{
			if (!Fog->IsInsideRenderWindow(Location)) return false;
			const FTeam* Team = MA.GetFragmentPtr<FTeam>(Parent);
			if (!Team || Fog->GetUnitVisibilityState(Team->index, Location, false) >= 2u) return true;
			const auto* Policy = MA.GetConstSharedFragmentPtr<FMassBattleFogVisionSourceFragment>(Parent);
			if (Policy && Policy->VisibilityPolicy == EMassBattleFogVisibilityPolicy::AlwaysFogVisible) return true;
			if (Fog->IsAttackRevealActive(Parent)) return true;
			if (!MA.HasFlag(Parent, static_cast<EEntityFlags>(EBattleFlags::Attacking))) return false;
			const FAttacking* Attack = MA.GetFragmentPtr<FAttacking>(Parent);
			return Attack && (Attack->State == EAttackState::PreCast_FirstExec
				|| Attack->State == EAttackState::PreCast || Attack->State == EAttackState::PostCast);
		};
	};

	const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("FogOfWar"));
	if (Plugin.IsValid() && !AllShaderSourceDirectoryMappings().Contains(TEXT("/Plugin/FogOfWar")))
	{
		AddShaderSourceDirectoryMapping(
			TEXT("/Plugin/FogOfWar"),
			FPaths::Combine(Plugin->GetBaseDir(), TEXT("Shaders")));
	}

	// FogOfWar loads in PostConfigInit. Put its phase registration settings into the live
	// Mass config cache now, before UMassEntitySettings constructs processor
	// CDOs. This is deterministic even when MassBattle's plugin config was
	// mounted after FogOfWar's config and would otherwise win the scalar merge.
	InjectProcessorRegistrationConfig();

	// The delegate is intentionally retained as a post-build audit. UE 5.8
	// broadcasts this delegate in reverse registration order, so mutating only
	// here is too late when UMassEntitySettings registered after this module.
	if (GEngine)
	{
		AuditProcessorPipeline();
	}
	else
	{
		PostEngineInitHandle = FCoreDelegates::GetOnPostEngineInit().AddRaw(
			this,
			&FFogOfWarModule::AuditProcessorPipeline);
	}
}

void FFogOfWarModule::ShutdownModule()
{
	UMassBattleHostMonoProcessor::MakeFxVisibility = nullptr;
	if (PostEngineInitHandle.IsValid())
	{
		FCoreDelegates::GetOnPostEngineInit().Remove(PostEngineInitHandle);
		PostEngineInitHandle.Reset();
	}
}

void FFogOfWarModule::InjectProcessorRegistrationConfig()
{
	const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("FogOfWar"));
	if (!Plugin.IsValid())
	{
		UE_LOG(LogFogOfWar, Error, TEXT("FogOfWar plugin descriptor was unavailable while applying Mass processor config."));
		return;
	}

	FConfigFile PluginMassConfig;
	PluginMassConfig.Read(FPaths::Combine(Plugin->GetBaseDir(), TEXT("Config/DefaultMass.ini")));

	const bool bOriginalRender = UE::FogOfWar::Private::ReadDesiredRegistrationValue(
		PluginMassConfig, UE::FogOfWar::Private::OriginalRenderSection);
	const bool bFogRender = UE::FogOfWar::Private::ReadDesiredRegistrationValue(
		PluginMassConfig, UE::FogOfWar::Private::FogRenderSection);

	FString MassIniFilename;
	if (!FConfigCacheIni::LoadGlobalIniFile(MassIniFilename, TEXT("Mass")) || !GConfig)
	{
		UE_LOG(LogFogOfWar, Error, TEXT("FogOfWar could not load the global Mass config cache."));
		return;
	}

	GConfig->SetBool(
		UE::FogOfWar::Private::OriginalRenderSection,
		UE::FogOfWar::Private::AutoRegisterPropertyName,
		bOriginalRender,
		MassIniFilename);
	GConfig->SetBool(
		UE::FogOfWar::Private::FogRenderSection,
		UE::FogOfWar::Private::AutoRegisterPropertyName,
		bFogRender,
		MassIniFilename);

	UE_LOG(
		LogFogOfWar,
		Log,
		TEXT("Injected Mass phase registration before CDO construction: OriginalRender=%s FogRender=%s."),
		bOriginalRender ? TEXT("True") : TEXT("False"),
		bFogRender ? TEXT("True") : TEXT("False"));
}

void FFogOfWarModule::AuditProcessorPipeline()
{
	const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("FogOfWar"));
	if (!Plugin.IsValid())
	{
		UE_LOG(LogFogOfWar, Error, TEXT("FogOfWar plugin descriptor was unavailable while auditing the Mass processor pipeline."));
		return;
	}

	FConfigFile PluginMassConfig;
	PluginMassConfig.Read(FPaths::Combine(Plugin->GetBaseDir(), TEXT("Config/DefaultMass.ini")));
	const bool bOriginalRender = UE::FogOfWar::Private::ReadDesiredRegistrationValue(
		PluginMassConfig, UE::FogOfWar::Private::OriginalRenderSection);
	const bool bFogRender = UE::FogOfWar::Private::ReadDesiredRegistrationValue(
		PluginMassConfig, UE::FogOfWar::Private::FogRenderSection);

	// Also covers CDOs that another module happened to instantiate before the
	// early cache injection. If the phase list is already frozen, the audit
	// below reports unexpected phase registration. Manual processor ownership
	// is audited by the project processor bridge.
	UE::FogOfWar::Private::ApplyProcessorCDORegistrationValue(
		UE::FogOfWar::Private::OriginalRenderSection,
		UMassBattleAgentRenderProcessor::StaticClass(),
		bOriginalRender);
	UE::FogOfWar::Private::ApplyProcessorCDORegistrationValue(
		UE::FogOfWar::Private::FogRenderSection,
		UMassBattleFogAgentRenderProcessor::StaticClass(),
		bFogRender);

	UMassEntitySettings* MassSettings = GetMutableDefault<UMassEntitySettings>();
	if (!MassSettings)
	{
		UE_LOG(LogFogOfWar, Error, TEXT("FogOfWar could not audit UMassEntitySettings."));
		return;
	}

	const TConstArrayView<FMassProcessingPhaseConfig> PhaseConfigs = MassSettings->GetProcessingPhasesConfig();
	const bool bHasOriginalRender = UE::FogOfWar::Private::IsProcessorClassInPhaseList(
		PhaseConfigs, UMassBattleAgentRenderProcessor::StaticClass());
	const bool bHasFogRender = UE::FogOfWar::Private::IsProcessorClassInPhaseList(
		PhaseConfigs, UMassBattleFogAgentRenderProcessor::StaticClass());

	// The project processor bridge selects the manual render processor.
	const bool bPhaseRegistrationValid = !bOriginalRender && !bFogRender && !bHasOriginalRender && !bHasFogRender;

	if (bPhaseRegistrationValid)
	{
		UE_LOG(LogFogOfWar, Log, TEXT("Mass phase registration audit passed: neither original nor Fog render processor is auto-registered."));
	}
	else
	{
		UE_LOG(
			LogFogOfWar,
			Error,
			TEXT("Mass phase registration is invalid (OriginalRender=%s FogRender=%s). Both render processors must remain absent from automatic phases."),
			bHasOriginalRender ? TEXT("Present") : TEXT("Absent"),
			bHasFogRender ? TEXT("Present") : TEXT("Absent"));
	}
}

#undef LOCTEXT_NAMESPACE
	
IMPLEMENT_MODULE(FFogOfWarModule, FogOfWar)
