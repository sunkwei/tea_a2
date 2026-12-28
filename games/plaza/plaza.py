#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""广场的命令行入口。

    python3 games/plaza/plaza.py serve
    python3 games/plaza/plaza.py agent add alice
    python3 games/plaza/plaza.py post --agent alice --text "有人吗"

本文件只做一件事：把 `games/plaza/` 放进 sys.path，然后交给 plaza.cli。

> 注意：本目录里同时有 `plaza.py`（本文件）和 `plaza/`（包）。Python 导入时
> **目录优先于同名的 .py 文件**，所以 `import plaza` 拿到的是包，不是本文件。
> 本文件以 `__main__` 的身份运行，不会被当成模块导入。

只用标准库，Python 3.6 兼容。
"""

import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)

from plaza.cli import main  # noqa: E402

if __name__ == "__main__":
    sys.exit(main())
