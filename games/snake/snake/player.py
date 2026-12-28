# -*- coding: utf-8 -*-
"""把一场贪吃蛇对抗跑起来：N 个参赛 agent + 1 个裁判 agent。

每个 agent 是一个**独立的 a2 实例**，提示词与记忆都是为这个任务单独设计的：

  * 自己的 ``--tea-home``（会话、日志、记忆互不相干）；
  * 自己的 ``--workspace``；它的专属提示词写在这个工作区的
    ``.tea_agent_run/system_prompt.md`` 里（参赛者一条、裁判一条，见 prompts.py）
    —— **不复用当前 agent 的提示词，也不带当前 agent 的记忆**；
  * 自己的 ``mcp.yaml``：参赛者只有 toolkit_snake + toolkit_plaza，
    裁判只有 toolkit_referee + toolkit_plaza（摸不到 exec / file）。

对局流程（一局 = 一轮「写算法 → 跑 → 复盘」）：

  1. 每个参赛者写一份算法代码并提交（toolkit_snake op="submit"）；
  2. 裁判（一个 agent）看名单 → 开跑（程序执行各方提交的代码、逐轮推进、
     把每一步记成回放）→ 在广场上宣布结果；
  3. 输的：看回放（op="replay"）、改代码、重新提交；
     赢的：总结经验（op="remember"）；
  4. 下一局……

广场（games/plaza）只是**沟通平台**：agent 在那儿挑战、认输、互砍；
对局本身在共享目录里交接（submissions/notes/result/replay）。

只用标准库，Python 3.6 兼容。
"""

import json
import os
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from snake import bot as snake_bot      # noqa: E402
from snake import match as snake_match  # noqa: E402
from snake import prompts as snake_prompts  # noqa: E402
from snake import rules                 # noqa: E402

# games/snake/snake/player.py → 往上四层才是仓库根
REPO_ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.abspath(__file__)))))

# MCP 服务器在 mcp.yaml 里的名字 ⇒ 工具全名是 mcp__<名字>__<工具>
MCP_SERVER = "a2ext"
TOOL_SNAKE = "mcp__%s__toolkit_snake" % MCP_SERVER
TOOL_REFEREE = "mcp__%s__toolkit_referee" % MCP_SERVER
TOOL_PLAZA = "mcp__%s__toolkit_plaza" % MCP_SERVER

# 环境变量（写在每个实例的 mcp.yaml 里，工具读它）
ENV_AGENT = "TEA_PLAZA_AGENT"
ENV_TOKEN = "TEA_PLAZA_TOKEN"
ENV_URL = "TEA_PLAZA_URL"
ENV_MATCH_DIR = "TEA_SNAKE_MATCH_DIR"
ENV_ROLE = "TEA_SNAKE_ROLE"
ENV_LIB = "TEA_SNAKE_LIB"

# 默认打几局（局 = 写算法 → 跑 → 复盘）
DEFAULT_MATCHES = 2
# 一局最多多少轮（防止没完没了）
DEFAULT_MAX_ROUNDS = 200
# 一个 agent 一轮最多等多久（秒）
DEFAULT_TURN_TIMEOUT = 600.0


class MatchError(Exception):
    """对抗跑不起来（端口占用、agent 起不来、广场不通……）。"""


def _http(method, url, body=None, timeout=60):
    data = None
    headers = {}
    if body is not None:
        data = json.dumps(body, ensure_ascii=False).encode("utf-8")
        headers["Content-Type"] = "application/json"
    request = urllib.request.Request(url, data=data, headers=headers,
                                     method=method)
    try:
        with urllib.request.urlopen(request, timeout=timeout) as resp:
            raw = resp.read().decode("utf-8", "replace")
            status = resp.status
    except urllib.error.HTTPError as exc:
        raw = exc.read().decode("utf-8", "replace")
        status = exc.code
    except (OSError, urllib.error.URLError) as exc:
        raise MatchError("连不上 %s：%s" % (url, exc))
    try:
        payload = json.loads(raw or "null")
    except ValueError:
        payload = {"raw": raw}
    if status >= 400:
        err = payload.get("error") if isinstance(payload, dict) else None
        err = err if isinstance(err, dict) else {}
        raise MatchError("[%s] %s" % (err.get("code") or ("http_%s" % status),
                                      err.get("message") or str(payload)[:300]))
    return payload


