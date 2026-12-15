#!/usr/bin/env python3
"""从 GitHub release 下载最新的二进制，按本机的 arch / platform 部署。

包里的布局是三个平台目录，每个目录放同一组可执行文件：

    linux_x86_64/tea_a2       linux_x86_64/a2_tunnel       linux_x86_64/a2_broker
    linux_aarch64/tea_a2      linux_aarch64/a2_tunnel      linux_aarch64/a2_broker
    win_x86_64/tea_a2.exe     win_x86_64/a2_tunnel.exe     win_x86_64/a2_broker.exe

**装哪些看本机装了什么**：

* `tea_a2` 与 `a2_tunnel` 总是装（设备侧那两个）；
* `a2_broker` **只在本地已经装了的时候才装**——它是中枢那端的程序，
  设备上用不到，往那儿放一份没人跑的东西没意思。
  `--with-broker` / `--no-broker` 可以强制。

**sched/ 下的 py 跟着一起更新**（`--sched-dir` 指到它）：队列脚本自己报版本
（QUEUE_VERSION），不换的话它会一直说自己是上一版；其余 py（planner、mqtt_cli…）
是配套的，版本不齐会出怪事。

    python sched/release_deploy.py --dry-run      # 只看会做什么，不下载不落地
    python sched/release_deploy.py                # 装到 ~/bin
    python sched/release_deploy.py --dest D:\\tools
    python sched/release_deploy.py --version 1.11.1
    python sched/release_deploy.py --sched-dir ~/a2/sched   # 连队列脚本一起换

**本地版本不低于 release 就不下载**（`--force` 可以强制）：每天查一次的场景，
绝大多数时候什么都没变，不该每次都下一遍 23 MB 的整包。要问本地那个二进制
自己它是哪一版（`--version`），别拿文件大小或 sha256 去比——同一个版本重新编
出来 sha256 也会变。版本号**按段比数值**，不能比字符串（"1.9.9" 字符串比
"1.11.1" 大，会整反）。

**运行中的镜像换不掉**（Windows 尤其如此）。所以这里不用「先删后拷」，而是沿用
仓库自己的那套办法 `cmake/free-running-exe.cmake`：把旧文件改名成
`<名字>.prev-<stamp>` 让到一边，再把新的放到位——正在跑的实例会自己发现
「二进制变了」然后换班（agent 日志里是 `the binary changed on disk - the new
build takes over`）。改名对运行中的可执行文件是允许的，删除和覆盖才不允许。

只用标准库，Python 3.6 兼容：这个脚本随 release 包一起发布，跑在设备上。
"""

import argparse
import hashlib
import json
import os
import platform
import re
import shutil
import subprocess
import sys
import tempfile
import time
import zipfile
import http.client
from urllib.error import HTTPError, URLError
from urllib.request import (HTTPRedirectHandler, Request, build_opener,
                            urlopen)

DEFAULT_REPO = "sunkwei/tea_a2"
API_LATEST = "https://api.github.com/repos/%s/releases/latest"
API_TAG = "https://api.github.com/repos/%s/releases/tags/%s"

# 设备侧的两个，总是部署。
BINARIES = ("tea_a2", "a2_tunnel")

# 中枢那端的程序：**本地已经装了才跟着更新**（见 managed_targets）。
BROKER = "a2_broker"

# 记「这份 sched 是从哪个 release 同步来的」的小文件。
RELEASE_MARKER = ".tea_a2_release"

# 这个脚本**自己**的版本号。同步 sched 时用它判断：包里的那份比自己旧就不换
# （本地这份往往带着没发布的修补，被旧版盖回去就白干了）。
# **发版时跟着版本号一起改**（bump_version.py 的八处之外再加这一处）。
SCRIPT_VERSION = "1.11.1"

# 已经被合并掉的老脚本：包里还带着（老 release 的），但现在不该再落地。
SUPERSEDED = ("release_broker.py",)

# 本机 (os, machine) -> 包里的目录名。release 的包里只有这三个目录。
PLATFORM_DIRS = {
    ("linux", "x86_64"): "linux_x86_64",
    ("linux", "amd64"): "linux_x86_64",
    ("linux", "aarch64"): "linux_aarch64",
    ("linux", "arm64"): "linux_aarch64",
    ("windows", "x86_64"): "win_x86_64",
    ("windows", "amd64"): "win_x86_64",
}

CHUNK = 64 * 1024


# ---------------------------------------------------------------- 本机平台


