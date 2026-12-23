#!/bin/sh
# 无 systemd 的机器（嵌入式设备）用的自动升级入口：cron 每天调一次。
#
# 与 systemd 那套（a2_auto_update.sh + a2_auto_update.timer）共用同一份 env：
#   $HOME/.tea_agent/scripts/a_auto_update.env
# 用的是同一份 release_deploy.py（从 GitHub release 下载、校验 sha256、
# 备份成 .prev-<戳>、原子替换），所以两边的行为一致。
#
# 差别只有一处：systemd 那套用 systemctl 重启单元，这里用 /etc/init.d/a2 restart。
set -u

# env 文件优先跟脚本放一起（init.d 分支装在 $PREFIX/scripts 下，
# 嵌入式设备上 $HOME 可能压根不存在）；找不到再退回老位置。
SELF_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" 2>/dev/null && pwd) || SELF_DIR="."
ENV_FILE="$SELF_DIR/a_auto_update.env"
[ -f "$ENV_FILE" ] || ENV_FILE="${HOME:-/root}/.tea_agent/scripts/a_auto_update.env"
[ -f "$ENV_FILE" ] && . "$ENV_FILE"

DEPLOY="${DEPLOY:-/opt/tea_a2/scripts/release_deploy.py}"
BIN_DIR="${BIN_DIR:-/opt/tea_a2/bin}"
A2_PORTS="${A2_PORTS:-8383}"
LOG="${LOG:-/var/log/a2_auto_update.log}"
INITD_SCRIPT="${INITD_SCRIPT:-/etc/init.d/a2}"

# locale 坏掉的机器上，部署脚本的中文输出会 UnicodeEncodeError。
export PYTHONIOENCODING=utf-8

log() {
    echo "[$(date -u '+%Y-%m-%dT%H:%M:%SZ')] $*" >> "$LOG"
}

log "=== auto update start (init.d) ==="

if [ ! -f "$DEPLOY" ]; then
    log "no deploy script at $DEPLOY - nothing to do"
    exit 0
fi

PORT="${A2_PORTS%%,*}"

# 轮次在跑就不动：换二进制不急，打断正在跑的对话急。
if command -v curl >/dev/null 2>&1; then
    busy=$(curl -s -m 8 "http://127.0.0.1:$PORT/api/chat/turns" 2>/dev/null | grep -c '"turn_id"')
    if [ "${busy:-0}" != "0" ]; then
        log "$busy turn(s) still running - skip this round"
        exit 0
    fi
fi

out=$(mktemp)
if ! python3 "$DEPLOY" --dest "$BIN_DIR" --components agent,tunnel > "$out" 2>&1; then
    log "release_deploy.py failed - nothing on disk was touched"
    cat "$out" >> "$LOG"
    rm -f "$out"
    exit 1
fi
cat "$out" >> "$LOG"

changed=$(grep -E '^CHANGED agent ' "$out" | awk '{print $3}' | head -n 1)
want=$(grep -E '^VERSION agent ' "$out" | awk '{print $3}' | head -n 1)
rm -f "$out"

if [ -z "$changed" ]; then
    log "nothing to update"
    exit 0
fi

log "agent updated ($want) - restarting $INITD_SCRIPT"
# 升级在跑着的机器上做（网络早就就绪）⇒ START_DELAY=0 跳过开机那 10 秒等待
START_DELAY=0 "$INITD_SCRIPT" restart >> "$LOG" 2>&1
sleep 10

got=""
if command -v curl >/dev/null 2>&1; then
    got=$(curl -s -m 8 "http://127.0.0.1:$PORT/api/health" 2>/dev/null |
          sed -n 's/.*"version":"\([^"]*\)".*/\1/p')
fi
if [ -n "$got" ] && [ -n "$want" ] && [ "$got" != "$want" ]; then
    log "agent reports $got but $want was installed - rolling back"
    prev=$(ls -1t "$BIN_DIR"/a2.prev-* 2>/dev/null | head -n 1)
    if [ -n "$prev" ]; then
        mv "$prev" "$BIN_DIR/a2"
        log "rolled back $BIN_DIR/a2 from $(basename "$prev")"
    fi
    START_DELAY=0 "$INITD_SCRIPT" restart >> "$LOG" 2>&1
    exit 1
fi

log "agent reports ${got:-unknown} - done"
exit 0
