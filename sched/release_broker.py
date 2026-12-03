#!/usr/bin/env python3
"""从 GitHub release 下载最新的 a2_broker 并装到本机。

跟 sched/release_deploy.py 是同一套东西，只是换的东西不同：
release_deploy.py 装 tea_a2 与 a2_tunnel（设备侧），这个装 **a2_broker**
（公网中枢那一端）。

    python sched/release_broker.py --dry-run      # 只看会做什么，不下载不落地
    python sched/release_broker.py                # 装到 ~/bin
    python sched/release_broker.py --dest /opt/tea_a2
    python sched/release_broker.py --version 1.10.5
    python sched/release_broker.py --force         # 版本相同也照样重下重装

包里的布局是三个平台目录，每个目录放同一组可执行文件：

    linux_x86_64/tea_a2       linux_x86_64/a2_tunnel       linux_x86_64/a2_broker
    linux_aarch64/tea_a2      linux_aarch64/a2_tunnel      linux_aarch64/a2_broker
    win_x86_64/tea_a2.exe     win_x86_64/a2_tunnel.exe     win_x86_64/a2_broker.exe

**本地版本不低于 release 就不下载**（这是每天查一次的场景：绝大多数时候
什么都没变，那就不该每次都下一遍 23 MB 的整包）。本地版本**更高**也不下载
—— 那台机跑的是比已发布 release 更新的构建，拿 release 去换就是把它降级。
要问本地那个 broker 自己它是哪一版（`a2_broker --version`），别拿文件大小或
sha256 去比——同一个版本重新编出来 sha256 也会变。版本号**按段比数值**，
不能比字符串（"1.9.9" 字符串比 "1.10.5" 大，会整反）。

**运行中的镜像换不掉**（Windows 尤其如此）。所以这里不用「先删后拷」，而是沿用
仓库自己的那套办法 `cmake/free-running-exe.cmake`：把旧文件改名成
`<名字>.prev-<stamp>` 让到一边，再把新的放到位——正在跑的实例会自己发现
「二进制变了」然后换班（agent 日志里是 `the binary changed on disk - the new
build takes over`）。改名对运行中的可执行文件是允许的，删除和覆盖才不允许。

只用标准库，Python 3.6 兼容：这个脚本随 release 包一起发布。
"""

import argparse
import os
import platform
import shutil
import sys
import tempfile
import zipfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

# 下载/校验/换版本这些活儿跟 release_deploy.py 完全一样，直接拿来用，
# 两边就不会各写一份、以后改一处忘了另一处。
import release_deploy as rd  # noqa: E402

# 这个脚本只管 broker。tea_a2 与 a2_tunnel 归 release_deploy.py。
BINARY = "a2_broker"


def local_broker_path(dest):
    """本地那个 broker 二进制在哪（Windows 上带 .exe）。"""
    suffix = ".exe" if platform.system().strip().lower() == "windows" else ""
    return os.path.join(dest, BINARY + suffix)


def extract_broker(archive, platform_dir, workdir):
    """从包里解出这一平台的 a2_broker。

    只按名字取文件，不解整个包——包里有 docs/ 和一堆脚本，中枢那端用不上。
    """
    wanted = None
    with zipfile.ZipFile(archive) as zf:
        names = set(zf.namelist())
        for name in ("%s/%s" % (platform_dir, BINARY),
                     "%s/%s.exe" % (platform_dir, BINARY)):
            if name in names:
                wanted = name
                break
        if wanted is None:
            raise SystemExit(
                "包里没有 %s/%s（这一版可能不带这个二进制）。" % (platform_dir, BINARY))
        target = os.path.join(workdir, BINARY)
        with zf.open(wanted) as src:
            with open(target, "wb") as out:
                shutil.copyfileobj(src, out, rd.CHUNK)
        # Linux 上解出来的文件没有执行位，systemd 起不来。
        os.chmod(target, 0o755)
    return [wanted]


