// P2760: materials that differ only in their tint numbers share a program (gl_shader.c Shader_ShareTints). A bit of
// arg_tints says that value comes with the draw (shader_t::tints, pushed by BE_RenderMeshProgram); without it the
// program's own constant folds in as before. The including shader defines SOURCE_TINTS before sys/defs.h.
#ifdef FRAGMENT_SHADER
#ifndef SOURCE_MATERIAL_RAYS	// *_mrq: sys/material_rays.h has them behind its own settings
layout(push_constant) uniform TintSettings { layout(offset=16) vec4 m_tints[3]; };
#endif
#define TINT_COLOR ((arg_tints & 1) != 0 ? m_tints[0].rgb : arg_color)
#define TINT_ENVCONTRAST ((arg_tints & 2) != 0 ? m_tints[0].a : arg_envcontrast)
#define TINT_ENVTINT ((arg_tints & 4) != 0 ? m_tints[1].rgb : arg_envtint)
#define TINT_ENVSAT ((arg_tints & 8) != 0 ? m_tints[2].r : arg_envsat)	// one number, as the argument reads it
#endif
