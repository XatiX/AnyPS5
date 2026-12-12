#version 450

layout(set = 0, binding = 0, std430) readonly buffer Cmask { uint words[]; } cmask;

layout(push_constant) uniform Push {
    uint base;
    uint width;
    uint height;
    uint blocksPerRow;
    uint slice;
    uint pad0;
    uint pad1;
    uint pad2;
    uvec4 clearBits;
} push;

layout(location = 0) out vec4 outColor;

const uint xMasks[13] = uint[](0x008u, 0x000u, 0x040u, 0x000u, 0x080u, 0x000u, 0x100u, 0x000u, 0x200u, 0x008u, 0x010u, 0x040u, 0x020u);
const uint yMasks[13] = uint[](0x000u, 0x010u, 0x000u, 0x040u, 0x000u, 0x080u, 0x000u, 0x100u, 0x000u, 0x008u, 0x010u, 0x020u, 0x040u);

void main() {
    uvec2 pixel = uvec2(gl_FragCoord.xy);
    if (pixel.x >= push.width || pixel.y >= push.height) discard;
    uint x = pixel.x & ~7u;
    uint y = pixel.y & ~7u;
    uint offset = 0u;
    for (uint bit = 0u; bit < 13u; ++bit) offset |= (uint(bitCount((x & xMasks[bit]) ^ (y & yMasks[bit]))) & 1u) << bit;
    offset ^= ((push.slice & 1u) << 12u) | ((push.slice & 2u) << 10u) | ((push.slice & 4u) << 8u) | ((push.slice & 8u) << 6u);
    uint nibble = ((y / 512u) * push.blocksPerRow + x / 1024u) * 8192u + offset;
    uint byteAddress = push.base + nibble / 2u;
    uint code = (cmask.words[byteAddress / 4u] >> ((byteAddress % 4u) * 8u + (nibble % 2u) * 4u)) & 0xfu;
    if (code != 0u) discard;
    outColor = uintBitsToFloat(push.clearBits);
}
