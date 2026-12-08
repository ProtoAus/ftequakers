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
// Like GL's watersheet, fade the sheet's coverage into fog. The destination
// is already fogged; don't fog and premultiply the source RGB a second time
// under this material's straight-alpha blendfunc.
void main() { gl_FragColor = fog4blend(vec4(arg_fogtint, arg_alpha)); }
#endif
