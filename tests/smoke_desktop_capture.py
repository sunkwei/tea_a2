#!/usr/bin/env python3
"""Linux 抓屏后端的两个毛病（不需要真的显示器）。

    python3 tests/smoke_desktop_capture.py [build-dir]

`--role desktop` 在 Linux 上的画面是**合成器的截图程序**给的（spectacle /
grim / gnome-screenshot / maim / scrot）。这个测试用假的截图程序把两件事
钉住：

1. **程序退出了，文件还没有写完** —— 合成器的截图程序有时把请求**转交给
   一个已经在运行的实例**（KDE 的 Spectacle 走 D-Bus），自己先退出，文件
   过一会儿才被写出来。后端以前读一次就下结论，拿到的是空文件，于是整个
   桌面角色**起不来**（"that is not a PNG"）。现在它等那个文件写完。
2. **一个工具不行就换一个** —— 装了但用不了的截图程序（没有合成器、没有
   权限、程序本身坏了）不该让整个角色死掉：后面的工具还要试。

这里**不需要真的屏幕**：画面是假工具给的 PNG。真的屏幕只用来让
`/dev/uinput` 那两个虚拟设备建起来（没有它就没有鼠标键盘），所以没有它
的时候这个测试跳过。

假的截图程序要能**排在真的前面**：合成器的截图程序按名字找（第一个能用的
就是它），所以 PATH 里只留假的那些 —— 真的那些所在的目录整个从 PATH 里拿掉，
而它们和 `sh` / `cp` / `sleep` 往往在同一个目录里，所以那几个命令**链接**
进假目录（跟 smoke_tunnel_desktop.py 里多屏那一段一个办法）。
"""

import os
import struct
import subprocess
import sys
import tempfile
import time
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from platform_gate import has_uinput, skip  # noqa: E402
from harness import find_binary, find_build, free_port  # noqa: E402

CHECKS = []


def check(name, ok, detail=""):
    CHECKS.append((name, bool(ok), detail))
    print("%s %s%s" % ("ok  " if ok else "FAIL", name,
                       "" if ok else "  [%s]" % detail[:400]))


def write_png(path, width=640, height=480):
    """一张纯色的 PNG（BGRA 的顺序，和屏幕一样）。"""
    rows = []
    for _ in range(height):
        row = bytearray([0])          # the filter type (none)
        for x in range(width):
            row += bytes((90, 60, 30, 255))
        rows.append(bytes(row))

    def chunk(kind, data):
        body = kind + data
        return (struct.pack(">I", len(data)) + body +
                struct.pack(">I", zlib.crc32(body) & 0xffffffff))

    png = b"\x89PNG\r\n\x1a\n"
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(b"".join(rows), 6))
    png += chunk(b"IEND", b"")
    with open(path, "wb") as handle:
        handle.write(png)


def link_command(folder, name):
    """A link to a command of the system (sh, cp, sleep ...)."""
    for base in ("/bin", "/usr/bin"):
        source = os.path.join(base, name)
        if os.path.exists(source):
            target = os.path.join(folder, name)
            if not os.path.exists(target):
                os.symlink(source, target)
            return True
    return False


def fake_path(env, fake):
    """A PATH where the real screenshot programs cannot be found.

    The folders that hold one of them are taken out of the PATH entirely
    (those folders hold ordinary commands too, so the few that are needed
    are linked into the fake folder).
    """
    real_tools = ("spectacle", "gnome-screenshot", "grim", "maim", "scrot")
    keep = []
    for folder in env.get("PATH", "").split(os.pathsep):
        if not folder:
            continue
        if any(os.path.exists(os.path.join(folder, tool)) for tool in real_tools):
            continue
        keep.append(folder)
    return fake + os.pathsep + os.pathsep.join(keep)


def make_tool(folder, name, script):
    path = os.path.join(folder, name)
    with open(path, "w") as handle:
        handle.write(script)
    os.chmod(path, 0o755)
    return path


def wait_for_log(path, pattern, seconds=30):
    deadline = time.time() + seconds
    text = ""
    while time.time() < deadline:
        try:
            with open(path, "r", errors="replace") as handle:
                text = handle.read()
        except OSError:
            text = ""
        if re.search(pattern, text):
            return text
        time.sleep(0.2)
    return text


import re  # noqa: E402  (used by wait_for_log)


def run_desktop(binary, env, work, label):
    """Start the desktop role and watch what it says about the screen.

    The broker address points at nothing: the desktop service comes up
    **before** the sidecar joins the room, so the line that says the
    desktop is listening is printed even when the broker is not there.
    """
    log = os.path.join(work, label + ".log")
    handle = open(log, "wb")
    proc = subprocess.Popen(
        [binary, "tunnel", "--role", "desktop",
         "--broker", "127.0.0.1:%d" % free_port(), "--wait-timeout", "20"],
        stdout=handle, stderr=subprocess.STDOUT, env=env, cwd=work)
    text = wait_for_log(log, r"the desktop is listening on|cannot start the desktop")
    try:
        proc.terminate()
        proc.wait(timeout=10)
    except subprocess.TimeoutExpired:
        proc.kill()
    handle.close()
    return text, log


def main():
    build = find_build(sys.argv[1] if len(sys.argv) > 1 else "")
    binary = find_binary(build, "tea_agent") or find_binary(build, "tea_a2")
    if not binary:
        skip("no tea_agent in %s" % build)
    if not has_uinput():
        skip("this account may not open /dev/uinput (no virtual mouse/keyboard)")

    work = tempfile.mkdtemp(prefix="smoke-desktop-capture-")
    picture = os.path.join(work, "fake.png")
    write_png(picture)

    # ---- 1. the file is written after the program is gone -----------------
    fake = os.path.join(work, "latebin")
    os.makedirs(fake, exist_ok=True)
    for command in ("sh", "cp", "sleep"):
        link_command(fake, command)
    make_tool(fake, "scrot",
              "#!/bin/sh\n"
              "for last; do :; done\n"
              ": > \"$last\"\n"          # the file is there, but empty
              "( sleep 2; cp '%s' \"$last\" ) &\n"   # ... and filled a moment later
              "exit 0\n" % picture)
    env = dict(os.environ)
    env["PATH"] = fake_path(env, fake)
    text, log = run_desktop(binary, env, work, "late")
    check("the desktop starts when the picture lands late",
          "the desktop is listening on" in text, text[-400:])
    check("the late picture is not read as a broken one",
          "that is not a PNG" not in text and "cannot start the desktop" not in text,
          text[-400:])

    # ---- 2. a tool that does not work is skipped ---------------------------
    fake2 = os.path.join(work, "badbin")
    os.makedirs(fake2, exist_ok=True)
    for command in ("sh", "cp"):
        link_command(fake2, command)
    # The first tool of the list that is in the PATH: it writes something
    # that is not a PNG at all.
    make_tool(fake2, "gnome-screenshot",
              "#!/bin/sh\n"
              "for last; do :; done\n"
              "echo 'this is not a picture' > \"$last\"\n"
              "exit 0\n")
    # The second one works.
    make_tool(fake2, "scrot",
              "#!/bin/sh\n"
              "for last; do :; done\n"
              "cp '%s' \"$last\"\n" % picture)
    env2 = dict(os.environ)
    env2["PATH"] = fake_path(env2, fake2)
    text2, log2 = run_desktop(binary, env2, work, "bad")
    check("a screenshot program that does not work is skipped",
          "the desktop is listening on" in text2, text2[-400:])

    failed = [c for c in CHECKS if not c[1]]
    print("\n%d/%d checks passed" % (len(CHECKS) - len(failed), len(CHECKS)))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
