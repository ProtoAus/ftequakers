#!/usr/bin/env python3
"""P3044: copy the shared material functions into the OpenGL shaders, or check the copies.

The functions stand in engine/shaders/vulkan/sys/surf_*.h. Vulkan shaders include those files; OpenGL shaders are not
given sys/ files, so they carry the text of the functions they name in a line
  //surf text begin: name name ...
up to the line "//surf text end". Each function has its own guard there, because the ray tracer's text is joined to a
material's. Run without arguments after a change there, then regenerate mat_vmt_progs.h,
r_vmtvulkan.h and the ray tracer's entry in r_bishaders.h. --check changes nothing and fails if a copy differs.
"""
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]
SHARED = [ROOT / 'engine/shaders/vulkan/sys' / f'surf_{n}.h' for n in ('surfaces', 'layers', 'water')]
SHADERS = [*sorted((ROOT / 'plugins/hl2/glsl/vmt').glob('*.glsl')), ROOT / 'engine/shaders/glsl/ftesurf_raytrace.glsl']
MADE = {'wateranim.glsl', 'waterbudgetanim.glsl', 'refractanim.glsl'}  # built by plugins/hl2/Makefile
ITEM = re.compile(r'^(?:const \w+ (\w+) =[^;]*;[^\n]*|\w+ (\w+)\([^)]*\)\n\{\n.*?^\})\n', re.M | re.S)
BLOCK = re.compile(r'^([ \t]*//surf text begin: ([\w ]+)\n)(.*?)^([ \t]*//surf text end\n)', re.M | re.S)
OLD_GLSL = '#if __VERSION__ < 130\n#define texture texture2D\n#endif\n'


def shared():
    """name -> (text with the comment lines right above it, names it uses), in the order of the files"""
    items = {}
    for path in SHARED:
        text = re.sub(r'/\*.*?\*/', '', path.read_text(), flags=re.S)
        for m in ITEM.finditer(text):
            above = re.search(r'(?:^//[^\n]*\n)*\Z', text[:m.start()], re.M)[0]
            items[m[1] or m[2]] = above + m[0]
    return {n: (t, {w for w in re.findall(r'\w+', re.sub(r'//[^\n]*', '', t)) if w in items and w != n}) for n, t in items.items()}


def block(names, items):
    need, todo = set(), list(names)
    while todo:
        name = todo.pop()
        if name not in items:
            raise SystemExit(f'{name}: not in {", ".join(p.name for p in SHARED)}')
        if name not in need:
            need.add(name)
            todo += items[name][1]
    text = ''.join(f'#ifndef GOT_{n}\n#define GOT_{n}\n{items[n][0]}#endif\n' for n in items if n in need)
    return (OLD_GLSL if re.search(r'\btexture\(', text) else '') + text


def main():
    check, items, bad, copies = '--check' in sys.argv[1:], shared(), [], 0
    for path in SHADERS:
        if path.name in MADE:
            continue
        old = path.read_text()
        new, count = BLOCK.subn(lambda m: m[1] + block(m[2].split(), items) + m[4], old)
        copies += count
        if new != old:
            bad.append(path.name)
            if not check:
                path.write_text(new)
    if check and bad:
        raise SystemExit('not the text of sys/surf_*.h: ' + ', '.join(bad))
    print(f'{copies} copies ' + ('are equal' if check else f'written, {len(bad)} files changed'))


if __name__ == '__main__':
    main()
