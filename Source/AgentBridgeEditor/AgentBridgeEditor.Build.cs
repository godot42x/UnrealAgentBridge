using UnrealBuildTool;

/**
 * Editor 模块（Type: Editor）：只在编辑器二进制里加载。
 *
 * 资产/控件/编辑器 UI/改动日志/Python 逃生舱/Live Coding/编辑器会话（PIE 启停、打开地图、
 * 关闭编辑器）与全桌面 overlay 都在这里；启动时把自己的工具注册进 AgentBridgeRuntime 的
 * 工具注册表，与 Runtime 共用一个 HTTP 端点和信封。
 */
public class AgentBridgeEditor : ModuleRules
{
	public AgentBridgeEditor(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;

		PublicDependencyModuleNames.AddRange(
			new string[]
			{
				"Core",
				"CoreUObject",
				"Engine",
				"Json",
				"JsonUtilities",
				"AgentBridgeRuntime",
				"UnrealEd",
				"EditorFramework",
				"AssetRegistry",
				"InputCore",
				"Slate",
				"SlateCore",
				"ApplicationCore",
				"UMG",
				"UMGEditor",
				"LevelEditor",
				"SourceControl",
				"Projects",
				"PythonScriptPlugin",
			}
		);

		// Live Coding 只在 Windows 上有（Engine/Source/Developer/Windows/LiveCoding）。
		// 其它平台没有这个模块，硬依赖会直接编译失败，所以按平台条件加。
		if (Target.Platform == UnrealTargetPlatform.Win64)
		{
			PrivateDependencyModuleNames.Add("LiveCoding");
			PublicDefinitions.Add("AGENTBRIDGE_WITH_LIVECODING=1");
		}
		else
		{
			PublicDefinitions.Add("AGENTBRIDGE_WITH_LIVECODING=0");
		}
	}
}
