#!/usr/bin/env python3
"""输入法（fcitx5 / ibus）和剪贴板：对面机器上的中文怎么打进去。

    python3 tests/smoke_desktop_ime.py [build-dir]

远程桌面有两个麻烦，这个测试把它们钉住（**不需要真的屏幕**）：

1. **对面开着输入法时，打进去的字母会被翻译** —— "hello" 出来是中文，
   而且候选框弹在对面的屏幕上（看画面的人得用键盘挑）。所以远端必须
   **知道**对面的输入法是什么、开没开，还要能**把它关掉**。
2. **键盘上没有的键打不进去** —— 中文、emoji 都不是键。所以整串文字
   只能走**剪贴板 + 粘贴**。

`src/tunnel_ime_linux.cpp` 就是干这两件事的：它用桌面上现成的程序问
输入法（`fcitx5-remote` / `fcitx-remote` / `ibus`），用 Klipper 的
D-Bus 接口（或 `wl-copy` / `xclip` / `xsel`）写剪贴板。

这里用**假的程序**把行为钉死（PATH 里只留假的）：

  * `fcitx5-remote` —— 状态放在一个文件里，`-o` / `-c` 把它改掉；
  * `gdbus` —— 把参数记下来（Klipper 的调用就是走它）。

于是能查：

  * `probe()` 认得出 fcitx5，答对开/关；
  * `set_active()` 真的去调 `-o` / `-c`；
  * 写剪贴板时**参数是 GVariant 的字符串字面量** —— 这一条最容易错：
    gdbus 把参数当 GVariant 读，`"C:\\temp"` 原样丢进去会变成
    `"C:temp"`（反斜杠被当成转义吃掉了）。中文、空格、换行都得原样过去。

另外查一下协议那头接上了：设备端认 `"text"` / `"ime"` 两种事件，
网页端有输入框和输入法开关。
"""

import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from platform_gate import IS_LINUX, skip  # noqa: E402

CHECKS = []


def check(name, ok, detail=""):
    CHECKS.append((name, bool(ok), detail))
    print("%s %s%s" % ("ok  " if ok else "FAIL", name,
                       "" if ok else "  [%s]" % detail[:400]))


def skip_all(reason):
    skip(reason)


# ---------------------------------------------------------------------------
# The C++ driver: it links the IME module and does what the test says.
# ---------------------------------------------------------------------------

DRIVER = r"""
#include <cstdio>
#include <string>

#include "tunnel_ime_linux.h"

namespace {

std::string hex(const std::string& text) {
  static const char* digits = "0123456789abcdef";
  std::string out;
  for (std::size_t i = 0; i < text.size(); i++) {
    const unsigned char ch = static_cast<unsigned char>(text[i]);
    out += digits[ch >> 4];
    out += digits[ch & 0x0f];
  }
  return out;
}

}  // namespace

int main(int argc, char** argv) {
  const std::string command = argc > 1 ? argv[1] : "probe";
  if (command == "probe") {
    tea_tunnel::ImeInfo info;
    tea_tunnel::linux_ime::probe(&info);
    printf("kind=%s\n", info.kind.c_str());
    printf("active=%d\n", info.active ? 1 : 0);
    printf("supported=%d\n", info.supported ? 1 : 0);
    return 0;
  }
  if (command == "set") {
    const bool active = argc > 2 && std::string(argv[2]) == "1";
    std::string err;
    const bool ok = tea_tunnel::linux_ime::set_active(active, &err);
    printf("ok=%d\n", ok ? 1 : 0);
    printf("err=%s\n", err.c_str());
    return ok ? 0 : 1;
  }
  if (command == "write") {
    const std::string text = argc > 2 ? argv[2] : "";
    std::string err;
    const bool ok = tea_tunnel::linux_ime::write_clipboard(text, &err);
    printf("ok=%d\n", ok ? 1 : 0);
    printf("err=%s\n", err.c_str());
    return ok ? 0 : 1;
  }
  if (command == "read") {
    std::string out;
    const bool ok = tea_tunnel::linux_ime::read_clipboard(&out);
    printf("ok=%d\n", ok ? 1 : 0);
    printf("text=%s\n", hex(out).c_str());
    return ok ? 0 : 1;
  }
  return 2;
}
"""


