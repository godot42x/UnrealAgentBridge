"""Sidecar slot selection and multi-instance routing tests."""

from __future__ import annotations

import datetime
import importlib.util
import json
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace

ROOT = Path(__file__).resolve().parents[1]
SIDECAR = ROOT.parent / "Tools" / "agent_bridge.py"


def _load_sidecar():
    spec = importlib.util.spec_from_file_location("agent_bridge_sidecar_slot", SIDECAR)
    assert spec is not None and spec.loader is not None
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class SidecarSlotRoutingTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.sidecar = _load_sidecar()

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.project = Path(self.temp.name) / "Project"
        self.project.mkdir()
        self.uproject = self.project / "MyGame.uproject"
        self.uproject.write_text("{}", encoding="utf-8")
        self.instances = self.project / "Saved" / "AgentBridge"
        self.instances.mkdir(parents=True)

    def write_instance(self, pid: int, port: int, slot: str = "") -> None:
        heartbeat = datetime.datetime.now(datetime.timezone.utc).strftime(
            "%Y-%m-%dT%H:%M:%SZ"
        )
        document = {
            "pid": pid,
            "port": port,
            "project": "MyGame",
            "projectPath": str(self.uproject).replace("\\", "/"),
            "heartbeatUtc": heartbeat,
        }
        if slot:
            document["slot"] = slot
        (self.instances / f"instance-{pid}.json").write_text(
            json.dumps(document), encoding="utf-8"
        )

    def backend(self, slot: str = ""):
        config = SimpleNamespace(project=str(self.uproject), slot=slot, port=8731)
        return self.sidecar.LiveBackend(config)

    def test_multiple_slots_conflict_without_slot_but_route_with_explicit_slot(self):
        self.write_instance(100, 8731, slot="slot-0")
        self.write_instance(200, 8732, slot="slot-1")

        auto = self.backend("")
        self.assertFalse(auto.resolve())
        self.assertEqual(len(auto.conflict), 2)
        self.assertEqual(auto.available_slots(), ["slot-0", "slot-1"])
        message = self.sidecar._format_instance_conflict(auto)
        self.assertIn("slot-1", message)
        self.assertIn("--slot", message)
        self.assertIn("AGENT_BRIDGE_SLOT", message)

        routed = self.backend("slot-1")
        self.assertTrue(routed.resolve())
        self.assertEqual(routed.base, "http://127.0.0.1:8732")
        self.assertEqual(routed.selected["pid"], 200)
        self.assertEqual(len(routed.instances), 2)

        routed0 = self.backend("slot-0")
        self.assertTrue(routed0.resolve())
        self.assertEqual(routed0.selected["pid"], 100)

    def test_explicit_missing_slot_reports_available_slots(self):
        self.write_instance(100, 8731, slot="slot-0")
        backend = self.backend("slot-2")
        self.assertFalse(backend.resolve())
        self.assertEqual(backend.missing_slot, "slot-2")
        message = self.sidecar._format_slot_missing(backend)
        self.assertIn("slot-2", message)
        self.assertIn("slot-0", message)
        self.assertIn("--slot", message)

    def test_legacy_instance_without_slot_matches_slot_zero_only(self):
        self.write_instance(150, 8731)
        legacy = self.backend("slot-0")
        self.assertTrue(legacy.resolve())
        self.assertEqual(legacy.selected["pid"], 150)
        missing = self.backend("slot-1")
        self.assertFalse(missing.resolve())
        self.assertEqual(missing.missing_slot, "slot-1")

    def test_cli_slot_argument_forms_are_parsed(self):
        parse = self.sidecar._parse_slot_arg
        self.assertEqual(parse(["--slot", "slot-1"]), "slot-1")
        self.assertEqual(parse(["--slot=slot-2"]), "slot-2")
        self.assertEqual(parse(["--version"]), "")

    def test_print_config_includes_slot_when_configured(self):
        config = SimpleNamespace(
            project=str(self.uproject),
            slot="slot-1",
            enable_python=False,
        )
        snippet = json.loads(self.sidecar.print_config(config))
        env = snippet["mcpServers"]["agent-bridge"]["env"]
        self.assertEqual(env["AGENT_BRIDGE_SLOT"], "slot-1")


if __name__ == "__main__":
    unittest.main()
