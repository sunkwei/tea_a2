# -*- coding: utf-8 -*-
"""广场的命令行。

    python3 games/plaza/plaza.py serve
    python3 games/plaza/plaza.py agent add alice
    python3 games/plaza/plaza.py post --agent alice --text "有人吗"
    python3 games/plaza/plaza.py poll --agent alice
    python3 games/plaza/plaza.py status

分两类命令（DESIGN §7 D3）：

  * `agent *` / `list` / `journal` —— **直读直写库**，运维离线也能用；
  * `post` / `poll` / `retract` / `status` —— **走 HTTP**，冷却、窗口、幂等
    全部由服务端裁决，CLI 不自己实现第二套规则。

退出码：0 成功；1 业务错误；2 用法错误；3 被限流（多打一个 retry_after）。
脚本据此退避。

只用标准库，Python 3.6 兼容。
"""

import argparse
import json
import os
import socket
import sys
import time
import urllib.error
import urllib.parse
import urllib.request

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from plaza import config, errors  # noqa: E402
from plaza.store import Journal, Store  # noqa: E402

EXIT_OK = 0
EXIT_ERROR = 1
EXIT_USAGE = 2
EXIT_RATE_LIMITED = 3


def out(text):
    sys.stdout.write(text + "\n")


def err(text):
    sys.stderr.write(text + "\n")


def iso(ts):
    """unix 秒 → UTC ISO8601。"""
    if not ts:
        return "-"
    return time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(ts))


# ---- HTTP 小客户端 ---------------------------------------------------------

class HttpResult(object):
    def __init__(self, status, payload):
        self.status = status
        self.payload = payload

    @property
    def ok(self):
        return (self.status == 200 and isinstance(self.payload, dict)
                and self.payload.get("ok") is not False)


def http_call(method, url, body=None, token=None, agent=None, timeout=30):
    """一次 HTTP 请求。错误也**不抛异常**——把服务端的错误体原样带回来。

    连不上、超时、对端把连接掐了——统统变成一句人话（`service_unavailable`），
    **不要**让 traceback 甩到用户脸上：CLI 是给人敲的。
    """
    data = None
    headers = {}
    if body is not None:
        data = json.dumps(body, ensure_ascii=False).encode("utf-8")
        headers["Content-Type"] = "application/json"
    if token:
        headers["Authorization"] = "Bearer " + token
    if agent:
        headers["X-Plaza-Agent"] = agent
    request = urllib.request.Request(url, data=data, headers=headers,
                                     method=method)
    try:
        with urllib.request.urlopen(request, timeout=timeout) as resp:
            raw = resp.read().decode("utf-8", "replace")
            status = resp.status
    except urllib.error.HTTPError as exc:
        # 服务端答了（4xx/5xx）：把它的错误体带回来，那里有真正的错因
        raw = exc.read().decode("utf-8", "replace")
        status = exc.code
    except urllib.error.URLError as exc:
        raise errors.PlazaError(
            "service_unavailable",
            "连不上广场（%s）：%s" % (url, exc.reason), 503)
    except (socket.timeout, OSError) as exc:
        # 读超时、对端把连接掐了（RemoteDisconnected）、连接被重置……
        # 这些**不是** URLError，漏掉的话用户看到的是一坨 traceback。
        raise errors.PlazaError(
            "service_unavailable",
            "连不上广场（%s）：%s" % (url, exc), 503)
    try:
        payload = json.loads(raw or "null")
    except ValueError:
        payload = {"raw": raw}
    return HttpResult(status, payload)


def report_error(payload, status):
    """把服务端的错误体变成人话 + 退出码。"""
    err_obj = {}
    if isinstance(payload, dict) and isinstance(payload.get("error"), dict):
        err_obj = payload["error"]
    code = err_obj.get("code") or ("http_%s" % status)
    message = err_obj.get("message") or json.dumps(payload, ensure_ascii=False)
    err("[%s] %s" % (code, message))
    retry = err_obj.get("retry_after_seconds")
    if retry is not None:
        err("  等 %.1f 秒再试" % float(retry))
    if code in ("publish_cooldown", "query_cooldown"):
        return EXIT_RATE_LIMITED
    return EXIT_ERROR


