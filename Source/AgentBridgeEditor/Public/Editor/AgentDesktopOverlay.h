#pragma once

#include "CoreMinimal.h"
#include "Dom/JsonObject.h"

/**
 * 编辑器模块的全桌面 overlay（原生 Win32 分层窗口）。
 *
 * 负责编辑器 UI 操作（slate_input 等）的全屏反馈：覆盖整个虚拟桌面、置顶、逐像素透明、
 * 点击穿透、不抢焦点。游戏视口内的 HUD 是另一个东西：AgentBridgeRuntime 的
 * Overlay/AgentOverlay（Slate widget 挂在 UGameViewportClient 上）。
 *
 * overlay_state / overlay_configure 工具在 Runtime 模块里；编辑器模块通过
 * AgentOverlay::SetEditorOverlayHooks 把本模块的状态与配置接进去，所以编辑器宿主里
 * 这两个工具会同时报告/作用于桌面 overlay 与视口 HUD。
 *
 * 实现要点（不要再换回 Slate SWindow + PerPixel）：引擎里 Slate 的逐像素透明路径是死代码
 * （SlateApplication.cpp 硬编码 bEnablePerPixelTransparency = false），而且 SWindow 会给
 * 无 OS 边框的 Normal 窗口铺一张不透明的默认背景图 —— 实机表现就是整屏盖住桌面。
 */
namespace AgentDesktopOverlay
{
	/** 唤醒/显示（不带具体输入事件时用）。 */
	void Wake(const FString& Label = FString());

	/** 编辑器 Slate 输入的反馈通知。 */
	void NotifyPointer(const FVector2D& ScreenPos);
	void NotifyMouseButton(const FVector2D& ScreenPos, const FString& Button, bool bDown);
	void NotifyWheel(const FVector2D& ScreenPos, float Delta);
	void NotifyKeyDown(const FString& KeyName, double HoldDurationMs = 0.0);
	void NotifyKeyUp(const FString& KeyName);
	void NotifyText(const FString& Text);

	/** 立即隐藏（无输入超时也会调它）。 */
	void Hide();

	/** 启停开关与超时配置。 */
	void SetEnabled(bool bEnabled);
	bool IsEnabled();
	void SetInactivitySeconds(double Seconds);

	/** overlay_state 的 desktop 段。 */
	TSharedPtr<FJsonObject> StateJson();

	/** 把当前可见的 HUD 软件合成进离屏截图像素（slate_screenshot 的 include_overlay）。 */
	void CompositeIntoPixels(TArray<FColor>& Pixels, FIntPoint Size, const FIntRect& ScreenRect);

	/** 模块卸载时销毁窗口与 GDI 资源。 */
	void Shutdown();

	/** 由 AgentBridgeEditor 模块的 ticker 调用。 */
	bool Tick(float DeltaSeconds);

	/** 注册 ticker（模块启动时调一次）。 */
	void RegisterTicker();
}
