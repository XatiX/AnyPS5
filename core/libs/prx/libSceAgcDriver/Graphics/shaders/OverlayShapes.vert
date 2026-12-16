#version 450

layout(location = 0) in vec4 area;
layout(location = 1) in vec4 params;
layout(location = 2) in uint color;
layout(location = 3) in uint kind;
layout(push_constant) uniform Target {
    vec2 extent;
} target;
layout(location = 0) out vec2 local;
layout(location = 1) flat out vec2 size;
layout(location = 2) flat out vec4 shape;
layout(location = 3) flat out uint paletteIndex;
layout(location = 4) flat out uint shapeKind;

void main() {
    vec2 corner = vec2(float(gl_VertexIndex & 1), float((gl_VertexIndex >> 1) & 1));
    float margin = kind == 1u || kind == 2u ? 1.0 : 0.0;
    local = corner * (area.zw + 2.0 * margin) - margin;
    gl_Position = vec4((area.xy + local) / target.extent * 2.0 - 1.0, 0.0, 1.0);
    size = area.zw;
    shape = params;
    paletteIndex = color;
    shapeKind = kind;
}
