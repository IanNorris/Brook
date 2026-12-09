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

uint mix_bits(uint x) {
    x ^= x >> 16; x *= 0x7feb352du;
    x ^= x >> 15; x *= 0x846ca68bu;
    return x ^ (x >> 16);
}
float unit_hash(uint x) { return float(mix_bits(x) >> 8) * (1.0 / 16777216.0); }

#if !defined(SNOW_AIR) && !defined(SNOW_BURST)
// 1D value noise in [-1, 1] and three octaves of it, seeded per ledge.
float value_noise(float x, uint seed) {
    const float i = floor(x), f = fract(x);
    const float a = unit_hash(seed + uint(i) * 0x9e3779b9u), b = unit_hash(seed + uint(i + 1.0) * 0x9e3779b9u);
    return mix(a, b, f * f * (3.0 - 2.0 * f)) * 2.0 - 1.0;
}
float fbm(float x, float s, uint seed) {
    return 0.55 * value_noise(x / (71.0 * s), seed) + 0.30 * value_noise(x / (29.0 * s), seed + 101u) +
           0.15 * value_noise(x / (11.0 * s), seed + 202u);
}
float cap_height(float u) {
    const float x = (0.5 + clamp(u, 0.0, 1.0) * float(snow.info.y - 1u)) / 512.0;
    const float row = (float(snow.info.x) + 0.5) / 64.0;
    return texture(heights, vec2(x, row)).r * (255.0 / 4.0) * snow.appearance.w;
}
#endif

