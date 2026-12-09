#version 450

layout(location=0) out vec2 local;
layout(location=1) flat out vec4 shape;
layout(push_constant) uniform Snow {
    vec4 rect;           // air: head x, y, width, height; cap: ledge x, top, width, corner radius
    vec2 outputSize;
    float scale;
    float time;
    vec4 motion;         // air: fall, drift, sway, period min
    vec4 appearance;     // air: diameter range, alpha, softness
    uvec4 info;          // air: seed, layer, period max; cap: row, count, seed
} snow;

uint mix_bits(uint x) {
    x ^= x >> 16; x *= 0x7feb352du;
    x ^= x >> 15; x *= 0x846ca68bu;
    return x ^ (x >> 16);
}
float sample_hash(uint x) { return float(mix_bits(x) >> 8) * (1.0 / 16777216.0); }

#ifdef SNOW_BURST
// Six scalar words, 24 B. origin and velocity are screen-pixel coordinates.
struct Burst { vec2 origin; vec2 velocity; float start; uint seed; };
layout(set=0,binding=1,std430) readonly buffer Bursts { Burst records[]; };
#endif

void main() {
    const vec2 corner = vec2(gl_VertexIndex & 1, (gl_VertexIndex >> 1) & 1);
    vec2 pixel;
#ifdef SNOW_AIR
    const uint seed = snow.info.x + uint(gl_InstanceIndex) * 0x9e3779b9u;
    const float span = snow.rect.w + 32.0 * snow.scale;
    const float rate = float(80u + mix_bits(seed + 5u) % 41u) / 100.0;
    const float swayPeriod = snow.motion.w + float(mix_bits(seed + 7u) %
        (snow.info.z - uint(snow.motion.w) + 1u));
    const float y = mod(sample_hash(seed) * span + snow.motion.x * rate, span) - 16.0 * snow.scale;
    const float x = mod(sample_hash(seed + 1u) * snow.rect.z + snow.motion.y +
        snow.motion.z * sin(6.283185307 * (snow.time / swayPeriod + sample_hash(seed + 3u))), snow.rect.z);
    // At least 1.5 physical px radius (3 px across) so no flake is a lone speck.
    const float radius = max(1.5, snow.scale * mix(snow.appearance.x, snow.appearance.y, sample_hash(seed + 2u)) / 2.0);
    // Room for the soft glow (2.1 r) used on dark backgrounds.
    const float padding = max(2.1 * radius + 2.0 * snow.scale, radius + snow.appearance.w * snow.scale);
    local = (2.0 * corner - 1.0) * padding;
    shape = vec4(radius, snow.appearance.z, snow.appearance.w * snow.scale, float(snow.info.y));
    pixel = snow.rect.xy + vec2(x, y) + local;
#elif defined(SNOW_BURST)
    const Burst b = records[gl_InstanceIndex];
    const float age = mod(snow.time - b.start, 840.0);
    const float life = mix(0.9, 1.6, sample_hash(b.seed + 8u));
    const float size = sample_hash(b.seed + 9u) < 0.1 ?
        mix(10.0, 16.0, sample_hash(b.seed + 10u)) : mix(3.0, 9.0, sample_hash(b.seed + 10u));
    const float fade = 1.0 - smoothstep(0.6 * life, life, age);
    const float drag = (1.0 - exp(-1.2 * age)) / 1.2;
    const vec2 gravity = vec2(0, snow.motion.x / 1.2);
    const vec2 position = b.origin + b.velocity * drag + gravity * (age - drag);
    const float radius = size * snow.scale / 2.0;
    local = (2.0 * corner - 1.0) * (radius + snow.scale);
    shape = vec4(radius, fade * snow.appearance.z, snow.scale, 0);
    pixel = age < life ? position + local : vec2(-1e6);
#else
    local = vec2(corner.x, (corner.y * 35.0 - 30.0) * snow.scale);
    shape = vec4(0);
    pixel = snow.rect.xy + vec2(corner.x * snow.rect.z, local.y);
#endif
    gl_Position = vec4(2.0 * pixel / snow.outputSize - 1.0, 0, 1);
}
