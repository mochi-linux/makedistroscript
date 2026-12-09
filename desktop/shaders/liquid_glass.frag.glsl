#version 300 es
/*
 * MochiOS Compositor — Refractive Liquid Glass Fragment Shader (GPLv3)
 *
 * Clean-room optical glass shader combining:
 *   1. Analytical rounded-box SDF with subpixel edge anti-aliasing
 *   2. Snell-like curved-bevel UV refraction along SDF surface normals
 *   3. Subtle RGB chromatic dispersion across the curved glass bevel
 *   4. Directional Fresnel specular rim highlight + crisp inner luminous hairline
 *   5. Fine etched-glass micro-grain to eliminate color banding
 *
 * Runtime uniform defaults parsed by /usr/bin/mochi-desktop:
 * @uniform u_bevel_px 13.0
 * @uniform u_refract_strength 9.5
 * @uniform u_dispersion 2.4
 * @uniform u_specular 0.34
 * @uniform u_frost_grain 0.018
 * @uniform u_tint_scale 0.88
 */
precision highp float;

in vec2 v_uv;
in vec2 v_frag_px;

uniform sampler2D u_backdrop_sharp;
uniform sampler2D u_backdrop_blur;
uniform vec2 u_resolution;
uniform vec4 u_rect;             /* x, y, width, height in pixels */
uniform float u_radius;          /* corner radius in pixels */
uniform vec4 u_tint;             /* RGBA glass tint */
uniform float u_bevel_px;        /* curved rim width in pixels */
uniform float u_refract_strength;/* UV displacement in pixels at rim */
uniform float u_dispersion;      /* chromatic RGB split in pixels */
uniform float u_specular;        /* Fresnel specular highlight intensity */
uniform float u_frost_grain;     /* subtle frosted glass noise amplitude */

out vec4 fragColor;

float sdRoundedBox(vec2 p, vec2 b, float r) {
    vec2 q = abs(p) - b + vec2(r);
    return min(max(q.x, q.y), 0.0) + length(max(q, 0.0)) - r;
}

vec2 sdRoundedBoxNormal(vec2 p, vec2 b, float r) {
    const float eps = 0.75;
    float dx = sdRoundedBox(p + vec2(eps, 0.0), b, r) - sdRoundedBox(p - vec2(eps, 0.0), b, r);
    float dy = sdRoundedBox(p + vec2(0.0, eps), b, r) - sdRoundedBox(p - vec2(0.0, eps), b, r);
    vec2 g = vec2(dx, dy);
    float len = length(g);
    return (len > 1e-4) ? (g / len) : vec2(0.0, -1.0);
}

float hash12(vec2 p) {
    vec3 p3 = fract(vec3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return fract((p3.x + p3.y) * p3.z);
}

void main() {
    vec2 center = u_rect.xy + u_rect.zw * 0.5;
    vec2 half_ext = u_rect.zw * 0.5;
    vec2 local_p = v_frag_px - center;

    float d = sdRoundedBox(local_p, half_ext, u_radius);

    /* Soft analytical exterior drop shadow */
    if (d > 0.75) {
        vec2 shadow_p = local_p - vec2(0.0, 5.0);
        float sd = sdRoundedBox(shadow_p, half_ext + vec2(2.0), u_radius + 2.0);
        float sh = exp(-max(sd, 0.0) * 0.14) * 0.34;
        if (sh < 0.004) discard;
        fragColor = vec4(0.02, 0.01, 0.04, sh);
        return;
    }

    float coverage = clamp(0.5 - d, 0.0, 1.0);
    float inner_dist = max(-d, 0.0);

    /* Curved glass bevel profile: 1.0 at outer rim, decaying smoothly to 0.0 inside */
    float bevel_t = clamp(1.0 - inner_dist / max(u_bevel_px, 1.0), 0.0, 1.0);
    float lens = bevel_t * bevel_t;
    vec2 normal = sdRoundedBoxNormal(local_p, half_ext, u_radius);

    /* Optical edge refraction + subtle RGB chromatic dispersion along bevel */
    vec2 base_uv = v_frag_px / u_resolution;
    vec2 refract_px = -normal * (lens * u_refract_strength);
    vec2 disp_px = -normal * (lens * u_dispersion);

    vec2 uv_r = clamp(base_uv + (refract_px + disp_px) / u_resolution, 0.001, 0.999);
    vec2 uv_g = clamp(base_uv + refract_px / u_resolution, 0.001, 0.999);
    vec2 uv_b = clamp(base_uv + (refract_px - disp_px) / u_resolution, 0.001, 0.999);

    vec3 blurred_rgb = vec3(
        texture(u_backdrop_blur, uv_r).r,
        texture(u_backdrop_blur, uv_g).g,
        texture(u_backdrop_blur, uv_b).b
    );
    vec3 sharp_rgb = vec3(
        texture(u_backdrop_sharp, uv_r).r,
        texture(u_backdrop_sharp, uv_g).g,
        texture(u_backdrop_sharp, uv_b).b
    );

    /* Slight clarity lift at refracted bevel rim (authentic thick-glass optics) */
    vec3 refracted = mix(blurred_rgb, sharp_rgb, lens * 0.38);

    /* Blend satin liquid-glass tint */
    vec3 glass = mix(refracted, u_tint.rgb, u_tint.a);

    /* Directional studio Fresnel specular highlight (top-left grazing + bottom-right subtle bounce) */
    vec2 light_dir = normalize(vec2(-0.55, -0.84));
    float ndotl = max(dot(normal, light_dir), 0.0);
    float bounce = max(dot(normal, -light_dir), 0.0) * 0.35;
    float fresnel = pow(bevel_t, 2.4) * (0.35 + 0.65 * (ndotl + bounce));
    glass += vec3(1.0, 0.90, 0.96) * (fresnel * u_specular);

    /* Crisp 1.5px inner luminous glass hairline */
    float hairline = smoothstep(2.0, 0.4, inner_dist);
    vec3 rim_col = mix(vec3(0.98, 0.66, 0.79), vec3(1.0, 0.97, 0.99), ndotl);
    glass += rim_col * (hairline * (0.20 + 0.24 * ndotl));

    /* Subtle tactile frosted micro-grain */
    float grain = (hash12(v_frag_px) - 0.5) * u_frost_grain;
    glass = clamp(glass + vec3(grain), 0.0, 1.0);

    fragColor = vec4(glass, coverage);
}
