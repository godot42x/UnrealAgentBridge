"""AgentBridge Flowwright bridge adapter and transport.

This package implements the Flowwright extension side of AgentBridge: it adapts the
project-local Unreal plugin (``<project>/Plugins/AgentBridge``) and its zero-dependency
stdio sidecar to the generic ``flowwright_unreal`` middle-layer contracts
(``UnrealBridgeAdapter`` / ``UnrealBridgeClient``). The generic middle layer knows
nothing about AgentBridge; this extension depends on it, not the other way around.
"""

from __future__ import annotations

import json
import re
import subprocess
import sys
import urllib.error
import urllib.request
from pathlib import Path
from typing import Any, Mapping

from flowwright_unreal.bridge import (
    BridgeError,
    READ_ONLY_TOOLS,
    UnrealBridgeClient,
    register_adapter,
)

from . import __version__

_BACKEND_PATTERN = re.compile(r"后端:\s*([A-Za-z0-9_-]+)")


class AgentBridgeTransportError(BridgeError):
    pass


def _tool_text(tool_result: dict[str, Any]) -> str:
    chunks = []
    for item in tool_result.get("content") or []:
        if isinstance(item, dict) and item.get("type") == "text":
            text = item.get("text")
            if isinstance(text, str):
                chunks.append(text)
    return "\n".join(chunks)


def _summary_from_text(text: str) -> dict[str, Any]:
    start = text.find("{")
    if start < 0:
        return {}
    try:
        value, _ = json.JSONDecoder().raw_decode(text[start:])
    except json.JSONDecodeError:
        return {}
    return value if isinstance(value, dict) else {}


def _backend_from_text(text: str, is_error: bool) -> str:
    if is_error:
        lowered = text.lower()
        if "实例" in text or "instance" in lowered:
            return "conflict"
        return "error"
    match = _BACKEND_PATTERN.search(text)
    return match.group(1) if match else "unknown"


def _protocol_responses(stdout: str) -> list[dict[str, Any]]:
    responses: list[dict[str, Any]] = []
    for raw_line in stdout.splitlines():
        line = raw_line.strip()
        if not line:
            continue
        try:
            value = json.loads(line)
        except json.JSONDecodeError:
            continue
        if isinstance(value, dict) and value.get("jsonrpc") == "2.0":
            responses.append(value)
    return responses


def call_readonly_tool(
    *,
    project_root: Path,
    sidecar: Path,
    tool: str,
    arguments: dict[str, Any] | None = None,
    timeout_s: int = 60,
) -> dict[str, Any]:
    project_root = Path(project_root)
    sidecar = Path(sidecar)
    if tool not in READ_ONLY_TOOLS:
        raise AgentBridgeTransportError(f"工具 {tool!r} 不在只读白名单中")
    if not sidecar.is_file():
        raise AgentBridgeTransportError(f"AgentBridge sidecar 不存在: {sidecar}")

    messages = [
        {
            "jsonrpc": "2.0",
            "id": 1,
            "method": "initialize",
            "params": {
                "protocolVersion": "2024-11-05",
                "capabilities": {},
                "clientInfo": {"name": "agent_bridge_flowwright", "version": __version__},
            },
        },
        {"jsonrpc": "2.0", "method": "notifications/initialized"},
        {
            "jsonrpc": "2.0",
            "id": 2,
            "method": "tools/call",
            "params": {"name": tool, "arguments": dict(arguments or {})},
        },
    ]
    payload = "".join(json.dumps(item, ensure_ascii=True) + "\n" for item in messages)

    try:
        completed = subprocess.run(
            [sys.executable, str(sidecar)],
            cwd=str(project_root),
            input=payload,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=timeout_s,
            check=False,
        )
    except subprocess.TimeoutExpired as exc:
        raise AgentBridgeTransportError(
            f"AgentBridge {tool} 调用超时（{timeout_s}s）"
        ) from exc

    responses = _protocol_responses(completed.stdout)
    by_id = {item.get("id"): item for item in responses}
    init_response = by_id.get(1)
    call_response = by_id.get(2)
    if init_response is None or call_response is None:
        stderr = (completed.stderr or "").strip()
        stdout = (completed.stdout or "").strip()
        detail = stderr or stdout or f"returncode={completed.returncode}"
        raise AgentBridgeTransportError(
            f"AgentBridge MCP 响应不完整（tool={tool}）: {detail[-2000:]}"
        )
    if "error" in call_response:
        error = call_response["error"]
        message = error.get("message") if isinstance(error, dict) else str(error)
        raise AgentBridgeTransportError(f"AgentBridge MCP 调用失败: {message}")

    init_result = init_response.get("result") or {}
    server_info = init_result.get("serverInfo") or {}
    tool_result = call_response.get("result") or {}
    text = _tool_text(tool_result)
    is_error = bool(tool_result.get("isError"))
    summary = _summary_from_text(text) if not is_error else {}
    backend = _backend_from_text(text, is_error)
    project = summary.get("project") or summary.get("projectPath") or ""

    return {
        "ok": not is_error,
        "is_error": is_error,
        "backend": backend,
        "project": str(project),
        "summary": summary,
        "text": text,
        "server_name": str(server_info.get("name") or ""),
        "server_version": str(server_info.get("version") or ""),
        "protocol_version": str(init_result.get("protocolVersion") or ""),
    }


