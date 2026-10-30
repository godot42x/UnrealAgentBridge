#include "Bridge/AgentToolDispatcher.h"

#include "Bridge/AgentPythonRunner.h"
#include "Bridge/AgentVcsGate.h"
#include "Bridge/AgentWidgetTreeExport.h"
#include "Widget/WidgetTreeSchema.h"
#include "Widget/WidgetTreeWriter.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "Asset/AssetCatalog.h"
#include "Asset/AssetBlueprintFinder.h"
#include "Asset/AssetObjectCodec.h"
#include "Asset/AssetMigration.h"
#include "Asset/AssetDataTableCodec.h"
#include "Blueprint/UserWidget.h"
#include "Blueprint/WidgetBlueprintGeneratedClass.h"
#include "Blueprint/WidgetTree.h"
#include "Components/PanelWidget.h"
#include "Components/Widget.h"
#include "ScopedTransaction.h"
#include "Engine/Blueprint.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "Engine/DataAsset.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "WidgetBlueprint.h"
#include "Asset/AssetExportFilter.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Editor.h"
#include "FileHelpers.h"
#include "Engine/DataTable.h"
#include "HAL/FileManager.h"
#include "Misc/App.h"
#include "Misc/EngineVersion.h"
#include "Misc/FileHelper.h"
#include "Misc/Guid.h"
#include "Misc/PackageName.h"
#include "Modules/ModuleManager.h"
#include "Containers/Ticker.h"
#include "Engine/Engine.h"

// Live Coding 只在 Windows 有（Developer/Windows/LiveCoding）。
// AGENTBRIDGE_WITH_LIVECODING 由 Build.cs 按平台定义，非 Windows 时整个工具走降级分支。
#if AGENTBRIDGE_WITH_LIVECODING
#include "ILiveCodingModule.h"
#endif
#include "Misc/Paths.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#include "Subsystems/EditorAssetSubsystem.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UObjectIterator.h"

DEFINE_LOG_CATEGORY_STATIC(LogAgentTools, Log, All);

namespace AgentTools
{
	namespace
	{
		/**
		 * list_assets 的默认扫描根 —— 只取项目根 /Game，不做任何目录猜测。

		 * 为什么不做猜测：任何"优先 <Content>/Data、其次 <Content>/Config/Data"
		 * 之类的启发式都必然带着某个项目的目录习惯，插件不该假设使用者怎么组织内容。
		 * 找目录这件事交给 agent：它可以读文件系统、看项目结构、问用户，
		 * 然后通过 dir 参数显式传进来——比在插件里猜准确得多。

		 * 所以这里只保留一个无歧义的默认值：整个项目内容根。
		 */
		const TCHAR* DefaultDataRoot = TEXT("/Game");

		/** 单次调用的上下文：日志与最近一次版本控制查询结果 */
		struct FContext
		{
			TArray<FString> Logs;
			TSharedPtr<FJsonObject> Vcs;
		};

		using FToolHandler = TFunction<bool(const TSharedPtr<FJsonObject>& Args, FContext& Ctx, TSharedPtr<FJsonObject>& OutData, FString& OutError)>;

		FString GetStringArg(const TSharedPtr<FJsonObject>& Args, const TCHAR* Field, const FString& Default = FString())
		{
			const FString FieldName(Field);
			FString Value;
			if (Args.IsValid() && Args->TryGetStringField(FieldName, Value) && !Value.IsEmpty())
			{
				return Value;
			}
			return Default;
		}

		bool GetBoolArg(const TSharedPtr<FJsonObject>& Args, const TCHAR* Field, bool Default)
		{
			const FString FieldName(Field);
			bool Value = false;
			if (Args.IsValid() && Args->TryGetBoolField(FieldName, Value))
			{
				return Value;
			}
			return Default;
		}

		TSharedPtr<FJsonObject> GetObjectArg(const TSharedPtr<FJsonObject>& Args, const TCHAR* Field)
		{
			if (!Args.IsValid())
			{
				return nullptr;
			}
			const TSharedPtr<FJsonValue>* Value = Args->Values.Find(FString(Field));
			return (Value && Value->IsValid()) ? (*Value)->AsObject() : nullptr;
		}

		UEditorAssetSubsystem* GetAssetSubsystem()
		{
			return GEditor ? GEditor->GetEditorSubsystem<UEditorAssetSubsystem>() : nullptr;
		}

		UObject* LoadAssetObject(const FString& ObjectPath)
		{
			if (ObjectPath.IsEmpty())
			{
				return nullptr;
			}
			if (UEditorAssetSubsystem* AssetSubsystem = GetAssetSubsystem())
			{
				return AssetSubsystem->LoadAsset(ObjectPath);
			}
			return LoadObject<UObject>(nullptr, *ObjectPath);
		}

		bool SavePackagesNow(const TArray<UPackage*>& Packages, TArray<FString>& OutLogs)
		{
			TArray<UPackage*> Valid;
			for (UPackage* Package : Packages)
			{
				if (Package)
				{
					Valid.AddUnique(Package);
				}
			}
			if (Valid.IsEmpty())
			{
				return true;
			}

			if (UEditorLoadingAndSavingUtils::SavePackages(Valid, false))
			{
				OutLogs.Add(FString::Printf(TEXT("[save] 已保存 %d 个资产包"), Valid.Num()));
				return true;
			}

			OutLogs.Add(TEXT("[save] 保存资产失败"));
			return false;
		}

		/**
		 * 反射类型解析：把 agent 习惯写的名字翻译成 UE 的对象名。
		 *
		 * 坑在于 UE 的**对象名不带前缀**：C++ 里的 `FFooRow` / `UMyAsset`，
		 * 在反射系统里的名字是 `FooRow` / `MyAsset`。agent 大概率按 C++ 写法传参，
		 * 只按字面查必然查不到，然后反复重试同一个调用。
		 *
		 * 因此依次尝试：原名 → 补类型前缀（U/F）→ 去掉类型前缀。
		 * 完整路径（/Script/模块名.类型名）原样处理，不做前缀变换。
		 */
		template <typename TField>
		TField* ResolveReflectType(const FString& InName, bool bTryTypePrefix)
		{
			if (InName.IsEmpty())
			{
				return nullptr;
			}

			if (InName.StartsWith(TEXT("/")))
			{
				return FindObject<TField>(nullptr, *InName);
			}

			auto Find = [&InName](const FString& Candidate) -> TField*
			{
				return Cast<TField>(StaticFindFirstObject(
					TField::StaticClass(), Candidate, EFindFirstObjectOptions::NativeFirst));
			};

			if (TField* Found = Find(InName))
			{
				return Found;
			}

			if (bTryTypePrefix)
			{
				// C++ 写法：FFooRow / UMyAsset
				if (TField* Found = Find(TEXT("F") + InName))
				{
					return Found;
				}
				if (TField* Found = Find(TEXT("U") + InName))
				{
					return Found;
				}
			}

			// 反向：调用方给了带前缀的名字，但对象名不带
			if (InName.Len() > 1)
			{
				const TCHAR Prefix = InName[0];
				if (Prefix == TEXT('F') || Prefix == TEXT('U') || Prefix == TEXT('A'))
				{
					if (TField* Found = Find(InName.RightChop(1)))
					{
						return Found;
					}
				}
			}

			return nullptr;
		}

		/** 行结构解析：短名（FFooRow / FooRow）或完整路径（/Script/Module.FFooRow） */
		UScriptStruct* ResolveRowStruct(const FString& InName)
		{
			return ResolveReflectType<UScriptStruct>(InName, /*bTryTypePrefix*/ true);
		}

		/** 类解析：短名（UMyAsset / MyAsset）或完整路径（/Script/Module.MyAsset、/Game/X.X） */
		UClass* ResolveClass(const FString& InName)
		{
			if (InName.IsEmpty())
			{
				return nullptr;
			}

			if (InName.StartsWith(TEXT("/")))
			{
				if (UClass* Found = FindObject<UClass>(nullptr, *InName))
				{
					return Found;
				}
				return LoadObject<UClass>(nullptr, *InName);
			}

			return ResolveReflectType<UClass>(InName, /*bTryTypePrefix*/ true);
		}

		TSharedPtr<FJsonObject> VcsStatusToJson(const AgentVcs::FStatus& Status)
		{
			TSharedPtr<FJsonObject> Json = MakeShared<FJsonObject>();
			Json->SetBoolField(TEXT("sourceControlled"), Status.bSourceControlled);
			Json->SetBoolField(TEXT("readOnly"), Status.bReadOnly);
			Json->SetBoolField(TEXT("checkedOut"), Status.bCheckedOut);
			Json->SetBoolField(TEXT("checkedOutOther"), Status.bCheckedOutOther);
			Json->SetBoolField(TEXT("current"), Status.bCurrent);
			Json->SetBoolField(TEXT("modified"), Status.bModified);
			if (!Status.OtherUser.IsEmpty())
			{
				Json->SetStringField(TEXT("otherUser"), Status.OtherUser);
			}

			TArray<TSharedPtr<FJsonValue>> Risks;
			for (const FString& Risk : Status.Risks)
			{
				Risks.Add(MakeShared<FJsonValueString>(Risk));
			}
			Json->SetArrayField(TEXT("risks"), Risks);
			return Json;
		}

		FString SerializeValue(const TSharedPtr<FJsonValue>& Value)
		{
			if (!Value.IsValid())
			{
				return TEXT("null");
			}
			FString Out;
			const TSharedRef<TJsonWriter<>> Writer = TJsonWriterFactory<>::Create(&Out);
			FJsonSerializer::Serialize(Value.ToSharedRef(), TEXT(""), Writer);
			return Out;
		}

		bool RowsEqual(const TSharedPtr<FJsonObject>& A, const TSharedPtr<FJsonObject>& B)
		{
			if (!A.IsValid() || !B.IsValid() || A->Values.Num() != B->Values.Num())
			{
				return false;
			}
			for (const TPair<FString, TSharedPtr<FJsonValue>>& Pair : A->Values)
			{
				const TSharedPtr<FJsonValue>* Other = B->Values.Find(Pair.Key);
				if (!Other || SerializeValue(Pair.Value) != SerializeValue(*Other))
				{
					return false;
				}
			}
			return true;
		}

		/**
		 * 从"导出格式"的 JSON 中取出 rowName → 行对象。
		 * 兼容两种形态：{"Rows":[...], "Fields":[...]} 与顶层数组。
		 */
		bool ExtractRows(const FString& Json, TMap<FString, TSharedPtr<FJsonObject>>& OutRows, FString& OutError)
		{
			OutRows.Reset();

			const TArray<TSharedPtr<FJsonValue>>* RowsArray = nullptr;
			TArray<TSharedPtr<FJsonValue>> TopLevelRows;

			TSharedPtr<FJsonObject> RootObject;
			{
				const TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(Json);
				if (FJsonSerializer::Deserialize(Reader, RootObject) && RootObject.IsValid())
				{
					if (!RootObject->TryGetArrayField(TEXT("Rows"), RowsArray) || !RowsArray)
					{
						OutError = TEXT("JSON 缺少 Rows 数组（应为本工具导出的 {\"Rows\":[...]} 格式）");
						return false;
					}
				}
				else
				{
					const TSharedRef<TJsonReader<>> ArrayReader = TJsonReaderFactory<>::Create(Json);
					if (!FJsonSerializer::Deserialize(ArrayReader, TopLevelRows))
					{
						OutError = TEXT("JSON 解析失败");
						return false;
					}
					RowsArray = &TopLevelRows;
				}
			}

			for (const TSharedPtr<FJsonValue>& RowValue : *RowsArray)
			{
				if (!RowValue.IsValid())
				{
					continue;
				}
				const TSharedPtr<FJsonObject>* RowObject = nullptr;
				if (!RowValue->TryGetObject(RowObject) || !RowObject || !RowObject->IsValid())
				{
					continue;
				}

				FString RowName;
				if (!(*RowObject)->TryGetStringField(TEXT("Name"), RowName) || RowName.IsEmpty())
				{
					continue;
				}
				OutRows.Add(RowName, *RowObject);
			}

			return true;
		}

