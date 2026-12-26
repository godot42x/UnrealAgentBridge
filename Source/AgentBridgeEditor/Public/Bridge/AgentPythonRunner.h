#pragma once

#include "CoreMinimal.h"

class FJsonValue;

/**
 * 引擎侧 Python 逃生舱。
 *
 * 存在的理由：MCP 工具集是固定的，agent 想做的操作一旦落在工具集之外就彻底没辙。
 * 这里给出一条受控的"任意 Python"通道，让 agent 不必自己拼 Commandlet 命令行。
 *
 * 三条硬约束（缺一不可）：
 *   1. 引擎侧门禁：AgentBridge.EnablePython CVar 或 -AgentBridgeEnablePython 命令行才放行，
 *      默认关闭。sidecar 不暴露工具 ≠ 引擎可执行，两道门是独立的。
 *   2. 输出协议：脚本的 print() 会被重定向捕获（走 stdout 捕获，不是 unreal.log），
 *      unreal.log() 则由引擎的 LogOutput 捕获，两者分开返回，不要混用。
 *   3. 结果协议：脚本内定义全局 RESULT 变量即被结构化取回（JSON 化）。
 *
 * 安全边界（必须对使用者讲清）：
 *   Python 脚本拥有与编辑器进程同等的权限，**绕过** import_asset 的 dryRun 门禁、
 *   字段缺失门禁与版本控制门禁。它是逃生舱，不是常规路径。
 */
namespace AgentPython
{
	/** 一次 Python 执行的输入 */
	struct FRunRequest
	{
		/** 内联脚本源码。必须是完整可执行的多语句脚本。 */
		FString Script;

		/** 执行超时提示秒数。仅用于日志与文档说明——Python 执行无法真正中断。 */
		int32 TimeoutHintSeconds = 0;
	};

	/** 一次 Python 执行的结果 */
	struct FRunResult
	{
		/** 脚本自身是否正常跑完（未抛未捕获异常） */
		bool bSuccess = false;

		/** 脚本 print() 捕获到的标准输出 */
		FString StdOut;

		/** 脚本 stderr 输出 */
		FString StdErr;

		/** 未捕获异常的 traceback（bSuccess=false 时有值） */
		FString Traceback;

		/** 脚本全局 RESULT 变量（若定义且可 JSON 化） */
		TSharedPtr<FJsonValue> Result;

		/** 引擎侧 unreal.log()/log_warning()/log_error() 的输出 */
		TArray<FString> Logs;
	};

	/** 引擎侧门禁是否放行（不影响工具是否注册，只影响能否真执行） */
	bool IsEnabled();

	/** Python 解释器是否可用且已初始化 */
	bool IsInterpreterReady();

	/** Python 解释器可执行文件路径（用于自省与报错提示） */
	FString GetInterpreterPath();

	/**
	 * 执行一段 Python 源码（同步阻塞调用线程）。
	 * @return 引擎层是否成功把脚本跑起来了；脚本内部异常体现在 OutResult.bSuccess。
	 */
	bool Run(const FRunRequest& Request, FRunResult& OutResult, FString& OutError);
}
