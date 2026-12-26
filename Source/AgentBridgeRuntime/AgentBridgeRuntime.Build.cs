using UnrealBuildTool;

/**
 * Runtime 模块（Type: Runtime）：编辑器和游戏进程都会加载。
 *
 * 这里只放运行期可用的能力：HTTP 端点与实例注册、工具注册表/信封、游戏世界工具（game_*）
 * 与视口内 overlay。不要在本模块里引用 UnrealEd / LevelEditor / UMGEditor / PythonScriptPlugin /
 * LiveCoding —— 那些属于 AgentBridgeEditor（Type: Editor）。
 */
public class AgentBridgeRuntime : ModuleRules
{
	public AgentBridgeRuntime(ReadOnlyTargetRules Target) : base(Target)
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
				"HTTPServer",
				"HTTP",
				"Sockets",
				"InputCore",
				"EnhancedInput",
				"Slate",
				"SlateCore",
				"ApplicationCore",
			}
		);
	}
}
