# AgentBridge 中文文档：Flowwright 扩展

[← 返回中文 README](../../README-zh_CN.md)

## 7. Flowwright 扩展

### 7.1 定位

`FlowwrightExtension/` 是可选的 Flowwright 扩展。插件与 sidecar 不需要 Flowwright。扩展与 AgentBridge 同仓同版本（`0.3.0`），没有独立的中间层包。扩展只依赖 `flowwright` core（`>=0.4.2,<1`，API 6）。

| 路径 | 作用 |
|---|---|
| `agent_bridge.extension.json` | 扩展清单：id `agent_bridge`，provider id `unreal` |
| `agent_bridge.provider.json` | provider 描述与 target schema |
| `agent_bridge_flowwright/bridge.py` | 协议常量、`AgentBridgeAdapter`、HTTP `/agent/invoke`、readonly MCP、dirty guard |
| `agent_bridge_flowwright/host.py` | `AgentBridgeHostDriver`：`Saved/AgentBridge` 实例发现、`-AgentBridgeSlot`、`AGENT_BRIDGE_ENGINE` |
| `agent_bridge_flowwright/provider.py` | `AgentBridgeProvider`：编辑器生命周期、asset policy、reset、change journal、evidence、reaper 接线 |
| `agent_bridge_flowwright/pool.py` | 暖池状态与清理、后台 idle reaper（状态在 `.flowwright/hosts/reaper.json`） |
| `agent_bridge_flowwright/values.py`、`actions/` | `ue.*` Action 注册表与 22 个 Action |
| `unreal.actions.json` | `ue.*` Action 快照 |
| `docs/bridge-protocol-v1.md` | 桥接协议与 adapter 契约（v1） |
| `tests/` | 扩展、运行时、sidecar-slot 与工具契约测试 |

### 7.2 接入与版本

1. 在 Flowwright workspace 的 `extensions.paths` 加入 `<Project>/Plugins/AgentBridge/FlowwrightExtension/agent_bridge.extension.json`，或直接把 `extensions.paths` 指向该目录。
2. 安装 `flowwright>=0.4.2,<1`。`requirements.txt` 记录 Python 侧下限。
3. 不使用 Flowwright 的项目不需要加载本目录。

### 7.3 Provider 选项

| 字段 | 取值 | 默认 | 说明 |
|---|---|---|---|
| `backend` | `auto`、`live`、`offline` | `auto` | `auto`：只读冒烟 + 无头 Automation；`live`：接管或拉起编辑器；`offline`：只用 commandlet |
| `asset_policy` | `warm`、`cold`、`read_only` | `warm` | 见下；`rollback` 明确拒绝 |
| `journal_policy` | `strict`、`warn`、`off` | `strict` | 不可归因写入或日志不可用时的策略 |
| `allow_launch` | boolean | `true` | 无在线编辑器时是否允许 host manager 拉起 |
| `map` | 长包路径 | — | 拉起时的启动地图 |
| `reset` | `false`、`true`、地图字符串，或对象 `{enabled, stop_pie, map, wait_s}` | 停止残留 PIE | 每个 Flow 开始前的重置 |
| `stop_on_close` | boolean | `false` | 结束时是否停止本轮拉起的编辑器；external 永远只 detach |
| `stop_pie_on_close` | boolean | `false` | 结束时是否调用 `pie_stop` |
| `idle_ttl_s` | number | `480` | 空闲多久后回收本轮拉起的编辑器（秒） |
| `pool_capacity` | integer | `1` | 编辑器池容量 |
| `reaper_interval_s` | number | `30` | 回收器扫描间隔 |
| `background_reaper` | boolean | `true` | 是否启动后台空闲回收 |
| `bridge` | string | `agent_bridge` | 桥接 adapter 名 |
| `project_root` | path | 自动 | 工程根 |
| `lease_ttl_s`、`wait_timeout_s`、`startup_timeout_s` | number | — | 租约、等待与启动超时 |

- `asset_policy=warm` 复用暖编辑器；`cold` 为每个 Flow 启动专用编辑器，结束时停止，绝不复用暖实例；`read_only` 在到达桥之前拒绝写工具与 `run_python`、`editor_exec`、`run_batch` 逃生舱。`rollback` 未实现，配置时直接拒绝。
- `journal_policy=strict` 在出现不可归因写入或改动日志不可用时永久交给人工处理；`warn` 保持可重试；`off` 忽略不确定性。
- 暖池为每个编辑器使用一个 slot（`slot-N`）。external 编辑器永远不会被停止。因用户未保存改动而交给人工处理的实例永远不会被回收。

### 7.4 Action

扩展提供 22 个 `ue.*` Action。快照是 `unreal.actions.json`，注册表在 `agent_bridge_flowwright/actions/registry.py`。

- `ue.editor.*`：`status`、`state`、`live_state`、`open_map`、`open_startup_map`
- `ue.pie.*`：`actors`、`components`、`object`、`reflect`、`trace`、`exec`、`input`、`input_bindings`、`look_at`、`move_to`、`screenshot`、`start`、`stop`、`state`、`wait`
- `ue.evidence.capture`
- `ue.automation.run`

`ue.evidence.capture` 一次性采集阶段截图、PIE 状态与自定义 state 作为阶段证据；`ue.automation.run` 以无头自动化命令运行匹配的 UE Automation 测试并返回结果。

### 7.5 测试

```bash
cd FlowwrightExtension
python -m pip install -r requirements.txt
python -m unittest discover -s tests -t . -v
```

`test_extension.py` 校验 manifest、provider 契约、adapter、dirty guard 与 host 发现；`test_extension_runtime.py` 校验 Action 注册表、池、provider 生命周期与资产策略；`test_sidecar_slot.py` 校验多 slot 路由；`test_tool_contract.py` 交叉校验 C++ 分发器、sidecar 与扩展协议常量。
