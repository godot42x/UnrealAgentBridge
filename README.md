# Agent Bridge

把 UE 编辑器的数据资产能力暴露给外部 agent（Claude Code / Codex / Cursor）。

> **仓库定位**：本插件是独立 Git 仓库（`github.com/godot42x/UnrealAgentBridge`），以 UE 项目插件的形式安装到
> `<Project>/Plugins/AgentBridge`。插件本体（C++ + sidecar）只通过 UE Editor API 和窄 JSON/MCP 端点
> 提供服务，不依赖 Flowwright core、`flowwright-unreal` 或任何特定游戏模块。
> 同时，本仓库在 `flowwright_extension/` 实现 **Flowwright Unreal 扩展**：它依赖通用中间层
> `flowwright-unreal`，而不是反过来被中间层引用；依赖方向是 AgentBridge → flowwright-unreal
> → flowwright core。仓库/产品名已改为 **UnrealAgentBridge**（它专属于 UE），插件/模块/路径等
> 技术标识保持 `AgentBridge`；完整关系与命名决策见 `flowwright-unreal/docs/relationships.md`。

## harness 怎么知道该怎么调

两条通道，互补：

| 通道 | 位置 | 特点 |
|---|---|---|
| **`help` 工具** | MCP `tools/list` 里的一项 | 随协议下发，**100% 可见**，不依赖 harness 是否加载 skill。内容按运行时真实状态生成（项目、后端、端口、构建目标），换项目后自动准确 |
| **skill 文件** | `Plugins/AgentBridge/.agent/skills/agent-bridge/SKILL.md` | 存放更长的**工作流知识**（调用顺序、硬规则、故障对照）。是否能被加载取决于 harness 的 skill 机制 |

推荐做法：接入后先调 `help`，它对当前环境给出确定答案。
需要深入排查时再看 skill。两者内容同源，不会互相矛盾。

> skill 刻意放在**插件目录内**（不是项目根的 `.agent/skills/`），
> 这样插件整套拷到别的项目时用法说明跟着走。

### 一条设计原则：插件不猜项目布局

凡是"项目特有的知识"，插件一律不做假设：

| 事项 | 不猜，交给谁 |
|---|---|
| 内容目录在哪（`/Game/Data`？`/Game/Config/Data`？） | **agent** 用文件系统看 `Content/` 结构，再通过 `list_assets` 的 `dir` 参数显式传入 |
| 构建目标叫什么（`MyProjectEditor`？） | **自动推导**：读 `Source/*.Target.cs` 里 `Type=TargetType.Editor` 的那个。推导失败才要求显式传 `target` |
| 引擎装在哪 | 解析 `Intermediate/ProjectFiles/UECommon.props`，其次从编辑器路径反推 |

`list_assets` 不传 `dir` 时只扫 `/Game`（UE 的无歧义根），而不是某个"看起来像数据目录"的路径——
因为任何目录启发式都必然带着上一个项目的习惯。

## 为什么需要它

`UDataBatchMigrationCommandlet` 只能在**引擎关闭**时运行，且只支持"整目录导入导出"；
引擎开着的时候 agent 完全没有入口。本工具让**同一套操作**在两个宿主上都能跑：

```
MCP 客户端 ──stdio──> agent_bridge.py ──┬─ HTTP → 127.0.0.1:8731/agent/invoke  (编辑器内)
                                        └─ 进程 → UnrealEditor-Cmd.exe -run=AgentBridgeCommandlet
                                                     ↓
                                        AgentTools::InvokeFromString   ← 唯一语义层
                                                     ↓
                             AssetDataTableCodec / AssetObjectCodec / AssetCatalog / AssetMigration
```

MCP 协议只存在于 sidecar。引擎侧不知道 MCP 的存在，只提供一个很窄的工具端点——
这样引擎侧改动最小，将来切到 UE5.8 官方 Unreal MCP 时，这一层可以整体替换而不动数据层。

## 组成

| 部分 | 位置 | 说明 |
|---|---|---|
| 编辑器插件 | `Plugins/AgentBridge/` | 两个模块（见下）；可拔插，禁用后对游戏与编辑器的其他部分无影响 |
| MCP sidecar | `Plugins/AgentBridge/Tools/agent_bridge.py` | 零依赖（仅标准库），实现 MCP stdio 协议与后端选择 |
| 离线宿主 | `UAgentBridgeCommandlet` | `-run=AgentBridgeCommandlet -Request=... -Response=...` |

插件按宿主拆成两个模块：

| 模块 | Type | 内容 |
|---|---|---|
| `AgentBridgeRuntime` | Runtime（编辑器与游戏都加载） | HTTP 端点与实例注册、工具注册表/信封（`ping` / `batch` / `log_tail`）、`game_*` 游戏世界工具（`game_state` / `game_actors` / `game_object` / `game_components` / `game_exec` / `game_trace` / `game_input` / `game_input_bindings` / `game_screenshot` / `game_reflect` / `game_object_json` / `game_subsystem_json`，原名 `pie_*`）与视口内 overlay（`overlay_state` / `overlay_configure` 也在这里） |
| `AgentBridgeEditor` | Editor（仅编辑器二进制） | 资产/控件/编辑器 UI（`slate_*`）/改动日志/Python 逃生舱/Live Coding/编辑器会话（`editor_open_map`、`pie_start` / `pie_stop` / `pie_state`、`close_editor`）与全桌面 overlay |

插件自带数据层（`Source/AgentBridgeEditor/{Public,Private}/Asset/`），**不依赖 `GTEditor` 或任何游戏模块**；
这样整套插件可以原样装进任意 UE 项目。在线/离线、单点/批量共用同一个 `AgentTools` 语义层
（`Source/AgentBridgeRuntime/`），避免多条路径产生行为漂移。独立运行的游戏（`-game` / 打包）
只加载 `AgentBridgeRuntime`，`game_*` 工具按「优先 PIE 世界、其次独立游戏世界」解析，PIE 与游戏
共用同一套实现。

## 安装

1. 把本插件放进项目的 `Plugins/` 目录（如 `git clone git@github.com:godot42x/UnrealAgentBridge.git <YourProject>/Plugins/AgentBridge`），
   并在 `<YourProject>.uproject` 里启用：
   `{"Name": "AgentBridge", "Enabled": true}`。不需要时改成 `"Enabled": false` 即可整体关闭。
2. 配置 MCP 客户端（`.mcp.json` 放在项目根目录，从该目录启动 CLI）。

### 端点开关（由项目决定）

Runtime 模块在编辑器宿主默认启动 HTTP 端点、在游戏宿主（`-game` / 打包）默认不启动；
策略完全交给项目，插件不硬编码"游戏里一定要开/关"：

