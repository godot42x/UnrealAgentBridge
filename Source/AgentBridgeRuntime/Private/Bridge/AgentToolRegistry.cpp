#include "Bridge/AgentToolRegistry.h"

#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "Misc/App.h"
#include "Misc/EngineVersion.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"

DEFINE_LOG_CATEGORY(LogAgentBridge);

namespace AgentTools
{
	namespace
	{
		struct FToolEntry
		{
			FName Owner;
			FToolHandler Handler;
		};

		TMap<FString, FToolEntry>& Tools()
		{
			static TMap<FString, FToolEntry> Map;
			return Map;
		}

		TMap<FName, FSuccessObserver>& SuccessObservers()
		{
			static TMap<FName, FSuccessObserver> Map;
			return Map;
		}

		TMap<FName, FPingAugmenter>& PingAugmenters()
		{
			static TMap<FName, FPingAugmenter> Map;
			return Map;
		}

		/** 成功调用观察者：按值快照后回调，防止回调里注销/重入改动容器 */
		void NotifySuccess(const FString& Tool, const TSharedPtr<FJsonObject>& Args)
		{
			TArray<FSuccessObserver> Snapshot;
			SuccessObservers().GenerateValueArray(Snapshot);
			for (const FSuccessObserver& Observer : Snapshot)
			{
				Observer(Tool, Args);
			}
		}

		FString SerializeJson(const TSharedRef<FJsonObject>& Object)
		{
			FString Out;
			const TSharedRef<TJsonWriter<>> Writer = TJsonWriterFactory<>::Create(&Out);
			FJsonSerializer::Serialize(Object, Writer);
			return Out;
		}

		// ── ping ────────────────────────────────────────────────────────
		bool ToolPing(const TSharedPtr<FJsonObject>& Args, FToolContext& Ctx, TSharedPtr<FJsonObject>& OutData, FString& OutError)
		{
			OutData->SetStringField(TEXT("project"), FApp::GetProjectName());
			// 工程绝对路径才是身份：同名工程（fork/分支副本）靠名字区分不出来，
			// sidecar 拿到绝对路径就能确认"连的是不是我要写的那个工程"。
			OutData->SetStringField(TEXT("projectPath"),
				FPaths::ConvertRelativePathToFull(FPaths::GetProjectFilePath()).Replace(TEXT("\\"), TEXT("/")));
			OutData->SetStringField(TEXT("engine"), FEngineVersion::Current().ToString());
			OutData->SetNumberField(TEXT("pid"), static_cast<double>(FPlatformProcess::GetCurrentProcessId()));
			OutData->SetStringField(TEXT("host"), GetHostKind());

			TArray<TSharedPtr<FJsonValue>> ToolValues;
			for (const FString& Tool : ListToolNames())
			{
				ToolValues.Add(MakeShared<FJsonValueString>(Tool));
			}
			OutData->SetArrayField(TEXT("tools"), ToolValues);

			// 编辑器模块注册的附加字段（资产注册表就绪、Python 门禁等）
			TArray<FPingAugmenter> Snapshot;
			PingAugmenters().GenerateValueArray(Snapshot);
			for (const FPingAugmenter& Augmenter : Snapshot)
			{
				Augmenter(OutData);
			}
			return true;
		}

		// ── batch ───────────────────────────────────────────────────────
		bool ToolBatch(const TSharedPtr<FJsonObject>& Args, FToolContext& Ctx, TSharedPtr<FJsonObject>& OutData, FString& OutError)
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
				FToolContext SubContext;

				const bool bSubOk = DispatchTool(SubTool, SubArgs, SubContext, SubData, SubError);
				if (bSubOk)
				{
					// 这里直接调 DispatchTool，所以每个成功的子调用都要各自通知观察者：
					// 顶层 Invoke 只看到 batch 这个外壳，后面的子调用失败时外层可能返回 false。
					NotifySuccess(SubTool, SubArgs);
				}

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

		// ── log_tail ───────────────────────────────────────────────────
		// editor_exec 只拿得到 GEngine->Exec 的 Out 参数，而 UE_LOG 走日志文件 ——
		// 于是"命令跑了但没结果"。这里按行数增量读，直接返回新打的那些行。
		bool ToolLogTail(const TSharedPtr<FJsonObject>& Args, FToolContext& Ctx, TSharedPtr<FJsonObject>& OutData, FString& OutError)
		{
			const int32 WantLines = FMath::Clamp(GetIntArg(Args, TEXT("lines"), 200), 1, 5000);
			const FString Filter = GetStringArg(Args, TEXT("filter"));
			const FString Since = GetStringArg(Args, TEXT("since"), TEXT("last"));

			const FString LogFilePath = FPaths::Combine(FPaths::ProjectLogDir(), FString(FApp::GetProjectName()) + TEXT(".log"));

			// 引擎自己用写句柄开着这个文件，普通只读打开会 sharing violation —— 必须带 FILEREAD_AllowWrite。
			// 走 FArchive 重载而不是 (FString&, const TCHAR*) 那个：后者要 EHashOptions，白白多引一个类型。
			TUniquePtr<FArchive> Reader(IFileManager::Get().CreateFileReader(*LogFilePath, FILEREAD_AllowWrite));
			if (!Reader.IsValid())
			{
				OutError = FString::Printf(TEXT("打不开日志（可能正在被写入）: %s"), *LogFilePath);
				return false;
			}

			FString Text;
			FFileHelper::LoadFileToString(Text, *Reader);

			TArray<FString> AllLines;
			Text.ParseIntoArrayLines(AllLines, false);

			// "last" = 自上次调用之后新增的行。按**行数**记而不是字节偏移：
			// UTF-8 多字节边界、日志被截断/轮转都不会把一行切成两半。
			static int32 LastLineCount = 0;
			int32 StartIndex = 0;
			if (Since.Equals(TEXT("last"), ESearchCase::IgnoreCase) && LastLineCount > 0 && LastLineCount <= AllLines.Num())
			{
				StartIndex = LastLineCount;
			}
			LastLineCount = AllLines.Num();

			TArray<FString> Matched;
			for (int32 Index = StartIndex; Index < AllLines.Num(); ++Index)
			{
				if (Filter.IsEmpty() || AllLines[Index].Contains(Filter, ESearchCase::IgnoreCase))
				{
					Matched.Add(AllLines[Index]);
				}
			}
			const int32 From = FMath::Max(0, Matched.Num() - WantLines);

			TArray<TSharedPtr<FJsonValue>> Items;
			for (int32 Index = From; Index < Matched.Num(); ++Index)
			{
				Items.Add(MakeShared<FJsonValueString>(Matched[Index]));
			}

			OutData->SetArrayField(TEXT("lines"), Items);
			OutData->SetNumberField(TEXT("count"), Items.Num());
			OutData->SetNumberField(TEXT("scanned"), AllLines.Num());
			OutData->SetNumberField(TEXT("fromLine"), StartIndex);
			OutData->SetStringField(TEXT("path"), LogFilePath);
			return true;
		}

