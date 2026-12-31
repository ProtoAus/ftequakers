#!/usr/bin/env python3
"""World of Surf with DLSS 5 Neural Rendering on Linux. NVIDIA ships that effect for Windows only, so this sets up the Windows
game under Proton, in a folder of its own, and adds it to the app menu. Run it again to update or repair. With --files it only adds
the DLSS files to a Windows copy of the game that you start from Steam yourself. Experimental."""

import argparse
import fcntl
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile


FEED = 'https://proto.bar/ftesurf/update.json'
GAME = 'https://dl.proto.bar/ftesurf/ftesurf-{0}.7z'
RAW = 'https://raw.githubusercontent.com'
NVIDIA = RAW + '/NVIDIA/DLSS/v310.9.16'
ENGINE = RAW + '/ProtoAus/ftequakers/c5cf0a8bc69325f64dce6b2ecd15a5dfb01c223e'
NR = ('https://d1oqksizpb0e3d.cloudfront.net/rtx-remix-ngx_sdk_dlnr@2.7z',
      '4bb8651b3ac2180f23df1f39422c489810a13d445a94dc836c876c18c93ecefe')
VK_TAG = 'vulkan-sdk-1.3.275.0'
VK = (f'https://github.com/KhronosGroup/Vulkan-Headers/archive/refs/tags/{VK_TAG}.tar.gz',
      'fcd2136a9feb0402820b334d8242773462cc47ed397aa20c8f4d04f7ea18d810')
NR_FILES = {    # taken out of the NR archive
    'nvngx_dlssnr.dll': ('lib/Windows_x86_64/rel/nvngx_dlssnr.dll', '2bc19bc09a7b89dd44f73e2ac0108fcc586e2154bdd0830f242f4f040e28789f'),
    'LICENSE-NR.txt': ('LICENSE.txt', '3027f23ca5a46dd9cb8183fbd522983a86f64d7daac5982912bf9f214671f294'),
}
NR_HEADERS = ('include/nvsdk_ngx_defs_dlssnr.h', 'include/nvsdk_ngx_helpers_dlssnr_vk.h')
SR_FILES = {
    'nvngx_dlss.dll': ('lib/Windows_x86_64/rel/nvngx_dlss.dll', 'd00b5b0ab29c3ca101b70c3a5ecb3a01b7ef33766a3383a28a18623083e6123e'),
    'LICENSE-DLSS.txt': ('LICENSE.txt', 'd4216e39ebef5f9b50a6712ebb37beeb5379862a67733a9999c651f21592aaf0'),
}
SOURCE = {
    'engine/vk/vk_dlss_api.h': 'b190e870080bb34c0bd494daf35d94fba397b4823afb5e3f499f9c3ee45a0960',
    'tools/dlss/ngx_sr.c': 'c889ee658295135b0ce23b30b90f5b90439fa6f4a842c77941b8fea63a0fbf8f',
    'tools/dlss/msvc-shim.c': '1cf1cf7c3e7fe3eccc9e0bf5a645bae1bd34cb54af8c5d43bc895b052ec900f2',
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
    'lib/Windows_x86_64/x64/nvsdk_ngx_s.lib': '7b9a5239c1145af5f645ab472aa066f9ea79db36ac819562312aae69d65f3765',
}
MINGW = Path('/usr/x86_64-w64-mingw32')
NEEDS = {       # Arch package: how to tell it is there
    'curl': 'curl', '7zip': '7z', 'umu-launcher': 'umu-run', 'clang': 'clang', 'lld': 'ld.lld',
    'mingw-w64-crt': MINGW / 'lib/dllcrt2.o', 'mingw-w64-headers': MINGW / 'include/windows.h',
}
COMPANION = 'fte-ngx-sr.dll'
RECEIPT = COMPANION + '.receipt'
STEAM_NOTE = '# Written by setup-proton-nr.py: your Linux Steam libraries. Delete this line to keep your own list.\n'


