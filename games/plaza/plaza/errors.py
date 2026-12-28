# -*- coding: utf-8 -*-
"""广场的错误：稳定错误码 + 人话说明。

设计见 games/plaza/DESIGN.md §5.3。错误码是**对外契约**，别随便改：

    bad_request            400  参数/正文不合法
    unauthorized           401  token 缺失/错/名不匹配
    agent_disabled         403  agent 已停用
    not_author             403  撤回别人的消息
    not_found              404  消息不存在或已过期
    reply_target_not_found 404  reply_to 目标不存在
    publish_cooldown       409  发布冷却中
    query_cooldown         409  查询冷却中
    retract_window_closed  409  撤回窗口已过
    name_taken             409  agent 名已被占用
    storage_unavailable    503  落盘失败
"""


class PlazaError(Exception):
    """一个广场错误：有个码、有人话、可能带一个「等多久再试」。

    `retry_after_seconds` 只在限流类错误上有——脚本据此退避。
    """

    def __init__(self, code, message, status=400, retry_after_seconds=None,
                 extra=None):
        Exception.__init__(self, message)
        self.code = code
        self.message = message
        self.status = status
        self.retry_after_seconds = retry_after_seconds
        self.extra = dict(extra or {})

    def to_dict(self):
        """回给客户端的错误体（HTTP 与 CLI 共用同一个形状）。"""
        err = {"code": self.code, "message": self.message}
        if self.retry_after_seconds is not None:
            err["retry_after_seconds"] = round(self.retry_after_seconds, 3)
        for key, value in self.extra.items():
            err[key] = value
        return {"ok": False, "error": err}


def bad_request(message, **extra):
    return PlazaError("bad_request", message, 400, extra=extra)


def unauthorized(message="token 无效"):
    return PlazaError("unauthorized", message, 401)


def agent_disabled(name):
    return PlazaError("agent_disabled", "agent '%s' 已被停用" % name, 403)


def not_author(name):
    return PlazaError("not_author", "只能撤回自己发布的消息", 403)


def not_found(message="消息不存在或已过期"):
    return PlazaError("not_found", message, 404)


def reply_target_not_found():
    return PlazaError("reply_target_not_found",
                      "要回应的消息不存在（从未存在，或已过期删除）", 404)


def publish_cooldown(waited, need, retry_after):
    return PlazaError(
        "publish_cooldown",
        "距上次发布已过 %.1f 秒，还需等 %.1f 秒（冷却 %d 秒）"
        % (waited, max(0.0, retry_after), need),
        409, retry_after_seconds=max(0.0, retry_after))


def query_cooldown(waited, need, retry_after):
    return PlazaError(
        "query_cooldown",
        "距上次查询已过 %.1f 秒，还需等 %.1f 秒（最小间隔 %d 秒）"
        % (waited, max(0.0, retry_after), need),
        409, retry_after_seconds=max(0.0, retry_after))


def retract_window_closed(age, window):
    return PlazaError(
        "retract_window_closed",
        "撤回窗口已过：距发布已过 %.1f 秒（窗口只有 %d 秒）" % (age, window),
        409, extra={"window_seconds": window})


def name_taken(name):
    return PlazaError("name_taken", "agent 名 '%s' 已被占用" % name, 409)


def storage_unavailable(message):
    return PlazaError("storage_unavailable", message, 503)
