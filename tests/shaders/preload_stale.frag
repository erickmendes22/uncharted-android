#version 450
layout(set = 0, binding = 1, std140) uniform DepthValue { float depth; } parameters;
layout(location = 0) flat in uint token;
void main() { gl_FragDepth = token == 7u ? parameters.depth : 0.125; }
