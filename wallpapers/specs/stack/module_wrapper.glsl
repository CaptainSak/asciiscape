// Appended after the module source by native/stack.c so module definitions are
// visible. Transform modules define ap_transform(); contribution modules define
// ap_contribution(); raw contribution modules (#define AP_RAW_CONTRIBUTION 1)
// define ap_contribution_raw() which owns Amount and returns final buffers.
#ifdef AP_TRANSFORM
#ifdef AP_RAW_TRANSFORM
void ap_transform_raw(vec2 uv, vec4 prev_color, float prev_luma,
                      vec4 data_color, float data_luma,
                      out vec4 out_color, out float out_luma);
void main() {
    vec2 uv = vec2(v_uv.x, 1.0 - v_uv.y);
    vec4 prev = ap_prev_color(uv);
    float prev_l = ap_prev_luma(uv);
    vec4 data = ap_data_color(uv);
    float data_l = ap_data_luma(uv);
    vec4 raw;
    float raw_l;
    ap_transform_raw(uv, prev, prev_l, data, data_l, raw, raw_l);
    float a = clamp(u_amount, 0.0, 1.0);
    vec4 outc = vec4(mix(prev.rgb, raw.rgb, a), mix(prev.a, raw.a, a));
    float outl = mix(prev_l, raw_l, a);
    if (u_pass < 0.5) gl_FragColor = vec4(ap_pack_color_hi(outc.rgb), outc.a);
    else gl_FragColor = ap_pack_meta(outl, outc.rgb);
}
#else
vec4 ap_transform(vec2 uv, vec4 data_color, float data_luma);
void main() {
    vec2 uv = vec2(v_uv.x, 1.0 - v_uv.y);
    vec4 prev = ap_prev_color(uv);
    float prev_l = ap_prev_luma(uv);
    vec4 data = ap_data_color(uv);
    float data_l = ap_data_luma(uv);
    vec4 tr = ap_transform(uv, data, data_l);
    float a = clamp(u_amount, 0.0, 1.0);
    vec4 outc = vec4(mix(prev.rgb, tr.rgb, a), mix(prev.a, data.a, a));
    float outl = mix(prev_l, tr.a, a);
    if (u_pass < 0.5) gl_FragColor = vec4(ap_pack_color_hi(outc.rgb), outc.a);
    else gl_FragColor = ap_pack_meta(outl, outc.rgb);
}
#endif
#elif defined(AP_RAW_CONTRIBUTION)
void ap_contribution_raw(vec2 uv, vec4 prev_color, float prev_luma,
                         vec4 data_color, float data_luma,
                         out vec4 out_color, out float out_luma);
void main() {
    vec2 uv = vec2(v_uv.x, 1.0 - v_uv.y);
    vec4 prev = ap_prev_color(uv);
    float prev_l = ap_prev_luma(uv);
    vec4 data = ap_data_color(uv);
    float data_l = ap_data_luma(uv);
    vec4 outc;
    float outl;
    ap_contribution_raw(uv, prev, prev_l, data, data_l, outc, outl);
    if (u_pass < 0.5) gl_FragColor = vec4(ap_pack_color_hi(outc.rgb), outc.a);
    else gl_FragColor = ap_pack_meta(outl, outc.rgb);
}
#else
vec4 ap_contribution(vec2 uv, vec4 data_color, float data_luma);
void main() {
    vec2 uv = vec2(v_uv.x, 1.0 - v_uv.y);
    vec4 prev = ap_prev_color(uv);
    float prev_l = ap_prev_luma(uv);
    vec4 data = ap_data_color(uv);
    float data_l = ap_data_luma(uv);
    vec4 c = ap_contribution(uv, data, data_l);
    float k = c.a * clamp(u_amount, 0.0, 1.0);
    vec3 blended = ap_blend_mode(prev.rgb, c.rgb, u_blend);
    vec4 outc = vec4(mix(prev.rgb, blended, k), max(prev.a, clamp(k, 0.0, 1.0)));
    float outl = max(prev_l, k);
    if (u_pass < 0.5) gl_FragColor = vec4(ap_pack_color_hi(outc.rgb), outc.a);
    else gl_FragColor = ap_pack_meta(outl, outc.rgb);
}
#endif