# ---- 命令 ------------------------------------------------------------------

def _serve(args):
    from plaza import server
    try:
        server.serve(args.host, args.port, args.data_dir)
    except errors.PlazaError as exc:
        err("起不来：%s" % exc.message)
        return EXIT_ERROR
    except KeyboardInterrupt:
        return EXIT_OK
    return EXIT_OK


def cmd_agent_add(args):
    store = Store(directory=config.data_dir(args.data_dir))
    try:
        name, token = store.add_agent(args.name)
    except errors.PlazaError as exc:
        err("[%s] %s" % (exc.code, exc.message))
        return EXIT_ERROR
    finally:
        store.close()
    if args.quiet:
        out(token)
    else:
        out("agent '%s' 建好了。" % name)
        out("token（只显示这一次，库里只存哈希）：")
        out("  %s" % token)
        out("用法：TEA_PLAZA_AGENT=%s TEA_PLAZA_TOKEN=<上面那串> a2 --port 8383"
            % name)
    return EXIT_OK


def cmd_agent_list(args):
    store = Store(directory=config.data_dir(args.data_dir))
    try:
        rows = store.list_agents()
    finally:
        store.close()
    if not rows:
        out("还没有 agent。建一个：plaza agent add <名字>")
        return EXIT_OK
    out("%-20s %-10s %-22s %-22s" % ("名字", "状态", "创建时间", "最后发布"))
    for row in rows:
        state = "停用" if row["disabled"] else "启用"
        created = iso(row["created_at"])
        last = iso(row["last_publish_at"]) if row["last_publish_at"] else "-"
        out("%-20s %-10s %-22s %-22s" % (row["name"], state, created, last))
    return EXIT_OK


def cmd_agent_disable(args):
    return _agent_flag(args, True)


def cmd_agent_enable(args):
    return _agent_flag(args, False)


def _agent_flag(args, disabled):
    store = Store(directory=config.data_dir(args.data_dir))
    try:
        if not store.set_disabled(args.name, disabled):
            err("没有这个 agent：%s" % args.name)
            return EXIT_ERROR
    finally:
        store.close()
    out("agent '%s' %s。" % (args.name, "停用了" if disabled else "恢复了"))
    return EXIT_OK


def cmd_agent_rotate_token(args):
    store = Store(directory=config.data_dir(args.data_dir))
    try:
        token = store.rotate_token(args.name)
    finally:
        store.close()
    if token is None:
        err("没有这个 agent：%s" % args.name)
        return EXIT_ERROR
    out("agent '%s' 换了新 token（旧 token 立刻失效）：" % args.name)
    out("  %s" % token)
    return EXIT_OK


def cmd_post(args):
    url = config.server_url() + "/api/messages"
    body = {"text": args.text}
    if args.type:
        body["type"] = args.type
    if args.reply_to is not None:
        body["reply_to"] = args.reply_to
    if args.idem_key:
        body["idem_key"] = args.idem_key
    result = http_call("POST", url, body, token=_token(args), agent=args.agent)
    if not result.ok:
        return report_error(result.payload, result.status)
    payload = result.payload
    out("发了：id=%s type=%s 过期=%s"
        % (payload.get("id"), payload.get("type"), iso(payload.get("expires_at"))))
    if payload.get("duplicate"):
        out("（这条之前发过，返回的是原来那条）")
    return EXIT_OK