| 方式 | 作用 |
|---|---|
| `-AgentBridge`（命令行） | 任一宿主强制启动端点 |
| `-NoAgentBridge`（命令行） | 任一宿主强制关闭端点 |
| `[AgentBridge] EditorServer=true/false`（`Config/DefaultGame.ini`，默认 `true`） | 编辑器宿主是否启动端点 |
| `[AgentBridge] RuntimeServer=true/false`（`Config/DefaultGame.ini`，默认 `false`） | 游戏宿主是否启动端点 |

是否把模块编进发行包（Shipping）由项目的打包配置 / `.uproject` 插件列表决定。

## Flowwright extension（`flowwright_extension/`）

本仓库除 UE 插件外，还实现 Flowwright 的 Unreal 扩展：

| 路径 | 作用 |
|---|---|
| `flowwright_extension/agent_bridge.extension.json` | Flowwright extension manifest（id `agent_bridge`，provider id `unreal`） |
| `flowwright_extension/agent_bridge_flowwright/bridge.py` | `AgentBridgeAdapter`：sidecar 校验、HTTP `/agent/invoke`、readonly MCP、dirty guard |
| `flowwright_extension/agent_bridge_flowwright/host.py` | `AgentBridgeHostDriver`：`Saved/AgentBridge` 实例发现、`-AgentBridgeSlot`、`AGENT_BRIDGE_ENGINE` |
| `flowwright_extension/agent_bridge_flowwright/provider.py` | `AgentBridgeProvider(UnrealProvider)`，注入 adapter 并指定 reaper driver |
| `flowwright_extension/agent_bridge_flowwright/actions.py` | 复用 `flowwright_unreal.actions.registry.create_registry` |
| `flowwright_extension/agent_bridge.provider.json` / `unreal.actions.json` | provider descriptor 与 `ue.*` Action 快照 |

依赖关系：`AgentBridge` 扩展 → `flowwright-unreal`（通用 UE 中间层）→ `flowwright` core。
`flowwright-unreal` 不引用本仓库，也不包含 AgentBridge 的 adapter、路径或 provider 工厂。
新 UE 项目在 workspace 的 `extensions.paths` 加入
`<Project>/Plugins/AgentBridge/flowwright_extension/agent_bridge.extension.json` 即可加载。

版本下限（随 0.4.1 收紧）：`flowwright>=0.4.1,<1` 且 `flowwright-unreal>=0.1.1,<1`。中间层
0.1.1 才改为依赖 core 0.4.1，扩展在此之上提供 adapter/host profile/provider；manifest 的
`api_version` / `min_api_version` 保持 `"5"`（0.4.1 是 additive 版本，API 未变）。
`flowwright_extension/requirements.txt` 记录 Python 侧下限，`tests/test_extension.py`
的 `DependencyTests` 会校验已安装 core/中间层版本满足该下限。

扩展单测（需要 Flowwright 与 `flowwright-unreal` 可用）：

```bash
cd flowwright_extension
python -m pip install -r requirements.txt
python -m unittest discover -s tests -t . -v
```

### 给 harness 接入（Claude Code / Codex / Cursor 等）

#### 三步接入

**第 1 步：确认项目根有 `.mcp.json`。** 插件仓库本身不带项目配置，内容如下：

```json
{
  "mcpServers": {
    "agent-bridge": {
      "command": "py",
      "args": [
        "-3",
        "c:/path/to/YourProject/Plugins/AgentBridge/Tools/agent_bridge.py"
      ]
    }
  }
}
```

**这里没有 `env`，也不需要。** 端口固定 8731、与插件里的常量一致，两边都不用配。

入口就是一个 `.py` 文件，没有 shell 包装层。`py` 是 Python 官方的 **Python Launcher**：

- 它自己会挑一个真实的 Python 3 解释器，不会命中 Microsoft Store 的 stub
  （`WindowsApps\python.exe`，那是个跳转器不是解释器）——这就是不用 `python` 而用 `py` 的唯一原因
- macOS / Linux 没有 `py`，那里改成 `"command": "python3"` 即可

从**项目根目录**启动 harness，它会自动读取这个文件。

**第 2 步：跑一次自检。**

```bash
py -3 Plugins/AgentBridge/Tools/agent_bridge.py --doctor
```

七项全 `[OK]` 就没问题。`live_endpoint` 是 `[--]` 不算错——那表示编辑器没开，
工具会自动走离线冷启动。

**第 3 步：让 agent 先调 `status`。** 返回里的 `backend` 字段会告诉你当前走哪条路：
`live`（编辑器开着，毫秒级）或 `offline`（冷启动，30~40s）。

#### 推荐的工作姿态

| 你要做的事 | 建议 |
|---|---|
| 频繁查表、改表、看 UI 布局 | **先开编辑器**，再启动 harness。全程走 live，毫秒级 |
| 偶尔一两次操作，不想开编辑器 | 直接跑，每次付 30~40s 冷启动 |
| 一次要改很多表 | 开着编辑器；或关着编辑器但用 `run_batch` 合并 |

编辑器开着时**不要**再手动起第二个引擎进程去操作同一批资产——
两个进程各持一份包内存，保存时会静默互相覆盖（详见「为什么只有两条路径」）。

#### 端口自动挑选，没有配置项

**插件启用后，编辑器一启动就会自己监听**，不需要命令行参数、不需要改 ini、
sidecar 也不需要有环境变量。实测：`UnrealEditor.exe <YourProject>.uproject`
（零附加参数）→ 约 16s 后 `/agent/health` 就绪。

**刻意不支持配置端口**（没有 `-AgentPort=`、没有 `Agent.Bridge.Port` CVar、没有
`AGENT_BRIDGE_PORT` 环境变量）。理由很实际：

> 只要端口能从 N 个地方改，就必然要求 harness 和引擎两侧保持对齐。
> 对不齐时**不会报错**，只会静默退回离线后端——用户感受到的是"怎么突然很慢"。

取而代之：插件从 **8731 起往后找端口**（最多试 20 个），并**先跳过本工程其它实例
已经在用的端口**。协调依据是实例文件，不是 socket 探测——因为两种探测在 Windows 上
都会给错答案：

| 探测方式 | 为什么会错 |
|---|---|
| `bind` | `SO_REUSEADDR` 允许重复绑定，对面占着也能"成功" |
| `connect` | 对方 listen 但不 accept 时 backlog 会满，之后的连接失败，把"被占用"误判成"空闲" |

实例文件是插件自己写的，内容确定，所以同工程的多个实例互相看得见，不会抢同一端口。
心跳超过 60 秒的记录不参与协调（那是已退出的实例，端口可安全复用）。

#### 多个实例并存时，agent 怎么知道该操作哪一个

**靠工程绝对路径，不靠端口。** 端口是自动挑的，重启一次就可能变（8731 被别人占了就变 8732），
拿它当身份会连错。

