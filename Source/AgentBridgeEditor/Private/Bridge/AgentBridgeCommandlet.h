#pragma once

#include "Commandlets/Commandlet.h"

#include "AgentBridgeCommandlet.generated.h"

/**
 * Agent Bridge 的离线宿主：引擎没开时执行同一批工具。
 *
 *   UnrealEditor-Cmd.exe <YourProject>.uproject -run=AgentBridgeCommandlet \
 *       -Request=D:/req.json -Response=D:/resp.json -unattended -nop4 -NoSplash
 *
 * 请求/响应格式与在线端点完全一致，因为两侧都进 AgentTools::InvokeFromString。
 * 批量场景优先用 batch 工具，把多个操作塞进一次进程，避免为每条改动都重启引擎。
 *
 * 参数：
 *   -Request=   必填，请求 JSON 文件
 *   -Response=  可选，响应输出文件（不填只打日志）
 *   -Scan=0|1   默认 1，全库 AssetRegistry 扫描（无头启动时注册表为空）
 *
 * 退出码：0=工具成功，1=工具失败或参数/IO 错误。
 */
UCLASS()
class UAgentBridgeCommandlet : public UCommandlet
{
	GENERATED_UCLASS_BODY()

public:
	// Begin UCommandlet Interface
	virtual int32 Main(const FString& FullCommandLine) override;
	// End UCommandlet Interface
};
