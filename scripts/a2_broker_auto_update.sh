#!/bin/bash
# 每天凌晨 3 点（北京时间）检查并更新 VPS 上的 a2_broker。
#
# 为什么不直接跑 release_broker.py 就完事：
#   * **版本相同就不下载** —— release_broker.py 先问本地 broker 自己它是哪一版
#     （a2_broker --version），相同就不去下那 23 MB 的整包。绝大多数时候什么
#     都没变。
#   * **Linux 上换掉二进制不会自己生效** —— 「二进制变了就换班」是 Windows
#     专属的（src/main.cpp 的 watch_own_binary 在 #ifdef _WIN32 里）。Linux 上
#     跑着的进程还占着旧 inode，换完文件必须重启单元。
#   * **新版本起不来要能退回去**：release_broker.py 留了 <名字>.prev-<时间戳>
#     备份，换上去的新二进制起不来就退回去。
#
# 重启 broker 会断掉当下的信令连接与设备注册（注册表不落盘，设备会自己重连），
# 所以放在凌晨三点做。
set -u

export PYTHONIOENCODING=utf-8     # 这台机 locale 不是 UTF-8，脚本打印中文会崩

BIN="$HOME/bin/a2_broker"
DEPLOY="$HOME/a2/sched/release_broker.py"
LOG="$HOME/.tea_agent/logs/a2_broker_auto_update.log"
RUNTIME_DIR="/run/user/$(id -u)"

mkdir -p "$(dirname "$LOG")"
log() { echo "[$(date '+%F %T')] $*" >> "$LOG"; }

log "=== broker auto update start ==="

before="$("$BIN" --version 2>/dev/null | head -1 | awk '{print $2}')"
log "running version: ${before:-unknown}"

if ! python3 "$DEPLOY" --dest "$HOME/bin" >> "$LOG" 2>&1; then
  log "release_broker.py failed - nothing on disk was touched"
  exit 0
fi

after="$("$BIN" --version 2>/dev/null | head -1 | awk '{print $2}')"
log "on disk now: ${after:-unknown}"

if [ -z "$after" ]; then
  log "the new binary does not even report its version - rolling back"
  prev=$(ls -1t "$BIN".prev-* 2>/dev/null | head -1)
  [ -n "$prev" ] && mv "$prev" "$BIN"
  exit 1
fi

if [ "$after" = "$before" ]; then
  log "already on $after - nothing to restart"
  exit 0
fi

# ---- 重启 broker（换班）--------------------------------------------------
log "version changed ($before -> $after) - restarting a2_broker"
export XDG_RUNTIME_DIR="$RUNTIME_DIR"
systemctl --user restart a2_broker >> "$LOG" 2>&1
sleep 8

healthy() {
  systemctl --user is-active a2_broker 2>/dev/null | grep -q "^active$" || return 1
  ss -ltn 2>/dev/null | grep -q ":8382" || return 1
  tail -n 40 "$HOME/.tea_agent/logs/a2_broker.log" 2>/dev/null |
      grep -q "signalling on tcp/8382" || return 1
  return 0
}

if ! healthy; then
  log "the new broker did not come up - rolling back"
  prev=$(ls -1t "$BIN".prev-* 2>/dev/null | head -1)
  if [ -n "$prev" ]; then
    mv "$prev" "$BIN"
    systemctl --user restart a2_broker >> "$LOG" 2>&1
    sleep 8
  fi
  log "after rollback: $("$BIN" --version 2>/dev/null | head -1), unit $(systemctl --user is-active a2_broker 2>&1)"
  exit 1
fi

log "done - now on $after"
exit 0