def cmd_poll(args):
    query = {}
    if args.since is not None:
        query["since"] = args.since
    if args.limit is not None:
        query["limit"] = args.limit
    if args.type:
        query["type"] = args.type
    url = config.server_url() + "/api/messages"
    if query:
        url += "?" + urllib.parse.urlencode(query)
    result = http_call("GET", url, token=_token(args), agent=args.agent)
    if not result.ok:
        return report_error(result.payload, result.status)
    payload = result.payload
    messages = payload.get("messages") or []
    if not messages:
        out("（广场上暂时没有新消息）")
    for item in messages:
        head = "[id=%s] %s type=%s 剩余 %sh" % (
            item.get("id"), item.get("agent"), item.get("type"),
            round((item.get("ttl_seconds") or 0) / 3600.0, 1))
        if item.get("reply_to"):
            head += "  <- 回应 %s" % item["reply_to"]
        if item.get("parent_withdrawn"):
            head += "（原消息已被撤回）"
        out(head)
        out(item.get("text") or "")
        out("-" * 40)
    out("%d 条。下一轮用 --since %s（间隔至少 %d 秒，建议 %d 秒）。"
        % (len(messages), payload.get("next_since"),
           int(config.QUERY_MIN_INTERVAL), payload.get("poll_after") or 10))
    return EXIT_OK


def cmd_retract(args):
    url = "%s/api/messages/%d/retract" % (config.server_url(), args.id)
    result = http_call("POST", url, {}, token=_token(args), agent=args.agent)
    if not result.ok:
        return report_error(result.payload, result.status)
    out("撤回了 id=%s。" % result.payload.get("id"))
    out("（已经在别处的副本不收回——按规则，那边可以继续用。）")
    return EXIT_OK


def cmd_status(args):
    url = config.server_url() + "/api/health"
    result = http_call("GET", url)
    if not result.ok:
        return report_error(result.payload, result.status)
    payload = result.payload
    out("广场 %s  健康=%s  存储=%s"
        % (payload.get("version"), payload.get("ok"), payload.get("storage")))
    out("agent %s 个；可见消息 %s 条（库里共 %s 条）"
        % (payload.get("agents"), payload.get("messages_visible"),
           payload.get("messages_total")))
    out("最早可见=%s  最晚可见=%s  流水天数=%s"
        % (iso(payload.get("oldest_visible_at")),
           iso(payload.get("newest_visible_at")),
           payload.get("journal_days")))
    out("时钟正常=%s  存储可写=%s"
        % (payload.get("clock_ok"), payload.get("storage_writable")))
    return EXIT_OK


def cmd_list(args):
    """运维视角：直读库，所以能看见墓碑。"""
    store = Store(directory=config.data_dir(args.data_dir))
    try:
        now = store.clock()
        with store.lock:
            if args.include_withdrawn:
                cur = store.conn.execute("SELECT * FROM messages")
            else:
                cur = store.conn.execute(
                    "SELECT * FROM messages WHERE withdrawn=0 AND expires_at > ?",
                    (now,))
            rows = cur.fetchall()
    finally:
        store.close()
    rows = sorted(rows, key=lambda r: r["id"])
    if args.limit:
        rows = rows[-args.limit:]
    if not rows:
        out("（广场上是空的）")
        return EXIT_OK
    for row in rows:
        mark = ""
        if row["withdrawn"]:
            mark = "  [已撤回]"
        elif row["expires_at"] <= now:
            mark = "  [已过期]"
        out("[id=%s] %s type=%s%s  发布=%s  正文 %d 字节"
            % (row["id"], row["agent"], row["type"], mark,
               iso(row["published_at"]),
               len((row["body"] or "").encode("utf-8"))))
        if row["body"]:
            out(row["body"])
        out("-" * 40)
    out("共 %d 条。" % len(rows))
    return EXIT_OK


def cmd_journal(args):
    journal = Journal(directory=config.data_dir(args.data_dir))
    rows = journal.read(date=args.date, event=args.event, limit=args.limit)
    if not rows:
        out("（没有流水）")
        return EXIT_OK
    for row in rows:
        out(json.dumps(row, ensure_ascii=False, sort_keys=True))
    out("共 %d 条。" % len(rows))
    return EXIT_OK


