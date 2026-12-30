from __future__ import annotations

import datetime
import json
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from agent_bridge_flowwright.actions import editor, pie
from agent_bridge_flowwright.bridge import (
    AgentBridgeAdapter,
    BridgeToolError,
    available_adapters,
    get_adapter,
    live_client_for_session,
    register_adapter,
    unwrap_bridge_result,
)
from agent_bridge_flowwright.host import AgentBridgeHostDriver
from agent_bridge_flowwright.provider import AgentBridgeProvider


class DependencyTests(unittest.TestCase):
    def test_requires_flowwright_042_and_core_satisfies_it(self):
        import re

        from flowwright.api import API_VERSION, check_api_compatibility

        requirements = (Path(__file__).resolve().parents[1] / "requirements.txt").read_text(
            encoding="utf-8"
        )
        match = re.search(r"flowwright>=([0-9.]+),<1", requirements)
        self.assertIsNotNone(match, "requirements.txt must pin the Flowwright core floor")
        self.assertEqual(match.group(1), "0.4.2")

        import flowwright

        self.assertEqual(flowwright.__version__, "0.4.2")
        core = tuple(int(part) for part in flowwright.__version__.split("."))
        self.assertGreaterEqual(core, (0, 4, 2))
        self.assertEqual(API_VERSION, "6")
        self.assertIsNone(check_api_compatibility("6", "6"))


class RegistryTests(unittest.TestCase):
    def test_registry_uses_unreal_provider_and_configurable_prefix(self):
        from agent_bridge_flowwright.actions.registry import create_registry

        snapshot = create_registry().snapshot()
        names = [row["name"] for row in snapshot["actions"]]
        self.assertIn("ue.pie.start", names)
        self.assertEqual(snapshot["registry_version"], "agent-bridge-ue")
        self.assertTrue(all(row["providers"] == ["unreal"] for row in snapshot["actions"]))

        rows = create_registry(
            {"provider_id": "ghosttown", "prefix": "ghosttown"}
        ).snapshot()["actions"]
        self.assertIn("ghosttown.pie.start", {row["name"] for row in rows})
        self.assertTrue(all(row["providers"] == ["ghosttown"] for row in rows))

    def test_registry_factory_supports_project_overrides_exclude_and_version(self):
        from agent_bridge_flowwright.actions.registry import create_registry

        snapshot = create_registry(
            {
                "provider_id": "myproject",
                "prefix": "myproject",
                "registry_version": "myproject-actions-7",
                "exclude": {"editor.status", "editor.state", "editor.live_state"},
                "overrides": {
                    "pie.move_to": {
                        "effects": ("external",),
                        "description": {"zh-CN": "自定义", "en": "custom"},
                    },
                    "pie.exec": {"metadata": {"forbidden": True}},
                },
            }
        ).snapshot()
        self.assertEqual(snapshot["registry_version"], "myproject-actions-7")
        by_name = {row["name"]: row for row in snapshot["actions"]}
        self.assertNotIn("myproject.editor.status", by_name)
        self.assertNotIn("myproject.editor.state", by_name)
        self.assertNotIn("myproject.editor.live_state", by_name)
        self.assertEqual(by_name["myproject.pie.move_to"]["effects"], ["external"])
        self.assertEqual(by_name["myproject.pie.move_to"]["description"]["en"], "custom")
        self.assertEqual(by_name["myproject.pie.exec"]["metadata"], {"forbidden": True})
        self.assertTrue(all(row["providers"] == ["myproject"] for row in snapshot["actions"]))


