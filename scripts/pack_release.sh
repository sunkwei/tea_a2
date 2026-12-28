#!/bin/bash
# Build the release zip for a version.
#
#   scripts/pack_release.sh 2.0.1
#
# **这个脚本在仓库里**（2026-12-24 起）：以前每台发版机器各有一份
# （.tea_agent_run/scripts/pack_release.sh），改一处别的机器就不知道 ⇒
# 现在跟其它构建脚本一样进 git，跟着代码一起评审、一起改。
#
# **One zip for everything** (2026-11-10): the a2 binary and the tunnel
# sidecar travel together, sorted into one directory per platform:
#
#   tea_a2-2.0.1.zip
#     linux_aarch64/tea_a2        linux_aarch64/a2_broker
#     linux_x86_64/tea_a2         linux_x86_64/a2_broker
#     win_x86_64/tea_a2.exe       win_x86_64/a2_broker.exe
#   （2.0 起隧道已并入 tea_a2，不再有独立的 a2_tunnel 二进制）
#     docs/ sched/ scripts/ ...  (the platform-independent part, at the root)
#
# The broker is in the platform directories too (2026-11-11): it may run on
# any of them - the VPS, a customer's own server, a device - so it has to be
# built for every platform, not just for the one the release machine is.
#
# The rules this script enforces (they are the ones that bit us):
#   * the zip is made **in a staging directory**, so the entries carry no
#     path prefix;
#   * the binaries are stripped **in the staging copy** - the ones in
#     build*/ stay unstripped and debuggable;
#   * **the Linux binaries must be statically linked** (2026-11-16): a
#     dynamically linked build dies on an older host before it can print
#     anything - "version `GLIBC_2.34' not found" and friends (that is what
#     the customer hit on Ubuntu 20.04 / glibc 2.31). So linux_x86_64 comes
#     from the `posix-static` build (build-static/) and linux_aarch64 from
#     the cross build (already static); the script checks both with readelf
#     before zipping, because "the build directory happened to be the static
#     one" is exactly the kind of thing that silently stops being true;
#   * __pycache__ is removed before zipping (a .pyc in the package is litter);
#   * the **whole** sched/ and scripts/ directories go into the package, and
#     the script checks afterwards that not one file was left behind. The
#     package used to carry a hand-written list of modules, and a module
#     missing from that list was an ImportError on the user's machine
#     (0.17.4 shipped without triggers.py). A directory cannot be mis-listed;
#   * after zipping, release/ must hold **exactly one file** (the zip). The
#     last run left stray copies of the staging directory there, and
#     `git add release/` would have committed them;
#   * the buildinfo inside the package must name the commit that is being
#     released - build it from a clean tree, or it says "-dirty".
set -euo pipefail

VER=${1:?用法: pack_release.sh <版本号>}
REPO=$(cd "$(dirname "$0")/.." && pwd)
STAGE=$(mktemp -d "/tmp/relstage-$VER-XXXXXX")
AARCH64_STRIP=/opt/arm-gnu-toolchain-11.3.rel1-x86_64-aarch64-none-linux-gnu/bin/aarch64-none-linux-gnu-strip
# Linux x86_64：**静态**构建（TEA_AGENT_STATIC_LIBC=ON，见 CMakePresets.json
# 的 posix-static preset）。动态链接的那个只能跑在 glibc 不比构建机老的机器上。
X86_BUILD="$REPO/build-static"

echo "暂存目录：$STAGE"
mkdir -p "$STAGE/docs"

# ---- 内容（平台无关的那部分，放在根目录）--------------------------------
cp "$REPO/docs/tea_a2_manual.md" "$STAGE/docs/"
# 运维手册也要在包里：拿到包的人第一件事就是照着它做。
# 手册里嵌了两张图（整体结构 + MQTT 召唤流程），图和 dot 源一起进包，
# 否则 markdown 里的相对链接就是断的。
cp "$REPO/docs/ops_manual.md" "$STAGE/docs/"
mkdir -p "$STAGE/docs/images/tunnel"
cp "$REPO/docs/images/tunnel/ops_tunnel_topology.dot" \
   "$REPO/docs/images/tunnel/ops_tunnel_topology.png" \
   "$REPO/docs/images/tunnel/ops_tunnel_wake.dot" \
   "$REPO/docs/images/tunnel/ops_tunnel_wake.png" \
   "$STAGE/docs/images/tunnel/"
