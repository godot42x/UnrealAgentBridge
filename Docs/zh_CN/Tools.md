# AgentBridge 中文文档：工具

[← 返回中文 README](../../README-zh_CN.md)

## 4. 工具

### 4.1 工具清单

sidecar 默认暴露 40 个工具加 `help`；设置 `AGENT_BRIDGE_ENABLE_PYTHON=1` 后增加 `run_python`。所有工具都接受 `backend` 参数：`auto`（默认）、`live`、`offline`。`auto` 在每次调用前通过 `/agent/health` 探活，不缓存结果。live-only 工具在没有编辑器端点时直接报错。

引擎还注册了 sidecar 不直接暴露的内部工具：`ping`、`batch`、`log_tail`、`game_state`、`editor_exec`、`open_tab`、`slate_input`、`slate_screenshot`、`slate_dump`、`loaded_dlls`。Flowwright 扩展会使用其中一部分。

| 分组 | 工具 | 用途 |
|---|---|---|
| 核心 | `help`、`status`、`editor_state`、`run_batch`、`hot_reload`、`hot_reload_status`、`run_python` | 用法、后端状态、编辑器状态、批量、C++ 编译、Python 逃生舱。 |
| 资产 | `list_assets`、`list_row_structs`、`export_asset`、`import_asset`、`set_object_property`、`create_asset`、`find_blueprints` | 列出、导出、导入、修改、新建与追踪资产。 |
| 控件 | `export_widget_tree`、`create_widget_blueprint`、`apply_widget_tree`、`add_widget`、`set_widget_property`、`compile_widget_blueprint` | 读取与搭建 UMG 控件布局。 |
| 编辑器会话 | `editor_open_map`、`pie_start`、`pie_stop`、`pie_state`、`close_editor` | 加载地图、控制 PIE、关闭编辑器。 |
| 游戏世界 | `game_actors`、`game_object`、`game_components`、`game_reflect`、`game_exec`、`game_trace`、`game_screenshot`、`game_input`、`game_input_bindings`、`game_object_json`、`game_subsystem_json` | 观察与驱动运行中的游戏世界。 |
| 改动日志与 overlay | `change_journal_begin`、`change_journal_report`、`change_journal_end`、`change_journal_discard_test_changes`、`overlay_state`、`overlay_configure` | 归类测试脏改动与控制 overlay。 |

`status` 映射到引擎工具 `ping`，`run_batch` 映射到引擎工具 `batch`。带参数的完整清单见 `help` 与 MCP `tools/list`。

### 4.2 资产工具

- `export_asset` 把单个 DataTable 或 DataAsset 导出为 JSON。`filterMeta=true` 只导出标有 `ExportToBackend` 的字段；`comments=true` 内联字段注释。
- `import_asset` 把 JSON 写回资产并保存。先传 `dryRun: true`：它返回新增、删除、修改的行，缺失字段与 VCS 风险，不触碰资产内存。
- `import_asset` 有两道门禁。字段门禁默认拒绝字段不全的 JSON；`allowMissingFields=true` 放行，但缺失字段会被清成默认值。VCS 门禁查询资产状态；`vcsPolicy` 默认 `warn`，`strict` 直接拒绝。
- `set_object_property` 只改一个属性，其他字段不动，适合增量修改。`import_asset` 是全量覆盖，抄漏一个键就会把该字段清成默认值。模式：`set`、`append`、`remove`、`mapSet`、`mapRemove`。不支持 Instanced 子对象，遇到会明确报错。
- `list_assets` 不加载资产；`list_row_structs` 列出 `FTableRowBase` 派生结构；`find_blueprints` 只走 AssetRegistry 标签。
- `create_asset` 支持三类资产：

| `assetType` | 必填 | 可选 |
|---|---|---|
| `DataTable` | `rowStruct` | `rowsJson` |
| `DataAsset` | `assetClass` | `json` |
| `Blueprint` | `assetClass`（父类） | — |

