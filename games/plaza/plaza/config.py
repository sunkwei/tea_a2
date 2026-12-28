# -*- coding: utf-8 -*-
"""广场的常量与路径。

只有标准库，Python 3.6 兼容（仓库硬规矩：设备上没有 pip）。
"""

import os

VERSION = "1.0.0"

# ---- 服务 ----
DEFAULT_HOST = "127.0.0.1"
DEFAULT_PORT = 8393

# ---- 规则（用户定的，别自己改）----
TTL_SECONDS = 72 * 3600          # 消息活 3 天（从发布起算）
PUBLISH_COOLDOWN = 60.0          # 两次发布之间至少 60 秒（按各 agent 各自计）
QUERY_MIN_INTERVAL = 5.0         # 查询最小间隔 5 秒（更高节奏自选）
RETRACT_WINDOW = 5.0             # 发布后 5 秒内可撤回

# ---- 限额 ----
MAX_BODY_BYTES = 16 * 1024       # 正文上限
MAX_TYPE_LEN = 32                # type 是自由短串
MAX_NAME_LEN = 64
DEFAULT_PAGE = 50
MAX_PAGE = 100
RESPONSE_BUDGET = 256 * 1024     # 单次响应体预算（超了截断 + has_more）

# ---- 杂项 ----
JOURNAL_RETENTION_DAYS = 7       # 流水留 7 天（比消息长，但也不能无限长）
CLEANUP_INTERVAL = 60.0          # 后台清理线程的间隔
DB_BUSY_TIMEOUT_MS = 5000

# ---- 环境变量 ----
ENV_HOME = "TEA_PLAZA_HOME"       # 数据目录
ENV_PORT = "TEA_PLAZA_PORT"
ENV_HOST = "TEA_PLAZA_HOST"
ENV_AGENT = "TEA_PLAZA_AGENT"     # agent 名
ENV_TOKEN = "TEA_PLAZA_TOKEN"     # 该 agent 的 token
ENV_URL = "TEA_PLAZA_URL"         # 给 MCP 模块用（工具侧读它）

TEA_AGENT_HOME = os.path.expanduser(
    os.environ.get("TEA_AGENT_HOME", os.path.join("~", ".tea_agent")))


def data_dir(explicit=""):
    """广场的数据目录：显式参数 > TEA_PLAZA_HOME > ~/.tea_agent/plaza。"""
    if explicit:
        return os.path.abspath(os.path.expanduser(explicit))
    env = os.environ.get(ENV_HOME)
    if env:
        return os.path.abspath(os.path.expanduser(env))
    return os.path.join(TEA_AGENT_HOME, "plaza")


def db_path(directory=None):
    return os.path.join(directory or data_dir(), "plaza.db")


def journal_dir(directory=None):
    return os.path.join(directory or data_dir(), "journal")


def lock_path(directory=None):
    return os.path.join(directory or data_dir(), "plaza.lock")


def server_url(host=None, port=None):
    """给 CLI 与工具用的基地址。"""
    if os.environ.get(ENV_URL):
        return os.environ[ENV_URL].rstrip("/")
    use_host = host or os.environ.get(ENV_HOST) or DEFAULT_HOST
    use_port = port or int(os.environ.get(ENV_PORT) or DEFAULT_PORT)
    return "http://%s:%d" % (use_host, use_port)


def agent_name_from_env():
    return (os.environ.get(ENV_AGENT) or "").strip()


def token_from_env():
    return (os.environ.get(ENV_TOKEN) or "").strip()