每个编辑器实例把自己写进 `<Project>/Saved/AgentBridge/instance-<pid>.json`：

```json
{
  "pid": 4242,
  "port": 8732,
  "host": "editor",
  "project": "YourProject",
  "projectPath": "C:/Users/you/Projects/YourProject/YourProject.uproject",
  "engineVersion": "5.7.0-...",
  "toolCount": 16,
  "heartbeatUtc": "2026-10-25T09:05:12.345Z"
}
```

- 写入是**原子**的（先写 `.tmp` 再 move），sidecar 不会读到半截 JSON
- 每 **5 秒**刷新 `heartbeatUtc`（心跳）
- 正常退出时删除；被强杀时文件残留，靠心跳过期 + pid 存活判断来识别

sidecar 的判断顺序：

| 情况 | 行为 |
|---|---|
| 显式指定 slot（`--slot <slot>` / `AGENT_BRIDGE_SLOT=<slot>`） | 只匹配该 slot 的实例；找不到就明确报 missing slot，不猜 |
| 未指定 slot、恰好 1 个本工程实例 | 用它 |
| 未指定 slot、0 个实例文件 | 回退到 8731（兼容首次启动的十几秒、或旧版插件） |
| 未指定 slot、**≥2 个本工程实例** | **不猜**。直接报冲突，列出各实例的 PID、端口与 slot |

旧版实例文件没有 `slot` 字段时按 `slot-0` 处理（与 `UnrealHostDriver` 一致）。
暖池会为每个 slot 启动一个编辑器（`-AgentBridgeSlot=slot-N`），所以多 slot 并存是正常状态；
调用方需要显式路由，或让用户关掉多余实例。

为什么多实例仍要拒绝自动挑选：两个编辑器各持一份资产内存，agent 写进 A、
用户在 B 里也改了同一张表，谁后保存谁覆盖对方——**不报错，改动就这么没了**。
哪一份才是"对的"只有调用方/用户知道，所以必须显式指定或交回给人。

```
发现 2 个本工程的编辑器实例，拒绝自动选择

  两个进程各持一份资产内存，写入后保存会互相静默覆盖（不报错，改动就没了）。
  所以不能猜——请让用户只保留一个：

  · PID 4242   端口 8731  slot slot-0   工程 YourProject
  · PID 5150   端口 8732  slot slot-1   工程 YourProject

处理方式：
  · 显式指定 slot 路由到目标实例：启动 sidecar 时加 --slot <slot>，或设 AGENT_BRIDGE_SLOT=<slot>（可用 slot: slot-0, slot-1）
  · 或让用户关掉不要的那个（先保存；本项目可用 close_editor {save:true}，但需用户同意）
  · 关掉后重新调用本工具
```

想自己确认当前连的是哪个实例：调 `status`，返回里有
`data.endpoint`（实际 URL）、`data.instance`（pid / port / projectPath / slot / 心跳时间），
以及 `data.instances` 列出全部存活实例。`--print-config` 会输出当前 `AGENT_BRIDGE_SLOT`（若设置）。

> 启动时序：端口 `LISTENING` 与"路由已绑好"不是同一时刻，中间差十几秒。
> 判断标准是 `/agent/health` 有没有返回 `{"ok":true,...}`，而不是端口有没有监听。

#### 为什么 `command` 是 `py` 而不是 `python`

只有一条理由：Windows 上 `"command": "python"` 经常命中 Microsoft Store 的 stub
（`C:\Users\<user>\AppData\Local\Microsoft\WindowsApps\python.exe`）。
那个 stub 是跳转器，不是真正的解释器，用它拉起常驻进程行为不可预期。

`py` 是 Python 官方的 Launcher，它自己会挑一个真实的 Python 3，绕开这个坑。
`-3` 是明确要求 Python 3 版本。

其它平台：

| 平台 | 建议 `command` |
|---|---|
| Windows | `py`，`args: ["-3", "<...>/agent_bridge.py"]` |
| macOS / Linux | `python3`，`args: ["<...>/agent_bridge.py"]` |

没有 shell 包装层，也不需要 `uv`。脚本本身只依赖 Python 标准库。

### 接入自检

自检把环境问题一次性暴露出来，不用去翻日志：

```bash
py -3 Plugins/AgentBridge/Tools/agent_bridge.py --doctor
```

```
[OK] python          C:\...\Python312\python.exe
[OK] project         C:\...\<YourProject>.uproject
[OK] editor_cmd      X:/UE/.../UnrealEditor-Win64-DebugGame-Cmd.exe
[OK] live_endpoint   127.0.0.1:8731 在线
[OK] tools           10 个工具
[OK] asset_registry  True
[OK] python_gate     引擎侧门禁=False（在线模式需人工开：控制台 AgentBridge.EnablePython 1）
[OK] python_exposed  AGENT_BRIDGE_ENABLE_PYTHON=0 → run_python 未暴露
```

检查项含义：解释器是否 Store stub、项目是否找到、离线宿主可执行文件是否解析到、
端点是否真通（看 health，不看端口）、工具清单与 AssetRegistry 就绪度、
对端工程名是否与本地一致、两道 Python 门禁与写操作策略各自状态。

`--print-config` 输出可直接粘进 `.mcp.json` 的片段（用当前实际解释器路径，跨机器迁移时用它）：

```bash
py -3 Plugins/AgentBridge/Tools/agent_bridge.py --print-config
```

### 需要配置的只有两项，且都跟端口无关

| 项 | sidecar | 引擎侧 | 何时需要动 |
|---|---|---|---|
| 端口 | **自动挑选，无配置** | **同左** | 永不。插件从 8731 起找空闲端口 |
| 项目 | 自动向上找 `*.uproject` | — | 只在工程根不在脚本上级时设 `AGENT_BRIDGE_PROJECT` |
| Python 门禁 | `AGENT_BRIDGE_ENABLE_PYTHON=1` | `AgentBridge.EnablePython 1` 或 `-AgentBridgeEnablePython` | 只有要用 `run_python` 时才需要，默认关 |

也就是说：**接入只需要在 `.mcp.json` 里写一条命令，引擎侧零配置。**
上表后两项都是"默认就能用、特殊需求才动"的可选开关，不是接入前置条件。


### 常见接入问题