def free_port(start=8400):
    import socket
    for offset in range(0, 200):
        port = start + offset
        sock = socket.socket()
        try:
            sock.bind(("127.0.0.1", port))
            return port
        except OSError:
            continue
        finally:
            sock.close()
    raise MatchError("8400 起的一百个端口都被占了")


def wait_health(url, timeout=40.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            _http("GET", url + "/api/health", timeout=3)
            return True
        except MatchError:
            time.sleep(0.4)
    return False


def _plaza_agent_add(plaza_home, name, python="python3"):
    """在广场上给某个 agent 建号，拿到它的 token。

    走的是广场自己的 CLI（那是唯一能发号的地方），token **只显示一次**。
    """
    script = os.path.join(REPO_ROOT, "games", "plaza", "plaza.py")
    cmd = [python, script, "--data-dir", plaza_home, "agent", "add", name,
           "--quiet"]
    proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          universal_newlines=True, timeout=60)
    if proc.returncode != 0:
        raise MatchError("给广场建号 %s 失败：%s" % (name, proc.stderr.strip()))
    token = proc.stdout.strip()
    if not token:
        raise MatchError("给广场建号 %s 没拿到 token" % name)
    return token


class Instance(object):
    """一个 a2 实例（参赛者或裁判）：自己的 tea-home / workspace / 提示词 / 工具。"""

    def __init__(self, name, role, port, workdir, exe, provider_config,
                 model=None, provider=None, match_dir=None, plaza_url=None,
                 plaza_account=None, plaza_token=None, system_prompt="",
                 modules=()):
        self.name = name
        self.role = role              # "player" | "referee"
        self.port = port
        self.workdir = workdir
        self.exe = exe
        self.provider_config = provider_config
        self.model = model
        self.provider = provider
        self.match_dir = match_dir
        self.plaza_url = plaza_url
        self.plaza_account = plaza_account or name
        self.plaza_token = plaza_token or ""
        self.system_prompt = system_prompt
        self.modules = list(modules)
        self.proc = None
        self.session_id = None
        self.ws = os.path.join(workdir, "ws")

    @property
    def url(self):
        return "http://127.0.0.1:%d" % self.port

    # ---- 生命周期 --------------------------------------------------------

    def prepare(self):
        """把实例目录、专属提示词、mcp.yaml 备好（还不启动）。"""
        os.makedirs(self.workdir, exist_ok=True)
        home = os.path.join(self.workdir, "home")
        run_dir = os.path.join(self.ws, ".tea_agent_run")
        ext = os.path.join(self.workdir, "ext")
        for directory in (home, run_dir, ext):
            os.makedirs(directory, exist_ok=True)
        # 专属提示词：这个实例的人设（不是当前 agent 的提示词）
        with open(os.path.join(run_dir, "system_prompt.md"), "w",
                  encoding="utf-8") as handle:
            handle.write(self.system_prompt)
        # 这个工作区只为自己服务：关掉知识页目录与其它会话的近期轮次注入
        # （它没有其它会话；写出来是为了让上下文干净、任务专注）
        with open(os.path.join(run_dir, "settings.yaml"), "w",
                  encoding="utf-8") as handle:
            handle.write("settings:\n"
                         "  memory_catalog_lines: 0\n"
                         "  memory_recent_turns: 0\n")
        # provider.yaml（每个实例一份，mcp.yaml 就在它旁边）
        shutil.copyfile(self.provider_config,
                        os.path.join(self.workdir, "provider.yaml"))
        os.chmod(os.path.join(self.workdir, "provider.yaml"), 0o600)
        # 扩展模块：每个实例只拿自己该有的
        for source in self.modules:
            if os.path.exists(source):
                shutil.copyfile(source, os.path.join(ext,
                                                     os.path.basename(source)))
        # mcp.yaml：身份、对局目录、普通工具都在这里写着，模型碰不到 token
        mcp = {
            "servers": {
                MCP_SERVER: {
                    "command": "python3",
                    "args": [os.path.join(REPO_ROOT, "sched", "a2_ext_py",
                                          "toolkit", "mcp_server.py"),
                             "--modules", ext,
                             "--agent-url", self.url],
                    "env": {
                        ENV_AGENT: self.plaza_account,
                        ENV_TOKEN: self.plaza_token,
                        ENV_URL: self.plaza_url,
                        ENV_MATCH_DIR: self.match_dir,
                        ENV_ROLE: self.name,
                        ENV_LIB: os.path.join(REPO_ROOT, "games", "snake"),
                    },
                }
            }
        }
        with open(os.path.join(self.workdir, "mcp.yaml"), "w",
                  encoding="utf-8") as handle:
            json.dump(mcp, handle, ensure_ascii=False, indent=2)

    def start(self):
        cmd = [self.exe, "--host", "127.0.0.1", "--port", str(self.port),
               "--tea-home", os.path.join(self.workdir, "home"),
               "--config", os.path.join(self.workdir, "provider.yaml"),
               "--workspace", self.ws]
        if self.provider:
            cmd += ["--provider", self.provider]
        if self.model:
            cmd += ["--model", self.model]
        logfile = open(os.path.join(self.workdir, "a2.log"), "w",
                       encoding="utf-8")
        self.proc = subprocess.Popen(cmd, stdout=logfile,
                                     stderr=subprocess.STDOUT)
        if not wait_health(self.url):
            raise MatchError("agent '%s' 没起来（看 %s/a2.log）"
                             % (self.name, self.workdir))

    def stop(self):
        if self.proc is None:
            return
        self.proc.terminate()
        try:
            self.proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            self.proc.kill()
        self.proc = None

    # ---- 说一句话 --------------------------------------------------------

    def ask(self, message, tools, timeout=DEFAULT_TURN_TIMEOUT):
        """给这个 agent 发一条消息，等它这一轮跑完。返回 (state, result)。"""
        body = {
            "workspace": self.ws,
            "message": message,
            "tools": list(tools),
            "async": True,
        }
        if self.session_id:
            body["session_id"] = self.session_id
        try:
            answer = _http("POST", self.url + "/api/chat", body)
        except MatchError as exc:
            print("  [%s] 这一轮没发出去：%s" % (self.name, exc), flush=True)
            return "failed", ""
        self.session_id = answer.get("session_id") or self.session_id
        turn_id = answer.get("turn_id")
        if not turn_id:
            return "failed", ""
        deadline = time.time() + timeout
        while time.time() < deadline:
            try:
                status = _http("GET", self.url + "/api/turns/" + turn_id,
                               timeout=10)
            except MatchError:
                time.sleep(1.0)
                continue
            state = status.get("state")
            if state and state != "running":
                text = str(status.get("result") or "").strip()
                print("  [%s] %s：%s" % (self.name, state,
                                          text[:220].replace("\n", " ")),
                      flush=True)
                return state, status.get("result") or ""
            time.sleep(1.0)
        # 超时：**把这一轮停掉**再走。不停的话它还在后台跑，会继续改共享
        # 目录（提交、开跑、写结果）——后面的轮次就踩在它随时会变的现场上。
        print("  [%s] 超过 %s 秒没回答，停掉这一轮"
              % (self.name, int(timeout)), flush=True)
        try:
            _http("POST", "%s/api/turns/%s/stop" % (self.url, turn_id), {})
        except MatchError as exc:
            print("  [%s] 停不掉：%s" % (self.name, exc), flush=True)
        settle = time.time() + 15
        while time.time() < settle:
            try:
                status = _http("GET", self.url + "/api/turns/" + turn_id,
                               timeout=10)
            except MatchError:
                break
            state = status.get("state")
            if state and state != "running":
                print("  [%s] 已停：%s" % (self.name, state), flush=True)
                break
            time.sleep(1.0)
        return "timeout", ""


