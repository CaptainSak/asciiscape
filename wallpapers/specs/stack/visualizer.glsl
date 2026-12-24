#define AP_RAW_TRANSFORM 1
uniform float u_p_gain, u_p_streak, u_p_chroma, u_p_depth, u_p_hue_shift;
uniform float u_p_spectrum, u_p_threshold, u_p_trail;
uniform float u_p_layout;
uniform float u_p_rgb_spread, u_p_clean_fade, u_p_dynamic_saturation, u_p_base_brightness;
uniform vec3 u_p_bass_color, u_p_mid_color, u_p_treble_color;

// Audio Visualizer.
// Contracts:
// - whole-frame capped chromatic aberration (CA_MAX_CELLS 2.5, treble*chroma
//   offset, R -off / G centre / B +off, radial lens 0.75..1, gain>1 never
//   increases offsets); additive bounded spectral waves (0.32 s wave travel,
//   trail afterimage, 24 taps/side, WAVE_EMISSION 0.75, clamping, coverage);
// - luma-preserving whole-node YCbCr chroma palette grade, dynamic brightness
//   d (80/400 ms envelope, 4 s min/max window, 0.5 neutral), occupancy and
//   dynamics calibration, silence / zero-param exact pass-through.
// - Presence envelope P = clamp(u_audio_presence): drives palette
//   weight clamp(hue_shift/2)*clamp(P*gain_amp), dynamic brightness
//   mix(1,base_brightness,P) * (1 + depth*(d-0.5)*P) (base brightness fades
//   with P so the grade joins the pass-through smoothly), and the active path
//   (returns exact pass-through when P = 0 and history is inactive). Waves/CA
//   emission math is unchanged (not multiplied by P).
// Parameter notes:
// - highlight anchor removed (no background highlight tint path); threshold
//   still gates the wave source luma mask; softness/reach are internal
//   constants WAVE_SOFTNESS=0.2 and WAVE_REACH=2.0.
// - Palette built in YCbCr chroma space from three user colour stops
//   (bass_color, mid_color, treble_color): the band-share spatial field picks
//   bass/mid/treble regions through a smooth coordinate x=smoothstep(tband
//   field), interpolating bass->mid->treble linearly in chroma space; mid
//   share M blends toward mid_color; dominant side gets larger area (share
//   boundary + ppp split narrowing) and (gated by stop spread) higher
//   vividness. Equal stops produce a uniform chroma field regardless of band
//   shares (spread_gate gates the dominance modulation only; RGB expansion
//   stays independent so equal stops + rgb_spread 1 still rainbows).
// - Spectrum Layout enum: 0 = mirrored bass edges, 1 = mirrored treble
//   edges, 2 = linear bass left, 3 = linear bass right (maps the node
//   spectrum coordinate tband exactly like the old mirror/side pairs).
// - Reaction controls: rgb_spread multiplies the automatic rainbow weight
//   rw; clean_fade interpolates occupancy vividness curve <-> 1 before
//   dynamics; dynamic_saturation interpolates dynamics->vividness multiplier
//   <-> 1; dynamics push follows the same saturation independence.
// - base_brightness (0.5..1.5) multiplies the dynamic brightness:
//   bright = base_brightness * (1 + depth*(d-0.5)); hue-preserving soft
//   shoulder handles up to 2.25x, luma-preserving grade handles the rest.
// Clamps/guards: all samples/intermediates 0..1, divisions guarded, final
// RGB/luma clamped, coverage = destination Previous coverage.

const int STREAK_TAPS = 24;              // per side (0.75 cells spacing at max range)
const float WAVE_TRAVEL_SECONDS = 0.32;  // fixed wave travel time across full range
const float CA_MAX_CELLS = 2.5;          // whole-frame CA offset cap (cells)
const float WAVE_EMISSION = 0.75;        // bounded additive wave/streak light
const float TAU = 6.28318530718;

