"""Shared transport, timing and schema helpers for generic Unreal Actions."""

from __future__ import annotations

import time
from pathlib import Path
from typing import Any, Mapping

from flowwright.actions import ActionContext
from flowwright.errors import ActionError, ExecutionError

from ..bridge import WRITE_TOOLS, BridgeError, get_adapter, live_client_for_session
from ..values import clean_name as _clean_name

_EMPTY_ARGS = {
    "type": "object",
    "additionalProperties": False,
}


_RESULT_SCHEMA = {
    "type": "object",
    "additionalProperties": False,
    "required": [
        "ok",
        "is_error",
        "backend",
        "project",
        "summary",
        "text",
        "server_name",
        "server_version",
        "protocol_version",
    ],
    "properties": {
        "ok": {"type": "boolean"},
        "is_error": {"type": "boolean"},
        "backend": {"type": "string"},
        "project": {"type": "string"},
        "summary": {"type": "object"},
        "text": {"type": "string"},
        "server_name": {"type": "string"},
        "server_version": {"type": "string"},
        "protocol_version": {"type": "string"},
    },
}


_TRACE_CHANNELS = frozenset(
    {
        "weapon",
        "weapon_capsule",
        "interaction",
        "visibility",
        "camera",
        "worldstatic",
        "worlddynamic",
        "pawn",
        "physicsbody",
    }
)


_LIVE_RESULT_BASE: dict[str, Any] = {
    "ok": {"type": "boolean"},
    "backend": {"type": "string"},
    "tool": {"type": "string"},
}


def _session_dict(context: ActionContext) -> dict[str, Any]:
    session = context.session
    kind = str(session.get("kind") or "") if isinstance(session, dict) else ""
    if not isinstance(session, dict) or not (
        kind == "unreal" or kind.endswith("-agent-bridge")
    ):
        raise ExecutionError("unreal Action 需要已打开的 Unreal provider 会话")
    return session


def _live_result(properties: dict[str, Any] | None = None, required: tuple[str, ...] = ("ok", "backend")) -> dict[str, Any]:
    merged = dict(_LIVE_RESULT_BASE)
    if properties:
        merged.update(properties)
    return {"type": "object", "required": list(required), "properties": merged}


def _bool_arg(args: dict[str, Any], name: str, default: bool) -> bool:
    if name not in args:
        return default
    value = args[name]
    if not isinstance(value, bool):
        raise ActionError("environment", f"{name} 必须是布尔值")
    return value


def _number_arg(
    args: dict[str, Any],
    name: str,
    default: float,
    *,
    minimum: float | None = None,
    maximum: float | None = None,
) -> float:
    value = args.get(name, default)
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        raise ActionError("environment", f"{name} 必须是数字")
    result = float(value)
    if minimum is not None and result < minimum:
        raise ActionError("environment", f"{name} 不能小于 {minimum}")
    if maximum is not None and result > maximum:
        raise ActionError("environment", f"{name} 不能大于 {maximum}")
    return result


def _required_number_arg(
    args: dict[str, Any],
    name: str,
    *,
    minimum: float | None = None,
    maximum: float | None = None,
) -> float:
    if name not in args:
        raise ActionError("environment", f"缺少必填参数 {name}")
    value = args[name]
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        raise ActionError("environment", f"{name} 必须是数字")
    result = float(value)
    if minimum is not None and result < minimum:
        raise ActionError("environment", f"{name} 不能小于 {minimum}")
    if maximum is not None and result > maximum:
        raise ActionError("environment", f"{name} 不能大于 {maximum}")
    return result


def _sleep(context: ActionContext, seconds: float) -> None:
    deadline = time.monotonic() + max(0.0, seconds)
    if context.deadline is not None:
        deadline = min(deadline, context.deadline)
    while True:
        context.check_active()
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            return
        if context.cancel.wait(min(0.05, remaining)):
            context.check_active()


def _assert_tool_allowed(session: Mapping[str, Any], tool: str) -> None:
    """Enforce the session asset safety policy before a live bridge call."""
    policy = str(session.get("asset_policy") or "warm").strip().lower()
    if policy == "read_only" and tool in WRITE_TOOLS:
        raise ActionError(
            "environment",
            f"asset_policy=read_only 禁止写入类工具 {tool!r}；"
            "如需修改资产请显式切换 target.asset_policy（cold/warm），"
            "当前策略不承诺资产回滚",
        )


def _live_call(
    context: ActionContext,
    tool: str,
    arguments: dict[str, Any] | None = None,
    *,
    timeout_s: float = 120.0,
) -> dict[str, Any]:
    context.check_active()
    session = _session_dict(context)
    _assert_tool_allowed(session, tool)
    try:
        client = live_client_for_session(session)
    except BridgeError as exc:
        raise ActionError("environment", f"{context.pointer}: {exc}") from exc
    if client is None:
        raise ActionError(
            "environment",
            f"{context.pointer}: tool {tool} requires a live Unreal Editor session "
            "(run.target.backend='live' and HostManager adopt/launch); no live bridge client.",
        )
    try:
        result = client.call(tool, dict(arguments or {}), timeout_s=timeout_s)
    except BridgeError as exc:
        raise ActionError("environment", f"{context.pointer}: {exc}") from exc
    if not isinstance(result, dict):
        raise ActionError(
            "environment", f"{context.pointer}: bridge {tool} returned a non-object response"
        )
    if not result.get("ok"):
        message = result.get("error") or "live bridge tool returned ok=false"
        raise ActionError(
            "environment", f"{context.pointer}: bridge {tool} failed: {message}"
        )
    merged: dict[str, Any] = {"ok": True, "backend": "live", "tool": tool}
    merged.update(result.get("data") or {})
    return merged


def _readonly_call(
    context: ActionContext,
    tool: str,
    arguments: dict[str, Any] | None = None,
) -> dict[str, Any]:
    context.check_active()
    session = _session_dict(context)
    adapter = session.get("bridge_adapter")
    try:
        if adapter is None:
            adapter = get_adapter(str(session.get("bridge") or ""))
        return adapter.call_readonly(
            project_root=Path(str(session["project_root"])),
            tool=tool,
            arguments=dict(arguments or {}),
            timeout_s=60,
        )
    except (BridgeError, FileNotFoundError, ValueError) as exc:
        raise ExecutionError(str(exc)) from exc




def _live_reflect(context: ActionContext, payload: dict[str, Any]) -> dict[str, Any]:
    return _live_call(context, "game_reflect", payload, timeout_s=60.0)


def _as_int(value: Any, default: int = 0) -> int:
    if isinstance(value, bool):
        return default
    if isinstance(value, (int, float)):
        return int(value)
    return default


def _tag_name(value: Any) -> str:
    if isinstance(value, dict):
        return _clean_name(value.get("TagName") or value.get("tagName"))
    return _clean_name(value)
