# Unreal AgentBridge

[English](README.md) | [简体中文](README-zh_CN.md)

*面向 Unreal Engine 编辑器工具的本地 MCP 桥。*

本文件是中文 README。英文版见 [README.md](README.md)，英文按 ASD-STE100 简化技术英语风格编写：短句、主动语态、祈使句步骤、一词一义。工具与 Flowwright 扩展的详细说明拆分在 `Docs/zh_CN/`。

## 1. 概述

Unreal AgentBridge 是一个 Unreal Engine 插件。它向外部 Agent（Claude Code、Codex、Cursor 或 Flowwright Flow）提供一组工具，能力包括：

- 读写 DataTable 与 DataAsset；
- 搭建与修改 UMG 控件布局；
- 控制编辑器会话与 PIE；
- 观察游戏世界；
- 在常规工具不足时执行 Python 脚本。

插件可装入任意 UE 工程，不依赖任何游戏模块。仓库还包含可选的 Flowwright 扩展。

### 命名与版本

仓库与产品名是 `UnrealAgentBridge`（`github.com/godot42x/UnrealAgentBridge`）。插件、模块、路径与技术标识保持 `AgentBridge`。安装路径是 `<Project>/Plugins/AgentBridge`。

以下三处使用同一版本号（`0.3.0`）：`AgentBridge.uplugin`（`VersionName`）、`Tools/agent_bridge.py`（`SERVER_VERSION`）与 `FlowwrightExtension/agent_bridge_flowwright/__init__.py`（`__version__`）。

## 2. 快速开始

### 2.1 安装插件

1. 把本仓库克隆到 `<Project>/Plugins/AgentBridge`。
2. 打开 `<Project>.uproject`。
3. 加入 `{"Name": "AgentBridge", "Enabled": true}`。
4. 需要整体关闭时，把 `"Enabled"` 改为 `false`。

`AgentBridge.uplugin` 还会启用 `EnhancedInput` 与 `PythonScriptPlugin`。

### 2.2 配置 MCP 客户端

把 `.mcp.json` 放在项目根目录，并从项目根目录启动 Agent。

```json
{
  "mcpServers": {
    "agent-bridge": {
      "command": "py",
      "args": ["-3", "c:/path/to/YourProject/Plugins/AgentBridge/Tools/agent_bridge.py"]
    }
  }
}
```

规则：

- Windows 使用 `py` 加 `-3`。`py` 是 Python Launcher，会选中真正的 Python 3，不会使用 Microsoft Store 的 stub。
- macOS / Linux 使用 `python3`，不加 `-3`。
- 不要加 `env` 块，也不要设置端口：端口由插件自动选择。
- sidecar 只依赖 Python 标准库，不需要 `uv` 或 shell 包装层。

### 2.3 运行自检

在项目根目录运行：

```bash
py -3 Plugins/AgentBridge/Tools/agent_bridge.py --doctor
```

配置正确时所有项都显示 `[OK]`。`live_endpoint` 可以显示 `[--]`，这不是错误，只表示编辑器没开，sidecar 会使用离线后端。

检查项包括：Python 解释器（不是 Store stub）、工程文件、`UnrealEditor-Cmd.exe`、端点健康（`/agent/health`）、工具清单、AssetRegistry 就绪度、工程名匹配、Python 门禁与编辑器写门禁。

`--print-config` 输出可直接粘贴的 `.mcp.json` 片段（使用当前解释器路径）。

### 2.4 第一次调用

先调 `help`。`help` 按运行时真实状态返回项目、后端、端口、构建目标与推荐调用顺序。再调 `status`，返回里的 `backend` 字段是 `live` 或 `offline`。

## 3. 架构

### 3.1 两个宿主，一个语义层

两条执行路径使用相同的工具名与参数：

