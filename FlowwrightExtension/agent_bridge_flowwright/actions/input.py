"""Live input, aiming, movement and EnhancedInput mapping Actions."""

from __future__ import annotations

import json
import math
import time
from typing import Any

from flowwright.actions import ActionContext
from flowwright.errors import ActionError, ActionTimeout

from ..values import clean_name, normalize_vec3

from .common import (
    _TRACE_CHANNELS,
    _live_call,
    _number_arg,
    _required_number_arg,
    _sleep,
)

def pie_input(context: ActionContext, args: dict[str, Any]) -> dict[str, Any]:
    action = args.get("action")
    if not isinstance(action, str) or not action.strip():
        raise ActionError("environment", "ue.pie.input 需要非空 action")
    payload: dict[str, Any] = {"action": action.strip()}
    for key in (
        "key",
        "duration_ms",
        "target",
        "actor",
        "yaw",
        "pitch",
        "location",
        "rotation",
        "player",
    ):
        if key in args:
            payload[key] = args[key]
    return _live_call(context, "game_input", payload, timeout_s=60.0)


def pie_input_bindings(context: ActionContext, args: dict[str, Any]) -> dict[str, Any]:
    payload: dict[str, Any] = {}
    if "context" in args:
        payload["context"] = args["context"]
    return _live_call(context, "game_input_bindings", payload, timeout_s=60.0)


def pie_wait(context: ActionContext, args: dict[str, Any]) -> dict[str, Any]:
    seconds = _number_arg(args, "seconds", 0.5, minimum=0.0, maximum=120.0)
    _sleep(context, seconds)
    return {
        "ok": True,
        "backend": "live",
        "tool": "pie_wait",
        "waited_s": round(seconds, 3),
    }


def _angle_error(desired: float, current: float) -> float:
    return abs((desired - current + 180.0) % 360.0 - 180.0)


def _rotation_changed(before: dict[str, Any], after: dict[str, Any]) -> bool:
    return (
        _angle_error(float(before.get("yaw", 0.0)), float(after.get("yaw", 0.0)))
        > 0.002
        or _angle_error(float(before.get("pitch", 0.0)), float(after.get("pitch", 0.0)))
        > 0.002
    )