# 隧道（侧载）的说明也一起走：隧道二进制就在这个包里，说明不能不在
cp "$REPO/docs/tunnel.md" "$STAGE/docs/"
# 两个配置手册：broker（公网上那台）和侧载（设备上/外面那台）。
# 拿到包的人要照着它们把隧道架起来，所以它们必须在包里。
cp "$REPO/docs/tunnel_broker_manual.md" "$STAGE/docs/"
cp "$REPO/docs/tunnel_sidecar_manual.md" "$STAGE/docs/"
# 跨设备的手册（1.10.0 起）：另一台 a2 怎么驱动、?s= 怎么用、X-A2-Chain 防环。
# 运维手册与 api.md 都引用它，包里的手册不该有死链接。
cp "$REPO/docs/peer.md" "$STAGE/docs/"
# MQTT 控制通道的设计说明：运维手册里引用了它，包里的手册不该有死链接。
cp "$REPO/docs/mqtt_control.md" "$STAGE/docs/"
# 多 agent 并发的手册：这一版的新功能，用到它的人照着它装扩展模块。
cp "$REPO/docs/multi_agent.md" "$STAGE/docs/"
# 四层记忆的设计与完成度评估（1.9.0 起）：记忆是这个版本最值钱的东西，
# 设计说明与回归报告得跟着包走，别让人只拿到一个名词。
cp "$REPO/docs/memory-design.md" "$REPO/docs/memory-test-report.md" "$STAGE/docs/"
# C++ 精简的需求与取舍（1.12.7 起）：这一版主体是零语义的代码精简，
# 文档说清「拆了什么、怎么保证行为没变、指标怎么量的」——
# 拿到包的人得能自己核对，所以它随包走。
cp "$REPO/docs/code-slimming.md" "$STAGE/docs/"
# 《用 tea_a2 tunnel 搭一条 SSH 隧道》：照着做的四步手册（mqtt_cli list → wake →
# tea_a2 tunnel client → ssh -p 9931），带四张实机截图（Windows 运维机上的真终端）。
# 图必须一起进包，否则 markdown 里的相对链接就是断的。
cp "$REPO/docs/tea_a2搭建ssh隧道.md" "$STAGE/docs/"
mkdir -p "$STAGE/docs/images/tunnel/ssh"
cp "$REPO/docs/images/tunnel/ssh/"*.png "$STAGE/docs/images/tunnel/ssh/"
# 运维同事写的那份《如何使用 a2 隧道》（docx，带图）：他补充修改过，
# 隧道怎么用就以这份为准。markdown 那份是给开发看的。
if [ -f "$REPO/docs/如何使用a2隧道.docx" ]; then
    cp "$REPO/docs/如何使用a2隧道.docx" "$STAGE/docs/"
else
    echo "!! 少了 docs/如何使用a2隧道.docx（运维同事那份隧道手册）" >&2
    exit 1
fi

# 模型怎么配：模板 + 一份给人看的说明，**放包的根目录**（解包就能看见）。
# 配好以后放到 ~/.tea_agent/provider.yaml。
cp "$REPO/docs/provider.yaml.sample" "$STAGE/"
cp "$REPO/docs/如何配置模型.txt" "$STAGE/"

# tools/ 里只有两样东西进包：
#   * workspace_bundle.py —— 工作区包的命令行工具（docs/api.md 与发版说明都提到它，
#     「设备上还没升级到带接口的版本时用它」）；
#   * tunnel_probe/ —— 现场打洞测试的探针（docs/tunnel.md、docs/tunnel_broker_manual.md
#     都引用它；它自己就是一个纯标准库的 nat_probe.py）。
# 其余（mock_llm_server.mjs、appstub/、host_embed/ …）是开发用的，不进包。
mkdir -p "$STAGE/tools"
cp "$REPO/tools/workspace_bundle.py" "$STAGE/tools/"
cp -R "$REPO/tools/tunnel_probe" "$STAGE/tools/tunnel_probe"
find "$STAGE/tools" -name "__pycache__" -prune -exec rm -rf {} + 2>/dev/null || true

