#pragma once

#include "CoreMinimal.h"
#include "Kismet/BlueprintFunctionLibrary.h"

#include "AgentBridgeLibrary.generated.h"

/**
 * 给 Python 侧的反向通道。
 *
 * 有了它，Python 脚本里可以直接回调 Agent Bridge 的语义层，
 * 从而复用已有的资产读写能力，而不必自己重造一遍 uasset 操作：
 *
 *     import unreal
 *     import json
 *
 *     resp = unreal.AgentBridgeLibrary.call_tool(
 *         "export_asset",
 *         json.dumps({"objectPath": "/Game/Data/DT_Foo.DT_Foo"}))
 *     data = json.loads(resp)
 *
 * 为什么需要它：run_python 提供的只是"任意 Python"，本身不懂本项目的数据资产格式。
 * 真正的编解码逻辑在 AgentTools 语义层里，Python 回调过来就等于"逃生舱 + 常规能力"兼得。
 *
 * 注意：
 *   - 反射名不带 C++ 类型前缀，UE 反射出的类名是 AgentBridgeLibrary（不是 UAgentBridgeLibrary）。
 *   - 只暴露**只读/低风险**工具的调用入口；写盘类工具的 dryRun 与 VCS 门禁仍然生效，
 *     但 Python 可以绕开语义层直接操作资产，所以引擎侧门禁才是真正的边界。
 *   - 返回值是 JSON 字符串（信封格式：{"ok":..,"data":..,"error":..,"logs":[..]}），
 *     不用 FJsonObject 是因为跨语言返回值要能被 Python 稳定地 json.loads。
 */
UCLASS()
class AGENTBRIDGEEDITOR_API UAgentBridgeLibrary : public UBlueprintFunctionLibrary
{
	GENERATED_BODY()

public:
	/**
	 * 调用一个 Agent Bridge 工具。
	 *
	 * @param Tool        工具名，如 export_asset / list_assets / find_blueprints
	 * @param ArgsJson    参数 JSON 字符串，如 {"objectPath": "..."}
	 * @return            响应 JSON 字符串（信封格式）
	 */
	UFUNCTION(BlueprintCallable, Category = "AgentBridge")
	static FString CallTool(const FString& Tool, const FString& ArgsJson);

	/**
	 * 列出当前注册的工具名（JSON 数组字符串）。
	 * 供脚本自省当前引擎里有哪些能力可用。
	 */
	UFUNCTION(BlueprintCallable, Category = "AgentBridge")
	static FString ListTools();

	/**
	 * Python 逃生舱的门禁是否开启。
	 * 脚本可以据此判断自己是否处于"受限模式"（受限模式应拒绝写操作）。
	 */
	UFUNCTION(BlueprintCallable, Category = "AgentBridge")
	static bool IsPythonGateOpen();
};
