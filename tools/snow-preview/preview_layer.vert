#version 450
// Preview-only scene layer: one premultiplied RGBA image drawn 1:1 at rect.xy.
layout(push_constant) uniform Layer { vec4 rect; vec2 outputSize; } layer;
void main() {
    const vec2 corner = vec2(gl_VertexIndex & 1, (gl_VertexIndex >> 1) & 1);
    const vec2 pixel = layer.rect.xy + corner * layer.rect.zw;
    gl_Position = vec4(2.0 * pixel / layer.outputSize - 1.0, 0, 1);
}
