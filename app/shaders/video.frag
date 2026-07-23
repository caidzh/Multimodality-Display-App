#version 450

layout(set = 0, binding = 0) uniform sampler2D primary_frame;

layout(location = 0) in vec2 fragment_uv;
layout(location = 0) out vec4 out_color;

void main() {
  out_color = texture(primary_frame, fragment_uv);
}
