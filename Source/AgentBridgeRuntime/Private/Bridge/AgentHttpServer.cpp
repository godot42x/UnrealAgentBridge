#include "Bridge/AgentHttpServer.h"

#include "Bridge/AgentToolRegistry.h"
#include "Async/TaskGraphInterfaces.h"
#include "HttpPath.h"
#include "HttpModule.h"
#include "HttpServerModule.h"
#include "HttpServerRequest.h"
#include "HttpServerResponse.h"
#include "IPAddress.h"
#include "IHttpRouter.h"
#include "Containers/Ticker.h"
#include "Dom/JsonObject.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "Interfaces/IHttpRequest.h"
#include "Interfaces/IHttpResponse.h"
#include "Misc/App.h"
#include "Misc/CommandLine.h"
#include "Misc/DateTime.h"
#include "Misc/EngineVersion.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Serialization/JsonSerializer.h"
#include "Sockets.h"
#include "SocketSubsystem.h"

namespace
{
	/** 端口扫描起点。不做成配置项——配置项本身就会变成接入负担。 */
	constexpr uint32 BasePort = 8731;

	/** 往后找多少个端口。20 个足够覆盖同机多实例，又不会扫到系统的动态端口段。 */
	constexpr uint32 PortScanRange = 20;

	/** 心跳间隔与实例文件的刷新频率一致 */
	constexpr float HeartbeatIntervalSeconds = 5.0f;

	const TCHAR* InvokePath = TEXT("/agent/invoke");
	const TCHAR* HealthPath = TEXT("/agent/health");

