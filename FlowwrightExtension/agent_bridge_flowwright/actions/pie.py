"""PIE lifecycle, reflection and runtime observation Actions."""

from __future__ import annotations

import json
import time
from pathlib import Path
from typing import Any

from flowwright.actions import ActionContext
from flowwright.errors import ActionError, ActionTimeout

from .common import (
    _bool_arg,
    _clean_name,
    _live_call,
    _live_reflect,
    _number_arg,
    _session_dict,
    _sleep,
)

def pie_state(context: ActionContext, args: dict[str, Any]) -> dict[str, Any]:
    return _live_call(context, "pie_state", {})


def _wait_pie_state(
    context: ActionContext,
    predicate: Any,
    *,
    wait_s: float,
    poll_s: float,
    description: str,
    on_timeout: str = "action_timeout",
) -> dict[str, Any]:
    started = time.monotonic()
    last: dict[str, Any] | None = None
    while True:
        context.check_active()
        last = _live_call(context, "pie_state", {})
        if predicate(last):
            last = dict(last)
            last["waited_s"] = round(time.monotonic() - started, 3)
            return last
        elapsed = time.monotonic() - started
        if elapsed >= wait_s:
            summary = {
                key: last.get(key)
                for key in ("pieRunning", "pieActive", "pieQueued", "worldReady", "ready", "map", "gameMode")
            }
            detail = (
                f"{context.pointer}: {description} 超时（{wait_s:g}s）；最后状态={json.dumps(summary, ensure_ascii=False)}"
            )
            if on_timeout == "action_timeout":
                raise ActionTimeout(detail)
            raise ActionError(on_timeout, detail)
        _sleep(context, min(poll_s, max(0.0, wait_s - elapsed)))


def pie_start(context: ActionContext, args: dict[str, Any]) -> dict[str, Any]:
    wait_s = _number_arg(args, "wait_s", 60.0, minimum=0.1, maximum=900.0)
    poll_ms = _number_arg(args, "poll_ms", 500.0, minimum=50.0, maximum=10000.0)
    reuse = _bool_arg(args, "reuse", False)

    initial = _live_call(context, "pie_state", {})
    if initial.get("pieRunning"):
        if reuse:
            final = _wait_pie_state(
                context,
                lambda state: bool(state.get("ready")),
                wait_s=wait_s,
                poll_s=poll_ms / 1000.0,
                description="复用现有 PIE 会话就绪",
            )
            final["reused"] = True
            final["requested"] = False
            return final
        raise ActionError(
            "environment",
            f"{context.pointer}: 已有 PIE 会话在运行或排队（running={initial.get('pieRunning')} "
            f"ready={initial.get('ready')} map={initial.get('map')!r}）；先 ue.pie.stop，或显式传 reuse=true。",
        )

    start_args: dict[str, Any] = {}
    for key in ("map", "start_location", "start_rotation"):
        if key in args:
            start_args[key] = args[key]
    response = _live_call(context, "pie_start", start_args, timeout_s=60.0)
    final = _wait_pie_state(
        context,
        lambda state: bool(state.get("ready")),
        wait_s=wait_s,
        poll_s=poll_ms / 1000.0,
        description="PIE 启动并 spawn 玩家",
    )
    final["requested"] = bool(response.get("requested", True))
    final["reused"] = False
    return final


def pie_stop(context: ActionContext, args: dict[str, Any]) -> dict[str, Any]:
    wait_s = _number_arg(args, "wait_s", 20.0, minimum=0.1, maximum=300.0)
    poll_ms = _number_arg(args, "poll_ms", 250.0, minimum=50.0, maximum=5000.0)
    response = _live_call(context, "pie_stop", {}, timeout_s=30.0)
    if not response.get("wasRunning"):
        return {
            "ok": True,
            "backend": "live",
            "tool": "pie_stop",
            "stopped": False,
            "pieRunning": False,
            "waited_s": 0.0,
        }
    final = _wait_pie_state(
        context,
        lambda state: not bool(state.get("pieRunning")),
        wait_s=wait_s,
        poll_s=poll_ms / 1000.0,
        description="PIE 停止",
    )
    final["stopped"] = True
    return final


def pie_actors(context: ActionContext, args: dict[str, Any]) -> dict[str, Any]:
    payload: dict[str, Any] = {}
    for key in ("class", "name", "label", "tag", "near", "radius", "props", "limit"):
        if key in args:
            payload[key] = args[key]
    return _live_call(context, "game_actors", payload, timeout_s=60.0)


