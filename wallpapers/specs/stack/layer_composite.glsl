precision highp float;
varying vec2 v_uv;
uniform sampler2D u_prev_color, u_prev_luma, u_layer_color, u_layer_luma;
uniform float u_blend, u_pass, u_layer_opacity;

vec3 blend_mode(vec3 base, vec3 top, float mode) {
    if (mode < 0.5) return top;
    if (mode < 1.5) return base + top;
    if (mode < 2.5) return base * top;
    if (mode < 3.5) return 1.0 - (1.0 - base) * (1.0 - top);
    if (mode < 4.5) return mix(2.0 * base * top, 1.0 - 2.0 * (1.0 - base) * (1.0 - top), step(0.5, base));
    return abs(base - top);
}

float ap_b8(float v) { return floor(clamp(v, 0.0, 1.0) * 255.0 + 0.5); }
vec3 ap_decode_rgb(vec4 ct, vec4 mt) {
    vec3 hi = floor(clamp(ct.rgb, 0.0, 1.0) * 255.0 + 0.5);
    float cb = ap_b8(mt.b);
    float ca = ap_b8(mt.a);
    float code = cb + ca * 256.0;
    float r5 = code - floor(code / 32.0) * 32.0;
    float g5 = mod(floor(code / 32.0), 32.0);
    float b5 = floor(code / 1024.0);
    return (hi * 32.0 + vec3(r5, g5, b5)) / 8191.0;
}
float ap_decode_luma(vec4 mt) {
    return (ap_b8(mt.r) * 256.0 + ap_b8(mt.g)) / 65535.0;
}
vec3 ap_pack_color_hi(vec3 c) {
    vec3 v = floor(clamp(c, 0.0, 1.0) * 8191.0 + 0.5);
    return floor(v / 32.0) / 255.0;
}
vec4 ap_pack_meta(float l, vec3 c) {
    float lv = floor(clamp(l, 0.0, 1.0) * 65535.0 + 0.5);
    float lhi = floor(lv / 256.0);
    float llo = lv - lhi * 256.0;
    vec3 v = floor(clamp(c, 0.0, 1.0) * 8191.0 + 0.5);
    float r5 = v.r - floor(v.r / 32.0) * 32.0;
    float g5 = v.g - floor(v.g / 32.0) * 32.0;
    float b5 = v.b - floor(v.b / 32.0) * 32.0;
    float code = r5 + g5 * 32.0 + b5 * 1024.0;
    float cb = code - floor(code / 256.0) * 256.0;
    float ca = floor(code / 256.0);
    return vec4(lhi / 255.0, llo / 255.0, cb / 255.0, ca / 255.0);
}

void main() {
    vec4 pc = texture2D(u_prev_color, v_uv);
    vec4 pm = texture2D(u_prev_luma, v_uv);
    vec4 lc = texture2D(u_layer_color, v_uv);
    vec4 lm = texture2D(u_layer_luma, v_uv);
    vec3 prev_rgb = ap_decode_rgb(pc, pm);
    float cl = ap_decode_luma(pm);
    vec3 layer_rgb = ap_decode_rgb(lc, lm);
    float ll = ap_decode_luma(lm);
    float a = clamp(lc.a * u_layer_opacity, 0.0, 1.0);
    vec3 out_rgb = prev_rgb;
    float out_cov = pc.a;
    float out_l = cl;
    if (a > 0.0) {
        vec3 blended = clamp(blend_mode(prev_rgb, layer_rgb, u_blend), 0.0, 1.0);
        out_rgb = mix(prev_rgb, blended, a);
        out_cov = mix(pc.a, a, a);
        out_l = mix(cl, ll, a);
    }
    if (u_pass < 0.5) gl_FragColor = vec4(ap_pack_color_hi(out_rgb), out_cov);
    else gl_FragColor = ap_pack_meta(out_l, out_rgb);
}
