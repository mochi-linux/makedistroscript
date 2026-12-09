#version 300 es
/*
 * MochiOS Compositor — Twilight Sakura Procedural Wallpaper Shader (GPLv3)
 * Renders dusk silk gradient, ambient sakura/lavender/teal orbs, silk wave ribbon,
 * and triangular-PDF dither to prevent 8-bit gradient banding.
 */
precision highp float;

in vec2 v_uv;
in vec2 v_frag_px;

uniform vec2 u_resolution;
uniform float u_time;

out vec4 fragColor;

float hash12(vec2 p) {
    vec3 p3 = fract(vec3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return fract((p3.x + p3.y) * p3.z);
}

void main() {
    vec2 uv = v_uv;
    float nx = uv.x;
    float ny = uv.y;

    /* Base dusk silk gradient: midnight indigo -> warm plum -> twilight rose */
    vec3 col;
    col.r = (18.0 + 34.0 * ny + 18.0 * sin(nx * 3.14159265) * (1.0 - ny * 0.4)) / 255.0;
    col.g = (14.0 + 19.0 * ny + 12.0 * (1.0 - nx) * ny) / 255.0;
    col.b = (32.0 + 36.0 * (1.0 - ny * 0.5) + 22.0 * nx * (1.0 - ny)) / 255.0;

    float drift = sin(u_time * 0.25) * 0.015;

    /* Ambient sakura orb (upper-right) */
    vec2 d1 = vec2(nx - (0.78 + drift), ny - 0.26);
    float orb1 = exp(-(d1.x * d1.x * 7.5 + d1.y * d1.y * 12.0));
    col += orb1 * vec3(158.0, 74.0, 118.0) / 255.0;

    /* Lavender mist glow (lower-left) */
    vec2 d2 = vec2(nx - (0.22 - drift), ny - 0.72);
    float orb2 = exp(-(d2.x * d2.x * 6.0 + d2.y * d2.y * 10.0));
    col += orb2 * vec3(74.0, 56.0, 132.0) / 255.0;

    /* Soft mint-teal horizon glow (bottom-right) */
    vec2 d3 = vec2(nx - 0.68, ny - 0.85);
    float orb3 = exp(-(d3.x * d3.x * 8.0 + d3.y * d3.y * 16.0));
    col += orb3 * vec3(24.0, 68.0, 76.0) / 255.0;

    /* Flowing silk wave ribbon */
    float wave = sin(nx * 5.2 + ny * 2.1 + u_time * 0.35) * 0.5 + 0.5;
    float dy_band = ny - (0.48 + 0.10 * sin(nx * 4.0 + u_time * 0.2));
    float band = exp(-(dy_band * dy_band) * 90.0);
    col += band * wave * vec3(44.0, 24.0, 40.0) / 255.0;

    /* Subtle triangular-PDF dither to remove 8-bit banding */
    float n = hash12(v_frag_px) + hash12(v_frag_px + vec2(17.0, 31.0)) - 1.0;
    col = clamp(col + n * (1.2 / 255.0), 0.0, 1.0);

    fragColor = vec4(col, 1.0);
}
