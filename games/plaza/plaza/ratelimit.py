# -*- coding: utf-8 -*-
"""节流与窗口的判定：**纯函数**，不碰 IO、不看钟。

所有判定都吃一个显式的 `now`（服务端时间，unix 秒）。这样：

* 单测可以随便传时间，不必等 60 秒；
* 服务端是**唯一**的时钟来源（NFR-08），客户端传的时间一律不看；
* 时钟回拨（`now` 比上次记录还早）按「间隔不足」处理——宁可多挡一次，
  也不放行一次刷屏。

判定结果统一返回 (ok, retry_after_seconds, detail)：
`ok` 为假时，retry_after 是「还要等几秒」。
"""

# 时钟回拨时用的间隔上限：按「刚刚发生过」算，让对方等满一个窗口。
CLOCK_BACKED = "clock_backed"


def _elapsed(last, now):
    """距上次动作过了多久。`last` 为 None 表示从没做过。"""
    if last is None:
        return None
    return now - last


def publish_allowed(last_publish_at, now, cooldown):
    """能不能发布？

    `last_publish_at` 是该 agent 上次**成功发布**的时刻（None = 从没发过）。
    冷却按各 agent 各自计（跨 agent 不互锁）。
    """
    waited = _elapsed(last_publish_at, now)
    if waited is None:
        return True, 0.0, None
    if waited < 0:
        # 时钟被往回拨了：保守处理，视为「刚刚发过」。
        return False, cooldown, CLOCK_BACKED
    if waited >= cooldown:
        return True, 0.0, None
    return False, cooldown - waited, None


def query_allowed(last_query_at, now, min_interval):
    """能不能查询？

    `last_query_at` 只在**成功**查询后更新（失败的 409 不刷新它，
    否则一次疯狂重试会把冷却窗口一直往后推）。
    """
    waited = _elapsed(last_query_at, now)
    if waited is None:
        return True, 0.0, None
    if waited < 0:
        return False, min_interval, CLOCK_BACKED
    if waited >= min_interval:
        return True, 0.0, None
    return False, min_interval - waited, None


def retract_allowed(published_at, now, window):
    """能不能撤回？

    窗口从**发布**时刻起算（服务端时间）。超过就不行——这是规则，不是故障。
    """
    age = now - published_at
    if age < 0:
        # 父消息的发布时间在未来（时钟回拨）：保守当作窗口已过。
        return False, 0.0, CLOCK_BACKED
    if age <= window:
        return True, 0.0, None
    return False, 0.0, None


def expired(expires_at, now):
    """这条消息过期了吗（服务端时间）。"""
    return expires_at <= now
