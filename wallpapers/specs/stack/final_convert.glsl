precision highp float;
varying vec2 v_uv;
uniform sampler2D u_master_color, u_master_luma, u_lut;
uniform float u_glyphs, u_useLut, u_dither, u_paletteSize;
uniform vec2 u_grid, u_size, u_monitor_pos, u_global_min, u_global_max;
uniform float u_ripple_enabled, u_ripple_speed, u_ripple_freq, u_ripple_width;
uniform vec3 u_clicks[8];
uniform vec3 u_palette[16];

float ap_b2(vec2 a) { a = floor(a); return fract(a.x * 0.5 + a.y * a.y * 0.75); }
float ap_b4(vec2 a) { return ap_b2(0.5 * a) * 0.25 + ap_b2(a); }
float ap_b8(vec2 a) { return ap_b4(0.5 * a) * 0.25 + ap_b2(a); }
float ap_dither(vec2 a) {
    float m = u_dither;
    if (m < 1.5) return ap_b2(a);
    if (m < 2.5) return ap_b4(a);
    if (m < 3.5) return ap_b8(a);
    if (m < 4.5) return ap_b8(0.5 * a) * 0.25 + ap_b2(a);
    if (m < 5.5) return clamp(length(fract(a / 4.0) - 0.5) * 1.41, 0.0, 1.0);
    if (m < 6.5) return fract(length(a - u_grid * 0.5) / 4.0);
    if (m < 7.5) return fract(a.y / 4.0);
    if (m < 8.5) return fract(a.x / 4.0);
    if (m < 9.5) return fract((a.x + a.y) / 4.0);
    if (m < 10.5) return fract(sin(dot(floor(a), vec2(12.9898, 78.233))) * 43758.5453);
    return fract(52.9829189 * fract(dot(floor(a), vec2(0.06711056, 0.00583715))));
}

float fixed_ripple_luma(vec2 screen_uv, float screen_aspect) {
    float ripple_luma = 0.0;
    if (u_ripple_enabled > 0.5) {
        for (int i = 0; i < 8; i++) {
            vec3 k = u_clicks[i];
            if (k.z < 2.0) {
                vec2 click_uv = (k.xy - u_global_min) / (u_global_max - u_global_min);
                vec2 diff = screen_uv - click_uv;
                diff.x *= screen_aspect;
                float dist = length(diff);
                float radius = k.z * u_ripple_speed;
                float env = smoothstep(u_ripple_width, 0.0, abs(dist - radius));
                float wave = sin((dist - radius) * u_ripple_freq);
                float decay = max(0.0, 1.0 - k.z / 2.0);
                float ring = wave * env * decay;
                ripple_luma += abs(ring) * 2.0;
            }
        }
    }
    return ripple_luma;
}

void main() {
    vec4 mt = texture2D(u_master_luma, v_uv);
    vec4 ct = texture2D(u_master_color, v_uv);
    float hi = floor(clamp(mt.r, 0.0, 1.0) * 255.0 + 0.5);
    float lo = floor(clamp(mt.g, 0.0, 1.0) * 255.0 + 0.5);
    float l = clamp((hi * 256.0 + lo) / 65535.0, 0.0, 1.0);
    vec2 uv = vec2(v_uv.x, 1.0 - v_uv.y);
    vec2 gpx = uv * u_size + u_monitor_pos;
    vec2 global_size = u_global_max - u_global_min;
    float screen_aspect = global_size.x / global_size.y;
    l = clamp(l + fixed_ripple_luma((gpx - u_global_min) / global_size, screen_aspect), 0.0, 1.0);
    vec3 chi = floor(clamp(ct.rgb, 0.0, 1.0) * 255.0 + 0.5);
    float cb = floor(clamp(mt.b, 0.0, 1.0) * 255.0 + 0.5);
    float ca = floor(clamp(mt.a, 0.0, 1.0) * 255.0 + 0.5);
    float code = cb + ca * 256.0;
    float r5 = code - floor(code / 32.0) * 32.0;
    float g5 = mod(floor(code / 32.0), 32.0);
    float b5 = floor(code / 1024.0);
    vec3 rgb = clamp((chi * 32.0 + vec3(r5, g5, b5)) / 8191.0, 0.0, 1.0);
    if (u_dither > 0.5) {
        float t = ap_dither(gl_FragCoord.xy) - 0.5;
        if (l > 0.0) l = clamp(l + t / max(u_glyphs - 1.0, 1.0), 0.0, 1.0);
        if (u_paletteSize > 0.5) rgb = clamp(rgb + t * pow(max(u_paletteSize - 1.0, 1.0), -0.333), 0.0, 1.0);
    }
    if (u_paletteSize > 0.5) {
        vec3 best = u_palette[0];
        float bd = 1e9;
        for (int i = 0; i < 16; i++) {
            if (float(i) >= u_paletteSize) break;
            vec3 e = rgb - u_palette[i];
            float d = dot(e * e, vec3(0.3, 0.59, 0.11));
            if (d < bd) { bd = d; best = u_palette[i]; }
        }
        rgb = best;
    }
    float g = u_useLut > 0.5
        ? texture2D(u_lut, vec2((floor(l * 255.0 + 0.5) + 0.5) / 256.0, 0.5)).a * 255.0
        : floor(l * (u_glyphs - 1.0) + 0.5);
    gl_FragColor = vec4(g / 255.0, rgb);
}
