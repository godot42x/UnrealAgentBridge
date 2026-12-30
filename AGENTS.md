# AGENTS.md

本文件面向在本仓库工作的 AI Agent 与开发者。它记录**跨文件契约、构建/测试方式、设计约定与踩过的坑**。具体行为以代码、测试和 `README.md` 为准。

## 1. 仓库结构与边界

| 路径 | 职责 | 边界 |
|---|---|---|
| `Source/AgentBridgeRuntime/` | **Runtime 模块**（Runtime，编辑器和游戏都加载）：HTTP 端点与实例注册、工具注册表/信封、核心工具（`ping` / `batch` / `log_tail`）、12 个 `game_*` 世界工具、视口内 overlay。 | **不得**引用编辑器专属模块：`UnrealEd` / `LevelEditor` / `UMGEditor` / `PythonScriptPlugin` / `LiveCoding`。 |
| `Source/AgentBridgeEditor/` | **Editor 模块**（Editor，仅编辑器二进制）：资产 / 控件 / Slate 编辑器 UI / 改动日志 / Python 逃生舱 / Live Coding / 编辑器会话（`editor_open_map`、`pie_start` / `pie_stop` / `pie_state`、`close_editor`）/ 全桌面 overlay。依赖 `AgentBridgeRuntime`，向 Runtime 的注册表注册 handler。 | Live Coding 只在 Win64 可用，由 `AgentBridgeEditor.Build.cs` 定义 `AGENTBRIDGE_WITH_LIVECODING`；非 Windows 走降级分支。 |
| `Tools/agent_bridge.py` | 零依赖 sidecar（仅标准库），实现 MCP stdio 协议与后端选择（`auto` / `live` / `offline`）。 | MCP 协议只存在于此；引擎侧只接受窄信封 `{tool, args}` → `{ok, data, error, logs, vcs}`。stdout 只走 MCP，日志写 stderr。 |
| `Resources/Python/agent_bridge_runner.py` | `run_python` 的固定包装器：捕获 stdout/stderr、`RESULT`，写 `result.json`。 | 不要把它和用户脚本混在一起；结果走文件而非返回值。 |
| `FlowwrightExtension/` | 可选的 Flowwright 扩展：manifest、`AgentBridgeProvider`、`AgentBridgeHostDriver`、warm pool/reaper、22 个 `ue.*` Action。 | 只依赖 `flowwright>=0.4.2,<1`（API 6）；与插件/sidecar 同版本，没有独立中间层包。 |
| `Docs/`、`.agent/skills/agent-bridge/SKILL.md`、`README.md`、`README-zh_CN.md` | 设计契约、随插件分发的 agent 工作流知识、双语文档。 | `README.md` 是英文版（ASD-STE100 风格），`README-zh_CN.md` 是中文版（工具与扩展细节拆在 `Docs/zh_CN/`），两者顶部用 markdown link 互相切换；其余文档用中文。 |

单一语义层是 `AgentTools::InvokeFromString`（`Source/AgentBridgeRuntime/Private/Bridge/AgentToolRegistry.cpp`）。在线 HTTP、离线 commandlet、`batch` 都走它。**不要另写一条执行路径**，否则行为会漂移。

## 2. 构建与测试

- **扩展单测**（`test_extension.py` / `test_extension_runtime.py` 需要 `flowwright>=0.4.2,<1`；`test_tool_contract.py` / `test_sidecar_slot.py` 不需要）：
  ```bash
  cd FlowwrightExtension
  python -m pip install -r requirements.txt
  python -m unittest discover -s tests -t . -v
  ```
  - 改过工具名、参数、读写分类或扩展协议常量后，必须跑 `test_tool_contract.py`。
- **sidecar 语法快检**：`py -3 -m py_compile Tools/agent_bridge.py`
- **sidecar 环境自检**：`py -3 Tools/agent_bridge.py --doctor`
- **C++ 自动化测试**：`Source/AgentBridgeEditor/Private/Tests/AgentChangeJournalTests.cpp`（UE Automation Test）。
- **不要**在编辑器开着时跑完整 `Build.bat`：UBT 无法写入被占用的产物。先征得用户同意，再 `close_editor {save:true}`，或让用户手动关闭。只改 `.cpp` 函数体时用 Live Coding（`hot_reload`）。
- 离线编译默认带 `-NoUba -NoParallelExecutor`，防止执行器把真实编译错误吞成 `Exited with error code 1`。改过含反射宏的头文件却得到 `uhtWroteNothing` 时，清空 `Intermediate/Build/Win64/UnrealEditor/Inc/<Module>/UHT` 再编译。

## 3. 工具注册契约（最容易漏的地方）

新增、改名或删除工具时，同步以下各处；漏一处会被 `FlowwrightExtension/tests/test_tool_contract.py` 判为漂移：

