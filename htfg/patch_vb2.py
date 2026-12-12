#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""
HTFG videobuf2 source patcher.

Run from the kernel source tree (or pass the tree root as argv[1]):

    python3 patch_vb2.py [kernel-tree]

It inserts one compile-time integration point:

  drivers/media/common/videobuf2/videobuf2-core.c
      vb2_core_dqbuf(): call htg_cam_on_dqbuf() right after
      __vb2_dqbuf(vb).  At that point the driver's buf_finish/cache
      sync has run, the buffer is done and userspace has not received
      it yet.  mtk-cam queues through this hook only read diagnostics in
      phase 0 and will overwrite frames in phase 1.

The script is idempotent and all-or-nothing: it edits the file in
memory, verifies exactly one marker, and only then writes it.  Any
missing anchor is a hard failure (better a red CI build than a silently
unpatched kernel).
"""

import io
import os
import re
import sys

INCLUDE = "#include <linux/htfg.h>\n"
PATH = "drivers/media/common/videobuf2/videobuf2-core.c"
MARKER = "htg_cam_on_dqbuf"


def die(msg):
    sys.stderr.write("HTFG patch_vb2: FAILED: %s\n" % msg)
    sys.exit(1)


def read_text(path):
    try:
        return io.open(path, "r", encoding="utf-8",
                       errors="surrogateescape", newline="").read()
    except OSError as exc:
        die("cannot read %s: %s" % (path, exc))


def write_text(path, text):
    try:
        io.open(path, "w", encoding="utf-8",
                errors="surrogateescape", newline="").write(text)
    except OSError as exc:
        die("cannot write %s: %s" % (path, exc))


def add_include(text, path):
    n = text.count(INCLUDE.strip())
    if n == 1:
        return text
    if n > 1:
        die("%s: %s appears %d times" % (path, INCLUDE.strip(), n))
    m = re.search(r'^#include\s+[<"].+[>"]\s*$', text, re.M)
    if not m:
        die("%s: no #include anchor" % path)
    return text[:m.end()] + "\n" + INCLUDE.strip() + text[m.end():]


def find_matching_brace(text, open_idx, path):
    depth = 0
    i = open_idx
    n = len(text)
    state = "code"

    while i < n:
        c = text[i]
        if state == "code":
            if c == "/" and i + 1 < n and text[i + 1] == "/":
                state = "line"
                i += 2
                continue
            if c == "/" and i + 1 < n and text[i + 1] == "*":
                state = "block"
                i += 2
                continue
            if c == "'":
                state = "char"
                i += 1
                continue
            if c == '"':
                state = "string"
                i += 1
                continue
            if c == "{":
                depth += 1
            elif c == "}":
                depth -= 1
                if depth == 0:
                    return i
        elif state == "line":
            if c == "\n":
                state = "code"
        elif state == "block":
            if c == "*" and i + 1 < n and text[i + 1] == "/":
                state = "code"
                i += 2
                continue
        elif state == "char":
            if c == "\\":
                i += 2
                continue
            if c == "'":
                state = "code"
        elif state == "string":
            if c == "\\":
                i += 2
                continue
            if c == '"':
                state = "code"
        i += 1

    die("%s: unbalanced braces" % path)


def find_function(text, pattern, path):
    for m in re.finditer(pattern, text):
        depth = 1
        i = m.end()
        n = len(text)
        while i < n and depth:
            if text[i] == "(":
                depth += 1
            elif text[i] == ")":
                depth -= 1
            i += 1
        if depth:
            continue
        while i < n and text[i].isspace():
            i += 1
        if i < n and text[i] == "{":
            close_idx = find_matching_brace(text, i, path)
            return i, close_idx
    die("%s: function definition not found (%s)" % (path, pattern))


def line_start(text, pos):
    return text.rfind("\n", 0, pos) + 1


def insert_after_line(text, pos, snippet):
    end = text.find("\n", pos)
    if end < 0:
        return text + snippet
    return text[:end + 1] + snippet + text[end + 1:]


def patch_core(text):
    path = PATH
    if MARKER in text:
        if text.count(MARKER) != 1:
            die("%s: %s count != 1" % (path, MARKER))
        return add_include(text, path)

    text = add_include(text, path)
    open_idx, close_idx = find_function(
        text, r'int\s+vb2_core_dqbuf\s*\(', path)
    body = text[open_idx + 1:close_idx]

    # Anchor: the single __vb2_dqbuf(vb) call in vb2_core_dqbuf.
    hits = list(re.finditer(
        r'__vb2_dqbuf\s*\(\s*vb\s*\)\s*;', body))
    if len(hits) != 1:
        die("%s: __vb2_dqbuf(vb) count = %d (expected 1)" %
            (path, len(hits)))

    snippet = (
        "#if IS_ENABLED(CONFIG_HTFG) && IS_BUILTIN(CONFIG_VIDEOBUF2_CORE)\n"
        "\thtg_cam_on_dqbuf(vb);\n"
        "#endif\n"
    )
    pos = open_idx + 1 + hits[0].start()
    return insert_after_line(text, pos, snippet)


def main():
    root = sys.argv[1] if len(sys.argv) > 1 else "."

    path = os.path.join(root, PATH)
    text = read_text(path)
    patched = patch_core(text)

    if patched.count(MARKER) != 1:
        die("%s: %s count = %d (expected 1)" %
            (path, MARKER, patched.count(MARKER)))
    if patched.count(INCLUDE.strip()) != 1:
        die("%s: %s count = %d (expected 1)" %
            (path, INCLUDE.strip(), patched.count(INCLUDE.strip())))

    if patched != text:
        write_text(path, patched)
        print("HTFG patch_vb2: patched %s" % path)
    else:
        print("HTFG patch_vb2: already patched %s" % path)


if __name__ == "__main__":
    main()
