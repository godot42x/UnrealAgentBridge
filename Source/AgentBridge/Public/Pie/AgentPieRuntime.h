#pragma once

#include "CoreMinimal.h"
#include "Dom/JsonObject.h"

/**
 * live 编辑器 / PIE 运行期工具。
 *
 * 这些工具只在 GUI 编辑器的 live 宿主里可用（commandlet 下明确报错）：
 *  - 地图：打开关卡（有未保存改动或 PIE 运行中时拒绝，避免丢用户工作）
 *  - PIE：启动 / 停止 / 状态查询
 *  - 运行时：按类/名字/标签/范围查找 Actor、反射读取 UPROPERTY、调用返回 JSON 的 UFUNCTION
 *  - 输入：通过 APlayerController::InputKey / AddYawInput / AddPitchInput 走真实输入栈
 *  - 截图：复用 AgentEditorUi 的离屏窗口截图
 */
namespace AgentPie
{
	bool EditorOpenMap(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError);
	bool PieStart(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError);
	bool PieStop(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError);
	bool PieState(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError);
	bool PieActors(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError);
	bool PieObject(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError);
	bool PieComponents(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError);
	bool PieExec(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError);
	bool PieTrace(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError);
	bool PieInput(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError);
	bool PieInputBindings(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError);
	bool PieScreenshot(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError);
	bool PieReflect(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError);
	bool PieObjectJson(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError);
	bool PieSubsystemJson(const TSharedPtr<FJsonObject>& Args, TSharedPtr<FJsonObject>& OutData, FString& OutError);
}
