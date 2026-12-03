#!/bin/bash
# 每天自动把本机的 a2 / a2_tunnel / a2_broker（以及 sched/ 下的 py）升到 GitHub 最新 release。
#
# 一个脚本三台机通用：它看本机装了什么就管什么
#   - tea_a2（装成 a2 还是 tea_a2，看现场）与 a2_tunnel：总在管
#   - a2_broker：**本地装了才管**（中枢那端才有）
#   - sched 下的 py：给了 --sched-dir 才管（设备与 VPS 有队列，bj_a2 没有）
#
# 为什么不直接跑 sched/release_deploy.py 就完事：
#   * **Linux 上换掉二进制不会自己生效** —— 「二进制变了就换班」是 Windows
#     专属的（src/main.cpp 的 watch_own_binary 在 #ifdef _WIN32 里）。Linux 上
#     跑着的进程还占着旧 inode，换完文件必须重启单元。
#   * **轮次可能很久**（设备的 max_wall_ms=0）→ 盲重启会打断正在跑的活，
#     所以重启 agent 之前要等空闲（等不到就改天再来，不动正在跑的活）。
#   * **新版本起不来要能退回去**：release_deploy.py 留了 <名字>.prev-<时间戳>
#     备份（sched 的 py 备份在 <sched>/.prev-<时间戳>/ 里），换上去的起不来就退。
#
# 换哪些单元由部署脚本说的算（它打印 CHANGED <标签> <路径>），不写死单元名：
#   找到哪些**在跑的**单元的 ExecStart 里用了那个文件，就重启它们
#   （disabled 的按需单元别拉起来；a2_tunnel 是侧载，每次召唤都是新进程，
#     用上新二进制，不用重启）。
#
# 环境变量（都有默认值）：
#   BIN_DIR         二进制目录（默认 ~/bin）
#   SCHED_DIR       队列脚本目录（默认 ~/a2/sched；里面没有 task_server.py 就不管它）
#   DEPLOY          部署脚本（默认 $SCHED_DIR/release_deploy.py）
#   LOG             日志（默认 ~/.tea_agent/logs/a2_auto_update.log）
#   IDLE_WAIT_SECS  等空闲的秒数上限（默认 1200 = 20 分钟；0 = 不等）
#   COMPONENTS      只管哪些组件（agent,tunnel,broker；默认按现场自动判断）
#   API_TOKEN       读 /api/health 用的 Bearer（没有就从 peer-token.env 取）
#
# 也可以写一个 ~/.tea_agent/scripts/a_auto_update.env 放这台机特有的设置
# （bj_a2 就是用它写 COMPONENTS=broker）。
set -u

export PYTHONIOENCODING=utf-8     # 设备 locale 是 POSIX/ASCII，脚本打印中文会崩
# system 单元里 systemd 不设 HOME（只有 user 单元才有），而下面要用它找
# ~/.tea_agent/scripts/a_auto_update.env 与默认日志目录；set -u 下没有它直接死。
HOME="${HOME:-/root}"

# 可选的覆盖文件：这台机想改的默认值写在这里。
ENV_FILE="$HOME/.tea_agent/scripts/a_auto_update.env"
if [ -f "$ENV_FILE" ]; then
  . "$ENV_FILE"
fi

BIN_DIR="${BIN_DIR:-$HOME/bin}"
SCHED_DIR="${SCHED_DIR:-$HOME/a2/sched}"
DEPLOY="${DEPLOY:-$SCHED_DIR/release_deploy.py}"
LOG="${LOG:-$HOME/.tea_agent/logs/a2_auto_update.log}"
IDLE_WAIT_SECS="${IDLE_WAIT_SECS:-1200}"
# 两种装法都用这一份：
#   SCOPE=user（默认）—— 单元在 ~/.config/systemd/user（设备、VPS）
#   SCOPE=system      —— 单元在 /etc/systemd/system（gpu / cloud / bj1212）
SCOPE="${SCOPE:-user}"
if [ "$SCOPE" = "system" ]; then
  SYSTEMCTL="systemctl"
