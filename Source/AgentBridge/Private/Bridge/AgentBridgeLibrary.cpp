#include "Bridge/AgentBridgeLibrary.h"

#include "Bridge/AgentPythonRunner.h"
#include "Bridge/AgentToolDispatcher.h"

namespace
{
	/** 把字符串安全地转成 JSON 字符串字面量（含引号与转义） */
	FString QuoteJsonString(const FString& Value)
	{
		return FString::Printf(TEXT("\"%s\""), *Value.Replace(TEXT("\\"), TEXT("\\\\")).Replace(TEXT("\""), TEXT("\\\"")));
	}
}

FString UAgentBridgeLibrary::CallTool(const FString& Tool, const FString& ArgsJson)
{
	// 参数拼装：工具名与参数都用 JSON 字面量写入，避免手工拼串产生非法 JSON
	const FString Request = FString::Printf(
		TEXT("{\"tool\": %s, \"args\": %s}"),
		*QuoteJsonString(Tool),
		ArgsJson.IsEmpty() ? TEXT("{}") : *ArgsJson);

	FString Response;
	AgentTools::InvokeFromString(Request, Response);
	return Response;
}

FString UAgentBridgeLibrary::ListTools()
{
	TArray<FString> Names = AgentTools::ListToolNames();

	FString Array = TEXT("[");
	for (int32 Index = 0; Index < Names.Num(); ++Index)
	{
		if (Index > 0)
		{
			Array += TEXT(", ");
		}
		Array += QuoteJsonString(Names[Index]);
	}
	Array += TEXT("]");
	return Array;
}

bool UAgentBridgeLibrary::IsPythonGateOpen()
{
	return AgentPython::IsEnabled();
}