- **在线路径**：Agent 调用已打开编辑器的 HTTP 端点 `127.0.0.1:<port>/agent/invoke`，延迟为毫秒级。
- **离线路径**：sidecar 启动 `UnrealEditor-Cmd.exe -run=AgentBridgeCommandlet`，每次调用耗时数十秒。

两条路径都进入引擎里的 `AgentTools::InvokeFromString`，它是唯一语义层。MCP 协议只存在于 sidecar，引擎侧不知道 MCP。

```
MCP client ──stdio──> Tools/agent_bridge.py ──┬─ HTTP → 127.0.0.1:<port>/agent/invoke  (open editor)
                                              └─ process → UnrealEditor-Cmd.exe -run=AgentBridgeCommandlet
                                                                 ↓
                                                    AgentTools::InvokeFromString
                                                                 ↓
                                     Asset / Widget / Editor / Game tool handlers
```

### 3.2 组成

| 部分 | 位置 | 作用 |
|---|---|---|
| `AgentBridgeRuntime` | `Source/AgentBridgeRuntime/` | Runtime 模块，编辑器和游戏都会加载。包含 HTTP 端点、实例注册、工具注册表、核心工具（`ping` / `batch` / `log_tail`）、12 个 `game_*` 世界工具与视口内 overlay。 |
| `AgentBridgeEditor` | `Source/AgentBridgeEditor/` | 仅编辑器加载的模块。向 Runtime 注册表注册资产、控件、Slate/编辑器 UI、改动日志、Python、Live Coding 与编辑器会话工具，并包含全桌面 overlay。 |
| Sidecar | `Tools/agent_bridge.py` | 零依赖 MCP stdio 服务，负责后端选择与工具暴露。 |
| 离线宿主 | `UAgentBridgeCommandlet` | 在 `UnrealEditor-Cmd.exe` 里执行一次请求。 |
| Flowwright 扩展 | `FlowwrightExtension/` | 可选。提供 22 个 `ue.*` Action、host driver、暖池与资产/改动日志策略。 |

`AgentBridgeRuntime` 模块不得引用编辑器专属模块：`UnrealEd`、`LevelEditor`、`UMGEditor`、`PythonScriptPlugin`、`LiveCoding`。`AgentBridgeEditor` 依赖 `AgentBridgeRuntime`。在编辑器进程里，两个模块共用一个 HTTP 端点与一套信封。

### 3.3 端点开关

| 配置 | 宿主 | 默认 |
|---|---|---|
| `-AgentBridge`（命令行） | 任意宿主 | 强制开启端点 |
| `-NoAgentBridge`（命令行） | 任意宿主 | 强制关闭端点 |
| `Config/DefaultGame.ini` 的 `[AgentBridge] EditorServer=true` | 编辑器 | `true` |
| `Config/DefaultGame.ini` 的 `[AgentBridge] RuntimeServer=true` | 游戏（`-game` / 打包） | `false` |

### 3.4 端口选择与实例文件

- 插件没有端口配置项。它从 `8731` 到 `8750` 依次尝试端口。
- 它跳过本工程其他实例已占用的端口。
- 每个编辑器写入 `<Project>/Saved/AgentBridge/instance-<pid>.json`，字段包括 `pid`、`port`、`host`、`project`、`projectPath`、`engineVersion`、`toolCount`、`slot`、`heartbeatUtc`。
- 写入是原子的（先写 `.tmp` 再移动）。心跳每 5 秒刷新。正常退出时删除文件。
- sidecar 按工程绝对路径匹配实例，不把端口当作身份：端口重启后可能变化。
- 心跳超过 30 秒视为过期，sidecar 还会检查进程 ID；超过 300 秒一律视为残留。

判断端点是否可用要看 `/agent/health` 是否返回 `{"ok":true,...}`，端口处于 `LISTENING` 不算。实测进程启动后约 16–28 秒端点才真正就绪。

### 3.5 多实例与 slot