| 现象 | 原因 | 处理 |
|---|---|---|
| 客户端报"启动失败" | `command` 指向的路径不存在 | 用 `--doctor` 看 `python` 行 |
| 每次调用都很慢（几十秒） | 编辑器没开，静默走了离线后端 | `--doctor` 看 `live_endpoint`；开编辑器即可 |
| `status` 报「N 个实例，拒绝自动选择」 | 同一工程开了多个编辑器，各持一份资产内存 | 关掉多余的（先保存），或 `close_editor {save:true}` |
| 日志报「启动自检失败」 | 该端口存在重复绑定，请求被别的进程接走 | `netstat -ano \| findstr :8731` 查占用者；插件本身会尽量避开 |
| `run_python` 工具看不见 | 第一道门禁未开 | `AGENT_BRIDGE_ENABLE_PYTHON=1` |
| `run_python` 报"门禁未开启" | 第二道门禁未开 | 离线：自动开；在线：控制台 `AgentBridge.EnablePython 1` |
| 中文结果乱码 | — | 已处理：协议输出统一 ASCII 转义，客户端解码后正常 |

**刚启动编辑器时不一定是通的。** 实测：编辑器进程起来约 10s 后端口就 `LISTENING` 了，
但要到约 28s 插件才真正绑好路由、`/agent/health` 才开始返回 `{"ok":true}`。
所以在编辑器启动的头十几秒里调用工具，会**静默退回离线后端**（然后你付一次冷启动的钱）。

判断"到底能不能走在线"要看 health 是否返回内容，而不是端口是否 LISTENING：

```bash
curl -s http://127.0.0.1:8731/agent/health
# {"ok":true,"service":"agent-bridge","port":8731}   ← 到了这一步才算真通
```

`--doctor` 的 `live_endpoint` 项走的就是 health，所以等它显示"在线"再接 agent。

### 离线后端的冷启动成本

编辑器没开时，每次工具调用都会完整启动一次引擎（实测**约 31~41s**）。这是主要摩擦点。缓解方式：

1. **合并调用**——用 `run_batch` 把多个操作打包成一次请求，只付一次启动成本。
   实测：4 次 `list_assets` 逐个调用需 4×41s ≈ 164s，`run_batch` 合并只需 **39.5s**。
2. **开着编辑器**——`auto` 会自动走 live，毫秒级响应。

#### 为什么只有两条路径（不做常驻无头服务）

本工具**只提供两条执行路径**：编辑器开着走在线 HTTP，编辑器关着走 commandlet 冷启动。
不做"常驻无头引擎"这个折中方案，理由是实测出来的一个隐蔽风险。

**uasset 不会被长期锁定。** 实测：引擎运行时对 `ATT_Default.uasset` 做独占打开，结果是
`UNLOCKED`——UE 是"按需加载、读完即关"，不持有文件句柄。

**但"没锁"不等于"安全"，反而更危险。** UE 保存包的路径是：

```
CreateTempFilename(ProjectSavedDir)  →  写临时文件  →  IFileManager::Move 覆盖目标
```

（`CoreUObject/Private/UObject/SavePackage2.cpp:1145`、`SavePackage/SavePackageUtilities.cpp:488`）

这条路径**没有跨进程互斥**。两个引擎进程各自持有一份完整的包内存，
后保存的那个把磁盘文件静默覆盖掉——**不报错、不冲突、没有锁竞争**。
编辑器内存里还以为自己的状态是磁盘真值，实际已经被另一个进程改过了。

这比文件锁冲突糟糕得多：锁冲突会立刻失败，而静默覆盖只有在你发现改动丢了才知道。

所以路径只有两条：

| 场景 | 做法 |
|---|---|
| 编辑器开着 | **直接用编辑器的端点**（`auto` 自动走 live），毫秒级 |
| 编辑器关着，少量操作 | 每次冷启动（约 31~41s） |
| 编辑器关着，大量操作 | `run_batch` 合并成一次启动 |

需要低延迟就**开着编辑器**，那本来就是最安全的形态——一个进程、一份内存、单一写入者。

环境变量（均可选）：

| 变量 | 默认 | 说明 |
|---|---|---|
| `AGENT_BRIDGE_PROJECT` | 自动查找 `*.uproject` | 项目路径 |
| `UNREAL_EDITOR_CMD` | 自动解析 | 无头执行用的 `UnrealEditor-Cmd.exe`；优先选与 `Binaries/` 同配置（本项目是 DebugGame） |
| `AGENT_BRIDGE_ENGINE` | 注册表 `HKCU\Software\Epic Games\Unreal Engine\Builds` | 源码构建引擎根目录 |
| `AGENT_BRIDGE_TIMEOUT` | `900` | 离线单次调用超时（秒） |
| `AGENT_BRIDGE_ENABLE_PYTHON` | `0` | 是否暴露 `run_python` 工具。**默认关闭**，见「Python 逃生舱」 |
| `AGENT_BRIDGE_PYTHON` | — | 可选，覆盖用哪个 Python 解释器（默认由 `.mcp.json` 的 `py -3` 决定） |
| `AGENT_BRIDGE_ALLOW_EDITOR_WRITE` | `0` | 是否允许写操作打到"真编辑器"上。默认禁止（怕覆盖人的未保存改动） |

## 工具

| 工具 | 引擎侧 tool | 说明 |
|---|---|---|
| `help` | —（本地生成） | 用法说明：当前环境、推荐顺序、后端差异、常见坑。**接入后第一条命令** |
| `status` | `ping` | 探活 + 当前后端 + AssetRegistry 就绪度 |
| `editor_state` | `editor_state` | 只读：未保存资产数/清单、PIE 是否在跑、是否正在编译。**关编辑器前先查这个** |
| `close_editor` | `close_editor` | 保存（`save` 必填）后关闭编辑器。有未保存资产时 `save:false` 会被拒绝。**只在用户同意后调用** |
| `list_assets` | `list_assets` | 列目录下的 DataTable / DataAsset（不加载资产）。**`dir` 由调用方显式传入**，默认只扫 `/Game` |
| `list_row_structs` | `list_row_structs` | 列可作为行结构的 `FTableRowBase` 派生结构 |
| `export_asset` | `export_asset` | 单资产导出为 JSON（默认全量字段） |
| `import_asset` | `import_asset` | JSON 写回并保存（带两道门禁，支持 `dryRun`） |
| `create_asset` | `create_asset` | 新建 DataTable / DataAsset / Blueprint |
| `export_widget_tree` | `export_widget_tree` | 导出 WBP 控件树布局 + BindWidget 反查（可传目录批量） |
| `create_widget_blueprint` | `create_widget_blueprint` | 新建 WBP（指定父类与根容器），可建完即编译 |
| `apply_widget_tree` | `apply_widget_tree` | 声明式控件树合并（幂等、`dryRun` 出差异、编译通过才落盘） |
| `add_widget` | `add_widget` | 往某容器追加一个子控件（`apply_widget_tree` 的单节点简写） |
| `set_widget_property` | `set_widget_property` | 改既有控件的属性/槽位（布局微调） |
| `compile_widget_blueprint` | `compile_widget_blueprint` | 编译 WBP + 结构化诊断 + BindWidget 绑定报告 |
| `find_blueprints` | `find_blueprints` | 按 C++ 类（或蓝图）找所有派生蓝图，重点 WBP |
| `hot_reload` | `hot_reload` | 编译 C++。编辑器开着走 Live Coding，关着走 `Build.bat`。见「改 C++ 后的重载」 |
| `hot_reload_status` | `hot_reload_status` | 查 Live Coding 状态（是否可用/正在编译） |
| `run_batch` | `batch` | 多个调用打包进一次请求（离线时刚需） |
| `run_python` | `run_python` | **逃生舱**：执行任意 Python。默认不暴露，见「Python 逃生舱」 |

