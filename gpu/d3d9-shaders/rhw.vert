#version 450
// D3D9 XYZRHW -> Vulkan clip space: positions arrive in screen pixels (D3D9's RHW contract: no
// matrix, rasterize where pointed), depth straight in 0..1. The viewport size comes by push
// constants. D3DCOLOR is 0xAARRGGBB, so memory holds B,G,R,A: read as R8G8B8A8 the components sit
// (B,G,R,A) and the swizzle restores (R,G,B,A).
layout(push_constant) uniform Vp {
    float width;
    float height;
} vp;
layout(location = 0) in vec3 a_pos;      // pixels (x, y), depth (z)
layout(location = 1) in vec4 a_color;    // (B, G, R, A) from D3DCOLOR's memory order
layout(location = 0) out vec4 v_color;

void main() {
    gl_Position = vec4(a_pos.x / vp.width * 2.0 - 1.0, a_pos.y / vp.height * 2.0 - 1.0, a_pos.z, 1.0);
    v_color = a_color.zyxw;
}