class BridgeContractTests(unittest.TestCase):
    def test_protocol_v1_constants_are_exposed(self):
        from agent_bridge_flowwright import __version__
        from agent_bridge_flowwright.bridge import (
            BRIDGE_PROTOCOL_VERSION,
            BRIDGE_TOOL_NAMES,
            CHANGE_JOURNAL_TOOLS,
            LIVE_TOOLS,
            READ_ONLY_TOOLS,
        )

        self.assertEqual(BRIDGE_PROTOCOL_VERSION, "1")
        self.assertTrue(__version__)
        self.assertEqual(READ_ONLY_TOOLS, frozenset({"status", "editor_state"}))
        self.assertIn("pie_start", LIVE_TOOLS)
        self.assertIn("change_journal_begin", CHANGE_JOURNAL_TOOLS)
        self.assertTrue(LIVE_TOOLS <= BRIDGE_TOOL_NAMES)
        self.assertTrue(CHANGE_JOURNAL_TOOLS <= BRIDGE_TOOL_NAMES)

    def test_adapter_registry_accepts_registration(self):
        from agent_bridge_flowwright.bridge import (
            AgentBridgeAdapter,
            BridgeError,
            UnrealBridgeAdapter,
        )

        self.assertNotIn("missing", available_adapters())
        with self.assertRaises(ValueError):
            get_adapter("missing")

        class FakeAdapter:
            name = "fake"

            def validate_project(self, project_root):
                return None

            def create_host_driver(self, project_root, **kwargs):
                return None

            def client_for_endpoint(self, endpoint):
                return None

            def call_readonly(self, *, project_root, tool, arguments=None, timeout_s=60):
                return {"ok": True, "data": {"tool": tool}}

            def dirty_guard(self, record):
                return None

        register_adapter("fake", FakeAdapter)
        self.assertIn("fake", available_adapters())
        adapter = get_adapter("fake")
        self.assertIsInstance(adapter, FakeAdapter)
        self.assertIsInstance(adapter, UnrealBridgeAdapter)
        self.assertIsInstance(BridgeError("x"), RuntimeError)

    def test_unwrap_and_session_client_resolution(self):
        self.assertEqual(unwrap_bridge_result("ping", {"ok": True, "data": {"x": 1}}), {"x": 1})
        with self.assertRaises(BridgeToolError):
            unwrap_bridge_result("ping", {"ok": False, "error": "boom"})
        injected = SimpleNamespace(call=lambda *a, **k: {})
        self.assertIs(live_client_for_session({"live_client": injected}), injected)
        self.assertIs(live_client_for_session({"bridge_client": injected}), injected)
        self.assertIsNone(live_client_for_session({}))


class HostDiscoveryTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.project = self.root / "Project"
        self.project.mkdir()
        (self.project / "MyGame.uproject").write_text("{}", encoding="utf-8")
        self.instances = self.project / "Saved" / "TestBridge"
        self.instances.mkdir(parents=True)
        self.engine = self.root / "Engine"
        binaries = self.engine / "Engine" / "Binaries" / "Win64"
        binaries.mkdir(parents=True)
        (binaries / "UnrealEditor.exe").write_bytes(b"fake-editor")
        self.now = datetime.datetime(2026, 12, 25, tzinfo=datetime.timezone.utc)
        self.alive: set[int] = set()
        self.healthy: set[int] = set()

        class ProfileDriver(AgentBridgeHostDriver):
            display_name = "TestBridge"
            instance_subdir = ("Saved", "TestBridge")
            slot_arg_template = "-TestSlot={slot}"

        self.driver = ProfileDriver(
            self.project,
            engine_root=self.engine,
            log_dir=self.root / "logs",
            pid_probe=lambda pid: pid in self.alive,
            health_probe=lambda port, _path, _timeout: port in self.healthy,
            utcnow=lambda: self.now,
            enable_dirty_guard=False,
        )

    def write_instance(self, pid: int, port: int, slot: str = "") -> None:
        document = {
            "pid": pid,
            "port": port,
            "projectPath": str(self.project / "MyGame.uproject").replace("\\", "/"),
            "heartbeatUtc": self.now.isoformat().replace("+00:00", "Z"),
        }
        if slot:
            document["slot"] = slot
        (self.instances / f"instance-{pid}.json").write_text(
            json.dumps(document), encoding="utf-8"
        )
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
        self.assertIn("multiple TestBridge editor instances", conflict.reason)

    def test_fingerprint_ignores_launch_map_and_reset_state(self):
        base = self.driver.fingerprint({"mode": "editor", "map": "L_A"})
        other_map = self.driver.fingerprint({"mode": "editor", "map": "L_B"})
        other_args = self.driver.fingerprint(
            {"mode": "editor", "map": "L_A", "extra_args": ["-NoP4"]}
        )
        self.assertEqual(base, other_map)
        self.assertNotEqual(base, other_args)

    def test_probe_does_not_treat_busy_live_editor_as_dead(self):
        from flowwright.hosting import HostRecord

        self.write_instance(901, 8731)
        record = HostRecord(
            id="owned",
            key=self.driver.default_key(),
            provider=self.driver.name,
            fingerprint="fp",
            state="ready",
            pid=901,
            data={"port": 8731, "endpoint": "http://127.0.0.1:8731"},
            created_at=0.0,
            last_used_at=0.0,
            idle_ttl_s=600.0,
        )
        self.assertTrue(self.driver.probe(record))
        # Health endpoint temporarily times out (game thread busy), pid + instance alive.
        self.healthy.discard(8731)
        self.assertTrue(self.driver.probe(record))
        # Process actually gone -> probe must fail so sweep can forget the record.
        self.alive.discard(901)
        self.assertFalse(self.driver.probe(record))

    def test_profile_slot_flag_is_used_in_launch_plan(self):
        plan = self.driver.plan_start(
            self.driver.default_key(1), {"mode": "editor", "slot": "slot-1"}
        )
        self.assertIn("-TestSlot=slot-1", plan.command)


