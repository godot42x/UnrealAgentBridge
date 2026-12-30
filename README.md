# Unreal AgentBridge

[English](README.md) | [简体中文](README-zh_CN.md)

*A local MCP bridge for Unreal Engine Editor tools.*

This is the English README. The English text follows the ASD-STE100 Simplified Technical English style: short sentences, active voice, imperative steps, and one term for one meaning. The Chinese version is in [README-zh_CN.md](README-zh_CN.md), with tool and Flowwright extension details under `Docs/zh_CN/`.

## 1. Overview

Unreal AgentBridge is a plugin for Unreal Engine. It gives an external agent (Claude Code, Codex, Cursor, or a Flowwright Flow) a set of tools. The agent can:

- read and write DataTable and DataAsset files;
- build and change UMG widget layouts;
- control the editor session and PIE;
- observe the game world;
- run Python scripts when the regular tools are not sufficient.

You can install the plugin into any UE project. The plugin does not depend on a game module. The repository also contains an optional Flowwright extension.

### Naming and version

The repository and product name is `UnrealAgentBridge` (`github.com/godot42x/UnrealAgentBridge`). The plugin, modules, paths, and technical IDs keep the name `AgentBridge`. The install path is `<Project>/Plugins/AgentBridge`.

These three places use the same version (`0.3.0`): `AgentBridge.uplugin` (`VersionName`), `Tools/agent_bridge.py` (`SERVER_VERSION`), and `FlowwrightExtension/agent_bridge_flowwright/__init__.py` (`__version__`).

## 2. Quick start

### 2.1 Install the plugin

1. Clone this repository to `<Project>/Plugins/AgentBridge`.
2. Open `<Project>.uproject`.
3. Add this entry: `{"Name": "AgentBridge", "Enabled": true}`.
4. To disable the plugin, set `"Enabled": false`.

`AgentBridge.uplugin` also enables `EnhancedInput` and `PythonScriptPlugin`.

### 2.2 Configure the MCP client

Put `.mcp.json` in the project root. Start the agent from the project root.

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

Rules:

- On Windows, use `py` with `-3`. `py` is the Python Launcher. It selects a real Python 3 interpreter. It does not use the Microsoft Store stub.
- On macOS or Linux, use `python3` without `-3`.
- Do not add an `env` block. Do not set the port. The plugin selects the port.
- The sidecar uses only the Python standard library. It does not need `uv` or a shell wrapper.

### 2.3 Run the self-check

Run this command from the project root:

```bash
py -3 Plugins/AgentBridge/Tools/agent_bridge.py --doctor
```

All items show `[OK]` when the setup is correct. `live_endpoint` can show `[--]`. This is not an error. It means that no editor is open. The sidecar then uses the offline backend.

The check covers: the Python interpreter (not the Store stub), the project file, `UnrealEditor-Cmd.exe`, endpoint health (`/agent/health`), the tool list, AssetRegistry readiness, the project name match, and the Python and editor-write gates.

`--print-config` outputs a ready-to-paste `.mcp.json` snippet with the current interpreter path.

### 2.4 First call

Call `help` first. The `help` tool reads the runtime state and returns the project, backend, port, build target, and the recommended call order. Then call `status`. The `backend` field is `live` or `offline`.

## 3. Architecture

### 3.1 Two hosts, one semantic layer

Two execution paths use the same tool names and the same arguments:

- **Live path**: The agent calls the HTTP endpoint of the open editor at `127.0.0.1:<port>/agent/invoke`. Latency is milliseconds.
- **Offline path**: The sidecar starts `UnrealEditor-Cmd.exe -run=AgentBridgeCommandlet`. Latency is tens of seconds for each call.

Both paths call `AgentTools::InvokeFromString` in the engine. This function is the only semantic layer. The MCP protocol exists only in the sidecar. The engine does not know MCP.

```
MCP client ──stdio──> Tools/agent_bridge.py ──┬─ HTTP → 127.0.0.1:<port>/agent/invoke  (open editor)
                                              └─ process → UnrealEditor-Cmd.exe -run=AgentBridgeCommandlet
                                                                 ↓
                                                    AgentTools::InvokeFromString
                                                                 ↓
                                     Asset / Widget / Editor / Game tool handlers
```

