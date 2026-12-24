// asciiscape effects shader — static, no template substitution.
// defaults: {"cursor_enabled":1,"warp_strength":1.5,"warp_radius":0.15,"warp_plateau":0.6,"warp_shape":1.0,
//   "ripple_enabled":1,"ripple_speed":1.0,"ripple_freq":40.0,"ripple_width":0.2,
//   "parallax_enabled":1,"parallax_str":0.03,
//   "plasma_enabled":0,"plasma_speed":0.6,"plasma_scale":6.0,"plasma_blend":1.0,
//   "direction_deg":0.0,
//   "brightness":1.0,"vibrancy":1.2,
//   "tint_enabled":0,"tint_strength":1.0,"tint_shadow":"#000000","tint_high":"#ffffff",
//   "bloom_type":1,"bloom_str":0.8,"bloom_thresh":0.6,"bloom_noise_amp":0.01,"bloom_noise_speed":2.0,"bloom_img_warp_amp":0.0,
//   "rain_enabled":1,"rain_only":0,"rain_speed":0.03,"rain_amount":1.0,"rain_blend":0.5,"rain_color":"#00ff44","rain_len":0.2,"rain_speed_var":1.0,"rain_glow":0.5,"rain_width":0.8,"rain_gap":1.0,
//   "rain_highlight_enabled":1,"rain_highlight_thresh":0.7,"rain_highlight_boost":1.5,
//   "vhs_enabled":0,"noise_amt":0.1,"tracking_speed":0.1,
//   "glitch_enabled":0,"glitch_freq":5.0,"glitch_intensity":0.05,
//   "crt_enabled":0,"crt_density":200.0}

uniform vec2 u_monitor_pos;
uniform vec2 u_global_min;
uniform vec2 u_global_max;
uniform vec2 u_global_pointer;
uniform vec3 u_trail[16];
uniform vec4 u_layers_rect[4];
uniform vec4 u_layers_transform[4];
uniform float u_layers_rotation[4];
uniform float u_layers_blend[4];
uniform vec2 u_layers_size[4];
uniform vec4 u_layers_color[4];     
uniform vec4 u_layers_color_fx[4];  
uniform vec3 u_layers_duotone_shadow[4];
uniform vec3 u_layers_duotone_high[4];
uniform sampler2D u_layer0, u_layer1, u_layer2, u_layer3;
uniform sampler2D u_layer0_depth, u_layer1_depth, u_layer2_depth, u_layer3_depth;

uniform float cursor_enabled, warp_strength, warp_radius, warp_plateau, warp_shape;
uniform float u_export_base;
uniform float ripple_enabled, ripple_speed, ripple_freq, ripple_width;
uniform float parallax_enabled, parallax_str;
uniform float plasma_enabled, plasma_speed, plasma_scale, plasma_blend;
uniform float direction_deg;
uniform float brightness, vibrancy;
uniform float tint_enabled, tint_strength;
uniform vec3 tint_shadow, tint_high;
uniform float bloom_type, bloom_str, bloom_thresh;
uniform float bloom_noise_amp, bloom_noise_speed, bloom_img_warp_amp;
uniform float rain_enabled, rain_only, rain_speed, rain_amount, rain_blend;
uniform float rain_len, rain_speed_var, rain_glow, rain_width, rain_gap;
uniform float rain_highlight_enabled, rain_highlight_thresh, rain_highlight_boost;
uniform vec3 rain_color;
uniform float vhs_enabled, noise_amt, tracking_speed;
uniform float glitch_enabled, glitch_freq, glitch_intensity;
uniform float crt_enabled, crt_density;

float hash(float n) { return fract(sin(n) * 43758.5453123); }
float hash2(vec2 p) { return fract(sin(dot(p, vec2(127.1, 311.7))) * 43758.5453123); }
float noise2(vec2 p) {
    vec2 i = floor(p); vec2 f = fract(p);
    vec2 u = f * f * (3.0 - 2.0 * f);
    return mix(mix(hash2(i + vec2(0.0, 0.0)), hash2(i + vec2(1.0, 0.0)), u.x),
               mix(hash2(i + vec2(0.0, 1.0)), hash2(i + vec2(1.0, 1.0)), u.x), u.y);
}

