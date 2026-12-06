#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""
HTFG sound-core source patcher.

Run from the kernel source tree (or pass the tree root as argv[1]):

    python3 patch_snd.py [kernel-tree]

It inserts three compile-time integration points:

  1) sound/soc/soc-component.c
       snd_soc_pcm_component_copy_user(): call htg_mic_post_copy() at the
       end of the capture copy, after the vendor copy_user has written the
       real data into the caller's buffer.

  2) sound/core/pcm_native.c
       snd_pcm_mmap_data(): note capture-data mmap for diagnostics.

  3) sound/core/pcm_lib.c
       snd_pcm_update_hw_ptr0(): note capture hw_ptr updates for diagnostics.

The script is idempotent and all-or-nothing: it edits the three files in
memory, verifies exactly one marker per file, and only then writes them.  Any
missing anchor is a hard failure (better a red CI build than a silently
unpatched kernel).
"""

import io
import os
import re
import sys

INCLUDE = "#include <linux/htfg.h>\n"

PATHS = {
    "soc": "sound/soc/soc-component.c",
    "native": "sound/core/pcm_native.c",
    "lib": "sound/core/pcm_lib.c",
}

MARKERS = {
    "soc": "htg_mic_post_copy",
    "native": "htg_mic_note_mmap",
    "lib": "htg_mic_note_hw",
}


def die(msg):
    sys.stderr.write("HTFG patch_snd: FAILED: %s\n" % msg)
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
        # Skip a forward declaration: after the parameter list the next
        # non-space character must be '{', not ';'.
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


def insert_after_line(text, pos, snippet):
    end = text.find("\n", pos)
    if end < 0:
        return text + snippet
    return text[:end + 1] + snippet + text[end + 1:]


def find_statement_end(text, start, path):
    """Return the index of the ';' ending the statement at @start."""
    depth = 0
    i = start
    n = len(text)
    while i < n:
        c = text[i]
        if c == "(":
            depth += 1
        elif c == ")":
            depth -= 1
            if depth < 0:
                die("%s: unbalanced parentheses in statement" % path)
        elif c == ";" and depth == 0:
            return i
        i += 1
    die("%s: statement terminator not found" % path)


def patch_soc_component(text):
    path = PATHS["soc"]
    if MARKERS["soc"] in text:
        if text.count(MARKERS["soc"]) != 1:
            die("%s: %s count != 1" % (path, MARKERS["soc"]))
        return add_include(text, path)

    text = add_include(text, path)
    open_idx, close_idx = find_function(
        text, r'int\s+snd_soc_pcm_component_copy_user\s*\(', path)
    body = text[open_idx + 1:close_idx]

    # This tree returns the vendor copy result directly from inside the
    # for_each_rtd_components() loop:
    #
    #     if (component->driver->copy_user)
    #         return soc_component_ret(
    #             component,
    #             component->driver->copy_user(...));
    #
    # Wrap that return so a successful capture copy can be post-processed
    # before the result is returned.  The vendor call has already written
    # the real frames into @buf when this runs.
    ret = re.search(r'return\s+soc_component_ret\s*\(', body)
    if not ret:
        die("%s: vendor return soc_component_ret() not found" % path)
    semi = find_statement_end(body, ret.start(), path)
    expr = body[ret.start():semi].strip()
    if not expr.startswith("return"):
        die("%s: unexpected statement shape" % path)
    expr = expr[len("return"):].strip()

    block = (
        "{\n"
        "\t\t\tint __htg_ret = " + expr + ";\n"
        "#if IS_ENABLED(CONFIG_HTFG) && IS_BUILTIN(CONFIG_SND_SOC)\n"
        "\t\t\tif (__htg_ret == 0 &&\n"
        "\t\t\t    substream->stream == SNDRV_PCM_STREAM_CAPTURE)\n"
        "\t\t\t\thtg_mic_post_copy(substream, buf, bytes);\n"
        "#endif\n"
        "\t\t\treturn __htg_ret;\n"
        "\t\t}"
    )
    new_body = body[:ret.start()] + block + body[semi + 1:]
    return text[:open_idx + 1] + new_body + text[close_idx:]


def patch_pcm_native(text):
    path = PATHS["native"]
    if MARKERS["native"] in text:
        if text.count(MARKERS["native"]) != 1:
            die("%s: %s count != 1" % (path, MARKERS["native"]))
        return add_include(text, path)

    text = add_include(text, path)
    open_idx, close_idx = find_function(
        text, r'int\s+snd_pcm_mmap_data\s*\(', path)
    body = text[open_idx + 1:close_idx]

    snippet = (
        "#if IS_ENABLED(CONFIG_HTFG)\n"
        "\tif (!err &&\n"
        "\t    substream->stream == SNDRV_PCM_STREAM_CAPTURE)\n"
        "\t\thtg_mic_note_mmap(substream);\n"
        "#endif\n"
    )

    anchor = re.search(
        r'atomic_inc\s*\(\s*&[A-Za-z_][A-Za-z0-9_]*(?:->[A-Za-z_][A-Za-z0-9_]*)*->mmap_count\s*\)\s*;',
        body)
    if anchor:
        pos = open_idx + 1 + anchor.end()
        return insert_after_line(text, pos, snippet)

    returns = list(re.finditer(r'return\s+0\s*;', body))
    if not returns:
        die("%s: no mmap_count anchor and no final return 0" % path)
    pos = open_idx + 1 + returns[-1].start()
    return insert_before_line(text, pos, snippet)


def patch_pcm_lib(text):
    path = PATHS["lib"]
    if MARKERS["lib"] in text:
        if text.count(MARKERS["lib"]) != 1:
            die("%s: %s count != 1" % (path, MARKERS["lib"]))
        return add_include(text, path)

    text = add_include(text, path)
    open_idx, close_idx = find_function(
        text, r'(?:static\s+)?int\s+snd_pcm_update_hw_ptr0\s*\(', path)
    body = text[open_idx + 1:close_idx]

    anchor = re.search(
        r'runtime\s*->\s*status\s*->\s*hw_ptr\s*=\s*new_hw_ptr\s*;', body)
    if not anchor:
        die("%s: hw_ptr publication anchor not found" % path)

    snippet = (
        "#if IS_ENABLED(CONFIG_HTFG)\n"
        "\tif (substream->stream == SNDRV_PCM_STREAM_CAPTURE)\n"
        "\t\thtg_mic_note_hw(substream);\n"
        "#endif\n"
    )
    pos = open_idx + 1 + anchor.start()
    return insert_before_line(text, pos, snippet)


def main():
    root = sys.argv[1] if len(sys.argv) > 1 else "."

    paths = {key: os.path.join(root, rel) for key, rel in PATHS.items()}
    texts = {key: read_text(path) for key, path in paths.items()}

    patched = {
        "soc": patch_soc_component(texts["soc"]),
        "native": patch_pcm_native(texts["native"]),
        "lib": patch_pcm_lib(texts["lib"]),
    }

    for key, path in paths.items():
        text = patched[key]
        marker = MARKERS[key]
        if text.count(marker) != 1:
            die("%s: %s count = %d (expected 1)" %
                (path, marker, text.count(marker)))
        if text.count(INCLUDE.strip()) != 1:
            die("%s: %s count = %d (expected 1)" %
                (path, INCLUDE.strip(), text.count(INCLUDE.strip())))

    for key, path in paths.items():
        if patched[key] != texts[key]:
            write_text(path, patched[key])
            print("HTFG patch_snd: patched %s" % path)
        else:
            print("HTFG patch_snd: already patched %s" % path)


if __name__ == "__main__":
    main()