class PoolDriverFactoryTests(unittest.TestCase):
    def test_pool_status_and_reaper_accept_injected_driver_factory(self):
        from agent_bridge_flowwright import pool

        with tempfile.TemporaryDirectory() as temp:
            project = Path(temp) / "Project"
            project.mkdir()
            (project / "MyGame.uproject").write_text("{}", encoding="utf-8")
            engine = Path(temp) / "Engine"
            binaries = engine / "Engine" / "Binaries" / "Win64"
            binaries.mkdir(parents=True)
            (binaries / "UnrealEditor.exe").write_bytes(b"fake")
            calls: list[Path] = []

            def factory(root: Path) -> AgentBridgeHostDriver:
                calls.append(root)
                return AgentBridgeHostDriver(project, engine_root=engine, enable_dirty_guard=False)

            status = pool.pool_status(project, driver_factory=factory)
            self.assertEqual(status["count"], 0)
            self.assertTrue(calls)
            loop = pool.run_reaper_loop(
                project,
                driver_factory=factory,
                interval_s=0.1,
                max_iterations=1,
                clear_marker=False,
            )
            self.assertEqual(loop["iterations"], 1)


class GenericActionTests(unittest.TestCase):
    def _context(self, responses: list[dict]) -> tuple[object, list[tuple[str, dict]]]:
        from flowwright.actions import ActionContext
        from flowwright.trace import TraceWriter

        calls: list[tuple[str, dict]] = []

        class FakeClient:
            def call(self, tool, arguments=None, *, timeout_s=120.0):
                calls.append((tool, dict(arguments or {})))
                return responses.pop(0)

        context = ActionContext(
            session={
                "kind": "unreal",
                "project_root": ".",
                "bridge": "fake",
                "live_client": FakeClient(),
            },
            flow_id="unreal.test",
            pointer="/steps/0",
            trace=TraceWriter(),
        )
        return context, calls

    def _envelope(self, data: dict) -> dict:
        return {"ok": True, "backend": "live", "data": data, "error": "", "logs": []}

    def test_pie_start_timeout_uses_json_formatting(self):
        from flowwright.errors import ActionTimeout

        context, _ = self._context(
            [
                self._envelope({"pieRunning": False}),
                self._envelope({"requested": True}),
                *[self._envelope({"pieRunning": True, "ready": False}) for _ in range(10)],
            ]
        )
        with self.assertRaises(ActionTimeout) as caught:
            pie.pie_start(context, {"wait_s": 0.1, "poll_ms": 50})
        self.assertIn("最后状态", str(caught.exception))

    def test_open_map_forwards_to_bridge(self):
        context, calls = self._context(
            [self._envelope({"map": "/Game/Maps/L_Test", "loaded": True})]
        )
        result = editor.editor_open_map(context, {"map": "/Game/Maps/L_Test"})
        self.assertTrue(result["loaded"])
        self.assertEqual(calls, [("editor_open_map", {"map": "/Game/Maps/L_Test"})])


