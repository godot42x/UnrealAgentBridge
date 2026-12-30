"""Generic headless Automation runner Action over UnrealEditor-Cmd."""

from __future__ import annotations

import json
import os
import re
import subprocess
import time
from pathlib import Path
from typing import Any

from flowwright.actions import ActionContext
from flowwright.errors import ActionError, ActionTimeout

from .common import _session_dict

_AUTOMATION_FILTER_PATTERN = re.compile(r"^[A-Za-z0-9_.\-*?]+$")


_FOUND_TESTS_PATTERN = re.compile(r"Found (\d+) automation tests? based on '([^']*)'")


_TEST_COMPLETED_PATTERN = re.compile(
    r"Test Completed\. Result=\{([^}]*)\} Name=\{([^}]*)\} Path=\{([^}]*)\}"
)


_AUTOMATION_EXIT_PATTERN = re.compile(r"\*\*\*\* TEST COMPLETE\. EXIT CODE: (\d+) \*\*\*\*")


_AUTOMATION_ERROR_PATTERN = re.compile(r"LogAutomationController: Error: (.+)$")


_AUTOMATION_RUN_ARGS = {
    "type": "object",
    "additionalProperties": False,
    "required": ["filter"],
    "properties": {
        "filter": {
            "type": "string",
            "minLength": 1,
            "maxLength": 200,
            "pattern": r"^[A-Za-z0-9_.\-*?]+$",
        },
        "timeout_s": {"type": "number", "exclusiveMinimum": 0, "maximum": 3600},
        "executable": {"type": "string", "minLength": 1},
    },
}


_AUTOMATION_TEST_SCHEMA = {
    "type": "object",
    "additionalProperties": False,
    "required": ["name", "path", "result", "passed"],
    "properties": {
        "name": {"type": "string"},
        "path": {"type": "string"},
        "result": {"type": "string"},
        "passed": {"type": "boolean"},
    },
}


_AUTOMATION_RUN_RESULT = {
    "type": "object",
    "additionalProperties": False,
    "required": [
        "ok",
        "filter",
        "exit_code",
        "automation_exit_code",
        "tests_found",
        "tests_ran",
        "tests_passed",
        "tests_failed",
        "all_passed",
        "timed_out",
        "duration_s",
        "tests",
        "command",
        "log_path",
        "result_path",
        "errors",
        "artifacts",
    ],
    "properties": {
        "ok": {"type": "boolean"},
        "filter": {"type": "string"},
        "exit_code": {"type": "integer"},
        "automation_exit_code": {"type": ["integer", "null"]},
        "tests_found": {"type": "integer"},
        "tests_ran": {"type": "integer"},
        "tests_passed": {"type": "integer"},
        "tests_failed": {"type": "integer"},
        "all_passed": {"type": "boolean"},
        "timed_out": {"type": "boolean"},
        "duration_s": {"type": "number"},
        "tests": {"type": "array", "items": _AUTOMATION_TEST_SCHEMA},
        "command": {"type": "array", "items": {"type": "string"}},
        "log_path": {"type": "string"},
        "result_path": {"type": "string"},
        "errors": {"type": "array", "items": {"type": "string"}},
        "artifacts": {"type": "array", "items": {"type": "object"}},
    },
}


_DEFAULT_EDITOR_CMD_ENV_VARS = ("FLOWWRIGHT_UNREAL_EDITOR_CMD", "UNREAL_EDITOR_CMD")


def _resolve_editor_cmd(
    project_root: Path,
    override: str | None,
    *,
    env_vars: tuple[str, ...] | list[str] | None = None,
    resolver: Any = None,
) -> Path:
    if override:
        candidate = Path(override).expanduser()
        if not candidate.is_absolute():
            candidate = project_root / candidate
        candidate = candidate.resolve()
        if not candidate.is_file():
            raise ActionError("environment", f"指定的 UnrealEditor-Cmd 不存在: {candidate}")
        return candidate

    for env_name in tuple(env_vars or _DEFAULT_EDITOR_CMD_ENV_VARS):
        raw = os.environ.get(env_name)
        if raw:
            candidate = Path(raw).expanduser().resolve()
            if candidate.is_file():
                return candidate
            raise ActionError(
                "environment", f"环境变量 {env_name} 指向的 UnrealEditor-Cmd 不存在: {candidate}"
            )

    uprojects = sorted(project_root.glob("*.uproject"))
    if not uprojects:
        raise ActionError("environment", f"{project_root} 下没有 .uproject")
    if callable(resolver):
        resolved = resolver(project_root)
        if not isinstance(resolved, Path):
            resolved = Path(str(resolved))
        if not resolved.is_file():
            raise ActionError(
                "environment", f"项目引擎解析结果不是可用文件: {resolved}"
            )
        return resolved.resolve()
    try:
        from ..host import resolve_engine_root

        engine_root = resolve_engine_root(project_root, uprojects[0])
    except Exception as exc:
        raise ActionError("environment", f"解析 Unreal Engine 路径失败: {exc}") from exc
    binaries = engine_root / "Engine" / "Binaries" / "Win64"
    for name in ("UnrealEditor-Cmd.exe", "UnrealEditor-Win64-DebugGame-Cmd.exe"):
        candidate = binaries / name
        if candidate.is_file():
            return candidate.resolve()
    raise ActionError(
        "environment",
        f"引擎目录下没有 UnrealEditor-Cmd.exe: {binaries}；可设置 UNREAL_EDITOR_CMD 或传 executable",
    )


