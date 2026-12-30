"""Unreal Editor HostDriver for the AgentBridge plugin.

The driver is intentionally conservative:

- discovery reads project-local ``<instance_subdir>/instance-<pid>.json`` files and
  never guesses between multiple editors for the same project;
- an existing editor can only be adopted after its health endpoint answers, otherwise
  HostManager reports a conflict instead of launching a duplicate;
- external instances are always detached, never stopped;
- starting an editor requires ``allow_launch=True`` in the HostManager spec.

Instance directory, launch slot flag, environment variables and display name follow
the AgentBridge plugin conventions.
"""

from __future__ import annotations

import argparse
import ctypes
import dataclasses
import datetime
import hashlib
import json
import os
import re
import subprocess
import time
import urllib.request
import uuid
from pathlib import Path
from typing import Any, Callable, Iterable, Mapping

try:
    import winreg
except ImportError:  # pragma: no cover - non-Windows
    winreg = None  # type: ignore[assignment]

from flowwright.hosting import (
    HOST_OWNERSHIP_EXTERNAL,
    HostDiscovery,
    HostDriver,
    HostEndpoint,
    HostError,
    HostManager,
    HostRecord,
)

DEFAULT_HEALTH_PATH = "/agent/health"
DEFAULT_INVOKE_PATH = "/agent/invoke"
DEFAULT_HEALTH_TIMEOUT_S = 2.0
DEFAULT_STARTUP_TIMEOUT_S = 90.0
DEFAULT_POLL_INTERVAL_S = 1.0
DEFAULT_STOP_TIMEOUT_S = 30.0
INSTANCE_HEARTBEAT_TTL_S = 30.0
INSTANCE_HARD_TTL_S = 300.0

_VALID_MODES = frozenset({"editor", "headless"})
_SPEC_KEYS = frozenset(
    {
        "mode",
        "map",
        "extra_args",
        "allow_launch",
        "startup_timeout_s",
        "poll_interval_s",
        "stop_timeout_s",
        "editor_exe",
        "slot",
    }
)
_STILL_ACTIVE = 259
_PROCESS_QUERY_LIMITED_INFORMATION = 0x1000


@dataclasses.dataclass(frozen=True)
class StartPlan:
    command: tuple[str, ...]
    executable: Path
    project_root: Path
    uproject: Path
    engine_root: Path
    mode: str
    map: str


class _LaunchedProcess:
    """The subset of ``subprocess.Popen`` used while waiting for editor readiness."""

    def __init__(self, pid: int, poll: Callable[[], int | None]) -> None:
        self.pid = int(pid)
        self._poll = poll

    def poll(self) -> int | None:
        return self._poll()


