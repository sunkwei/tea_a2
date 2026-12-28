# -*- coding: utf-8 -*-
"""参赛者代码的运行器：一个人一个进程，跑整局。

协议（stdin/stdout 都是一行一个 JSON）：

    ← {"view": {...}}          这一轮的局面
    → {"dir": "up"}            参赛者要走的方向
    → {"error": "..."}         出错了（这一轮算没走）

**为什么单独一个进程**：参赛者的代码是模型写的，不能让它把裁判搞崩。
一个参赛者崩了或超时了，只有它自己掉线（这一轮算没走），别人照跑。

**为什么一轮局里不重启**：模块级变量可以当跨轮的状态用（记住自己上一轮
在干嘛、上一轮吃过哪个食物）。只有崩了/超时了才重启（状态会丢，但总比
整局停摆好）。

**stdout 是协议通道**：参赛者代码里的 print 会被挪到 stderr 去，免得把
协议冲掉（它想留日志就写 stderr）。

只用标准库，Python 3.6 兼容。
"""

import io
import json
import os
import sys
import traceback


def _load_solution(code_path):
    """把参赛者的代码加载成一个命名空间。

    返回 (namespace, error)。加载失败不抛——记下错误，每轮都回错误。
    """
    namespace = {"__name__": "snake_solution", "__file__": code_path}
    try:
        with io.open(code_path, "r", encoding="utf-8") as handle:
            source = handle.read()
    except (IOError, OSError) as exc:
        return namespace, "读不到代码：%s" % exc
    real_stdout = sys.stdout
    sys.stdout = io.StringIO()
    try:
        exec(compile(source, code_path, "exec"), namespace)  # noqa: S102
    except BaseException as exc:  # noqa: BLE001 - 参赛者的代码什么都可能抛
        sys.stdout = real_stdout
        detail = "".join(traceback.format_exception_only(type(exc), exc)).strip()
        return namespace, "代码加载失败：%s" % detail
    finally:
        sys.stdout = real_stdout
    return namespace, ""


def main(argv=None):
    argv = list(argv if argv is not None else sys.argv)
    if len(argv) < 2:
        sys.stderr.write("usage: worker.py <code.py>\n")
        return 2
    code_path = argv[1]
    namespace, load_error = _load_solution(code_path)
    decide = namespace.get("decide")
    if not load_error and not callable(decide):
        load_error = "代码里没有可调用的 decide(view)。"

    real_stdout = sys.stdout
    while True:
        line = sys.stdin.readline()
        if not line:
            break
        line = line.strip()
        if not line:
            continue
        reply = {}
        try:
            payload = json.loads(line)
        except ValueError as exc:
            reply = {"error": "局面不是 JSON：%s" % exc}
        else:
            # 协议这一行是信封 `{"view": {...}}`：decide(view) 要拿到的是**信封
            # 里那个局面**，不是信封本身（交出去的是信封的话，view["me"]
            # 全都没了，参赛者的代码只能走兜底 -> 每轮都往一个方向撞墙）。
            view = payload
            if isinstance(payload, dict) and isinstance(payload.get("view"), dict):
                view = payload["view"]
            if load_error:
                reply = {"error": load_error}
            else:
                buffer = io.StringIO()
                sys.stdout = buffer
                try:
                    result = decide(view)
                    error = None
                except BaseException as exc:  # noqa: BLE001
                    detail = "".join(
                        traceback.format_exception_only(type(exc), exc)).strip()
                    result = None
                    error = "decide 抛异常：%s" % detail
                finally:
                    sys.stdout = real_stdout
                if error:
                    reply = {"error": error}
                else:
                    reply = {"dir": result}
        try:
            real_stdout.write(json.dumps(reply, ensure_ascii=False) + "\n")
            real_stdout.flush()
        except (IOError, OSError, ValueError):
            break
    return 0


if __name__ == "__main__":
    sys.exit(main())