`find_blueprints` 覆盖三种派生关系：直接派生、经其他蓝图间接派生（`blueprintDepth` 标出跳数）、经 C++ 中间子类派生（`exactNativeAncestor=true` 排除这种情况）。`baseClass` 接受 native 类名、去前缀名、完整 `/Script/...` 路径或蓝图资产路径。

### 4.3 控件搭建工具

用下面的顺序，不打开 UMG 设计器就能搭出 WBP：

```
create_widget_blueprint(assetPath, parentClass, rootPanel)
  → apply_widget_tree(objectPath, tree, dryRun=true)
  → apply_widget_tree(objectPath, tree, dryRun=false)
  → compile_widget_blueprint(objectPath)      （可选：要结构化诊断时）
```

规则：

- `slot` 用 typed 字段：`anchors`、`offsets`、`alignment`、`padding`、`hAlign`、`vAlign`、`size`、`row` 等。不要照抄 `export_widget_tree` 里的 `LayoutData` 字符串，那是给人看的格式化产物。
- 每个子节点必须给 `name`，且必须与 C++ 侧 `meta=(BindWidget)` 属性名完全一致。名字不匹配时运行期是 `nullptr`，编辑器不报错。
- `apply_widget_tree` 默认 `dryRun=true`；按名字匹配，所以重复调用是幂等的。`mode` 为 `merge`（默认）或 `replace`，`prune` 默认 `false`。它会校验 BindWidget 并编译 WBP；编译失败时不落盘。
- `add_widget` 与 `set_widget_property` 是单节点简写；`set_widget_property` 默认 `dryRun=false`。`export_widget_tree` 返回 `outline`、`bindings` 与 `warnings`；`includeStyle=false` 可减小输出；传目录会批量导出该目录下所有 WBP（`limit` 默认 50）。
- 父类带必需的 BindWidget 属性时，`create_widget_blueprint` 要传 `compile=false`：空 WBP 无法编译。然后由 `apply_widget_tree` 一次把绑定控件建齐。
- `compile_widget_blueprint` 返回 `status`（`UpToDate`、`Error` 或 `UpToDateWithWarnings`）、`errors`、`warnings` 与逐属性的 `bindings`。未绑定的 `BindWidgetOptional` 只给 warning，但运行期是 `nullptr`。

完整契约见 `Docs/WidgetWriteTools-Design.md`。

### 4.4 热重载

`hot_reload` 按编辑器状态自动选路径。两条路径能力不等价：

| 编辑器 | 路径 | 耗时 | 能做 | 不能做 |
|---|---|---|---|---|
| 开着 | Live Coding | 首次约 50 秒，之后数秒 | 改函数体、加日志、调参数。 | 新增 `UCLASS`/`USTRUCT`/`UENUM`、改头文件布局、写磁盘 DLL。 |
| 关着 | `Build.bat`（完整 UBT） | 约 2 分钟 | 新增反射类型、改头文件、完整构建。 | 编辑器必须关闭。 |

- 离线路径使用 `target`（从 `Source/*.Target.cs` 自动推导）、`config`（默认 `DebugGame`）与 `extraArgs`（默认 `-NoUba -NoParallelExecutor`）。这两个参数避免执行器把真实编译错误吞成一句 `Exited with error code 1`。
- 查看返回的 `uht` 字段。只改 `.cpp` 时 `(0 files written)` 正常；如果改了含反射宏的头文件却仍然是 `0 files written`，说明反射层没有重新生成，接下来会撞 `C4430`/`C2143` 指向 `GENERATED_BODY()` 的假错误。清空 `Intermediate/Build/Win64/UnrealEditor/Inc/<Module>/UHT` 再编译。
- `hot_reload {wait: false}` 立即返回，之后用 `hot_reload_status` 轮询 `compiling` 字段。

### 4.5 编辑器会话、PIE 与游戏世界

