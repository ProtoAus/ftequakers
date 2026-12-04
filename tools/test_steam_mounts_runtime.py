#!/usr/bin/env python3
"""Exercise Steam discovery and actual VPK lookup with a Linux client and HL2 plugin.

Uses only synthetic assets and Steam libraries. Pass a fresh scratch directory
(or use the default temporary one). No real Steam install or display is needed.
"""
import argparse
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile

CSS = 'Counter-Strike Source/cstrike'
CSGO = 'Counter-Strike Global Offensive/csgo'
LEGACY = 'csgo legacy/csgo'
ANSI = re.compile(r'\x1b\[[0-9;]*m')


def config(text):
    return '"libraryfolders"\n{\n' + text + '}\n'


def vpk(asset, payload):
    tree = (b'txt\0materials\0' + asset.encode('ascii') + b'\0'
            + struct.pack('<IHHIIH', 0, len(payload), 0x7fff, 0, 0, 0xffff)
            + payload + b'\0\0\0')
    return struct.pack('<III', 0x55aa1234, 1, len(tree)) + tree


def install(library, game, pack, asset=None, appid=None, broken=False):
    steamapps = library / 'steamapps'
    folder = steamapps / 'common' / game
    folder.mkdir(parents=True, exist_ok=True)
    (folder / 'gameinfo.txt').write_text('GameInfo {}\n')
    if asset is not None:
        (folder / pack).write_bytes(vpk(asset, b'test steam mount\n'))
    elif broken:
        (folder / pack).write_bytes(struct.pack('<III', 0x55aa1234, 1, 999))
    if appid is not None:
        (steamapps / f'appmanifest_{appid}.acf').write_text(
            f'"AppState"\n{{\n"appid" "{appid}"\n"installdir" "{game.split("/")[0]}"\n'
            '"StateFlags" "4"\n"InstalledDepots" { "2" { "manifest" "3" } }\n}\n')
    return folder


def run_case(root, client, plugin, name, spec, *, auto=False,
             css_old=None, css_current=None, legacy=None, override=None, old_vdf=False):
    run = root / name
    home = run / 'home'
    xdg = run / 'xdg'
    apps = home / '.local/share/Steam/steamapps'
    game = run / 'ftesurf'
    apps.mkdir(parents=True)
    game.mkdir()
    xdg.mkdir()
    binary = run / client.name
    shutil.copy2(client, binary)
    shutil.copy2(plugin, run / plugin.name)
    (run / 'default.fmf').write_text('FTEMANIFEST 1\nGAME "FTESurf"\n'
        'NAME "Isolated Steam discovery"\nBASEGAME "ftesurf"\nDISABLEHOMEDIR 1\n'
        '-set r_builtinpalette 1\n')
    if not auto:
        (game / 'fs_addons.txt').write_text(f'steam:{spec}\n')
    old, active = run / 'old Steam Library', run / 'active Steam Library'
    if old_vdf:
        vdf = f'"0" "{old}"\n"1" "{active}"\n'
    else:
        vdf = (f'"0" {{ "path" "{old}" "apps" {{ }} }}\n'
               f'"1" {{ "path" "{active}" "apps" {{ "240" "10" }} }}\n')
    (apps / 'libraryfolders.vdf').write_text(config(vdf))
    if css_old is not None:
        install(old, CSS, 'cstrike_pak_dir.vpk',
                asset='old_probe' if css_old == 'valid' else None, broken=css_old == 'broken')
    if css_current is not None:
        path, id_ = css_current
        install(active, path, 'cstrike_pak_dir.vpk', asset='active_probe', appid=id_)
    if legacy is not None:
        # An installed CS2 AppID 730 with only its Source 2 content is not a match.
        install(old, 'Counter-Strike Global Offensive/game/csgo', 'pak01_dir.vpk',
                asset='source2_probe', appid=730)
        if legacy:
            install(active, LEGACY, 'pak01_dir.vpk', asset='legacy_probe', appid=4465480)
    if override is not None:
        custom = run / 'custom library'
        install(custom, CSS, 'cstrike_pak_dir.vpk',
                asset='override_probe' if override == 'valid' else None)
        (run / 'steam_libraries.txt').write_text(f'{custom}\n')
    env = dict(os.environ, HOME=str(home), XDG_DATA_HOME=str(xdg), DISPLAY='', WAYLAND_DISPLAY='')
    # No map or background loading is needed for the fixture.
    args = [str(binary), '-basedir', str(run), '-nohome', '-noupdate', '-nosound', '-nocdaudio', '-noworker',
            '-manifest', str(run / 'default.fmf'), '+set', 'cfg_save_auto', '0',
            '+set', 'vid_renderer', 'headless', '+set', 'fs_cssauto', str(int(auto)),
            '+plug_load', 'hl2', '+fs_restart', '+fs_steamlibs', '+path']
    assets = ('old_probe', 'active_probe', 'legacy_probe', 'source2_probe', 'override_probe')
    for key in assets:
        args += ['+echo', 'PROBE:' + key, '+flocate', f'materials/{key}.txt']
    result = subprocess.run(args + ['+quit'], cwd=run, env=env, capture_output=True,
                            text=True, timeout=18, errors='replace')
    log = ANSI.sub('', result.stdout + result.stderr)
    (run / 'engine.log').write_text(log)
    assert result.returncode == 0, (name, result.returncode, run / 'engine.log')
    found = set()
    for key in assets:
        probe = re.search(rf'^PROBE:{key}\n([^\n]+)', log, re.M)
        assert probe, (name, key, run / 'engine.log')
        line = probe.group(1)
        if 'Not found' not in line:
            assert 'bytes' in line and '.vpk' in line, (name, key, line)
            found.add(key)
    return found


