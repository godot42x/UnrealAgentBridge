"""Unreal warm editor pool status, manual sweep and background idle reaper.

The registry itself lives in Flowwright's HostManager (``.flowwright/hosts/hosts.json``).
This module adds the project-facing pool view and the background maintenance loop that
evicts idle, E2E-owned editors even when no further Flow runs. External editors and
instances handed off to a human because of unsaved user edits are never evicted.
"""

from __future__ import annotations

import argparse
import datetime
import importlib
import json
import os
import subprocess
import sys
import time
from pathlib import Path
from typing import Any, Callable, Iterable, Mapping

from flowwright.hosting import (
    HOST_OWNERSHIP_EXTERNAL,
    HOST_OWNERSHIP_OWNED,
    HostManager,
    HostRecord,
)

if __package__ in (None, ""):
    # Allow the generated reaper command to execute this file directly even when the
    # package is used from a source checkout without an editable install.
    sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
    from agent_bridge_flowwright.host import (
        create_project_host_manager,
        default_project_root,
        pid_alive,
    )
else:
    from .host import (
        create_project_host_manager,
        default_project_root,
        pid_alive,
    )

POOL_SCHEMA = "agent-bridge.pool/v1"
DEFAULT_IDLE_TTL_S = 480.0
DEFAULT_REAPER_INTERVAL_S = 30.0
DEFAULT_REAPER_WAIT_S = 1.0
REAPER_STATE_FILE = "reaper.json"


def _utc_iso(unix_s: float | None) -> str | None:
    if unix_s is None:
        return None
    return datetime.datetime.fromtimestamp(
        float(unix_s), tz=datetime.timezone.utc
    ).isoformat().replace("+00:00", "Z")


def _lease_active(record: HostRecord, now: float) -> bool:
    if record.lease_token is None:
        return False
    if record.lease_expires_at is None:
        return True
    return record.lease_expires_at > now


def _entry(record: HostRecord, *, now: float) -> dict[str, Any]:
    leased = _lease_active(record, now)
    idle_deadline = None
    if not leased and record.state == "ready":
        idle_deadline = record.last_used_at + record.idle_ttl_s
    reason = record.keep_reason
    return {
        "key": record.key,
        "slot": str(record.data.get("slot") or ""),
        "pid": record.pid,
        "state": record.state,
        "ownership": record.ownership,
        "owned": record.ownership == HOST_OWNERSHIP_OWNED,
        "external": record.ownership == HOST_OWNERSHIP_EXTERNAL,
        "leased": leased,
        "lease_owner": record.lease_owner,
        "lease_expires_at": record.lease_expires_at,
        "last_used_at": record.last_used_at,
        "last_used_at_utc": _utc_iso(record.last_used_at),
        "idle_ttl_s": record.idle_ttl_s,
        "idle_deadline_unix": idle_deadline,
        "idle_deadline_utc": _utc_iso(idle_deadline),
        "expires_in_s": (
            None if idle_deadline is None else round(max(0.0, idle_deadline - now), 3)
        ),
        "keep_reason": reason,
        "keep_permanent": record.keep_permanent,
        "handed_off_to_human": bool(
            record.keep_permanent and "handed off to human" in reason.lower()
        ),
        "endpoint": str(record.data.get("endpoint") or ""),
        "port": record.data.get("port"),
        "mode": str(record.data.get("mode") or ""),
    }


def _resolve_manager(
    root: Path,
    manager: HostManager | None,
    driver_factory: Callable[[Path], Any] | None,
) -> HostManager:
    if manager is not None:
        return manager
    if driver_factory is None:
        return create_project_host_manager(root, auto_renew=False)
    return create_project_host_manager(
        root, driver=driver_factory(root), auto_renew=False
    )


def _driver_factory_from_spec(
    module_name: str | None,
    class_name: str | None,
    import_path: str | None,
) -> Callable[[Path], Any] | None:
    if not module_name and not class_name:
        return None
    if not module_name or not class_name:
        raise ValueError("--driver-module and --driver-class must be passed together")
    if import_path:
        resolved = str(Path(import_path).expanduser().resolve())
        if resolved not in sys.path:
            sys.path.insert(0, resolved)
    module = importlib.import_module(module_name)
    driver_class = getattr(module, class_name)
    return lambda root: driver_class(root)