def call_live_tool(
    *,
    endpoint: str,
    tool: str,
    arguments: dict[str, Any] | None = None,
    timeout_s: float = 120.0,
) -> dict[str, Any]:
    """在已知的 live 编辑器端点上调用一个引擎内工具（不走 sidecar 冷启动）。

    端点由 HostManager 的 HostDriver 发现/拉起的实例给出，身份已在 acquire 阶段校验。
    返回统一信封：{ok, backend, data, error, logs}；失败由调用方转成 ActionError，
    避免任何静默吞错。
    """
    base = endpoint.rstrip("/")
    if not base.startswith(("http://", "https://")):
        raise AgentBridgeTransportError(f"非法 endpoint: {endpoint!r}")
    body = json.dumps(
        {"tool": tool, "args": dict(arguments or {})},
        ensure_ascii=False,
    ).encode("utf-8")
    request = urllib.request.Request(
        base + "/agent/invoke",
        data=body,
        headers={"Content-Type": "application/json"},
        method="POST",
    )
    try:
        with urllib.request.urlopen(request, timeout=timeout_s) as response:
            raw = response.read().decode("utf-8", errors="replace")
    except urllib.error.HTTPError as exc:
        detail = exc.read().decode("utf-8", errors="replace")
        raise AgentBridgeTransportError(
            f"AgentBridge live 端点返回 HTTP {exc.code}（tool={tool}）: {detail[:1000]}"
        ) from exc
    except (urllib.error.URLError, TimeoutError, OSError) as exc:
        raise AgentBridgeTransportError(
            f"无法连接 AgentBridge live 端点 {base}（tool={tool}）: {exc}"
        ) from exc

    try:
        payload = json.loads(raw)
    except json.JSONDecodeError as exc:
        raise AgentBridgeTransportError(
            f"AgentBridge live 响应不是合法 JSON（tool={tool}）: {raw[:300]}"
        ) from exc
    if not isinstance(payload, dict):
        raise AgentBridgeTransportError(f"AgentBridge live 响应不是 JSON 对象（tool={tool}）")

    data = payload.get("data")
    return {
        "ok": bool(payload.get("ok")),
        "backend": "live",
        "data": data if isinstance(data, dict) else {},
        "error": str(payload.get("error") or ""),
        "logs": [str(item) for item in (payload.get("logs") or [])],
    }


