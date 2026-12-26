#!/usr/bin/env python3
"""Personal Linux x86-64 DLSS SR / DLAA setup. No game launch or settings changes."""

import argparse
import ctypes
import hashlib
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tarfile
import tempfile


RAW = 'https://raw.githubusercontent.com'
NVIDIA = RAW + '/NVIDIA/DLSS/v310.9.16'
ENGINE = RAW + '/ProtoAus/ftequakers/4ce73684b96e6aed0ab11c69a7023e31d43aa65d'
VK_TAG = 'vulkan-sdk-1.3.275.0'
VK_URL = f'https://github.com/KhronosGroup/Vulkan-Headers/archive/refs/tags/{VK_TAG}.tar.gz'
VK_SHA = 'fcd2136a9feb0402820b334d8242773462cc47ed397aa20c8f4d04f7ea18d810'
BRIDGE = 'fte-ngx-sr.so'
RUNTIME = 'libnvidia-ngx-dlss.so.310.9.16'
NOTICE = 'LICENSE-DLSS.txt'
RECEIPT = 'fte-ngx-sr.so.sha256'
FILES = {
    RUNTIME: ('lib/Linux_x86_64/rel/' + RUNTIME, '30982c937afed85c96b8d313323de9a650a2eec6de1bb0f714b21750f4ce98f6'),
    NOTICE: ('LICENSE.txt', 'd4216e39ebef5f9b50a6712ebb37beeb5379862a67733a9999c651f21592aaf0'),
}
SOURCE = {
    'engine/vk/vk_dlss_api.h': 'ef980c8210ba9ed172602d5de450168aa6d87b890dc7b73f764242db229d3472',
    'tools/dlss/ngx_sr.c': '488999ef9d4afbcc1da83d8600add9fd02629190c6efa140292465c50c5a8d91',
    'tools/dlss/build-sr-linux.sh': 'cdbec1f4be51773af87baac623cda97a0731f4f9381b39629ba8ad39b9761440',
}
SDK = {
    'include/nvsdk_ngx.h': 'dc38e7467cf415379c9d12ae1b6e4a494c453ed92720fb53e92aecb523e7b848',
    'include/nvsdk_ngx_defs.h': 'ea23f33497cd274860d1c25a97644fce807dcb0037c594547203343103fad03e',
    'include/nvsdk_ngx_defs_vk.h': '0a24d0861ace7d6b9362a67b7f08bea1b33ea123c5ce730b19133de8a891d031',
    'include/nvsdk_ngx_helpers.h': '5bcbadfe7478b802cf6d3aca4dc5ddd7d0889b99726e69c63f9e9bd555f44471',
    'include/nvsdk_ngx_helpers_cuda.h': 'f2851a76107bdf4fbcb7b261f3c35573c312d8ecb4bc18fb02d9e2cec7705042',
    'include/nvsdk_ngx_helpers_d3d.h': 'ec75224f36ed6580baaf250fa83620405ad81a1d98c2c436654a0c9cf6a6b8ba',
    'include/nvsdk_ngx_helpers_vk.h': 'c192bff72138f12f770db48e12c1d8f712dfc81ea0e8e055ebb27d8dd1b31623',
    'include/nvsdk_ngx_params.h': '943bc8cc5cdae03b6303016fbad3183636f2335ae27a2d18776798c3b4efabbc',
    'include/nvsdk_ngx_vk.h': '2d364ce7132881eb669e9498fd570d74cba563b1fbebc82c235f8e1ad2dd8b6d',
    'lib/Linux_x86_64/libnvsdk_ngx.a': 'd3c50bb0d9624fc35e502a8e929b8fc1e2b505017ebdb84c0d5b627e11a235df',
}


def digest(path):
    sha = hashlib.sha256()
    with path.open('rb') as f:
        for block in iter(lambda: f.read(1024 * 1024), b''):
            sha.update(block)
    return sha.hexdigest()


def verify(path, expected):
    if path.is_symlink() or not path.is_file() or digest(path) != expected:
        raise ValueError(f'Unexpected file or SHA-256 mismatch: {path.name}. Nothing overwritten.')


def fetch(url, target, expected):
    target.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(['curl', '-q', '-fsSL', '--proto', '=https', '--proto-redir', '=https',
                    '--retry', '2', '--connect-timeout', '15', '--max-time', '300',
                    '--output', str(target), url], check=True)
    verify(target, expected)


