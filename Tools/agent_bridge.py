#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
Agent Bridge MCP Server
=======================

把编辑器能力以 MCP 工具形式暴露给外部 agent（Claude Code / Codex / Cursor）。

设计核心：**传输分离，语义统一**
    MCP 协议只存在于本进程（stdio）。业务在引擎侧，只有两个宿主：
      - 在线（编辑器开着）  → POST 127.0.0.1:<port>/agent/invoke   （编辑器插件）
      - 离线（引擎没开）    → UnrealEditor-Cmd.exe -run=AgentBridgeCommandlet
    两条路径都进 AgentTools::InvokeFromString，工具名与参数完全一致，
    所以切换后端只改变延迟，不改变行为。

用法（.mcp.json）——只有 command/args，没有任何 env 是必需的：
    {
      "mcpServers": {
        "agent-bridge": {
          "command": "py",
          "args": ["-3", "C:/path/to/MyProject/Plugins/AgentBridge/Tools/agent_bridge.py"]
        }
      }
    }

环境变量：
    AGENT_BRIDGE_PROJECT  .uproject 路径（默认向上查找）
    UNREAL_EDITOR_CMD     无头执行用的 UnrealEditor-Cmd.exe
    AGENT_BRIDGE_ENGINE   引擎根目录（默认查注册表 Builds 键）
    AGENT_BRIDGE_TIMEOUT  离线单次调用超时秒数（默认 900）
    AGENT_BRIDGE_ENABLE_PYTHON
                          是否暴露 run_python 工具（默认 0=不暴露）。
                          这是**第一道门禁**（让 agent 看不见入口）；第二道门禁在引擎侧
                          （AgentBridge.EnablePython CVar / -AgentBridgeEnablePython），两道都要开。

端口没有配置项：插件从 8731 起自动挑第一个空闲端口，并把 (pid, port, 工程绝对路径)
写到 <Project>/Saved/AgentBridge/instance-<pid>.json，每 5 秒刷新心跳。
本文件按「工程绝对路径」找自己的实例，所以同机多项目并存也不会连错。

命令行：
    agent_bridge.py              以 MCP stdio server 方式运行（默认）
    agent_bridge.py --doctor     自检：打印配置解析结果与连通性，然后退出
    agent_bridge.py --print-config
                                 输出可直接粘进 .mcp.json 的配置片段
    agent_bridge.py --version    打印版本
