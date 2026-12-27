#!/usr/bin/env python3
"""Linux 桌面后端的键码表：字母和数字的键码不能算出来，只能查表。

    python3 tests/smoke_desktop_keys.py [build-dir]

键盘的键码是**键在键盘上的位置**，不是它在字母表里的位置：内核把字母按键
的**物理位置**编号，所以 'a' 是 30、'b' 是 48、'z' 是 44 —— 字母表上相邻
的键，编号差得很远。

于是有一条铁律：**一个字母的键码，就是那个字母自己的 KEY_ 常量**
（KEY_A、KEY_B、……KEY_Z）。数字也一样：'1' 是 KEY_1，'0' 是 KEY_0，而
shift+1 敲出来的 '!' 用的还是 KEY_1 这一个键。

以前 C++ 那边的后端是这么算的：

    *code = KEY_A + (c - 'a');      // 字母表上的偏移

这个式子只有 'a' 是对的（'a' 恰好是 30），其余 25 个字母全错：'b' 算成 31
（那是 's' 的键）、'z' 算成 55（那是 '*' 的键）。**在远端敲字母会敲出错
的字母**，而这个错在屏幕上完全看不出来 —— 键还是被按下去了，只是按错了键。

这个测试钉住两件事：

1. **C++ 后端**（`src/tunnel_desktop_linux.cpp`）：键码不能靠偏移算出来，
   每个字母/数字得用自己那个键；移位符号跟它的数字/字母共用一个键。
2. **扩展层**（`sched/a2_ext_py/desktop_linux.py`）的兜底表：同样的映射。

两边的表本来就不该漂移，所以这里用同一份标准去比。

真值从内核的头文件来（`linux/input-event-codes.h`）：那里的 KEY_ 常量就是
键码本身。头文件不在（不是开发机）时，用一张内置的对照表。
"""

import io
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from platform_gate import skip  # noqa: E402

CHECKS = []

# The letters: the key of a letter is the key of that letter.
LETTERS = "abcdefghijklmnopqrstuvwxyz"
# The digits: '1' is the 1 key, '0' is the 0 key.
DIGITS = "0123456789"
# What shift+digit gives on a US keyboard: the same key, with shift.
SHIFTED_DIGITS = {
    "1": "!", "2": "@", "3": "#", "4": "$", "5": "%",
    "6": "^", "7": "&", "8": "*", "9": "(", "0": ")",
}
# The punctuation: a key with a second character, and the name of that key.
PUNCTUATION = {
    "-": ("_", "KEY_MINUS"), "=": ("+", "KEY_EQUAL"),
    "[": ("{", "KEY_LEFTBRACE"), "]": ("}", "KEY_RIGHTBRACE"),
    "\\": ("|", "KEY_BACKSLASH"), ";": (":", "KEY_SEMICOLON"),
    "'": ('"', "KEY_APOSTROPHE"), "`": ("~", "KEY_GRAVE"),
    ",": ("<", "KEY_COMMA"), ".": (">", "KEY_DOT"),
    "/": ("?", "KEY_SLASH"), " ": (" ", "KEY_SPACE"),
}

# The key codes of the keys, when the kernel's header is not there.  These
# are the numbers in linux/input-event-codes.h.
FALLBACK_CODES = {
    "KEY_0": 11, "KEY_1": 2, "KEY_2": 3, "KEY_3": 4, "KEY_4": 5,
    "KEY_5": 6, "KEY_6": 7, "KEY_7": 8, "KEY_8": 9, "KEY_9": 10,
    "KEY_A": 30, "KEY_B": 48, "KEY_C": 46, "KEY_D": 32, "KEY_E": 18,
    "KEY_F": 33, "KEY_G": 34, "KEY_H": 35, "KEY_I": 23, "KEY_J": 36,
    "KEY_K": 37, "KEY_L": 38, "KEY_M": 50, "KEY_N": 49, "KEY_O": 24,
    "KEY_P": 25, "KEY_Q": 16, "KEY_R": 19, "KEY_S": 31, "KEY_T": 20,
    "KEY_U": 22, "KEY_V": 47, "KEY_W": 17, "KEY_X": 45, "KEY_Y": 21,
    "KEY_Z": 44,
    "KEY_MINUS": 12, "KEY_EQUAL": 13, "KEY_LEFTBRACE": 26,
    "KEY_RIGHTBRACE": 27, "KEY_BACKSLASH": 43, "KEY_SEMICOLON": 39,
    "KEY_APOSTROPHE": 40, "KEY_GRAVE": 41, "KEY_COMMA": 51, "KEY_DOT": 52,
    "KEY_SLASH": 53, "KEY_SPACE": 57,
}

