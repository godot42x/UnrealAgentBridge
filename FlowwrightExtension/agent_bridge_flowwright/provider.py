"""Flowwright Unreal provider wired to the AgentBridge bridge adapter."""

from __future__ import annotations

from pathlib import Path
from typing import Any, Mapping

from flowwright_unreal import pool as unreal_pool
from flowwright_unreal.provider import UnrealProvider

from .bridge import AgentBridgeAdapter


class AgentBridgeProvider(UnrealProvider):
    """Generic Unreal provider with AgentBridge's adapter and host profile."""

    bridge_name = "agent_bridge"
    provider_label = "Unreal"
    session_kind = "unreal"
    owner_name = "flowwright-unreal"

    def __init__(
        self,
        options: Mapping[str, Any] | None = None,
        *,
        adapter: Any | None = None,
    ) -> None:
        super().__init__(options, adapter=adapter)

    def _resolve_adapter(self, name: str) -> Any:
        normalized = (name or self.bridge_name).strip().lower()
        if normalized in {"", "agent_bridge", "agentbridge", "default"}:
            policy = (
                self.target.get("journal_policy")
                or self.options.get("journal_policy")
                or "strict"
            )
            return AgentBridgeAdapter(journal_policy=str(policy))
        return super()._resolve_adapter(name)

    def _ensure_background_reaper(
        self, project_root: str, *, interval_s: float
    ) -> dict[str, Any]:
        return unreal_pool.ensure_background_reaper(
            project_root,
            interval_s=interval_s,
            driver_module="agent_bridge_flowwright.host",
            driver_class="AgentBridgeHostDriver",
            driver_path=str(Path(__file__).resolve().parent.parent),
        )


def create_provider(options: Mapping[str, Any] | None = None) -> AgentBridgeProvider:
    return AgentBridgeProvider(options)
