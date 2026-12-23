#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""给 makeself 的 header 打补丁 —— 嵌入式设备（BusyBox）上必须打。

makeself 2.4.5 的 header 有四个坑，都会让自解压包在 BusyBox 设备上直接失败：

1) 不认识的 flag 一律报 "Unrecognized flag" 退出
   ⇒ 我们的 --mqtt/--name/--show_name/--auto_upgrade 永远传不到安装脚本。

2) 取归档字节用 GNU dd 的 ibs/obs/conv=sync
   ⇒ BusyBox 的精简 dd 没有这些选项，取到的是错位的字节：
      MD5 校验直接失败，即便跳过校验，解压出来的也是乱码。
   改用 tail -c：GNU 与 BusyBox 语义完全一致（归档成员接在文件末尾）。

3) tty -s 在 BusyBox 上仍会往 stdout 打 "not a tty" 噪音（非致命，但吓人）。

4) header 在 heredoc 里，$ 与反引号都要写成 \$ 和 \` —— 本脚本直接照抄模板的
   写法，改的时候别把它们写成裸的 $ / `。

每个补丁都用「锚点必须恰好命中一次」把守：命中 0 次或多次都直接报错退出，
不静默跳过 —— 静默跳过会让人以为补丁生效了（栽过：\t 在 raw string 里不是 TAB）。
"""

import io
import re
import sys


def main():
    if len(sys.argv) != 2:
        sys.exit("用法: patch_header.py <header 文件>")
    path = sys.argv[1]
    s = io.open(path, encoding="utf-8").read()

    def sub(pattern, repl, tag, count=1):
        """替换；锚点必须恰好命中 count 次。repl 是函数（避免反斜杠被当转义）。"""
        nonlocal s
        new, n = re.subn(pattern, repl, s, flags=re.S)
        if n != count:
            sys.exit("锚点 %s: 命中 %d 次（要求恰好 %d 次）" % (tag, n, count))
        s = new

    # ---- 1) 未知 flag 透传给内嵌脚本 --------------------------------------
    def _unknown(m):
        return (
            "    -*)\n"
            "\t# 不认识的 flag 留给内嵌脚本（--auto_upgrade/--mqtt/--name/...）。\n"
            "\t# 原版在这里报错退出，那样这些参数永远传不到安装脚本。\n"
            "\tbreak ;;\n"
        )

    sub(
        r"    -\*\)\n\techo Unrecognized flag : \"\\\$1\" >&2\n\tMS_Help\n\texit 1\n\t;;\n",
        _unknown,
        "unknown-flag",
    )

    # ---- 2) --help 也交给内嵌脚本 -----------------------------------------
    def _help(m):
        return (
            "    -h | --help)\n"
            "\t# 交给内嵌脚本打印它自己的用法（archive 层选项仍可用 --info/--list/--check）。\n"
            "\tbreak ;;\n"
        )

    sub(
        r"    -h \| --help\)\n\tMS_Help\n\texit 0\n\t;;\n",
        _help,
        "help",
    )

    # ---- 3) 取字节改成 tail -c（GNU / BusyBox 一致）----------------------
    # 注意下面这段是写进 header 模板的：$ 要写成 \$，反引号要写成 \`
    new_dd = r"""MS_bytes()
{
    # \$1=文件 \$2=偏移 \$3=长度 ⇒ 输出 [偏移, 偏移+长度) 这一段字节。
    # GNU dd 的 ibs/obs/conv=sync 在 BusyBox 的精简 dd 上不存在 ⇒ 原实现取到的
    # 字节是错位的（MD5 校验失败、解压出乱码）。归档成员接在文件末尾时改用
    # tail -c：GNU 与 BusyBox 语义完全一致。
    MS_bsz=\`wc -c < "\$1" 2>/dev/null\`
    if test -n "\$MS_bsz" && test \`expr "\$2" + "\$3" 2>/dev/null\` = "\$MS_bsz" 2>/dev/null; then
        tail -c "\$3" "\$1" 2>/dev/null
        return 0
    fi
    # 多段归档才会走到这里：退回原实现。
    blocks=\`expr \$3 / 1024\`
    bytes=\`expr \$3 % 1024\`
    if dd if=/dev/zero of=/dev/null count=1 ibs=512 obs=512 conv=sync 2> /dev/null; then
        dd if="\$1" ibs=\$2 skip=1 obs=1024 conv=sync 2> /dev/null | \\
        { test \$blocks -gt 0 && dd ibs=1024 obs=1024 count=\$blocks ; \\
          test \$bytes  -gt 0 && dd ibs=1 obs=1024 count=\$bytes ; } 2> /dev/null
    else
        dd if="\$1" bs=\$2 skip=1 2> /dev/null
    fi
}

MS_dd()
{
    MS_bytes "\$@"
}
"""
    sub(r"MS_dd\(\)\n\{\n.*?\n\}\n", lambda m: new_dd, "MS_dd")

    new_prog = r"""MS_dd_Progress()
{
    # 便携分支同 MS_bytes：BusyBox 上原实现的 dd 取到的是错位字节。
    MS_Printf "     0%% " 1>&2
    MS_bytes "\$@"
    MS_Printf "\b\b\b\b\b\b\b" 1>&2
    MS_Printf " 100%%  " 1>&2
}
"""
    sub(r"MS_dd_Progress\(\)\n\{\n.*?\n\}\n", lambda m: new_prog, "MS_dd_Progress")

    # ---- 4) tty -s 的噪音 -------------------------------------------------
    def _tty(m):
        return (
            "    if tty -s >/dev/null 2>&1; then "
            + m.group(1)
            + "# Do we have a terminal? (BusyBox 仍会打噪音)"
        )

    sub(
        r"    if tty -s; then( +)# Do we have a terminal\?",
        _tty,
        "tty-s",
    )

    io.open(path, "w", encoding="utf-8").write(s)
    print("  patched header: 未知 flag 透传 / --help 透传 / 取字节用 tail -c / tty 噪音")


if __name__ == "__main__":
    main()
