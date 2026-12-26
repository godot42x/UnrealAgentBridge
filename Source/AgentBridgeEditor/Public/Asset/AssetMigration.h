#pragma once

#include "CoreMinimal.h"
#include "Asset/AssetExportFilter.h"

class UDataTable;

/**
 * DT/DA 批量迁移编排层（Import/Export 的**唯一对外 API**）。
 *
 * 分层：
 *   AssetCatalog  —— 源目录有哪些资产、文件放哪、文件与资产怎么匹配（纯文件/注册表视图）
 *   FAssetDataTableCodec / FAssetObjectCodec —— 单资产序列化（行结构 / 对象反射）
 *   AssetExportFilter  —— 字段过滤与导出选项（唯一判定来源）
 *   AssetMigration —— 批量循环、覆盖保护、导入门禁（本文件）
 *
 * 本层不依赖 Slate/SlateIM/DesktopPlatform：无头 Commandlet 与编辑器窗口共用同一实现。
 */

/** 批量导出请求（关键参数）；单资产导出选项组合进 Asset，字段不重复定义。 */
struct FBatchExportContext
{
	FString SourceContentDir;	// 源目录：DT/DA 资产所在（Content 虚拟路径或磁盘路径）
	FString OutPutDir;			// 输出目录（磁盘路径）
	/** 调用方查得的版本控制风险资产（别人在改 / 本地不是最新）；nullptr = 不判定 */
	const TSet<FString>* RiskyAssets = nullptr;
	/** 只导出选中项（ObjectPath 集合）；nullptr = 全量 */
	const TSet<FString>* Selection = nullptr;
};

/** 批量导出选项：格式 + 覆盖保护 + 单资产序列化选项。 */
struct FBatchExportOptions
{
	EAssetExportFormat Format = EAssetExportFormat::Json;
	bool bSkipNewerFiles = true;
	FAssetExportOptions Asset;

	bool IsFilterByMeta() const { return Asset.bOnlyAllowExportToBackendMeta; }
	/** 全量导出（关闭过滤）时补上 DA 对象元信息，供策划核对 */
	void ApplyDefaultsForFullExport() { Asset.bIncludeObjectMetadata = true; }
};

/** 批量导入请求：关键参数。 */
struct FBatchImportContext
{
	FString SourceContentDir;	// 源目录：DT/DA 资产所在
	FString ImportDir;			// 导入源：json/csv 所在（磁盘路径）
	/** 只导入选中项（文件绝对路径集合）；nullptr = 全量 */
	const TSet<FString>* Selection = nullptr;
};

/** 批量导入选项。 */
struct FBatchImportOptions
{
	/** 字段不全的 JSON 是否放行：false（默认）=门禁拦截跳过；true=已确认风险，放行但仍记警告 */
	bool bAllowMissingFields = false;
};

namespace AssetMigration
{
	/**
	 * 批量导出：源目录下所有 DT/DA（按过滤规则筛选）写出到 OutPutDir，保持源目录相对结构。
	 * DA 恒 JSON；DT 在字段级白名单下强制 JSON（CSV 无法表达字段裁剪）。
	 * @param OutLog 逐条日志（已 Reset 后填充）
	 * @return true = 至少成功一项且无失败
	 */
	bool BatchExportAll(const FBatchExportContext& InContext, const FBatchExportOptions& InOptions, TArray<FString>& OutLog);

	/**
	 * 批量导入：ImportDir 下 json/csv 按相对路径写回源目录同名资产，导入成功即保存落盘。
	 * @return true = 至少成功一项且无失败
	 */
	bool BatchImportAll(const FBatchImportContext& InContext, const FBatchImportOptions& InOptions, TArray<FString>& OutLog);

	/** 导入预检：返回字段不全（疑似白名单过滤产物）的 JSON 文件列表。供 GUI 弹窗确认。 */
	TArray<FString> FindIncompleteImportFiles(const FBatchImportContext& InContext);

	/**
	 * 导入门禁检测：JSON 行字段集 vs RowStruct 全字段集（顶层名比对），找出 JSON 缺失的字段。
	 * 背景：本工具可导出"全量 JSON 给策划"与"白名单过滤 JSON 给后台"两种产物；后者若被反向导入，
	 * 缺失字段会被 CreateTableFromJSONString 置为默认值（源表数据被清）。门禁=警告并跳过，防呆。
	 * @return true=检测完成且存在缺失字段（OutMissing 已填充）；false=无需拦截（非 JSON/解析失败/无缺失）
	 */
	AGENTBRIDGEEDITOR_API bool DetectMissingImportFields(const FString& InFilePath, const UDataTable* DT, TArray<FString>& OutMissing);
}
