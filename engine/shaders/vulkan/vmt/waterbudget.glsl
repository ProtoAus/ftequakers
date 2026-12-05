!!permu FOG
!!permu BUMP
!!permu REFLECTCUBEMASK
!!cvarb r_fog_exp2=true
!!cvarb r_fog_linear=false
!!samps normalmap reflectcube
// Keep these lines identical in vmt/waterbudgetanim.glsl.
!!arg3f fogtint=0.1 0.2 0.3
!!arg3f tint_refl=1.0 1.0 1.0
!!argf alpha=0.65
!!argf txscale1=1.0
!!argf reflectblend=1.0
!!arg2f scroll1=0 0
!!arg2f scroll2=0 0
!!argb multitexture=false
!!argb cheapopaque=false
!!argb nofresnel=false
#include "sys/defs.h"
#define SOURCE_RADIAL_FOG
#include "sys/fog.h"
#include "sys/source_water_budget.h"