def digest(path):
    with path.open('rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()


def good(path, sha):
    return path.is_file() and not path.is_symlink() and digest(path) == sha


def fetch(url, target, sha=None, big=False):
    """HTTPS only. A big file shows its progress and goes on where an earlier try stopped."""
    target.parent.mkdir(parents=True, exist_ok=True)
    how = ['-#', '-C', '-', '--max-time', '7200'] if big else ['-sS', '--max-time', '300']
    subprocess.run(['curl', '-q', '-fL', '--proto', '=https', '--proto-redir', '=https', '--retry', '3',
                    '--connect-timeout', '15', *how, '--output', str(target), url], check=True)
    if sha and not good(target, sha):
        target.unlink()
        raise ValueError(f'{target.name} is not the expected file (SHA-256). It was removed; try again.')


def unpack(archive, folder, *members):
    subprocess.run(['7z', 'x', '-y', '-bso0', '-bsp0', f'-o{folder}', str(archive), *members], check=True)


# The game ---------------------------------------------------------------------------------------------------------------------

def latest():
    out = subprocess.run(['curl', '-q', '-fsSL', '--proto', '=https', '--max-time', '10', FEED], check=True, stdout=subprocess.PIPE)
    version = json.loads(json.loads(out.stdout)['payload'])['version']
    if not re.fullmatch(r'\d+(\.\d+){1,3}', version):
        raise ValueError('Unexpected version in the update feed')
    return version


def installed(root):
    try:
        found = re.match(r'World of Surf (\S+)', (root / 'game/VERSION.txt').read_text('utf-8'))
        return found and found[1]
    except OSError:
        return None


def install_game(root, version, work):
    """Unpack a release over the folder. The player's own files are not in it, apart from the two kept here."""
    archive = work / 'game.7z'
    fetch(GAME.format(version) + '.sha256', work / 'game.sha256')
    fetch(GAME.format(version), archive, (work / 'game.sha256').read_text('ascii').split()[0].lower(), big=True)
    new, game = work / 'new', root / 'game'
    unpack(archive, new)
    if not (new / 'ftesurf64.exe').is_file():
        raise ValueError('That archive is not the Windows game')
    if game.exists():
        for own in ('ftesurf/fs_addons.txt', 'ftesurf/maps/zones/local'):
            path = new / own
            if (game / own).exists() and path.exists():
                shutil.rmtree(path) if path.is_dir() else path.unlink()
    # VERSION.txt last: an interrupted update is then done again
    stamp = (new / 'VERSION.txt').rename(work / 'VERSION.txt')
    shutil.copytree(new, game, dirs_exist_ok=True)
    shutil.copy2(stamp, game / 'VERSION.txt')


# The two DLSS files from NVIDIA and the small library between them and the game --------------------------------------------------

def missing_dlss(dlss):
    lack = [name for name, (_, sha) in {**NR_FILES, **SR_FILES}.items() if not good(dlss / name, sha)]
    try:
        built, recipe = (dlss / RECEIPT).read_text('ascii').split()
    except (OSError, ValueError):
        built = recipe = ''
    if recipe != RECIPE or not good(dlss / COMPANION, built):
        lack.append(COMPANION)
    return lack


def build(work, nr, output):
    """The Windows companion, made here: it links NVIDIA's static library, so it can't be offered as a download."""
    for base, files in ((ENGINE, SOURCE), (NVIDIA, SDK)):
        for name, sha in files.items():
            fetch(f'{base}/{name}', work / name, sha)
    fetch(VK[0], work / 'vk.tar.gz', VK[1])
    with tarfile.open(work / 'vk.tar.gz') as tar:
        tar.extractall(work / 'vk', filter='data')
    tools, lib = work / 'tools/dlss', MINGW / 'lib'
    target = ['clang', '--target=x86_64-w64-mingw32', '-O2', '-nostdlibinc']
    include = [f'-isystem{path}' for path in (work / 'include', nr / 'include', work / f'vk/Vulkan-Headers-{VK_TAG}/include',
                                              MINGW / 'include')]
    subprocess.run([*target, '-std=c11', '-Wno-unknown-pragmas', '-DFTE_DLSS_NR', *include, '-c', str(tools / 'ngx_sr.c'),
                    '-o', str(work / 'ngx_sr.o')], check=True)
    subprocess.run([*target, '-fno-stack-protector', '-fno-emulated-tls', include[-1], '-c', str(tools / 'msvc-shim.c'),
                    '-o', str(work / 'shim.o')], check=True)
    for name in ('OLDNAMES', 'libcpmt', 'LIBCMT'):      # what NVIDIA's library asks for by name; the shim has the contents
        (work / f'lib{name}.a').write_bytes(b'!<arch>\n')
    subprocess.run([*target, '-fuse-ld=lld', '-shared', '-nostdlib', f'-L{work}', f'-L{lib}', '-o', str(output), str(lib / 'dllcrt2.o'),
                    str(work / 'ngx_sr.o'), str(work / 'shim.o'), str(work / 'lib/Windows_x86_64/x64/nvsdk_ngx_s.lib'),
                    '-Wl,--start-group', '-lmingw32', '-lmoldname', '-lmingwex', '-lucrt', '-lvcruntime140', '-lkernel32', '-Wl,--end-group',
                    '-ladvapi32', '-lwintrust', '-lcrypt32', '-lversion', '-lshell32', '-lole32', '-lshlwapi', '-luser32'], check=True)
    if b'FTE_NGX_GetAPI' not in output.read_bytes():
        raise ValueError('The companion was not built as expected')


def install_dlss(root, lack, work, archive, game=None):
    out, nr, downloads = work / 'out', work / 'nr', root / 'downloads'
    out.mkdir(parents=True)
    if COMPANION in lack or any(name in lack for name in NR_FILES):
        if not archive:
            archive = downloads / 'nr.7z'
            if not good(archive, NR[1]):
                print('Neural Rendering from NVIDIA (351 MiB):')
                fetch(NR[0], archive, NR[1], big=True)
        elif not good(archive, NR[1]):
            raise ValueError(f'{archive} is not the expected NVIDIA archive')
        unpack(archive, nr, *NR_HEADERS, *(path for path, _ in NR_FILES.values()))
        for name, (path, sha) in NR_FILES.items():
            if not good(nr / path, sha):
                raise ValueError(f'{name} in the NVIDIA archive is not the expected file')
            shutil.move(nr / path, out / name)
    for name, (path, sha) in SR_FILES.items():
        if name in lack:
            print(f'{name} from NVIDIA:')
            fetch(f'{NVIDIA}/{path}', out / name, sha, big=name.endswith('.dll'))
    if COMPANION in lack:
        print('Building the companion library...', flush=True)
        build(work, nr, out / COMPANION)
        (out / RECEIPT).write_text(f'{digest(out / COMPANION)} {RECIPE}\n', 'ascii')
    dlss = (game or root / 'game') / 'dlss'
    dlss.mkdir(exist_ok=True)
    for path in out.iterdir():
        os.replace(path, dlss / path.name)
    shutil.rmtree(downloads, ignore_errors=True)


# Around the game ----------------------------------------------------------------------------------------------------------------

def steam_libraries():
    """The Linux Steam libraries: Counter-Strike: Source, Half-Life 2 and Momentum textures and models come from there."""
    home, found = Path.home(), []
    for steam in ('.local/share/Steam', '.steam/root', '.var/app/com.valvesoftware.Steam/.local/share/Steam'):
        try:
            text = (home / steam / 'steamapps/libraryfolders.vdf').read_text('utf-8')
        except OSError:
            continue
        for path in re.findall(r'"path"\s+"([^"]+)"', text):
            path = Path(path).resolve()
            if path not in found and (path / 'steamapps/common').is_dir():
                found.append(path)
    return found


def write_steam_libraries(game, libraries):
    path = game / 'steam_libraries.txt'
    if path.exists() and not path.read_text('utf-8').startswith(STEAM_NOTE):
        return
    path.write_text(STEAM_NOTE + ''.join('Z:' + str(lib).replace('/', '\\') + '\n' for lib in libraries), 'utf-8')


def proton():
    """CachyOS's Proton, else the newest other one that has NVIDIA's libraries set up. None: umu gets GE-Proton itself."""
    places = [Path('/usr/share/steam/compatibilitytools.d'), Path.home() / '.local/share/Steam/compatibilitytools.d']
    every = [path.parent for place in places for path in sorted(place.glob('*/proton'), reverse=True)]
    for word in ('cachyos', 'ge-proton', 'proton-ge'):
        for path in every:
            if word in path.name.lower().replace(' ', '-'):
                return path
    return None


def menu_entry(root):
    data = os.environ.get('XDG_DATA_HOME', '')
    folder = (Path(data) if data.startswith('/') else Path.home() / '.local/share') / 'applications'
    folder.mkdir(parents=True, exist_ok=True)
    (folder / 'worldofsurf-nr.desktop').write_text(f'''[Desktop Entry]
Type=Application
Name=World of Surf (Neural Rendering)
Comment=The Windows game under Proton with DLSS 5
Exec=python3 -I "{root / 'setup-proton-nr.py'}" --play "{root}"
Icon={root / 'game/ftesurf/gfx/icons/worldofsurf-256.png'}
Terminal=false
Categories=Game;
''', 'utf-8')


def say(text):
    print(text, flush=True)
    if not sys.stdout.isatty() and shutil.which('notify-send'):
        subprocess.run(['notify-send', '-a', 'World of Surf', 'World of Surf (Neural Rendering)', text], check=False,
                       stderr=subprocess.DEVNULL)


def play(root):
    try:
        version = latest()
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError):
        version = None      # offline: play what is there
    if version and version != installed(root):
        say(f'Updating to {version}...')
        with tempfile.TemporaryDirectory(prefix='.work-', dir=root) as work:
            install_game(root, version, Path(work))
    game, tool = root / 'game', proton()
    args = ['-manifest', 'default.fmf', '-condebug']
    if not (game / 'ftesurf/ftesurf.cfg').exists():     # the first start; after it the game's own settings count
        args += ['+set', 'vid_renderer', 'vk', '+set', 'vid_multisample', '0', '+set', 'vk_dlss_nr', '3']
    env = dict(os.environ, GAMEID='umu-default', WINEPREFIX=str(root / 'prefix'), PROTONPATH=str(tool or 'GE-Proton'))
    outside = [str(lib) for lib in steam_libraries() if not lib.is_relative_to(Path.home())]
    if outside:         # the container Proton runs in shows only the home folder by itself
        env['PRESSURE_VESSEL_FILESYSTEMS_RO'] = ':'.join(filter(None, [env.get('PRESSURE_VESSEL_FILESYSTEMS_RO'), *outside]))
    (root / 'prefix').mkdir(exist_ok=True)
    if not (root / 'prefix/pfx').exists():
        say('The first start sets up Proton and can take a few minutes.')
    log = game / 'ftesurf/logs/qconsole.log'
    log.unlink(missing_ok=True)
    with (root / 'proton.log').open('wb') as out:
        code = subprocess.run(['umu-run', str(game / 'ftesurf64.exe'), *args], cwd=game, env=env, stdout=out, stderr=out).returncode
    lines = log.read_text('utf-8', 'replace').splitlines() if log.exists() else []
    nr = [line for line in lines if '[DLSS NR]' in line]
    if not lines:
        say(f'The game did not start (code {code}). See {root / "proton.log"}')
    elif nr:
        print('Neural Rendering, last message:', nr[-1])
    return code


