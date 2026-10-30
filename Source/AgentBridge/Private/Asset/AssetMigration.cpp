#include "Asset/AssetMigration.h"

#include "Asset/AssetCatalog.h"
#include "Asset/AssetObjectCodec.h"
#include "Asset/AssetDataTableCodec.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Editor.h"
#include "Engine/DataAsset.h"
#include "Engine/DataTable.h"
#include "FileHelpers.h"
#include "HAL/FileManager.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Subsystems/EditorAssetSubsystem.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"

#define LOCTEXT_NAMESPACE "AssetMigration"

namespace AssetMigration
{
	/**
	 * 编辑器下走 EditorAssetSubsystem（有缓存，走标准资产加载链路）；Commandlet 无编辑器，回退 LoadObject。
	 * 两条路径都有效；返回基类 UObject，由调用方按 EAssetCatalogKind 判定分支，避免重复加载。
	 */
	template <typename TObject>
	static TObject* LoadAssetForBatch(const FString& ObjectPath, UEditorAssetSubsystem* AssetSubsystem)
	{
		if (AssetSubsystem)
		{
			return Cast<TObject>(AssetSubsystem->LoadAsset(ObjectPath));
		}
		return LoadObject<TObject>(nullptr, *ObjectPath);
	}

	/** 取资产的 .uasset 包是否 dirty（用于"目标文件较新"风险的时间戳兜底判定） */
	static bool IsAssetPackageDirty(const UObject* Asset)
	{
		const UPackage* Package = Asset ? Asset->GetPackage() : nullptr;
		return Package && Package->IsDirty();
	}

	/**
	 * 导入门禁：字段不全的 JSON 是否放行。
	 * @return true = 可以导入（无缺失，或调用方已确认风险）；false = 门禁拦截，应跳过该文件
	 */
	static bool PassesMissingFieldsGate(const FString& File, const UDataTable* DT, bool bAllowMissingFields, TArray<FString>& OutLog)
	{
		TArray<FString> MissingFields;
		if (!DetectMissingImportFields(File, DT, MissingFields))
		{
			return true;
		}

		if (bAllowMissingFields)
		{
			OutLog.Add(FString::Printf(TEXT("[导入] 警告(已确认): %s 相比源表缺少 %d 个字段（%s…），缺失字段将被清为默认值"),
				*File, MissingFields.Num(), *FString::Join(MissingFields, TEXT(", "))));
			return true;
		}

		OutLog.Add(FString::Printf(TEXT("[导入] 门禁拦截: %s 相比源表缺少 %d 个字段（%s…），疑似字段过滤导出的 JSON，导入会清掉源表缺失字段的现有值。已跳过（如确需导入请用全量导出的 JSON）"),
			*File, MissingFields.Num(), *FString::Join(MissingFields, TEXT(", "))));
		return false;
	}

	bool DetectMissingImportFields(const FString& InFilePath, const UDataTable* DT, TArray<FString>& OutMissing)
	{
		OutMissing.Reset();

		FString JsonString;
		if (!DT || !DT->GetRowStruct() || !FFileHelper::LoadFileToString(JsonString, *InFilePath))
		{
			return false;
		}

		TSharedPtr<FJsonValue> Parsed;
		if (!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(JsonString), Parsed) || !Parsed.IsValid())
		{
			return false;
		}

		// 数据节点提取：导出产物是对象包裹 { Rows:[…], Fields:[…]? }，取 Rows；兼容旧版顶层数组格式。
		// 判类型只看 Type：AsObject()/AsArray() 在类型不符时返回的是**有效**的空对象/空数组（不是 null），
		// 用返回值当类型判定不仅恒为真，还会往 LogJson 打一条 "used as a 'Object'" 的错误日志。
		const TArray<TSharedPtr<FJsonValue>>* Rows = nullptr;
		if (Parsed->Type == EJson::Object)
		{
			const TSharedPtr<FJsonObject>& RootObject = Parsed->AsObject();
			if (const TSharedPtr<FJsonValue>* RowsField = RootObject->Values.Find(TEXT("Rows")))
			{
				if (RowsField->IsValid() && (*RowsField)->Type == EJson::Array)
				{
					Rows = &(*RowsField)->AsArray();
				}
			}
		}
		else if (Parsed->Type == EJson::Array)
		{
			Rows = &Parsed->AsArray();
		}
		if (!Rows)
		{
			return false;
		}
		if (Rows->Num() == 0)
		{
			OutMissing.Add(TEXT("<empty Rows>"));
			return true;
		}

