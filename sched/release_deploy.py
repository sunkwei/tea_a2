#!/usr/bin/env python3
"""从 GitHub release 下载最新的 tea_a2，并按本机的 arch / platform 部署二进制。

包里的布局是三个平台目录，每个目录放同一组可执行文件：

    linux_x86_64/tea_a2       linux_x86_64/a2_tunnel
    linux_aarch64/tea_a2      linux_aarch64/a2_tunnel
    win_x86_64/tea_a2.exe     win_x86_64/a2_tunnel.exe

脚本按本机的 OS 和 CPU 挑对应那个目录，**只**解出 tea_a2 与 a2_tunnel 两个文件
（包里还有 a2_broker、docs/、sched/、scripts/，设备上用不上，不落地）。

    python sched/release_deploy.py --dry-run      # 只看会做什么，不下载不落地
    python sched/release_deploy.py                # 装到 ~/bin
    python sched/release_deploy.py --dest D:\\tools
    python sched/release_deploy.py --version 1.10.4
    python sched/release_deploy.py --agent-name a2   # 装成单元要的名字

落地的位置默认是 `~/bin`（Windows 上就是 `%USERPROFILE%\\bin`）——这跟仓库里
`scripts/a2.service`（Linux，`%h/bin/a2`）和 `scripts/deploy-local.ps1`
（Windows，`$env:USERPROFILE\\bin\\a2.exe`）是一套。

**运行中的镜像换不掉**（Windows 尤其如此）。所以这里不用「先删后拷」，而是沿用
仓库自己的那套办法 `cmake/free-running-exe.cmake`：把旧文件改名成
`<name>.prev-<stamp>` 让到一边，再把新的放到位——正在跑的实例会自己发现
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
from urllib.error import HTTPError, URLError
from urllib.request import Request, urlopen

DEFAULT_REPO = "sunkwei/tea_a2"
API_LATEST = "https://api.github.com/repos/%s/releases/latest"
API_TAG = "https://api.github.com/repos/%s/releases/tags/%s"

# 只部署这两个。a2_broker 是中继端的程序，设备侧用不到。
BINARIES = ("tea_a2", "a2_tunnel")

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
        with urlopen(req, timeout=timeout) as resp:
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
    os.replace(tmp, dest)
    return dest, done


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


def verify(archive, sums_name, sums_text):
    """按 SHA256SUMS.txt 校验下载到的包。"""
    sums = parse_sums(sums_text)
    expected = sums.get(sums_name)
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


def extract_extras(archive, names, workdir):
    """从包里解出几个「不在平台目录下」的文件（buildinfo、队列脚本）。

    名字是**包内路径**（例如 "tea_agent.buildinfo"、"sched/task_server.py"）。
    少了就跳过——旧包没有这些文件，不该因此装不上。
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


