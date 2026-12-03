#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""tests/browse_ref.py → py_browse.h（转义成 C 字符串，给 browser.so 内嵌）。

    cd src && python3 tests/mk_py_header.py            # 默认 browse_ref.py → py_browse.h
    cd src && python3 tests/mk_py_header.py tests/browse_ref.py py_browse.h

改完 browse_ref.py 就跑一次，别手改 py_browse.h（两边一漂，板上跑的还是旧的）。
"""
import io
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = sys.argv[1] if len(sys.argv) > 1 else os.path.join(HERE, "browse_ref.py")
DST = sys.argv[2] if len(sys.argv) > 2 else os.path.join(HERE, "..", "py_browse.h")

src = io.open(SRC, encoding="utf-8").read()
if not src.endswith("\n"):
    src += "\n"

lines = []
for ln in src.split("\n")[:-1]:          # 末尾换行由每行的 \n 表示
    esc = ln.replace("\\", "\\\\").replace('"', '\\"').replace("\t", "\\t")
    lines.append('    "%s\\n" \\' % esc)

body = "\n".join(lines)
if body.endswith(" \\"):
    body = body[:-2]

out = ('/* 自动生成：%s 内嵌到这里，browser.so 不依赖板上任何 .py */\n'
       '#ifndef PY_BROWSE_SRC\n#define PY_BROWSE_SRC \\\n%s\n#endif\n'
       % (os.path.basename(SRC), body))
io.open(DST, "w", encoding="utf-8").write(out)
print("%s → %s（%d 行，%d 字节源码）"
      % (os.path.basename(SRC), os.path.basename(DST), len(lines), len(src)))
