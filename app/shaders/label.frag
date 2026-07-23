#version 450

layout(set = 0, binding = 1) uniform sampler2D glyph_atlas;

layout(location = 0) in vec2 fragment_uv;
layout(location = 1) in vec4 fragment_color;
layout(location = 0) out vec4 out_color;

void main() {
  float coverage = texture(glyph_atlas, fragment_uv).r;
  out_color = vec4(fragment_color.rgb, fragment_color.a * coverage);
}
