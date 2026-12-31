#!/usr/bin/env python3
"""Linux client tests for Source map dependencies, using synthetic Steam packs.

Supply a small local Source BSP with uncompressed texture lumps (at least 13
used material names for --momentum/--partial) and a WOS install containing
default.fmf and gamecode. Only scratch copies are edited. Use --device for
the software EGL device on a multi-GPU host.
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
from test_steam_mounts_runtime import CSS, LEGACY, config, install

TF = 'Team Fortress 2/tf'
GO = 'Counter-Strike Global Offensive/csgo'
KEYS = ('split', 'combined', 'embedded', 'loose')
PROBES = [f'materials/probe/{key}.vmt' for key in KEYS]
SPLIT, COMBINED, EMBEDDED, LOOSE = PROBES
IMAGE = 'materials/probe/split.vtf'
UNRELATED = 'materials/probe/unrelated.vmt'
OTHER = 'scripts/probe.txt'
EXTRAS = ('dlc1', 'dlc2', 'update', 'bonus', 'custom', 'folder', 'tfloose', 'cssloose', 'hammer')
EXTRA_FILES = {name: f'materials/probe/{name}.vmt' for name in EXTRAS}
BLOCKED = ['cfg/hidden.cfg', 'models/probe.mdl', 'materials/probe/readme.txt',
           'materials/probe/outside.vmt', 'materials/probe/chunk.vmt']


def material(key):
    return f'LightmappedGeneric {{ "$basetexture" "probe/split" }} // {key}\n'.encode()


def probe_map(source, keys=KEYS):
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
        names += f'PROBE/{keys[i % len(keys)]}\0'.encode()
    replace(43, names)
    replace(44, offsets)
    archive = io.BytesIO()
    with zipfile.ZipFile(archive, 'w') as pak:
        pak.writestr(EMBEDDED, material('packed'))
    replace(40, archive.getvalue())
    return data


def momentum(library, tf, portal, partial):
    # Renamed Steam install, a non-standard layer, and duplicate materials
    # distinguish gameinfo discovery from a fixed list of common directories.
    mom = install(library, 'Renamed Momentum/momentum', '', appid=1802710)
    (mom / 'gameinfo.txt').write_text('''"GameInfo" {
        mount {
            440 { tf { vpk tf2_misc_dir vpk tf2_textures_dir dir download } }
            240 { cstrike { vpk cstrike_pak_dir dir download } }
            4465480 { csgo { vpk pak01 } }
            620 {
                update { vpk pak01 } // most recent first
                portal2_dlc2 { vpk pak01 }
                portal2_dlc1 { vpk pak01 }
                missing { vpk pak01 }
                bonus { vpk extras }
                "../outside" { vpk pak01 }
                portal2 { vpk pak01 }
            }
        }
        FileSystem { SearchPaths {
            game+mod momentum/custom/*
            game+mod |gameinfo_path|.
            game+hammer hammer
        } }
    }''')
    for layer, name in [('portal2_dlc1', 'dlc1'), ('portal2_dlc2', 'dlc2'), ('update', 'update'), ('bonus', 'bonus')]:
        if partial and name in ('dlc2', 'update'):
            continue  # no DLC2 or update: only the earlier layer's copies exist
        folder = portal.parent / layer
        folder.mkdir()
        files = {EXTRA_FILES[name]: material(name), EXTRA_FILES['update']: material(name),
                 OTHER: b'do not mount scripts'}
        if name == 'dlc1':
            files[EXTRA_FILES['dlc2']] = material('lower')
        vpk(folder, 'extras' if name == 'bonus' else 'pak01', files)
    outside = portal.parent.parent / 'outside'
    outside.mkdir()
    vpk(outside, 'pak01', {BLOCKED[3]: material('outside')})
    css = install(library, CSS, '', appid=240)
    vpk(css, 'cstrike_pak', {UNRELATED.replace('unrelated', 'stock'): material('css')})
    custom = mom / 'custom'
    for folder, key in [(custom / 'a', 'folder'), (tf / 'download', 'tfloose'),
                        (css / 'download', 'cssloose'), (mom.parent / 'hammer', 'hammer')]:
        for name in [EXTRA_FILES[key], *BLOCKED[:3]]:
            path = folder / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(material(key))
    vpk(custom, 'b', {EXTRA_FILES['custom']: material('custom'), EXTRA_FILES['folder']: material('later')})
    (custom / 'b_dir.vpk').rename(custom / 'b.vpk')
    vpk(custom, 'b_001', {BLOCKED[4]: material('chunk')})
    (custom / 'b_001_dir.vpk').rename(custom / 'b_001.vpk')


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
    vpk(tf, 'tf2_textures', {IMAGE: b'image probe'}, partial=args.partial)
    go_files = {COMBINED: material('go'), OTHER: b'full mount only'}
    if args.partial:
        # A broken image archive must not leave TF2's VMT above a working pair.
        go_files.update({SPLIT: material('go fallback'), IMAGE: b'other image'})
    vpk(go, 'pak01', go_files)
    vpk(portal, 'pak01', {UNRELATED: material('unused')})

    if args.momentum:
        momentum(library, tf, portal, args.partial)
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
    keys = KEYS + EXTRAS if args.momentum else KEYS
    checks = PROBES + [IMAGE, OTHER, UNRELATED]
    if args.momentum:
        checks += list(EXTRA_FILES.values()) + BLOCKED
    cases = ('off', 'auto', 'indexed', 'base', 'plain')
    commands = ['cfg_save_auto 0', 'cl_idlefps 0', 'cl_maxfps 100', 'fs_assetcache 0',
                'waitms 1600', 'log_name probe', 'log_dir logs', 'log_enable 1',
                'plug_load hl2', 'fs_restart', 'waitms 300']
    for case in cases:
        selected = {'plain': ('embedded', 'loose'), 'base': ('unrelated',)}.get(case, keys)
        (game / f'maps/probe_{case}.bsp').write_bytes(probe_map(args.bsp, selected))
        commands += [f'fs_automount {int(case != "off")}', f'map probe_{case}',
                     'waitms 4000', f'echo START-{case}', 'fs_automount_state']
        for name in checks:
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
    assert log.count('FTESurf CSQC loaded') >= len(cases), 'map loads did not act'
    assert f'probe_off.bsp: {len(keys)-2} material(s) did not resolve' in log
    tf_count = '2 world materials' if args.momentum and not args.partial else '1 world material'
    go_count = '2 world materials' if args.partial else '1 world material'
    assert f'probe_auto.bsp needs {TF} ({tf_count})' in log
    assert f'probe_auto.bsp needs {GO} ({go_count})' in log
    assert 'probe_base.bsp needs Portal 2/portal2 (1 world material)' in log
    assert not re.search(r'probe_(?:auto|indexed|base|plain)\.bsp: [1-9]\d* material\(s\) did not resolve', log)
    for case in cases:
        section, _ = log.split('START-' + case + '\n', 1)[1].split('END-' + case, 1)
        state = {'off': 4, 'plain': 0}.get(case, 1)
        assert f'"fs_automount_state" is "{state}"' in section
        expected = {EMBEDDED: material('packed'), LOOSE: material('game')}
        if case in ('auto', 'indexed'):
            expected.update({SPLIT: material('tf'), IMAGE: b'image probe', COMBINED: material('go')})
            if args.momentum:
                expected.update({path: material(key) for key, path in EXTRA_FILES.items()})
                expected[UNRELATED] = material('unused')  # base pack backs the DLC layers
            if args.partial:
                expected.update({SPLIT: material('go fallback'), IMAGE: b'other image',
                                 EXTRA_FILES['dlc2']: material('lower'), EXTRA_FILES['update']: material('dlc1')})
        if case == 'indexed':
            expected[OTHER] = b'full mount only'
        if case == 'base':
            expected[UNRELATED] = material('unused')
            if args.momentum:
                expected.update({EXTRA_FILES[k]: material(k) for k in ('dlc1', 'dlc2', 'update', 'bonus')})
                if args.partial:
                    expected.update({EXTRA_FILES['dlc2']: material('lower'), EXTRA_FILES['update']: material('dlc1')})
        for name in checks:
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
    parser.add_argument('--momentum', action='store_true', help='include custom, download and DLC mounts')
    parser.add_argument('--partial', action='store_true', help='Momentum with missing layers and damaged TF2 images')
    args = parser.parse_args()
    args.momentum = args.momentum or args.partial
    root = Path(tempfile.mkdtemp(prefix='map-materials-', dir=args.root.resolve(strict=True)))
    print('Scratch:', root, flush=True)
    run(args, root)
