"""Action registry for the AgentBridge Unreal extension (``ue.*``)."""

from __future__ import annotations

from typing import Any

from flowwright.actions import ActionRegistry

from .automation import _AUTOMATION_RUN_ARGS, _AUTOMATION_RUN_RESULT, automation_run
from .common import (
    _EMPTY_ARGS,
    _RESULT_SCHEMA,
    _TRACE_CHANNELS,
    _live_call,
    _live_result,
)
from .editor import editor_open_map, editor_open_startup_map, editor_state, status
from .evidence import evidence_capture
from .input import (
    pie_input,
    pie_input_bindings,
    pie_look_at,
    pie_move_to,
    pie_wait,
)
from .pie import (
    pie_actors,
    pie_components,
    pie_exec,
    pie_object,
    pie_reflect,
    pie_screenshot,
    pie_start,
    pie_state,
    pie_stop,
    pie_trace,
)

_PIE_STATE_PROPERTIES: dict[str, Any] = {
    "editorOpen": {"type": "boolean"},
    "pieRunning": {"type": "boolean"},
    "pieActive": {"type": "boolean"},
    "pieQueued": {"type": "boolean"},
    "simulating": {"type": "boolean"},
    "worldReady": {"type": "boolean"},
    "ready": {"type": "boolean"},
    "editor": {"type": "object"},
    "map": {"type": "string"},
    "package": {"type": "string"},
    "world": {"type": "string"},
    "netMode": {"type": "string"},
    "timeSeconds": {"type": "number"},
    "realTimeSeconds": {"type": "number"},
    "gameMode": {"type": "string"},
    "gameModeClass": {"type": "string"},
    "gameState": {"type": "string"},
    "players": {"type": "array", "items": {"type": "object"}},
}

_TRACE_CHANNEL_ENUM = [
    "weapon",
    "weapon_capsule",
    "interaction",
    "visibility",
    "camera",
    "worldstatic",
    "worlddynamic",
    "pawn",
    "physicsbody",
]


class _ActionRegistryProxy:
    """Applies per-suffix overrides/exclusions while registering the generic set."""

    def __init__(
        self,
        target: ActionRegistry,
        prefix: str,
        overrides: dict[str, dict[str, Any]],
        exclude: set[str],
    ) -> None:
        self._target = target
        self._prefix = prefix
        self._overrides = overrides
        self._exclude = exclude

    def register(self, action_name: str, fn: Any, **kwargs: Any) -> None:
        marker = self._prefix + "."
        suffix = action_name[len(marker):] if action_name.startswith(marker) else action_name
        if suffix in self._exclude or action_name in self._exclude:
            return
        override = dict(self._overrides.get(suffix) or {})
        if override:
            fn = override.pop("fn", fn)
            action_name = str(override.pop("name", action_name))
            kwargs.update(override)
        self._target.register(action_name, fn, **kwargs)


