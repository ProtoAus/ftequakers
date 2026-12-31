#!/usr/bin/env python3
"""Check the shipped P2674 SPIR-V and bindings, without needing a map or GPU.

Requires spirv-val and spirv-dis. A separate real-device control must verify
creation and execution: run cfg/test/p2674-rays.cfg with and without queries.
"""
from pathlib import Path
import re
import struct
import subprocess

engine = Path(__file__).resolve().parents[1] / 'engine'
packed = (engine / 'gl/r_vmtvulkan.h').read_text()
scene = (engine / 'vk/vk_material_rays.h').read_text()
shader = (engine / 'shaders/vulkan/sys/material_rays.h').read_text()
images = int(re.search(r'#define VMR_IMAGES (\d+)', scene)[1])
assert f'rayImages[{images}]' in shader
blobs = dict(re.findall(r'^\{QR_VULKAN, -1, "([^"\n]+)",\n((?:"[^"\n]+"\n)+)\},', packed, re.M))
families = ['water', 'wateranim', 'water_ms', 'wateranim_ms', 'lightmapped', 'transition',
            'lightmapped_propsun', 'transition_propsun', 'lmreflect', 'unlitreflect']
assert {s for s in blobs if s.endswith('_mrq')} == {f'vmt/{f}_mrq' for f in families}


def extract(name, ray):
    data = bytes.fromhex(''.join(re.findall(r'\\x([0-9a-fA-F]{2})', blobs['vmt/'+name])))
    magic, version, default, numbered, perm, off, n, vert, vlen, frag, flen = struct.unpack_from('<4s10I', data)
    assert magic == b'\xffSPV' and version == 1 and frag+flen == len(data)
    assert perm>>30 == (3 if ray else 0), name
    stage = data[frag:frag+flen]
    for binary in (data[vert:vert+vlen], stage):
        subprocess.run(['spirv-val', '--target-env', 'vulkan1.2' if ray else 'vulkan1.0', '-'],
                       input=binary, check=True)
    asm = subprocess.check_output(['spirv-dis', '-'], input=stage).decode()
    assert ('OpRayQueryInitializeKHR' in asm) == ray, name
    descriptors = {}
    for key, group in re.findall(r'OpDecorate (%\S+) DescriptorSet (\d+)', asm):
        binding = int(re.search(r'OpDecorate '+re.escape(key)+r' Binding (\d+)', asm)[1])
        descriptors.setdefault(int(group), set()).add(binding)
    if ray:
        for instruction in ('OpCapability RayQueryKHR', 'OpRayQueryProceedKHR',
                            'OpRayQueryGetIntersectionPrimitiveIndexKHR', 'OpRayQueryGetIntersectionBarycentricsKHR',
                            'OpTypeAccelerationStructureKHR', 'NonUniform', 'PushConstant'):
            assert instruction in asm, (name, instruction)
        assert descriptors[1] == {0, 1} and 2 in descriptors[0]
        assert 'ArrayStride 80' in asm
    else:
        assert 'OpCapability RayQueryKHR' not in asm and 1 not in descriptors
    meta = default, numbered, perm & 0x3fffffff, data[off:off+n]
    return meta, descriptors[0]


for family in families:
    meta, base = extract(family, False)
    sibling, query = extract(family+'_mrq', True)
    assert meta == sibling, family
    assert {b+1 if b>=2 else b for b in base} | {2} == query, family
print(f'{len(families)} Vulkan material pairs: metadata, bindings, ray queries and fallback modules passed')
