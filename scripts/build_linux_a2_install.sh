#!/bin/bash
# 打包 linux_a2_install.run（makeself 自解压安装包）。
#
#   scripts/build_linux_a2_install.sh [release.zip] [安装默认参数…]
#
# 后面那些参数是**安装时的默认参数**，会被烘进包里（makeself 的 scriptargs）：
# 现场直接 `./linux_a2_install.run` 就等于带了它们，不必再敲一遍中文描述
# （BusyBox 的串口/telnet 上敲中文很麻烦）。运行时再给的参数排在后面、**覆盖**它们。
#
#   scripts/build_linux_a2_install.sh                          # 通用包，什么都不烘
#   scripts/build_linux_a2_install.sh release/tea_a2-1.13.7.zip \
#       --mqtt --name shuangliu --show_name "成都/双流中学"   # 设备专用包
#
# 能烘的是 install.sh 认的那几个：--auto_upgrade / --mqtt / --name / --show_name /
# --host / --port。别的参数 install.sh 也不认，这里直接拒掉。
#
# 包里有什么：
#   install.sh                    安装脚本（makeself 的启动脚本）
#   payload/linux_x86_64/         a2 + a2_tunnel + tea_agent.buildinfo
#   payload/linux_aarch64/        同上（arm64）
#   payload/release_deploy.py     自动升级用的部署脚本（与现场同款）
#   payload/a2_auto_update.sh     自动升级包装脚本（systemd 那套）
#   payload/a2_auto_update_initd.sh  自动升级包装脚本（无 systemd 的机器用 cron）
#   payload/a2_log_rotate.sh      日志回绕脚本（systemd 的 append: 与 init.d 的
#                                 重定向日志都没有上限，得有人定期回绕）
#   payload/SHA256SUMS.txt        payload 自校验
#
# 两个必要的机制处理（都踩过）：
#   1) makeself 自己会拒收未知 flag（Unrecognized flag）⇒ 换成打过补丁的
#      header，把不认识的 flag 直接透传给安装脚本。
#   2) 启动脚本在包内要写 "./install.sh"（相对当前目录）⇒ 否则
#      eval: install.sh: not found。
set -eu

HERE=$(cd -- "$(dirname -- "$0")" && pwd)
# 这个脚本在仓库的 scripts/ 下 ⇒ 仓库根在上面一层。
REPO=$(cd -- "$HERE/.." && pwd)
# 安装器本体（install.sh 与它的两个帮手）不在 scripts/ 下，在 installer/ 里。
INSTALLER_DIR="$REPO/installer/linux_a2_install"
OUT_DIR="${OUT_DIR:-$REPO/release}"
OUT="$OUT_DIR/linux_a2_install.run"

