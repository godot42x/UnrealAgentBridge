#include "Bridge/AgentPythonRunner.h"

#include "IPythonScriptPlugin.h"
#include "PythonScriptTypes.h"

#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/Guid.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Modules/ModuleManager.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"

DEFINE_LOG_CATEGORY_STATIC(LogAgentPython, Log, All);

namespace AgentPython
{
	namespace
	{
		/**
		 * 引擎侧门禁。
		 *
		 * 默认关闭。两个开启途径：
		 *   - 控制台/配置：AgentBridge.EnablePython 1
		 *   - 命令行：-AgentBridgeEnablePython
		 *
		 * 这道门与 sidecar 的"是否暴露工具"是**两个独立门禁**：
		 * sidecar 隐藏工具只是让 agent 看不见入口，引擎侧这道门才是真正的执行边界。
		 */
		static TAutoConsoleVariable<int32> CVarAgentBridgeEnablePython(
			TEXT("AgentBridge.EnablePython"),
			0,
			TEXT("允许 run_python 工具执行任意 Python 脚本。\n")
			TEXT("0=禁用（默认）；1=启用。启用即意味着脚本拥有与编辑器进程同等的权限，\n")
			TEXT("会绕过 import_asset 的 dryRun 门禁、字段缺失门禁与版本控制门禁。"),
			ECVF_Default);

		/** 脚本源码体积上限：防止把整个脚本塞爆磁盘/内存 */
		constexpr int32 MaxScriptBytes = 1 * 1024 * 1024;

		/**
		 * 定位固定包装脚本（Plugins/AgentBridge/Resources/Python/agent_bridge_runner.py）。
		 *
		 * 包装脚本是独立的 .py 文件而不是 C++ 字符串：C++ 字符串里的 Python 没有语法检查，
		 * 改错一个字要等运行时才炸（本项目真踩过：把 with 写成 _with）。
		 */
		FString LocateRunnerScript()
		{
			const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("AgentBridge"));
			if (!Plugin.IsValid())
			{
				return FString();
			}
			return FPaths::Combine(Plugin->GetBaseDir(), TEXT("Resources"), TEXT("Python"), TEXT("agent_bridge_runner.py"));
		}

		IPythonScriptPlugin* GetPythonPlugin()
		{
			// GetModulePtr 在模块尚未装载时返回空。PythonScriptPlugin 是 UncookedOnly +
			// PreDefault 阶段，正常情况下早已装载；这里主动 Load 保证 commandlet 冷启动也可用。
			return FModuleManager::LoadModulePtr<IPythonScriptPlugin>(TEXT("PythonScriptPlugin"));
		}

		FString MakeTempScriptDir()
		{
			const FString Root = FPaths::Combine(FPaths::ProjectIntermediateDir(), TEXT("AgentBridge"), TEXT("Python"));
			const FString Dir = FPaths::Combine(Root, FGuid::NewGuid().ToString(EGuidFormats::Digits));
			IFileManager::Get().MakeDirectory(*Dir, /*Tree*/ true);
			return Dir;
		}

		bool WriteTextFile(const FString& Path, const FString& Content)
		{
			return FFileHelper::SaveStringToFile(Content, *Path, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
		}

		/**
		 * 读取包装脚本写出的结果文件。
		 *
		 * 结果文件是"包装脚本自己写的"，不是引擎解析的——所以它一定存在才说明脚本跑到了收尾；
		 * 引擎执行失败（脚本连 import 都没过去）时文件不存在，属正常情况。
		 */
		bool ParseResultFile(const FString& ResultPath, FRunResult& OutResult)
		{
			FString Payload;
			if (!FFileHelper::LoadFileToString(Payload, *ResultPath))
			{
				return false;
			}

			TSharedPtr<FJsonObject> Root;
			const TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(Payload);
			if (!FJsonSerializer::Deserialize(Reader, Root) || !Root.IsValid())
			{
				return false;
			}

			Root->TryGetBoolField(TEXT("ok"), OutResult.bSuccess);
			Root->TryGetStringField(TEXT("stdout"), OutResult.StdOut);
			Root->TryGetStringField(TEXT("stderr"), OutResult.StdErr);
			Root->TryGetStringField(TEXT("traceback"), OutResult.Traceback);

			// result 是任意 JSON 值（对象/数组/标量），不是固定的字段集合
			const TSharedPtr<FJsonValue> Value = Root->TryGetField(TEXT("result"));
			if (Value.IsValid() && Value->Type != EJson::Null)
			{
				OutResult.Result = Value;
			}
			return true;
		}
	}

	bool IsEnabled()
	{
		if (FParse::Param(FCommandLine::Get(), TEXT("AgentBridgeEnablePython")))
		{
			return true;
		}
		return CVarAgentBridgeEnablePython.GetValueOnGameThread() != 0;
	}

	bool IsInterpreterReady()
	{
		IPythonScriptPlugin* Python = GetPythonPlugin();
		return Python != nullptr && Python->IsPythonAvailable() && Python->IsPythonInitialized();
	}

