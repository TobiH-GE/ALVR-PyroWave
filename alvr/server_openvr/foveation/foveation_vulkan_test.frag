#version 450
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;
layout(push_constant) uniform Size { vec2 size; } pc;
void main() {
    // From the interpolated coordinate: evaluated once per coarse pixel.
    uvec2 p = uvec2(uv * pc.size);
    uint h = (p.x * 73856093u) ^ (p.y * 19349663u);
    color = vec4(float(h & 255u) / 255.0, float((h >> 8) & 255u) / 255.0, float((h >> 16) & 255u) / 255.0, 1.0);
}