class AgentBridgeHostDriver(HostDriver):
    """HostDriver that tracks a project's Unreal Editor through a bridge endpoint."""

    name = "unreal-ue-editor"
    host_kind = "unreal-ue-editor"
    display_name = "AgentBridge"
    instance_subdir: tuple[str, ...] = ("Saved", "AgentBridge")
    instance_glob = "instance-*.json"
    slot_arg_template = "-AgentBridgeSlot={slot}"
    health_path = DEFAULT_HEALTH_PATH
    invoke_path = DEFAULT_INVOKE_PATH
    engine_env_vars: tuple[str, ...] = (
        "FLOWWRIGHT_UE_ENGINE_ROOT",
        "AGENT_BRIDGE_ENGINE",
        "UE_ENGINE_ROOT",
    )

    def __init__(
        self,
        project_root: Path | str | None = None,
        *,
        engine_root: Path | str | None = None,
        log_dir: Path | str | None = None,
        pid_probe: Callable[[int], bool] | None = None,
        health_probe: Callable[[int, str, float], bool] | None = None,
        process_launcher: Callable[[tuple[str, ...], Path, Path], _LaunchedProcess]
        | None = None,
        process_stopper: Callable[[int, str, float], None] | None = None,
        utcnow: Callable[[], datetime.datetime] | None = None,
        enable_dirty_guard: bool = True,
        dirty_guard: Callable[[HostRecord], Any] | None = None,
    ) -> None:
        self.project_root = (
            Path(project_root).expanduser().resolve()
            if project_root is not None
            else default_project_root()
        )
        self.uproject = _find_uproject(self.project_root)
        self.engine_root = (
            Path(engine_root).expanduser().resolve()
            if engine_root is not None
            else resolve_engine_root(
                self.project_root, self.uproject, env_vars=self.engine_env_vars
            )
        )
        self.log_dir = (
            Path(log_dir).expanduser().resolve()
            if log_dir is not None
            else Path(__file__).resolve().parent / "artifacts" / "host_logs"
        )
        self._pid_probe = pid_probe or pid_alive
        self._health_probe = health_probe or probe_health
        self._process_launcher = process_launcher or _launch_detached_process
        self._process_stopper = process_stopper or _stop_owned_pid
        self._utcnow = utcnow or (lambda: datetime.datetime.now(datetime.timezone.utc))
        self._enable_dirty_guard = bool(enable_dirty_guard)
        self._dirty_guard = dirty_guard

    def default_key(self, slot: int = 0) -> str:
        return editor_slot_key(self.project_root, slot)

    def default_spec(
        self, *, mode: str = "editor", map: str = "", slot: str = ""
    ) -> dict[str, Any]:
        spec: dict[str, Any] = {"mode": mode, "map": map, "extra_args": []}
        if slot:
            spec["slot"] = slot
        return spec

    def plan_start(
        self,
        key: str,
        spec: Mapping[str, Any] | None = None,
    ) -> StartPlan:
        normalized = self._normalize_spec(spec)
        executable = self._resolve_editor_executable(normalized)
        command = [str(executable), str(self.uproject)]
        mode = normalized["mode"]
        if mode == "headless":
            command.extend(["-nullrhi", "-unattended", "-nosplash", "-NoSound"])
        else:
            command.append("-NoSplash")
        if normalized["map"]:
            command.append(f"-map={normalized['map']}")
        if normalized["slot"] and self.slot_arg_template:
            command.append(self.slot_arg_template.format(slot=normalized["slot"]))
        command.extend(normalized["extra_args"])
        return StartPlan(
            command=tuple(command),
            executable=executable,
            project_root=self.project_root,
            uproject=self.uproject,
            engine_root=self.engine_root,
            mode=mode,
            map=normalized["map"],
        )

    def fingerprint(
        self,
        spec: Mapping[str, Any] | None = None,
        *,
        key: str | None = None,
    ) -> str:
        plan = self.plan_start(key or self.default_key(), spec)
        stat = plan.executable.stat()
        normalized = self._normalize_spec(spec)
        # ``map`` is launch-time state, not host identity: per-Flow reset/target map
        # changes must not invalidate a healthy warm Editor's fingerprint (otherwise
        # HostManager would stop and cold-start it even though reset opens the map).
        identity = {
            "key": key or self.default_key(),
            "project": _normalized_path(self.uproject),
            "mode": plan.mode,
            "extra_args": normalized["extra_args"],
            "executable": _normalized_path(plan.executable),
            "executable_size": stat.st_size,
            "executable_mtime_ns": stat.st_mtime_ns,
        }
        if normalized["slot"]:
            identity["slot"] = normalized["slot"]
        canonical = json.dumps(
            identity,
            sort_keys=True,
            separators=(",", ":"),
            ensure_ascii=True,
        )
        return hashlib.sha256(canonical.encode("utf-8")).hexdigest()

    def discover(self, key: str, spec: Mapping[str, Any]) -> HostDiscovery | None:
        normalized = self._normalize_spec(spec)
        alive, _stale = self._read_instances()
        if not alive:
            return None
        slot = normalized["slot"]
        instance: dict[str, Any] | None = None
        if slot:
            matching = [
                item for item in alive
                if str(item.get("slot") or "").strip() == slot
            ]
            if len(matching) > 1:
                occupants = ", ".join(
                    f"pid {item['pid']} port {item['port']}" for item in matching
                )
                return HostDiscovery(
                    pid=int(matching[0]["pid"]),
                    data={
                        "project_root": str(self.project_root),
                        "slot": slot,
                        "instances": [_public(item) for item in matching],
                    },
                    adoptable=False,
                    reason=(
                        f"multiple {self.display_name} editor instances exist for slot {slot!r} "
                        f"({occupants}); refusing to guess or launch a duplicate"
                    ),
                )
            if len(matching) == 1:
                instance = matching[0]
            elif len(alive) == 1 and not str(alive[0].get("slot") or "").strip():
                # A legacy unmanaged instance (no slot metadata) can fill slot 0.
                if slot == "slot-0":
                    instance = alive[0]
                else:
                    return None
            else:
                # Other slots exist, but this slot is empty: let HostManager launch it.
                return None
        else:
            if len(alive) > 1:
                occupants = ", ".join(
                    f"pid {item['pid']} port {item['port']}" for item in alive
                )
                return HostDiscovery(
                    pid=int(alive[0]["pid"]),
                    data={
                        "project_root": str(self.project_root),
                        "instances": [_public(item) for item in alive],
                    },
                    adoptable=False,
                    reason=(
                        f"multiple {self.display_name} editor instances exist for this project ({occupants}); "
                        "refusing to guess or launch a duplicate"
                    ),
                )
            only = alive[0]
            only_slot = str(only.get("slot") or "").strip()
            # The base key identifies the default (slot-0 / legacy unmanaged) host.
            # A lone editor explicitly launched as slot-N must not be adopted under
            # the base key: another host key may still own it, and two leases must
            # never drive the same editor process.
            if only_slot and only_slot != "slot-0":
                return None
            instance = only
        port = int(instance["port"])
        health_path = str(instance.get("healthPath") or self.health_path)
        if not self._health_probe(port, health_path, DEFAULT_HEALTH_TIMEOUT_S):
            return HostDiscovery(
                pid=int(instance["pid"]),
                data={"project_root": str(self.project_root), "instance": _public(instance)},
                adoptable=False,
                reason=(
                    f"editor pid {instance['pid']} on port {port} is running but "
                    f"{health_path} is not ready; wait for it or close it explicitly"
                ),
            )
        data = {
            "kind": self.host_kind,
            "project_root": str(self.project_root),
            "uproject": str(self.uproject),
            "mode": normalized["mode"],
            "map": normalized["map"],
            "pid": int(instance["pid"]),
            "launched_pid": int(instance["pid"]),
            "port": port,
            "endpoint": f"http://127.0.0.1:{port}",
            "host": str(instance.get("host") or "editor"),
            "health_path": health_path,
            "invoke_path": str(instance.get("invokePath") or self.invoke_path),
            "engine_version": str(instance.get("engineVersion") or ""),
            "heartbeat_utc": str(instance.get("heartbeatUtc") or ""),
            "instance_file": str(instance["_path"]),
            "slot": str(instance.get("slot") or slot or ""),
        }
        return HostDiscovery(pid=int(instance["pid"]), data=data, adoptable=True)

    def start(self, key: str, spec: Mapping[str, Any]) -> HostEndpoint:
        normalized = self._normalize_spec(spec)
        if not normalized["allow_launch"]:
            raise HostError(
                "Unreal Editor launch is disabled; pass spec.allow_launch=true "
                "after confirming no editor for this project is already running"
            )
        plan = self.plan_start(key, spec)
        preexisting = {
            (int(item["pid"]), int(item["port"])) for item in self._read_instances()[0]
        }
        self.log_dir.mkdir(parents=True, exist_ok=True)
        slug = re.sub(r"[^A-Za-z0-9_.-]+", "-", key).strip("-")[:48] or "editor"
        log_path = self.log_dir / f"{slug}-{uuid.uuid4().hex[:8]}.log"
        process = self._process_launcher(plan.command, self.project_root, log_path)
        launched_pid = int(process.pid)
        deadline = time.monotonic() + normalized["startup_timeout_s"]
        while True:
            alive, _stale = self._read_instances()
            candidate = _instance_for_launch(alive, launched_pid, preexisting)
            if candidate is not None:
                port = int(candidate["port"])
                health_path = str(candidate.get("healthPath") or self.health_path)
                if self._health_probe(port, health_path, DEFAULT_HEALTH_TIMEOUT_S):
                    data = {
                        "kind": self.host_kind,
                        "project_root": str(self.project_root),
                        "uproject": str(self.uproject),
                        "mode": plan.mode,
                        "map": plan.map,
                        "executable": str(plan.executable),
                        "command": list(plan.command),
                        "pid": int(candidate["pid"]),
                        "launched_pid": launched_pid,
                        "port": port,
                        "endpoint": f"http://127.0.0.1:{port}",
                        "host": str(candidate.get("host") or "editor"),
                        "health_path": health_path,
                        "invoke_path": str(
                            candidate.get("invokePath") or self.invoke_path
                        ),
                        "engine_version": str(candidate.get("engineVersion") or ""),
                        "heartbeat_utc": str(candidate.get("heartbeatUtc") or ""),
                        "instance_file": str(candidate["_path"]),
                        "log_path": str(log_path),
                        "slot": str(candidate.get("slot") or normalized.get("slot") or ""),
                    }
                    return HostEndpoint(pid=int(candidate["pid"]), data=data)
            exit_code = process.poll()
            if exit_code is not None and candidate is None:
                detail = _tail(log_path)
                raise HostError(
                    f"editor process pid {launched_pid} exited with code {exit_code} "
                    f"before {self.display_name} became ready{detail}"
                )
            if time.monotonic() >= deadline:
                self._cleanup_failed_launch(launched_pid, str(plan.executable), normalized)
                raise HostError(
                    f"editor pid {launched_pid} did not become {self.display_name}-ready within "
                    f"{normalized['startup_timeout_s']:.1f}s; log: {log_path}"
                    + _tail(log_path)
                )
            time.sleep(normalized["poll_interval_s"])

    def probe(self, record: HostRecord) -> bool:
        if record.pid <= 0 or not self._pid_probe(record.pid):
            return False
        port = record.data.get("port")
        if not (isinstance(port, int) and 0 < port < 65536):
            return False
        path = str(record.data.get("health_path") or self.health_path)
        if self._health_probe(port, path, DEFAULT_HEALTH_TIMEOUT_S):
            return True
        # The HTTP health route can time out for a few seconds while the game thread
        # is busy (PIE/map load). A live process that still owns a matching instance
        # file must not be treated as dead: HostManager.sweep() would otherwise stop
        # the owned Editor mid-Flow.
        alive, _stale = self._read_instances()
        return any(
            item.get("pid") == record.pid and item.get("port") == port
            for item in alive
        )

    def attach(self, record: HostRecord) -> dict[str, Any]:
        data = dict(record.data)
        data.update(
            {
                "kind": self.host_kind,
                "key": record.key,
                "host_id": record.id,
                "ownership": record.ownership,
                "pid": record.pid,
            }
        )
        return data

    def stop(self, record: HostRecord) -> None:
        if record.ownership == HOST_OWNERSHIP_EXTERNAL:
            self.detach(record)
            return
        pids: list[int] = []
        for value in (record.pid, record.data.get("launched_pid")):
            if isinstance(value, int) and value > 0 and value not in pids:
                pids.append(value)
        expected = str(
            record.data.get("executable")
            or (record.data.get("command") or [""])[0]
        )
        timeout_s = _number(
            record.data.get("stop_timeout_s"), DEFAULT_STOP_TIMEOUT_S
        )
        errors: list[str] = []
        for pid in pids:
            if not self._pid_probe(pid):
                continue
            try:
                self._process_stopper(pid, expected, timeout_s)
            except Exception as error:
                errors.append(f"pid {pid}: {error}")
        if errors:
            raise HostError("failed to stop owned editor: " + "; ".join(errors))

    def detach(self, record: HostRecord) -> None:
        """Drop the bookkeeping view; the external editor remains under its owner."""
        return None

    def pre_stop(self, record: HostRecord) -> str | tuple[str, bool] | None:
        """Bridge-supplied dirty-safe close guard for owned editors.

        The bridge adapter owns the facts (change journal / dirty packages). This
        driver only normalizes the result: a reason keeps the record, and
        ``(reason, True)`` marks a permanent handoff that automatic sweeps skip.
        """
        if record.ownership == HOST_OWNERSHIP_EXTERNAL:
            return None
        if not self._enable_dirty_guard or self._dirty_guard is None:
            return None
        result = self._dirty_guard(record)
        if isinstance(result, tuple) and len(result) == 2:
            reason, permanent = result
            return (str(reason), bool(permanent)) if reason else None
        return result

    def inspect_instances(self) -> dict[str, Any]:
        alive, stale = self._read_instances()
        discovery = self.discover(
            self.default_key(),
            self.default_spec() if alive else {},
        )
        return {
            "project_root": str(self.project_root),
            "uproject": str(self.uproject),
            "engine_root": str(self.engine_root),
            "host_key": self.default_key(),
            "registry_dir": str(self.project_root / ".flowwright" / "hosts"),
            "counts": {"alive": len(alive), "stale": len(stale)},
            "instances": {
                "alive": [_public(item) for item in alive],
                "stale": [_public(item) for item in stale],
            },
            "discovery": None
            if discovery is None
            else {
                "pid": discovery.pid,
                "adoptable": discovery.adoptable,
                "reason": discovery.reason,
                "data": _public_mapping(discovery.data),
            },
        }

    def _normalize_spec(self, spec: Mapping[str, Any] | None) -> dict[str, Any]:
        raw = dict(spec or {})
        unknown = set(raw) - _SPEC_KEYS
        if unknown:
            raise HostError(f"unknown Unreal host spec key(s): {sorted(unknown)!r}")
        mode = raw.get("mode", "editor")
        if mode not in _VALID_MODES:
            raise HostError(f"Unreal host spec.mode must be one of {sorted(_VALID_MODES)}")
        map_name = raw.get("map", "")
        if not isinstance(map_name, str):
            raise HostError("Unreal host spec.map must be a string")
        extra_args = raw.get("extra_args", [])
        if (
            not isinstance(extra_args, (list, tuple))
            or any(not isinstance(item, str) for item in extra_args)
        ):
            raise HostError("Unreal host spec.extra_args must be a list of strings")
        allow_launch = raw.get("allow_launch", False)
        if not isinstance(allow_launch, bool):
            raise HostError("Unreal host spec.allow_launch must be a boolean")
        editor_exe = raw.get("editor_exe")
        if editor_exe is not None and (not isinstance(editor_exe, str) or not editor_exe):
            raise HostError("Unreal host spec.editor_exe must be a non-empty string")
        raw_slot = raw.get("slot", "")
        if raw_slot is None:
            raw_slot = ""
        if not isinstance(raw_slot, str):
            raise HostError("Unreal host spec.slot must be a string")
        return {
            "mode": str(mode),
            "map": map_name.strip(),
            "extra_args": [str(item) for item in extra_args],
            "allow_launch": allow_launch,
            "editor_exe": editor_exe,
            "slot": raw_slot.strip(),
            "startup_timeout_s": _positive_number(
                raw.get("startup_timeout_s"), DEFAULT_STARTUP_TIMEOUT_S, "startup_timeout_s"
            ),
            "poll_interval_s": _positive_number(
                raw.get("poll_interval_s"), DEFAULT_POLL_INTERVAL_S, "poll_interval_s"
            ),
            "stop_timeout_s": _positive_number(
                raw.get("stop_timeout_s"), DEFAULT_STOP_TIMEOUT_S, "stop_timeout_s"
            ),
        }

    def _resolve_editor_executable(self, spec: Mapping[str, Any]) -> Path:
        if spec.get("editor_exe"):
            path = Path(str(spec["editor_exe"])).expanduser()
            if not path.is_absolute():
                path = self.project_root / path
            path = path.resolve()
            if not path.is_file():
                raise HostError(f"configured editor executable does not exist: {path}")
            return path
        candidates = editor_executable_candidates(self.project_root, self.engine_root)
        for candidate in candidates:
            if candidate.is_file():
                return candidate
        raise HostError(
            "cannot find UnrealEditor executable under "
            f"{self.engine_root / 'Engine' / 'Binaries' / 'Win64'}"
        )

    def _read_instances(self) -> tuple[list[dict[str, Any]], list[dict[str, Any]]]:
        directory = self.project_root.joinpath(*self.instance_subdir)
        if not directory.is_dir():
            return [], []
        now = self._utcnow()
        alive: list[dict[str, Any]] = []
        stale: list[dict[str, Any]] = []
        for path in sorted(directory.glob(self.instance_glob)):
            try:
                data = json.loads(path.read_text(encoding="utf-8"))
            except (OSError, ValueError):
                continue
            if not isinstance(data, dict):
                continue
            if _normalized_path(data.get("projectPath") or "") != _normalized_path(
                self.uproject
            ):
                continue
            try:
                pid = int(data.get("pid"))
                port = int(data.get("port"))
            except (TypeError, ValueError):
                continue
            if pid <= 0 or not (0 < port < 65536):
                continue
            heartbeat = _parse_utc(data.get("heartbeatUtc"))
            age = (now - heartbeat).total_seconds() if heartbeat is not None else None
            item = dict(data)
            item["pid"] = pid
            item["port"] = port
            item["_path"] = str(path)
            item["_heartbeat_age_s"] = None if age is None else round(age, 3)
            if age is not None and age > INSTANCE_HARD_TTL_S:
                stale.append(item)
                continue
            if self._pid_probe(pid):
                alive.append(item)
            else:
                stale.append(item)
        by_port: dict[int, dict[str, Any]] = {}
        for item in alive:
            previous = by_port.get(item["port"])
            if previous is None or str(item.get("heartbeatUtc") or "") > str(
                previous.get("heartbeatUtc") or ""
            ):
                by_port[item["port"]] = item
        unique_alive = sorted(
            by_port.values(), key=lambda item: (item["port"], item["pid"])
        )
        return unique_alive, stale

    def _cleanup_failed_launch(
        self,
        launched_pid: int,
        expected_executable: str,
        normalized: Mapping[str, Any],
    ) -> None:
        if not self._pid_probe(launched_pid):
            return
        try:
            self._process_stopper(
                launched_pid,
                expected_executable,
                normalized["stop_timeout_s"],
            )
        except Exception:
            pass