同一工程存在两个或更多在线实例时，sidecar 不自动选择。两个编辑器各持一份资产内存，保存时会静默覆盖对方。sidecar 返回冲突并列出各实例。

| 情况 | sidecar 行为 |
|---|---|
| 设置了 `--slot <slot>` 或 `AGENT_BRIDGE_SLOT=<slot>` | 只匹配该 slot；不存在时明确报错。 |
| 未指定 slot，只有一个实例 | 直接使用。 |
| 未指定 slot，没有实例 | 尝试 `127.0.0.1:8731`（启动宽限期或旧版插件）。 |
| 未指定 slot，两个或更多实例 | 报冲突，不猜测。 |

没有 `slot` 字段的旧实例文件按 `slot-0` 处理。暖池用 `-AgentBridgeSlot=slot-N` 为每个 slot 启动一个编辑器。多个 slot 同时存活时，使用显式 slot 路由。

### 3.6 为什么只有两条路径

不提供常驻无头编辑器服务。UE 运行时不长期锁定资产；保存时先写临时文件，再改名覆盖目标。这条路径没有跨进程互斥。两个引擎进程各持同一包的内存时，后保存的一方会静默覆盖对方。因此：

- 编辑器开着时直接用它的端点：一个进程、一份资产内存、单一写入者。
- 编辑器关着时用离线 commandlet；多个操作合并进一次 `run_batch`。

### 3.7 设计原则：插件不猜项目布局

| 事项 | 由谁决定 |
|---|---|
| 内容目录（`/Game/Data`？`/Game/Config/Data`？） | Agent 用文件系统查看 `Content/` 结构，再向 `list_assets` 显式传 `dir`。 |
| 构建目标名 | 读取 `Source/*.Target.cs` 中 `Type=TargetType.Editor` 的目标；推导失败才要求显式传 `target`。 |
| 引擎位置 | 解析 `Intermediate/ProjectFiles/UECommon.props`，再从编辑器路径反推。 |

`list_assets` 不传 `dir` 时只扫 `/Game`；目录启发式会把上一个项目的习惯带进来。

## 4. 工具

工具清单与各工具用法见 [Docs/zh_CN/Tools.md](Docs/zh_CN/Tools.md)，包含：工具清单、资产工具、控件搭建工具、热重载、编辑器会话 / PIE 与游戏世界、Python 逃生舱、批量。

sidecar 默认暴露 40 个工具加 `help`；设置 `AGENT_BRIDGE_ENABLE_PYTHON=1` 后增加 `run_python`。所有工具都接受 `backend` 参数：`auto`（默认）、`live`、`offline`。`auto` 在每次调用前通过 `/agent/health` 探活，不缓存结果。live-only 工具在没有编辑器端点时直接报错。`status` 映射到引擎工具 `ping`，`run_batch` 映射到引擎工具 `batch`。

## 5. 安全规则

四条运行时硬规则的唯一出处是 `.agent/skills/agent-bridge/SKILL.md` 的「四条硬规则」；调用写工具或关闭编辑器前先读该节。四条规则是：`import_asset` 先 `dryRun`、新反射类型须完整编译并重启、关编辑器先问用户、离线用 `run_batch`。

以下是桥接层特有的规则：

- 端点只接受回环 peer 且无认证，不要暴露到网络。
- 对在线编辑器的写操作默认被拒绝：sidecar 的写工具（`import_asset`、`set_object_property`、`create_asset`、`run_python`）在 `host=editor` 时会报错。改用 `backend=offline`，或在确认编辑器没有未保存改动后设置 `AGENT_BRIDGE_ALLOW_EDITOR_WRITE=1`。
- `run_python` 默认关闭且有两道门禁（见 [Tools.md §4.6](Docs/zh_CN/Tools.md)），常规读写工作不要打开它。
- 改动日志不回滚资产内容，只归类脏状态并清除测试包脏标记。Flow 不得写入或不得复用编辑器时，使用 Flowwright 的 `asset_policy=read_only` 或 `cold`。

