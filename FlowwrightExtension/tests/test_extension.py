from __future__ import annotations

import datetime
import json
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from flowwright.hosting import HostRecord
from flowwright_unreal.actions import editor
from flowwright_unreal.bridge import BridgeToolError, unwrap_bridge_result
from flowwright_unreal.host import UnrealHostDriver

from agent_bridge_flowwright.bridge import (
    AgentBridgeAdapter,
    agent_bridge_dirty_guard,
    call_live_tool,
    live_client_for_session,
)
from agent_bridge_flowwright.host import AgentBridgeHostDriver
from agent_bridge_flowwright.provider import AgentBridgeProvider

ROOT = Path(__file__).resolve().parents[1]


class DependencyTests(unittest.TestCase):
    def test_extension_requires_flowwright_041_and_middle_layer_011(self):
        import re

        import flowwright
        import flowwright_unreal
        from flowwright.api import API_VERSION, check_api_compatibility

        requirements = (ROOT / "requirements.txt").read_text(encoding="utf-8")
        floors = dict(re.findall(r"^(flowwright(?:-unreal)?)>=([0-9.]+),<1$", requirements, re.M))
        self.assertEqual(floors.get("flowwright"), "0.4.1")
        self.assertEqual(floors.get("flowwright-unreal"), "0.1.1")

        def parts(value):
            return tuple(int(part) for part in value.split("."))

        self.assertGreaterEqual(parts(flowwright.__version__), parts("0.4.1"))
        self.assertGreaterEqual(parts(flowwright_unreal.__version__), parts("0.1.1"))
        self.assertEqual(API_VERSION, "5")
        self.assertIsNone(check_api_compatibility("5", "5"))

        manifest = json.loads(
            (ROOT / "agent_bridge.extension.json").read_text(encoding="utf-8")
        )
        descriptor = json.loads(
            (ROOT / "agent_bridge.provider.json").read_text(encoding="utf-8")
        )
        for doc in (manifest, descriptor):
            self.assertEqual(doc["api_version"], "5")
            self.assertEqual(doc["min_api_version"], "5")
            self.assertIsNone(
                check_api_compatibility(doc["api_version"], doc["min_api_version"])
            )


class ManifestTests(unittest.TestCase):
    def test_manifest_matches_registry_and_uses_unreal_provider(self):
        from flowwright.workspace import load_action_manifest
        from agent_bridge_flowwright.actions import create_registry

        manifest_path = ROOT / "unreal.actions.json"
        catalog = load_action_manifest(manifest_path)
        snapshot = create_registry().snapshot()
        self.assertEqual(
            [row["name"] for row in snapshot["actions"]],
            [row["name"] for row in catalog.actions.values()],
        )
        for row in snapshot["actions"]:
            self.assertIn("unreal", row["providers"], row["name"])
            self.assertIn("ue.", row["name"])

    def test_plugin_sidecar_and_extension_versions_align(self):
        import re as _re

        import agent_bridge_flowwright

        repo = ROOT.parent
        uplugin = json.loads((repo / "AgentBridge.uplugin").read_text(encoding="utf-8"))
        self.assertEqual(uplugin["VersionName"], agent_bridge_flowwright.__version__)
        sidecar = (repo / "Tools" / "agent_bridge.py").read_text(encoding="utf-8")
        match = _re.search(r'^SERVER_VERSION\s*=\s*"([^"]+)"', sidecar, flags=_re.MULTILINE)
        self.assertIsNotNone(match)
        self.assertEqual(match.group(1), agent_bridge_flowwright.__version__)

    def test_extension_manifest_points_at_provider_and_actions(self):
        manifest = json.loads((ROOT / "agent_bridge.extension.json").read_text(encoding="utf-8"))
        self.assertEqual(manifest["schema"], "flowwright.extension/v1")
        self.assertEqual(manifest["id"], "agent_bridge")
        self.assertEqual(manifest["providers"][0]["id"], "unreal")
        self.assertTrue((ROOT / manifest["providers"][0]["descriptor"]).is_file())
        self.assertTrue((ROOT / manifest["actions"][0]["manifest"]).is_file())


