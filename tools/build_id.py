#!/usr/bin/env python3
"""Write gcn_build_id.h: an ID that is the same for the same source, for netplay's handshake.

    build_id.py --out <header> [--tree <dir>]... [--file <path>]... [--text <s>]...
                [--label <name>=<dir>]... [--toolchain <s>]

The ID is a SHA-256 over every file under each --tree, each --file and each --text, taken
in a fixed order with each file's path relative to its tree. Line ends are made LF first,
so a Windows checkout and a Linux checkout of one commit get one ID. Nothing that depends
on the compiler or the machine goes in: two players who build the same source with
different compilers get the same ID (runtime/netplay.h says why that is safe).

The label is for people: for each --label, the folder's git commit ("with local changes"
when its tracked files differ from it), or the first line of its VERSION.txt when it is
not a clone, as in a release ZIP. --toolchain is the compiler and system, also for people:
the handshake warns when the two differ and does not refuse.

The header is written only when its text changes, so a build that changes nothing
compiles nothing again.
"""
import argparse
import hashlib
import os
import subprocess
import sys

SKIP_DIRS = {"__pycache__", ".git"}
SKIP_EXT = {".pyc", ".pyo"}


def tree_files(root):
    out = []
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames[:] = sorted(d for d in dirnames if d not in SKIP_DIRS)
        for name in filenames:
            if os.path.splitext(name)[1] in SKIP_EXT:
                continue
            path = os.path.join(dirpath, name)
            out.append((os.path.relpath(path, root).replace(os.sep, "/"), path))
    return sorted(out)


def add_file(h, tag, path):
    with open(path, "rb") as f:
        data = f.read().replace(b"\r\n", b"\n")
    h.update(b"F\0" + tag.encode("utf-8") + b"\0" + str(len(data)).encode() + b"\0")
    h.update(data)


def git(folder, *args):
    try:
        r = subprocess.run(["git", "-C", folder, *args], capture_output=True, text=True, timeout=30)
    except (OSError, subprocess.SubprocessError):
        return None
    return r.stdout.strip() if r.returncode == 0 else None


def label_of(name, folder):
    if os.path.exists(os.path.join(folder, ".git")):
        commit = git(folder, "rev-parse", "--short=7", "HEAD")
        if commit:
            changed = git(folder, "status", "--porcelain", "--untracked-files=no")
            return f"{name} commit {commit}" + (" with local changes" if changed else "")
    version = os.path.join(folder, "VERSION.txt")
    if os.path.exists(version):
        with open(version, encoding="utf-8", errors="replace") as f:
            first = f.readline().strip()
        if first:
            return first
    return f"{name} (unknown commit)"


def c_string(s):
    return '"' + "".join(c for c in s if c.isprintable() and c not in '"\\') + '"'


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", required=True)
    ap.add_argument("--tree", action="append", default=[])
    ap.add_argument("--file", action="append", default=[])
    ap.add_argument("--text", action="append", default=[])
    ap.add_argument("--label", action="append", default=[])
    ap.add_argument("--toolchain", default="")
    # Not part of the ID: netplay's join-code prefix, which only netplay.cpp reads, so it
    # rides in this header rather than in a definition that every runtime file compiles with.
    ap.add_argument("--code-prefix", default="GC")
    a = ap.parse_args()

    h = hashlib.sha256()
    for i, root in enumerate(a.tree):
        if not os.path.isdir(root):
            sys.exit(f"build_id.py: no folder {root}")
        h.update(f"T{i}\0".encode())
        for rel, path in tree_files(root):
            add_file(h, rel, path)
    for path in a.file:
        if os.path.exists(path):
            add_file(h, os.path.basename(path), path)
        else:
            h.update(b"missing\0" + os.path.basename(path).encode() + b"\0")
    for text in a.text:
        h.update(b"S\0" + text.encode("utf-8") + b"\0")
    build_id = h.hexdigest()[:16]

    labels = []
    for spec in a.label:
        name, _, folder = spec.partition("=")
        labels.append(label_of(name, folder))
    label = ", ".join(labels) if labels else "unknown"

    text = ("// Made by gcn-recomp/tools/build_id.py at build time. Do not edit.\n"
            f"#define GCN_BUILD_ID {c_string(build_id)}\n"
            f"#define GCN_BUILD_LABEL {c_string(label)}\n"
            f"#define GCN_BUILD_TOOLCHAIN {c_string(a.toolchain)}\n"
            f"#define GCN_NETPLAY_CODE_PREFIX {c_string(a.code_prefix)}\n")
    os.makedirs(os.path.dirname(os.path.abspath(a.out)), exist_ok=True)
    try:
        with open(a.out, encoding="utf-8") as f:
            if f.read() == text:
                return
    except OSError:
        pass
    with open(a.out, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)


if __name__ == "__main__":
    main()