"""

import datetime
import json
import os
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
import uuid


def _warn_if_store_stub():
    """
    如果本进程是被 Microsoft Store 的 python stub（WindowsApps\\python.exe）拉起来的，
    子进程会不可靠（cold-launch 时不继承环境）。这里只提示，不尝试自动换解释器。

    入口用 `py -3`（Python Launcher）就不会有这个情况，所以正常情况下不会触发。
    """
    exe = os.path.abspath(sys.executable or "")
    if "windowsapps" in exe.lower():
        sys.stderr.write(
            "[agent-bridge] WARNING: running under the Microsoft Store python stub:\n"
            "  %s\n"
            "  Use \"command\": \"py\" with args [\"-3\", ...] in .mcp.json instead.\n" % exe)
        sys.stderr.flush()


_warn_if_store_stub()

SERVER_NAME = "agent-bridge"
SERVER_VERSION = "0.3.0"
PROTOCOL_VERSION = "2024-11-05"

DEFAULT_PORT = 8731
DEFAULT_OFFLINE_TIMEOUT = 900
HEALTH_TIMEOUT = 2.0
CALL_TIMEOUT = 300.0

# 插件每 5s 刷新一次心跳；判 30s 过期留足余量——
# 游戏线程被 Live Coding 编译卡住时心跳会停，用 pid 存活做二次确认。
INSTANCE_HEARTBEAT_TTL = 30.0

# 但 pid 存活不能无限期兜底：进程退出后 pid 会被系统复用，
# 陈旧记录可能一直"看起来活着"。超过这个时长一律当残留。
INSTANCE_HARD_TTL = 300.0

def _find_project_root():
    """
    从本文件位置向上找含 *.uproject 的目录，作为工程根。

    不能写死"向上两级"：这个脚本随插件走（Plugins/AgentBridge/Tools/），
    但插件目录本身是可以整体挪动的，层级不固定。向上找 .uproject 才是稳定的判据。
    """
    current = os.path.dirname(os.path.abspath(__file__))
    for _ in range(8):  # 到盘符根为止，避免无限上溯
        try:
            entries = os.listdir(current)
        except OSError:
            break
        if any(name.endswith(".uproject") for name in entries):
            return current
        parent = os.path.dirname(current)
        if parent == current:
            break
        current = parent
    # 兜底：找不到就取上两级，让后续逻辑给出可读错误
    return os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".."))


PROJECT_ROOT = _find_project_root()

# 会改动磁盘/资产内存的工具。写操作遇到真编辑器时要额外确认，
# 因为编辑器里可能有人的未保存改动，agent 写进去会和人工操作互相覆盖。
WRITE_TOOLS = frozenset(["import_asset", "set_object_property", "create_asset", "run_python"])


def log(msg):
    """日志只能走 stderr —— stdout 是 MCP 协议通道，混入任何字符都会让客户端解析失败。"""
    sys.stderr.write("[agent-bridge] %s\n" % msg)
    sys.stderr.flush()


class Config:
    def __init__(self):
        # 端口是固定常量，刻意不读环境变量。
        # 允许从 N 个地方改端口，就等于要求 harness 与引擎两边保持对齐；
        # 对不齐时不会报错，只会静默退回离线（表现为"很慢"）。插件启用即监听，
        # 两边都用同一个常量，就不存在"配置对齐"这件事。
        self.port = DEFAULT_PORT
        self.project = os.environ.get("AGENT_BRIDGE_PROJECT") or self._find_uproject()
        self.editor_cmd = os.environ.get("UNREAL_EDITOR_CMD") or self._guess_editor_cmd()
        self.offline_timeout = int(os.environ.get("AGENT_BRIDGE_TIMEOUT", DEFAULT_OFFLINE_TIMEOUT))
        # 第一道门禁：默认不暴露 run_python。设为 1 才让 agent 看见这个工具。
        # 注意这不代表脚本一定能跑——引擎侧还有第二道门禁（AgentBridge.EnablePython）。
        self.enable_python = os.environ.get("AGENT_BRIDGE_ENABLE_PYTHON", "0").strip() in ("1", "true", "TRUE", "yes")
        # 显式 slot 选择：同一工程有多个暖 Editor 时用 AGENT_BRIDGE_SLOT 或 --slot 指定
        # 要路由到哪个实例（例如 slot-0 / slot-1）；未指定时多实例仍拒绝猜测。
        self.slot = os.environ.get("AGENT_BRIDGE_SLOT", "").strip()
        # 写操作是否允许打到"真编辑器"上。默认禁止：编辑器里可能有人的未保存改动，
        # agent 直接写会与人工操作互相覆盖，且这种覆盖不留痕迹。
        self.allow_editor_write = os.environ.get("AGENT_BRIDGE_ALLOW_EDITOR_WRITE", "0").strip() in (
            "1", "true", "TRUE", "yes")
        # 命令行编译超时。UBT 全量构建可能十几分钟（含链接），默认给足。
        self.build_timeout = int(os.environ.get("AGENT_BRIDGE_BUILD_TIMEOUT", 1800))

    @staticmethod
    def _find_uproject():
        if not os.path.isdir(PROJECT_ROOT):
            return ""
        for name in os.listdir(PROJECT_ROOT):
            if name.endswith(".uproject"):
                return os.path.join(PROJECT_ROOT, name)
        return ""

    def _guess_editor_cmd(self):
        """
        优先选与项目 Binaries 同配置的 Cmd 可执行文件。
        只有 DebugGame 产物时用默认的 UnrealEditor-Cmd.exe 会因模块配置不匹配而失败。
        """
        engine_root = self._resolve_engine_root()
        if not engine_root:
            return ""

        bin_dir = os.path.join(engine_root, "Engine", "Binaries", "Win64")
        if not os.path.isdir(bin_dir):
            return ""

        candidates = [
            name for name in os.listdir(bin_dir)
            if name.startswith("UnrealEditor-Win64-") and name.endswith("-Cmd.exe")
        ]
        candidates.sort(key=lambda n: 0 if "DebugGame" in n else 1)
        candidates.append("UnrealEditor-Cmd.exe")

        for name in candidates:
            path = os.path.join(bin_dir, name)
            if os.path.isfile(path):
                return path
        return ""

    def _resolve_engine_root(self):
        if os.environ.get("AGENT_BRIDGE_ENGINE"):
            return os.environ["AGENT_BRIDGE_ENGINE"]

        props = os.path.join(PROJECT_ROOT, "Intermediate", "ProjectFiles", "UECommon.props")
        if os.path.isfile(props):
            try:
                with open(props, "r", encoding="utf-8", errors="ignore") as handle:
                    text = handle.read()
                start = text.find("<EnginePath>")
                if start >= 0:
                    start += len("<EnginePath>")
                    end = text.find("</EnginePath>", start)
                    if end > start:
                        return text[start:end].strip()
            except OSError:
                pass

        # 源码构建的引擎不在 Launcher 安装表里，只能查注册表 Builds 键
        try:
            import winreg

            association = ""
            if self.project and os.path.isfile(self.project):
                with open(self.project, "r", encoding="utf-8-sig", errors="ignore") as handle:
                    association = (json.load(handle).get("EngineAssociation") or "").strip()

            with winreg.OpenKey(winreg.HKEY_CURRENT_USER, r"Software\Epic Games\Unreal Engine\Builds") as key:
                count = winreg.QueryInfoKey(key)[1]
                found = []
                for index in range(count):
                    name, value, _ = winreg.EnumValue(key, index)
                    if value and os.path.isdir(value):
                        found.append((name, value))
                for name, value in found:
                    if association and association.lower() == name.lower():
                        return value
                if found:
                    return found[0][1]
        except Exception:
            pass

        return ""


class BridgeError(Exception):
    pass


def _instances_dir(config):
    """插件写实例身份文件的目录：<Project>/Saved/AgentBridge/"""
    if not config.project:
        return None
    return os.path.join(os.path.dirname(os.path.abspath(config.project)), "Saved", "AgentBridge")


def _normalize_path(path):
    """路径比较用的归一化：正斜杠 + 小写（Windows 路径大小写不敏感）。"""
    if not path:
        return ""
    return os.path.normcase(os.path.abspath(path)).replace("\\", "/")


def _parse_utc(text):
    """
    解析插件的 ISO8601 UTC 时间戳（形如 2026-10-25T09:05:12.345Z）。

    不直接用 strptime：毫秒位数不一定，且 fromisoformat 对 +00:00 更省事。
    """
    if not text:
        return None
    cleaned = text.strip()
    if cleaned.endswith("Z"):
        cleaned = cleaned[:-1] + "+00:00"
    # 去掉秒之后的小数位（fromisoformat 只接受 3 或 6 位）
    if "." in cleaned:
        before, after = cleaned.split(".", 1)
        index = 0
        while index < len(after) and after[index].isdigit():
            index += 1
        cleaned = before + after[index:]
    try:
        return datetime.datetime.fromisoformat(cleaned)
    except Exception:
        return None


def _pid_alive(pid):
    """进程还活着吗？只在心跳过期时才调用（正常路径不付这个成本）。"""
    if not pid:
        return False
    if os.name != "nt":
        try:
            os.kill(pid, 0)
            return True
        except OSError:
            return False
    try:
        out = subprocess.run(
            ["tasklist", "/FI", "PID eq %d" % int(pid), "/NH"],
            capture_output=True, text=True, timeout=10).stdout
        return str(int(pid)) in out
    except Exception:
        # 判断不了就倾向于"还活着"：宁可多等一次心跳，也不要误判成离线
        return True


def read_instances(config):
    """
    读本工程的所有编辑器实例。

    为什么用"实例文件 + 心跳"而不是写死端口：端口是插件自动挑的，
    同机开两个项目时两个实例会落在不同端口上。**工程绝对路径才是身份**——
    这是唯一能回答"哪个实例是我要操作的"的判据，端口不行。

    返回 (alive, stale)：
      alive  —— 心跳新鲜，或心跳过期但进程仍在（游戏线程被长任务卡住时会这样）
      stale  —— 心跳过期且进程已不在（崩溃/强杀留下的残留）
    """
    directory = _instances_dir(config)
    alive, stale = [], []
    if not directory or not os.path.isdir(directory):
        return alive, stale

    local_project = _normalize_path(config.project)
    now = datetime.datetime.now(datetime.timezone.utc)

    for name in os.listdir(directory):
        if not (name.startswith("instance-") and name.endswith(".json")):
            continue
        path = os.path.join(directory, name)
        try:
            with open(path, "r", encoding="utf-8") as handle:
                data = json.load(handle)
        except Exception:
            continue

        # 只认本工程的实例。别的项目不知道我们在哪，也不该被我们操作。
        if _normalize_path(data.get("projectPath") or "") != local_project:
            continue

        try:
            data["port"] = int(data.get("port"))
            data["pid"] = int(data.get("pid"))
        except (TypeError, ValueError):
            continue
        if not (0 < data["port"] < 65536):
            continue

        beat = _parse_utc(data.get("heartbeatUtc"))
        age = (now - beat).total_seconds() if beat else None

        if age is not None and age <= INSTANCE_HEARTBEAT_TTL:
            alive.append(data)          # 心跳新鲜
        elif age is not None and age > INSTANCE_HARD_TTL:
            stale.append(data)          # 太久没心跳，pid 复用也不该让它复活
        elif _pid_alive(data["pid"]):
            alive.append(data)          # 心跳停了但进程还在（例如编译卡住游戏线程）
        else:
            stale.append(data)

    # 同一端口上的多条记录是"同一个端点"，不是多个实例。
    # 编辑器会派生多于一个进程（启动器 + 实体进程）且它们都加载插件，
    # 每个都会写一份文件；把它们当多个实例会导致一启动就误报冲突。
    by_port = {}
    for item in alive:
        previous = by_port.get(item["port"])
        if previous is None or (item.get("heartbeatUtc") or "") > (previous.get("heartbeatUtc") or ""):
            by_port[item["port"]] = item
    alive = list(by_port.values())

    return alive, stale


class LiveBackend:
    """编辑器进程内端点：低延迟，且能看到编辑器当前内存状态（未保存改动也可读）。"""

    name = "live"

    def __init__(self, config):
        self.config = config
        self.base = "http://127.0.0.1:%d" % config.port
        self.instances = []       # 本工程当前活着的实例
        self.stale = []           # 崩溃残留
        self.conflict = []        # 同一工程有多个实例——危险状态，不自动选
        self.selected = None      # 当前路由到的实例
        self.missing_slot = ""    # 显式指定了 slot 但没找到对应实例

    @staticmethod
    def _matches_slot(item, slot):
        item_slot = str(item.get("slot") or "").strip()
        if item_slot == slot:
            return True
        # 兼容旧版无 slot 字段的实例：按 slot-0 处理（与 HostDriver 一致）。
        return slot == "slot-0" and not item_slot

    def available_slots(self):
        return sorted({str(item.get("slot") or "").strip() for item in self.instances})

    def resolve(self):
        """
        确定该连哪个实例。返回 True 表示已确定。

        规则：
          指定了 slot（--slot / AGENT_BRIDGE_SLOT）→ 只匹配该 slot 的实例
          1 个实例   → 用它
          0 个实例   → 回退到常量端口（兼容插件未写文件的情况，例如首次启动的十几秒）
          >1 个实例  → 不算"确定"。同工程的多个编辑器各持一份资产内存，
                       保存时会互相静默覆盖。这时**必须由人决定留哪个**（或显式指定
                       slot），所以这里记下冲突、让上层给出明确提示，而不是随便挑一个。

        每次都重新读目录、不做永久缓存：用户可能中途关掉一个实例，
        缓存住"冲突"会让后续调用一直失败。
        """
        self.conflict = []
        self.missing_slot = ""
        self.selected = None
        alive, stale = read_instances(self.config)
        self.instances = alive
        self.stale = stale

        requested_slot = str(getattr(self.config, "slot", "") or "").strip()
        if requested_slot:
            matching = [
                item for item in alive
                if self._matches_slot(item, requested_slot)
            ]
            if len(matching) == 1:
                self.selected = matching[0]
                self.base = "http://127.0.0.1:%d" % matching[0]["port"]
                return True
            if len(matching) > 1:
                self.conflict = matching
                return False
            self.missing_slot = requested_slot
            return False

        if len(alive) == 1:
            self.selected = alive[0]
            self.base = "http://127.0.0.1:%d" % alive[0]["port"]
            return True

        if len(alive) > 1:
            self.conflict = alive
            return False

        self.base = "http://127.0.0.1:%d" % self.config.port
        return True  # 无实例文件时保持常量端口

    def probe(self):
        """
        用 /agent/health 探活：该路由不访问 UObject、不进游戏线程，
        编辑器正在编译或加载大资产时仍能快速返回，比发一次 ping 工具更可靠。

        端口来自实例发现（见 resolve）；探不通通常是编辑器还在启动——
        路由绑定比端口监听晚十几秒。
        """
        if not self.resolve():
            return False  # 多实例冲突：不猜
        try:
            with urllib.request.urlopen(self.base + "/agent/health", timeout=HEALTH_TIMEOUT) as response:
                payload = json.loads(response.read().decode("utf-8"))
            return bool(payload.get("ok"))
        except Exception:
            return False

    def identify(self):
        """
        连上的是谁？

        同端口上可能有三种进程：真编辑器、常驻无头宿主、别人的工程。
        不加区分就往里写资产，等于把改动写进一个"不知道是谁"的进程——
        这是本工具最危险的一种错误，因为它不报错，只是默默地写错了地方。

        返回 dict：{"pid":.., "project":.., "host":..} 或 None（探不通）。
        health 不返回这些，只能发一次 ping（会进游戏线程，但有身份数据）。
        """
        try:
            result = self.call("ping", {})
        except Exception:
            return None
        data = result.get("data") or {}
        return {
            "pid": data.get("pid"),
            "project": data.get("project"),
            "projectPath": data.get("projectPath"),
            "host": data.get("host"),
        }

    def call(self, tool, args):
        body = json.dumps({"tool": tool, "args": args}, ensure_ascii=False).encode("utf-8")
        request = urllib.request.Request(
            self.base + "/agent/invoke",
            data=body,
            headers={"Content-Type": "application/json"},
            method="POST",
        )
        try:
            with urllib.request.urlopen(request, timeout=CALL_TIMEOUT) as response:
                raw = response.read().decode("utf-8")
        except urllib.error.HTTPError as exc:
            raw = exc.read().decode("utf-8", errors="replace")
            if not raw:
                raise BridgeError("编辑器端点返回 HTTP %s（无响应体）" % exc.code)
        except urllib.error.URLError as exc:
            raise BridgeError("无法连接编辑器端点 %s: %s" % (self.base, exc.reason))

        try:
            result = json.loads(raw)
        except ValueError:
            raise BridgeError("端点响应不是合法 JSON: %s" % raw[:200])

        result.setdefault("backend", "live")
        return result


class OfflineBackend:
    """
    引擎没开时的宿主：拉起无头进程跑同一个工具。

    代价是每次完整启动一次引擎。因此离线场景应优先用 run_batch 把多个操作
    塞进一次进程，而不是逐条小改。
    """

    name = "offline"

    def __init__(self, config):
        self.config = config
        if not config.project:
            raise BridgeError("找不到 .uproject，无法离线执行")
        if not config.editor_cmd:
            raise BridgeError(
                "找不到 UnrealEditor-Cmd.exe：请设置 UNREAL_EDITOR_CMD 或 AGENT_BRIDGE_ENGINE"
            )

    def probe(self):
        return True

    def call(self, tool, args):
        work_dir = os.path.join(tempfile.gettempdir(), "agent-bridge")
        os.makedirs(work_dir, exist_ok=True)
        token = uuid.uuid4().hex
        request_path = os.path.join(work_dir, "%s.req.json" % token)
        response_path = os.path.join(work_dir, "%s.resp.json" % token)

        with open(request_path, "w", encoding="utf-8") as handle:
            json.dump({"tool": tool, "args": args}, handle, ensure_ascii=False)

        command = [
            self.config.editor_cmd,
            self.config.project,
            "-run=AgentBridgeCommandlet",
            "-Request=%s" % request_path,
            "-Response=%s" % response_path,
            "-unattended",
            "-nop4",
            "-NoSplash",
            "-stdout",
            "-FullStdOutLogOutput",
            "-NoSound",
        ]

        # 引擎侧 Python 门禁的开关要跟着进程走。sidecar 侧的 AGENT_BRIDGE_ENABLE_PYTHON
        # 已经表达了"允许执行 Python"的意图，离线时把它翻译成引擎能识别的命令行开关，
        # 否则离线路径下引擎侧门禁永远打不开，run_python 在离线模式是死的。
        if self.config.enable_python:
            command.append("-AgentBridgeEnablePython")

        log("离线执行 %s（需完整启动引擎，请等待）" % tool)
        started = time.time()
        completed = None
        try:
            completed = subprocess.run(
                command, capture_output=True, timeout=self.config.offline_timeout, cwd=PROJECT_ROOT
            )
        except subprocess.TimeoutExpired:
            raise BridgeError("离线执行超时（%ds）：%s" % (self.config.offline_timeout, tool))

        elapsed = time.time() - started

        if not os.path.isfile(response_path):
            tail = b""
            if completed is not None:
                tail = (completed.stderr or completed.stdout or b"")[-1500:]
            raise BridgeError(
                "离线执行未产出响应文件（退出码 %s，耗时 %.0fs）。引擎日志尾部:\n%s"
                % (getattr(completed, "returncode", "?"), elapsed, tail.decode("utf-8", errors="replace"))
            )

        with open(response_path, "r", encoding="utf-8") as handle:
            result = json.load(handle)

        for path in (request_path, response_path):
            try:
                os.remove(path)
            except OSError:
                pass

        result.setdefault("backend", "offline")
        result["elapsedSeconds"] = round(elapsed, 1)
        return result


class Router:
    """
    后端选择：每次调用前探活，不缓存。

    agent 的长会话里编辑器可能被打开或关闭；缓存会导致"编辑器明明开着却去跑 commandlet"，
    进而让无头进程与编辑器抢同一批 .uasset。
    """

    def __init__(self, config):
        self.config = config
        self.live = LiveBackend(config)
        self._offline = None

    def backend_for_call(self, force=None):
        if force == "offline":
            return self.offline()
        if force == "live":
            return self.live
        return self.live if self.live.probe() else self.offline()

    def offline(self):
        if self._offline is None:
            self._offline = OfflineBackend(self.config)
        return self._offline


# ────────────────────────────────────────────────────────────────
# 工具定义（名字与引擎侧 tool 一一对应，status ↔ ping、run_batch ↔ batch）
# ────────────────────────────────────────────────────────────────
def _backend_param():
    return {
        "type": "string",
        "enum": ["auto", "live", "offline"],
        "description": "auto=编辑器开着走编辑器，否则无头执行；live/offline 用于强制指定",
    }


def _vcs_param():
    return {
        "type": "string",
        "enum": ["warn", "strict"],
        "description": "版本控制门禁：warn=记录风险仍写入（默认），strict=有风险即拒绝",
    }


# ────────────────────────────────────────────────────────────────
# 编译：一个工具名，两条实现路径
# ────────────────────────────────────────────────────────────────
#
# "改 cpp → 重载 → 改蓝图/表格"这条链上，重载手段取决于编辑器开没开，
# 两者能力**不等价**，必须区分：
#
#   编辑器开着 → Live Coding 热重载（引擎内 hot_reload 工具）
#                秒级；只补丁函数体；不能新增 UCLASS/USTRUCT/UENUM；
#                不写磁盘上的 DLL/PDB（只改进程内存）
#
#   编辑器关着 → Build.bat 命令行（本文件直接调）
#                分钟级；完整 UBT 编译，能新增反射类型、改头文件；
#                产出真实 DLL/PDB，之后开编辑器直接生效
#
# 所以"能不能加 USTRUCT"这类问题的答案是：关掉编辑器走命令行。

DEFAULT_BUILD_CONFIG = "DebugGame"


def _resolve_build_target(config):
    """
    推导构建目标名（Editor 类型的 Target）。

    不硬编码项目名：本插件要与具体项目解耦。做法是在 <Project>/Source 下找
    `*.Target.cs`，取其中声明了 `Type = TargetType.Editor` 的那个——文件名去掉
    `.Target.cs` 就是目标名（如 `MyProjectEditor.Target.cs` → `MyProjectEditor`）。

    找不到就返回空串，由调用方要求显式传 target。
    """
    source_dir = os.path.join(PROJECT_ROOT, "Source")
    if not os.path.isdir(source_dir):
        return ""

    # 优先匹配 "<ProjectName>Editor"，其次任何 Editor 类型目标
    editor_targets = []
    try:
        for name in os.listdir(source_dir):
            if not name.endswith(".Target.cs"):
                continue
            path = os.path.join(source_dir, name)
            try:
                with open(path, "r", encoding="utf-8", errors="ignore") as handle:
                    text = handle.read()
            except OSError:
                continue
            if "TargetType.Editor" not in text:
                continue
            editor_targets.append(name[: -len(".Target.cs")])
    except OSError:
        return ""

    if not editor_targets:
        return ""
    project_name = os.path.splitext(os.path.basename(config.project or ""))[0]
    for candidate in editor_targets:
        if project_name and candidate.lower() == (project_name + "Editor").lower():
            return candidate
    return sorted(editor_targets)[0]


def _resolve_build_batch(config):
    """
    找 Build.bat。优先用工程自身记录的引擎路径，其次按编辑器路径反推。

    不硬编码引擎位置：源码构建的引擎路径因人而异，
    Intermediate/ProjectFiles/UECommon.props 才是可靠来源。
    """
    candidates = []

    props = os.path.join(PROJECT_ROOT, "Intermediate", "ProjectFiles", "UECommon.props")
    if os.path.isfile(props):
        try:
            with open(props, "r", encoding="utf-8", errors="ignore") as handle:
                text = handle.read()
            start = text.find("<EnginePath>")
            if start >= 0:
                start += len("<EnginePath>")
                end = text.find("</EnginePath>", start)
                if end > start:
                    engine = text[start:end].strip()
                    candidates.append(os.path.join(engine, "Engine", "Build", "BatchFiles", "Build.bat"))
        except OSError:
            pass

    if config.editor_cmd:
        # <EngineRoot>/Engine/Binaries/Win64/UnrealEditor-*.exe
        #   dirname x1 = Win64, x2 = Binaries, x3 = <EngineRoot>/Engine
        engine_dir = os.path.dirname(os.path.dirname(os.path.dirname(config.editor_cmd)))
        candidates.append(os.path.join(engine_dir, "Build", "BatchFiles", "Build.bat"))

    for path in candidates:
        if os.path.isfile(path):
            return path
    return ""


def build(config, args):
    """编辑器关着时的编译路径：调 Build.bat 跑完整 UBT 构建。"""
    if not config.project:
        raise BridgeError("找不到 .uproject，无法编译")

    build_batch = _resolve_build_batch(config)
    if not build_batch:
        raise BridgeError(
            "找不到 Build.bat。请设 AGENT_BRIDGE_ENGINE 指向引擎根目录"
            "（含 Engine/Build/BatchFiles/Build.bat 的那一层）。")

    target = args.get("target") or _resolve_build_target(config)
    if not target:
        raise BridgeError(
            "无法自动确定构建目标：Source/ 下没有 Type=TargetType.Editor 的 *.Target.cs。"
            "请用 target 参数显式指定（如 MyProjectEditor）。")
    build_config = args.get("config") or DEFAULT_BUILD_CONFIG
    extra = args.get("extraArgs")

    if extra is None:
        # 默认关掉 UBA 与并行执行器：它们会把真实编译错误吞成
        # 光秃秃的 "Exited with error code 1"。慢一点，但诊断可信。
        extra = ["-NoUba", "-NoParallelExecutor"]
    elif isinstance(extra, str):
        extra = extra.split()

    command = [build_batch, target, "Win64", build_config,
               "-Project=%s" % config.project, "-WaitMutex"] + list(extra)

    log("编译 %s Win64 %s（完整 UBT，预计数分钟）" % (target, build_config))
    started = time.time()
    try:
        completed = subprocess.run(command, capture_output=True, timeout=config.build_timeout,
                                   cwd=PROJECT_ROOT)
    except subprocess.TimeoutExpired:
        raise BridgeError("编译超时（%ds）。UBT 可能卡在链接或杀软扫描，"
                          "看 Saved/Logs 或手工跑一次 Build.bat 定位。" % config.build_timeout)

    elapsed = time.time() - started
    stdout = (completed.stdout or b"").decode("utf-8", errors="replace")
    stderr = (completed.stderr or b"").decode("utf-8", errors="replace")
    combined = stdout + "\n" + stderr

    error_lines = [ln for ln in combined.splitlines()
                   if "error C" in ln or "error LNK" in ln or ln.strip().startswith("Error:")]
    uht_lines = [ln for ln in combined.splitlines() if "files written" in ln]
    ok = completed.returncode == 0 and "Result: Succeeded" in combined

    data = {
        "ok": ok,
        "mode": "build_batch",
        "target": target,
        "config": build_config,
        "elapsedSeconds": round(elapsed, 1),
        "exitCode": completed.returncode,
        "errorCount": len(error_lines),
    }
    if uht_lines:
        # UHT 是否真的重写了生成头：0 files written 往往意味着头文件改动没进反射层。
        # 这不必然是错误（纯 .cpp 改动本来就该是 0），但**改了头文件却是 0** 就要警惕。
        data["uht"] = uht_lines[-3:]
        zero = [ln for ln in uht_lines if "(0 files written)" in ln]
        if zero:
            data["uhtWroteNothing"] = True
            data["uhtHint"] = (
                "UHT 报 0 files written。若本次改了含 UCLASS/USTRUCT/UENUM 的头文件，"
                "说明反射层没重新生成——需要清空 Intermediate/Build/Win64/UnrealEditor/Inc/<Module>/UHT "
                "再编译（见 .agent/skills/unreal-build-diagnostics §3.1）。"
                "若只改了 .cpp，这是正常现象。")
    if error_lines:
        data["errors"] = error_lines[:30]
        if len(error_lines) > 30:
            data["errorsTruncated"] = len(error_lines) - 30

    logs = []
    if ok:
        logs.append("[build] 成功，耗时 %.0fs" % elapsed)
    else:
        logs.append("[build] 失败，耗时 %.0fs，错误 %d 条" % (elapsed, len(error_lines)))
        if not error_lines:
            # 没有 error C/LNK 时，先归类再给处置，否则会把人引向错误的排查方向。
            low = combined.lower()
            if "unable to build while live coding is active" in low:
                # 最常见的一条：编辑器还开着，UBT 拒绝写被占用的产物。
                # 处置必须是"问用户"，不能是"关掉它"——未保存的工作在里面。
                logs.append(
                    "[build] 编辑器还开着，UBT 拒绝写产物。处置顺序：\n"
                    "  1. editor_state 查有多少未保存资产（会丢什么）\n"
                    "  2. 把结果告诉用户，问能否关闭\n"
                    "  3. 用户同意 → close_editor {save:true}（先保存再退出）\n"
                    "  若只是改 .cpp 函数体，不必关编辑器：去掉 backend=offline 走 Live Coding")
                data["blockingReason"] = "EditorRunning"
            elif "ruleserror" in low or "target rules file" in low or "unknown target" in low:
                logs.append("[build] 目标名不存在（RulesError）。"
                            "检查 Source/ 下的 *.Target.cs，或用 target 参数指定")
                data["blockingReason"] = "UnknownTarget"
            elif "build accelerator" in low:
                logs.append("[build] UBA 吞掉了诊断，用 extraArgs 传 -NoUba 重试")
                data["blockingReason"] = "UbaSwallowedOutput"
            else:
                logs.append("[build] 没有任何 error C/LNK 行 —— 可能是执行器层问题，"
                            "确认已带 -NoUba -NoParallelExecutor，或看 Saved/Logs")
            tail = [ln for ln in combined.splitlines() if ln.strip()][-15:]
            logs.extend(tail)

    return {"ok": ok, "data": data, "logs": logs, "backend": "offline"}


# ────────────────────────────────────────────────────────────────
# help：自描述的用法说明
# ────────────────────────────────────────────────────────────────
#
# harness 通过 tools/list 拿到的是每个工具的 name/description/schema，
# 但"该按什么顺序用""两条后端怎么选""常见的坑"这类**工作流知识**没有地方放。
# 靠 skill 文件也能承载，但 skill 依赖 harness 是否真的加载它；
# 工具是随协议下发、100% 可见的，所以把用法做成工具最稳。
#
# 内容全部由**运行时实际状态**生成（项目名、目标名、端口、门禁、后端），
# 不写死任何项目信息——插件换项目后 help 依然准确。

def help_text(config, router):
    live = False
    try:
        live = router.live.probe()
    except Exception:
        live = False

    target = _resolve_build_target(config)
    project_name = os.path.splitext(os.path.basename(config.project or ""))[0] or "<未找到 .uproject>"
    if router.live.conflict:
        endpoint_line = "conflict（%d 个实例，见 status）" % len(router.live.conflict)
    elif router.live.missing_slot:
        endpoint_line = "未找到 slot %s（可用: %s）" % (
            router.live.missing_slot,
            ", ".join(router.live.available_slots()) or "<无>")
    elif live:
        picked = router.live.selected
        endpoint_line = "%s（%s%s）" % (
            router.live.base.rsplit(":", 1)[-1],
            "slot %s" % picked.get("slot") if picked and picked.get("slot") else "自动挑选",
            "，PID %s" % picked.get("pid") if picked else "")
    else:
        endpoint_line = "编辑器未开"

    lines = [
        "Agent Bridge — 给外部 agent 的 UE 数据资产读写端点",
        "=" * 56,
        "",
        "一、当前环境（实时）",
        "  project      : %s" % project_name,
        "  project 路径 : %s" % (config.project or "<未找到>"),
        "  后端         : %s" % ("live（编辑器开着，毫秒级）" if live
                                  else "offline（编辑器关着，每次冷启动 40~85s）"),
        "  端口         : %s" % endpoint_line,
        "  构建目标     : %s" % (target or "<无法自动推导，需用 target 参数指定>"),
        "  run_python   : %s" % ("已暴露" if config.enable_python else "未暴露（AGENT_BRIDGE_ENABLE_PYTHON=0）"),
        "",
        "二、推荐调用顺序",
        "  1. status              —— 先看后端，确认连上的是哪个工程",
        "  2. list_row_structs    —— 建表前确认 row struct 存在（需要 USTRUCT）",
        "  3. export_asset        —— 改已有表：先导出看现状",
        "  4. import_asset        —— 先 dryRun:true 校验，再 dryRun:false 实写",
        "     set_object_property  —— DA 改单字段（set/append/remove/mapSet/mapRemove），不碰其它字段",
        "  5. create_asset        —— 新建 DataTable/DataAsset/Blueprint",
        "",
        "三、两条后端，能力不同（重要）",
        "  编辑器开着 → live：改资产即时生效，可以连着改",
        "  编辑器关着 → offline：每次调用都完整起一次引擎，40~85s",
        "                         批量务必用 run_batch 合并，别逐条调用",
        "",
        "四、改 C++ 后用 hot_reload",
        "  只改 .cpp 实现 → 编辑器开着调 hot_reload（Live Coding，秒级）",
        "  要加 USTRUCT/UCLASS → 必须先关编辑器再调（走 Build.bat，约 2 分钟），",
        "                        否则 Live Coding 带不进新反射类型",
        "  【关编辑器前必须问用户】编辑器里有他没保存的工作：",
        "    1. editor_state         查有几处未保存改动、PIE 是否在跑",
        "    2. 把结果告诉用户，问能否关闭（不要自己关）",
        "    3. 用户同意 → close_editor {save:true}  先保存再退出",
        "    禁止 taskkill / Stop-Process 之类强杀：那会直接丢弃未保存内容",
        "",
        "五、几个容易踩的坑",
        "  · import_asset 不先 dryRun 就实写，字段可能被静默清成默认值",
        "  · 新增 USTRUCT 后没重新编译并重启编辑器，create_asset 会报找不到类",
        "  · 端口自动挑选（8731 起），没有配置项；实例身份靠工程绝对路径，不靠端口",
        "  · 同一工程开两个编辑器 = 两份资产内存，写入会互相覆盖——status 会报冲突；"
        "暖池多 slot 场景用 --slot <slot> / AGENT_BRIDGE_SLOT 显式路由到目标实例",
        "  · 编辑器刚启动约 16~28s 内端点未就绪，此时调用会退回离线",
        "  · list_assets 不猜目录：dir 请按项目实际结构显式传入（默认只扫 /Game）",
    ]
    if config.enable_python:
        lines += [
            "",
            "六、run_python 逃生舱",
            "  引擎侧还需 AgentBridge.EnablePython 1（或 -AgentBridgeEnablePython）才真正放行。",
            "  脚本内可用 unreal.AgentBridgeLibrary.call_tool(tool, argsJson) 回调本桥工具。",
            "  注意：它绕过 dryRun 与字段校验门禁。",
        ]
    else:
        lines += [
            "",
            "六、run_python 默认关闭",
            "  需要时设 AGENT_BRIDGE_ENABLE_PYTHON=1 重启 harness，",
            "  并在引擎侧开 AgentBridge.EnablePython 1。",
        ]
    return "\n".join(lines)


def tool_definitions(enable_python=False):
    tools = [
        {
            "name": "help",
            "description": (
                "用法说明：当前环境（项目/后端/端口/构建目标）、推荐调用顺序、"
                "两条后端的区别、改 C++ 后怎么重载、几个容易踩的坑。"
                "第一次接入或不确定该调什么时先看这个。"
            ),
            "inputSchema": {"type": "object", "properties": {}},
        },
        {
            "name": "status",
            "description": "探测引擎状态与可用工具：编辑器端点是否在线、AssetRegistry 是否就绪、当前后端。改表前先调用。",
            "inputSchema": {"type": "object", "properties": {"backend": _backend_param()}},
        },
        {
            "name": "list_assets",
            "description": "列出目录下的 DataTable / DataAsset（不加载资产）。dir 是内容目录长包路径（如 /Game/Data）；不传则扫 /Game。不知道该用哪个目录时，先用文件系统看 Content/ 下的结构再显式传入。",
            "inputSchema": {
                "type": "object",
                "properties": {
                    "dir": {"type": "string", "description": "Content 虚拟路径或磁盘路径"},
                    "backend": _backend_param(),
                },
            },
        },
        {
            "name": "list_row_structs",
            "description": "列出可作为 DataTable 行结构的 USTRUCT（FTableRowBase 派生）。新建表前用它确认结构已被编译加载。",
            "inputSchema": {
                "type": "object",
                "properties": {
                    "filter": {"type": "string", "description": "名称子串过滤"},
                    "limit": {"type": "integer", "description": "最多返回条数，默认 200"},
                    "backend": _backend_param(),
                },
            },
        },
        {
            "name": "export_asset",
            "description": "把单个 DataTable / DataAsset 导出为 JSON 字符串（默认全量字段，不按后端白名单裁剪）。",
            "inputSchema": {
                "type": "object",
                "properties": {
                    "objectPath": {"type": "string", "description": "长包路径，如 /Game/Data/DT_Foo.DT_Foo"},
                    "filterMeta": {"type": "boolean", "description": "true=只导出标 ExportToBackend 的字段"},
                    "comments": {"type": "boolean", "description": "true=JSON 内联字段注释"},
                    "backend": _backend_param(),
                },
                "required": ["objectPath"],
            },
        },
        {
            "name": "import_asset",
            "description": (
                "把 JSON 写回单个资产并保存。带字段缺失门禁与版本控制门禁。"
                "建议先 dryRun=true 看差异摘要（新增/删除/修改行、缺失字段、VCS 风险），确认后再实写。"
            ),
            "inputSchema": {
                "type": "object",
                "properties": {
                    "objectPath": {"type": "string"},
                    "json": {"type": "string", "description": "完整表 JSON，格式同 export_asset 的产物"},
                    "dryRun": {"type": "boolean", "description": "true=只校验与出差异摘要，不写盘、不改内存"},
                    "allowMissingFields": {
                        "type": "boolean",
                        "description": "true=放行字段不全的 JSON（缺失字段会被清成默认值）",
                    },
                    "vcsPolicy": _vcs_param(),
                    "backend": _backend_param(),
                },
                "required": ["objectPath", "json"],
            },
        },
        {
            "name": "set_object_property",
            "description": (
                "改 DataAsset / 任意 UObject 的单个属性，其它字段不碰。"
                "import_asset 是全量覆盖，改一个键也要重拼整个 Properties，抄漏一个字段就会把它清成默认值——"
                "TMap 型 DA 尤其致命（漏一条等于删一张表）。日常增量修改走这个。"
                "mode=set 覆盖 / append 追加数组 / remove 删数组元素 / mapSet 写 TMap 键 / mapRemove 删 TMap 键。"
                "不支持 Instanced 子对象（如 Experience 的 Actions 元素），会明确报错。"
            ),
            "inputSchema": {
                "type": "object",
                "properties": {
                    "objectPath": {"type": "string", "description": "资产长包路径，如 /Game/Config/DA_Foo"},
                    "property": {"type": "string", "description": "属性名，必须是该 UClass 上的真实 UPROPERTY"},
                    "mode": {
                        "type": "string",
                        "enum": ["set", "append", "remove", "mapSet", "mapRemove"],
                        "description": "默认 set",
                    },
                    "value": {
                        "type": "string",
                        "description": "新值的 JSON 文本（set/append/mapSet 必填）；字符串要带引号，如 \"abc\"",
                    },
                    "mapKey": {"type": "string", "description": "mapSet / mapRemove 的键"},
                    "index": {"type": "integer", "description": "remove 的下标，缺省删最后一个"},
                    "dryRun": {"type": "boolean", "description": "true=只返回 before/after 计划值，不写内存不落盘"},
                    "vcsPolicy": _vcs_param(),
                    "backend": _backend_param(),
                },
                "required": ["objectPath", "property"],
            },
        },
        {
            "name": "export_widget_tree",
            "description": (
                "导出 WidgetBlueprint 的控件树布局（层级/类名/锚点/对齐/内边距/文本字体/画刷），"
                "并反查原生父类上的 BindWidget 属性绑定到了哪个控件。"
                "改 UI 逻辑前用它对齐 WBP 与 C++：控件名与 BindWidget 属性名对不上时运行期就是 nullptr，"
                "编辑器里不报错。支持传目录批量导出。"
            ),
            "inputSchema": {
                "type": "object",
                "properties": {
                    "objectPath": {
                        "type": "string",
                        "description": "WBP 路径（/Game/UI/WBP_Foo.WBP_Foo）或含 WBP 的目录（/Game/UI）",
                    },
                    "maxDepth": {"type": "integer", "description": "控件树最大深度，默认 64"},
                    "limit": {"type": "integer", "description": "目录模式下最多导出多少个 WBP，默认 50"},
                    "includeBindings": {"type": "boolean", "description": "默认 true：BindWidget 反查与孤儿绑定警告"},
                    "includeStyle": {"type": "boolean", "description": "默认 true：颜色/字体/画刷；关掉输出更小"},
                    "includeSlot": {"type": "boolean", "description": "默认 true：槽位布局"},
                    "includeOutline": {"type": "boolean", "description": "默认 true：附带缩进大纲文本"},
                    "backend": _backend_param(),
                },
                "required": ["objectPath"],
            },
        },
        {
            "name": "create_widget_blueprint",
            "description": (
                "新建 WidgetBlueprint 资产（UMG 控件蓝图），可选指定根容器类型。"
                "用于「C++ UUserWidget 子类已写好、但 WBP 还不存在」的场景，"
                "配合 apply_widget_tree / add_widget 即可全程不开 UMG 设计器把布局搭出来。"
                "父类必须已完成 UHT 编译并加载进当前引擎进程。"
            ),
            "inputSchema": {
                "type": "object",
                "properties": {
                    "assetPath": {"type": "string", "description": "长包路径，如 /Game/UI/Inventory/WBP_Inventory"},
                    "parentClass": {
                        "type": "string",
                        "description": "UUserWidget 派生的父类：短名（InventoryWidget）或完整路径（/Script/Module.Class）",
                    },
                    "rootPanel": {
                        "type": "string",
                        "description": "根容器类型，如 CanvasPanel / Overlay / VerticalBox；留空用 CanvasPanel",
                    },
                    "onExisting": {"type": "string", "enum": ["fail", "reuse"], "description": "资产已存在时的策略"},
                    "compile": {"type": "boolean", "description": "默认 true：建完立即编译一次，产出 GeneratedClass"},
                    "save": {"type": "boolean", "description": "默认 true：编译通过后落盘"},
                    "dryRun": {"type": "boolean", "description": "true=只报告将要创建什么，不创建"},
                    "vcsPolicy": _vcs_param(),
                    "backend": _backend_param(),
                },
                "required": ["assetPath", "parentClass"],
            },
        },
        {
            "name": "apply_widget_tree",
            "description": (
                "把一棵声明式控件树合并进 WBP（幂等：按控件名匹配，存在则更新、缺失则新建）。"
                "默认 dryRun=true，先返回差异摘要；确认无误后传 dryRun=false 实写。"
                "节点形状与 export_widget_tree 的 rootWidget 一致，可「导出→改 JSON→回灌」。"
                "slot 用 typed 字段（anchors/offsets/alignment/padding/hAlign…），不要照抄导出里的 LayoutData 字符串。"
                "写入后自动做 BindWidget 契约校验并编译，编译不通过则不落盘。"
            ),
            "inputSchema": {
                "type": "object",
                "properties": {
                    "objectPath": {"type": "string", "description": "WBP 路径，如 /Game/UI/WBP_Foo.WBP_Foo"},
                    "tree": {
                        "type": "object",
                        "description": (
                            "节点：{name, class, slot, props, children}。根节点可省略 name（表示沿用现有根）。"
                            "子节点必须给 name（否则重跑会重复创建）。"
                        ),
                    },
                    "container": {
                        "type": "string",
                        "description": "从某个已有容器（按控件名）起算，而不是整棵树的根；此时 tree 描述该容器",
                    },
                    "mode": {"type": "string", "enum": ["merge", "replace"], "description": "默认 merge；replace 会丢弃整棵现有树"},
                    "prune": {"type": "boolean", "description": "默认 false：tree 未提及的既有子控件是否删除"},
                    "compile": {"type": "boolean", "description": "默认 true"},
                    "save": {"type": "boolean", "description": "默认 true"},
                    "dryRun": {"type": "boolean", "description": "默认 true：只比对不写入"},
                    "vcsPolicy": _vcs_param(),
                    "backend": _backend_param(),
                },
                "required": ["objectPath", "tree"],
            },
        },
        {
            "name": "add_widget",
            "description": (
                "往某个容器控件里追加一个子控件（apply_widget_tree 的单节点简写）。"
                "新控件追加到末尾；要精确控制顺序与层级请改用 apply_widget_tree。"
            ),
            "inputSchema": {
                "type": "object",
                "properties": {
                    "objectPath": {"type": "string"},
                    "parent": {"type": "string", "description": "父容器控件名（export_widget_tree 可查）"},
                    "name": {"type": "string", "description": "新控件名——必须与 C++ 侧 BindWidget 属性名完全一致"},
                    "class": {"type": "string", "description": "控件类：TextBlock / Image / SizeBox / Overlay / CanvasPanel …"},
                    "slot": {"type": "object", "description": "槽位布局，字段随父容器类型而定"},
                    "props": {"type": "object", "description": "控件属性，如 {\"Text\":\"背包\",\"Visibility\":\"SelfHitTestInvisible\"}"},
                    "compile": {"type": "boolean", "description": "默认 true"},
                    "save": {"type": "boolean", "description": "默认 true"},
                    "dryRun": {"type": "boolean", "description": "默认 true"},
                    "vcsPolicy": _vcs_param(),
                    "backend": _backend_param(),
                },
                "required": ["objectPath", "parent", "name", "class"],
            },
        },
        {
            "name": "set_widget_property",
            "description": (
                "改已存在控件的属性或槽位布局（不增删节点）。用于布局微调："
                "尺寸覆盖、可见性、颜色、锚点/内边距等。"
            ),
            "inputSchema": {
                "type": "object",
                "properties": {
                    "objectPath": {"type": "string"},
                    "widget": {"type": "string", "description": "目标控件名"},
                    "props": {"type": "object", "description": "控件属性，值为 null 表示不改"},
                    "slot": {"type": "object", "description": "槽位布局，值为 null 表示不改"},
                    "compile": {"type": "boolean", "description": "默认 true"},
                    "save": {"type": "boolean", "description": "默认 true"},
                    "dryRun": {"type": "boolean", "description": "默认 false"},
                    "vcsPolicy": _vcs_param(),
                    "backend": _backend_param(),
                },
                "required": ["objectPath", "widget"],
            },
        },
        {
            "name": "compile_widget_blueprint",
            "description": (
                "编译 WBP 并返回结构化诊断：编译错误/警告，以及每个 BindWidget 属性绑定到了哪个控件。"
                "BindWidgetOptional 未绑定只会给警告——那种情况运行期是 nullptr 而编辑器不报错，"
                "所以改完 UI 建议跑一次这个而不是只看编译是否通过。"
            ),
            "inputSchema": {
                "type": "object",
                "properties": {
                    "objectPath": {"type": "string"},
                    "save": {"type": "boolean", "description": "默认 true：通过后落盘"},
                    "vcsPolicy": _vcs_param(),
                    "backend": _backend_param(),
                },
                "required": ["objectPath"],
            },
        },
        {
            "name": "create_asset",
            "description": (
                "新建资产并保存：DataTable / DataAsset / Blueprint。"
                "用于「C++ 类型（USTRUCT/UCLASS）已写好但 .uasset 不存在」的场景。"
                "前置条件：该类型必须已被 UHT 编译并加载进当前引擎进程；新增反射类型不能靠 Live Coding 生效。"
            ),
            "inputSchema": {
                "type": "object",
                "properties": {
                    "assetPath": {"type": "string", "description": "长包路径，如 /Game/Data/DT_Foo"},
                    "assetType": {
                        "type": "string",
                        "enum": ["DataTable", "DataAsset", "Blueprint"],
                        "description": "要创建的资产类型，默认 DataTable",
                    },
                    "rowStruct": {"type": "string", "description": "assetType=DataTable 时必填：结构短名（FFooRow）或完整路径"},
                    "rowsJson": {"type": "string", "description": "assetType=DataTable 时可选初始行，格式 {\"Rows\":[{...}]} 或顶层数组"},
                    "assetClass": {
                        "type": "string",
                        "description": "assetType=DataAsset/Blueprint 时必填：要实例化的类（短名如 MyDataAsset，或 /Script/模块名.MyDataAsset）",
                    },
                    "json": {"type": "string", "description": "assetType=DataAsset 时可选初始属性，格式 {\"Properties\":{...}}"},
                    "onExisting": {"type": "string", "enum": ["fail", "reuse"], "description": "资产已存在时的策略"},
                    "dryRun": {"type": "boolean", "description": "true=只校验类型与环境，不创建"},
                    "vcsPolicy": _vcs_param(),
                    "backend": _backend_param(),
                },
                "required": ["assetPath"],
            },
        },
        {
            "name": "find_blueprints",
            "description": (
                "按 C++ 类（或某个蓝图）找出所有派生蓝图，重点是 WBP（UMG 控件蓝图）。"
                "改基类、批量重构 UI、评估影响面时用。"
                "覆盖三种派生：直接挂在基类下、经由其它蓝图间接派生、经由 C++ 中间子类派生。"
            ),
            "inputSchema": {
                "type": "object",
                "properties": {
                    "baseClass": {
                        "type": "string",
                        "description": (
                            "基类：native 类短名（UUserWidget）、去前缀短名（UserWidget）、"
                            "完整路径（/Script/UMG.UserWidget），或蓝图资产路径（/Game/UI/WBP_A.WBP_A）"
                        ),
                    },
                    "packagePath": {"type": "string", "description": "只在该包路径下找，如 /Game/UI；默认全项目"},
                    "widgetOnly": {"type": "boolean", "description": "true=只返回 WBP（WidgetBlueprint）"},
                    "directOnly": {"type": "boolean", "description": "true=只返回直接派生（父类就是基类本身）"},
                    "exactNativeAncestor": {
                        "type": "boolean",
                        "description": "true=只返回 native 祖先恰好是基类的蓝图（排除 C++ 中间子类那条路）",
                    },
                    "limit": {"type": "integer", "description": "最多返回条数，默认不限"},
                    "backend": _backend_param(),
                },
                "required": ["baseClass"],
            },
        },
        {
            "name": "editor_state",
            "description": (
                "查编辑器当前状态：有多少未保存资产、PIE 是否在跑、是否正在编译。"
                "只读，不改变任何状态。\n"
                "用途：在需要关闭编辑器之前（例如要新增 USTRUCT 走完整编译），"
                "先问清楚『关掉会丢什么』，再把决定交回给用户。"
            ),
            "inputSchema": {
                "type": "object",
                "properties": {"backend": _backend_param()},
            },
        },
        {
            "name": "close_editor",
            "description": (
                "关闭用户的编辑器，用于完整编译前的清场。**只应在用户明确同意后调用。**\n"
                "行为：save=true 时先保存全部未保存资产，保存失败则不关闭并报错；"
                "PIE 运行中或正在编译时拒绝执行。\n"
                "不存在『丢弃未保存改动』这个选项——那正是会让用户丢工作的那条路。\n"
                "调用前建议先用 editor_state 确认会影响到什么。"
            ),
            "inputSchema": {
                "type": "object",
                "properties": {
                    "save": {
                        "type": "boolean",
                        "description": (
                            "必填，且必须显式给出。true=先保存全部未保存资产再关闭（唯一安全用法）；"
                            "false=不保存直接关闭，若仍有未保存资产会被拒绝"
                        ),
                    },
                },
                "required": ["save"],
            },
        },
        {
            "name": "hot_reload",
            "description": (
                "编译 C++ 改动，供『改 cpp → 编译 → 改蓝图/表格』这条链使用。"
                "两条路径自动选择，能力不等价：\n"
                "  · 编辑器开着 → Live Coding 热重载（秒级，只补丁函数体，"
                "不能新增 UCLASS/USTRUCT/UENUM，不写磁盘 DLL）\n"
                "  · 编辑器关着 → Build.bat 完整编译（分钟级，能新增反射类型、改头文件，"
                "产出真实 DLL/PDB，之后开编辑器即生效）\n"
                "要加 USTRUCT/UCLASS 或改头文件结构时，必须关掉编辑器走命令行。"
            ),
            "inputSchema": {
                "type": "object",
                "properties": {
                    "wait": {
                        "type": "boolean",
                        "description": (
                            "仅在线路径有效。true（默认）=同步等待编译结束（编辑器 UI 会卡住）；"
                            "false=只提交，之后用 hot_reload_status 轮询"
                        ),
                    },
                    "target": {"type": "string", "description": "仅离线路径：构建目标。默认自动推导 Source/ 下 Type=Editor 的 Target"},
                    "config": {"type": "string", "description": "仅离线路径：构建配置，默认 DebugGame"},
                    "extraArgs": {
                        "type": "array",
                        "items": {"type": "string"},
                        "description": (
                            "仅离线路径：追加给 Build.bat 的参数。默认已带 "
                            "-NoUba -NoParallelExecutor（避免执行器吞掉编译诊断）"
                        ),
                    },
                },
            },
        },
        {
            "name": "hot_reload_status",
            "description": "查 Live Coding 状态：是否可用、是否正在编译。配合 hot_reload{wait:false} 轮询。",
            "inputSchema": {"type": "object", "properties": {}},
        },
        {
            "name": "run_batch",
            "description": (
                "把多个工具调用打包进一次请求。离线时强烈建议用：启动引擎是主要成本，"
                "把改动合并成一批能省掉多次启动。不允许嵌套 batch。"
            ),
            "inputSchema": {
                "type": "object",
                "properties": {
                    "calls": {
                        "type": "array",
                        "description": "按顺序执行",
                        "items": {
                            "type": "object",
                            "properties": {"tool": {"type": "string"}, "args": {"type": "object"}},
                            "required": ["tool"],
                        },
                    },
                    "stopOnError": {"type": "boolean", "description": "默认 true，遇错即停"},
                    "backend": _backend_param(),
                },
                "required": ["calls"],
            },
        },
    ]

    if enable_python:
        tools.append(
            {
                "name": "run_python",
                "description": (
                    "执行任意 Python 脚本（逃生舱）。当现有工具覆盖不到需求时用它，"
                    "不必自己拼 Commandlet 命令行。\n"
                    "脚本协议：\n"
                    "  - print() 的内容会被捕获并返回在 stdout 字段\n"
                    "  - 定义全局 RESULT = {...} 会被结构化取回并返回在 result 字段\n"
                    "  - 脚本内可 import unreal，并用 unreal.AgentBridgeLibrary.call_tool(tool, argsJson) "
                    "回调本桥的工具（返回 JSON 字符串）\n"
                    "安全提示：脚本拥有与编辑器进程同等权限，会绕开 import_asset 的 dryRun 门禁、"
                    "字段缺失门禁与版本控制门禁。只读探查优先用其它工具。"
                ),
                "inputSchema": {
                    "type": "object",
                    "properties": {
                        "script": {
                            "type": "string",
                            "description": "完整可执行的 Python 源码（多语句）。",
                        },
                        "timeoutSeconds": {
                            "type": "integer",
                            "description": "超时提示秒数（仅记录用，Python 执行无法真正中断）。",
                        },
                        "backend": _backend_param(),
                    },
                    "required": ["script"],
                },
            }
        )

    tools.extend(
        [
            {
                "name": "editor_open_map",
                "description": (
                    "在 live 编辑器里加载一张关卡（长包路径，如 /Game/Maps/L_Main）。"
                    "PIE 正在运行/排队，或存在未保存修改时会拒绝，避免丢用户工作；内容路径已加载时直接复用。"
                ),
                "inputSchema": {
                    "type": "object",
                    "properties": {
                        "map": {"type": "string"},
                        "backend": _backend_param(),
                    },
                    "required": ["map"],
                },
            },
            {
                "name": "pie_start",
                "description": (
                    "请求在当前 live 编辑器里启动 In-Process PIE（需要 live 宿主）。"
                    "请求在下一帧生效；请轮询 pie_state 的 ready=true。可选 map 覆盖地图，"
                    "start_location/start_rotation 支持 Play From Here。"
                ),
                "inputSchema": {
                    "type": "object",
                    "properties": {
                        "map": {"type": "string"},
                        "start_location": {},
                        "start_rotation": {},
                        "backend": _backend_param(),
                    },
                },
            },
            {
                "name": "pie_stop",
                "description": "请求结束当前 PIE 会话（下一帧生效）；随后轮询 pie_state.pieRunning=false。",
                "inputSchema": {"type": "object", "properties": {"backend": _backend_param()}},
            },
            {
                "name": "pie_state",
                "description": (
                    "PIE 与编辑器世界状态：pieRunning/ready/map/timeSeconds/gameMode/players。"
                    "每个 player 含 controller、pawn、location、controlRotation、view rotation。"
                ),
                "inputSchema": {"type": "object", "properties": {"backend": _backend_param()}},
            },
            {
                "name": "game_actors",
                "description": (
                    "在当前游戏世界（PIE 或独立运行游戏）里查找 Actor。class 按 UClass 名或类层次匹配（如 BreakableCrate / "
                    "BP_BreakableCrate_C）；也可按 name/label/tag/near+radius 过滤；props 数组反射读取 UPROPERTY。"
                    "返回稳定 id（对象路径）、class、location/rotation/velocity/lifespan 与 properties。"
                ),
                "inputSchema": {
                    "type": "object",
                    "properties": {
                        "class": {"type": "string"},
                        "name": {"type": "string"},
                        "label": {"type": "string"},
                        "tag": {"type": "string"},
                        "near": {},
                        "radius": {"type": "number"},
                        "props": {"type": "array", "items": {"type": "string"}},
                        "limit": {"type": "integer"},
                        "backend": _backend_param(),
                    },
                },
            },
            {
                "name": "game_object",
                "description": "读取当前游戏世界里单个 Actor 的详情与指定 UPROPERTY（actor 传 game_actors 返回的 id/名字）。",
                "inputSchema": {
                    "type": "object",
                    "properties": {
                        "actor": {"type": "string"},
                        "props": {"type": "array", "items": {"type": "string"}},
                        "backend": _backend_param(),
                    },
                    "required": ["actor"],
                },
            },
            {
                "name": "game_components",
                "description": (
                    "列出当前游戏 Actor 的所有组件及 Scene/SpringArm/Camera 关键属性（默认读当前玩家 Pawn）。"
                    "props 可额外反射读取各组件上的 UPROPERTY；用于确认组件结构、背包/装备容器与武器状态。"
                ),
                "inputSchema": {
                    "type": "object",
                    "properties": {
                        "actor": {"type": "string"},
                        "player": {"type": "integer"},
                        "props": {"type": "array", "items": {"type": "string"}},
                        "depth": {"type": "integer", "minimum": 0, "maximum": 8},
                        "backend": _backend_param(),
                    },
                },
            },
            {
                "name": "game_exec",
                "description": "在当前游戏世界（PIE 或独立运行游戏）的上下文里执行控制台命令（GEngine->Exec），返回输出。",
                "inputSchema": {
                    "type": "object",
                    "properties": {
                        "cmd": {"type": "string"},
                        "backend": _backend_param(),
                    },
                    "required": ["cmd"],
                },
            },
            {
                "name": "game_trace",
                "description": (
                    "当前游戏世界（PIE 或独立运行游戏）只读射线检测。未传 start 时从当前玩家相机位置与朝向出发；"
                    "可按 end 或 direction+distance 指定终点。channel 支持 weapon/weapon_capsule/"
                    "visibility/camera/worldstatic/worlddynamic/pawn/physicsbody/interaction，默认 weapon；"
                    "传 profile 时改用 LineTraceMultiByProfile（会返回 Overlap 命中，anyHit/overlapHit）。"
                    "默认忽略当前玩家 Pawn 及其挂接 Actor，返回命中 Actor、组件、命中点、法线与距离。"
                ),
                "inputSchema": {
                    "type": "object",
                    "properties": {
                        "start": {},
                        "rotation": {},
                        "end": {},
                        "direction": {},
                        "distance": {"type": "number"},
                        "channel": {
                            "type": "string",
                            "enum": [
                                "weapon",
                                "weapon_capsule",
                                "interaction",
                                "visibility",
                                "camera",
                                "worldstatic",
                                "worlddynamic",
                                "pawn",
                                "physicsbody",
                            ],
                        },
                        "profile": {"type": "string"},
                        "ignore_pawn": {"type": "boolean"},
                        "ignore_actors": {
                            "type": "array",
                            "items": {"type": "string"},
                        },
                        "player": {"type": "integer"},
                        "backend": _backend_param(),
                    },
                },
            },
            {
                "name": "game_input",
                "description": (
                    "向当前游戏玩家输入栈发送真实输入（PIE 与独立运行游戏通用）（APlayerController::InputKey / AddYawInput / AddPitchInput）。"
                    "action: key_down/key_up/tap/hold（key 为 FKey 名，如 W/E/SpaceBar/LeftMouseButton，tap/hold 支持 duration_ms）；"
                    "release_all；look_delta（yaw/pitch 度）；look_at（target 或 actor，用视角输入转向并俯仰瞄准）；"
                    "teleport（location/rotation，供端到端场景布置，不替代真实拾取/瞄准/开火输入）。"
                ),
                "inputSchema": {
                    "type": "object",
                    "properties": {
                        "action": {"type": "string"},
                        "key": {"type": "string"},
                        "duration_ms": {"type": "number"},
                        "target": {},
                        "actor": {"type": "string"},
                        "yaw": {"type": "number"},
                        "pitch": {"type": "number"},
                        "location": {},
                        "rotation": {},
                        "player": {"type": "integer"},
                        "backend": _backend_param(),
                    },
                    "required": ["action"],
                },
            },
            {
                "name": "game_input_bindings",
                "description": (
                    "读取当前游戏玩家（PIE 或独立运行游戏）生效的 EnhancedInput 映射上下文、Action 与物理按键绑定；"
                    "可选 context 指定 IMC 资产长路径，额外导出该资产内的原始按键映射。"
                ),
                "inputSchema": {
                    "type": "object",
                    "properties": {
                        "context": {"type": "string"},
                        "backend": _backend_param(),
                    },
                },
            },
            {
                "name": "game_screenshot",
                "description": "对当前游戏视口（PIE 或独立运行游戏）做离屏截图并保存 PNG（不依赖桌面可见），返回绝对路径与尺寸。",
                "inputSchema": {
                    "type": "object",
                    "properties": {
                        "path": {"type": "string"},
                        "name": {"type": "string"},
                        "title": {"type": "string"},
                        "x": {"type": "number"},
                        "y": {"type": "number"},
                        "w": {"type": "number"},
                        "h": {"type": "number"},
                        "include_overlay": {
                            "type": "boolean",
                            "description": "true 时把视口 HUD（AgentBridge 视口内 overlay）合成进截图；默认 false（不含 overlay）",
                        },
                        "backend": _backend_param(),
                    },
                },
            },
            {
                "name": "game_reflect",
                "description": (
                    "通用 UObject 反射读取（只读）：按 objectPath / actor / subsystem 定位对象，"
                    "读取指定 UPROPERTY 或全部属性；嵌套 USTRUCT/数组按 depth 递归展开，对象引用返回路径。"
                ),
                "inputSchema": {
                    "type": "object",
                    "properties": {
                        "objectPath": {"type": "string"},
                        "actor": {"type": "string"},
                        "subsystem": {"type": "string"},
                        "property": {"type": "string"},
                        "props": {"type": "array", "items": {"type": "string"}},
                        "depth": {"type": "integer", "minimum": 0, "maximum": 8},
                        "backend": _backend_param(),
                    },
                },
            },
            {
                "name": "game_object_json",
                "description": (
                    "通用 UFUNCTION 调用：调用当前游戏 Actor 上的无参 UFUNCTION，要求返回 FString（JSON），并解析为对象。"
                ),
                "inputSchema": {
                    "type": "object",
                    "properties": {
                        "actor": {"type": "string"},
                        "function": {"type": "string"},
                        "backend": _backend_param(),
                    },
                    "required": ["actor", "function"],
                },
            },
            {
                "name": "game_subsystem_json",
                "description": (
                    "通用 UFUNCTION 调用：调用当前游戏世界子系统上的无参 UFUNCTION（返回 FString JSON）并解析。"
                ),
                "inputSchema": {
                    "type": "object",
                    "properties": {
                        "class": {"type": "string"},
                        "function": {"type": "string"},
                        "backend": _backend_param(),
                    },
                    "required": ["class", "function"],
                },
            },
            {
                "name": "change_journal_begin",
                "description": "开始一个测试改动日志 scope：记录当前用户已脏的包作为基线，之后归类测试脏改动与用户脏改动。",
                "inputSchema": {
                    "type": "object",
                    "properties": {
                        "scope": {"type": "string"},
                        "label": {"type": "string"},
                        "backend": _backend_param(),
                    },
                },
            },
            {
                "name": "change_journal_report",
                "description": "读取改动日志分类报告：preExistingDirty（用户既有脏改动）与 testDirty（测试产生脏改动）。",
                "inputSchema": {
                    "type": "object",
                    "properties": {
                        "scope": {"type": "string"},
                        "backend": _backend_param(),
                    },
                },
            },
            {
                "name": "change_journal_end",
                "description": "结束改动日志 scope 并持久化最终分类报告。",
                "inputSchema": {
                    "type": "object",
                    "properties": {
                        "scope": {"type": "string"},
                        "backend": _backend_param(),
                    },
                },
            },
            {
                "name": "change_journal_discard_test_changes",
                "description": "只丢弃测试产生的脏改动（清除其 dirty 标记）；用户既有脏改动保持不变。",
                "inputSchema": {
                    "type": "object",
                    "properties": {
                        "scope": {"type": "string"},
                        "backend": _backend_param(),
                    },
                },
            },
            {
                "name": "overlay_state",
                "description": "查询 AgentBridge 全屏 overlay 状态（启停、是否可见、当前指针/按键提示、超时与屏幕矩形）。",
                "inputSchema": {
                    "type": "object",
                    "properties": {"backend": _backend_param()},
                },
            },
            {
                "name": "overlay_configure",
                "description": "配置 AgentBridge overlay：enabled 启停、inactivity_seconds 无输入自动隐藏秒数；返回最新状态。",
                "inputSchema": {
                    "type": "object",
                    "properties": {
                        "enabled": {"type": "boolean"},
                        "inactivity_seconds": {"type": "number"},
                        "backend": _backend_param(),
                    },
                },
            },
        ]
    )

    return tools


TOOL_TO_ENGINE = {
    "status": "ping",
    "editor_state": "editor_state",
    "close_editor": "close_editor",
    "list_assets": "list_assets",
    "list_row_structs": "list_row_structs",
    "export_asset": "export_asset",
    "import_asset": "import_asset",
    "set_object_property": "set_object_property",
    "create_asset": "create_asset",
    "export_widget_tree": "export_widget_tree",
    "create_widget_blueprint": "create_widget_blueprint",
    "apply_widget_tree": "apply_widget_tree",
    "add_widget": "add_widget",
    "set_widget_property": "set_widget_property",
    "compile_widget_blueprint": "compile_widget_blueprint",
    "find_blueprints": "find_blueprints",
    "hot_reload": "hot_reload",
    "hot_reload_status": "hot_reload_status",
    "run_batch": "batch",
    "run_python": "run_python",
    "editor_open_map": "editor_open_map",
    "pie_start": "pie_start",
    "pie_stop": "pie_stop",
    "pie_state": "pie_state",
    "game_actors": "game_actors",
    "game_object": "game_object",
    "game_components": "game_components",
    "game_exec": "game_exec",
    "game_trace": "game_trace",
    "game_input": "game_input",
    "game_input_bindings": "game_input_bindings",
    "game_screenshot": "game_screenshot",
    "game_reflect": "game_reflect",
    "game_object_json": "game_object_json",
    "game_subsystem_json": "game_subsystem_json",
    "change_journal_begin": "change_journal_begin",
    "change_journal_report": "change_journal_report",
    "change_journal_end": "change_journal_end",
    "change_journal_discard_test_changes": "change_journal_discard_test_changes",
    "overlay_state": "overlay_state",
    "overlay_configure": "overlay_configure",
}

LIVE_ONLY_TOOLS = frozenset(
    {
        "editor_open_map",
        "pie_start",
        "pie_stop",
        "pie_state",
        "game_actors",
        "game_object",
        "game_components",
        "game_exec",
        "game_trace",
        "game_input",
        "game_input_bindings",
        "game_screenshot",
        "game_reflect",
        "game_object_json",
        "game_subsystem_json",
        "change_journal_begin",
        "change_journal_report",
        "change_journal_end",
        "change_journal_discard_test_changes",
        "overlay_state",
        "overlay_configure",
    }
)


def format_result(result):
    """结论优先：失败时 error 放最前，避免 agent 在一大段 logs 里找原因。"""
    if not result.get("ok"):
        # 没有显式 error 时，用 logs 的第一条当结论（编译失败等场景原因就在那里），
        # 比 "<无错误信息>" 有用得多。
        reason = result.get("error")
        if not reason:
            logs_head = result.get("logs") or []
            reason = logs_head[0].lstrip() if logs_head else "<无错误信息>"
        lines = ["失败: %s" % reason]
        skip_first = not result.get("error")  # 首条日志已被当作结论，别重复打印
        for index, entry in enumerate(result.get("logs", [])):
            if skip_first and index == 0:
                continue
            lines.append("  %s" % entry)
        data = result.get("data") or {}
        # Python 脚本失败时 stdout/stderr 往往才是真正线索
        if data.get("stdout"):
            lines.append("--- stdout ---")
            lines.append(data["stdout"].rstrip())
        if data.get("stderr"):
            lines.append("--- stderr ---")
            lines.append(data["stderr"].rstrip())
        vcs = result.get("vcs")
        if vcs and vcs.get("risks"):
            lines.append("版本控制风险: %s" % "；".join(vcs["risks"]))
        # batch 失败时逐项结果仍然有效：部分成功的信息比"整体失败"有用得多
        data = result.get("data") or {}
        for entry in data.get("results", []) or []:
            if entry.get("ok"):
                lines.append("  [成功] %s" % entry.get("tool"))
            else:
                lines.append("  [失败] %s: %s" % (entry.get("tool"), entry.get("error")))
        return "\n".join(lines)

    lines = ["成功（后端: %s）" % result.get("backend", "live")]

    data = result.get("data", {})
    # outline 是给人/模型直接读的缩进大纲；有它时不再重复打印同源的 rootWidget，省 token。
    hidden = {"json"}
    if "outline" in data:
        hidden.update({"outline", "rootWidget"})
    # 派生蓝图列表可能几十上百条，逐条 JSON 化很费 token，压成紧凑行
    blueprints = data.get("blueprints")
    if isinstance(blueprints, list):
        hidden.add("blueprints")
    # Python 逃生舱的 stdout/stderr/result 有专门的展示段，summary 里不再重复。
    # scriptOk 只是状态标志（失败时已在 error 里），也不进 summary。
    hidden.update({"stdout", "stderr", "result", "scriptOk"})
    summary = {key: value for key, value in data.items() if key not in hidden}
    if summary:
        lines.append(json.dumps(summary, ensure_ascii=False, indent=2))
    if isinstance(blueprints, list) and blueprints:
        lines.append("--- blueprints ---")
        for bp in blueprints:
            marks = []
            if bp.get("isWidget"):
                marks.append("WBP")
            depth = bp.get("blueprintDepth", 0)
            if depth:
                marks.append("深度%d" % depth)
            suffix = (" [%s]" % ",".join(marks)) if marks else ""
            lines.append(
                "  %s%s  ← %s" % (bp.get("objectPath", "?"), suffix, bp.get("parentClassPath", "?"))
            )
    if "outline" in data:
        lines.append("--- outline ---")
        lines.append(data["outline"])
    if "json" in data:
        lines.append("--- json ---")
        lines.append(data["json"])

    # Python 逃生舱：stdout / stderr / result 三路分开，结构化结果优先展示
    if "stdout" in data and data["stdout"]:
        lines.append("--- stdout ---")
        lines.append(data["stdout"].rstrip())
    if "stderr" in data and data["stderr"]:
        lines.append("--- stderr ---")
        lines.append(data["stderr"].rstrip())
    if data.get("result") is not None:
        lines.append("--- result ---")
        result = data["result"]
        lines.append(json.dumps(result, ensure_ascii=False, indent=2)
                     if not isinstance(result, str) else result)

    vcs = result.get("vcs")
    if vcs and vcs.get("risks"):
        lines.append("--- vcs ---")
        lines.extend("  %s" % risk for risk in vcs["risks"])

    logs = result.get("logs", [])
    if logs:
        lines.append("--- logs ---")
        lines.extend("  %s" % entry for entry in logs)
    return "\n".join(lines)


def _assert_target_identity(router, name):
    """
    写操作前确认"对端是谁"。

    为什么必须做：同一个端口上可能坐着
      - 本工程的编辑器（用户开着编辑器干活）
      - **另一个工程的编辑器**（端口凑巧相同）
    后者往 .uasset 里写，是把改动写到了错误的地方——而且不会报错。

    规则：
      1. 对端 project 与本地 .uproject 不一致 → 一律拒绝（无论读写）
      2. 写操作遇到 host=editor（真编辑器，有人的未保存改动）→ 拒绝，
         要求显式放行或改用离线后端
    """
    if not router.live.probe():
        return  # 离线路径是本地拉起的进程，不存在身份问题

    identity = router.live.identify()
    if identity is None:
        return  # 探得到 health 但拿不到 ping，交给后续调用自然报错

    # 规则 1：工程一致性。这是最要命的一条——写错工程不会报错。
    # 判据优先用工程绝对路径：同名工程（fork / 分支副本）靠名字区分不出来。
    # 老版本插件不返回 projectPath 时退回名字比对。
    remote_path = identity.get("projectPath") or ""
    local_path = router.config.project or ""
    identity_ok = True
    if remote_path and local_path:
        identity_ok = _normalize_path(remote_path) == _normalize_path(local_path)
    else:
        remote_project = (identity.get("project") or "").strip()
        local_name = os.path.splitext(os.path.basename(local_path))[0] if local_path else ""
        if remote_project and local_name:
            identity_ok = remote_project.lower() == local_name.lower()

    if not identity_ok:
        raise BridgeError(
            "端点上的工程是 '%s'，与本地 '%s' 不一致——拒绝执行，以免写错工程。\n"
            "这通常意味着另一个项目也装了本插件、并且它的编辑器占着这个端口。\n"
            "端口由插件自动挑选，正常情况下不会撞；出现这种情况请检查是不是开了别的项目。"
            % (remote_path or identity.get("project"), local_path)
        )

    # 规则 2：写操作不碰真编辑器里的未保存状态（除非用户明确放行）
    if name in WRITE_TOOLS and identity.get("host") == "editor":
        if not router.config.allow_editor_write:
            raise BridgeError(
                "目标是正在运行的编辑器（PID %s），其上可能有未保存改动。"
                "写操作默认拒绝以免与之冲突。两个选择：\n"
                "  1. 用 backend=offline 走无头进程（互不干扰，推荐）\n"
                "  2. 确认编辑器上没有未保存改动后，设 "
                "AGENT_BRIDGE_ALLOW_EDITOR_WRITE=1 放行"
                % identity.get("pid")
            )


def _format_instance_conflict(live):
    """
    同工程多实例时该说什么。

    为什么不能自动挑一个：两个编辑器各持一份资产内存，agent 写进 A、
    用户在 B 里也改了同一张表，谁后保存谁覆盖对方——不报错，改动就这么没了。
    端口是谁的可以查，但"该操作哪一份"只有用户知道，所以必须交回给人。
    """
    lines = [
        "发现 %d 个本工程的编辑器实例，拒绝自动选择" % len(live.conflict),
        "",
        "  两个进程各持一份资产内存，写入后保存会互相静默覆盖（不报错，改动就没了）。",
        "  所以不能猜——请让用户只保留一个：",
        "",
    ]
    for item in live.conflict:
        lines.append("  · PID %-6s 端口 %-5s slot %-8s 工程 %s"
                     % (item.get("pid"), item.get("port"),
                        item.get("slot") or "<none>", item.get("project") or "?"))
    available = live.available_slots()
    lines += [
        "",
        "处理方式：",
        "  · 显式指定 slot 路由到目标实例：启动 sidecar 时加 --slot <slot>，"
        "或设 AGENT_BRIDGE_SLOT=<slot>（可用 slot: %s）"
        % (", ".join(slot or "<none>" for slot in available) or "<无>"),
        "  · 或让用户关掉不要的那个（先保存；本项目可用 close_editor {save:true}，但需用户同意）",
        "  · 关掉后重新调用本工具",
    ]
    return "\n".join(lines)


def _format_slot_missing(live):
    available = live.available_slots()
    return (
        "未找到 slot %r 对应的编辑器实例；当前存活实例的 slot: %s。\n"
        "可用 --slot <slot> 或 AGENT_BRIDGE_SLOT=<slot> 指定目标实例。"
        % (live.missing_slot, ", ".join(slot or "<none>" for slot in available) or "<无>")
    )


def _editor_block_notice(router):
    """
    完整编译前，编辑器开着时该说什么。

    这不是"错误提示"，而是一个**需要用户决定**的岔路口：
    关掉编辑器才能编译，但关掉可能丢用户的未保存工作。工具没有权限替人做这个
    决定，也不应该假装自己是只读的就直接往下走。

    所以这里做两件事：
      1. 把"会丢什么"查清楚并如实列出（靠引擎侧 editor_state）；
      2. 给出可执行的选项，把决策权交回用户/上层 agent。

    返回 None 表示不拦（编辑器没开、或拿不到状态——后者交给 UBT 自己报错）。
    """
    if not _engine_supports_tool(router, "editor_state"):
        # 插件二进制比源码旧，查不到 dirty 状态。如实说明，不猜测。
        return (
            "需要你确认：编辑器正开着，完整编译无法进行\n\n"
            "编辑器持有本工程产物，UBT 会拒绝写入。\n"
            "当前插件版本还不支持 editor_state，我无法查到有多少未保存资产——\n"
            "**请直接问用户**：现在能否保存并关闭编辑器？\n\n"
            "  · 能 → 让用户自行保存并关闭，然后重新调用 hot_reload\n"
            "  · 只是想改 .cpp 函数体 → 不必关编辑器，去掉 backend=offline 走 Live Coding"
        )

    try:
        state = (router.live.call("editor_state", {}).get("data") or {})
    except Exception:
        return (
            "需要你确认：编辑器正开着，完整编译无法进行\n\n"
            "查询编辑器未保存状态失败（端点未响应）。**请直接问用户**："
            "现在能否保存并关闭编辑器？"
        )

    dirty_count = int(state.get("dirtyPackageCount") or 0)
    dirty_maps = int(state.get("dirtyMapCount") or 0)
    names = state.get("dirtyPackages") or []
    omitted = int(state.get("dirtyPackagesOmitted") or 0)
    pid = state.get("pid")
    pie = bool(state.get("pieRunning"))
    compiling = bool(state.get("compiling"))

    lines = ["需要你确认：编辑器正开着，完整编译无法进行", ""]
    lines.append("编辑器%s持有本工程产物，UBT 会拒绝写入。" %
                 ("（PID %s）" % pid if pid else ""))

    if dirty_count:
        lines.append("当前有 %d 个未保存资产，直接关闭会丢失这些改动：" % dirty_count)
        for name in names:
            lines.append("  · %s" % name)
        if omitted:
            lines.append("  （另有 %d 个未列出）" % omitted)
        if dirty_maps:
            lines.append("  其中 %d 个是关卡（未保存的地图改动同样会丢）" % dirty_maps)
    else:
        lines.append("当前**没有**未保存资产，关闭不会丢内容。")

    if pie:
        lines.append("")
        lines.append("⚠ 编辑器正在运行 PIE。关闭会中断运行中的游戏，需先停止 PIE。")
    if compiling:
        lines.append("")
        lines.append("⚠ Live Coding 正在编译，此时无法关闭，需等它结束。")

    lines += [
        "",
        "请先向用户确认是否可以关闭编辑器，然后按用户的选择处理：",
        "  · 用户同意关闭 → 调用 close_editor {save:true}",
        "    它会先保存全部未保存资产；保存失败则不关闭并报错（不会静默丢弃）",
        "  · 用户想自己收尾 → 让用户手动保存并关闭，之后重新调用 hot_reload",
        "",
        "如果这次只是改 .cpp 函数体，其实不必关编辑器：",
        "  去掉 backend=offline 直接调用 hot_reload，会走 Live Coding（秒级）。",
    ]
    return "\n".join(lines)


def _engine_supports_tool(router, tool):
    """
    在线引擎是否认识某个工具？

    为什么需要：编辑器里跑的是**已编译**的插件二进制。agent 刚改完 C++ 源码时，
    引擎侧的工具表还是旧的——直接发请求只会得到一个语义不明的失败。
    先 ping 一次拿 tools 清单，能把"版本不同步"说清楚。
    """
    try:
        result = router.live.call("ping", {})
    except Exception:
        return False
    tools = (result.get("data") or {}).get("tools") or []
    return tool in tools


def _text_indicates_failure(text):
    """
    从渲染后的文本判断这次调用是否失败。

    format_result 的约定是"结论优先"：失败时首行必定以「失败:」开头。
    这里按这个约定判定，比让 format_result 改成抛异常更稳——
    后者会丢掉已经生成的 logs（编译输出、差异摘要等调试信息）。
    """
    if not isinstance(text, str):
        return False
    first = text.lstrip().split("\n", 1)[0]
    return first.startswith("失败:")


def handle_tool_call(name, arguments, router):
    arguments = arguments or {}

    # help 最早处理：它不需要引擎、不需要身份校验、也不用查工具映射表。
    # 放在这里是为了让它成为"接入后第一条能跑通的命令"——即使端口/工程配置有问题。
    if name == "help":
        return help_text(router.config, router)

    backend_hint = arguments.get("backend", "auto")
    force = None if backend_hint == "auto" else backend_hint

    engine_tool = TOOL_TO_ENGINE.get(name)
    if not engine_tool:
        raise BridgeError("未知工具: %s" % name)

    # 同工程开了多个编辑器时，不能猜该操作哪一个。
    # status / editor_state 例外：它们本身就是诊断入口，要能把冲突如实报出来。
    if name not in ("status", "editor_state"):
        router.live.resolve()
        if router.live.missing_slot:
            raise BridgeError(_format_slot_missing(router.live))
        if router.live.conflict:
            raise BridgeError(_format_instance_conflict(router.live))

    # 第一道门禁：run_python 默认不对外暴露。即使 agent 硬猜出名字也不放行。
    if name == "run_python" and not router.config.enable_python:
        raise BridgeError(
            "run_python 未启用。设置 AGENT_BRIDGE_ENABLE_PYTHON=1 重启本服务后可用"
            "（引擎侧还需 AgentBridge.EnablePython=1，两道门禁都要开）"
        )

    # 连错进程是静默错误，必须在动手前拦住
    if force != "offline":
        _assert_target_identity(router, name)

    payload = {key: value for key, value in arguments.items() if key != "backend"}

    if name in LIVE_ONLY_TOOLS:
        if force == "offline":
            raise BridgeError(
                "工具 %s 需要 live GUI 编辑器，不能用 offline commandlet 执行。" % name
            )
        if not router.live.probe():
            raise BridgeError(
                "工具 %s 需要正在运行的 GUI 编辑器，但当前 live 端点不可达"
                "（编辑器没开、还在启动，或存在多实例冲突）。\n"
                "请先启动/接管编辑器，确认 status 返回 backend=live 后重试。" % name
            )
        result = router.live.call(engine_tool, payload)
        result.setdefault("backend", "live")
        return format_result(result)

    # 编译：编辑器开着走 Live Coding（引擎内工具），关着走 Build.bat（本地进程）。
    # 不能交给 Router 的 auto 逻辑——那会拿"离线后端"去跑 hot_reload，
    # 而 commandlet 里根本没有 Live Coding。
    if name == "close_editor":
        # 只走 live：要关的那个编辑器必须能连上，才能确认它是不是本工程的
        if not router.live.probe():
            raise BridgeError(
                "close_editor 需要编辑器端点可达才能执行。\n"
                "现在探不到端点：编辑器没开、正在启动中（约 16s），或端口不符。\n"
                "若编辑器确实开着但端点不可达，只能请用户手动保存并关闭。")
        if "save" not in (arguments or {}):
            raise BridgeError(
                "必须显式传 save。这个动作会关闭用户正在用的编辑器，"
                "不能让默认值替用户做决定：\n"
                "  save=true  先保存全部未保存资产再关闭（唯一安全用法）\n"
                "  save=false 不保存直接关闭；若仍有未保存资产会被拒绝")
        # 只传白名单字段：payload 里可能混入 backend 之类的 sidecar 专用参数
        result = router.live.call("close_editor", {"save": bool(arguments.get("save"))})
        result.setdefault("backend", "live")
        return format_result(result)

    if name == "hot_reload":
        try:
            live_ok = router.live.probe()
        except Exception:
            live_ok = False

        if force == "offline" or not live_ok:
            # 编辑器开着时完整编译必然失败（UBT 拒绝写被占用的产物）。
            # 不要在浪费十几秒等 UBT 报错之后才说"关掉编辑器"——
            # 更不要图省事直接关掉它：用户的未保存工作就在里面。
            # 正确做法是把"会丢什么"查清楚，把决定交回用户。
            if live_ok:
                notice = _editor_block_notice(router)
                if notice:
                    return notice
            result = build(router.config, payload)
            result.setdefault("backend", "offline")
            return format_result(result)

        # 在线前先确认引擎侧真的认识这个工具：编辑器里跑的是已编译的插件二进制，
        # agent 刚改完 C++ 时它可能还没有 hot_reload，直接调会拿到一个语义不明的失败。
        if not _engine_supports_tool(router, "hot_reload"):
            raise BridgeError(
                "在线引擎上还没有 hot_reload 工具（插件二进制比源码旧）。两个选择：\n"
                "  1. backend=offline 强制走 Build.bat 完整编译（关掉编辑器更稳）\n"
                "  2. 先编译并重启编辑器，让引擎侧加载新版插件")
        result = router.live.call("hot_reload", payload)
        result.setdefault("backend", "live")
        return format_result(result)

    if name == "hot_reload_status":
        if not router.live.probe():
            result = {
                "ok": True,
                "backend": "offline",
                "data": {
                    "available": False,
                    "reason": "编辑器未运行。Live Coding 只在编辑器内存在；"
                              "编辑器关着时请直接用 hot_reload（会走 Build.bat 完整编译）",
                },
                "logs": [],
            }
        else:
            result = router.live.call("hot_reload_status", {})
            result.setdefault("backend", "live")
        return format_result(result)

    if name == "editor_state":
        router.live.resolve()
        if router.live.missing_slot:
            return format_result({
                "ok": False,
                "backend": "conflict",
                "error": _format_slot_missing(router.live),
                "data": {
                    "requestedSlot": router.live.missing_slot,
                    "availableSlots": router.live.available_slots(),
                },
                "logs": [],
            })
        # 多实例时"未保存多少"没有唯一答案——每个实例的 dirty 集合不同。
        # 报冲突比报任何一个实例的状态都更准确。
        if router.live.conflict:
            return format_result({
                "ok": False,
                "backend": "conflict",
                "error": _format_instance_conflict(router.live),
                "data": {"instances": router.live.conflict},
                "logs": [],
            })

        # 离线时不能走 commandlet：那要白启一次引擎（40s+）才能问出"编辑器没开"。
        # 编辑器不在，答案本来就是确定的。
        if not router.live.probe():
            return format_result({
                "ok": True,
                "backend": "offline",
                "data": {
                    "host": "offline",
                    "editorOpen": False,
                    "dirtyPackageCount": 0,
                    "dirtyPackages": [],
                    "pieRunning": False,
                    "compiling": False,
                    "safeToClose": True,
                    "note": "编辑器未运行，没有可关闭的进程；直接 hot_reload 即可完整编译",
                },
                "logs": [],
            })
        result = router.live.call("editor_state", payload)
        result.setdefault("backend", "live")
        return format_result(result)

    if name == "status":
        router.live.resolve()
        if router.live.missing_slot:
            return format_result({
                "ok": False,
                "backend": "conflict",
                "error": _format_slot_missing(router.live),
                "data": {
                    "requestedSlot": router.live.missing_slot,
                    "availableSlots": router.live.available_slots(),
                },
                "logs": [],
            })
        # 冲突是独立状态，不能混进"离线"里——那会让人以为编辑器没开
        if router.live.conflict:
            return format_result({
                "ok": False,
                "backend": "conflict",
                "error": _format_instance_conflict(router.live),
                "data": {
                    "instances": [
                        {"pid": i.get("pid"), "port": i.get("port"), "project": i.get("project")}
                        for i in router.live.conflict
                    ],
                },
                "logs": [],
            })

        if router.live.probe():
            result = router.live.call("ping", {})
            result.setdefault("backend", "live")
        else:
            result = {
                "ok": True,
                "backend": "offline",
                "data": {
                    "host": "offline",
                    "note": "编辑器未运行；改表将走无头 commandlet，建议用 run_batch 合并多次改动",
                    "editorCmd": router.config.editor_cmd or "<未配置>",
                    "project": router.config.project,
                },
                "logs": [],
            }
        # Python 逃生舱的两道门禁状态：sidecar 侧开关 + 引擎侧开关
        data = result.setdefault("data", {})
        data["pythonExposed"] = router.config.enable_python
        if data.get("pythonGateOpen") is None:
            data["pythonGateOpen"] = None  # 离线时无从得知，需实跑一次才知道

        # 实例信息：agent 需要知道"连的是哪个进程"，而不只是"连上了"
        live = router.live
        data["endpoint"] = live.base
        picked = live.selected
        if picked:
            data["instance"] = {
                "pid": picked.get("pid"),
                "port": picked.get("port"),
                "slot": picked.get("slot") or "",
                "projectPath": picked.get("projectPath"),
                "heartbeatUtc": picked.get("heartbeatUtc"),
            }
        if live.instances:
            data["instances"] = [
                {"pid": item.get("pid"), "port": item.get("port"), "slot": item.get("slot") or ""}
                for item in live.instances
            ]
        if live.stale:
            # 崩溃残留：直接告诉 agent，不要让它自己去翻目录
            data["staleInstances"] = [
                {"pid": s.get("pid"), "port": s.get("port")} for s in live.stale
            ]
            data["staleNote"] = ("Saved/AgentBridge 下有 %d 个已死实例的记录（崩溃或强杀残留）。"
                                 "不影响使用，可删除对应 instance-<pid>.json" % len(live.stale))
        return format_result(result)

    backend = router.backend_for_call(force)
    result = backend.call(engine_tool, payload)
    result.setdefault("backend", backend.name)
    return format_result(result)


# ────────────────────────────────────────────────────────────────
# JSON-RPC / MCP
# ────────────────────────────────────────────────────────────────
def handle_message(message, router):
    method = message.get("method")
    msg_id = message.get("id")

    if msg_id is None and method and method.startswith("notifications/"):
        return None

    if method == "initialize":
        return {
            "jsonrpc": "2.0",
            "id": msg_id,
            "result": {
                "protocolVersion": PROTOCOL_VERSION,
                "capabilities": {"tools": {"listChanged": False}},
                "serverInfo": {"name": SERVER_NAME, "version": SERVER_VERSION},
            },
        }

    if method == "tools/list":
        return {
            "jsonrpc": "2.0",
            "id": msg_id,
            "result": {"tools": tool_definitions(router.config.enable_python)},
        }

    if method == "tools/call":
        params = message.get("params") or {}
        try:
            text = handle_tool_call(params.get("name"), params.get("arguments") or {}, router)
            # format_result 把失败也渲染成可读文本（不抛异常），所以不能光凭"没异常"
            # 就判定成功——否则编译失败、资产写失败这些都会报成 isError=false。
            is_error = _text_indicates_failure(text)
            return {"jsonrpc": "2.0", "id": msg_id,
                    "result": {"content": [{"type": "text", "text": text}], "isError": is_error}}
        except BridgeError as exc:
            return {"jsonrpc": "2.0", "id": msg_id, "result": {"content": [{"type": "text", "text": "失败: %s" % exc}], "isError": True}}
        except Exception as exc:  # 兜底：任何异常都转成工具错误，不能让进程退出
            log("工具调用异常: %r" % exc)
            return {"jsonrpc": "2.0", "id": msg_id, "result": {"content": [{"type": "text", "text": "内部错误: %r" % exc}], "isError": True}}

    if method == "ping":
        return {"jsonrpc": "2.0", "id": msg_id, "result": {}}

    if method == "resources/list":
        return {"jsonrpc": "2.0", "id": msg_id, "result": {"resources": []}}

    if method == "prompts/list":
        return {"jsonrpc": "2.0", "id": msg_id, "result": {"prompts": []}}

    return {"jsonrpc": "2.0", "id": msg_id, "error": {"code": -32601, "message": "不支持的方法: %s" % method}}


def doctor(config):
    """
    自检：把"harness 接入是否正确"的所有前置条件一次性列出来。

    harness 接入失败时最常见的不是协议问题，而是路径/端口/解释器这类环境问题。
    这个模式让排查不依赖读日志。
    """
    checks = []

    def add(name, ok, detail):
        checks.append((name, ok, detail))

    # 1) 解释器
    exe = os.path.abspath(sys.executable or "")
    is_stub = "windowsapps" in exe.lower()
    add("python", not is_stub, exe + ("（WindowsApps stub，不建议直接用于 .mcp.json）" if is_stub else ""))

    # 2) 项目
    add("project", bool(config.project) and os.path.isfile(config.project or ""),
        config.project or "<未找到 .uproject>")

    # 3) 离线宿主可执行文件
    if config.editor_cmd:
        add("editor_cmd", os.path.isfile(config.editor_cmd), config.editor_cmd)
    else:
        add("editor_cmd", False, "<未解析到 UnrealEditor-Cmd.exe>，离线后端不可用（设 UNREAL_EDITOR_CMD）")

    # 4) 在线端点
    # 判据是 /agent/health 是否返回内容，不是端口是否 LISTENING：
    # 实测编辑器起来 ~10s 端口就监听了，但要 ~28s 插件才绑好路由。
    # 这段窗口里调用会静默退回离线后端（白付一次冷启动）。
    router = Router(config)
    router.live.resolve()

    live = False
    if router.live.conflict:
        add("instances", False,
            "%d 个本工程实例共用一份资产（PID %s）——必须只留一个"
            % (len(router.live.conflict),
               " / ".join(str(i.get("pid")) for i in router.live.conflict)))
        add("live_endpoint", False, "因多实例冲突，未连接任何端点")
    else:
        live = router.live.probe()
        actual_port = router.live.base.rsplit(":", 1)[-1]
        detail = "127.0.0.1:%s %s" % (
            actual_port,
            "在线" if live else "未响应（编辑器未开，或仍在启动中——需等 health 有返回）")
        if router.live.instances:
            picked = router.live.instances[0]
            detail += "  ← PID %s（端口由插件自动挑选）" % picked.get("pid")
        elif live:
            detail += "  ← 未读到实例文件，按默认端口连上"
        add("live_endpoint", live, detail)
        if router.live.stale:
            add("stale_instances", True,
                "%d 个已死实例的记录（崩溃/强杀残留，可删 Saved/AgentBridge/instance-*.json）"
                % len(router.live.stale))
    live = bool(router.live.instances) and not router.live.conflict and router.live.probe()

    # 5) 工具清单、身份与门禁状态
    if live:
        try:
            result = router.live.call("ping", {})
            data = result.get("data") or {}
            add("tools", bool(data.get("tools")), "%d 个工具" % len(data.get("tools") or []))
            add("asset_registry", bool(data.get("assetRegistryReady")), str(data.get("assetRegistryReady")))

            # 身份：连上的到底是真编辑器还是常驻宿主。写操作前必须知道这个。
            # 优先按工程绝对路径比对（同名工程靠名字区分不出来）
            remote_path = (data.get("projectPath") or "").strip()
            local_path = config.project or ""
            if remote_path and local_path:
                same = _normalize_path(remote_path) == _normalize_path(local_path)
                shown = remote_path
            else:
                remote_name = (data.get("project") or "").strip()
                local_name = os.path.splitext(os.path.basename(local_path))[0] if local_path else ""
                same = (not remote_name) or (not local_name) or remote_name.lower() == local_name.lower()
                shown = remote_name
            add("target_project", same,
                "对端='%s' PID=%s host=%s%s" % (
                    shown, data.get("pid"), data.get("host"),
                    "" if same else "  ← 与本地不一致，写操作会被拒绝！"))

            gate = data.get("pythonGateOpen")
            add("python_gate", True, "引擎侧门禁=%s（%s）" % (
                gate,
                "在线模式需人工开：控制台 AgentBridge.EnablePython 1" if gate is False else "已开"))
        except Exception as exc:  # noqa: BLE001
            add("tools", False, "ping 失败: %s" % exc)
    else:
        add("tools", True, "离线可用（每次调用冷启动引擎，耗时数十秒~数分钟）")

    # 6) 第一道门禁
    add("python_exposed", True,
        "AGENT_BRIDGE_ENABLE_PYTHON=%s → run_python %s" % (
            "1" if config.enable_python else "0",
            "已暴露" if config.enable_python else "未暴露"))

    # 7) 写操作对编辑器的策略
    add("editor_write", True,
        "%s（AGENT_BRIDGE_ALLOW_EDITOR_WRITE=%s）" % (
            "允许写真编辑器" if config.allow_editor_write else "禁止写真编辑器（推荐）",
            "1" if config.allow_editor_write else "0"))

    width = max(len(name) for name, _, _ in checks)
    lines = ["Agent Bridge 自检", "=" * (width + 40)]
    for name, ok, detail in checks:
        lines.append("[%s] %-*s  %s" % ("OK" if ok else "--", width, name, detail))
    lines.append("=" * (width + 40))
    lines.append("提示：把本文件路径与当前 python 解释器填进 .mcp.json 即可接入 harness。")
    lines.append("      当前解释器：%s" % exe)
    lines.append("      当前脚本  ：%s" % os.path.abspath(__file__))
    return "\n".join(lines)


def print_config(config):
    """
    输出可直接粘进 .mcp.json 的配置片段。

    入口用 Python Launcher `py -3`（Windows）：它会挑真实解释器，
    不会命中 Microsoft Store 的 stub。其它平台用 python3。
    """
    script = os.path.abspath(__file__).replace("\\", "/")
    if os.name == "nt":
        command, args = "py", ["-3", script]
    else:
        command, args = "python3", [script]

    snippet = {
        "mcpServers": {
            # 服务名用插件名，不带项目名：这套配置拷到别的项目也不用改
            "agent-bridge": {
                "command": command,
                "args": args,
                "env": {
                    "AGENT_BRIDGE_ENABLE_PYTHON": "1" if config.enable_python else "0",
                    **({"AGENT_BRIDGE_SLOT": config.slot} if config.slot else {}),
                },
            }
        }
    }
    return json.dumps(snippet, ensure_ascii=False, indent=2)

def _parse_slot_arg(argv):
    for index, arg in enumerate(argv):
        if arg == "--slot" and index + 1 < len(argv):
            return argv[index + 1].strip()
        if arg.startswith("--slot="):
            return arg.split("=", 1)[1].strip()
    return ""


def main():
    config = Config()
    cli_slot = _parse_slot_arg(sys.argv[1:])
    if cli_slot:
        config.slot = cli_slot
    router = Router(config)

    if "--version" in sys.argv:
        sys.stdout.write("%s %s\n" % (SERVER_NAME, SERVER_VERSION))
        return

    if "--doctor" in sys.argv:
        sys.stdout.write(doctor(config) + "\n")
        return

    if "--print-config" in sys.argv:
        sys.stdout.write(print_config(config) + "\n")
        return

    # 曾有第三个后端（常驻无头宿主 --serve），已因资产写竞争移除。
    # 这里显式报错而不是静默进入 stdio 模式——否则会挂成一个"假死"的 MCP 服务，
    # 让用户以为配置生效了。
    if "--serve" in sys.argv:
        sys.stderr.write(
            "[agent-bridge] --serve 已被移除。\n"
            "本工具只有两条路径：编辑器开着走在线端点，编辑器关着走 commandlet 冷启动。\n"
            "原因：常驻宿主会与编辑器同时持有同一份工程资产，保存时静默互相覆盖。\n"
            "需要低延迟请直接开着编辑器。\n")
        sys.exit(2)

    log("启动：project=%s port=%d editorCmd=%s"
        % (config.project, config.port, config.editor_cmd or "<未配置>"))

    for raw_line in sys.stdin:
        line = raw_line.strip()
        if not line:
            continue
        try:
            message = json.loads(line)
        except ValueError:
            log("无法解析的输入行: %s" % line[:200])
            continue

        is_batch = isinstance(message, list)
        items = message if is_batch else [message]
        responses = []
        for item in items:
            if not isinstance(item, dict):
                continue
            response = handle_message(item, router)
            if response is not None:
                responses.append(response)

        if not responses:
            continue

        payload = responses if is_batch else responses[0]
        # 协议响应一律用 ASCII 转义输出：
        # stdout 是 MCP 的字节通道，客户端按什么代码页解码并不可控，
        # 原始 UTF-8 中文在部分 Windows 客户端上会变成乱码。
        # 转义后是纯 ASCII，任何解码器都能正确还原出中文。
        sys.stdout.write(json.dumps(payload, ensure_ascii=True) + "\n")
        sys.stdout.flush()


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        pass