# sched/ 与 scripts/ **整个**进包，目录名跟仓库里一样。
#
# 以前包里的 tasks/ 是一份手写清单（task_server.py、triggers.py、plans.py……），
# 少一个模块就是终端用户那边一次 ImportError —— 0.17.4 的包就少了 triggers.py。
# 现在没有清单了：整个目录进去，目录名也跟仓库一致，于是 systemd 单元
# （scripts/a2_task.service 里写的是 <路径>/sched/task_server.py）对着解包后的
# 目录直接能用。
cp -R "$REPO/sched" "$STAGE/sched"
cp -R "$REPO/scripts" "$STAGE/scripts"

# games/ 也整个进包：里面是纯 Python 的两个小应用（消息聚合广场、多 agent
# 贪吃蛇对抗），**scripts/a2_plaza.service 这个单元指向
# games/plaza/plaza.py** —— 游戏目录不进包，包里那个单元就指向一个不存在的
# 文件，装完 systemd 直接起不来。所以 games/ 与 sched/ 一样整个进去。
cp -R "$REPO/games" "$STAGE/games"

cp "$X86_BUILD/bin/tea_agent.buildinfo" "$STAGE/"

# ---- 内容（三个平台目录）----------------------------------------------
# 每个目录里是那台机器要用的二进制：tea_a2（含隧道）+ a2_broker。
# 文件名**不带版本号**：目录名已经说明了平台，版本在包名和 buildinfo 里，
# 脚本要取文件的时候不用猜名字。
mkdir -p "$STAGE/linux_aarch64" "$STAGE/linux_x86_64" "$STAGE/win_x86_64"

cp "$REPO/build-arm64/bin/tea_agent"     "$STAGE/linux_aarch64/tea_a2"
cp "$REPO/build-arm64/bin/a2_broker"     "$STAGE/linux_aarch64/a2_broker"

# x86_64 = 静态构建（build-static/，preset posix-static）。
# 客户的老服务器（Ubuntu 20.04 / glibc 2.31）跑动态链接的 a2 会在启动前就报
# "version `GLIBC_2.34' not found" → 这个包里必须是静态的。
cp "$X86_BUILD/bin/tea_agent"           "$STAGE/linux_x86_64/tea_a2"
cp "$X86_BUILD/bin/a2_broker"           "$STAGE/linux_x86_64/a2_broker"

cp "$REPO/build-win64/bin/tea_agent.exe" "$STAGE/win_x86_64/tea_a2.exe"
cp "$REPO/build-win64/bin/a2_broker.exe" "$STAGE/win_x86_64/a2_broker.exe"

# ---- strip（只动暂存副本）----------------------------------------------
strip "$STAGE/linux_x86_64/tea_a2" "$STAGE/linux_x86_64/a2_broker"
"$AARCH64_STRIP" "$STAGE/linux_aarch64/tea_a2" "$STAGE/linux_aarch64/a2_broker"
x86_64-w64-mingw32-strip "$STAGE/win_x86_64/tea_a2.exe" "$STAGE/win_x86_64/a2_broker.exe"

# ---- 自检：Linux 的四个 ELF 必须是静态链接的 ----------------------------
# 客户那边跑动态链接的二进制，第一句输出就是
#   a2: /lib/x86_64-linux-gnu/libstdc++.so.6: version `GLIBCXX_3.4.29' not found
#   a2: /lib/x86_64-linux-gnu/libc.so.6: version `GLIBC_2.34' not found
# 然后就退出了——连一句有用的错误都来不及打印。静态链接是这个包必须满足的
# 条件，所以在这里查一遍：readelf -d 里出现 NEEDED 就是动态链接的。
for f in linux_x86_64/tea_a2 linux_x86_64/a2_broker \
         linux_aarch64/tea_a2 linux_aarch64/a2_broker; do
    if readelf -d "$STAGE/$f" 2>/dev/null | grep -q "NEEDED"; then
        echo "!! $f 是动态链接的（readelf -d 里有 NEEDED）——不能发出去：" >&2
        readelf -d "$STAGE/$f" | grep "NEEDED" >&2
        exit 1
    fi
done
echo "（Linux 的四个二进制都是静态 ELF）"