def build_driver(work):
    """Compile the driver against the IME module."""
    source = os.path.join(work, "driver.cpp")
    with open(source, "w", encoding="utf-8") as handle:
        handle.write(DRIVER)
    binary = os.path.join(work, "ime_driver")
    command = ["g++", "-std=c++17", "-O0", "-I", os.path.join(ROOT, "src"),
               source, os.path.join(ROOT, "src", "tunnel_ime_linux.cpp"),
               "-o", binary, "-lpthread"]
    result = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if result.returncode != 0:
        return None, result.stdout.decode("utf-8", "replace")
    return binary, ""


# ---------------------------------------------------------------------------
# The fake programs of the desktop.
# ---------------------------------------------------------------------------

FAKE_FCITX = r"""#!/bin/sh
# The state of the input method: 0 = not running, 1 = inactive, 2 = on.
state="${FAKE_FCITX_STATE:-/dev/null}"
log="${FAKE_FCITX_LOG:-/dev/null}"
case "$1" in
  -o) echo 2 > "$state"; echo "-o" >> "$log"; exit 0 ;;
  -c) echo 1 > "$state"; echo "-c" >> "$log"; exit 0 ;;
esac
cat "$state" 2>/dev/null || echo 0
"""

FAKE_GDBUS = r"""#!/bin/sh
# Record what Klipper was asked to do.
log="${FAKE_GDBUS_LOG:-/dev/null}"
for argument in "$@"; do
  printf '%s\n' "$argument" >> "$log"
done
printf -- '---\n' >> "$log"
case "$*" in
  *getClipboardContents*)
    printf "('%s',)\n" "$(cat "${FAKE_CLIPBOARD_FILE:-/dev/null}" 2>/dev/null)"
    ;;
esac
exit 0
"""


def write_fake(directory, name, body):
    path = os.path.join(directory, name)
    with open(path, "w", encoding="utf-8") as handle:
        handle.write(body)
    os.chmod(path, 0o755)
    return path


def run_driver(binary, work, arguments):
    """Run the driver with the fake programs first on the PATH."""
    environment = dict(os.environ)
    environment["PATH"] = work + os.pathsep + environment.get("PATH", "")
    environment["FAKE_FCITX_STATE"] = os.path.join(work, "fcitx.state")
    environment["FAKE_FCITX_LOG"] = os.path.join(work, "fcitx.log")
    environment["FAKE_GDBUS_LOG"] = os.path.join(work, "gdbus.log")
    environment["FAKE_CLIPBOARD_FILE"] = os.path.join(work, "clipboard.txt")
    result = subprocess.run([binary] + arguments, stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE, env=environment)
    return result.returncode, result.stdout.decode("utf-8", "replace")


def parse(output):
    values = {}
    for line in output.splitlines():
        if "=" in line:
            key, value = line.split("=", 1)
            values[key] = value
    return values


def unhex(text):
    return bytes.fromhex(text).decode("utf-8", "replace")


