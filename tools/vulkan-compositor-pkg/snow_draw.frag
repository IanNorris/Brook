#version 450

layout(location=0) in vec2 local;
layout(location=1) flat in vec4 shape;
layout(location=0) out vec4 color;
layout(push_constant) uniform Snow {
    vec4 rect;
    vec2 outputSize;
    float scale;
    float time;
    vec4 motion;
    vec4 appearance;
    uvec4 info;
} snow;

#if !defined(SNOW_AIR) && !defined(SNOW_BURST)
layout(set=0,binding=0) uniform sampler2D heights;
#endif

const vec3 snowColor = vec3(244,248,255) / 255.0;

void main() {
#if defined(SNOW_AIR) || defined(SNOW_BURST)
    const float radius = shape.x;
    const float edge = shape.z;
    const float distanceToCenter = length(local);
    const float gaussian = exp(-1.3 * dot(local,local) / (radius * radius));
    const float white = shape.y * gaussian * (1.0 - smoothstep(radius - edge, radius + edge, distanceToCenter));
    float halo = 0;
#ifdef SNOW_AIR
    if (shape.w > 0.5) {
        const float hr = 1.6 * radius;
        const vec2 offset = local - vec2(0,snow.scale);
        halo = 0.16 * snow.appearance.z * exp(-1.8 * dot(offset,offset) / (hr * hr)) *
            (1.0 - smoothstep(hr, hr + snow.scale, length(offset)));
    }
#endif
    color = vec4(snowColor * white + (vec3(40,60,90) / 255.0) * halo * (1.0 - white),
                 white + halo * (1.0 - white));
#else
    const float x = (0.5 + clamp(local.x,0.0,1.0) * float(snow.info.y - 1u)) / 512.0;
    const float row = (float(snow.info.x) + 0.5) / 64.0;
    const float height = texture(heights, vec2(x,row)).r * (255.0 / 4.0) * snow.appearance.w;
    if (height < 0.125) discard;
    const float s = snow.scale;
    const float aa = 1.25 * s;
    const float lip = min(height, (2.0 + sin(local.x * snow.rect.z / (13.0 * s))) * s);
    const float top = -height;
    const float outline = 1.0 - smoothstep(top - s - aa, top - s, local.y);
    const float body = smoothstep(top - aa, top + aa, local.y) *
        (1.0 - smoothstep(lip - aa, lip + aa, local.y));
    const float rim = (1.0 - smoothstep(s, s + aa, abs(local.y - top))) * 0.9;
    const float shadow = 0.25 * (1.0 - smoothstep(lip, lip + 2.0 * s, local.y)) * step(lip,local.y);
    const float gradient = smoothstep(-0.35 * height, lip, local.y);
    vec3 rgb = mix(vec3(247,250,255), vec3(201,214,234), gradient) / 255.0;
    if (snow.motion.x > 0.0) {
        const float tile = floor(local.x * snow.rect.z / (300.0*s));
        const float phase = fract(snow.time / (2.0 + mod(tile + float(snow.info.z % 4u), 4.0)));
        const vec2 p = vec2(mod(local.x * snow.rect.z,300.0*s)-113.0*s,local.y + 0.6*height);
        const float pulse = (1.0 - smoothstep(0.0,0.1,phase)) * (1.0 - smoothstep(0.5*s,2.0*s,length(p)));
        rgb = mix(rgb, vec3(1), pulse * snow.motion.x);
    }
    const float edge = 0.22 * outline * smoothstep(top - 2.0 * s - aa,top - s,local.y);
    vec4 result = vec4(vec3(20,30,50) / 255.0 * shadow,shadow);
    result = vec4(rgb*body,body) + result * (1.0-body);
    result = vec4(vec3(60,80,110) / 255.0 * edge,edge) + result * (1.0-edge);
    result = vec4(vec3(rim),rim) + result * (1.0-rim);
    color = result * snow.appearance.z;
#endif
}