vec3 apply_layer_color(vec3 col, vec4 cfg, vec4 fx, vec3 duo_sh, vec3 duo_hi) {
    col = (col - 0.5) * cfg.y + 0.5 + (cfg.x - 1.0);
    col = clamp(col, 0.0, 1.0);
    col = pow(col, vec3(1.0 / max(0.01, cfg.w)));
    if (fx.y > 0.5) col = 1.0 - col;
    float lum = dot(col, vec3(0.299, 0.587, 0.114));
    col = mix(vec3(lum), col, cfg.z);
    if (abs(fx.x) > 0.01) {
        float angle = radians(fx.x);
        float s = sin(angle), c = cos(angle);
        mat3 hue_rot = mat3(
            0.299 + 0.701*c + 0.168*s, 0.587 - 0.587*c + 0.330*s, 0.114 - 0.114*c - 0.497*s,
            0.299 - 0.299*c - 0.328*s, 0.587 + 0.413*c + 0.035*s, 0.114 - 0.114*c + 0.292*s,
            0.299 - 0.300*c + 1.250*s, 0.587 - 0.588*c - 1.050*s, 0.114 + 0.886*c - 0.203*s
        );
        col = clamp(hue_rot * col, 0.0, 1.0);
    }
    if (fx.z > 0.5) {
        float l = dot(col, vec3(0.299, 0.587, 0.114));
        vec3 duo = mix(duo_sh, duo_hi, l);
        col = mix(col, duo, fx.w);
    }
    return col;
}

vec3 blend_mode(vec3 base, vec3 top, float mode) {
    if (mode < 0.5) return top; // Normal
    if (mode < 1.5) return base + top; // Add
    if (mode < 2.5) return base * top; // Multiply
    if (mode < 3.5) return 1.0 - (1.0 - base) * (1.0 - top); // Screen
    if (mode < 4.5) { // Overlay
        return mix(2.0 * base * top, 1.0 - 2.0 * (1.0 - base) * (1.0 - top), step(0.5, base));
    }
    return abs(base - top); // Difference
}

