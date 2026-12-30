# Flowwright Unreal bridge protocol v1

Protocol version: `agent_bridge_flowwright.bridge.BRIDGE_PROTOCOL_VERSION == "1"`

This document fixes the **tool protocol + adapter contract** inside `FlowwrightExtension`:
the extension's `AgentBridgeProvider`, host driver and `ue.*` Actions on one side, and the
project-local AgentBridge plugin/sidecar on the other. HTTP paths, sidecar/MCP framing and
process discovery details belong to the bridge adapter; the tool names and envelopes below
are what the extension speaks.

## 1. Adapter and client contract

Within the extension, the provider talks to a bridge adapter object matching `UnrealBridgeAdapter`
(the default is `AgentBridgeAdapter`):

- `name`: stable adapter id (for example `agent_bridge`).
- `validate_project(project_root)`: raises when the project cannot be served by this
  bridge (missing plugin/sidecar configuration, unsupported project).
- `create_host_driver(project_root, **kwargs)`: returns a `HostDriver` whose profile
  describes that bridge's instance files, slot flag, health endpoint and process
  lifecycle.
- `client_for_endpoint(endpoint)`: returns an `UnrealBridgeClient` for one validated
  live Editor endpoint.
- `call_readonly(project_root=..., tool=..., arguments=..., timeout_s=...)`: invokes a
  read-only tool without requiring a live Editor endpoint.
- `dirty_guard(record)`: optional pre-stop veto for owned Editor hosts (return a reason,
  or `(reason, True)` for a permanent handoff).

`UnrealBridgeClient.call(tool, arguments, timeout_s)` returns the normalized envelope:

```json
{
  "ok": true,
  "data": {},
  "error": "",
  "logs": []
}
```

Transport failures raise `BridgeError`; tool-level failures may be returned as
`{"ok": false, "error": "..."}`. `unwrap_bridge_result` validates the envelope and
returns `data` or raises `BridgeError` / `BridgeToolError`.

The provider stores the resolved adapter and live client in the session
(`bridge`, `bridge_adapter`, `bridge_client`, `endpoint`, `port`, `pid`, `ownership`,
`slot`, ...). Actions use the session client for live calls and the session adapter for
read-only calls.

## 2. Tool vocabulary

Constants in `agent_bridge_flowwright.bridge` are the protocol source of truth:
`READ_ONLY_TOOLS`, `LIVE_TOOLS`, `CHANGE_JOURNAL_TOOLS`, `BRIDGE_TOOL_NAMES`.

### Read-only tools

Callable through `call_readonly` without a live Editor endpoint; they may also be called
on a live endpoint.

| Tool | Arguments | Result (minimum useful fields) |
|---|---|---|
| `status` | `{}` | bridge/backend/project summary |
| `editor_state` | `{}` | editor map/PIE/dirty state and optional change-journal summary |

### Live-only tools

These require a live Editor endpoint and a `bridge_client`.

| Group | Tools | Notes |
|---|---|---|
| Editor | `editor_open_map` | `{map}` with a long package path (for example `/Game/Maps/L_Main` or a mount path such as `/YourFeature/...`) |
| PIE lifecycle | `pie_state`, `pie_start`, `pie_stop` | `pie_start` accepts optional `map`, `start_location`, `start_rotation`; `pie_state` reports `pieRunning`, `pieActive`, `pieQueued`, `worldReady`, `ready`, `map`, `players` |
| Game observation | `game_actors`, `game_object`, `game_components`, `game_reflect`, `game_trace`, `game_exec` | reflection/trace/exec payloads are passed through; `game_exec` takes `{cmd}` |
| Game evidence/input | `game_screenshot`, `game_input`, `game_input_bindings` | `game_screenshot` takes `{path, ...}` and writes a file; `game_input` takes `{action, ...}` input payload; `game_input_bindings` optionally takes `{context}` |

Action-level waits such as `ue.pie.wait` are local sleeps and are not bridge tools.

### Change journal tools (optional capability)