## 6. 配置与诊断

### 6.1 环境变量

所有环境变量都是可选的。

| 变量 | 默认 | 作用 |
|---|---|---|
| `AGENT_BRIDGE_PROJECT` | 向上查找 `*.uproject` | 工程路径 |
| `UNREAL_EDITOR_CMD` | 自动解析 | 离线宿主的 `UnrealEditor-Cmd.exe` |
| `AGENT_BRIDGE_ENGINE` | 注册表 `HKCU\Software\Epic Games\Unreal Engine\Builds` | 源码引擎根目录 |
| `AGENT_BRIDGE_TIMEOUT` | `900` | 离线单次调用超时（秒） |
| `AGENT_BRIDGE_BUILD_TIMEOUT` | `1800` | 离线编译超时（秒） |
| `AGENT_BRIDGE_ENABLE_PYTHON` | `0` | 是否在 sidecar 暴露 `run_python` |
| `AGENT_BRIDGE_SLOT` | — | 路由到指定编辑器 slot（也可用 `--slot`） |
| `AGENT_BRIDGE_ALLOW_EDITOR_WRITE` | `0` | 允许 sidecar 写工具（`import_asset`、`set_object_property`、`create_asset`、`run_python`）对在线编辑器执行 |

### 6.2 离线成本

每次离线调用都会启动一次完整引擎进程（约 30–90 秒，取决于工程与机器）。`run_batch` 只付一次启动成本。频繁改表、查 UI 布局时保持编辑器打开，在线路径是毫秒级。实际耗时以 `status` 与日志为准。

### 6.3 常见故障

| 现象 | 原因 | 处理 |
|---|---|---|
| 每次调用都很慢 | 编辑器没开，走了离线后端 | 看 `--doctor` 的 `live_endpoint`，打开编辑器 |
| 编辑器刚开就慢 | 端点尚未就绪（16–28 秒） | 等 `/agent/health` 返回 `{"ok":true}` |
| `status` 报多实例冲突 | 同工程开了多个编辑器 | 用 `--slot <slot>` 或 `AGENT_BRIDGE_SLOT` 显式路由，或让用户关闭多余实例 |
| 日志报「启动自检失败」 | 端口被其他进程占用 | `netstat -ano \| findstr :8731` 查占用者；插件也会跳过已占用端口 |
| `create_asset` 找不到类 | 新结构未编译进进程 | 关编辑器 → `hot_reload` → 重开编辑器 → `list_row_structs` |
| 看不见 `run_python` 工具 | sidecar 门禁未开 | 设置 `AGENT_BRIDGE_ENABLE_PYTHON=1` |
| `run_python` 报门禁未开启 | 引擎侧门禁未开 | 控制台 `AgentBridge.EnablePython 1`，或以 `-AgentBridgeEnablePython` 启动 |
| `list_assets` 结果为空 | 没传 `dir`，默认只扫 `/Game` | 先看 `Content/` 结构，再传 `dir` |
| WBP 运行期 `nullptr` | BindWidget 名字不匹配 | 用 `export_widget_tree` 查 `bindings` 与 `warnings` |
| `--doctor` 的 `live_endpoint` 为 `[--]` | 编辑器没开 | 不是错误，可用离线后端 |

## 7. Flowwright 扩展

扩展的完整说明见 [Docs/zh_CN/FlowwrightExtension.md](Docs/zh_CN/FlowwrightExtension.md)，包含：定位、接入与版本、Provider 选项、Action 与测试。

`FlowwrightExtension/` 是可选的 Flowwright 扩展。插件与 sidecar 不需要 Flowwright。扩展与 AgentBridge 同仓同版本（`0.3.0`），没有独立的中间层包。扩展只依赖 `flowwright` core（`>=0.4.2,<1`，API 6）。

## 8. 仓库结构

