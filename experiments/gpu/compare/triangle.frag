#version 450

layout(push_constant) uniform FragmentState {
    layout(offset = 48) float gain;
    layout(offset = 52) uint color_op;
} state;

layout(set = 0, binding = 0) uniform sampler2D tex;
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 result;

void main() {
    vec4 color = texture(tex, uv);
    switch (state.color_op) {
        case 0u: break;
        case 1u: color.rgb = color.bgr; break;
        case 2u: color.rgb = 1.0 - color.rgb; break;
    }
    result = vec4(color.rgb * state.gain, color.a);
}