# One entry of the C++ table: a key, its second character and its name.
CPP_ENTRY = re.compile(
    r"\{\s*'((?:[^'\\]|\\.)*)'\s*,\s*'((?:[^'\\]|\\.)*)'\s*,\s*(KEY_[A-Z0-9_]+)\s*\}")
# A quoted character, with either kind of quote ('"' is the usual way to
# write a double quote).  The number after it is the key code.
PY_LITERAL = re.compile(r"'(?:[^'\\]|\\.)*'|\"(?:[^\"\\]|\\.)*\"")


def check(name, ok, detail=""):
    CHECKS.append((name, bool(ok), detail))
    print("%s %s%s" % ("ok  " if ok else "FAIL", name,
                       "" if ok else "  [%s]" % detail[:400]))


def unescape(text):
    """What a C or Python escape in a character literal means."""
    out = []
    index = 0
    while index < len(text):
        char = text[index]
        if char == "\\" and index + 1 < len(text):
            nxt = text[index + 1]
            out.append({"n": "\n", "t": "\t", "r": "\r", "0": "\0"}.get(nxt, nxt))
            index += 2
            continue
        out.append(char)
        index += 1
    return "".join(out)


def kernel_codes():
    """The key codes, from the kernel's own header when it is there."""
    for path in ("/usr/include/linux/input-event-codes.h",
                 "/usr/include/linux/input.h"):
        if not os.path.exists(path):
            continue
        try:
            text = io.open(path, encoding="utf-8", errors="replace").read()
        except OSError:
            continue
        codes = {}
        for match in re.finditer(r"^#define\s+(KEY_[A-Z0-9_]+)\s+(\d+)\s*$",
                                 text, re.M):
            codes[match.group(1)] = int(match.group(2))
        if codes:
            return codes, path
    return dict(FALLBACK_CODES), "(the built-in table)"


def cpp_source():
    return io.open(os.path.join(ROOT, "src", "tunnel_desktop_linux.cpp"),
                   encoding="utf-8").read()


def cpp_table():
    """The table of the C++ backend: (plain, shifted, key name) per key."""
    source = cpp_source()
    match = re.search(r"const UsKey kUsKeys\[\] = \{(.*?)\};", source, re.S)
    if not match:
        return None
    entries = []
    for row in CPP_ENTRY.finditer(match.group(1)):
        entries.append((unescape(row.group(1)), unescape(row.group(2)),
                        row.group(3)))
    return entries


def cpp_counts_codes_by_offset():
    """Does the C++ backend still count the key codes from KEY_A?

    The kernel numbers the keys by where they sit on the board, so the
    letters cannot be counted from one another.  This is how the bug
    looked, and catching it is the point of the test.
    """
    source = cpp_source()
    return re.findall(r"KEY_[A-Z0-9_]+\s*\+\s*\(?\s*c\s*-\s*'[a-z0-9]'\s*\)?",
                      source)


def cpp_reads_the_keymap():
    """Does the C++ backend ask the X server for the layout?

    Then the key codes come from the machine itself and there is no table
    to check here.
    """
    return bool(re.search(r"XGetKeyboardMapping|XkbGetMap|keysym", cpp_source()))


def python_tables():
    """The fallback tables of the extension layer."""
    source = io.open(os.path.join(ROOT, "sched", "a2_ext_py", "desktop_linux.py"),
                      encoding="utf-8").read()
    text = re.search(r"_US_TEXT = \{(.*?)\n\}", source, re.S)
    shifted = re.search(r"_US_SHIFTED = \{(.*?)\n\}", source, re.S)
    if not text or not shifted:
        return None, None
    return parse_pairs(text.group(1)), parse_pairs(shifted.group(1))


def parse_pairs(body):
    """The character and key code pairs of a Python table."""
    pairs = {}
    for literal in PY_LITERAL.finditer(body):
        tail = body[literal.end():]
        number = re.match(r"\s*:\s*(\d+)", tail)
        if not number:
            continue
        char = unescape(literal.group(0)[1:-1])
        pairs[char] = int(number.group(1))
    return pairs


