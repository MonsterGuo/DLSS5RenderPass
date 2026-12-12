//  Copyright MonsterGuoGuo. All Rights Reserved.2026

#include "DLSS5RenderPassModule.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"
#include "ShaderCore.h"

#define LOCTEXT_NAMESPACE "FDLSS5RenderPassModule"

void FDLSS5RenderPassModule::StartupModule()
{
	const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("DLSS5RenderPass"));
	check(Plugin);
	AddShaderSourceDirectoryMapping(TEXT("/DLSS5RenderPass"), FPaths::Combine(Plugin->GetBaseDir(), TEXT("Shaders")));
}

void FDLSS5RenderPassModule::ShutdownModule()
{
	// This function may be called during shutdown to clean up your module.  For modules that support dynamic reloading,
	// we call this function before unloading the module.
}

#undef LOCTEXT_NAMESPACE

IMPLEMENT_MODULE(FDLSS5RenderPassModule, DLSS5RenderPass)