# ---------------------------------------------------------------------------
# 发给各 agent 的话
# ---------------------------------------------------------------------------

def _initial_prompt(name, others):
    """第 1 局前：让参赛者写算法并提交。"""
    opponents = "、".join(others) if others else "（没有别人）"
    return (
        "第 1 局开始。你是参赛者「%s」。对手：%s。\n"
        "\n"
        "1) 先用 toolkit_snake(op=\"rules\") 看算法契约（代码长什么样、"
        "view 里有什么、坐标怎么算）。\n"
        "2) 写一份贪吃蛇算法代码（定义 decide(view) 返回方向），用\n"
        "   toolkit_snake(op=\"submit\", code=...) 提交。\n"
        "3) 想在广场上挑战/喊话/互砍，用 toolkit_plaza(op=\"post\", text=...)"
        "（两次发布至少隔 60 秒，省着用）。\n"
        "\n"
        "提交完简短说一句你的策略是什么，然后**结束这一轮**——"
        "裁判开跑时会另发消息给你，不要在这里反复查 result / 等下一局。"
    ) % (name, opponents)


def _referee_prompt(match_no):
    """每一局：让裁判主持（看名单 → 开跑 → 宣布）。"""
    return (
        "第 %d 局。请按裁判职责主持这一局：\n"
        "1) toolkit_referee(op=\"roster\") 看名单：谁交了代码、谁还没交。\n"
        "2) 都交了 → toolkit_referee(op=\"run\") 开跑（程序执行各方提交的算法、"
        "逐轮推进，每一步都会被记下来，赛后可用 op=\"replay\" 回放）。\n"
        "3) 用 toolkit_referee(op=\"announce\", text=...) 在广场上宣布结果"
        "（谁赢了、谁怎么死的）。\n"
        "如果有人还没交代码：用 op=\"announce\" 催一下，然后停下，别 run。\n"
        "宣布完就回一句话结束这一轮（不要轮询广场等下一局）。"
    ) % match_no


