#!/usr/bin/env python3
"""Offline Linux installer contracts. No network, compiler, driver or game required."""

from contextlib import redirect_stdout
import hashlib
import importlib.util
import io
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch


spec = importlib.util.spec_from_file_location('setup_linux', Path(__file__).with_name('setup-linux.py'))
setup = importlib.util.module_from_spec(spec)
spec.loader.exec_module(setup)


class SetupTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.game = self.root / 'Game [RTX]'
        self.game.mkdir()
        self.exe = self.game / 'ftesurf64'
        self.exe.write_bytes(b'\x7fELF\x02...fte-ngx-sr.so')
        (self.game / 'default.fmf').touch()
        self.dest = self.game / 'dlss'
        self.downloads = []
        self.fixtures = {name: (path, hashlib.sha256(name.encode()).hexdigest())
                         for name, (path, _) in setup.FILES.items()}

    def invoke(self, *flags, answer='y', corrupt=False):
        def download(url, path, expected):
            self.assertTrue(url.startswith(setup.NVIDIA + '/'))
            self.downloads.append(path.name)
            path.write_bytes(b'bad' if corrupt else path.name.encode())
            setup.verify(path, expected)

        def compile_bridge(work, output):
            output.write_bytes(b'fixture')

        messages = io.StringIO()
        with patch.object(sys, 'argv', ['setup', str(self.game), *flags]), \
                patch.object(setup, 'FILES', self.fixtures), patch.object(setup, 'fetch', download), \
                patch.object(setup, 'build', compile_bridge), patch.object(os, 'geteuid', return_value=1000), \
                patch.object(setup.shutil, 'which', return_value='/bin/unused'), \
                patch('builtins.input', return_value=answer), redirect_stdout(messages):
            setup.main()
        return messages.getvalue()

    def test_preview_cancel_and_bad_download(self):
        with self.assertRaises(SystemExit) as result:
            self.invoke('--check')
        self.assertEqual(result.exception.code, 1)
        self.invoke(answer='')
        self.assertFalse(self.downloads)
        with self.assertRaisesRegex(ValueError, 'SHA-256'):
            self.invoke(corrupt=True)
        self.assertFalse(self.dest.exists())
        self.assertFalse(list(self.game.glob('.dlss-*')))

    def test_fresh_repeat_and_tamper(self):
        self.assertIn('[DLSS SR]', self.invoke())
        self.assertCountEqual(self.downloads, [setup.RUNTIME, setup.NOTICE])
        self.downloads.clear()
        self.exe.write_bytes(self.exe.read_bytes() + b' vk_dlss_status')
        self.assertIn('vk_dlss_status', self.invoke('--check'))
        self.invoke()
        self.assertFalse(self.downloads)
        (self.dest / setup.BRIDGE).write_bytes(b'changed')
        with self.assertRaisesRegex(ValueError, 'SHA-256'):
            self.invoke()
        self.assertEqual((self.dest / setup.BRIDGE).read_bytes(), b'changed')

    def test_reuse_preserves_unrelated_files(self):
        self.dest.mkdir()
        other = self.dest / 'keep.txt'
        other.write_text('unrelated')
        local = self.root / 'manual.so'
        local.write_text(setup.RUNTIME)
        self.invoke('--runtime', str(local))
        self.assertEqual(self.downloads, [setup.NOTICE])
        self.assertEqual(other.read_text(), 'unrelated')
        self.assertEqual(local.read_bytes(), (self.dest / setup.RUNTIME).read_bytes())

    def test_wrong_client_symlinks_and_conflicts(self):
        self.dest.symlink_to(self.root)
        with self.assertRaisesRegex(ValueError, 'real dlss'):
            self.invoke()
        self.dest.unlink()
        self.dest.mkdir()
        (self.dest / setup.RUNTIME).symlink_to(self.root / 'missing')
        with self.assertRaisesRegex(ValueError, 'Unexpected file'):
            self.invoke()
        (self.dest / setup.RUNTIME).unlink()
        (self.dest / 'libnvidia-ngx-dlss.so.999').touch()
        with self.assertRaisesRegex(ValueError, 'Another SR'):
            self.invoke()
        self.exe.write_bytes(b'unsupported')
        with self.assertRaisesRegex(ValueError, 'Update World'):
            self.invoke()
        self.assertFalse(self.downloads)

    def test_late_collision_rolls_back_only_our_files(self):
        self.dest.mkdir()
        (self.dest / 'second').write_bytes(b'existing')
        for name in ('first', 'second'):
            (self.root / name).write_bytes(b'staged')
        with self.assertRaises(FileExistsError):
            setup.publish(self.root, self.dest, ['first', 'second'])
        self.assertFalse((self.dest / 'first').exists())
        self.assertEqual((self.dest / 'second').read_bytes(), b'existing')


if __name__ == '__main__':
    unittest.main()