def default_project_root(start: Path | str | None = None) -> Path:
    current = Path(start).expanduser().resolve() if start is not None else Path.cwd().resolve()
    if current.is_file():
        current = current.parent
    for candidate in (current, *current.parents):
        if any(candidate.glob("*.uproject")):
            return candidate
    raise HostError(
        "cannot find Unreal project root (*.uproject) from "
        f"{current}; pass target.project_root explicitly"
    )


def _find_uproject(project_root: Path) -> Path:
    projects = sorted(project_root.glob("*.uproject"))
    if not projects:
        raise HostError(f"no .uproject found under {project_root}")
    if len(projects) > 1:
        raise HostError(
            f"multiple .uproject files found under {project_root}: "
            f"{[path.name for path in projects]}"
        )
    return projects[0]


def resolve_engine_root(
    project_root: Path,
    uproject: Path,
    *,
    env_vars: Iterable[str] | None = None,
) -> Path:
    for variable in (
        tuple(env_vars)
        if env_vars is not None
        else ("FLOWWRIGHT_UE_ENGINE_ROOT", "UE_ENGINE_ROOT")
    ):
        value = os.environ.get(variable)
        if value:
            path = Path(value).expanduser().resolve()
            if (path / "Engine" / "Binaries" / "Win64").is_dir():
                return path
            raise HostError(f"{variable} does not point to a UE engine root: {path}")

    props = project_root / "Intermediate" / "ProjectFiles" / "UECommon.props"
    if props.is_file():
        text = props.read_text(encoding="utf-8", errors="replace")
        match = re.search(r"<BuildBatchScript>(.*?)</BuildBatchScript>", text)
        if match:
            build_bat = Path(match.group(1).strip())
            if len(build_bat.parents) >= 4:
                candidate = build_bat.parents[3].resolve()
                if (candidate / "Engine").is_dir():
                    return candidate

    association = ""
    try:
        document = json.loads(uproject.read_text(encoding="utf-8"))
        association = str(document.get("EngineAssociation") or "")
    except (OSError, ValueError):
        pass
    try:
        if winreg is None:
            raise OSError("Windows registry unavailable")
        with winreg.OpenKey(
            winreg.HKEY_CURRENT_USER, r"Software\Epic Games\Unreal Engine\Builds"
        ) as key:
            values: list[tuple[str, str]] = []
            index = 0
            while True:
                try:
                    name, value, _kind = winreg.EnumValue(key, index)
                except OSError:
                    break
                values.append((str(name), str(value)))
                index += 1
        for name, value in values:
            if association and name.casefold() == association.casefold():
                candidate = Path(value).expanduser().resolve()
                if (candidate / "Engine").is_dir():
                    return candidate
        if len(values) == 1:
            candidate = Path(values[0][1]).expanduser().resolve()
            if (candidate / "Engine").is_dir():
                return candidate
    except OSError:
        pass
    raise HostError(
        "cannot resolve UE engine root from UECommon.props, environment, or HKCU builds"
    )