float ap_viz_tanh(float x) {
    float ax = clamp(abs(x), 0.0, 12.0);
    float e = exp(-2.0 * ax);
    float y = (1.0 - e) / (1.0 + e);
    return x < 0.0 ? -y : y;
}

float ap_viz_soft(float l, float thr, float soft) {
    float s = max(soft, 0.001);
    float x = clamp((l - thr) / s, 0.0, 1.0);
    return x * x * (3.0 - 2.0 * x);
}

// Rec.601 luma-preserving chroma space: rgb = Y*(1,1,1) + Cb*(0,-.344,1.772)
// + Cr*(1.402,-.714,0). Chroma-only changes keep Y exact.
vec2 ap_viz_chroma(vec3 c) {
    float y = ap_luma(c);
    return vec2((c.b - y) / 1.772, (c.r - y) / 1.402);
}

vec3 ap_viz_from_ycc(float y, vec2 ch) {
    return vec3(y + 1.402 * ch.y,
                y - 0.344136 * ch.x - 0.714136 * ch.y,
                y + 1.772 * ch.x);
}

vec3 ap_viz_fit_chroma(float y, vec2 ch) {
    vec3 rgb = ap_viz_from_ycc(y, ch);
    float mx = max(max(rgb.r, rgb.g), rgb.b);
    float mn = min(min(rgb.r, rgb.g), rgb.b);
    float s = 1.0;
    if (mx > 1.0 && mx > y) s = min(s, (1.0 - y) / max(mx - y, 0.0001));
    if (mn < 0.0 && mn < y) s = min(s, y / max(y - mn, 0.0001));
    return clamp(ap_viz_from_ycc(y, ch * clamp(s, 0.0, 1.0)), 0.0, 1.0);
}

// ---- palette / reactions / brightness -------------------------------------
const float VIVID_MIN = 0.16;        // floor: quiet/sparse keeps visible hue
const float OCC_CURVE_LO = 0.15;     // occupancy vividness curve start
const float OCC_CURVE_HI = 0.48;     // occupancy vividness curve end (rich)
const float RGB_LO = 0.34;           // continuous RGB expansion start
const float RGB_HI = 0.95;           // continuous RGB expansion end
const float DYN_VIVID_MIN = 0.45;    // ppp vividness multiplier floor
const float DYN_SPLIT_MAX = 1.90;    // ppp warm/cold split narrowing
const float PAL_W = 0.32;            // warm/cold spatial transition softness
const float CHROMA_PUSH = 1.30;      // extra chroma push toward gamut at fff
const float BRIGHT_KNEE = 0.80;      // soft shoulder start for >1.0x brightness
const float WAVE_SOFTNESS = 0.2;     // fixed wave mask softness (old param 0.2)
const float WAVE_REACH = 2.0;        // fixed wave length factor (old param 2.0)

// HSV (h in turns 0..1, s 0..1, v 0..1) -> RGB; max channel = v, no clipping.
vec3 ap_viz_hsv(float h, float s, float v) {
    vec3 p = abs(fract(vec3(h) + vec3(0.0, 2.0 / 3.0, 1.0 / 3.0)) * 6.0 - 3.0);
    return v * mix(vec3(1.0), clamp(p - 1.0, 0.0, 1.0), s);
}