def detect_platform():
    """认出本机对应包里的哪个目录。

    返回 (os, machine, 包里的目录名)。认不出来就报错并把已知的列出来——
    「这台机器上不了这个包」比装错架构的二进制强得多。
    """
    system = platform.system().strip().lower()
    machine = platform.machine().strip().lower()
    # Windows 上 platform.machine() 可能是 "AMD64"，Linux 上是 "x86_64"。
    if machine in ("amd64", "x64"):
        machine = "x86_64"
    elif machine in ("arm64", "aarch64"):
        machine = "aarch64"
    key = (system, machine)
    if key not in PLATFORM_DIRS:
        known = ", ".join(sorted(set(PLATFORM_DIRS.values())))
        raise SystemExit(
            "这个 release 里没有本机 (%s/%s) 对应的包。\n"
            "已知的平台目录：%s\n"
            "（release 目前只带这几个平台的产物。）" % (system, machine, known))
    return system, machine, PLATFORM_DIRS[key]


def default_dest():
    """默认落地目录：`~/bin`。"""
    return os.path.join(os.path.expanduser("~"), "bin")


def detect_agent_name(dest, exe_suffix):
    """本地那个 agent 二进制叫什么（`a2` 还是 `tea_a2`）。

    仓库的 systemd 单元跑的是 `%h/bin/a2`，而包里发的是 `tea_a2`——
    现场装了哪个就跟着哪个，免得平白多出一个文件。
    """
    for name in ("a2", "tea_a2"):
        if os.path.exists(os.path.join(dest, name + exe_suffix)):
            return name + exe_suffix
    return "tea_a2" + exe_suffix


# ---------------------------------------------------------------- 读 release


def http_get(url, token=None, timeout=60, allow_404=False):
    """取一个 URL 的内容（bytes）。

    allow_404 时，404 返回 None 而不是报错——「这个版本没有 release」和
    「网络坏了」是两回事，调用方要分开说。
    """
    req = Request(url)
    req.add_header("User-Agent", "tea_a2-release-deploy")
    req.add_header("Accept", "application/vnd.github+json")
    if token:
        req.add_header("Authorization", "token %s" % token)
    try:
        with urlopen(req, timeout=timeout) as resp:
            return resp.read()
    except HTTPError as exc:
        if exc.code == 404 and allow_404:
            return None
        if exc.code == 403:
            reset = exc.headers.get("X-RateLimit-Reset") if exc.headers else None
            extra = ""
            if reset:
                extra = "（配额重置：%s）" % time.strftime(
                    "%Y-%m-%d %H:%M:%S", time.localtime(int(reset)))
            raise SystemExit(
                "GitHub 拒绝了这次请求（403）%s。\n"
                "多半是 API 配额用完了：设一个 GITHUB_TOKEN 环境变量再试。" % extra)
        raise SystemExit("取 %s 失败：HTTP %s %s" % (url, exc.code, exc.reason))
    except URLError as exc:
        raise SystemExit("取 %s 失败：%s" % (url, exc.reason))


def resolve_release(repo, version, token):
    """找到要下的那个 release。

    返回 (tag, release_json)。version 为空取最新的那个。
    """
    if version:
        tag = version if version.startswith("v") else "v" + version
        url = API_TAG % (repo, tag)
    else:
        tag = None
        url = API_LATEST % repo
    raw = http_get(url, token=token, allow_404=True)
    if raw is None:
        if not version:
            raise SystemExit("这个仓库现在没有已发布的 release。")
        raise SystemExit(
            "没有 %s 的 release（GitHub 回答 404）。\n"
            "%s" % (tag, _explain_missing_tag(repo, tag, token)))
    try:
        data = json.loads(raw.decode("utf-8"))
    except ValueError as exc:
        raise SystemExit("release 的 JSON 解析不了：%s" % exc)
    if tag is None:
        tag = data.get("tag_name") or ""
    if data.get("draft"):
        raise SystemExit("release %s 还是草稿，别装。" % tag)
    return tag, data


def _explain_missing_tag(repo, tag, token):
    """说清楚「这个版本为什么装不了」。

    仓库里有很多 git tag 并没有对应的 GitHub Release——那些版本没有可下载的
    包（没有附件）。把两种情况分开说，别只丢一个 404 出来。
    """
    url = "https://api.github.com/repos/%s/tags?per_page=100" % repo
    try:
        raw = http_get(url, token=token)
        tags = json.loads(raw.decode("utf-8"))
    except (SystemExit, ValueError):
        return "（tag 列表也取不到。）"
    names = [t.get("name") for t in tags if isinstance(t, dict)]
    if tag in names:
        published = _published_tags(repo, token)
        if published:
            return ("这个 tag 在 git 里，但没有发 release（没有可下载的包）。\n"
                    "有 release 的版本：%s" % ", ".join(published))
        return "这个 tag 在 git 里，但没有发 release（没有可下载的包）。"
    if names:
        return ("仓库里没有这个 tag。最近的 tag：%s" % ", ".join(names[:8]))
    return "仓库里没有这个 tag。"


