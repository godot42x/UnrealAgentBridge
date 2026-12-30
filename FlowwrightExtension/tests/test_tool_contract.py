"""Cross-layer contract checks for AgentBridge's C++ dispatcher, sidecar and Python protocol."""

from __future__ import annotations

import importlib.util
import re
import unittest
from pathlib import Path

from agent_bridge_flowwright.bridge import (
    BRIDGE_TOOL_NAMES,
    CHANGE_JOURNAL_TOOLS,
    LIVE_TOOLS,
    READ_ONLY_TOOLS,
)

ROOT = Path(__file__).resolve().parents[1]
REPO = ROOT.parent


def _load_sidecar():
    sidecar = REPO / "Tools" / "agent_bridge.py"
    spec = importlib.util.spec_from_file_location("agent_bridge_sidecar_contract", sidecar)
    assert spec is not None and spec.loader is not None
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


HANDLER_SOURCES = (
    "Source/AgentBridgeEditor/Private/Bridge/AgentEditorTools.cpp",
    "Source/AgentBridgeRuntime/Private/Bridge/AgentToolRegistry.cpp",
    "Source/AgentBridgeRuntime/Private/World/AgentGameRuntime.cpp",
    "Source/AgentBridgeRuntime/Private/Overlay/AgentOverlay.cpp",
)


def _cpp_handler_names() -> set[str]:
    """Collect every `TEXT("name"), &ToolXxx` registration across the two modules.

    Editor tools live in a static handler table; runtime tools (core / game_* / overlay_*)
    register one by one through AgentTools::RegisterTool. Both spell `TEXT("x"), &ToolFoo`.
    """
    names: set[str] = set()
    for rel in HANDLER_SOURCES:
        source = (REPO / rel).read_text(encoding="utf-8")
        names |= set(re.findall(r'TEXT\("([^"]+)"\), &Tool', source))
    if not names:
        raise AssertionError("C++ tool handler registrations not found")
    return names


def contract_findings(
    *,
    cpp_handlers: set[str],
    sidecar_tools: dict[str, dict],
    sidecar_mapping: dict[str, str],
    sidecar_live_only: frozenset[str],
    required_args: dict[str, set[str]] | None = None,
) -> list[str]:
    """Compare the three layers and return human-readable drift findings."""
    findings: list[str] = []
    sidecar_names = set(sidecar_tools)
    mapped = set(sidecar_mapping)
    if sidecar_names != mapped | {"help"}:
        findings.append(
            "sidecar tool_definitions vs TOOL_TO_ENGINE mismatch: "
            f"only in tool_definitions={sorted(sidecar_names - (mapped | {'help'}))}, "
            f"only in mapping={sorted(mapped - sidecar_names)}"
        )
    missing_handlers = mapped_vals(sidecar_mapping) - cpp_handlers
    if missing_handlers:
        findings.append(f"TOOL_TO_ENGINE targets missing from C++ dispatcher: {sorted(missing_handlers)}")
    missing_sidecar = set(BRIDGE_TOOL_NAMES) - sidecar_names
    if missing_sidecar:
        findings.append(f"middle-layer protocol tools missing from sidecar: {sorted(missing_sidecar)}")
    unmapped = {name for name in BRIDGE_TOOL_NAMES if not sidecar_mapping.get(name)}
    if unmapped:
        findings.append(f"middle-layer protocol tools missing TOOL_TO_ENGINE mapping: {sorted(unmapped)}")
    missing_cpp = {sidecar_mapping[name] for name in BRIDGE_TOOL_NAMES if sidecar_mapping.get(name)} - cpp_handlers
    if missing_cpp:
        findings.append(f"middle-layer protocol tools missing from C++ dispatcher: {sorted(missing_cpp)}")
    overlap = READ_ONLY_TOOLS & sidecar_live_only
    if overlap:
        findings.append(f"read-only tools marked live-only in sidecar: {sorted(overlap)}")
    not_live = (LIVE_TOOLS | CHANGE_JOURNAL_TOOLS) - sidecar_live_only
    if not_live:
        findings.append(f"live/journal tools missing from sidecar LIVE_ONLY_TOOLS: {sorted(not_live)}")
    missing_readonly = READ_ONLY_TOOLS - sidecar_names
    if missing_readonly:
        findings.append(f"read-only tools missing from sidecar: {sorted(missing_readonly)}")
    if sidecar_mapping.get("status") != "ping":
        findings.append(f"status must map to ping, got {sidecar_mapping.get('status')!r}")
    for tool, required in (required_args or {}).items():
        schema = (sidecar_tools.get(tool) or {}).get("inputSchema") or {}
        present = set(schema.get("required") or [])
        missing = required - present
        if missing:
            findings.append(f"{tool} inputSchema missing required args: {sorted(missing)}")
    return findings