def create_registry(options: Any = None) -> ActionRegistry:
    options = dict(options or {})
    provider_id = str(options.get("provider_id") or "unreal")
    prefix = str(options.get("prefix") or "ue")
    registry_version = str(
        options.get("registry_version") or f"agent-bridge-{prefix}"
    )
    target = ActionRegistry(registry_version)
    overrides = {
        str(key): dict(value)
        for key, value in dict(options.get("overrides") or {}).items()
    }
    exclude = {str(item) for item in (options.get("exclude") or ())}
    registry = _ActionRegistryProxy(target, prefix, overrides, exclude)
    common = {"providers": (provider_id,)}

    def name(suffix: str) -> str:
        return f"{prefix}.{suffix}"

    registry.register(
        name("editor.status"),
        status,
        description={
            "zh-CN": "检查 Unreal bridge 在线状态、端口与可用工具。",
            "en": "Check Unreal bridge liveness, endpoint and available tools.",
        },
        args_schema=_EMPTY_ARGS,
        result_schema=_RESULT_SCHEMA,
        effects=("read", "external"),
        danger="none",
        idempotent=True,
        **common,
    )
    registry.register(
        name("editor.state"),
        editor_state,
        description={
            "zh-CN": "读取编辑器状态（打开的地图、PIE、资源改动与改动日志摘要）。",
            "en": "Read editor state (open map, PIE, dirty assets and change-journal summary).",
        },
        args_schema=_EMPTY_ARGS,
        result_schema=_RESULT_SCHEMA,
        effects=("read", "external"),
        danger="none",
        idempotent=True,
        **common,
    )
    registry.register(
        name("editor.open_map"),
        editor_open_map,
        description={
            "zh-CN": "在编辑器中打开指定关卡/地图（长包路径）。",
            "en": "Open a level/map in the editor (long package path).",
        },
        args_schema={
            "type": "object",
            "additionalProperties": False,
            "required": ["map"],
            "properties": {"map": {"type": "string", "minLength": 1}},
        },
        result_schema=_live_result(
            {
                "map": {"type": "string"},
                "world": {"type": "string"},
                "loaded": {"type": "boolean"},
                "alreadyLoaded": {"type": "boolean"},
            }
        ),
        effects=("mutate", "external"),
        danger="guarded",
        **common,
    )
    registry.register(
        name("editor.open_startup_map"),
        editor_open_startup_map,
        description={
            "zh-CN": "打开项目启动地图（读 Config/DefaultEngine.ini 的 EditorStartupMap）。",
            "en": "Open the project startup map from Config/DefaultEngine.ini EditorStartupMap.",
        },
        args_schema={
            "type": "object",
            "additionalProperties": False,
            "properties": {"map": {"type": "string", "minLength": 1}},
        },
        result_schema=_live_result(
            {
                "map": {"type": "string"},
                "world": {"type": "string"},
                "loaded": {"type": "boolean"},
                "alreadyLoaded": {"type": "boolean"},
                "source": {"type": "string"},
                "configuredMap": {"type": "string"},
            }
        ),
        effects=("mutate", "external"),
        danger="guarded",
        **common,
    )
    registry.register(
        name("editor.live_state"),
        lambda context, args: _live_call(context, "editor_state", {}),
        description={
            "zh-CN": "通过 live 端点读取编辑器当前状态。",
            "en": "Read current editor state through the live endpoint.",
        },
        args_schema=_EMPTY_ARGS,
        result_schema=_live_result(),
        effects=("read", "external"),
        danger="none",
        idempotent=True,
        **common,
    )
    registry.register(
        name("pie.start"),
        pie_start,
        description={
            "zh-CN": "启动 PIE 并等待进入可控制状态。",
            "en": "Start PIE and wait until it becomes controllable.",
        },
        args_schema={
            "type": "object",
            "additionalProperties": False,
            "properties": {
                "map": {"type": "string", "minLength": 1},
                "start_location": {},
                "start_rotation": {},
                "wait_s": {"type": "number", "exclusiveMinimum": 0, "maximum": 900},
                "poll_ms": {"type": "number", "minimum": 50, "maximum": 10000},
                "reuse": {"type": "boolean"},
            },
        },
        result_schema=_live_result(
            {
                **_PIE_STATE_PROPERTIES,
                "requested": {"type": "boolean"},
                "reused": {"type": "boolean"},
                "waited_s": {"type": "number"},
            }
        ),
        effects=("mutate", "external"),
        danger="guarded",
        **common,
    )
    registry.register(
        name("pie.stop"),
        pie_stop,
        description={
            "zh-CN": "停止当前 PIE 会话。",
            "en": "Stop the current PIE session.",
        },
        args_schema={
            "type": "object",
            "additionalProperties": False,
            "properties": {
                "wait_s": {"type": "number", "exclusiveMinimum": 0, "maximum": 300},
                "poll_ms": {"type": "number", "minimum": 50, "maximum": 5000},
            },
        },
        result_schema=_live_result(
            {
                **_PIE_STATE_PROPERTIES,
                "stopped": {"type": "boolean"},
                "waited_s": {"type": "number"},
            }
        ),
        effects=("mutate", "external"),
        danger="guarded",
        **common,
    )
    registry.register(
        name("pie.state"),
        pie_state,
        description={
            "zh-CN": "读取 PIE 运行状态（是否运行、地图、玩家与控制器列表）。",
            "en": "Read PIE runtime state (running flag, map, players and controllers).",
        },
        args_schema=_EMPTY_ARGS,
        result_schema=_live_result(dict(_PIE_STATE_PROPERTIES)),
        effects=("read", "external"),
        danger="none",
        idempotent=True,
        **common,
    )
    registry.register(
        name("pie.actors"),
        pie_actors,
        description={
            "zh-CN": "按类名/条件查询 PIE 中 Actor 及其属性。",
            "en": "Query PIE actors and their properties by class name or filter.",
        },
        args_schema={
            "type": "object",
            "additionalProperties": False,
            "properties": {
                "class": {"type": "string"},
                "name": {"type": "string"},
                "label": {"type": "string"},
                "tag": {"type": "string"},
                "near": {},
                "radius": {"type": "number", "minimum": 0},
                "props": {"type": "array", "items": {"type": "string"}},
                "limit": {"type": "integer", "minimum": 1, "maximum": 2000},
            },
        },
        result_schema=_live_result(
            {
                "count": {"type": "integer"},
                "total": {"type": "integer"},
                "truncated": {"type": "boolean"},
                "actors": {"type": "array", "items": {"type": "object"}},
            }
        ),
        effects=("read", "external"),
        danger="none",
        idempotent=True,
        **common,
    )
    registry.register(
        name("pie.object"),
        pie_object,
        description={
            "zh-CN": "读取 PIE 对象指定 UPROPERTY 属性。",
            "en": "Read selected UPROPERTY values from a PIE object.",
        },
        args_schema={
            "type": "object",
            "additionalProperties": False,
            "required": ["actor"],
            "properties": {
                "actor": {"type": "string", "minLength": 1},
                "props": {"type": "array", "items": {"type": "string"}},
            },
        },
        result_schema=_live_result(),
        effects=("read", "external"),
        danger="none",
        idempotent=True,
        **common,
    )
    registry.register(
        name("pie.components"),
        pie_components,
        description={
            "zh-CN": "读取 Actor 组件的层级与属性。",
            "en": "Read the component hierarchy and properties of an actor.",
        },
        args_schema={
            "type": "object",
            "additionalProperties": False,
            "properties": {
                "actor": {"type": "string", "minLength": 1},
                "player": {"type": "integer", "minimum": 0},
                "props": {"type": "array", "items": {"type": "string", "minLength": 1}},
                "depth": {"type": "integer", "minimum": 0, "maximum": 8},
            },
        },
        result_schema=_live_result(
            {
                "actor": {"type": "string"},
                "count": {"type": "integer"},
                "components": {"type": "array", "items": {"type": "object"}},
                "depth": {"type": "integer"},
            }
        ),
        effects=("read", "external"),
        danger="none",
        idempotent=True,
        **common,
    )
    registry.register(
        name("pie.reflect"),
        pie_reflect,
        description={
            "zh-CN": "按对象路径、Actor 或子系统做反射属性查询。",
            "en": "Reflect properties by object path, actor or subsystem.",
        },
        args_schema={
            "type": "object",
            "additionalProperties": False,
            "properties": {
                "objectPath": {"type": "string", "minLength": 1},
                "actor": {"type": "string", "minLength": 1},
                "subsystem": {"type": "string", "minLength": 1},
                "property": {"type": "string", "minLength": 1},
                "props": {"type": "array", "items": {"type": "string", "minLength": 1}},
                "depth": {"type": "integer", "minimum": 0, "maximum": 8},
            },
        },
        result_schema=_live_result(
            {
                "found": {"type": "boolean"},
                "id": {"type": "string"},
                "name": {"type": "string"},
                "class": {"type": "string"},
                "classPath": {"type": "string"},
                "depth": {"type": "integer"},
                "properties": {"type": "object"},
                "missingProperties": {"type": "array", "items": {"type": "string"}},
            }
        ),
        effects=("read", "external"),
        danger="none",
        idempotent=True,
        **common,
    )
    registry.register(
        name("pie.exec"),
        pie_exec,
        description={
            "zh-CN": "在 PIE 中执行 Python/控制台命令。",
            "en": "Run a Python or console command in PIE.",
        },
        args_schema={
            "type": "object",
            "additionalProperties": False,
            "required": ["cmd"],
            "properties": {"cmd": {"type": "string", "minLength": 1}},
        },
        result_schema=_live_result(
            {
                "cmd": {"type": "string"},
                "handled": {"type": "boolean"},
                "output": {"type": "string"},
            }
        ),
        effects=("mutate", "external"),
        danger="guarded",
        **common,
    )
    registry.register(
        name("pie.trace"),
        pie_trace,
        description={
            "zh-CN": "执行武器/视线等射线追踪并返回命中结果。",
            "en": "Run a weapon or line-of-sight trace and return hit results.",
        },
        args_schema={
            "type": "object",
            "additionalProperties": False,
            "properties": {
                "start": {},
                "rotation": {},
                "end": {},
                "direction": {},
                "distance": {"type": "number", "exclusiveMinimum": 0},
                "profile": {"type": "string", "minLength": 1},
                "channel": {"type": "string", "enum": _TRACE_CHANNEL_ENUM},
                "ignore_pawn": {"type": "boolean"},
                "ignore_actors": {
                    "type": "array",
                    "items": {"type": "string", "minLength": 1},
                },
                "player": {"type": "integer", "minimum": 0},
            },
        },
        result_schema=_live_result(
            {
                "traceStart": {"type": "object"},
                "traceEnd": {"type": "object"},
                "channel": {"type": "string"},
                "profile": {"type": "string"},
                "fromCamera": {"type": "boolean"},
                "ignoredActorCount": {"type": "integer"},
                "blockingHit": {"type": "boolean"},
                "anyHit": {"type": "boolean"},
                "overlapHit": {"type": "boolean"},
                "hitCount": {"type": "integer"},
                "traceDistanceCm": {"type": "number"},
                "actorId": {"type": "string"},
                "actorName": {"type": "string"},
                "actorClass": {"type": "string"},
                "actorClassPath": {"type": "string"},
                "componentName": {"type": "string"},
                "componentClass": {"type": "string"},
                "impactPoint": {"type": "object"},
                "impactNormal": {"type": "object"},
                "distanceCm": {"type": "number"},
            }
        ),
        effects=("read", "external"),
        danger="none",
        idempotent=True,
        **common,
    )
    registry.register(
        name("pie.input"),
        pie_input,
        description={
            "zh-CN": "向 PIE 注入一次输入动作（按键、轴向或鼠标）。",
            "en": "Inject one input action into PIE (key, axis or mouse).",
        },
        args_schema={
            "type": "object",
            "additionalProperties": False,
            "required": ["action"],
            "properties": {
                "action": {"type": "string", "minLength": 1},
                "key": {"type": "string"},
                "duration_ms": {"type": "number"},
                "target": {},
                "actor": {"type": "string"},
                "yaw": {"type": "number"},
                "pitch": {"type": "number"},
                "location": {},
                "rotation": {},
                "player": {"type": "integer", "minimum": 0},
            },
        },
        result_schema=_live_result(),
        effects=("mutate", "external"),
        danger="guarded",
        **common,
    )
    registry.register(
        name("pie.input_bindings"),
        pie_input_bindings,
        description={
            "zh-CN": "读取 PIE 当前输入绑定映射。",
            "en": "Read the active PIE input binding map.",
        },
        args_schema={
            "type": "object",
            "additionalProperties": False,
            "properties": {"context": {"type": "string", "minLength": 1}},
        },
        result_schema=_live_result(
            {
                "controller": {"type": "string"},
                "contextCount": {"type": "integer"},
                "mappingCount": {"type": "integer"},
                "contexts": {"type": "array", "items": {"type": "object"}},
                "mappings": {"type": "array", "items": {"type": "object"}},
                "assetContext": {"type": "string"},
                "assetMappingCount": {"type": "integer"},
                "assetMappings": {"type": "array", "items": {"type": "object"}},
            }
        ),
        effects=("read", "external"),
        danger="none",
        idempotent=True,
        **common,
    )
    registry.register(
        name("pie.wait"),
        pie_wait,
        description={
            "zh-CN": "等待指定秒数（受 Flow deadline/cancel 约束）。",
            "en": "Wait for a number of seconds subject to Flow deadline/cancel.",
        },
        args_schema={
            "type": "object",
            "additionalProperties": False,
            "required": ["seconds"],
            "properties": {
                "seconds": {"type": "number", "minimum": 0, "maximum": 120},
            },
        },
        result_schema=_live_result(
            {
                "tool": {"type": "string"},
                "waited_s": {"type": "number"},
            }
        ),
        effects=("read",),
        danger="none",
        **common,
    )
    registry.register(
        name("pie.look_at"),
        pie_look_at,
        description={
            "zh-CN": "让玩家控制器转向指定目标点并返回朝向结果。",
            "en": "Turn the player controller toward a target point and return the look result.",
        },
        args_schema={
            "type": "object",
            "additionalProperties": False,
            "properties": {
                "actor": {"type": "string"},
                "target": {},
                "wait_s": {"type": "number", "exclusiveMinimum": 0, "maximum": 120},
                "poll_ms": {"type": "number", "minimum": 50, "maximum": 2000},
                "tolerance_deg": {"type": "number", "exclusiveMinimum": 0, "maximum": 30},
                "player": {"type": "integer", "minimum": 0},
                "verify_channel": {"type": "string", "enum": sorted(_TRACE_CHANNELS)},
                "verify_profile": {"type": "string", "minLength": 1},
                "verify_actor": {"type": "string", "minLength": 1},
                "verify_scan_range_cm": {"type": "number", "exclusiveMinimum": 0},
            },
        },
        result_schema=_live_result(
            {
                "converged": {"type": "boolean"},
                "verified": {"type": "boolean"},
                "aimErrorDeg": {"type": "number"},
                "desiredRotation": {"type": "object"},
                "controlRotation": {"type": "object"},
                "targetLocation": {},
                "targetActor": {},
                "solver": {},
                "solverResidualCm": {},
                "attempts": {"type": "integer"},
                "waited_s": {"type": "number"},
                "verificationChannel": {"type": "string"},
                "verificationProfile": {"type": "string"},
                "verificationActor": {"type": "string"},
                "scanRangeCheck": {"type": "object"},
                "trace": {"type": "object"},
            }
        ),
        effects=("mutate", "external"),
        danger="guarded",
        **common,
    )
    registry.register(
        name("pie.move_to"),
        pie_move_to,
        description={
            "zh-CN": "驱动玩家角色移动到目标点并返回移动结果。",
            "en": "Drive the player character to a target point and return the movement result.",
        },
        args_schema={
            "type": "object",
            "additionalProperties": False,
            "required": ["tolerance_cm", "speed_cm_s", "key"],
            "properties": {
                "actor": {"type": "string", "minLength": 1},
                "target": {},
                "tolerance_cm": {"type": "number", "minimum": 5, "maximum": 300},
                "wait_s": {"type": "number", "exclusiveMinimum": 0, "maximum": 120},
                "poll_ms": {"type": "number", "minimum": 30, "maximum": 1000},
                "speed_cm_s": {"type": "number", "minimum": 50, "maximum": 1500},
                "player": {"type": "integer", "minimum": 0},
                "key": {"type": "string", "minLength": 1},
            },
        },
        result_schema=_live_result(
            {
                "reached": {"type": "boolean"},
                "distanceRemainingCm": {"type": "number"},
                "travelCm": {"type": "number"},
                "target": {"type": "object"},
                "startLocation": {"type": "object"},
                "location": {"type": "object"},
                "moveKey": {"type": "string"},
                "pulses": {"type": "integer"},
                "rotations": {"type": "integer"},
                "continuousWalkUsed": {"type": "boolean"},
                "continuousPhases": {"type": "integer"},
                "continuousSeconds": {"type": "number"},
                "continuousDistanceCm": {"type": "number"},
                "stopAheadCm": {"type": "number"},
                "waited_s": {"type": "number"},
            }
        ),
        effects=("mutate", "external"),
        danger="guarded",
        **common,
    )
    registry.register(
        name("pie.screenshot"),
        pie_screenshot,
        description={
            "zh-CN": "在 PIE 中截图并登记为 run artifact。",
            "en": "Capture a PIE screenshot and register it as a run artifact.",
        },
        args_schema={
            "type": "object",
            "additionalProperties": False,
            "properties": {
                "path": {"type": "string"},
                "name": {"type": "string"},
                "title": {"type": "string"},
                "x": {"type": "number"},
                "y": {"type": "number"},
                "w": {"type": "number"},
                "h": {"type": "number"},
                "role": {"type": "string", "minLength": 1},
                "label": {"type": "string"},
            },
        },
        result_schema=_live_result(
            {
                "path": {"type": "string"},
                "width": {"type": "number"},
                "height": {"type": "number"},
                "pieRunning": {"type": "boolean"},
                "artifact": {"type": "object"},
            }
        ),
        effects=("read", "external"),
        danger="none",
        **common,
    )
    registry.register(
        name("evidence.capture"),
        evidence_capture,
        description={
            "zh-CN": "一次性采集阶段截图、PIE 状态与自定义 state 作为阶段证据。",
            "en": "Capture a stage screenshot, PIE state and custom state together as stage evidence.",
        },
        args_schema={
            "type": "object",
            "additionalProperties": False,
            "required": ["name"],
            "properties": {
                "name": {
                    "type": "string",
                    "minLength": 1,
                    "maxLength": 120,
                    "pattern": "^[A-Za-z0-9][A-Za-z0-9_.-]*$",
                },
                "role": {"type": "string", "minLength": 1},
                "label": {"type": "string"},
                "state": {"type": "object"},
                "include_state": {"type": "boolean"},
                "title": {"type": "string"},
                "x": {"type": "number"},
                "y": {"type": "number"},
                "w": {"type": "number"},
                "h": {"type": "number"},
            },
        },
        result_schema=_live_result(
            {
                "name": {"type": "string"},
                "role": {"type": "string"},
                "label": {"type": "string"},
                "context": {"type": "string"},
                "pointer": {"type": "string"},
                "sessionProject": {"type": "string"},
                "path": {"type": "string"},
                "width": {"type": "number"},
                "height": {"type": "number"},
                "pieRunning": {"type": "boolean"},
                "screenshot": {"type": "object"},
                "statePath": {"type": "string"},
                "state": {"type": "object"},
                "pieState": {},
                "artifacts": {"type": "array", "items": {"type": "object"}},
            }
        ),
        effects=("read", "external"),
        danger="none",
        **common,
    )
    registry.register(
        name("automation.run"),
        automation_run,
        description={
            "zh-CN": "以无头自动化命令运行匹配的 UE Automation 测试并返回结果。",
            "en": "Run matching UE Automation tests through the headless command and return results.",
        },
        args_schema=_AUTOMATION_RUN_ARGS,
        result_schema=_AUTOMATION_RUN_RESULT,
        effects=("read", "external"),
        danger="guarded",
        **common,
    )
    return target