class AssetPolicyTests(unittest.TestCase):
    class FakeAdapter:
        name = "fake"

        def __init__(self) -> None:
            self.calls: list[tuple[str, dict]] = []

        def validate_project(self, project_root):
            return None

        def create_host_driver(self, project_root, **kwargs):
            class Driver:
                def default_key(self, slot=0):
                    return f"key:{slot}"

                def fingerprint(self, spec=None, *, key=None):
                    return f"fp:{key}:{dict(spec or {}).get('slot', '')}"

            return Driver()

        def client_for_endpoint(self, endpoint):
            adapter = self

            class Client:
                def call(self, tool, arguments=None, *, timeout_s=120.0):
                    adapter.calls.append((tool, dict(arguments or {})))
                    if tool == "pie_state":
                        return {"ok": True, "data": {"pieRunning": False}, "error": "", "logs": []}
                    if tool == "editor_open_map":
                        return {"ok": True, "data": {"map": "x", "loaded": True}, "error": "", "logs": []}
                    return {"ok": False, "data": {}, "error": "no journal", "logs": []}

            return Client()

        def call_readonly(self, *, project_root, tool, arguments=None, timeout_s=60):
            return {"ok": True, "data": {}}

        def dirty_guard(self, record):
            return None

    class FakeLease:
        def __init__(self, kwargs):
            spec = dict(kwargs.get("spec") or {})
            self.kwargs = kwargs
            self.session = {
                "endpoint": "http://127.0.0.1:9000",
                "port": 9000,
                "pid": 123,
                "slot": spec.get("slot", ""),
            }
            self.ownership = "owned"
            self.owned = True
            self.external = False
            self.reused = False
            self.release_calls: list[bool] = []
            self.last_release_reason = ""

        def release(self, *, keep_alive=True):
            self.release_calls.append(keep_alive)
            return True

    class FakeManager:
        def __init__(self, testcase):
            self.testcase = testcase
            self.acquires = []
            self.leases = []

        def acquire(self, key, **kwargs):
            self.acquires.append({"key": key, **kwargs})
            lease = AssetPolicyTests.FakeLease(kwargs)
            self.leases.append(lease)
            return lease

    def _provider(self, root: Path):
        adapter = self.FakeAdapter()
        manager = self.FakeManager(self)

        class Provider(AgentBridgeProvider):
            def _create_host_manager(self, driver):
                return manager

            def _ensure_background_reaper(self, project_root, *, interval_s):
                return {"started": False, "alreadyRunning": False, "pid": 0, "interval_s": interval_s}

        provider = Provider(adapter=adapter)
        return provider, adapter, manager

    def _run(self, root: Path, **target):
        return {
            "provider": "unreal",
            "target": {"project_root": str(root), "backend": "live", **target},
        }

    def test_asset_policy_validation_rejects_unknown_and_rollback(self):
        from flowwright.errors import ConfigurationError

        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp) / "Project"
            root.mkdir()
            (root / "MyGame.uproject").write_text("{}", encoding="utf-8")
            provider, _, _ = self._provider(root)
            with self.assertRaises(ConfigurationError) as caught:
                provider.setup(self._run(root, asset_policy="bogus"))
            self.assertIn("asset_policy", str(caught.exception))
            provider, _, _ = self._provider(root)
            with self.assertRaises(ConfigurationError) as caught:
                provider.setup(self._run(root, asset_policy="rollback"))
            self.assertIn("尚未实现", str(caught.exception))
            self.assertIn("cold", str(caught.exception))
            provider, _, _ = self._provider(root)
            with self.assertRaises(ConfigurationError):
                provider.setup(self._run(root, asset_policy="cold", pool_capacity=2))

    def test_warm_policy_preserves_default_reuse_behaviour(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp) / "Project"
            root.mkdir()
            (root / "MyGame.uproject").write_text("{}", encoding="utf-8")
            provider, _, manager = self._provider(root)
            run = self._run(root)
            provider.setup(run)
            session = provider.open(run)
            self.assertEqual(session["asset_policy"], "warm")
            self.assertFalse(session["stop_on_close"])
            acquire = manager.acquires[0]
            self.assertEqual(acquire["key"], "key:0")
            self.assertTrue(acquire["reuse"])
            self.assertNotIn("slot", acquire["spec"])
            report = provider.session_report(session)
            self.assertEqual(report["asset_policy"], "warm")

    def test_cold_policy_launches_dedicated_editor_and_stops_on_close(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp) / "Project"
            root.mkdir()
            (root / "MyGame.uproject").write_text("{}", encoding="utf-8")
            provider, _, manager = self._provider(root)
            run = self._run(root, asset_policy="cold")
            provider.setup(run)
            session = provider.open(run)
            acquire = manager.acquires[0]
            self.assertIn(":cold:", acquire["key"])
            self.assertFalse(acquire["reuse"])
            self.assertTrue(acquire["spec"]["slot"].startswith("slot-cold-"))
            self.assertEqual(session["asset_policy"], "cold")
            self.assertTrue(session["stop_on_close"])
            self.assertFalse(session["background_reaper"])
            self.assertTrue(session["slot"].startswith("slot-cold-"))
            outcome = provider.close(session)
            self.assertTrue(outcome.clean)
            self.assertEqual(manager.leases[0].release_calls, [False])
            self.assertIn("cold", outcome.notes.lower())

    def test_read_only_policy_blocks_write_tools_before_bridge(self):
        from flowwright.actions import ActionContext
        from flowwright.errors import ActionError
        from flowwright.trace import TraceWriter
        from agent_bridge_flowwright.actions.common import _live_call
        from agent_bridge_flowwright.bridge import WRITE_TOOLS

        adapter = self.FakeAdapter()
        context = ActionContext(
            session={
                "kind": "unreal",
                "project_root": ".",
                "bridge": "fake",
                "asset_policy": "read_only",
                "live_client": adapter.client_for_endpoint("http://127.0.0.1:9000"),
            },
            flow_id="asset.policy",
            pointer="/steps/0",
            trace=TraceWriter(),
        )
        for tool in ("import_asset", "set_object_property", "run_python", "editor_exec", "run_batch"):
            self.assertIn(tool, WRITE_TOOLS)
            with self.subTest(tool=tool):
                with self.assertRaises(ActionError) as caught:
                    _live_call(context, tool, {})
                self.assertIn("asset_policy=read_only", str(caught.exception))
        self.assertEqual(adapter.calls, [])
        allowed = _live_call(context, "pie_state", {})
        self.assertTrue(allowed["ok"])
        self.assertEqual([tool for tool, _ in adapter.calls], ["pie_state"])


