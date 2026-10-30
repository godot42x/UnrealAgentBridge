#include "Asset/AssetDataTableCodec.h"

#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "JsonObjectConverter.h"
#include "Misc/FileHelper.h"
#include "Policies/PrettyJsonPrintPolicy.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"

// ============================================================================
// FAssetDataTableCodec —— DataTable 单资产序列化
// 过滤/行为开关由 AssetExportFilter 统一裁决（本文件不缓存白名单）。
// ============================================================================

bool FAssetDataTableCodec::ExportDTAsJson(UDataTable* DT, const FString& OutFilePath, const FAssetExportOptions& InOptions)
{
	FString JsonString;
	if (!ExportDTAsJsonToString(DT, JsonString, InOptions) || OutFilePath.IsEmpty())
	{
		return false;
	}

	return FFileHelper::SaveStringToFile(JsonString, *OutFilePath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
}

bool FAssetDataTableCodec::ExportDTAsJsonToString(const UDataTable* DT, FString& OutJson, const FAssetExportOptions& InOptions)
{
	OutJson.Reset();
	if (!DT || !DT->GetRowStruct())
	{
		return false;
	}

	// 过滤在导出时现场解析（不接收外部传来的白名单，避免层间传递失真）：
	// Skip=该表不该导出；Full=整表导出；Whitelist=按字段级 property path 裁剪。
	// 裁剪采用后置方式：先全量序列化，再按 path 裁 JSON——不用 CustomExportCallback
	// （回调对递归所有层级属性触发，嵌套同名字段会被误放行/误过滤）。
	TSet<FString> ExportPaths;
	const AssetExportFilter::EExportScope Scope =
		AssetExportFilter::ResolveExportScope(DT->GetRowStruct(), InOptions.bOnlyAllowExportToBackendMeta, ExportPaths);
	if (Scope == AssetExportFilter::EExportScope::Skip)
	{
		return false;	// 未标任何 ExportToBackend → 不属于后端导出范围
	}
	const bool bFilterByPaths = Scope == AssetExportFilter::EExportScope::Whitelist;

	// 不用引擎的 GetTableAsJSON：其 PropertyVisitor 实现对「数组内嵌 struct（struct 字符串化）」路径
	// 会让 TJsonWriter 栈不平衡（check Stack.Top()==Object 失败）。
	// 改为逐行用 FJsonObjectConverter 序列化行对象（每行含 Name + 字段，CreateTableFromJSONString 可读回）。
	// 顶层为**对象包裹**：{ "Rows":[...数据...], "Fields":[...注释...(可选)] }——
	// JSON 的 schema 级字段注释与数据放同一文件（CSV 放不下才用独立 sidecar）。
	TArray<TSharedPtr<FJsonValue>> RowsJson;
	RowsJson.Reserve(DT->GetRowMap().Num());

	for (const TPair<FName, uint8*>& RowEntry : DT->GetRowMap())
	{
		TSharedRef<FJsonObject> RowObject = MakeShared<FJsonObject>();
		RowObject->SetStringField(TEXT("Name"), RowEntry.Key.ToString());

		TSharedRef<FJsonObject> FieldsObject = MakeShared<FJsonObject>();
		if (FJsonObjectConverter::UStructToJsonObject(DT->GetRowStruct(), RowEntry.Value, FieldsObject, 0, 0))
		{
			if (bFilterByPaths)
			{
				AssetExportFilter::FilterJsonObjectByPaths(ExportPaths, FString(), *FieldsObject);
			}
			for (const TPair<FString, TSharedPtr<FJsonValue>>& FieldEntry : FieldsObject->Values)
			{
				RowObject->SetField(FieldEntry.Key, FieldEntry.Value);
			}
		}

		RowsJson.Add(MakeShared<FJsonValueObject>(RowObject));
	}

	TSharedRef<FJsonObject> Root = MakeShared<FJsonObject>();
	Root->SetArrayField(TEXT("Rows"), RowsJson);
	if (InOptions.bIncludeComments)
	{
		TArray<TSharedPtr<FJsonValue>> FieldsComments;
		AssetExportFilter::CollectFieldComments(DT->GetRowStruct(), FieldsComments);
		Root->SetArrayField(TEXT("Fields"), FieldsComments);
	}

	FString JsonString;
	const TSharedRef<TJsonWriter<TCHAR, TPrettyJsonPrintPolicy<TCHAR>>> Writer =
		TJsonWriterFactory<TCHAR, TPrettyJsonPrintPolicy<TCHAR>>::Create(&JsonString);
	if (!FJsonSerializer::Serialize(Root, Writer))
	{
		return false;
	}

	OutJson = MoveTemp(JsonString);
	return true;
}

bool FAssetDataTableCodec::ExportDTAsCSV(UDataTable* DT, const FString& OutFilePath)
{
	if (!DT || OutFilePath.IsEmpty())
	{
		return false;
	}

	const FString Content = DT->GetTableAsCSV();
	return FFileHelper::SaveStringToFile(Content, *OutFilePath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
}

bool FAssetDataTableCodec::ExportFieldComments(const UDataTable* DT, const FString& OutFilePath)
{
	if (!DT || !DT->GetRowStruct() || OutFilePath.IsEmpty())
	{
		return false;
	}

	const UScriptStruct* RowStruct = DT->GetRowStruct();

	TSharedRef<FJsonObject> Root = MakeShared<FJsonObject>();
	Root->SetStringField(TEXT("Table"), DT->GetPathName());
	Root->SetStringField(TEXT("RowStruct"), RowStruct->GetName());
	Root->SetStringField(TEXT("RowStructComment"), RowStruct->GetMetaData(TEXT("ToolTip")));

	// 字段注释数组与 JSON 内联共用同一收集（AssetExportFilter::CollectFieldComments）
	TArray<TSharedPtr<FJsonValue>> Fields;
	AssetExportFilter::CollectFieldComments(RowStruct, Fields);
	Root->SetArrayField(TEXT("Fields"), Fields);

	FString JsonString;
	const TSharedRef<TJsonWriter<TCHAR, TPrettyJsonPrintPolicy<TCHAR>>> Writer =
		TJsonWriterFactory<TCHAR, TPrettyJsonPrintPolicy<TCHAR>>::Create(&JsonString);
	if (!FJsonSerializer::Serialize(Root, Writer))
	{
		return false;
	}

	return FFileHelper::SaveStringToFile(JsonString, *OutFilePath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
}

bool FAssetDataTableCodec::ImportDTFromJson(UDataTable* DT, const FString& InFilePath)
{
	if (!DT || InFilePath.IsEmpty())
	{
		return false;
	}

	FString Content;
	if (!FFileHelper::LoadFileToString(Content, *InFilePath))
	{
		return false;
	}

	// 导出产物是对象包裹 { Rows:[…], Fields:[…](可选) }；引擎 CreateTableFromJSONString 期望顶层数组，
	// 因此对象格式需先抽出 Rows 再喂引擎。旧版顶层数组格式（外部文件/旧导出）原样直通。
	// 注意顺序：先解析再取出原文。一旦先 MoveTemp(Content)，Content 就成了空串，
	// 下面的反序列化恒失败 → 对象包裹的产物一件也读不回来（空表也走不到 EmptyTable 分支）。
	FString RowsJson;
	bool bEmptyRows = false;
	{
		TSharedPtr<FJsonValue> Parsed;
		if (FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Content), Parsed) && Parsed.IsValid())
		{
			// 判类型只看 Type：FJsonValue::AsObject() 在类型不符时返回的是**有效空对象**（不是 null），
			// 拿它的返回值当类型判定，会把顶层数组错认成"对象但没有 Rows 字段"。
			if (Parsed->Type == EJson::Object)
			{
				const TSharedPtr<FJsonObject>& RootObject = Parsed->AsObject();
				if (const TSharedPtr<FJsonValue>* RowsField = RootObject->Values.Find(TEXT("Rows")))
				{
					if (RowsField->IsValid() && (*RowsField)->Type == EJson::Array)
					{
						const TArray<TSharedPtr<FJsonValue>>& Rows = (*RowsField)->AsArray();
						bEmptyRows = Rows.IsEmpty();
						FString SerializedRows;
						const TSharedRef<TJsonWriter<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>> Writer =
							TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&SerializedRows);
						if (FJsonSerializer::Serialize(Rows, Writer))
						{
							RowsJson = MoveTemp(SerializedRows);
						}
					}
				}
			}
			else if (Parsed->Type == EJson::Array)
			{
				bEmptyRows = Parsed->AsArray().IsEmpty();	// 旧版顶层数组格式的空表
			}
		}
	}
	// 没能抽出 Rows（旧版顶层数组 / 非法输入）：原样直通，交由引擎导入器报错
	if (RowsJson.IsEmpty())
	{
		RowsJson = MoveTemp(Content);
	}

	// 引擎导入器要求顶层数组非空（ReadTable 对空数组直接记 "Failed to parse the JSON data"），
	// 而 {"Rows":[]} 正是本工具对空表的合法导出产物，语义就是"清空该表"——这里直接照做，
	// 否则空表往返会被误判成失败。误用空文件的风险由导入门禁兜底
	// （DetectMissingImportFields 对空 Rows 会给出 "<empty Rows>" 并拦截）。
	if (bEmptyRows)
	{
		DT->EmptyTable();
		return true;
	}

	// 引擎逐字段读入时要求 JSON 含 RowStruct 的**每个**属性（不跳 transient），缺一即记
	// ImportProblem → 整次导入判失败。而本工具导出时按 FJsonObjectConverter 的规则跳过
	// transient/deprecated/skipserialization，于是"全量导出 → 反向导入"必然失败。
	// 字段完整性策略只由 AssetMigration 的门禁（DetectMissingImportFields）统一裁决，
	// codec 只做机制：这里放行缺失字段，并按原值还原开关（不改动资产自身配置）。
	const bool bPrevIgnoreMissingFields = DT->bIgnoreMissingFields;
	DT->bIgnoreMissingFields = true;
	const TArray<FString> Problems = DT->CreateTableFromJSONString(RowsJson);
	DT->bIgnoreMissingFields = bPrevIgnoreMissingFields;

	return Problems.IsEmpty();
}

bool FAssetDataTableCodec::ImportDTFromCSV(UDataTable* DT, const FString& InFilePath)
{
	if (!DT || InFilePath.IsEmpty())
	{
		return false;
	}

	FString Content;
	if (!FFileHelper::LoadFileToString(Content, *InFilePath))
	{
		return false;
	}

	return DT->CreateTableFromCSVString(Content).IsEmpty();
}
