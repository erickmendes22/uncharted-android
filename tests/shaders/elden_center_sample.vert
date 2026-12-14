#version 450
layout(location = 0) in float depth_offset;
layout(location = 0) out vec2 smooth_uv;
layout(location = 1) noperspective out vec2 linear_uv;
void main() {
    const vec2 xy[3] = vec2[3](vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
    vec2 p = xy[gl_VertexIndex];
    float w = gl_VertexIndex == 0 ? 1.0 : 2.0;
    gl_Position = vec4(p * w, (0.75 + depth_offset) * w, w);
    smooth_uv = p * 0.5 + 0.5;
    linear_uv = smooth_uv;
}