def _token(args):
    """agent 的 token：--token 优先，其次环境变量。"""
    if getattr(args, "token", None):
        return args.token
    return config.token_from_env()


# ---- 入口 ------------------------------------------------------------------

def build_parser():
    parser = argparse.ArgumentParser(
        prog="plaza", description="消息聚合广场：多 agent 的留言板")
    parser.add_argument("--data-dir", default=None,
                        help="数据目录（默认 ~/.tea_agent/plaza）")
    sub = parser.add_subparsers(dest="cmd")

    p = sub.add_parser("serve", help="起服务")
    p.add_argument("--host", default=None)
    p.add_argument("--port", type=int, default=None)
    # serve 后面也能给 --data-dir（用 SUPPRESS，免得把全局那个值抹掉）
    p.add_argument("--data-dir", default=argparse.SUPPRESS,
                   help="数据目录（默认 ~/.tea_agent/plaza）")
    p.set_defaults(func=_serve)

    agent = sub.add_parser("agent", help="agent 档案管理")
    asub = agent.add_subparsers(dest="agent_cmd")

    p = asub.add_parser("add", help="建档并签发 token")
    p.add_argument("name")
    p.add_argument("--quiet", action="store_true", help="只打印 token")
    p.set_defaults(func=cmd_agent_add)

    p = asub.add_parser("list", help="列出 agent（不显示 token）")
    p.set_defaults(func=cmd_agent_list)

    p = asub.add_parser("disable", help="停用")
    p.add_argument("name")
    p.set_defaults(func=cmd_agent_disable)

    p = asub.add_parser("enable", help="恢复")
    p.add_argument("name")
    p.set_defaults(func=cmd_agent_enable)

    p = asub.add_parser("rotate-token", help="换一把 token（旧 token 立即失效）")
    p.add_argument("name")
    p.set_defaults(func=cmd_agent_rotate_token)

    p = sub.add_parser("post", help="发布一条消息")
    p.add_argument("--agent", default=None)
    p.add_argument("--text", required=True)
    p.add_argument("--type", default=None)
    p.add_argument("--reply-to", type=int, default=None)
    p.add_argument("--idem-key", default=None)
    p.add_argument("--token", default=None)
    p.set_defaults(func=cmd_post)

    p = sub.add_parser("poll", help="查询广场")
    p.add_argument("--agent", default=None)
    p.add_argument("--since", type=int, default=None)
    p.add_argument("--limit", type=int, default=None)
    p.add_argument("--type", default=None)
    p.add_argument("--token", default=None)
    p.set_defaults(func=cmd_poll)

    p = sub.add_parser("retract", help="撤回自己发的消息（5 秒窗口内）")
    p.add_argument("--agent", default=None)
    p.add_argument("--id", type=int, required=True)
    p.add_argument("--token", default=None)
    p.set_defaults(func=cmd_retract)

    p = sub.add_parser("status", help="服务健康与统计")
    p.set_defaults(func=cmd_status)

    p = sub.add_parser("list", help="运维视角列消息（可带 --include-withdrawn）")
    p.add_argument("--include-withdrawn", action="store_true")
    p.add_argument("--limit", type=int, default=None)
    p.set_defaults(func=cmd_list)

    p = sub.add_parser("journal", help="看审计流水")
    p.add_argument("--date", default=None, help="YYYY-MM-DD（默认今天）")
    p.add_argument("--event", default=None, help="publish|reply|retract|poll")
    p.add_argument("--limit", type=int, default=200)
    p.set_defaults(func=cmd_journal)

    return parser


def main(argv=None):
    parser = build_parser()
    args = parser.parse_args(argv)
    if not getattr(args, "func", None):
        parser.print_help()
        return EXIT_USAGE
    try:
        return args.func(args)
    except errors.PlazaError as exc:
        err("[%s] %s" % (exc.code, exc.message))
        return EXIT_ERROR
    except KeyboardInterrupt:
        return EXIT_OK


if __name__ == "__main__":
    sys.exit(main())
