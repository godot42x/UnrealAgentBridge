#pragma once

#include "CoreMinimal.h"

/**
 * AgentBridgeEditor 的工具注册入口（实现：Private/Bridge/AgentEditorTools.cpp）。
 *
 * 编辑器宿主里由 FAgentBridgeEditorModule 在 StartupModule 调用 RegisterEditorTools，
 * 卸载时调用 UnregisterEditorTools；工具本体注册进 AgentBridgeRuntime 的
 * AgentTools 注册表，与 Runtime 的工具共用同一个 HTTP 端点与信封。
 */
namespace AgentTools
{
	void RegisterEditorTools(FName Owner);
	void UnregisterEditorTools(FName Owner);
}
