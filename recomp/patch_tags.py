#!/usr/bin/env python3
"""Check tags for patches.txt (see recomp.py, "patches.txt").

Usage: patch_tags.py <image.dol> <patches.txt> [--write]

Prints each patch's address with the tag of the instruction the image holds there, and
whether the line's own tag matches. With --write, adds the tag to each patch line that has
none. Read the image the build links (build/main_rels.dol when the game has modules), so
module addresses are the ones the patches use. A tag holds no bytes of the game.
"""
import os
import re
import sys

sys.path.insert(0, os.path.dirname(__file__))
from dol import Dol  # noqa: E402
from recomp import patch_tag  # noqa: E402


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    if len(args) != 2:
        sys.exit(__doc__)
    write = '--write' in sys.argv
    dol = Dol(args[0])
    path = args[1]
    lines = open(path, encoding='utf-8', newline='').read().splitlines(keepends=True)
    out, missing, wrong = [], 0, 0
    for line in lines:
        m = re.match(r'^([0-9A-Fa-f]{8})(\s+)(~([0-9A-Fa-f]{4})\s+)?(.*)$', line.rstrip('\r\n'))
        if not m or m.group(5).startswith('='):
            out.append(line)
            continue
        a = int(m.group(1), 16)
        try:
            tag = patch_tag(a, dol.read32(a))
        except KeyError:
            print(f'{a:08X} not in the image')
            out.append(line)
            continue
        have = m.group(4)
        state = 'ok' if have and have.upper() == tag else ('no tag' if not have else 'WRONG')
        missing += not have
        wrong += state == 'WRONG'
        print(f'{a:08X} ~{tag} {state}')
        if write and not have:
            eol = line[len(line.rstrip('\r\n')):]
            line = f'{m.group(1)} ~{tag}{m.group(2)}{m.group(5)}{eol}'
        out.append(line)
    if write:
        open(path, 'w', encoding='utf-8', newline='').write(''.join(out))
    print(f'{len([1 for l in lines if re.match(r"^[0-9A-Fa-f]{8}\s", l)])} patches, '
          f'{missing} without a tag, {wrong} wrong')


if __name__ == '__main__':
    main()
