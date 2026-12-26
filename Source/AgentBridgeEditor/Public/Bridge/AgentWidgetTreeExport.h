#pragma once

#include "CoreMinimal.h"

class FJsonObject;

/**
 * WBP(WidgetBlueprint)布局导出。
 *
 * 目的：让 agent 能在**不打开编辑器**的前提下，把 WBP 的控件树与 C++ 侧对齐。
 * 强调"对齐"而不是"罗列"，所以除了控件类名/层级之外，还会额外给出：
 *   - 原生父类上声明了 meta=(BindWidget) 的属性，以及它实际绑到了哪个控件（对不上时进 warnings）；
 *   - 槽位(Slot)的布局数据（锚点/偏移/对齐/内边距/行列），这是纯代码看不到的那一半；
 *   - 文本/字体/画刷/颜色，用于判断"这个文本控件的文案是从哪来的"。
 *
 * 为什么用反射而不是逐个 Cast：
 * 控件类的属性集合随引擎版本变动，硬编码成员访问会把"引擎升级"变成"工具编译失败"。
 * 这里只依赖两类稳定接口：控件树遍历(UPanelWidget::GetChildAt)与属性反射(FProperty)。
 *
 * 与 Rider 的 RiderAgentBridgeLibrary 的关系：思路参考（WidgetTree 遍历 + JSON 输出），
 * 但刻意不依赖任何 IDE 通道，也不复用它的实现 —— 那些接口绑在 Rider 的 Python 传输上，
 * 不跨平台，且没有 BindWidget 反查与槽位布局。
 */
namespace AgentWidgetTree
{
	struct FExportOptions
	{
		/** 树的最大深度，超过即截断（防止异常资产导致爆栈/超大输出）。 */
		int32 MaxDepth = 64;

		/** 是否附加 BindWidget 反查与"孤儿绑定"警告。 */
		bool bIncludeBindings = true;

		/** 是否导出色值/字体/画刷等外观数据。关掉可以得到明显更小的输出。 */
		bool bIncludeStyle = true;

		/** 是否导出槽位布局（锚点/偏移/对齐/内边距）。几乎总需要。 */
		bool bIncludeSlot = true;

		/** 目录模式下最多导出多少个 WBP。 */
		int32 Limit = 50;

		/** 是否在结果里附带可读的缩进大纲（agent 首选的阅读形式）。 */
		bool bIncludeOutline = true;
	};

	/** 导出单个 WBP。ObjectPath 可以是 /Game/A/B.B 或 /Game/A/B。 */
	bool ExportWidgetBlueprint(const FString& ObjectPath, const FExportOptions& Options,
	                           TSharedPtr<FJsonObject>& OutData, FString& OutError);

	/** 导出一个目录下所有 WBP（按 Limit 截断）。 */
	bool ExportWidgetBlueprintsUnder(const FString& FolderPath, const FExportOptions& Options,
	                                 TSharedPtr<FJsonObject>& OutData, FString& OutError);
}