else
  SYSTEMCTL="systemctl --user"
  export XDG_RUNTIME_DIR="/run/user/$(id -u)"
fi
# 这台机的 a2 听在哪些口（逗号分隔；bj1212 同时有 9187 和 8383）。
A2_PORTS="${A2_PORTS:-8383}"
QUEUE_PORT="${QUEUE_PORT:-8283}"
# 要重启哪些单元，默认由「谁在 ExecStart 里用了换掉的文件」推。推不出来时
# （比如 ExecStart 是一个壳脚本 run_tea_a2.sh）就在这里点名。
UNITS="${UNITS:-}"

mkdir -p "$(dirname "$LOG")"
log() { echo "[$(date '+%F %T')] $*" >> "$LOG"; }

# 有些机器的 /api/health 要 Bearer（token 在 peer-token.env 里，键名是
# TEA_AGENT_API_TOKEN，不是 PEER_TOKEN）。
if [ -z "${API_TOKEN:-}" ] && [ -f "$HOME/.tea_agent/peer-token.env" ]; then
  API_TOKEN=$(sed -n 's/^TEA_AGENT_API_TOKEN=//p' \
              "$HOME/.tea_agent/peer-token.env" | head -1 | tr -d '"')
fi

# 队列脚本在不在？不在就说明这台机没有队列（比如 bj_a2 只有 broker）。
have_sched() { [ -f "$SCHED_DIR/task_server.py" ]; }

api_health() {
  local port="${A2_PORTS%%,*}"
  if [ -n "${API_TOKEN:-}" ]; then
    curl -s -m 10 -H "Authorization: Bearer $API_TOKEN" \
         "http://127.0.0.1:$port/api/health" 2>/dev/null
  else
    curl -s -m 10 "http://127.0.0.1:$port/api/health" 2>/dev/null
  fi
}

# 跑着的轮次 + 队列里在跑的任务：有一个就不动。
busy_count() {
  A2_PORTS="$A2_PORTS" QUEUE_PORT="$QUEUE_PORT" python3 - <<'PY'
import json, os, urllib.request


def get(url):
    try:
        return json.loads(urllib.request.urlopen(url, timeout=8).read().decode())
    except Exception:
        return {}


busy = 0
for port in (os.environ.get("A2_PORTS") or "8383").split(","):
    turns = (get("http://127.0.0.1:%s/api/chat/turns" % port.strip()) or {}).get("turns") or []
    busy += len(turns)
queue = get("http://127.0.0.1:%s/api/tasks?status=running" % (os.environ.get("QUEUE_PORT") or "8283"))
tasks = ((queue.get("data") or {}).get("tasks") or [])
print(busy + len(tasks))
PY
}

# 哪些在跑的单元的 ExecStart 里用了这个文件？
# 传的是 basename（如 "a2" 或 "a2_broker"），前后都必须是「不是文件名的字符」。
# 不能只要求后面不是字母数字——"/home/x/a2/sched/task_server.py" 里的 "a2"
# 后面跟的是 "/"，那样会把 a2_task 单元误当成「用了 a2」。
units_using() {
  python3 - "$1" "$SCOPE" <<'PY'
import subprocess, sys, re

pat = sys.argv[1]
SYS = ["systemctl"] + (["--user"] if sys.argv[2] == "user" else [])
try:
    out = subprocess.run(SYS + ["list-units", "--type=service",
                           "--all", "--no-legend", "--no-pager"],
                          stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                          universal_newlines=True, timeout=20).stdout
except Exception:
    sys.exit(0)

if "/" in pat:
    # 路径片段：直接子串匹配（边界正则的尾部不含 "/"，那样匹配不到路径）。
    hit = lambda cmd: pat in cmd
else:
    # basename：前后都必须是「不是文件名的字符」，否则 "a2" 会匹配上
    # "a2/sched/task_server.py" 里的 a2，把 a2_task 单元误当成「用了 a2」。
    rx = re.compile(r"(?:^|[\s\"'/=])" + re.escape(pat) + r"(?:$|[\s\"'=])")
    hit = lambda cmd: bool(rx.search(cmd))
for line in out.splitlines():
    fields = line.split()
    name = fields[0] if fields else ""
    if not name.endswith(".service"):
        continue
    try:
        active = subprocess.run(SYS + ["is-active", name],
                                stdout=subprocess.PIPE,
                                stderr=subprocess.DEVNULL,
                                universal_newlines=True, timeout=15).stdout.strip()
    except Exception:
        continue
    if active != "active":
        continue          # disabled 的按需单元别拉起来
    try:
        cmd = subprocess.run(SYS + ["show", name,
                              "-p", "ExecStart", "--value"],
                             stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                             universal_newlines=True, timeout=15).stdout
    except Exception:
        continue
    if hit(cmd):
        print(name)
PY
}

