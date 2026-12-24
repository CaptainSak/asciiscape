uniform float u_p_brightness, u_p_vibrancy, u_p_tint_enabled, u_p_tint_strength;
uniform vec3 u_p_tint_shadow, u_p_tint_high;

vec4 ap_transform(vec2 uv, vec4 data_color, float data_luma) {
    vec3 bright_color = data_color.rgb * u_p_brightness;
    float luma = ap_luma(bright_color);
    vec3 vibrant_color = mix(vec3(luma), bright_color, u_p_vibrancy);
    if (u_p_tint_enabled > 0.5) {
        vec3 tinted = mix(u_p_tint_shadow, u_p_tint_high, luma);
        vibrant_color = mix(vibrant_color, tinted, u_p_tint_strength);
    }
    return vec4(vibrant_color, ap_luma(vibrant_color));
}