class LifecycleObservabilityTests(unittest.TestCase):
    class FakeAdapter:
        name = "fake"

        def __init__(self, responses=None):
            self.responses = responses or {}
            self.calls: list[tuple[str, dict]] = []

        def validate_project(self, project_root):
            return None

        def create_host_driver(self, project_root, **kwargs):
            class Driver:
                def default_key(self, slot=0):
                    return f"key:{slot}"

                def fingerprint(self, spec=None, *, key=None):
                    return "fp"

            return Driver()

        def client_for_endpoint(self, endpoint):
            adapter = self

            class Client:
                def call(self, tool, arguments=None, *, timeout_s=120.0):
                    adapter.calls.append((tool, dict(arguments or {})))
                    queued = adapter.responses.get(tool)
                    if queued:
                        value = queued.pop(0) if isinstance(queued, list) else queued
                        return value
                    if tool in ("change_journal_begin", "change_journal_end"):
                        return {"ok": True, "data": {}, "error": "", "logs": []}
                    if tool == "pie_state":
                        return {"ok": True, "data": {"pieRunning": False}, "error": "", "logs": []}
                    return {"ok": True, "data": {}, "error": "", "logs": []}

            return Client()

        def call_readonly(self, *, project_root, tool, arguments=None, timeout_s=60):
            return {"ok": True, "data": {}}

        def dirty_guard(self, record):
            return None

    class FakeLease:
        def __init__(self, kwargs, release_result=True):
            self.kwargs = kwargs
            self.release_result = release_result
            self.release_calls: list[bool] = []
            self.last_release_reason = ""
            self.session = {
                "endpoint": "http://127.0.0.1:9000",
                "port": 9000,
                "pid": 321,
                "slot": "",
            }
            self.ownership = "owned"
            self.owned = True
            self.external = False
            self.reused = False

        def release(self, *, keep_alive=True):
            self.release_calls.append(keep_alive)
            return self.release_result

    class FakeManager:
        def __init__(self, release_result=True):
            self.release_result = release_result
            self.lease = None

        def acquire(self, key, **kwargs):
            self.lease = LifecycleObservabilityTests.FakeLease(
                kwargs, release_result=self.release_result
            )
            return self.lease

    def _provider(self, root: Path, responses=None, *, release_result=True):
        adapter = self.FakeAdapter(responses)
        manager = self.FakeManager(release_result)

        class Provider(AgentBridgeProvider):
            def _create_host_manager(self, driver):
                return manager

            def _ensure_background_reaper(self, project_root, *, interval_s):
                return {"started": False, "alreadyRunning": False, "pid": 0, "interval_s": interval_s}

        provider = Provider(adapter=adapter)
        return provider, adapter, manager

    def _run(self, root: Path, **target):
        return {
            "provider": "unreal",
            "target": {"project_root": str(root), "backend": "live", **target},
        }

    def _project(self, temp: str) -> Path:
        root = Path(temp) / "Project"
        root.mkdir()
        (root / "MyGame.uproject").write_text("{}", encoding="utf-8")
        return root

    def test_prepare_records_pie_stop_result_and_actual_stopped_state(self):
        with tempfile.TemporaryDirectory() as temp:
            root = self._project(temp)
            responses = {
                "pie_state": [
                    {"ok": True, "data": {"pieRunning": True, "pieQueued": False}, "error": "", "logs": []},
                    {"ok": True, "data": {"pieRunning": False, "pieQueued": False}, "error": "", "logs": []},
                ],
                "pie_stop": [
                    {"ok": True, "data": {"wasRunning": True, "requested": True}, "error": "", "logs": []}
                ],
            }
            provider, adapter, _ = self._provider(root, responses)
            run = self._run(root, reset={"enabled": True, "stop_pie": True, "wait_s": 1})
            provider.setup(run)
            session = provider.open(run)
            provider.prepare(session, run)
            report = session["reset_report"]
            self.assertTrue(report["stopPie"])
            self.assertTrue(report["pieWasRunning"])
            self.assertTrue(report["pieStopped"])
            self.assertTrue(report["pieStopWasRunning"])
            self.assertTrue(report["pieStopRequested"])
            self.assertEqual(
                [tool for tool, _ in adapter.calls if tool in ("pie_state", "pie_stop")],
                ["pie_state", "pie_stop", "pie_state"],
            )

    def test_prepare_timeout_reports_pie_not_stopped(self):
        with tempfile.TemporaryDirectory() as temp:
            root = self._project(temp)
            running = {"ok": True, "data": {"pieRunning": True, "pieQueued": False}, "error": "", "logs": []}
            stop = {"ok": True, "data": {"wasRunning": True, "requested": True}, "error": "", "logs": []}
            responses = {"pie_state": [running, running, running], "pie_stop": [stop]}
            provider, _, _ = self._provider(root, responses)
            run = self._run(root, reset={"enabled": True, "stop_pie": True, "wait_s": 0.01})
            provider.setup(run)
            session = provider.open(run)
            with self.assertRaises(Exception) as caught:
                provider.prepare(session, run)
            self.assertIn("PIE", str(caught.exception))
            report = session["reset_report"]
            self.assertTrue(report["pieWasRunning"])
            self.assertFalse(report["pieStopped"])
            self.assertFalse(report["stopPie"])
            self.assertIn("error", report)

    def test_close_reports_release_failure_and_final_idle_deadline(self):
        with tempfile.TemporaryDirectory() as temp:
            root = self._project(temp)
            provider, _, manager = self._provider(root)
            run = self._run(root, idle_ttl_s=60)
            provider.setup(run)
            session = provider.open(run)
            before = provider.session_report(session)
            self.assertIsNone(before["idle_deadline_unix"])
            self.assertFalse(before["lease_released"])
            outcome = provider.close(session)
            self.assertTrue(outcome.clean)
            after = provider.session_report(session)
            self.assertTrue(after["lease_released"])
            self.assertFalse(after["lease_release_failed"])
            self.assertAlmostEqual(
                after["idle_deadline_unix"] - session["_released_at"], 60.0, places=3
            )
            self.assertEqual(manager.lease.release_calls, [True])

            failed_provider, _, failed_manager = self._provider(
                root, release_result=False
            )
            run2 = self._run(root)
            failed_provider.setup(run2)
            failed_session = failed_provider.open(run2)
            failed = failed_provider.close(failed_session)
            self.assertFalse(failed.clean)
            self.assertIn("lease token no longer owns", failed.reason)
            failed_report = failed_provider.session_report(failed_session)
            self.assertFalse(failed_report["lease_released"])
            self.assertTrue(failed_report["lease_release_failed"])
            self.assertIsNone(failed_report["idle_deadline_unix"])

    def test_close_notes_only_claim_pie_stop_when_it_was_running(self):
        with tempfile.TemporaryDirectory() as temp:
            root = self._project(temp)
            for was_running, expected in (
                (True, "PIE stop requested before close"),
                (False, "PIE was not running before close"),
            ):
                with self.subTest(was_running=was_running):
                    responses = {
                        "pie_stop": [
                            {
                                "ok": True,
                                "data": {"wasRunning": was_running, "requested": was_running},
                                "error": "",
                                "logs": [],
                            }
                        ]
                    }
                    provider, _, _ = self._provider(root, responses)
                    run = self._run(root, stop_pie_on_close=True)
                    provider.setup(run)
                    session = provider.open(run)
                    outcome = provider.close(session)
                    self.assertTrue(outcome.clean)
                    self.assertIn(expected, outcome.notes)
                    self.assertEqual(
                        session["close_pie"]["wasRunning"], was_running
                    )


