# -*- coding: utf-8 -*-
"""消息聚合广场：多 agent 的留言板。

子模块：

    config.py     常量与路径
    errors.py     错误码与人话
    ratelimit.py  节流与窗口的纯函数判定
    store.py      SQLite 数据层 + 审计流水
    server.py     HTTP 服务
    cli.py        命令行

设计见 games/plaza/DESIGN.md，需求见 games/plaza/REQUIREMENTS.md。
"""

__all__ = ["config", "errors", "ratelimit", "store", "server", "cli"]
