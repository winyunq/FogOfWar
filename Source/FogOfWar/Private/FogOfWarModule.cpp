// Copyright Epic Games, Inc. All Rights Reserved.
// Winyunq commercial integration: see COMMERCIAL_FEATURE_LICENSE.md.

#include "FogOfWarModule.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/Paths.h"
#include "ShaderCore.h"

DEFINE_LOG_CATEGORY(LogFogOfWar);

void FFogOfWarModule::StartupModule()
{
	const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("FogOfWar"));
	// 热重载沿用已登记的着色器路径。
	if (!AllShaderSourceDirectoryMappings().Contains(TEXT("/Plugin/FogOfWar")))
	{
		AddShaderSourceDirectoryMapping(
			TEXT("/Plugin/FogOfWar"),
			FPaths::Combine(Plugin->GetBaseDir(), TEXT("Shaders")));
	}
}

IMPLEMENT_MODULE(FFogOfWarModule, FogOfWar)