def main():
    if sys.platform == "win32":
        skip("the key codes of the kernel are not on Windows")
    if not os.path.exists(os.path.join(ROOT, "src", "tunnel_desktop_linux.cpp")):
        skip("this is not the Linux tree")

    codes, where = kernel_codes()
    print("the key codes come from %s" % where)

    # ---- 1. the C++ backend ------------------------------------------------
    offsets = cpp_counts_codes_by_offset()
    check("the key codes are not counted from KEY_A",
          not offsets, "; ".join(offsets))

    entries = cpp_table()
    if cpp_reads_the_keymap():
        print("skip  the C++ backend asks the X server for the layout")
    elif entries is None:
        check("the C++ backend has a table of key codes", False,
              "there is none, so the letters cannot be typed")
    else:
        check("the C++ backend has a table of key codes", True)

        by_plain = {}
        for plain, shifted, name in entries:
            by_plain.setdefault(plain, []).append((shifted, name))

        wrong = []
        for letter in LETTERS:
            rows = by_plain.get(letter, [])
            if len(rows) != 1:
                wrong.append("%r: %d rows" % (letter, len(rows)))
                continue
            shifted, name = rows[0]
            want = "KEY_" + letter.upper()
            if name != want:
                wrong.append("%r uses %s, it has to use %s" % (letter, name, want))
            elif codes.get(name) is None:
                wrong.append("%r: %s is not a key the kernel knows" % (letter, name))
            elif shifted != letter.upper():
                wrong.append("%r with shift gives %r" % (letter, shifted))
        check("every letter uses the key of that letter",
              not wrong, "; ".join(wrong))

        wrong = []
        for digit in DIGITS:
            rows = by_plain.get(digit, [])
            if len(rows) != 1:
                wrong.append("%r: %d rows" % (digit, len(rows)))
                continue
            shifted, name = rows[0]
            want = "KEY_" + digit
            if name != want:
                wrong.append("%r uses %s, it has to use %s" % (digit, name, want))
            elif shifted != SHIFTED_DIGITS[digit]:
                wrong.append("shift+%r gives %r, it gives %r"
                             % (digit, shifted, SHIFTED_DIGITS[digit]))
        check("every digit uses the key of that digit, shift included",
              not wrong, "; ".join(wrong))

        wrong = []
        for plain, (shifted, key_name) in PUNCTUATION.items():
            rows = by_plain.get(plain, [])
            if len(rows) != 1:
                wrong.append("%r: %d rows" % (plain, len(rows)))
                continue
            got, name = rows[0]
            if got != shifted:
                wrong.append("%r with shift gives %r" % (plain, got))
            if name != key_name:
                wrong.append("%r uses %s, it has to use %s" % (plain, name, key_name))
            if codes.get(name) is None:
                wrong.append("%r: %s is not a key the kernel knows" % (plain, name))
        check("the punctuation keys have their second character",
              not wrong, "; ".join(wrong))

        wrong = []
        for plain, shifted, name in entries:
            if codes.get(name) is None:
                wrong.append("%s is not a key the kernel knows" % name)
        check("every key of the table is a key the kernel knows",
              not wrong, "; ".join(wrong))

    # ---- 2. the extension layer -------------------------------------------
    plain_table, shifted_table = python_tables()
    if plain_table is None:
        print("skip  the extension layer has no fallback table")
    else:
        wrong = []
        for letter in LETTERS:
            want = codes.get("KEY_" + letter.upper())
            if plain_table.get(letter) != want:
                wrong.append("%r: %r, it has to be %r"
                             % (letter, plain_table.get(letter), want))
        check("the extension layer's letters have the same codes",
              not wrong, "; ".join(wrong))

        wrong = []
        for digit in DIGITS:
            want = codes.get("KEY_" + digit)
            if plain_table.get(digit) != want:
                wrong.append("%r: %r, it has to be %r"
                             % (digit, plain_table.get(digit), want))
            shifted = SHIFTED_DIGITS[digit]
            if shifted_table.get(shifted) != want:
                wrong.append("shift+%r (%r): %r, it has to be %r"
                             % (digit, shifted, shifted_table.get(shifted), want))
        check("the extension layer's digits have the same codes",
              not wrong, "; ".join(wrong))

        wrong = []
        for plain, (shifted, key_name) in PUNCTUATION.items():
            want = codes.get(key_name)
            if plain_table.get(plain) != want:
                wrong.append("%r: %r, it has to be %r"
                             % (plain, plain_table.get(plain), want))
            # A key whose second character is itself (the space) is only in
            # the plain table: shift+space is a space.
            if shifted != plain and shifted_table.get(shifted) != want:
                wrong.append("shift+%r (%r): %r, it has to be %r"
                             % (plain, shifted, shifted_table.get(shifted), want))
        check("the extension layer's punctuation has the same codes",
              not wrong, "; ".join(wrong))

    # ---- 3. the two tables must not drift apart ---------------------------
    entries = cpp_table()
    if entries and plain_table:
        cpp_codes = {}
        for plain, shifted, name in entries:
            cpp_codes[plain] = codes.get(name)
            cpp_codes[shifted] = codes.get(name)
        wrong = []
        for char, value in plain_table.items():
            if char in cpp_codes and cpp_codes[char] != value:
                wrong.append("%r: C++ %r, the extension layer %r"
                             % (char, cpp_codes[char], value))
        check("the C++ backend and the extension layer agree",
              not wrong, "; ".join(wrong))

    failed = [c for c in CHECKS if not c[1]]
    print("\n%d/%d checks passed" % (len(CHECKS) - len(failed), len(CHECKS)))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
