#!/usr/bin/env python3
"""Exercise real replacement-entity emission, requeue and decoding in memory.

python3 -B tools/test_replacement_origin.py --work-dir DIR
Add --rev 7ef222a6c for the pre-fix control (must fail). Uses this checkout's
headers for both arms. No network, QC, prediction or render loop.
"""
import argparse
from pathlib import Path
import re
import subprocess
import tempfile

from test_sourcepractice_predictreset import function

ROOT = Path(__file__).resolve().parents[1]


def extract(read):
    common = read('common/common.c')
    server = read('server/sv_ents.c')
    client = read('client/cl_ents.c')

    def body(source, name):
        signatures = re.findall(r'^[\w *]+\b' + name + r' *\([^\n]*\)\s*(?://[^\n]*)?\n\{', source, re.M)
        if len(signatures) != 1:
            raise ValueError('missing or ambiguous function: ' + name)
        return function(source, signatures[0])

    parts = [common[common.index('void SZ_Clear ('):common.index('void SZ_Print (')]]
    for name in ('WriteChar WriteByte WriteShort WriteLong WriteULEB128 WriteFloat FromCoord ToCoord WriteCoord '
                 'WriteAngle16 WriteAngle8 WriteAngle BeginReading GetReadCount ReadChar ReadByte ReadShort '
                 'ReadLong ReadULEB128 ReadFloat ReadData ReadCoord ReadAngle16 ReadAngle ReadSize16 WriteSize16').split():
        parts.append(body(common, 'MSG_' + name))
    for name in ('SV_EmitDeltaEntIndex', 'SV_ReplacementEntityReserve', 'SV_RequeueFrame'):
        parts.append(body(server, name))
    parts.append(server[server.index('#define UF_SV_REMOVE'):server.index('/*dump out the delta from baseline')])
    if '#define SERIAL_NONE' in server:  # P2775
        parts.append(server[server.index('#define SERIAL_NONE'):server.index('qboolean SVFTE_EmitPacketEntities')])
    parts.append(body(server, 'SVFTE_EmitPacketEntities'))
    # P2455's origin-mask diagnostic (cl_ents.c) is read inside CLFTE_ReadDelta.
    parts += re.findall(r'^static struct \{[^\n]*\} cl_pred_delta\[[^\n]*;$', client, re.M)
    parts.append(body(client, 'CLFTE_ReadDelta'))
    return '\n'.join(parts) + '\n'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--work-dir', type=Path, required=True)
    parser.add_argument('--rev')
    parser.add_argument('--cc', default='gcc')
    args = parser.parse_args()

    def read(path):
        if args.rev:
            return subprocess.check_output(['git', 'show', f'{args.rev}:engine/{path}'], cwd=ROOT, text=True)
        return (ROOT / 'engine' / path).read_text()

    args.work_dir.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.work_dir, prefix='replacement-origin-') as temp:
        work = Path(temp).resolve()
        (work / 'replacement.inc').write_text(extract(read))
        exe = work / 'test_replacement_origin'
        includes = ['-I' + str(ROOT / 'engine' / d) for d in ('client', 'common', 'gl', 'server', 'qclib')]
        subprocess.run([args.cc, '-std=gnu11', '-Os', '-DCONFIG_FILE_NAME=config_fteqw.h', '-DGLQUAKE',
                        '-DMULTITHREAD', '-Wall', '-Werror=implicit-function-declaration', '-Wno-pointer-sign',
                        *(['-DOLDCODE'] if args.rev else []),  # the control lacks what a test names
                        '-Wno-unknown-pragmas', '-fno-strict-aliasing', '-I' + str(work), *includes,
                        str(Path(__file__).with_suffix('.c')),
                        '-lm', '-o', str(exe)], check=True, timeout=30)
        return subprocess.run([str(exe)], timeout=10).returncode


if __name__ == '__main__':
    raise SystemExit(main())