// Whole-node spectral palette chroma vector. s_axis is the
// node-relative spectrum coordinate (0 = bass end, 1 = treble end, already
// mapped by the Spectrum Layout). occ, B, M, T, dyn come from the engine's
// smoothed band-map / dynamics scalars.
vec2 ap_viz_palette_chroma(float s_axis, float occ, float B, float M, float T,
                           float dyn) {
    float s = clamp(s_axis, 0.0, 1.0);
    float occ_w = clamp(occ, 0.0, 1.0);
    float dv = clamp(dyn, 0.0, 1.0);
    float ds_ctl = clamp(u_p_dynamic_saturation, 0.0, 1.0);
    // When dynamic_saturation is 0, dynamics no longer modulates palette
    // richness/narrowing/rainbow (neutral 0.5 used), so saturation is flat
    // across loudness; 1 = full dynamics-driven behaviour.
    float dv_pal = mix(0.5, dv, ds_ctl);
    // Colour stops in YCbCr chroma space.
    vec2 CB = ap_viz_chroma(clamp(u_p_bass_color, 0.0, 1.0));
    vec2 CM = ap_viz_chroma(clamp(u_p_mid_color, 0.0, 1.0));
    vec2 CT = ap_viz_chroma(clamp(u_p_treble_color, 0.0, 1.0));
    float stop_spread = max(max(length(CB - CM), length(CM - CT)), length(CB - CT));
    float spread_gate = smoothstep(0.0, 0.04, stop_spread);
    // Reaction controls: clean_fade scales the occupancy fade, dynamics
    // saturation scales the loudness->vividness multiplier and chroma push.
    float v_occ_cal = VIVID_MIN + (1.0 - VIVID_MIN) *
                      smoothstep(OCC_CURVE_LO, OCC_CURVE_HI, occ_w);
    float v_occ = mix(1.0, v_occ_cal, clamp(u_p_clean_fade, 0.0, 1.0));
    float dyn_vivid_cal = mix(DYN_VIVID_MIN, 1.0, smoothstep(0.0, 0.55, dv));
    float dyn_mult = mix(1.0, dyn_vivid_cal, ds_ctl);
    float vivid = clamp(v_occ * dyn_mult, VIVID_MIN, 1.0);
    // Band-share spatial field: warm/bass vs cold/treble split from B/T
    // shares, ppp split narrowing, dominant side gets more area.
    float bsh = max(B, 0.0), msh = max(M, 0.0), tsh = max(T, 0.0);
    float tot = bsh + tsh;
    float t = tot > 0.0001 ? clamp(tsh / tot, 0.0, 1.0) : 0.0;
    float split_mul = mix(DYN_SPLIT_MAX, 1.0, smoothstep(0.0, 0.50, dv_pal));
    float t_eff = clamp(0.5 + (t - 0.5) * split_mul, 0.0, 1.0);
    float bpos = 1.0 + 0.5 * PAL_W - t_eff * (1.0 + PAL_W);
    float c = 0.5 + 0.5 * ap_viz_tanh((s - bpos) / PAL_W);
    // Spectral stop coordinate x in 0..1: bass 0 -> mid 0.5 -> treble 1.
    // smoothstep spreads the pure-bass/treble regions toward their own stop
    // (c 0..0.27 -> x 0..0.18; c 0.73..1 -> x 0.82..1), mixtures traverse all.
    float x = c * c * (3.0 - 2.0 * c);
    vec2 ch_stop;
    if (x <= 0.5) ch_stop = mix(CB, CM, x * 2.0);
    else ch_stop = mix(CM, CT, (x - 0.5) * 2.0);
    // Dominant side vividness priority (only when the stops differ, so equal
    // stops stay spatially uniform).
    float d_bt = tot > 0.0001 ? clamp((bsh - tsh) / tot, -1.0, 1.0) : 0.0;
    float dd = smoothstep(0.0, 0.55, dv_pal);
    float base_dom = mix(0.65, 0.82, dd);
    float bias_dom = mix(0.30, 0.18, dd);
    float dom = mix(base_dom + bias_dom * d_bt, base_dom - bias_dom * d_bt,
                    smoothstep(0.35, 0.65, c));
    ch_stop *= mix(1.0, dom, spread_gate);
    // Mid share blends toward mid_color in chroma space (pure mid -> mid stop).
    ch_stop = mix(ch_stop, CM, clamp(msh, 0.0, 1.0));
    ch_stop *= vivid;
    // Continuous RGB breadth expansion over a wide occupancy range, gated by
    // dynamics and by rgb_spread (0 = stops only, 1 = calibrated expansion).
    // Independent of stop spread: spread_gate only keeps equal stops spatially
    // uniform in saturation, it must not disable RGB expansion.
    float breadth = smoothstep(RGB_LO, RGB_HI, occ_w);
    float rgb_gate = smoothstep(0.05, 0.50, dv_pal);
    float rw = clamp(breadth * rgb_gate * clamp(u_p_rgb_spread, 0.0, 1.0), 0.0, 1.0);
    vec2 ch_rain = ap_viz_chroma(ap_viz_hsv(fract(s), 1.0, 1.0));
    return mix(ch_stop, ch_rain, rw);
}

