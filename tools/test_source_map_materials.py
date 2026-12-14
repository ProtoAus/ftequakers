#!/usr/bin/env python3
"""Linux client test for maps without mapdeps rows, using synthetic Steam packs.

Supply a small local Source BSP with uncompressed texture lumps and a WOS
install containing default.fmf and gamecode. Only scratch copies are edited.
Use --device for the software EGL device on a multi-GPU host.
"""
import argparse
import hashlib
import io
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile
import zipfile

from test_hl2_visual_fallback import vpk
from test_steam_mounts_runtime import LEGACY, config, install

TF = 'Team Fortress 2/tf'
GO = 'Counter-Strike Global Offensive/csgo'
KEYS = ('split', 'combined', 'embedded', 'loose')
PROBES = [f'materials/probe/{key}.vmt' for key in KEYS]
SPLIT, COMBINED, EMBEDDED, LOOSE = PROBES
IMAGE = 'materials/probe/split.vtf'
UNRELATED = 'materials/probe/unrelated.vmt'
OTHER = 'scripts/probe.txt'


def material(key):
    return f'LightmappedGeneric {{ "$basetexture" "probe/split" }} // {key}\n'.encode()


def probe_map(source):
    # Use real, loadable geometry. Replace the name table and pakfile so the
    # outcome does not rely on which games the original author used.
    data = bytearray(source.read_bytes())
    assert data[:4] == b'VBSP'

    def lump(index):
        offset, size, _, compressed = struct.unpack_from('<4I', data, 8 + 16 * index)
        assert not compressed, f'need an uncompressed lump {index}'
        return data[offset:offset+size]

    def replace(index, payload):
        data.extend(bytes(-len(data) % 4))
        struct.pack_into('<4I', data, 8 + 16 * index, len(data), len(payload), 0, 0)
        data.extend(payload)

    names, offsets = bytearray(), bytearray()
    for i in range(len(lump(44)) // 4):
        offsets += struct.pack('<I', len(names))
        names += f'PROBE/{KEYS[i % len(KEYS)]}\0'.encode()
    replace(43, names)
    replace(44, offsets)
    archive = io.BytesIO()
    with zipfile.ZipFile(archive, 'w') as pak:
        pak.writestr(EMBEDDED, material('packed'))
    replace(40, archive.getvalue())
    return data


def run(args, root):
    home = root / 'home'
    apps = home / '.local/share/Steam/steamapps'
    apps.mkdir(parents=True)
    library = root / 'Steam Library'
    (apps / 'libraryfolders.vdf').write_text(config(f'"0" {{ "path" "{library}" }}\n'))
    tf = install(library, TF, '', appid=440)
    go = install(library, LEGACY, '', appid=4465480)
    portal = install(library, 'Portal 2/portal2', '', appid=620)
    vpk(tf, 'tf2_misc', {SPLIT: material('tf'), EMBEDDED: material('wrong'), LOOSE: material('wrong')})
    vpk(tf, 'tf2_textures', {IMAGE: b'image probe'})
    vpk(go, 'pak01', {COMBINED: material('go'), OTHER: b'full mount only'})
    vpk(portal, 'pak01', {UNRELATED: material('unused')})

    game = root / 'ftesurf'
    for folder in ('maps', 'data', 'materials/probe'):
        (game / folder).mkdir(parents=True)
    for name in ('default.fmf', 'ftesurf/qwprogs.dat', 'ftesurf/csprogs.dat', 'ftesurf/menu.dat'):
        shutil.copyfile(args.install / name, root / name)
    shutil.copy2(args.client, root / 'client')
    shutil.copy2(args.plugin, root / args.plugin.name)
    (game / LOOSE).write_bytes(material('game'))
    (game / 'fs_addons.txt').write_text('// No explicit mounts.\n')
    (game / 'data/mapdeps.txt').write_text(f'dep probe_indexed steam:{GO}\n')
    bsp = probe_map(args.bsp)
    commands = ['cfg_save_auto 0', 'cl_idlefps 0', 'cl_maxfps 100', 'fs_assetcache 0',
                'waitms 1600', 'log_name probe', 'log_dir logs', 'log_enable 1',
                'plug_load hl2', 'fs_restart', 'waitms 300']
    for case in ('off', 'auto', 'indexed'):
        (game / f'maps/probe_{case}.bsp').write_bytes(bsp)
        commands += [f'fs_automount {int(case != "off")}', f'map probe_{case}',
                     'waitms 4000', f'echo START-{case}', 'fs_automount_state']
        for name in PROBES + [IMAGE, OTHER, UNRELATED]:
            # fs_hash queues a worker; allow its reply before the next marker.
            commands += ['echo LOOKUP-' + name, 'flocate ' + name, 'fs_hash ' + name, 'waitms 150']
        commands.append(f'echo END-{case}')
    (game / 'probe.cfg').write_text('\n'.join(commands + ['quit', '']))
    cmd = ['./client', '-basedir', str(root), '-manifest', str(root / 'default.fmf'),
           '-nohome', '-noupdate', '-nosound', '-window', '-width', '640', '-height', '400',
           '+set', 'vid_renderer', 'egl_headless', '+set', 'vid_devicename', args.device,
           '+set', 'sv_public', '0', '+set', 'cfg_save_auto', '0', '+exec', 'probe.cfg']
    with (root / 'output.log').open('wb') as output:
        subprocess.run(cmd, cwd=root, check=True, stdout=output, stderr=subprocess.STDOUT,
                       timeout=65, env=dict(os.environ, HOME=str(home), XDG_DATA_HOME=str(root / 'xdg'),
                                            WAYLAND_DISPLAY='', DISPLAY=''))
    log = (game / 'logs/probe.log').read_text(errors='replace')
    assert log.count('FTESurf CSQC loaded') >= 3, 'map loads did not act'
    assert 'probe_off.bsp: 2 material(s) did not resolve' in log
    for provider in (TF, GO):
        assert f'probe_auto.bsp needs {provider} (1 world material)' in log
    assert not re.search(r'probe_auto\.bsp: [1-9]\d* material\(s\) did not resolve', log)
    for case in ('off', 'auto', 'indexed'):
        section, _ = log.split('START-' + case + '\n', 1)[1].split('END-' + case, 1)
        state = 4 if case == 'off' else 1
        assert f'"fs_automount_state" is "{state}"' in section
        expected = {EMBEDDED: material('packed'), LOOSE: material('game')}
        if case != 'off':
            expected[COMBINED] = material('go')
        if case == 'auto':
            expected.update({SPLIT: material('tf'), IMAGE: b'image probe'})
        if case == 'indexed':
            expected[OTHER] = b'full mount only'
        for name in PROBES + [IMAGE, OTHER, UNRELATED]:
            result = section.split('LOOKUP-' + name + '\n', 1)[1].split('LOOKUP-', 1)[0]
            if name in expected:
                digest = hashlib.sha256(expected[name]).hexdigest()
                assert re.search(r'sha256: ' + digest, result, re.I), (case, name, result)
            else:
                assert 'Not found' in result.splitlines()[0], (case, name, result)
        print('PASS', case)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    for arg in ('client', 'plugin', 'install', 'bsp', 'root'):
        parser.add_argument(arg, type=Path)
    parser.add_argument('--device', default='0')
    args = parser.parse_args()
    root = Path(tempfile.mkdtemp(prefix='map-materials-', dir=args.root.resolve(strict=True)))
    print('Scratch:', root, flush=True)
    run(args, root)
