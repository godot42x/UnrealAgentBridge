#pragma once

#include "CoreMinimal.h"
#include "Dom/JsonObject.h"

AGENTBRIDGERUNTIME_API DECLARE_LOG_CATEGORY_EXTERN(LogAgentBridge, Log, All);

/**
 * Agent Bridge 的工具分发层（Runtime 模块）：工具注册表 + 信封。
 *
 * 这一层是**唯一语义层**：HTTP 端点、commandlet 离线宿主、batch 都只做传输/编排，
 * 业务判断都在各工具处理函数里。按宿主拆分：
 *  - AgentBridgeRuntime 模块注册核心工具（ping / batch / log_tail）、游戏世界工具（game_*）
 *    与 overlay 工具；
 *  - AgentBridgeEditor 模块在 StartupModule 里注册编辑器工具（资产 / 控件 / Slate / Python /
 *    编辑器会话），卸载时按 Owner 成批注销；
 *  - 编辑器进程里两边共用同一个 HTTP 端点与信封；独立运行的游戏只有 Runtime 一组。
 *
 * 请求/响应信封（与传输方式无关）：
 *   请求 { "tool": "export_asset", "args": { ... } }
 *   成功 { "ok": true,  "data": { ... }, "logs": [...], "vcs": { ... } }
 *   失败 { "ok": false, "error": "...",    "logs": [...] }
 */
namespace AgentTools
{
	/** 单次调用的上下文：日志与最近一次版本控制查询结果 */
	struct FToolContext
	{
		TArray<FString> Logs;
		TSharedPtr<FJsonObject> Vcs;
	};

	using FToolHandler = TFunction<bool(const TSharedPtr<FJsonObject>& Args, FToolContext& Ctx, TSharedPtr<FJsonObject>& OutData, FString& OutError)>;
	/** 成功调用观察者（编辑器模块把改动日志挂在这里；runtime-only 宿主没有它也能跑） */
	using FSuccessObserver = TFunction<void(const FString& Tool, const TSharedPtr<FJsonObject>& Args)>;
	/** ping 附加字段（编辑器模块贡献 assetRegistryReady / pythonGateOpen 等编辑器专属信息） */
	using FPingAugmenter = TFunction<void(TSharedPtr<FJsonObject>& OutData)>;

	/** 参数读取小工具。数字统一走 double 再收窄：JSON 里 200 与 200.0 都合法 */
	AGENTBRIDGERUNTIME_API FString GetStringArg(const TSharedPtr<FJsonObject>& Args, const TCHAR* Field, const FString& Default = FString());
	AGENTBRIDGERUNTIME_API bool GetBoolArg(const TSharedPtr<FJsonObject>& Args, const TCHAR* Field, bool Default);
	AGENTBRIDGERUNTIME_API int32 GetIntArg(const TSharedPtr<FJsonObject>& Args, const TCHAR* Field, int32 Default);
	AGENTBRIDGERUNTIME_API TSharedPtr<FJsonObject> GetObjectArg(const TSharedPtr<FJsonObject>& Args, const TCHAR* Field);

	/** 当前宿主种类："editor"（AgentBridgeEditor 模块已加载）/ "game"（独立或打包游戏）/ "commandlet"。 */
	AGENTBRIDGERUNTIME_API FString GetHostKind();

	/** 注册/注销工具。Owner 用于模块卸载时成批注销；同名重复注册覆盖旧处理函数并告警。 */
	AGENTBRIDGERUNTIME_API void RegisterTool(FName Owner, const FString& Name, FToolHandler Handler);
	AGENTBRIDGERUNTIME_API void UnregisterTools(FName Owner);

	AGENTBRIDGERUNTIME_API void AddSuccessObserver(FName Owner, FSuccessObserver Observer);
	AGENTBRIDGERUNTIME_API void RemoveSuccessObservers(FName Owner);

	AGENTBRIDGERUNTIME_API void AddPingAugmenter(FName Owner, FPingAugmenter Augmenter);
	AGENTBRIDGERUNTIME_API void RemovePingAugmenters(FName Owner);

	/** 已注册的工具名（供自省与错误提示） */
	AGENTBRIDGERUNTIME_API TArray<FString> ListToolNames();

	/** 按名字分发（batch 内部也走这里） */
	AGENTBRIDGERUNTIME_API bool DispatchTool(const FString& Tool, const TSharedPtr<FJsonObject>& Args, FToolContext& Ctx, TSharedPtr<FJsonObject>& OutData, FString& OutError);

	/** 信封入口：解析 → 分发 → 序列化。任何失败都走 ok=false，不抛异常、不弹窗。 */
	AGENTBRIDGERUNTIME_API bool InvokeFromString(const FString& RequestJson, FString& OutResponseJson);

	/** 已解析信封的分发入口（HTTP 与内部调用复用，省一次序列化往返） */
	AGENTBRIDGERUNTIME_API bool Invoke(const TSharedPtr<FJsonObject>& Request, TSharedPtr<FJsonObject>& OutResponse);

	/** 核心工具：ping / batch / log_tail（由 AgentBridgeRuntime 模块启动时注册） */
	AGENTBRIDGERUNTIME_API void RegisterCoreTools(FName Owner);
}