# ---- 0) 参数：一个发布包 + 可选的「安装默认参数」------------------------
# 烘进包的参数走 makeself 的 scriptargs（跑包时先于用户参数展开，所以能被覆盖）。
# ⚠️ 值必须**按 eval 口径预加引号**：header 里是
#      eval "\"\$script\" \$scriptargs \"\\\$@\""
#    ⇒ 整个 scriptargs 会被 shell 再解释一遍。中文描述带空格时不加引号会被拆成
#    两个参数（install.sh 只吃下一个，剩下那个当 unknown flag 直接退出）。
#    所以这里拼成**一个** argv 元素交给 makeself（它 SCRIPTARGS="$*"，单个元素
#    原样保留，连两个连续空格都不丢）。
ZIP=""
BAKED=""
WANT_MQTT=0; HAVE_NAME=0; HAVE_SHOW=0
bake() {   # $1=flag  $2=值
    case "$2" in
        *"'"*)
            echo "!! $1 的值里不能有单引号（makeself 会把 scriptargs 再解释一遍，单引号会把它拆开）：$2" >&2
            exit 2 ;;
        *'\'*|*'$'*|*'`'*)
            echo "!! $1 的值里不能有 \$ 反引号 反斜杠（同一原因：会被再解释一次）：$2" >&2
            exit 2 ;;
    esac
    BAKED="$BAKED $1 '$2'"
}
while [ $# -gt 0 ]; do
    case "$1" in
        --auto_upgrade)
            BAKED="$BAKED $1"; shift ;;
        --mqtt)
            WANT_MQTT=1; BAKED="$BAKED $1"; shift ;;
        --name|--show_name|--host|--port)
            [ $# -ge 2 ] || { echo "!! $1 需要一个值" >&2; exit 2; }
            case "$1" in
                --name)      HAVE_NAME=1 ;;
                --show_name) HAVE_SHOW=1 ;;
            esac
            bake "$1" "$2"; shift 2 ;;
        --name=*|--show_name=*|--host=*|--port=*)
            case "${1%%=*}" in
                --name)      HAVE_NAME=1 ;;
                --show_name) HAVE_SHOW=1 ;;
            esac
            bake "${1%%=*}" "${1#*=}"; shift ;;
        -*)
            echo "!! 不认识的打包参数：$1" >&2
            echo "   能烘进包里的只有：--auto_upgrade --mqtt --name --show_name --host --port" >&2
            exit 2 ;;
        *)
            [ -z "$ZIP" ] || { echo "!! 多给了一个参数：$1（发布包只能给一个）" >&2; exit 2; }
            ZIP="$1"; shift ;;
    esac
done

# 打包期就说清楚：install.sh 只在 --mqtt 时才用 --name / --show_name
if [ "$WANT_MQTT" = 0 ] && { [ "$HAVE_NAME" = 1 ] || [ "$HAVE_SHOW" = 1 ]; }; then
    echo "!! 给了 --name/--show_name 却没给 --mqtt：安装时这两个参数会被忽略" >&2
    echo "   （install.sh 只在 --mqtt 时才把 --mqtt_name/--mqtt_show_name 传给 agent）" >&2
    exit 2
fi
if [ "$WANT_MQTT" = 1 ] && { [ "$HAVE_NAME" = 0 ] || [ "$HAVE_SHOW" = 0 ]; }; then
    echo "!! --mqtt 需要同时给 --name 与 --show_name（否则现场 install.sh 会拒绝安装）" >&2
    exit 2
fi

if [ -z "$ZIP" ]; then
    ZIP=$(ls -1t "$REPO"/release/tea_a2-*.zip 2>/dev/null | head -1 || true)
fi
[ -n "$ZIP" ] && [ -f "$ZIP" ] || { echo "找不到发布包（release/tea_a2-*.zip），请先打包" >&2; exit 1; }
echo "== 用发布包 $ZIP =="

STAGE=$(mktemp -d)
trap 'rm -rf "$STAGE"' EXIT
mkdir -p "$STAGE/payload"

# ---- 1) 从发布包里取两个平台的二进制 ----
unzip -q -o "$ZIP" -d "$STAGE/unz"
for arch in linux_x86_64 linux_aarch64; do
    src="$STAGE/unz/$arch"
    [ -d "$src" ] || { echo "包里没有 $arch" >&2; exit 1; }
    mkdir -p "$STAGE/payload/$arch"
    # 包里的 agent 叫 tea_a2，现场装成 a2（单元名也是 a2；release_deploy 的
    # detect_agent_name 看到目录里有 a2 就一直沿用这个名字）
    install -m 755 "$src/tea_a2"      "$STAGE/payload/$arch/a2"
    install -m 755 "$src/a2_tunnel"   "$STAGE/payload/$arch/a2_tunnel"
    install -m 644 "$STAGE/unz/tea_agent.buildinfo" "$STAGE/payload/$arch/tea_agent.buildinfo"
done

# ---- 2) 自动升级那套 ----
install -m 644 "$REPO/sched/release_deploy.py" "$STAGE/payload/release_deploy.py"
install -m 755 "$REPO/scripts/a2_auto_update.sh"     "$STAGE/payload/a2_auto_update.sh"
install -m 755 "$INSTALLER_DIR/a2_auto_update_initd.sh"       "$STAGE/payload/a2_auto_update_initd.sh"

# ---- 2.5) 日志回绕那套 ----
# 装在机器上的日志没有上限：init.d 的重定向与 systemd 的 append: 都只长不缩。
# 回绕脚本进包（仓库里那一份，install.sh 装它并把定时单元一起装上）。
install -m 755 "$REPO/scripts/a2_log_rotate.sh"      "$STAGE/payload/a2_log_rotate.sh"

# ---- 3) 安装脚本 ----
install -m 755 "$INSTALLER_DIR/install.sh" "$STAGE/install.sh"

# ---- 4) payload 自校验清单 ----
# 清单不能把自己算进去（写清单时它还在被写）⇒ 排除掉
( cd "$STAGE/payload" && find . -type f ! -name SHA256SUMS.txt | sed 's|^\./||' | sort | xargs sha256sum > SHA256SUMS.txt )
echo "== payload 文件（$(wc -l < "$STAGE/payload/SHA256SUMS.txt") 个）==="
sed 's/^/   /' "$STAGE/payload/SHA256SUMS.txt"

# ---- 5) 给 makeself 配一份打过补丁的 header ----
#     不认识的 flag（--auto_upgrade/--mqtt/--name/--show_name/--host/--port/...）
#     不再报错退出，而是留给安装脚本（$@ 原样传下去）。
HDR=$(mktemp)
trap 'rm -rf "$STAGE" "$HDR"' EXIT
MS_HDR=""
for cand in /usr/share/makeself/makeself-header.sh /usr/local/share/makeself/makeself-header.sh; do
    [ -f "$cand" ] && { MS_HDR="$cand"; break; }
done
[ -n "$MS_HDR" ] || { echo "找不到 makeself 的 header（/usr/share/makeself/makeself-header.sh）" >&2; exit 1; }
cp "$MS_HDR" "$HDR"
python3 "$INSTALLER_DIR/patch_header.py" "$HDR"

# ---- 5.5) 删掉中间产物 ----
# $STAGE 整个目录会交给 makeself 打包，而 $STAGE/unz 是「解 zip 的中间产物」
# （含 win 版 exe、a2_broker、docs、provider.yaml.sample 等一堆用不上的东西）
# ⇒ 之前打出来的包白白大一倍还带着不该带的文件。payload 已经拷好，删掉即可。
rm -rf "$STAGE/unz"
echo "== 待打包内容 =="
find "$STAGE" -type f | sed "s|^$STAGE|  |" | sort

# ---- 6) 打自解压包 ----
mkdir -p "$OUT_DIR"
MAKESHELL=""
for cand in makeself.sh makeself /usr/bin/makeself /usr/local/bin/makeself; do
    if command -v "$cand" >/dev/null 2>&1; then MAKESHELL="$cand"; break; fi
done
[ -n "$MAKESHELL" ] || { echo "找不到 makeself" >&2; exit 1; }
# 烘了参数就把它作为**一个** argv 元素接在 ./install.sh 后面（makeself 的
# scriptargs）。整个 BAKED 已经是「预加引号」的字符串，不要再拆开。
if [ -n "$BAKED" ]; then
    echo "== 烘进安装包的默认参数：$BAKED"
    echo "   （现场直接跑 ./install.sh 的等价物就是这些；运行时再给的参数覆盖它们）"
    "$MAKESHELL" --gzip --header "$HDR" "$STAGE" "$OUT" \
        "tea_a2 installer (agent + sidecar, x86_64 & arm64)" ./install.sh "$BAKED"
else
    "$MAKESHELL" --gzip --header "$HDR" "$STAGE" "$OUT" \
        "tea_a2 installer (agent + sidecar, x86_64 & arm64)" ./install.sh
fi
chmod +x "$OUT"
echo
echo "== 打好：$OUT =="
ls -la "$OUT"
sha256sum "$OUT"