def editor_executable_candidates(
    project_root: Path, engine_root: Path
) -> list[Path]:
    binaries = engine_root / "Engine" / "Binaries" / "Win64"
    development = binaries / "UnrealEditor.exe"
    # 项目当前以 Development 为唯一验证配置（2026-12-24 主人明确“不要搞 DebugGame 校验”）。
    # DebugGame 可执行文件仍留在引擎 Binaries 里，但项目 Binaries 下的 DebugGame DLL 往往比
    # 当前源码旧；优先/默认走 Development，避免拉起一个缺新工具的旧 DebugGame 编辑器。
    debuggame = binaries / "UnrealEditor-Win64-DebugGame.exe"
    return [development, debuggame]


def editor_host_key(project_root: Path | str) -> str:
    canonical = _normalized_path(Path(project_root).expanduser().resolve())
    digest = hashlib.sha256(canonical.encode("utf-8")).hexdigest()[:16]
    return f"ue-editor:{digest}"


def editor_slot_name(slot: int) -> str:
    if slot < 0:
        raise HostError("pool slot index must be non-negative")
    return f"slot-{slot}"


def editor_slot_key(project_root: Path | str, slot: int = 0) -> str:
    base = editor_host_key(project_root)
    if slot == 0:
        return base
    return f"{base}:{editor_slot_name(slot)}"


