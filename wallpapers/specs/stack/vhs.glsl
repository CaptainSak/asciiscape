uniform float u_p_tracking_speed, u_p_noise_amt;

vec4 ap_transform(vec2 uv, vec4 data_color, float data_luma) {
    vec2 global_size = u_global_max - u_global_min;
    vec2 gpx = ap_global_px(uv);
    vec2 dir_px = ap_dir_mm(gpx);
    vec2 dir_uv = ap_dir_uv(ap_screen_uv(gpx));
    float track_pos = fract(u_time * u_p_tracking_speed);
    float track_mask = smoothstep(0.05, 0.0, abs((1.0 - dir_uv.y) - track_pos));
    vec3 rgb = data_color.rgb + vec3(track_mask * 0.5);
    float noise = ap_hash(dir_px.x * 10.0 + dir_px.y * 10.0 + u_time * 10.0);
    rgb += vec3((noise - 0.5) * u_p_noise_amt);
    return vec4(rgb, data_luma);   // legacy VHS leaves luma_final untouched
}