// Luma-preserving YCbCr chroma grade: palette chroma vector is
// gamut-fitted at the base pixel's exact luma with dynamics push toward the
// gamut limit; hue never rotates, luma preserved exactly at weight 1, blended
// with base by weight w.
vec3 ap_viz_palette_grade(vec3 base, float s_axis, float occ, float B, float M,
                          float T, float dyn, float w) {
    if (w <= 0.0) return clamp(base, 0.0, 1.0);
    vec2 ch = ap_viz_palette_chroma(s_axis, occ, B, M, T, dyn);
    float v_occ_cal = VIVID_MIN + (1.0 - VIVID_MIN) *
                      smoothstep(OCC_CURVE_LO, OCC_CURVE_HI, clamp(occ, 0.0, 1.0));
    float v_occ = mix(1.0, v_occ_cal, clamp(u_p_clean_fade, 0.0, 1.0));
    float dyn_sat = mix(0.5, clamp(dyn, 0.0, 1.0), clamp(u_p_dynamic_saturation, 0.0, 1.0));
    float push = 1.0 + CHROMA_PUSH * dyn_sat * v_occ;
    float l = clamp(ap_luma(base), 0.0, 1.0);
    vec3 graded = ap_viz_fit_chroma(l, ch * push);
    return clamp(mix(clamp(base, 0.0, 1.0), graded, clamp(w, 0.0, 1.0)), 0.0, 1.0);
}

// Soft luma shoulder for brightness above 1.0x: identity up to BRIGHT_KNEE,
// rational roll-off above it, asymptote 1.0 (monotonic, continuous slope).
float ap_viz_shoulder(float x) {
    if (x <= BRIGHT_KNEE) return x;
    float t = (x - BRIGHT_KNEE) / (1.0 - BRIGHT_KNEE);
    return BRIGHT_KNEE + (1.0 - BRIGHT_KNEE) * (t / (1.0 + t));
}

// Dynamic brightness. mul <= 1 is a straight exposure scale; mul > 1
// maps luma through the soft shoulder and scales chroma with luma then
// gamut-fits -> hue preserved, no channel-clip white blowout, detail/contrast
// kept below the knee.
vec3 ap_viz_brightness(vec3 rgb, float mul) {
    if (mul <= 0.0) return vec3(0.0);
    if (mul <= 1.0) return clamp(rgb * mul, 0.0, 1.0);
    float l = clamp(ap_luma(rgb), 0.0, 1.0);
    if (l <= 1e-5) return rgb;
    float lt = ap_viz_shoulder(l * mul);
    vec2 ch = ap_viz_chroma(rgb) * (lt / l);
    return ap_viz_fit_chroma(lt, ch);
}

