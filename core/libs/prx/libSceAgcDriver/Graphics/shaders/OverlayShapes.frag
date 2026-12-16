#version 450

layout(location = 0) in vec2 local;
layout(location = 1) flat in vec2 size;
layout(location = 2) flat in vec4 shape;
layout(location = 3) flat in uint paletteIndex;
layout(location = 4) flat in uint shapeKind;
layout(set = 0, binding = 0) uniform sampler2D atlas;
layout(set = 0, binding = 1) uniform Palette {
    vec4 colors[16];
} palette;
layout(location = 0) out vec4 color;

const float TwoPi = 6.283185307179586;

float roundRectDistance() {
    vec2 q = abs(local - size * 0.5) - (size * 0.5 - shape.x);
    return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - shape.x;
}

float arcDistance() {
    vec2 offset = local - size * 0.5;
    float radius = length(offset);
    float ring = max(radius - shape.x, shape.x - shape.y - radius);
    float angle = mod(atan(offset.y, offset.x) - shape.z, TwoPi);
    if (angle <= shape.w) return ring;
    return max(ring, min(angle - shape.w, TwoPi - angle) * radius);
}

// The atlas holds 16 levels of half a texel each, with level 8 on the outline.
float glyphDistance() {
    vec2 texel = shape.xy + local / size * shape.zw;
    float level = textureLod(atlas, texel / vec2(textureSize(atlas, 0)), 0.0).r * 15.0;
    return (8.0 - level) * 0.5 * size.x / shape.z;
}

void main() {
    float coverage = 1.0;
    if (shapeKind == 1u) coverage = clamp(0.5 - roundRectDistance(), 0.0, 1.0);
    else if (shapeKind == 2u) coverage = clamp(0.5 - arcDistance(), 0.0, 1.0);
    else if (shapeKind >= 3u) coverage = clamp(0.5 - glyphDistance(), 0.0, 1.0);
    vec4 base = palette.colors[min(paletteIndex, 15u)];
    color = vec4(base.rgb, base.a * coverage);
}
