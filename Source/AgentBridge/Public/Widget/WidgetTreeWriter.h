#pragma once

#include "CoreMinimal.h"
#include "Templates/SubclassOf.h"

class FJsonObject;
class UWidget;
class UWidgetBlueprint;
class UWidgetTree;

/**
 * WidgetBlueprint 的结构写入器。
 *
 * 与 AgentWidgetTreeExport（读侧）对称：读侧把树摊平成 JSON，这里把 JSON 落成树。
 * 保持对称的价值在于 round-trip —— agent 可以先导出看现状、改 JSON、再整树回灌，
 * 不必凭空构造。
 *
 * 三个刻意的设计约束：
 *  1. 所有写入都可重复执行（幂等）：按控件名匹配，存在的更新、缺的新建，
 *     所以 agent 失败重试不会产生重复控件。
 *  2. dryRun 走独立的 DiffTree，绝不碰资产内存 —— 与 import_asset 的语义一致。
 *  3. 错误信息必须指出"下一步做什么"，而不是只说"找不到"。
 */
namespace AgentWidgetTreeWriter
{
	/** 解析后的一棵树节点。Class 已在解析期解析成 UClass，避免写入半途才发现类不存在。 */
	struct FNodeSpec
	{
		FString Name;
		FString ClassName;
		TSubclassOf<UWidget> WidgetClass;
		TSharedPtr<FJsonObject> SlotSpec;
		TSharedPtr<FJsonObject> PropsSpec;
		TArray<TSharedPtr<FNodeSpec>> Children;
	};

	/** 短名（CanvasPanel / UCanvasPanel）、完整路径（/Script/UMG.CanvasPanel）都接受。 */
	bool ResolveWidgetClass(const FString& InName, TSubclassOf<UWidget>& Out, FString& OutError);

	/** 解析 JSON 树；任一节点类解析失败即整体失败（不做部分应用）。 */
	bool ParseNodeSpec(const TSharedPtr<FJsonObject>& Json, TSharedPtr<FNodeSpec>& Out, FString& OutError, int32 Depth = 0);

	/** 按长/短路径加载 WBP，并校验类型。 */
	UWidgetBlueprint* LoadWidgetBlueprint(const FString& ObjectPath, FString& OutError);

	/**
	 * 确保存在根控件。仅在 RootWidget 为空时创建；
	 * 已有根且类型不符时返回 false（换根由调用方显式决定，避免静默丢失子树）。
	 */
	bool EnsureRootWidget(UWidgetBlueprint* Blueprint, TSubclassOf<UWidget> RootClass, FString& OutRootName, FString& OutError);

	/** dryRun：只比对，不改任何对象。ContainerName 非空时从该容器起算。 */
	bool DiffTree(const UWidgetBlueprint* Blueprint, const FNodeSpec& Spec, bool bPrune,
	              TSharedPtr<FJsonObject>& OutDiff, TArray<FString>& OutWarnings, FString& OutError,
	              const FString& ContainerName = FString());

	/**
	 * 实写：建/更/删/重排。bReplace 为真时先丢弃整棵树。
	 * ContainerName 为空时 Spec 描述整棵树的根；非空时 Spec 描述该容器（其 children 挂到容器下）。
	 */
	bool ApplyTree(UWidgetBlueprint* Blueprint, const FNodeSpec& Spec, bool bPrune, bool bReplace,
	               TArray<FString>& OutWarnings, FString& OutError,
	               const FString& ContainerName = FString());

	/** 直接改某个已存在控件的属性/槽位（set_widget_property 用），不增删节点。 */
	bool ApplyNodeAt(UWidgetBlueprint* Blueprint, const FString& WidgetName,
	                 const TSharedPtr<FJsonObject>& PropsSpec, const TSharedPtr<FJsonObject>& SlotSpec,
	                 TArray<FString>& OutWarnings, FString& OutError);

	/**
	 * BindWidget 契约校验。
	 * 必需属性缺失、类型不匹配 → 返回 false（OutError 说明缺哪个属性、期望什么类型）。
	 * 可选属性缺失 → 只进 OutWarnings。
	 */
	bool ValidateBindings(const UWidgetBlueprint* Blueprint, TSharedPtr<FJsonObject>& OutBindings,
	                      TArray<FString>& OutWarnings, FString& OutError);

	/** 编译并把 FCompilerResultsLog 结构化。不负责落盘。 */
	bool CompileWidgetBlueprint(UWidgetBlueprint* Blueprint, TSharedPtr<FJsonObject>& OutReport, FString& OutError);
}
