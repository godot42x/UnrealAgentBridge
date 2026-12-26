#include "Bridge/AgentBridgeEditorModule.h"

#include "Bridge/AgentEditorTools.h"
#include "Bridge/AgentToolRegistry.h"
#include "Editor/AgentDesktopOverlay.h"
#include "Modules/ModuleManager.h"

IMPLEMENT_MODULE(FAgentBridgeEditorModule, AgentBridgeEditor)

FAgentBridgeEditorModule& FAgentBridgeEditorModule::Get()
{
	return FModuleManager::LoadModuleChecked<FAgentBridgeEditorModule>(TEXT("AgentBridgeEditor"));
}

void FAgentBridgeEditorModule::StartupModule()
{
	// 工具与信封在 Runtime 模块里；编辑器模块依赖它，必须先确保它已经启动
	FModuleManager::Get().LoadModuleChecked(TEXT("AgentBridgeRuntime"));

	const FName Owner(TEXT("AgentBridgeEditor"));
	AgentTools::RegisterEditorTools(Owner);
	AgentDesktopOverlay::RegisterTicker();
}

void FAgentBridgeEditorModule::ShutdownModule()
{
	AgentDesktopOverlay::Shutdown();
	AgentTools::UnregisterEditorTools(FName(TEXT("AgentBridgeEditor")));
}
