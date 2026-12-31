#!/usr/bin/env python3
"""Offline contracts of setup-proton-nr.py. No network, compiler, driver, Proton or game required."""

import hashlib
import importlib.util
import io
import os
from contextlib import redirect_stdout
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch


def load(name):
    spec = importlib.util.spec_from_file_location(name.replace('-', '_'), Path(__file__).with_name(name + '.py'))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


setup, native = load('setup-proton-nr'), load('setup-linux')


class ProtonSetupTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.home = Path(temp.name)
        self.root = self.home / 'Games/NR'
        self.game = self.root / 'game'
        self.newest = '1.2.3'
        self.runs = []
        env = {k: v for k, v in os.environ.items() if not k.startswith(('XDG_', 'PRESSURE_'))}
        for item in (patch.dict(os.environ, {**env, 'HOME': str(self.home)}, clear=True), patch.object(setup, 'latest', lambda: self.newest),
                     patch.object(setup, 'install_dlss', self.dlss), patch.object(setup, 'fetch', self.fetch),
                     patch.object(setup, 'unpack', self.unpack), patch.object(setup, 'packages'), patch.object(setup, 'gpu', return_value='RTX'),
                     patch.object(setup, 'missing_dlss', lambda dlss: [] if (dlss / 'done').exists() else [setup.COMPANION]),
                     patch.object(setup.subprocess, 'run', self.run_game), patch.object(os, 'geteuid', return_value=1000)):
            item.start()
            self.addCleanup(item.stop)

    def fetch(self, url, target, sha=None, big=False):
        self.assertTrue(url.startswith('https://dl.proto.bar/ftesurf/ftesurf-1.2.'), url)
        target.write_text(hashlib.sha256(b'').hexdigest() if url.endswith('.sha256') else '')

    def unpack(self, archive, folder, *members):
        for name, text in {'ftesurf64.exe': 'exe', 'VERSION.txt': f'World of Surf {self.newest}\n', 'ftesurf/fs_addons.txt': 'shipped',
                           'ftesurf/menu.dat': self.newest, 'ftesurf/maps/zones/local/README': 'shipped'}.items():
            (folder / name).parent.mkdir(parents=True, exist_ok=True)
            (folder / name).write_text(text)

    def dlss(self, root, lack, work, archive, game=None):
        game = game or root / 'game'
        (game / 'dlss').mkdir(exist_ok=True)
        (game / 'dlss/done').touch()

    def run_game(self, command, **how):
        if command[0] != 'umu-run':     # a desktop notification
            return setup.subprocess.CompletedProcess(command, 0)
        self.runs.append((command, how))
        (self.game / 'ftesurf/logs').mkdir(exist_ok=True)
        (self.game / 'ftesurf/logs/qconsole.log').write_text('[DLSS NR] ready\n[DLSS NR] intensity 1/3\n')
        return setup.subprocess.CompletedProcess(command, 0)

    def invoke(self, *flags, answer='y'):
        out = io.TextIOWrapper(io.BytesIO(), 'utf-8', write_through=True)
        with patch.object(sys, 'argv', ['setup', str(self.root), *flags]), patch('builtins.input', return_value=answer), redirect_stdout(out):
            try:
                setup.main()
            except SystemExit as exc:
                return exc.code, out.buffer.getvalue().decode()
        return 0, out.buffer.getvalue().decode()

    def test_pins_match_the_native_setup(self):
        for name, sha in native.SDK.items():
            if name.startswith('include/'):
                self.assertEqual(setup.SDK[name], sha, name)
        for name in ('engine/vk/vk_dlss_api.h', 'tools/dlss/ngx_sr.c'):
            self.assertEqual(setup.SOURCE[name], native.SOURCE[name])
        self.assertEqual((setup.NVIDIA, setup.VK), (native.NVIDIA, (native.VK_URL, native.VK_SHA)))
        for name, sha in setup.SOURCE.items():
            self.assertEqual(setup.digest(Path(__file__).parents[2] / name), sha, name)

    def test_install_play_update(self):
        self.assertEqual(self.invoke('--check')[0], 1)
        self.assertEqual(self.invoke(answer='')[0], 0)
        self.assertFalse(self.game.exists())
        self.assertEqual(self.invoke()[0], 0)
        self.assertEqual(self.invoke('--check')[0], 0)
        entry = (self.home / '.local/share/applications/worldofsurf-nr.desktop').read_text()
        self.assertIn(f'Exec=python3 -I "{self.root}/setup-proton-nr.py" --play "{self.root}"', entry)

        code, text = self.invoke('--play')
        self.assertEqual(code, 0)
        self.assertIn('intensity 1/3', text)
        command, how = self.runs[-1]
        self.assertEqual(command[:4], ['umu-run', f'{self.game}/ftesurf64.exe', '-manifest', 'default.fmf'])
        self.assertIn('vk_dlss_nr', command)
        self.assertEqual((how['cwd'], how['env']['WINEPREFIX']), (self.game, f'{self.root}/prefix'))

        # The player's own files outlive an update; the first-start settings are not forced on again.
        (self.game / 'ftesurf/ftesurf.cfg').write_text('mine')
        (self.game / 'ftesurf/fs_addons.txt').write_text('mine')
        (self.game / 'ftesurf/maps/zones/local/README').write_text('mine')
        self.newest = '1.2.4'
        self.assertEqual(self.invoke('--play')[0], 0)
        self.assertNotIn('vk_dlss_nr', self.runs[-1][0])
        self.assertEqual(setup.installed(self.root), '1.2.4')
        self.assertEqual((self.game / 'ftesurf/menu.dat').read_text(), '1.2.4')
        for name in ('ftesurf.cfg', 'fs_addons.txt', 'maps/zones/local/README'):
            self.assertEqual((self.game / 'ftesurf' / name).read_text(), 'mine', name)

        # Offline: play what is there.
        with patch.object(setup, 'latest', side_effect=OSError):
            self.assertEqual(self.invoke('--play')[0], 0)
        self.assertEqual(len(self.runs), 3)

    def test_files_for_a_copy_in_steam(self):
        copy = self.home / 'WOS windows'
        copy.mkdir()
        with self.assertRaisesRegex(ValueError, 'no ftesurf64.exe'):
            self.invoke('--files', str(copy))
        (copy / 'ftesurf64.exe').write_text('mine')
        self.assertEqual(self.invoke('--files', str(copy), '--check')[0], 1)
        self.assertEqual(self.invoke('--files', str(copy), answer='')[0], 0)
        self.assertFalse((copy / 'dlss').exists())
        code, text = self.invoke('--files', str(copy))
        self.assertEqual(code, 0)
        self.assertIn('DLSS 5 NR > Full', text)
        self.assertTrue((copy / 'dlss/done').exists())
        self.assertEqual(self.invoke('--files', str(copy), '--check')[0], 0)
        self.assertEqual((copy / 'ftesurf64.exe').read_text(), 'mine')
        self.assertFalse(self.root.exists() or (self.home / '.local/share/applications').exists())
        self.assertEqual(sorted(p.name for p in copy.iterdir()), ['dlss', 'ftesurf64.exe', 'steam_libraries.txt'])

    def test_steam_libraries(self):
        steam, other = self.home / '.local/share/Steam', self.home / 'disk/Steam Library'
        for path in (steam, other):
            (path / 'steamapps/common').mkdir(parents=True)
        (steam / 'steamapps/libraryfolders.vdf').write_text(f'"0" {{ "path"\t\t"{steam}" }} "1" {{ "path"\t\t"{other}" }} "2" {{ "path" "/gone" }}')
        self.assertEqual(setup.steam_libraries(), [steam.resolve(), other.resolve()])
        self.invoke()
        text = (self.game / 'steam_libraries.txt').read_text()
        self.assertEqual(text.splitlines()[1:], ['Z:' + str(p.resolve()).replace('/', '\\') for p in (steam, other)])
        (self.game / 'steam_libraries.txt').write_text('D:\\mine\n')
        self.invoke()
        self.assertEqual((self.game / 'steam_libraries.txt').read_text(), 'D:\\mine\n')

    def test_refusals(self):
        with self.assertRaisesRegex(ValueError, 'Nothing is installed'):
            self.invoke('--play')
        self.root.mkdir(parents=True)
        (self.root / 'ftesurf64').touch()
        with self.assertRaisesRegex(ValueError, 'existing game folder'):
            self.invoke()
        self.root = self.home / 'odd$name'
        with self.assertRaisesRegex(ValueError, 'Choose a folder'):
            self.invoke()

    def test_proton_choice(self):
        self.assertIsNone(setup.proton() if not Path('/usr/share/steam/compatibilitytools.d').exists() else None)
        tools = self.home / '.local/share/Steam/compatibilitytools.d'
        for name in ('GE-Proton10-9', 'Luxtorpeda Latest'):
            (tools / name).mkdir(parents=True)
            (tools / name / 'proton').touch()
        found = setup.proton()
        self.assertTrue('cachyos' in found.name or found.name == 'GE-Proton10-9')


if __name__ == '__main__':
    unittest.main()
