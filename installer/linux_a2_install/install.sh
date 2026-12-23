#!/bin/sh
# tea_a2 / a2_tunnel 安装器 —— linux_a2_install.run（makeself 自解压包）的启动脚本。
#
# 做的事：
#   1. 按本机架构（x86_64 / arm64）挑一份二进制，装到 <prefix>/bin
#      （a2 + a2_tunnel + tea_agent.buildinfo 必须同目录：agent 就是按
#       「自己所在目录」找 a2_tunnel 侧载的）
#   2. 按「有没有 systemd」+「是不是 root」决定服务形态：
#        有 systemd + root   -> system 单元 /etc/systemd/system/a2.service
#        有 systemd + 非 root -> user 单元 ~/.config/systemd/user/a2.service
#        没有 systemd         -> /etc/init.d/a2（必须 root；嵌入式设备走这条）
#   3. --auto_upgrade：再装 release_deploy + 每日 01:00（北京时间）的自动升级
#   4. --mqtt：加上 MQTT 注册参数，注册到 bjzk.zonekey.com.cn:58382
#
# 参数：
#   --auto_upgrade          装每日自动升级（默认只装本体）
#   --mqtt                  开启 MQTT 注册（必须同时给 --name 与 --show_name）
#   --name <英文名>          MQTT 设备名（注册名是 <name>@<ip>-<mac>）
#   --show_name <中文描述>    MQTT 设备描述（给人看的，最多 96 字节 UTF-8）
#   --host <addr>           agent 监听地址（默认 0.0.0.0）
#   --port <n>              agent 监听端口（默认 8383）
#   --dry-run               只打印将要做什么，不落任何文件
#   --help                  本帮助
#
# 本脚本是 POSIX sh：嵌入式设备上常常只有 busybox ash，没有 bash。
set -u

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" 2>/dev/null && pwd) || HERE=.
PAYLOAD="$HERE/payload"

BROKER="bjzk.zonekey.com.cn:58382"
MQTT_USER="va"
MQTT_PASS="ddkk1212"

AUTO_UPGRADE=0
USE_MQTT=0
DEV_NAME=""
SHOW_NAME=""
HOST="0.0.0.0"
PORT="8383"
DRY_RUN=0

usage() {
    cat <<'USAGE'
Usage: linux_a2_install.run [options]

  --auto_upgrade           also install the daily (01:00 Beijing) auto-upgrade
  --mqtt                   register with the MQTT broker
                           (requires both --name and --show_name)
  --name <english name>    MQTT device name
  --show_name <chinese>    MQTT device description (max 96 bytes UTF-8)
  --host <addr>            listen address (default 0.0.0.0)
  --port <n>               listen port (default 8383)
  --dry-run                print what would be done, change nothing
  --help                   this text

Broker: bjzk.zonekey.com.cn:58382   (user: va)
USAGE
}

die() {
    echo "error: $*" >&2
    exit 1
}

log() {
    echo "[install] $*"
}

have() {
    command -v "$1" >/dev/null 2>&1
}

# ---------------------------------------------------------------- 参数 ----
while [ $# -gt 0 ]; do
    case "$1" in
        --auto_upgrade) AUTO_UPGRADE=1; shift ;;
        --mqtt)         USE_MQTT=1; shift ;;
        --name)         [ $# -ge 2 ] || die "--name needs a value"; DEV_NAME="$2"; shift 2 ;;
        --name=*)       DEV_NAME="${1#--name=}"; shift ;;
        --show_name)    [ $# -ge 2 ] || die "--show_name needs a value"; SHOW_NAME="$2"; shift 2 ;;
        --show_name=*)  SHOW_NAME="${1#--show_name=}"; shift ;;
        --host)         [ $# -ge 2 ] || die "--host needs a value"; HOST="$2"; shift 2 ;;
        --host=*)       HOST="${1#--host=}"; shift ;;
        --port)         [ $# -ge 2 ] || die "--port needs a value"; PORT="$2"; shift 2 ;;
        --port=*)       PORT="${1#--port=}"; shift ;;
        --dry-run)      DRY_RUN=1; shift ;;
        --target|--targetdir) [ $# -ge 2 ] || die "$1 needs a value"; shift 2 ;;
        --keep|--noexec|--notemp|--noclean|--nooverwrite|--nodiskspace|--quiet|--accept|--nochown) shift ;;
        --help|-h)      usage; exit 0 ;;
        *)              die "unknown option '$1' (try --help)" ;;
    esac
done

# ------------------------------------------------------------ 参数校验 ----
if [ "$USE_MQTT" = 1 ]; then
    [ -n "$DEV_NAME" ]  || die "--mqtt needs --name <english name>"
    [ -n "$SHOW_NAME" ] || die "--mqtt needs --show_name <description>"
fi
# 注册名会进 MQTT topic，限制成 ASCII 短名
if [ -n "$DEV_NAME" ]; then
    case "$DEV_NAME" in
        *[!A-Za-z0-9._-]*) die "--name must match [A-Za-z0-9._-] (got '$DEV_NAME')" ;;
    esac
    [ ${#DEV_NAME} -le 64 ] || die "--name is too long (max 64)"
fi
# 描述要与 agent 侧的口径一致：合法 UTF-8、<=96 字节、无控制字符
if [ -n "$SHOW_NAME" ]; then
    printf '%s' "$SHOW_NAME" | LC_ALL=C grep -q '[[:cntrl:]]' \
        && die "--show_name must not contain control characters"
    n=$(printf '%s' "$SHOW_NAME" | wc -c)
    [ "$n" -le 96 ] || die "--show_name is $n bytes (max 96)"
fi
case "$PORT" in
    ''|*[!0-9]*) die "--port must be a number (got '$PORT')" ;;
esac
[ "$PORT" -ge 1 ] && [ "$PORT" -le 65535 ] || die "--port out of range"

# ------------------------------------------------------------ 架构判定 ----
ARCH_RAW=$(uname -m 2>/dev/null || echo unknown)
case "$ARCH_RAW" in
    x86_64|amd64)  ARCH_DIR="linux_x86_64"  ;;
    aarch64|arm64) ARCH_DIR="linux_aarch64" ;;
    *) die "unsupported architecture '$ARCH_RAW' (need x86_64 or aarch64)" ;;
esac
SRC="$PAYLOAD/$ARCH_DIR"
[ -d "$SRC" ] || die "payload for $ARCH_DIR is missing (broken archive?)"

# ------------------------------------------------------------ payload 校验 ----
if have sha256sum && [ -f "$PAYLOAD/SHA256SUMS.txt" ]; then
    ( cd "$PAYLOAD" && sha256sum -c SHA256SUMS.txt >/dev/null 2>&1 ) \
        || die "payload checksum mismatch (broken archive?)"
    log "payload checksum OK"