class BridgeTests(unittest.TestCase):
    def test_adapter_uses_agentbridge_sidecar_and_protocol(self):
        adapter = AgentBridgeAdapter()
        self.assertEqual(adapter.name, "agent_bridge")
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            sidecar = adapter.sidecar_path(root)
            self.assertEqual(
                sidecar,
                root / "Plugins" / "AgentBridge" / "Tools" / "agent_bridge.py",
            )
            with self.assertRaises(FileNotFoundError):
                adapter.validate_project(root)

    def test_adapter_is_registered_in_middle_layer_registry(self):
        from flowwright_unreal.bridge import available_adapters, get_adapter

        self.assertIn("agent_bridge", available_adapters())
        self.assertIsInstance(get_adapter("agent_bridge"), AgentBridgeAdapter)

    def test_unwrap_and_session_client_resolution(self):
        self.assertEqual(unwrap_bridge_result("ping", {"ok": True, "data": {"x": 1}}), {"x": 1})
        with self.assertRaises(BridgeToolError):
            unwrap_bridge_result("ping", {"ok": False, "error": "boom"})
        self.assertIsNotNone(
            live_client_for_session({"endpoint": "http://127.0.0.1:8731"})
        )

    def test_dirty_guard_handoff_discard_and_fallback(self):
        record = HostRecord(
            id="owned",
            key="ue-editor:test",
            provider="unreal-ue-editor",
            fingerprint="fp",
            state="ready",
            pid=123,
            data={"endpoint": "http://127.0.0.1:8731", "port": 8731},
            created_at=0.0,
            last_used_at=0.0,
            idle_ttl_s=600.0,
        )
        calls: list[str] = []

        def no_dirty(**kwargs):
            calls.append(kwargs["tool"])
            if kwargs["tool"] == "change_journal_report":
                return {"ok": True, "data": {"preExistingDirty": [], "testDirty": []}}
            raise AssertionError(kwargs["tool"])

        self.assertIsNone(agent_bridge_dirty_guard(record, call=no_dirty))
        self.assertEqual(calls, ["change_journal_report"])

        def user_dirty(**kwargs):
            return {
                "ok": True,
                "data": {"preExistingDirty": ["/Game/User/DT"], "testDirty": ["/Game/Test/DT"]},
            }

        result = agent_bridge_dirty_guard(record, call=user_dirty)
        self.assertEqual(result[1], True)
        self.assertIn("user unsaved edits preserved", result[0])

        tools: list[str] = []

        def test_only(**kwargs):
            tools.append(kwargs["tool"])
            if kwargs["tool"] == "change_journal_report":
                return {
                    "ok": True,
                    "data": {"preExistingDirty": [], "testDirty": ["/Game/Test/DT"]},
                }
            if kwargs["tool"] == "change_journal_discard_test_changes":
                return {"ok": True, "data": {}}
            raise AssertionError(kwargs["tool"])

        self.assertIsNone(agent_bridge_dirty_guard(record, call=test_only))
        self.assertEqual(tools, ["change_journal_report", "change_journal_discard_test_changes"])

        def legacy_state(**kwargs):
            if kwargs["tool"] in {"change_journal_report"}:
                return {"ok": False, "error": "no scope"}
            if kwargs["tool"] == "editor_state":
                return {"ok": True, "data": {"dirtyPackageCount": 1, "dirtyPackages": ["/Game/X"]}}
            raise AssertionError(kwargs["tool"])

        legacy = agent_bridge_dirty_guard(record, call=legacy_state)
        self.assertEqual(legacy[1], True)
        self.assertIn("journal is unavailable", legacy[0])

    def test_dirty_guard_journal_policy_strict_warn_off(self):
        record = HostRecord(
            id="owned",
            key="ue-editor:test",
            provider="unreal-ue-editor",
            fingerprint="fp",
            state="ready",
            pid=123,
            data={"endpoint": "http://127.0.0.1:8731", "port": 8731},
            created_at=0.0,
            last_used_at=0.0,
            idle_ttl_s=600.0,
        )
        polluted_report = {
            "ok": True,
            "data": {
                "preExistingDirty": [],
                "testDirty": ["/Game/Test/DT"],
                "dirtyPackages": [{"package": "/Game/Test/DT", "attribution": "test"}],
                "mutatedTools": ["run_python"],
                "unattributedMutations": ["run_python"],
                "hasUnattributedMutations": True,
            },
        }

        def make_call(calls):
            def call(**kwargs):
                calls.append(kwargs["tool"])
                if kwargs["tool"] == "change_journal_report":
                    return polluted_report
                if kwargs["tool"] == "change_journal_discard_test_changes":
                    return {"ok": True, "data": {"discarded": ["/Game/Test/DT"]}}
                raise AssertionError(kwargs["tool"])

            return call

        strict_calls: list[str] = []
        strict = agent_bridge_dirty_guard(record, call=make_call(strict_calls), journal_policy="strict")
        self.assertEqual(strict[1], True)
        self.assertIn("unattributed", strict[0])
        self.assertEqual(strict_calls, ["change_journal_report"])

        warn_calls: list[str] = []
        warn = agent_bridge_dirty_guard(record, call=make_call(warn_calls), journal_policy="warn")
        self.assertEqual(warn[1], False)
        self.assertIn("journal policy=warn", warn[0])
        self.assertEqual(warn_calls, ["change_journal_report"])

        off_calls: list[str] = []
        off = agent_bridge_dirty_guard(record, call=make_call(off_calls), journal_policy="off")
        self.assertIsNone(off)
        self.assertEqual(
            off_calls, ["change_journal_report", "change_journal_discard_test_changes"]
        )

        # Confirmed user dirty is always a permanent handoff, regardless of policy.
        for policy in ("strict", "warn", "off"):
            def user_call(**kwargs):
                return {
                    "ok": True,
                    "data": {
                        "preExistingDirty": ["/Game/User/DT"],
                        "testDirty": [],
                        "unattributedMutations": ["run_python"],
                    },
                }

            result = agent_bridge_dirty_guard(
                record, call=user_call, journal_policy=policy
            )
            self.assertEqual(result[1], True, policy)
            self.assertIn("user unsaved edits preserved", result[0])

    def test_dirty_guard_missing_journal_policy(self):
        record = HostRecord(
            id="owned",
            key="ue-editor:test",
            provider="unreal-ue-editor",
            fingerprint="fp",
            state="ready",
            pid=123,
            data={"endpoint": "http://127.0.0.1:8731", "port": 8731},
            created_at=0.0,
            last_used_at=0.0,
            idle_ttl_s=600.0,
        )

        def legacy_call(calls):
            def call(**kwargs):
                calls.append(kwargs["tool"])
                if kwargs["tool"] == "change_journal_report":
                    return {"ok": False, "error": "no scope"}
                if kwargs["tool"] == "editor_state":
                    return {
                        "ok": True,
                        "data": {"dirtyPackageCount": 1, "dirtyPackages": ["/Game/User"]},
                    }
                raise AssertionError(kwargs["tool"])

            return call

        strict_calls: list[str] = []
        strict = agent_bridge_dirty_guard(
            record, call=legacy_call(strict_calls), journal_policy="strict"
        )
        self.assertEqual(strict[1], True)
        self.assertIn("change journal is unavailable", strict[0])
        self.assertEqual(strict_calls, ["change_journal_report", "editor_state"])

        warn_calls: list[str] = []
        warn = agent_bridge_dirty_guard(
            record, call=legacy_call(warn_calls), journal_policy="warn"
        )
        self.assertEqual(warn[1], False)
        self.assertIn("journal policy=warn", warn[0])

        off_calls: list[str] = []
        off = agent_bridge_dirty_guard(
            record, call=legacy_call(off_calls), journal_policy="off"
        )
        self.assertIsNone(off)
        self.assertEqual(off_calls, ["change_journal_report"])

    def test_dirty_guard_rejects_invalid_journal_policy(self):
        with self.assertRaises(ValueError):
            AgentBridgeAdapter(journal_policy="loose")
        with self.assertRaises(ValueError):
            agent_bridge_dirty_guard(object(), endpoint="", journal_policy="loose")
        self.assertEqual(AgentBridgeAdapter().journal_policy, "strict")
        self.assertEqual(AgentBridgeAdapter(journal_policy=" WARN ").journal_policy, "warn")

    def test_http_client_sends_bridge_envelope(self):
        class FakeResponse:
            def __enter__(self):
                return self

            def __exit__(self, *args):
                return False

            def read(self):
                return json.dumps({"ok": True, "data": {"pong": 1}, "error": "", "logs": []}).encode()

        with patch("urllib.request.urlopen", return_value=FakeResponse()) as opened:
            result = call_live_tool(endpoint="http://127.0.0.1:8731", tool="ping", arguments={"a": 1})
        self.assertTrue(result["ok"])
        self.assertEqual(result["data"], {"pong": 1})
        request = opened.call_args.args[0]
        self.assertEqual(request.full_url, "http://127.0.0.1:8731/agent/invoke")


class HostDiscoveryTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.project = self.root / "Project"
        self.project.mkdir()
        (self.project / "MyGame.uproject").write_text("{}", encoding="utf-8")
        self.instances = self.project / "Saved" / "AgentBridge"
        self.instances.mkdir(parents=True)
        self.engine = self.root / "Engine"
        binaries = self.engine / "Engine" / "Binaries" / "Win64"
        binaries.mkdir(parents=True)
        (binaries / "UnrealEditor.exe").write_bytes(b"fake-editor")
        self.now = datetime.datetime(2026, 12, 25, tzinfo=datetime.timezone.utc)
        self.alive: set[int] = set()
        self.healthy: set[int] = set()
        self.driver = AgentBridgeHostDriver(
            self.project,
            engine_root=self.engine,
            log_dir=self.root / "logs",
            pid_probe=lambda pid: pid in self.alive,
            health_probe=lambda port, _path, _timeout: port in self.healthy,
            utcnow=lambda: self.now,
            enable_dirty_guard=False,
        )
        self.assertIsInstance(self.driver, UnrealHostDriver)

    def write_instance(self, pid: int, port: int, slot: str = "") -> None:
        document = {
            "pid": pid,
            "port": port,
            "projectPath": str(self.project / "MyGame.uproject").replace("\\", "/"),
            "heartbeatUtc": self.now.isoformat().replace("+00:00", "Z"),
        }
        if slot:
            document["slot"] = slot
        (self.instances / f"instance-{pid}.json").write_text(json.dumps(document), encoding="utf-8")
        self.alive.add(pid)
        self.healthy.add(port)

    def test_base_key_does_not_adopt_a_lone_slot_editor(self):
        self.write_instance(802, 8732, slot="slot-1")
        self.assertIsNone(self.driver.discover(self.driver.default_key(), {"mode": "editor"}))
        slot1 = self.driver.discover(
            self.driver.default_key(1), {"mode": "editor", "slot": "slot-1"}
        )
        self.assertIsNotNone(slot1)
        self.assertTrue(slot1.adoptable)
        self.assertEqual(slot1.pid, 802)

    def test_base_key_adopts_legacy_or_slot_zero_and_rejects_two_slots(self):
        self.write_instance(811, 8731)
        adopted = self.driver.discover(self.driver.default_key(), {"mode": "editor"})
        self.assertTrue(adopted.adoptable)
        self.assertEqual(adopted.pid, 811)
        self.write_instance(812, 8732, slot="slot-0")
        conflict = self.driver.discover(self.driver.default_key(), {"mode": "editor"})
        self.assertFalse(conflict.adoptable)
        self.assertIn("multiple AgentBridge editor instances", conflict.reason)

    def test_agentbridge_slot_flag_is_used_in_launch_plan(self):
        plan = self.driver.plan_start(
            self.driver.default_key(1), {"mode": "editor", "slot": "slot-1"}
        )
        self.assertIn("-AgentBridgeSlot=slot-1", plan.command)