def pie_object(context: ActionContext, args: dict[str, Any]) -> dict[str, Any]:
    actor = args.get("actor")
    if not isinstance(actor, str) or not actor.strip():
        raise ActionError("environment", "ue.pie.object 需要非空 actor")
    payload: dict[str, Any] = {"actor": actor.strip()}
    if "props" in args:
        payload["props"] = args["props"]
    return _live_call(context, "game_object", payload, timeout_s=60.0)


def pie_exec(context: ActionContext, args: dict[str, Any]) -> dict[str, Any]:
    cmd = args.get("cmd")
    if not isinstance(cmd, str) or not cmd.strip():
        raise ActionError("environment", "ue.pie.exec 需要非空 cmd")
    return _live_call(context, "game_exec", {"cmd": cmd.strip()}, timeout_s=60.0)


def pie_trace(context: ActionContext, args: dict[str, Any]) -> dict[str, Any]:
    channel = args.get("channel", "weapon")
    if not isinstance(channel, str) or not channel.strip():
        raise ActionError("environment", "ue.pie.trace channel 必须是非空字符串")
    payload: dict[str, Any] = {}
    for key in (
        "start",
        "rotation",
        "end",
        "direction",
        "distance",
        "channel",
        "profile",
        "ignore_pawn",
        "ignore_actors",
        "player",
    ):
        if key in args:
            payload[key] = args[key]
    return _live_call(context, "game_trace", payload, timeout_s=30.0)


def pie_screenshot(context: ActionContext, args: dict[str, Any]) -> dict[str, Any]:
    session = _session_dict(context)
    project_root = Path(session["project_root"])
    artifacts_dir = (
        Path(context.artifacts).resolve()
        if context.artifacts is not None
        else (project_root / "Saved" / "FlowwrightArtifacts").resolve()
    )
    artifacts_dir.mkdir(parents=True, exist_ok=True)

    raw_path = args.get("path")
    name = args.get("name")
    role = args.get("role", "screenshot")
    if not isinstance(role, str) or not role.strip():
        raise ActionError("environment", "ue.pie.screenshot role 必须是非空字符串")
    label = args.get("label", "")
    if not isinstance(label, str):
        raise ActionError("environment", "ue.pie.screenshot label 必须是字符串")
    if isinstance(raw_path, str) and raw_path.strip():
        candidate = Path(raw_path.strip())
        target_path = candidate if candidate.is_absolute() else (artifacts_dir / candidate)
    elif isinstance(name, str) and name.strip():
        filename = name.strip()
        if not filename.lower().endswith(".png"):
            filename += ".png"
        target_path = artifacts_dir / filename
    else:
        target_path = artifacts_dir / f"pie-{time.strftime('%Y%m%d-%H%M%S')}-{time.time_ns() % 1000000:06d}.png"
    target_path = target_path.resolve()
    if context.artifacts is not None:
        try:
            target_path.relative_to(artifacts_dir)
        except ValueError as exc:
            raise ActionError(
                "environment",
                f"ue.pie.screenshot path 必须位于 artifacts 目录内: {artifacts_dir}",
            ) from exc
    target_path.parent.mkdir(parents=True, exist_ok=True)

    payload: dict[str, Any] = {"path": str(target_path)}
    for key in ("title", "x", "y", "w", "h"):
        if key in args:
            payload[key] = args[key]
    result = _live_call(context, "game_screenshot", payload, timeout_s=60.0)
    result["name"] = target_path.name
    if context.artifacts is not None:
        artifact_name = (
            name.strip()
            if isinstance(name, str) and name.strip()
            else target_path.stem
        )
        result["artifact"] = context.record_artifact(
            artifact_name,
            target_path,
            role=role.strip(),
            label=label.strip() or artifact_name,
        )
    return result


def pie_components(context: ActionContext, args: dict[str, Any]) -> dict[str, Any]:
    payload: dict[str, Any] = {}
    for key in ("actor", "player", "props", "depth"):
        if key in args:
            payload[key] = args[key]
    return _live_call(context, "game_components", payload, timeout_s=60.0)


def pie_reflect(context: ActionContext, args: dict[str, Any]) -> dict[str, Any]:
    payload: dict[str, Any] = {}
    for key in ("objectPath", "actor", "subsystem", "property", "props", "depth"):
        if key in args:
            payload[key] = args[key]
    if not any(_clean_name(payload.get(key)) for key in ("objectPath", "actor", "subsystem")):
        raise ActionError(
            "environment",
            "ue.pie.reflect 需要 objectPath、actor 或 subsystem 之一",
        )
    return _live_reflect(context, payload)


