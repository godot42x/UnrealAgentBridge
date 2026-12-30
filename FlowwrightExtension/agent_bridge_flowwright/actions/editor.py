"""Generic Editor map/state Actions over an Unreal bridge."""

from __future__ import annotations

import re
from pathlib import Path
from typing import Any

from flowwright.actions import ActionContext
from flowwright.errors import ActionError

from .common import _live_call, _readonly_call, _session_dict

def status(context: ActionContext, args: dict[str, Any]) -> dict[str, Any]:
    return _readonly_call(context, "status", {})


def editor_state(context: ActionContext, args: dict[str, Any]) -> dict[str, Any]:
    session = _session_dict(context)
    payload: dict[str, Any] = {}
    if session.get("backend"):
        payload["backend"] = session["backend"]
    return _readonly_call(context, "editor_state", payload)


def editor_open_map(context: ActionContext, args: dict[str, Any]) -> dict[str, Any]:
    map_name = args.get("map")
    if not isinstance(map_name, str) or not map_name.strip():
        raise ActionError("environment", "ue.editor.open_map 需要非空 map")
    return _live_call(context, "editor_open_map", {"map": map_name.strip()}, timeout_s=180.0)


def _read_editor_startup_map(project_root: Path) -> tuple[str, str]:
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
            f"{config_path} 未配置 EditorStartupMap，无法从项目配置解析默认测试地图",
        )
    raw = match.group(1).strip().strip('"')
    if "/" in raw and "." in raw.rsplit("/", 1)[-1]:
        package_path, _, _ = raw.rpartition(".")
        if package_path:
            raw = package_path
    if not raw:
        raise ActionError("environment", "EditorStartupMap 为空")
    return raw, str(config_path)


def editor_open_startup_map(
    context: ActionContext, args: dict[str, Any]
) -> dict[str, Any]:
    session = _session_dict(context)
    project_root = Path(session["project_root"]).resolve()
    override = args.get("map")
    if override is not None:
        if not isinstance(override, str) or not override.strip():
            raise ActionError("environment", "map 必须是非空字符串")
        map_path = override.strip()
        source = "argument:map"
        configured = map_path
    else:
        map_path, _config_path = _read_editor_startup_map(project_root)
        configured = map_path
        source = "Config/DefaultEngine.ini:EditorStartupMap"
    opened = _live_call(context, "editor_open_map", {"map": map_path}, timeout_s=180.0)
    opened["source"] = source
    opened["configuredMap"] = configured
    return opened
