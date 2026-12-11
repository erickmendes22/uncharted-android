#version 450
layout(set = 0, binding = 1, std140) uniform DepthValue { float depth; } parameters;
void main() { gl_FragDepth = parameters.depth; }