def suite(root, client, plugin, only):
    cases = [
        ('stale-marker', CSS, {'active_probe'},
         dict(css_old='marker', css_current=(CSS, 240))),
        ('truncated-index', CSS, {'active_probe'},
         dict(css_old='broken', css_current=(CSS, None), old_vdf=True)),
        ('registered-renamed-install', CSS, {'active_probe'},
         dict(css_old='valid', css_current=('Renamed Counter-Strike Source/cstrike', 240))),
        ('unregistered-fallback', CSS, {'old_probe'}, dict(css_old='valid', old_vdf=True)),
        ('automatic-css-no-config', CSS, {'active_probe'},
         dict(css_old='marker', css_current=(CSS, 240), auto=True)),
        ('incomplete-override', CSS, {'active_probe'},
         dict(css_current=(CSS, 240), override='marker')),
        ('valid-override', CSS, {'override_probe'},
         dict(css_current=(CSS, 240), override='valid')),
        ('legacy-alias', CSGO, {'legacy_probe'}, dict(legacy=True)),
        ('cs2-is-not-source1', CSGO, set(), dict(legacy=False)),
    ]
    if only:
        cases = [c for c in cases if c[0] == only]
        if not cases:
            raise ValueError(f'unknown case: {only}')
    for name, spec, expected, options in cases:
        found = run_case(root, client, plugin, name, spec, **options)
        assert found == expected, f'{name}: found {sorted(found)}, expected {sorted(expected)} (see {root / name / "engine.log"})'
        print(f'PASS {name}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('client', type=Path)
    parser.add_argument('hl2_plugin', type=Path)
    parser.add_argument('--root', type=Path, help='existing scratch parent; creates a fresh subdirectory')
    parser.add_argument('--case', help='run just the named case')
    args = parser.parse_args()
    client, plugin = (path.resolve(strict=True) for path in (args.client, args.hl2_plugin))
    if args.root:
        root = Path(tempfile.mkdtemp(prefix='steam-mounts-', dir=args.root.resolve(strict=True)))
        suite(root, client, plugin, args.case)
    else:
        with tempfile.TemporaryDirectory(prefix='steam-mounts-') as root:
            suite(Path(root), client, plugin, args.case)


if __name__ == '__main__':
    main()
