#include "Bridge/AgentBridgeRuntimeModule.h"

#include "Bridge/AgentHttpServer.h"
#include "Bridge/AgentToolRegistry.h"
#include "Containers/Ticker.h"
#include "Misc/CommandLine.h"
#include "Misc/ConfigCacheIni.h"
#include "Modules/ModuleManager.h"
#include "Overlay/AgentOverlay.h"
#include "World/AgentGameRuntime.h"

IMPLEMENT_MODULE(FAgentBridgeRuntimeModule, AgentBridgeRuntime)

namespace
{
	/**
	 * 本进程是否启动 HTTP 端点。
	 *
	 * 编辑器宿主（AgentBridgeEditor 模块已加载）默认开；独立运行的游戏（-game / 打包）默认关。
	 * 开关策略交给项目：
	 *   - 命令行 -AgentBridge          任一宿主强制开
	 *   - 命令行 -NoAgentBridge        任一宿主强制关
	 *   - 配置   [AgentBridge] EditorServer=true|false   （编辑器宿主，默认 true）
	 *   - 配置   [AgentBridge] RuntimeServer=true|false  （游戏宿主，默认 false）
	 * 是否把 Runtime 模块编进发行包 / 在 Shipping 保留该能力，同样由项目的打包配置决定。
	 */
	bool ShouldStartServerInThisProcess()
	{
		if (IsRunningCommandlet())
		{
			return false;
		}
		if (FParse::Param(FCommandLine::Get(), TEXT("NoAgentBridge")))
		{
			return false;
		}
		if (FParse::Param(FCommandLine::Get(), TEXT("AgentBridge")))
		{
			return true;
		}
		const bool bEditorHost = AgentTools::GetHostKind() == TEXT("editor");
		const TCHAR* Key = bEditorHost ? TEXT("EditorServer") : TEXT("RuntimeServer");
		bool bEnabled = bEditorHost;
		if (GConfig != nullptr)
		{
			GConfig->GetBool(TEXT("AgentBridge"), Key, bEnabled, GGameIni);
		}
		return bEnabled;
	}
}

FAgentBridgeRuntimeModule& FAgentBridgeRuntimeModule::Get()
{
	return FModuleManager::LoadModuleChecked<FAgentBridgeRuntimeModule>(TEXT("AgentBridgeRuntime"));
}

void FAgentBridgeRuntimeModule::StartupModule()
{
	// commandlet 下也要注册工具：离线宿主直接走 AgentTools::InvokeFromString，不经 HTTP 端点
	const FName Owner(TEXT("AgentBridgeRuntime"));
	AgentTools::RegisterCoreTools(Owner);
	AgentGame::RegisterTools(Owner);
	AgentOverlay::RegisterTools(Owner);

	if (IsRunningCommandlet())
	{
		return;
	}

	AgentOverlay::RegisterTicker();

	if (!ShouldStartServerInThisProcess())
	{
		UE_LOG(LogAgentBridge, Display,
			TEXT("Agent Bridge 端点未启用（host=%s；用 -AgentBridge 或 [AgentBridge] RuntimeServer=true 打开）"),
			*AgentTools::GetHostKind());
		return;
	}

	HttpServer = MakeShareable(new FAgentHttpServer);

	// 延后 3 秒再启动端点。
	// 原因：选端口要用 ISocketSubsystem 做 connect 探测，而 Default 阶段 Sockets 子系统
	// 可能还没初始化——那时探测一律返回"空闲"，所有实例都去抢 8731（Windows 允许重复绑定，
	// bind 也不报错），表现为"多个实例挤在同一端口、请求被别人的接走"。
	// 实测 1.5 秒处于临界（时好时坏），3 秒有余量。端点本来就比端口监听晚十几秒才可用。
	FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda([this](float) -> bool
	{
		if (HttpServer.IsValid())
		{
			HttpServer->Start();
		}
		return false;  // 一次性
	}), 3.0f);
}

void FAgentBridgeRuntimeModule::ShutdownModule()
{
	AgentOverlay::Shutdown();
	if (HttpServer.IsValid())
	{
		HttpServer->Stop();
		HttpServer.Reset();
	}
	AgentTools::UnregisterTools(FName(TEXT("AgentBridgeRuntime")));
}