```
AgentBridge.uplugin                 Plugin descriptor（2 个模块，版本 0.3.0）
Source/
  AgentBridgeRuntime/               Runtime 模块：HTTP 端点、注册表、game_* 工具、视口 overlay
  AgentBridgeEditor/                Editor 模块：资产、控件、编辑器 UI、改动日志、Python、会话、桌面 overlay
Tools/agent_bridge.py               MCP stdio sidecar（仅标准库）
Resources/Python/agent_bridge_runner.py   run_python 包装器
Docs/WidgetWriteTools-Design.md     控件写工具契约
Docs/zh_CN/Tools.md                 中文工具参考（README §4）
Docs/zh_CN/FlowwrightExtension.md   中文 Flowwright 扩展参考（README §7）
FlowwrightExtension/                可选 Flowwright 扩展：manifest、provider、host、pool、22 个 Action、测试
.agent/skills/agent-bridge/SKILL.md 随插件分发的 Agent 工作流知识
README.md                           英文用户指南
README-zh_CN.md                     本中文用户指南
AGENTS.md                           Agent 与开发者约定、契约、踩坑记录
```

## 9. 开发

- sidecar 语法快检：`py -3 -m py_compile Tools/agent_bridge.py`。
- sidecar 自检：`py -3 Tools/agent_bridge.py --doctor`。
- 扩展测试：见 [FlowwrightExtension.md §7.5](Docs/zh_CN/FlowwrightExtension.md)，需要 `flowwright>=0.4.2,<1`。
- C++ 自动化测试：`Source/AgentBridgeEditor/Private/Tests/AgentChangeJournalTests.cpp`。
- 编辑器开着时不要跑完整 `Build.bat`，UBT 无法写入被占用的二进制。先问用户，保存并关闭编辑器。
- 新增工具要同步所有层，清单见 `AGENTS.md` §3。
- 代码注释写清根因：解释"为什么这么做"，而不是复述代码。

### 文档索引

| 文档 | 内容 |
|---|---|
| `README.md` | 英文用户指南 |
| `README-zh_CN.md` | 中文用户指南（本文件） |
| `Docs/zh_CN/Tools.md` | 中文工具参考：工具清单、资产、控件、热重载、会话与游戏世界、Python、批量 |
| `Docs/zh_CN/FlowwrightExtension.md` | 中文 Flowwright 扩展参考：定位、接入、Provider 选项、Action、测试 |
| `AGENTS.md` | Agent 与开发者约定、契约、踩坑记录 |
| `Docs/WidgetWriteTools-Design.md` | 控件写工具契约与引擎事实 |
| `FlowwrightExtension/README.md` | 扩展目录、用法与测试 |
| `FlowwrightExtension/docs/bridge-protocol-v1.md` | 桥接协议 v1 |
| `.agent/skills/agent-bridge/SKILL.md` | 随插件分发的 Agent 工作流知识 |
| `help` 工具 | 运行时状态与推荐调用顺序 |

## 10. 已知限制

- 端点只接受回环 peer 且无认证，不要暴露到网络。
- HTTP 请求投递到游戏线程并同步等待。编译或加载大资产时客户端可能超时。
- `import_asset` 的 JSON 走 MCP 文本通道，超大表会明显变慢；小改动优先用 `set_object_property`。
- 没有行级读写工具；行级操作使用 `export_asset` → 修改 JSON → `import_asset`。
- `run_python` 无法真正中断，死循环会挂住进程；长脚本请用离线后端。
- Live Coding 不能新增 `UCLASS`、`USTRUCT`、`UENUM`，也不能改头文件布局；这类改动走完整编译。
- `set_object_property` 不支持 Instanced 子对象。
- 改动日志只归类脏状态，不回滚资产内容。
- `export_widget_tree` 返回格式化 `LayoutData` 字符串，写工具使用独立的 typed schema；"导出 → 改 JSON → 回灌"闭环尚未完整实现。