	FString GetInterpreterPath()
	{
		IPythonScriptPlugin* Python = GetPythonPlugin();
		return Python != nullptr ? Python->GetInterpreterExecutablePath() : FString();
	}

	bool Run(const FRunRequest& Request, FRunResult& OutResult, FString& OutError)
	{
		OutResult = FRunResult();

		if (!IsEnabled())
		{
			OutError = TEXT("引擎侧 Python 门禁未开启：需先执行 AgentBridge.EnablePython 1，")
					   TEXT("或以 -AgentBridgeEnablePython 启动引擎。");
			return false;
		}

		if (Request.Script.TrimStartAndEnd().IsEmpty())
		{
			OutError = TEXT("script 为空");
			return false;
		}

		if (Request.Script.Len() > MaxScriptBytes)
		{
			OutError = FString::Printf(TEXT("script 过长（%d 字节，上限 %d）"), Request.Script.Len(), MaxScriptBytes);
			return false;
		}

		IPythonScriptPlugin* Python = GetPythonPlugin();
		if (Python == nullptr)
		{
			OutError = TEXT("PythonScriptPlugin 模块不可用");
			return false;
		}
		if (!Python->IsPythonAvailable())
		{
			OutError = TEXT("Python 不可用：引擎编译时未启用 Python，或被 -DisablePython / DisablePythonForCommandlet 关闭");
			return false;
		}
		if (!Python->IsPythonInitialized())
		{
			// 冷启动 commandlet 里 Python 初始化可能晚于工具调用，补一次强制启用再判定
			Python->ForceEnablePythonAtRuntime();
			if (!Python->IsPythonInitialized())
			{
				OutError = TEXT("Python 解释器尚未初始化");
				return false;
			}
		}

		const FString ScriptDir = MakeTempScriptDir();
		if (ScriptDir.IsEmpty())
		{
			OutError = TEXT("无法创建临时脚本目录");
			return false;
		}
		ON_SCOPE_EXIT
		{
			IFileManager::Get().DeleteDirectory(*ScriptDir, /*RequireExists*/ false, /*Tree*/ true);
		};

		const FString ScriptPath = FPaths::Combine(ScriptDir, TEXT("script.py"));
		const FString RunnerPath = FPaths::Combine(ScriptDir, TEXT("runner.py"));
		const FString ResultPath = FPaths::Combine(ScriptDir, TEXT("result.json"));

		if (!WriteTextFile(ScriptPath, Request.Script))
		{
			OutError = FString::Printf(TEXT("写入脚本文件失败: %s"), *ScriptPath);
			return false;
		}

		// 包装脚本复制到临时目录：它靠 __file__ 推导同目录的 script.py 与 result.json
		// 注意 IFileManager::Copy 返回 uint32，COPY_OK == 0 才是成功（不是 bool 语义）
		const FString RunnerSource = LocateRunnerScript();
		const bool bRunnerReady = !RunnerSource.IsEmpty()
			&& IFileManager::Get().Copy(*RunnerPath, *RunnerSource, /*Replace*/ true) == COPY_OK;
		if (!bRunnerReady)
		{
			OutError = FString::Printf(TEXT("找不到或无法复制执行器脚本: %s"),
				RunnerSource.IsEmpty() ? TEXT("<插件未定位>") : *RunnerSource);
			return false;
		}

		// 走 ExecuteFile：引擎自己解析路径并设置 __file__ / sys.argv，
		// 不用内联字符串（内联模式下 .py 嗅探会带来歧义）。
		FPythonCommandEx Command;
		Command.Flags = EPythonCommandFlags::Unattended;
		Command.ExecutionMode = EPythonCommandExecutionMode::ExecuteFile;
		Command.FileExecutionScope = EPythonFileExecutionScope::Private;
		// 路径加引号：临时目录可能含空格，嗅探器要求引号闭合
		Command.Command = FString::Printf(TEXT("\"%s\""), *RunnerPath);

		const bool bEngineOk = Python->ExecPythonCommandEx(Command);

		for (const FPythonLogOutputEntry& Entry : Command.LogOutput)
		{
			OutResult.Logs.Add(Entry.Output);
			UE_LOG(LogAgentPython, Display, TEXT("[python] %s"), *Entry.Output);
		}

		if (!bEngineOk)
		{
			OutError = Command.CommandResult.IsEmpty()
				? TEXT("Python 执行失败")
				: FString::Printf(TEXT("Python 执行失败: %s"), *Command.CommandResult);
			// 执行器本身失败时可能没有 result.json，但 stdout/stderr 仍可能有线索
			ParseResultFile(ResultPath, OutResult);
			return false;
		}

		if (!ParseResultFile(ResultPath, OutResult))
		{
			OutError = FString::Printf(TEXT("未取到执行结果文件: %s"), *ResultPath);
			return false;
		}

		if (!OutResult.bSuccess)
		{
			OutError = OutResult.Traceback.IsEmpty() ? TEXT("脚本抛出未捕获异常") : OutResult.Traceback;
		}
		return true;
	}
}
