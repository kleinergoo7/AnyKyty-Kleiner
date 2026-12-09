#version 450
layout(location = 0) out vec2 v_uv;
void main() {
    uint i = gl_VertexIndex;
    vec2 p = vec2(i == 1u ? 3.0 : -1.0, i == 2u ? 3.0 : -1.0);
    v_uv = p * 0.5 + 0.5;
    gl_Position = vec4(p, 0.0, 1.0);
}