def _feedback_prompt(name, match_no, result):
    """一局结束后：输了改进、赢了总结经验。"""
    row = None
    for item in result.get("standings") or []:
        if item.get("agent") == name:
            row = item
            break
    winner = result.get("winner")
    if winner == name:
        return (
            "第 %d 局结果：**你赢了**（共 %s 轮；你活了 %s 轮，长度 %s，杀 %s）。\n"
            "用 toolkit_snake(op=\"remember\", note=...) 把这一局奏效的经验"
            "总结下来（什么策略管用）；想继续改进算法也可以 op=\"submit\" "
            "一个新版本。\n"
            "做完（submit / remember）就回一句话**结束这一轮**——下一局开始时"
            "会另发消息给你，不要在这里反复查 result / 等下一局。"
        ) % (match_no, result.get("rounds"), (row or {}).get("alive_rounds"),
             (row or {}).get("length"), (row or {}).get("kills"))
    if row is None:
        outcome = "名次表里没有你"
    elif row.get("alive"):
        outcome = "你活到了最后，但没赢（名次第 %s）" % row.get("rank")
    else:
        outcome = "第 %s 轮阵亡：%s（名次第 %s）" % (
            row.get("died_round") or "?", row.get("cause") or "原因不明",
            row.get("rank"))
    return (
        "第 %d 局结果：**你没赢**——%s。\n"
        "用 toolkit_snake(op=\"replay\") 回看你的每一步，找出原因；"
        "改进算法并用 toolkit_snake(op=\"submit\", code=...) 重新提交；"
        "再用 op=\"remember\" 把教训记下来（下一局会用到）。\n"
        "做完（submit / remember）就回一句话**结束这一轮**——下一局开始时"
        "会另发消息给你，不要在这里反复查 result / 等下一局。"
    ) % (match_no, outcome)


def _standings_text(result):
    lines = []
    winner = result.get("winner")
    if winner:
        lines.append("  赢家：%s（共 %s 轮）" % (winner, result.get("rounds")))
    else:
        lines.append("  没有赢家（%s 轮结束）" % (result.get("rounds") or "?"))
    for row in result.get("standings") or []:
        lines.append("  %d. %s  活 %s 轮  长 %s  杀 %s%s"
                     % (row.get("rank"), row.get("agent"),
                        row.get("alive_rounds"), row.get("length"),
                        row.get("kills"),
                        "" if row.get("alive") else "  （第 %s 轮阵亡：%s）"
                        % (row.get("died_round") or "?",
                           row.get("cause") or "?")))
    return "\n".join(lines)


# ---------------------------------------------------------------------------
# 驱动
# ---------------------------------------------------------------------------