def _published_tags(repo, token):
    """列出真正发了 release（也就是有附件能下）的版本。"""
    url = "https://api.github.com/repos/%s/releases?per_page=100" % repo
    try:
        raw = http_get(url, token=token)
        releases = json.loads(raw.decode("utf-8"))
    except (SystemExit, ValueError):
        return []
    out = []
    for rel in releases:
        if isinstance(rel, dict) and not rel.get("draft") and rel.get("assets"):
            out.append(rel.get("tag_name"))
    return out


def pick_assets(release, tag):
    """从 release 里挑出 zip 和校验文件。

    zip 的名字通常是 `tea_a2-<版本>.zip`；要是以后按平台分了好几个 zip，这里
    只在认得出那个「整包」的时候才敢用，否则报错让人看清楚。
    """
    assets = release.get("assets") or []
    sums = None
    zips = []
    for asset in assets:
        name = asset.get("name") or ""
        if name == "SHA256SUMS.txt":
            sums = asset
        elif name.endswith(".zip"):
            zips.append(asset)
    if sums is None:
        raise SystemExit(
            "release %s 里没有 SHA256SUMS.txt，校验不了，不装。" % tag)
    if not zips:
        raise SystemExit("release %s 里没有 zip 附件。" % tag)

    version = tag[1:] if tag.startswith("v") else tag
    wanted = "tea_a2-%s.zip" % version
    chosen = None
    for asset in zips:
        if asset.get("name") == wanted:
            chosen = asset
            break
    if chosen is None:
        if len(zips) == 1:
            chosen = zips[0]
        else:
            names = ", ".join(a.get("name", "?") for a in zips)
            raise SystemExit(
                "release %s 里有好几个 zip，说不准该拿哪个：%s\n"
                "（这个脚本要的是整包 tea_a2-<版本>.zip。）" % (tag, names))
    return chosen, sums


# ---------------------------------------------------------------- 下载校验


def _netloc(url):
    """取 URL 的主机部分（比大小写、去掉端口）。"""
    rest = url.split("//", 1)[-1]
    return rest.split("/", 1)[0].split("@")[-1].lower()


class _RedirectNoAuth(HTTPRedirectHandler):
    """跳转时，如果换了主机就别再带上 Authorization。

    GitHub 的 API 附件端点会 302 到 CDN（那个 URL 自己带签名，自己能验）。
    urllib 默认会把 Authorization 一起带过去（实测：CDN 端确实收到了
    "token ..."），对象存储会看到「两种认证方式」而直接拒（400）。
    同主机跳转（api.github.com → api.github.com）照旧带着 token。
    """

    def redirect_request(self, req, fp, code, msg, headers, newurl):
        new = HTTPRedirectHandler.redirect_request(
            self, req, fp, code, msg, headers, newurl)
        if new is not None and _netloc(newurl) != _netloc(req.get_full_url()):
            try:
                new.remove_header("Authorization")
            except Exception:
                pass
        return new