### 3.2 Components

| Part | Location | Purpose |
|---|---|---|
| `AgentBridgeRuntime` | `Source/AgentBridgeRuntime/` | Runtime module. It loads in the editor, in `-game`, and in packaged games. It contains the HTTP endpoint, the instance registry, the tool registry, the core tools (`ping` / `batch` / `log_tail`), the 12 `game_*` world tools, and the in-viewport overlay. |
| `AgentBridgeEditor` | `Source/AgentBridgeEditor/` | Editor-only module. It registers the asset, widget, Slate/editor-UI, change-journal, Python, Live Coding, and editor-session tools into the Runtime registry. It also contains the full-desktop overlay. |
| Sidecar | `Tools/agent_bridge.py` | Zero-dependency MCP stdio server. It selects the backend and exposes the tools. |
| Offline host | `UAgentBridgeCommandlet` | Runs one request in `UnrealEditor-Cmd.exe`. |
| Flowwright extension | `FlowwrightExtension/` | Optional. It provides the 22 `ue.*` Actions, host driver, warm editor pool, and asset/journal policies. |

The `AgentBridgeRuntime` module must not reference editor-only modules: `UnrealEd`, `LevelEditor`, `UMGEditor`, `PythonScriptPlugin`, `LiveCoding`. `AgentBridgeEditor` depends on `AgentBridgeRuntime`. In the editor process, both modules share one HTTP endpoint and one envelope.

### 3.3 Endpoint switches

| Setting | Host | Default |
|---|---|---|
| `-AgentBridge` (command line) | Any host | Forces the endpoint on |
| `-NoAgentBridge` (command line) | Any host | Forces the endpoint off |
| `[AgentBridge] EditorServer=true` in `Config/DefaultGame.ini` | Editor | `true` |
| `[AgentBridge] RuntimeServer=true` in `Config/DefaultGame.ini` | Game (`-game` / packaged) | `false` |

### 3.4 Port selection and instance files

- The plugin has no port setting. It tries ports from `8731` to `8750`.
- It skips each port that another instance of the same project uses.
- Each editor writes `<Project>/Saved/AgentBridge/instance-<pid>.json`. The file has `pid`, `port`, `host`, `project`, `projectPath`, `engineVersion`, `toolCount`, `slot`, and `heartbeatUtc`.
- The write is atomic: write `.tmp`, then move. The heartbeat updates every 5 seconds. A clean exit removes the file.
- The sidecar matches instances by the absolute project path. The port is not an identity. The port can change after a restart.
- A heartbeat older than 30 seconds is stale. The sidecar also checks the process ID. A record older than 300 seconds is always stale.

Wait until `/agent/health` returns `{"ok":true,...}`. A listening port is not enough. In tests, the endpoint became ready about 16–28 seconds after process start.

### 3.5 Multiple instances and slots

The sidecar does not select one instance when the project has two or more live instances. Two editors hold two copies of the asset memory. A save from one editor silently overwrites the other. The sidecar returns a conflict and lists the instances.

| Case | Sidecar behavior |
|---|---|
| `--slot <slot>` or `AGENT_BRIDGE_SLOT=<slot>` is set | Match only that slot. If it is missing, return an explicit error. |
| No slot, one instance | Use it. |
| No slot, zero instances | Try `127.0.0.1:8731` (startup grace period or legacy plugin). |
| No slot, two or more instances | Report a conflict. Do not guess. |

A legacy instance file without `slot` is `slot-0`. The warm pool starts one editor for each slot with `-AgentBridgeSlot=slot-N`. Use an explicit slot route when several slots are active.

### 3.6 Why there are only two paths

There is no persistent headless editor service. Unreal does not lock assets while it runs. On save, it writes a temporary file and moves the file over the target. This operation has no cross-process lock. Two engine processes that hold the same package can overwrite each other without an error. Therefore:

- If an editor is open, use its endpoint. One process, one asset memory, one writer.
- If the editor is closed, use the offline commandlet. Merge many calls into one `run_batch`.

