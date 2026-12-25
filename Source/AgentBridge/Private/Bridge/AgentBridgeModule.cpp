#include "Bridge/AgentBridgeModule.h"

#include "Bridge/AgentHttpServer.h"
#include "Containers/Ticker.h"
#include "Editor/AgentOverlay.h"
#include "Modules/ModuleManager.h"

IMPLEMENT_MODULE(FAgentBridgeModule, AgentBridge)

void FAgentBridgeModule::StartupModule()
{
	// commandlet 不监听端口：离线执行直接走 UAgentBridgeCommandlet → AgentTools::InvokeFromString
	if (IsRunningCommandlet())
	{
		return;
	}

	AgentOverlay::RegisterTicker();
	HttpServer = MakeShareable(new FAgentHttpServer);

	// 延后 3 秒再启动端点。
	//
	// 原因：选端口要用 ISocketSubsystem 做 connect 探测，而 Default 阶段
	// Sockets 子系统可能还没初始化——那时探测一律返回"空闲"，所有实例都去抢
	// 8731（Windows 允许重复绑定，bind 也不报错），表现为"多个编辑器挤在
	// 同一端口、请求被别人的接走"。实测 1.5 秒处于临界（时好时坏），3 秒有余量。
	// 端点本来就比端口监听晚十几秒才可用，晚这几秒对使用者没有影响。
	FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda([this](float) -> bool
	{
		if (HttpServer.IsValid())
		{
			HttpServer->Start();
		}
		return false;  // 一次性
	}), 3.0f);
}

void FAgentBridgeModule::ShutdownModule()
{
	AgentOverlay::Shutdown();
	if (HttpServer.IsValid())
	{
		HttpServer->Stop();
		HttpServer.Reset();
	}
}