def pool_status(
    project_root: Path | str | None = None,
    *,
    manager: HostManager | None = None,
    driver_factory: Callable[[Path], Any] | None = None,
    capacity: int | None = None,
    now: float | None = None,
) -> dict[str, Any]:
    root = (
        Path(project_root).expanduser().resolve()
        if project_root is not None
        else default_project_root()
    )
    manager = _resolve_manager(root, manager, driver_factory)
    current = time.time() if now is None else float(now)
    records = sorted(
        manager.records(),
        key=lambda item: (str(item.data.get("slot") or ""), item.key),
    )
    entries = [_entry(record, now=current) for record in records]
    return {
        "schema": POOL_SCHEMA,
        "project_root": str(root),
        "registry_dir": str(manager.directory),
        "generated_at": current,
        "generated_at_utc": _utc_iso(current),
        "capacity": capacity,
        "count": len(entries),
        "leased_count": sum(1 for item in entries if item["leased"]),
        "idle_count": sum(1 for item in entries if not item["leased"]),
        "handed_off_count": sum(1 for item in entries if item["handed_off_to_human"]),
        "entries": entries,
    }


def sweep_pool(
    project_root: Path | str | None = None,
    *,
    manager: HostManager | None = None,
    driver_factory: Callable[[Path], Any] | None = None,
    capacity: int | None = None,
    now: float | None = None,
) -> dict[str, Any]:
    root = (
        Path(project_root).expanduser().resolve()
        if project_root is not None
        else default_project_root()
    )
    manager = _resolve_manager(root, manager, driver_factory)
    stopped_records = manager.sweep(now=now)
    status = pool_status(root, manager=manager, capacity=capacity, now=now)
    status["stopped"] = [
        {
            "key": record.key,
            "pid": record.pid,
            "slot": str(record.data.get("slot") or ""),
            "ownership": record.ownership,
        }
        for record in stopped_records
    ]
    status["stopped_count"] = len(stopped_records)
    return status


def _reaper_state_path(project_root: Path) -> Path:
    return project_root / ".flowwright" / "hosts" / REAPER_STATE_FILE


def _read_reaper_state(project_root: Path) -> dict[str, Any]:
    path = _reaper_state_path(project_root)
    try:
        value = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return {}
    return value if isinstance(value, dict) else {}


def _write_reaper_state(project_root: Path, document: Mapping[str, Any]) -> None:
    path = _reaper_state_path(project_root)
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_suffix(".tmp")
    temporary.write_text(
        json.dumps(dict(document), indent=2, ensure_ascii=False) + "\n",
        encoding="utf-8",
    )
    os.replace(temporary, path)


def _clear_reaper_state(project_root: Path, pid: int) -> None:
    state = _read_reaper_state(project_root)
    try:
        if int(state.get("pid", 0)) != int(pid):
            return
    except (TypeError, ValueError):
        return
    try:
        _reaper_state_path(project_root).unlink()
    except OSError:
        pass


def _spawn_reaper_process(command: list[str], project_root: Path) -> subprocess.Popen:
    kwargs: dict[str, Any] = {
        "cwd": str(Path(__file__).resolve().parent),
        "stdin": subprocess.DEVNULL,
        "stdout": subprocess.DEVNULL,
        "stderr": subprocess.DEVNULL,
    }
    if os.name == "nt":
        kwargs["creationflags"] = (
            subprocess.CREATE_NEW_PROCESS_GROUP | subprocess.DETACHED_PROCESS
        )
    else:
        kwargs["start_new_session"] = True
    return subprocess.Popen(command, **kwargs)


