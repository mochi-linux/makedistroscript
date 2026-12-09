#version 300 es
/*
 * MochiOS Compositor — Dual-Kawase Frosted Backdrop Blur Shader (GPLv3)
 * u_pass_mode == 0 : Downsample pass (5-tap Kawase kernel)
 * u_pass_mode == 1 : Upsample pass   (8-tap tent-weighted Kawase kernel)
 */
precision highp float;

in vec2 v_uv;

uniform sampler2D u_source;
uniform vec2 u_texel_size;
uniform float u_offset;
uniform int u_pass_mode;

out vec4 fragColor;

void main() {
    vec2 hp = u_texel_size * (u_offset + 0.5);

    if (u_pass_mode == 0) {
        /* Dual-Kawase downsample */
        vec4 sum = texture(u_source, v_uv) * 4.0;
        sum += texture(u_source, v_uv + vec2(-hp.x, -hp.y));
        sum += texture(u_source, v_uv + vec2( hp.x, -hp.y));
        sum += texture(u_source, v_uv + vec2(-hp.x,  hp.y));
        sum += texture(u_source, v_uv + vec2( hp.x,  hp.y));
        fragColor = sum / 8.0;
    } else {
        /* Dual-Kawase upsample */
        vec4 sum = vec4(0.0);
        sum += texture(u_source, v_uv + vec2(-hp.x * 2.0,  0.0));
        sum += texture(u_source, v_uv + vec2(-hp.x,        hp.y)) * 2.0;
        sum += texture(u_source, v_uv + vec2( 0.0,         hp.y * 2.0));
        sum += texture(u_source, v_uv + vec2( hp.x,        hp.y)) * 2.0;
        sum += texture(u_source, v_uv + vec2( hp.x * 2.0,  0.0));
        sum += texture(u_source, v_uv + vec2( hp.x,       -hp.y)) * 2.0;
        sum += texture(u_source, v_uv + vec2( 0.0,        -hp.y * 2.0));
        sum += texture(u_source, v_uv + vec2(-hp.x,       -hp.y)) * 2.0;
        fragColor = sum / 12.0;
    }
}
