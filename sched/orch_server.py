#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""任务编排服务（给人敲的那条命令）。

    python3 sched/orch_server.py                      # 8291
    python3 sched/orch_server.py --port 8291 --agent http://127.0.0.1:8383

浏览器打开 http://127.0.0.1:8291 就是那一页界面：建工作组、提交任务、
跟负责人聊需求、定预算和死线、看进度、确认结果。

真正的东西在 `sched/orch/` 里：

  * store.py   工作组与项目的记录；
  * prompts.py 负责人与成员的话；
  * engine.py  那个一直在转的循环；
  * server.py  HTTP 接口与那一页网页；
  * ui.html    界面本身。

标准库 only。
"""

import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from orch.server import main  # noqa: E402

if __name__ == "__main__":
    sys.exit(main())