所有工具支持 `backend`：`auto`（默认）/ `live` / `offline`。

### UMG 布局搭建（蓝图只放布局，逻辑写 C++/Lua）

```
create_widget_blueprint(assetPath, parentClass, rootPanel)   ← 建资产，父类必须是具体 UUserWidget 派生类
  → apply_widget_tree(objectPath, tree, dryRun=true)          ← 先看差异
  → apply_widget_tree(objectPath, tree, dryRun=false)         ← 实写，自动校验 BindWidget + 编译
  → compile_widget_blueprint(objectPath)                      ← 需要结构化诊断时再跑
```

三条容易踩的点：

- **`slot` 用 typed 字段**（`anchors`/`offsets`/`alignment`/`padding`/`hAlign`/`vAlign`/`size`/`row`…），
  不要照抄 `export_widget_tree` 里的 `LayoutData` 字符串——那是给人看的格式化产物，不可反向解析。
- **子节点必须给 `name`**：按名匹配才幂等，否则重跑会重复创建。名字还要与 C++ 侧
  `meta=(BindWidget)` 属性名**完全一致**，否则运行期是 `nullptr` 而编辑器不报错。
- **`apply_widget_tree` 默认 `dryRun=true`**：它改的是资产结构，静默写错一次比多一次往返贵。
- **父类带必需 `BindWidget` 时，创建要传 `compile=false`**：空壳 WBP 编译必然失败
  （`A required widget binding 'X' is missing`），应先建空壳、再由 `apply_widget_tree` 一次把绑定控件建齐。

详细契约（字段表、执行顺序、host 差异）见 `Docs/WidgetWriteTools-Design.md`。

`auto` 每次调用前重新探活（走 `GET /agent/health`，该路由不碰 UObject，编辑器忙时也能快速返回）。
不缓存后端状态——缓存会导致"编辑器明明开着却去跑 commandlet"，让无头进程与编辑器抢同一批 `.uasset`。

### 两道门禁

**字段缺失**：`import_asset` 默认拒绝字段不全的 JSON。白名单产物被反向导入时，缺失字段会被清成默认值，
这是这类工具最容易造成的静默数据损坏。确认要放行时传 `allowMissingFields=true`。

**版本控制**：写操作前查询资产状态（只读、是否被他人签出、是否落后于服务器）。
`vcsPolicy` 默认 `warn`（记录风险但继续），`strict` 则直接拒绝。
查询只用 provider 缓存态——同步 Execute 会驱动 Slate tick，从请求线程转发回来的调用栈里调用有重入风险。

## Python 逃生舱

MCP 的工具集是固定的。agent 想做的事一旦落在工具集覆盖不到的范围里，就彻底没辙——
自己拼 Commandlet 命令行又意味着要重复实现引擎侧的编解码、门禁与保存逻辑。

`run_python` 就是给这个缺口留的口子：**执行任意 Python 脚本**，并且脚本里可以回调本桥的工具。

### 两道门禁（都要开）

| 门禁 | 位置 | 开启方式 | 默认 |
|---|---|---|---|
| 第一道：入口可见性 | sidecar | `AGENT_BRIDGE_ENABLE_PYTHON=1` | **关**（工具不出现在 `tools/list`，硬猜名字也会被拒） |
| 第二道：执行边界 | 引擎 | `AgentBridge.EnablePython 1`（控制台/CVar）或 `-AgentBridgeEnablePython`（命令行） | **关** |

两道门是**独立**的：sidecar 隐藏工具只是让 agent 看不见入口；引擎侧那道门才是真正的执行边界。
即便 sidecar 暴露了工具，引擎侧门禁没开时 `run_python` 也会返回明确错误而不是静默失败。

| 场景 | 引擎侧门禁怎么开 |
|---|---|
| **离线**（编辑器没开，走 commandlet） | sidecar 自动给 commandlet 传 `-AgentBridgeEnablePython`，无需人工操作 |
| **在线**（编辑器开着） | **必须人工**在编辑器控制台执行 `AgentBridge.EnablePython 1`（或以 `-AgentBridgeEnablePython` 启动编辑器） |

在线模式刻意不做自动开门：引擎侧门禁的意义就是"agent 不能自己给自己开权限"。
若 sidecar 能通过 HTTP 打开它，等于任意 agent 进程都能提权，这道门就没有意义了。

`status` 会同时报告两侧状态（`pythonExposed` / `pythonGateOpen` / `pythonReady`）。

### 脚本协议

```python
import unreal
import json

# 1) print() 的内容会被捕获，返回在 stdout 字段
print("hello")

# 2) 全局 RESULT 变量会被结构化取回，返回在 result 字段
RESULT = {"count": 3, "items": ["a", "b", "c"]}

# 3) 回调本桥的工具：返回 JSON 字符串（信封格式）
resp = unreal.AgentBridgeLibrary.call_tool(
    "export_asset",
    json.dumps({"objectPath": "/Game/Data/DT_Foo.DT_Foo"}))
data = json.loads(resp)["data"]

# 4) 门禁自省：脚本可据此判断自己是否处于受限模式
if not unreal.AgentBridgeLibrary.is_python_gate_open():
    raise RuntimeError("逃生舱受限，拒绝写操作")
```

`unreal.AgentBridgeLibrary` 是引擎侧反射出去的 `UBlueprintFunctionLibrary`。
UE 的反射类名不带 `U` 前缀，所以是 `AgentBridgeLibrary` 而不是 `UAgentBridgeLibrary`。

其它反射点：

- `unreal.AgentBridgeLibrary.list_tools()` → 当前注册的工具名（JSON 数组字符串）
- `unreal.AgentBridgeLibrary.is_python_gate_open()` → 引擎侧门禁状态

### 输出分三路

| 字段 | 来源 | 说明 |
|---|---|---|
| `stdout` | 脚本 `print()` | 引擎把 stdout 重定向到内存再取回，不落进程标准流 |
| `stderr` | 脚本 `sys.stderr` | 同上 |
| `result` | 全局 `RESULT` 变量 | 任意 JSON 值（对象/数组/标量） |
| `logs` | `unreal.log()` / `log_warning()` / `log_error()` | 走引擎的 log 捕获通道 |