vec4 sample_layers(vec2 gpx) {
    vec2 global_uv = (gpx - u_global_min) / (u_global_max - u_global_min);
    
    // Percentage-based parallax from the center of the whole canvas
    vec2 half_size = (u_global_max - u_global_min) * 0.5;
    vec2 mouse_shift = u_global_pointer - u_global_min - half_size;
    vec2 norm_shift = mouse_shift / half_size;
    
    // Clamp to the edge (1.0), then apply a quarter-sine wave for diminishing returns.
    // 1.5707963 is PI/2, which maps 0.0->0.0 and 1.0->1.0 smoothly.
    vec2 abs_norm = clamp(abs(norm_shift), 0.0, 1.0);
    vec2 eased_shift = sign(norm_shift) * sin(abs_norm * 1.5707963);
    
    
    vec4 tex = vec4(0.0);
    for (int i = 3; i >= 0; i--) {
        vec4 rect = u_layers_rect[i];
        if (rect.z > 0.0 && gpx.x >= rect.x && gpx.x <= rect.x + rect.z &&
            gpx.y >= rect.y && gpx.y <= rect.y + rect.w) {
            vec2 local_uv = (gpx - rect.xy) / rect.zw;
            local_uv.y = 1.0 - local_uv.y;
            
            vec2 img_size = u_layers_size[i];
            if (img_size.x > 0.0 && img_size.y > 0.0) {
                float img_aspect = img_size.x / img_size.y;
                float box_aspect = rect.z / rect.w;
                if (box_aspect > img_aspect) {
                    local_uv.x = (local_uv.x - 0.5) * (img_aspect / box_aspect) + 0.5;
                } else {
                    local_uv.y = (local_uv.y - 0.5) * (box_aspect / img_aspect) + 0.5;
                }
            }
            float rot = u_layers_rotation[i];
            if (rot != 0.0) {
                vec2 c = local_uv - 0.5;
                float cs = cos(rot), sn = sin(rot);
                c = vec2(c.x * cs - c.y * sn, c.x * sn + c.y * cs);
                local_uv = c + 0.5;
            }
            vec4 trans = u_layers_transform[i];
            local_uv = (local_uv - 0.5) / trans.x + 0.5 + trans.yz;
            if (parallax_enabled > 0.5) {
                float layer_depth = 0.0;
                if (i == 0) layer_depth = texture2D(u_layer0_depth, local_uv).r;
                else if (i == 1) layer_depth = texture2D(u_layer1_depth, local_uv).r;
                else if (i == 2) layer_depth = texture2D(u_layer2_depth, local_uv).r;
                else if (i == 3) layer_depth = texture2D(u_layer3_depth, local_uv).r;
                // Same 10-step cardboard-cutout quantization as the stack path
                // (layer_source.glsl / export_base.glsl): depth maps are stored smooth.
                layer_depth = clamp(layer_depth, 0.0, 1.0);
                float d_par = floor(layer_depth * 10.0 + 0.5) / 10.0;
                local_uv += eased_shift * d_par * trans.w;
            }
            
            vec4 sampled = vec4(0.0);
            if (i == 0) sampled = texture2D(u_layer0, local_uv);
            else if (i == 1) sampled = texture2D(u_layer1, local_uv);
            else if (i == 2) sampled = texture2D(u_layer2, local_uv);
            else if (i == 3) sampled = texture2D(u_layer3, local_uv);
            
            if (sampled.a > 0.0) {
                sampled.rgb = apply_layer_color(
                    sampled.rgb, 
                    u_layers_color[i], 
                    u_layers_color_fx[i], 
                    u_layers_duotone_shadow[i], 
                    u_layers_duotone_high[i]
                );
                sampled.rgb = clamp(blend_mode(tex.rgb, sampled.rgb, u_layers_blend[i]), 0.0, 1.0);
            }
            tex = mix(tex, sampled, sampled.a);
        }
    }
    return tex;
}

