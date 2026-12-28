# -*- coding: utf-8 -*-
"""广场的数据层：SQLite 里的消息、agent 与冷却状态。

设计见 games/plaza/DESIGN.md §4。

三件事在这里做：

  * **消息**：发布、查询、撤回（清正文留墓碑）、过期清理；
  * **agent**：建档、签发 token、停用/恢复、轮换 token；
  * **冷却状态**：存在 agent 行上（`last_publish_at` / `last_query_at`），
    所以「重启后冷却还在」是白送的——不需要第二个真相来源。

时钟是**注入**的（`clock` 参数），单测可以推进时间，不必等 72 小时。
真跑的时候传 `time.time`。

只用标准库，Python 3.6 兼容。
"""

import hashlib
import json
import os
import re
import sqlite3
import threading
import time

from . import config, errors, ratelimit

# agent 名：字母数字与 - _ . ，不允许空格与路径字符
NAME_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9_.-]*$")

SCHEMA = """
CREATE TABLE IF NOT EXISTS meta (
  key   TEXT PRIMARY KEY,
  value TEXT NOT NULL
);

CREATE TABLE IF NOT EXISTS agents (
  name            TEXT PRIMARY KEY,
  token_sha256    TEXT NOT NULL UNIQUE,
  created_at      REAL NOT NULL,
  disabled        INTEGER NOT NULL DEFAULT 0,
  last_publish_at REAL,
  last_query_at  REAL
);

CREATE TABLE IF NOT EXISTS messages (
  id            INTEGER PRIMARY KEY AUTOINCREMENT,
  agent         TEXT NOT NULL,
  type          TEXT NOT NULL DEFAULT 'chat',
  body          TEXT,
  body_sha256   TEXT NOT NULL,
  reply_to      INTEGER,
  reply_parent_withdrawn INTEGER NOT NULL DEFAULT 0,
  published_at  REAL NOT NULL,
  expires_at    REAL NOT NULL,
  withdrawn     INTEGER NOT NULL DEFAULT 0,
  withdrawn_at  REAL,
  idem_key      TEXT,
  UNIQUE (agent, idem_key)
);

CREATE INDEX IF NOT EXISTS idx_messages_published ON messages(published_at);
CREATE INDEX IF NOT EXISTS idx_messages_reply     ON messages(reply_to);
"""

# 流水里允许出现的字段（白名单）。禁止任何「未回应/忽略/失职」类词——
# 系统没有责任语义，流水里也不该有（AC-07.2）。
JOURNAL_FIELDS = ("ts", "event", "agent", "id", "type", "reply_to", "bytes",
                  "sha256", "since", "count", "result", "reason")

# 这些词一个都不许出现在流水的字段里（AC-07.2 的断言依据）
FORBIDDEN_JOURNAL_WORDS = ("unanswered", "ignored", "overdue", "responsib",
                            "score", "duty", "penalty")


def sha256_text(text):
    return hashlib.sha256(text.encode("utf-8")).hexdigest()


def now_iso(ts=None):
    """UTC，形如 2026-12-28T04:00:00Z。"""
    if ts is None:
        ts = time.time()
    return time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(ts))


def day_of(ts):
    return time.strftime("%Y-%m-%d", time.gmtime(ts))