		FToolHandler FindHandler(const FString& Tool)
		{
			const FToolEntry* Entry = Tools().Find(Tool);
			return Entry ? Entry->Handler : FToolHandler();
		}
	}

	FString GetStringArg(const TSharedPtr<FJsonObject>& Args, const TCHAR* Field, const FString& Default)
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

	int32 GetIntArg(const TSharedPtr<FJsonObject>& Args, const TCHAR* Field, int32 Default)
	{
		double Value = 0.0;
		if (Args.IsValid() && Args->TryGetNumberField(FString(Field), Value))
		{
			return static_cast<int32>(Value);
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

	FString GetHostKind()
	{
		if (IsRunningCommandlet())
		{
			return TEXT("commandlet");
		}
		// 用 GIsEditor 而不是「AgentBridgeEditor 模块是否已加载」：Runtime 的 StartupModule
		// 可能先于 Editor 模块执行（Editor 依赖 Runtime），那时模块还没加载，会把编辑器误判成游戏。
		// GIsEditor 在编辑器宿主为 true，在 -game / 打包游戏为 false。
		return GIsEditor ? TEXT("editor") : TEXT("game");
	}

	void RegisterTool(FName Owner, const FString& Name, FToolHandler Handler)
	{
		if (const FToolEntry* Existing = Tools().Find(Name))
		{
			UE_LOG(LogAgentBridge, Warning, TEXT("工具 %s 被重复注册（旧 owner=%s，新 owner=%s），以新处理函数为准"),
				*Name, *Existing->Owner.ToString(), *Owner.ToString());
		}
		Tools().Add(Name, FToolEntry{Owner, MoveTemp(Handler)});
	}

	void UnregisterTools(FName Owner)
	{
		for (auto It = Tools().CreateIterator(); It; ++It)
		{
			if (It.Value().Owner == Owner)
			{
				It.RemoveCurrent();
			}
		}
	}

	void AddSuccessObserver(FName Owner, FSuccessObserver Observer)
	{
		SuccessObservers().Add(Owner, MoveTemp(Observer));
	}

	void RemoveSuccessObservers(FName Owner)
	{
		SuccessObservers().Remove(Owner);
	}

	void AddPingAugmenter(FName Owner, FPingAugmenter Augmenter)
	{
		PingAugmenters().Add(Owner, MoveTemp(Augmenter));
	}

	void RemovePingAugmenters(FName Owner)
	{
		PingAugmenters().Remove(Owner);
	}

	TArray<FString> ListToolNames()
	{
		TArray<FString> Names;
		Tools().GetKeys(Names);
		Names.Sort();
		return Names;
	}

	bool DispatchTool(const FString& Tool, const TSharedPtr<FJsonObject>& Args, FToolContext& Ctx, TSharedPtr<FJsonObject>& OutData, FString& OutError)
	{
		const FToolHandler Handler = FindHandler(Tool);
		if (!Handler)
		{
			OutError = FString::Printf(TEXT("未知工具: %s（支持: %s）"), *Tool, *FString::Join(ListToolNames(), TEXT(", ")));
			return false;
		}
		return Handler(Args, Ctx, OutData, OutError);
	}

	void RegisterCoreTools(FName Owner)
	{
		RegisterTool(Owner, TEXT("ping"), &ToolPing);
		RegisterTool(Owner, TEXT("batch"), &ToolBatch);
		RegisterTool(Owner, TEXT("log_tail"), &ToolLogTail);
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

		FToolContext Ctx;
		TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
		FString Error;
		const bool bOk = DispatchTool(Tool, Args, Ctx, Data, Error);
		if (bOk)
		{
			NotifySuccess(Tool, Args);
		}

		for (const FString& Line : Ctx.Logs)
		{
			LogValues.Add(MakeShared<FJsonValueString>(Line));
			UE_LOG(LogAgentBridge, Display, TEXT("%s"), *Line);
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
			UE_LOG(LogAgentBridge, Warning, TEXT("[%s] %s"), *Tool, *Error);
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
			OutResponseJson = SerializeJson(Failure.ToSharedRef());
			return false;
		}

		TSharedPtr<FJsonObject> Response;
		const bool bOk = Invoke(Request, Response);
		OutResponseJson = SerializeJson(Response.ToSharedRef());
		return bOk;
	}
}
