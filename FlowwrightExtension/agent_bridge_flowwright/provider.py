"""AgentBridge Unreal Editor provider: host pool, reset, change journal and evidence."""

from __future__ import annotations

import json
import re
import time
import uuid
from pathlib import Path
from typing import Any, Mapping

from flowwright.errors import ActionError, ConfigurationError, ExecutionError
from flowwright.hosting import HostBusyError, HostConflictError, HostError
from flowwright.provider import BaseProvider, CloseOutcome, ScreenshotRequest

from . import pool
from .bridge import AgentBridgeAdapter, BridgeError, get_adapter
from .host import create_project_host_manager, editor_slot_name

_LIVE_REQUIREMENTS = frozenset({"live_editor", "pie", "runtime_input"})

ASSET_POLICIES = ("warm", "cold", "read_only")


def parse_asset_policy(target: Mapping[str, Any], *, label: str = "Unreal") -> str:
    """Validate ``target.asset_policy``; returns the normalized policy.

    - ``warm`` (default): current warm Editor reuse semantics.
    - ``cold``: launch a dedicated Editor per Flow and stop it on close; never reuse a
      warm Editor that may retain test-modified package memory.
    - ``read_only``: reject asset-writing tools and escape hatches before they reach
      the bridge.
    - ``rollback`` is intentionally unsupported: the change journal only clears dirty
      flags and cannot restore asset contents.
    """
    raw = target.get("asset_policy", "warm")
    if raw is None:
        raw = "warm"
    if not isinstance(raw, str):
        raise ConfigurationError(f"{label} target.asset_policy 必须是字符串")
    policy = raw.strip().lower()
    if policy == "rollback":
        raise ConfigurationError(
            f"{label} target.asset_policy='rollback' 尚未实现：change journal 只清 dirty "
            "flag，不能回滚资产内容；请使用 'read_only' 或 'cold'"
        )
    if policy not in ASSET_POLICIES:
        raise ConfigurationError(
            f"{label} target.asset_policy 不支持 {raw!r}；可选值: {', '.join(ASSET_POLICIES)}"
        )
    return policy


