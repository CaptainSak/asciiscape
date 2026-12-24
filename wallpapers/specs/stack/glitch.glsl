uniform float u_p_frequency, u_p_intensity;

vec4 ap_transform(vec2 uv, vec4 data_color, float data_luma) {
    vec2 dir_px = ap_dir_mm(ap_global_px(uv));
    float row = floor(dir_px.y / 20.0);
    float n = ap_noise2(vec2(row, u_time * u_p_frequency));
    vec3 rgb = data_color.rgb;
    float luma = data_luma;
    if (n > 0.85) {
        rgb.r = mix(rgb.r, rgb.b, 0.8);
        luma = data_luma + u_p_intensity;
    }
    return vec4(rgb, luma);
}