# ---- 自检：Windows 的两个 exe 不得导入 Win8+ 的 API ------------------------
# 客户有一台 Windows 7 的机器。Win8 才有的 API（CreateFile2 那些）是**静态
# 导入**：加载器在进程启动时就报「找不到入口点」，整个 exe 起不来，跟用哪个
# 角色无关。所以这里逐个查导入表——发出去的包必须能在 Win7 上启动。
WIN64_OBJDUMP=${WIN64_OBJDUMP:-x86_64-w64-mingw32-objdump}
WIN8_PLUS_APIS="CreateFile2 CreateFileMappingFromApp MapViewOfFileFromApp UnmapViewOfFile2 InitializeCriticalSectionEx GetSystemTimePreciseAsFileTime SetFileInformationByHandle CreatePseudoConsole ClosePseudoConsole ResizePseudoConsole GetDpiForWindow GetDpiForSystem SetThreadDescription SetProcessDpiAwareness GetDpiForMonitor"
if command -v "$WIN64_OBJDUMP" >/dev/null 2>&1; then
    for f in win_x86_64/tea_a2.exe win_x86_64/a2_broker.exe; do
        imports=$("$WIN64_OBJDUMP" -p "$STAGE/$f" 2>/dev/null \
                  | sed -n '/The Import Tables/,/The Function Table/p' \
                  | awk '{print $NF}')
        bad=""
        for api in $WIN8_PLUS_APIS; do
            case "$imports" in *\b$api\b*) bad="$bad $api";; esac
        done
        if [ -n "$bad" ]; then
            echo "!! $f 导入了 Win8+ 的 API（$bad）——它在 Windows 7 上起不来：" >&2
            exit 1
        fi
    done
    echo "（Windows 的两个 exe 都没有 Win8+ 的导入：Win7 能启动）"
else
    echo "（没有 $WIN64_OBJDUMP，跳过 Windows 的导入表自检）"
fi

# ---- 别把 .pyc 打进包里 -------------------------------------------------
find "$STAGE" -name "__pycache__" -prune -exec rm -rf {} +
find "$STAGE" -name "*.pyc" -delete

# ---- 打包（在暂存目录里打，条目才没有路径前缀）--------------------------
cd "$STAGE"
rm -f "$REPO/release/tea_a2-$VER.zip"
zip -r -X "$REPO/release/tea_a2-$VER.zip" \
    docs sched scripts tools games \
    provider.yaml.sample 如何配置模型.txt \
    linux_aarch64 linux_x86_64 win_x86_64 \
    tea_agent.buildinfo

# ---- 校验文件：名字**只有 basename** --------------------------------------
# 必须在 release/ 目录里跑 sha256sum（条目就是 `tea_a2-X.zip`）。
# 在仓库根目录跑 `sha256sum release/tea_a2-X.zip` 会把 `release/` 前缀写进
# 条目，而现场 release_deploy.py 按**附件的名字**查表（见 lookup_digest）⇒
# 查不到 ⇒ 报「校验不了，不装」⇒ 每台机器的自更新全停。1.12.8 / 1.12.9 就
# 这么卡死了所有机器（VPS 连失败 4 次）。从此由打包脚本生成，别再手工敲。
( cd "$REPO/release" && sha256sum "tea_a2-$VER.zip" > SHA256SUMS.txt )
echo "=== SHA256SUMS.txt ==="
cat "$REPO/release/SHA256SUMS.txt"

# ---- 自检：release/ 里只能有那个 zip ------------------------------------
# release/tmp/ 是解包验证时留下的暂存目录，.gitignore 已经挡着它（提交不了），
# 所以不算「多余的东西」——不然每次发版都要先手工清一遍。
# 注意要挡住的是 release/tmp 底下的**所有**东西（-path "release/tmp/*"），
# 只挡 release/tmp 这一层的话，它里面的文件还是会被列出来。
cd "$REPO"
# RELEASE_NOTES_*.md 与 SHA256SUMS.txt 是**发版要用的**（gh_release.sh 读前者、
# 上传后者），它们本来就住在这个目录里，不算「多余的东西」。
# linux_a2_install.run 是**自解压安装包**的交付路径（另一条线的产物，1.12.6 那个
# makeself 包），它不是发版产物，但也住在这个目录里 ⇒ 同样豁免。
stray=$(find release -mindepth 1 ! -path "release/tmp" ! -path "release/tmp/*" \
        ! -name "tea_a2-$VER.zip" ! -name "tea_a2-*.zip" \
        ! -name "RELEASE_NOTES_*.md" ! -name "SHA256SUMS.txt" \
        ! -name "linux_a2_install.run" -print)
if [ -n "$stray" ]; then
    echo "!! release/ 里有多余的东西，先清掉：" >&2
    echo "$stray" >&2
    exit 1
fi

