#!/usr/bin/env python3
"""PNG 解码：截图程序写出来的行滤波器，要按规范解回去。

    python3 tests/smoke_tunnel_png.py

Linux 桌面后端的画面是合成器的截图程序给的 PNG（spectacle / grim /
gnome-screenshot / maim）。真实截图里的行几乎都带滤波器 —— 每一行像素前面
有一个字节说是哪种滤波（none / sub / up / average / paeth），解码要把这一行
的差值加回预测值。

`src/tunnel_png.cpp` 的 Paeth 预测以前算错了：它想用一个表达式凑出「三个
距离里最近的那个」，凑出来的却是别的预测值。画面不会报错、颜色也还是那些
颜色，只是一块像素的误差会被右边和下边的像素**继承**下去，看起来像整个
画面对角线方向拖了一道影子（很容易误以为是 stride / linesize 错了）。

以前的测试都用 filter 0（none）写 PNG，这个分支从来没被走过。这里用
Python 按 PNG 规范自己编码五种滤波器，再让 C++ 解码器解出来，逐字节对比。
"""

import os
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from platform_gate import skip  # noqa: E402

CHECKS = []


def check(name, ok, detail=""):
    CHECKS.append((name, bool(ok), detail))
    print("%s %s%s" % ("ok  " if ok else "FAIL", name,
                       "" if ok else "  [%s]" % detail[:400]))


DRIVER = r"""
#include <cstdio>
#include <string>

#include "tunnel_png.h"

int main(int argc, char** argv) {
  if (argc < 3) return 2;
  tea_tunnel::PngImage image;
  std::string err;
  if (!tea_tunnel::png_read_file(argv[1], &image, &err)) {
    std::fprintf(stderr, "err=%s\n", err.c_str());
    return 1;
  }
  std::printf("%d %d\n", image.width, image.height);
  std::FILE* out = std::fopen(argv[2], "wb");
  if (out == nullptr) return 1;
  std::fwrite(image.bgra.data(), 1, image.bgra.size(), out);
  std::fclose(out);
  return 0;
}
"""