class ProviderValidationTests(unittest.TestCase):
    class FakeAdapter:
        name = "fake"

        def validate_project(self, project_root):
            return None

        def create_host_driver(self, project_root, **kwargs):
            raise AssertionError("not used by automatic backend")

        def client_for_endpoint(self, endpoint):
            raise AssertionError("not used by automatic backend")

        def call_readonly(self, *, project_root, tool, arguments=None, timeout_s=60):
            return {"ok": True, "data": {}}

        def dirty_guard(self, record):
            return None

    def test_setup_and_open_use_injected_bridge_adapter(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp) / "Project"
            root.mkdir()
            (root / "MyGame.uproject").write_text("{}", encoding="utf-8")
            provider = AgentBridgeProvider(adapter=self.FakeAdapter())
            run = {
                "provider": "unreal",
                "target": {"project_root": str(root), "backend": "auto"},
            }
            provider.setup(run)
            session = provider.open(run)
            self.assertEqual(session["kind"], "unreal")
            self.assertEqual(session["bridge"], "fake")
            self.assertIs(session["bridge_adapter"], provider.adapter)

    def test_provider_defaults_to_agent_bridge_adapter(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp) / "Project"
            root.mkdir()
            (root / "MyGame.uproject").write_text("{}", encoding="utf-8")
            sidecar = root / "Plugins" / "AgentBridge" / "Tools" / "agent_bridge.py"
            sidecar.parent.mkdir(parents=True)
            sidecar.write_text("# test sidecar\n", encoding="utf-8")
            provider = AgentBridgeProvider()
            run = {
                "provider": "unreal",
                "target": {"project_root": str(root), "backend": "auto"},
            }
            provider.setup(run)
            session = provider.open(run)
            self.assertEqual(session["bridge"], "agent_bridge")
            self.assertIsInstance(session["bridge_adapter"], AgentBridgeAdapter)

    def test_provider_with_unknown_adapter_is_rejected(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp) / "Project"
            root.mkdir()
            (root / "MyGame.uproject").write_text("{}", encoding="utf-8")
            provider = AgentBridgeProvider()
            run = {
                "provider": "unreal",
                "target": {
                    "project_root": str(root),
                    "backend": "auto",
                    "bridge": "missing",
                },
            }
            provider.setup(run)
            with self.assertRaises(Exception) as caught:
                provider.open(run)
            self.assertIn("unknown Unreal bridge adapter", str(caught.exception))

    def test_session_report_carries_lifecycle_metadata(self):
        provider = AgentBridgeProvider()
        report = provider.session_report(
            {
                "reused": True,
                "launched": False,
                "pid": 123,
                "slot": "slot-0",
                "idle_ttl_s": 10,
                "pool_capacity": 2,
                "journal": {"started": True},
                "reset_report": {"enabled": True},
            }
        )
        self.assertTrue(report["reused"])
        self.assertEqual(report["pid"], 123)
        self.assertEqual(report["journal"], {"started": True})
        self.assertEqual(report["reset"], {"enabled": True})


if __name__ == "__main__":
    unittest.main()
