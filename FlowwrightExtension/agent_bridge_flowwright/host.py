"""Unreal host-driver profile for the project-local AgentBridge plugin."""

from __future__ import annotations

from flowwright_unreal.host import UnrealHostDriver


class AgentBridgeHostDriver(UnrealHostDriver):
    """HostDriver using AgentBridge instance files, slot flag and health endpoint."""

    display_name = "AgentBridge"
    instance_subdir = ("Saved", "AgentBridge")
    instance_glob = "instance-*.json"
    slot_arg_template = "-AgentBridgeSlot={slot}"
    engine_env_vars = (
        "FLOWWRIGHT_UE_ENGINE_ROOT",
        "AGENT_BRIDGE_ENGINE",
        "UE_ENGINE_ROOT",
    )