**`print()` 与 `unreal.log()` 是两套通道**，不要混用：前者是 Python 惯用法，后者会进编辑器输出日志。
引擎的 log 捕获只认 `unreal.log*` 三个入口，原生 `print()` 不在其中——所以本工具自己做了 stdout 重定向。

### 安全边界

Python 脚本拥有与编辑器进程**同等的权限**：

- 绕开 `import_asset` 的 `dryRun` 门禁、字段缺失门禁、版本控制门禁
- 可以直接操作 `unreal` 反射 API 改资产，绕过全部审批链
- 可以读写任意文件、发起网络请求

因此：

1. **默认关闭**，两道门都要显式开。
2. 只读探查（列资产、看结构、找蓝图）优先用常规工具——它们有门禁、有 dryRun、有结构化输出。
3. 逃生舱用于常规工具覆盖不到的**一次性探查**与**环境搭建**（比如"用 Python 探测某个第三方 SDK 的行为"）。
4. 脚本执行是**同步阻塞**的，且 Python 执行**无法真正中断**——死循环会挂住编辑器。
   长任务请用离线后端（独立进程，挂住不影响编辑器）。
5. 引擎侧 `AgentBridge.EnablePython` 是运行时 CVar，可在编辑器控制台随时开关；
   但它**不会自动过期**，用完记得关掉。

### 依赖说明

`run_python` 依赖 `PythonScriptPlugin`。若你的项目已启用 `Niagara`（它会带进
而 `Niagara.uplugin` 自己声明了对 `PythonScriptPlugin` 的依赖。因此 `AgentBridge` 可以直接硬依赖
`PythonScriptPlugin` 模块，不需要改项目自身的 `.uproject`，也不需要 UBT 的可选插件依赖机制。

引擎自带 Python 3.11（`Engine/Binaries/ThirdParty/Python3`），无需额外安装。

离线（commandlet）路径同样可用：Python 在 `OnPostEngineInit` 初始化，早于 `Commandlet->Main`，
所以无头进程里 `run_python` 一样能跑。

执行用的包装脚本在 `Plugins/AgentBridge/Resources/Python/agent_bridge_runner.py`，
运行时复制到临时目录后执行（它靠 `__file__` 推导同目录的用户脚本与结果文件）。

## 工作流

### 改 C++ 后的重载（cpp → 编译 → 蓝图/表格）

`hot_reload` 按编辑器状态自动选路径，**两条路径能力不等价**：

| 编辑器 | 路径 | 耗时 | 能做什么 | 不能做什么 |
|---|---|---|---|---|
| **开着** | Live Coding（引擎内） | 首次 **~50s**（启动 Live Coding 控制台），之后数秒 | 改**函数体**、加日志、调参数 | ❌ 新增 `UCLASS`/`USTRUCT`/`UENUM`<br>❌ 改头文件的成员布局<br>❌ 写磁盘 DLL（只改进程内存） |
| **关着** | `Build.bat`（完整 UBT） | 实测 **129s** | 新增反射类型、改头文件、完整构建 | 慢；且编辑器必须关着（产物被占用） |

> 首次 `hot_reload` 会拉起 Live Coding 控制台（实测无改动的一次也要 **50.5s**，
> 返回 `NoChanges`）。这是**一次性**成本，同一会话内后续编译快得多。
> 所以别把首次调用的耗时当作"每次都要这么久"。

所以判断标准很简单：

- 只改 `.cpp` 里的实现 → 编辑器开着，调 `hot_reload`，秒级完成，接着改蓝图/表格
- 要加 `USTRUCT`/`UCLASS`、改头文件结构 → **先关编辑器**，再 `hot_reload`，跑完重开编辑器

```
改 .cpp 函数体
  → hot_reload            （编辑器开着，Live Coding，秒级）
  → 接着 export_widget_tree / import_asset 改蓝图和表（live 路径，毫秒级）

要加 USTRUCT
  → 问用户能否关闭编辑器（见下节，别自己关）
  → close_editor {save:true}  或用户手动关
  → hot_reload            （走 Build.bat，约 2 分钟）
  → 重开编辑器
  → list_row_structs 确认新结构已可见
  → create_asset 建表
```

#### 关编辑器之前必须先问用户

完整编译要求编辑器关着，但**编辑器里可能有用户没保存的工作**。所以 `hot_reload`
（离线路径）在发现编辑器开着时**不会自己关它，也不会直接失败**，而是返回一段
`需要你确认：…` 的说明，列出会丢什么，并把选择权交回去：

```
需要你确认：编辑器正开着，完整编译无法进行

编辑器（PID 4242）持有本工程产物，UBT 会拒绝写入。
当前有 3 个未保存资产，直接关闭会丢失这些改动：
  · /Game/UI/Inventory/WBP_Inventory
  · /Game/Config/Data/DT_Item
  · /Game/Maps/L_Sandbox
  其中 1 个是关卡（未保存的地图改动同样会丢）

请先向用户确认是否可以关闭编辑器，然后按用户的选择处理：
  · 用户同意关闭 → 调用 close_editor {save:true}
    它会先保存全部未保存资产；保存失败则不关闭并报错（不会静默丢弃）
  · 用户想自己收尾 → 让用户手动保存并关闭，之后重新调用 hot_reload

如果这次只是改 .cpp 函数体，其实不必关编辑器：
  去掉 backend=offline 直接调用 hot_reload，会走 Live Coding（秒级）。
```

配合使用两个工具：

| 工具 | 作用 | 安全性 |
|---|---|---|
| `editor_state` | 只读查询：未保存资产数/清单、PIE 是否在跑、是否正在编译 | 随时可调，不改任何状态 |
| `close_editor {save:true}` | 先 `SaveDirtyPackages` 保存全部未保存资产，成功后才退出 | 保存失败 → **中止关闭**，改动仍在内存里 |

设计上的三条硬约束：

1. **`close_editor` 的 `save` 是必填参数**，不能省略。这个动作会关掉用户正在用的
   编辑器，不能让一个默认值替用户做决定。
2. **不存在"丢弃未保存改动"这个选项**。`save:false` 只在当前确实没有未保存资产时
   放行；有 dirty 就拒绝执行。丢工作内容的那条路，直接从接口上抹掉。
3. **PIE 运行中 / Live Coding 编译中一律拒绝关闭**，先让用户停下来。

退出用 `QUIT_EDITOR` 走编辑器正常关闭流程，且**延迟 2 秒**执行——先把 HTTP 响应
发回去，否则调用方只会看到连接断开，分不清"成功关闭"和"崩溃"。

#### 离线路径的两个参数