def ensure_background_reaper(
    project_root: Path | str | None = None,
    *,
    interval_s: float = DEFAULT_REAPER_INTERVAL_S,
    spawn: Callable[[list[str], Path], Any] | None = None,
    driver_module: str | None = None,
    driver_class: str | None = None,
    driver_path: str | None = None,
) -> dict[str, Any]:
    root = (
        Path(project_root).expanduser().resolve()
        if project_root is not None
        else default_project_root()
    )
    interval_s = max(0.1, float(interval_s))
    state = _read_reaper_state(root)
    try:
        existing_pid = int(state.get("pid", 0))
    except (TypeError, ValueError):
        existing_pid = 0
    if existing_pid > 0 and pid_alive(existing_pid):
        return {"started": False, "alreadyRunning": True, "pid": existing_pid, "interval_s": interval_s}
    command = [
        sys.executable,
        str(Path(__file__).resolve()),
        "reap-loop",
        "--project-root",
        str(root),
        "--interval",
        str(interval_s),
    ]
    if driver_module:
        command.extend(["--driver-module", driver_module])
    if driver_class:
        command.extend(["--driver-class", driver_class])
    if driver_path:
        command.extend(["--driver-path", driver_path])
    launcher = spawn or _spawn_reaper_process
    process = launcher(command, root)
    pid = int(getattr(process, "pid", 0) or 0)
    started = time.time()
    if pid > 0:
        try:
            _write_reaper_state(
                root,
                {
                    "pid": pid,
                    "interval_s": interval_s,
                    "started_at": started,
                    "started_at_utc": _utc_iso(started),
                },
            )
        except OSError:
            pass
    return {"started": True, "alreadyRunning": False, "pid": pid, "interval_s": interval_s}


def run_reaper_loop(
    project_root: Path | str | None = None,
    *,
    interval_s: float = DEFAULT_REAPER_INTERVAL_S,
    max_iterations: int | None = None,
    stop_event: Any | None = None,
    manager: HostManager | None = None,
    driver_factory: Callable[[Path], Any] | None = None,
    sleep: Callable[[float], None] | None = None,
    clear_marker: bool = True,
) -> dict[str, Any]:
    root = (
        Path(project_root).expanduser().resolve()
        if project_root is not None
        else default_project_root()
    )
    manager = _resolve_manager(root, manager, driver_factory)
    wait = sleep or (stop_event.wait if stop_event is not None else time.sleep)
    interval_s = max(0.1, float(interval_s))
    iterations = 0
    stopped_total = 0
    executed: list[str] = []
    try:
        while True:
            if stop_event is not None and stop_event.is_set():
                break
            stopped = manager.sweep()
            iterations += 1
            stopped_total += len(stopped)
            executed.extend(str(record.pid) for record in stopped)
            if max_iterations is not None and iterations >= max_iterations:
                break
            records = manager.records()
            # Stay alive while there is an owned, not-handed-off editor that might
            # become idle; exit once only external or permanently handed-off records
            # remain (those are never auto-evicted).
            if not any(
                record.ownership == HOST_OWNERSHIP_OWNED and not record.keep_permanent
                for record in records
            ):
                break
            if stop_event is not None:
                if stop_event.wait(interval_s):
                    break
            else:
                wait(interval_s)
    finally:
        if clear_marker:
            _clear_reaper_state(root, os.getpid())
    return {
        "iterations": iterations,
        "stopped_count": stopped_total,
        "stopped_pids": executed,
        "project_root": str(root),
    }


def _parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Unreal warm editor pool status / manual sweep / background reaper"
    )
    sub = parser.add_subparsers(dest="command", required=True)
    for name, help_text in (
        ("status", "Show warm pool entries"),
        ("sweep", "Run one idle/expired maintenance pass"),
        ("reap-loop", "Internal background maintenance loop"),
    ):
        command = sub.add_parser(name, help=help_text)
        command.add_argument("--project-root", default=None)
        command.add_argument("--capacity", type=int, default=None)
        command.add_argument("--driver-module", default=None)
        command.add_argument("--driver-class", default=None)
        command.add_argument("--driver-path", default=None)
        if name == "reap-loop":
            command.add_argument("--interval", type=float, default=DEFAULT_REAPER_INTERVAL_S)
            command.add_argument("--max-iterations", type=int, default=None)
            command.add_argument("--no-clear-marker", action="store_true")
    return parser


def main(
    argv: Iterable[str] | None = None,
    *,
    driver_factory: Callable[[Path], Any] | None = None,
) -> int:
    args = _parser().parse_args(list(argv) if argv is not None else None)
    factory = driver_factory or _driver_factory_from_spec(
        args.driver_module, args.driver_class, args.driver_path
    )
    if args.command == "status":
        result = pool_status(
            args.project_root, capacity=args.capacity, driver_factory=factory
        )
    elif args.command == "sweep":
        result = sweep_pool(
            args.project_root, capacity=args.capacity, driver_factory=factory
        )
    else:
        result = run_reaper_loop(
            args.project_root,
            interval_s=args.interval,
            max_iterations=args.max_iterations,
            driver_factory=factory,
            clear_marker=not args.no_clear_marker,
        )
    print(json.dumps(result, indent=2, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
