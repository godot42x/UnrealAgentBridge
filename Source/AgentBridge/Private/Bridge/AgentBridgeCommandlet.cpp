#include "Bridge/AgentBridgeCommandlet.h"

#include "Bridge/AgentToolDispatcher.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "HAL/FileManager.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"

DEFINE_LOG_CATEGORY_STATIC(LogAgentBridgeCommandlet, Log, All);

UAgentBridgeCommandlet::UAgentBridgeCommandlet(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	// 退出码只由 Main 决定：引擎日志里的任何 Error 都不该把成功改成失败
	UseCommandletResultAsExitCode = true;
}

int32 UAgentBridgeCommandlet::Main(const FString& FullCommandLine)
{
	UE_LOG(LogAgentBridgeCommandlet, Display, TEXT("===== Agent Bridge Commandlet ====="));

	TArray<FString> Tokens;
	TArray<FString> Switches;
	TMap<FString, FString> Params;
	ParseCommandLine(*FullCommandLine, Tokens, Switches, Params);

	const FString RequestFile = Params.FindRef(TEXT("Request"));
	if (RequestFile.IsEmpty())
	{
		UE_LOG(LogAgentBridgeCommandlet, Error, TEXT("缺少必填参数 -Request=<请求 JSON 文件>"));
		return 1;
	}

	FString RequestJson;
	if (!FFileHelper::LoadFileToString(RequestJson, *RequestFile))
	{
		UE_LOG(LogAgentBridgeCommandlet, Error, TEXT("读取请求文件失败: %s"), *RequestFile);
		return 1;
	}

	// 无头启动时 AssetRegistry 为空，不扫描会导致 list_assets 空结果、按包名找资产失败
	bool bScan = true;
	if (const FString* Scan = Params.Find(TEXT("Scan")))
	{
		bScan = !Scan->Equals(TEXT("0"));
	}
	if (bScan)
	{
		UE_LOG(LogAgentBridgeCommandlet, Display, TEXT("扫描 AssetRegistry（全库）..."));
		FAssetRegistryModule& AssetRegistryModule = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry"));
		AssetRegistryModule.Get().SearchAllAssets(true);
	}

	FString ResponseJson;
	const bool bOk = AgentTools::InvokeFromString(RequestJson, ResponseJson);

	UE_LOG(LogAgentBridgeCommandlet, Display, TEXT("[响应] %s"), *ResponseJson);

	const FString ResponseFile = Params.FindRef(TEXT("Response"));
	if (!ResponseFile.IsEmpty())
	{
		const FString Dir = FPaths::GetPath(ResponseFile);
		if (!Dir.IsEmpty())
		{
			IFileManager::Get().MakeDirectory(*Dir, true);
		}

		if (!FFileHelper::SaveStringToFile(ResponseJson, *ResponseFile, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
		{
			UE_LOG(LogAgentBridgeCommandlet, Error, TEXT("写入响应文件失败: %s"), *ResponseFile);
			return 1;
		}
		UE_LOG(LogAgentBridgeCommandlet, Display, TEXT("响应已写入: %s"), *ResponseFile);
	}

	UE_LOG(LogAgentBridgeCommandlet, Display, TEXT("===== 结束，退出码 %d ====="), bOk ? 0 : 1);
	return bOk ? 0 : 1;
}