def create_project_host_manager(
    project_root: Path | str | None = None,
    *,
    driver: AgentBridgeHostDriver | None = None,
    **manager_options: Any,
) -> HostManager:
    root = Path(project_root).expanduser().resolve() if project_root else default_project_root()
    resolved_driver = driver or AgentBridgeHostDriver(root)
    return HostManager.for_scope(
        "project",
        resolved_driver,
        project_root=root,
        **manager_options,
    )


def _instance_for_launch(
    alive: list[dict[str, Any]],
    launched_pid: int,
    preexisting: set[tuple[int, int]],
) -> dict[str, Any] | None:
    for item in alive:
        if item["pid"] == launched_pid:
            return item
    new_items = [
        item
        for item in alive
        if (item["pid"], item["port"]) not in preexisting
    ]
    if len(new_items) == 1:
        return new_items[0]
    return None


def pid_alive(pid: int) -> bool:
    pid = int(pid)
    if pid <= 0:
        return False
    if os.name != "nt":
        try:
            os.kill(pid, 0)
        except ProcessLookupError:
            return False
        except PermissionError:
            return True
        except OSError:
            return False
        return True
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    handle = kernel32.OpenProcess(_PROCESS_QUERY_LIMITED_INFORMATION, False, pid)
    if not handle:
        error = ctypes.get_last_error()
        return error == 5
    try:
        code = ctypes.c_ulong()
        if not kernel32.GetExitCodeProcess(handle, ctypes.byref(code)):
            return True
        return code.value == _STILL_ACTIVE
    finally:
        kernel32.CloseHandle(handle)