class Store(object):
    """广场的存储。线程安全（内部一把锁）。"""

    def __init__(self, path=None, clock=None, directory=None):
        self.dir = directory or os.path.dirname(path) or config.data_dir()
        self.path = path or config.db_path(self.dir)
        self.clock = clock or time.time
        self.lock = threading.RLock()
        if not os.path.isdir(self.dir):
            os.makedirs(self.dir)
        # check_same_thread=False：HTTP 服务是**多线程**的，同一个连接会被
        # 不同线程用到。sqlite3 默认在跨线程使用时直接抛异常——
        # 「SQLite objects created in a thread can only be used in that same
        # thread」。这里的并发由下面这把锁串起来（所有 SQL 都在锁里），
        # 所以关掉这个检查是安全的。
        self.conn = sqlite3.connect(self.path, timeout=10.0,
                                    check_same_thread=False)
        self.conn.row_factory = sqlite3.Row
        self.conn.execute("PRAGMA busy_timeout=%d" % config.DB_BUSY_TIMEOUT_MS)
        with self.lock:
            self.conn.executescript(SCHEMA)
            self.conn.commit()

    def close(self):
        with self.lock:
            try:
                self.conn.close()
            except sqlite3.Error:
                pass

    # ---- 内部小工具 -------------------------------------------------------

    def _row_agent(self, name):
        with self.lock:
            cur = self.conn.execute(
                "SELECT * FROM agents WHERE name=?", (name,))
            return cur.fetchone()

    def _row_message(self, mid):
        with self.lock:
            cur = self.conn.execute(
                "SELECT * FROM messages WHERE id=?", (int(mid),))
            return cur.fetchone()

    def _public_message(self, row, now):
        """一条消息对外的样子（墓碑没有正文）。"""
        return {
            "id": row["id"],
            "agent": row["agent"],
            "type": row["type"],
            "text": row["body"],
            "reply_to": row["reply_to"],
            "published_at": row["published_at"],
            "expires_at": row["expires_at"],
            "ttl_seconds": max(0, int(row["expires_at"] - now)),
            "withdrawn": bool(row["withdrawn"]),
            "parent_withdrawn": bool(row["reply_parent_withdrawn"]),
        }

    # ---- agent ------------------------------------------------------------

    def add_agent(self, name):
        """建档 + 签发 token。返回 (name, token)。token 只在这里是明文。"""
        name = (name or "").strip()
        if not name:
            raise errors.bad_request("agent 名不能为空")
        if len(name) > config.MAX_NAME_LEN:
            raise errors.bad_request(
                "agent 名太长（上限 %d 个字符）" % config.MAX_NAME_LEN)
        if not NAME_RE.match(name):
            raise errors.bad_request(
                "agent 名只能包含字母、数字、- _ . ，且要以字母或数字开头")
        if self._row_agent(name) is not None:
            raise errors.name_taken(name)
        token = os.urandom(24).hex()
        now = self.clock()
        with self.lock:
            try:
                self.conn.execute(
                    "INSERT INTO agents (name, token_sha256, created_at) "
                    "VALUES (?, ?, ?)", (name, sha256_text(token), now))
                self.conn.commit()
            except sqlite3.IntegrityError:
                self.conn.rollback()
                raise errors.name_taken(name)
        return name, token

    def list_agents(self):
        with self.lock:
            cur = self.conn.execute(
                "SELECT name, created_at, disabled, last_publish_at, "
                "last_query_at FROM agents ORDER BY created_at, name")
            return [dict(row) for row in cur.fetchall()]

    def set_disabled(self, name, disabled):
        with self.lock:
            cur = self.conn.execute(
                "UPDATE agents SET disabled=? WHERE name=?",
                (1 if disabled else 0, name))
            self.conn.commit()
            if cur.rowcount == 0:
                return False
        return True

    def rotate_token(self, name):
        """换一把 token；旧的立刻失效。返回新 token（明文）。"""
        token = os.urandom(24).hex()
        with self.lock:
            cur = self.conn.execute(
                "UPDATE agents SET token_sha256=? WHERE name=?",
                (sha256_text(token), name))
            self.conn.commit()
            if cur.rowcount == 0:
                return None
        return token

    def agent_by_token(self, token):
        """token → agent 行。停用的也返回（调用方据此给 403）。"""
        if not token:
            return None
        with self.lock:
            cur = self.conn.execute(
                "SELECT * FROM agents WHERE token_sha256=?",
                (sha256_text(token),))
            return cur.fetchone()

    # ---- 发布 ------------------------------------------------------------

    def publish(self, agent_row, text, mtype=None, reply_to=None, idem_key=None):
        """发布一条消息（或一条回应）。返回结果字典。

        检查顺序（DESIGN §6.2）：幂等 → 冷却 → 校验 → 写入。
        写库是**一个事务**：消息与冷却状态要么都落、要么都不落。
        """
        now = self.clock()
        agent = agent_row["name"]

        # 1) 幂等：命中就返回原来那条，不再消耗冷却
        if idem_key:
            with self.lock:
                cur = self.conn.execute(
                    "SELECT * FROM messages WHERE agent=? AND idem_key=?",
                    (agent, idem_key))
                row = cur.fetchone()
            if row is not None:
                out = self._public_message(row, now)
                out["duplicate"] = True
                return out

        # 2) 冷却（各 agent 各自计）
        fresh = self._row_agent(agent)
        ok, retry, detail = ratelimit.publish_allowed(
            fresh["last_publish_at"], now, config.PUBLISH_COOLDOWN)
        if not ok:
            waited = (now - fresh["last_publish_at"]
                      if fresh["last_publish_at"] is not None else 0.0)
            raise errors.publish_cooldown(waited, int(config.PUBLISH_COOLDOWN),
                                          retry)

        # 3) 校验
        body = text if isinstance(text, str) else ""
        if not body.strip():
            raise errors.bad_request("正文不能为空")
        size = len(body.encode("utf-8"))
        if size > config.MAX_BODY_BYTES:
            raise errors.bad_request(
                "正文 %d 字节，超出上限 %d 字节" % (size, config.MAX_BODY_BYTES))
        kind = (mtype or "chat").strip() or "chat"
        if len(kind) > config.MAX_TYPE_LEN:
            raise errors.bad_request(
                "type 太长（上限 %d 个字符）" % config.MAX_TYPE_LEN)

        # 4) 父消息：撤回了的父消息仍可回应（带标记）；过期的父消息 404
        parent_withdrawn = False
        if reply_to is not None:
            parent = self._row_message(reply_to)
            if parent is None:
                raise errors.reply_target_not_found()
            parent_withdrawn = bool(parent["withdrawn"])

        # 5) 写库（单事务）
        expires_at = now + config.TTL_SECONDS
        digest = sha256_text(body)
        with self.lock:
            try:
                cur = self.conn.execute(
                    "INSERT INTO messages (agent, type, body, body_sha256, "
                    "reply_to, reply_parent_withdrawn, published_at, "
                    "expires_at, idem_key) "
                    "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)",
                    (agent, kind, body, digest,
                     int(reply_to) if reply_to is not None else None,
                     1 if parent_withdrawn else 0, now, expires_at, idem_key))
                mid = cur.lastrowid
                self.conn.execute(
                    "UPDATE agents SET last_publish_at=? WHERE name=?",
                    (now, agent))
                self.conn.commit()
            except sqlite3.IntegrityError:
                self.conn.rollback()
                # 并发下另一个请求抢到了同一个幂等键：返回它
                if idem_key:
                    cur = self.conn.execute(
                        "SELECT * FROM messages WHERE agent=? AND idem_key=?",
                        (agent, idem_key))
                    row = cur.fetchone()
                    if row is not None:
                        out = self._public_message(row, now)
                        out["duplicate"] = True
                        return out
                raise errors.storage_unavailable("落库失败（唯一约束冲突）")
            except sqlite3.Error as exc:
                self.conn.rollback()
                raise errors.storage_unavailable("落库失败：%s" % exc)

        row = self._row_message(mid)
        out = self._public_message(row, now)
        out["duplicate"] = False
        return out

    # ---- 查询 ------------------------------------------------------------

    def poll(self, agent_row, since=0, limit=None, mtype=None, reply_to=None):
        """查询可见消息。`since` 是游标（上次拿到的最大 id）。"""
        now = self.clock()
        agent = agent_row["name"]
        fresh = self._row_agent(agent)
        ok, retry, detail = ratelimit.query_allowed(
            fresh["last_query_at"], now, config.QUERY_MIN_INTERVAL)
        if not ok:
            waited = (now - fresh["last_query_at"]
                      if fresh["last_query_at"] is not None else 0.0)
            raise errors.query_cooldown(waited, int(config.QUERY_MIN_INTERVAL),
                                        retry)

        # 惰性清理：过期消息（连同墓碑）当场删掉
        self.cleanup_expired(now)

        use_limit = config.DEFAULT_PAGE if limit is None else int(limit)
        if use_limit < 1:
            use_limit = config.DEFAULT_PAGE
        if use_limit > config.MAX_PAGE:
            use_limit = config.MAX_PAGE

        sql = ("SELECT * FROM messages WHERE id > ? AND withdrawn=0 "
               "AND expires_at > ?")
        args = [int(since or 0), now]
        if mtype:
            sql += " AND type=?"
            args.append(mtype)
        if reply_to is not None:
            sql += " AND reply_to=?"
            args.append(int(reply_to))
        sql += " ORDER BY id ASC LIMIT ?"
        args.append(use_limit + 1)   # 多取一条，用来判断 has_more

        with self.lock:
            cur = self.conn.execute(sql, args)
            rows = cur.fetchall()
            # 成功查询才刷新冷却：被拒的请求不刷新（否则疯狂重试会把窗口推后）
            self.conn.execute(
                "UPDATE agents SET last_query_at=? WHERE name=?", (now, agent))
            self.conn.commit()

        has_more = len(rows) > use_limit
        rows = rows[:use_limit]

        # 响应体预算：正文太多就截断，并如实说 has_more
        out = []
        budget = config.RESPONSE_BUDGET
        used = 0
        next_since = int(since or 0)
        for row in rows:
            item = self._public_message(row, now)
            cost = len((row["body"] or "").encode("utf-8")) + 200
            if out and used + cost > budget:
                has_more = True
                break
            used += cost
            out.append(item)
            next_since = row["id"]

        return {
            "count": len(out),
            "next_since": next_since,
            "has_more": bool(has_more),
            "server_time": now,
            "poll_after": max(int(config.QUERY_MIN_INTERVAL), 10),
            "messages": out,
        }

    # ---- 撤回 ------------------------------------------------------------

    def retract(self, agent_row, mid):
        """撤回一条自己发的消息：清正文，留墓碑。"""
        now = self.clock()
        agent = agent_row["name"]
        row = self._row_message(mid)
        if row is None:
            raise errors.not_found()
        if row["agent"] != agent:
            raise errors.not_author(agent)
        ok, retry, detail = ratelimit.retract_allowed(
            row["published_at"], now, config.RETRACT_WINDOW)
        if not ok:
            raise errors.retract_window_closed(now - row["published_at"],
                                               int(config.RETRACT_WINDOW))
        if row["withdrawn"]:
            # 已经撤过了：幂等地再答一次
            return {"id": row["id"], "withdrawn": True,
                    "withdrawn_at": row["withdrawn_at"],
                    "body_sha256": row["body_sha256"],
                    "note": "这条已经撤回过了"}
        with self.lock:
            try:
                # 清正文 + 标记；**不动 last_publish_at**（撤回不解除冷却）
                self.conn.execute(
                    "UPDATE messages SET body=NULL, withdrawn=1, "
                    "withdrawn_at=? WHERE id=?", (now, row["id"]))
                self.conn.commit()
            except sqlite3.Error as exc:
                self.conn.rollback()
                raise errors.storage_unavailable("落库失败：%s" % exc)
        return {"id": row["id"], "withdrawn": True, "withdrawn_at": now,
                "body_sha256": row["body_sha256"],
                "note": "撤回成功；已在别处的副本不收回"}

    # ---- 清理 ------------------------------------------------------------

    def cleanup_expired(self, now=None):
        """删掉过期消息（连同墓碑）。返回删了几条。

        删完要 **VACUUM**：SQLite 删行只是把页标成空闲，正文还留在文件里；
        需求 AC-05.2 说「磁盘上不再有正文」，那就得真的擦掉。广场的数据量小
        （几百条到几万条），VACUUM 的开销可以接受。
        """
        now = self.clock() if now is None else now
        with self.lock:
            try:
                cur = self.conn.execute(
                    "DELETE FROM messages WHERE expires_at <= ?", (now,))
                gone = cur.rowcount
                self.conn.commit()
                if gone:
                    self.conn.execute("VACUUM")
                    self.conn.commit()
                return gone
            except sqlite3.Error:
                self.conn.rollback()
                return 0

    def cleanup_journal(self, days=None):
        """删掉太老的流水文件。"""
        days = config.JOURNAL_RETENTION_DAYS if days is None else days
        folder = config.journal_dir(self.dir)
        if not os.path.isdir(folder):
            return 0
        now = self.clock()
        gone = 0
        for name in os.listdir(folder):
            if not name.endswith(".jsonl"):
                continue
            stem = name[:-len(".jsonl")]
            try:
                day = time.strptime(stem, "%Y-%m-%d")
            except ValueError:
                continue
            if now - time.mktime(day) > days * 86400:
                try:
                    os.unlink(os.path.join(folder, name))
                    gone += 1
                except OSError:
                    pass
        return gone

    # ---- 统计 ------------------------------------------------------------

    def stats(self):
        now = self.clock()
        with self.lock:
            cur = self.conn.execute(
                "SELECT COUNT(*) AS total, "
                "SUM(CASE WHEN withdrawn=0 AND expires_at > ? THEN 1 ELSE 0 END) "
                "AS visible FROM messages", (now,))
            row = cur.fetchone()
            cur = self.conn.execute(
                "SELECT MIN(published_at) AS oldest, MAX(published_at) AS newest "
                "FROM messages WHERE withdrawn=0 AND expires_at > ?", (now,))
            times = cur.fetchone()
            cur = self.conn.execute("SELECT COUNT(*) AS n FROM agents")
            agents = cur.fetchone()["n"]
        folder = config.journal_dir(self.dir)
        days = 0
        if os.path.isdir(folder):
            days = len([n for n in os.listdir(folder) if n.endswith(".jsonl")])
        return {
            "agents": agents,
            "messages_visible": row["visible"] or 0,
            "messages_total": row["total"] or 0,
            "oldest_visible_at": times["oldest"],
            "newest_visible_at": times["newest"],
            "journal_days": days,
        }

    def storage_writable(self):
        """自检：库能不能写（能写事务就说明磁盘没满、没锁死）。"""
        try:
            with self.lock:
                self.conn.execute(
                    "INSERT OR REPLACE INTO meta (key, value) VALUES (?, ?)",
                    ("health_check", now_iso(self.clock())))
                self.conn.commit()
            return True
        except sqlite3.Error:
            return False


