#!/usr/bin/env python3
"""Compile AMD's FSR 3.1 passes (vk/fsr3) to vk/fsr3/fsr3_shaders.h.

AMD's own FidelityFX_SC.exe builds every permutation (512 per pass) and needs Windows. The engine only ever asks for
render-size, unjittered motion vectors, a normal depth range and the reference Lanczos, so this builds the rest: HDR or
not, and 32 or 16-bit maths. Identical results are stored once. Needs glslangValidator, spirv-opt and spirv-val. Run it
after changing a shader, and commit the header (the engine build does not run it).
"""
import concurrent.futures, itertools, pathlib, struct, subprocess, sys, tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2] / "vk" / "fsr3"
GPU = ROOT / "include/FidelityFX/gpu"
SHADERS = ROOT / "src/backends/vk/shaders/fsr3upscaler"
# FfxFsr3UpscalerPass order. ACCUMULATE_SHARPEN is accumulate with sharpening. The debug view and the reactive mask
# made from two images come after these, and nothing here uses them.
PASSES = ["prepare_inputs", "luma_pyramid", "shading_change_pyramid", "shading_change", "prepare_reactivity",
	"luma_instability", "accumulate", "accumulate", "rcas"]
SHARPEN = 7
# The passes AMD runs with 16-bit maths (ffx_fsr3upscaler_shaderblobs.cpp). The others get the 32-bit shader either way:
# their 16-bit versions are not finished, and the luma pyramid's reads every pixel as black, which darkens the picture.
HALF = {"shading_change", "prepare_reactivity", "accumulate"}
FIXED = ["FFX_GPU=1", "FFX_GLSL=1", "FFX_FSR3UPSCALER_OPTION_UPSAMPLE_SAMPLERS_USE_DATA_HALF=0",
	"FFX_FSR3UPSCALER_OPTION_ACCUMULATE_SAMPLERS_USE_DATA_HALF=0", "FFX_FSR3UPSCALER_OPTION_REPROJECT_SAMPLERS_USE_DATA_HALF=1",
	"FFX_FSR3UPSCALER_OPTION_POSTPROCESSLOCKSTATUS_SAMPLERS_USE_DATA_HALF=0", "FFX_FSR3UPSCALER_OPTION_UPSAMPLE_USE_LANCZOS_TYPE=2",
	"FFX_FSR3UPSCALER_OPTION_LOW_RESOLUTION_MOTION_VECTORS=1", "FFX_FSR3UPSCALER_OPTION_JITTERED_MOTION_VECTORS=0",
	"FFX_FSR3UPSCALER_OPTION_INVERTED_DEPTH=0", "FFX_FSR3UPSCALER_OPTION_REPROJECT_USE_LANCZOS_TYPE=0"]


def reflect(words):
	"""(kind, name, binding, count) of every resource; kind is cbv, srv, uav or sampler."""
	names, binding, sets, images, samplers, arrays, consts, pointers, variables = {}, {}, {}, {}, set(), {}, {}, {}, []
	i = 5
	while i < len(words):
		op, n = words[i] & 0xffff, words[i] >> 16
		a = words[i + 1:i + n]
		if op == 5:  # OpName
			names[a[0]] = struct.pack(f"<{len(a) - 1}I", *a[1:]).split(b"\0")[0].decode()
		elif op == 71 and a[1] == 33:
			binding[a[0]] = a[2]
		elif op == 71 and a[1] == 34:
			sets[a[0]] = a[2]
		elif op == 25:  # OpTypeImage: 1 sampled, 2 storage
			images[a[0]] = a[6]
		elif op == 26:
			samplers.add(a[0])
		elif op == 28:
			arrays[a[0]] = (a[1], a[2])
		elif op == 43:
			consts[a[1]] = a[2]
		elif op == 32:
			pointers[a[0]] = (a[1], a[2])
		elif op == 59:
			variables.append((a[0], a[1], a[2]))
		i += n
	out = []
	for typ, var, storage in variables:
		if var not in binding:
			continue
		assert sets.get(var, 0) == 0, names[var]
		target, count = pointers[typ][1], 1
		if target in arrays:
			target, length = arrays[target]
			count = consts[length]
		if storage == 2:
			kind = "cbv"
		elif target in samplers:
			kind = "sampler"
		elif target in images:
			kind = {1: "srv", 2: "uav"}[images[target]]
		else:
			raise SystemExit(f"unexpected resource {names[var]}")
		out.append((kind, names[var], binding[var], count))
	return sorted(out, key=lambda r: (r[0], r[2]))