	FString InstanceDir()
	{
		return FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("AgentBridge"));
	}

	FString InstanceFilePath(uint32 Pid)
	{
		return FPaths::Combine(InstanceDir(), FString::Printf(TEXT("instance-%u.json"), Pid));
	}

	FString ProjectFileAbsolutePath()
	{
		return FPaths::ConvertRelativePathToFull(FPaths::GetProjectFilePath());
	}

	/**
	 * 本工程已被其它实例占用的端口。
	 *
	 * 为什么靠实例文件而不是 socket 探测：探测（无论 bind 还是 connect）在这两个
	 * 场景下都会给出错误结论——
	 *   · bind：Windows 的 SO_REUSEADDR 允许重复绑定，对面占着也能"成功"
	 *   · connect：对方 listen 但不 accept 时 backlog 会满，之后的 connect 失败，
	 *     于是把"被占用"误判成"空闲"
	 * 而实例文件是插件自己写的，内容是确定的。同工程的多个编辑器互相看得见，
	 * 所以不会抢同一个端口。
	 *
	 * 心跳太旧的记录（崩溃残留 / 已关掉的实例）不参与，它的端口可以安全复用。
	 */
	TSet<uint32> CollectUsedPorts()
	{
		TSet<uint32> Ports;

		TArray<FString> Files;
		IFileManager::Get().FindFiles(
			Files, *(InstanceDir() / TEXT("instance-*.json")), /*Files=*/true, /*Dirs=*/false);

		const FDateTime Now = FDateTime::UtcNow();
		for (const FString& Name : Files)
		{
			FString Body;
			if (!FFileHelper::LoadFileToString(Body, *FPaths::Combine(InstanceDir(), Name)))
			{
				continue;
			}

			TSharedPtr<FJsonObject> Root;
			const TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(Body);
			if (!FJsonSerializer::Deserialize(Reader, Root) || !Root.IsValid())
			{
				continue;
			}

			// 心跳过期的不算占用：编辑器崩溃/强杀会留下文件，但端口已经释放
			FDateTime Beat;
			const FString BeatText = Root->GetStringField(TEXT("heartbeatUtc"));
			if (!BeatText.IsEmpty() && FDateTime::ParseIso8601(*BeatText, Beat))
			{
				if ((Now - Beat).GetTotalSeconds() > 60.0)
				{
					continue;
				}
			}

			double PortValue = 0.0;
			if (Root->TryGetNumberField(TEXT("port"), PortValue))
			{
				const uint32 PortNumber = static_cast<uint32>(PortValue);
				if (PortNumber > 0 && PortNumber < 65536)
				{
					Ports.Add(PortNumber);
				}
			}
		}
		return Ports;
	}

	/**
	 * 把本实例的身份写到 Saved/AgentBridge/instance-<pid>.json。
	 *
	 * 这是 sidecar 判断"该操作哪个编辑器"的唯一依据：**工程绝对路径**。
	 * 只看端口是不够的——端口是自动挑的，重启一次就可能变；而工程路径是稳定的。
	 * 心跳时间戳让 sidecar 能识别崩溃残留（进程死了但文件还在）。
	 *
	 * 原子写：先写 .tmp 再 move，避免 sidecar 读到半截 JSON。
	 */
	void WriteInstanceFile(uint32 Port, uint32 Pid, int32 ToolCount)
	{
		IFileManager::Get().MakeDirectory(*InstanceDir(), /*Tree=*/true);

		TSharedRef<FJsonObject> Root = MakeShared<FJsonObject>();
		Root->SetNumberField(TEXT("pid"), Pid);
		Root->SetNumberField(TEXT("port"), Port);
		// "editor"（编辑器进程，Runtime+Editor 两套工具）或 "game"（独立/打包游戏，只有 Runtime）
		Root->SetStringField(TEXT("host"), AgentTools::GetHostKind());
		Root->SetStringField(TEXT("project"), FApp::GetProjectName());
		Root->SetStringField(TEXT("projectPath"), ProjectFileAbsolutePath());
		Root->SetStringField(TEXT("engineVersion"), FEngineVersion::Current().ToString());
		Root->SetNumberField(TEXT("toolCount"), ToolCount);
		Root->SetStringField(TEXT("heartbeatUtc"), FDateTime::UtcNow().ToIso8601());
		Root->SetStringField(TEXT("invokePath"), InvokePath);
		Root->SetStringField(TEXT("healthPath"), HealthPath);
		FString Slot;
		if (FParse::Value(FCommandLine::Get(), TEXT("AgentBridgeSlot="), Slot) && !Slot.IsEmpty())
		{
			Root->SetStringField(TEXT("slot"), Slot);
		}

		FString Serialized;
		TSharedRef<TJsonWriter<>> Writer = TJsonWriterFactory<>::Create(&Serialized);
		FJsonSerializer::Serialize(Root, Writer);

		const FString Final = InstanceFilePath(Pid);
		const FString Temp = Final + TEXT(".tmp");
		if (!FFileHelper::SaveStringToFile(Serialized, *Temp))
		{
			UE_LOG(LogAgentBridge, Warning, TEXT("实例文件写入失败（不影响端点本身）: %s"), *Temp);
			return;
		}
		IFileManager::Get().Move(*Final, *Temp, /*bReplace=*/true, /*bEvenIfReadOnly=*/true);
	}

	void DeleteInstanceFile(uint32 Pid)
	{
		const FString Path = InstanceFilePath(Pid);
		if (IFileManager::Get().FileExists(*Path))
		{
			IFileManager::Get().Delete(*Path, /*RequireExists=*/false, /*EvenReadOnly=*/true);
		}
	}

	bool IsLoopbackPeer(const TSharedPtr<FInternetAddr>& Peer)
	{
		if (!Peer.IsValid())
		{
			return false;
		}
		// FInternetAddr 没有 GetHostAddress，地址字符串只能走 ToString（bAppendPort=false 去掉端口）
		const FString Host = Peer->ToString(false);
		return Host.StartsWith(TEXT("127.")) || Host == TEXT("::1") || Host == TEXT("0:0:0:0:0:0:0:1");
	}

	TUniquePtr<FHttpServerResponse> MakeJsonResponse(const FString& Body, EHttpServerResponseCodes Code)
	{
		TUniquePtr<FHttpServerResponse> Response = FHttpServerResponse::Create(Body, TEXT("application/json"));
		if (Response.IsValid())
		{
			Response->Code = Code;
		}
		return Response;
	}
}

