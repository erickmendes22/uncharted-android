#version 450
#extension GL_EXT_demote_to_helper_invocation : require
layout(location = 0) sample in vec2 smooth_uv;
layout(location = 1) noperspective sample in vec2 linear_uv;
void main() {
    if (smooth_uv.x + linear_uv.y < 0.67) {
        demote;
    }
    if (linear_uv.x > 0.87) {
        demote;
    }
}