		// ── ping ────────────────────────────────────────────────────────
		bool ToolPing(const TSharedPtr<FJsonObject>& Args, FContext& Ctx, TSharedPtr<FJsonObject>& OutData, FString& OutError)
		{
			OutData->SetStringField(TEXT("project"), FApp::GetProjectName());
			// 工程绝对路径才是身份：同名工程（fork/分支副本）靠名字区分不出来，
			// sidecar 拿到绝对路径就能确认"连的是不是我要写的那个工程"。
			OutData->SetStringField(TEXT("projectPath"),
				FPaths::ConvertRelativePathToFull(FPaths::GetProjectFilePath()).Replace(TEXT("\\"), TEXT("/")));
			OutData->SetStringField(TEXT("engine"), FEngineVersion::Current().ToString());
			OutData->SetNumberField(TEXT("pid"), static_cast<double>(FPlatformProcess::GetCurrentProcessId()));
			OutData->SetStringField(TEXT("host"), IsRunningCommandlet() ? TEXT("commandlet") : TEXT("editor"));

			// 刚启动时全库扫描未完成，此时 list_assets 结果不完整，agent 需要知道这一点
			const IAssetRegistry* AssetRegistry = IAssetRegistry::Get();
			OutData->SetBoolField(TEXT("assetRegistryReady"), AssetRegistry != nullptr && !AssetRegistry->IsLoadingAssets());
			OutData->SetStringField(TEXT("defaultDataRoot"), DefaultDataRoot);

			TArray<TSharedPtr<FJsonValue>> ToolValues;
			for (const FString& Tool : ListToolNames())
			{
				ToolValues.Add(MakeShared<FJsonValueString>(Tool));
			}
			OutData->SetArrayField(TEXT("tools"), ToolValues);

			// Python 逃生舱状态：门禁开没开、解释器在不在，agent 需要知道才能决定要不要用它
			OutData->SetBoolField(TEXT("pythonGateOpen"), AgentPython::IsEnabled());
			OutData->SetBoolField(TEXT("pythonReady"), AgentPython::IsInterpreterReady());
			return true;
		}

		// ── editor_state / close_editor ────────────────────────────────
		//
		// 完整编译（Build.bat）要求编辑器关着，否则 UBT 拒绝写产物。但编辑器里
		// 可能有用户没保存的东西——agent 既不能擅自关，也不能甩一句"请关掉编辑器"
		// 把决定推回给人。正确做法：先查清会丢什么（editor_state），
		// 把选项交回去；用户确认后才用 close_editor 先保存再退出。

		/** 未保存的包名（地图 + 内容，去重）。OutMapCount 可为空。 */
		void CollectDirtyPackageNames(TArray<FString>& OutNames, int32* OutMapCount = nullptr)
		{
			TArray<UPackage*> DirtyContent;
			TArray<UPackage*> DirtyMaps;
			UEditorLoadingAndSavingUtils::GetDirtyContentPackages(DirtyContent);
			UEditorLoadingAndSavingUtils::GetDirtyMapPackages(DirtyMaps);

			if (OutMapCount != nullptr)
			{
				*OutMapCount = DirtyMaps.Num();
			}

			auto AddAll = [&OutNames](const TArray<UPackage*>& Packages)
			{
				for (UPackage* Package : Packages)
				{
					if (Package != nullptr)
					{
						OutNames.AddUnique(Package->GetName());
					}
				}
			};
			AddAll(DirtyMaps);
			AddAll(DirtyContent);
		}

		bool IsLiveCodingCompiling()
		{
#if AGENTBRIDGE_WITH_LIVECODING
			if (ILiveCodingModule* LiveCoding = FModuleManager::GetModulePtr<ILiveCodingModule>(TEXT("LiveCoding")))
			{
				return LiveCoding->IsCompiling();
			}
#endif
			return false;
		}

		// 只读：告诉调用方"现在关编辑器会丢什么"。不改任何状态，随时可调。
		bool ToolEditorState(const TSharedPtr<FJsonObject>& Args, FContext& Ctx, TSharedPtr<FJsonObject>& OutData, FString& OutError)
		{
			const bool bCommandlet = IsRunningCommandlet();
			OutData->SetStringField(TEXT("host"), bCommandlet ? TEXT("commandlet") : TEXT("editor"));
			OutData->SetNumberField(TEXT("pid"), static_cast<double>(FPlatformProcess::GetCurrentProcessId()));

			if (bCommandlet)
			{
				OutData->SetBoolField(TEXT("editorOpen"), false);
				OutData->SetNumberField(TEXT("dirtyPackageCount"), 0);
				OutData->SetBoolField(TEXT("pieRunning"), false);
				return true;
			}

			TArray<FString> DirtyNames;
			int32 DirtyMapCount = 0;
			CollectDirtyPackageNames(DirtyNames, &DirtyMapCount);

			OutData->SetBoolField(TEXT("editorOpen"), true);
			OutData->SetNumberField(TEXT("dirtyPackageCount"), DirtyNames.Num());
			OutData->SetNumberField(TEXT("dirtyMapCount"), DirtyMapCount);

			// 列表截断：几百个未保存包时不刷屏，数量才是决策依据
			constexpr int32 MaxListed = 20;
			TArray<TSharedPtr<FJsonValue>> Listed;
			for (int32 Index = 0; Index < DirtyNames.Num() && Index < MaxListed; ++Index)
			{
				Listed.Add(MakeShared<FJsonValueString>(DirtyNames[Index]));
			}
			OutData->SetArrayField(TEXT("dirtyPackages"), Listed);
			if (DirtyNames.Num() > MaxListed)
			{
				OutData->SetNumberField(TEXT("dirtyPackagesOmitted"), DirtyNames.Num() - MaxListed);
			}

			const bool bPie = GEditor != nullptr && GEditor->IsPlaySessionInProgress();
			const bool bCompiling = IsLiveCodingCompiling();
			OutData->SetBoolField(TEXT("pieRunning"), bPie);
			OutData->SetBoolField(TEXT("compiling"), bCompiling);

			// 关掉编辑器会中断这两件事，调用方应把它们当作"不能关"的理由
			OutData->SetBoolField(TEXT("safeToClose"), !bPie && !bCompiling);
			OutData->SetBoolField(TEXT("closeRequiresSave"), DirtyNames.Num() > 0);
			return true;
		}

		// 有副作用：保存（可选）后退出编辑器。
		// 刻意不提供"丢弃未保存改动"的选项——那正是用户会丢工作内容的那条路。
		bool ToolCloseEditor(const TSharedPtr<FJsonObject>& Args, FContext& Ctx, TSharedPtr<FJsonObject>& OutData, FString& OutError)
		{
			if (IsRunningCommandlet())
			{
				OutError = TEXT("当前是无头 commandlet，没有编辑器可关。");
				return false;
			}

			// save 必须显式给出：这个动作会关掉用户正在用的编辑器，
			// 不能让一个默认值替用户做决定。
			bool bSave = false;
			if (!Args.IsValid() || !Args->TryGetBoolField(TEXT("save"), bSave))
			{
				OutError = TEXT("缺少必填参数 save。本工具会关闭用户的编辑器，必须明确声明是否先保存：\n"
					"  save=true  保存全部未保存资产后再关闭（这是唯一安全的用法）\n"
					"  save=false 不保存直接关闭——仅在用户已明确同意丢弃改动时使用；\n"
					"             若仍有未保存资产，本工具会拒绝执行");
				return false;
			}

			if (GEditor != nullptr && GEditor->IsPlaySessionInProgress())
			{
				OutError = TEXT("编辑器正在运行 PIE（Play In Editor）。请先停止 PIE 再关闭编辑器——"
					"退出时中断 PIE 会让运行中的状态不可预期。");
				return false;
			}

			if (IsLiveCodingCompiling())
			{
				OutError = TEXT("Live Coding 正在编译。等它结束（hot_reload_status 查 compiling）后再关闭，"
					"否则可能留下未完成的补丁。");
				return false;
			}

			TArray<FString> DirtyNames;
			int32 DirtyMapCount = 0;
			CollectDirtyPackageNames(DirtyNames, &DirtyMapCount);

			if (DirtyNames.Num() > 0 && !bSave)
			{
				// 这条分支是本次改动的核心：宁可不关，也不替用户丢弃工作内容
				OutError = FString::Printf(
					TEXT("编辑器有 %d 个未保存资产，拒绝在 save=false 下关闭——那会丢掉用户的工作。\n"
						"要么用 save=true（先保存再关闭），要么让用户自己保存后关闭。"),
					DirtyNames.Num());
				return false;
			}

			int32 SavedCount = 0;
			if (bSave && DirtyNames.Num() > 0)
			{
				const bool bSaved = UEditorLoadingAndSavingUtils::SaveDirtyPackages(
					/*bSaveMapPackages=*/true, /*bSaveContentPackages=*/true);
				if (!bSaved)
				{
					// 保存失败绝不继续退出：此时磁盘上没有用户的最新改动
					OutError = TEXT("保存未保存资产失败（只读文件 / 源码控制冲突 / 磁盘错误）。\n"
						"已中止关闭，编辑器保持打开，用户的改动仍在内存里没有被丢弃。\n"
						"请让用户手动保存（看 Output Log 里的具体文件），或先处理源码控制状态。");
					return false;
				}
				SavedCount = DirtyNames.Num();
			}

			// 必须先把 HTTP 响应发出去再退出，否则调用方只会看到连接被断开，
			// 分不清"成功关闭"和"崩溃"。
			FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda([](float)
			{
				if (GEngine != nullptr)
				{
					GEngine->DeferredCommands.Add(TEXT("QUIT_EDITOR"));
				}
				return false;  // 一次性
			}), 2.0f);

			OutData->SetBoolField(TEXT("closing"), true);
			OutData->SetNumberField(TEXT("savedPackages"), SavedCount);
			OutData->SetNumberField(TEXT("dirtyMapCount"), DirtyMapCount);
			OutData->SetStringField(TEXT("note"),
				TEXT("响应发出后约 2 秒退出编辑器。端口会消失，等编辑器进程结束后再调 hot_reload。"));
			return true;
		}

		// ── list_assets ─────────────────────────────────────────────────
		bool ToolListAssets(const TSharedPtr<FJsonObject>& Args, FContext& Ctx, TSharedPtr<FJsonObject>& OutData, FString& OutError)
		{
			const FString Dir = GetStringArg(Args, TEXT("dir"), DefaultDataRoot);
			const TArray<FAssetCatalogEntry> Entries = AssetCatalog::ScanAssetEntries(Dir);

			TArray<TSharedPtr<FJsonValue>> Items;
			for (const FAssetCatalogEntry& Entry : Entries)
			{
				TSharedPtr<FJsonObject> Item = MakeShared<FJsonObject>();
				Item->SetStringField(TEXT("objectPath"), Entry.ObjectPath);
				Item->SetStringField(TEXT("relativeDir"), Entry.RelativeDir);
				Item->SetStringField(TEXT("name"), Entry.BaseName);
				Item->SetStringField(TEXT("kind"), Entry.Kind == EAssetCatalogKind::DataTable ? TEXT("DataTable") : TEXT("DataAsset"));
				Items.Add(MakeShared<FJsonValueObject>(Item));
			}

			OutData->SetStringField(TEXT("dir"), Dir);
			OutData->SetNumberField(TEXT("count"), Items.Num());
			OutData->SetArrayField(TEXT("assets"), Items);
			Ctx.Logs.Add(FString::Printf(TEXT("[list] %s 下 %d 个可操作资产"), *Dir, Items.Num()));
			return true;
		}

		// ── list_row_structs ────────────────────────────────────────────
		bool ToolListRowStructs(const TSharedPtr<FJsonObject>& Args, FContext& Ctx, TSharedPtr<FJsonObject>& OutData, FString& OutError)
		{
			const FString Filter = GetStringArg(Args, TEXT("filter"));
			int32 Limit = 200;
			{
				const FString LimitField(TEXT("limit"));
				int32 Requested = 0;
				if (Args.IsValid() && Args->TryGetNumberField(LimitField, Requested) && Requested > 0)
				{
					Limit = Requested;
				}
			}

			TArray<TSharedPtr<FJsonValue>> Items;
			for (TObjectIterator<UScriptStruct> It; It; ++It)
			{
				UScriptStruct* Struct = *It;
				if (!Struct || Struct == FTableRowBase::StaticStruct() || !Struct->IsChildOf(FTableRowBase::StaticStruct()))
				{
					continue;
				}

				const FString StructName = Struct->GetName();
				if (!Filter.IsEmpty() && !StructName.Contains(Filter, ESearchCase::IgnoreCase))
				{
					continue;
				}

				TSharedPtr<FJsonObject> Item = MakeShared<FJsonObject>();
				Item->SetStringField(TEXT("name"), StructName);
				Item->SetStringField(TEXT("path"), Struct->GetPathName());
				Item->SetStringField(TEXT("module"), Struct->GetOutermost() ? Struct->GetOutermost()->GetName() : FString());
				Items.Add(MakeShared<FJsonValueObject>(Item));

				if (Items.Num() >= Limit)
				{
					break;
				}
			}

			OutData->SetNumberField(TEXT("count"), Items.Num());
			OutData->SetArrayField(TEXT("rowStructs"), Items);
			return true;
		}

