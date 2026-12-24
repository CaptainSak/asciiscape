precision highp float;
varying vec2 v_uv;
uniform sampler2D u_layer, u_layer_depth;
uniform vec4 u_layer_rect, u_layer_transform, u_layer_color, u_layer_color_fx;
uniform vec3 u_layer_duotone_shadow, u_layer_duotone_high;
uniform float u_layer_rotation, u_pass, u_layer_inflate;
uniform vec2 u_layer_size, u_size, u_monitor_pos, u_global_min, u_global_max, u_global_pointer;
uniform float u_parallax_enabled;
// Depth-driven inflation: live fast bass envelope (same envelope the
// visualizer base treatment uses; zero in silence).
uniform float u_audio_bass;
uniform float u_cursor_enabled, u_warp_strength, u_warp_radius, u_warp_plateau, u_warp_shape;
uniform float u_ripple_enabled, u_ripple_speed, u_ripple_freq, u_ripple_width;
uniform vec3 u_trail[16];
uniform vec3 u_clicks[8];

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

void main() {
    vec2 uv = vec2(v_uv.x, 1.0 - v_uv.y);
    vec2 gpx = uv * u_size + u_monitor_pos;
    vec2 global_size = u_global_max - u_global_min;
    vec2 screen_uv = (gpx - u_global_min) / global_size;
    float screen_aspect = global_size.x / global_size.y;

    // Master-fixed pre-sampling coordinate stage (legacy cursor warp + ripples).
    if (u_cursor_enabled > 0.5) {
        vec2 total_warp = vec2(0.0);
        for (int i = 0; i < 16; i++) {
            vec3 t = u_trail[i];
            if (t.z < 1.0) {
                vec2 t_uv = (t.xy - u_global_min) / global_size;
                vec2 diff = screen_uv - t_uv;
                diff.x *= screen_aspect;
                float dist = length(diff);
                if (dist < u_warp_radius) {
                    float falloff = smoothstep(u_warp_radius, u_warp_radius * u_warp_plateau, dist);
                    float age_fade = 1.0 - (t.z / 1.0);
                    total_warp += diff * falloff * age_fade;
                }
            }
        }
        float warp_len = length(total_warp);
        if (warp_len > 1.0) total_warp = normalize(total_warp) * 1.0;
        total_warp.x /= screen_aspect;
        gpx -= total_warp * u_warp_strength * u_warp_shape * 0.08 * global_size;
    }
    if (u_ripple_enabled > 0.5) {
        vec2 total_ripple = vec2(0.0);
        for (int i = 0; i < 8; i++) {
            vec3 k = u_clicks[i];
            if (k.z < 2.0) {
                vec2 click_uv = (k.xy - u_global_min) / global_size;
                vec2 diff = screen_uv - click_uv;
                diff.x *= screen_aspect;
                float dist = length(diff);
                float radius = k.z * u_ripple_speed;
                float env = smoothstep(u_ripple_width, 0.0, abs(dist - radius));
                float wave = sin((dist - radius) * u_ripple_freq);
                float decay = max(0.0, 1.0 - k.z / 2.0);
                float ring = wave * env * decay;
                if (dist > 0.001) total_ripple += normalize(diff) * ring;
            }
        }
        float ripple_len = length(total_ripple);
        if (ripple_len > 1.0) total_ripple = normalize(total_ripple) * 1.0;
        total_ripple.x /= screen_aspect;
        gpx += total_ripple * 0.02 * global_size;
    }

    vec3 rgb = vec3(0.0);
    float cov = 0.0;
    float lum = 0.0;
    vec4 rect = u_layer_rect;
    if (rect.z > 0.0 && gpx.x >= rect.x && gpx.x <= rect.x + rect.z &&
        gpx.y >= rect.y && gpx.y <= rect.y + rect.w) {
        vec2 local_uv = (gpx - rect.xy) / rect.zw;
        local_uv.y = 1.0 - local_uv.y;
        vec2 img_size = u_layer_size;
        if (img_size.x > 0.0 && img_size.y > 0.0) {
            float img_aspect = img_size.x / img_size.y;
            float box_aspect = rect.z / rect.w;
            if (box_aspect > img_aspect) {
                local_uv.x = (local_uv.x - 0.5) * (img_aspect / box_aspect) + 0.5;
            } else {
                local_uv.y = (local_uv.y - 0.5) * (box_aspect / img_aspect) + 0.5;
            }
        }
        float rot = u_layer_rotation;
        if (rot != 0.0) {
            vec2 c = local_uv - 0.5;
            float cs = cos(rot), sn = sin(rot);
            c = vec2(c.x * cs - c.y * sn, c.x * sn + c.y * cs);
            local_uv = c + 0.5;
        }
        vec4 trans = u_layer_transform;
        local_uv = (local_uv - 0.5) / trans.x + 0.5 + trans.yz;
        if (u_parallax_enabled > 0.5) {
            vec2 half_size = (u_global_max - u_global_min) * 0.5;
            vec2 mouse_shift = u_global_pointer - u_global_min - half_size;
            vec2 norm_shift = mouse_shift / half_size;
            vec2 abs_norm = clamp(abs(norm_shift), 0.0, 1.0);
            vec2 eased_shift = sign(norm_shift) * sin(abs_norm * 1.5707963);
            float layer_depth = clamp(texture2D(u_layer_depth, local_uv).r, 0.0, 1.0);
            // Parallax keeps the 10-step cardboard-cutout look: quantize the
            // smooth depth map in the shader (matches the old Python
            // round(d*10)/10 stored plateaus).
            float d_par = floor(layer_depth * 10.0 + 0.5) / 10.0;
            local_uv += eased_shift * d_par * trans.w;
        }
        // Depth-driven inflation (replaces the visualizer expansion warp):
        // analytic radial magnification around the layer centre, bounded:
        // k = K_MAX(1/3) * inflate * smooth_depth * bass_env -> <= 1.5x zoom.
        // The smooth depth value is used (no plateau tearing); parallax above
        // uses the quantized value. inflate=0 / silence / missing depth
        // (zero texture) gives k=0 and an exact no-op.
        float infl = clamp(u_layer_inflate, 0.0, 1.0);
        float bass_env = clamp(u_audio_bass, 0.0, 1.0);
        vec2 inf_uv = local_uv;
        if (infl > 0.0 && bass_env > 0.0) {
            float smooth_depth = clamp(texture2D(u_layer_depth, local_uv).r, 0.0, 1.0);
            float k = clamp((1.0 / 3.0) * infl * smooth_depth * bass_env, 0.0, 1.0 / 3.0);
            if (k > 0.0) {
                inf_uv = 0.5 + (local_uv - 0.5) * (1.0 - k);
                inf_uv = clamp(inf_uv, vec2(0.0), vec2(1.0));
            }
        }
        vec4 sampled = texture2D(u_layer, inf_uv);
        cov = sampled.a;
        if (cov > 0.0) {
            rgb = apply_layer_color(sampled.rgb, u_layer_color, u_layer_color_fx,
                                    u_layer_duotone_shadow, u_layer_duotone_high);
            lum = dot(rgb, vec3(0.299, 0.587, 0.114));
        }
    }
    vec3 cv = floor(clamp(rgb, 0.0, 1.0) * 8191.0 + 0.5);
    if (u_pass < 0.5) {
        gl_FragColor = vec4(floor(cv / 32.0) / 255.0, cov);
    } else {
        float lv = floor(clamp(lum, 0.0, 1.0) * 65535.0 + 0.5);
        float lhi = floor(lv / 256.0);
        float llo = lv - lhi * 256.0;
        float r5 = cv.r - floor(cv.r / 32.0) * 32.0;
        float g5 = cv.g - floor(cv.g / 32.0) * 32.0;
        float b5 = cv.b - floor(cv.b / 32.0) * 32.0;
        float code = r5 + g5 * 32.0 + b5 * 1024.0;
        float cb = code - floor(code / 256.0) * 256.0;
        float ca = floor(code / 256.0);
        gl_FragColor = vec4(lhi / 255.0, llo / 255.0, cb / 255.0, ca / 255.0);
    }
}