def _process_image(pid: int) -> str | None:
    if os.name != "nt":
        return None
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    handle = kernel32.OpenProcess(_PROCESS_QUERY_LIMITED_INFORMATION, False, int(pid))
    if not handle:
        return None
    try:
        buffer = ctypes.create_unicode_buffer(32768)
        size = ctypes.c_ulong(len(buffer))
        if not kernel32.QueryFullProcessImageNameW(
            handle, 0, buffer, ctypes.byref(size)
        ):
            return None
        return buffer.value
    finally:
        kernel32.CloseHandle(handle)


def _stop_owned_pid(pid: int, expected_executable: str, timeout_s: float) -> None:
    if not pid_alive(pid):
        return
    expected_name = Path(expected_executable).name.casefold()
    if os.name == "nt":
        image = _process_image(pid)
        if image is None:
            raise HostError(
                f"cannot verify process image for owned pid {pid}; refusing to stop it"
            )
        actual_name = Path(image).name.casefold()
        if actual_name != expected_name and not actual_name.startswith("unrealeditor"):
            raise HostError(
                f"refusing to stop pid {pid}: image {Path(image).name!r} "
                f"does not match {expected_name!r}"
            )
        _taskkill(pid, force=False)
        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            if not pid_alive(pid):
                return
            time.sleep(0.2)
        if pid_alive(pid):
            current = _process_image(pid)
            if current is not None and Path(current).name.casefold() == actual_name:
                _taskkill(pid, force=True)
            deadline = time.monotonic() + 10.0
            while time.monotonic() < deadline:
                if not pid_alive(pid):
                    return
                time.sleep(0.2)
        if pid_alive(pid):
            raise HostError(f"owned editor pid {pid} did not exit")
        return
    import signal

    try:
        os.kill(pid, signal.SIGTERM)
    except ProcessLookupError:
        return
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        if not pid_alive(pid):
            return
        time.sleep(0.2)
    try:
        os.kill(pid, signal.SIGKILL)
    except ProcessLookupError:
        return