restore_backup() {
  # 把 <名字>.prev-<时间戳> 换回去（release_deploy.py 只留最新一份备份）。
  local target="$1" prev
  prev=$(ls -1t "$target".prev-* 2>/dev/null | head -1)
  if [ -n "$prev" ]; then
    mv "$prev" "$target"
    log "rolled back $target from $(basename "$prev")"
    return 0
  fi
  return 1
}

restore_sched() {
  # sched 的 py 备份在 <sched>/.prev-<时间戳>/ 里，按那份还原。
  local dir="$1" prev f
  prev=$(ls -1dt "$dir"/.prev-* 2>/dev/null | head -1)
  [ -n "$prev" ] || return 1
  for f in $(cd "$prev" && find . -name '*.py'); do
    cp -p "$prev/$f" "$dir/$f" 2>/dev/null || true
  done
  log "rolled back sched scripts from $(basename "$prev")"
  return 0
}

log "=== auto update start ==="

if [ ! -f "$DEPLOY" ]; then
  log "no deploy script at $DEPLOY - nothing to do"
  exit 0
fi

args="--dest $BIN_DIR"
if [ -n "${COMPONENTS:-}" ]; then
  # 明确点名要哪些组件（bj_a2 只跑 broker → COMPONENTS=broker）。
  args="$args --components $COMPONENTS"
elif have_sched; then
  args="$args --sched-dir $SCHED_DIR"
else
  log "no queue script in $SCHED_DIR - sched files are left alone"
fi

out=$(mktemp)
if ! python3 "$DEPLOY" $args > "$out" 2>&1; then
  log "release_deploy.py failed - nothing on disk was touched"
  cat "$out" >> "$LOG"
  rm -f "$out"
  exit 1
fi
cat "$out" >> "$LOG"

changed_agent=$(grep -E '^CHANGED agent ' "$out" | awk '{print $3}' | head -1)
changed_broker=$(grep -E '^CHANGED broker ' "$out" | awk '{print $3}' | head -1)
changed_sched=$(grep -E '^CHANGED sched ' "$out" | awk '{print $3}' | head -1)
want_agent=$(grep -E '^VERSION agent ' "$out" | awk '{print $3}' | head -1)
changed_tunnel=$(grep -E '^CHANGED tunnel ' "$out" | awk '{print $3}' | head -1)
rm -f "$out"

if [ -z "$changed_agent" ] && [ -z "$changed_broker" ] && [ -z "$changed_sched" ]; then
  log "nothing to update"
  exit 0
fi

# ---- 要重启哪些单元 ---------------------------------------------------------
units=""
for path in "$changed_agent" "$changed_broker"; do
  [ -n "$path" ] || continue
  base=$(basename "$path")
  for u in $(units_using "$base"); do
    units="$units $u"
    log "will restart $u (it runs $base)"
  done
done
if [ -n "$changed_tunnel" ]; then
  log "a2_tunnel was updated - it is a sidecar, the next spawn picks it up"
