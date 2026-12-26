#pragma once

#include "CoreMinimal.h"
#include "Engine/DataTable.h"
#include "Asset/AssetExportFilter.h"

/**
 * DataTable **单资产**序列化：行结构与 JSON/CSV 的互转。
 *
 * 职责边界（刻意收窄，保证低耦合）：
 *  - 只管一个 UDataTable 的内存对象 ↔ 一个磁盘文件；
 *  - 不管资产在哪、文件放哪、批量怎么编排（见 AssetCatalog / AssetMigration）；
 *  - 不依赖 AssetRegistry、Slate、DesktopPlatform，可被无头 Commandlet 直接复用。
 *
 * 只有显式调用才 LoadAsset / 写磁盘，不要在每帧调用。
 */
struct AGENTBRIDGEEDITOR_API FAssetDataTableCodec
{
	/**
	 * 导出单个 DT 为 JSON 文件（覆盖写入，UTF8 无 BOM）。产物为对象包裹格式：
	 * { "Rows":[{Name,字段…}…], "Fields":[{Name,Type,Comment}…](可选) }。
	 * @param InOptions 序列化选项（过滤规则 + 是否内联字段注释），导出时由内部解析
	 */
	static bool ExportDTAsJson(UDataTable* DT, const FString& OutFilePath, const FAssetExportOptions& InOptions = FAssetExportOptions());

	/** 导出 DT 数据为 JSON 字符串（对象包裹格式，同 ExportDTAsJson）。用于写文件与内容比较。 */
	static bool ExportDTAsJsonToString(const UDataTable* DT, FString& OutJson, const FAssetExportOptions& InOptions = FAssetExportOptions());

	/** 导出单个 DT 为 CSV 文件（覆盖写入，UTF8 无 BOM）。CSV 是整列导出，无法表达字段级白名单。 */
	static bool ExportDTAsCSV(UDataTable* DT, const FString& OutFilePath);

	/**
	 * 导出 DT 行结构的字段注释 sidecar 文件（每字段 Name/Type/Comment）。
	 * 注释来自 UPROPERTY 源码注释（UHT 生成 ToolTip meta）。CSV/JSON 原生不支持注释，
	 * 用独立 .meta.json 文件承载；导入扫描会按后缀排除，不影响数据导入。
	 */
	static bool ExportFieldComments(const UDataTable* DT, const FString& OutFilePath);

	/** 从 JSON 文件导入到 DT（替换表内容），成功返回 true。兼容对象包裹与旧版顶层数组格式。 */
	static bool ImportDTFromJson(UDataTable* DT, const FString& InFilePath);

	/** 从 CSV 文件导入到 DT（替换表内容），成功返回 true */
	static bool ImportDTFromCSV(UDataTable* DT, const FString& InFilePath);
};
