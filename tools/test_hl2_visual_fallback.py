#!/usr/bin/env python3
"""Compare a baseline and candidate Linux engine with isolated Steam libraries.

No real Steam install is needed for the synthetic cases. Logs stay below --root.
"""
import argparse
import hashlib
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile

from test_steam_mounts_runtime import ANSI, config

PORTAL, CSS, TF2, HL2, MOM = ('Portal/hl2', 'Counter-Strike Source/hl2',
    'Team Fortress 2/hl2', 'Half-Life 2/hl2', 'Momentum Mod Playtest/mount')
GMOD = 'GarrysMod/sourceengine'
MATERIAL = 'materials/provider_test/probe.vmt'
TEXTURE = 'materials/provider_test/probe.vtf'
MODEL = 'models/provider_test/probe.mdl'
LOOSE = 'materials/provider_test/loose.vmt'
UNRELATED = 'materials/provider_test/unrelated.vmt'
CFG = 'cfg/provider_test.cfg'
# Patch 2923: Half-Life 2's rocket launcher passes the filter by exact name, its neighbours don't.
LAUNCHER = [f'models/weapons/{m}{e}' for m in ('v_rpg', 'w_rocket_launcher', 'w_missile_launch') for e in ('.mdl', '.vvd', '.dx90.vtx')]
NEIGHBOURS = ['models/weapons/v_rpg.phy', 'models/weapons/v_rpg.sw.vtx', 'models/weapons/v_rpg2.mdl',
              'models/weapons/v_shotgun.mdl', 'models/v_rpg.mdl', 'scripts/v_rpg.mdl']


def vpk(folder, stem, entries, partial=False):
    groups = {}
    for filename, data in entries.items():
        d, basename = filename.rsplit('/', 1)
        name, ext = basename.rsplit('.', 1)
        groups.setdefault(ext, {}).setdefault(d, {})[name] = data
    tree, payload = bytearray(), bytearray()
    for ext, dirs in groups.items():
        tree += ext.encode() + b'\0'
        for d, files in dirs.items():
            tree += d.encode() + b'\0'
            for name, data in files.items():
                tree += name.encode() + b'\0'
                tree += struct.pack('<IHHIIH', 0, 0, 0, len(payload), len(data), 0xffff)
                payload += data
            tree += b'\0'
        tree += b'\0'
    tree += b'\0'
    (folder / f'{stem}_dir.vpk').write_bytes(struct.pack('<III', 0x55aa1234, 1, len(tree)) + tree)
    (folder / f'{stem}_000.vpk').write_bytes(payload[:1] if partial else payload)


def install(common, provider, mode='complete'):
    path = common / provider
    path.mkdir(parents=True)
    (path / LOOSE).parent.mkdir(parents=True)
    (path / LOOSE).write_bytes(b'loose material')
    vpk(path, 'unrelated', {UNRELATED: b'unrelated asset'})
    prefix = provider.encode()
    if provider == MOM:
        vpk(path, 'hl2', {MATERIAL: prefix + b' vmt', TEXTURE: prefix + b' vtf'})
    else:
        vpk(path, 'hl2_misc', {MATERIAL: prefix + b' vmt', MODEL: b'protected model', CFG: b'config',
                                **{p: prefix + b' ' + p.encode() for p in LAUNCHER + NEIGHBOURS}})
        vpk(path, 'hl2_textures', {TEXTURE: prefix + b' vtf'}, partial=mode == 'truncated')
        if mode == 'missing':
            (path / 'hl2_textures_000.vpk').unlink()
        elif mode == 'unterminated':
            # A single space needs a terminating NUL to denote an empty extension.
            # Put it at the last byte so the parser must not inspect tree[1].
            (path / 'hl2_textures_dir.vpk').write_bytes(struct.pack('<III', 0x55aa1234, 1, 1) + b' ')


