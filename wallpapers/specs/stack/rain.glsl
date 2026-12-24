#define AP_RAW_CONTRIBUTION 1
uniform float u_p_speed, u_p_amount, u_p_blend, u_p_len, u_p_speed_var, u_p_glow;
uniform float u_p_width, u_p_gap, u_p_rain_only, u_p_highlight_enabled, u_p_highlight_thresh, u_p_highlight_boost;
uniform vec3 u_p_color;

float rain_hash(float n) { return fract(sin(n) * 43758.5453123); }

// Fade each drop in/out over this fraction of its fall phase so the
// wrap from bottom to top happens at zero intensity (smooth head/tail/glow,
// no pop). Amplitude is normalized by 1/(1-RAIN_FADE) so time-averaged
// density matches the pre-fade rain.
const float RAIN_FADE = 0.05;

// Raw contribution: owns Amount so both the normal contribution formula and
// legacy rain_only (underlying colour and luma zeroed, rain drawn on black)
// are exact.
void ap_contribution_raw(vec2 uv, vec4 prev_color, float prev_luma,
                         vec4 data_color, float data_luma,
                         out vec4 out_color, out float out_luma) {
    vec2 global_size = max(u_global_max - u_global_min, vec2(0.0001));
    vec2 global_px = uv * u_size + u_monitor_pos;
    vec2 global_center = u_global_min + global_size * 0.5;
    float ang = radians(u_direction);
    float cosA = cos(ang), sinA = sin(ang);
    // One isotropic rotated-mm frame for columns and drop position.
    vec2 dir_mm = ap_dir_mm(global_px);
    vec2 rot_rel = dir_mm - global_center;
    vec2 rot_ext = ap_dir_extent();
    float drop_y = 0.5 + rot_rel.y / max(2.0 * rot_ext.y, 0.0001);
    float rot_h_mm = 2.0 * rot_ext.y;

    float cell_w_mm = u_size.x / max(1.0, u_grid.x);
    float cell_h_mm = u_size.y / max(1.0, u_grid.y);
    float rot_cell_w_mm = abs(sinA) * cell_h_mm + abs(cosA) * cell_w_mm;
    float actual_gap_mm = rot_cell_w_mm * max(0.1, u_p_gap);
    float actual_width_mm = rot_cell_w_mm * clamp(u_p_width, 0.01, 1.0);

    float col = floor(dir_mm.x / actual_gap_mm);
    float col_frac = fract(dir_mm.x / actual_gap_mm);
    float dist_mm = abs(col_frac - 0.5) * actual_gap_mm;
    float half_width = actual_width_mm * 0.5;
    float col_mask = 1.0 - smoothstep(half_width - 0.01, half_width + 0.01, dist_mm);

    // Unconditional clamp to the 8-drop limit (manifest max 8.0).
    float amount_clamped = min(u_p_amount, 8.0);
    float density = clamp(amount_clamped, 0.0, 1.0);
    float col_active = step(1.0 - density, rain_hash(col * 7.0));
    int max_drops = 1;
    if (amount_clamped > 1.0) max_drops = int(amount_clamped);

    float rain_effect = 0.0;
    float glow_mask = 0.0;
    for (int i = 0; i < 8; i++) {
        if (i >= max_drops) break;
        float drop_hash1 = rain_hash(col * 13.0 + float(i) * 17.0);
        float drop_hash2 = rain_hash(col * 7.0 + float(i) * 3.0);
        float speed = drop_hash2 * u_p_speed_var + 0.5;
        float fall_pos = fract(u_time * speed * u_p_speed + drop_hash1);
        // Smooth fade-in at the start and fade-out at the end of the fall phase;
        // exactly 0 at the wrap (fall_pos 0/1) so there is no pop; amplitude
        // normalized to keep the time-averaged density unchanged.
        float env = smoothstep(0.0, RAIN_FADE, fall_pos) *
                    (1.0 - smoothstep(1.0 - RAIN_FADE, 1.0, fall_pos));
        env *= 1.0 / (1.0 - RAIN_FADE);
        float diff_mm = (fall_pos - drop_y) * rot_h_mm;
        float head = smoothstep(15.0, 0.0, abs(diff_mm));
        float tail = smoothstep(u_p_len * 500.0, 0.0, diff_mm) * step(0.0, diff_mm);
        rain_effect = max(rain_effect, max(head, tail * 0.5) * env);
        glow_mask = max(glow_mask, smoothstep(u_p_len * 500.0 * 1.5 + u_p_glow * 100.0, 0.0, abs(diff_mm)) * env);
    }
    rain_effect *= col_active * col_mask;
    float rain_bloom = glow_mask * col_active * col_mask * u_p_glow;
    float blend = max(rain_effect * u_p_blend, rain_bloom);
    vec3 final_rain_color = u_p_color;
    if (u_p_highlight_enabled > 0.5) {
        float img_luma = ap_luma(data_color.rgb);
        float highlight = smoothstep(u_p_highlight_thresh, 1.0, img_luma);
        final_rain_color = mix(u_p_color, data_color.rgb * u_p_highlight_boost, highlight);
    }
    vec3 target = final_rain_color * (1.0 + rain_bloom * 0.5);
    float amt = clamp(u_amount, 0.0, 1.0);
    if (u_p_rain_only > 0.5) {
        // Legacy rain_only: zero the underlying colour and luma, then draw the
        // rain over black. Amount blends the whole replacement with Previous.
        vec3 rgb = mix(prev_color.rgb, target * blend, amt);
        float cov = mix(prev_color.a, max(prev_color.a, clamp(blend, 0.0, 1.0)), amt);
        out_color = vec4(rgb, cov);
        out_luma = mix(prev_luma, clamp(blend, 0.0, 1.0), amt);
    } else {
        float k = blend * amt;
        vec3 blended = ap_blend_mode(prev_color.rgb, target, u_blend);
        out_color = vec4(mix(prev_color.rgb, blended, k), max(prev_color.a, clamp(k, 0.0, 1.0)));
        out_luma = max(prev_luma, k);
    }
}
