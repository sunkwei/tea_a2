#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""编排引擎：项目跑起来以后，那个一直在转的循环。

一个项目的生命周期（状态机的状态在 store.py 里）：

    draft ──对话──▶ dialogue ──负责人给出说明书──▶ await_spec
          ──人确认──▶ confirmed ──给预算/死线──▶ running
          ──跑完──▶ reviewing ──人确认结果──▶ done

跑起来之后（running），每一轮是这样：

    负责人拆任务 → 成员各自干活 → 负责人评结果 → （不合格就改单，再跑一轮）

三条硬约束，引擎随时盯着：

  * **死线**：到了就不再派新活；已经派出去的活按剩下的时间收尾。
  * **预算**：tokens 上限，超了就停。**需求对话那一步的消耗不算在里面**
    （用户要的是「干活的钱」和「聊需求的钱」分开算）。
  * **轮次**：改单不能无限改下去。

谁干活：**成员**是在一个真实的 agent 轮次里干活的（有工具、能写文件、
能被预算和沙箱管着）；**负责人**的拆解/评估/汇总是纯模型调用（一次
llm_chat），不需要工具——这跟仓库里既有的规划内核（planning.py）一样。

标准库 only。
"""

import os
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

import planning  # noqa: E402
from a2_ext_py import ApiError  # noqa: E402

from . import prompts  # noqa: E402
from . import store as st  # noqa: E402

# 一轮里最多几个子任务（跟规划内核的上限一样）。
MAX_TASKS = planning.MAX_STEPS

# 一轮里最多几个只读子任务同时跑。读写子任务一次只能跑一个
#（它改的文件别人可能正在读）。
MAX_PARALLEL_RO = 4

# 负责人最多改几轮。改单不是没有尽头的事。
MAX_ROUNDS = 6

# 死线最多往后看多久（毫秒）。一个子任务不该跑一整天。
MAX_TASK_WALL_MS = 4 * 60 * 60 * 1000

# 一个轮次最长等多久（秒）。超时按失败算——不能永远等一个死掉的 agent。
TURN_TIMEOUT_S = 3600

# 负责人那几次**裸模型调用**（拆任务、评结果、汇总）最多等多久（秒）。
#
# 编排层的 agent 客户端默认超时 60 秒，但负责人「拆任务」那一次实测要
# 105 秒（MiniMax-M4 + 大说明书 + 思考）：60 秒一到就 socket 超时，
# 整个项目被判 failed（2027-01-01 的 pr_2c2c1bd46952 就是这么死的，
# 成员一个都没派出去）。所以这三处显式给一个宽裕的等待。
LEAD_CALL_TIMEOUT_S = 900

# 需求对话**不设预算封顶**（用户 2026-12-31 明确）。
#
# 这一步的产出是「确定的需求说明书」，不是干活。「与负责人对话」以前按
# 4 轮 / 60k token / 10 分钟封顶，结果负责人把 4 轮全花在翻工作区上、
# 一个字没回就被掐断（stop_reason=budget），对话永远走不到说明书，而且
# 界面上没有任何流水说它失败了。所以这里不传 limits：走 agent 自己的
# 机器级上限（settings 的 max_iterations，本机 300）；等待仍受
# TURN_TIMEOUT_S 管（防一个死掉的 agent）。


def log(message):
    print("[orch] %s" % message, flush=True)


def extract_json(text):
    """从模型的话里把 JSON 挖出来。

    跟规划内核用的是同一个函数（planning.extract_json）——模型爱说话，
    「第一个对象就是答案」这条规矩不该有两份实现。
    """
    return planning.extract_json(text)


def parse_time(text):
    """ISO 时间 → epoch 秒。认不出来就返回 0（= 没有时间）。"""
    text = str(text or "").strip()
    if not text:
        return 0.0
    for fmt in ("%Y-%m-%dT%H:%M:%SZ", "%Y-%m-%dT%H:%M:%S", "%Y-%m-%d %H:%M:%S",
                "%Y-%m-%dT%H:%M", "%Y-%m-%d %H:%M"):
        try:
            return time.mktime(time.strptime(text, fmt)) - time.timezone
        except ValueError:
            continue
    return 0.0


def now_iso():
    return st.now_iso()


class OrchestratorError(Exception):
    """编排层出错了，消息是给人看的。"""


class Engine(object):
    """跑项目的那台机器。

    一个实例管所有项目：每个项目在跑的时候有自己的线程，引擎自己只做
    「派活」这一件事。
    """

    def __init__(self, store, agent, args=None):
        self.store = store
        self.agent = agent
        self.args = args
        self.lock = threading.RLock()
        # project id → 线程。用来停它，也用来知道谁在跑。
        self.threads = {}
        self.stop_flags = {}
        # workspace id → 已经装好的只读角色（装一次就够）。
        self._readonly_roles = set()

    # ---- 项目 ------------------------------------------------------------
    def project(self, project_id):
        project = self.store.load_project(project_id)
        if project is None:
            raise OrchestratorError("没有这个项目：%s" % project_id)
        return project

    def group_of(self, project):
        group = self.store.load_group(project.get("group_id"))
        if group is None:
            raise OrchestratorError("这个项目的工作组不见了：%s" % project.get("group_id"))
        return group

    def save(self, project):
        return self.store.save_project(project)

    def event(self, project, kind, **payload):
        """记一件事（给 UI 看的流水）。

        流水必须落盘，不能只留在内存里：界面是每隔两秒读一次记录的，
        事件没存下来，界面上就什么都看不到。所以这里重新读一遍最新的
        记录再写回去——免得把别处刚改的字段覆盖掉。
        """
        event = self.store.append_event(project["id"], kind, payload)
        fresh = self.store.load_project(project["id"])
        if fresh is None:
            return event
        events = list(fresh.get("events") or [])
        events.append(event)
        # 只留最近的一百条：记录文件里是全的，这里是给界面看的。
        fresh["events"] = events[-100:]
        self.store.save_project(fresh)
        project["events"] = fresh["events"]
        return event

    # ---- 第一步：跟负责人聊需求 ------------------------------------------
    def talk(self, project_id, user_text):
        """委托人跟负责人说一句话，负责人回一句。

        负责人是在**项目自己的工作区**里回话的，而且是一个真的轮次
        （不是一个裸的模型调用）：所以这段对话在工作区里就是一个会话——
        在 tea_a2 那边看得见、翻得到，对话的记忆也是 agent 管的，不是我们
        自己背着一份。

        负责人一旦把需求说明书写出来（带标记的），项目就等确认了。
        这一步花的 token 记在 spec_usage 里——**不算**进干活的钱。
        """
        project = self.project(project_id)
        if project.get("status") not in (st.DRAFT, st.DIALOGUE, st.AWAIT_SPEC):
            raise OrchestratorError("这个项目已经在跑了，需求不能改了")
        group = self.group_of(project)
        conversation = list(project.get("conversation") or [])
        conversation.append({"role": "user", "text": user_text, "at": now_iso()})
        project["conversation"] = conversation

        try:
            lead = self._lead_turn(project, group, user_text)
        except Exception as exc:  # noqa: BLE001 - 连不上/400 也要留一条流水
            project["conversation"] = conversation
            self.save(project)
            self.event(project, "lead_failed", state="error", stop_reason="",
                       error=str(exc)[:500])
            raise
        text = str(lead.get("text") or "")
        tokens = int(lead.get("tokens") or 0)
        session_id = str(lead.get("session_id") or "")
        ok = bool(lead.get("ok"))
        entry = {"role": "lead", "text": text, "at": now_iso()}
        if not ok:
            entry["failed"] = True
        conversation.append(entry)
        project["conversation"] = conversation
        project["lead_session_id"] = session_id
        project["spec_usage"] = int(project.get("spec_usage") or 0) + tokens

        spec = self._extract_spec(text)
        if spec:
            project["spec"] = spec
            project["status"] = st.AWAIT_SPEC
            self.event(project, "spec_ready", spec=spec)
        elif project.get("status") == st.DRAFT:
            project["status"] = st.DIALOGUE
        if not ok:
            # 负责人这一轮没跑成（被停/出错/超时）：必须留一条流水，界面看得见——
            # 不能只把一句半截话记成负责人的回复就完了。
            self.event(project, "lead_failed",
                       state=str(lead.get("state") or ""),
                       stop_reason=str(lead.get("stop_reason") or ""),
                       error=str(lead.get("error") or "")[:500])
        self.save(project)
        return {"reply": text, "spec": project.get("spec") or "",
                "status": project["status"], "ok": ok,
                "error": str(lead.get("error") or "")}

    def _lead_turn(self, project, group, user_text):
        """负责人在工作区里回一句话。

        走的是 agent 的**轮次**，不是裸模型调用：于是这段对话在工作区里
        留一个会话（tea_a2 里看得见），而且是纯聊天——`tools: []` 一个工具
        都不给：跟委托人商量需求的时候，负责人不该顺手改工作区里的文件。

        老的 agent 没有轮次句柄时退回裸模型调用（那时候这段对话就只在
        我们自己的记录里）。
        """
        lead = group.get("lead") or {}
        provider = lead.get("provider") or ""
        model = lead.get("model") or ""
        if not provider:
            raise OrchestratorError("这个工作组没有负责人")
        workspace_id = self._workspace_of(group, project)
        if not workspace_id:
            raise OrchestratorError("这个项目还没有工作区，负责人没法跟你说话")
        system = prompts.SPEC_SYSTEM % {"group": group.get("name") or ""}
        session_id = str(project.get("lead_session_id") or "")
        title = "%s · 需求对话" % (project.get("title") or "")
        # 负责人跑在工作区的**只读角色**下：能看（工作区里有什么、以前的
        # 结论是什么），不能写（澄清需求的时候不该动东西）。
        #
        # 这里不能图省事给「零工具」：模型会想去看看工作区，手上没有工具
        # 可调，就把 tool_call 的原始标记吐在正文里（MiniMax 尤其如此）——
        # 于是负责人「说的话」是一堆乱码，需求说明书自然认不出来。
        role = ""
        tools = None
        if self._ensure_readonly_role(workspace_id):
            role = planning.read_only_role_name()
        else:
            # 装不上角色就一个工具都不给：绝不能让负责人拿着全套工具
            # （包括跑命令的）去跟委托人聊天。
            tools = []
        # 需求对话不受预算限制：不传 limits（见文件头 SPEC 那段说明）。
        try:
            handle = self.agent.submit(workspace_id, user_text, provider=provider,
                                       model=model, system_prompt=system,
                                       tools=tools, role=role or None,
                                       session_id=session_id or None,
                                       title=title)
        except ApiError as exc:
            if exc.status not in (400, 404, 409, 501):
                raise
            log("负责人这次没能用轮次（%s），退回裸模型调用：%s"
                % (exc.status, str(exc)[:200]))
            return self._lead_turn_plain(project, group, user_text, system)
        turn_id = str(handle.get("turn_id") or "")
        if not turn_id:
            log("负责人这次没拿到轮次句柄，退回裸模型调用")
            return self._lead_turn_plain(project, group, user_text, system)
        result, tokens = self._await_turn(turn_id)
        ok = bool(result.get("ok"))
        reason = str(result.get("error") or "")
        stop_reason = str(result.get("stop_reason") or "")
        new_session = str(result.get("session_id") or session_id)
        text = str(result.get("result") or "").strip()
        if not ok:
            why = reason or stop_reason or "不知道哪儿错了"
            log("负责人这个轮次没跑成（state=%s stop_reason=%s）：%s"
                % (result.get("state") or "", stop_reason or "-", why))
            # 半截话不冒充负责人的正常回复：说清楚这一轮没成。
            if not text:
                text = "（负责人这一轮没跑成：%s）" % why
            else:
                text = ("%s\n\n（以上是这一轮被中断前说的话；这一轮没跑成：%s）"
                        % (text, why))
        return {"text": text, "tokens": tokens, "session_id": new_session,
                "ok": ok, "state": str(result.get("state") or ""),
                "stop_reason": stop_reason, "error": reason}

    def _lead_turn_plain(self, project, group, user_text, system):
        """老的 agent 没有轮次句柄时的退路：裸模型调用。

        对话记录里已经有前面说过的话，全部带上，负责人就还记得。
        """
        messages = []
        for one in (project.get("conversation") or [])[:-1]:
            role = "assistant" if one.get("role") == "lead" else "user"
            messages.append({"role": role, "content": one.get("text") or ""})
        messages.append({"role": "user", "content": user_text})
        answer = self._lead_chat(group, system, messages)
        text = str(answer.get("content") or "").strip()
        tokens = int((answer.get("usage") or {}).get("total_tokens") or 0)
        return {"text": text, "tokens": tokens,
                "session_id": str(project.get("lead_session_id") or ""),
                "ok": True, "state": "done", "stop_reason": "", "error": ""}

    @staticmethod
    def _extract_spec(text):
        """从负责人的话里取出需求说明书。"""
        if not text:
            return ""
        begin = text.find(prompts.SPEC_BEGIN)
        if begin < 0:
            return ""
        rest = text[begin + len(prompts.SPEC_BEGIN):]
        end = rest.find(prompts.SPEC_END)
        if end < 0:
            return ""
        return rest[:end].strip()

    def confirm_spec(self, project_id, spec_text=None):
        """委托人确认需求说明书。

        双方确认：负责人给出来了（负责人那头确认了），人点确认（人那头
        确认了）。人也可以改一改再确认——改过之后那就是人定的那一份。
        """
        project = self.project(project_id)
        if project.get("status") not in (st.DIALOGUE, st.AWAIT_SPEC):
            raise OrchestratorError("现在不是能确认需求的时候")
        spec = (spec_text or project.get("spec") or "").strip()
        if not spec:
            raise OrchestratorError("还没有需求说明书可以确认")
        project["spec"] = spec
        project["spec_confirmed"] = True
        project["status"] = st.CONFIRMED
        self.event(project, "spec_confirmed")
        self.save(project)
        return project

    def set_budget(self, project_id, max_tokens, deadline):
        """给活儿定预算和死线。"""
        project = self.project(project_id)
        if project.get("status") != st.CONFIRMED:
            raise OrchestratorError("需求还没确认，先确认需求再定预算")
        try:
            max_tokens = int(max_tokens or 0)
        except (TypeError, ValueError):
            raise OrchestratorError("tokens 上限得是一个整数")
        if max_tokens < 0:
            raise OrchestratorError("tokens 上限不能是负数")
        when = parse_time(deadline)
        if deadline and not when:
            raise OrchestratorError("死线要写成 2026-12-25T18:00:00Z 这样的时间")
        project["budget"] = {"max_tokens": max_tokens, "deadline": deadline or ""}
        project["deadline_at"] = when
        self.save(project)
        return project

    # ---- 第二步：开跑 ----------------------------------------------------
    def start(self, project_id):
        """启动工作组。"""
        project = self.project(project_id)
        if project.get("status") == st.RUNNING:
            return project
        if project.get("status") not in (st.CONFIRMED, st.FAILED, st.STOPPED):
            raise OrchestratorError("这个项目还不能启动（现在的状态是 %s）"
                                    % project.get("status"))
        if not project.get("spec_confirmed"):
            raise OrchestratorError("需求还没双方确认")
        group = self.group_of(project)
        if not self._workspace_of(group, project):
            raise OrchestratorError("这个工作组还没有工作区，成员没法干活")
        project["status"] = st.RUNNING
        project["started_at"] = now_iso()
        project["run_usage"] = 0
        project["round"] = 0
        project["subtasks"] = []
        project["results"] = []
        project["stop_reason"] = ""
        project["error"] = ""
        self.save(project)
        self.event(project, "started", group=group.get("name"))
        with self.lock:
            self.stop_flags[project_id] = False
            thread = threading.Thread(target=self._run, args=(project_id,),
                                      name="orch-%s" % project_id)
            self.threads[project_id] = thread
        thread.start()
        return project

    def stop(self, project_id):
        """叫停一个正在跑的项目。"""
        with self.lock:
            self.stop_flags[project_id] = True
        project = self.store.load_project(project_id)
        if project:
            self.event(project, "stop_requested")
        return True

    def stopped(self, project_id):
        with self.lock:
            return bool(self.stop_flags.get(project_id))

    def _workspace_of(self, group, project=None):
        """这个项目干活的工作区。

        顺序是**项目自己指定的 > 组里写的 > 编排层自建的**：

        - 项目可以指定一个工作区（新建的或者复用已有的）。任务落在哪，
          需求对话和成员执行就都在哪——这才是「一个任务一个地方」。
        - 组里可以写一个工作区（名字或 id），当默认。
        - 都没写就用编排层自己的一个——按组分开，组与组不打架。
        """
        project = project or {}
        wanted = str(project.get("workspace_id") or "").strip()
        if wanted:
            for ws in self.agent.workspaces():
                if ws.get("id") == wanted or ws.get("name") == wanted:
                    return ws.get("id")
            return ""
        wanted = str(group.get("workspace") or "").strip()
        if wanted:
            for ws in self.agent.workspaces():
                if ws.get("id") == wanted or ws.get("name") == wanted:
                    return ws.get("id")
            return ""
        group_id = group.get("id") or "default"
        path = os.path.join(os.path.expanduser("~"), ".tea_agent", "orch-workspace", group_id)
        try:
            os.makedirs(path, exist_ok=True)
        except OSError as exc:
            log("建不了工作区 %s：%s" % (path, exc))
            return ""
        try:
            for ws in self.agent.workspaces():
                if os.path.abspath(ws.get("path") or "") == os.path.abspath(path):
                    return ws.get("id")
            created = self.agent.register_workspace(path, "orch-" + group_id)
            return created.get("id")
        except (ApiError, OSError) as exc:
            log("工作区 %s 注册不上：%s" % (path, exc))
            return ""

    # ---- 只读角色 --------------------------------------------------------
    def _ensure_readonly_role(self, workspace_id):
        """把只读角色装进工作区（每个工作区装一次）。

        「只读」不是一句话，是一个承诺：文件工具会拒绝写，跑命令的工具
        不在清单里。这个角色跟队列用的是同一份（planning.read_only_role_yaml），
        所以两边的「只读」是一件事。

        装不上就不装——但那种情况下只读子任务也不能跑：没有这个角色，
        「只查不改」就只是一句承诺，不是事实。
        """
        if workspace_id in self._readonly_roles:
            return True
        name = planning.read_only_role_name()
        try:
            listing = self.agent.roles(workspace_id) or {}
            for role in listing.get("roles") or []:
                if role.get("id") != name:
                    continue
                ok, why = planning.role_is_read_only(role)
                if ok:
                    self._readonly_roles.add(workspace_id)
                    return True
                return False
        except ApiError:
            pass
        try:
            self.agent.put_role(workspace_id, name, planning.read_only_role_yaml())
        except (ApiError, OSError) as exc:
            log("只读角色装不上（%s）：%s" % (workspace_id, exc))
            return False
        self._readonly_roles.add(workspace_id)
        return True

    # ---- 跑 --------------------------------------------------------------
    def _run(self, project_id):
        """项目的主循环。异常一律变成失败状态，不会把线程悄悄弄死。"""
        try:
            self._run_loop(project_id)
        except Exception as exc:  # noqa: BLE001 - 引擎不许因为一个项目崩掉
            log("项目 %s 出错：%s" % (project_id, exc))
            project = self.store.load_project(project_id)
            if project:
                project["status"] = st.FAILED
                project["error"] = str(exc)
                project["stop_reason"] = st.REASON_ERROR
                self.save(project)
                self.event(project, "failed", error=str(exc))
        finally:
            with self.lock:
                self.threads.pop(project_id, None)

    def _run_loop(self, project_id):
        project = self.project(project_id)
        group = self.group_of(project)
        deadline_at = float(project.get("deadline_at") or 0.0)
        max_tokens = int((project.get("budget") or {}).get("max_tokens") or 0)
        used = 0
        results = []
        pending = []          # 上一轮点名要改的活儿；空了就重新拆
        round_no = 0

        while True:
            if self.stopped(project_id):
                return self._finish(project_id, st.STOPPED, st.REASON_STOPPED,
                                    "人叫停了", results)
            if deadline_at and time.time() >= deadline_at:
                return self._finish(project_id, st.FAILED, st.REASON_DEADLINE,
                                    "死线到了，剩下的没做完", results)
            if max_tokens and used >= max_tokens:
                return self._finish(project_id, st.FAILED, st.REASON_BUDGET,
                                    "token 预算用完了（%d/%d）" % (used, max_tokens),
                                    results)
            round_no += 1
            if round_no > MAX_ROUNDS:
                return self._finish(project_id, st.FAILED, st.REASON_MAX_ROUNDS,
                                    "改单改到上限了（%d 轮）" % MAX_ROUNDS, results)

            project = self.project(project_id)
            project["round"] = round_no
            self.save(project)
            self.event(project, "round_start", round=round_no)

            # 1) 负责人拆任务（上一轮点名要改的活儿就不重拆了）
            try:
                if pending:
                    tasks = pending
                    pending = []
                    self.event(project, "revise_dispatch", round=round_no,
                               count=len(tasks))
                else:
                    tasks, spent = self._plan(project, group, results, used,
                                              max_tokens, deadline_at)
                    used += spent
            except OrchestratorError as exc:
                return self._finish(project_id, st.FAILED, st.REASON_ERROR,
                                    str(exc), results)
            if not tasks:
                return self._finish(project_id, st.FAILED, st.REASON_ERROR,
                                    "负责人没给出可执行的子任务", results)
            self.event(project, "planned", round=round_no,
                       tasks=[{"key": t.get("key"), "title": t.get("title"),
                               "member_id": t.get("member_id")} for t in tasks])

            # 2) 成员干活
            outcomes, spent = self._dispatch(project, group, tasks, deadline_at,
                                             self._tokens_left(used, max_tokens))
            used += spent
            project = self.project(project_id)
            project["run_usage"] = used
            results.extend(outcomes)
            project["results"] = results
            self.save(project)
            for one in outcomes:
                self.event(project, "task_done", key=one.get("key"),
                           member_id=one.get("member_id"), ok=one.get("ok"),
                           tokens=one.get("tokens"))

            # 3) 负责人评结果
            try:
                verdict, spent = self._evaluate(project, group, outcomes, used,
                                                max_tokens, deadline_at)
            except OrchestratorError as exc:
                return self._finish(project_id, st.FAILED, st.REASON_ERROR,
                                    str(exc), results)
            used += spent
            project = self.project(project_id)
            project["run_usage"] = used
            self.save(project)

            if self.stopped(project_id):
                return self._finish(project_id, st.STOPPED, st.REASON_STOPPED,
                                    "人叫停了", results)
            if deadline_at and time.time() >= deadline_at:
                return self._finish(project_id, st.FAILED, st.REASON_DEADLINE,
                                    "死线到了，剩下的没做完", results)
            if max_tokens and used >= max_tokens:
                return self._finish(project_id, st.FAILED, st.REASON_BUDGET,
                                    "token 预算用完了（%d/%d）" % (used, max_tokens),
                                    results)

            # 4) 收工还是再改一轮
            if verdict.get("done"):
                return self._deliver(project_id, group, results, used,
                                     max_tokens, deadline_at)

            revise = self._revise_tasks(project, group, tasks, verdict)
            if not revise:
                # 负责人既没说收工，也没点名要改——不能空转。
                # 按现在的结果收尾（宁可交一份不完美的，也不要卡死）。
                return self._deliver(project_id, group, results, used,
                                     max_tokens, deadline_at, forced=True)
            pending = revise
            self.event(project, "revise",
                       notes=[{"key": t.get("key"), "title": t.get("title"),
                               "member_id": t.get("member_id"),
                               "feedback": t.get("feedback")} for t in revise])

    def _deliver(self, project_id, group, results, used, max_tokens,
                 deadline_at, forced=False):
        """负责人出最终结果，项目等人工确认。"""
        project = self.project(project_id)
        try:
            final, spent = self._aggregate(project, group, results, used,
                                            max_tokens, deadline_at)
        except OrchestratorError as exc:
            return self._finish(project_id, st.FAILED, st.REASON_ERROR,
                                str(exc), results)
        used += spent
        project = self.project(project_id)
        project["run_usage"] = used
        project["final"] = final
        project["status"] = st.REVIEWING
        project["finished_at"] = now_iso()
        project["results"] = results
        self.save(project)
        self.event(project, "finished", tokens=used, forced=forced)
        return project

    def _finish(self, project_id, status, reason, note, results):
        """项目结束（不是成功的那种结束）。"""
        project = self.project(project_id)
        project["status"] = status
        project["stop_reason"] = reason
        project["error"] = note
        project["finished_at"] = now_iso()
        project["results"] = results
        self.save(project)
        self.event(project, "stopped" if status == st.STOPPED else "failed",
                   reason=reason, note=note)
        return project

    # ---- 负责人：拆任务 --------------------------------------------------
    def _plan(self, project, group, results, used, max_tokens, deadline_at):
        """一次模型调用：需求 + 成员名单 → 一组子任务。

        返回 (子任务列表, 这一步花的 token)。
        """
        members = self._members(group)
        if not members:
            raise OrchestratorError("这个工作组没有成员，没人能干活")
        lines = []
        for one in members:
            lines.append("  - %s（%s，模型 %s）" % (
                one.get("id"), one.get("name") or one.get("id"),
                one.get("model") or "?"))
        history = ""
        if results:
            history = "\n【已经做过的】\n" + "\n".join(
                "- %s：%s" % (one.get("title") or one.get("key"),
                              str(one.get("result") or "")[:400])
                for one in results[-8:])
        prompt = (
            "【需求说明书】\n%s\n\n"
            "【成员名单】\n%s\n\n"
            "【已经花掉的 token】%d（还剩 %s）\n"
            "【离死线还有】%s\n%s\n\n"
            "拆成子任务并分派。只输出 JSON。"
            % (project.get("spec") or "", "\n".join(lines), used,
               self._left_text(used, max_tokens), self._time_left(deadline_at),
               history))

        answer = self._lead_chat(group, prompts.PLAN_SYSTEM % {
            "group": group.get("name") or "", "max_steps": MAX_TASKS},
            [{"role": "user", "content": prompt}])
        tokens = self._spend(answer)
        data = extract_json(answer.get("content") or "")
        if not isinstance(data, dict):
            raise OrchestratorError("负责人没有给出可解析的任务清单")
        raw = data.get("tasks") or data.get("steps") or []
        if not isinstance(raw, list) or not raw:
            raise OrchestratorError("负责人没有给出子任务")

        by_id = dict((one.get("id"), one) for one in members)
        tasks = []
        seen = set()
        for index, one in enumerate(raw[:MAX_TASKS], 1):
            if not isinstance(one, dict):
                continue
            prompt_text = str(one.get("prompt") or "").strip()
            if not prompt_text:
                continue
            key = str(one.get("key") or ("t%d" % index)).strip()
            if key in seen:
                key = "%s-%d" % (key, index)
            seen.add(key)
            member_id = str(one.get("member_id") or one.get("assignee") or "").strip()
            if member_id not in by_id:
                # 指派给了一个不存在的人：挑第一个成员顶上，别把活儿丢掉。
                member_id = members[0].get("id")
            tasks.append({
                "key": key,
                "title": str(one.get("title") or key)[:120],
                "prompt": prompt_text,
                "member_id": member_id,
                "member_name": by_id[member_id].get("name") or member_id,
                "mode": str(one.get("mode") or "rw").strip().lower(),
                "write_paths": one.get("write_paths") or [],
                "feedback": "",
                "round": int(project.get("round") or 1),
            })
        if not tasks:
            raise OrchestratorError("负责人给的子任务都是空的")
        # 只读/读写的规矩跟规划内核一样（check_modes）：只读的不许带
        # 写路径，两个读写不许写同一个地方。
        try:
            planning.check_modes(tasks)
        except planning.PlanError as exc:
            raise OrchestratorError("负责人给的任务有问题：%s" % exc)
        return tasks, tokens

    def _revise_tasks(self, project, group, tasks, verdict):
        """负责人点名要返工的子任务，变成下一轮的任务。"""
        members = dict((one.get("id"), one) for one in self._members(group))
        notes = {}
        for one in verdict.get("verdicts") or []:
            if not isinstance(one, dict):
                continue
            if str(one.get("verdict") or "").lower() != "revise":
                continue
            notes[str(one.get("key") or "")] = one
        out = []
        for task in tasks:
            note = notes.get(task.get("key"))
            if not note:
                continue
            assignee = str(note.get("assignee") or "").strip()
            if assignee not in members:
                assignee = task.get("member_id")
            feedback = str(note.get("feedback") or "").strip()
            new_task = dict(task)
            new_task["member_id"] = assignee
            new_task["member_name"] = members[assignee].get("name") or assignee
            new_task["feedback"] = feedback
            new_task["prompt"] = ("【上一轮的问题】%s\n\n【原任务】\n%s"
                                  % (feedback, task.get("prompt") or ""))
            new_task["key"] = "%s-r%d" % (task.get("key"),
                                         int(project.get("round") or 1) + 1)
            out.append(new_task)
        return out

    # ---- 成员：干活 ------------------------------------------------------
    def _dispatch(self, project, group, tasks, deadline_at, tokens_left):
        """派活并等结果。

        只读的子任务可以并行（它们不改东西）；读写的子任务一次只跑一个
        （它改的文件别人可能正在读）——这条规矩跟队列里的一样。

        预算怎么分：这一轮还剩的钱，平分给这一轮要跑的子任务。这样一轮
        跑下来花掉的钱不会超过剩下的额度——一个子任务不能把整份预算
        吃光，让后面的子任务一个 token 都拿不到。
        """
        outcomes = []
        spent = 0
        rw = [t for t in tasks if t.get("mode") != "ro"]
        ro = [t for t in tasks if t.get("mode") == "ro"]

        for index, task in enumerate(rw):
            if self.stopped(project["id"]):
                break
            share = self._share(tokens_left, len(rw) - index)
            outcome, cost = self._run_one(project, group, task, deadline_at, share)
            spent += cost
            outcomes.append(outcome)

        if ro and not self.stopped(project["id"]):
            # 只读的并行跑：每一批最多 MAX_PARALLEL_RO 个。
            batches = [ro[i:i + MAX_PARALLEL_RO]
                       for i in range(0, len(ro), MAX_PARALLEL_RO)]
            for batch in batches:
                if self.stopped(project["id"]):
                    break
                results = [None] * len(batch)
                costs = [0] * len(batch)
                share = self._share(tokens_left, len(batch))

                def worker(index, one):
                    results[index], costs[index] = self._run_one(
                        project, group, one, deadline_at, share)

                threads = []
                for index, one in enumerate(batch):
                    thread = threading.Thread(target=worker, args=(index, one))
                    thread.start()
                    threads.append(thread)
                for thread in threads:
                    thread.join()
                for index in range(len(batch)):
                    if results[index]:
                        outcomes.append(results[index])
                    spent += costs[index]
        return outcomes, spent

    @staticmethod
    def _share(tokens_left, count):
        """这一轮每个子任务分到多少 token。

        None = 不限（传 0 给 agent，0 就是不限）。有上限就平分——但每个
        至少给 1 个 token，不然一个子任务都跑不了。
        """
        if tokens_left is None:
            return 0
        count = max(1, int(count))
        return max(1, int(tokens_left) // count)

    def _run_one(self, project, group, task, deadline_at, allowance):
        """一个成员干一个子任务（一个真实的 agent 轮次）。"""
        member = None
        for one in self._members(group):
            if one.get("id") == task.get("member_id"):
                member = one
                break
        if member is None:
            return ({"key": task.get("key"), "title": task.get("title"),
                     "member_id": task.get("member_id"), "ok": False, "result": "",
                     "tokens": 0, "error": "找不到这个成员"}, 0)

        workspace_id = self._workspace_of(group, project)
        if not workspace_id:
            return ({"key": task.get("key"), "title": task.get("title"),
                     "member_id": member.get("id"), "ok": False, "result": "",
                     "tokens": 0, "error": "没有工作区"}, 0)

        # 只读子任务跑在只读角色下：这个角色让文件工具拒绝写，也不给
        # 跑命令的工具——「只查不改」是被工具层保证的，不是一句承诺。
        role = ""
        if task.get("mode") == "ro":
            if not self._ensure_readonly_role(workspace_id):
                return ({"key": task.get("key"), "title": task.get("title"),
                         "member_id": member.get("id"), "ok": False, "result": "",
                         "tokens": 0, "error": "只读角色不可用，这一活儿没跑"}, 0)
            role = planning.read_only_role_name()

        wall = self._task_wall(deadline_at)
        message = prompts.member_task_prompt(
            group.get("name") or "", member.get("name") or member.get("id"),
            project.get("title") or "", project.get("spec") or "", task,
            self._deadline_text(deadline_at), allowance)

        limits = {}
        if allowance:
            limits["max_total_tokens"] = allowance
        if wall:
            limits["max_wall_ms"] = wall

        self.event(self.project(project["id"]), "task_start", key=task.get("key"),
                   member_id=member.get("id"), title=task.get("title"))
        try:
            result, tokens = self._run_turn(workspace_id, message, member, limits,
                                            role)
        except ApiError as exc:
            return ({"key": task.get("key"), "title": task.get("title"),
                     "member_id": member.get("id"), "ok": False, "result": "",
                     "tokens": 0, "error": str(exc)}, 0)
        return ({"key": task.get("key"), "title": task.get("title"),
                 "member_id": member.get("id"), "member_name": member.get("name"),
                 "ok": bool(result.get("ok")), "result": result.get("result") or "",
                 "tokens": tokens, "error": result.get("error") or ""}, tokens)

    def _run_turn(self, workspace_id, message, member, limits, role):
        """跑一个 agent 轮次，等它结束，把结果和用量拿回来。

        优先用轮次句柄（submit）：句柄拿着，连接断了也知道活儿有没有
        跑完。老的 agent 没有句柄，就退回流式那种。
        """
        provider = member.get("provider") or ""
        model = member.get("model") or ""
        try:
            handle = self.agent.submit(workspace_id, message, provider=provider,
                                       model=model, limits=limits, role=role or None)
        except ApiError as exc:
            if exc.status not in (400, 404, 409, 501):
                raise
            # 这个 agent 不给句柄：退回流式。
            return self._run_turn_stream(workspace_id, message, member, limits, role)

        turn_id = str(handle.get("turn_id") or "")
        if not turn_id:
            return self._run_turn_stream(workspace_id, message, member, limits, role)
        session_id = str(handle.get("session_id") or "")
        result, tokens = self._await_turn(turn_id, session_id)
        return result, tokens

    def _await_turn(self, turn_id, session_id=""):
        """等一个轮次跑完，把结果和用量拿回来。

        句柄拿着，连接断了也知道活儿有没有跑完。负责人对话和成员执行
        走的是同一套等待逻辑——一处修，两处都对。
        """
        deadline = time.time() + TURN_TIMEOUT_S
        while time.time() < deadline:
            try:
                status = self.agent.turn_status(turn_id)
            except ApiError as exc:
                if exc.status == 404:
                    return ({"ok": False, "result": "", "error": "轮次不见了",
                             "session_id": session_id, "state": "missing",
                             "stop_reason": ""}, 0)
                time.sleep(1.0)
                continue
            state = str(status.get("state") or "")
            if state != "running":
                usage = status.get("usage") or {}
                return ({"ok": state == "done",
                         "result": str(status.get("result") or ""),
                         "error": str(status.get("error") or ""),
                         "session_id": str(status.get("session_id") or session_id),
                         "state": state,
                         "stop_reason": str(status.get("stop_reason") or "")},
                        int(usage.get("total_tokens") or 0))
            time.sleep(1.0)
        try:
            self.agent.stop_turn(turn_id)
        except ApiError:
            pass
        return ({"ok": False, "result": "", "error": "轮次跑超时了",
                 "session_id": session_id, "state": "timeout",
                 "stop_reason": ""}, 0)

    def _run_turn_stream(self, workspace_id, message, member, limits, role):
        """没有轮次句柄时的老路：一条流跑到头。"""
        provider = member.get("provider") or ""
        model = member.get("model") or ""
        answer = ""
        error = ""
        ok = False
        tokens = 0
        for event in self.agent.chat(workspace_id, message, provider=provider,
                                     model=model, limits=limits, role=role or None):
            kind = str(event.get("type") or "")
            if kind == "done":
                answer = str(event.get("content") or "")
                usage = event.get("usage") or {}
                tokens = int(usage.get("total_tokens") or 0)
                ok = True
            elif kind in ("error", "stopped", "budget"):
                error = str(event.get("message") or event.get("error") or kind)
        return ({"ok": ok, "result": answer, "error": error}, tokens)

    # ---- 负责人：评结果、汇总 --------------------------------------------
    def _evaluate(self, project, group, outcomes, used, max_tokens, deadline_at):
        """一次模型调用：成员的结果 → 收不收、要不要返工。

        返回 (评估, 这一步花的 token)。
        """
        if not outcomes:
            return ({"verdicts": [], "done": True, "note": "没有结果"}, 0)
        blocks = []
        for one in outcomes:
            blocks.append("【%s】%s（成员 %s）\n%s"
                          % (one.get("key"), one.get("title") or "",
                             one.get("member_name") or one.get("member_id"),
                             planning.result_text(one.get("result"))))
        prompt = (
            "【需求说明书】\n%s\n\n"
            "【这一轮各子任务的结果】\n%s\n\n"
            "【已经花掉的 token】%d（还剩 %s）\n"
            "【离死线还有】%s\n\n"
            "逐条评估。只输出 JSON。"
            % (project.get("spec") or "", "\n\n".join(blocks), used,
               self._left_text(used, max_tokens), self._time_left(deadline_at)))
        answer = self._lead_chat(group, prompts.EVALUATE_SYSTEM % {
            "group": group.get("name") or ""}, [{"role": "user", "content": prompt}])
        tokens = self._spend(answer)
        data = extract_json(answer.get("content") or "")
        if not isinstance(data, dict):
            # 负责人没给出可解析的评估：保守一点——不算收工，让下一轮再评。
            return ({"verdicts": [], "done": False, "note": "评估没解析出来"}, tokens)
        return ({"verdicts": data.get("verdicts") or [],
                 "done": bool(data.get("done")),
                 "note": str(data.get("note") or "")}, tokens)

    def _aggregate(self, project, group, results, used, max_tokens, deadline_at):
        """一次模型调用：所有结果 → 最终交付物。"""
        blocks = []
        for one in results:
            blocks.append("【%s】%s\n%s"
                          % (one.get("key"), one.get("title") or "",
                             planning.result_text(one.get("result"))))
        prompt = ("【任务目标】\n%s\n\n"
                  "【要做的汇总】\n把下面每个子任务的结果合成一份完整、"
                  "可以直接交付的结果。每条结论标明它来自哪个子任务；"
                  "有子任务失败或没跑起来，就写明是哪个、为什么，不要假装它完成了。\n\n"
                  "【各子任务的结果】\n%s"
                  % (project.get("spec") or "", "\n\n".join(blocks)))
        answer = self._lead_chat(group, prompts.AGGREGATE_SYSTEM,
                                 [{"role": "user", "content": prompt}])
        tokens = self._spend(answer)
        return (str(answer.get("content") or "").strip(), tokens)

    # ---- 负责人：说一句话 ------------------------------------------------
    def _lead_chat(self, group, system, messages):
        """负责人那边的一次模型调用。

        负责人是「一个模型 + 一个供应商」——它跟成员在工作组里是同一种
        配置，只是角色不同。
        """
        lead = group.get("lead") or {}
        provider = lead.get("provider") or ""
        model = lead.get("model") or ""
        if not provider:
            raise OrchestratorError("这个工作组没有负责人")
        try:
            return self.agent.llm_chat(messages=messages, system=system,
                                       provider=provider, model=model,
                                       temperature=0.2,
                                       timeout=LEAD_CALL_TIMEOUT_S)
        except ApiError as exc:
            raise OrchestratorError("负责人那边没回答：%s" % exc)

    @staticmethod
    def _spend(answer):
        """一次模型调用花了多少 token。"""
        usage = answer.get("usage") or {}
        return int(usage.get("total_tokens") or 0)

    # ---- 账 --------------------------------------------------------------
    @staticmethod
    def _members(group):
        """组里的成员（负责人不在这儿——负责人不下场干活）。"""
        out = []
        for one in group.get("members") or []:
            if not isinstance(one, dict):
                continue
            if not one.get("id") or not one.get("model"):
                continue
            out.append(one)
        return out

    @staticmethod
    def _tokens_left(used, max_tokens):
        if not max_tokens:
            return None
        return max(0, int(max_tokens) - int(used or 0))

    def _left_text(self, used, max_tokens):
        left = self._tokens_left(used, max_tokens)
        return "不限" if left is None else str(left)

    @staticmethod
    def _task_wall(deadline_at):
        """一个子任务最多跑多久（毫秒）。"""
        if not deadline_at:
            return 0
        left_ms = int((deadline_at - time.time()) * 1000)
        if left_ms <= 0:
            return 1000
        return min(left_ms, MAX_TASK_WALL_MS)

    @staticmethod
    def _time_left(deadline_at):
        if not deadline_at:
            return "没有死线"
        left = deadline_at - time.time()
        if left <= 0:
            return "已经过了"
        return "%d 分钟" % int(left / 60)

    @staticmethod
    def _deadline_text(deadline_at):
        if not deadline_at:
            return "没有死线"
        return time.strftime("%Y-%m-%d %H:%M", time.localtime(deadline_at))