fi

VERSION="unknown"
if [ -f "$SRC/tea_agent.buildinfo" ]; then
    VERSION=$(sed -n 's/^version=//p' "$SRC/tea_agent.buildinfo" | head -n 1)
fi

# ------------------------------------------------- 分区探测（只读/持久性） ----
# 嵌入式设备的 / 常常是只读挂载（squashfs / ro overlay）。
# 写之前把承载目录的那个挂载点 remount 成 rw。
# 解析软链：嵌入式设备上 /opt 常是指向可写分区的软链（/opt -> /userdata/opt），
# 不解析就会把挂载点错判成 / 。
resolve_path() {
    r=$(readlink -f "$1" 2>/dev/null) || r=""
    [ -n "$r" ] && echo "$r" || echo "$1"
}

# 找出 $1 所在的最长挂载点（/proc/mounts 的第 2 列）
mount_point_of() {
    awk -v d="$1" '
        { mp = $2; if (index(d, mp) == 1) { l = length(mp); if (l > best) { best = l; out = mp } } }
        END { print out }' /proc/mounts 2>/dev/null
}

# 挂载点本身是不是只读
is_ro_mp() {
    opts=$(awk -v m="$1" '$2 == m { print $4; exit }' /proc/mounts 2>/dev/null)
    case ",$opts," in
        *,ro,*) return 0 ;;
        *) return 1 ;;
    esac
}

# 挂载点的文件系统类型（tmpfs 之类：可写但重启即失）
fstype_of_mp() {
    awk -v m="$1" '$2 == m { print $3; exit }' /proc/mounts 2>/dev/null
}

# 这个目录现在真能写吗（探针文件；目录存在但只读时也会失败）
# ⚠️ 这里的局部变量都带 _dw_ 前缀：POSIX sh 没有 local，写成 d/probe 会把
# 调用方的同名变量覆盖掉（改坏过一次：ensure_writable 的 dir=$1 把
# remove_cron_entries_for 的参数 dir 顶掉了，旧 cron 行一条没删）。
dir_writable() {
    _dw_dir=$1
    [ -d "$_dw_dir" ] || return 1
    _dw_probe="$_dw_dir/.a2_wtest.$$"
    if ( : > "$_dw_probe" ) 2>/dev/null; then
        rm -f "$_dw_probe"
        return 0
    fi
    rm -f "$_dw_probe" 2>/dev/null
    return 1
}

# 挑一个「可写」的安装基目录：HOME、日志、tea_home 都要落在它下面。
#
# 为什么不能想当然：嵌入式设备的根分区常常是只读的（rk 那台设备：/ /opt /root
# /var /etc 全在只读的根上，/app 才是独立�� rw ext4 分区）⇒ HOME 指到只读分区上，
# agent 起来连自己的状态目录都写不了。
#
# 候选的顺序就是偏好：
#   /app        设备自己的应用分区（用户要求：有且可读写就优先用它）
#   /opt        传统安装位置（很多设备上它是指向可写分区的软链）
#   /data /userdata /home /root /var/lib   常见的可写数据分区
# 落在 tmpfs 上的（/tmp、/run…）不选：可写但重启就没了，日志与状态不该在那儿。
pick_writable_base() {
    _volatile=""
    # 候选顺序即偏好：/app（设备自己的应用分区，用户要求优先）→ /opt → 常见数据分区。
    # TEA_INSTALL_BASE_CANDIDATES 供测试覆盖（空格分隔）。
    for _cand in ${TEA_INSTALL_BASE_CANDIDATES:-/app /opt /data /userdata /home /root /var/lib /usr/local}; do
        [ -d "$_cand" ] || continue
        _target=$(resolve_path "$_cand")
        _mp=$(mount_point_of "$_target")
        [ -n "$_mp" ] || continue
        is_ro_mp "$_mp" && continue
        _ft=$(fstype_of_mp "$_mp")
        case "$_ft" in
            tmpfs|ramfs) _volatile="$_cand"; continue ;;
        esac
        dir_writable "$_cand" || continue
        echo "$_cand"
        return 0
    done
    # 没有持久的可写分区 ⇒ 只有 tmpfs 可写。
    # 那就**拒绝**：tmpfs 重启就没了，把 HOME 放那儿等于把状态写在空气里
    # （agent 起来后配置、记忆、日志全丢）。要明知故犯就显式说一声：
    #   TEA_INSTALL_ALLOW_VOLATILE=1
    for _cand in /tmp /run /var/tmp; do
        [ -d "$_cand" ] || continue
        dir_writable "$_cand" || continue
        if [ "${TEA_INSTALL_ALLOW_VOLATILE:-0}" != "1" ]; then
            log "no persistent writable partition found (only $_cand / tmpfs is writable)"
            log "refusing to install there: its content is lost on reboot"
            log "set TEA_INSTALL_ALLOW_VOLATILE=1 if you really want that"
            return 1
        fi
        log "warning: no persistent writable partition found; using $_cand (its content is lost on reboot)"
        echo "$_cand"
        return 0
    done
    return 1
}

# ------------------------------------------------------------ 安装位置 ----
IS_ROOT=0
[ "$(id -u)" = "0" ] && IS_ROOT=1

if [ -n "${TEA_INSTALL_FORCE_SCOPE:-}" ]; then
    # 测试用：强制走某个 scope（本地机器有 systemd otherwise）。
    case "$TEA_INSTALL_FORCE_SCOPE" in
        initd) HAS_SYSTEMD=0 ;;
        system|user) HAS_SYSTEMD=1 ;;
        *) die "TEA_INSTALL_FORCE_SCOPE must be initd, system or user" ;;
    esac
elif [ -d /run/systemd/system ] && have systemctl; then
    HAS_SYSTEMD=1
elif have systemctl && systemctl --version >/dev/null 2>&1 && [ -d /run/systemd/system ]; then
    HAS_SYSTEMD=1
else
    HAS_SYSTEMD=0
fi

if [ "$HAS_SYSTEMD" = 1 ]; then
    if [ "$IS_ROOT" = 1 ]; then
        SCOPE="system"
        PREFIX="/opt/tea_a2"
        BIN_DIR="$PREFIX/bin"
        SCRIPT_DIR="$PREFIX/scripts"
        UNIT_DIR="/etc/systemd/system"
        UNIT_NAME="a2"
        # HOME 必须可写（agent 的默认路径在它下面）。/root 在只读根的机器上
        # 写不了 ⇒ 退到一个可写分区。
        if dir_writable /root; then
            SERVICE_HOME="/root"
        else
            SERVICE_HOME="$(pick_writable_base)" || die "no writable HOME found (tried /root and the usual data partitions)"
        fi
        LOG_FILE="$PREFIX/logs/a2.log"
    else
        SCOPE="user"
        PREFIX="$HOME/.local/share/tea_a2"
        BIN_DIR="$PREFIX/bin"
        SCRIPT_DIR="$PREFIX/scripts"
        UNIT_DIR="$HOME/.config/systemd/user"
        UNIT_NAME="a2"
        SERVICE_HOME="$HOME"
        LOG_FILE="$PREFIX/logs/a2.log"
    fi
