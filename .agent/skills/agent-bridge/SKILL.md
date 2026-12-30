---
name: agent-bridge
description: 通过 MCP 读写 UE 数据资产（DataTable / DataAsset / Blueprint）、导出 WBP 控件树、查派生蓝图、编译 C++ 的工作流。当需要在不手写 uasset 解析的前提下批量改配置表、核对表里实际存了什么、把 UMG 蓝图与 C++ 对齐、或改完 C++ 后需要重载时使用。编辑器开着走 HTTP 端点（毫秒级），关着走无头 commandlet（每次冷启动 40~85 秒）。
---

## 这个技能解决什么

UE 的 `.uasset` 是二进制，手写脚本解析既不可靠也没必要。Agent Bridge 插件把
"读资产 / 改表 / 建资产 / 导出控件树 / 查派生蓝图"做成一组 MCP 工具，
同时挂在两个宿主上：

| 编辑器 | 宿主 | 延迟 |
|---|---|---|
| 开着 | 编辑器内 HTTP 端点 | 毫秒级 |
| 关着 | `UnrealEditor-Cmd` 无头 commandlet | **每次调用 40~85s** |

**编辑器侧不需要任何启动参数**。插件启用后，编辑器一起就自动监听，
`UnrealEditor.exe <Project>.uproject` 原样启动即可。**端口自动挑选**
（从 8731 起，先跳过本工程其它实例已占用的），没有 `-AgentPort=`、没有 ini、
sidecar 也没有端口环境变量。

**多个实例时靠工程路径认身份**：每个编辑器把 `(pid, port, 工程绝对路径)` 写到
`<Project>/Saved/AgentBridge/instance-<pid>.json` 并每 5 秒刷新心跳。sidecar 按
**工程绝对路径**匹配——端口是自动挑的，重启可能变，不能当身份。
同一工程开了两个编辑器时**拒绝自动选择**（两份资产内存会互相覆盖），
`status` 会报冲突并列出各实例 PID 与 slot。处理方式：用 `--slot <slot>` 或环境变量
`AGENT_BRIDGE_SLOT=<slot>` 显式路由到目标实例；或让用户关掉多余实例（先保存）。

**先调 `help`**：它按运行时真实状态输出当前项目、后端、端口、构建目标、
推荐调用顺序和常见坑。比读静态文档准。

---

## 四条硬规则

### 1. `import_asset` 必须先 `dryRun`

`dryRun: true` 只做校验与差异摘要（新增/删除/修改行、缺失字段、VCS 风险），
**不碰资产内存**。跳过它直接写，等于把"字段被静默清成默认值"这类事故交给运气。

```
import_asset {objectPath:"/Game/Data/DT_X.DT_X", json:"...", dryRun:true}
  → 看差异摘要，确认无误
import_asset {objectPath:"/Game/Data/DT_X.DT_X", json:"...", dryRun:false}
```

### 2. 新增 `USTRUCT`/`UCLASS` 必须重新编译并重启编辑器

反射信息只能由 UHT 生成，**Live Coding 带不进新类型**。
顺序是：**先问用户能否关闭编辑器**（见规则 4）→ `close_editor {save:true}` 或用户手动关
→ `hot_reload` → 重开编辑器 → `list_row_structs` 确认 → 才能 `create_asset`。
找不到类时不要靠重试解决，先确认这一步做了没有。

### 3. 关编辑器之前必须先问用户（绝不能自己关）

编辑器里有用户没保存的工作。`hot_reload` 离线遇到编辑器开着时不会自己关，而是返回
`需要你确认：…` 并列出会丢哪些资产。看到这段输出时：

1. **把内容转达给用户**，问能否关闭
2. 用户同意 → `close_editor {save:true}`（先保存全部未保存资产，保存失败则中止关闭）
3. 用户想自己收尾 → 让他手动保存并关闭

禁止事项：

- 禁止用 `taskkill` / `Stop-Process` 之类强杀编辑器——那会直接丢弃未保存内容
- 禁止在用户没同意时调用 `close_editor`
- 不要因为"没有未保存资产"就跳过询问：用户可能正在编辑但尚未产生 dirty 标记

先查会丢什么：

```
editor_state
  → dirtyPackageCount / dirtyPackages / pieRunning / compiling / safeToClose
```

`close_editor` 的 `save` 是必填参数，没有"丢弃未保存改动"这个选项——有 dirty 时
`save:false` 会被直接拒绝。

### 4. 离线时批量必须合并

每次调用都完整启动一次引擎。N 个操作逐个调 = N × 40~85s；
`run_batch` 合并成一次请求只付一次启动成本。

```
run_batch {calls:[
  {tool:"import_asset", args:{...}},
  {tool:"import_asset", args:{...}}
]}
```

---

## 工具速查