### 3.7 Design rule: the plugin does not guess

| Item | Who decides |
|---|---|
| Content directories (`/Game/Data`? `/Game/Config/Data`?) | The agent reads `Content/` and passes `dir` to `list_assets`. |
| Build target name | The plugin reads the `*.Target.cs` with `Type=TargetType.Editor`. The caller sets `target` only if this fails. |
| Engine location | The plugin reads `Intermediate/ProjectFiles/UECommon.props`, then checks the editor path. |

`list_assets` with no `dir` scans `/Game` only. A directory heuristic would carry habits from another project.

## 4. Tools

### 4.1 Tool list

The sidecar exposes 40 tools plus `help` by default. It adds `run_python` when `AGENT_BRIDGE_ENABLE_PYTHON=1`. All tools accept `backend`: `auto` (default), `live`, or `offline`. `auto` probes `/agent/health` before each call and does not cache the result. Live-only tools fail when no editor endpoint is available.

The engine also registers internal tools that the sidecar does not expose directly: `ping`, `batch`, `log_tail`, `game_state`, `editor_exec`, `open_tab`, `slate_input`, `slate_screenshot`, `slate_dump`, and `loaded_dlls`. The Flowwright extension uses some of these tools.

| Group | Tools | Purpose |
|---|---|---|
| Core | `help`, `status`, `editor_state`, `run_batch`, `hot_reload`, `hot_reload_status`, `run_python` | Usage, backend state, editor state, batch, C++ compile, Python escape hatch. |
| Assets | `list_assets`, `list_row_structs`, `export_asset`, `import_asset`, `set_object_property`, `create_asset`, `find_blueprints` | List, export, import, edit, create, and trace assets. |
| Widgets | `export_widget_tree`, `create_widget_blueprint`, `apply_widget_tree`, `add_widget`, `set_widget_property`, `compile_widget_blueprint` | Read and build UMG widget layouts. |
| Editor session | `editor_open_map`, `pie_start`, `pie_stop`, `pie_state`, `close_editor` | Map load, PIE control, editor close. |
| Game world | `game_actors`, `game_object`, `game_components`, `game_reflect`, `game_exec`, `game_trace`, `game_screenshot`, `game_input`, `game_input_bindings`, `game_object_json`, `game_subsystem_json` | Observe and drive the running game world. |
| Journal and overlay | `change_journal_begin`, `change_journal_report`, `change_journal_end`, `change_journal_discard_test_changes`, `overlay_state`, `overlay_configure` | Classify test dirty state and control the overlay. |

`status` maps to the engine tool `ping`. `run_batch` maps to the engine tool `batch`. The full list with arguments is available from `help` and from MCP `tools/list`.

### 4.2 Asset tools

- `export_asset` writes one DataTable or DataAsset to JSON. `filterMeta=true` exports only `ExportToBackend` fields. `comments=true` adds field comments.
- `import_asset` writes JSON back and saves the asset. Run it first with `dryRun: true`. The dry run returns added, removed, and modified rows, missing fields, and VCS risks. It does not touch the asset memory.
- `import_asset` has two gates. The field gate rejects JSON with missing fields by default. `allowMissingFields=true` lets the write continue, but missing fields become default values. The VCS gate checks the asset state. `vcsPolicy` is `warn` by default; `strict` rejects the write.
- `set_object_property` changes one property and keeps all other fields. Use it for small edits. `import_asset` replaces the full object, so a missing key resets that field to its default. Modes: `set`, `append`, `remove`, `mapSet`, `mapRemove`. It does not support instanced subobjects; it returns an error for them.
- `list_assets` does not load assets. `list_row_structs` lists `FTableRowBase` structs. `find_blueprints` uses AssetRegistry tags only.
- `create_asset` creates one of three asset types:

| `assetType` | Required | Optional |
|---|---|---|
| `DataTable` | `rowStruct` | `rowsJson` |
| `DataAsset` | `assetClass` | `json` |
| `Blueprint` | `assetClass` (parent class) | — |

