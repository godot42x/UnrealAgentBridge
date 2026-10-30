"""
Agent Bridge 的固定执行包装器（run_python 工具内部使用）。

不要把这个文件和用户脚本混为一谈：
  - 用户脚本由调用方提供，写在同目录的 script.py
  - 本文件负责捕获 stdout/stderr、兜住异常、把结果写成 result.json

为什么单独放一个文件而不是塞进 C++ 字符串：
  C++ 字符串里的 Python 代码没有语法检查，改错一个字（哪怕只是把 with 写成 _with）
  也要等运行时才炸。放在 .py 文件里，编辑器与 linter 都能静态检查。

为什么结果写文件而不是靠返回值：
  ExecPythonCommandEx 的 CommandResult 在 ExecuteFile 模式下只用于承载异常信息，
  没有可用的结构化返回值通道。文件是可靠的交换介质。
  关键性质：本文件由脚本自己写出，所以"文件存在"本身就是"脚本跑到了收尾"的信号。

输出协议：
  stdout  <- print()          （经 contextlib.redirect_stdout 重定向）
  stderr  <- sys.stderr       （经 contextlib.redirect_stderr 重定向）
  result  <- 用户脚本的全局 RESULT 变量（任意可 JSON 化的值）
  ok      <- 脚本是否跑完（未抛未捕获异常）
"""

import contextlib
import io
import json
import os
import traceback

_dir = os.path.dirname(os.path.abspath(__file__))

with open(os.path.join(_dir, 'script.py'), 'r', encoding='utf-8') as _f:
    _src = _f.read()

_out = io.StringIO()
_err = io.StringIO()
_tb = None
_ok = True

# 用户脚本在独立命名空间里执行：不会污染 Python 插件的全局环境，
# 也不会让上一次执行的 import 泄漏到下一次。
_g = {'__name__': '__agent_bridge__'}

try:
    with contextlib.redirect_stdout(_out), contextlib.redirect_stderr(_err):
        exec(compile(_src, '<agent_bridge_script>', 'exec'), _g)
except BaseException:
    _ok = False
    _tb = traceback.format_exc()

_payload = {
    'ok': _ok,
    'stdout': _out.getvalue(),
    'stderr': _err.getvalue(),
    'traceback': _tb,
    'result': _g.get('RESULT'),
}

with open(os.path.join(_dir, 'result.json'), 'w', encoding='utf-8') as _f:
    json.dump(_payload, _f, ensure_ascii=False, default=str)