def _tail(text: str, limit: int) -> str:
    return text[-limit:] if len(text) > limit else text


def _kill_process_tree(proc: subprocess.Popen[Any]) -> None:
    if proc.poll() is not None:
        return
    if os.name == "nt":
        try:
            subprocess.run(
                ["taskkill", "/F", "/T", "/PID", str(proc.pid)],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                timeout=15,
                check=False,
            )
        except (OSError, subprocess.TimeoutExpired):
            pass
    if proc.poll() is None:
        try:
            proc.kill()
        except OSError:
            pass
    try:
        proc.wait(timeout=10)
    except subprocess.TimeoutExpired:
        pass


def automation_run(
    context: ActionContext,
    args: dict[str, Any],
    *,
    profile: dict[str, Any] | None = None,
) -> dict[str, Any]:
    profile = dict(profile or {})
    label = str(profile.get("action_label") or "ue.automation.run")
    context.check_active()
    session = _session_dict(context)
    project_root = Path(session["project_root"])

    raw_filter = args.get("filter")
    if not isinstance(raw_filter, str) or not raw_filter.strip():
        raise ActionError("environment", f"{label} filter 必须是非空字符串")
    test_filter = raw_filter.strip()
    if not _AUTOMATION_FILTER_PATTERN.fullmatch(test_filter):
        raise ActionError(
            "environment",
            f"{label} 非法 filter（只允许字母数字与 _ . - * ?）: {raw_filter!r}",
        )

    timeout_arg = args.get("timeout_s", 900)
    if isinstance(timeout_arg, bool) or not isinstance(timeout_arg, (int, float)) or timeout_arg <= 0:
        raise ActionError("environment", f"{label} timeout_s 必须为正数")
    timeout_s = float(timeout_arg)

    executable_arg = args.get("executable")
    if executable_arg is not None and (
        not isinstance(executable_arg, str) or not executable_arg.strip()
    ):
        raise ActionError("environment", f"{label} executable 必须是非空字符串")
    editor_cmd = _resolve_editor_cmd(
        project_root,
        executable_arg.strip() if isinstance(executable_arg, str) else None,
        env_vars=profile.get("editor_cmd_env_vars"),
        resolver=profile.get("editor_cmd_resolver"),
    )
    uprojects = sorted(project_root.glob("*.uproject"))
    if not uprojects:
        raise ActionError("environment", f"{project_root} 下没有 .uproject")
    uproject = uprojects[0]

    if context.artifacts is not None:
        artifacts_dir = Path(context.artifacts).resolve()
    else:
        artifacts_dir = project_root / "Saved" / "FlowwrightArtifacts"
    artifacts_dir.mkdir(parents=True, exist_ok=True)
    safe_filter = re.sub(r"[^A-Za-z0-9_.-]+", "_", test_filter)
    log_path = artifacts_dir / f"automation-{safe_filter}.log"
    result_path = artifacts_dir / f"automation-{safe_filter}.result.json"

    command = [
        str(editor_cmd),
        str(uproject),
        f"-ExecCmds=Automation RunTests {test_filter};Quit",
        "-testexit=Automation Test Queue Empty",
        "-unattended",
        "-nop4",
        "-NoSplash",
        "-nullrhi",
        "-stdout",
        "-FullStdOutLogOutput",
    ]

    deadline = time.monotonic() + timeout_s
    if context.deadline is not None:
        deadline = min(deadline, context.deadline)

    started = time.monotonic()
    timed_out = False
    exit_code: int | None = -1
    with log_path.open("w", encoding="utf-8", errors="replace") as log_stream:
        try:
            proc = subprocess.Popen(
                command,
                cwd=str(project_root),
                stdin=subprocess.DEVNULL,
                stdout=log_stream,
                stderr=subprocess.STDOUT,
            )
        except OSError as exc:
            raise ActionError("environment", f"无法启动 UnrealEditor-Cmd: {exc}") from exc

        while True:
            exit_code = proc.poll()
            if exit_code is not None:
                break
            now = time.monotonic()
            cancelled = context.cancelled
            deadline_hit = context.deadline is not None and now >= context.deadline
            if cancelled or deadline_hit or now >= deadline:
                timed_out = True
                _kill_process_tree(proc)
                exit_code = proc.poll()
                break
            if context.cancel.wait(0.2):
                timed_out = True
                _kill_process_tree(proc)
                exit_code = proc.poll()
                break

    duration_s = round(time.monotonic() - started, 3)
    exit_code_int = int(exit_code) if exit_code is not None else -1

    text = ""
    try:
        text = log_path.read_text(encoding="utf-8", errors="replace")
    except OSError:
        pass

    found_match = _FOUND_TESTS_PATTERN.search(text)
    tests_found = int(found_match.group(1)) if found_match else 0
    echoed_filter = found_match.group(2) if found_match else ""

    tests: list[dict[str, Any]] = []
    seen_paths: set[str] = set()
    for match in _TEST_COMPLETED_PATTERN.finditer(text):
        result = match.group(1).strip()
        name = match.group(2).strip()
        path = match.group(3).strip()
        if path in seen_paths:
            continue
        seen_paths.add(path)
        tests.append(
            {
                "name": name,
                "path": path,
                "result": result,
                "passed": result.lower() in {"success", "passed", "ok"},
            }
        )

    exit_matches = _AUTOMATION_EXIT_PATTERN.findall(text)
    automation_exit_code: int | None = int(exit_matches[-1]) if exit_matches else None
    errors = [
        match.group(1).strip()
        for match in _AUTOMATION_ERROR_PATTERN.finditer(text)
        if not match.group(1).strip().startswith("Test Completed.")
    ]
    tests_ran = len(tests)
    tests_passed = sum(1 for item in tests if item["passed"])
    tests_failed = tests_ran - tests_passed
    all_passed = (
        not timed_out
        and exit_code_int == 0
        and automation_exit_code == 0
        and tests_found > 0
        and tests_ran == tests_found
        and tests_failed == 0
    )

    summary = {
        "ok": all_passed,
        "filter": test_filter,
        "exit_code": exit_code_int,
        "automation_exit_code": automation_exit_code,
        "tests_found": tests_found,
        "tests_ran": tests_ran,
        "tests_passed": tests_passed,
        "tests_failed": tests_failed,
        "all_passed": all_passed,
        "timed_out": timed_out,
        "duration_s": duration_s,
        "tests": tests,
        "command": command,
        "log_path": str(log_path.resolve()),
        "result_path": str(result_path.resolve()),
        "errors": errors[:20],
        "artifacts": [],
    }
    if context.artifacts is not None:
        summary["artifacts"].append(
            context.record_artifact(
                log_path.name,
                log_path,
                media_type="text/plain",
                role="automation-log",
                label=f"Automation {test_filter} log",
            )
        )
    result_document = dict(summary)
    result_document["echoed_filter"] = echoed_filter
    result_document["log_tail"] = _tail(text, 4000)
    result_path.write_text(
        json.dumps(result_document, ensure_ascii=False, indent=2) + "\n", encoding="utf-8"
    )
    if context.artifacts is not None:
        summary["artifacts"].append(
            context.record_artifact(
                result_path.name,
                result_path,
                media_type="application/json",
                role="automation-result",
                label=f"Automation {test_filter} result",
            )
        )

    if timed_out:
        raise ActionTimeout(
            f"{context.pointer}: 无头 Automation[{test_filter}] 超时（{timeout_s:g}s），"
            f"已终止 pid，日志: {log_path}"
        )
    if not all_passed:
        details: list[str] = []
        if exit_code_int != 0:
            details.append(f"进程退出码={exit_code_int}")
        if automation_exit_code is None:
            details.append("未解析到 **** TEST COMPLETE **** 行")
        elif automation_exit_code != 0:
            details.append(f"Automation 退出码={automation_exit_code}")
        if tests_found == 0:
            details.append("未发现匹配的自动化测试")
        if tests_failed > 0:
            failed_paths = ", ".join(
                f"{item['path']}={item['result']}" for item in tests if not item["passed"]
            )
            details.append(f"失败 {tests_failed}/{tests_ran}: {failed_paths}")
        if tests_ran != tests_found:
            details.append(f"完成 {tests_ran} != 发现 {tests_found}")
        detail_text = "；".join(details) or "自动化测试未通过"
        tail = _tail(text, 1200).strip()
        raise ActionError(
            "assertion",
            f"{context.pointer}: 无头 Automation[{test_filter}] 未通过（{detail_text}）。"
            f"日志: {log_path}；尾部: {tail}",
        )
    context.check_active()
    return summary
