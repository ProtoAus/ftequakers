#!/usr/bin/env python3
"""pm_mover_record.py - Patch 3042: writes engine/common/pm_mover_results.h, what pm_selftest and pm_dettest expect of the new player mover.

usage: pm_mover_record.py <server log>...

The logs together must hold the output of `pm_selftest record` once, and that of `pm_dettest` on every map that is to have a
recorded result. Everything in the old file is replaced. Only for wanted changes of the movement: the file is what makes an
unwanted one show.
"""
import os
import re
import sys

OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'engine', 'common', 'pm_mover_results.h')


def number(text):
    return (text if re.search(r'[.e]', text) else text + '.0') + 'f'


def read(names):
    cases, maps = {}, {}
    for name in names:
        with open(name, errors='replace') as f:
            text = re.sub(r'\x1b\[[0-9;]*m|\^\d|\r', '', f.read())
        for m in re.finditer(r'^RESULT (.*): (0x[0-9a-f]{16}) (\S+) (\S+) (\S+)((?: -?\d+)+)$', text, re.M):
            row = '{%sull, {%s}, {%s}}' % (m[2], ', '.join(number(v) for v in m.group(3, 4, 5)), ', '.join(m[6].split()))
            if cases.setdefault(m[1], row) != row:
                sys.exit('%s: two different results for "%s"' % (name, m[1]))
        for part in re.split(r'^(?=pm_dettest  )', text, flags=re.M)[1:]:
            head = re.match(r'pm_dettest  .*?map "maps/([^"]+)\.bsp"', part)
            crc = re.search(r'^pm_dettest mapcrc ([0-9a-f]{8})', part, re.M)
            new = re.findall(r'^pm_dettest new\d+ ([0-9a-f]{16})', part, re.M)
            if not head or not crc or not new:
                sys.exit('%s: a pm_dettest without its results' % name)
            row = '{0x%s, "%s", {%s}}' % (crc[1], head[1], ', '.join('0x%sull' % n for n in new))
            if maps.setdefault(head[1], row) != row:
                sys.exit('%s: two different results for %s' % (name, head[1]))
    return cases, maps


def main():
    cases, maps = read(sys.argv[1:])
    if not cases or not maps:
        sys.exit(__doc__)
    text = ['/* Written by tools/pm_mover_record.py: what pm_selftest and pm_dettest expect of the new player mover (Patch 3042). */',
            '#ifdef PMMOVER_TEST_RESULTS', 'static const mtresult_t mt_want[] =', '{']
    text += ['\t/* %s */\n\t%s,' % c for c in cases.items()]
    text += ['};', '#endif', '#ifdef PMMOVER_DET_RESULTS', 'static const detnew_t det_new[] =', '{']
    text += ['\t%s,' % maps[m] for m in sorted(maps)]
    text += ['};', '#endif', '']
    with open(OUT, 'w', newline='\n') as f:
        f.write('\n'.join(text))
    print('%i cases, %i maps' % (len(cases), len(maps)))


main()