`CHANGE_JOURNAL_TOOLS` are used for dirty-safe warm-Editor lifecycle. A bridge may make
them unavailable (for example an older plugin); the provider tolerates unavailable
journal calls, and dirty policy is adapter-owned.

| Tool | Arguments | Purpose |
|---|---|---|
| `change_journal_begin` | `{label}` | start a scope and capture `preExistingDirty` baseline |
| `change_journal_report` | `{}` | report baseline/test-owned/modified dirty state (used by dirty guard) |
| `change_journal_end` | `{}` | end the active scope and return the final report |
| `change_journal_discard_test_changes` | `{}` | discard test-owned changes before an owned Editor stop |

## 3. Host and instance conventions

`AgentBridgeHostDriver` is the host driver for the AgentBridge plugin. The generic
`HostDriver` contract comes from `flowwright.hosting`. The driver's profile uses these
class attributes:

- `display_name`: human-readable bridge name used in conflict/readiness messages.
- `instance_subdir`: project-relative directory containing instance files
  (this extension uses `Saved/AgentBridge`).
- `instance_glob`: instance filename pattern (`instance-*.json`).
- `slot_arg_template`: Editor launch argument for a slot (empty means no slot flag); this
  extension uses `-AgentBridgeSlot={slot}`, formatted with `slot-N`.
- `health_path` / `invoke_path`: default endpoint paths when an instance omits them.
- `engine_env_vars`: engine-root environment variables checked before project/props
  discovery.

Instance records are JSON objects containing at least `pid`, `port`, `projectPath` and
`heartbeatUtc`; optional fields include `slot`, `healthPath`, `invokePath`, `host` and
`engineVersion`. The driver:

- ignores instances for a different project and stale/dead entries;
- treats a lone non-`slot-0` slot instance as not adoptable under the base key;
- reports conflicts rather than guessing between multiple instances in the same slot or
  project;
- adopts healthy existing Editors as `external` and only detaches them; owned Editors
  are stopped through the driver and pass through `pre_stop` first;
- launches only when the host spec allows it and waits for an instance heartbeats/health
  check before returning an endpoint.

The default health probe is `GET <health_path>` expecting a JSON object with `ok: true`.
Live calls use `client_for_endpoint(endpoint)` and the bridge adapter decides the actual
wire call (for example POST `/agent/invoke`).

## 4. Asset safety policy

The provider accepts an optional target field `asset_policy`:

| Value | Behaviour |
|---|---|
| `warm` (default) | Current warm-Editor reuse semantics. |
| `cold` | Every Flow gets a dedicated Editor on a unique cold slot/key (never adopts/reuses a warm Editor), and stops it on close (unless the dirty-safe `pre_stop` handoff preserves it for a human). Incompatible with `pool_capacity > 1`. |
| `read_only` | Rejects write-capable bridge tools (`WRITE_TOOLS`: asset/widget writes, `hot_reload`, `run_batch`, `run_python`, `editor_exec`, `close_editor`) before they reach the bridge. Read-only inspection, map open and PIE observation remain available. |

`rollback` is deliberately **not implemented** and is rejected at configuration time:
the change journal only clears dirty flags for test-owned packages and cannot restore
asset package contents. Use `cold` when a Flow writes assets, or `read_only` when it
must not write. The resolved policy is reported in `session_report().asset_policy` and
in close notes for cold instances.

## 5. Compatibility rules

- Additive tools/fields may be added within protocol v1 only when the existing tool
  meanings remain unchanged; breaking vocabulary/envelope/semantics changes bump
  `BRIDGE_PROTOCOL_VERSION`.
- A bridge extension must support the required read-only and live tool groups used by
  the generic `ue.*` Actions it exposes. Change journal tools and host instance support
  are optional capabilities with explicit fallbacks.
- C++ dispatcher / sidecar / Python extension drift is prevented by the cross-layer
  contract test; the extension's constants and this document are the reference for
  that test.
- Project/game-specific Actions, defaults and domain values do not belong in this
  protocol; they stay in a project adapter/extension.
