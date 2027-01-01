#!/usr/bin/env python3
"""Refresh gl/r_vmtvulkan.h (requires a host C compiler and SPIR-V tools).

The generated header is checked in so regular client builds, including Win64
cross-builds, do not need glslangValidator or spirv-val at build/runtime.
"""
import argparse
from pathlib import Path
import re
import shlex
import struct
import subprocess
import tempfile
import os

ROOT = Path(__file__).resolve().parent
OUTPUT = ROOT.parent / 'gl' / 'r_vmtvulkan.h'
BUILTINS = ROOT.parent / 'gl' / 'r_bishaders.h'


def run(*args, cwd, **kwargs):
    subprocess.run(args, cwd=cwd, check=True, **kwargs)


def compile_blob(name, text, directory, packer, option=None):
    work = directory / name.replace('/', '_')
    work.mkdir()
    (work / 'sys').symlink_to(ROOT / 'vulkan' / 'sys', target_is_directory=True)
    (work / 'source.glsl').write_text(text)
    options = [option] if option else []
    result = subprocess.run([packer, './source.glsl', 'program.fvb', *options], cwd=work,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if result.returncode or 'error:' in result.stdout.lower() or 'not generated' in result.stdout.lower():
        raise RuntimeError(f'{name}: {result.stdout}')
    blob = (work / 'program.fvb').read_bytes()
    v, nv, f, nf = struct.unpack_from('<4I', blob, 28)
    if blob[:4] != b'\xffSPV' or v < 44 or not nv or not nf or v + nv != f or f + nf != len(blob):
        raise ValueError(f'{name}: invalid shader blob')
    for filename, data in (('vertex.spv', blob[v:f]), ('fragment.spv', blob[f:])):
        (work / filename).write_bytes(data)
        run('spirv-val', '--target-env', 'vulkan1.2' if option else 'vulkan1.0', filename, cwd=work)
    return blob


def compile_shader(name, text, directory, packer):
    blob = compile_blob(name, text, directory, packer, 'mrq' if name.endswith('_mrq') else None)
    lines = [f'{{QR_VULKAN, -1, "{name}",']
    for offset in range(0, len(blob), 32):
        lines.append('"' + ''.join(f'\\x{byte:02x}' for byte in blob[offset:offset+32]) + '"')
    return '\n'.join(lines) + '\n},\n'


def refresh_builtins(names, directory, packer):
    """P2931: replace Vulkan entries of gl/r_bishaders.h, in generatebuiltinsl.c's format; the other entries stay as they are."""
    text = BUILTINS.read_text()
    entries = {m[1]: m for m in re.finditer(r'^\{QR_VULKAN, -1, "([^"\n]+)",\n((?:"[^"\n]*"\n)*"[^"\n]*")\n?\},\n', text, re.M)}
    unknown = set(names) - entries.keys() if names != ['all'] else set()
    if unknown:
        raise ValueError('not a built-in Vulkan program: ' + ', '.join(sorted(unknown)))
    names = list(entries) if names == ['all'] else names
    fresh = {}
    for name in names:
        ray = name.startswith('rq_')
        source = (ROOT / 'vulkan' / f'{name[3:] if ray else name}.glsl').read_text()
        blob = compile_blob('builtin_' + name, source, directory, packer, 'rq' if ray else None)
        # The generator starts a new line after every full one, so an exact multiple ends with an empty string.
        fresh[name] = '\n'.join('"' + ''.join(f'\\x{byte:02X}' for byte in blob[o:o+32]) + '"' for o in range(0, len(blob)+1, 32))
    for m in sorted((entries[name] for name in names), key=lambda m: m.start(), reverse=True):
        text = text[:m.start(2)] + fresh[m[1]] + text[m.end(2):]
    BUILTINS.write_text(text)
    print(f'{len(names)} built-in Vulkan programs refreshed')


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--only', nargs='+', metavar='PROGRAM', help='Refresh only the named entries, leaving other blobs byte-for-byte unchanged')
    ap.add_argument('--builtin', nargs='+', metavar='PROGRAM', help="Refresh these Vulkan entries of gl/r_bishaders.h instead ('all': every one)")
    args = ap.parse_args()
    sources = ROOT / 'vulkan'
    programs = {f'vmt/{p.stem}': p.read_text() for p in sorted((sources / 'vmt').glob('*.glsl'))}
    for name in ('vmt/lightmapped', 'vmt/transition'):
        programs[f'{name}_propsun'] = programs[name].replace('!!samps ', '!!samps 1 ', 1).replace(
            '#include "sys/defs.h"', '#define SOURCE_PROP_SUN\n#define SOURCE_SUN_DEBUG\n#include "sys/defs.h"\n#include "sys/source_propsun.h"', 1)
    # P2845: props under the live sun, as GL's FAKESHADOWS_CASCADE in vmt/vertexlit.
    source = programs['vmt/vertexlit']
    if source.count('!!samps ') != 1 or source.count('#include "sys/defs.h"') != 1:
        raise ValueError('Expected one !!samps line and defs.h in vmt/vertexlit')
    programs['vmt/vertexlit_propsun'] = source.replace('!!samps ', '!!samps 1 ', 1).replace(
        '#include "sys/defs.h"', '#define SOURCE_PROP_SUN\n#define SOURCE_SUN_MODEL\n#define SOURCE_SUN_DEBUG\n#include "sys/defs.h"\n#include "sys/source_propsun.h"', 1)
    # P2847: GoldSrc, Quake and Quake 3 walls under the shadow maps.
    programs['defaultwall_propsun'] = (sources / 'defaultwall.glsl').read_text().replace('!!samps ', '!!samps 1 ', 1).replace(
        '#include "sys/defs.h"', '#define SOURCE_PROP_SUN\n#define SOURCE_SUN_LOCATION 7\n#define SOURCE_SUN_LOCATION_T 8\n'
        '#include "sys/defs.h"\n#include "sys/source_propsun.h"', 1)
    # P2487: the rigid variant draws unposed props only, and its bake buffer takes the binding the bone block would.
    vertexlit = programs['vmt/vertexlit']
    if vertexlit.count('!!permu SKELETAL\n') != 1:
        raise ValueError('Expected one SKELETAL permutation in vmt/vertexlit')
    programs['vmt/vertexlit_inst'] = vertexlit.replace('!!permu SKELETAL\n', '', 1).replace(
        '#include "sys/defs.h"', '#define SOURCE_RIGID_INSTANCING\n#include "sys/defs.h"', 1)
    # A specialization constant alone doesn't remove the shadow sampler's
    # static use. The unshadowed pipeline has no depth-comparison binding.
    rtlight = (sources / 'rtlight.glsl').read_text()
    if rtlight.splitlines()[0].split().count('shadowmap') != 1:
        raise ValueError('Expected one shadowmap sampler in rtlight')
    unshadowed = rtlight.replace(' shadowmap ', ' ', 1).replace(
        '#include "sys/defs.h"', '#define NO_SHADOWMAP\n#include "sys/defs.h"', 1)
    programs['rtlight_unshadowed'] = unshadowed
    for name, text in (('rtlight_source', unshadowed),
                       ('rtlight_group_source', (sources / 'rtlight_group.glsl').read_text())):
        programs[name] = text.replace('#include "sys/defs.h"',
                                      '#define SOURCE_RT_WORLD_BASIS\n#include "sys/defs.h"', 1)
    programs['rtlight_lamps'] = (sources / 'rtlight_lamps.glsl').read_text()  # P2762: vk/vk_rt_lamps.h
    # refractanim = refract's animated branch over a 2D-array normal map, as GL's vmt/refractanim.
    refract = programs['vmt/refract']
    if refract.count(' bump=1 ') != 1 or 'VMT_REFRACT_ANIMATED' not in refract:
        raise ValueError('Expected one bump=1 sampler and the animated branch in vmt/refract')
    programs['vmt/refractanim'] = refract.replace(' bump=1 ', ' bump:2DArray=1 ', 1).replace(
        '#include "sys/defs.h"', '#define VMT_REFRACT_ANIMATED\n#include "sys/defs.h"', 1)
    # P3073: unlitreflectanim = unlitreflect with a flipbook for its base, as GL's.
    reflect = programs['vmt/unlitreflect']
    for part in ('!!samps diffuse upper ', '!!argb base=false\n', '#include "sys/defs.h"'):
        if reflect.count(part) != 1:
            raise ValueError(f'Expected one {part!r} in vmt/unlitreflect')
    programs['vmt/unlitreflectanim'] = reflect.replace('!!samps diffuse upper ', '!!samps anim:2DArray=0 upper ').replace(
        '!!argb base=false\n', '!!argb base=1\n!!argf animrate=10.0\n').replace(
        '#include "sys/defs.h"', '#define VMT_UNLITREFLECT_ANIMATED\n#include "sys/defs.h"')
    template = (sources / 'vmt' / 'water.template').read_text()
    for name, animate in (('water', False), ('wateranim', True)):
        bump = 'bumpanim:2DArray=3' if animate else 'normalmap'
        programs[f'vmt/{name}'] = (f'!!samps refr=0 refl=1 depth=2 {bump} reflectcube\n' +
                                 template.replace('/* WATER_VARIANT */', '#define WATER_ANIM' if animate else ''))
        # P2490: hl2_water 5 (#SCREEN) under vid_multisample reads the view's multisampled depth copy (sample 0).
        programs[f'vmt/{name}_ms'] = (f'!!samps refr=0 refl=1 depth:2DMS=2 {bump} reflectcube\n' +
                                    template.replace('/* WATER_VARIANT */', ('#define WATER_ANIM\n' if animate else '') + '#define WATER_DEPTHMS'))
    # Hardware queries stay out of ordinary blobs: unsupported devices
    # must never create a shader module with RayQueryKHR capability.
    for family in ('water', 'water_ms', 'wateranim', 'wateranim_ms', 'lightmapped', 'transition',
                   'lightmapped_propsun', 'transition_propsun', 'unlitreflect', 'lmreflect'):
        src = programs['vmt/' + family]
        programs['vmt/' + family + '_mrq'] = src.replace('#include "sys/defs.h"',
            '#include "sys/defs.h"\n#include "sys/material_rays.h"', 1)
    # Match the number of actual 3D LUTs. An inactive sampler cannot take
    # the usual 2D fallback; do not declare descriptors for absent LUT passes.
    ccorrect = (sources / 'vmt' / 'ccorrect.template').read_text()
    for count in range(5):
        samplers = ' '.join(['screen=0'] + [f'lut{i}:3D={i + 1}' for i in range(count)])
        programs[f'vmt/ccorrect{count}'] = f'!!samps {samplers}\n' + ccorrect.replace(
            '#include "sys/defs.h"', f'#define LUT_COUNT {count}\n#include "sys/defs.h"', 1)
    # Game programs (WOS/ftesurf/glsl has the GL versions). knife_finish reads its slider cvars from the entity
    # block (VKBE_KnifeUniforms), not pipeline constants, so slider steps and spectating reload no shaders.
    # milk_* read VF_USERDATA (w_user), which Vulkan does not supply yet: see sys/milk_common.h.
    # ftesurf_aura_* stand in for cl_inventory.qc's inline glslprogram blocks, which only OpenGL compiles.
    # ftesurf_motes/flame/smoke/psnow: cl_emit.qc's inline blocks; ftesurf_raceghost: cl_raceghost.qc's (FTESURF_VK_GAMEFX).
    # ftesurf_playerfade: cl_playerfade.qc's, ftesurf_trail: cl_ptrail.qc's (FTESURF_VK_GAMEFX2).
    # ftesurf_depthms: r_scenedepth's copy under vid_multisample (P2489).
    for name in ('ftesurf_snow', 'ftesurf_snowpatch2', 'sourcealphadepth', 'ftesurf_paint', 'ftesurf_rampwear_v2', 'ftesurf_scenegamma', 'source_sun_debug',
                 'ftesurf_portal', 'ftesurf_portalgun', 'ftesurf_pg_particle', 'ftesurf_ditherfill', 'ftesurf_ice_v1',
                 'ftesurf_weather_sky_v3', 'ftesurf_mist', 'ftesurf_snowcover_v3', 'ftesurf_lgcache', 'knife_finish', 'knife_glove',
                 'knife_skin', 'weapon_catalog', 'glove_catalog',
                 'milk_blur', 'milk_bright', 'milk_comp', 'milk_dot', 'milk_fractal', 'milk_fsr', 'milk_monolith',
                 'milk_present', 'milk_resolve', 'milk_scene', 'milk_shafts', 'milk_sky', 'milk_skygen', 'milk_specview',
                 'milk_vessel', 'milk_warp', 'milk_wave', 'ftesurf_aura_mask', 'ftesurf_aura_comp', 'ftesurf_aura_shell', 'ftesurf_taa',
                 'ftesurf_fsr', 'ftesurf_xmasgrade', 'ftesurf_motes', 'ftesurf_flame', 'ftesurf_smoke', 'ftesurf_psnow', 'ftesurf_raceghost',
                 'ftesurf_playerfade', 'ftesurf_trail',
                 'ftesurf_depthms', 'ftesurf_speedblur', 'ftesurf_hdrout', 'ftesurf_object_motion'):
        programs[name] = (sources / f'{name}.glsl').read_text()
    # P2203/P2575: with vid_multisample the same passes read sample 0 of the scene depth directly.
    for name, define in (('ftesurf_taa', 'TAA_MSDEPTH'), ('ftesurf_speedblur', 'SPEEDBLUR_MSDEPTH')):
        source = programs[name]
        if source.count(' depth=1') != 1 or source.count('#include "sys/defs.h"') != 1:
            raise ValueError(f'Expected one depth=1 sampler and defs.h in {name}')
        programs[name + '_ms'] = source.replace(' depth=1', ' depth:2DMS=1', 1).replace(
            '#include "sys/defs.h"', f'#define {define}\n#include "sys/defs.h"', 1)
    # P2671: use the same SDR shoulder on the way into NR and when restoring scene highlights.
    signal = (sources / 'ftesurf_nr_signal.glsl').read_text()
    if not signal.startswith('!!samps scene=0\n'):
        raise ValueError('Expected a single scene sampler in ftesurf_nr_signal')
    programs['ftesurf_nr_signal'] = signal
    programs['ftesurf_nr_restore'] = signal.replace('!!samps scene=0\n', '!!samps scene=0 enhanced=1\n#define NR_RESTORE\n', 1)
    programs['ftesurf_nr_change'] = signal.replace('!!samps scene=0\n', '!!samps scene=0 enhanced=1\n#define NR_CHANGE\n', 1)
    motion = (sources / 'ftesurf_camera_motion.glsl').read_text()
    depth_sampler = '!!samps depth=0 skydepth=1\n'
    if not motion.startswith(depth_sampler):
        raise ValueError('Expected the depth and skydepth samplers in ftesurf_camera_motion')
    programs['ftesurf_camera_motion'] = motion
    programs['ftesurf_camera_motion_view'] = '!!samps motion=0\n#define MOTION_PREVIEW\n' + motion[len(depth_sampler):]
    if args.only:
        unknown = set(args.only) - programs.keys()
        if unknown:
            ap.error('unknown program: ' + ', '.join(sorted(unknown)))
        programs = {name: programs[name] for name in args.only}
    with tempfile.TemporaryDirectory(prefix='vk-vmt-') as tmp:
        directory = Path(tmp)
        packer_source = (ROOT / 'makevulkanblob.c').read_text()
        old = 'const char *tmppath = "/tmp/";'
        if packer_source.count(old) != 1:
            raise ValueError('Expected one legacy shader packer temporary directory')
        (directory / 'packer.c').write_text(packer_source.replace(old, 'const char *tmppath = "./";'))
        packer = directory / 'makevulkanblob'
        run(*shlex.split(os.environ.get('CC', 'cc')), '-iquote', str(ROOT), '-DFTE_TLS=_Thread_local',
            'packer.c', '-o', str(packer), cwd=directory)
        if args.builtin:
            return refresh_builtins(args.builtin, directory, packer)
        entries = {name: compile_shader(name, text, directory, packer) for name, text in programs.items()}
    banner = '/* Generated by shaders/build-vmt-vulkan.py; do not edit. */\n'
    if args.only:
        old = OUTPUT.read_text()
        blobs = list(re.finditer(r'^\{QR_VULKAN, -1, "([^"\n]+)",\n(?:"[^"\n]+"\n)+\},\n', old, re.M))
        previous = {match[1]: match[0] for match in blobs}
        if banner + ''.join(previous.values()) != old or len(previous) != len(blobs):
            raise ValueError('Unrecognized generated header; refusing a partial update')
        previous.update(entries)
    else:
        previous = entries
    OUTPUT.write_text(banner + ''.join(previous[name] for name in sorted(previous)))
    print(f'{len(entries)} Vulkan programs generated and validated')


if __name__ == '__main__':
    main()