def main():
    if not IS_LINUX:
        skip_all("the IME module is the Linux one")
    if shutil.which("g++") is None:
        skip_all("no C++ compiler here")

    work = tempfile.mkdtemp(prefix="tea-ime-")
    try:
        binary, why = build_driver(work)
        if binary is None:
            print("skip  (cannot compile the IME driver: %s)" % why.strip()[:200])
            return 77

        write_fake(work, "fcitx5-remote", FAKE_FCITX)
        write_fake(work, "gdbus", FAKE_GDBUS)

        # 1. The input method is found, and it is on.
        with open(os.path.join(work, "fcitx.state"), "w", encoding="utf-8") as handle:
            handle.write("2")
        code, output = run_driver(binary, work, ["probe"])
        values = parse(output)
        check("the input method is found", values.get("kind") == "fcitx5",
              "kind=%r" % values.get("kind"))
        check("an input method that is on is reported as on",
              values.get("active") == "1", "active=%r" % values.get("active"))
        check("an input method can be switched",
              values.get("supported") == "1", "supported=%r" % values.get("supported"))

        # 2. An input method that is off is reported as off.
        with open(os.path.join(work, "fcitx.state"), "w", encoding="utf-8") as handle:
            handle.write("1")
        code, output = run_driver(binary, work, ["probe"])
        values = parse(output)
        check("an input method that is off is reported as off",
              values.get("active") == "0", "active=%r" % values.get("active"))

        # 3. Switching it on and off really calls the program.
        log = os.path.join(work, "fcitx.log")
        if os.path.exists(log):
            os.remove(log)
        code, output = run_driver(binary, work, ["set", "1"])
        called = ""
        if os.path.exists(log):
            with open(log, encoding="utf-8") as handle:
                called = handle.read().strip()
        check("switching the input method on calls it with -o",
              code == 0 and called == "-o", "called=%r code=%d" % (called, code))
        with open(os.path.join(work, "fcitx.state"), encoding="utf-8") as handle:
            state = handle.read().strip()
        check("the input method really is on afterwards", state == "2", "state=%r" % state)

        if os.path.exists(log):
            os.remove(log)
        code, output = run_driver(binary, work, ["set", "0"])
        called = ""
        if os.path.exists(log):
            with open(log, encoding="utf-8") as handle:
                called = handle.read().strip()
        check("switching the input method off calls it with -c",
              code == 0 and called == "-c", "called=%r code=%d" % (called, code))

        # 4. The clipboard: the text goes in as a GVariant string.
        log = os.path.join(work, "gdbus.log")
        if os.path.exists(log):
            os.remove(log)
        code, output = run_driver(binary, work, ["write", "你好 世界"])
        check("the clipboard can be written", code == 0, output.strip())
        argument = ""
        if os.path.exists(log):
            with open(log, encoding="utf-8") as handle:
                lines = [line for line in handle.read().split("\n") if line]
            # The last argument before the separator is the text.
            if "---" in lines:
                separator = lines.index("---")
                if separator > 0:
                    argument = lines[separator - 1]
        check("the text is a GVariant string (it is quoted)",
              argument.startswith('"') and argument.endswith('"'),
              "argument=%r" % argument)
        check("the Chinese text and the space are kept",
              argument == '"你好 世界"', "argument=%r" % argument)

        # 5. A backslash: gdbus reads the argument as GVariant, so an
        #    unescaped backslash would be eaten.
        if os.path.exists(log):
            os.remove(log)
        code, output = run_driver(binary, work, ["write", "C:\\temp\\x"])
        argument = ""
        if os.path.exists(log):
            with open(log, encoding="utf-8") as handle:
                lines = [line for line in handle.read().split("\n") if line]
            if "---" in lines:
                separator = lines.index("---")
                if separator > 0:
                    argument = lines[separator - 1]
        check("a backslash is escaped (gdbus eats an unescaped one)",
              argument == '"C:\\\\temp\\\\x"', "argument=%r" % argument)

        # 6. Reading the clipboard back.
        with open(os.path.join(work, "clipboard.txt"), "w", encoding="utf-8") as handle:
            handle.write("hello 中文")
        code, output = run_driver(binary, work, ["read"])
        values = parse(output)
        check("the clipboard can be read", code == 0 and values.get("ok") == "1",
              output.strip())
        check("the text comes back as it was",
              unhex(values.get("text", "")) == "hello 中文",
              "text=%r" % unhex(values.get("text", "")))

        # 7. The protocol end of it: the device side knows the two events,
        #    and the page has the text field and the input method switch.
        service = os.path.join(ROOT, "src", "tunnel_desktop_service.cpp")
        with open(service, encoding="utf-8") as handle:
            source = handle.read()
        check("the device side takes a whole text", 'type == "text"' in source)
        check("the device side can switch the input method", 'type == "ime"' in source)
        check("the device side says what the input method is", 'body["ime"]' in source)

        page = os.path.join(ROOT, "web", "tunnel_desktop.html")
        with open(page, encoding="utf-8") as handle:
            html = handle.read()
        check("the page has a field for the text", 'id="textline"' in html)
        check("the page has a switch for the input method", 'id="imebtn"' in html)

        script = os.path.join(ROOT, "web", "tunnel_desktop.js")
        with open(script, encoding="utf-8") as handle:
            javascript = handle.read()
        check("the page sends the text", "t: 'text'" in javascript)
        check("the page sends the input method switch", "t: 'ime'" in javascript)
    finally:
        shutil.rmtree(work, ignore_errors=True)

    failed = [name for name, ok, _ in CHECKS if not ok]
    print("%d checks, %d failed" % (len(CHECKS), len(failed)))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