def pie_look_at(context: ActionContext, args: dict[str, Any]) -> dict[str, Any]:
    actor = args.get("actor")
    target = args.get("target")
    if not (isinstance(actor, str) and actor.strip()) and target is None:
        raise ActionError("environment", "ue.pie.look_at 需要 actor 或 target")
    wait_s = _number_arg(args, "wait_s", 8.0, minimum=0.1, maximum=120.0)
    poll_ms = _number_arg(args, "poll_ms", 100.0, minimum=50.0, maximum=2000.0)
    tolerance = _number_arg(args, "tolerance_deg", 2.5, minimum=0.1, maximum=30.0)
    player_index = int(_number_arg(args, "player", 0.0, minimum=0.0, maximum=15.0))
    verify_channel = args.get("verify_channel")
    verify_profile = args.get("verify_profile")
    verify_actor = args.get("verify_actor")
    verify_scan_range_cm = args.get("verify_scan_range_cm")
    if verify_scan_range_cm is not None:
        if (
            isinstance(verify_scan_range_cm, bool)
            or not isinstance(verify_scan_range_cm, (int, float))
            or float(verify_scan_range_cm) <= 0.0
        ):
            raise ActionError("environment", "verify_scan_range_cm 必须是正数")
        verify_scan_range_cm = float(verify_scan_range_cm)
    if verify_channel is not None and verify_profile is not None:
        raise ActionError("environment", "verify_channel 与 verify_profile 不能同时提供")
    if verify_channel is not None:
        if not isinstance(verify_channel, str) or verify_channel not in _TRACE_CHANNELS:
            raise ActionError(
                "environment",
                f"verify_channel 必须是 {sorted(_TRACE_CHANNELS)} 之一",
            )
    if verify_profile is not None and (
        not isinstance(verify_profile, str) or not verify_profile.strip()
    ):
        raise ActionError("environment", "verify_profile 必须是非空字符串")
    if verify_actor is not None and (
        not isinstance(verify_actor, str) or not verify_actor.strip()
    ):
        raise ActionError("environment", "verify_actor 必须是非空字符串")
    if verify_actor is not None and verify_channel is None and verify_profile is None:
        raise ActionError(
            "environment", "verify_actor 需要同时提供 verify_channel 或 verify_profile"
        )

    payload: dict[str, Any] = {"action": "look_at", "player": player_index}
    if isinstance(actor, str) and actor.strip():
        payload["actor"] = actor.strip()
    if target is not None:
        payload["target"] = target

    started = time.monotonic()
    deadline = started + wait_s
    last_rotation: dict[str, Any] = {}
    last_error = 180.0
    desired: dict[str, Any] = {}
    response: dict[str, Any] = {}
    verify_trace: dict[str, Any] = {}
    scan_range_check: dict[str, Any] = {}
    attempts = 0

    def player_rotation(state: dict[str, Any]) -> dict[str, Any] | None:
        players = state.get("players") or []
        if player_index >= len(players) or not isinstance(players[player_index], dict):
            return None
        rotation = players[player_index].get("controlRotation")
        return dict(rotation) if isinstance(rotation, dict) else None

    def verify_aim() -> tuple[bool, dict[str, Any]]:
        nonlocal scan_range_check
        if verify_channel is None and verify_profile is None:
            return True, {}
        if verify_scan_range_cm is not None:
            state_now = _live_call(context, "pie_state", {})
            players_now = state_now.get("players") or []
            target_location = response.get("targetLocation")
            if (
                player_index >= len(players_now)
                or not isinstance(players_now[player_index], dict)
                or not isinstance(target_location, dict)
            ):
                return False, {"scanRangeCheck": {"ok": False, "reason": "missing player or target"}}
            pawn_location = normalize_vec3(players_now[player_index].get("location"))
            aim_location = normalize_vec3(target_location)
            distance_cm = math.sqrt(
                (pawn_location["x"] - aim_location["x"]) ** 2
                + (pawn_location["y"] - aim_location["y"]) ** 2
                + (pawn_location["z"] - aim_location["z"]) ** 2
            )
            scan_range_check = {
                "withinRange": distance_cm <= verify_scan_range_cm + 1e-3,
                "scanRangeCm": round(verify_scan_range_cm, 3),
                "targetDistanceCm": round(distance_cm, 3),
            }
            if not scan_range_check["withinRange"]:
                return False, {"scanRangeCheck": scan_range_check}
        trace_args: dict[str, Any] = {"ignore_pawn": True}
        if verify_profile is not None:
            trace_args["profile"] = verify_profile.strip()
        else:
            trace_args["channel"] = verify_channel
        trace = _live_call(
            context,
            "game_trace",
            trace_args,
            timeout_s=30.0,
        )
        if verify_profile is not None:
            hit = bool(trace.get("anyHit"))
        else:
            hit = bool(trace.get("blockingHit"))
        if verify_actor is not None:
            hit = hit and clean_name(trace.get("actorId")) == verify_actor.strip()
        return hit, trace

    while True:
        context.check_active()
        state = _live_call(context, "pie_state", {})
        before = player_rotation(state)
        if before is None:
            raise ActionError("environment", "PIE 玩家或 controlRotation 不可用")
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            break

        # Send one real look-input correction and wait for PIE to consume it.
        # Never stack another correction while the previous one is still pending:
        # a throttled PIE frame would otherwise apply all accumulated deltas at
        # once and overshoot the target.
        response = _live_call(context, "game_input", payload, timeout_s=60.0)
        desired = response.get("desiredRotation") or {}
        if not isinstance(desired, dict):
            raise ActionError("environment", "pie_input look_at 未返回 desiredRotation")
        attempts += 1

        rotation = before
        changed = False
        while time.monotonic() < deadline:
            _sleep(context, min(poll_ms / 1000.0, max(0.0, deadline - time.monotonic())))
            state = _live_call(context, "pie_state", {})
            updated = player_rotation(state)
            if updated is None:
                continue
            rotation = updated
            if _rotation_changed(before, rotation):
                changed = True
                break
        if not changed:
            last_rotation = rotation
            break

        last_rotation = rotation
        desired_yaw = float(desired.get("yaw", 0.0))
        desired_pitch = float(desired.get("pitch", 0.0))
        last_error = max(
            _angle_error(desired_yaw, float(rotation.get("yaw", 0.0))),
            _angle_error(desired_pitch, float(rotation.get("pitch", 0.0))),
        )
        if last_error <= tolerance:
            verified, verify_trace = verify_aim()
            if verified:
                result: dict[str, Any] = {
                    "ok": True,
                    "backend": "live",
                    "tool": "pie_look_at",
                    "converged": True,
                    "verified": verify_channel is not None or verify_profile is not None,
                    "aimErrorDeg": round(last_error, 3),
                    "desiredRotation": dict(desired),
                    "controlRotation": dict(rotation),
                    "targetLocation": response.get("targetLocation"),
                    "targetActor": response.get("targetActor", actor),
                    "solver": response.get("solver"),
                    "solverResidualCm": response.get("solverResidualCm"),
                    "attempts": attempts,
                    "waited_s": round(time.monotonic() - started, 3),
                }
                if verify_channel is not None or verify_profile is not None:
                    result["verificationChannel"] = verify_channel or ""
                    result["verificationProfile"] = (
                        verify_profile.strip() if isinstance(verify_profile, str) else ""
                    )
                    result["verificationActor"] = (
                        verify_actor.strip() if isinstance(verify_actor, str) else ""
                    )
                    result["scanRangeCheck"] = scan_range_check
                    result["trace"] = verify_trace
                return result
            # The control angle is converged but the actual camera ray has not
            # hit the target yet. Let the camera settle one frame and re-trace;
            # if it still misses, continue trying corrections until timeout.
            _sleep(context, min(0.12, max(0.0, deadline - time.monotonic())))
            verified, verify_trace = verify_aim()
            if verified:
                result = {
                    "ok": True,
                    "backend": "live",
                    "tool": "pie_look_at",
                    "converged": True,
                    "verified": True,
                    "aimErrorDeg": round(last_error, 3),
                    "desiredRotation": dict(desired),
                    "controlRotation": dict(rotation),
                    "targetLocation": response.get("targetLocation"),
                    "targetActor": response.get("targetActor", actor),
                    "solver": response.get("solver"),
                    "solverResidualCm": response.get("solverResidualCm"),
                    "attempts": attempts,
                    "waited_s": round(time.monotonic() - started, 3),
                    "verificationChannel": verify_channel or "",
                    "verificationProfile": (
                        verify_profile.strip() if isinstance(verify_profile, str) else ""
                    ),
                    "verificationActor": (
                        verify_actor.strip() if isinstance(verify_actor, str) else ""
                    ),
                    "scanRangeCheck": scan_range_check,
                    "trace": verify_trace,
                }
                return result

    detail = (
        f"{context.pointer}: 视角瞄准未在 {wait_s:g}s 内收敛"
        f"（误差 {last_error:.2f}° > {tolerance:g}°；attempts={attempts}）；"
        f"desired={json.dumps(desired, ensure_ascii=False)} "
        f"current={json.dumps(last_rotation, ensure_ascii=False)}"
    )
    if verify_channel is not None or verify_profile is not None:
        detail += (
            f" verify_channel={verify_channel}"
            f" verify_profile={verify_profile!r}"
            f" verify_actor={verify_actor!r}"
            f" scanRangeCheck={json.dumps(scan_range_check, ensure_ascii=False)}"
            f" trace={json.dumps(verify_trace, ensure_ascii=False)}"
        )
    if last_error <= tolerance and (verify_channel is not None or verify_profile is not None):
        raise ActionError("assertion", detail)
    raise ActionTimeout(detail)


