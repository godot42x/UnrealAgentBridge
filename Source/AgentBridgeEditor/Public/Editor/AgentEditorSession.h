#pragma once

#include "CoreMinimal.h"
#include "Dom/JsonObject.h"

/**
 * 编辑器会话工具（需要 GEditor / UnrealEd，只在 AgentBridgeEditor 模块里）：
 *   editor_open_map  打开编辑地图（有未保存改动或 PIE 运行中时拒绝）
 *   pie_start / pie_stop / pie_state  原地 PIE 会话的启动/停止/状态
 * 注意：pie_state 的「世界/玩家」字段直接复用 runtime 的 AgentGame::GameState（同一套解析）；
 * 输入的 PIE/game 世界操作与 HUD 反馈在 AgentBridgeRuntime 的 game_* 工具里。
 */
namespace AgentEditorSession
{
	bool EditorOpenMap(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError);
	bool PieStart(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError);
	bool PieStop(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError);
	bool PieState(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError);
}