# ---- 自检：三个平台目录里的文件一个都不能少 ----------------------------
unzip -Z1 "release/tea_a2-$VER.zip" > "$STAGE/ziplist.txt"
missing=""
for f in linux_aarch64/tea_a2 linux_aarch64/a2_broker \
         linux_x86_64/tea_a2 linux_x86_64/a2_broker \
         win_x86_64/tea_a2.exe win_x86_64/a2_broker.exe; do
    grep -qxF "$f" "$STAGE/ziplist.txt" || missing="$missing $f"
done
if [ -n "$missing" ]; then
    echo "!! 包里少了这些文件（终端用户那边会找不到二进制）：" >&2
    echo "$missing" >&2
    exit 1
fi
echo "（三个平台的 tea_a2 + a2_broker 都在包里）"

# ---- 自检：sched/ 与 scripts/ 一个文件都不能少 --------------------------
# 清单已经没有了，所以这里比的是**文件列表**：仓库里有的，包里必须都有。
# 少了任何一个，终端用户那边就可能是一次 ImportError。
missing=""
for d in sched scripts games; do
    while IFS= read -r f; do
        grep -qxF "$f" "$STAGE/ziplist.txt" || missing="$missing $f"
    done < <(cd "$REPO" && find "$d" -type f ! -path "*__pycache__*" ! -name "*.pyc" | sort)
done
if [ -n "$missing" ]; then
    echo "!! 包里少了这些文件（终端用户那边会 ImportError）：" >&2
    echo "$missing" >&2
    exit 1
fi
echo "（sched/、scripts/、games/ 一个文件没少）"
for f in provider.yaml.sample 如何配置模型.txt; do
    unzip -Z1 "release/tea_a2-$VER.zip" | grep -qxF "$f" || {
        echo "!! 包里少了 $f" >&2; exit 1; }
done
echo "（模型配置的模板与说明都在包里）"
unzip -Z1 "release/tea_a2-$VER.zip" | grep -qxF "docs/如何使用a2隧道.docx" || {
    echo "!! 包里少了 docs/如何使用a2隧道.docx" >&2; exit 1; }
echo "（运维同事那份隧道手册也在包里）"
for f in docs/tunnel_broker_manual.md docs/tunnel_sidecar_manual.md docs/multi_agent.md \
         docs/mqtt_control.md docs/ops_manual.md docs/peer.md \
         docs/memory-design.md docs/memory-test-report.md \
         docs/code-slimming.md \
         docs/tea_a2搭建ssh隧道.md \
         tools/workspace_bundle.py tools/tunnel_probe/nat_probe.py \
         docs/images/tunnel/ops_tunnel_topology.png docs/images/tunnel/ops_tunnel_wake.png \
         docs/images/tunnel/ops_tunnel_topology.dot docs/images/tunnel/ops_tunnel_wake.dot \
         docs/images/tunnel/ssh/01-list.png docs/images/tunnel/ssh/02-wake.png \
         docs/images/tunnel/ssh/03-client.png docs/images/tunnel/ssh/04-ssh.png; do
    unzip -Z1 "release/tea_a2-$VER.zip" | grep -qxF "$f" || {
        echo "!! 包里少了 $f" >&2; exit 1; }
done
echo "（broker 与侧载的配置手册、运维手册的配图也在包里）"

echo
echo "=== 包 ==="
ls -la "release/tea_a2-$VER.zip"
unzip -l "release/tea_a2-$VER.zip" | tail -20
echo "=== 条目里不能有路径前缀 ==="
unzip -Z1 "release/tea_a2-$VER.zip" | grep -E "^/|^tmp|relstage" && {
    echo "!! 条目带了路径前缀" >&2; exit 1; }
echo "（干净）"
echo
echo "=== buildinfo ==="
tail -2 "$X86_BUILD/bin/tea_agent.buildinfo"
echo "=== 暂存目录留着以便解包验证：$STAGE ==="
cat <<'EOF'

=== 下一步：传到百度网盘（包不再提交到 git）=========================
  python3 sched/pan_publish.py release/tea_a2-<版本>.zip
  → /tea_a2/releases/<版本>/   （4MB 一片上传 + 回读校验 sha256）

然后只提交源码：
  git add -A && git commit -m "release: <版本>"
（release/*.zip 已经被 .gitignore 挡掉，不会进 git；pack_release.sh 本身在
  scripts/ 下，是进 git 的）
EOF
