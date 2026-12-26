#pragma once

#include "CoreMinimal.h"

/**
 * 资产目录（catalog）—— DT/DA 批量迁移的**纯文件系统 + AssetRegistry 视图**。
 *
 * 本模块只回答"源目录下有哪些可导资产""文件放在哪""哪个文件对应哪个资产"，
 * 不做任何序列化、不加载资产、不依赖编辑器 UI 与 Slate。
 * AssetMigration（编排）与 DataMigrationUI（窗口）共用同一套目录语义——
 * 路径换算、导出目标路径、文件与资产匹配都只有一个来源，避免多处分叉漂移。
 */

/** 资产种类：决定序列化器分流（DataTable 走行结构，DataAsset 走对象反射） */
enum class EAssetCatalogKind : uint8
{
	DataTable,
	DataAsset,
};

/**
 * 源目录下的一个可导资产条目：ObjectPath + 相对源目录的子目录/文件名（正斜杠）。
 * 只承载扫描信息（不加载资产）；字段白名单在导出循环内临时收集，不缓存于此。
 */
struct FAssetCatalogEntry
{
	FString ObjectPath;
	FString RelativeDir;	// 相对源目录的子目录（不含资产名），可为空（资产在源目录根下）
	FString BaseName;		// 资产名（无扩展名）
	EAssetCatalogKind Kind = EAssetCatalogKind::DataTable;
};

/**
 * 「导入文件 → 源资产」匹配索引：构建一次、查询多次。
 * 相对导入目录的路径精确匹配优先，回退资产名匹配（兼容旧版平铺导出）。
 * 批量导入与导入预检共用本索引，保证两处结论一致。
 */
class FAssetCatalogEntryIndex
{
public:
	explicit FAssetCatalogEntryIndex(const TArray<FAssetCatalogEntry>& InEntries);

	/** 未命中返回 nullptr。File 为任意绝对/相对路径，AbsImportDir 为导入目录绝对路径。 */
	const FAssetCatalogEntry* Find(const FString& File, const FString& AbsImportDir) const;

private:
	TMap<FString, FAssetCatalogEntry> RelIndex;
	TMap<FString, FAssetCatalogEntry> NameIndex;
};

namespace AssetCatalog
{
	/** 数据文件扩展名通配（FindFilesRecursive 用） */
	inline const TCHAR* JsonExt = TEXT("*.json");
	inline const TCHAR* CsvExt = TEXT("*.csv");

	/**
	 * 查询源目录（磁盘或 Content 虚拟路径）下所有 DataTable / DataAsset，并计算相对子目录。不加载资产。
	 * 结果未排序；需要稳定显示顺序时交给 SortEntriesForDisplay。
	 */
	AGENTBRIDGEEDITOR_API TArray<FAssetCatalogEntry> ScanAssetEntries(const FString& SourceContentDir);

	/** 磁盘目录（如 D:/xx/Content/Data）→ 包路径（如 /YourFeature/Data）。已是包路径则原样返回。失败返回 false */
	bool DiskDirToPackagePath(const FString& InDiskDir, FString& OutPackagePath);

	/**
	 * 把「包路径或磁盘路径」统一成磁盘目录路径（只取目录，不要求文件真实存在）。
	 * 输入为空或包路径无法映射到挂载点时返回 false（此时 OutDiskDir 未定义）。
	 */
	bool NormalizeDirToDiskPath(const FString& InDir, FString& OutDiskDir);

	/** 源资产的 .uasset 磁盘文件路径（无法解析包名时返回空串） */
	FString GetAssetFileName(const FString& AssetObjectPath);

	/** 列出目录下指定扩展名的文件（磁盘绝对路径，递归）。扩展名形如 TEXT("*.json") */
	TArray<FString> ListFilesInDirectory(const FString& Dir, const TCHAR* Ext);

	/** 字段注释 sidecar 文件（.meta.json 后缀，导入/列表需排除） */
	bool IsMetaSidecarFile(const FString& InFile);

	/** 列出可迁移数据文件（json + csv，排除 sidecar，已排序）。导入与列表展示的统一入口。 */
	TArray<FString> ListDataFilesInDirectory(const FString& Dir);

	/** 资产对应的导出目标文件路径（按源目录相对子目录结构） */
	FString GetExportTargetFile(const FAssetCatalogEntry& Entry, const FString& OutPutDir, const TCHAR* Ext);

	/**
	 * 目标导出文件是否比源资产 .uasset 更新（且资产未 dirty）。
	 * 是 → 导出会覆盖他人可能直接修改过的文件，应跳过并告警。
	 */
	bool IsExportTargetNewer(const FAssetCatalogEntry& Entry, const FString& OutPutDir, const TCHAR* Ext, bool bAssetDirty);

	/** 显示与匹配用的相对 key（相对 AbsBaseDir、去掉扩展名、正斜杠） */
	FString MakeRelativeKey(const FString& File, const FString& AbsBaseDir);

	/** 显示排序：先按路径字母序，再把 DataAsset 整体置前（同种类内保持字母序）。 */
	void SortEntriesForDisplay(TArray<FAssetCatalogEntry>& InOutEntries);
}