def _taskkill(pid: int, *, force: bool) -> None:
    command = ["taskkill", "/PID", str(pid), "/T"]
    if force:
        command.append("/F")
    subprocess.run(
        command,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        timeout=15,
        check=False,
    )


def probe_health(port: int, path: str = DEFAULT_HEALTH_PATH, timeout_s: float = 2.0) -> bool:
    if not (0 < port < 65536):
        return False
    if not path.startswith("/"):
        path = "/" + path
    url = f"http://127.0.0.1:{port}{path}"
    try:
        with urllib.request.urlopen(url, timeout=timeout_s) as response:
            payload = json.loads(response.read().decode("utf-8"))
        return bool(isinstance(payload, dict) and payload.get("ok"))
    except Exception:
        return False


def _launch_detached_process(
    command: tuple[str, ...], project_root: Path, log_path: Path
) -> _LaunchedProcess:
    log_path.parent.mkdir(parents=True, exist_ok=True)
    with log_path.open("ab") as log:
        creationflags = 0
        if os.name == "nt":
            creationflags = subprocess.CREATE_NEW_PROCESS_GROUP
        process = subprocess.Popen(
            list(command),
            cwd=str(project_root),
            stdin=subprocess.DEVNULL,
            stdout=log,
            stderr=subprocess.STDOUT,
            creationflags=creationflags,
        )
    return _LaunchedProcess(process.pid, process.poll)