class AgentBridgeProvider(BaseProvider):
    """Provider for an Unreal Editor driven through the AgentBridge plugin/sidecar.

    ``backend``:
      - ``auto``    : read-only smoke + headless Automation (does not hold an Editor)
      - ``live``    : discover/adopt or launch an Editor through HostManager
      - ``offline`` : headless commandlet / Automation only

    The provider owns generic lifecycle/pool/reset/change-journal policy. Project
    specifics (extra failure probes, default project root, capabilities) are subclass
    hooks; the in-editor transport defaults to :class:`AgentBridgeAdapter` and can
    be overridden by an injected adapter object or another registered adapter name.
    """

    capabilities = frozenset(
        {
            "unreal",
            "headless_automation",
            "live_editor",
            "pie",
            "runtime_input",
            "evidence",
        }
    )

    provider_label = "Unreal"
    session_kind = "unreal"
    bridge_name = "agent_bridge"
    owner_name = "agent_bridge"
    supports_screenshots = True

    def __init__(
        self,
        options: Mapping[str, Any] | None = None,
        *,
        adapter: Any | None = None,
    ) -> None:
        self.options = dict(options or {})
        self.project_root: Path | None = None
        self.backend = "auto"
        self.target: dict[str, Any] = {}
        self.asset_policy = "warm"
        self.adapter: Any = adapter

    def setup(self, run: Mapping[str, Any]) -> None:
        target = dict(run.get("target") or {})
        raw_root = target.get("project_root")
        project_root = (
            Path(str(raw_root)).expanduser().resolve()
            if raw_root
            else self._default_project_root()
        )
        if not project_root.is_dir():
            raise ConfigurationError(f"{self.provider_label} project_root 不存在: {project_root}")
        if not any(project_root.glob("*.uproject")):
            raise ConfigurationError(
                f"{self.provider_label} project_root 下没有 .uproject: {project_root}"
            )
        backend = str(target.get("backend", "auto"))
        if backend not in {"auto", "live", "offline"}:
            raise ConfigurationError(f"{self.provider_label} 不支持的 backend: {backend!r}")
        for field in (
            "allow_launch",
            "stop_on_close",
            "stop_pie_on_close",
            "background_reaper",
        ):
            if field in target and not isinstance(target[field], bool):
                raise ConfigurationError(f"{self.provider_label} target.{field} 必须是布尔值")
        for field in (
            "startup_timeout_s",
            "lease_ttl_s",
            "wait_timeout_s",
            "idle_ttl_s",
            "reaper_interval_s",
        ):
            if field in target:
                value = target[field]
                if (
                    isinstance(value, bool)
                    or not isinstance(value, (int, float))
                    or value <= 0
                    or (field == "wait_timeout_s" and value < 0)
                ):
                    raise ConfigurationError(f"{self.provider_label} target.{field} 必须是正数")
        if "pool_capacity" in target:
            capacity = target["pool_capacity"]
            if (
                isinstance(capacity, bool)
                or not isinstance(capacity, int)
                or capacity < 1
            ):
                raise ConfigurationError(f"{self.provider_label} target.pool_capacity 必须是正整数")
        asset_policy = parse_asset_policy(target, label=self.provider_label)
        if asset_policy == "cold" and int(target.get("pool_capacity", 1)) > 1:
            raise ConfigurationError(
                f"{self.provider_label} target.asset_policy='cold' 与 pool_capacity>1 不兼容："
                "冷实例按 Flow 独立启动并在结束时停止，不走暖池"
            )
        try:
            _parse_reset_config(target, label=self.provider_label)
        except ConfigurationError:
            raise
        except Exception as error:
            raise ConfigurationError(f"{self.provider_label} target.reset 无效: {error}") from error
        self.project_root = project_root
        self.backend = backend
        self.target = target
        self.asset_policy = asset_policy

    def check_requirement(
        self, requirement: str, run: Mapping[str, Any]
    ) -> str | None:
        target = dict(run.get("target") or {})
        backend = str(target.get("backend", self.backend))
        if requirement in _LIVE_REQUIREMENTS and backend != "live":
            return (
                f"requirement {requirement!r} 需要 run.target.backend='live'"
                f"（当前 backend={backend!r}）"
            )
        if requirement in self.capabilities:
            return None
        return f"provider does not declare capability {requirement!r}"

    def _resolve_adapter(self, name: str) -> Any:
        if self.adapter is not None:
            return self.adapter
        normalized = (name or self.bridge_name).strip().lower()
        if normalized in {"", "agent_bridge", "agentbridge", "default"}:
            policy = (
                self.target.get("journal_policy")
                or self.options.get("journal_policy")
                or "strict"
            )
            return AgentBridgeAdapter(journal_policy=str(policy))
        return get_adapter(name)

    def _create_host_driver(self, adapter: Any) -> Any:
        return adapter.create_host_driver(self.project_root)

    def _create_host_manager(self, driver: Any) -> Any:
        return create_project_host_manager(self.project_root, driver=driver)

    def _call_live_tool(
        self,
        endpoint: str,
        tool: str,
        arguments: Mapping[str, Any] | None = None,
        *,
        timeout_s: float = 30.0,
    ) -> dict[str, Any]:
        if self.adapter is None:
            raise BridgeError("provider bridge adapter is not configured")
        return self.adapter.client_for_endpoint(endpoint).call(
            tool, dict(arguments or {}), timeout_s=timeout_s
        )

    def _ensure_background_reaper(self, project_root: str, *, interval_s: float) -> dict[str, Any]:
        return pool.ensure_background_reaper(
            project_root,
            interval_s=interval_s,
            driver_module="agent_bridge_flowwright.host",
            driver_class="AgentBridgeHostDriver",
            driver_path=str(Path(__file__).resolve().parent.parent),
        )

    def failure_probe_queries(
        self, session: Mapping[str, Any], evidence: Mapping[str, Any]
    ) -> list[tuple[str, str, dict[str, Any], float]]:
        """Extra project-specific read-only probes appended to failure evidence."""
        return []

    def open(self, run: Mapping[str, Any]) -> Any:
        if self.project_root is None:
            raise ConfigurationError(f"{self.provider_label} provider 尚未 setup")
        target = dict(run.get("target") or {})
        backend = str(target.get("backend", self.backend))
        bridge_name = str(target.get("bridge") or self.options.get("bridge") or self.bridge_name)
        if not bridge_name and self.adapter is None:
            raise ConfigurationError(
                f"{self.provider_label} provider has no bridge adapter configured; "
                "use a bridge extension/provider or pass target.bridge"
            )
        try:
            adapter = self._resolve_adapter(bridge_name)
            adapter.validate_project(self.project_root)
        except (FileNotFoundError, ValueError) as error:
            raise ConfigurationError(str(error)) from error
        self.adapter = adapter
        session: dict[str, Any] = {
            "kind": self.session_kind,
            "project_root": str(self.project_root),
            "bridge": adapter.name,
            "bridge_adapter": adapter,
            "backend": backend,
        }
        sidecar_path = getattr(adapter, "sidecar_path", None)
        if callable(sidecar_path):
            session["sidecar"] = str(sidecar_path(self.project_root))
        if backend != "live":
            return session

        allow_launch = target.get("allow_launch", True)
        map_name = str(target.get("map") or "")
        startup_timeout_s = float(target.get("startup_timeout_s", 120.0))
        lease_ttl_s = float(target.get("lease_ttl_s", 240.0))
        wait_timeout_s = float(target.get("wait_timeout_s", 0.0))
        idle_ttl_s = float(
            target.get("idle_ttl_s", pool.DEFAULT_IDLE_TTL_S)
        )
        pool_capacity = int(target.get("pool_capacity", 1))
        reaper_interval_s = float(
            target.get("reaper_interval_s", pool.DEFAULT_REAPER_INTERVAL_S)
        )
        background_reaper = bool(target.get("background_reaper", True))
        stop_on_close = bool(target.get("stop_on_close", False))
        stop_pie_on_close = bool(target.get("stop_pie_on_close", False))
        reset_config = _parse_reset_config(target, label=self.provider_label)
        asset_policy = parse_asset_policy(target, label=self.provider_label)
        if asset_policy == "cold":
            if pool_capacity > 1:
                raise ConfigurationError(
                    f"{self.provider_label} target.asset_policy='cold' 与 pool_capacity>1 不兼容"
                )
            # A cold Flow gets a dedicated slot/key so HostManager cannot reuse a warm
            # Editor that may still hold test-modified package memory, and the instance
            # is stopped when the Flow closes (unless dirty-safe handoff preserves it).
            cold_tag = uuid.uuid4().hex[:8]
            cold_slot = f"slot-cold-{cold_tag}"
            stop_on_close = True
            background_reaper = False
        else:
            cold_tag = ""
            cold_slot = ""
        session["asset_policy"] = asset_policy

        driver = self._create_host_driver(adapter)
        manager = self._create_host_manager(driver)
        lease = None
        slot_index = 0
        slot_name = cold_slot
        key = (
            f"{driver.default_key()}:cold:{cold_tag}"
            if cold_slot
            else driver.default_key()
        )
        if pool_capacity > 1:
            busy: list[str] = []
            for candidate_slot in range(pool_capacity):
                candidate_key = driver.default_key(candidate_slot)
                candidate_name = editor_slot_name(candidate_slot)
                candidate_spec = {
                    "mode": "editor",
                    "map": map_name,
                    "allow_launch": bool(allow_launch),
                    "startup_timeout_s": startup_timeout_s,
                    "slot": candidate_name,
                }
                candidate_fingerprint = driver.fingerprint(
                    candidate_spec, key=candidate_key
                )
                try:
                    lease = manager.acquire(
                        candidate_key,
                        spec=candidate_spec,
                        fingerprint=candidate_fingerprint,
                        owner=self.owner_name,
                        lease_ttl_s=lease_ttl_s,
                        idle_ttl_s=idle_ttl_s,
                        wait_timeout_s=wait_timeout_s,
                        reuse=True,
                    )
                except HostBusyError as exc:
                    busy.append(f"{candidate_name}: {exc}")
                    continue
                except HostConflictError as exc:
                    raise ExecutionError(
                        f"{self.provider_label} 编辑器实例冲突（slot {candidate_name}，拒绝猜测/重复启动）: {exc}"
                    ) from exc
                except HostError as exc:
                    raise ExecutionError(
                        f"无法获取 {self.provider_label} 编辑器宿主（slot {candidate_name}）: {exc}"
                    ) from exc
                slot_index = candidate_slot
                slot_name = candidate_name
                key = candidate_key
                break
            if lease is None:
                raise ExecutionError(
                    f"{self.provider_label} 编辑器池容量 {pool_capacity} 已满: " + "; ".join(busy)
                )
        else:
            spec = {
                "mode": "editor",
                "map": map_name,
                "allow_launch": bool(allow_launch),
                "startup_timeout_s": startup_timeout_s,
            }
            if cold_slot:
                spec["slot"] = cold_slot
            fingerprint = driver.fingerprint(spec, key=key)
            try:
                lease = manager.acquire(
                    key,
                    spec=spec,
                    fingerprint=fingerprint,
                    owner=self.owner_name,
                    lease_ttl_s=lease_ttl_s,
                    idle_ttl_s=idle_ttl_s,
                    wait_timeout_s=wait_timeout_s,
                    reuse=not bool(cold_slot),
                )
            except HostBusyError as exc:
                raise ExecutionError(
                    f"{self.provider_label} 编辑器正被另一个 Flow 占用: {exc}"
                ) from exc
            except HostConflictError as exc:
                raise ExecutionError(
                    f"{self.provider_label} 编辑器实例冲突（拒绝猜测/重复启动）: {exc}"
                ) from exc
            except HostError as exc:
                raise ExecutionError(f"无法获取 {self.provider_label} 编辑器宿主: {exc}") from exc

        host_data = dict(lease.session or {})
        endpoint = str(host_data.get("endpoint") or "")
        if not endpoint and host_data.get("port"):
            endpoint = f"http://127.0.0.1:{host_data['port']}"
        if not endpoint:
            lease.release(keep_alive=True)
            raise ExecutionError(f"HostManager 返回的 {self.provider_label} 编辑器会话缺少 endpoint")

        session.update(
            {
                "endpoint": endpoint,
                "bridge_client": adapter.client_for_endpoint(endpoint),
                "port": host_data.get("port"),
                "pid": host_data.get("pid"),
                "ownership": lease.ownership,
                "owned": lease.owned,
                "external": lease.external,
                "reused": bool(lease.reused),
                "launched": not bool(lease.reused),
                "host_key": key,
                "host_id": host_data.get("host_id"),
                "slot": slot_name or str(host_data.get("slot") or ""),
                "slot_index": slot_index,
                "pool_capacity": pool_capacity,
                "asset_policy": asset_policy,
                "map": map_name,
                "stop_on_close": stop_on_close,
                "stop_pie_on_close": stop_pie_on_close,
                "idle_ttl_s": idle_ttl_s,
                "reaper_interval_s": reaper_interval_s,
                "background_reaper": background_reaper,
                "reset": reset_config,
                "journal": {},
                "reset_report": None,
                "_lease": lease,
                "_manager": manager,
                "_driver": driver,
            }
        )
        return session

    def prepare(self, session: Any, run: Mapping[str, Any]) -> None:
        if not isinstance(session, dict):
            return
        endpoint = str(session.get("endpoint") or "")
        if not endpoint:
            return
        session.setdefault("journal", {})
        session["reset_report"] = {"enabled": False}

        begin = self._journal_call(
            endpoint, "change_journal_begin", {"label": "flowwright"}
        )
        if begin is not None:
            if begin.get("ok"):
                data = begin.get("data")
                session["journal"] = {
                    "scope": (data or {}).get("scope", ""),
                    "started": True,
                    "baselineDirty": list(
                        (data or {}).get("preExistingDirty") or []
                    ),
                }
            else:
                session["journal"] = {
                    "started": False,
                    "error": str(begin.get("error") or "change_journal_begin failed"),
                }

        config = session.get("reset") or {"enabled": False}
        if not config.get("enabled"):
            return
        report: dict[str, Any] = {
            "enabled": True,
            "stopPie": False,
            "pieWasRunning": False,
            "pieStopped": False,
            "openedMap": None,
            "alreadyLoaded": None,
            "steps": [],
        }
        try:
            if config.get("stop_pie", True):
                state = self._live_tool(endpoint, "pie_state", {}, timeout_s=15.0)
                data = state.get("data") if isinstance(state.get("data"), dict) else {}
                if data.get("pieRunning") or data.get("pieQueued"):
                    report["pieWasRunning"] = True
                    stopped = self._live_tool(
                        endpoint, "pie_stop", {}, timeout_s=15.0
                    )
                    stop_data = (
                        stopped.get("data")
                        if isinstance(stopped.get("data"), dict)
                        else {}
                    )
                    report["pieStopWasRunning"] = bool(stop_data.get("wasRunning"))
                    report["pieStopRequested"] = bool(
                        stop_data.get("requested", stop_data.get("wasRunning"))
                    )
                    report["steps"].append("pie_stop")
                    wait_s = float(config.get("wait_s", 30.0))
                    deadline = time.monotonic() + wait_s
                    while True:
                        state = self._live_tool(
                            endpoint, "pie_state", {}, timeout_s=15.0
                        )
                        data = (
                            state.get("data")
                            if isinstance(state.get("data"), dict)
                            else {}
                        )
                        if not data.get("pieRunning") and not data.get("pieQueued"):
                            break
                        if time.monotonic() >= deadline:
                            raise ActionError(
                                "environment",
                                f"{self.provider_label} 起始状态重置失败: PIE 在 {wait_s:.1f}s 内未停止",
                            )
                        time.sleep(0.25)
                    report["stopPie"] = True
                    report["pieStopped"] = True
                else:
                    report["steps"].append("pie_already_stopped")
            map_name = str(config.get("map") or "").strip()
            if map_name:
                if map_name.lower() == "startup":
                    map_name = _read_editor_startup_map(
                        Path(str(session.get("project_root") or self.project_root))
                    )
                opened = self._live_tool(
                    endpoint, "editor_open_map", {"map": map_name}, timeout_s=180.0
                )
                opened_data = (
                    opened.get("data")
                    if isinstance(opened.get("data"), dict)
                    else {}
                )
                report["openedMap"] = map_name
                report["alreadyLoaded"] = bool(opened_data.get("alreadyLoaded"))
                report["steps"].append("editor_open_map")
        except ActionError as error:
            session["reset_report"] = {**report, "error": str(error)}
            raise
        except (BridgeError, OSError) as error:
            message = f"{self.provider_label} 起始状态重置失败: {error}"
            session["reset_report"] = {**report, "error": message}
            raise ActionError("environment", message) from error
        session["reset_report"] = report

    def session_report(self, session: Any) -> Mapping[str, Any] | None:
        if not isinstance(session, dict):
            return None
        keep_alive = not bool(session.get("stop_on_close", False))
        idle_ttl_s = session.get("idle_ttl_s")
        lease_released = bool(session.get("_lease_released", False))
        released_at = session.get("_released_at")
        # Idle TTL starts when the lease is actually released (close), not when this
        # report is first sampled before the Flow runs. Before close it is unknown.
        idle_deadline_unix = None
        if (
            keep_alive
            and lease_released
            and isinstance(released_at, (int, float))
            and idle_ttl_s is not None
        ):
            idle_deadline_unix = round(float(released_at) + float(idle_ttl_s), 3)
        report: dict[str, Any] = {
            "reused": bool(session.get("reused", False)),
            "launched": bool(session.get("launched", False)),
            "endpoint": str(session.get("endpoint") or ""),
            "pid": session.get("pid"),
            "port": session.get("port"),
            "ownership": str(session.get("ownership") or ""),
            "owned": bool(session.get("owned", False)),
            "external": bool(session.get("external", False)),
            "keep_alive": keep_alive,
            "idle_ttl_s": idle_ttl_s,
            "idle_deadline_unix": idle_deadline_unix,
            "lease_released": lease_released,
            "lease_release_failed": bool(session.get("_lease_release_failed", False)),
            "slot": str(session.get("slot") or ""),
            "pool_capacity": session.get("pool_capacity", 1),
            "asset_policy": str(session.get("asset_policy") or "warm"),
        }
        journal = session.get("journal")
        if isinstance(journal, dict) and journal:
            report["journal"] = dict(journal)
        reset_report = session.get("reset_report")
        if isinstance(reset_report, dict) and reset_report:
            report["reset"] = dict(reset_report)
        close_pie = session.get("close_pie")
        if isinstance(close_pie, dict) and close_pie:
            report["close_pie"] = dict(close_pie)
        reaper = session.get("reaper")
        if isinstance(reaper, dict) and reaper:
            report["reaper"] = dict(reaper)
        return report

    def _live_tool(
        self,
        endpoint: str,
        tool: str,
        arguments: Mapping[str, Any] | None = None,
        *,
        timeout_s: float = 30.0,
    ) -> dict[str, Any]:
        result = self._call_live_tool(
            endpoint, tool, arguments, timeout_s=timeout_s
        )
        if not result.get("ok"):
            raise ActionError(
                "environment",
                f"{self.provider_label} bridge {tool} 失败: {result.get('error')}",
            )
        return result

    def _journal_call(
        self,
        endpoint: str,
        tool: str,
        arguments: Mapping[str, Any] | None = None,
    ) -> dict[str, Any] | None:
        try:
            return self._call_live_tool(
                endpoint, tool, arguments, timeout_s=15.0
            )
        except (BridgeError, OSError):
            return None

    def close(self, session: Any) -> CloseOutcome:
        if not isinstance(session, dict):
            return CloseOutcome(True)
        lease = session.get("_lease")
        if lease is None:
            return CloseOutcome(True)
        endpoint = str(session.get("endpoint") or "")
        stop_on_close = bool(session.get("stop_on_close", False))
        stop_pie_on_close = bool(session.get("stop_pie_on_close", False))
        owned = bool(session.get("owned", False))
        pie_stopped = False
        pie_note = ""
        journal_notes: list[str] = []
        if endpoint and "journal" in session:
            journal_notes.extend(self._finish_change_journal(endpoint))
        if stop_pie_on_close and endpoint:
            try:
                result = self._call_live_tool(
                    endpoint, "pie_stop", {}, timeout_s=10.0
                )
                data = (
                    result.get("data")
                    if isinstance(result.get("data"), dict)
                    else {}
                )
                if not result.get("ok"):
                    session["close_pie"] = {
                        "ok": False,
                        "error": str(result.get("error") or "pie_stop failed"),
                    }
                    pie_note = "PIE stop before close failed"
                else:
                    was_running = bool(data.get("wasRunning"))
                    session["close_pie"] = {
                        "ok": True,
                        "wasRunning": was_running,
                        "requested": bool(data.get("requested", was_running)),
                    }
                    if was_running:
                        pie_stopped = True
                    else:
                        pie_note = "PIE was not running before close"
            except (BridgeError, OSError) as exc:
                session["close_pie"] = {"ok": False, "error": str(exc)}
                pie_note = "PIE stop before close failed"
        try:
            released = bool(lease.release(keep_alive=not stop_on_close))
        except Exception as exc:  # pragma: no cover - defensive
            session["_lease_released"] = False
            session["_lease_release_failed"] = True
            return CloseOutcome(
                False,
                reason=f"release host lease failed: {exc}",
                notes="; ".join(journal_notes),
            )
        if not released:
            session["_lease_released"] = False
            session["_lease_release_failed"] = True
            return CloseOutcome(
                False,
                reason=(
                    "release host lease failed: lease token no longer owns the host "
                    "record (expired/replaced/already released)"
                ),
                notes="; ".join(journal_notes),
            )
        session["_lease_released"] = True
        session["_lease_release_failed"] = False
        session["_released_at"] = time.time()
        release_reason = str(getattr(lease, "last_release_reason", "") or "")
        if release_reason:
            if stop_on_close:
                notes = f"editor kept and {release_reason}"
            else:
                notes = f"editor kept alive; {release_reason}"
        elif stop_on_close and owned:
            if str(session.get("asset_policy") or "") == "cold":
                notes = "cold asset_policy: owned editor stopped after Flow"
            else:
                notes = "owned editor stopped after Flow"
        elif stop_on_close and not owned:
            notes = "external editor detached (never stopped)"
        else:
            notes = "editor kept alive (lease released)"
        if pie_stopped:
            notes += "; PIE stop requested before close"
        elif pie_note:
            notes += f"; {pie_note}"
        if journal_notes:
            notes += "; " + "; ".join(journal_notes)
        if (
            not stop_on_close
            and owned
            and session.get("background_reaper", True)
            and session.get("project_root")
        ):
            try:
                reaper = self._ensure_background_reaper(
                    session["project_root"],
                    interval_s=float(session.get("reaper_interval_s", 30.0)),
                )
                session["reaper"] = reaper
                if reaper.get("pid"):
                    notes += f"; reaper pid {reaper['pid']}"
            except Exception as error:  # pragma: no cover - defensive
                notes += f"; reaper unavailable: {error}"
        return CloseOutcome(True, notes=notes)

    def _finish_change_journal(self, endpoint: str) -> list[str]:
        """Close the journal scope and discard test-owned dirty changes when safe."""
        notes: list[str] = []
        try:
            ended = self._call_live_tool(
                endpoint, "change_journal_end", {}, timeout_s=15.0
            )
        except (BridgeError, OSError):
            return notes
        if not ended.get("ok"):
            return notes
        data = ended.get("data") if isinstance(ended.get("data"), dict) else {}
        report = data.get("report") if isinstance(data.get("report"), dict) else data
        user_dirty = list(
            report.get("preExistingDirty") or report.get("userDirty") or []
        )
        test_dirty = list(
            report.get("testDirty") or report.get("testOwnedDirty") or []
        )
        if test_dirty:
            try:
                cleaned = self._call_live_tool(
                    endpoint,
                    "change_journal_discard_test_changes",
                    {},
                    timeout_s=15.0,
                )
                if cleaned.get("ok"):
                    notes.append(f"discarded {len(test_dirty)} test-owned change(s)")
                else:
                    notes.append("test-owned cleanup failed")
            except (BridgeError, OSError):
                notes.append("test-owned cleanup unavailable")
        if user_dirty:
            notes.append(f"preserved {len(user_dirty)} user dirty item(s)")
        return notes

    def _default_project_root(self) -> Path:
        raw = self.options.get("default_project_root")
        if raw:
            return Path(str(raw)).expanduser().resolve()
        current = Path.cwd().resolve()
        for candidate in (current, *current.parents):
            if any(candidate.glob("*.uproject")):
                return candidate
        raise ConfigurationError(
            "cannot locate Unreal project root (*.uproject) from the current directory; "
            "pass run.target.project_root explicitly"
        )


    def capture_failure(
        self, session: Any, failure: Any
    ) -> Mapping[str, Any] | None:
        if not isinstance(session, dict):
            return None
        endpoint = str(session.get("endpoint") or "")
        if not endpoint:
            return None
        project_root = Path(str(session.get("project_root") or self.project_root or ".")).resolve()
        raw_artifacts = getattr(failure, "artifacts", None)
        artifacts = (
            Path(str(raw_artifacts)).expanduser().resolve()
            if raw_artifacts
            else (project_root / "Saved" / "FlowwrightArtifacts" / "failure").resolve()
        )
        try:
            artifacts.mkdir(parents=True, exist_ok=True)
        except OSError:
            pass

        evidence: dict[str, Any] = {
            "flow_id": getattr(failure, "flow_id", ""),
            "error": getattr(failure, "error", ""),
            "category": getattr(failure, "error_category", None),
            "exit_code": getattr(failure, "exit_code", None),
            "pointer": getattr(failure, "pointer", ""),
            "context": getattr(failure, "context", None) or "default",
            "action": getattr(failure, "action", None),
            "args": getattr(failure, "args", None),
            "last_result": getattr(failure, "last_result", None),
            "screenshots": [],
            "queries": {},
        }

        def query(
            name: str, tool: str, args: dict[str, Any], timeout_s: float = 20.0
        ) -> dict[str, Any] | None:
            try:
                result = self._call_live_tool(
                    endpoint, tool, args, timeout_s=timeout_s
                )
            except (BridgeError, OSError) as exc:
                evidence["queries"][name] = {"ok": False, "error": str(exc)}
                return None
            if not result["ok"]:
                evidence["queries"][name] = {
                    "ok": False,
                    "error": result["error"],
                    "data": result["data"],
                }
                return None
            evidence["queries"][name] = {"ok": True, "data": result["data"]}
            return result["data"]

        shot = query(
            "screenshot",
            "game_screenshot",
            {"path": str(artifacts / "failure.png")},
            timeout_s=30.0,
        )
        if shot and shot.get("path"):
            evidence["screenshots"].append(shot["path"])
        query("pie_state", "pie_state", {})
        for name, tool, args, timeout_s in self.failure_probe_queries(session, evidence):
            query(name, tool, dict(args), timeout_s=float(timeout_s))

        report_path = artifacts / "failure.json"
        try:
            report_path.write_text(
                json.dumps(evidence, ensure_ascii=False, indent=2) + "\n",
                encoding="utf-8",
            )
        except OSError:
            return None
        context_name = evidence["context"]
        declared = [
            {
                "name": "failure-report",
                "path": "failure.json",
                "media_type": "application/json",
                "role": "failure-report",
                "label": f"{evidence['flow_id']} failure report",
                "context": context_name,
                "pointer": evidence["pointer"],
            }
        ]
        if "failure.png" in evidence["screenshots"] or any(
            Path(item).name == "failure.png" for item in evidence["screenshots"]
        ):
            declared.append(
                {
                    "name": "failure-screenshot",
                    "path": "failure.png",
                    "media_type": "image/png",
                    "role": "failure-screenshot",
                    "label": f"{evidence['flow_id']} failure screenshot",
                    "context": context_name,
                    "pointer": evidence["pointer"],
                }
            )
        return {
            "ok": True,
            "path": str(report_path),
            "screenshots": evidence["screenshots"],
            "role": "failure-evidence",
            "label": f"{evidence['flow_id']} failure evidence",
            "context": context_name,
            "pointer": evidence["pointer"],
            "action": evidence["action"],
            "artifacts": declared,
        }

    def capture_screenshot(
        self, session: Any, request: ScreenshotRequest
    ) -> Mapping[str, Any] | None:
        if not isinstance(session, dict):
            raise ActionError("environment", f"{self.provider_label} screenshot 需要 provider session")
        endpoint = str(session.get("endpoint") or "")
        if not endpoint:
            raise ActionError(
                "environment",
                f"{self.provider_label} screenshot 需要 live 编辑器端点；请使用 run.target.backend='live'",
            )
        try:
            request.path.parent.mkdir(parents=True, exist_ok=True)
        except OSError as error:
            raise ActionError(
                "environment", f"无法准备截图目录 {request.path}: {error}"
            ) from error
        try:
            result = self._call_live_tool(
                endpoint,
                "game_screenshot",
                {"path": str(request.path)},
                timeout_s=60.0,
            )
        except (BridgeError, OSError) as error:
            raise ActionError("infrastructure", f"game_screenshot 调用失败: {error}") from error
        if not result.get("ok"):
            raise ActionError("environment", f"game_screenshot 失败: {result.get('error')}")
        if not request.path.is_file():
            raise ActionError(
                "environment", f"game_screenshot 未写出截图文件: {request.path}"
            )
        data = result.get("data") if isinstance(result.get("data"), dict) else {}
        metadata: dict[str, Any] = {}
        for key in ("width", "height"):
            value = data.get(key)
            if isinstance(value, int) and not isinstance(value, bool):
                metadata[key] = value
        return metadata

    def abort(self, session: Any, reason: str) -> None:
        if not isinstance(session, dict):
            return
        endpoint = str(session.get("endpoint") or "")
        if not endpoint:
            return
        try:
            self._call_live_tool(endpoint, "pie_stop", {}, timeout_s=10.0)
        except Exception:
            pass