void main() {
#if defined(SNOW_AIR) || defined(SNOW_BURST)
    const float radius = shape.x;
    const float edge = shape.z;
    const float distanceToCenter = length(local);
    // A fuller body than the old exp(-1.3) so small flakes keep a visible core.
    const float gaussian = exp(-0.6 * dot(local,local) / (radius * radius));
    const float white = shape.y * gaussian * (1.0 - smoothstep(radius - edge, radius + edge, distanceToCenter));
    float halo = 0, glow = 0;
#ifdef SNOW_AIR
    // Faint cool-grey rim, offset slightly down: separates flakes from the
    // bright sky and disappears on dark ground.
    const float hr = 1.45 * radius + 0.5 * snow.scale;
    const vec2 offset = local - vec2(0, 0.6 * snow.scale);
    halo = (shape.w > 0.5 ? 0.20 : 0.12) * snow.appearance.z * exp(-1.6 * dot(offset,offset) / (hr * hr)) *
        (1.0 - smoothstep(hr, hr + snow.scale, length(offset)));
    // Soft additive glow (no coverage): lifts flakes off dark rocks and water;
    // on the bright sky the grey rim cancels it out.
    const float gr = 2.1 * radius;
    glow = 0.42 * snow.appearance.z * exp(-2.2 * dot(local,local) / (gr * gr)) *
        (1.0 - smoothstep(gr - snow.scale, gr, distanceToCenter));
#endif
    const float under = 1.0 - white;
    color = vec4(snowColor * white + (vec3(40,55,80) / 255.0) * halo * under +
                 vec3(0.86, 0.91, 1.0) * glow * under * (1.0 - halo),
                 white + halo * under);
#else
    const float s = snow.scale;
    const float width = snow.rect.z;
    const float px = clamp(local.x, 0.0, 1.0) * width;
    const float endDistance = min(px, width - px);
    const uint seed = mix_bits(snow.info.z + 0x51u);
    float height = cap_height(local.x);
    // Rounded corners (rect.w = radius): the cap seats onto the curve and may
    // droop at most `droop` below the top line; it starts where the corner has
    // fallen that far, so nothing floats past the window as a wedge.
    const float r = snow.rect.w;
    const float droop = 2.0 * s;
    float start = 0.0, seat = 0.0;
    if (r > droop) {
        start = r - sqrt(r * r - (r - droop) * (r - droop));
        const float t = max(r - endDistance, 0.0);
        seat = min(r - sqrt(max(r * r - t * t, 0.0)), droop);
    }
    // Rounded nose: a parabolic shoulder from the cap's end, scaled to the
    // height a little way in, instead of the linear taper's point.
    const float reach = start + 30.0 * s;
    const float reference = cap_height(px < width - px ? reach / width : 1.0 - reach / width);
    const float nose = clamp(2.0 * reference, 4.0 * s, 36.0 * s);
    const float e = endDistance - start;
    if (e <= 0.0) discard;
    // Most of the strip is empty air above the cap: leave before the noise.
    // Bound: swell 10%, roughness 1.6 s, outline s, anti-aliasing 1.25 s.
    if (local.y - seat < -(1.1 * max(height, reference) + 4.0 * s)) discard;
    if (e < nose) {
        const float k = 1.0 - e / nose;
        height = mix(reference * (1.0 - k * k), height, smoothstep(0.6, 1.0, e / nose));
    }
    // Break the regular hummock: low-frequency swell plus fine roughness, both
    // seeded per ledge and faded on a thin dusting.
    const float thick = clamp(height / (6.0 * s), 0.0, 1.0);
    height *= 1.0 + 0.10 * value_noise(px / (190.0 * s), seed + 7u) * thick;
    height += 1.6 * s * fbm(px, s, seed) * thick;
    if (height < 0.125) discard;
    const float y = local.y - seat;
    const float aa = 1.25 * s;
    const float lip = min(height, (1.9 + 0.9 * value_noise(px / (23.0 * s), seed + 31u)) * s);
    const float top = -height;
    const float outline = 1.0 - smoothstep(top - s - aa, top - s, y);
    const float body = smoothstep(top - aa, top + aa, y) * (1.0 - smoothstep(lip - aa, lip + aa, y));
    const float rim = (1.0 - smoothstep(0.6 * s, 0.6 * s + aa, abs(y - top))) * 0.55;
    // Soft contact shadow on the window under the lip.
    const float below = max(y - lip, 0.0);
    const float shadow = 0.30 * exp(-below / (1.4 * s)) * smoothstep(lip - 0.5 * s, lip + 0.5 * s, y);
    // Light from above: bright crust, cool blue-grey towards the underside,
    // and an occlusion band where the snow presses on the window.
    const float depth = clamp((y - top) / max(lip - top, s), 0.0, 1.0);
    vec3 rgb = mix(vec3(250,252,255), vec3(203,215,234), pow(depth, 1.5)) / 255.0;
    rgb = mix(rgb, vec3(172,188,214) / 255.0, 0.55 * smoothstep(lip - 3.0 * s, lip, y) * thick);
    // Sparse fine glints just under the crust: about one per 140 px, 1 px.
    const float cell = floor(px / (5.0 * s));
    const uint c = seed + uint(cell) * 0x27d4eb2fu;
    if (unit_hash(c) < 0.036 && height > 4.0 * s) {
        const vec2 at = vec2((cell + 0.2 + 0.6 * unit_hash(c + 1u)) * 5.0 * s, top + (1.5 + 2.0 * unit_hash(c + 2u)) * s);
        float g = 1.0 - smoothstep(0.35 * s, 1.1 * s, length(vec2(px, y) - at));
        if (snow.motion.x > 0.0)
            g *= 0.35 + 0.65 * (0.5 + 0.5 * sin(snow.time * (1.2 + 2.0 * unit_hash(c + 3u)) + 6.283 * unit_hash(c + 4u)));
        else g *= 0.5;
        rgb = mix(rgb, vec3(1), 0.85 * g);
    }
    if (snow.motion.x > 0.0) {
        const float tile = floor(px / (300.0*s));
        const float phase = fract(snow.time / (2.0 + mod(tile + float(snow.info.z % 4u), 4.0)));
        const vec2 p = vec2(mod(px,300.0*s)-113.0*s,y + 0.6*height);
        const float pulse = (1.0 - smoothstep(0.0,0.1,phase)) * (1.0 - smoothstep(0.5*s,2.0*s,length(p)));
        rgb = mix(rgb, vec3(1), pulse * snow.motion.x);
    }
    const float edge = 0.18 * outline * smoothstep(top - 2.0 * s - aa,top - s,y);
    vec4 result = vec4(vec3(20,30,50) / 255.0 * shadow,shadow);
    result = vec4(rgb*body,body) + result * (1.0-body);
    result = vec4(vec3(60,80,110) / 255.0 * edge,edge) + result * (1.0-edge);
    result = vec4(vec3(rim),rim) + result * (1.0-rim);
    color = result * snow.appearance.z;
#endif
}
