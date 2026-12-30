# FlowwrightExtension

Optional Flowwright extension bundled with UnrealAgentBridge. The UE plugin (`Source/` +
`Tools/agent_bridge.py`) does not require Flowwright; projects that use Flowwright add this
extension manifest to their workspace.

The extension is part of AgentBridge rather than a separate middle-layer package: its
provider, host driver, warm pool/reaper and `ue.*` Actions live directly in the
`agent_bridge_flowwright` package and share AgentBridge's plugin/sidecar version.

See `README.md` (§7, English) or `../Docs/zh_CN/FlowwrightExtension.md` (中文) for the
overview and options, and `docs/bridge-protocol-v1.md` for the bridge protocol contract.

## Layout

- `agent_bridge_flowwright/` — the extension implementation:
  - `bridge.py` — bridge protocol constants, `AgentBridgeAdapter`, HTTP `/agent/invoke`
    transport, readonly sidecar call and dirty guard.
  - `host.py` — `AgentBridgeHostDriver` using `Saved/AgentBridge` instance files and
    `-AgentBridgeSlot`.
  - `pool.py` — warm editor pool status/sweep and background idle reaper.
  - `provider.py` — `AgentBridgeProvider` (lifecycle, asset policy, reset, change journal,
    evidence and reaper wiring).
  - `values.py` / `actions/` — `ue.*` Action registry and its 22 Actions.
- `agent_bridge.extension.json` / `agent_bridge.provider.json` / `unreal.actions.json` —
  Flowwright extension manifest, provider descriptor and Action snapshot.
- `tests/` — extension, sidecar, tool-contract and runtime tests.

## Usage

Add `<Project>/Plugins/AgentBridge/FlowwrightExtension/agent_bridge.extension.json` to the
Flowwright workspace `extensions.paths` (or point `extensions.paths` at this directory).
Python dependency floor is `flowwright>=0.4.2,<1`.

Run tests from this directory (the directory itself is on `sys.path`):

```bash
python -m unittest discover -s tests -t . -v
```