def compile_one(job):
	index, name, hdr, half = job
	with tempfile.TemporaryDirectory() as tmp:
		raw, small = pathlib.Path(tmp, "a.spv"), pathlib.Path(tmp, "b.spv")
		flags = FIXED + [f"FFX_FSR3UPSCALER_OPTION_HDR_COLOR_INPUT={hdr}", f"FFX_HALF={int(half and name in HALF)}",
			f"FFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING={int(index == SHARPEN)}"]
		subprocess.run(["glslangValidator", "-e", "CS", "--target-env", "vulkan1.2", "-S", "comp", "-Os", *(f"-D{f}" for f in flags),
			f"-I{GPU}", f"-I{GPU / 'fsr3upscaler'}", str(SHADERS / f"ffx_fsr3upscaler_{name}_pass.glsl"), "-o", str(raw)],
			check=True, stdout=subprocess.DEVNULL)
		subprocess.run(["spirv-val", "--target-env", "vulkan1.2", str(raw)], check=True)
		resources = reflect(struct.unpack(f"<{raw.stat().st_size // 4}I", raw.read_bytes()))
		subprocess.run(["spirv-opt", "--strip-debug", "--strip-nonsemantic", str(raw), "-o", str(small)], check=True)
		return job, small.read_bytes(), tuple(resources)


def main():
	jobs = [(i, n, *v) for i, n in enumerate(PASSES) for v in itertools.product((0, 1), repeat=2)]
	with concurrent.futures.ThreadPoolExecutor(6) as pool:
		results = list(pool.map(compile_one, jobs))
	blobs, table, out = {}, [], []
	for (index, name, hdr, half), code, resources in results:
		key = (code, resources)
		if key not in blobs:
			blobs[key] = len(blobs)
			b, words = blobs[key], struct.unpack(f"<{len(code) // 4}I", code)
			out.append(f"// {name}: hdr {hdr}, 16-bit {half}")
			out.append(f"static const uint32_t fsr3_code{b}[] = {{")
			out += [",".join(f"0x{w:x}" for w in words[i:i + 16]) + "," for i in range(0, len(words), 16)]
			out.append("};")
			for kind in ("cbv", "srv", "uav", "sampler"):
				r = [x for x in resources if x[0] == kind]
				out.append(f"static const char *fsr3_{kind}n{b}[] = {{{', '.join(chr(34) + x[1] + chr(34) for x in r) or '0'}}};")
				out.append(f"static const uint32_t fsr3_{kind}b{b}[] = {{{', '.join(str(x[2]) for x in r) or '0'}}};")
				out.append(f"static const uint32_t fsr3_{kind}c{b}[] = {{{', '.join(str(x[3]) for x in r) or '0'}}};")
		table.append(blobs[key])
	out.append("static const uint32_t fsr3_zero[64] = {0};")
	out.append("static const FfxShaderBlob fsr3_blobs[] = {")
	for (code, resources), b in blobs.items():
		n = {k: sum(x[0] == k for x in resources) for k in ("cbv", "srv", "uav", "sampler")}
		view = lambda k: f"fsr3_{k}n{b}, fsr3_{k}b{b}, fsr3_{k}c{b}, fsr3_zero"
		none = "0, 0, 0, 0"
		out.append(f"\t{{(const uint8_t *)fsr3_code{b}, {len(code)}, {n['cbv']}, {n['srv']}, {n['uav']}, 0, 0, {n['sampler']}, 0,")
		out.append(f"\t\t{view('cbv')}, {view('srv')}, {view('uav')}, {none}, {none}, {view('sampler')}, {none}}},")
	out.append("};")
	out.append(f"// [pass][hdr * 2 + 16-bit]\nstatic const uint8_t fsr3_table[{len(PASSES)}][4] = {{")
	out += ["\t{" + ", ".join(map(str, table[i:i + 4])) + "}," for i in range(0, len(table), 4)]
	out.append("};")
	head = "// Generated by tools/fsr/build-shaders.py from AMD FidelityFX SDK 1.1.4 (MIT, see LICENSE.txt). Do not edit.\n"
	(ROOT / "fsr3_shaders.h").write_text(head + "\n".join(out) + "\n")
	print(f"{len(jobs)} variants, {len(blobs)} stored, {sum(len(c) for c, _ in blobs) // 1024} KiB of SPIR-V")


if __name__ == "__main__":
	sys.exit(main())
