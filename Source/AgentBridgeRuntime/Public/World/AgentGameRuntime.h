#pragma once

#include "CoreMinimal.h"
#include "Dom/JsonObject.h"

/**
 * Runtime 模块的「游戏世界」工具（原名 pie_*，现统一为 game_*）：
 *  - game_state：当前游戏世界/玩家/GameMode 状态（编辑器里 pie_state 复用同一实现填世界字段）
 *  - game_actors / game_object / game_components / game_trace / game_reflect / game_object_json /
 *    game_subsystem_json / game_exec：按类/名字/标签/范围查 Actor、反射读 UPROPERTY、调 UFUNCTION
 *  - game_input / game_input_bindings：通过 APlayerController 走真实输入栈（PIE 与独立游戏通用）
 *  - game_screenshot：Slate 离屏渲染当前游戏视口（可选 include_overlay 合成视口 HUD）
 *
 * 世界解析：优先 PIE 世界，其次独立运行的游戏世界（-game / 打包游戏）；不依赖 UnrealEd/GEditor。
 * 编辑器专属的 PIE 会话控制（pie_start / pie_stop / pie_state / editor_open_map）在
 * AgentBridgeEditor 模块的 AgentEditorSession 里。
 */
namespace AgentGame
{
	/** 注册全部 game_* 工具（Runtime 模块启动时调用）。 */
	AGENTBRIDGERUNTIME_API void RegisterTools(FName Owner);

	AGENTBRIDGERUNTIME_API bool GameState(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError);
	AGENTBRIDGERUNTIME_API bool GameActors(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError);
	AGENTBRIDGERUNTIME_API bool GameObject(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError);
	AGENTBRIDGERUNTIME_API bool GameComponents(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError);
	AGENTBRIDGERUNTIME_API bool GameExec(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError);
	AGENTBRIDGERUNTIME_API bool GameTrace(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError);
	AGENTBRIDGERUNTIME_API bool GameInput(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError);
	AGENTBRIDGERUNTIME_API bool GameInputBindings(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError);
	AGENTBRIDGERUNTIME_API bool GameScreenshot(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError);
	AGENTBRIDGERUNTIME_API bool GameReflect(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError);
	AGENTBRIDGERUNTIME_API bool GameObjectJson(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError);
	AGENTBRIDGERUNTIME_API bool GameSubsystemJson(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError);
}
