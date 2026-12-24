#define AP_RAW_TRANSFORM 1
uniform float u_p_mode, u_p_strength, u_p_threshold;
uniform float u_p_noise_amount, u_p_noise_speed, u_p_reach, u_p_spokes;

// Bloom is a raw transform module: collects light from thresholded highlights
// of its Data input (Source = clean node input, Previous = running buffer) and
// adds it to the previous colour. The kernel never copies unthresholded image
// detail, so high strength produces light rather than a ghost double image.
// No diagonal sweep: noise multiplies the glow intensity in screen space.

// Read a data sample once and return highlighted colour (rgb * mask) plus the
// smoothstepped highlight mask. Outside the monitor contributes nothing.
vec4 ap_bloom_highlight(vec2 uv, float threshold) {
    if (uv.x < 0.0 || uv.x > 1.0 || uv.y < 0.0 || uv.y > 1.0) return vec4(0.0);
    vec2 t = ap_tex(uv);
    vec4 ct = texture2D(u_data_color, t);
    vec4 mt = texture2D(u_data_luma, t);
    vec3 rgb = ap_decode_rgb(ct, mt);
    float l = ap_decode_luma(mt);
    float thr = clamp(threshold, 0.0, 1.0);
    float x = clamp((l - thr) / max(1.0 - thr, 0.0001), 0.0, 1.0);
    float mask = x * x * (3.0 - 2.0 * x);
    if (thr >= 0.9999) mask = step(0.9999, l);
    return vec4(rgb * mask, mask);
}

// Offset in cell uv for a direction (radians) at dist 0..1 of the configured
// reach (reach is a fraction of the average global physical extent).
vec2 ap_bloom_offset(float rad, float dist) {
    vec2 gsize = max(u_global_max - u_global_min, vec2(0.0001));
    float r_mm = dist * clamp(u_p_reach, 0.0, 0.1) * 0.5 * (gsize.x + gsize.y);
    return vec2(cos(rad), sin(rad)) * r_mm / max(u_size, vec2(0.0001));
}

// Smooth two-octave procedural value noise in screen/global space. Frequency
// is tied to the cell grid so features span many cells and cannot alias into
// the cell lattice; it scrolls with time * noise_speed.
float ap_bloom_noise(vec2 suv, float scroll) {
    vec2 gsize = max(u_global_max - u_global_min, vec2(0.0001));
    float aspect = gsize.x / max(gsize.y, 0.0001);
    float freq = clamp(0.35 * min(u_grid.x, u_grid.y), 6.0, 64.0);
    vec2 p = vec2(suv.x * aspect, suv.y) * freq + vec2(0.63, 0.37) * scroll;
    float n = ap_noise2(p);
    n = 0.72 * n + 0.28 * ap_noise2(p * 2.07 + vec2(17.3, 9.1));
    return n;
}

void ap_transform_raw(vec2 uv, vec4 prev_color, float prev_luma,
                      vec4 data_color, float data_luma,
                      out vec4 out_color, out float out_luma) {
    vec3 rgb = prev_color.rgb;
    float luma = prev_luma;
    float strength = clamp(u_p_strength, 0.0, 2.0);
    if (strength > 0.0) {
        float thr = clamp(u_p_threshold, 0.0, 1.0);
        float wsum = 0.0;
        vec4 acc = vec4(0.0);
        if (u_p_mode < 0.5) {
            // Normal: isotropic glow, two rotated 16-direction rings (33 taps).
            float w0 = 0.80;
            acc += ap_bloom_highlight(uv, thr) * w0;
            wsum += w0;
            float wa = 0.58, wb = 0.16;
            for (int i = 0; i < 16; i++) {
                float a = 0.392699082 * float(i);
                acc += ap_bloom_highlight(uv + ap_bloom_offset(a, 0.32), thr) * wa;
                acc += ap_bloom_highlight(uv + ap_bloom_offset(a + 0.196349541, 0.78), thr) * wb;
                wsum += wa + wb;
            }
        } else if (u_p_mode < 2.5) {
            // Horizontal (mode 1) / Vertical (mode 2, perpendicular to the
            // direction axis): long symmetric soft streak.
            float ang = radians(u_direction + (u_p_mode > 1.5 ? 90.0 : 0.0));
            float w0 = 0.45;
            acc += ap_bloom_highlight(uv, thr) * w0;
            wsum += w0;
            for (int i = 0; i < 8; i++) {
                float t = (float(i) + 0.5) / 8.0;
                float w = pow(1.0 - t, 1.35);
                vec2 off = ap_bloom_offset(ang, t);
                acc += ap_bloom_highlight(uv + off, thr) * w;
                acc += ap_bloom_highlight(uv - off, thr) * w;
                wsum += 2.0 * w;
            }
        } else {
            // Radial: multi-spoke star; each spoke gathers with distance falloff.
            float spokes = clamp(floor(u_p_spokes + 0.5), 4.0, 16.0);
            float base_a = radians(u_direction);
            float w0 = 0.35;
            acc += ap_bloom_highlight(uv, thr) * w0;
            wsum += w0;
            // Even spoke counts alternate primary axes and shorter/dimmer
            // diagonal spokes so a 45-degree rotation visibly rotates the star.
            float alt = mod(spokes, 2.0) < 0.5 ? 1.0 : 0.0;
            for (int s = 0; s < 16; s++) {
                if (float(s) >= spokes) break;
                float a = base_a + 6.283185307 * float(s) / spokes;
                float sw = (alt > 0.5 && mod(float(s), 2.0) > 0.5) ? 0.90 : 1.0;
                for (int j = 0; j < 6; j++) {
                    float t = (float(j) + 0.5) / 6.0;
                    float w = pow(1.0 - t, 1.35) * sw;
                    acc += ap_bloom_highlight(uv + ap_bloom_offset(a, t), thr) * w;
                    wsum += w;
                }
            }
        }
        if (wsum > 0.0) {
            vec2 suv = ap_screen_uv(ap_global_px(uv));
            float n = ap_bloom_noise(suv, u_time * u_p_noise_speed);
            float namt = clamp(u_p_noise_amount, 0.0, 1.0);
            float nmod = mix(1.0, 0.25 + 1.5 * n, namt);
            vec3 glow = (acc.rgb / wsum) * (strength * nmod);
            glow = max(glow, vec3(0.0));
            rgb = clamp(prev_color.rgb + glow, 0.0, 1.0);
            luma = clamp(prev_luma + ap_luma(glow), 0.0, 1.0);
        }
    }
    out_color = vec4(rgb, prev_color.a);
    out_luma = luma;
}