| 参数 | 默认 | 说明 |
|---|---|---|
| `target` | 自动推导 | 取 `Source/` 下 `Type=TargetType.Editor` 的 `*.Target.cs` 名。写错会返回 `RulesError` |
| `config` | `DebugGame` | 必须与项目 `Binaries/` 同配置，否则模块配置不匹配 |
| `extraArgs` | `["-NoUba","-NoParallelExecutor"]` | 默认就关掉 UBA 与并行执行器 |

**为什么默认带 `-NoUba -NoParallelExecutor`**：这两个执行器会把真实编译错误吞成一句
`Exited with error code 1`，让人无从下手。代价是慢一点，换来的是可信诊断。
详见 `.agent/skills/unreal-build-diagnostics`。

#### 返回值里的 `uht` 字段要看

```json
"uht": ["UHT processed MyProjectEditor in 28.3 seconds (0 files written)"],
"uhtWroteNothing": true
```

`0 files written` **不必然是错误**——只改 `.cpp` 时本来就不该重写生成头。
但如果**改了含 `UCLASS`/`USTRUCT` 的头文件**却是 `0 files written`，说明反射层没重新生成，
接下来会遇到 `C4430`/`C2143` 指向 `GENERATED_BODY()` 的假错误。
处置：清空 `Intermediate/Build/Win64/UnrealEditor/Inc/<Module>/UHT` 再编译。

#### 在线路径的 `wait` 参数

`hot_reload {wait: true}`（默认）会**同步阻塞游戏线程**直到编译结束，编辑器 UI 会卡住。
要避免卡顿就传 `wait: false`，然后用 `hot_reload_status` 轮询 `compiling` 字段。

### 改已有表

```
status
export_asset   {objectPath: "/Game/Data/DT_Xxx.DT_Xxx"}
import_asset   {objectPath: "...", json: "...", dryRun: true}     ← 先看差异摘要
import_asset   {objectPath: "...", json: "..."}                   ← 确认后实写
```

`dryRun` 不触碰资产内存，只返回：新增 / 删除 / 修改的行名、缺失字段、行数对比、VCS 状态。

### 新建表

这是唯一必须跨进程的流程，因为新增 `USTRUCT` 的反射信息只能由 UHT 生成，
**Live Coding 不会把新建结构带进当前进程**：

```
1. 写 struct FMyRow : public FTableRowBase
2. 关掉编辑器，编译：
   X:/UE/engine/UnrealEngine/Engine/Build/BatchFiles/Build.bat \
     <Target> Win64 <Config> -Project=".../<YourProject>.uproject" -WaitMutex
3. 重启编辑器（或直接走离线后端，无需重启）
4. list_row_structs {filter: "MyRow"}
5. create_asset {assetPath: "/Game/Data/DT_My", assetType: "DataTable",
                 rowStruct: "FMyRow", rowsJson: "{\"Rows\":[{\"Name\":\"Row1\"}]}"}
```

`create_asset` 按 `assetType` 分派，三类资产的参数互不相同：

| assetType | 必填 | 可选 | 说明 |
|---|---|---|---|
| `DataTable` | `rowStruct` | `rowsJson` | 行结构必须是 `FTableRowBase` 派生 |
| `DataAsset` | `assetClass` | `json`（初始属性） | `assetClass` 必须是 `UDataAsset` 派生类 |
| `Blueprint` | `assetClass`（父类） | — | 父类是 `UserWidget` 系时自动建 WidgetBlueprint |

第 5 步在离线后端同样有效（无头也能建资产并保存），所以"写结构 → 编译 → 建表"可以全程无人值守。

**编译由 agent 自己执行**，本工具不提供编译/重启编排：编译需要独占引擎产物（编辑器必须关闭），
放进 MCP 会让一次工具调用变成不可控的长事务。规则见 `AGENTS.md`。

### 读 WBP 布局（对齐 UI 代码与蓝图）

UMG 的布局有一半不在代码里：锚点、槽位对齐、内边距、行列，以及最关键的一条——
**控件名是否等于 `meta=(BindWidget)` 的属性名**。名字对不上时运行期拿到的是 `nullptr`，
编辑器里不报任何错。改 UI 逻辑前先导一次：

```json
{"tool": "export_widget_tree",
 "args": {"objectPath": "/Game/UI/Inventory/WBP_Inventory.WBP_Inventory"}}
```

返回里三块最有用的东西：

| 字段 | 用途 |
|---|---|
| `outline` | 缩进大纲，一行一个控件：`TextBlock Text_Title {"库存" font=24/Bold}`。**先读这个** |
| `bindings` | 原生父类上每个 BindWidget 属性 → 实际绑到的控件名 + `matched` |
| `warnings` | 声明了 BindWidget 但控件树里没有同名控件的属性（运行期必为 `nullptr`） |

传目录（`/Game/UI/Inventory`）会批量导出该目录下所有 WBP，`limit` 默认 50。
`includeStyle=false` 可去掉颜色/字体/画刷让输出显著变小；`maxDepth` 用于超大控件树截断。

离线后端同样可用（无头加载 UMGEditor 读 `WITH_EDITORONLY_DATA` 的控件树），
所以"编辑器开着"与"编辑器关着"拿到的布局一致。

### 按 C++ 类找派生蓝图（重点 WBP）

改基类、批量重构 UI、评估影响面时，先问"谁派生自它"：

```json
{"tool": "find_blueprints",
 "args": {"baseClass": "UUserWidget", "widgetOnly": true}}
```

`baseClass` 接受四种写法：`UUserWidget`、`UserWidget`（去前缀）、`/Script/UMG.UserWidget`（完整路径）、
`/Game/UI/WBP_A.WBP_A`（蓝图资产路径，用它的生成类当基类）。

覆盖三种派生关系：

| 情况 | 例子 | 默认是否命中 |
|---|---|---|
| 直接挂在基类下 | `WBP_A : UUserWidget` | 是 |
| 经由其它蓝图间接派生 | `WBP_B : WBP_A : UUserWidget` | 是（`blueprintDepth` 标出跳数） |
| 经由 C++ 中间子类 | `WBP_C : GTMyWidget : UUserWidget` | 是（`exactNativeAncestor=true` 可排除） |

可选参数：`packagePath` 限定目录、`widgetOnly` 只看 WBP、`directOnly` 只看直接派生、
`exactNativeAncestor` 严格模式、`limit` 截断。

返回里每条含 `objectPath` / `parentClassPath`（直接父类）/ `nativeParentClassPath`（最近 native 祖先）/
`generatedClassPath` / `blueprintDepth` / `isWidget`，另有顶层 `count` 与 `widgetCount`。

实现上不加载任何 `.uasset`，全部走 AssetRegistry 标签
（`ParentClassPath` / `NativeParentClassPath`，见 `UBlueprint::GetAssetRegistryTags`），
所以离线后端同样可用，且启动快。

