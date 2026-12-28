#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""贪吃蛇对抗的命令行入口。

    python3 games/snake/snake.py match --players alice:llm,bob:llm --matches 2
    python3 games/snake/snake.py rules
    python3 games/snake/snake.py replay <回放文件> [--focus 名字]

本文件只做一件事：把 `games/snake/` 放进 sys.path，然后交给 snake.player。

> 注意：本目录里同时有 `snake.py`（本文件）和 `snake/`（包）。Python 导入时
> **目录优先于同名的 .py 文件**，所以 `import snake` 拿到的是包，不是本文件。
> 本文件以 `__main__` 的身份运行，不会被当成模块导入。

只用标准库，Python 3.6 兼容。
"""

import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)

from snake.player import main  # noqa: E402

if __name__ == "__main__":
    sys.exit(main())