else
    # 没有 systemd：只能是 init.d，而且必须 root（嵌入式设备都是 root 装）
    [ "$IS_ROOT" = 1 ] \
        || die "no systemd on this host and not root: init.d install needs root"
    SCOPE="initd"
    UNIT_DIR="/etc/init.d"
    UNIT_NAME="a2"
    # 嵌入式设备的根分区常常是只读的（rk 那台：/ /opt /root /var /etc 全在
    # 只读根上，/app 才是独立的 rw 分区）⇒ 安装前缀与 HOME 都得落在**可写**
    # 分区上：HOME 指到只读分区上，agent 起来连自己的状态目录都写不了。
    # 候选顺序即偏好：/app（设备的应用分区）→ /opt → 常见数据分区。
    BASE=$(pick_writable_base) \
        || die "no writable directory found for the install (tried /app /opt /data /userdata /home /root /var/lib /usr/local and the tmpfs fallbacks)"
    log "init.d scope: writable base = $BASE"
    PREFIX="$BASE/tea_a2"
    BIN_DIR="$PREFIX/bin"
    SCRIPT_DIR="$PREFIX/scripts"
    # HOME 放安装前缀下（嵌入式设备上 /root 可能压根不存在），而前缀现在在
    # 可写分区上 ⇒ HOME 可写。
    SERVICE_HOME="$PREFIX"
    LOG_FILE="$PREFIX/logs/a2.log"
fi

# 保证 $1 可写：先真写一个探针文件（目录已存在但所在分区只读时也会失败），
# 失败再按「所在挂载点只读」处理 ⇒ remount rw。
# 为了写东西而 remount 成 rw 的挂载点（结束时统一恢复成只读）。
# 是**列表**：一次安装可能动好几个挂载点（/etc 与 /opt 未必同一个 fs），
# 只记最后一个 ⇒ 前面的会留在 rw 状态。
REMOUNTED_MPS=""
ensure_writable() {
    _ew_dir=$1
    [ -d "$_ew_dir" ] || return 0
    _ew_probe="$_ew_dir/.a2_wtest.$$"
    if ( : > "$_ew_probe" ) 2>/dev/null; then
        rm -f "$_ew_probe"
        return 0
    fi
    _ew_target=$(resolve_path "$_ew_dir")
    _ew_mp=$(mount_point_of "$_ew_target")
    [ -n "$_ew_mp" ] || die "cannot write to $_ew_dir (cannot find its mount point)"
    if ! is_ro_mp "$_ew_mp"; then
        die "cannot write to $_ew_dir (filesystem $_ew_mp is not writable)"
    fi
    if [ "$IS_ROOT" != 1 ]; then
        die "cannot remount $_ew_mp rw: not root"
    fi
    have mount || die "no 'mount' command; cannot remount $_ew_mp rw"
    log "filesystem of '$_ew_target' is read-only -> remount $_ew_mp rw"
    mount -o remount,rw "$_ew_mp" || die "remount rw of $_ew_mp failed"
    is_ro_mp "$_ew_mp" && die "$_ew_mp is still read-only after remount"
    if ! ( : > "$_ew_probe" ) 2>/dev/null; then
        die "still cannot write to $_ew_dir after remounting $_ew_mp rw"
    fi
    rm -f "$_ew_probe"
    case " $REMOUNTED_MPS " in
        *" $_ew_mp "*) : ;;
        *) REMOUNTED_MPS="$REMOUNTED_MPS $_ew_mp" ;;
    esac
    log "remounted $_ew_mp rw"
}

# 建目录：先直接建；失败（多半是只读挂载）就 remount 它的挂载点再试。
prep_dir() {
    _pd_dir=$1
    if [ "$DRY_RUN" = 1 ]; then
        echo "[dry-run] mkdir -p $_pd_dir"
        return 0
    fi
    mkdir -p "$_pd_dir" 2>/dev/null && return 0
    _pd_parent=$_pd_dir
    while [ ! -d "$_pd_parent" ] && [ "$_pd_parent" != "/" ]; do
        _pd_parent=$(dirname "$_pd_parent")
    done
    ensure_writable "$_pd_parent"
    mkdir -p "$_pd_dir" || die "cannot create $_pd_dir"
}

run() {
    if [ "$DRY_RUN" = 1 ]; then
        echo "[dry-run] $*"
        return 0
    fi
    "$@"
}

# 生成服务文件用的临时路径：真装时放目标目录旁边（原子替换），
# dry-run 时放临时目录（不碰目标机上的任何路径）。
tmpfile() {
    if [ "$DRY_RUN" = 1 ]; then
        mktemp "${TMPDIR:-/tmp}/a2inst.XXXXXX"
    else
        echo "$1"
    fi
}

# 把 $1（内容已写好的临时文件）放到 $2：干跑时只报，不落盘。
place_file() {
    tmp=$1; dst=$2; mode=$3
    if [ "$DRY_RUN" = 1 ]; then
        echo "[dry-run] would write $dst (mode $mode)"
        return 0
    fi
    # 目标目录可能存在但在只读挂载上（嵌入式设备的 /etc 就是）⇒ 写之前先确保可写
    ensure_writable "$(dirname "$dst")"
    cat "$tmp" > "$dst.new" || die "cannot write $dst.new"
    chmod "$mode" "$dst.new" || die "cannot chmod $dst.new"
    mv -f "$dst.new" "$dst" || die "cannot move $dst.new to $dst"
}