		// 行字段并集（排除行名字段 "Name"）
		TSet<FString> JsonFields;
		for (const TSharedPtr<FJsonValue>& Row : *Rows)
		{
			const TSharedPtr<FJsonObject> RowObject = (Row.IsValid() && Row->Type == EJson::Object) ? Row->AsObject() : nullptr;
			if (!RowObject.IsValid())
			{
				continue;
			}
			for (const TPair<FString, TSharedPtr<FJsonValue>>& FieldEntry : RowObject->Values)
			{
				if (FieldEntry.Key != TEXT("Name"))
				{
					JsonFields.Add(FieldEntry.Key);
				}
			}
		}
		if (JsonFields.IsEmpty())
		{
			return false;
		}

		// RowStruct 全字段集（顶层名；排除 transient/deprecated/skipserialization）
		for (TFieldIterator<FProperty> PropIt(DT->GetRowStruct(), EFieldIterationFlags::IncludeSuper); PropIt; ++PropIt)
		{
			const FProperty* Property = *PropIt;
			if (Property && !Property->HasAnyPropertyFlags(CPF_Transient | CPF_Deprecated | CPF_SkipSerialization)
				&& !JsonFields.Contains(Property->GetName()))
			{
				OutMissing.Add(Property->GetName());
			}
		}
		return !OutMissing.IsEmpty();
	}

	bool BatchExportAll(const FBatchExportContext& InContext, const FBatchExportOptions& InOptions, TArray<FString>& OutLog)
	{
		OutLog.Reset();

		if (InContext.SourceContentDir.IsEmpty() || InContext.OutPutDir.IsEmpty())
		{
			OutLog.Add(TEXT("[导出] 源目录/输出目录为空，请先配置路径"));
			return false;
		}

		if (!IFileManager::Get().MakeDirectory(*InContext.OutPutDir, true))
		{
			OutLog.Add(FString::Printf(TEXT("[导出] 无法创建输出目录: %s"), *InContext.OutPutDir));
			return false;
		}

		// 注释按格式分派（统一受 Asset.bIncludeComments 控制）：
		//  - JSON 导出 → 注释内联进数据文件（Fields 节），不产生独立 sidecar
		//  - CSV 导出 → CSV 文本放不下注释，写独立 .meta.json sidecar
		// 格式在**每资产**判定：CSV 对"整列导出"资产可用（类级全量 / 关闭过滤）；
		// 字段级白名单裁剪 CSV 无法表达 → 该资产强制 JSON；DataAsset 恒 JSON。
		const bool bWantsCsv = InOptions.Format == EAssetExportFormat::Csv;

		const TArray<FAssetCatalogEntry> Entries = AssetCatalog::ScanAssetEntries(InContext.SourceContentDir);
		if (Entries.IsEmpty())
		{
			OutLog.Add(FString::Printf(TEXT("[导出] 源目录下没有找到 DataTable/DataAsset 资产: %s"), *InContext.SourceContentDir));
			return false;
		}

		// 部分导出：只处理命中选中集合的条目（Selection 为 nullptr 时导出全部）
		const TSet<FString>* InSelection = InContext.Selection;
		int32 SelectedCount = 0;
		if (InSelection)
		{
			for (const FAssetCatalogEntry& Entry : Entries)
			{
				if (InSelection->Contains(Entry.ObjectPath))
				{
					++SelectedCount;
				}
			}
			if (SelectedCount == 0)
			{
				OutLog.Add(TEXT("[导出] 未选择任何资产（请勾选列表项或使用全选）"));
				return false;
			}
		}

		UEditorAssetSubsystem* AssetSubsystem = GEditor ? GEditor->GetEditorSubsystem<UEditorAssetSubsystem>() : nullptr;

		int32 SuccessCount = 0;
		int32 SkippedCount = 0;
		int32 FailureCount = 0;

		for (const FAssetCatalogEntry& Entry : Entries)
		{
			if (InSelection && !InSelection->Contains(Entry.ObjectPath))
			{
				continue;
			}

			UObject* Asset = LoadAssetForBatch<UObject>(Entry.ObjectPath, AssetSubsystem);
			if (!Asset)
			{
				++FailureCount;
				OutLog.Add(FString::Printf(TEXT("[导出] 加载失败: %s"), *Entry.ObjectPath));
				continue;
			}

			// 导出范围：Skip=不该导出 / Full=整表整对象 / Whitelist=按字段裁剪。
			// 判定在导出时执行，不在扫描期预计算——过滤逻辑单一来源，不会在层间传递中失真。
			TSet<FString> ExportPaths;
			const AssetExportFilter::EExportScope Scope = AssetExportFilter::ResolveExportScope(
				AssetExportFilter::GetExportSchema(Asset), InOptions.IsFilterByMeta(), ExportPaths);
			if (Scope == AssetExportFilter::EExportScope::Skip)
			{
				++SkippedCount;
				OutLog.Add(FString::Printf(TEXT("[导出] 跳过(未标 meta=ExportToBackend): %s"), *Entry.ObjectPath));
				continue;
			}

			// 保持引擎内目录结构：源目录下子目录 -> 输出目录下对应子目录
			const FString OutDir = Entry.RelativeDir.IsEmpty()
				? InContext.OutPutDir
				: FPaths::Combine(InContext.OutPutDir, Entry.RelativeDir);
			if (!IFileManager::Get().MakeDirectory(*OutDir, true))
			{
				++FailureCount;
				OutLog.Add(FString::Printf(TEXT("[导出] 无法创建子目录: %s"), *OutDir));
				continue;
			}

			// 实际输出格式（每资产可不同，因此风险判定用的扩展名也随之下移）：
			// DA 无 CSV 输出路径；DT 在字段级白名单下 CSV 无法表达字段裁剪。
			const bool bFieldWhitelist = Scope == AssetExportFilter::EExportScope::Whitelist;
			const bool bUseJson = Entry.Kind != EAssetCatalogKind::DataTable || bFieldWhitelist || !bWantsCsv;
			const TCHAR* Ext = bUseJson ? TEXT(".json") : TEXT(".csv");
			const FString OutFile = FPaths::Combine(OutDir, Entry.BaseName + Ext);
			// 降级提示：用户要 CSV，但该资产只能出 JSON（DA 无 CSV 路径 / DT 字段级白名单 CSV 表达不了）
			if (bWantsCsv && bUseJson)
			{
				// 不能用条件表达式产出格式串：FString::Printf 的格式串必须是编译期字面量数组
				if (Entry.Kind == EAssetCatalogKind::DataAsset)
				{
					OutLog.Add(FString::Printf(TEXT("[导出] DataAsset 不支持 CSV，按 JSON 导出: %s"), *Entry.ObjectPath));
				}
				else
				{
					OutLog.Add(FString::Printf(TEXT("[导出] %s 走字段级白名单，CSV 无法表达，按 JSON 导出"), *Entry.ObjectPath));
				}
			}

			// 防脏数据覆盖：
			//  - RiskyAssets：调用方批量查询版本控制状态得到的"有风险"资产（别人在改 / 本地不是最新）；
			//  - IsExportTargetNewer：目标文件比源资产 .uasset 更新且资产未 dirty（时间戳兜底，无需版本系统）。
			const bool bRiskyAsset = InContext.RiskyAssets && InContext.RiskyAssets->Contains(Entry.ObjectPath);
			const bool bTargetNewer = AssetCatalog::IsExportTargetNewer(Entry, InContext.OutPutDir, Ext, IsAssetPackageDirty(Asset));
			if (InOptions.bSkipNewerFiles && (bRiskyAsset || bTargetNewer))
			{
				++SkippedCount;
				OutLog.Add(FString::Printf(TEXT("[导出] 跳过(目标文件较新或有版本风险): %s"), *OutFile));
				continue;
			}

			bool bOk = false;
			if (Entry.Kind == EAssetCatalogKind::DataAsset)
			{
				FString Json;
				bOk = FAssetObjectCodec::ExportObjectToJsonString(Asset, Json, /*bPrettyPrint*/ true, InOptions.Asset)
					&& FFileHelper::SaveStringToFile(Json, *OutFile, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
			}
			else
			{
				UDataTable* DT = Cast<UDataTable>(Asset);
				bOk = bUseJson
					? FAssetDataTableCodec::ExportDTAsJson(DT, OutFile, InOptions.Asset)
					: FAssetDataTableCodec::ExportDTAsCSV(DT, OutFile);

				// 注释按格式分派：JSON → 已内联进数据文件；CSV → 独立 .meta.json sidecar
				if (bOk && !bUseJson && InOptions.Asset.bIncludeComments)
				{
					const FString MetaFile = FPaths::ChangeExtension(OutFile, TEXT("meta.json"));
					if (!FAssetDataTableCodec::ExportFieldComments(DT, MetaFile))
					{
						OutLog.Add(FString::Printf(TEXT("[导出] 警告: 字段注释 sidecar 写入失败: %s"), *MetaFile));
					}
				}
			}

			if (bOk)
			{
				++SuccessCount;
				OutLog.Add(FString::Printf(TEXT("[导出] OK%s: %s -> %s"),
					Entry.Kind == EAssetCatalogKind::DataAsset ? TEXT("(DA)") : TEXT(""), *Entry.ObjectPath, *OutFile));
			}
			else
			{
				++FailureCount;
				OutLog.Add(FString::Printf(TEXT("[导出] 写文件失败: %s"), *OutFile));
			}
		}

		OutLog.Add(FString::Printf(TEXT("[导出] 完成: 成功 %d, 跳过 %d, 共 %d"),
			SuccessCount, SkippedCount, InSelection ? SelectedCount : Entries.Num()));
		return SuccessCount > 0 && FailureCount == 0;
	}

	bool BatchImportAll(const FBatchImportContext& InContext, const FBatchImportOptions& InOptions, TArray<FString>& OutLog)
	{
		OutLog.Reset();

		const FString& SourceContentDir = InContext.SourceContentDir;
		const FString& ImportDir = InContext.ImportDir;
		const TSet<FString>* InSelection = InContext.Selection;

		if (SourceContentDir.IsEmpty() || ImportDir.IsEmpty())
		{
			OutLog.Add(TEXT("[导入] 源目录/导入目录为空，请先配置路径"));
			return false;
		}

		const TArray<FString> Files = AssetCatalog::ListDataFilesInDirectory(ImportDir);
		if (Files.IsEmpty())
		{
			OutLog.Add(FString::Printf(TEXT("[导入] 导入目录没有可导入的 json/csv 文件: %s"), *ImportDir));
			return false;
		}

		// 部分导入：只处理命中选中集合的文件（InSelection 为 nullptr 时导入全部）
		int32 SelectedCount = 0;
		if (InSelection)
		{
			for (const FString& File : Files)
			{
				if (InSelection->Contains(File))
				{
					++SelectedCount;
				}
			}
			if (SelectedCount == 0)
			{
				OutLog.Add(TEXT("[导入] 未选择任何文件（请勾选列表项或使用全选）"));
				return false;
			}
		}

		// 文件→资产匹配索引（与 FindIncompleteImportFiles 共用，保证两处结论一致）
		const TArray<FAssetCatalogEntry> Entries = AssetCatalog::ScanAssetEntries(SourceContentDir);
		const FAssetCatalogEntryIndex AssetIndex(Entries);
		const FString AbsImportDir = FPaths::ConvertRelativePathToFull(ImportDir);

		UEditorAssetSubsystem* AssetSubsystem = GEditor ? GEditor->GetEditorSubsystem<UEditorAssetSubsystem>() : nullptr;

		int32 SuccessCount = 0;
		int32 FailureCount = 0;
		TArray<UPackage*> DirtyPackages;

		for (const FString& File : Files)
		{
			if (InSelection && !InSelection->Contains(File))
			{
				continue;
			}

			const FAssetCatalogEntry* Entry = AssetIndex.Find(File, AbsImportDir);
			if (!Entry)
			{
				OutLog.Add(FString::Printf(TEXT("[导入] 跳过 %s：源目录没有匹配的 DataTable/DataAsset"), *File));
				continue;
			}

			const bool bIsJson = File.EndsWith(TEXT(".json"), ESearchCase::IgnoreCase);
			if (Entry->Kind == EAssetCatalogKind::DataAsset && !bIsJson)
			{
				++FailureCount;
				OutLog.Add(FString::Printf(TEXT("[导入] DataAsset 仅支持 JSON: %s"), *File));
				continue;
			}

			UObject* Asset = LoadAssetForBatch<UObject>(Entry->ObjectPath, AssetSubsystem);
			if (!Asset)
			{
				++FailureCount;
				OutLog.Add(FString::Printf(TEXT("[导入] 加载失败: %s"), *Entry->ObjectPath));
				continue;
			}

			if (Entry->Kind == EAssetCatalogKind::DataAsset)
			{
				FString Content;
				const bool bOk = FFileHelper::LoadFileToString(Content, *File)
					&& FAssetObjectCodec::ImportObjectFromJsonString(Asset, Content);
				if (!bOk)
				{
					++FailureCount;
					OutLog.Add(FString::Printf(TEXT("[导入] DataAsset 导入失败: %s"), *File));
					continue;
				}

				Asset->MarkPackageDirty();
				DirtyPackages.AddUnique(Asset->GetPackage());
			}
			else
			{
				UDataTable* DT = Cast<UDataTable>(Asset);

				// 导入门禁（防呆）：CSV 无字段级语义不做检测（引擎 CSV 导入按表头匹配）
				if (bIsJson && !PassesMissingFieldsGate(File, DT, InOptions.bAllowMissingFields, OutLog))
				{
					continue;	// 门禁拦截：不是失败，只是跳过
				}

				// 导入前快照：用于判断内容是否真的变化。若导入前后序列化结果一致（与 depot 相同），
				// 跳过 MarkDirty/保存，避免对只读文件做无意义 checkout。
				FString BeforeJson;
				const bool bHasSnapshot = FAssetDataTableCodec::ExportDTAsJsonToString(DT, BeforeJson);

				const bool bOk = bIsJson
					? FAssetDataTableCodec::ImportDTFromJson(DT, File)
					: FAssetDataTableCodec::ImportDTFromCSV(DT, File);
				if (!bOk)
				{
					++FailureCount;
					OutLog.Add(FString::Printf(TEXT("[导入] 失败: %s（数据格式可能不匹配，或源表结构已变化）"), *File));
					continue;
				}

				bool bUnchanged = false;
				if (bHasSnapshot)
				{
					FString AfterJson;
					bUnchanged = FAssetDataTableCodec::ExportDTAsJsonToString(DT, AfterJson) && AfterJson == BeforeJson;
				}

				if (bUnchanged)
				{
					OutLog.Add(FString::Printf(TEXT("[导入] 内容未变化, 跳过保存(不 checkout): %s"), *Entry->ObjectPath));
				}
				else
				{
					DT->MarkPackageDirty();
					DirtyPackages.AddUnique(DT->GetPackage());
				}
			}

			++SuccessCount;
			OutLog.Add(FString::Printf(TEXT("[导入] OK%s: %s <- %s"),
				Entry->Kind == EAssetCatalogKind::DataAsset ? TEXT("(DA)") : TEXT(""), *Entry->ObjectPath, *File));
		}

		// 导入成功即落盘保存，避免编辑器内数据与磁盘不一致。
		if (!DirtyPackages.IsEmpty())
		{
			if (UEditorLoadingAndSavingUtils::SavePackages(DirtyPackages, false))
			{
				OutLog.Add(FString::Printf(TEXT("[导入] 已保存 %d 个修改的资产"), DirtyPackages.Num()));
			}
			else
			{
				++FailureCount;
				OutLog.Add(TEXT("[导入] 保存资产失败"));
			}
		}

		OutLog.Add(FString::Printf(TEXT("[导入] 完成: 成功 %d / 共 %d"),
			SuccessCount, InSelection ? SelectedCount : Files.Num()));
		return SuccessCount > 0 && FailureCount == 0;
	}

	TArray<FString> FindIncompleteImportFiles(const FBatchImportContext& InContext)
	{
		TArray<FString> MissingFiles;

		const FString& SourceContentDir = InContext.SourceContentDir;
		const FString& ImportDir = InContext.ImportDir;
		const TSet<FString>* InSelection = InContext.Selection;

		if (SourceContentDir.IsEmpty() || ImportDir.IsEmpty())
		{
			return MissingFiles;
		}

		// 只检 .json（CSV 无字段级语义不做门禁）
		TArray<FString> JsonFiles = AssetCatalog::ListFilesInDirectory(ImportDir, AssetCatalog::JsonExt);
		JsonFiles.RemoveAll([](const FString& File) { return AssetCatalog::IsMetaSidecarFile(File); });
		if (JsonFiles.IsEmpty())
		{
			return MissingFiles;
		}

		// 与 BatchImportAll 共用匹配索引与门禁检测，避免两处结论漂移
		const TArray<FAssetCatalogEntry> Entries = AssetCatalog::ScanAssetEntries(SourceContentDir);
		const FAssetCatalogEntryIndex AssetIndex(Entries);
		const FString AbsImportDir = FPaths::ConvertRelativePathToFull(ImportDir);

		UEditorAssetSubsystem* AssetSubsystem = GEditor ? GEditor->GetEditorSubsystem<UEditorAssetSubsystem>() : nullptr;

		for (const FString& File : JsonFiles)
		{
			if (InSelection && !InSelection->Contains(File))
			{
				continue;
			}

			const FAssetCatalogEntry* Entry = AssetIndex.Find(File, AbsImportDir);
			if (!Entry || Entry->Kind != EAssetCatalogKind::DataTable)
			{
				continue;
			}

			const UDataTable* DT = LoadAssetForBatch<UDataTable>(Entry->ObjectPath, AssetSubsystem);
			if (!DT)
			{
				continue;
			}

			TArray<FString> MissingFields;
			if (DetectMissingImportFields(File, DT, MissingFields))
			{
				MissingFiles.Add(File);
			}
		}

		return MissingFiles;
	}
}

#undef LOCTEXT_NAMESPACE
