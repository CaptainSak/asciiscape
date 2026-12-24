precision highp float;
varying vec2 v_uv;
// --export-base template for stack specs: full-resolution plain layer composite
// (layer properties/blend/opacity, parallax), skipping layer modules, Master
// modules and fixed interactions, with the legacy template look (rgb * 0.4).
uniform sampler2D u_layer0, u_layer1, u_layer2, u_layer3;
uniform sampler2D u_layer0_depth, u_layer1_depth, u_layer2_depth, u_layer3_depth;
uniform vec4 u_layers_rect[4];
uniform vec4 u_layers_transform[4];
uniform float u_layers_rotation[4];
uniform float u_layers_blend[4];
uniform vec2 u_layers_size[4];
uniform vec4 u_layers_color[4];
uniform vec4 u_layers_color_fx[4];
uniform vec3 u_layers_duotone_shadow[4];
uniform vec3 u_layers_duotone_high[4];
uniform float u_layers_opacity[4];
uniform float u_layers_inflate[4];
uniform float u_nlayers;
uniform vec2 u_size, u_monitor_pos, u_global_min, u_global_max, u_global_pointer;
uniform float u_parallax_enabled;
uniform float u_audio_bass;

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
    if (mode < 0.5) return top;
    if (mode < 1.5) return base + top;
    if (mode < 2.5) return base * top;
    if (mode < 3.5) return 1.0 - (1.0 - base) * (1.0 - top);
    if (mode < 4.5) return mix(2.0 * base * top, 1.0 - 2.0 * (1.0 - base) * (1.0 - top), step(0.5, base));
    return abs(base - top);
}

void main() {
    vec2 uv = vec2(v_uv.x, 1.0 - v_uv.y);
    vec2 gpx = uv * u_size + u_monitor_pos;
    vec2 global_size = u_global_max - u_global_min;
    vec2 half_size = global_size * 0.5;
    vec2 mouse_shift = u_global_pointer - u_global_min - half_size;
    vec2 norm_shift = mouse_shift / half_size;
    vec2 eased_shift = sign(norm_shift) * sin(clamp(abs(norm_shift), 0.0, 1.0) * 1.5707963);
    vec4 tex = vec4(0.0);
    for (int i = 3; i >= 0; i--) {
        if (float(i) >= u_nlayers) continue;
        vec4 rect = u_layers_rect[i];
        if (rect.z > 0.0 && gpx.x >= rect.x && gpx.x <= rect.x + rect.z &&
            gpx.y >= rect.y && gpx.y <= rect.y + rect.w) {
            vec2 local_uv = (gpx - rect.xy) / rect.zw;
            local_uv.y = 1.0 - local_uv.y;
            vec2 img_size = u_layers_size[i];
            if (img_size.x > 0.0 && img_size.y > 0.0) {
                float img_aspect = img_size.x / img_size.y;
                float box_aspect = rect.z / rect.w;
                if (box_aspect > img_aspect)
                    local_uv.x = (local_uv.x - 0.5) * (img_aspect / box_aspect) + 0.5;
                else
                    local_uv.y = (local_uv.y - 0.5) * (box_aspect / img_aspect) + 0.5;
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
            if (u_parallax_enabled > 0.5) {
                float layer_depth = 0.0;
                if (i == 0) layer_depth = texture2D(u_layer0_depth, local_uv).r;
                else if (i == 1) layer_depth = texture2D(u_layer1_depth, local_uv).r;
                else if (i == 2) layer_depth = texture2D(u_layer2_depth, local_uv).r;
                else layer_depth = texture2D(u_layer3_depth, local_uv).r;
                layer_depth = clamp(layer_depth, 0.0, 1.0);
                float d_par = floor(layer_depth * 10.0 + 0.5) / 10.0;
                local_uv += eased_shift * d_par * trans.w;
            }
            // Depth-driven inflation (same bounded formula as layer_source.glsl).
            float infl = clamp(u_layers_inflate[i], 0.0, 1.0);
            float bass_env = clamp(u_audio_bass, 0.0, 1.0);
            vec2 inf_uv = local_uv;
            if (infl > 0.0 && bass_env > 0.0) {
                float infl_depth = 0.0;
                if (i == 0) infl_depth = texture2D(u_layer0_depth, local_uv).r;
                else if (i == 1) infl_depth = texture2D(u_layer1_depth, local_uv).r;
                else if (i == 2) infl_depth = texture2D(u_layer2_depth, local_uv).r;
                else infl_depth = texture2D(u_layer3_depth, local_uv).r;
                float smooth_depth = clamp(infl_depth, 0.0, 1.0);
                float k = clamp((1.0 / 3.0) * infl * smooth_depth * bass_env, 0.0, 1.0 / 3.0);
                if (k > 0.0) {
                    inf_uv = 0.5 + (local_uv - 0.5) * (1.0 - k);
                    inf_uv = clamp(inf_uv, vec2(0.0), vec2(1.0));
                }
            }
            vec4 sampled = vec4(0.0);
            if (i == 0) sampled = texture2D(u_layer0, inf_uv);
            else if (i == 1) sampled = texture2D(u_layer1, inf_uv);
            else if (i == 2) sampled = texture2D(u_layer2, inf_uv);
            else sampled = texture2D(u_layer3, inf_uv);
            sampled.a *= u_layers_opacity[i];
            if (sampled.a > 0.0) {
                sampled.rgb = apply_layer_color(sampled.rgb, u_layers_color[i], u_layers_color_fx[i],
                                                u_layers_duotone_shadow[i], u_layers_duotone_high[i]);
                sampled.rgb = clamp(blend_mode(tex.rgb, sampled.rgb, u_layers_blend[i]), 0.0, 1.0);
            }
            tex = mix(tex, sampled, sampled.a);
        }
    }
    gl_FragColor = vec4(clamp(tex.rgb * 0.4, 0.0, 1.0), 1.0);
}