def run(root, name, client, plugin, *, setup, source, expected, enabled=None,
        addons='', late=False, probes=None, weapon_ready=None):
    run = root / name
    home = run / 'home'
    apps = home / '.local/share/Steam/steamapps'
    library = run / 'second Steam library'
    primary, secondary = apps / 'common', library / 'steamapps/common'
    primary.mkdir(parents=True)
    secondary.mkdir(parents=True)
    (apps / 'libraryfolders.vdf').write_text(config(
        f'"0" {{ "path" "{apps.parent}" }}\n"1" {{ "path" "{library}" }}\n'))
    setup(primary, secondary)
    game = run / 'ftesurf'
    game.mkdir()
    if addons:
        (game / 'fs_addons.txt').write_text(addons)
    binary = run / 'test-client'
    shutil.copy2(client, binary)
    shutil.copy2(plugin, run / plugin.name)
    manifest = run / 'default.fmf'
    manifest.write_text('FTEMANIFEST 1\nGAME "FTESurf"\nNAME "HL2 visual fallback test"\n'
        'BASEGAME "ftesurf"\nDISABLEHOMEDIR 1\n-set r_builtinpalette 1\n')
    command = [str(binary), '-basedir', str(run), '-manifest', str(manifest), '-nohome', '-noupdate',
        '-nosound', '-nocdaudio', '-noworker', '+set', 'vid_renderer', 'headless',
        '+set', 'cfg_save_auto', '0', '+set', 'con_savehistory', '0', '+set', 'fs_cssauto', '0']
    if enabled is not None:
        command += ['+set', 'fs_hl2_fallback', str(int(enabled))]
    command += ['+plug_load', 'hl2', '+fs_restart', '+path']
    if late:
        (run / 'late' / MATERIAL).parent.mkdir(parents=True)
        (run / 'late' / MATERIAL).write_bytes(b'late explicit override')
        command += ['+fs_useaddons', 'late']
    if weapon_ready is not None:
        command += ['+fs_css_weapon_mount', '+fs_css_weapon_assets']
    probes = probes or (MATERIAL, TEXTURE, MODEL, LOOSE, UNRELATED, CFG)
    for p in probes:
        command += ['+echo', 'LOCATE:' + p, '+flocate', p]
        if p in expected:
            command += ['+echo', 'HASH:' + p, '+fs_hash', p]
    command += ['+echo', 'PROBE-DONE', '+quit']
    env = dict(os.environ, HOME=str(home), XDG_DATA_HOME=str(run / 'xdg'), DISPLAY='', WAYLAND_DISPLAY='')
    result = subprocess.run(command, cwd=run, env=env, capture_output=True, text=True, timeout=30, errors='replace')
    log = ANSI.sub('', result.stdout + result.stderr)
    (run / 'engine.log').write_text(log)
    assert result.returncode == 0 and 'PROBE-DONE' in log, (name, result.returncode)
    if weapon_ready is not None:
        state = 1 if weapon_ready else -1
        assert f'"fs_css_weapon_assets" is "{state}"' in log, (name, 'weapon mount state')
    chosen = set(re.findall(r'^HL2 visual fallback: (.+) \(materials only\)$', log, re.M))
    assert chosen == ({source} if source else set()), (name, chosen, source)
    for p in probes:
        line = re.search(rf'^LOCATE:{re.escape(p)}\n([^\n]+)', log, re.M)
        assert line, (name, p, 'locate did not act')
        if p not in expected:
            assert 'Not found' in line[1], (name, p, line[1])
            continue
        origin, payload = expected[p]
        assert origin in line[1] and 'bytes' in line[1], (name, p, line[1], origin)
        digest = hashlib.sha256(payload).hexdigest()
        section = log.split(f'HASH:{p}\n', 1)[1].split('\nLOCATE:', 1)[0].split('\nPROBE-DONE', 1)[0]
        assert re.search(rf'^  sha256: {digest}$', section, re.M | re.I), (name, p, section)
    print('PASS', name, flush=True)


def expected(provider):
    return {p: (provider, provider.encode() + suffix) for p, suffix in [(MATERIAL, b' vmt'), (TEXTURE, b' vtf')]}


def main():
    a = argparse.ArgumentParser(description=__doc__)
    for arg in ('baseline', 'baseline_plugin', 'candidate', 'candidate_plugin', 'root'):
        a.add_argument(arg, type=Path)
    args = a.parse_args()
    root = Path(tempfile.mkdtemp(prefix='hl2-visual-', dir=args.root.resolve(strict=True)))
    base = args.baseline.resolve(strict=True), args.baseline_plugin.resolve(strict=True)
    subject = args.candidate.resolve(strict=True), args.candidate_plugin.resolve(strict=True)
    portal = lambda p, s: install(s, PORTAL)
    run(root, 'baseline-sibling', *base, setup=portal, source=None, expected={})
    run(root, 'default-on', *subject, setup=portal, source=PORTAL, expected=expected(PORTAL))
    found = {p: (PORTAL, PORTAL.encode() + b' ' + p.encode()) for p in LAUNCHER}
    for i in range(3):      # the engine takes a limited number of arguments
        probes = (*LAUNCHER, *NEIGHBOURS)[i::3]
        run(root, f'launcher-{i}', *subject, setup=portal, source=PORTAL, probes=probes,
            expected={p: found[p] for p in probes if p in found})
    run(root, 'launcher-disabled', *subject, setup=portal, source=None, probes=LAUNCHER[:3], expected={}, enabled=False)
    run(root, 'disabled', *subject, setup=portal, source=None, expected={}, enabled=False)
    run(root, 'no-provider', *subject, setup=lambda p, s: None, source=None, expected={})
    run(root, 'explicit-on', *subject, setup=portal, source=PORTAL, expected=expected(PORTAL), enabled=True)
    run(root, 'old-plugin', subject[0], base[1], setup=portal, source=None, expected={})
    for game, label in [(CSS, 'css'), (TF2, 'tf2'), (GMOD, 'gmod')]:
        run(root, label, *subject, setup=lambda p, s: install(p, game), source=game, expected=expected(game))
    run(root, 'prefer-portal', *subject, setup=lambda p, s: (install(p, CSS), install(s, PORTAL)),
        source=PORTAL, expected=expected(PORTAL))
    for case in ('missing', 'truncated', 'unterminated'):
        run(root, case + '-try-next', *subject,
            setup=lambda p, s: (install(p, PORTAL, case), install(s, CSS)), source=CSS, expected=expected(CSS))
    run(root, 'no-partial-mount', *subject, setup=lambda p, s: install(p, PORTAL, 'missing'), source=None, expected={})
    for cohort, binaries in [('baseline', base), ('candidate', subject)]:
        run(root, 'stock-' + cohort, *binaries, setup=lambda p, s: (install(p, HL2), install(s, PORTAL)),
            addons=f'steam:{HL2}\n', source=None, probes=(MATERIAL, TEXTURE, MODEL),
            expected={**expected(HL2), MODEL: (HL2, b'protected model')})
        run(root, 'momentum-' + cohort, *binaries, setup=lambda p, s: (install(p, MOM), install(s, PORTAL)),
            source=None, expected=expected(MOM))
    run(root, 'later-exact-addon-wins', *subject, setup=portal, source=PORTAL, late=True,
        expected={**expected(PORTAL), MATERIAL: ('/late/', b'late explicit override')})


if __name__ == '__main__':
    main()