def extract_binaries(archive, platform_dir, workdir):
    """从包里解出这一平台的 tea_a2 与 a2_tunnel。

    只按名字取文件，不解整个包——包里有 docs/ 和一堆脚本，设备上用不上。
    """
    wanted = []
    with zipfile.ZipFile(archive) as zf:
        names = set(zf.namelist())
        for base in BINARIES:
            for name in ("%s/%s" % (platform_dir, base),
                         "%s/%s.exe" % (platform_dir, base)):
                if name in names:
                    wanted.append(name)
                    break
            else:
                raise SystemExit(
                    "包里没有 %s/%s（这一版可能不带这个二进制）。" % (platform_dir, base))
        for name in wanted:
            target = os.path.join(workdir, os.path.basename(name))
            with zf.open(name) as src:
                with open(target, "wb") as out:
                    shutil.copyfileobj(src, out, CHUNK)
            # Linux 上解出来的文件没有执行位，systemd 起不来。
            os.chmod(target, 0o755)
    return wanted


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
    """"1.10.5" -> (1, 10, 5)；认不出来就 None。

    **按段比数值，不能比字符串**："1.9.9" 字符串比 "1.10.5" 大，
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


# ---------------------------------------------------------------- 主流程


def build_parser():
    p = argparse.ArgumentParser(
        description="下载最新的 tea_a2 release 并按本机平台部署 tea_a2 / a2_tunnel。")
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
                   help="tea_a2 装成什么名字（默认 tea_a2 / tea_a2.exe；"
                        "仓库的 systemd 单元要的是 a2）")
    p.add_argument("--sched-dir", default=None,
                   help="把包里的 sched/task_server.py 也装到这个目录（队列的脚本；"
                        "不给就不装）")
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
    # 包里叫什么 -> 装成什么。仓库自己的 systemd 单元跑的是 `%h/bin/a2`，
    # 而包里发的是 `tea_a2`；--agent-name 可以把装出来的名字改成单元要的那个。
    agent_install = args.agent_name or ("tea_a2" + exe_suffix)
    if system == "windows" and not agent_install.lower().endswith(".exe"):
        # Windows 按名字执行时补 .exe（CreateProcess 的规矩），所以装出来的
        # 文件也得带这个后缀才跑得起来；Linux 的 systemd 单元要的是光杆 `a2`。
        agent_install += ".exe"
    targets = [("tea_a2", agent_install),
               ("a2_tunnel", "a2_tunnel" + exe_suffix)]

    # **已经是最新就别下载那 23 MB 的包**：先问本地那个二进制自己是哪一版。
    # 每天跑一次的自动升级，绝大多数时候什么都不会变——那就不该每次都下一遍包。
    # 本地版本**高于** release 的也不下载（那是被本地更新过的机器，
    # 拿 release 去换就是把它降级）。
    if not args.force:
        current = local_version(os.path.join(dest, agent_install))
        if current and version_ge(current, version):
            if version_key(current) > version_key(version):
                print("本地是 %s（%s），比 release 的 %s 还新，不下载、不降级。"
                      % (current, os.path.join(dest, agent_install), version))
            else:
                print("本地已经是 %s（%s），不用下载 %s。"
                      % (current, os.path.join(dest, agent_install),
                         archive_asset["name"]))
            return 0

    print("release  %s（%s）" % (tag, release.get("name") or tag))
    print("platform %s/%s -> %s" % (system, machine, platform_dir))
    print("dest     %s" % dest)
    for _base, installed in targets:
        print("  %-12s -> %s" % (installed, os.path.join(dest, installed)))
    if not os.path.isdir(dest):
        print("  （%s 还不存在，会建。）" % dest)
    print("")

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
        download(archive_asset["browser_download_url"], archive,
                 token=token, timeout=args.timeout)
        download(sums_asset["browser_download_url"], sums_file,
                 token=token, timeout=args.timeout)

        if not args.no_verify:
            with open(sums_file, "rb") as f:
                sums_text = f.read().decode("utf-8", "replace")
            digest = verify(archive, archive_asset["name"], sums_text)
            print("校验 sha256 通过（%s）" % digest[:16])
        else:
            print("跳过了 sha256 校验（--no-verify）")

        names = extract_binaries(archive, platform_dir, workdir)
        print("解出 %s" % ", ".join(names))

        for base, installed in targets:
            src = os.path.join(workdir, base + exe_suffix)
            if not os.path.exists(src):
                src = os.path.join(workdir, base)
            path = os.path.join(dest, installed)
            backup = install(src, path, keep_backup=not args.no_backup)
            size = os.path.getsize(path)
            print("装好 %s（%d 字节）%s" % (
                path, size, "，旧的挪到了 %s" % backup if backup else ""))
            reported = deployed_version(path)
            if reported:
                print("     它自己说：%s" % reported)

        # buildinfo 与二进制放在一起（agent 从自己旁边读它来报 git_hash）。
        # 不一起换，升级后就会「版本是新的、commit 是旧的」——那比不升级还糟。
        for name, src in extract_extras(archive, ["tea_agent.buildinfo"], workdir):
            path = os.path.join(dest, "tea_agent.buildinfo")
            if os.path.exists(path):
                # 留一份旧的：换上去的新版本起不来时要能退回去，
                # 而 buildinfo 与二进制必须一起退（否则报的是新版本配旧 commit）。
                os.rename(path, path + ".prev-" + time.strftime("%Y%m%d-%H%M%S"))
            shutil.move(src, path)
            os.chmod(path, 0o644)
            print("装好 %s（buildinfo）" % path)

        # 队列的脚本：它自己报版本，不换的话队列会一直说自己是上一版。
        if args.sched_dir:
            sched_dir = os.path.abspath(os.path.expanduser(args.sched_dir))
            if not os.path.isdir(sched_dir):
                os.makedirs(sched_dir)
            for name, src in extract_extras(archive, ["sched/task_server.py"], workdir):
                path = os.path.join(sched_dir, "task_server.py")
                if os.path.exists(path):
                    os.rename(path, path + ".prev-" + time.strftime("%Y%m%d-%H%M%S"))
                shutil.move(src, path)
                os.chmod(path, 0o644)
                print("装好 %s（队列脚本）" % path)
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
