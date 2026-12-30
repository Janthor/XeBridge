#version 450
layout(set = 0, binding = 0) readonly buffer H { uint px[]; } h;
layout(push_constant) uniform P { ivec2 org; ivec2 size; ivec2 img; int srgb; int scale; } p;
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 o;
void main() {
    ivec2 g = clamp(ivec2(uv), ivec2(0), p.size - 1);
    vec4 c = unpackUnorm4x8(h.px[g.y * p.size.x + g.x]);
    if (p.srgb != 0) c.rgb = pow(c.rgb, vec3(2.2));   // only the overlay is converted: an sRGB attachment encodes what it is given
    o = c;
}
