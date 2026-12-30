"""Small reflection/value helpers shared by generic Unreal Actions."""

from __future__ import annotations

import re
from typing import Any, Mapping


def clean_name(value: Any) -> str:
    if value is None:
        return ""
    text = str(value).strip()
    return "" if text in {"", "None", "null"} else text


def as_int(value: Any, default: int = 0) -> int:
    if isinstance(value, bool):
        return default
    if isinstance(value, (int, float)):
        return int(value)
    try:
        return int(str(value))
    except (TypeError, ValueError):
        return default


def as_float(value: Any, default: float = 0.0) -> float:
    if isinstance(value, bool):
        return default
    if isinstance(value, (int, float)):
        return float(value)
    try:
        return float(str(value))
    except (TypeError, ValueError):
        return default


def _field(obj: Any, *names: str, default: Any = None) -> Any:
    if not isinstance(obj, Mapping):
        return default
    for name in names:
        if name in obj:
            return obj[name]
    lowered = {str(key).lower(): value for key, value in obj.items()}
    for name in names:
        value = lowered.get(name.lower())
        if value is not None:
            return value
    return default


def normalize_vec3(
    value: Any, default: tuple[float, float, float] = (0.0, 0.0, 0.0)
) -> dict[str, float]:
    if isinstance(value, Mapping):
        return {
            "x": as_float(_field(value, "x", "X"), default[0]),
            "y": as_float(_field(value, "y", "Y"), default[1]),
            "z": as_float(_field(value, "z", "Z"), default[2]),
        }
    if isinstance(value, (list, tuple)) and len(value) == 3:
        return {
            "x": as_float(value[0], default[0]),
            "y": as_float(value[1], default[1]),
            "z": as_float(value[2], default[2]),
        }
    return {"x": default[0], "y": default[1], "z": default[2]}


_TAG_PATTERN = re.compile(r'TagName\s*=\s*"([^"]+)"')


def parse_tag(value: Any) -> str:
    if isinstance(value, Mapping):
        return clean_name(_field(value, "TagName", "tagName", "tag"))
    text = clean_name(value)
    match = _TAG_PATTERN.search(text)
    return match.group(1) if match else text.strip('()" ')