`find_blueprints` covers three relations: direct derivation, indirect derivation through other blueprints (`blueprintDepth`), and derivation through a C++ intermediate class (`exactNativeAncestor=true` excludes this case). The `baseClass` argument accepts a native class name, a name without the prefix, a full `/Script/...` path, or a blueprint asset path.

### 4.3 Widget authoring tools

Use this sequence to build a WBP without the UMG designer:

```
create_widget_blueprint(assetPath, parentClass, rootPanel)
  → apply_widget_tree(objectPath, tree, dryRun=true)
  → apply_widget_tree(objectPath, tree, dryRun=false)
  → compile_widget_blueprint(objectPath)      (optional: structured diagnostics)
```

Rules:

- Use typed `slot` fields: `anchors`, `offsets`, `alignment`, `padding`, `hAlign`, `vAlign`, `size`, `row`, and more. Do not copy the `LayoutData` strings from `export_widget_tree`. Those strings are formatted output for humans.
- Each child node must have a `name`. The name must be exactly equal to the C++ `meta=(BindWidget)` property name. A mismatch gives a runtime `nullptr` and no editor error.
- `apply_widget_tree` defaults to `dryRun=true`. It matches nodes by name, so a repeated run is idempotent. `mode` is `merge` (default) or `replace`. `prune` defaults to `false`. It validates BindWidget and compiles the WBP. It does not save the asset when the compile fails.
- `add_widget` and `set_widget_property` are single-node shorthands. `set_widget_property` defaults to `dryRun=false`. `export_widget_tree` returns `outline`, `bindings`, and `warnings`; `includeStyle=false` makes the result smaller; a directory input exports all WBPs in that directory (`limit` default 50).
- If the parent class has required BindWidget properties, pass `compile=false` to `create_widget_blueprint`. An empty WBP cannot compile. Then let `apply_widget_tree` create all bound widgets in one step.
- `compile_widget_blueprint` returns `status` (`UpToDate`, `Error`, or `UpToDateWithWarnings`), `errors`, `warnings`, and per-property `bindings`. An unbound `BindWidgetOptional` appears only as a warning, but it is a runtime `nullptr`.

The full contract is in `Docs/WidgetWriteTools-Design.md`.

### 4.4 Hot reload

`hot_reload` selects the path from the editor state. The two paths are not equivalent.

| Editor | Path | Time | Can do | Cannot do |
|---|---|---|---|---|
| Open | Live Coding | First call about 50 s, then seconds | Change function bodies, add logs, change values. | Add `UCLASS`/`USTRUCT`/`UENUM`; change header layout; write the DLL to disk. |
| Closed | `Build.bat` (full UBT) | About 2 minutes | Add reflection types, change headers, full build. | The editor must be closed. |

- The offline path uses `target` (auto-derived from `Source/*.Target.cs`), `config` (`DebugGame` by default), and `extraArgs` (`-NoUba -NoParallelExecutor` by default). These two flags stop the executors from swallowing real compile errors.
- Check the `uht` field. `(0 files written)` is normal for a `.cpp`-only change. If you changed a header with reflection macros, `0 files written` means UHT did not regenerate the reflection layer. The next compile will show `C4430`/`C2143` at `GENERATED_BODY()`. Clear `Intermediate/Build/Win64/UnrealEditor/Inc/<Module>/UHT` and compile again.
- `hot_reload {wait: false}` returns immediately. Poll `hot_reload_status` until `compiling` is false.

### 4.5 Editor session, PIE, and game world