		// ── export_asset ────────────────────────────────────────────────
		bool ToolExportAsset(const TSharedPtr<FJsonObject>& Args, FContext& Ctx, TSharedPtr<FJsonObject>& OutData, FString& OutError)
		{
			const FString ObjectPath = GetStringArg(Args, TEXT("objectPath"));
			if (ObjectPath.IsEmpty())
			{
				OutError = TEXT("缺少 args.objectPath");
				return false;
			}

			// 默认全量导出：白名单过滤会裁掉未标 meta 的字段，改回去时这些字段会被清成默认值
			const bool bFilterMeta = GetBoolArg(Args, TEXT("filterMeta"), false);
			const bool bComments = GetBoolArg(Args, TEXT("comments"), false);

			UObject* Asset = LoadAssetObject(ObjectPath);
			if (!Asset)
			{
				OutError = FString::Printf(TEXT("资产加载失败: %s"), *ObjectPath);
				return false;
			}

			FAssetExportOptions Options;
			Options.bOnlyAllowExportToBackendMeta = bFilterMeta;
			Options.bIncludeComments = bComments;
			Options.bIncludeObjectMetadata = !bFilterMeta;

			FString Json;
			bool bOk = false;
			if (const UDataTable* DataTable = Cast<UDataTable>(Asset))
			{
				bOk = FAssetDataTableCodec::ExportDTAsJsonToString(DataTable, Json, Options);
			}
			else
			{
				bOk = FAssetObjectCodec::ExportObjectToJsonString(Asset, Json, true, Options);
			}

			if (!bOk)
			{
				OutError = FString::Printf(TEXT("导出失败: %s"), *ObjectPath);
				return false;
			}

			OutData->SetStringField(TEXT("objectPath"), ObjectPath);
			OutData->SetStringField(TEXT("json"), Json);
			Ctx.Logs.Add(FString::Printf(TEXT("[export] %s（%d 字符）"), *ObjectPath, Json.Len()));
			return true;
		}