- `editor_state` 只读，返回未保存资产数量与清单、`pieRunning`、`compiling`、`safeToClose`。请求用户关闭编辑器前先调它。
- `pie_start` 在下一帧启动进程内 PIE，随后轮询 `pie_state` 直到 `ready=true`。`pie_start` 可选传 `map`、`start_location`、`start_rotation`。
- `pie_stop` 在下一帧结束 PIE，轮询 `pie_state` 直到 `pieRunning=false`。
- `game_*` 工具优先解析 PIE 世界，其次解析独立游戏世界。`game_input` 通过引擎输入路径注入输入。`game_screenshot` 写图片文件；`game_screenshot {include_overlay: true}` 会把视口 HUD 合成进图片。
- 共有两套 overlay：Editor 模块负责全桌面 overlay（原生 Win32 分层窗口），显示 "AGENT CONTROLLING" banner、指针与编辑器 UI 操作的按键提示；Runtime 模块负责 `game_input` 的视口内 HUD。两套 overlay 都在无输入超时、PIE 停止、编辑器关闭或禁用时隐藏。
- `change_journal_begin` 记录当前脏包基线。`change_journal_report` 归类 `preExistingDirty`、`testDirty`、`modifiedPreExisting`、`mutatedPackages` 与 `unattributedMutations`。`change_journal_end` 结束 scope 并把报告持久化到 `Saved/AgentBridge/ChangeJournal/<scope>.json`。`change_journal_discard_test_changes` 只清测试脏标记，不改用户脏状态，也不恢复资产内容。

桌面 overlay 规则：不要换回 Slate `SWindow` + PerPixel。本引擎的逐像素透明路径未启用，窗口会变成不透明黑屏。

### 4.6 Python 逃生舱

`run_python` 在编辑器进程里执行任意 Python。它受两道独立门禁控制：

| 门禁 | 位置 | 开启方式 | 默认 |
|---|---|---|---|
| 1. 入口可见性 | sidecar | `AGENT_BRIDGE_ENABLE_PYTHON=1` | 关 |
| 2. 执行边界 | 引擎 | 控制台 `AgentBridge.EnablePython 1`，或命令行 `-AgentBridgeEnablePython` | 关 |

- 离线路径：sidecar 自动给 commandlet 传 `-AgentBridgeEnablePython`，无需人工操作。
- 在线路径：必须由人在编辑器控制台打开引擎侧门禁。sidecar 不得通过 HTTP 开门，Agent 不得自己给自己开权限。
- `status` 报告 `pythonExposed`、`pythonGateOpen`、`pythonReady`。

脚本协议：

```python
import unreal
import json

# 1) print() 的内容进入 stdout 字段。
print("hello")

# 2) 全局 RESULT 进入 result 字段。
RESULT = {"count": 3, "items": ["a", "b", "c"]}

# 3) 在脚本里回调本桥的工具；返回 JSON 字符串（信封）。
resp = unreal.AgentBridgeLibrary.call_tool(
    "export_asset",
    json.dumps({"objectPath": "/Game/Data/DT_Foo.DT_Foo"}))
data = json.loads(resp)["data"]

# 4) 从脚本检查引擎侧门禁。
if not unreal.AgentBridgeLibrary.is_python_gate_open():
    raise RuntimeError("Python gate is closed")
```

输出分四路：`stdout`（`print()`）、`stderr`（`sys.stderr`）、`result`（全局 `RESULT`）、`logs`（`unreal.log()` / `log_warning()` / `log_error()`）。`print()` 与 `unreal.log()` 走不同通道，不要混用。

安全边界：脚本拥有与编辑器进程同等的权限，会绕开 `dryRun`、字段门禁与 VCS 门禁。脚本同步执行且无法真正中断，死循环会挂住编辑器；长任务请用离线后端。用完记得关掉控制台门禁。

`run_python` 依赖 `PythonScriptPlugin`；引擎自带 Python 3.11。包装脚本是 `Resources/Python/agent_bridge_runner.py`，运行时复制到临时目录执行。

### 4.7 批量

每次离线调用都会重新启动引擎。用 `run_batch` 把多个操作合并成一次请求。`calls` 按顺序执行，`stopOnError` 默认 `true`，`run_batch` 不允许嵌套。`batch` 里的子调用会逐个记入改动日志。