# ------------------------------------------------------------ cron 条目 ----
# 装一条 cron。
#
# 两种 cron 的位置不一样：
#   * vixie/debian cron：/etc/cron.d/<名字>，一行一条，**带**用户名字段；
#   * BusyBox crond：每用户一个 crontab 文件（/etc/cron/crontabs/<用户>），
#     **不带**用户名字段，而且 /etc/cron.d 根本不读（rk 那台设备上它连目录都没有）。
# 认错了 = 条目装上了但永远不跑 ⇒ 这里按现场挑。
#
# $1=条目名（也是幂等去重用的标记） $2=时间表（5 个字段） $3=命令
install_cron_entry() {
    _name=$1
    _sched=$2
    _cmd=$3
    _marker="# tea_a2:$_name"
    # 内容先写进 /tmp（那儿总是可写的）：目标目录（/etc/...）在只读根上，
    # 直接往那儿写会失败。落盘交给 place_file，它会负责把分区 remount 成 rw。
    TMPC=$(mktemp "${TMPDIR:-/tmp}/a2cron.XXXXXX") || die "cannot create a temp file"
    if [ -d /etc/cron.d ]; then
        # /etc/cron.d 的格式：时间表 + **用户** + 命令
        {
            echo "# Written by linux_a2_install.run (tea_a2 $VERSION)."
            echo "$_sched root $_cmd"
        } > "$TMPC"
        prep_dir /etc/cron.d
        place_file "$TMPC" "/etc/cron.d/$_name" 644
        rm -f "$TMPC"
        return 0
    fi
    for _d in /etc/cron/crontabs /etc/crontabs /var/spool/cron/crontabs; do
        [ -d "$_d" ] || continue
        _f="$_d/$(id -un)"
        # 去掉上一轮装的同一条（标记行 + 它后面那条），再追加新的 ⇒ 重装不重复。
        if [ -f "$_f" ]; then
            awk -v m="$_marker" -v s="$SCRIPT_DIR/" '
                $0 == m { skip = 1; next }
                skip && index($0, s) > 0 { skip = 0; next }
                skip { skip = 0 }
                { print }
            ' "$_f" > "$TMPC" 2>/dev/null || : > "$TMPC"
        else
            : > "$TMPC"
        fi
        {
            echo "$_marker"
            echo "$_sched $_cmd"
        } >> "$TMPC"
        prep_dir "$_d"
        place_file "$TMPC" "$_f" 600   # cron 要求这个文件不能被别人写
        rm -f "$TMPC"
        log "cron entry installed: $_f ($_name)"
        return 0
    done
    rm -f "$TMPC"
    log "warning: no cron directory found (/etc/cron.d, /etc/cron/crontabs) -> cron entry not installed"
    return 1
}


# ------------------------------------------------------- 旧安装的清理 ----
# 1.13.7 之前的安装器把安装目录写死在 /opt/tea_a2。嵌入式设备的落点现在改成
# 「可写且持久的分区」（/app 优先）⇒ 升级时同一台设备上可能同时存在两套：
#   * 旧的 /opt/tea_a2 —— 旧进程还占着 8383，开机脚本还指着它；
#   * 新的 $PREFIX。
# 两套并存 = 新的起不来（端口被占）+ 开机起来的是哪一版说不清。
# 所以升级前要把旧的停掉、删掉，并确认服务文件指向新件。
#
# 只处理 init.d（嵌入式）范围：systemd 范围的安装目录一直是 /opt/tea_a2，
# 没变过；user 范围在 ~/.local/share/tea_a2，也没变过。
# TEA_INSTALL_LEGACY_PREFIXES 供测试覆盖（空格分隔）。
LEGACY_PREFIXES="${TEA_INSTALL_LEGACY_PREFIXES:-/opt/tea_a2}"

