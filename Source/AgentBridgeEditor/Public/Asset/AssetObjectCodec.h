#pragma once

#include "CoreMinimal.h"
#include "Asset/AssetExportFilter.h"	// FAssetExportOptions / AssetExportFilter

class UObject;

/**
 * DataAsset / 任意 UObject 的 JSON 序列化底层 helper。
 *
 * 与 FAssetDataTableCodec（DataTable 行结构序列化）互补：本类处理「资产对象」级导出，
 * 自写反射遍历，输出带 _class / _objectPath / _primaryAssetId 元信息，并具备循环引用处理
 * （ActiveObjects 去重，重复引用改为 $ref）。DataTable 行用 FJsonObjectConverter 逐行序列化。
 *
 * 过滤规则（类级 meta 全量 / 字段级 property path 白名单）见 AssetExportFilter.h，
 * 统一在导出时由 AssetExportFilter 解析执行——本类不预计算/缓存白名单。
 */
class AGENTBRIDGEEDITOR_API FAssetObjectCodec
{
public:
	/**
	 * 序列化对象为 JSON。过滤在导出时按 InOptions.Rule 执行（不接收外部白名单）：
	 * 类/结构级 meta=(ExportToBackend) → 全字段；否则仅导出字段级 meta 的 property path；都没有 → 返回 false（不导出）。
	 * 产物为对象：{ (元信息:受 Rule.bIncludeObjectMetadata 控), "Properties":{…字段数据…}, "Fields":[{Name,Type,Comment}…](bIncludeComments) }。
	 * @param InOptions 序列化选项（过滤规则 + 是否内联顶层属性注释）
	 */
	static bool ExportObjectToJsonString(const UObject* Object, FString& OutJson, bool bPrettyPrint = true, const FAssetExportOptions& InOptions = FAssetExportOptions());

	/** Import the exported object envelope ({ Properties: {...} }) into an existing asset. */
	static bool ImportObjectFromJsonString(UObject* Object, const FString& InJson);
};
