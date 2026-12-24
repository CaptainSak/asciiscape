uniform float u_p_density;

vec4 ap_transform(vec2 uv, vec4 data_color, float data_luma) {
    vec2 dir_px = ap_dir_mm(ap_global_px(uv));
    float scanline = sin(dir_px.y * u_p_density * 0.01);
    vec3 rgb = data_color.rgb * (1.0 - (0.4 * scanline * scanline));
    return vec4(rgb, data_luma);   // legacy CRT leaves luma_final untouched
}