def packages(skip=()):
    lack = [name for name, sign in NEEDS.items() if name not in skip and not (sign.exists() if isinstance(sign, Path) else shutil.which(sign))]
    if not lack:
        return
    command = ['sudo', 'pacman', '-S', '--needed', *lack]
    print('Missing packages:', ' '.join(lack))
    if not shutil.which('pacman'):
        raise ValueError('Install these (Arch names) with your package manager, then run this again.')
    if input(f'Install them now with "{" ".join(command)}"? [y/N] ').strip().lower() not in ('y', 'yes'):
        raise ValueError('Install them, then run this again.')
    subprocess.run(command, check=True)


def gpu():
    try:
        return subprocess.run(['nvidia-smi', '--query-gpu=name,driver_version', '--format=csv,noheader'], check=True, text=True,
                              stdout=subprocess.PIPE).stdout.splitlines()[0]
    except (OSError, IndexError, subprocess.CalledProcessError):
        raise ValueError('No NVIDIA card with its driver found (nvidia-smi).') from None


def downloads(lack, archive):
    if COMPANION in lack or any(name in lack for name in NR_FILES):
        print('  NVIDIA DLSS 5 Neural Rendering (351 MiB' + (', from your file)' if archive else ')'))
    if 'nvngx_dlss.dll' in lack:
        print('  NVIDIA DLSS Super Resolution (56 MiB)')
    if COMPANION in lack:
        print('  a few MiB of source, compiled here into the library that connects them')
    print('NVIDIA\'s licences: https://github.com/NVIDIA/DLSS/blob/v310.9.16/LICENSE.txt and LICENSE-NR.txt in the dlss folder.')
    if input('Go ahead? [y/N] ').strip().lower() in ('y', 'yes'):
        return True
    print('Cancelled.')
    return False