| 工具 | 用途 | 关键参数 |
|---|---|---|
| `help` | 用法说明（本地生成，不启引擎） | — |
| `status` | 后端/数据根/AssetRegistry 就绪度 | — |
| `editor_state` | 只读：未保存资产/ PIE / 编译状态 | — |
| `close_editor` | 保存后关闭编辑器（**需用户同意**） | **`save`（必填）** |
| `list_assets` | 列目录下的资产 | **`dir`（必填语义：默认只扫 `/Game`，按项目结构显式传入）** |
| `list_row_structs` | 列可用的 DataTable 行结构 | — |
| `export_asset` | 导出资产为 JSON | `objectPath`、`filterMeta` |
| `import_asset` | 导入 JSON 回资产 | `objectPath`、`json`、**`dryRun`** |
| `set_object_property` | 改单个属性（不覆盖整对象） | `objectPath`、`property`、`mode`、`value`、`dryRun` |
| `create_asset` | 新建资产 | `assetPath`、`assetType`、`rowStruct`/`assetClass` |
| `export_widget_tree` | 导出 WBP 控件树 + 槽位布局 | `objectPath` |
| `create_widget_blueprint` | 新建 WBP（父类带必需 BindWidget 时传 `compile=false`） | `assetPath`、`parentClass`、`rootPanel` |
| `apply_widget_tree` | 声明式控件树合并（默认 `dryRun=true`，编译失败不落盘） | `objectPath`、`tree`、`dryRun` |
| `add_widget` / `set_widget_property` | 单节点追加 / 改属性与槽位 | `objectPath`、`name` / `widget` |
| `compile_widget_blueprint` | 编译 WBP + BindWidget 绑定报告 | `objectPath` |
| `find_blueprints` | 按基类找派生蓝图 | `baseClass`、`widgetOnly` |
| `editor_open_map`、`pie_start` / `pie_stop` / `pie_state` | 编辑器会话与 PIE 控制（live-only） | `map` |
| `game_*`（`game_actors` / `game_object` / `game_components` / `game_exec` / `game_trace` / `game_input` / `game_screenshot` / `game_reflect` 等） | 观察与驱动 PIE / 游戏世界（live-only） | 见 `help` |
| `change_journal_*`、`overlay_*` | 测试脏改动归类 / overlay 状态与控制（live-only） | `scope`、`enabled` |
| `hot_reload` | 编译 C++ | `wait`、`target`、`config` |
| `hot_reload_status` | Live Coding 状态轮询 | — |
| `run_batch` | 多个调用合并成一次请求 | `calls` |
| `run_python` | 逃生舱（默认关闭，两道门禁） | `script` |

---

## 改 C++ 后的重载

`hot_reload` 按编辑器状态自动选路径，**能力不等价**：

| 编辑器 | 路径 | 耗时 | 能做 | 不能做 |
|---|---|---|---|---|
| 开着 | Live Coding | 首次约 50s，之后数秒 | 改**函数体** | 新增 UCLASS/USTRUCT/UENUM、改头文件布局、写磁盘 DLL |
| 关着 | `Build.bat` | 约 2 分钟 | 新增反射类型、改头文件 | 编辑器必须关着 |

```
只改 .cpp 实现：
  改 .cpp → hot_reload（编辑器开着）→ 继续改蓝图/表格

要加 USTRUCT：
  关编辑器 → hot_reload（走 Build.bat）→ 重开编辑器 → list_row_structs 确认
```

**看返回的 `uht` 字段**：`(0 files written)` 在只改 `.cpp` 时正常；
但**改了含反射宏的头文件却是 0**，说明反射层没重新生成，接下来会撞
`C4430`/`C2143` 指向 `GENERATED_BODY()` 的假错误。处置：清空
`Intermediate/Build/Win64/UnrealEditor/Inc/<Module>/UHT` 再编译。

离线路径默认带 `-NoUba -NoParallelExecutor`——这两个执行器会把真实编译错误
吞成一句 `Exited with error code 1`。

---

## 常见故障

| 现象 | 原因 | 处置 |
|---|---|---|
| 每次调用都很慢 | 编辑器没开，静默走了离线 | 开编辑器（**无需任何启动参数**，插件启用即监听 8731） |
| 编辑器刚开就调很慢 | 端点还没绑好（实测 16~28s） | 等 `curl /agent/health` 返回 `{"ok":true}` |
| `status` 报「N 个实例，拒绝自动选择」 | 同一工程开了多个编辑器 | 用 `--slot <slot>` / `AGENT_BRIDGE_SLOT` 显式路由；或让用户关掉多余的（先保存），或用 `close_editor {save:true}` |
| 日志报「启动自检失败」 | 该端口存在重复绑定，请求被别的进程接走 | `netstat -ano \| findstr :8731` 查占用者 |
| `create_asset` 报找不到类 | 新增的 USTRUCT 没编译进进程 | 关编辑器 → `hot_reload` → 重开 |
| `run_python` 工具看不见 | sidecar 门禁没开 | `AGENT_BRIDGE_ENABLE_PYTHON=1` |
| `run_python` 报门禁未开启 | 引擎侧门禁没开 | 控制台 `AgentBridge.EnablePython 1` |
| `list_assets` 结果为空 | 没传 `dir`，默认只扫 `/Game` | 先看 `Content/` 实际结构，再传 `dir` |
| WBP 改完运行期 `nullptr` | `BindWidget` 名字对不上 | 先 `export_widget_tree` 反查绑定关系 |

---

## 自检

```bash
py -3 Plugins/AgentBridge/Tools/agent_bridge.py --doctor
```

一次列出解释器 / 工程 / 离线宿主 / 端点连通 / 工具清单 / 两道门禁状态。
工具"调不通"多数是端口或门禁对不齐，不是 bug。