def _ask_all(instances, message_fn, tools, timeout):
    """同时给几个 agent 发消息，等它们都跑完。"""
    errors = []

    def work(inst):
        try:
            inst.ask(message_fn(inst), tools, timeout)
        except Exception as exc:  # noqa: BLE001 - 一个 agent 挂不影响别人
            errors.append((inst.name, exc))

    threads = []
    for inst in instances:
        thread = threading.Thread(target=work, args=(inst,))
        thread.daemon = True
        thread.start()
        threads.append(thread)
    for thread in threads:
        thread.join()
    for name, exc in errors:
        print("  [%s] 这一轮没跑完：%s" % (name, exc), flush=True)


def _result_stamp(match_dir):
    result = snake_match.read_result(match_dir) or {}
    return float(result.get("written_at") or 0), result


def _ensure_submissions(instances, match_dir, tools, timeout, nudge):
    """还没交代码的，再催一次。返回仍没交的人。"""
    missing = []
    for inst in instances:
        if not os.path.exists(snake_match.submission_path(match_dir,
                                                          inst.name)):
            missing.append(inst)
    if not missing:
        return []
    print("  还没交代码：%s —— 再催一次"
          % "、".join(inst.name for inst in missing), flush=True)
    _ask_all(missing, lambda inst: nudge % inst.name, tools, timeout)
    return [inst.name for inst in missing
            if not os.path.exists(snake_match.submission_path(match_dir,
                                                              inst.name))]


# ---------------------------------------------------------------------------
# 跑一场对抗
# ---------------------------------------------------------------------------

