#version 450
#extension GL_NV_shading_rate_image : require
// As foveation_vulkan_test.frag, but black where the shading is 4x4: a game that draws nothing
// there (DOOM VFR), for the DLL's 4x4 check.
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;
layout(push_constant) uniform Size { vec2 size; } pc;
void main() {
    if (gl_FragmentSizeNV.x >= 4 && gl_FragmentSizeNV.y >= 4) {
        color = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }
    uvec2 p = uvec2(uv * pc.size);
    uint h = (p.x * 73856093u) ^ (p.y * 19349663u);
    color = vec4(float(h & 255u) / 255.0, float((h >> 8) & 255u) / 255.0, float((h >> 16) & 255u) / 255.0, 1.0);
}
