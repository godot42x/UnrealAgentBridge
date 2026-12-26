#pragma once

#include "CoreMinimal.h"
#include "Modules/ModuleInterface.h"

/**
 * Agent Bridge Editor 模块（Type: Editor）。
 *
 * 只在编辑器二进制里加载。启动时确保 AgentBridgeRuntime 模块已加载（HTTP 端点、
 * 工具注册表、游戏世界工具与视口 HUD 都在那边），再把自己的编辑器工具注册进
 * 同一个注册表：资产 / 控件 / Slate / Python 逃生舱 / 编辑器会话（PIE 启停、
 * 打开地图、关闭编辑器）与全桌面 overlay。
 */
class FAgentBridgeEditorModule : public IModuleInterface
{
public:
	virtual void StartupModule() override;
	virtual void ShutdownModule() override;

	static FAgentBridgeEditorModule& Get();
};