def download(url, dest, token=None, timeout=120):
    """下到一个文件，返回 (路径, 字节数)。"""
    req = Request(url)
    req.add_header("User-Agent", "tea_a2-release-deploy")
    req.add_header("Accept", "application/octet-stream")
    if token:
        req.add_header("Authorization", "token %s" % token)
    tmp = dest + ".part"
    # 输出不是终端时（一进日志、一进 CI），进度条不能每 64KB 刷一行。
    quiet = not sys.stdout.isatty()
    try:
        with build_opener(_RedirectNoAuth()).open(req, timeout=timeout) as resp:
            total = resp.headers.get("Content-Length")
            total = int(total) if total else 0
            done = 0
            last = 0.0
            with open(tmp, "wb") as out:
                while True:
                    chunk = resp.read(CHUNK)
                    if not chunk:
                        break
                    out.write(chunk)
                    done += len(chunk)
                    if total and not quiet:
                        now = time.time()
                        if now - last > 0.2 or done == total:
                            last = now
                            sys.stdout.write("\r  下载 %5.1f%% (%d/%d MB)" % (
                                100.0 * done / total, done // 1048576, total // 1048576))
                            sys.stdout.flush()
            if total and not quiet:
                sys.stdout.write("\n")
                sys.stdout.flush()
    except HTTPError as exc:
        raise SystemExit("下载 %s 失败：HTTP %s %s" % (url, exc.code, exc.reason))
    except URLError as exc:
        raise SystemExit("下载 %s 失败：%s" % (url, exc.reason))
    except (http.client.HTTPException, OSError) as exc:
        # 连接在传输途中被掐断（RemoteDisconnected / ConnectionResetError /
        # socket.timeout）：**urllib 不总把它包成 URLError**，可能直接冒出来。
        # 不接住它，download_asset 的兜底路线（API 附件端点）就轮不到 ——
        # 整个更新直接挂，而不是换一条路再试。实测：有些网络到
        # github.com 的网页主机会被 reset，而 api.github.com 通。
        raise SystemExit("下载 %s 失败：%s" % (url, exc))
    os.replace(tmp, dest)
    return dest, done


def download_asset(asset, dest, token=None, timeout=120):
    """下一个 release 附件。

    先试浏览器的下载 URL（github.com/.../releases/download/...）。**有的网络到
    github.com 的网页主机不通**（实测：内网的 bj_a2 到它 90 秒超时，而
    api.github.com 通）——这时换 API 的附件端点（assets/<id>，
    Accept: application/octet-stream，同样 302 到同一个 CDN）再试一次。
    两条都不行才算失败。
    """
    routes = []
    if asset.get("browser_download_url"):
        routes.append(("browser", asset["browser_download_url"]))
    if asset.get("url"):
        routes.append(("api", asset["url"]))
    if not routes:
        raise SystemExit("这个附件没有可用的下载地址")
    last = None
    for kind, url in routes:
        try:
            return download(url, dest, token=token, timeout=timeout)
        except SystemExit as exc:
            last = exc
            if len(routes) > 1:
                print("  %s 这条路不通（%s），换下一条" % (kind, exc))
    raise last


def sha256_file(path):
    digest = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            chunk = f.read(CHUNK)
            if not chunk:
                break
            digest.update(chunk)
    return digest.hexdigest()


def parse_sums(text):
    """解析 `sha256sum` 的输出：`<hash>  <名字>`。"""
    sums = {}
    for line in text.splitlines():
        line = line.strip()
        if not line:
            continue
        parts = line.split(None, 1)
        if len(parts) != 2:
            continue
        digest, name = parts[0], parts[1].strip()
        if name.startswith("*"):
            name = name[1:]
        sums[name] = digest
    return sums


def sums_basename(name):
    """只留文件名：`release/x.zip` / `./x.zip` / `/a/b/x.zip` 都是 `x.zip`。"""
    return name.replace("\\", "/").rsplit("/", 1)[-1]


def lookup_digest(sums, sums_name):
    """在 SHA256SUMS.txt 里找 sums_name 的校验值：先按全名，再按文件名。

    条目可能带目录前缀（`release/tea_a2-1.12.9.zip`）—— 那是在 release/
    目录**外面**跑 `sha256sum` 生成出来的写法，不是「另有一个文件」。名字
    前面的目录部分不是要比的东西：1.12.8 / 1.12.9 发出的校验文件就带前缀，
    而这里按附件自己的名字查表 ⇒ 查不到 ⇒ 报「校验不了，不装」⇒ 现场每台
    机器的自更新全停（VPS 连失败 4 次，1.12.8 / 1.12.9 都没装上）。
    同一个文件名出现多条、值还不一样 ⇒ 拒绝：不知道该信哪个，宁可不动。
    """
    if sums_name in sums:
        return sums[sums_name]
    base = sums_basename(sums_name)
    hits = {digest for name, digest in sums.items()
            if sums_basename(name) == base}
    if not hits:
        return None
    if len(hits) > 1:
        raise SystemExit(
            "SHA256SUMS.txt 里 %s 有 %d 个不同的校验值，不知道该信哪个，不装。"
            % (base, len(hits)))
    return hits.pop()


def verify(archive, sums_name, sums_text):
    """按 SHA256SUMS.txt 校验下载到的包。"""
    sums = parse_sums(sums_text)
    expected = lookup_digest(sums, sums_name)
    if expected is None:
        raise SystemExit(
            "SHA256SUMS.txt 里没有 %s 这一条，校验不了，不装。" % sums_name)
    actual = sha256_file(archive)
    if actual.lower() != expected.lower():
        raise SystemExit(
            "校验不过，不装：\n"
            "  期望 %s\n"
            "  实际 %s\n"
            "（包可能下坏了，或者跟校验文件不是一版。）" % (expected, actual))
    return actual


# ---------------------------------------------------------------- 解包落地


def extract_files(archive, names, workdir):
    """从包里解出几个指定名字的文件。

    名字是**包内路径**（例如 "tea_agent.buildinfo"、"sched/task_server.py"）。
    少了就跳过——旧包没有这些文件，不该因此装不上。
    返回 [(包内路径, 落地路径), ...]。
    """
    out = []
    with zipfile.ZipFile(archive) as zf:
        available = set(zf.namelist())
        for name in names:
            if name not in available:
                continue
            target = os.path.join(workdir, name.replace("/", "_"))
            with zf.open(name) as src:
                with open(target, "wb") as dst:
                    shutil.copyfileobj(src, dst, CHUNK)
            out.append((name, target))
    return out


def extract_binaries(archive, platform_dir, bases, workdir):
    """从包里解出这一平台的几个二进制。

    只按名字取文件，不解整个包——包里有 docs/ 和一堆脚本，设备上用不上。
    返回 {名字: 落地路径}。
    """
    out = {}
    with zipfile.ZipFile(archive) as zf:
        names = set(zf.namelist())
        for base in bases:
            for name in ("%s/%s" % (platform_dir, base),
                         "%s/%s.exe" % (platform_dir, base)):
                if name in names:
                    break
            else:
                raise SystemExit(
                    "包里没有 %s/%s（这一版可能不带这个二进制）。" % (platform_dir, base))
            target = os.path.join(workdir, base + os.path.splitext(name)[1])
            with zf.open(name) as src:
                with open(target, "wb") as dst:
                    shutil.copyfileobj(src, dst, CHUNK)
            # Linux 上解出来的文件没有执行位，systemd 起不来。
            os.chmod(target, 0o755)
            out[base] = target
    return out


def extract_sched_py(archive, workdir):
    """从包里解出 sched/ 下的所有 .py（递归）。

    部署工具自己（release_deploy.py / release_broker.py）不取：包里的那份
    可能是旧版，而正在跑的就是它自己。
    返回 [(相对路径, 落地路径), ...]。
    """
    out = []
    with zipfile.ZipFile(archive) as zf:
        for name in sorted(zf.namelist()):
            if not name.startswith("sched/") or not name.endswith(".py"):
                continue
            if "__pycache__" in name:
                continue
            rel = name[len("sched/"):]
            if rel in SUPERSEDED:
                continue
            target = os.path.join(workdir, "sched_py", rel)
            parent = os.path.dirname(target)
            if parent and not os.path.isdir(parent):
                os.makedirs(parent)
            with zf.open(name) as src:
                with open(target, "wb") as dst:
                    shutil.copyfileobj(src, dst, CHUNK)
            out.append((rel, target))
    return out


def install(src, dst, keep_backup=True):
    """把 src 放到 dst。

    运行中的镜像不能直接覆盖（Windows 尤其），所以先给旧文件改个名让到一边
    （改名对运行中的可执行文件是允许的），再把新的挪到位。正在跑的实例会
    自己发现二进制变了然后换班。
    """
    stamp = time.strftime("%Y%m%d-%H%M%S")
    backup = None
    if os.path.exists(dst):
        if keep_backup:
            backup = dst + ".prev-" + stamp
            os.rename(dst, backup)
            # 只留最新的一份备份：反复部署的机器上不要攒出一串 .prev-*。
            parent = os.path.dirname(dst) or "."
            prefix = os.path.basename(dst) + ".prev-"
            try:
                for name in os.listdir(parent):
                    if name.startswith(prefix) and name != os.path.basename(backup):
                        os.remove(os.path.join(parent, name))
            except OSError:
                pass
        else:
            os.remove(dst)
    shutil.move(src, dst)
    if os.name == "nt":
        # Windows 上移动过去的文件偶尔还带着只读位，去掉。
        try:
            os.chmod(dst, 0o755)
        except OSError:
            pass
    return backup


def sync_sched_py(files, sched_dir, keep_backup=True):
    """把包里的 py 落到 sched_dir。

    内容一样的不动（不制造无谓的差异，也就不必备份）；动了的先把旧的复制到
    `<sched_dir>/.prev-<时间戳>/` 里——一份目录一次清理，比满地 .bak- 强。

    返回 (改了哪些相对路径, 备份目录)。
    """
    stamp = time.strftime("%Y%m%d-%H%M%S")
    backup_root = os.path.join(sched_dir, ".prev-" + stamp)
    changed = []
    for rel, src in files:
        dst = os.path.join(sched_dir, rel)
        if os.path.basename(rel) == "release_deploy.py":
            # **这个脚本自己**：包里的那份不比本地新就不换。
            # 本地这份常带着没发布的修补，被旧版盖回去就白干了。
            # 比不出来（老包没有 SCRIPT_VERSION）→ 也不换，保守。
            packaged = script_version(src)
            mine = script_version(dst)
            if not packaged or not mine or not version_ge(packaged, mine):
                continue
        if os.path.exists(dst):
            try:
                if sha256_file(dst) == sha256_file(src):
                    continue
            except OSError:
                pass
            if keep_backup:
                backup = os.path.join(backup_root, rel)
                parent = os.path.dirname(backup)
                if parent and not os.path.isdir(parent):
                    os.makedirs(parent)
                shutil.copy2(dst, backup)
        parent = os.path.dirname(dst)
        if parent and not os.path.isdir(parent):
            os.makedirs(parent)
        shutil.move(src, dst)
        changed.append(rel)
    return changed, backup_root


def deployed_version(path):
    """问一个二进制自己的版本号（`--version`）。"""
    try:
        proc = subprocess.run([path, "--version"],
                              stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT,
                              universal_newlines=True,
                              timeout=30)
    except (OSError, subprocess.SubprocessError):
        return None
    out = (proc.stdout or "").strip()
    return out.splitlines()[0] if out else None


def local_version(path):
    """本地已经装好的那个二进制是哪个版本（"1.10.4"）；问不出来就 None。

    二进制自己最清楚自己是哪一版 —— 比对文件大小或 sha256 都靠不住
    （同一个版本重新编出来 sha256 也会变）。
    """
    reported = deployed_version(path)
    if not reported:
        return None
    for token in reversed(reported.split()):
        if re.match(r"^\d+\.\d+\.\d+", token):
            return token
    return None


def version_key(text):
    """"1.11.1" -> (1, 10, 6)；认不出来就 None。

    **按段比数值，不能比字符串**："1.9.9" 字符串比 "1.11.1" 大，
    版本号会整反。少的一段当 0（"1.10" == "1.10.0"）。
    """
    if not text:
        return None
    m = re.match(r"^\s*v?(\d+(?:\.\d+)*)", text)
    if not m:
        return None
    parts = [int(p) for p in m.group(1).split(".")]
    while len(parts) < 3:
        parts.append(0)
    return tuple(parts)


def version_ge(local, remote):
    """本地版本是不是 >= 远端版本。

    本地**更高**也算 True —— 那台机跑的是比已发布 release 更新的构建，
    这时绝不能拿 release 去把它**降级**掉。
    认不出来的版本一律当 False（那就照常下载，保守些）。
    """
    a = version_key(local)
    b = version_key(remote)
    if a is None or b is None:
        return False
    return a >= b


def script_version(path):
    """读一个脚本文件里的 SCRIPT_VERSION（"1.11.1-dev"）；没有就 None。"""
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            for line in f:
                m = re.search(r"^SCRIPT_VERSION\s*=\s*[\"']([^\"']+)[\"']", line)
                if m:
                    return m.group(1)
    except OSError:
        return None
    return None


def release_marker(sched_dir):
    """这个 sched 目录上次同步的是哪个 release（"1.11.1"）；没有就 None。

    **光看 task_server.py 的 QUEUE_VERSION 不够**：sched/ 下有二十来个 py，
    队列脚本可能是新的、别的模块还是旧的（它们是一起发出去的，不该差版本）。
    所以同步完写一个标记文件记下「这份 sched 是从哪个 release 来的」，
    下次拿它跟 release 比。

    没有标记 = 从没同步过（或者是很久以前手工放的）→ 视为落后，下次同步一次。
    """
    try:
        with open(os.path.join(sched_dir, RELEASE_MARKER), "r",
                  encoding="utf-8", errors="replace") as f:
            return f.read().strip() or None
    except OSError:
        return None


def write_release_marker(sched_dir, version):
    """记下「这份 sched 是从哪个 release 来的」。"""
    path = os.path.join(sched_dir, RELEASE_MARKER)
    with open(path, "w", encoding="utf-8") as f:
        f.write(version + "\n")
    return path


def managed_targets(dest, agent_install, exe_suffix, broker_mode,
                    components=None):
    """这台机要更新哪些二进制。

    返回 [(标签, 包里的名字, 装出来的名字), ...]：
      agent  = tea_a2（装成现场那个名字）
      tunnel = a2_tunnel
      broker = a2_broker —— 默认**只在本地已经装了的时候**才带上

    components 非空时按它给定的来（"agent,tunnel,broker"）。
    """
    if components:
        wanted = [c.strip() for c in components.split(",") if c.strip()]
        unknown = [c for c in wanted if c not in ("agent", "tunnel", "broker")]
        if unknown:
            raise SystemExit(
                "--components 里认不出的组件：%s"
                "（只有 agent、tunnel、broker）" % ", ".join(unknown))
        targets = []
        if "agent" in wanted:
            targets.append(("agent", "tea_a2", agent_install))
        if "tunnel" in wanted:
            targets.append(("tunnel", "a2_tunnel", "a2_tunnel" + exe_suffix))
        if "broker" in wanted:
            targets.append(("broker", BROKER, BROKER + exe_suffix))
        return targets

    targets = [("agent", "tea_a2", agent_install),
               ("tunnel", "a2_tunnel", "a2_tunnel" + exe_suffix)]
    if broker_mode == "auto":
        want_broker = os.path.exists(os.path.join(dest, BROKER + exe_suffix))
    else:
        want_broker = broker_mode
    if want_broker:
        targets.append(("broker", BROKER, BROKER + exe_suffix))
    return targets


# ---------------------------------------------------------------- 主流程


def build_parser():
    p = argparse.ArgumentParser(
        description="下载最新的 tea_a2 release 并按本机平台部署"
                    "（tea_a2 / a2_tunnel，本地装过 a2_broker 就一起）。")
    p.add_argument("--dest", default=None,
                   help="落地目录（默认 ~/bin；Windows 上是 %%USERPROFILE%%\\bin）")
    p.add_argument("--repo", default=DEFAULT_REPO,
                   help="仓库（默认 %s）" % DEFAULT_REPO)
    p.add_argument("--version", default=None,
                   help="装指定版本（1.10.4 或 v1.10.4）；默认最新")
    p.add_argument("--dry-run", action="store_true",
                   help="只说要做什么，不下载也不落地")
    p.add_argument("--no-verify", action="store_true",
                   help="不校验 sha256（不建议）")
    p.add_argument("--no-backup", action="store_true",
                   help="换掉旧文件时不留 .prev-<stamp> 备份")
    p.add_argument("--timeout", type=int, default=120,
                   help="下载超时秒数（默认 120）")
    p.add_argument("--force", action="store_true",
                   help="已经是最新版本也照样下载并重装"
                        "（默认：本地版本不低于 release 就不下载）")
    p.add_argument("--agent-name", default=None,
                   help="tea_a2 装成什么名字（默认看现场：a2 还是 tea_a2）")
    p.add_argument("--with-broker", dest="broker", action="store_const",
                   const=True, default="auto",
                   help="强制一起更新 a2_broker")
    p.add_argument("--no-broker", dest="broker", action="store_const",
                   const=False,
                   help="不更新 a2_broker")
    p.add_argument("--components", default=None,
                   help="只管这几个组件（逗号分隔：agent,tunnel,broker；"
                        "默认 agent+tunnel，外加**本地已装**的 a2_broker。"
                        "bj_a2 那台机只跑 broker → --components broker")
    p.add_argument("--sched-dir", default=None,
                   help="把包里的 sched/ 下的 py 也更新到这个目录"
                        "（队列脚本与配套模块；不给就不动）")
    return p


def main(argv=None):
    args = build_parser().parse_args(argv)

    system, machine, platform_dir = detect_platform()
    dest = os.path.abspath(os.path.expanduser(args.dest or default_dest()))
    token = os.environ.get("GITHUB_TOKEN") or os.environ.get("GH_TOKEN")

    tag, release = resolve_release(args.repo, args.version, token)
    archive_asset, sums_asset = pick_assets(release, tag)
    version = tag[1:] if tag.startswith("v") else tag

    exe_suffix = ".exe" if system == "windows" else ""
    agent_install = args.agent_name or detect_agent_name(dest, exe_suffix)
    if system == "windows" and not agent_install.lower().endswith(".exe"):
        # Windows 按名字执行时补 .exe（CreateProcess 的规矩），所以装出来的
        # 文件也得带这个后缀才跑得起来；Linux 的 systemd 单元要的是光杆 `a2`。
        agent_install += ".exe"
    targets = managed_targets(dest, agent_install, exe_suffix, args.broker,
                              components=args.components)
    sched_dir = None
    if args.sched_dir:
        sched_dir = os.path.abspath(os.path.expanduser(args.sched_dir))

    print("release  %s（%s）" % (tag, release.get("name") or tag))
    print("platform %s/%s -> %s" % (system, machine, platform_dir))
    print("dest     %s" % dest)
    for _label, _base, installed in targets:
        print("  %-12s -> %s" % (installed, os.path.join(dest, installed)))
    if sched_dir:
        print("sched    %s" % sched_dir)
    if not os.path.isdir(dest):
        print("  （%s 还不存在，会建。）" % dest)
    print("")

    # ---- 版本比对：全都到位就不下载 ---------------------------------------
    current = {}
    behind = []
    for label, _base, installed in targets:
        path = os.path.join(dest, installed)
        cur = local_version(path)
        current[label] = cur
        if cur is None or not version_ge(cur, version):
            behind.append(label)
    if sched_dir and not args.components:
        # 显式点名了组件时就不顺手管 sched（那是 agent/队列那边的事）。
        sv = release_marker(sched_dir)
        current["sched"] = sv
        # 本地 agent 比 release 还新 → 那台机跑的是更新的构建，
        # 拿 release 的 sched 去换就是**降级**，连下载都不该做。
        agent_ahead = (current.get("agent")
                       and version_key(current["agent"]) > version_key(version))
        if agent_ahead:
            print("本地的 agent（%s）比 release（%s）还新，不动 sched 脚本。"
                  % (current["agent"], version))
        elif sv is None or not version_ge(sv, version):
            behind.append("sched")

    if not behind:
        print("本地已经是 %s，不用下载 %s。"
              % (version, archive_asset["name"]))
        return 0

    print("要更新的：%s（本地 %s → release %s）"
          % (", ".join(behind),
             ", ".join("%s=%s" % (k, current.get(k) or "没有")
                       for k in behind),
             version))
    if args.dry_run:
        print("演练：没有下载，也没有落地。去掉 --dry-run 就真装。")
        return 0

    if not os.path.isdir(dest):
        os.makedirs(dest)
    workdir = tempfile.mkdtemp(prefix="tea_a2_deploy_", dir=dest)
    try:
        archive = os.path.join(workdir, archive_asset["name"])
        sums_file = os.path.join(workdir, sums_asset["name"])

        print("下载 %s（%.1f MB）" % (archive_asset["name"],
                                    archive_asset.get("size", 0) / 1048576.0))
        download_asset(archive_asset, archive, token=token, timeout=args.timeout)
        download_asset(sums_asset, sums_file, token=token, timeout=args.timeout)

        if not args.no_verify:
            with open(sums_file, "rb") as f:
                sums_text = f.read().decode("utf-8", "replace")
            digest = verify(archive, archive_asset["name"], sums_text)
            print("校验 sha256 通过（%s）" % digest[:16])
        else:
            print("跳过了 sha256 校验（--no-verify）")

        wanted = []
        for label, base, _installed in targets:
            if label in behind:
                wanted.append(base)
        extracted = extract_binaries(archive, platform_dir, wanted, workdir)
        print("解出 %s" % ", ".join(sorted(extracted)))

        for label, _base, installed in targets:
            if label not in behind:
                continue
            path = os.path.join(dest, installed)
            backup = install(extracted[_base], path, keep_backup=not args.no_backup)
            size = os.path.getsize(path)
            print("装好 %s（%d 字节）%s" % (
                path, size, "，旧的挪到了 %s" % backup if backup else ""))
            reported = deployed_version(path)
            if reported:
                print("     它自己说：%s" % reported)
            ver = local_version(path)
            print("CHANGED %s %s" % (label, path))
            print("VERSION %s %s" % (label, ver or "?"))

        # buildinfo 与二进制放在一起（agent 从自己旁边读它来报 git_hash）。
        # 不一起换，升级后就会「版本是新的、commit 是旧的」——那比不升级还糟。
        if "agent" in behind:
            for name, src in extract_files(archive, ["tea_agent.buildinfo"], workdir):
                path = os.path.join(dest, "tea_agent.buildinfo")
                if os.path.exists(path):
                    # 留一份旧的：换上去的新版本起不来时要能退回去，
                    # 而 buildinfo 与二进制必须一起退（否则报的是新版本配旧 commit）。
                    os.rename(path, path + ".prev-" + time.strftime("%Y%m%d-%H%M%S"))
                shutil.move(src, path)
                os.chmod(path, 0o644)
                print("装好 %s（buildinfo）" % path)

        # sched/ 下的 py：队列脚本自己报版本，不换它就一直说自己是上一版。
        if sched_dir and "sched" in behind:
            if not os.path.isdir(sched_dir):
                os.makedirs(sched_dir)
            files = extract_sched_py(archive, workdir)
            changed, backup_root = sync_sched_py(
                files, sched_dir, keep_backup=not args.no_backup)
            for rel in changed:
                print("装好 %s（sched 脚本）" % os.path.join(sched_dir, rel))
            if changed:
                print("CHANGED sched %s" % sched_dir)
            print("sched 脚本换了 %d 个%s"
                  % (len(changed),
                     ("，旧的备份在 %s" % backup_root)
                     if changed and not args.no_backup else ""))
            marker = write_release_marker(sched_dir, version)
            print("记下 %s（这份 sched 是 %s 的）" % (marker, version))
    finally:
        shutil.rmtree(workdir, ignore_errors=True)

    print("")
    print("完成。")
    print("提醒：a2_tunnel 是侧载，换完要自己把它重启一遍才会用上新版本。")
    print("提醒：Linux 上换掉二进制不会自己生效——跑着的进程还占着旧文件，"
          "要让服务重启一次（新版本才换上）。")
    return 0


if __name__ == "__main__":
    sys.exit(main())