def files_only(game, args):
    """The dlss folder for a Windows copy the player starts from Steam. Nothing else in that copy changes, but the library list."""
    if not (game / 'ftesurf64.exe').is_file():
        raise ValueError(f'There is no ftesurf64.exe in {game}. Give the folder of the Windows game (the Linux one can\'t run Neural Rendering).')
    lack = missing_dlss(game / 'dlss')
    if args.check:
        print(f'{game}: DLSS files {"missing or different: " + ", ".join(lack) if lack else "complete"}')
        raise SystemExit(bool(lack))
    print(f'Card: {gpu()}')
    if lack:
        packages(('umu-launcher',))
        print(f'\nThis puts what is missing into {game / "dlss"}\nand downloads from its makers:')
        if not downloads(lack, args.nr_archive):
            return
        with tempfile.TemporaryDirectory(prefix='.dlss-', dir=game) as work:
            install_dlss(Path(work), lack, Path(work) / 'dlss', args.nr_archive, game)
    write_steam_libraries(game, steam_libraries())
    print('\nReady. In Steam: right-click the game, Properties, Compatibility, pick Proton-CachyOS (or GE-Proton), then start it.')
    print('In the game: Settings > Graphics > DLSS 5 NR > Full. If that row says "Vulkan only", pick Vulkan at the top of the page and restart video.')


