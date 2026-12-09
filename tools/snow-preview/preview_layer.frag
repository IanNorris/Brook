#version 450
layout(set=0,binding=0) uniform sampler2D image;
layout(push_constant) uniform Layer { vec4 rect; vec2 outputSize; } layer;
layout(location=0) out vec4 color;
void main() {
    color = texelFetch(image, ivec2(floor(gl_FragCoord.xy - layer.rect.xy)), 0);
}