> 顺带一提：JetBrains Rider 的 "Find Usages → 派生蓝图类" 走的是自己解析 `.uasset`
> （`ReSharper.Feature.Services.Cpp.UE4.UEAsset.Reader` + `UE4AssetsCache`）的路子，
> 它的资产缓存没有 C++ 类层级 API，因此**查不出挂在 C++ 中间子类下的蓝图**。
> 本工具在引擎内同时拥有 native 类层级与蓝图继承图，能覆盖这一类。

### 离线批量

离线每次调用都要完整启动引擎（数十秒到数分钟），启动时间是主要成本。把多个操作合并：

```json
{
  "tool": "batch",
  "args": {
    "calls": [
      {"tool": "export_asset", "args": {"objectPath": "/Game/.../DT_A.DT_A"}},
      {"tool": "import_asset", "args": {"objectPath": "/Game/.../DT_B.DT_B", "json": "..."}}
    ],
    "stopOnError": false
  }
}
```

`batch` 不允许嵌套。

## 已知限制

- 端点**只接受回环 peer** 且无认证。不要试图把它暴露到局域网。
- HTTP 端点把请求投递到游戏线程并同步等待：编辑器正在编译或加载大资产时，客户端会超时。
- `import_asset` 的 `json` 走 MCP 文本通道，超大表（数十 MB）会明显变慢；超大表优先走
  `DataBatchMigrationCommandlet` 的文件通道。
- 没有行级读写工具。行级操作可以用 `export_asset` → 改 JSON → `import_asset` 表达，
  加行级 API 会引入第二套字段语义，暂时不做。
- `run_python` 的脚本执行无法中断（Python 侧没有安全的强制终止机制），
  死循环会挂住当前进程。离线后端是独立进程，挂住不影响编辑器。


## 操控 overlay、改动日志与池 slot（2026-12-27）

- **两套 overlay，各管一边**：
  - 编辑器 UI 操作（`slate_input` 等）：`AgentBridgeEditor` 的全桌面 overlay —— 原生 Win32 分层弹窗
    （`WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE`，
    `UpdateLayeredWindow` + GDI+ 逐像素 alpha），覆盖整个虚拟桌面：只有 HUD 笔画
    （"AGENT CONTROLLING" banner、指针/准星、点击/鼠标键涟漪、按键 tips 与长按进度）有像素，
    其余区域全透明、点击穿透、不抢焦点；多屏/DPI 变化自动对齐工作区。
  - 游戏内输入（`game_input` 等）：`AgentBridgeRuntime` 的视口内 HUD —— Slate leaf widget 通过
    `UGameViewportClient::AddViewportWidgetContent` 挂在游戏视口上（`HitTestInvisible`）：
    编辑器内嵌 PIE 只盖 PIE 视口、PIE 独立窗口跟着那个窗口走、独立运行/打包游戏盖在游戏窗口视口内，
    不盖编辑器 shell，不用桌面级透明技巧。指针与按键 tips 以视口本地坐标布局。
  两套都在无输入超时、`pie_stop` / 游戏停止、关闭或禁用时隐藏。
  **桌面 overlay 不要换回 Slate `SWindow` + `EWindowTransparency::PerPixel`**：本引擎里该路径没启用
  （`SlateApplication.cpp` 硬编码 `bEnablePerPixelTransparency = false`），PerPixel 窗口会清成不透明黑底，
  且 `SWindow` 对无 OS 边框的 Normal 窗口还会铺一整张 `FCoreStyle` 深色背景/边框图 —— 实机表现就是整屏
  不透明盖住桌面（2026-12-26 实测复现并改掉）。
  `overlay_state` 返回可见/指针/按键 tips/矩形/超时，并同时带 `desktop` 与 `viewport` 两段
  （顶层字段保留兼容镜像）；`overlay_configure` 的 `{enabled, inactivity_seconds}` 同时作用于两者。
  截图默认不含 overlay；`game_screenshot` 传 `include_overlay: true` 时软件合成视口 HUD
  （`CompositeViewportHudIntoPixels`），`slate_screenshot` 传 `include_overlay: true` 时合成桌面 overlay
  （`CompositeIntoPixels`，与屏幕上的分层窗口无关）。
- **改动日志**：`change_journal_begin`（记录当前 dirty 包基线）、`change_journal_report`、
  `change_journal_end`、`change_journal_discard_test_changes`。报告区分
  `preExistingDirty`（用户既有）、`testDirty`（测试产生）、`modifiedPreExisting`（基线已脏且会话内
  再次被 AgentBridge 写入）、`mutatedPackages/mutatedFiles`、`dirtyPackages` 行；报告持久化到
  `Saved/AgentBridge/ChangeJournal/<scope>.json`，`editor_state.changeJournal` 带摘要。`dryRun` 写入不计入
  mutation；`discard_test_changes` 只清测试包的 dirty 标记，不碰用户脏改动。
- **journal 策略与不可归因写入**：扩展 provider 的 target `journal_policy` 支持
  `strict`（默认）/`warn`/`off`；报告新增 `mutatedTools`、`unattributedMutations`、
  `hasUnattributedMutations`。`batch` 子调用逐个记录，`dryRun` 不计入，`run_python`/
  `editor_exec` 或未知写工具若无法提取包/文件参数会进入不可归因集合，由 dirty guard 按策略处理。
- **资产安全策略**：provider target `asset_policy` 由 `flowwright-unreal` 统一实现
  （`warm`/`cold`/`read_only`），AgentBridge 扩展只透传/校验；不实现资产回滚。
- **多实例 slot 与 sidecar 路由**：编辑器启动参数 `-AgentBridgeSlot=<slot>` 会写入 `Saved/AgentBridge/instance-<pid>.json`
  的 `slot` 字段，供项目暖池按 slot 发现/复用多个编辑器；sidecar 用 `--slot <slot>` 或环境变量
  `AGENT_BRIDGE_SLOT` 显式路由到目标实例，未指定且多实例时仍报冲突（列出 slot 与路由方法），
  指定的 slot 不存在时返回明确错误；无 `slot` 字段的旧实例按 `slot-0` 兼容。
- **工具契约测试**：`flowwright_extension/tests/test_tool_contract.py` 交叉校验两个 C++ 模块的工具
  注册（Editor 的 handler 表 + Runtime 的 `RegisterTool` 调用）、sidecar 与 `flowwright_unreal.bridge`
  的工具清单/读写分类/change journal 接线，并对故意漂移的样例断言会报错；
  `test_sidecar_slot.py` 覆盖多 slot 路由。运行扩展测试需让 `flowwright_unreal` 可导入（GhostTown 的
  `.venv` 或设置 `PYTHONPATH` 指向 `flowwright-unreal` 仓库），例如
  `PYTHONPATH=<flowwright-unreal> python -m unittest discover -s flowwright_extension/tests -t flowwright_extension`。
