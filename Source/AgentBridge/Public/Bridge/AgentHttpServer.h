#pragma once

#include "CoreMinimal.h"
#include "Containers/Ticker.h"
#include "HttpResultCallback.h"
#include "HttpRouteHandle.h"

class IHttpRouter;
struct FHttpServerRequest;

/**
 * 编辑器内的工具端点。
 *
 * 端点：
 *   GET  /agent/health   探活（不碰 UObject，不走游戏线程）
 *   POST /agent/invoke   {"tool": "...", "args": {...}} → 统一信封
 *
 * 端口策略：从 BASE_PORT 起自动挑第一个空闲端口（不提供配置项）。
 * 每个编辑器实例把自己的 pid / 端口 / 工程绝对路径写到
 *   <Project>/Saved/AgentBridge/instance-<pid>.json
 * 并每 5 秒刷新心跳。sidecar 靠「工程绝对路径 + 心跳」确定该操作哪个实例——
 * 多实例并存时端口是猜的，工程路径才是身份。
 *
 * 设计约束：
 *  - 只做传输，业务全部交给 AgentTools::Invoke；
 *  - 只接受回环 peer（端点无认证，绝不能暴露到局域网）；
 *  - HTTP 线程不碰 UObject：请求整体投递到游戏线程后同步取回结果。
 */
class FAgentHttpServer
{
public:
	void Start();
	void Stop();
	bool IsRunning() const;

	uint32 GetPort() const { return Port; }

private:
	bool HandleInvoke(const FHttpServerRequest& Request, const FHttpResultCallback& OnComplete);
	bool HandleHealth(const FHttpServerRequest& Request, const FHttpResultCallback& OnComplete);

	TSharedPtr<IHttpRouter> Router;
	TArray<FHttpRouteHandle> RouteHandles;
	uint32 Port = 0;

	/** 心跳 ticker 句柄；Stop 时必须移除，否则 ticker 会在对象销毁后继续回调 */
	FTSTicker::FDelegateHandle HeartbeatHandle;
};