class HttpLiveClient:
    """The default live transport: POST /agent/invoke on one validated endpoint."""

    def __init__(self, endpoint: str) -> None:
        self.endpoint = str(endpoint)

    def call(
        self,
        tool: str,
        arguments: dict[str, Any] | None = None,
        *,
        timeout_s: float = 120.0,
    ) -> dict[str, Any]:
        return call_live_tool(
            endpoint=self.endpoint,
            tool=tool,
            arguments=arguments,
            timeout_s=timeout_s,
        )


def live_client_for_session(session: Mapping[str, Any] | None) -> Any | None:
    """Resolve the injectable live client for an AgentBridge provider session.

    Tests inject ``live_client``; generic providers may store ``bridge_client``.
    Production sessions fall back to the endpoint returned by HostManager.
    """
    if not isinstance(session, Mapping):
        return None
    client = session.get("live_client") or session.get("bridge_client")
    if client is not None:
        if not callable(getattr(client, "call", None)):
            raise AgentBridgeTransportError(
                "session live client must provide call(tool, arguments, timeout_s=...)"
            )
        return client
    endpoint = session.get("endpoint")
    if not endpoint:
        return None
    return HttpLiveClient(str(endpoint))


JOURNAL_POLICIES = ("strict", "warn", "off")


def _normalize_journal_policy(policy: Any) -> str:
    normalized = str(policy or "strict").strip().lower()
    if normalized not in JOURNAL_POLICIES:
        raise ValueError(
            f"unknown journal_policy {policy!r}; expected one of {', '.join(JOURNAL_POLICIES)}"
        )
    return normalized


def agent_bridge_dirty_guard(
    record: Any,
    *,
    call: Any | None = None,
    endpoint: str = "",
    journal_policy: str = "strict",
) -> str | tuple[str, bool] | None:
    """Classify Editor dirty state through AgentBridge change-journal tools.

    Confirmed user dirty edits always return ``(reason, True)`` (permanent handoff).
    Test-owned dirty packages are discarded before allowing the stop. When the journal
    is unavailable or a write cannot be attributed to a package:

    - ``strict`` preserves the Editor (permanent handoff when dirty/unattributed);
    - ``warn`` keeps the Editor with a non-permanent retryable reason when it cannot
      determine ownership, allowing a later check after the condition clears;
    - ``off`` ignores missing-journal/unattributed uncertainty and uses the normal
      test-dirty discard path (confirmed user dirty still hands off).

    ``journal_policy`` is explicit target configuration (default ``strict``).
    """
    policy = _normalize_journal_policy(journal_policy)
    port = getattr(record, "data", {}).get("port")
    endpoint = endpoint or str(getattr(record, "data", {}).get("endpoint") or "")
    if not endpoint and isinstance(port, int) and 0 < port < 65536:
        endpoint = f"http://127.0.0.1:{port}"
    if not endpoint:
        return None
    caller = call or call_live_tool

    def call_tool(tool: str, arguments: dict[str, Any] | None = None) -> dict[str, Any] | None:
        try:
            return caller(
                endpoint=endpoint,
                tool=tool,
                arguments=dict(arguments or {}),
                timeout_s=8.0,
            )
        except Exception:
            return None

    report_result = call_tool("change_journal_report")
    report: dict[str, Any] = {}
    if report_result and report_result.get("ok"):
        data = report_result.get("data")
        if isinstance(data, Mapping):
            report = dict(data)
    user_dirty = [
        str(item)
        for item in (report.get("preExistingDirty") or report.get("userDirty") or [])
        if str(item)
    ]
    test_dirty = [
        str(item)
        for item in (report.get("testDirty") or report.get("testOwnedDirty") or [])
        if str(item)
    ]
    if user_dirty:
        listed = ", ".join(user_dirty[:8])
        more = f" (+{len(user_dirty) - 8})" if len(user_dirty) > 8 else ""
        return (
            f"handed off to human: user unsaved edits preserved ({listed}{more})",
            True,
        )
    unattributed = [
        str(item)
        for item in (report.get("unattributedMutations") or [])
        if str(item)
    ]
    report_dirty = report.get("dirtyPackages") or []
    has_dirty = bool(test_dirty or report_dirty)
    if unattributed and has_dirty and policy != "off":
        listed = ", ".join(unattributed[:8])
        reason = (
            "unattributed write(s) during test session "
            f"({listed}); dirty packages present and journal policy={policy}"
        )
        if policy == "strict":
            return ("handed off to human: " + reason, True)
        return (reason, False)
    if test_dirty:
        cleanup = call_tool("change_journal_discard_test_changes", {})
        if cleanup and cleanup.get("ok"):
            return None
        detail = str((cleanup or {}).get("error") or "")
        return "failed to discard test-owned changes" + (f": {detail}" if detail else "")
    if report:
        return None
    if policy == "off":
        return None
    state = call_tool("editor_state")
    if state is None:
        return (
            "dirty state unavailable while editor endpoint is unreachable "
            f"(journal policy={policy})",
            False,
        )
    if not state.get("ok"):
        return (
            "dirty state unavailable: "
            f"{state.get('error') or 'unknown error'} (journal policy={policy})",
            False,
        )
    state_data = state.get("data") if isinstance(state.get("data"), Mapping) else {}
    dirty = state_data.get("dirtyPackages")
    dirty_count = state_data.get("dirtyPackageCount")
    dirty_present = bool(
        (isinstance(dirty_count, int) and dirty_count > 0)
        or (isinstance(dirty, list) and dirty)
    )
    if dirty_present:
        names = ", ".join(str(item) for item in (dirty or [])[:8])
        suffix = f" ({names})" if names else ""
        if policy == "strict":
            return (
                "handed off to human: dirty packages present but change journal is unavailable"
                + suffix,
                True,
            )
        return (
            "dirty packages present but change journal is unavailable "
            f"(journal policy={policy})" + suffix,
            False,
        )
    return None


