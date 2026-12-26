#pragma once

#include "CoreMinimal.h"
#include "Modules/ModuleInterface.h"

class FAgentHttpServer;

/**
 * Agent Bridge Runtime 模块（Type: Runtime）。
 *
 * 编辑器和游戏进程都会加载它：负责 HTTP 端点生命周期、工具注册表的核心工具
 * （ping / batch / log_tail）、游戏世界工具注册（game_*）与视口内 overlay。
 * 编辑器专属能力在 AgentBridgeEditor 模块里，由它往同一个注册表注册。
 *
 * 端点在编辑器宿主默认开、独立运行的游戏默认关；开关策略由项目决定：
 *   - 命令行 -AgentBridge / -NoAgentBridge（任一宿主强制开 / 强制关）
 *   - 配置 [AgentBridge] EditorServer=true|false（默认 true）
 *   - 配置 [AgentBridge] RuntimeServer=true|false（游戏宿主，默认 false）
 */
class AGENTBRIDGERUNTIME_API FAgentBridgeRuntimeModule : public IModuleInterface
{
public:
	virtual void StartupModule() override;
	virtual void ShutdownModule() override;

	static FAgentBridgeRuntimeModule& Get();

private:
	TSharedPtr<FAgentHttpServer> HttpServer;
};