void FAgentHttpServer::Start()
{
	if (Router.IsValid())
	{
		return;
	}

	// 无头 commandlet 不监听端口：离线路径由 commandlet 直接读请求文件
	if (IsRunningCommandlet())
	{
		return;
	}

	// 自动挑端口：先跳过本工程其它实例已经占用的，再逐个尝试绑定。
	// 多实例（同项目开两个 / 两个项目同时开）各自占一个，用户什么都不用配。
	FHttpServerModule& Module = FModuleManager::LoadModuleChecked<FHttpServerModule>(TEXT("HTTPServer"));

	const TSet<uint32> UsedPorts = CollectUsedPorts();

	uint32 BoundPort = 0;
	for (uint32 Offset = 0; Offset < PortScanRange; ++Offset)
	{
		const uint32 Candidate = BasePort + Offset;
		if (UsedPorts.Contains(Candidate))
		{
			UE_LOG(LogAgentBridge, Display, TEXT("端口 %u 已被本工程另一个实例使用，跳过"), Candidate);
			continue;
		}
		TSharedPtr<IHttpRouter> CandidateRouter = Module.GetHttpRouter(
			Candidate, /*bFailOnBindFailure=*/true);
		if (CandidateRouter.IsValid())
		{
			Router = CandidateRouter;
			BoundPort = Candidate;
			break;
		}
	}

	if (!Router.IsValid())
	{
		UE_LOG(LogAgentBridge, Error,
			TEXT("Agent Bridge 端点绑定失败：%u~%u 全部不可用。")
			TEXT("排查：netstat -ano | findstr :%u"),
			BasePort, BasePort + PortScanRange - 1, BasePort);
		return;
	}
	Port = BoundPort;

	RouteHandles.Add(Router->BindRoute(
		FHttpPath(InvokePath),
		EHttpServerRequestVerbs::VERB_POST,
		FHttpRequestHandler::CreateRaw(this, &FAgentHttpServer::HandleInvoke)));

	RouteHandles.Add(Router->BindRoute(
		FHttpPath(HealthPath),
		EHttpServerRequestVerbs::VERB_GET,
		FHttpRequestHandler::CreateRaw(this, &FAgentHttpServer::HandleHealth)));

	RouteHandles.RemoveAll([](const FHttpRouteHandle& Handle) { return !Handle.IsValid(); });

	if (RouteHandles.Num() == 0)
	{
		UE_LOG(LogAgentBridge, Error, TEXT("Agent Bridge 路由注册失败"));
		Router.Reset();
		return;
	}

	Module.StartAllListeners();

	const uint32 SelfPid = FPlatformProcess::GetCurrentProcessId();
	const int32 ToolCount = AgentTools::ListToolNames().Num();

	// 落盘身份：sidecar 靠「工程绝对路径」认实例，靠「心跳」认存活
	WriteInstanceFile(Port, SelfPid, ToolCount);

	if (Port != BasePort)
	{
		UE_LOG(LogAgentBridge, Display,
			TEXT("端口 %u 已被占用，本实例改用 %u（自动挑选，无需配置）"), BasePort, Port);
	}

	UE_LOG(LogAgentBridge, Display,
		TEXT("Agent Bridge 已就绪: http://127.0.0.1:%u%s  (pid %u, tools: %s)"),
		Port, InvokePath, SelfPid, *FString::Join(AgentTools::ListToolNames(), TEXT(", ")));

	// 心跳。编辑器可能被强杀（任务管理器 / 崩溃），那时 Stop() 不会跑，
	// 实例文件就成了指向死端口的残留。定时刷新时间戳，让 sidecar 能识别。
	HeartbeatHandle = FTSTicker::GetCoreTicker().AddTicker(
		FTickerDelegate::CreateLambda([this, SelfPid, ToolCount](float) -> bool
		{
			if (Router.IsValid())
			{
				WriteInstanceFile(Port, SelfPid, ToolCount);
			}
			return true;  // 持续
		}), HeartbeatIntervalSeconds);

	// 启动自检。bind 成功不代表请求真的会到我们这里：端口被别的进程占着时
	// Windows 允许双方都 bind 成功，请求被对面接走。日志写"已就绪"而实际连不上，
	// 是最难排查的一种失败。
	const uint32 ProbePort = Port;
	FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda([ProbePort](float) -> bool
	{
		FHttpModule& Http = FModuleManager::LoadModuleChecked<FHttpModule>(TEXT("HTTP"));
		TSharedRef<IHttpRequest, ESPMode::ThreadSafe> Request = Http.CreateRequest();
		Request->SetURL(FString::Printf(TEXT("http://127.0.0.1:%u%s"), ProbePort, HealthPath));
		Request->SetVerb(TEXT("GET"));
		Request->SetTimeout(5.0f);
		Request->OnProcessRequestComplete().BindLambda(
			[ProbePort](FHttpRequestPtr, FHttpResponsePtr Response, bool bConnected)
			{
				const FString Body = Response.IsValid() ? Response->GetContentAsString() : FString();
				if (bConnected && Body.Contains(TEXT("\"service\":\"agent-bridge\"")))
				{
					return;  // 应答的确实是自己
				}
				UE_LOG(LogAgentBridge, Warning,
					TEXT("Agent Bridge 启动自检失败：http://127.0.0.1:%u%s 没有返回本插件身份。")
					TEXT("多为该端口存在重复绑定（Windows 下双方可能都 bind 成功，请求被对方接走）。")
					TEXT("排查：netstat -ano | findstr :%u"),
					ProbePort, HealthPath, ProbePort);
			});
		Request->ProcessRequest();
		return false;  // 一次性
	}), 2.0f);
}