fi
if [ -n "$changed_sched" ]; then
  # 队列脚本换过了：跑着这些脚本的单元都得重启才用得上新的。
  for u in $(units_using "/sched/"); do
    units="$units $u"
    log "will restart $u (it runs a script under sched/)"
  done
fi
if [ -n "$UNITS" ]; then
  # 用户点名了要重启的单元：自动发现对「ExecStart 是壳脚本」的现场推不出来。
  for u in $UNITS; do
    units="$units $u"
    log "will restart $u (named in UNITS)"
  done
fi
units=$(echo "$units" | tr ' ' '\n' | sort -u | grep -v '^$' | tr '\n' ' ')

if [ -z "$(echo "$units" | tr -d ' ')" ]; then
  log "files updated but no running unit uses them - nothing to restart"
  exit 0
fi

# ---- 重启之前先等空闲（轮次可能很久，盲重启会打断正在跑的活）---------------
# 判据是「agent 或队列脚本换了」，不是单元叫什么名字——单元名各家不一样。
if [ -n "$changed_agent" ] || [ -n "$changed_sched" ]; then
  deadline=$(( $(date +%s) + IDLE_WAIT_SECS ))
  while :; do
    busy=$(busy_count)
    if [ "${busy:-1}" = "0" ]; then
      break
    fi
    if [ "$(date +%s)" -ge "$deadline" ]; then
      log "$busy thing(s) still running after $((IDLE_WAIT_SECS / 60)) min" \
          "- new files are on disk, restart deferred (picked up by the next restart)"
      exit 0
    fi
    log "waiting for idle ($busy running)"
    sleep 60
  done
fi

log "restarting:$units"
# shellcheck disable=SC2086
$SYSTEMCTL restart $units >> "$LOG" 2>&1
sleep 12

# ---- 核对：新版本真的起来了吗 -------------------------------------------------
failed=0
for u in $units; do
  if [ "$($SYSTEMCTL is-active "$u" 2>/dev/null)" != "active" ]; then
    log "$u is not active after the restart - rolling back"
    failed=1
  fi
done

if [ -n "$changed_broker" ]; then
  # broker 起来没有：单元 active 只是「进程在」，还得看它有没有真的在监听。
  # 端口从单元的 ExecStart 里读（--signal-port），各家配的不一样。
  # 两种写法都认：--signal-port 8382 与 --signal-port=8382
  bport=$($SYSTEMCTL show a2_broker.service -p ExecStart --value 2>/dev/null |
          grep -oE '(^| )--signal-port[= ]?[0-9]+' | grep -oE '[0-9]+' | head -1)
  if [ -n "$bport" ]; then
    if ss -ltn 2>/dev/null | grep -q ":$bport "; then
      log "broker is listening on $bport"
    else
      log "broker is not listening on $bport - rolling back"
      failed=1
    fi
  else
    log "could not read the broker's signal port - trusting the unit state"
  fi
fi

if [ -n "$changed_agent" ] && [ -n "$want_agent" ]; then
  got=$(api_health | python3 -c '
import sys, json
try:
    print(json.load(sys.stdin).get("version", ""))
except Exception:
    print("")
' 2>/dev/null)
  if [ -n "$got" ]; then
    if [ "$got" != "$want_agent" ]; then
      log "agent reports $got but $want_agent was installed - rolling back"
      failed=1
    else
      log "agent reports $got"
    fi
  else
    log "could not read the agent's version over HTTP - trusting the unit state"
  fi
fi

if [ "$failed" != "0" ]; then
  [ -n "$changed_agent" ] && restore_backup "$changed_agent"
  [ -n "$changed_broker" ] && restore_backup "$changed_broker"
  [ -n "$changed_sched" ] && restore_sched "$SCHED_DIR"
  [ -n "$changed_agent" ] && restore_backup "$BIN_DIR/tea_agent.buildinfo"
  # shellcheck disable=SC2086
  $SYSTEMCTL restart $units >> "$LOG" 2>&1
  sleep 12
  log "rolled back"
  exit 1
fi

log "done"
exit 0