def _parse_utc(value: Any) -> datetime.datetime | None:
    if not isinstance(value, str) or not value.strip():
        return None
    cleaned = value.strip()
    if cleaned.endswith("Z"):
        cleaned = cleaned[:-1] + "+00:00"
    try:
        parsed = datetime.datetime.fromisoformat(cleaned)
    except ValueError:
        return None
    if parsed.tzinfo is None:
        parsed = parsed.replace(tzinfo=datetime.timezone.utc)
    return parsed.astimezone(datetime.timezone.utc)


def _normalized_path(value: Path | str) -> str:
    return str(Path(value).expanduser().resolve()).replace("\\", "/").casefold()


def _positive_number(value: Any, default: float, name: str) -> float:
    if value is None:
        return float(default)
    if isinstance(value, bool) or not isinstance(value, (int, float)) or value <= 0:
        raise HostError(f"Unreal host spec.{name} must be positive")
    return float(value)


def _number(value: Any, default: float) -> float:
    if isinstance(value, bool) or not isinstance(value, (int, float)) or value <= 0:
        return float(default)
    return float(value)


def _public(instance: Mapping[str, Any]) -> dict[str, Any]:
    return {
        key: value for key, value in instance.items() if not key.startswith("_")
    } | {
        key: value for key, value in instance.items() if key == "_heartbeat_age_s"
    }


def _public_mapping(value: Mapping[str, Any]) -> dict[str, Any]:
    result = dict(value)
    if isinstance(result.get("instances"), list):
        result["instances"] = [_public(item) for item in result["instances"]]
    if isinstance(result.get("instance"), Mapping):
        result["instance"] = _public(result["instance"])
    return result


def _tail(path: Path, limit: int = 2000) -> str:
    if not path.is_file():
        return ""
    try:
        text = path.read_text(encoding="utf-8", errors="replace").strip()
    except OSError:
        return ""
    if not text:
        return ""
    return "\n" + text[-limit:]


def main(argv: Iterable[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Read-only Unreal Editor HostDriver status"
    )
    parser.add_argument("--project-root", default=None)
    parser.add_argument("--engine-root", default=None)
    parser.add_argument("--map", default="")
    parser.add_argument("--headless", action="store_true")
    args = parser.parse_args(list(argv) if argv is not None else None)
    driver = AgentBridgeHostDriver(
        args.project_root,
        engine_root=args.engine_root,
    )
    spec = driver.default_spec(
        mode="headless" if args.headless else "editor",
        map=args.map,
    )
    status = driver.inspect_instances()
    stale = status["instances"]["stale"]
    status["instances"]["stale_count"] = len(stale)
    status["instances"]["stale"] = sorted(
        stale,
        key=lambda item: str(item.get("heartbeatUtc") or ""),
        reverse=True,
    )[:5]
    try:
        plan = driver.plan_start(driver.default_key(), spec)
        status["planned_command"] = list(plan.command)
        status["fingerprint"] = driver.fingerprint(spec)
    except HostError as error:
        status["planned_command_error"] = str(error)
    print(json.dumps(status, indent=2, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
