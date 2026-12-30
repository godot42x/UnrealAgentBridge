"""Generic stage-evidence capture: screenshot plus runtime state document."""

from __future__ import annotations

import json
import re
from pathlib import Path
from typing import Any

from flowwright.actions import ActionContext
from flowwright.errors import ActionError

from .common import _bool_arg, _live_call, _session_dict
from .pie import pie_screenshot

_EVIDENCE_NAME_PATTERN = re.compile(r"^[A-Za-z0-9][A-Za-z0-9_.-]*$")
_DEFAULT_ROLE = "stage-evidence"


def evidence_capture(
    context: ActionContext,
    args: dict[str, Any],
    *,
    profile: dict[str, Any] | None = None,
) -> dict[str, Any]:
    profile = dict(profile or {})
    label = str(profile.get("action_label") or "ue.evidence.capture")
    session = _session_dict(context)
    if context.artifacts is None:
        raise ActionError(
            "environment",
            f"{context.pointer}: {label} 需要 run artifacts 目录",
        )
    raw_name = args.get("name")
    if not isinstance(raw_name, str) or not raw_name.strip():
        raise ActionError("environment", f"{label} name 必须是非空字符串")
    stem = raw_name.strip()
    if stem.lower().endswith(".png"):
        stem = stem[:-4]
    if not stem or not _EVIDENCE_NAME_PATTERN.fullmatch(stem):
        raise ActionError(
            "environment",
            f"{label} name 只允许字母、数字、下划线、连字符和点",
        )
    role_arg = args.get("role", _DEFAULT_ROLE)
    if not isinstance(role_arg, str) or not role_arg.strip():
        raise ActionError("environment", f"{label} role 必须是非空字符串")
    role = role_arg.strip()
    label_arg = args.get("label", stem)
    if not isinstance(label_arg, str):
        raise ActionError("environment", f"{label} label 必须是字符串")
    label = label_arg.strip() or stem
    extra_state = args.get("state", {})
    if not isinstance(extra_state, dict):
        raise ActionError("environment", f"{label} state 必须是对象")
    include_state = _bool_arg(
        args, "include_state", bool(profile.get("evidence_include_state_default", True))
    )
    include_controller = _bool_arg(args, "include_controller", False)

    shot_args: dict[str, Any] = {"name": f"{stem}.png", "role": role, "label": label}
    for key in ("title", "x", "y", "w", "h"):
        if key in args:
            shot_args[key] = args[key]
    screenshot = pie_screenshot(context, shot_args)
    pie_state = _live_call(context, "pie_state", {}) if include_state else None
    controller = None
    if include_controller:
        controller_hook = profile.get("evidence_controller")
        if callable(controller_hook):
            controller = controller_hook(context)

    root = Path(context.artifacts).resolve()
    state_path = root / f"{stem}.state.json"
    state_document: dict[str, Any] = {
        "schema": str(profile.get("evidence_schema") or "unreal.stage-evidence/v1"),
        "flow_id": context.flow_id,
        "pointer": context.pointer,
        "context": context.context or "default",
        "name": stem,
        "role": role,
        "label": label,
        "screenshot": {
            "path": screenshot.get("path"),
            "width": screenshot.get("width"),
            "height": screenshot.get("height"),
            "pieRunning": screenshot.get("pieRunning"),
        },
        "pieState": pie_state,
        "inputState": extra_state,
    }
    if controller is not None:
        state_document["controller"] = controller
    redacted_state = (
        context.redactor.redact(state_document)
        if context.redactor is not None
        else state_document
    )
    state_path.write_text(
        json.dumps(redacted_state, ensure_ascii=False, indent=2, default=str) + "\n",
        encoding="utf-8",
    )
    state_artifact = context.record_artifact(
        f"{stem}.state",
        state_path,
        media_type="application/json",
        role=role,
        label=label,
    )
    artifacts = [item for item in (screenshot.get("artifact"), state_artifact) if item]
    result: dict[str, Any] = {
        "ok": True,
        "backend": "live",
        "tool": "evidence_capture",
        "name": stem,
        "role": role,
        "label": label,
        "context": context.context or "default",
        "pointer": context.pointer,
        "sessionProject": session.get("project_root"),
        "path": screenshot.get("path"),
        "width": screenshot.get("width"),
        "height": screenshot.get("height"),
        "pieRunning": screenshot.get("pieRunning"),
        "screenshot": screenshot,
        "statePath": str(state_path),
        "state": redacted_state,
        "pieState": pie_state,
        "artifacts": artifacts,
    }
    if controller is not None:
        result["controller"] = controller
    return result
