using UnrealBuildTool;

public class AgentBridge : ModuleRules
{
	public AgentBridge(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;

		PublicDependencyModuleNames.AddRange(
			new string[]
			{
				"Core",
				"CoreUObject",
				"Engine",
				"UnrealEd",
				"EditorFramework",
				"Json",
				"JsonUtilities",
				"AssetRegistry",
				"HTTPServer",
				// 启动自检：绑定成功后回头请求一次 /agent/health，
				// 确认这个端口上应答的确实是本插件（防"端口被别人抢占但双方都 bind 成功"）
				"HTTP",
				// 自动选端口：用 connect 探测端口是否已有人监听
				// （bind 探测在 Windows 的 SO_REUSEADDR 语义下会给出假结论）
				"Sockets",
				"SourceControl",
			}
		);

		PrivateDependencyModuleNames.AddRange(
			new string[]
			{
				"Slate",
				"SlateCore",
				"Projects",
				// Slate 输入事件要用 EKeys / FKey（在 InputCore 里，不在 SlateCore）
				"InputCore",
				// live PIE 输入映射自检（读取当前 EnhancedInput 映射上下文与按键绑定）
				"EnhancedInput",
				// 编辑器 UI 工具（open_tab）：LevelEditor 的 TabManager 才是道具刷新/WorldSettings/Details
				// 这些面板的宿主，全局 TabManager 找不到它们
				"LevelEditor",
				// 窗口铺满工作区（FitWindowToWorkArea）要 FDisplayMetrics::RebuildDisplayMetrics，
				// 它在 ApplicationCore，不在 SlateCore（漏了会 LNK2019）
				"ApplicationCore",
				// 控件树导出（AgentWidgetTreeExport）：UPanelWidget 在 UMG，UWidgetBlueprint 在 UMGEditor
				"UMG",
				"UMGEditor",
				// Python 逃生舱（AgentPythonRunner）：run_python 工具。
				// PythonScriptPlugin 已被项目里的 Niagara 间接启用并编译，故可硬依赖。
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
