#version 450
// D3D9 XYZRHW|DIFFUSE|TEX1 -> Vulkan: screen pixels -> clip space, uv passthrough. The rhw float
// is D3D9's reciprocal homogeneous w (1.0 for the 2D path) - accepted, unused.
layout(push_constant) uniform Vp {
    float width;
    float height;
} vp;
layout(location = 0) in vec4 a_pos;      // pixels (x, y), depth (z), rhw (unused)
layout(location = 1) in vec4 a_color;    // (B, G, R, A) from D3DCOLOR's memory order
layout(location = 2) in vec2 a_uv;
layout(location = 0) out vec4 v_color;
layout(location = 1) out vec2 v_uv;

void main() {
    gl_Position = vec4(a_pos.x / vp.width * 2.0 - 1.0, a_pos.y / vp.height * 2.0 - 1.0, a_pos.z, 1.0);
    v_color = a_color.zyxw;
    v_uv = a_uv;
}
