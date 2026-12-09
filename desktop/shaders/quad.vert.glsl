#version 300 es
/*
 * MochiOS Compositor — Fullscreen / Surface Quad Vertex Shader (GPLv3)
 * Drives wallpaper, Dual-Kawase blur passes, and refractive liquid glass panels.
 */
precision highp float;

layout(location = 0) in vec2 a_pos;
layout(location = 1) in vec2 a_uv;

uniform vec2 u_resolution;

out vec2 v_uv;
out vec2 v_frag_px;

void main() {
    v_uv = a_uv;
    v_frag_px = a_uv * u_resolution;
    gl_Position = vec4(a_pos, 0.0, 1.0);
}
