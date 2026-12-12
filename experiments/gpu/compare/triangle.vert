#version 450

layout(push_constant) uniform VertexState {
    vec4 vertices[3];
} state;

layout(location = 0) out vec2 uv;

void main() {
    vec4 v = state.vertices[gl_VertexIndex];
    // Vulkan's positive-height viewport maps clip Y = -1 to the top row.
    gl_Position = vec4(v.x, -v.y, 0.0, 1.0);
    uv = v.zw;
}
