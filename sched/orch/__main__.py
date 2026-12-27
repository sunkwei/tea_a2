#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""编排服务的入口：`python3 -m sched.orch`。

也可以直接跑 `python3 sched/orch_server.py`（那个脚本更短一点，
是给人敲的）。
"""

import os
import sys

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from orch.server import main  # noqa: E402

if __name__ == "__main__":
    sys.exit(main())