1. **C++ handler**
   - 编辑器工具：`Source/AgentBridgeEditor/Private/Bridge/AgentEditorTools.cpp` 的 `Handlers()` 静态表。注册行必须写成 `{ TEXT("name"), &ToolXxx }`（contract test 用正则 `TEXT\("..."\), &Tool` 抓取，拆行或改名会漏检）。
   - 运行时工具：`Source/AgentBridgeRuntime/Private/World/AgentGameRuntime.cpp` 的 `RegisterTools`（`game_*`）、`Source/AgentBridgeRuntime/Private/Overlay/AgentOverlay.cpp` 的 `RegisterTools`（`overlay_*`）、`Source/AgentBridgeRuntime/Private/Bridge/AgentToolRegistry.cpp` 的 `RegisterCoreTools`（`ping` / `batch` / `log_tail`）。
2. **sidecar**：`Tools/agent_bridge.py`
   - `tool_definitions()` 加 schema；`TOOL_TO_ENGINE` 加映射（`status` → `ping`、`run_batch` → `batch`）。
   - live-only 工具加入 `LIVE_ONLY_TOOLS`；受在线编辑器写保护的工具加入 `WRITE_TOOLS`。
   - `tool_definitions()` 里的工具名集合必须等于 `TOOL_TO_ENGINE` 的键集合加 `help`。
3. **Flowwright 扩展**（属于 bridge 协议的工具）：`FlowwrightExtension/agent_bridge_flowwright/bridge.py` 的 `READ_ONLY_TOOLS` / `LIVE_TOOLS` / `CHANGE_JOURNAL_TOOLS` / `WRITE_TOOLS`。要作为 Action 暴露时，同步 `FlowwrightExtension/agent_bridge_flowwright/actions/registry.py` 与 `FlowwrightExtension/unreal.actions.json` 快照（`ManifestTests` 会比对两者顺序与名字）。
4. **版本号三处对齐**：`AgentBridge.uplugin` 的 `VersionName`、`Tools/agent_bridge.py` 的 `SERVER_VERSION`、`FlowwrightExtension/agent_bridge_flowwright/__init__.py` 的 `__version__`（`test_plugin_sidecar_and_extension_versions_align` 校验）。
5. **用户文档**：改了面向用户的工具行为，同步 `README.md`、`README-zh_CN.md`（含 `Docs/zh_CN/`）、`.agent/skills/agent-bridge/SKILL.md` 与（如涉及）`FlowwrightExtension/docs/bridge-protocol-v1.md`。

协议兼容：协议 v1 只做加法（新工具/新字段不得改变既有语义）。破坏性修改必须提升 `BRIDGE_PROTOCOL_VERSION`。

## 4. 设计约定与硬规则

运行时调用硬规则（`import_asset` 先 `dryRun`、新反射类型须完整编译并重启、关编辑器先问用户、离线用 `run_batch`）只在 `.agent/skills/agent-bridge/SKILL.md` 的「四条硬规则」维护。本节只记实现侧约束与代码契约。

