#pragma once

#include "CoreMinimal.h"
#include "UObject/TopLevelAssetPath.h"

/**
 * 「按 C++ 类找派生蓝图」——纯 AssetRegistry 查询，不加载任何资产。
 *
 * 为什么不能直接抄引擎的 `UAssetRegistryHelpers::GetBlueprintAssets`：
 * 那个函数的语义是"资产**自身所属类**是基类或基类的派生类"（走 FARFilter.ClassPaths），
 * 而蓝图资产的 AssetClassPath 恒为 `/Script/Engine.Blueprint`（WBP 为 `/Script/UMGEditor.WidgetBlueprint`），
 * 所以按父类过滤蓝图时它只会返回空集——这正是 Rider 官方 UE 插件
 * （`RiderAgentTools/Private/AssetRegistrySearcher.cpp`）用 ClassPaths 查不到蓝图的原因。
 *
 * 蓝图真正的父类信息在资产标签里：
 *   ParentClassPath       直接父类（可能是 native，也可能是另一个蓝图）
 *   NativeParentClassPath 向上走到第一个 native 类
 *   GeneratedClassPath    蓝图生成类（如 /Game/UI/WBP_A.WBP_A_C）
 * 这三个标签写于 `UBlueprint::GetAssetRegistryTags`，离线扫描 .uasset 也能读到。
 *
 * 因此这里自建「两张图合并求闭包」：
 *   ① native 图：registry 的 `GetDerivedClassNames`（native 层级永远准确）
 *   ② 蓝图图：资产标签的 ParentClassPath（蓝图之间的边）
 * 蓝图的 native 祖先落在 ① 的闭包里，就算派生。
 *
 * 相比 Rider 后端（自己解析 .uasset 的 UE4AssetsCache）我们多覆盖一种情况：
 * **蓝图挂在 C++ 中间子类下**（如 BP → MyWidget : UUserWidget → UUserWidget）。
 * Rider 的资产缓存没有 C++ 类层级 API，查不到这种；我们用 native 派生闭包可以查到。
 */

namespace AssetBlueprintFinder
{
	/** 查询条件 */
	struct FBlueprintDeriveQuery
	{
		/** 基类的顶层资产路径，如 /Script/UMG.UserWidget（native）或 /Game/UI/WBP_A.WBP_A_C（蓝图） */
		FTopLevelAssetPath BaseClassPath;

		/** 只保留该包路径下的资产（"/Game/UI" 形式）。为空表示不限。 */
		FString PackagePathFilter;

		/** 只保留 WidgetBlueprint（UMG 控件蓝图） */
		bool bWidgetOnly = false;

		/** 只保留直接派生（蓝图继承跳数为 0，父类就是基类本身） */
		bool bDirectOnly = false;

		/**
		 * 严格模式：只保留 native 祖先**恰好是基类**的蓝图。
		 * 默认（false）是"native 祖先落在基类的派生闭包内"，即包含 C++ 中间子类那条路。
		 */
		bool bRequireExactNativeAncestor = false;

		/** 结果上限，0 表示不限 */
		int32 Limit = 0;
	};

	/** 一条派生蓝图的结果 */
	struct FBlueprintDeriveEntry
	{
		/** 资产对象路径，如 /Game/UI/WBP_Foo.WBP_Foo */
		FString ObjectPath;

		/** 所属包路径，如 /Game/UI */
		FString PackagePath;

		/** 资产名，如 WBP_Foo */
		FString AssetName;

		/** 是否 WidgetBlueprint（UMG 控件蓝图） */
		bool bIsWidget = false;

		/** 直接父类（可能是 native，也可能是另一个蓝图），对象路径形式 */
		FString ParentClassPath;

		/** 向上走到第一个 native 类的路径 */
		FString NativeParentClassPath;

		/** 蓝图生成类的路径，如 /Game/UI/WBP_Foo.WBP_Foo_C */
		FString GeneratedClassPath;

		/** 蓝图之间的继承跳数：0 表示直接挂在基类下 */
		int32 BlueprintDepth = 0;
	};

	/**
	 * 查询所有派生自 Query.BaseClassPath 的蓝图资产。
	 * @return 基类路径为空时返回 false 并给出原因；查不到结果不算失败。
	 */
	AGENTBRIDGEEDITOR_API bool FindDerivedBlueprints(
		const FBlueprintDeriveQuery& Query,
		TArray<FBlueprintDeriveEntry>& OutEntries,
		FString& OutError);
}