class ProviderTests(unittest.TestCase):
    def test_setup_and_open_validate_agentbridge_sidecar(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp) / "Project"
            root.mkdir()
            (root / "MyGame.uproject").write_text("{}", encoding="utf-8")
            provider = AgentBridgeProvider()
            run = {"provider": "unreal", "target": {"project_root": str(root), "backend": "auto"}}
            provider.setup(run)
            with self.assertRaises(Exception) as caught:
                provider.open(run)
            self.assertIn("AgentBridge sidecar not found", str(caught.exception))
            sidecar = root / "Plugins" / "AgentBridge" / "Tools" / "agent_bridge.py"
            sidecar.parent.mkdir(parents=True)
            sidecar.write_text("# fake\n", encoding="utf-8")
            session = provider.open(run)
            self.assertEqual(session["kind"], "unreal")
            self.assertEqual(session["bridge"], "agent_bridge")
            self.assertEqual(session["sidecar"], str(sidecar))
            self.assertIsInstance(session["bridge_adapter"], AgentBridgeAdapter)

    def test_provider_passes_journal_policy_to_adapter(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp) / "Project"
            root.mkdir()
            (root / "MyGame.uproject").write_text("{}", encoding="utf-8")
            sidecar = root / "Plugins" / "AgentBridge" / "Tools" / "agent_bridge.py"
            sidecar.parent.mkdir(parents=True)
            sidecar.write_text("# fake\n", encoding="utf-8")

            provider = AgentBridgeProvider()
            run = {
                "provider": "unreal",
                "target": {
                    "project_root": str(root),
                    "backend": "auto",
                    "journal_policy": "warn",
                },
            }
            provider.setup(run)
            session = provider.open(run)
            self.assertEqual(session["bridge_adapter"].journal_policy, "warn")

            provider2 = AgentBridgeProvider()
            run2 = {"provider": "unreal", "target": {"project_root": str(root)}}
            provider2.setup(run2)
            self.assertEqual(provider2.open(run2)["bridge_adapter"].journal_policy, "strict")

            provider3 = AgentBridgeProvider()
            run3 = {
                "provider": "unreal",
                "target": {"project_root": str(root), "journal_policy": "loose"},
            }
            provider3.setup(run3)
            with self.assertRaises(Exception) as caught:
                provider3.open(run3)
            self.assertIn("journal_policy", str(caught.exception))

    def test_readonly_action_uses_session_adapter(self):
        from flowwright.actions import ActionContext
        from flowwright.trace import TraceWriter

        class FakeAdapter:
            def call_readonly(self, *, project_root, tool, arguments=None, timeout_s=60):
                return {
                    "ok": True,
                    "is_error": False,
                    "backend": "offline",
                    "project": str(project_root),
                    "summary": {"tool": tool},
                    "text": "{}",
                    "server_name": "fake",
                    "server_version": "0",
                    "protocol_version": "x",
                }

        context = ActionContext(
            session={
                "kind": "unreal",
                "project_root": ".",
                "bridge": "agent_bridge",
                "bridge_adapter": FakeAdapter(),
            },
            flow_id="agent_bridge.test",
            pointer="/steps/0",
            trace=TraceWriter(),
        )
        result = editor.status(context, {})
        self.assertTrue(result["ok"])


if __name__ == "__main__":
    unittest.main()


class AgentBridgeProviderConformance(unittest.TestCase):
    provider_factory = staticmethod(AgentBridgeProvider)
    provider_descriptor_path = ROOT / "agent_bridge.provider.json"
    sample_target = {"backend": "auto"}

    def test_provider_contract_matches_descriptor(self):
        from flowwright.errors import ConfigurationError
        from flowwright.api import check_api_compatibility
        from flowwright.descriptor import ProviderDescriptor
        from flowwright.sdk import check_provider_contract

        descriptor = ProviderDescriptor.load(self.provider_descriptor_path)
        failures = check_provider_contract(
            self.provider_factory(), descriptor, sample_target=self.sample_target
        )
        self.assertEqual(failures, [])
        self.assertIsNone(
            check_api_compatibility(descriptor.api_version, descriptor.min_api_version)
        )
        with self.assertRaises(ConfigurationError):
            ProviderDescriptor.load(
                self.provider_descriptor_path, expected_id="not-" + descriptor.id
            )