def build_parser():
    p = argparse.ArgumentParser(
        description="下载最新的 a2_broker release 并按本机平台部署 a2_broker。")
    p.add_argument("--dest", default=None,
                   help="落地目录（默认 ~/bin）")
    p.add_argument("--repo", default=rd.DEFAULT_REPO,
                   help="仓库（默认 %s）" % rd.DEFAULT_REPO)
    p.add_argument("--version", default=None,
                   help="装指定版本（1.10.5 或 v1.10.5）；默认最新")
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
    return p


def main(argv=None):
    args = build_parser().parse_args(argv)

    system, machine, platform_dir = rd.detect_platform()
    dest = os.path.abspath(os.path.expanduser(args.dest or rd.default_dest()))
    token = os.environ.get("GITHUB_TOKEN") or os.environ.get("GH_TOKEN")

    tag, release = rd.resolve_release(args.repo, args.version, token)
    archive_asset, sums_asset = rd.pick_assets(release, tag)
    version = tag[1:] if tag.startswith("v") else tag

    print("release  %s（%s）" % (tag, release.get("name") or tag))
    print("platform %s/%s -> %s" % (system, machine, platform_dir))
    print("dest     %s" % dest)
    print("  %-12s -> %s" % (BINARY, local_broker_path(dest)))
    if not os.path.isdir(dest):
        print("  （%s 还不存在，会建。）" % dest)
    print("")

    # **已经是最新就别下载那 23 MB 的整包**：先问本地那个 broker 自己是哪一版。
    # 每天查一次的场景，绝大多数时候什么都不会变。
    # 本地版本**高于** release 的也不下载（那是被本地更新过的机器，
    # 拿 release 去换就是把它降级）。
    if not args.force:
        current = rd.local_version(local_broker_path(dest))
        if current and rd.version_ge(current, version):
            if rd.version_key(current) > rd.version_key(version):
                print("本地是 %s（%s），比 release 的 %s 还新，不下载、不降级。"
                      % (current, local_broker_path(dest), version))
            else:
                print("本地已经是 %s（%s），不用下载 %s。"
                      % (current, local_broker_path(dest),
                         archive_asset["name"]))
            return 0

    if args.dry_run:
        print("演练：没有下载，也没有落地。去掉 --dry-run 就真装。")
        return 0

    if not os.path.isdir(dest):
        os.makedirs(dest)
    workdir = tempfile.mkdtemp(prefix="a2_broker_deploy_", dir=dest)
    try:
        archive = os.path.join(workdir, archive_asset["name"])
        sums_file = os.path.join(workdir, sums_asset["name"])

        print("下载 %s（%.1f MB）" % (archive_asset["name"],
                                    archive_asset.get("size", 0) / 1048576.0))
        rd.download(archive_asset["browser_download_url"], archive,
                    token=token, timeout=args.timeout)
        rd.download(sums_asset["browser_download_url"], sums_file,
                    token=token, timeout=args.timeout)

        if not args.no_verify:
            with open(sums_file, "rb") as f:
                sums_text = f.read().decode("utf-8", "replace")
            digest = rd.verify(archive, archive_asset["name"], sums_text)
            print("校验 sha256 通过（%s）" % digest[:16])
        else:
            print("跳过了 sha256 校验（--no-verify）")

        names = extract_broker(archive, platform_dir, workdir)
        print("解出 %s" % ", ".join(names))

        src = os.path.join(workdir, BINARY)
        path = local_broker_path(dest)
        backup = rd.install(src, path, keep_backup=not args.no_backup)
        size = os.path.getsize(path)
        print("装好 %s（%d 字节）%s" % (
            path, size, "，旧的挪到了 %s" % backup if backup else ""))
        reported = rd.deployed_version(path)
        if reported:
            print("     它自己说：%s" % reported)
    finally:
        shutil.rmtree(workdir, ignore_errors=True)

    print("")
    print("完成。")
    print("提醒：换掉二进制不会自己生效——跑着的那个还占着旧文件，"
          "要让 broker 单元重启一次。")
    return 0


if __name__ == "__main__":
    sys.exit(main())