def main():
    sys.stdout.reconfigure(line_buffering=True)     # in step with curl's and the compiler's own output
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('folder', nargs='?', default='~/Games/WorldofSurf-NR', help='Where it goes (default: %(default)s)')
    parser.add_argument('--check', action='store_true', help='Only say what is missing or old')
    parser.add_argument('--play', action='store_true', help='Update if needed and start the game (what the menu entry does)')
    parser.add_argument('--files', type=Path, metavar='GAME', help='Only add the DLSS files to this Windows game folder (the one with '
                        'ftesurf64.exe), for a copy you added to Steam yourself')
    parser.add_argument('--nr-archive', type=Path, help='Use this copy of NVIDIA\'s rtx-remix-ngx_sdk_dlnr@2.7z')
    args = parser.parse_args()
    if sys.platform != 'linux' or platform.machine() != 'x86_64' or os.geteuid() == 0:
        raise ValueError('Run this on 64-bit Linux as yourself, without sudo.')
    if args.files:
        return files_only(args.files.expanduser().absolute(), args)
    root = Path(args.folder).expanduser().absolute()
    if re.search(r'["`$\\%\n]', str(root)):
        raise ValueError('Choose a folder without " ` $ \\ or % in its name.')
    if (root / 'ftesurf64').exists() or (root / 'ftesurf64.exe').exists():
        raise ValueError('That is an existing game folder. Choose a new one; this setup keeps to itself.')
    if args.check:
        version, lack = latest(), missing_dlss(root / 'game/dlss')
        print(f'{root}: game {installed(root) or "not installed"} (newest {version}), DLSS files {"missing: " + ", ".join(lack) if lack else "complete"}')
        raise SystemExit(bool(lack) or installed(root) != version)
    if args.play and not installed(root):
        raise ValueError(f'Nothing is installed in {root}. Run this without --play first.')
    print(f'Card: {gpu()}')
    if not args.play:
        packages()
    root.mkdir(parents=True, exist_ok=True)
    with (root / '.lock').open('w') as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            raise ValueError('World of Surf (Neural Rendering) is already running or being set up.') from None
        if args.play:
            raise SystemExit(play(root))
        version, lack = latest(), missing_dlss(root / 'game/dlss')
        old = installed(root) != version
        if old or lack:
            print(f'\nThis puts the Windows version of World of Surf {version} into {root}\nand downloads from their makers:')
            print('  World of Surf (42 MiB)' if old else '  no game update needed')
            if not downloads(lack, args.nr_archive):
                return
            with tempfile.TemporaryDirectory(prefix='.work-', dir=root) as work:
                if old:
                    print(f'World of Surf {version}:')
                    install_game(root, version, Path(work))
                if lack:
                    install_dlss(root, lack, Path(work) / 'dlss', args.nr_archive)
        libraries = steam_libraries()
        write_steam_libraries(root / 'game', libraries)
        if Path(__file__).resolve() != (root / 'setup-proton-nr.py').resolve():
            shutil.copyfile(__file__, root / 'setup-proton-nr.py')
        menu_entry(root)
    print(f'\nReady: World of Surf {version}. Start "World of Surf (Neural Rendering)" from your app menu, or with:')
    print(f'  python3 -I "{root / "setup-proton-nr.py"}" --play')
    print('It is a separate copy with its own settings and sign-in. Neural Rendering starts on Full; change it in Settings > Graphics.')
    if not libraries:
        print('No Steam library found: maps that use Counter-Strike: Source or Half-Life 2 textures will miss them.')


RECIPE = hashlib.sha256(json.dumps([SOURCE, SDK, NR, VK]).encode()).hexdigest()

if __name__ == '__main__':
    try:
        main()
    except (EOFError, KeyboardInterrupt, KeyError, OSError, ValueError, subprocess.CalledProcessError, tarfile.TarError) as exc:
        say(f'Stopped: {exc or "cancelled"}')
        sys.exit(1)
