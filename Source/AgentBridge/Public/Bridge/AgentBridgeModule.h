#pragma once

#include "CoreMinimal.h"
#include "Modules/ModuleInterface.h"

class FAgentHttpServer;

/**
 * Agent Bridge 模块：只负责端点的生命周期。
 *
 * 刻意保持极薄——所有工具语义在 AgentTools 里，模块本身不做任何业务判断，
 * 这样无头 commandlet 直接调用 AgentTools 时不会受到编辑器生命周期的干扰。
 */
class FAgentBridgeModule : public IModuleInterface
{
public:
	virtual void StartupModule() override;
	virtual void ShutdownModule() override;

private:
	TSharedPtr<FAgentHttpServer> HttpServer;
};
