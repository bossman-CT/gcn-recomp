#!/usr/bin/env python3
"""Summarise a Windows GCN_PROFILE stack file (runtime/host_profile.cpp) by function.

    profile_stacks.py <profile.txt> <the profiled .exe> [options]

Each line of the file is a call stack (innermost frame first) and the CPU cycles its thread
used since its previous sample. The game's own frames are named with llvm-symbolizer, by the
outermost function of each inline chain (the recompiled function a load was inlined into);
frames in other modules (ntdll, the GL driver) are named by their module. Symbolise against
the binary that was profiled: any other build puts samples in the wrong functions.

Options:
  --thread=NAME      only threads whose name or id contains NAME (guest, gx-frontend, ...)
  --top=N            functions to list (default 30)
  --nowait           leave out samples taken while the thread was blocked (its innermost
                     frames are a wait in ntdll, KERNELBASE or libc++). Such a sample carries
                     the cycles the thread used before it blocked, which then show as the
                     wait's; without them, the rest are the thread's work in proportion.
  --children=FN[,D]  what FN's time is spent in: its callees, D levels deep (default 1)
  --callers=FN       for samples whose innermost frame is FN: the first own frames above it
  --symbolizer=PATH  llvm-symbolizer to use (default: the one on PATH)
"""
import collections
import json
import struct
import subprocess
import sys

WAIT_MODULES = ('ntdll.dll', 'KERNELBASE.dll', 'libc++.dll')


def image_base(binary):
    head = open(binary, 'rb').read(4096)
    pe = struct.unpack_from('<I', head, 0x3c)[0]
    return struct.unpack_from('<Q', head, pe + 24 + 24)[0]  # PE32+ optional header


def symbolise(binary, offsets, symbolizer):
    base = image_base(binary)
    names = {}
    for i in range(0, len(offsets), 4000):
        part = offsets[i:i + 4000]
        out = subprocess.run([symbolizer, '--output-style=JSON', '--demangle', '--obj=' + binary],
                             input='\n'.join(hex(base + o) for o in part), capture_output=True, text=True).stdout
        entries = []
        for line in out.splitlines():
            if line.strip():
                v = json.loads(line)
                entries.extend(v if isinstance(v, list) else [v])
        for off, e in zip(part, entries):
            frames = e.get('Symbol', [])
            names[off] = (frames[-1].get('FunctionName', '?') if frames else '?') or '?'
    return names


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    opts = {}
    for a in sys.argv[1:]:
        if a.startswith('--'):
            k, _, v = a[2:].partition('=')
            opts[k] = v
    if len(args) != 2:
        sys.exit(__doc__)
    prof, binary = args
    module = binary.replace('\\', '/').rsplit('/', 1)[-1]
    top = int(opts.get('top') or 30)

    tsc = 1.0
    thread_names = {}
    rows = []
    for line in open(prof):
        if line.startswith('# tsc'):
            tsc = float(line.split()[2])
        elif line.startswith('# thread'):
            _, _, tid, name, _ = line.split()
            thread_names[tid] = name
        elif not line.startswith('#') and line.strip():
            cycles, tid, stack = line.split(' ', 2)
            rows.append((int(cycles), tid, stack.strip().split(';')))

    offsets = sorted({int(f.rsplit('+', 1)[1], 16) for _, _, st in rows for f in st if f.startswith(module + '+')})
    names = symbolise(binary, offsets, opts.get('symbolizer') or 'llvm-symbolizer')

    def frame_name(f):
        mod, off = f.rsplit('+', 1)
        return names.get(int(off, 16), '?') if mod == module else mod

    by_thread = collections.defaultdict(list)
    for cycles, tid, st in rows:
        key = '%s:%s' % (thread_names.get(tid, '-'), tid)
        if opts.get('thread') and opts['thread'] not in key:
            continue
        stack = [frame_name(f) for f in st]
        if 'nowait' in opts and stack[0] in WAIT_MODULES and any(n in WAIT_MODULES[1:] for n in stack[:4]):
            continue
        by_thread[key].append((cycles, stack))

    def seconds(c):
        return c / tsc

    for key, samples in sorted(by_thread.items(), key=lambda kv: -sum(c for c, _ in kv[1])):
        total = sum(c for c, _ in samples) or 1
        print('\n=== %s: %.2f s CPU' % (key, seconds(total)))
        own, incl = collections.Counter(), collections.Counter()
        for c, st in samples:
            own[st[0]] += c
            for n in set(st):
                incl[n] += c
        print(' self:')
        for n, c in own.most_common(top):
            print('  %7.2f s %5.1f%%  %s' % (seconds(c), 100.0 * c / total, n[:160]))
        print(' inclusive:')
        for n, c in incl.most_common(top):
            print('  %7.2f s %5.1f%%  %s' % (seconds(c), 100.0 * c / total, n[:160]))

        if opts.get('children'):
            target, _, depth = opts['children'].rpartition(',')
            if not depth.isdigit():
                target, depth = opts['children'], '1'
            depth = int(depth)
            paths, sub = collections.Counter(), 0
            for c, st in samples:
                if target not in st:
                    continue
                i = st.index(target)  # the innermost call of it
                sub += c
                path = st[max(0, i - depth):i][::-1]
                paths[' > '.join(path) if path else '(self)'] += c
            print(' children of %s: %.2f s' % (target, seconds(sub)))
            for n, c in paths.most_common(top):
                print('  %7.2f s %5.1f%%  %s' % (seconds(c), 100.0 * c / max(sub, 1), n[:200]))

        if opts.get('callers'):
            target = opts['callers']
            paths = collections.Counter()
            for c, st in samples:
                if st[0] != target:
                    continue
                mine = [n for n in st if n not in thread_names.values() and not n.lower().endswith('.dll')]
                paths[' <- '.join(mine[:3])] += c
            print(' callers of %s:' % target)
            for n, c in paths.most_common(top):
                print('  %7.2f s  %s' % (seconds(c), n[:200]))


if __name__ == '__main__':
    main()
