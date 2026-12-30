"""Bridge contracts, AgentBridge adapter and transport for the Flowwright extension.

The extension owns both sides of the bridge contract: the small client/adapter
protocol used by the provider and Actions, and the AgentBridge implementation that
talks to the project-local plugin (HTTP ``/agent/invoke``) and its stdio sidecar.
"""

from __future__ import annotations

import json
import re
import subprocess
import sys
import urllib.error
import urllib.request
from pathlib import Path
from typing import Any, Callable, Mapping, Protocol, runtime_checkable

from . import __version__


BRIDGE_PROTOCOL_VERSION = "1"

# Flowwright Unreal bridge protocol v1 tool vocabulary. Adapters translate these
# protocol operations onto their backend (for example an HTTP/MCP bridge).
READ_ONLY_TOOLS = frozenset({"status", "editor_state"})
LIVE_TOOLS = frozenset(
    {
        "editor_open_map",
        "pie_state",
        "pie_start",
        "pie_stop",
        "game_actors",
        "game_components",
        "game_object",
        "game_reflect",
        "game_exec",
        "game_trace",
        "game_screenshot",
        "game_input",
        "game_input_bindings",
    }
)
CHANGE_JOURNAL_TOOLS = frozenset(
    {
        "change_journal_begin",
        "change_journal_end",
        "change_journal_report",
        "change_journal_discard_test_changes",
    }
)
BRIDGE_TOOL_NAMES = READ_ONLY_TOOLS | LIVE_TOOLS | CHANGE_JOURNAL_TOOLS

# Tools that can mutate on-disk assets, editor source/DLL state, or run arbitrary
# write-capable code. A session with ``asset_policy="read_only"`` rejects these
# before they reach the bridge (including batch wrappers and Python/exec escape
# hatches, which cannot prove their target is read-only).
WRITE_TOOLS = frozenset(
    {
        "create_asset",
        "import_asset",
        "set_object_property",
        "create_widget_blueprint",
        "apply_widget_tree",
        "add_widget",
        "set_widget_property",
        "compile_widget_blueprint",
        "hot_reload",
        "run_batch",
        "run_python",
        "editor_exec",
        "close_editor",
    }
)


class BridgeError(RuntimeError):
    """A bridge transport or protocol failure (connection, timeout, bad envelope)."""


class BridgeToolError(BridgeError):
    """The bridge answered with ok=false for a tool call."""

    def __init__(self, tool: str, message: str) -> None:
        self.tool = tool
        self.message = message
        super().__init__(f"Unreal bridge tool {tool!r} failed: {message}")


@runtime_checkable
class UnrealBridgeClient(Protocol):
    """Minimal live bridge client used by the provider and Actions."""

    def call(
        self,
        tool: str,
        arguments: Mapping[str, Any] | None = None,
        *,
        timeout_s: float = 120.0,
    ) -> dict[str, Any]:
        """Invoke a bridge tool and return the normalized envelope.

        Envelope keys: ``ok`` (bool), ``data`` (dict), ``error`` (str), ``logs``
        (list[str]). Implementations must raise :class:`BridgeError` on transport
        failures and may return ``ok=false`` for tool-level failures.
        """
        ...


@runtime_checkable
class UnrealBridgeAdapter(Protocol):
    """Bridge-specific policy: validation, host driver, client and dirty guard."""

    name: str

    def validate_project(self, project_root: Path) -> None:
        """Raise a configuration error if the bridge cannot serve this project."""

    def create_host_driver(self, project_root: Path, **kwargs: Any) -> Any:
        """Return the HostDriver responsible for this bridge's Editor instances."""

    def client_for_endpoint(self, endpoint: str) -> UnrealBridgeClient:
        """Create a live client bound to one validated Editor endpoint."""

    def call_readonly(
        self,
        *,
        project_root: Path,
        tool: str,
        arguments: Mapping[str, Any] | None = None,
        timeout_s: int = 60,
    ) -> dict[str, Any]:
        """Call a read-only bridge tool without requiring a live endpoint."""

    def dirty_guard(self, record: Any) -> str | tuple[str, bool] | None:
        """Return a pre-stop refusal reason for an owned Editor, or None."""


def live_client_for_session(session: Mapping[str, Any] | None) -> Any | None:
    """Resolve the injectable live bridge client from a provider session.

    Tests may inject ``session['live_client']``; the provider stores the resolved
    adapter client as ``session['bridge_client']``. A session that only carries the
    HostManager ``endpoint`` falls back to the HTTP ``/agent/invoke`` client.
    """
    if not isinstance(session, Mapping):
        return None
    injected = session.get("live_client")
    if injected is not None:
        if not callable(getattr(injected, "call", None)):
            raise BridgeError(
                "session.live_client must provide call(tool, arguments, timeout_s=...)"
            )
        return injected
    client = session.get("bridge_client")
    if client is not None:
        if not callable(getattr(client, "call", None)):
            raise BridgeError(
                "session.bridge_client must provide call(tool, arguments, timeout_s=...)"
            )
        return client
    endpoint = session.get("endpoint")
    if not endpoint:
        return None
    return HttpLiveClient(str(endpoint))


_ADAPTER_FACTORIES: dict[str, Callable[[], UnrealBridgeAdapter]] = {}


def register_adapter(name: str, factory: Callable[[], UnrealBridgeAdapter]) -> None:
    """Register a bridge adapter factory under a stable name."""
    key = str(name).strip().lower()
    if not key:
        raise ValueError("bridge adapter name must be non-empty")
    if not callable(factory):
        raise TypeError("bridge adapter factory must be callable")
    _ADAPTER_FACTORIES[key] = factory


def get_adapter(name: str) -> UnrealBridgeAdapter:
    """Instantiate a registered bridge adapter by name."""
    key = str(name or "").strip().lower()
    if not key:
        raise ValueError("bridge adapter name must be non-empty")
    factory = _ADAPTER_FACTORIES.get(key)
    if factory is None:
        registered = ", ".join(sorted(_ADAPTER_FACTORIES)) or "(none)"
        raise ValueError(
            f"unknown Unreal bridge adapter: {name!r}; registered adapters: {registered}"
        )
    adapter = factory()
    if not isinstance(adapter, UnrealBridgeAdapter):
        raise TypeError(f"bridge adapter factory {name!r} returned an invalid adapter")
    return adapter


def available_adapters() -> tuple[str, ...]:
    return tuple(sorted(_ADAPTER_FACTORIES))


def unwrap_bridge_result(
    tool: str, result: Any
) -> dict[str, Any]:
    """Validate a bridge envelope and return its data payload.

    Raises :class:`BridgeError` for a malformed result and :class:`BridgeToolError`
    when the bridge reported ``ok=false``.
    """
    if not isinstance(result, dict):
        raise BridgeError(f"Unreal bridge tool {tool!r} returned a non-object response")
    if not result.get("ok"):
        raise BridgeToolError(tool, str(result.get("error") or "unknown bridge failure"))
    data = result.get("data")
    if data is None:
        data = {}
    if not isinstance(data, dict):
        raise BridgeError(f"Unreal bridge tool {tool!r} returned non-object data")
    return dict(data)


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
