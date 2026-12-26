#pragma once

#include "CoreMinimal.h"
#include "Dom/JsonObject.h"

/**
 * Runtime 模块的 overlay：画在游戏视口之内的 HUD 反馈。
 *
 * 实现是一个挂在 UGameViewportClient 上的 Slate leaf widget（AddViewportWidgetContent，
 * HitTestInvisible），因此：
 *  - 编辑器内嵌 PIE：只盖 PIE 视口，不盖编辑器 shell；
 *  - PIE 独立窗口（New Editor Window）：跟着那个窗口的视口走；
 *  - 独立运行 / 打包游戏：游戏窗口的视口内。
 * 只用普通 Slate 绘制，不涉及桌面级透明技巧，也适用于独占全屏。
 *
 * 与编辑器模块的全桌面 overlay（AgentDesktopOverlay，原生 Win32 分层窗口，负责 slate_input
 * 的编辑器 UI 操作反馈）各管一边；overlay_state / overlay_configure 通过下方钩子把两者合并。
 */
namespace AgentOverlay
{
	/** 注册 overlay_state / overlay_configure 工具（Runtime 模块启动时调用）。 */
	AGENTBRIDGERUNTIME_API void RegisterTools(FName Owner);

	/** 挂核心 ticker（动画、无输入超时隐藏、视口销毁后的收尾）。 */
	AGENTBRIDGERUNTIME_API void RegisterTicker();
	AGENTBRIDGERUNTIME_API void Shutdown();

	/** 游戏内输入反馈：由 game_input 等运行时工具调用，HUD 画在 game viewport 之内。 */
	AGENTBRIDGERUNTIME_API void NotifyGameAction(const FString& Action, const FString& KeyName = FString(), double DurationMs = 0.0);
	AGENTBRIDGERUNTIME_API void NotifyGameKeyUp(const FString& KeyName);

	/** PIE 停止 / 游戏结束：立刻隐藏并摘掉视口 widget。 */
	AGENTBRIDGERUNTIME_API void NotifyGameStopped();

	/** overlay_state 的 viewport 段（字段与桌面 overlay 的 StateJson 同形）。 */
	AGENTBRIDGERUNTIME_API TSharedPtr<FJsonObject> ViewportStateJson();

	AGENTBRIDGERUNTIME_API bool IsEnabled();
	AGENTBRIDGERUNTIME_API void SetEnabled(bool bEnabled);
	AGENTBRIDGERUNTIME_API void SetInactivitySeconds(double Seconds);

	/**
	 * 把当前视口 HUD 软件合成进离屏截图（game_screenshot 的 include_overlay）。
	 * ViewportSize 是视口 widget 的本地尺寸（Slate 单位），Crop 是相对视口左上角的裁剪区。
	 */
	AGENTBRIDGERUNTIME_API void CompositeViewportHudIntoPixels(TArray<FColor>& Pixels, FIntPoint Size, const FVector2D& ViewportSize, const FIntRect& Crop);

	// ── 编辑器模块挂进来的「桌面全屏 overlay」钩子：让 overlay_state 同时报告两者、overlay_configure 同时作用于两者 ──
	using FEditorOverlayStateFn = TFunction<TSharedPtr<FJsonObject>()>;
	using FEditorOverlayConfigureFn = TFunction<void(bool bSetEnabled, bool bEnabled, bool bSetInactivity, double InactivitySeconds)>;

	AGENTBRIDGERUNTIME_API void SetEditorOverlayHooks(FName Owner, FEditorOverlayStateFn StateFn, FEditorOverlayConfigureFn ConfigureFn);
	AGENTBRIDGERUNTIME_API void ClearEditorOverlayHooks(FName Owner);
}