- `editor_state` is read-only. It returns the dirty package count and list, `pieRunning`, `compiling`, and `safeToClose`. Call it before you ask the user to close the editor.
- `pie_start` starts an in-process PIE session on the next frame. Poll `pie_state` until `ready=true`. `pie_start` accepts an optional `map`, `start_location`, and `start_rotation`.
- `pie_stop` stops PIE on the next frame. Poll `pie_state` until `pieRunning=false`.
- The `game_*` tools resolve the PIE world first, then the standalone game world. `game_input` injects input through the engine input path. `game_screenshot` writes an image file. `game_screenshot {include_overlay: true}` adds the viewport HUD to the image.
- Two overlays exist. The Editor module owns the full-desktop overlay (a native Win32 layered window). It shows the "AGENT CONTROLLING" banner, pointer, and key tips for editor UI actions. The Runtime module owns the in-viewport HUD for `game_input`. Both overlays hide after the inactivity timeout, on PIE stop, on editor close, and on disable.
- `change_journal_begin` records the current dirty packages as a baseline. `change_journal_report` classifies `preExistingDirty`, `testDirty`, `modifiedPreExisting`, `mutatedPackages`, and `unattributedMutations`. `change_journal_end` closes the scope and persists the report to `Saved/AgentBridge/ChangeJournal/<scope>.json`. `change_journal_discard_test_changes` clears only test dirty flags; it does not change user dirty state and does not restore asset contents.

Desktop overlay rule: do not replace the native Win32 layered window with a Slate `SWindow` plus `EWindowTransparency::PerPixel`. This engine has per-pixel transparency disabled. The window becomes an opaque black screen.

### 4.6 Python escape hatch

`run_python` runs arbitrary Python in the editor process. Two independent gates control it:

| Gate | Location | How to open | Default |
|---|---|---|---|
| 1. Tool visibility | sidecar | `AGENT_BRIDGE_ENABLE_PYTHON=1` | Off |
| 2. Execution boundary | engine | `AgentBridge.EnablePython 1` in the console, or `-AgentBridgeEnablePython` on the command line | Off |

- Offline path: the sidecar adds `-AgentBridgeEnablePython` to the commandlet. No manual step is necessary.
- Live path: a human must open the engine gate in the editor console. The sidecar must not open it over HTTP. An agent must not give itself this permission.
- `status` reports `pythonExposed`, `pythonGateOpen`, and `pythonReady`.

The script protocol:

```python
import unreal
import json

# 1) print() goes to the stdout field.
print("hello")

# 2) The global RESULT goes to the result field.
RESULT = {"count": 3, "items": ["a", "b", "c"]}

# 3) Call a bridge tool from the script. The result is a JSON string (envelope).
resp = unreal.AgentBridgeLibrary.call_tool(
    "export_asset",
    json.dumps({"objectPath": "/Game/Data/DT_Foo.DT_Foo"}))
data = json.loads(resp)["data"]

# 4) Check the engine gate from the script.
if not unreal.AgentBridgeLibrary.is_python_gate_open():
    raise RuntimeError("Python gate is closed")
```

Output channels: `stdout` (from `print()`), `stderr` (from `sys.stderr`), `result` (the global `RESULT`), and `logs` (from `unreal.log()`, `log_warning()`, `log_error()`). `print()` and `unreal.log()` use different channels. Do not mix them.

Security boundary: the script has the same permissions as the editor process. It bypasses the `dryRun`, field, and VCS gates. The script is synchronous and cannot be interrupted; a dead loop blocks the editor. Use the offline backend for long scripts. Close the console gate after use.

`run_python` needs `PythonScriptPlugin`. The engine ships Python 3.11. The wrapper script is `Resources/Python/agent_bridge_runner.py`. The engine copies it to a temporary directory and runs it there.

### 4.7 Batch

Each offline call starts the engine again. Merge many operations into one `run_batch`. `calls` runs in order. `stopOnError` defaults to `true`. `run_batch` does not allow nested batches. Sub-calls in a batch are recorded one by one in the change journal.

## 5. Safety rules

The four hard rules for agent calls are defined once in `.agent/skills/agent-bridge/SKILL.md` (§ 四条硬规则). Read that section before you call a write tool or close the editor. They cover: run `import_asset` with `dryRun: true` first; do a full rebuild and editor restart for new reflection types; ask the user before you close the editor; and use `run_batch` on the offline backend.

The following rules are specific to the bridge:

- The endpoint accepts loopback peers only and has no authentication. Do not expose it to a network.
- The sidecar refuses its write tools (`import_asset`, `set_object_property`, `create_asset`, `run_python`) against a live editor by default. Use `backend=offline`, or set `AGENT_BRIDGE_ALLOW_EDITOR_WRITE=1` after you confirm that the editor has no unsaved changes.
- `run_python` is off by default and has two gates (§4.6). Keep it off for normal read and write work.
- The change journal does not roll back asset contents. It only classifies dirty state and clears test-owned dirty flags. Use the Flowwright `asset_policy=read_only` or `cold` policy when a Flow must not write or must not reuse an editor.

## 6. Configuration and diagnostics

### 6.1 Environment variables

All variables are optional.

| Variable | Default | Purpose |
|---|---|---|
| `AGENT_BRIDGE_PROJECT` | Find `*.uproject` upward | Project path |
| `UNREAL_EDITOR_CMD` | Auto-resolve | `UnrealEditor-Cmd.exe` for the offline backend |
| `AGENT_BRIDGE_ENGINE` | Registry `HKCU\Software\Epic Games\Unreal Engine\Builds` | Source-built engine root |
| `AGENT_BRIDGE_TIMEOUT` | `900` | Offline call timeout in seconds |
| `AGENT_BRIDGE_BUILD_TIMEOUT` | `1800` | Offline build timeout in seconds |
| `AGENT_BRIDGE_ENABLE_PYTHON` | `0` | Expose `run_python` in the sidecar |
| `AGENT_BRIDGE_SLOT` | — | Route to one editor slot (`--slot` also works) |
| `AGENT_BRIDGE_ALLOW_EDITOR_WRITE` | `0` | Allow sidecar write tools (`import_asset`, `set_object_property`, `create_asset`, `run_python`) against a live editor |

### 6.2 Offline cost

Each offline call starts a full engine process (about 30–90 seconds, depending on the project and machine). `run_batch` pays this cost once. Keep the editor open for frequent table edits and UI checks; the live path takes milliseconds. Measure the real cost with `status` and the logs.

### 6.3 Troubleshooting

| Symptom | Cause | Fix |
|---|---|---|
| Every call is slow | Editor is closed; the sidecar uses the offline backend | Check `live_endpoint` in `--doctor`; open the editor |
| Slow right after editor start | Endpoint is not bound yet (16–28 s) | Wait for `/agent/health` = `{"ok":true}` |
| `status` reports N instances and no selection | Several editors hold the same project assets | Use `--slot <slot>` or `AGENT_BRIDGE_SLOT`; or ask the user to close the extra editors |
| Log says "启动自检失败" | Another process uses the port | `netstat -ano \| findstr :8731`; the plugin also skips used ports |
| `create_asset` cannot find a class | The new USTRUCT is not in the process | Close editor → `hot_reload` → reopen editor → `list_row_structs` |
| `run_python` is not in the tool list | Sidecar gate is closed | Set `AGENT_BRIDGE_ENABLE_PYTHON=1` |
| `run_python` says the gate is closed | Engine gate is closed | Console `AgentBridge.EnablePython 1`, or start with `-AgentBridgeEnablePython` |
| `list_assets` returns no items | No `dir`; default is `/Game` | Read `Content/` and pass `dir` |
| WBP is `nullptr` at runtime | BindWidget name mismatch | Use `export_widget_tree` to check `bindings` and `warnings` |
| `live_endpoint` is `[--]` in `--doctor` | No editor is open | Not an error; the offline backend is available |

## 7. Flowwright extension

### 7.1 What it is

`FlowwrightExtension/` is an optional extension for Flowwright. The plugin and the sidecar do not need Flowwright. The extension shares the AgentBridge package and version `0.3.0`. There is no separate middle-layer package. The extension depends only on `flowwright` core (`>=0.4.2,<1`, API 6).