vec4 cell(vec2 uv) {
    float ripple_luma = 0.0; 
    
    vec2 global_size = u_global_max - u_global_min;
    vec2 global_px = vec2(uv.x, uv.y) * u_size + u_monitor_pos;
    vec2 screen_uv = (global_px - u_global_min) / global_size;
    float screen_aspect = global_size.x / global_size.y;

    // --- Unified Cursor Warp ---
    if (cursor_enabled > 0.5) {
        vec2 total_warp = vec2(0.0);
        for (int i = 0; i < 16; i++) {
            vec3 t = u_trail[i];
            if (t.z < 1.0) {
                vec2 t_uv = (t.xy - u_global_min) / global_size;
                vec2 diff = screen_uv - t_uv;
                diff.x *= screen_aspect;
                float dist = length(diff);
                
                if (dist < warp_radius) {
                    float falloff = smoothstep(warp_radius, warp_radius * warp_plateau, dist);
                    float age_fade = 1.0 - (t.z / 1.0);
                    total_warp += diff * falloff * age_fade;
                }
            }
        }
        
        float warp_len = length(total_warp);
        if (warp_len > 1.0) total_warp = normalize(total_warp) * 1.0;
        total_warp.x /= screen_aspect;
        global_px -= total_warp * warp_strength * warp_shape * 0.08 * global_size;
    }

    // --- Water Ripple ---
    if (ripple_enabled > 0.5) {
        vec2 total_ripple = vec2(0.0);
        for (int i = 0; i < 8; i++) {
            vec3 k = u_clicks[i];
            if (k.z < 2.0) {
                vec2 click_uv = (k.xy - u_global_min) / global_size;
                vec2 diff = screen_uv - click_uv;
                diff.x *= screen_aspect;
                float dist = length(diff);
                
                float radius = k.z * ripple_speed;
                float env = smoothstep(ripple_width, 0.0, abs(dist - radius));
                float wave = sin((dist - radius) * ripple_freq);
                float decay = max(0.0, 1.0 - k.z / 2.0);
                float ring = wave * env * decay;
                
                if (dist > 0.001) total_ripple += normalize(diff) * ring;
                ripple_luma += abs(ring) * 2.0; 
            }
        }
        
        float ripple_len = length(total_ripple);
        if (ripple_len > 1.0) total_ripple = normalize(total_ripple) * 1.0;
        total_ripple.x /= screen_aspect;
        global_px += total_ripple * 0.02 * global_size; 
    }

    vec4 tex = sample_layers(global_px);
    if (u_export_base > 0.5) return vec4(tex.rgb * 0.4, 1.0);
    if (tex.a == 0.0 && rain_only < 0.5) return vec4(0.0, 0.0, 0.0, 0.0);

    // --- mm-based Rotation ---
    vec2 global_center = u_global_min + global_size * 0.5;
    vec2 centered_px = global_px - global_center;
    float ang = radians(direction_deg);
    float cosA = cos(ang), sinA = sin(ang);
    vec2 rot_px = vec2(centered_px.x * cosA - centered_px.y * sinA, centered_px.x * sinA + centered_px.y * cosA);
    vec2 dir_px = rot_px + global_center; 
    
    vec2 centered_uv = screen_uv - 0.5;
    vec2 rot_uv = vec2(centered_uv.x * cosA - centered_uv.y * sinA, centered_uv.x * sinA + centered_uv.y * cosA);
    vec2 dir_uv = rot_uv + 0.5;

    // --- mm-based Plasma ---
    if (plasma_enabled > 0.5) {
        vec2 p = dir_px / 100.0 * plasma_scale; 
        float t = u_time * plasma_speed;
        float v = sin(p.x+t)+sin((p.y+t)*0.7)+sin((p.x+p.y+t)*0.5) + sin(length(p+vec2(sin(t*0.3),cos(t*0.4))*3.0)+t);
        v *= 0.25;
        float level = 0.5+0.5*sin(v*3.1416*2.0);
        vec3 plasma_col = (0.5+0.5*cos(6.2832*(v*0.5+t*0.05+vec3(0.0,0.33,0.67)))) * (0.3+0.8*level);
        tex.rgb = mix(tex.rgb, plasma_col, plasma_blend);
    }

    vec3 bright_color = tex.rgb * brightness;
    float luma = dot(bright_color, vec3(0.299, 0.587, 0.114));
    vec3 vibrant_color = mix(vec3(luma), bright_color, vibrancy);

    if (tint_enabled > 0.5) {
        vec3 tinted = mix(tint_shadow, tint_high, luma);
        vibrant_color = mix(vibrant_color, tinted, tint_strength);
    }

    vec3 bloom = vec3(0.0);
    if (bloom_type > 0.5) {
        float spread = 0.008;
        float time_n = u_time * bloom_noise_speed;
        vec2 noise_offset = vec2(noise2(global_px * 0.1 + time_n), noise2(global_px * 0.1 + vec2(50.0, 50.0) - time_n)) * 2.0 - 1.0;
        
        vec2 eps = vec2(0.002, 0.0);
        vec4 texL = sample_layers(global_px - vec2(eps.x * global_size.x, 0.0));
        vec4 texR = sample_layers(global_px + vec2(eps.x * global_size.x, 0.0));
        vec4 texD = sample_layers(global_px - vec2(0.0, eps.x * global_size.y));
        vec4 texU = sample_layers(global_px + vec2(0.0, eps.x * global_size.y));
        float lumL = dot(texL.rgb, vec3(0.299, 0.587, 0.114));
        float lumR = dot(texR.rgb, vec3(0.299, 0.587, 0.114));
        float lumD = dot(texD.rgb, vec3(0.299, 0.587, 0.114));
        float lumU = dot(texU.rgb, vec3(0.299, 0.587, 0.114));
        vec2 grad = vec2(lumR - lumL, lumU - lumD);
        vec2 img_warp = grad * bloom_img_warp_amp;
        vec2 distort = (noise_offset * bloom_noise_amp) + img_warp;
        
        vec3 b_sum = vec3(0.0);
        vec3 blur = vec3(0.0);
        
        if (bloom_type < 1.5) {
            for (int i = -1; i <= 1; i++) {
                for (int j = -1; j <= 1; j++) {
                    float dist = length(vec2(float(i), float(j))) / 1.4142;
                    float falloff = (1.0 - dist) * (1.0 - dist);
                    vec2 offset = vec2(float(i), float(j)) * spread + distort;
                    vec4 b_tex = sample_layers(global_px + offset * global_size);
                    float l = dot(b_tex.rgb, vec3(0.299, 0.587, 0.114));
                    float w = smoothstep(bloom_thresh, 1.0, l) * falloff;
                    b_sum += b_tex.rgb * w * w;
                }
            }
            blur = b_sum / 9.0;
        } else if (bloom_type < 2.5) {
            for (int i = -6; i <= 6; i++) {
                float dist = abs(float(i)) / 6.0;
                float falloff = (1.0 - dist) * (1.0 - dist);
                vec2 offset = vec2(float(i) * spread * 3.0, 0.0) + distort;
                vec4 b_tex = sample_layers(global_px + offset * global_size);
                float l = dot(b_tex.rgb, vec3(0.299, 0.587, 0.114));
                float w = smoothstep(bloom_thresh, 1.0, l) * falloff;
                b_sum += b_tex.rgb * w * w;
            }
            blur = b_sum / 13.0;
        } else if (bloom_type < 3.5) {
            for (int i = -6; i <= 6; i++) {
                float dist = abs(float(i)) / 6.0;
                float falloff = (1.0 - dist) * (1.0 - dist);
                vec2 offset = vec2(0.0, float(i) * spread * 3.0) + distort;
                vec4 b_tex = sample_layers(global_px + offset * global_size);
                float l = dot(b_tex.rgb, vec3(0.299, 0.587, 0.114));
                float w = smoothstep(bloom_thresh, 1.0, l) * falloff;
                b_sum += b_tex.rgb * w * w;
            }
            blur = b_sum / 13.0;
        } else {
            vec2 dir = vec2(cosA, sinA);
            for (int i = -6; i <= 6; i++) {
                float dist = abs(float(i)) / 6.0;
                float falloff = (1.0 - dist) * (1.0 - dist);
                vec2 offset = dir * float(i) * spread * 3.0 + distort;
                vec4 b_tex = sample_layers(global_px + offset * global_size);
                float l = dot(b_tex.rgb, vec3(0.299, 0.587, 0.114));
                float w = smoothstep(bloom_thresh, 1.0, l) * falloff;
                b_sum += b_tex.rgb * w * w;
            }
            blur = b_sum / 13.0;
        }
        
        float sweep = sin(global_px.x * 0.1 + global_px.y * 0.1 - u_time * 3.0) * 0.5 + 0.5;
        bloom = blur * bloom_str * (0.5 + 0.5 * sweep);
    }

    float luma_final = dot(vibrant_color, vec3(0.299, 0.587, 0.114));
    float bloom_luma = dot(bloom, vec3(0.299, 0.587, 0.114));
    luma_final = clamp(luma_final + bloom_luma, 0.0, 1.0);
    
    vec3 final_color = vibrant_color + bloom;

    if (rain_only > 0.5) {
        luma_final = 0.0;
        final_color = vec3(0.0);
    }

    // --- mm-based ASCII Rain ---
    if (rain_enabled > 0.5) {
        float cell_w_mm = u_size.x / max(1.0, u_grid.x);
        float cell_h_mm = u_size.y / max(1.0, u_grid.y);
        
        // Calculate the correct physical cell dimension in the rotated space
        float rot_cell_w_mm = abs(sinA) * cell_h_mm + abs(cosA) * cell_w_mm;
        float rot_h_mm = abs(sinA) * global_size.x + abs(cosA) * global_size.y;

        float actual_gap_mm = rot_cell_w_mm * max(0.1, rain_gap);
        float actual_width_mm = rot_cell_w_mm * clamp(rain_width, 0.01, 1.0);

        float col = floor(dir_px.x / actual_gap_mm);
        float col_frac = fract(dir_px.x / actual_gap_mm);
        
        float dist_mm = abs(col_frac - 0.5) * actual_gap_mm;
        float half_width = actual_width_mm * 0.5;
        
        float col_mask = 1.0 - smoothstep(half_width - 0.01, half_width + 0.01, dist_mm);
        
        float density = clamp(rain_amount, 0.0, 1.0);
        float col_active = step(1.0 - density, hash(col * 7.0));
        
        int max_drops = 1;
        if (rain_amount > 1.0) max_drops = int(min(rain_amount, 8.0));

        float rain_effect = 0.0;
        float glow_mask = 0.0;

        for (int i = 0; i < 8; i++) {
            if (i >= max_drops) break;
            
            float drop_hash1 = hash(col * 13.0 + float(i) * 17.0);
            float drop_hash2 = hash(col * 7.0 + float(i) * 3.0);
            
            float speed = drop_hash2 * rain_speed_var + 0.5;
            float fall_pos = fract(u_time * speed * rain_speed + drop_hash1);
            float diff_mm = (fall_pos - dir_uv.y) * rot_h_mm;

            float head = smoothstep(15.0, 0.0, abs(diff_mm));
            float tail = smoothstep(rain_len * 500.0, 0.0, diff_mm) * step(0.0, diff_mm);
            
            rain_effect = max(rain_effect, max(head, tail * 0.5));
            glow_mask = max(glow_mask, smoothstep(rain_len * 500.0 * 1.5 + rain_glow * 100.0, 0.0, abs(diff_mm)));
        }

        rain_effect *= col_active * col_mask;
        float rain_bloom = glow_mask * col_active * col_mask * rain_glow;
        
        float blend = max(rain_effect * rain_blend, rain_bloom);
        
        vec3 final_rain_color = rain_color;
        if (rain_highlight_enabled > 0.5) {
            float img_luma = dot(tex.rgb, vec3(0.299, 0.587, 0.114));
            float highlight = smoothstep(rain_highlight_thresh, 1.0, img_luma);
            final_rain_color = mix(rain_color, tex.rgb * rain_highlight_boost, highlight);
        }
        
        luma_final = max(luma_final, blend);
        final_color = mix(final_color, final_rain_color * (1.0 + rain_bloom * 0.5), blend);
    }

    // --- mm-based VHS ---
    if (vhs_enabled > 0.5) {
        float track_pos = fract(u_time * tracking_speed);
        float track_mask = smoothstep(0.05, 0.0, abs((1.0 - dir_uv.y) - track_pos));
        final_color += track_mask * 0.5;
        float noise = hash(dir_px.x * 10.0 + dir_px.y * 10.0 + u_time * 10.0);
        final_color += (noise - 0.5) * noise_amt;
    }

    // --- mm-based Glitch ---
    if (glitch_enabled > 0.5) {
        float row = floor(dir_px.y / 20.0);
        float n = noise2(vec2(row, u_time * glitch_freq));
        if (n > 0.85) {
            final_color.r = mix(final_color.r, final_color.b, 0.8);
            luma_final += glitch_intensity;
        }
    }

    // --- mm-based CRT ---
    if (crt_enabled > 0.5) {
        float scanline = sin(dir_px.y * crt_density * 0.01);
        final_color *= 1.0 - (0.4 * scanline * scanline);
    }

    luma_final = clamp(luma_final + ripple_luma, 0.0, 1.0);

    return vec4(final_color, luma_final);
}