class AgentBridgeAdapter:
    """Default UE < 5.8 adapter for the independently installed AgentBridge plugin."""

    name = "agent_bridge"

    def __init__(self, journal_policy: str = "strict") -> None:
        self.journal_policy = _normalize_journal_policy(journal_policy)

    def sidecar_path(self, project_root: Path) -> Path:
        return Path(project_root) / "Plugins" / "AgentBridge" / "Tools" / "agent_bridge.py"

    def validate_project(self, project_root: Path) -> None:
        sidecar = self.sidecar_path(project_root)
        if not sidecar.is_file():
            raise FileNotFoundError(
                f"AgentBridge sidecar not found: {sidecar}; install the AgentBridge / "
                "UnrealAgentBridge UE plugin repository into this project or select "
                "another bridge adapter"
            )

    def create_host_driver(self, project_root: Path, **kwargs: Any) -> Any:
        from .host import AgentBridgeHostDriver

        kwargs.setdefault("dirty_guard", self.dirty_guard)
        return AgentBridgeHostDriver(project_root, **kwargs)

    def client_for_endpoint(self, endpoint: str) -> UnrealBridgeClient:
        return HttpLiveClient(endpoint)

    def call_readonly(
        self,
        *,
        project_root: Path,
        tool: str,
        arguments: Mapping[str, Any] | None = None,
        timeout_s: int = 60,
    ) -> dict[str, Any]:
        return call_readonly_tool(
            project_root=project_root,
            sidecar=self.sidecar_path(project_root),
            tool=tool,
            arguments=dict(arguments or {}),
            timeout_s=timeout_s,
        )

    def dirty_guard(self, record: Any) -> str | tuple[str, bool] | None:
        return agent_bridge_dirty_guard(record, journal_policy=self.journal_policy)


register_adapter("agent_bridge", AgentBridgeAdapter)