void ap_transform_raw(vec2 uv, vec4 prev_color, float prev_luma,
                      vec4 data_color, float data_luma,
                      out vec4 out_color, out float out_luma) {
    out_color = prev_color;
    out_luma = prev_luma;

    float gain = clamp(u_p_gain, 0.0, 2.0);
    if (gain <= 0.0) return;

    float trail01 = clamp(u_p_trail, 0.0, 2.0) * 0.5;
    // Gain above 1 only raises amplitude/envelope weights (smooth knee); CA
    // spatial drivers use min(gain, 1) so gain never increases sampling distance.
    float gain_amp = gain <= 1.0 ? gain : 1.0 + 0.30 * ap_viz_tanh(gain - 1.0);
    float gain_sp = min(gain, 1.0);
    float env_bass_s = clamp(u_audio_bass * gain_sp, 0.0, 1.0);
    float env_treb_s = clamp(u_audio_treble * gain_sp, 0.0, 1.0);
    float env_mid_s = clamp(u_audio_mid * gain_sp, 0.0, 1.0);
    float hist_active = u_audio_history_active;
    // P reaches exact zero when the audio presence envelope ends;
    // with history also inactive the module is exact pass-through.
    float presence = clamp(u_audio_presence, 0.0, 1.0);
    if (presence <= 0.0 && hist_active <= 0.5) return;

    float thr = clamp(u_p_threshold, 0.0, 1.0);
    float soft = WAVE_SOFTNESS;
    float reach = WAVE_REACH;
    float streak_amt = clamp(u_p_streak, 0.0, 2.0);
    float chroma_amt = clamp(u_p_chroma, 0.0, 4.0);
    float depth_amt = clamp(u_p_depth, 0.0, 1.0);
    float hue_amt = clamp(u_p_hue_shift, 0.0, 2.0);
    float sp = clamp(u_p_spectrum, 0.0, 2.0);
    float base_bright_amt = clamp(u_p_base_brightness, 0.5, 1.5);
    // Spectrum Layout enum: 0 mirrored bass edges, 1 mirrored treble edges,
    // 2 linear bass left, 3 linear bass right.
    float layout = floor(clamp(u_p_layout, 0.0, 3.0) + 0.5);
    float mirror_on = 1.0 - step(1.5, layout);
    float side_right = step(0.5, mod(layout, 2.0));
    if (streak_amt <= 0.0 && chroma_amt <= 0.0 && hue_amt <= 0.0 && depth_amt <= 0.0 &&
        abs(base_bright_amt - 1.0) <= 1e-5) return;

    vec2 suv = ap_screen_uv(ap_global_px(uv));
    vec2 uv_per_mm = 1.0 / max(u_size, vec2(0.0001));
    float mm_per_cell = 0.5 * (u_size.x / max(u_grid.x, 1.0) +
                               u_size.y / max(u_grid.y, 1.0));
    float ang = radians(u_direction);
    vec2 dir_cell_uv = vec2(cos(ang), sin(ang)) * (uv_per_mm * mm_per_cell);

    // Node-relative spectrum coordinate along the axis perpendicular to
    // Direction (same mapping as the spectrum bars): 0 = bass end, 1 = treble
    // end, respecting mirror/side; spans the layer region or Global canvas.
    vec2 gsz = max(u_global_max - u_global_min, vec2(0.0001));
    vec2 nmin_s = (u_node_min - u_global_min) / gsz;
    vec2 nmax_s = (u_node_max - u_global_min) / gsz;
    vec2 duv = ap_dir_uv(suv);
    float spec_c;
    if (nmin_s.x == 0.0 && nmin_s.y == 0.0 && nmax_s.x == 1.0 && nmax_s.y == 1.0) {
        // Canvas-sized node (Global Layer): identical bar map.
        spec_c = clamp(duv.y, 0.0, 1.0);
    } else {
        // Project all four node AABB corners into the rotated-mm frame so the
        // node-relative spectrum coordinate is exact at every angle.
        float p1 = ap_dir_uv(nmin_s).y;
        float p2 = ap_dir_uv(nmax_s).y;
        float p3 = ap_dir_uv(vec2(nmin_s.x, nmax_s.y)).y;
        float p4 = ap_dir_uv(vec2(nmax_s.x, nmin_s.y)).y;
        float pmin = min(min(p1, p2), min(p3, p4));
        float pmax = max(max(p1, p2), max(p3, p4));
        spec_c = clamp((duv.y - pmin) / max(pmax - pmin, 0.0001), 0.0, 1.0);
    }
    float tband;
    if (mirror_on > 0.5) {
        float tri = abs(2.0 * spec_c - 1.0);
        tband = side_right > 0.5 ? tri : (1.0 - tri);
    } else {
        tband = side_right > 0.5 ? (1.0 - spec_c) : spec_c;
    }

    // Whole-frame chromatic aberration on the warped Previous image: R sampled
    // at -off, G centre, B at +off along Direction. Bounded asymptotically and
    // mild radial lens weighting (edges fringe slightly more). No highlight
    // mask / threshold / tint enters this sampling.
    float ca_cells = 0.0;
    if (chroma_amt > 0.0 && env_treb_s > 0.0) {
        float radial = clamp(length(suv - 0.5) * 1.41421356, 0.0, 1.0);
        float lens = mix(0.75, 1.0, radial);
        float drive = chroma_amt * env_treb_s * 1.2;
        ca_cells = CA_MAX_CELLS * ap_viz_tanh(drive / CA_MAX_CELLS) * lens;
    }
    vec4 center4 = ap_prev_bilinear(uv);
    vec3 center = clamp(center4.rgb, 0.0, 1.0);
    vec3 ca_rgb = center;
    if (ca_cells > 0.0005) {
        vec2 ca_off = dir_cell_uv * ca_cells;
        vec3 red_s = clamp(ap_prev_bilinear(uv - ca_off).rgb, 0.0, 1.0);
        vec3 blue_s = clamp(ap_prev_bilinear(uv + ca_off).rgb, 0.0, 1.0);
        ca_rgb = clamp(vec3(red_s.r, center.g, blue_s.b), 0.0, 1.0);
    }

    // Luma-preserving whole-node palette grade driven by the
    // presence envelope: weight = clamp(hue_shift/2,0,1) * clamp(P*gain_amp);
    // brightness = mix(1, base_brightness, P) * (1 + depth*(d-0.5)*P), so the
    // dynamics excursion returns to neutral with the palette and base
    // brightness fades out with P instead of lingering ungraded. At P = 1
    // (sustained audio) this equals base_brightness*(1 + depth*(d-0.5)).
    // No highlight anchor path. Emitted waves are added after this grade.
    float activity = clamp(presence * gain_amp, 0.0, 1.0);
    float palette_w = clamp(hue_amt * 0.5, 0.0, 1.0) * activity;
    float dyn = clamp(u_audio_dynamics, 0.0, 1.0);
    vec3 base_rgb = ap_viz_palette_grade(ca_rgb, tband, u_audio_occupancy,
                                         u_audio_bass_share, u_audio_mid_share,
                                         u_audio_treble_share, dyn, palette_w);
    float base_fade = mix(1.0, base_bright_amt, presence);
    float bright_mul = base_fade * (1.0 + depth_amt * (dyn - 0.5) * presence);
    base_rgb = ap_viz_brightness(base_rgb, bright_mul);

    // Emitted wave/streak light: symmetric taps along +/-Direction with fixed
    // fast wave speed; trail blends fast/slow history (afterimage only). Each
    // tap samples untinted source channels at small distance-dependent offsets
    // (clean spectral trail); accumulation is a bounded weighted average and the
    // result is ADDED over the base with smooth opacity fade.
    vec3 rgb = base_rgb;
    float max_dist = min(streak_amt * (6.0 + 5.0 * reach), 18.0);
    if (streak_amt > 0.0 && hist_active > 0.5 && max_dist > 0.001) {
        float bpos = clamp(tband, 0.0, 1.0) * 63.0;
        int b0i = int(floor(bpos));
        float bf = bpos - float(b0i);
        int b1i = b0i < 63 ? b0i + 1 : 63;

        float wave_speed = max_dist / WAVE_TRAVEL_SECONDS; // cells / second
        vec3 acc_rgb = vec3(0.0);
        float usum = 0.0;   // spatial weight (profile * highlight mask)
        float wsum = 0.0;   // spatial * amplitude weight (colour average)
        float psum = 0.0;   // spatial * profile weight (fade average)
        for (int side = 0; side < 2; side++) {
            float sgn = side == 0 ? 1.0 : -1.0;
            for (int k = 0; k < STREAK_TAPS; k++) {
                float t = (float(k) + 0.5) / float(STREAK_TAPS);
                float dist_cells = max_dist * t;
                float age = dist_cells / wave_speed;
                vec2 bass_hv = ap_audio_history_scalar(1, age);
                float bass_h = clamp(mix(bass_hv.x, bass_hv.y, trail01) * gain_amp, 0.0, 1.0);
                if (bass_h <= 0.0) continue;
                float bar_h = 1.0;
                if (sp > 0.001) {
                    vec2 hb0 = ap_audio_history_band(b0i, age);
                    vec2 hb1 = ap_audio_history_band(b1i, age);
                    float band_h = clamp(mix(mix(hb0.x, hb1.x, bf),
                                             mix(hb0.y, hb1.y, bf), trail01) * gain_amp, 0.0, 1.0);
                    if (sp <= 1.0) bar_h = mix(1.0, band_h, sp);
                    else bar_h = pow(max(band_h, 0.0001), sp);
                    bar_h = clamp(bar_h, 0.0, 1.0);
                    if (bar_h <= 0.0) continue;
                }
                float taper = smoothstep(0.0, 0.08, t) * (1.0 - smoothstep(0.65, 1.0, t));
                float len_mask = 1.0;
                if (sp > 0.001) {
                    float reach_r = mix(1.0, 0.35 + 0.65 * bar_h, clamp(sp, 0.0, 1.0));
                    if (reach_r < 0.999) len_mask = 1.0 - smoothstep(reach_r * 0.85, reach_r, t);
                }
                // Clean spectral trail: R/G/B sampled at a small constant offset
                // (1.5 cells, capped local) along the tap axis, untinted source.
                float spec_disp = 1.5;
                vec2 spec_off = dir_cell_uv * spec_disp;
                vec2 tap = uv + sgn * dir_cell_uv * dist_cells;
                vec4 dR = ap_data_bilinear(tap - spec_off);
                vec4 dG = ap_data_bilinear(tap);
                vec4 dB = ap_data_bilinear(tap + spec_off);
                vec3 cR = clamp(dR.rgb, 0.0, 1.0);
                vec3 cG = clamp(dG.rgb, 0.0, 1.0);
                vec3 cB = clamp(dB.rgb, 0.0, 1.0);
                float covR = clamp(dR.a, 0.0, 1.0);
                float covG = clamp(dG.a, 0.0, 1.0);
                float covB = clamp(dB.a, 0.0, 1.0);
                float mR = ap_viz_soft(ap_luma(cR), thr, soft) * covR;
                float mG = ap_viz_soft(ap_luma(cG), thr, soft) * covG;
                float mB = ap_viz_soft(ap_luma(cB), thr, soft) * covB;
                float hm = (mR + mG + mB) * (1.0 / 3.0);
                if (hm <= 0.0005) continue;
                vec3 spec = clamp(vec3(cR.r * mR, cG.g * mG, cB.b * mB), 0.0, 1.0);
                float amp = clamp(bass_h * bar_h, 0.0, 1.0);
                float prof = taper * len_mask;
                float u = prof * hm;
                if (u <= 0.0 || amp <= 0.0) continue;
                float uw = u * amp;
                acc_rgb += spec * uw;
                usum += u;
                wsum += uw;
                psum += u * prof;
            }
        }
        if (wsum > 0.0001) {
            vec3 emit_rgb = clamp(acc_rgb / wsum, 0.0, 1.0);
            float amp_avg = clamp(wsum / max(usum, 0.0001), 0.0, 1.0);
            float prof_avg = clamp(psum / max(usum, 0.0001), 0.0, 1.0);
            float density = clamp(usum, 0.0, 1.0);
            float a = clamp(amp_avg * prof_avg * density, 0.0, 1.0);
            float alpha = a * a * (3.0 - 2.0 * a);
            rgb = clamp(rgb + emit_rgb * (WAVE_EMISSION * alpha), 0.0, 1.0);
        }
    }

    rgb = clamp(rgb, 0.0, 1.0);
    out_color = vec4(rgb, prev_color.a);
    out_luma = clamp(ap_luma(rgb), 0.0, 1.0);
}