def _parse_reset_config(target: Mapping[str, Any], *, label: str = "Unreal") -> dict[str, Any]:
    raw = target.get("reset", True)
    if raw is False:
        return {"enabled": False}
    if raw is True or raw is None:
        return {
            "enabled": True,
            "stop_pie": True,
            "map": str(target.get("map") or "").strip(),
            "wait_s": 30.0,
        }
    if isinstance(raw, str):
        return {
            "enabled": True,
            "stop_pie": True,
            "map": raw.strip(),
            "wait_s": 30.0,
        }
    if not isinstance(raw, Mapping):
        raise ConfigurationError(
            f"{label} target.reset 必须是布尔值、字符串或对象"
        )
    unknown = set(raw) - {"enabled", "stop_pie", "map", "wait_s"}
    if unknown:
        raise ConfigurationError(
            f"{label} target.reset 未知字段: {sorted(unknown)!r}"
        )
    enabled = raw.get("enabled", True)
    stop_pie = raw.get("stop_pie", True)
    if not isinstance(enabled, bool) or not isinstance(stop_pie, bool):
        raise ConfigurationError(
            f"{label} target.reset.enabled/stop_pie 必须是布尔值"
        )
    map_name = raw.get("map", target.get("map", ""))
    if map_name is None:
        map_name = ""
    if not isinstance(map_name, str):
        raise ConfigurationError(f"{label} target.reset.map 必须是字符串")
    wait_s = raw.get("wait_s", 30.0)
    if (
        isinstance(wait_s, bool)
        or not isinstance(wait_s, (int, float))
        or wait_s <= 0
    ):
        raise ConfigurationError(f"{label} target.reset.wait_s 必须是正数")
    return {
        "enabled": bool(enabled),
        "stop_pie": bool(stop_pie),
        "map": map_name.strip(),
        "wait_s": float(wait_s),
    }


def _read_editor_startup_map(project_root: Path) -> str:
    config_path = project_root / "Config" / "DefaultEngine.ini"
    if not config_path.is_file():
        raise ActionError("environment", f"找不到项目配置: {config_path}")
    text = config_path.read_text(encoding="utf-8-sig", errors="replace")
    match = re.search(
        r"^\s*EditorStartupMap\s*=\s*([^\r\n#;]+)",
        text,
        flags=re.MULTILINE,
    )
    if not match:
        raise ActionError(
            "environment",
            f"{config_path} 未配置 EditorStartupMap，无法解析启动地图",
        )
    raw = match.group(1).strip().strip('"')
    if "/" in raw and "." in raw.rsplit("/", 1)[-1]:
        package_path, _, _ = raw.rpartition(".")
        if package_path:
            raw = package_path
    if not raw:
        raise ActionError("environment", "EditorStartupMap 为空")
    return raw


def create_provider(options: Mapping[str, Any] | None = None) -> AgentBridgeProvider:
    """Create the AgentBridge Unreal provider."""
    return AgentBridgeProvider(options)
