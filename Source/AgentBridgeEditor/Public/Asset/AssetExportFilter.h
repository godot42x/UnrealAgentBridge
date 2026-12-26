#pragma once

#include "CoreMinimal.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"

class UObject;

/**
 * 导出链路（导出配置给后端）的共享选项与过滤规则。
 *
 * 本模块是**纯 schema 反射逻辑**：不依赖 DataTable/DataAsset 序列化器，也不依赖任何编辑器 UI。
 * FAssetDataTableCodec 与 FAssetObjectCodec **平级依赖**本模块（两者互不依赖），
 * AssetMigration 编排层复用同一套判定——过滤规则只有一个来源，不会在层间传递中失真。
 *
 * 过滤/行为开关统一收敛在 FAssetExportOptions（无独立 Rule 类型，避免语义重叠）；
 * 过滤只在**实际导出时**执行，调用方只传选项，不缓存/传递白名单本身。
 */

/** 导出格式 */
enum class EAssetExportFormat : uint8
{
	Json,
	Csv,
};

/**
 * 导出选项 —— 由 Codec 在**实际导出时**消费（不在 UI 层预计算/缓存）。
 * 过滤判定优先级从高到低：
 *
 *  1. **类/结构级 meta**：DT 的 RowStruct（USTRUCT）或 DA 的 UCLASS 上标
 *     meta=(ExportToBackend) → 该资产**全部字段导出**（整表/整对象开关）
 *  2. **字段级 meta**：UPROPERTY(meta=(ExportToBackend)) → 仅导出这些字段
 *     （property path，点号分隔嵌套，如 Attack.Damage）
 *  3. **都没有** → 该资产不属于导出给后端的范围
 *
 * bOnlyAllowExportToBackendMeta=false 时关闭上述全部过滤，退化为原全量导出（备份/翻译/策划核对用）。
 */
struct FAssetExportOptions
{
	/** 过滤开关：true=只导出带 ExportToBackend meta 的资产/字段；false=全量导出 */
	bool bOnlyAllowExportToBackendMeta = true;

	/** DataAsset 是否输出 _class/_name/_objectPath/_primaryAssetId 元信息（后端一般不需要，全量导出给策划时有用） */
	bool bIncludeObjectMetadata = false;

	/** 导出字段注释：JSON 内联进数据文件 "Fields" 节；CSV 文本放不下则写独立 .meta.json sidecar */
	bool bIncludeComments = false;
};

namespace AssetExportFilter
{
	/**
	 * 单个 schema 的导出范围（过滤规则的**唯一判定入口**）。
	 *  - Skip：该 schema 未标任何 meta，不参与导出（过滤开启且无类级 meta、也无字段级 meta）
	 *  - Full：整表/整对象全字段导出（关闭过滤，或命中类/结构级 meta）
	 *  - Whitelist：按 OutPaths 的 property path 白名单裁剪字段
	 */
	enum class EExportScope : uint8
	{
		Skip,
		Full,
		Whitelist,
	};

	/** 解析 schema 的导出范围；Whitelist 时 OutPaths 填充字段 path 集合（其余情况为空）。 */
	EExportScope ResolveExportScope(const UStruct* SchemaStruct, bool bFilterByMeta, TSet<FString>& OutPaths);

	/** 类/结构级 meta=(ExportToBackend)（DT 看 RowStruct、DA 看 UClass）→ 该资产全部字段导出 */
	bool HasClassLevelExportMeta(const UStruct* SchemaStruct);

	/**
	 * 收集 schema 上标 meta=(ExportToBackend) 的 UPROPERTY **property path**（点号分隔嵌套）。
	 * 字段自带 meta → 整字段（含子树）入集合；嵌套 FStructProperty 无论自身是否标了 meta 都继续下钻
	 * （内部有更细粒度的 meta 字段时，以更细的 path 为准，此时父 path 只负责保证下钻机会）；
	 * 数组/Map/Set 与 UObject 引用不深入（整体进/出）。
	 */
	void CollectExportPaths(const UStruct* SchemaStruct, TSet<FString>& OutPaths);

	/**
	 * 按 property path 递归裁剪序列化产物 JSON object。key 拼 FullPath：
	 * 是某路径祖先且值确为 object→递归裁剪（**优先于**"命中整值保留"，否则父 path 会放行未标 meta 的兄弟字段）；
	 * 否则命中→整值保留；都不是→删除。
	 * 与序列化层级解耦，嵌套同名字段由 path 唯一性区分（不用 CustomExportCallback 的原因见实现）。
	 * 实现是两段式：先只读遍历收集裁剪计划（待删 key / 待递归子对象），遍历结束后统一施加。
	 * 不在遍历中就地删字段——本引擎 TSet/TMap 是稀疏容器实现，边遍历边改会踩迭代器失效。
	 */
	void FilterJsonObjectByPaths(const TSet<FString>& Paths, const FString& Prefix, FJsonObject& InOutObject);

	/**
	 * 收集 schema **顶层**字段的注释文档 [{Name,Type,Comment}...]（Comment 来自 UPROPERTY 源码注释
	 * 生成的 ToolTip meta，可为空则不写 Comment 键）。跳过 transient/deprecated/skipserialization。
	 * DT 行结构字段注释与 DA 属性注释共用此收集——JSON 导出内联进数据文件，CSV 导出写独立 sidecar。
	 */
	void CollectFieldComments(const UStruct* SchemaStruct, TArray<TSharedPtr<FJsonValue>>& OutFields);

	/**
	 * 取资产的导出 schema：DataTable → RowStruct；其他 UObject → UClass。
	 * DT 类型知识隔离在此，调用方（编排层）不需要 Cast。
	 */
	const UStruct* GetExportSchema(const UObject* Asset);

	/**
	 * 资产是否参与导出（等价于 ResolveExportScope != Skip）。
	 * 供批量导出在加载资产后判断跳过，避免导出了空壳；也供测试直接断言。
	 */
	bool ShouldExportAsset(const UObject* Asset, bool bFilterByMeta);
}