def build(work, output):
    print('Downloading pinned companion source, NVIDIA SDK inputs and Vulkan headers...', flush=True)
    for base, files in ((ENGINE, SOURCE), (NVIDIA, SDK)):
        for name, sha in files.items():
            fetch(f'{base}/{name}', work / name, sha)
    archive = work / 'vk.tar.gz'
    fetch(VK_URL, archive, VK_SHA)
    prefix = f'Vulkan-Headers-{VK_TAG}/include/'
    with tarfile.open(archive, 'r:gz') as tar:
        for member in tar:
            if not member.isfile() or not member.name.startswith(prefix) or not member.name.endswith('.h'):
                continue
            relative = Path(member.name[len(prefix):])
            if relative.is_absolute() or '..' in relative.parts:
                raise ValueError('Unexpected Vulkan header path')
            target = work / 'vk' / relative
            target.parent.mkdir(parents=True, exist_ok=True)
            with tar.extractfile(member) as src, target.open('xb') as dest:
                shutil.copyfileobj(src, dest)
    print('Building and checking the Linux companion...', flush=True)
    subprocess.run(['bash', 'tools/dlss/build-sr-linux.sh', '.', 'vk', str(output)], cwd=work,
                   env={'PATH': os.environ['PATH'], 'TMPDIR': str(work)}, check=True)
    # Probe only the freshly built object, never a library found in the game directory.
    library = ctypes.CDLL(str(output))
    api = library.FTE_NGX_GetAPI
    api.argtypes = [ctypes.c_uint]
    api.restype = ctypes.c_void_p
    if not api(2) or api(0):
        raise ValueError('Unexpected companion API')


def game_folder(folder):
    game = Path(folder).expanduser().resolve(strict=True)
    exe = game / 'ftesurf64'
    if exe.is_symlink() or not exe.is_file() or not (game / 'default.fmf').is_file():
        raise ValueError('Select the native Linux folder containing ftesurf64 and default.fmf, not the Windows game.')
    binary = exe.read_bytes()
    if not binary.startswith(b'\x7fELF\x02') or b'fte-ngx-sr.so' not in binary:
        raise ValueError('This client does not support the Linux companion. Update World of Surf first.')
    dest = game / 'dlss'
    if dest.is_symlink() or (dest.exists() and not dest.is_dir()):
        raise ValueError('Expected a real dlss directory, not a link or file.')
    return dest, b'vk_dlss_status' in binary


def require_closed(game):
    exe = game / 'ftesurf64'
    for proc in Path('/proc').glob('[0-9]*/exe'):
        try:
            if exe.samefile(proc):
                raise ValueError('Close World of Surf before installing.')
        except (FileNotFoundError, PermissionError, ProcessLookupError):
            continue


def plan(dest):
    pending = []
    for path in dest.glob('libnvidia-ngx-dlss.so*'):
        if path.name != RUNTIME:
            raise ValueError(f'Another SR runtime is present: {path.name}. Move it aside first.')
    for name, (_, sha) in FILES.items():
        path = dest / name
        if os.path.lexists(path):
            verify(path, sha)
        else:
            pending.append(name)
    bridge, receipt = dest / BRIDGE, dest / RECEIPT
    if os.path.lexists(bridge) or os.path.lexists(receipt):
        if receipt.is_symlink() or not receipt.is_file() or receipt.stat().st_size > 128:
            raise ValueError('Existing companion without a setup receipt. Preserve it and use manual setup.')
        verify(bridge, receipt.read_text('ascii').strip())
    else:
        pending.extend([RECEIPT, BRIDGE])
    return pending


def publish(staged, dest, pending):
    # Same filesystem, no replacement. Publish the loadable companion last.
    created = not dest.exists()
    if created:
        dest.mkdir(mode=0o700)
    directory = os.open(dest, os.O_DIRECTORY | os.O_NOFOLLOW)
    installed = []
    try:
        for name in pending:
            os.link(staged / name, name, dst_dir_fd=directory)
            installed.append(name)
    except BaseException:
        for name in reversed(installed):
            try:
                current = os.stat(name, dir_fd=directory, follow_symlinks=False)
                if os.path.samestat(current, (staged / name).stat()):
                    os.unlink(name, dir_fd=directory)
            except FileNotFoundError:
                pass
        if created and not os.listdir(directory) and os.path.samestat(dest.lstat(), os.fstat(directory)):
            dest.rmdir()
        raise
    finally:
        os.close(directory)