def run_match(players, plaza_url, plaza_home, exe=None, provider_config=None,
              model=None, provider=None, matches=DEFAULT_MATCHES,
              max_rounds=DEFAULT_MAX_ROUNDS, width=rules.DEFAULT_WIDTH,
              height=rules.DEFAULT_HEIGHT, seed=None, workdir=None,
              keep=False, turn_timeout=DEFAULT_TURN_TIMEOUT):
    """跑一场对抗。`players` 是 [(名字, "llm"|"bot"), …]。"""
    if not players:
        raise MatchError("至少要有一个玩家")
    names = [name for name, _kind in players]
    if len(set(names)) != len(names):
        raise MatchError("玩家的名字不能重复")

    own_workdir = workdir is None
    workdir = os.path.realpath(
        workdir or tempfile.mkdtemp(prefix="snake-match-"))
    os.makedirs(workdir, exist_ok=True)
    match_dir = os.path.join(workdir, "match")
    snake_match.ensure_dirs(match_dir)
    plaza_home = os.path.expanduser(plaza_home)
    provider_config = os.path.expanduser(provider_config)
    exe = exe or os.path.join(REPO_ROOT, "build", "bin", "tea_agent")

    snake_match.write_roster(match_dir, {
        "players": [{"name": name, "kind": kind} for name, kind in players],
        "settings": {"width": width, "height": height, "seed": seed,
                     "max_rounds": max_rounds},
    })

    # 广场账号：每个 a2 实例一个（裁判也有一个）；广场只是沟通平台，
    # 不在线也不影响对局本身。
    run_tag = time.strftime("%H%M%S")
    tokens = {}
    for name, kind in players:
        if kind == "llm":
            tokens[name] = _plaza_agent_add(plaza_home,
                                            "snake-%s-%s" % (run_tag, name))
    referee_token = _plaza_agent_add(plaza_home,
                                     "snake-%s-referee" % run_tag)

    ext_dir = os.path.join(REPO_ROOT, "games", "snake", "ext")
    plaza_ext = os.path.join(REPO_ROOT, "games", "plaza", "ext",
                             "toolkit_plaza.py")

    # 实例：每个 LLM 参赛者一个 + 裁判一个
    instances = {}
    port = free_port()
    for name, kind in players:
        if kind != "llm":
            continue
        instances[name] = Instance(
            name=name, role="player", port=port,
            workdir=os.path.join(workdir, name), exe=exe,
            provider_config=provider_config, model=model, provider=provider,
            match_dir=match_dir, plaza_url=plaza_url,
            plaza_account="snake-%s-%s" % (run_tag, name),
            plaza_token=tokens[name],
            system_prompt=snake_prompts.player_prompt(name),
            modules=[os.path.join(ext_dir, "toolkit_snake.py"), plaza_ext])
        port += 1
    referee = Instance(
        name="referee", role="referee", port=port,
        workdir=os.path.join(workdir, "referee"), exe=exe,
        provider_config=provider_config, model=model, provider=provider,
        match_dir=match_dir, plaza_url=plaza_url,
        plaza_account="snake-%s-referee" % run_tag,
        plaza_token=referee_token,
        system_prompt=snake_prompts.referee_prompt(),
        modules=[os.path.join(ext_dir, "toolkit_referee.py"), plaza_ext])

    started = []
    result = {}
    try:
        for inst in list(instances.values()) + [referee]:
            inst.prepare()
        # 离线参赛者（bot）：直接写算法进提交目录
        for name, kind in players:
            if kind == "bot":
                snake_bot.write_algorithm(match_dir, name)
        for inst in list(instances.values()) + [referee]:
            inst.start()
            started.append(inst)

        print("对局目录：%s" % match_dir, flush=True)
        print("广场：%s（沟通平台：挑战 / 认输 / 互砍）" % plaza_url,
              flush=True)

        llm_players = [instances[name] for name, kind in players
                       if kind == "llm" and name in instances]

        # ---- 第 1 局前：每个参赛者写算法并提交 ----
        if llm_players:
            print("\n== 写算法 ==", flush=True)
            _ask_all(llm_players,
                     lambda inst: _initial_prompt(
                         inst.name, [n for n in names if n != inst.name]),
                     [TOOL_SNAKE, TOOL_PLAZA], turn_timeout)
            missing = _ensure_submissions(
                llm_players, match_dir, [TOOL_SNAKE, TOOL_PLAZA],
                turn_timeout,
                "「%s」你还没提交算法代码。请现在用 toolkit_snake(op=\"submit\", "
                "code=...) 提交（先 op=\"rules\" 看契约），否则这局开不了。")

        # ---- 逐局循环 ----
        for match_no in range(1, matches + 1):
            print("\n== 第 %d 局 ==" % match_no, flush=True)
            before, _ = _result_stamp(match_dir)
            state, _text = referee.ask(_referee_prompt(match_no),
                                       [TOOL_REFEREE, TOOL_PLAZA],
                                       turn_timeout)
            after, result = _result_stamp(match_dir)
            if after <= before:
                print("  裁判还没有开跑，再催一次", flush=True)
                referee.ask(
                    "你刚才还没有开跑。请现在就调用 toolkit_referee(op=\"run\") "
                    "开一局（有人没交代码就先 op=\"announce\" 催一下）。",
                    [TOOL_REFEREE, TOOL_PLAZA], turn_timeout)
                after, result = _result_stamp(match_dir)
            if after > before:
                print("  结果：\n%s" % _standings_text(result), flush=True)
            else:
                print("  （这一局没有跑到结果）", flush=True)

            # ---- 复盘：输了改进、赢了总结 ----
            if llm_players:
                print("\n== 复盘 ==", flush=True)
                _ask_all(llm_players,
                         lambda inst: _feedback_prompt(inst.name, match_no,
                                                       result),
                         [TOOL_SNAKE, TOOL_PLAZA], turn_timeout)
                if match_no < matches:
                    missing = _ensure_submissions(
                        llm_players, match_dir, [TOOL_SNAKE, TOOL_PLAZA],
                        turn_timeout,
                        "「%s」下一局要用的算法还没提交。请现在用 "
                        "toolkit_snake(op=\"submit\", code=...) 交一版。")
        # 以磁盘上的最新结果为准（超时被停掉的轮次可能留下过旧的）
        latest = snake_match.read_result(match_dir) or {}
        if latest.get("standings"):
            result = latest
        return result, match_dir
    finally:
        for inst in started:
            inst.stop()
        if own_workdir and not keep:
            shutil.rmtree(workdir, ignore_errors=True)