| Path | Purpose |
|---|---|
| `agent_bridge.extension.json` | Extension manifest: id `agent_bridge`, provider id `unreal` |
| `agent_bridge.provider.json` | Provider descriptor and target schema |
| `agent_bridge_flowwright/bridge.py` | Protocol constants, `AgentBridgeAdapter`, HTTP `/agent/invoke`, read-only MCP, dirty guard |
| `agent_bridge_flowwright/host.py` | `AgentBridgeHostDriver`: `Saved/AgentBridge` instance discovery, `-AgentBridgeSlot`, `AGENT_BRIDGE_ENGINE` |
| `agent_bridge_flowwright/provider.py` | `AgentBridgeProvider`: editor lifecycle, asset policy, reset, change journal, evidence, reaper wiring |
| `agent_bridge_flowwright/pool.py` | Warm editor pool status and sweep, background idle reaper (state in `.flowwright/hosts/reaper.json`) |
| `agent_bridge_flowwright/values.py`, `actions/` | `ue.*` Action registry and 22 Actions |
| `unreal.actions.json` | `ue.*` Action snapshot |
| `docs/bridge-protocol-v1.md` | Bridge protocol and adapter contract (v1) |
| `tests/` | Extension, runtime, sidecar-slot, and tool-contract tests |

### 7.2 Setup and versions

1. Add `<Project>/Plugins/AgentBridge/FlowwrightExtension/agent_bridge.extension.json` to the Flowwright workspace `extensions.paths`. You can also point `extensions.paths` at this directory.
2. Keep `flowwright>=0.4.2,<1` installed. `requirements.txt` records the Python floor.
3. A project without Flowwright does not load this directory.

### 7.3 Provider options

| Target field | Values | Default | Notes |
|---|---|---|---|
| `backend` | `auto`, `live`, `offline` | `auto` | `auto`: read-only smoke + headless Automation; `live`: adopt or start an editor; `offline`: commandlet only |
| `asset_policy` | `warm`, `cold`, `read_only` | `warm` | See below. `rollback` is rejected. |
| `journal_policy` | `strict`, `warn`, `off` | `strict` | Policy for an unattributed write or a missing journal |
| `allow_launch` | boolean | `true` | Allow the host manager to start an editor when none is live |
| `map` | long package path | — | Startup map for a launched editor |
| `reset` | `false`, `true`, map string, or object `{enabled, stop_pie, map, wait_s}` | stops leftover PIE | Reset before each Flow |
| `stop_on_close` | boolean | `false` | Stop a Flow-owned editor at close. External editors are always detached only. |
| `stop_pie_on_close` | boolean | `false` | Stop PIE at Flow close |
| `idle_ttl_s` | number | `480` | Idle time before the reaper stops a Flow-owned editor |
| `pool_capacity` | integer | `1` | Number of editor slots |
| `reaper_interval_s` | number | `30` | Reaper scan interval |
| `background_reaper` | boolean | `true` | Start the background idle reaper |
| `bridge` | string | `agent_bridge` | Bridge adapter name |
| `project_root` | path | auto | Project root |
| `lease_ttl_s`, `wait_timeout_s`, `startup_timeout_s` | number | — | Lease, wait, and startup limits |

- `asset_policy=warm` reuses a warm editor. `cold` starts a dedicated editor for each Flow, stops it at close, and never reuses a warm editor. `read_only` rejects write tools and the `run_python`, `editor_exec`, and `run_batch` escape hatches before the bridge. `rollback` is not implemented and is rejected.
- `journal_policy=strict` hands off permanently when an unknown write occurred or the journal is unavailable. `warn` keeps the session retryable. `off` ignores the uncertainty.
- The warm pool uses one slot per editor (`slot-N`). External editors are never stopped. An editor handed off to a human because of unsaved user edits is never evicted.

### 7.4 Actions

The extension provides 22 `ue.*` Actions. The manifest `unreal.actions.json` is the snapshot; the registry is in `agent_bridge_flowwright/actions/registry.py`.

- `ue.editor.*`: `status`, `state`, `live_state`, `open_map`, `open_startup_map`
- `ue.pie.*`: `actors`, `components`, `object`, `reflect`, `trace`, `exec`, `input`, `input_bindings`, `look_at`, `move_to`, `screenshot`, `start`, `stop`, `state`, `wait`
- `ue.evidence.capture`
- `ue.automation.run`

`ue.evidence.capture` collects a stage screenshot, PIE state, and custom state as one evidence record. `ue.automation.run` runs matching UE Automation tests through the headless command and returns the results.

### 7.5 Tests

