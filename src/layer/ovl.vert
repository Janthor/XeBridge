#version 450
// the overlay (scale: nearest-neighbour enlargement): one rectangle of the panel/cursor/monitor pixels, positioned in swapchain pixels
layout(push_constant) uniform P { ivec2 org; ivec2 size; ivec2 img; int srgb; int scale; } p;
layout(location = 0) out vec2 uv;
void main() {
    vec2 c = vec2(gl_VertexIndex & 1, gl_VertexIndex >> 1);
    gl_Position = vec4((vec2(p.org) + c * vec2(p.size * p.scale)) / vec2(p.img) * 2.0 - 1.0, 0.0, 1.0);
    uv = c * vec2(p.size);
}