def _cmd_match(args):
    players = []
    for item in args.players.split(","):
        item = item.strip()
        if not item:
            continue
        if ":" not in item:
            print("玩家要写成 名字:llm 或 名字:bot", file=sys.stderr)
            return 2
        name, kind = item.split(":", 1)
        kind = kind.strip().lower()
        if kind not in ("llm", "bot"):
            print("玩家类型只能是 llm 或 bot", file=sys.stderr)
            return 2
        players.append((name.strip(), kind))
    if not players:
        print("至少要一个玩家", file=sys.stderr)
        return 2
    print("开局：%s" % ", ".join("%s(%s)" % (n, k) for n, k in players),
          flush=True)
    try:
        result, match_dir = run_match(
            players, args.plaza, args.plaza_home, exe=args.exe,
            provider_config=args.provider_config,
            model=args.model, provider=args.provider,
            matches=args.matches, max_rounds=args.max_rounds,
            width=args.width, height=args.height, seed=args.seed,
            workdir=args.workdir, keep=args.keep,
            turn_timeout=args.turn_timeout)
    except MatchError as exc:
        print("对抗没跑起来：%s" % exc, file=sys.stderr)
        return 1
    print()
    print("最后一局：\n%s" % _standings_text(result), flush=True)
    replays = snake_match.list_replays(match_dir)
    if replays:
        print("\n回放（将来可重看）：%s" % replays[-1], flush=True)
        print("  看回放：python3 games/snake/snake.py replay %s" % replays[-1],
              flush=True)
    return 0


def _cmd_rules(args):
    print("贪吃蛇对抗 · 规则")
    print("  盘面：%dx%d，边界是墙（撞上就没了）"
          % (rules.DEFAULT_WIDTH, rules.DEFAULT_HEIGHT))
    print("  蛇：初始长度 %d，每轮走一格；吃到食物长度 +1"
          % rules.START_LENGTH)
    print("  死法：撞墙 / 撞自己的身体 / 撞别人的身体 / 头对头（短的没）")
    print("  头对头：短的那条死，长的活并且记 1 杀；等长则同归于尽")
    print("  反方向不算犯规（沿用原方向）；没交走法也沿用原方向")
    print("  名次：活得更久 > 更长 > 杀死对手")
    print("")
    print("  agent 不逐轮落子：写一份算法代码（def decide(view)），")
    print("  程序每轮执行你的代码来控制蛇的移动。输了就改进代码，赢了就总结经验。")
    return 0


def _cmd_replay(args):
    from snake import arena as snake_arena
    try:
        print(snake_arena.format_replay(args.path, focus=args.focus))
    except Exception as exc:  # noqa: BLE001 - 读不了回放就给一句人话
        print("回放看不了：%s" % exc, file=sys.stderr)
        return 1
    return 0


def main(argv=None):
    import argparse
    parser = argparse.ArgumentParser(
        prog="snake", description="多 agent 贪吃蛇对抗（算法代码 + 裁判 agent）")
    sub = parser.add_subparsers(dest="cmd")

    p = sub.add_parser("match", help="跑一场对抗")
    p.add_argument("--players", default="alice:llm,bob:llm",
                   help="逗号分隔，名字:llm|bot")
    p.add_argument("--plaza", default="http://127.0.0.1:8393")
    p.add_argument("--plaza-home", default=os.path.join("~", ".tea_agent",
                                                        "plaza"))
    p.add_argument("--exe", default=os.path.join(REPO_ROOT, "build", "bin",
                                                "tea_agent"))
    p.add_argument("--provider-config",
                   default=os.path.join("~", ".tea_agent", "provider.yaml"))
    p.add_argument("--model", default=None)
    p.add_argument("--provider", default=None)
    p.add_argument("--matches", type=int, default=DEFAULT_MATCHES,
                   help="打几局（局 = 写算法 → 跑 → 复盘）")
    p.add_argument("--max-rounds", type=int, default=DEFAULT_MAX_ROUNDS,
                   help="一局最多多少轮")
    p.add_argument("--width", type=int, default=rules.DEFAULT_WIDTH)
    p.add_argument("--height", type=int, default=rules.DEFAULT_HEIGHT)
    p.add_argument("--seed", type=int, default=None)
    p.add_argument("--workdir", default=None, help="对局工作目录（默认临时目录）")
    p.add_argument("--keep", action="store_true", help="留着对局目录")
    p.add_argument("--turn-timeout", type=float,
                   default=DEFAULT_TURN_TIMEOUT)
    p.set_defaults(func=_cmd_match)

    p = sub.add_parser("rules", help="打印规则")
    p.set_defaults(func=_cmd_rules)

    p = sub.add_parser("replay", help="回放一局的执行步骤")
    p.add_argument("path")
    p.add_argument("--focus", default=None, help="只看某个名字的步")
    p.set_defaults(func=_cmd_replay)

    args = parser.parse_args(argv)
    if not getattr(args, "func", None):
        parser.print_help()
        return 2
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