		// ── import_asset ────────────────────────────────────────────────
		bool ToolImportAsset(const TSharedPtr<FJsonObject>& Args, FContext& Ctx, TSharedPtr<FJsonObject>& OutData, FString& OutError)
		{
			const FString ObjectPath = GetStringArg(Args, TEXT("objectPath"));
			const FString Json = GetStringArg(Args, TEXT("json"));
			if (ObjectPath.IsEmpty())
			{
				OutError = TEXT("缺少 args.objectPath");
				return false;
			}
			if (Json.IsEmpty())
			{
				OutError = TEXT("缺少 args.json");
				return false;
			}

			const bool bDryRun = GetBoolArg(Args, TEXT("dryRun"), false);
			const bool bAllowMissingFields = GetBoolArg(Args, TEXT("allowMissingFields"), false);
			const AgentVcs::ERiskPolicy Policy = AgentVcs::ParsePolicy(GetStringArg(Args, TEXT("vcsPolicy"), TEXT("warn")));

			UObject* Asset = LoadAssetObject(ObjectPath);
			if (!Asset)
			{
				OutError = FString::Printf(TEXT("资产加载失败: %s（若资产尚不存在，先调 create_datatable）"), *ObjectPath);
				return false;
			}

			const FString PackageName = Asset->GetOutermost()->GetName();

			// 版本控制门禁：任何时候都查，dryRun 只是不写盘
			AgentVcs::FStatus VcsStatus;
			AgentVcs::Query(PackageName, VcsStatus);
			Ctx.Vcs = VcsStatusToJson(VcsStatus);
			if (!bDryRun && !AgentVcs::Enforce(VcsStatus, Policy, PackageName, OutError, Ctx.Logs))
			{
				return false;
			}

			UDataTable* DataTable = Cast<UDataTable>(Asset);

			// ── dryRun：只做校验与差异摘要，完全不触碰资产内存 ──
			if (bDryRun)
			{
				TSharedPtr<FJsonObject> Report = MakeShared<FJsonObject>();
				Report->SetStringField(TEXT("objectPath"), ObjectPath);
				Report->SetBoolField(TEXT("dryRun"), true);
				Report->SetBoolField(TEXT("hasVcsRisk"), VcsStatus.HasRisk());

				if (!DataTable)
				{
					// DataAsset 无法做行级差异，只报告可解析性
					FString ProbeError;
					TSharedPtr<FJsonObject> Probe;
					const TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(Json);
					const bool bParsed = FJsonSerializer::Deserialize(Reader, Probe) && Probe.IsValid();
					Report->SetStringField(TEXT("kind"), TEXT("DataAsset"));
					Report->SetBoolField(TEXT("jsonValid"), bParsed);
					if (!bParsed)
					{
						Report->SetStringField(TEXT("problem"), TEXT("JSON 解析失败"));
					}
					OutData->SetObjectField(TEXT("report"), Report);
					return true;
				}

				// 门禁：字段完整性（与批量导入同一判定）
				const FString TempDir = FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("AgentBridge"));
				IFileManager::Get().MakeDirectory(*TempDir, true);
				const FString TempFile = FPaths::Combine(TempDir, FGuid::NewGuid().ToString() + TEXT(".json"));
				if (!FFileHelper::SaveStringToFile(Json, *TempFile, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
				{
					OutError = FString::Printf(TEXT("临时文件写入失败: %s"), *TempFile);
					return false;
				}

				TArray<FString> MissingFields;
				const bool bMissing = AssetMigration::DetectMissingImportFields(TempFile, DataTable, MissingFields);
				IFileManager::Get().Delete(*TempFile);

				TArray<TSharedPtr<FJsonValue>> MissingValues;
				for (const FString& Field : MissingFields)
				{
					MissingValues.Add(MakeShared<FJsonValueString>(Field));
				}
				Report->SetStringField(TEXT("kind"), TEXT("DataTable"));
				Report->SetBoolField(TEXT("missingFieldsBlocking"), bMissing && !bAllowMissingFields);
				Report->SetArrayField(TEXT("missingFields"), MissingValues);

				// 行级差异：新增 / 删除 / 内容变化
				FString CurrentJson;
				FAssetExportOptions FullOptions;
				FullOptions.bOnlyAllowExportToBackendMeta = false;
				FullOptions.bIncludeObjectMetadata = true;

				TMap<FString, TSharedPtr<FJsonObject>> CurrentRows;
				TMap<FString, TSharedPtr<FJsonObject>> IncomingRows;
				FString RowError;

				if (!FAssetDataTableCodec::ExportDTAsJsonToString(DataTable, CurrentJson, FullOptions)
					|| !ExtractRows(CurrentJson, CurrentRows, RowError))
				{
					OutError = FString::Printf(TEXT("读取当前表内容失败: %s"), *RowError);
					return false;
				}
				if (!ExtractRows(Json, IncomingRows, RowError))
				{
					OutError = RowError;
					return false;
				}

				TArray<FString> Added;
				TArray<FString> Removed;
				TArray<FString> Modified;
				for (const TPair<FString, TSharedPtr<FJsonObject>>& Pair : IncomingRows)
				{
					const TSharedPtr<FJsonObject>* Existing = CurrentRows.Find(Pair.Key);
					if (!Existing)
					{
						Added.Add(Pair.Key);
					}
					else if (!RowsEqual(Pair.Value, *Existing))
					{
						Modified.Add(Pair.Key);
					}
				}
				for (const TPair<FString, TSharedPtr<FJsonObject>>& Pair : CurrentRows)
				{
					if (!IncomingRows.Contains(Pair.Key))
					{
						Removed.Add(Pair.Key);
					}
				}

				auto ToArray = [](const TArray<FString>& Names)
				{
					TArray<TSharedPtr<FJsonValue>> Values;
					for (const FString& Name : Names)
					{
						Values.Add(MakeShared<FJsonValueString>(Name));
					}
					return Values;
				};

				Report->SetNumberField(TEXT("currentRowCount"), CurrentRows.Num());
				Report->SetNumberField(TEXT("incomingRowCount"), IncomingRows.Num());
				Report->SetArrayField(TEXT("addedRows"), ToArray(Added));
				Report->SetArrayField(TEXT("removedRows"), ToArray(Removed));
				Report->SetArrayField(TEXT("modifiedRows"), ToArray(Modified));

				OutData->SetObjectField(TEXT("report"), Report);
				Ctx.Logs.Add(FString::Printf(TEXT("[dryRun] 新增 %d / 删除 %d / 修改 %d 行"), Added.Num(), Removed.Num(), Modified.Num()));
				return true;
			}

			// ── 实际写入 ──
			if (!DataTable)
			{
				if (!FAssetObjectCodec::ImportObjectFromJsonString(Asset, Json))
				{
					OutError = FString::Printf(TEXT("DataAsset 导入失败: %s"), *ObjectPath);
					return false;
				}
				Asset->MarkPackageDirty();
				const bool bSaved = SavePackagesNow({ Asset->GetPackage() }, Ctx.Logs);
				OutData->SetBoolField(TEXT("changed"), true);
				OutData->SetBoolField(TEXT("saved"), bSaved);
				return true;
			}

			const FString TempDir = FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("AgentBridge"));
			IFileManager::Get().MakeDirectory(*TempDir, true);
			const FString TempFile = FPaths::Combine(TempDir, FGuid::NewGuid().ToString() + TEXT(".json"));

			if (!FFileHelper::SaveStringToFile(Json, *TempFile, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
			{
				OutError = FString::Printf(TEXT("临时文件写入失败: %s"), *TempFile);
				return false;
			}

			TArray<FString> MissingFields;
			if (AssetMigration::DetectMissingImportFields(TempFile, DataTable, MissingFields) && !bAllowMissingFields)
			{
				IFileManager::Get().Delete(*TempFile);
				OutError = FString::Printf(
					TEXT("导入被门禁拦截：JSON 相比源表缺少 %d 个字段（%s）。确认无误可传 allowMissingFields=true，缺失字段会被清为默认值。"),
					MissingFields.Num(), *FString::Join(MissingFields, TEXT(", ")));
				return false;
			}

			FString BeforeJson;
			const bool bHasSnapshot = FAssetDataTableCodec::ExportDTAsJsonToString(DataTable, BeforeJson);

			const bool bImported = FAssetDataTableCodec::ImportDTFromJson(DataTable, TempFile);
			IFileManager::Get().Delete(*TempFile);

			if (!bImported)
			{
				OutError = FString::Printf(TEXT("导入失败: %s（数据格式不匹配，或表结构已变化）"), *ObjectPath);
				return false;
			}

			bool bChanged = true;
			if (bHasSnapshot)
			{
				FString AfterJson;
				bChanged = !(FAssetDataTableCodec::ExportDTAsJsonToString(DataTable, AfterJson) && AfterJson == BeforeJson);
			}

			if (!bChanged)
			{
				Ctx.Logs.Add(FString::Printf(TEXT("[import] 内容未变化，跳过保存（不 checkout）: %s"), *ObjectPath));
				OutData->SetBoolField(TEXT("changed"), false);
				OutData->SetBoolField(TEXT("saved"), false);
				return true;
			}

			DataTable->MarkPackageDirty();
			const bool bSaved = SavePackagesNow({ DataTable->GetPackage() }, Ctx.Logs);

			int32 RowCount = 0;
			for (const TPair<FName, uint8*>& Row : DataTable->GetRowMap())
			{
				++RowCount;
			}

			OutData->SetBoolField(TEXT("changed"), true);
			OutData->SetBoolField(TEXT("saved"), bSaved);
			OutData->SetNumberField(TEXT("rowCount"), RowCount);
			Ctx.Logs.Add(FString::Printf(TEXT("[import] 完成: %s（%d 行）"), *ObjectPath, RowCount));
			return true;
		}

		// ── create_asset ────────────────────────────────────────────────
		/**
		 * 新建资产：DataTable / DataAsset / Blueprint。
		 *
		 * 存在的理由：AI 写完 C++ 类型（USTRUCT / UCLASS）但没有对应 .uasset 时，
		 * 只能靠编辑器手动右键创建，agent 自己闭环不了。
		 *
		 * 硬约束：新增 USTRUCT/UCLASS 的反射信息只能由 UHT 生成，Live Coding 不会带入当前进程。
		 * 因此本工具只负责"类型已在、资产不在"这一半，类型缺失时必须给出可操作的错误信息，
		 * 否则 agent 会反复重试同一个调用。
		 */
		bool ToolCreateAsset(const TSharedPtr<FJsonObject>& Args, FContext& Ctx, TSharedPtr<FJsonObject>& OutData, FString& OutError)
		{
			FString AssetPath = GetStringArg(Args, TEXT("assetPath"));
			const FString AssetType = GetStringArg(Args, TEXT("assetType"), TEXT("DataTable"));
			const FString RowStructName = GetStringArg(Args, TEXT("rowStruct"));
			const FString RowsJson = GetStringArg(Args, TEXT("rowsJson"));
			const FString AssetClassName = GetStringArg(Args, TEXT("assetClass"));
			const FString PropertiesJson = GetStringArg(Args, TEXT("json"));
			const FString OnExisting = GetStringArg(Args, TEXT("onExisting"), TEXT("fail"));
			const bool bDryRun = GetBoolArg(Args, TEXT("dryRun"), false);
			const AgentVcs::ERiskPolicy Policy = AgentVcs::ParsePolicy(GetStringArg(Args, TEXT("vcsPolicy"), TEXT("warn")));

			if (AssetPath.IsEmpty())
			{
				OutError = TEXT("缺少 args.assetPath（长包路径，如 /Game/Data/DT_Foo）");
				return false;
			}

			AssetPath.ReplaceInline(TEXT(".uasset"), TEXT(""));
			const FString AssetName = FPackageName::GetLongPackageAssetName(AssetPath);
			if (AssetName.IsEmpty() || !AssetPath.StartsWith(TEXT("/")))
			{
				OutError = FString::Printf(TEXT("assetPath 必须是长包路径（以 / 开头）：%s"), *AssetPath);
				return false;
			}

			const FString ObjectPath = AssetPath + TEXT(".") + AssetName;

			// 类型分派：先定下"要造什么"，再走各自的校验/创建路径。
			// 之所以先分派再解析包：DataTable 认 USTRUCT 行结构，DataAsset 认 UCLASS 实例，
			// Blueprint 认父类，三者的参数与错误完全不同，混在一起会互相污染。
			enum class ECreateKind : uint8
			{
				DataTable,
				DataAsset,
				Blueprint,
			};

			ECreateKind Kind = ECreateKind::DataTable;
			if (AssetType.Equals(TEXT("DataTable"), ESearchCase::IgnoreCase))
			{
				Kind = ECreateKind::DataTable;
			}
			else if (AssetType.Equals(TEXT("DataAsset"), ESearchCase::IgnoreCase))
			{
				Kind = ECreateKind::DataAsset;
			}
			else if (AssetType.Equals(TEXT("Blueprint"), ESearchCase::IgnoreCase))
			{
				Kind = ECreateKind::Blueprint;
			}
			else
			{
				OutError = FString::Printf(TEXT("未知 assetType「%s」（支持 DataTable / DataAsset / Blueprint）"), *AssetType);
				return false;
			}

			// ── 类型解析与校验（失败要给出"下一步做什么"，而不是只说找不到）──
			UScriptStruct* RowStruct = nullptr;
			UClass* TargetClass = nullptr;

			if (Kind == ECreateKind::DataTable)
			{
				if (RowStructName.IsEmpty())
				{
					OutError = TEXT("缺少 args.rowStruct（如 FFooRow）；assetType=DataTable 时行结构是必填的");
					return false;
				}

				RowStruct = ResolveRowStruct(RowStructName);
				if (!RowStruct)
				{
					OutError = FString::Printf(
						TEXT("找不到行结构「%s」。若这是新写的 C++ 结构，必须先完成 UHT 编译并重启编辑器")
						TEXT("（Live Coding 不会把新增 USTRUCT 的反射信息带入当前进程）；若结构已存在，可传完整路径 /Script/模块名.%s"),
						*RowStructName, *RowStructName);
					return false;
				}
				if (!RowStruct->IsChildOf(FTableRowBase::StaticStruct()))
				{
					OutError = FString::Printf(TEXT("「%s」不是 FTableRowBase 派生结构，不能作为 DataTable 行结构"), *RowStructName);
					return false;
				}
			}
			else
			{
				if (AssetClassName.IsEmpty())
				{
					OutError = FString::Printf(
						TEXT("缺少 args.assetClass：assetType=%s 时必须指定要实例化的类（短名如 MyDataAsset，或完整路径 /Script/模块名.MyDataAsset）"),
						*AssetType);
					return false;
				}

				TargetClass = ResolveClass(AssetClassName);
				if (!TargetClass)
				{
					OutError = FString::Printf(
						TEXT("找不到类「%s」。若这是新写的 C++ 类，必须先完成 UHT 编译并重启编辑器")
						TEXT("（Live Coding 不会把新增 UCLASS 的反射信息带入当前进程）；若类已存在，可传完整路径 /Script/模块名.%s"),
						*AssetClassName, *AssetClassName);
					return false;
				}

				if (Kind == ECreateKind::DataAsset && !TargetClass->IsChildOf(UDataAsset::StaticClass()))
				{
					OutError = FString::Printf(TEXT("「%s」不是 UDataAsset 派生类，不能作为 DataAsset 资产"), *AssetClassName);
					return false;
				}
				if (Kind == ECreateKind::Blueprint && TargetClass->HasAnyClassFlags(CLASS_Abstract))
				{
					OutError = FString::Printf(TEXT("「%s」是抽象类，不能作为蓝图父类"), *AssetClassName);
					return false;
				}
			}

			// ── 已有资产处理 ──
			UPackage* Package = FindPackage(nullptr, *AssetPath);
			UObject* Existing = Package ? StaticFindObject(UObject::StaticClass(), Package, *AssetName) : nullptr;
			if (!Existing)
			{
				Existing = LoadObject<UObject>(nullptr, *ObjectPath);
			}

			if (Existing && OnExisting.Equals(TEXT("fail"), ESearchCase::IgnoreCase))
			{
				OutError = FString::Printf(TEXT("资产已存在: %s（如需复用/覆盖，传 onExisting=reuse）"), *ObjectPath);
				return false;
			}

			AgentVcs::FStatus VcsStatus;
			if (Existing)
			{
				AgentVcs::Query(Package ? Package->GetName() : AssetPath, VcsStatus);
				Ctx.Vcs = VcsStatusToJson(VcsStatus);
				if (!bDryRun && !AgentVcs::Enforce(VcsStatus, Policy, Package ? Package->GetName() : AssetPath, OutError, Ctx.Logs))
				{
					return false;
				}
			}

			if (bDryRun)
			{
				TSharedPtr<FJsonObject> Report = MakeShared<FJsonObject>();
				Report->SetStringField(TEXT("objectPath"), ObjectPath);
				Report->SetStringField(TEXT("assetType"), AssetType);
				if (RowStruct)
				{
					Report->SetStringField(TEXT("rowStruct"), RowStruct->GetPathName());
				}
				if (TargetClass)
				{
					Report->SetStringField(TEXT("assetClass"), TargetClass->GetPathName());
				}
				Report->SetBoolField(TEXT("willCreate"), Existing == nullptr);
				Report->SetBoolField(TEXT("hasVcsRisk"), VcsStatus.HasRisk());
				Report->SetBoolField(TEXT("rowsProvided"), !RowsJson.IsEmpty());
				Report->SetBoolField(TEXT("propertiesProvided"), !PropertiesJson.IsEmpty());
				OutData->SetObjectField(TEXT("report"), Report);
				return true;
			}

			if (!Package)
			{
				Package = CreatePackage(*AssetPath);
			}
			if (!Package)
			{
				OutError = FString::Printf(TEXT("创建包失败: %s"), *AssetPath);
				return false;
			}

			bool bCreated = false;
			UObject* Asset = Existing;

			switch (Kind)
			{
			case ECreateKind::DataTable:
			{
				UDataTable* DataTable = Cast<UDataTable>(Existing);
				if (Existing && !DataTable)
				{
					OutError = FString::Printf(TEXT("%s 已存在且不是 DataTable（实际类型 %s）"), *ObjectPath, *Existing->GetClass()->GetName());
					return false;
				}

				if (!DataTable)
				{
					DataTable = NewObject<UDataTable>(Package, FName(*AssetName), RF_Public | RF_Standalone | RF_Transactional);
					if (!DataTable)
					{
						OutError = FString::Printf(TEXT("创建 UDataTable 失败: %s"), *AssetPath);
						return false;
					}
					bCreated = true;
					Ctx.Logs.Add(FString::Printf(TEXT("[create] 已创建 DataTable 资产: %s"), *ObjectPath));
				}

				const bool bRowStructChanged = DataTable->GetRowStruct() != RowStruct;
				if (bRowStructChanged)
				{
					DataTable->EmptyTable();
					DataTable->RowStruct = RowStruct;
					Ctx.Logs.Add(FString::Printf(TEXT("[create] RowStruct = %s"), *RowStruct->GetName()));
				}

				if (!RowsJson.IsEmpty())
				{
					const TArray<FString> Problems = DataTable->CreateTableFromJSONString(RowsJson);
					for (const FString& Problem : Problems)
					{
						Ctx.Logs.Add(FString::Printf(TEXT("[create] 行数据问题: %s"), *Problem));
					}
				}

				Asset = DataTable;

				OutData->SetStringField(TEXT("rowStruct"), RowStruct->GetPathName());
				OutData->SetBoolField(TEXT("rowStructChanged"), bRowStructChanged);
				break;
			}

			case ECreateKind::DataAsset:
			{
				UObject* DataAsset = Existing;
				if (Existing && !Existing->IsA(TargetClass))
				{
					OutError = FString::Printf(TEXT("%s 已存在且不是 %s 的实例（实际类型 %s）"),
						*ObjectPath, *TargetClass->GetName(), *Existing->GetClass()->GetName());
					return false;
				}

				if (!DataAsset)
				{
					DataAsset = NewObject<UObject>(Package, TargetClass, FName(*AssetName), RF_Public | RF_Standalone | RF_Transactional);
					if (!DataAsset)
					{
						OutError = FString::Printf(TEXT("创建 %s 实例失败: %s"), *TargetClass->GetName(), *AssetPath);
						return false;
					}
					bCreated = true;
					Ctx.Logs.Add(FString::Printf(TEXT("[create] 已创建 DataAsset 资产: %s (%s)"), *ObjectPath, *TargetClass->GetName()));
				}

				// 可选的初始属性：复用对象反序列化路径，保证与 import_asset 的语义一致
				if (!PropertiesJson.IsEmpty() && !FAssetObjectCodec::ImportObjectFromJsonString(DataAsset, PropertiesJson))
				{
					OutError = FString::Printf(TEXT("写入初始属性失败（json 格式应为 {\"Properties\":{...}}）: %s"), *ObjectPath);
					return false;
				}

				Asset = DataAsset;
				OutData->SetStringField(TEXT("assetClass"), TargetClass->GetPathName());
				break;
			}

			case ECreateKind::Blueprint:
			{
				UBlueprint* Blueprint = Cast<UBlueprint>(Existing);
				if (Existing && !Blueprint)
				{
					OutError = FString::Printf(TEXT("%s 已存在且不是蓝图资产（实际类型 %s）"), *ObjectPath, *Existing->GetClass()->GetName());
					return false;
				}

				if (!Blueprint)
				{
					// 蓝图类型：父类是 UserWidget 系用 WidgetBlueprint，其余用普通 Blueprint
					const bool bWidget = TargetClass->IsChildOf(UUserWidget::StaticClass());
					TSubclassOf<UBlueprint> BlueprintClassType = bWidget ? UWidgetBlueprint::StaticClass() : UBlueprint::StaticClass();
					TSubclassOf<UBlueprintGeneratedClass> GeneratedClassType = bWidget
						? UWidgetBlueprintGeneratedClass::StaticClass()
						: UBlueprintGeneratedClass::StaticClass();

					Blueprint = FKismetEditorUtilities::CreateBlueprint(
						TargetClass, Package, FName(*AssetName), EBlueprintType::BPTYPE_Normal,
						BlueprintClassType, GeneratedClassType, FName("AgentBridge"));
					if (!Blueprint)
					{
						OutError = FString::Printf(TEXT("创建蓝图失败: %s（父类 %s）"), *AssetPath, *TargetClass->GetPathName());
						return false;
					}
					bCreated = true;
					Ctx.Logs.Add(FString::Printf(TEXT("[create] 已创建蓝图资产: %s (父类 %s)"), *ObjectPath, *TargetClass->GetName()));
				}

				Asset = Blueprint;
				OutData->SetStringField(TEXT("assetClass"), TargetClass->GetPathName());
				OutData->SetStringField(TEXT("generatedClass"),
					Blueprint->GeneratedClass ? Blueprint->GeneratedClass->GetPathName() : FString());
				break;
			}
			}

			if (bCreated && Asset)
			{
				FAssetRegistryModule& AssetRegistryModule = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry"));
				AssetRegistryModule.Get().AssetCreated(Asset);
			}

			Package->MarkPackageDirty();
			const bool bSaved = SavePackagesNow({ Package }, Ctx.Logs);

			OutData->SetStringField(TEXT("objectPath"), ObjectPath);
			OutData->SetStringField(TEXT("assetType"), AssetType);
			OutData->SetBoolField(TEXT("created"), bCreated);
			OutData->SetBoolField(TEXT("saved"), bSaved);
			if (const UDataTable* DataTable = Cast<UDataTable>(Asset))
			{
				int32 RowCount = 0;
				for (const TPair<FName, uint8*>& Row : DataTable->GetRowMap())
				{
					++RowCount;
				}
				OutData->SetNumberField(TEXT("rowCount"), RowCount);
			}
			return true;
		}

		// ── batch ───────────────────────────────────────────────────────
		/**
		 * 把多个 tool 打包进一次调用。
		 *
		 * 离线时这是刚需：启动一次引擎要几十秒到几分钟，逐条小改的代价全在启动上。
		 * 刻意不允许嵌套 batch —— 递归会放大失败面且难以定位。
		 */
		bool DispatchTool(const FString& Tool, const TSharedPtr<FJsonObject>& Args, FContext& Ctx, TSharedPtr<FJsonObject>& OutData, FString& OutError);

		bool ToolBatch(const TSharedPtr<FJsonObject>& Args, FContext& Ctx, TSharedPtr<FJsonObject>& OutData, FString& OutError)
		{
			const TArray<TSharedPtr<FJsonValue>>* Calls = nullptr;
			const FString CallsField(TEXT("calls"));
			if (!Args.IsValid() || !Args->TryGetArrayField(CallsField, Calls) || !Calls || Calls->Num() == 0)
			{
				OutError = TEXT("缺少 args.calls 数组");
				return false;
			}

			const bool bStopOnError = GetBoolArg(Args, TEXT("stopOnError"), true);

			TArray<TSharedPtr<FJsonValue>> Results;
			bool bAllOk = true;
			// 失败子调用的摘要。必须收集起来：batch 整体失败时若只回一句"未知错误"，
			// 调用方既不知道哪一步挂了、也不知道前面几步已经成功（批量场景下这信息是必需的）。
			TArray<FString> Failures;

			for (const TSharedPtr<FJsonValue>& CallValue : *Calls)
			{
				const TSharedPtr<FJsonObject>* CallObject = nullptr;
				if (!CallValue.IsValid() || !CallValue->TryGetObject(CallObject) || !CallObject || !CallObject->IsValid())
				{
					continue;
				}

				const FString SubTool = GetStringArg(*CallObject, TEXT("tool"));
				if (SubTool.Equals(TEXT("batch"), ESearchCase::IgnoreCase))
				{
					OutError = TEXT("batch 不允许嵌套");
					return false;
				}

				TSharedPtr<FJsonObject> SubArgs = GetObjectArg(*CallObject, TEXT("args"));
				TSharedPtr<FJsonObject> SubData = MakeShared<FJsonObject>();
				FString SubError;
				FContext SubContext;

				const bool bSubOk = DispatchTool(SubTool, SubArgs, SubContext, SubData, SubError);

				TSharedPtr<FJsonObject> Entry = MakeShared<FJsonObject>();
				Entry->SetStringField(TEXT("tool"), SubTool);
				Entry->SetBoolField(TEXT("ok"), bSubOk);
				if (bSubOk)
				{
					Entry->SetObjectField(TEXT("data"), SubData);
				}
				else
				{
					Entry->SetStringField(TEXT("error"), SubError);
				}
				if (SubContext.Vcs.IsValid())
				{
					Entry->SetObjectField(TEXT("vcs"), SubContext.Vcs);
				}

				TArray<TSharedPtr<FJsonValue>> SubLogs;
				for (const FString& Line : SubContext.Logs)
				{
					SubLogs.Add(MakeShared<FJsonValueString>(Line));
				}
				Entry->SetArrayField(TEXT("logs"), SubLogs);

				Results.Add(MakeShared<FJsonValueObject>(Entry));

				if (!bSubOk)
				{
					bAllOk = false;
					Failures.Add(FString::Printf(TEXT("%s: %s"), *SubTool, SubError.IsEmpty() ? TEXT("未知错误") : *SubError));
					if (bStopOnError)
					{
						break;
					}
				}
			}

			OutData->SetArrayField(TEXT("results"), Results);
			OutData->SetNumberField(TEXT("count"), Results.Num());
			if (!bAllOk)
			{
				// 失败信息走 error 字段（信封约定），但子结果仍留在 data.results 里，
				// 调用方据此知道"哪几步成功了"——批量场景下部分成功比整体失败更有用。
				OutError = FString::Printf(TEXT("%d/%d 个调用失败：%s"),
					Failures.Num(), Results.Num(), *FString::Join(Failures, TEXT("；")));
			}
			return bAllOk;
		}

		// ── export_widget_tree ──────────────────────────────────────────
		//
		// UMG 布局有一半不在代码里：锚点、槽位对齐、内边距、行列，以及"控件名是否等于 BindWidget 属性名"。
		// 改 UI 逻辑时缺了这半边，只能靠猜或截屏，所以单独给一个导出。
		bool ToolExportWidgetTree(const TSharedPtr<FJsonObject>& Args, FContext& Ctx, TSharedPtr<FJsonObject>& OutData, FString& OutError)
		{
			const FString ObjectPath = GetStringArg(Args, TEXT("objectPath"));
			if (ObjectPath.IsEmpty())
			{
				OutError = TEXT("缺少 args.objectPath（WBP 路径 /Game/UI/WBP_Foo.WBP_Foo，或含 WBP 的目录 /Game/UI）");
				return false;
			}

			AgentWidgetTree::FExportOptions Options;
			Options.bIncludeBindings = GetBoolArg(Args, TEXT("includeBindings"), true);
			Options.bIncludeStyle = GetBoolArg(Args, TEXT("includeStyle"), true);
			Options.bIncludeSlot = GetBoolArg(Args, TEXT("includeSlot"), true);
			Options.bIncludeOutline = GetBoolArg(Args, TEXT("includeOutline"), true);

			int32 MaxDepth = 0;
			if (Args.IsValid() && Args->TryGetNumberField(TEXT("maxDepth"), MaxDepth) && MaxDepth > 0)
			{
				Options.MaxDepth = MaxDepth;
			}
			int32 Limit = 0;
			if (Args.IsValid() && Args->TryGetNumberField(TEXT("limit"), Limit) && Limit > 0)
			{
				Options.Limit = Limit;
			}

			// 带 "." 视为单资产路径，否则按目录处理：避免"传了目录却去 LoadObject"这种含糊失败。
			const bool bOk = ObjectPath.Contains(TEXT("."))
				                 ? AgentWidgetTree::ExportWidgetBlueprint(ObjectPath, Options, OutData, OutError)
				                 : AgentWidgetTree::ExportWidgetBlueprintsUnder(ObjectPath, Options, OutData, OutError);
			if (!bOk)
			{
				return false;
			}

			int32 WidgetCount = 0;
			OutData->TryGetNumberField(TEXT("widgetCount"), WidgetCount);
			if (WidgetCount > 0)
			{
				Ctx.Logs.Add(FString::Printf(TEXT("[widget] %s：%d 个控件"), *ObjectPath, WidgetCount));
			}
			else
			{
				int32 ExportedCount = 0;
				OutData->TryGetNumberField(TEXT("exportedCount"), ExportedCount);
				Ctx.Logs.Add(FString::Printf(TEXT("[widget] %s：导出 %d 个 WBP"), *ObjectPath, ExportedCount));
			}
			return true;
		}

		// ── UMG 写侧 ────────────────────────────────────────────────────
		//
		// 这一组工具解决的是"蓝图只放布局、逻辑写 C++/Lua"这条链路上的断点：
		// 之前只能读（export_widget_tree），建 WBP 与搭布局必须开设计器手点。
		//
		// 三条贯穿始终的约定：
		//  1. 结构型写入默认 dryRun=true —— 它与 import_asset 一样属于"改资产结构"，
		//     静默实写一次错误的树，比多一次往返贵得多。
		//  2. 先编译、编译通过才落盘。编译失败时磁盘资产保持原样，不需要回滚机制。
		//  3. BindWidget 契约在写入后、落盘前校验：名字对不上时运行期是 nullptr 而编辑器不报错。

		void PutWarnings(const TArray<FString>& Warnings, TSharedPtr<FJsonObject>& OutData)
		{
			if (!OutData.IsValid() || Warnings.Num() == 0)
			{
				return;
			}
			TArray<TSharedPtr<FJsonValue>> Array;
			Array.Reserve(Warnings.Num());
			for (const FString& Warning : Warnings)
			{
				Array.Add(MakeShared<FJsonValueString>(Warning));
			}
			OutData->SetArrayField(TEXT("warnings"), Array);
		}

		// ── create_widget_blueprint ─────────────────────────────────────
		bool ToolCreateWidgetBlueprint(const TSharedPtr<FJsonObject>& Args, FContext& Ctx, TSharedPtr<FJsonObject>& OutData, FString& OutError)
		{
			const FString RawPath = GetStringArg(Args, TEXT("assetPath"));
			if (RawPath.IsEmpty())
			{
				OutError = TEXT("缺少 args.assetPath（长包路径，如 /Game/UI/WBP_Inventory）");
				return false;
			}

			FString AssetPath = RawPath;
			AssetPath.ReplaceInline(TEXT(".uasset"), TEXT(""));
			const FString AssetName = FPackageName::GetLongPackageAssetName(AssetPath);
			if (AssetName.IsEmpty() || !AssetPath.StartsWith(TEXT("/")))
			{
				OutError = FString::Printf(TEXT("assetPath 必须是长包路径（以 / 开头）：%s"), *RawPath);
				return false;
			}
			const FString ObjectPath = AssetPath + TEXT(".") + AssetName;

			const FString ParentClassName = GetStringArg(Args, TEXT("parentClass"));
			if (ParentClassName.IsEmpty())
			{
				OutError = TEXT("缺少 args.parentClass（UUserWidget 派生的 C++ 类或蓝图生成类）");
				return false;
			}
			UClass* ParentClass = ResolveClass(ParentClassName);
			if (!ParentClass)
			{
				OutError = FString::Printf(
					TEXT("找不到父类「%s」。若是新写的 C++ 类，必须先完成 UHT 编译并重启编辑器")
					TEXT("（Live Coding 不会把新增 UCLASS 的反射信息带入当前进程）"), *ParentClassName);
				return false;
			}
			if (!ParentClass->IsChildOf(UUserWidget::StaticClass()))
			{
				OutError = FString::Printf(TEXT("「%s」不是 UUserWidget 派生类，不能作为 WidgetBlueprint 父类"),
					*ParentClass->GetName());
				return false;
			}
			if (ParentClass->HasAnyClassFlags(CLASS_Abstract))
			{
				OutError = FString::Printf(TEXT("「%s」是抽象类，不能作为蓝图父类"), *ParentClass->GetName());
				return false;
			}

			TSubclassOf<UWidget> RootPanelClass;
			const FString RootPanelName = GetStringArg(Args, TEXT("rootPanel"));
			if (!RootPanelName.IsEmpty())
			{
				FString ClassError;
				if (!AgentWidgetTreeWriter::ResolveWidgetClass(RootPanelName, RootPanelClass, ClassError))
				{
					OutError = ClassError;
					return false;
				}
				if (!RootPanelClass->IsChildOf(UPanelWidget::StaticClass()))
				{
					OutError = FString::Printf(TEXT("rootPanel「%s」不是容器控件（需 UPanelWidget 派生，如 CanvasPanel）"),
						*RootPanelClass->GetName());
					return false;
				}
			}

			const FString OnExisting = GetStringArg(Args, TEXT("onExisting"), TEXT("fail"));
			const bool bDryRun = GetBoolArg(Args, TEXT("dryRun"), false);
			const bool bSave = GetBoolArg(Args, TEXT("save"), true);
			const bool bCompile = GetBoolArg(Args, TEXT("compile"), true);
			const AgentVcs::ERiskPolicy Policy = AgentVcs::ParsePolicy(GetStringArg(Args, TEXT("vcsPolicy"), TEXT("warn")));

			UPackage* Package = FindPackage(nullptr, *AssetPath);
			UObject* Existing = Package ? StaticFindObject(UObject::StaticClass(), Package, *AssetName) : nullptr;
			if (!Existing)
			{
				Existing = LoadObject<UObject>(nullptr, *ObjectPath);
			}
			if (Existing && OnExisting.Equals(TEXT("fail"), ESearchCase::IgnoreCase))
			{
				OutError = FString::Printf(TEXT("资产已存在: %s（要复用并继续改布局，传 onExisting=reuse）"), *ObjectPath);
				return false;
			}
			if (Existing && !Existing->IsA(UWidgetBlueprint::StaticClass()))
			{
				OutError = FString::Printf(TEXT("%s 已存在且不是 WidgetBlueprint（实际 %s）"),
					*ObjectPath, *Existing->GetClass()->GetName());
				return false;
			}

			AgentVcs::FStatus VcsStatus;
			AgentVcs::Query(Package ? Package->GetName() : AssetPath, VcsStatus);
			Ctx.Vcs = VcsStatusToJson(VcsStatus);

			if (bDryRun)
			{
				TSharedPtr<FJsonObject> Report = MakeShared<FJsonObject>();
				Report->SetStringField(TEXT("objectPath"), ObjectPath);
				Report->SetStringField(TEXT("parentClass"), ParentClass->GetPathName());
				Report->SetStringField(TEXT("rootPanel"),
					RootPanelClass ? RootPanelClass->GetName() : TEXT("(项目默认: CanvasPanel)"));
				Report->SetBoolField(TEXT("willCreate"), Existing == nullptr);
				Report->SetBoolField(TEXT("hasVcsRisk"), VcsStatus.HasRisk());
				OutData->SetObjectField(TEXT("report"), Report);
				return true;
			}

			if (!AgentVcs::Enforce(VcsStatus, Policy, Package ? Package->GetName() : AssetPath, OutError, Ctx.Logs))
			{
				return false;
			}

			if (!Package)
			{
				Package = CreatePackage(*AssetPath);
			}
			if (!Package)
			{
				OutError = FString::Printf(TEXT("创建包失败: %s"), *AssetPath);
				return false;
			}

			UWidgetBlueprint* Blueprint = Cast<UWidgetBlueprint>(Existing);
			bool bCreated = false;
			if (!Blueprint)
			{
				Blueprint = Cast<UWidgetBlueprint>(FKismetEditorUtilities::CreateBlueprint(
					ParentClass, Package, FName(*AssetName), EBlueprintType::BPTYPE_Normal,
					UWidgetBlueprint::StaticClass(), UWidgetBlueprintGeneratedClass::StaticClass(),
					FName("AgentBridge")));
				if (!Blueprint)
				{
					OutError = FString::Printf(TEXT("创建 WidgetBlueprint 失败: %s（父类 %s）"),
						*AssetPath, *ParentClass->GetPathName());
					return false;
				}
				bCreated = true;
				Ctx.Logs.Add(FString::Printf(TEXT("[widget] 已创建 %s（父类 %s）"), *ObjectPath, *ParentClass->GetName()));

				FAssetRegistryModule& AssetRegistryModule = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry"));
				AssetRegistryModule.Get().AssetCreated(Blueprint);
			}
			else if (Blueprint->ParentClass.Get() != ParentClass)
			{
				// 改父类会让既有 BindWidget 契约整体失效，不在本工具职责内
				OutError = FString::Printf(TEXT("%s 的父类是 %s，与请求的 %s 不同。改父类请用 create_asset 之外的手段"),
					*ObjectPath,
					Blueprint->ParentClass ? *Blueprint->ParentClass->GetName() : TEXT("(none)"),
					*ParentClass->GetName());
				return false;
			}

			FString RootName;
			FString RootError;
			if (!AgentWidgetTreeWriter::EnsureRootWidget(Blueprint, RootPanelClass, RootName, RootError))
			{
				OutError = RootError;
				return false;
			}

			TArray<FString> Warnings;
			TSharedPtr<FJsonObject> Bindings;
			AgentWidgetTreeWriter::ValidateBindings(Blueprint, Bindings, Warnings, RootError);

			TSharedPtr<FJsonObject> CompileReport;
			if (bCompile && !AgentWidgetTreeWriter::CompileWidgetBlueprint(Blueprint, CompileReport, OutError))
			{
				OutData->SetObjectField(TEXT("compile"), CompileReport);
				OutData->SetObjectField(TEXT("bindings"), Bindings);
				PutWarnings(Warnings, OutData);
				OutData->SetBoolField(TEXT("saved"), false);
				return false;
			}

			bool bSaved = false;
			if (bSave)
			{
				Package->MarkPackageDirty();
				bSaved = SavePackagesNow({ Package }, Ctx.Logs);
			}

			OutData->SetStringField(TEXT("objectPath"), ObjectPath);
			OutData->SetStringField(TEXT("parentClass"), ParentClass->GetPathName());
			OutData->SetStringField(TEXT("rootWidget"), RootName);
			OutData->SetBoolField(TEXT("created"), bCreated);
			OutData->SetBoolField(TEXT("compiled"), CompileReport.IsValid());
			OutData->SetBoolField(TEXT("saved"), bSaved);
			if (CompileReport.IsValid())
			{
				OutData->SetObjectField(TEXT("compile"), CompileReport);
			}
			if (Bindings.IsValid())
			{
				OutData->SetObjectField(TEXT("bindings"), Bindings);
			}
			PutWarnings(Warnings, OutData);
			return true;
		}

		// ── apply_widget_tree ───────────────────────────────────────────
		bool ToolApplyWidgetTree(const TSharedPtr<FJsonObject>& Args, FContext& Ctx, TSharedPtr<FJsonObject>& OutData, FString& OutError)
		{
			const FString ObjectPath = GetStringArg(Args, TEXT("objectPath"));
			if (ObjectPath.IsEmpty())
			{
				OutError = TEXT("缺少 args.objectPath（WBP 路径 /Game/UI/WBP_Foo.WBP_Foo）");
				return false;
			}

			const TSharedPtr<FJsonObject> TreeJson = GetObjectArg(Args, TEXT("tree"));
			if (!TreeJson.IsValid())
			{
				OutError = TEXT("缺少 args.tree（节点对象：{name, class, slot, props, children}）");
				return false;
			}

			const bool bReplace = GetStringArg(Args, TEXT("mode"), TEXT("merge")).Equals(TEXT("replace"), ESearchCase::IgnoreCase);
			const bool bPrune = GetBoolArg(Args, TEXT("prune"), false);
			const bool bDryRun = GetBoolArg(Args, TEXT("dryRun"), true);
			const bool bSave = GetBoolArg(Args, TEXT("save"), true);
			const bool bCompile = GetBoolArg(Args, TEXT("compile"), true);
			const FString Container = GetStringArg(Args, TEXT("container"));
			const AgentVcs::ERiskPolicy Policy = AgentVcs::ParsePolicy(GetStringArg(Args, TEXT("vcsPolicy"), TEXT("warn")));

			UWidgetBlueprint* Blueprint = AgentWidgetTreeWriter::LoadWidgetBlueprint(ObjectPath, OutError);
			if (!Blueprint)
			{
				return false;
			}

			TSharedPtr<AgentWidgetTreeWriter::FNodeSpec> Spec;
			if (!AgentWidgetTreeWriter::ParseNodeSpec(TreeJson, Spec, OutError))
			{
				return false;
			}

			TArray<FString> Warnings;
			if (bDryRun)
			{
				TSharedPtr<FJsonObject> Diff;
				if (!AgentWidgetTreeWriter::DiffTree(Blueprint, *Spec, bPrune, Diff, Warnings, OutError, Container))
				{
					return false;
				}
				OutData->SetBoolField(TEXT("applied"), false);
				OutData->SetObjectField(TEXT("diff"), Diff);
				PutWarnings(Warnings, OutData);
				OutData->SetBoolField(TEXT("saved"), false);
				Ctx.Logs.Add(TEXT("[widget] dryRun：只做差异比对，未改动资产"));
				return true;
			}

			UPackage* Package = Blueprint->GetPackage();
			AgentVcs::FStatus VcsStatus;
			AgentVcs::Query(Package->GetName(), VcsStatus);
			Ctx.Vcs = VcsStatusToJson(VcsStatus);
			if (!AgentVcs::Enforce(VcsStatus, Policy, Package->GetName(), OutError, Ctx.Logs))
			{
				return false;
			}

			FScopedTransaction Transaction(NSLOCTEXT("AgentBridge", "ApplyWidgetTree", "Agent: apply widget tree"));
			Blueprint->Modify();

			if (!AgentWidgetTreeWriter::ApplyTree(Blueprint, *Spec, bPrune, bReplace, Warnings, OutError, Container))
			{
				PutWarnings(Warnings, OutData);
				Ctx.Logs.Add(TEXT("[widget] 写入失败，资产内存已改动但未落盘"));
				return false;
			}

			TSharedPtr<FJsonObject> Bindings;
			FString BindingError;
			const bool bBindingsOk = AgentWidgetTreeWriter::ValidateBindings(Blueprint, Bindings, Warnings, BindingError);

			TSharedPtr<FJsonObject> CompileReport;
			FString CompileError;
			const bool bCompiled = bCompile ? AgentWidgetTreeWriter::CompileWidgetBlueprint(Blueprint, CompileReport, CompileError) : true;

			if (CompileReport.IsValid())
			{
				OutData->SetObjectField(TEXT("compile"), CompileReport);
			}
			if (Bindings.IsValid())
			{
				OutData->SetObjectField(TEXT("bindings"), Bindings);
			}
			PutWarnings(Warnings, OutData);
			OutData->SetBoolField(TEXT("applied"), true);

			if (!bBindingsOk || !bCompiled)
			{
				OutError = !bBindingsOk ? BindingError : CompileError;
				OutData->SetBoolField(TEXT("saved"), false);
				Ctx.Logs.Add(TEXT("[widget] 校验/编译未通过，未落盘（磁盘资产保持原样）"));
				return false;
			}

			bool bSaved = false;
			if (bSave)
			{
				Package->MarkPackageDirty();
				bSaved = SavePackagesNow({ Package }, Ctx.Logs);
			}
			OutData->SetBoolField(TEXT("saved"), bSaved);
			Ctx.Logs.Add(FString::Printf(TEXT("[widget] %s 已写入%s"), *ObjectPath, bSaved ? TEXT("并保存") : TEXT("（未保存）")));
			return true;
		}

		// ── add_widget ──────────────────────────────────────────────────
		bool ToolAddWidget(const TSharedPtr<FJsonObject>& Args, FContext& Ctx, TSharedPtr<FJsonObject>& OutData, FString& OutError)
		{
			const FString ObjectPath = GetStringArg(Args, TEXT("objectPath"));
			const FString Parent = GetStringArg(Args, TEXT("parent"));
			const FString Name = GetStringArg(Args, TEXT("name"));
			const FString ClassName = GetStringArg(Args, TEXT("class"));

			if (ObjectPath.IsEmpty() || Parent.IsEmpty() || Name.IsEmpty() || ClassName.IsEmpty())
			{
				OutError = TEXT("add_widget 需要 objectPath / parent / name / class 四个参数（parent 用 export_widget_tree 查）");
				return false;
			}

			// 折成一个只有单个子节点的 apply_widget_tree
			TSharedPtr<FJsonObject> Node = MakeShared<FJsonObject>();
			Node->SetStringField(TEXT("name"), Name);
			Node->SetStringField(TEXT("class"), ClassName);
			if (const TSharedPtr<FJsonObject> SlotSpec = GetObjectArg(Args, TEXT("slot")))
			{
				Node->SetObjectField(TEXT("slot"), SlotSpec);
			}
			if (const TSharedPtr<FJsonObject> PropsSpec = GetObjectArg(Args, TEXT("props")))
			{
				Node->SetObjectField(TEXT("props"), PropsSpec);
			}

			TArray<TSharedPtr<FJsonValue>> Children;
			Children.Add(MakeShared<FJsonValueObject>(Node));

			TSharedPtr<FJsonObject> Container = MakeShared<FJsonObject>();
			Container->SetStringField(TEXT("name"), Parent);
			Container->SetArrayField(TEXT("children"), Children);

			// 转发参数：容器固定为 parent，merge 语义，不 prune（只增不删）
			Args->SetObjectField(TEXT("tree"), Container);
			Args->SetStringField(TEXT("container"), Parent);
			Args->SetStringField(TEXT("mode"), TEXT("merge"));
			Args->SetBoolField(TEXT("prune"), false);

			if (!ToolApplyWidgetTree(Args, Ctx, OutData, OutError))
			{
				return false;
			}

			OutData->SetStringField(TEXT("widgetName"), Name);
			OutData->SetStringField(TEXT("parent"), Parent);
			return true;
		}

		// ── set_widget_property ─────────────────────────────────────────
		bool ToolSetWidgetProperty(const TSharedPtr<FJsonObject>& Args, FContext& Ctx, TSharedPtr<FJsonObject>& OutData, FString& OutError)
		{
			const FString ObjectPath = GetStringArg(Args, TEXT("objectPath"));
			const FString WidgetName = GetStringArg(Args, TEXT("widget"));
			if (ObjectPath.IsEmpty() || WidgetName.IsEmpty())
			{
				OutError = TEXT("set_widget_property 需要 objectPath 与 widget（控件名）");
				return false;
			}

			const TSharedPtr<FJsonObject> PropsSpec = GetObjectArg(Args, TEXT("props"));
			const TSharedPtr<FJsonObject> SlotSpec = GetObjectArg(Args, TEXT("slot"));
			if (!PropsSpec.IsValid() && !SlotSpec.IsValid())
			{
				OutError = TEXT("props 与 slot 至少给一个");
				return false;
			}

			const bool bDryRun = GetBoolArg(Args, TEXT("dryRun"), false);
			const bool bSave = GetBoolArg(Args, TEXT("save"), true);
			const bool bCompile = GetBoolArg(Args, TEXT("compile"), true);
			const AgentVcs::ERiskPolicy Policy = AgentVcs::ParsePolicy(GetStringArg(Args, TEXT("vcsPolicy"), TEXT("warn")));

			UWidgetBlueprint* Blueprint = AgentWidgetTreeWriter::LoadWidgetBlueprint(ObjectPath, OutError);
			if (!Blueprint)
			{
				return false;
			}

			if (bDryRun)
			{
				OutData->SetBoolField(TEXT("applied"), false);
				OutData->SetStringField(TEXT("widget"), WidgetName);
				OutData->SetNumberField(TEXT("propCount"), PropsSpec.IsValid() ? PropsSpec->Values.Num() : 0);
				OutData->SetNumberField(TEXT("slotFieldCount"), SlotSpec.IsValid() ? SlotSpec->Values.Num() : 0);
				return true;
			}

			UPackage* Package = Blueprint->GetPackage();
			AgentVcs::FStatus VcsStatus;
			AgentVcs::Query(Package->GetName(), VcsStatus);
			Ctx.Vcs = VcsStatusToJson(VcsStatus);
			if (!AgentVcs::Enforce(VcsStatus, Policy, Package->GetName(), OutError, Ctx.Logs))
			{
				return false;
			}

			FScopedTransaction Transaction(NSLOCTEXT("AgentBridge", "SetWidgetProperty", "Agent: set widget property"));
			Blueprint->Modify();

			TArray<FString> Warnings;
			if (!AgentWidgetTreeWriter::ApplyNodeAt(Blueprint, WidgetName, PropsSpec, SlotSpec, Warnings, OutError))
			{
				return false;
			}

			TSharedPtr<FJsonObject> CompileReport;
			FString CompileError;
			if (bCompile && !AgentWidgetTreeWriter::CompileWidgetBlueprint(Blueprint, CompileReport, CompileError))
			{
				if (CompileReport.IsValid())
				{
					OutData->SetObjectField(TEXT("compile"), CompileReport);
				}
				OutError = CompileError;
				OutData->SetBoolField(TEXT("saved"), false);
				return false;
			}

			bool bSaved = false;
			if (bSave)
			{
				Package->MarkPackageDirty();
				bSaved = SavePackagesNow({ Package }, Ctx.Logs);
			}

			OutData->SetBoolField(TEXT("applied"), true);
			OutData->SetBoolField(TEXT("saved"), bSaved);
			OutData->SetStringField(TEXT("widget"), WidgetName);
			if (CompileReport.IsValid())
			{
				OutData->SetObjectField(TEXT("compile"), CompileReport);
			}
			PutWarnings(Warnings, OutData);
			return true;
		}

		// ── compile_widget_blueprint ────────────────────────────────────
		bool ToolCompileWidgetBlueprint(const TSharedPtr<FJsonObject>& Args, FContext& Ctx, TSharedPtr<FJsonObject>& OutData, FString& OutError)
		{
			const FString ObjectPath = GetStringArg(Args, TEXT("objectPath"));
			if (ObjectPath.IsEmpty())
			{
				OutError = TEXT("缺少 args.objectPath");
				return false;
			}
			const bool bSave = GetBoolArg(Args, TEXT("save"), true);
			const AgentVcs::ERiskPolicy Policy = AgentVcs::ParsePolicy(GetStringArg(Args, TEXT("vcsPolicy"), TEXT("warn")));

			UWidgetBlueprint* Blueprint = AgentWidgetTreeWriter::LoadWidgetBlueprint(ObjectPath, OutError);
			if (!Blueprint)
			{
				return false;
			}

			TArray<FString> Warnings;
			TSharedPtr<FJsonObject> Bindings;
			FString BindingError;
			const bool bBindingsOk = AgentWidgetTreeWriter::ValidateBindings(Blueprint, Bindings, Warnings, BindingError);

			TSharedPtr<FJsonObject> CompileReport;
			FString CompileError;
			const bool bCompiled = AgentWidgetTreeWriter::CompileWidgetBlueprint(Blueprint, CompileReport, CompileError);

			if (Bindings.IsValid())
			{
				OutData->SetObjectField(TEXT("bindings"), Bindings);
			}
			if (CompileReport.IsValid())
			{
				OutData->SetObjectField(TEXT("compile"), CompileReport);
			}
			PutWarnings(Warnings, OutData);

			if (!bBindingsOk || !bCompiled)
			{
				OutError = !bBindingsOk ? BindingError : CompileError;
				OutData->SetBoolField(TEXT("saved"), false);
				return false;
			}

			bool bSaved = false;
			if (bSave)
			{
				UPackage* Package = Blueprint->GetPackage();
				AgentVcs::FStatus VcsStatus;
				AgentVcs::Query(Package->GetName(), VcsStatus);
				Ctx.Vcs = VcsStatusToJson(VcsStatus);
				if (!AgentVcs::Enforce(VcsStatus, Policy, Package->GetName(), OutError, Ctx.Logs))
				{
					return false;
				}
				Package->MarkPackageDirty();
				bSaved = SavePackagesNow({ Package }, Ctx.Logs);
			}
			OutData->SetBoolField(TEXT("saved"), bSaved);
			return true;
		}

		// ── find_blueprints ─────────────────────────────────────────────
		//
		// 按 C++ 类找派生蓝图（重点 WBP）。
		//
		// 为什么不用 FARFilter.ClassPaths 直接过滤：那个字段的语义是"资产自身所属类"，
		// 而蓝图资产的 AssetClassPath 恒为 Blueprint / WidgetBlueprint，按父类过滤必然落空
		// （Rider 官方 UE 插件的 AssetRegistrySearcher 就是这么写的，所以它查不到蓝图）。
		// 蓝图真正的父类在资产标签里，见 AssetBlueprintFinder 的说明。
		bool ToolFindBlueprints(const TSharedPtr<FJsonObject>& Args, FContext& Ctx, TSharedPtr<FJsonObject>& OutData, FString& OutError)
		{
			const FString BaseClassName = GetStringArg(Args, TEXT("baseClass"));
			if (BaseClassName.IsEmpty())
			{
				OutError = TEXT("缺少 args.baseClass（如 UUserWidget / UserWidget / /Script/UMG.UserWidget）");
				return false;
			}

			// 基类既可能是 native 类，也可能是蓝图生成类。
			// native 用 UClass 拿顶层路径；蓝图要先找到资产再取 GeneratedClass。
			FTopLevelAssetPath BaseClassPath;
			UClass* BaseClass = ResolveClass(BaseClassName);
			if (BaseClass)
			{
				BaseClassPath = BaseClass->GetClassPathName();
			}
			else
			{
				// 蓝图：按资产路径找，取其生成类路径
				const FString ObjectPath = BaseClassName.Contains(TEXT("."))
					? BaseClassName
					: BaseClassName + TEXT(".") + FPackageName::GetLongPackageAssetName(BaseClassName);
				if (UBlueprint* Blueprint = Cast<UBlueprint>(LoadAssetObject(ObjectPath)))
				{
					if (Blueprint->GeneratedClass)
					{
						BaseClassPath = Blueprint->GeneratedClass->GetClassPathName();
					}
				}
			}

			if (BaseClassPath.IsNull())
			{
				OutError = FString::Printf(
					TEXT("找不到基类「%s」。可以传 native 类短名（UUserWidget）、去前缀短名（UserWidget）、完整路径（/Script/UMG.UserWidget），或蓝图资产路径（/Game/UI/WBP_A.WBP_A）"),
					*BaseClassName);
				return false;
			}

			AssetBlueprintFinder::FBlueprintDeriveQuery Query;
			Query.BaseClassPath = BaseClassPath;
			Query.PackagePathFilter = GetStringArg(Args, TEXT("packagePath"));
			Query.bWidgetOnly = GetBoolArg(Args, TEXT("widgetOnly"), false);
			Query.bDirectOnly = GetBoolArg(Args, TEXT("directOnly"), false);
			Query.bRequireExactNativeAncestor = GetBoolArg(Args, TEXT("exactNativeAncestor"), false);
			Query.Limit = 0;
			{
				int32 Requested = 0;
				if (Args.IsValid() && Args->TryGetNumberField(TEXT("limit"), Requested) && Requested > 0)
				{
					Query.Limit = Requested;
				}
			}

			TArray<AssetBlueprintFinder::FBlueprintDeriveEntry> Entries;
			if (!AssetBlueprintFinder::FindDerivedBlueprints(Query, Entries, OutError))
			{
				return false;
			}

			TArray<TSharedPtr<FJsonValue>> Items;
			int32 WidgetCount = 0;
			for (const AssetBlueprintFinder::FBlueprintDeriveEntry& Entry : Entries)
			{
				TSharedPtr<FJsonObject> Item = MakeShared<FJsonObject>();
				Item->SetStringField(TEXT("objectPath"), Entry.ObjectPath);
				Item->SetStringField(TEXT("packagePath"), Entry.PackagePath);
				Item->SetStringField(TEXT("name"), Entry.AssetName);
				Item->SetBoolField(TEXT("isWidget"), Entry.bIsWidget);
				Item->SetStringField(TEXT("parentClassPath"), Entry.ParentClassPath);
				Item->SetStringField(TEXT("nativeParentClassPath"), Entry.NativeParentClassPath);
				Item->SetStringField(TEXT("generatedClassPath"), Entry.GeneratedClassPath);
				Item->SetNumberField(TEXT("blueprintDepth"), Entry.BlueprintDepth);
				Items.Add(MakeShared<FJsonValueObject>(Item));
				WidgetCount += Entry.bIsWidget ? 1 : 0;
			}

			OutData->SetStringField(TEXT("baseClass"), BaseClassPath.ToString());
			OutData->SetStringField(TEXT("baseClassName"), BaseClassName);
			OutData->SetNumberField(TEXT("count"), Items.Num());
			OutData->SetNumberField(TEXT("widgetCount"), WidgetCount);
			OutData->SetArrayField(TEXT("blueprints"), Items);
			Ctx.Logs.Add(FString::Printf(
				TEXT("[find] %s 的派生蓝图 %d 个（其中 WBP %d 个）"),
				*BaseClassPath.ToString(), Items.Num(), WidgetCount));
			return true;
		}

		// ── hot_reload ─────────────────────────────────────────────────
		// 改完 C++ 函数体后的热重载，供"改 cpp → 热重载 → 改蓝图/表格"这条链使用。
		//
		// 为什么需要它：Live Coding 只能补丁**函数体**，且必须由编辑器主动触发。
		// agent 改完 .cpp 后如果没有这一步，接下来改蓝图/表格时用的还是旧逻辑，
		// 而编辑器不会报任何错——看起来"改了没生效"，实际是没重载。
		//
		// 关键设计：Compile(WaitForCompletion) 内部是
		//   while (GIsCompileActive) { AttemptSyncLivePatching(); Sleep(0.01); }
		// 的忙等，它在游戏线程上主动 pump 补丁。本工具的调用栈本身就在游戏线程
		// （HTTP 处理器把请求投递到 GameThread 后同步等待），所以这里直接调用是安全的，
		// 不会死锁——Live Coding 的设计就是要在游戏线程上同步等。
		//
		// 但正因为同步阻塞，它会让编辑器 UI 卡住直到编译结束（可能数十秒）。
		// 想避免卡顿就传 wait=false，之后用 hot_reload_status 轮询。
		bool ToolHotReload(const TSharedPtr<FJsonObject>& Args, FContext& Ctx, TSharedPtr<FJsonObject>& OutData, FString& OutError)
		{
#if AGENTBRIDGE_WITH_LIVECODING
			if (IsRunningCommandlet())
			{
				OutError = TEXT("hot_reload 只在编辑器内可用（commandlet 没有 Live Coding）。"
					"新增 USTRUCT/UCLASS 请走：关编辑器 → Build.bat → 重开。");
				return false;
			}

			ILiveCodingModule* LiveCoding = FModuleManager::GetModulePtr<ILiveCodingModule>(TEXT("LiveCoding"));
			if (LiveCoding == nullptr)
			{
				OutError = TEXT("LiveCoding 模块未加载。检查编辑器启动参数是否带 -NoLiveCoding，"
					"或插件 LiveCoding 是否被禁用。");
				return false;
			}

			const bool bWait = GetBoolArg(Args, TEXT("wait"), true);

			// 状态先行：编译中再发一次请求会直接失败，提前给出可读原因
			if (LiveCoding->IsCompiling())
			{
				OutData->SetStringField(TEXT("result"), TEXT("CompileStillActive"));
				OutData->SetBoolField(TEXT("compiling"), true);
				Ctx.Logs.Add(TEXT("[hot_reload] 已有编译在进行中，本次请求未提交"));
				return true;
			}

			if (!LiveCoding->HasStarted())
			{
				// 首次编译前 Live Coding 控制台可能没起来，EnableForSession 会尝试拉起它
				LiveCoding->EnableForSession(true);
				if (!LiveCoding->HasStarted())
				{
					OutData->SetStringField(TEXT("result"), TEXT("NotStarted"));
					OutData->SetBoolField(TEXT("compiling"), false);
					OutError = TEXT("Live Coding 未能启动（NotStarted）。"
						"通常是因为编辑器以 -NoLiveCoding 启动，或 Live Coding 在编辑器偏好里被关闭。");
					return false;
				}
			}

			const ELiveCodingCompileFlags Flags =
				bWait ? ELiveCodingCompileFlags::WaitForCompletion : ELiveCodingCompileFlags::None;

			ELiveCodingCompileResult CompileResult = ELiveCodingCompileResult::Failure;
			const double StartSeconds = FPlatformTime::Seconds();
			LiveCoding->Compile(Flags, &CompileResult);
			const double ElapsedSeconds = FPlatformTime::Seconds() - StartSeconds;

			FString ResultName;
			bool bOk = true;
			switch (CompileResult)
			{
			case ELiveCodingCompileResult::Success:
				ResultName = TEXT("Success");
				break;
			case ELiveCodingCompileResult::NoChanges:
				// 没有改动不是错误：agent 可能只是重复触发，或改的文件没被编译进去
				ResultName = TEXT("NoChanges");
				break;
			case ELiveCodingCompileResult::InProgress:
				ResultName = TEXT("InProgress");
				break;
			case ELiveCodingCompileResult::CompileStillActive:
				ResultName = TEXT("CompileStillActive");
				break;
			case ELiveCodingCompileResult::NotStarted:
				ResultName = TEXT("NotStarted");
				bOk = false;
				OutError = TEXT("Live Coding 未能启动。");
				break;
			case ELiveCodingCompileResult::Cancelled:
				ResultName = TEXT("Cancelled");
				bOk = false;
				OutError = TEXT("编译被取消。");
				break;
			case ELiveCodingCompileResult::Failure:
			default:
				ResultName = TEXT("Failure");
				bOk = false;
				OutError = TEXT("编译失败。看编辑器 Output Log 里的 LiveCoding 输出定位具体错误"
					"（语法错误、头文件改动等）。注意：Live Coding 不支持新增 UCLASS/USTRUCT，"
					"那类改动必须关编辑器重新编译。");
				break;
			}

			OutData->SetStringField(TEXT("result"), ResultName);
			OutData->SetBoolField(TEXT("compiling"), LiveCoding->IsCompiling());
			OutData->SetBoolField(TEXT("waited"), bWait);
			OutData->SetNumberField(TEXT("elapsedSeconds"), FMath::RoundToDouble(ElapsedSeconds * 10.0) / 10.0);

			Ctx.Logs.Add(FString::Printf(TEXT("[hot_reload] %s，耗时 %.1fs"),
				*ResultName, ElapsedSeconds));
			return bOk;
#else
			OutError = TEXT("当前平台不支持 Live Coding（只在 Windows 编辑器内可用）。"
				"改 C++ 请走：关编辑器 → Build.bat → 重开。");
			return false;
#endif
		}

		// ── hot_reload_status ──────────────────────────────────────────
		// 配合 hot_reload {wait:false} 使用：编译是异步的，用这个查进度。
		bool ToolHotReloadStatus(const TSharedPtr<FJsonObject>& Args, FContext& Ctx, TSharedPtr<FJsonObject>& OutData, FString& OutError)
		{
#if AGENTBRIDGE_WITH_LIVECODING
			ILiveCodingModule* LiveCoding = FModuleManager::GetModulePtr<ILiveCodingModule>(TEXT("LiveCoding"));
			if (LiveCoding == nullptr)
			{
				OutData->SetBoolField(TEXT("available"), false);
				OutData->SetBoolField(TEXT("compiling"), false);
				OutError = TEXT("LiveCoding 模块未加载（可能以 -NoLiveCoding 启动）。");
				return false;
			}
			OutData->SetBoolField(TEXT("available"), true);
			OutData->SetBoolField(TEXT("started"), LiveCoding->HasStarted());
			OutData->SetBoolField(TEXT("compiling"), LiveCoding->IsCompiling());
			OutData->SetBoolField(TEXT("enabledForSession"), LiveCoding->IsEnabledForSession());
			return true;
#else
			OutData->SetBoolField(TEXT("available"), false);
			OutError = TEXT("当前平台不支持 Live Coding。");
			return false;
#endif
		}

		// ── run_python ─────────────────────────────────────────────────
		// 逃生舱：执行任意 Python 脚本。
		// 引擎侧门禁在 AgentPythonRunner::Run 里（AgentBridge.EnablePython / -AgentBridgeEnablePython），
		// 这里只负责把参数与结果搬进统一信封。
		bool ToolRunPython(const TSharedPtr<FJsonObject>& Args, FContext& Ctx, TSharedPtr<FJsonObject>& OutData, FString& OutError)
		{
			const FString Script = GetStringArg(Args, TEXT("script"));
			if (Script.IsEmpty())
			{
				OutError = TEXT("缺少 script 参数（Python 源码）");
				return false;
			}

			AgentPython::FRunRequest Request;
			Request.Script = Script;
			Request.TimeoutHintSeconds = 0;
			if (Args.IsValid())
			{
				int32 Timeout = 0;
				if (Args->TryGetNumberField(FString(TEXT("timeoutSeconds")), Timeout) && Timeout > 0)
				{
					Request.TimeoutHintSeconds = Timeout;
				}
			}

			AgentPython::FRunResult Result;
			if (!AgentPython::Run(Request, Result, OutError))
			{
				// 引擎层就没跑起来：把已拿到的 stdout/stderr 一起带出去，便于定位
				if (!Result.StdOut.IsEmpty())
				{
					OutData->SetStringField(TEXT("stdout"), Result.StdOut);
				}
				if (!Result.StdErr.IsEmpty())
				{
					OutData->SetStringField(TEXT("stderr"), Result.StdErr);
				}
				return false;
			}

			// 三路输出分开：stdout 是 print()，stderr 是错误流，logs 是 unreal.log()
			if (!Result.StdOut.IsEmpty())
			{
				OutData->SetStringField(TEXT("stdout"), Result.StdOut);
			}
			if (!Result.StdErr.IsEmpty())
			{
				OutData->SetStringField(TEXT("stderr"), Result.StdErr);
			}
			if (Result.Result.IsValid())
			{
				OutData->SetField(TEXT("result"), Result.Result);
			}
			OutData->SetBoolField(TEXT("scriptOk"), Result.bSuccess);
			if (!Result.Traceback.IsEmpty())
			{
				OutData->SetStringField(TEXT("traceback"), Result.Traceback);
			}

			for (const FString& Line : Result.Logs)
			{
				Ctx.Logs.Add(Line);
			}

			if (!Result.bSuccess)
			{
				OutError = Result.Traceback.IsEmpty() ? TEXT("脚本抛出未捕获异常") : Result.Traceback;
				return false;
			}
			return true;
		}

		const TMap<FString, FToolHandler>& Handlers()
		{
			static const TMap<FString, FToolHandler> Table = {
				{ TEXT("ping"), &ToolPing },
				{ TEXT("editor_state"), &ToolEditorState },
				{ TEXT("close_editor"), &ToolCloseEditor },
				{ TEXT("list_assets"), &ToolListAssets },
				{ TEXT("list_row_structs"), &ToolListRowStructs },
				{ TEXT("export_asset"), &ToolExportAsset },
				{ TEXT("import_asset"), &ToolImportAsset },
				{ TEXT("create_asset"), &ToolCreateAsset },
				{ TEXT("export_widget_tree"), &ToolExportWidgetTree },
				{ TEXT("create_widget_blueprint"), &ToolCreateWidgetBlueprint },
				{ TEXT("apply_widget_tree"), &ToolApplyWidgetTree },
				{ TEXT("add_widget"), &ToolAddWidget },
				{ TEXT("set_widget_property"), &ToolSetWidgetProperty },
				{ TEXT("compile_widget_blueprint"), &ToolCompileWidgetBlueprint },
				{ TEXT("find_blueprints"), &ToolFindBlueprints },
				{ TEXT("hot_reload"), &ToolHotReload },
				{ TEXT("hot_reload_status"), &ToolHotReloadStatus },
				{ TEXT("run_python"), &ToolRunPython },
				{ TEXT("batch"), &ToolBatch },
			};
			return Table;
		}

		bool DispatchTool(const FString& Tool, const TSharedPtr<FJsonObject>& Args, FContext& Ctx, TSharedPtr<FJsonObject>& OutData, FString& OutError)
		{
			const FToolHandler* Handler = Handlers().Find(Tool);
			if (!Handler)
			{
				OutError = FString::Printf(TEXT("未知工具: %s（支持: %s）"), *Tool, *FString::Join(ListToolNames(), TEXT(", ")));
				return false;
			}
			return (*Handler)(Args, Ctx, OutData, OutError);
		}
	}

	TArray<FString> ListToolNames()
	{
		TArray<FString> Names;
		Handlers().GetKeys(Names);
		Names.Sort();
		return Names;
	}

	bool Invoke(const TSharedPtr<FJsonObject>& Request, TSharedPtr<FJsonObject>& OutResponse)
	{
		OutResponse = MakeShared<FJsonObject>();
		TArray<TSharedPtr<FJsonValue>> LogValues;

		auto Finish = [&OutResponse, &LogValues]()
		{
			OutResponse->SetArrayField(TEXT("logs"), LogValues);
		};

		if (!Request.IsValid())
		{
			OutResponse->SetBoolField(TEXT("ok"), false);
			OutResponse->SetStringField(TEXT("error"), TEXT("请求体不是合法 JSON 对象"));
			Finish();
			return false;
		}

		const FString Tool = GetStringArg(Request, TEXT("tool"));
		if (Tool.IsEmpty())
		{
			OutResponse->SetBoolField(TEXT("ok"), false);
			OutResponse->SetStringField(TEXT("error"), TEXT("缺少 tool"));
			Finish();
			return false;
		}

		const TSharedPtr<FJsonObject> Args = GetObjectArg(Request, TEXT("args"));

		FContext Ctx;
		TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
		FString Error;
		const bool bOk = DispatchTool(Tool, Args, Ctx, Data, Error);

		for (const FString& Line : Ctx.Logs)
		{
			LogValues.Add(MakeShared<FJsonValueString>(Line));
			UE_LOG(LogAgentTools, Display, TEXT("%s"), *Line);
		}

		OutResponse->SetBoolField(TEXT("ok"), bOk);
		// data 一律带上：失败路径下 data 里往往仍有有效信息（batch 的逐项结果、
		// 工具已填的部分字段），丢掉它等于让调用方从零重跑。
		if (Data.IsValid())
		{
			OutResponse->SetObjectField(TEXT("data"), Data);
		}
		if (!bOk)
		{
			OutResponse->SetStringField(TEXT("error"), Error.IsEmpty() ? TEXT("未知错误") : Error);
			UE_LOG(LogAgentTools, Warning, TEXT("[%s] %s"), *Tool, *Error);
		}

		if (Ctx.Vcs.IsValid())
		{
			OutResponse->SetObjectField(TEXT("vcs"), Ctx.Vcs);
		}

		Finish();
		return bOk;
	}

	bool InvokeFromString(const FString& RequestJson, FString& OutResponseJson)
	{
		OutResponseJson.Reset();

		TSharedPtr<FJsonObject> Request;
		const TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(RequestJson);
		if (!FJsonSerializer::Deserialize(Reader, Request) || !Request.IsValid())
		{
			TSharedPtr<FJsonObject> Failure = MakeShared<FJsonObject>();
			Failure->SetBoolField(TEXT("ok"), false);
			Failure->SetStringField(TEXT("error"), TEXT("请求 JSON 解析失败"));
			const TSharedRef<TJsonWriter<>> FailureWriter = TJsonWriterFactory<>::Create(&OutResponseJson);
			FJsonSerializer::Serialize(Failure.ToSharedRef(), FailureWriter);
			return false;
		}

		TSharedPtr<FJsonObject> Response;
		const bool bOk = Invoke(Request, Response);

		const TSharedRef<TJsonWriter<>> Writer = TJsonWriterFactory<>::Create(&OutResponseJson);
		FJsonSerializer::Serialize(Response.ToSharedRef(), Writer);
		return bOk;
	}
}
