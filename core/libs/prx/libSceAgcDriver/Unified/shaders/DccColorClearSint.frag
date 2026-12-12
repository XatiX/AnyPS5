#version 450

layout(location = 0) flat in uvec4 inBits;
layout(location = 0) out ivec4 outColor;

void main() {
    outColor = ivec4(inBits);
}