def _resolve_target_location(context: ActionContext, args: dict[str, Any]) -> dict[str, float]:
    target = args.get("target")
    if isinstance(target, dict):
        try:
            return {axis: float(target[axis]) for axis in ("x", "y", "z")}
        except (KeyError, TypeError, ValueError) as exc:
            raise ActionError("environment", "ue.pie.move_to 的 target 需要 x/y/z 数字") from exc
    if isinstance(target, list) and len(target) == 3:
        try:
            return {axis: float(target[index]) for index, axis in enumerate(("x", "y", "z"))}
        except (TypeError, ValueError) as exc:
            raise ActionError("environment", "ue.pie.move_to 的 target 需要三个数字") from exc
    actor = args.get("actor")
    if isinstance(actor, str) and actor.strip():
        snapshot = _live_call(context, "game_object", {"actor": actor.strip()}, timeout_s=30.0)
        location = snapshot.get("location")
        if isinstance(location, dict):
            return {axis: float(location.get(axis, 0.0)) for axis in ("x", "y", "z")}
        raise ActionError("environment", f"无法读取 Actor [{actor}] 的位置")
    raise ActionError("environment", "ue.pie.move_to 需要 target（x/y/z）或 actor")


def pie_move_to(context: ActionContext, args: dict[str, Any]) -> dict[str, Any]:
    target = _resolve_target_location(context, args)
    tolerance = _required_number_arg(args, "tolerance_cm", minimum=5.0, maximum=300.0)
    wait_s = _number_arg(args, "wait_s", 18.0, minimum=0.5, maximum=120.0)
    poll_ms = _number_arg(args, "poll_ms", 80.0, minimum=30.0, maximum=1000.0)
    speed_cm_s = _required_number_arg(args, "speed_cm_s", minimum=50.0, maximum=1500.0)
    player_index = int(_number_arg(args, "player", 0.0, minimum=0.0, maximum=15.0))
    move_key = args.get("key")
    if not isinstance(move_key, str) or not move_key.strip():
        raise ActionError("environment", "ue.pie.move_to 缺少必填的非空 key")
    move_key = move_key.strip()

    started = time.monotonic()
    pulses = 0
    rotations = 0
    continuous_phases = 0
    continuous_seconds = 0.0
    continuous_distance_cm = 0.0
    start_location: dict[str, Any] | None = None
    last_location: dict[str, Any] | None = None
    stop_ahead_cm = max(150.0, speed_cm_s * max(0.25, poll_ms / 1000.0 + 0.16))
    continuous_threshold_cm = max(260.0, stop_ahead_cm * 1.5)
    try:
        while True:
            context.check_active()
            state = _live_call(context, "pie_state", {})
            players = state.get("players") or []
            if not state.get("ready") or player_index >= len(players):
                raise ActionError(
                    "environment",
                    f"{context.pointer}: PIE 玩家未就绪（ready={state.get('ready')} players={len(players)}）",
                )
            player = players[player_index]
            location = player.get("location") or {}
            if start_location is None:
                start_location = dict(location)
            last_location = dict(location)
            dx = target["x"] - float(location.get("x", 0.0))
            dy = target["y"] - float(location.get("y", 0.0))
            distance = math.hypot(dx, dy)
            if distance <= tolerance:
                elapsed = round(time.monotonic() - started, 3)
                _live_call(context, "game_input", {"action": "release_all"})
                travel_cm = math.hypot(
                    float(location.get("x", 0.0)) - float(start_location.get("x", 0.0)),
                    float(location.get("y", 0.0)) - float(start_location.get("y", 0.0)),
                )
                return {
                    "ok": True,
                    "backend": "live",
                    "tool": "pie_move_to",
                    "reached": True,
                    "distanceRemainingCm": round(distance, 2),
                    "travelCm": round(travel_cm, 2),
                    "target": target,
                    "startLocation": start_location,
                    "location": location,
                    "moveKey": move_key,
                    "pulses": pulses,
                    "rotations": rotations,
                    "continuousWalkUsed": continuous_phases > 0,
                    "continuousPhases": continuous_phases,
                    "continuousSeconds": round(continuous_seconds, 3),
                    "continuousDistanceCm": round(continuous_distance_cm, 2),
                    "stopAheadCm": round(stop_ahead_cm, 2),
                    "waited_s": elapsed,
                }
            elapsed = time.monotonic() - started
            if elapsed >= wait_s:
                raise ActionError(
                    "assertion",
                    f"{context.pointer}: move_to 未在 {wait_s:g}s 内到达目标（剩余 {distance:.1f}cm，"
                    f"位置={json.dumps(location, ensure_ascii=False)}）",
                )

            rotation = player.get("controlRotation") or {}
            current_yaw = float(rotation.get("yaw", 0.0))
            desired_yaw = math.degrees(math.atan2(dy, dx))
            yaw_delta = (desired_yaw - current_yaw + 180.0) % 360.0 - 180.0
            if abs(yaw_delta) > 7.0:
                _live_call(
                    context,
                    "game_input",
                    {"action": "look_delta", "yaw": yaw_delta, "pitch": 0.0},
                )
                rotations += 1
                before_yaw = current_yaw
                rotate_deadline = min(
                    started + wait_s,
                    time.monotonic() + 1.5,
                )
                while time.monotonic() < rotate_deadline:
                    _sleep(context, min(poll_ms / 1000.0, 0.12))
                    rotated_state = _live_call(context, "pie_state", {})
                    rotated_players = rotated_state.get("players") or []
                    if player_index >= len(rotated_players):
                        continue
                    after_rotation = rotated_players[player_index].get("controlRotation") or {}
                    if _angle_error(before_yaw, float(after_rotation.get("yaw", 0.0))) > 0.05:
                        break
                continue

            if distance > continuous_threshold_cm:
                cruise_start = dict(location)
                cruise_started = time.monotonic()
                _live_call(context, "game_input", {"action": "release_all"})
                _live_call(
                    context,
                    "game_input",
                    {"action": "key_down", "key": move_key},
                )
                pulses += 1
                continuous_phases += 1
                while True:
                    context.check_active()
                    remaining_budget = wait_s - (time.monotonic() - started)
                    if remaining_budget <= 0.0:
                        break
                    _sleep(context, min(poll_ms / 1000.0, remaining_budget))
                    cruise_state = _live_call(context, "pie_state", {})
                    cruise_players = cruise_state.get("players") or []
                    if player_index >= len(cruise_players):
                        continue
                    cruise_player = cruise_players[player_index]
                    cruise_location = cruise_player.get("location") or {}
                    last_location = dict(cruise_location)
                    cruise_dx = target["x"] - float(cruise_location.get("x", 0.0))
                    cruise_dy = target["y"] - float(cruise_location.get("y", 0.0))
                    cruise_distance = math.hypot(cruise_dx, cruise_dy)
                    if cruise_distance <= max(stop_ahead_cm, tolerance):
                        break
                    cruise_rotation = cruise_player.get("controlRotation") or {}
                    cruise_yaw = float(cruise_rotation.get("yaw", 0.0))
                    cruise_desired_yaw = math.degrees(
                        math.atan2(cruise_dy, cruise_dx)
                    )
                    if _angle_error(cruise_desired_yaw, cruise_yaw) > 12.0:
                        break
                _live_call(context, "game_input", {"action": "release_all"})
                continuous_seconds += time.monotonic() - cruise_started
                continuous_distance_cm += math.hypot(
                    float(last_location.get("x", 0.0))
                    - float(cruise_start.get("x", 0.0)),
                    float(last_location.get("y", 0.0))
                    - float(cruise_start.get("y", 0.0)),
                )
                _sleep(context, 0.35)
                continue

            remaining = max(0.0, distance - tolerance * 0.35)
            pulse_ms = max(50.0, min(240.0, (remaining / speed_cm_s) * 1000.0 * 0.85))
            _live_call(
                context,
                "game_input",
                {"action": "hold", "key": move_key, "duration_ms": round(pulse_ms)},
            )
            pulses += 1
            _sleep(context, min(0.12, max(0.0, wait_s - elapsed)))
            _sleep(context, round(pulse_ms) / 1000.0 + 0.14)
    except BaseException:
        try:
            _live_call(context, "game_input", {"action": "release_all"})
        except Exception:
            pass
        raise