# 杀掉可执行文件在 $1 目录下的进程（老 init.d 脚本丢了/坏了时的兜底：
# 端口被占着的话新的服务起不来）。
# ⚠️ dry-run 不许真杀：那是别人的机器上的活进程。
stop_processes_under() {
    _sp_dir=$1
    [ "$DRY_RUN" = 1 ] && return 0
    for _p in /proc/[0-9]*; do
        _exe=$(readlink "$_p/exe" 2>/dev/null) || continue
        case "$_exe" in
            "$_sp_dir"/*) kill "${_p#/proc/}" 2>/dev/null ;;
        esac
    done
}

# 把指向 $1 的 cron 条目删掉：旧的自动升级/日志回绕都指着旧脚本，
# 旧脚本没了 ⇒ cron 每天去跑一个不存在的文件（刷错误日志）。
remove_cron_entries_for() {
    _rc_dir=$1
    # vixie/debian 风格：/etc/cron.d/<名字> 一个文件就是一条
    # 按**行**过滤（不整文件删：那个文件里可能有别人的条目）。
    for _f in /etc/cron.d/*; do
        [ -f "$_f" ] || continue
        grep -q -F "$_rc_dir" "$_f" 2>/dev/null || continue
        log "removing the stale cron lines in $_f (they point at $_rc_dir)"
        if [ "$DRY_RUN" != 1 ]; then
            ensure_writable "$(dirname "$_f")"
            TMPC=$(tmpfile "$_f.stale.tmp")
            grep -v -F "$_rc_dir" "$_f" > "$TMPC" 2>/dev/null || : > "$TMPC"
            cat "$TMPC" > "$_f"
            rm -f "$TMPC"
        fi
    done
    # BusyBox 风格：每用户一个 crontab 文件，条目是文件里的一行
    for _f in /etc/cron/crontabs/* /etc/crontabs/* /var/spool/cron/crontabs/*; do
        [ -f "$_f" ] || continue
        grep -q -F "$_rc_dir" "$_f" 2>/dev/null || continue
        log "removing the stale cron lines in $_f (they point at $_rc_dir)"
        if [ "$DRY_RUN" != 1 ]; then
            ensure_writable "$(dirname "$_f")"
            TMPC=$(tmpfile "$_f.stale.tmp")
            grep -v -F "$_rc_dir" "$_f" > "$TMPC" 2>/dev/null || : > "$TMPC"
            cat "$TMPC" > "$_f"
            rm -f "$TMPC"
        fi
    done
}

# 旧 tea_home 里的模型配置挪到新的位置：那是**用户数据**，不能跟着旧目录
# 一起删（删了 agent 就没法用了）。新的位置已经有了就不覆盖。
migrate_legacy_config() {
    _ml_old=$1
    _ml_src="$_ml_old/tea_home"
    [ -d "$_ml_src" ] || return 0
    for _f in provider.yaml config.yaml; do
        [ -f "$_ml_src/$_f" ] || continue
        [ -f "$TEA_HOME_DIR/$_f" ] && continue
        log "keeping the old $_f (copied to $TEA_HOME_DIR)"
        prep_dir "$TEA_HOME_DIR"
        run cp -f "$_ml_src/$_f" "$TEA_HOME_DIR/$_f" || true
    done
}

# 停掉并删掉旧安装。
cleanup_legacy_install() {
    for _old in $LEGACY_PREFIXES; do
        [ -n "$_old" ] || continue
        [ "$_old" != "$PREFIX" ] || continue
        [ -d "$_old" ] || continue
        # 只认「装过 tea_a2」的目录：别把用户放在 /opt 下的别的东西删了
        [ -x "$_old/bin/a2" ] || [ -d "$_old/tea_home" ] || continue
        log "found an older installation at $_old -> removing it (this one installs into $PREFIX)"

        # 1) 先停旧服务。端口被占着的话新的起不来。
        #    用**旧的服务脚本**停（它认得自己的 pid 文件），脚本不在了就按
        #    可执行文件路径杀。
        if [ -x /etc/init.d/a2 ]; then
            run /etc/init.d/a2 stop || true
        fi
        stop_processes_under "$_old"
        sleep 1

        # 2) 旧的 cron 条目还指着旧脚本 ⇒ 删掉
        remove_cron_entries_for "$_old"

        # 3) 旧的 systemd 单元（这台机后来才没有 systemd 的情形）
        if [ -f /etc/systemd/system/a2.service ] && grep -q -F "$_old" /etc/systemd/system/a2.service 2>/dev/null; then
            log "removing the stale systemd unit a2.service (it points at $_old)"
            if [ "$DRY_RUN" != 1 ]; then
                have systemctl && run systemctl disable --now a2.service || true
                ensure_writable /etc/systemd/system
                rm -f /etc/systemd/system/a2.service
            fi
        fi

        # 4) 模型配置先挪走（用户数据）
        migrate_legacy_config "$_old"

        # 5) 删掉旧目录。只读根上要临时 remount rw（结尾统一恢复回去）。
        #    护栏：路径必须是我们认得的 tea_a2 安装目录（上面已经判过），
        #    且不能是空串/根目录 —— rm -rf 的代价太大，条件写死。
        log "removing the old installation directory $_old"
        if [ "$DRY_RUN" != 1 ]; then
            ensure_writable "$_old"
            rm -rf "$_old"
        fi
    done
}

# ------------------------------------------------------------ agent 参数 ----
TEA_HOME_DIR="$PREFIX/tea_home"
AGENT_ARGS="--host $HOST --port $PORT --tea-home $TEA_HOME_DIR"
SHOW_Q=""
if [ "$USE_MQTT" = 1 ]; then
    case "$SHOW_NAME" in
        *'"'*) die "--show_name must not contain a double quote" ;;
    esac
    case "$SHOW_NAME" in
        *"'"*) die "--show_name must not contain a single quote" ;;
    esac
    case "$SHOW_NAME" in
        *%*) die "--show_name must not contain '%' (systemd treats it as a specifier)" ;;
    esac
    # 单引号包起来：systemd 的 ExecStart 与 init.d 的 shell 都认它，
    # 描述里带空格也不会被拆成两个参数。
    SHOW_Q="'$SHOW_NAME'"
    AGENT_ARGS="$AGENT_ARGS --mqtt $BROKER --mqtt_user $MQTT_USER --mqtt_pass $MQTT_PASS"
    AGENT_ARGS="$AGENT_ARGS --mqtt_name $DEV_NAME --mqtt_show_name $SHOW_Q"
fi

log "tea_a2 $VERSION  ($ARCH_RAW)"
log "scope=$SCOPE  prefix=$PREFIX  port=$PORT  host=$HOST"

# 嵌入式设备升级：旧安装（在 /opt/tea_a2）要先停掉删掉，
# 否则旧进程占着端口，新的起不来。
if [ "$SCOPE" = "initd" ]; then
    cleanup_legacy_install
fi
[ "$USE_MQTT" = 1 ] && log "mqtt: $BROKER  name=$DEV_NAME  show_name=$SHOW_NAME"

# ------------------------------------------------------------ 装二进制 ----
prep_dir "$BIN_DIR"
prep_dir "$SCRIPT_DIR"
prep_dir "$TEA_HOME_DIR"
prep_dir "$PREFIX/logs"
if [ "$SCOPE" != "initd" ]; then
    prep_dir "$SERVICE_HOME/.tea_agent/logs"
    prep_dir "$SERVICE_HOME/.tea_agent/scripts"
fi

install_file() {
    src=$1; dst=$2; mode=$3
    [ -f "$src" ] || die "missing payload file $src"
    ensure_writable "$(dirname "$dst")"
    run cp -f "$src" "$dst.new" || die "cannot copy $src to $dst.new"
    run chmod "$mode" "$dst.new" || die "cannot chmod $dst.new"
    run mv -f "$dst.new" "$dst" || die "cannot move $dst.new to $dst"
}

log "installing binaries into $BIN_DIR"
install_file "$SRC/a2"                "$BIN_DIR/a2"                755
install_file "$SRC/a2_tunnel"         "$BIN_DIR/a2_tunnel"         755
install_file "$SRC/tea_agent.buildinfo" "$BIN_DIR/tea_agent.buildinfo" 644

# ------------------------------------------------------------ 服务文件 ----
INITD_SCRIPT="/etc/init.d/$UNIT_NAME"
if [ "$SCOPE" = "initd" ]; then
    UNIT_PATH="$UNIT_DIR/$UNIT_NAME"
    prep_dir "$UNIT_DIR"
    log "writing init.d script $UNIT_PATH"
    TMPC=$(tmpfile "$PREFIX/.a2.initd.tmp")
    prep_dir "$PREFIX"
    cat > "$TMPC" <<EOF
#!/bin/sh
### BEGIN INIT INFO
# Provides:          a2
# Required-Start:    \$network \$remote_fs
# Required-Stop:     \$network \$remote_fs
# Default-Start:     2 3 4 5
# Default-Stop:      0 1 6
# Short-Description: tea_a2 agent
### END INIT INFO
#
# Installed by linux_a2_install.run (tea_a2 $VERSION).

NAME=a2
DAEMON=$BIN_DIR/a2
PIDFILE=/var/run/a2.pid
LOGFILE=$LOG_FILE
HOST='$HOST'
PORT='$PORT'
# 有些嵌入式设备连 /root 都没有 ⇒ HOME 放安装前缀下（可写）
HOME='$SERVICE_HOME'
export HOME
MQTT_ENABLE=$USE_MQTT
MQTT_BROKER='$BROKER'
MQTT_USER='$MQTT_USER'
MQTT_PASS='$MQTT_PASS'
MQTT_NAME='$DEV_NAME'
SHOW_NAME=$SHOW_Q
TEA_HOME='$TEA_HOME_DIR'
# 开机时 rcS 跑到 S99a2 只是「开始」，网络（DHCP）常常还没就绪：
# a2 一起来就要连 provider / 注册 MQTT，早启会全失败 ⇒ 等一会儿再起。
# 单位秒，默认 10；/etc/default/a2 里写 START_DELAY=0 可关掉。
START_DELAY=\${START_DELAY:-10}

[ -x "\$DAEMON" ] || exit 5
[ -r /etc/default/\$NAME ] && . /etc/default/\$NAME

mkdir -p "\$(dirname "\$PIDFILE")" "\$(dirname "\$LOGFILE")"

start() {
    if [ -f "\$PIDFILE" ] && kill -0 "\$(cat "\$PIDFILE")" 2>/dev/null; then
        echo "\$NAME already running"
        return 0
    fi
    # 等网络：开机时 DHCP 往往还在跑，等它拿到地址再起 agent
    if [ "\${START_DELAY:-0}" -gt 0 ] 2>/dev/null; then
        echo "waiting \${START_DELAY}s for the network..."
        sleep "\$START_DELAY"
    fi
    # tea_home 显式指到安装前缀下（嵌入式设备的 $HOME 可能不可写）
    if [ "\$MQTT_ENABLE" = 1 ]; then
        set -- --host "\$HOST" --port "\$PORT" --tea-home "\$TEA_HOME" \\
            --mqtt "\$MQTT_BROKER" --mqtt_user "\$MQTT_USER" \\
            --mqtt_pass "\$MQTT_PASS" --mqtt_name "\$MQTT_NAME" \\
            --mqtt_show_name "\$SHOW_NAME"
    else
        set -- --host "\$HOST" --port "\$PORT" --tea-home "\$TEA_HOME"
    fi
    # 自己后台起并记 pid：BusyBox 的 start-stop-daemon 没有 --make-pidfile，
    # 各家选项不一样 ⇒ 不依赖它。
    "\$DAEMON" "\$@" >> "\$LOGFILE" 2>&1 &
    echo \$! > "\$PIDFILE"
    echo "\$NAME started"
}

stop() {
    if [ ! -f "\$PIDFILE" ]; then
        echo "\$NAME not running"
        return 0
    fi
    pid=\$(cat "\$PIDFILE")
    kill "\$pid" 2>/dev/null
    i=0
    while kill -0 "\$pid" 2>/dev/null && [ \$i -lt 30 ]; do
        sleep 1; i=\$((i+1))
    done
    kill -9 "\$pid" 2>/dev/null
    rm -f "\$PIDFILE"
    echo "\$NAME stopped"
}

case "\$1" in
    start)   start ;;
    stop)    stop ;;
    restart) stop; start ;;
    status)
        if [ -f "\$PIDFILE" ] && kill -0 "\$(cat "\$PIDFILE")" 2>/dev/null; then
            echo "\$NAME is running (pid \$(cat "\$PIDFILE"))"
            exit 0
        fi
        echo "\$NAME is not running"
        exit 3
        ;;
    *)
        echo "Usage: \$0 {start|stop|restart|status}" >&2
        exit 2
        ;;
esac
EOF
    place_file "$TMPC" "$UNIT_PATH" 700
    rm -f "$TMPC"

    if have update-rc.d; then
        log "enabling at boot (update-rc.d)"
        run update-rc.d "$UNIT_NAME" defaults
    elif have chkconfig; then
        log "enabling at boot (chkconfig)"
        run chkconfig --add "$UNIT_NAME"
    else
        log "note: no update-rc.d/chkconfig; enable at boot by hand"
    fi
    # 嵌入式设备（BusyBox init）开机跑的是 /etc/rcS.d/S* 软链，
    # update-rc.d 只管 rc2.d..rc6.d ⇒ 两种都得挂上。
    if [ -d /etc/rcS.d ]; then
        log "enabling at boot (/etc/rcS.d/S99$UNIT_NAME)"
        run ln -sf "../init.d/$UNIT_NAME" "/etc/rcS.d/S99$UNIT_NAME"
    fi
    # BusyBox 的 init（rk 那台设备）：/etc/init.d/rcS 自己遍历 /etc/init.d/S??*
    # 并执行它们 ⇒ 服务文件得叫 S?? 开头才会被开机跑起来。
    # 只有 S 前缀的软链（/etc/init.d/a2 自己不会被 rcS 挑中）。
    if [ -f /etc/init.d/rcS ] && [ ! -e "/etc/init.d/S99$UNIT_NAME" ]; then
        log "enabling at boot (/etc/init.d/S99$UNIT_NAME, BusyBox init runs S??*)"
        prep_dir /etc/init.d
        # 只读根上建软链也要先 remount（place_file 走的就是这条路）
        ensure_writable /etc/init.d
        run ln -sf "$UNIT_NAME" "/etc/init.d/S99$UNIT_NAME"
    fi
    log "starting $UNIT_NAME"
    # 装的时候网络是好的，用 START_DELAY=0 跳过开机那 10 秒的等待
    if [ "$DRY_RUN" = 1 ]; then
        echo "[dry-run] START_DELAY=0 $UNIT_PATH restart"
    else
        START_DELAY=0 "$UNIT_PATH" restart || true
    fi
else
    UNIT_PATH="$UNIT_DIR/$UNIT_NAME.service"
    TMPC=$(tmpfile "$PREFIX/.a2.unit.tmp")
    prep_dir "$UNIT_DIR"
    prep_dir "$PREFIX"
    log "writing systemd unit $UNIT_PATH ($SCOPE scope)"
    {
        echo "[Unit]"
        echo "Description=tea_a2 agent (MQTT control via $BROKER)"
        echo "Documentation=https://github.com/sunkwei/tea_a2"
        echo "After=network-online.target"
        echo "Wants=network-online.target"
        echo "# 断网时 MQTT 自己重连；不要让启动限流把单元卡在 failed"
        echo "StartLimitIntervalSec=0"
        echo ""
        echo "[Service]"
        echo "Type=simple"
        [ "$SCOPE" = "system" ] && echo "User=root"
        echo "Environment=HOME=$SERVICE_HOME"
        echo "Environment=LANG=zh_CN.UTF-8"
        echo "WorkingDirectory=$PREFIX"
        echo "ExecStart=$BIN_DIR/a2 $AGENT_ARGS"
        echo "Restart=on-failure"
        echo "RestartSec=5s"
        echo "# 停机时先让 agent 把正在跑的对话做完（agent 自己的上限 600s）"
        echo "TimeoutStopSec=660"
        echo "LimitNOFILE=65535"
        echo ""
        echo "[Install]"
        [ "$SCOPE" = "system" ] && echo "WantedBy=multi-user.target" || echo "WantedBy=default.target"
    } > "$TMPC"
    place_file "$TMPC" "$UNIT_PATH" 600   # 命令行里有 MQTT 口令，单元文件收口
    rm -f "$TMPC"

    if [ "$SCOPE" = "system" ]; then
        run systemctl daemon-reload
        run systemctl enable "$UNIT_NAME"
        log "restarting $UNIT_NAME"
        run systemctl restart "$UNIT_NAME"
    else
        export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}"
        run systemctl --user daemon-reload
        run systemctl --user enable "$UNIT_NAME"
        log "restarting $UNIT_NAME (user unit)"
        run systemctl --user restart "$UNIT_NAME"
        if have loginctl; then
            log "enabling linger so it starts at boot without a login"
            run loginctl enable-linger "$(id -un)" >/dev/null 2>&1 || \
                log "note: could not enable linger (ask an admin to run: loginctl enable-linger $(id -un))"
        fi
    fi
fi

# ------------------------------------------------------- 自动升级（可选） ----
if [ "$AUTO_UPGRADE" = 1 ] && ! have python3; then
    log "warning: --auto_upgrade needs python3 on the target (not found) - skipping the auto-upgrade setup"
    AUTO_UPGRADE=0
fi
if [ "$AUTO_UPGRADE" = 1 ]; then
    case "$SCOPE" in
        user) AUTO_LOG="$SERVICE_HOME/.tea_agent/logs/a2_auto_update.log" ;;
        initd) AUTO_LOG="$PREFIX/logs/a2_auto_update.log" ;;
        *)    AUTO_LOG="/var/log/a2_auto_update.log" ;;
    esac
    ensure_writable "$SCRIPT_DIR"
    log "installing the auto-upgrade machinery into $SCRIPT_DIR"
    install_file "$PAYLOAD/release_deploy.py"    "$SCRIPT_DIR/release_deploy.py"    644
    install_file "$PAYLOAD/a2_auto_update.sh"    "$SCRIPT_DIR/a2_auto_update.sh"    755

    if [ "$SCOPE" = "initd" ]; then
        AUTO_ENV_DIR="$SCRIPT_DIR"
    else
        AUTO_ENV_DIR="$SERVICE_HOME/.tea_agent/scripts"
    fi
    prep_dir "$AUTO_ENV_DIR"
    log "writing $AUTO_ENV_DIR/a_auto_update.env"
    TMPC=$(tmpfile "$AUTO_ENV_DIR/.a_auto_update.env.tmp")
    cat > "$TMPC" <<EOF
# Written by linux_a2_install.run (tea_a2 $VERSION).
SCOPE=$SCOPE
BIN_DIR=$BIN_DIR
SCHED_DIR=$PREFIX/sched
DEPLOY=$SCRIPT_DIR/release_deploy.py
A2_PORTS=$PORT
QUEUE_PORT=8283
COMPONENTS=agent,tunnel
UNITS="$UNIT_NAME"
LOG=$AUTO_LOG
IDLE_WAIT_SECS=1200
INITD_SCRIPT=$INITD_SCRIPT
EOF
    place_file "$TMPC" "$AUTO_ENV_DIR/a_auto_update.env" 644
    rm -f "$TMPC"

    if [ "$SCOPE" = "initd" ]; then
        # 没有 systemd => 用 cron 每天 01:07 跑一次（错开整点，免得和 systemd 那批撞一起）
        install_file "$PAYLOAD/a2_auto_update_initd.sh" "$SCRIPT_DIR/a2_auto_update_initd.sh" 755
        if have crond || have cron || [ -x /etc/init.d/cron ] || [ -x /etc/init.d/crond ]; then
            log "installing the cron entry (no systemd on this host)"
            # 每天北京时间 01:07 检查有没有新 release（与 systemd 那批错开 7 分钟）。
            install_cron_entry a2_auto_update "7 1 * * *" \
                "$SCRIPT_DIR/a2_auto_update_initd.sh >> $LOG_FILE 2>&1"
        else
            log "warning: no cron daemon on this host -> cron entry not installed"
            log "  run the auto-upgrade by hand: $SCRIPT_DIR/a2_auto_update_initd.sh"
        fi
    else
        AUTO_UNIT_DIR="$UNIT_DIR"
        log "installing the auto-upgrade timer in $AUTO_UNIT_DIR"
        {
            echo "[Unit]"
            echo "Description=Daily self-update of tea_a2 / a2_tunnel from the latest GitHub release"
            echo "Documentation=file://$SCRIPT_DIR/release_deploy.py"
            echo "After=network-online.target"
            echo ""
            echo "[Service]"
            echo "Type=oneshot"
            echo "ExecStart=$SCRIPT_DIR/a2_auto_update.sh"
            echo "# system 单元里 systemd 不设 HOME；脚本用它找 env 文件与默认路径。"
            echo "Environment=HOME=$SERVICE_HOME"
            echo "# 某些设备 locale 是 POSIX/ASCII：没有它，部署脚本的中文输出会 UnicodeEncodeError。"
            echo "Environment=PYTHONIOENCODING=utf-8"
            echo "TimeoutStartSec=3600"
        } > "$AUTO_UNIT_DIR/a2_auto_update.service.new"
        {
            echo "[Unit]"
            echo "Description=Check every day at 01:00 Beijing time whether a newer tea_a2 release is out"
            echo ""
            echo "[Timer]"
            echo "# 时区写死在表达式里：宿主机时区是什么都等于北京 01:00。"
            echo "OnCalendar=*-*-* 01:00:00 Asia/Shanghai"
            echo "RandomizedDelaySec=300"
            echo "# 关机错过了就补跑。"
            echo "Persistent=true"
            echo "AccuracySec=1min"
            echo "Unit=a2_auto_update.service"
            echo ""
            echo "[Install]"
            echo "WantedBy=timers.target"
        } > "$AUTO_UNIT_DIR/a2_auto_update.timer.new"
        run chmod 644 "$AUTO_UNIT_DIR/a2_auto_update.service.new" "$AUTO_UNIT_DIR/a2_auto_update.timer.new"
        run mv -f "$AUTO_UNIT_DIR/a2_auto_update.service.new" "$AUTO_UNIT_DIR/a2_auto_update.service"
        run mv -f "$AUTO_UNIT_DIR/a2_auto_update.timer.new" "$AUTO_UNIT_DIR/a2_auto_update.timer"
        if [ "$SCOPE" = "system" ]; then
            run systemctl daemon-reload
            run systemctl enable --now a2_auto_update.timer
            run systemctl list-timers a2_auto_update.timer --no-pager
        else
            export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}"
            run systemctl --user daemon-reload
            run systemctl --user enable --now a2_auto_update.timer
            run systemctl --user list-timers a2_auto_update.timer --no-pager
        fi
    fi
fi

# ------------------------------------------------------- 日志回绕（systemd） ----
# 装在机器上的日志**没有上限**：
#   * init.d 的重定向（$LOG_FILE，>> 追加）与自动升级的日志都只长不缩；
#   * systemd 的 append: 更不能靠改名来轮转——systemd 攥着那个 fd，改了名
#     它还往老 inode 写，新名字会一直是空的。
# 所以回绕是「**复制 + 截断**」：文件的名字与 inode 都不变，写日志的进程
# 一点不用管（脚本：scripts/a2_log_rotate.sh）。
#
# 装法跟着 scope 走：
#   system -> /etc/systemd/system/a2_log_rotate.{service,timer}
#   user   -> ~/.config/systemd/user/a2_log_rotate.{service,timer}
#   initd  -> /etc/cron.d/a2_log_rotate（没有 systemd 的机器）
ROTATE_SCRIPT="$SCRIPT_DIR/a2_log_rotate.sh"
log "installing the log rotation into $SCRIPT_DIR"
install_file "$PAYLOAD/a2_log_rotate.sh" "$ROTATE_SCRIPT" 755

case "$SCOPE" in
    user)  ROT_DIRS="$PREFIX/logs:$SERVICE_HOME/.tea_agent/logs"
            ROT_FILES="" ;;
    initd) ROT_DIRS="$PREFIX/logs"
            ROT_FILES="" ;;
    *)     ROT_DIRS="$PREFIX/logs"
            # /var/log 放的是整个系统的日志 ⇒ 只能点名回绕，不能整个目录扫。
            ROT_FILES="/var/log/a2_auto_update.log" ;;
esac

if [ "$SCOPE" = "initd" ]; then
    if have crond || have cron || [ -x /etc/init.d/cron ] || [ -x /etc/init.d/crond ]; then
        log "installing the log rotation cron entry (no systemd on this host)"
        # 每小时回绕一次日志（复制 + 截断：文件名与 inode 都不变）。
        install_cron_entry a2_log_rotate "7 * * * *" \
            "TEA_LOG_DIR=$ROT_DIRS TEA_LOG_FILES=$ROT_FILES $ROTATE_SCRIPT >> $PREFIX/logs/a2_log_rotate.log 2>&1"
    else
        log "warning: no cron daemon on this host -> the log rotation cron entry is not installed"
        log "  run it by hand: $ROTATE_SCRIPT"
    fi
else
    ROT_UNIT_DIR="$UNIT_DIR"
    log "writing the log rotation units in $ROT_UNIT_DIR"
    TMPC=$(tmpfile "$ROT_UNIT_DIR/.a2_log_rotate.service.tmp")
    {
        echo "[Unit]"
        echo "Description=Rotate the a2 logs that are written into files"
        echo "Documentation=https://github.com/sunkwei/tea_a2"
        echo ""
        echo "[Service]"
        echo "Type=oneshot"
        echo "# The rotation is a copy + truncate: the file keeps its name and its"
        echo "# inode, so the process that writes into it (systemd holds the fd)"
        echo "# goes on writing into the same file."
        echo "ExecStart=$ROTATE_SCRIPT"
        echo "Environment=HOME=$SERVICE_HOME"
        echo "Environment=TEA_LOG_DIR=$ROT_DIRS"
        echo "Environment=TEA_LOG_FILES=$ROT_FILES"
        echo "TimeoutStartSec=300"
    } > "$TMPC"
    place_file "$TMPC" "$ROT_UNIT_DIR/a2_log_rotate.service" 644
    rm -f "$TMPC"

    TMPC=$(tmpfile "$ROT_UNIT_DIR/.a2_log_rotate.timer.tmp")
    {
        echo "[Unit]"
        echo "Description=Check every hour whether the a2 logs have to be rotated"
        echo ""
        echo "[Timer]"
        echo "OnCalendar=*-*-* *:07:00"
        echo "# 关机错过了就补跑。"
        echo "Persistent=true"
        echo "AccuracySec=1min"
        echo "Unit=a2_log_rotate.service"
        echo ""
        echo "[Install]"
        echo "WantedBy=timers.target"
    } > "$TMPC"
    place_file "$TMPC" "$ROT_UNIT_DIR/a2_log_rotate.timer" 644
    rm -f "$TMPC"

    if [ "$SCOPE" = "system" ]; then
        run systemctl daemon-reload
        run systemctl enable --now a2_log_rotate.timer
        run systemctl list-timers a2_log_rotate.timer --no-pager
    else
        export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}"
        run systemctl --user daemon-reload
        run systemctl --user enable --now a2_log_rotate.timer
        run systemctl --user list-timers a2_log_rotate.timer --no-pager
    fi
fi

# ------------------------------------------------------------ 收尾输出 ----
# 嵌入式设备的根分区出厂就是只读；我们为了写服务文件 remount 过 ⇒ 装完恢复回去，
# 免得把「只读根」这个安全姿态留在那儿。
for _mp in $REMOUNTED_MPS; do
    if mount -o remount,ro "$_mp" 2>/dev/null; then
        log "restored $_mp to read-only"
    else
        log "note: could not restore $_mp to read-only"
    fi
done
REMOUNTED_MPS=""

log "installed tea_a2 $VERSION"
log "  binaries : $BIN_DIR/{a2,a2_tunnel,tea_agent.buildinfo}"
log "  rotation : $ROTATE_SCRIPT (systemd: a2_log_rotate.timer / initd: /etc/cron.d/a2_log_rotate)"
if [ "$SCOPE" = "initd" ]; then
    log "  service  : /etc/init.d/a2  (start|stop|restart|status)"
    log "  log      : $LOG_FILE"
else
    log "  service  : $UNIT_PATH  ($SCOPE scope)"
    case "$SCOPE" in
        system) log "  logs     : journalctl -u $UNIT_NAME -f" ;;
        user)   log "  logs     : journalctl --user -u $UNIT_NAME -f" ;;
        *)      log "  logs     : $LOG_FILE" ;;
    esac
fi
[ "$USE_MQTT" = 1 ] && log "  mqtt     : $BROKER (name=$DEV_NAME)"

# 按字节数截断一段文本（BusyBox 没有 head -c；cut -c 按字节切会切坏 UTF-8）
clip() {
    dd bs=1 count="$1" 2>/dev/null
}

# 健康检查：起来了吗、注册名是什么
if [ "$DRY_RUN" != 1 ] && { have curl || have wget; }; then
    fetch() {
        if have curl; then
            curl -s -m 3 "$1" 2>/dev/null
        else
            wget -q -T 3 -O - "$1" 2>/dev/null
        fi
    }
    i=0
    while [ $i -lt 10 ]; do
        H=$(fetch "http://127.0.0.1:$PORT/api/health")
        [ -n "$H" ] && break
        i=$((i+1)); sleep 1
    done
    if [ -n "$H" ]; then
        printf '%s' "$H" | clip 400; echo
        if [ "$USE_MQTT" = 1 ]; then
            S=$(fetch "http://127.0.0.1:$PORT/api/status")
            printf '%s' "$S" | clip 600; echo
        fi
    else
        log "warning: agent did not answer on 127.0.0.1:$PORT yet; check the logs"
    fi
fi

exit 0