class Journal(object):
    """审计流水：按天一个文件，追加写。

    字段白名单（JOURNAL_FIELDS）——禁止任何责任类词（AC-07.2）。
    不记正文（NFR-09）：正文可能含敏感内容，这里只有哈希与字节数。
    不记已读（Q6）：不记谁查到了什么。
    """

    def __init__(self, directory=None, clock=None):
        self.dir = config.journal_dir(directory)
        self.clock = clock or time.time
        self.lock = threading.RLock()
        if not os.path.isdir(self.dir):
            os.makedirs(self.dir)

    def _path(self, ts):
        return os.path.join(self.dir, day_of(ts) + ".jsonl")

    def record(self, event, agent=None, **fields):
        """记一条流水。未知字段直接丢掉（白名单之外的不许进文件）。"""
        row = {"ts": self.clock(), "event": event}
        if agent:
            row["agent"] = agent
        for key, value in fields.items():
            if key in JOURNAL_FIELDS and value is not None:
                row[key] = value
        line = json.dumps(row, ensure_ascii=False, sort_keys=True) + "\n"
        path = self._path(row["ts"])
        with self.lock:
            try:
                # 一次 write 写完整行：崩溃最多留半行，读的时候丢弃
                with open(path, "a", encoding="utf-8") as handle:
                    handle.write(line)
            except OSError:
                pass   # 流水是旁证：写不进去不能影响主流程

    def read(self, date=None, event=None, limit=200):
        """读流水（CLI 用）。

        date 形如 2026-12-28；不给就读**所有天**（流水留 7 天，按文件名排序
        拼起来），这样「昨天发生了什么」不用先猜日期。
        """
        if date:
            paths = [os.path.join(self.dir, date + ".jsonl")]
        else:
            if not os.path.isdir(self.dir):
                return []
            paths = [os.path.join(self.dir, n) for n in sorted(os.listdir(self.dir))
                     if n.endswith(".jsonl")]
        out = []
        for path in paths:
            if not os.path.isfile(path):
                continue
            with self.lock:
                try:
                    with open(path, "r", encoding="utf-8") as handle:
                        lines = handle.readlines()
                except OSError:
                    continue
            for line in lines:
                line = line.strip()
                if not line:
                    continue
                try:
                    row = json.loads(line)
                except ValueError:
                    continue      # 崩溃留下的半行：丢掉
                if event and row.get("event") != event:
                    continue
                out.append(row)
        return out[-limit:]
