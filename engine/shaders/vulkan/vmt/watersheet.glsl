!!arg3f fogtint=0.10 0.21 0.25
!!argf alpha=0.7
!!permu FOG
!!cvarb r_fog_exp2=true
!!cvarb r_fog_linear=false
#include "sys/defs.h"
#include "sys/fog.h"
#ifdef VERTEX_SHADER
void main() { gl_Position = ftetransform(); }
#endif
#ifdef FRAGMENT_SHADER
// Flat water is deliberately capture-free. Do not promise reflection here.
void main() { gl_FragColor = fog4(vec4(arg_fogtint, arg_alpha)); }
#endif
