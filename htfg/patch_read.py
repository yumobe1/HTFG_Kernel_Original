#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""
HTFG read-path source patcher.

Run from the kernel source tree (or pass the tree root as argv[1]):

    python3 patch_read.py [kernel-tree]

It inserts one compile-time integration point:

  fs/read_write.c
      vfs_read(): call htg_sensor_on_read(file, buf, ret) when the read
      returned > 0, before vfs_read() returns to the caller.  The module
      side matches only the hf_manager character device and only runs
      when Phase 0B diagnostics are explicitly enabled; it never modifies
      the user buffer.

The script is idempotent and all-or-nothing: it edits the file in memory,
verifies exactly one marker, and only then writes it.  Any missing anchor
is a hard failure (better a red CI build than a silently unpatched kernel).
"""

import io
import os
import re
import sys

INCLUDE = "#include <linux/htfg.h>\n"
PATH = "fs/read_write.c"
MARKER = "htg_sensor_on_read"


def die(msg):
    sys.stderr.write("HTFG patch_read: FAILED: %s\n" % msg)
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


def insert_before_line(text, pos, snippet):
    start = line_start(text, pos)
    return text[:start] + snippet + text[start:]


def patch_read_write(text):
    path = PATH
    if MARKER in text:
        if text.count(MARKER) != 1:
            die("%s: %s count != 1" % (path, MARKER))
        return add_include(text, path)

    text = add_include(text, path)
    open_idx, close_idx = find_function(
        text, r'ssize_t\s+vfs_read\s*\(', path)
    body = text[open_idx + 1:close_idx]

    # Anchor: the single inc_syscr(current) at the tail of vfs_read().
    hits = list(re.finditer(r'inc_syscr\s*\(\s*current\s*\)\s*;', body))
    if len(hits) != 1:
        die("%s: inc_syscr(current) count = %d (expected 1)" %
            (path, len(hits)))

    snippet = (
        "#if IS_ENABLED(CONFIG_HTFG)\n"
        "\tif (ret > 0)\n"
        "\t\thtg_sensor_on_read(file, buf, ret);\n"
        "#endif\n"
    )
    pos = open_idx + 1 + hits[0].start()
    return insert_before_line(text, pos, snippet)


def main():
    root = sys.argv[1] if len(sys.argv) > 1 else "."

    path = os.path.join(root, PATH)
    text = read_text(path)
    patched = patch_read_write(text)

    if patched.count(MARKER) != 1:
        die("%s: %s count = %d (expected 1)" %
            (path, MARKER, patched.count(MARKER)))
    if patched.count(INCLUDE.strip()) != 1:
        die("%s: %s count = %d (expected 1)" %
            (path, INCLUDE.strip(), patched.count(INCLUDE.strip())))

    if patched != text:
        write_text(path, patched)
        print("HTFG patch_read: patched %s" % path)
    else:
        print("HTFG patch_read: already patched %s" % path)


if __name__ == "__main__":
    main()
