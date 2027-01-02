#version 450

// Nothing, blended by MAX into what a 2:10:10:10 float target holds (xenos_renderer::floor_target).
layout(location = 0) out vec4 o_color;
void main() { o_color = vec4(0.0); }
