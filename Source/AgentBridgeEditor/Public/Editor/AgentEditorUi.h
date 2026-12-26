#pragma once

#include "CoreMinimal.h"

/**
 * 编辑器 UI 的**进程内**操作能力（不经过 Windows 输入层）。
 *
 * 为什么要有这一层：
 *  - OS 级注入（SendInput）在装了安全软件的机器上会被拦：光标能移动，但按键/字符到不了应用；
 *    菜单栏、滚轮、拖拽这类需要鼠标捕获的控件也点不动。
 *  - 在引擎进程里直接调 FSlateApplication 的路由函数，等同于"把事件交给 Slate 自己分发"，
 *    既不受 UIPI/注入拦截影响，也不需要 DPI 换算。
 *
 * 全部接口失败都返回 false + 中文原因，不抛异常、不弹窗。
 * 只在编辑器宿主里可用（commandlet 下返回 false）。
 */
namespace AgentEditorUi
{
	/** 一个 Slate 控件在某一帧的可见快照。坐标是**屏幕绝对物理像素**。 */
	struct FWidgetNodeInfo
	{
		/** 从窗口根控件下来的下标路径，如 "0/3/1"：同一快照里唯一的定位键 */
		FString Path;
		FString Type;
		/** 控件自带的文字（STextBlock / SEditableText 才有），没有就是空 */
		FString Text;
		bool bVisible = true;
		int32 Depth = 0;
		FVector2D AbsPos = FVector2D::ZeroVector;
		FVector2D Size = FVector2D::ZeroVector;
	};

	/** GEditor 当前的编辑器世界（没有则 nullptr） */
	bool IsEditorAvailable(FString& OutError);

	/**
	 * 执行一条控制台命令（等同在编辑器 Cmd 栏里敲）。
	 * OutOutput 捕获该命令自己写出来的文本（GEngine->Exec 的 Out 参数），不含全局日志。
	 */
	bool ExecConsole(const FString& Command, FString& OutOutput, FString& OutError);

	/**
	 * 打开一个标签页。
	 * 先试 LevelEditor 的 TabManager（关卡编辑器里的面板都在那里），再回落全局 TabManager。
	 * TabName 是注册名，例如 MyProjectPanel / WorldSettings / Details。
	 */
	bool OpenTab(const FString& TabName, FString& OutError);

	/**
	 * 合成鼠标事件。
	 * Pos 用**桌面物理像素**（与截图同一套坐标）；内部按该点定位窗口后交给 Slate 路由。
	 */
	bool MouseClick(const FVector2D& Pos, const FString& Button, bool bDown, FString& OutError);

	/** 合成滚轮事件（Delta 正数=向上滚）。 */
	bool MouseWheel(const FVector2D& Pos, float Delta, FString& OutError);

	/** 合成按键（按下+抬起）。KeyName 用 FKey 名：Enter / Tab / Escape / A / PageDown … */
	bool PressKey(const FString& KeyName, FString& OutError);

	/** 合成文字输入（逐字符 KeyChar 事件，走当前键盘焦点）。支持 \n 作为回车。 */
	bool TypeText(const FString& Text, FString& OutError);

	/** 把键盘焦点直接设到屏幕某点下的控件（等价于"点一下但不触发点击"）。 */
	bool FocusAt(const FVector2D& Pos, FString& OutError);

	/** 当前 Slate 认为的光标位置（用来校准坐标，第一次接上去先跑一次） */
	FVector2D GetSlateCursorPos();

	/**
	 * 把窗口渲染到离屏 RT 再读回来存 PNG。
	 *
	 * 和 PIL / PrintWindow 这类 OS 截图的区别：**不依赖桌面可见**。锁屏、屏幕休眠、
	 * 远程桌面断开时，整屏抓取只会拿到黑帧（swapchain 没present），而这条路径是让
	 * Slate 自己把窗口重绘到一张离屏纹理上再读像素，所以照样能出图。
	 *
	 * FilePath 允许相对项目目录；Crop 用窗口客户区像素，FIntRect() = 整窗。
	 * TitleContains 非空时按标题子串找窗口，为空则用当前激活窗口。
	 */
	bool TakeScreenshot(const FString& FilePath, const FString& TitleContains, const FIntRect& Crop,
	                    FString& OutSavedPath, FIntPoint& OutSize, FString& OutError,
	                    bool bIncludeOverlay = false);

	/**
	 * 遍历某个窗口（默认激活窗口）的 Slate 控件树。
	 *
	 * 为什么需要：`slate_input` 能点、`slate_screenshot` 能截，但两者都要先知道"控件在哪、多大"。
	 * 没有这一层时坐标只能靠估 —— 10px 的展开箭头、被挤窄的列头都会点偏。
	 *
	 * Filter 非空时只返回 **文字或类型名包含它** 的节点（大小写不敏感），路径仍保留可定位。
	 * MaxNodes 是硬上限（默认 1500），超了会置 OutTruncated。
	 * MaxDepth 默认给深（24）：UE 编辑器从窗口根到叶子普遍 30~40 层，给浅了等于只看外壳。
	 */
	bool DumpWidgets(const FString& TitleContains, int32 MaxDepth, int32 MaxNodes, const FString& Filter,
	                 TArray<FWidgetNodeInfo>& OutNodes, bool& bOutTruncated, FString& OutError);

	/** 命中测试：返回 (x,y) 处的控件链，**最上层的在最前面**（相当于 Slate 自己会点到的那个） */
	bool HitTestWidgets(const FString& TitleContains, const FVector2D& ScreenPos,
	                    TArray<FWidgetNodeInfo>& OutNodes, FString& OutError);

	/**
	 * 按"文字包含"找控件，返回它在**窗口客户区**里的矩形（可直接当 TakeScreenshot 的 Crop）。
	 * 找不到返回 false；同时回传命中的类型与文字，便于确认找对了没有。
	 */
	bool FindWidgetRect(const FString& TitleContains, const FString& TextContains, FIntRect& OutWindowLocalRect,
	                    FString& OutWidgetType, FString& OutWidgetText, FString& OutError);

	/**
	 * 把窗口铺到主屏工作区（留 8px 边距）。
	 *
	 * 截图前先做这一步，能让"内容一屏放得下"，避免靠滚轮把面板拼起来 ——
	 * 尺寸换算在 Slate 单位里做（乘 ApplicationScale），不需要外部再算 DPI。
	 */
	bool FitWindowToWorkArea(const FString& TitleContains, bool bBringToFront, FString& OutError);

	/** 只把窗口提到最前（不改尺寸）。截浮动资产编辑器时用，避免 FitWindow 把用户摆好的布局冲掉 */
	bool BringWindowToFront(const FString& TitleContains, FString& OutError);
}