def mapped_vals(mapping: dict[str, str]) -> set[str]:
    return {value for value in mapping.values() if value}


class ToolContractTests(unittest.TestCase):
    REQUIRED_ARGS = {
        "editor_open_map": {"map"},
        "game_object": {"actor"},
        "game_exec": {"cmd"},
        "game_input": {"action"},
    }

    @classmethod
    def setUpClass(cls):
        cls.sidecar = _load_sidecar()
        cls.sidecar_tools = {
            item["name"]: item for item in cls.sidecar.tool_definitions(enable_python=True)
        }
        cls.cpp_handlers = _cpp_handler_names()

    def _findings(self, **overrides):
        inputs = {
            "cpp_handlers": set(self.cpp_handlers),
            "sidecar_tools": dict(self.sidecar_tools),
            "sidecar_mapping": dict(self.sidecar.TOOL_TO_ENGINE),
            "sidecar_live_only": frozenset(self.sidecar.LIVE_ONLY_TOOLS),
            "required_args": self.REQUIRED_ARGS,
        }
        inputs.update(overrides)
        return contract_findings(**inputs)

    def test_current_layers_have_no_contract_drift(self):
        self.assertEqual(self._findings(), [])

    def test_batch_subcalls_and_dryrun_are_wired_into_change_journal(self):
        registry = (
            REPO / "Source" / "AgentBridgeRuntime" / "Private" / "Bridge" / "AgentToolRegistry.cpp"
        ).read_text(encoding="utf-8")
        editor_tools = (
            REPO / "Source" / "AgentBridgeEditor" / "Private" / "Bridge" / "AgentEditorTools.cpp"
        ).read_text(encoding="utf-8")
        journal = (
            REPO / "Source" / "AgentBridgeEditor" / "Private" / "Editor" / "AgentChangeJournal.cpp"
        ).read_text(encoding="utf-8")
        # Runtime owns the registry: ToolBatch dispatches sub-tools directly, so it must notify
        # the success observer for each successful sub-call (top-level Invoke sees only the batch
        # wrapper). The editor module plugs the change journal in through that observer.
        self.assertIn("NotifySuccess(SubTool, SubArgs)", registry)
        self.assertIn("NotifySuccess(Tool, Args)", registry)
        self.assertIn("AgentTools::AddSuccessObserver(", editor_tools)
        self.assertIn("AgentChangeJournal::RecordMutationForTool(Tool, Args)", editor_tools)
        self.assertIn('TryGetBoolField(TEXT("dryRun")', journal)
        self.assertIn("unattributedMutations", journal)
        self.assertIn("mutatedTools", journal)

    def test_deliberate_drift_counterexamples_fail_with_details(self):
        # 1. C++ handler removed while sidecar still advertises the mapping.
        findings = self._findings(cpp_handlers=self.cpp_handlers - {"set_object_property"})
        self.assertTrue(any("set_object_property" in item for item in findings), findings)

        # 2. Sidecar tool added without an engine mapping.
        tools = dict(self.sidecar_tools)
        tools["future_tool"] = {
            "name": "future_tool",
            "inputSchema": {"type": "object", "properties": {}},
        }
        findings = self._findings(sidecar_tools=tools)
        self.assertTrue(any("future_tool" in item for item in findings), findings)

        # 3. Middle-layer live tool renamed without updating sidecar classification.
        findings = self._findings(sidecar_live_only=self.sidecar.LIVE_ONLY_TOOLS - {"pie_start"})
        self.assertTrue(any("pie_start" in item for item in findings), findings)

        # 4. Required argument silently dropped from a tool schema.
        tools = dict(self.sidecar_tools)
        tools["editor_open_map"] = {
            **tools["editor_open_map"],
            "inputSchema": {"type": "object", "properties": {"map": {"type": "string"}}},
        }
        findings = self._findings(sidecar_tools=tools)
        self.assertTrue(any("editor_open_map" in item and "map" in item for item in findings), findings)

        # 5. Read-only declaration drifts into live-only.
        findings = self._findings(sidecar_live_only=self.sidecar.LIVE_ONLY_TOOLS | {"status"})
        self.assertTrue(any("status" in item for item in findings), findings)


if __name__ == "__main__":
    unittest.main()