void FAgentHttpServer::Stop()
{
	if (HeartbeatHandle.IsValid())
	{
		FTSTicker::GetCoreTicker().RemoveTicker(HeartbeatHandle);
		HeartbeatHandle.Reset();
	}

	// 正常退出时删掉自己的身份文件；强杀留下的残留由 sidecar 用心跳识别
	if (Port != 0)
	{
		DeleteInstanceFile(FPlatformProcess::GetCurrentProcessId());
	}

	if (Router.IsValid())
	{
		for (FHttpRouteHandle& Handle : RouteHandles)
		{
			if (Handle.IsValid())
			{
				Router->UnbindRoute(Handle);
			}
		}
	}
	RouteHandles.Reset();
	Router.Reset();
	// HTTPServer 是共享模块，其他系统可能也在监听；只解绑自己的路由。
}

bool FAgentHttpServer::IsRunning() const
{
	return Router.IsValid() && RouteHandles.Num() > 0;
}

bool FAgentHttpServer::HandleHealth(const FHttpServerRequest& Request, const FHttpResultCallback& OnComplete)
{
	if (!IsLoopbackPeer(Request.PeerAddress))
	{
		OnComplete(MakeJsonResponse(TEXT("{\"ok\":false,\"error\":\"loopback only\"}"), EHttpServerResponseCodes::Forbidden));
		return true;
	}

	// pid 与 projectPath 一起返回：sidecar 即使没读到实例文件，
	// 也能用这两个字段确认"这个端口上是不是我要操作的那个工程"。
	const FString Body = FString::Printf(
		TEXT("{\"ok\":true,\"service\":\"agent-bridge\",\"port\":%u,\"pid\":%u,")
		TEXT("\"project\":\"%s\",\"projectPath\":\"%s\"}"),
		Port, FPlatformProcess::GetCurrentProcessId(),
		FApp::GetProjectName(), *ProjectFileAbsolutePath().Replace(TEXT("\\"), TEXT("/")));
	OnComplete(MakeJsonResponse(Body, EHttpServerResponseCodes::Ok));
	return true;
}

bool FAgentHttpServer::HandleInvoke(const FHttpServerRequest& Request, const FHttpResultCallback& OnComplete)
{
	if (!IsLoopbackPeer(Request.PeerAddress))
	{
		UE_LOG(LogAgentBridge, Warning, TEXT("拒绝非回环请求: %s"),
			Request.PeerAddress.IsValid() ? *Request.PeerAddress->ToString(false) : TEXT("<unknown>"));
		OnComplete(MakeJsonResponse(TEXT("{\"ok\":false,\"error\":\"loopback only\"}"), EHttpServerResponseCodes::Forbidden));
		return true;
	}

	FString Body;
	FFileHelper::BufferToString(Body, Request.Body.GetData(), Request.Body.Num());
	if (Body.IsEmpty())
	{
		OnComplete(MakeJsonResponse(TEXT("{\"ok\":false,\"error\":\"empty body\"}"), EHttpServerResponseCodes::BadRequest));
		return true;
	}

	// UObject 只能在游戏线程访问：整体投递过去并等待结果。
	// 游戏线程被长任务（编译、加载）占住时客户端会超时，这是可接受的失败模式。
	FString ResponseJson;
	FGraphEventRef Task = FFunctionGraphTask::CreateAndDispatchWhenReady(
		[&Body, &ResponseJson]()
		{
			AgentTools::InvokeFromString(Body, ResponseJson);
		},
		TStatId(), nullptr, ENamedThreads::GameThread);

	if (Task.IsValid())
	{
		FTaskGraphInterface::Get().WaitUntilTaskCompletes(Task);
	}

	if (ResponseJson.IsEmpty())
	{
		OnComplete(MakeJsonResponse(TEXT("{\"ok\":false,\"error\":\"dispatch failed\"}"), EHttpServerResponseCodes::ServerError));
		return true;
	}

	OnComplete(MakeJsonResponse(ResponseJson, EHttpServerResponseCodes::Ok));
	return true;
}