- **插件不认识业务概念和项目布局**：不得出现特定项目名、项目前缀、机器路径、内部工具名、业务术语或业务弹窗契约。`list_assets` 不传 `dir` 只扫 `/Game`；构建目标从 `Source/*.Target.cs` 推导；引擎位置从 `UECommon.props` 或编辑器路径推导。
- **失败要可操作**：错误信息说明下一步做什么，而不是只说"找不到"；多命中时拒绝并列出候选，不替调用方挑；拿不到数据要报错，不能用空列表冒充成功。
- **端口不可配置**：没有端口环境变量或 ini 项。从 8731 起最多扫 20 个端口，并用 `Saved/AgentBridge/instance-<pid>.json` 协调（不要改成 bind/connect 探测：Windows 下都会给错答案）。心跳 5 秒、30 秒过期、300 秒硬过期。
- **多实例不猜**：同工程多个实例拒绝自动选择；用 `--slot <slot>` 或 `AGENT_BRIDGE_SLOT` 显式路由；无 `slot` 的旧实例按 `slot-0`。
- **`close_editor` 实现约束**：HTTP 响应先回、延迟 2 秒再退出（`QUIT_EDITOR`）；`save` 无默认值；PIE 运行或编译中拒绝关闭；禁止 `taskkill` / `Stop-Process`。操作规则见 `SKILL.md` 规则 3。
- **`import_asset` 实现约束**：字段缺失门禁 + VCS 门禁（`vcsPolicy` 默认 `warn`，`strict` 拒绝）；`dryRun` 不碰资产内存、不计入改动日志。操作规则见 `SKILL.md` 规则 1。
- **Python 两道门禁**（相互独立）：sidecar `AGENT_BRIDGE_ENABLE_PYTHON=1`（工具可见性）+ 引擎 `AgentBridge.EnablePython 1` / `-AgentBridgeEnablePython`（执行边界）。在线模式绝不自动开门；离线路径 sidecar 自动传 `-AgentBridgeEnablePython`。
- **写操作保护**：sidecar 对真编辑器（`host=editor`）默认拒绝 `WRITE_TOOLS`（`import_asset`、`set_object_property`、`create_asset`、`run_python`），除非 `AGENT_BRIDGE_ALLOW_EDITOR_WRITE=1`。扩展侧 `asset_policy=read_only` 在到达桥之前拒绝写工具与逃生舱；`rollback` 明确拒绝（改动日志不能回滚资产内容）。
- **改动日志**：`dryRun` 不计 mutation；`batch` 子调用逐个通过成功观察者 `NotifySuccess` 记录；`run_python` / `editor_exec` 等无法归因的写入进入 `unattributedMutations`，由 dirty guard 按 `journal_policy`（`strict` / `warn` / `off`）处理；`change_journal_discard_test_changes` 只清测试包 dirty 标记，不碰用户脏改动。
- **桌面 overlay**：必须是原生 Win32 分层窗口（`WS_EX_LAYERED` 等 + `UpdateLayeredWindow`），不要换回 Slate `SWindow` + `PerPixel`（本引擎逐像素透明未启用，会整屏黑）。视口 HUD 是挂在 `UGameViewportClient` 上的 Slate leaf widget。
- **控件写入顺序**（契约细节见 `Docs/WidgetWriteTools-Design.md`）：先编译后存盘（编译失败不落盘）；BindWidget 契约硬失败（必需缺失/类型不匹配），可选缺失只给 warning；每个新控件走 `Blueprint->OnVariableAdded` 登记 GUID（不要手写 map）；根控件名不可改；子控件必须给 `name`，且与 `BindWidget` 属性名完全一致。
- **UI 注入**：走 Slate 级注入而非 OS 级 `SendInput`/`PostMessage`（不受安全软件拦截、不需要 DPI 换算）；窗口命中用 `LocateWindowUnderMouse`（`GetInteractiveTopLevelWindows()` 自底向上，正序取首个矩形命中会选错窗口）；`FKey` 必须写成 `const FKey Key = FKey(FName(*Name));`（直接写 `FKey Key(FName(*Name))` 会被解析成函数声明，即 most vexing parse）。
- **`slate_screenshot` 裁剪**：D3D11 `CopySubresourceRegion` 的 rect 必须夹到窗口内（否则 assert 崩编辑器）；夹取落在副本上（入参是 const 引用）。
- **时间与平台**：`AgentBridgeRuntime` 的 HTTP 端点延迟 3 秒启动，等 Sockets 子系统就绪（否则选端口探测全返回空闲，多实例抢同一端口）。`log_tail` 读日志文件必须带 `FILEREAD_AllowWrite`（引擎自己持写句柄）。
- **命名**：世界/运行期工具前缀是 `game_*`（旧名 `pie_*` 已弃用）；PIE 会话控制（`pie_start` / `pie_stop` / `pie_state`）在 Editor 模块，世界状态解析复用 Runtime 的 `AgentGame::GameState`。

## 5. 用户偏好与文档习惯

- 提交被 pre-commit 大小钩子拒绝时，按报错把文件拆小后再提交。
- 写新函数或新规则前，先搜项目里有没有现成的。
- 代码注释与文档用中文；注释解释"为什么这么做"，而不是复述代码。
- 提交前按"插件能原样拷进任意 UE 工程"自查一遍：grep 特定项目前缀、路径、业务术语并清掉。
- 文档采用渐进式披露：`help` 工具（运行时真实状态）→ `.agent/skills/agent-bridge/SKILL.md`（工作流与硬规则）→ `README.md`（完整用户指南）→ `Docs/` / `FlowwrightExtension/docs/`（契约细节）。
- 新增工具时优先更新 `help` 与 `SKILL.md` 的调用规则，避免只写在 README 里。

## 6. 文档索引

| 文档 | 内容 |
|---|---|
| `README.md` | 英文用户指南（ASD-STE100 风格）：快速开始、架构、工具、安全规则、配置、Flowwright 扩展、限制 |
| `README-zh_CN.md` | 中文用户指南（与 `README.md` 内容对应，顶部 markdown link 双向切换） |
| `Docs/zh_CN/Tools.md` | 中文工具参考（`README-zh_CN.md` §4） |
| `Docs/zh_CN/FlowwrightExtension.md` | 中文 Flowwright 扩展参考（`README-zh_CN.md` §7） |
| `Docs/WidgetWriteTools-Design.md` | 控件写工具契约：schema、执行顺序、BindWidget 门禁、实施状态 |
| `FlowwrightExtension/README.md` | 扩展目录结构、接入与测试 |
| `FlowwrightExtension/docs/bridge-protocol-v1.md` | 桥接协议 v1：adapter/client 契约、工具词汇表、host 约定、资产策略 |
| `.agent/skills/agent-bridge/SKILL.md` | 随插件分发的 Agent 工作流知识（四条硬规则、工具速查、故障对照） |
| `help` 工具 | 按运行时状态生成的用法（项目、后端、端口、构建目标、推荐顺序） |
