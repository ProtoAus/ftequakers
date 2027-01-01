all: mat_vmt_progs.h

# NOTE: this list is HAND-MAINTAINED and is the real prerequisite list -- dropping
# a new glsl/vmt/*.glsl file in is not enough, and make will cheerfully say
# "Nothing to be done for 'all'" while the program is missing from the DLL.
# See the warning beside the "hl2 glsl -> mat_vmt_progs.h" step in build.ps1.
# imposter: FTESurf Patch 263.  twotexture: FTESurf, UnlitTwoTexture's second
# layer plus the PlayerProximity/TextureScroll proxy chain compiled into defines.
# ccorrect: FTESurf Patch 288.  Not a material shader at all -- it is the
# POST-PROCESS the colour-correction stage runs, and it lives here because the
# builtin-program list a material loader exports is searched for every program
# name in the engine (gl_shader.c:2743-2748), not only for the ones its own
# materials ask for.  That is what lets a plugin ship a screen-space shader.
VMTPROGSBASE=lightmapped refract transition unlit vertexlit water waterbudget watersheet rt flatdither animated emissive imposter twotexture ccorrect unlitreflect unlitreflectanim refractflat wateranim waterbudgetanim refractanim uwoverlay detail lmreflect spritecard
VMTPROGS:=$(foreach p,$(VMTPROGSBASE),vmt/$p)
VMTPROGSFILES:=$(foreach p,$(VMTPROGS),glsl/$p.glsl)
mat_vmt_progs.h: $(VMTPROGSFILES)
	../../engine/shaders/generatebuiltinsl $@ $(VMTPROGS)

# wateranim: FTESurf Patch 867. vmt/water under GLSL 130 (sampler2DArray for the
# AnimatedTexture frames), generated so the other water permutations keep their version.
glsl/vmt/wateranim.glsl: glsl/vmt/water.glsl
	echo '!!ver 130-450' > $@ && cat $< >> $@

# waterbudgetanim: FTESurf Patch 879. vmt/waterbudget under GLSL 130 for $forcecheap water with
# AnimatedTexture frames; its own !!ver line dropped.
glsl/vmt/waterbudgetanim.glsl: glsl/vmt/waterbudget.glsl
	(echo '!!ver 130-450'; grep -v '^!!ver' $<) > $@

# refractanim: Patch 990. vmt/refract under GLSL 130 for a Refract whose $normalmap is animated.
glsl/vmt/refractanim.glsl: glsl/vmt/refract.glsl
	(echo '!!ver 130-450'; grep -v '^!!ver' $<) > $@

# unlitreflectanim: Patch 3073. vmt/unlitreflect under GLSL 130 for an UnlitGeneric flipbook with an $envmap.
glsl/vmt/unlitreflectanim.glsl: glsl/vmt/unlitreflect.glsl
	(echo '!!ver 130-450'; grep -v '^!!ver' $<) > $@
