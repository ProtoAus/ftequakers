!!permu FOG
!!samps 1
!!cvarb r_fog_exp2=true
!!cvarb r_fog_linear=false
#include "sys/defs.h"
#include "sys/fog.h"

layout(location=0) varying vec2 snow_uv;
layout(location=1) varying float snow_opacity;
layout(location=2) varying vec3 snow_colour;

#ifdef VERTEX_SHADER
// The packer automatically declares !!samps only in the fragment stage.
layout(set=0, binding=2) uniform sampler2D s_t0;
float snow_hash(vec3 p)
{
    return fract(sin(dot(p, vec3(127.1, 311.7, 74.7))) * 43758.5453);
}

void main()
{
    vec3 seed = v_position.xyz / 2048.0 + 0.5;
    vec3 rnd = vec3(snow_hash(seed), snow_hash(seed.yzx + 3.1), snow_hash(seed.zxy + 7.7));
    vec3 box = vec3(2.0, 2.0, 1.0) * max(snow_settings[0].x, 64.0);
    float t = e_time;
    float ph = rnd.y * 6.2832;
    vec3 s = seed * box + snow_settings[2].xyz * t;
    s.z -= t * snow_settings[0].y * (0.7 + 0.6 * rnd.x);
    s.x += sin(t * (0.6 + rnd.z) + ph) * snow_settings[1].y;
    s.y += cos(t * (0.5 + rnd.x) + ph) * snow_settings[1].y;
    vec3 local = mod(s - m_model[3].xyz, box) - box * 0.5;
    vec3 world = m_model[3].xyz + local;
    float maskv = 0.0;
    float a = 1.0 - smoothstep(0.6, 1.0, length(local.xy) / (box.x * 0.5));
    a *= 1.0 - smoothstep(0.7, 1.0, abs(local.z) / (box.z * 0.5));
    a *= step(rnd.z, snow_settings[0].w);
    if (snow_settings[5].z > 0.0)
    {
        ivec2 cell = ivec2(floor((world.xy - snow_settings[4].xy) / max(snow_settings[4].z, 1.0)));
        ivec2 extent = textureSize(s_t0, 0);
        if (all(greaterThanEqual(cell, ivec2(0))) && all(lessThan(cell, extent)))
        {
            vec2 rg = texelFetch(s_t0, cell, 0).rg;
            maskv = dot(rg, vec2(65280.0, 255.0)) / 65535.0;
            if (snow_settings[1].z == 0.0)
                a *= step(snow_settings[5].x + maskv * snow_settings[5].y, world.z);
        }
    }
    a *= smoothstep(12.0, 48.0, length(local - e_eyepos));
    snow_opacity = a * snow_settings[1].x;
    snow_uv = v_texcoord;
    snow_colour = snow_settings[1].z != 0.0 ? vec3(maskv) : snow_settings[3].xyz;
    vec4 p = m_modelviewproj * vec4(local, 1.0);
    // Entity rotation is identity; the lengths of the projection's x/y rows
    // are the camera-space pixel scales, independent of camera orientation.
    vec2 axis = vec2(length(vec3(m_modelviewproj[0].x, m_modelviewproj[1].x, m_modelviewproj[2].x)),
                     length(vec3(m_modelviewproj[0].y, m_modelviewproj[1].y, m_modelviewproj[2].y)));
    p.xy += axis * (v_texcoord - 0.5) * (a > 0.0 ? snow_settings[0].z * (0.6 + 0.8 * rnd.y) : 0.0);
    p.y = -p.y;
    p.z = (p.z + p.w) * 0.5;
    gl_Position = p;
}
#endif

#ifdef FRAGMENT_SHADER
void main()
{
    float a = snow_opacity * (1.0 - smoothstep(0.3, 1.0, length(snow_uv - 0.5) * 2.0));
    if (a <= 0.004)
        discard;
    gl_FragColor = fog4blend(vec4(snow_colour, a));
}
#endif
