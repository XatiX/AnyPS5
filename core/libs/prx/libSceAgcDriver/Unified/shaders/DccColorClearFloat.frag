#version 450

layout(location = 0) flat in uvec4 inBits;
layout(location = 0) out vec4 outColor;

void main() {
    outColor = uintBitsToFloat(inBits);
}
