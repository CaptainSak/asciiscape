uniform float u_p_speed, u_p_scale, u_p_blend;

// Transform module: legacy plasma mixes its colour into the layer composite
// before grading, so it returns the mixed rgb and derives luma from it (the
// following grade module recomputes luma from the graded colour in legacy too).
vec4 ap_transform(vec2 uv, vec4 data_color, float data_luma) {
    vec2 gpx = ap_global_px(uv);
    vec2 dir_px = ap_dir_mm(gpx);
    vec2 p = dir_px / 100.0 * u_p_scale;
    float t = u_time * u_p_speed;
    float v = sin(p.x + t) + sin((p.y + t) * 0.7) + sin((p.x + p.y + t) * 0.5)
            + sin(length(p + vec2(sin(t * 0.3), cos(t * 0.4)) * 3.0) + t);
    v *= 0.25;
    float level = 0.5 + 0.5 * sin(v * 3.1416 * 2.0);
    vec3 plasma_col = (0.5 + 0.5 * cos(6.2832 * (v * 0.5 + t * 0.05 + vec3(0.0, 0.33, 0.67))))
                    * (0.3 + 0.8 * level);
    vec3 rgb = mix(data_color.rgb, plasma_col, u_p_blend);
    return vec4(rgb, ap_luma(rgb));
}