```bash
cd FlowwrightExtension
python -m pip install -r requirements.txt
python -m unittest discover -s tests -t . -v
```

`test_extension.py` checks the manifest, provider contract, adapter, dirty guard, and host discovery. `test_extension_runtime.py` checks the action registry, pool, provider lifecycle, and asset policy. `test_sidecar_slot.py` checks multi-slot routing. `test_tool_contract.py` checks drift across the C++ dispatcher, sidecar, and extension protocol constants.

## 8. Repository layout

```
AgentBridge.uplugin                 Plugin descriptor (2 modules, version 0.3.0)
Source/
  AgentBridgeRuntime/               Runtime module: HTTP endpoint, registry, game_* tools, viewport overlay
  AgentBridgeEditor/                Editor module: assets, widgets, editor UI, journal, Python, session, desktop overlay
Tools/agent_bridge.py               MCP stdio sidecar (standard library only)
Resources/Python/agent_bridge_runner.py   Wrapper for run_python
Docs/WidgetWriteTools-Design.md     Widget authoring contract
Docs/zh_CN/Tools.md                 Chinese tool reference (README §4)
Docs/zh_CN/FlowwrightExtension.md   Chinese Flowwright extension reference (README §7)
FlowwrightExtension/                Optional Flowwright extension: manifest, provider, host, pool, 22 actions, tests
.agent/skills/agent-bridge/SKILL.md Agent workflow knowledge shipped with the plugin
README.md                           This English user guide
README-zh_CN.md                     Chinese user guide
AGENTS.md                           Working rules and conventions for agents and developers
```

## 9. Development

- Sidecar syntax check: `py -3 -m py_compile Tools/agent_bridge.py`.
- Sidecar self-check: `py -3 Tools/agent_bridge.py --doctor`.
- Extension tests: see §7.5. They need `flowwright>=0.4.2,<1`.
- C++ automation tests: `Source/AgentBridgeEditor/Private/Tests/AgentChangeJournalTests.cpp`.
- Do not run a full `Build.bat` while the editor is open. UBT cannot write locked binaries. Ask the user, save, and close the editor first.
- Add a tool in all layers. See `AGENTS.md` §3 for the registration checklist.
- Document the root cause in code comments. Explain why, not what.

### Documentation index

| Document | Content |
|---|---|
| `README.md` | English user guide (this file) |
| `README-zh_CN.md` | Chinese user guide |
| `Docs/zh_CN/Tools.md` | Chinese tool reference: tool list, assets, widgets, hot reload, session and game world, Python, batch |
| `Docs/zh_CN/FlowwrightExtension.md` | Chinese Flowwright extension reference: overview, setup, provider options, actions, tests |
| `AGENTS.md` | Agent and developer rules, contracts, gotchas |
| `Docs/WidgetWriteTools-Design.md` | Widget write tools contract and engine facts |
| `FlowwrightExtension/README.md` | Extension layout, usage, tests |
| `FlowwrightExtension/docs/bridge-protocol-v1.md` | Bridge protocol v1 |
| `.agent/skills/agent-bridge/SKILL.md` | Agent workflow knowledge shipped with the plugin |
| `help` tool | Runtime state and recommended call order |

## 10. Known limitations

- The endpoint accepts loopback peers only and has no authentication. Do not expose it to a network.
- HTTP requests run on the game thread and wait synchronously. A long compile or a large asset load can make the client time out.
- `import_asset` sends JSON through the MCP text channel. Very large tables are slow. Use `set_object_property` for small edits.
- There are no row-level read or write tools. Use `export_asset`, edit the JSON, and call `import_asset`.
- `run_python` cannot be interrupted. A dead loop blocks the process. Use the offline backend for long scripts.
- Live Coding cannot add `UCLASS`, `USTRUCT`, or `UENUM`, and cannot change header layout. Use a full build.
- `set_object_property` does not support instanced subobjects.
- The change journal classifies dirty state. It does not roll back asset contents.
- `export_widget_tree` returns formatted `LayoutData` strings. The write tools use a separate typed schema. A direct export-edit-import round trip is not complete yet.