def choose_folder():
    if (Path.cwd() / 'ftesurf64').is_file():
        return Path.cwd()
    if os.getenv('DISPLAY') or os.getenv('WAYLAND_DISPLAY'):
        for cmd in (['kdialog', '--getexistingdirectory', str(Path.home()), '--title', 'Choose World of Surf'],
                    ['zenity', '--file-selection', '--directory', '--title=Choose World of Surf']):
            if shutil.which(cmd[0]):
                choice = subprocess.run(cmd, text=True, stdout=subprocess.PIPE)
                return choice.stdout.rstrip('\n') if choice.returncode == 0 else ''
    return input('World of Surf folder containing ftesurf64: ').strip()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('game', nargs='?', help='Folder containing ftesurf64 (default: current game or folder picker)')
    parser.add_argument('--check', action='store_true', help='Check local files only, without installing or downloading')
    parser.add_argument('--runtime', type=Path, help='Reuse the official Linux runtime downloaded from Graphics')
    args = parser.parse_args()
    if sys.platform != 'linux' or platform.machine() != 'x86_64' or os.geteuid() == 0:
        raise ValueError('Run on Linux x86-64 as a normal user, without sudo.')
    folder = args.game or choose_folder()
    if not folder:
        return
    dest, has_status = game_folder(folder)
    pending = plan(dest)
    print(f'Native DLSS for {dest.parent} (not Neural Rendering)')
    if pending:
        print('Missing:', ', '.join(pending))
        if args.check:
            raise SystemExit(1)
        require_closed(dest.parent)
        if args.runtime and RUNTIME in pending:
            verify(args.runtime, FILES[RUNTIME][1])
        tools = ['curl', 'bash', 'cc'] if BRIDGE in pending else ['curl']
        if any(not shutil.which(tool) for tool in tools):
            raise ValueError('Needs curl, Bash and a C compiler. On CachyOS install curl and gcc via your package manager.')
        if RUNTIME in pending and not args.runtime:
            print('NVIDIA Linux runtime: 57 MiB.')
        if BRIDGE in pending:
            print('Build inputs: about 3 MiB from NVIDIA, Khronos and the engine repository on GitHub.')
        print('Close the game. Review https://github.com/NVIDIA/DLSS/blob/v310.9.16/LICENSE.txt')
        if input('Download missing files and install locally? [y/N] ').strip().lower() not in ('y', 'yes'):
            print('Cancelled.')
            return
        with tempfile.TemporaryDirectory(prefix='.dlss-', dir=dest.parent) as temp:
            work = Path(temp)
            staged = work / 'out'
            staged.mkdir()
            if BRIDGE in pending:
                build(work, staged / BRIDGE)
                (staged / RECEIPT).write_text(digest(staged / BRIDGE) + '\n', encoding='ascii')
            for name in pending:
                if name in FILES:
                    path, sha = FILES[name]
                    if name == RUNTIME and args.runtime:
                        shutil.copyfile(args.runtime, staged / name)
                        verify(staged / name, sha)
                    else:
                        print(f'Downloading {name}...', flush=True)
                        fetch(f'{NVIDIA}/{path}', staged / name, sha)
            require_closed(dest.parent)
            if dest.is_symlink() or plan(dest) != pending:
                raise ValueError('The dlss folder changed during setup. Please retry.')
            publish(staged, dest, pending)
    print('Local files verified. Start the game on Vulkan. In Settings, Graphics, set NVIDIA DLSS to On and pick a Render scale (0.2.11 and older: Anti-aliasing Off, then a DLSS mode).')
    if has_status:
        print('Check in a map: vk_dlss_status should say Active, not just Ready.')
    else:
        print('Check the console in a map for a [DLSS SR] line with the render sizes.')


if __name__ == '__main__':
    try:
        main()
    except (EOFError, KeyboardInterrupt, OSError, ValueError, subprocess.CalledProcessError, tarfile.TarError) as exc:
        sys.exit(f'Setup stopped: {exc or "cancelled"}')
