#version 450

layout(set = 0, binding = 0, std430) readonly buffer Keys { uint words[]; } keys;
layout(set = 0, binding = 1, std430) readonly buffer Result { uint mixed; uint firstFromEnd; uint lastDiffering; uint differing; uint byPhase[8]; uint byCode[256]; uint clearCodes; uint otherCodes; } result;

layout(push_constant) uniform Push {
    uint base;
    uint count;
    uint overExpanded;
    uint diag;
    uvec4 patterns[5];
} push;

layout(location = 0) flat out uvec4 outBits;

uint keyAt(uint index) {
    uint byteAddress = push.base + index;
    return (keys.words[byteAddress / 4u] >> ((byteAddress % 4u) * 8u)) & 0xffu;
}

int slotOf(uint code) {
    if (code == 0x00u) return 0;
    if (code == 0x40u) return 1;
    if (code == 0x80u) return 2;
    if (code == 0xc0u) return 3;
    if (code == 0x20u) return 4;
    return -1;
}

void main() {
    int slot = slotOf(keyAt(0u));
    if (result.mixed != 0u) {
        if (push.overExpanded == 0u || result.otherCodes != 0u || bitCount(result.clearCodes) != 1) {
            slot = -1;
        } else {
            slot = findLSB(result.clearCodes);
        }
    }
    if (slot < 0) {
        gl_Position = vec4(2.0, 2.0, 0.0, 1.0);
        outBits = uvec4(0u);
        return;
    }
    outBits = push.patterns[slot];
    vec2 corner = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
    gl_Position = vec4(corner * 2.0 - 1.0, 0.0, 1.0);
}
