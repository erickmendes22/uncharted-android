#version 450
#extension GL_EXT_demote_to_helper_invocation : require
layout(location = 0) sample in vec2 smooth_uv;
layout(location = 1) noperspective sample in vec2 linear_uv;
layout(location = 0) out vec4 normals;
layout(location = 1) out vec4 material;
layout(location = 2) out vec4 albedo;
void main() {
    if (smooth_uv.x + linear_uv.y < 0.67) {
        demote;
    }
    if (linear_uv.x > 0.87) {
        demote;
    }
    normals = vec4(smooth_uv, linear_uv.x, 1.);
    material = vec4(linear_uv, smooth_uv.y, 1.);
    albedo = vec4(smooth_uv * linear_uv, 0.5, 1.);
}
