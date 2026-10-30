#pragma once

#include "CoreMinimal.h"

/**
 * Agent Bridge 的工具分发层。
 *
 * 这一层是**唯一语义层**：编辑器内 HTTP 端点与无头 commandlet 都只做传输，
 * 全部业务判断（字段过滤、导入门禁、变化检测、版本控制门禁、保存策略）都在这里，
 * 保证"引擎开着"和"引擎关着"跑出来的结果一致。
 *
 * 请求/响应信封（与传输方式无关）：
 *   请求 { "tool": "export_asset", "args": { ... } }
 *   成功 { "ok": true,  "data": { ... }, "logs": [...], "vcs": { ... } }
 *   失败 { "ok": false, "error": "...",    "logs": [...] }
 */
namespace AgentTools
{
	/** 信封入口：解析 → 分发 → 序列化。任何失败都走 ok=false，不抛异常、不弹窗。 */
	bool InvokeFromString(const FString& RequestJson, FString& OutResponseJson);

	/** 已解析信封的分发入口（HTTP 与 batch 内部复用，省一次序列化往返） */
	bool Invoke(const TSharedPtr<class FJsonObject>& Request, TSharedPtr<class FJsonObject>& OutResponse);

	/** 已注册的工具名（供自省与错误提示） */
	TArray<FString> ListToolNames();
}