def build_driver(work):
    """Compile the driver against src/tunnel_png.cpp + miniz."""
    gxx = shutil.which("g++")
    cc = shutil.which("gcc") or shutil.which("cc")
    if gxx is None or cc is None:
        return None, "no C++ / C compiler here"
    source = os.path.join(work, "driver.cpp")
    with open(source, "w", encoding="utf-8") as handle:
        handle.write(DRIVER)
    miniz_obj = os.path.join(work, "miniz.o")
    miniz = os.path.join(ROOT, "3rd", "miniz", "miniz.c")
    first = subprocess.run([cc, "-O1", "-I", os.path.join(ROOT, "3rd", "miniz"),
                            "-c", miniz, "-o", miniz_obj],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if first.returncode != 0:
        return None, first.stdout.decode("utf-8", "replace")
    binary = os.path.join(work, "png_driver")
    second = subprocess.run([gxx, "-std=c++17", "-O0",
                             "-I", os.path.join(ROOT, "src"),
                             "-I", os.path.join(ROOT, "3rd", "miniz"),
                             source, os.path.join(ROOT, "src", "tunnel_png.cpp"),
                             miniz_obj, "-o", binary],
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if second.returncode != 0:
        return None, second.stdout.decode("utf-8", "replace")
    return binary, ""


# ---- PNG 编码：按规范写上五种行滤波器 ---------------------------------------

def paeth(a, b, c):
    p = a + b - c
    pa = abs(p - a)
    pb = abs(p - b)
    pc = abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    if pb <= pc:
        return b
    return c


def filter_row(kind, row, previous, bpp):
    out = bytearray([kind])
    for i in range(len(row)):
        left = row[i - bpp] if i >= bpp else 0
        up = previous[i] if previous is not None else 0
        up_left = previous[i - bpp] if (previous is not None and i >= bpp) else 0
        if kind == 0:
            pred = 0
        elif kind == 1:
            pred = left
        elif kind == 2:
            pred = up
        elif kind == 3:
            pred = (left + up) // 2
        elif kind == 4:
            pred = paeth(left, up, up_left)
        else:
            raise ValueError(kind)
        out.append((row[i] - pred) & 0xff)
    return bytes(out)


def encode_png(width, height, pixels, filters, colour=6):
    """pixels 是 RGBA（colour=6）或 RGB（colour=2）的原始字节。"""
    bpp = 4 if colour == 6 else 3
    stride = width * bpp
    raw = bytearray()
    previous = None
    for y in range(height):
        row = pixels[y * stride:(y + 1) * stride]
        raw += filter_row(filters[y % len(filters)], row, previous, bpp)
        previous = row

    def chunk(kind, data):
        body = kind + data
        return (struct.pack(">I", len(data)) + body +
                struct.pack(">I", zlib.crc32(body) & 0xffffffff))

    png = b"\x89PNG\r\n\x1a\n"
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, colour, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(bytes(raw), 6))
    png += chunk(b"IEND", b"")
    return png


def expected_bgra(pixels, width, height, colour=6):
    bpp = 4 if colour == 6 else 3
    out = bytearray()
    for i in range(width * height):
        p = pixels[i * bpp:(i + 1) * bpp]
        if colour == 6:
            out += bytes((p[2], p[1], p[0], p[3]))
        else:
            out += bytes((p[2], p[1], p[0], 255))
    return bytes(out)


def noise_pixels(width, height, colour=6, seed=0x12345678):
    """确定性的伪随机像素，边界和行内差值都有。"""
    bpp = 4 if colour == 6 else 3
    out = bytearray()
    for _ in range(width * height * bpp):
        seed = (1103515245 * seed + 12345) & 0x7fffffff
        out.append((seed >> 16) & 0xff)
    return bytes(out)


def screenshot_like(width, height, colour=6):
    """像一张截图：左半是渐变底色，右上有几块边框分明的窗口。"""
    bpp = 4 if colour == 6 else 3
    out = bytearray(width * height * bpp)
    for y in range(height):
        for x in range(width):
            base = (x * 3 + y * 5) & 0xff
            r, g, b = base, (base + 40) & 0xff, (base + 90) & 0xff
            if x > width // 2 and 2 <= y < height - 2:
                r, g, b = (240, 240, 240) if (x + y) % 7 else (30, 30, 30)
            at = (y * width + x) * bpp
            out[at:at + 3] = bytes((r, g, b))
            if bpp == 4:
                out[at + 3] = 255
    return bytes(out)


def decode(binary, work, name, png):
    png_path = os.path.join(work, name + ".png")
    out_path = os.path.join(work, name + ".bgra")
    with open(png_path, "wb") as handle:
        handle.write(png)
    result = subprocess.run([binary, png_path, out_path],
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if result.returncode != 0:
        return None, result.stderr.decode("utf-8", "replace").strip()
    header = result.stdout.decode("ascii", "replace").split()
    with open(out_path, "rb") as handle:
        data = handle.read()
    return (header, data), ""


def main():
    work = tempfile.mkdtemp(prefix="tea-png-")
    try:
        binary, why = build_driver(work)
        if binary is None:
            # 没有编译器不是被测代码的问题；跟其它要编译测试的用例一个做法。
            if "no C++" in why:
                skip(why)
            print("skip  (cannot compile the PNG driver: %s)" % why.strip()[:200])
            return 77

        width, height = 37, 23
        names = {0: "none", 1: "sub", 2: "up", 3: "average", 4: "paeth"}

        # 1. 每种滤波器单独用一遍：像素要和编码前一样。
        for kind in range(5):
            pixels = noise_pixels(width, height)
            png = encode_png(width, height, pixels, [kind])
            got, err = decode(binary, work, "f%d" % kind, png)
            want = expected_bgra(pixels, width, height)
            ok = (got is not None and got[0] == [str(width), str(height)]
                  and got[1] == want)
            detail = err
            if got is not None and got[1] != want:
                at = next(i for i in range(len(want)) if got[1][i:i + 1] != want[i:i + 1])
                detail = "first difference at byte %d (row %d, x %d)" % (
                    at, at // (width * 4), (at % (width * 4)) // 4)
            check("the %s filter decodes to the original pixels" % names[kind],
                  ok, detail)

        # 2. 一张图里每行换一种滤波器（记录是上一行解完的值，所以行与行
        #    之间也有依赖）—— 这是真实截图常见的形态。
        pixels = noise_pixels(width, height)
        png = encode_png(width, height, pixels, [0, 4, 3, 2, 1])
        got, err = decode(binary, work, "mixed", png)
        check("rows with different filters decode together",
              got is not None and got[1] == expected_bgra(pixels, width, height),
              err or "decoded pixels differ")

        # 3. 像截图的图（渐变 + 窗口边框）用 Paeth —— 报上来的拖影就是这种图。
        pixels = screenshot_like(width, height)
        png = encode_png(width, height, pixels, [4])
        got, err = decode(binary, work, "screenshot", png)
        check("a screenshot-like picture with the paeth filter decodes",
              got is not None and got[1] == expected_bgra(pixels, width, height),
              err or "decoded pixels differ")

        # 4. RGB（3 字节一像素）走 Paeth：bpp 对预测的偏移不一样。
        pixels = noise_pixels(width, height, colour=2)
        png = encode_png(width, height, pixels, [4], colour=2)
        got, err = decode(binary, work, "rgb", png)
        check("an RGB picture with the paeth filter decodes",
              got is not None and got[1] == expected_bgra(pixels, width, height, colour=2),
              err or "decoded pixels differ")
    finally:
        shutil.rmtree(work, ignore_errors=True)

    failed = [name for name, ok, _ in CHECKS if not ok]
    print("\n%d/%d checks passed" % (len(CHECKS) - len(failed), len(CHECKS)))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
