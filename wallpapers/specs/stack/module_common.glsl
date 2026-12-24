precision highp float;
varying vec2 v_uv;
uniform vec2 u_grid, u_size, u_monitor_pos, u_global_min, u_global_max, u_global_pointer;
uniform float u_time, u_direction, u_amount, u_blend, u_pass;
uniform sampler2D u_prev_color, u_prev_luma, u_data_color, u_data_luma;
// Audio bus: scalars 0..1 and a 64x1 8-bit log-band texture.
// Slow-release copies share the same attack with a tau 0.25 s release; base
// effects use the fast envelopes and the wave afterimage blends fast/slow
// history. A recent-audio history ring is also exposed:
// u_audio_history is a 68x96 RGBA8 texture sampled at 32 Hz over ~3 s.
// Columns 0..63: R=fast band, G=slow band; columns 64..67: R/G = fast/slow
// level, bass, mid, treble. u_audio_history_meta = (write_pos, count, rate,
// frames). Age 0 is the newest row. Helpers return vec2(fast, slow).
uniform sampler2D u_spectrum;
uniform float u_audio_level, u_audio_bass, u_audio_mid, u_audio_treble;
uniform float u_audio_level_slow, u_audio_bass_slow, u_audio_mid_slow, u_audio_treble_slow;
// Continuous audio scalars (0..1, zero in silence): centroid = energy-weighted
// mean band index / 63 (bass -> treble); spread = spectral flatness/entropy +
// treble dominance + weak bass; fullness = band occupancy + level.
uniform float u_audio_centroid, u_audio_spread, u_audio_fullness;
// Volume-independent spectral palette scalars: occupancy = soft fraction
// of active bands relative to the strongest band; region energy shares
// (bass <=250 Hz, mid <=2 kHz, treble >2 kHz), zero in silence.
uniform float u_audio_occupancy, u_audio_bass_share, u_audio_mid_share, u_audio_treble_share;
// Dynamics scalar d in 0..1 (ppp -> 0, fff -> 1; 0.5 neutral), zero in
// silence: drives palette vividness/richness and dynamic brightness.
uniform float u_audio_dynamics;
// Audio presence envelope P in 0..1: smoothed activity signal
// (attack tau 0.050 s, finite 0.46 s release, exact 0 in silence). The
// visualizer fades palette weight, dynamic brightness excursion and the
// active path with P so the whole grade enters/leaves together.
uniform float u_audio_presence;
// Active module node screen-space extent in mm (all modules): layer scope =
// axis-aligned bounds of the rotated layer rectangle; Global Layer = canvas
// bounds (u_global_min..u_global_max).
uniform vec2 u_node_min, u_node_max;
uniform sampler2D u_audio_history;
uniform vec4 u_audio_history_meta;
uniform float u_audio_history_active;

vec2 ap_tex(vec2 uv) { return vec2(uv.x, 1.0 - uv.y); }
// Buffer packing: color texture RGBA8 = RGB high 8 bits + coverage A;
// meta texture RGBA8 = luma16 (RG) + colour low 5 bits per channel (BA,
// 15 bits in a float code). Two RGBA8 textures per buffer, 13-bit colour,
// 16-bit luma, 8-bit coverage.
float ap_byte(float v) { return floor(clamp(v, 0.0, 1.0) * 255.0 + 0.5); }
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
vec3 ap_decode_rgb(vec4 ct, vec4 mt) {
    vec3 hi = floor(clamp(ct.rgb, 0.0, 1.0) * 255.0 + 0.5);
    float cb = ap_byte(mt.b);
    float ca = ap_byte(mt.a);
    float code = cb + ca * 256.0;
    float r5 = code - floor(code / 32.0) * 32.0;
    float g5 = mod(floor(code / 32.0), 32.0);
    float b5 = floor(code / 1024.0);
    return (hi * 32.0 + vec3(r5, g5, b5)) / 8191.0;
}
float ap_decode_luma(vec4 mt) {
    float hi = ap_byte(mt.r);
    float lo = ap_byte(mt.g);
    return (hi * 256.0 + lo) / 65535.0;
}
vec4 ap_prev_color(vec2 uv) {
    vec2 t = ap_tex(uv);
    vec4 c = texture2D(u_prev_color, t);
    vec4 m = texture2D(u_prev_luma, t);
    return vec4(ap_decode_rgb(c, m), c.a);
}
float ap_prev_luma(vec2 uv) { return ap_decode_luma(texture2D(u_prev_luma, ap_tex(uv))); }
vec4 ap_data_color(vec2 uv) {
    vec2 t = ap_tex(uv);
    vec4 c = texture2D(u_data_color, t);
    vec4 m = texture2D(u_data_luma, t);
    return vec4(ap_decode_rgb(c, m), c.a);
}
float ap_data_luma(vec2 uv) { return ap_decode_luma(texture2D(u_data_luma, ap_tex(uv))); }
// Bilinear sampling of the packed Previous buffers at a fractional cell uv:
// decodes RGB+coverage (ap_prev_bilinear) and luma (ap_prev_luma_bilinear)
// from the four nearest cell centres, clamped to the cell grid.
vec4 ap_prev_fetch_cell(vec2 cell) {
    vec2 grid = max(u_grid, vec2(1.0));
    vec2 c = clamp(cell, vec2(0.0), grid - 1.0);
    vec2 tc = (c + 0.5) / grid;   // already texture-space (y-up) cell coordinates
    vec4 ct = texture2D(u_prev_color, tc);
    vec4 mt = texture2D(u_prev_luma, tc);
    return vec4(ap_decode_rgb(ct, mt), ct.a);
}
float ap_prev_fetch_luma(vec2 cell) {
    vec2 grid = max(u_grid, vec2(1.0));
    vec2 c = clamp(cell, vec2(0.0), grid - 1.0);
    return ap_decode_luma(texture2D(u_prev_luma, (c + 0.5) / grid));
}
vec4 ap_prev_bilinear(vec2 uv) {
    vec2 grid = max(u_grid, vec2(1.0));
    vec2 p = ap_tex(uv) * grid - 0.5;
    vec2 i0 = floor(p);
    vec2 f = p - i0;
    vec4 c00 = ap_prev_fetch_cell(i0);
    vec4 c10 = ap_prev_fetch_cell(i0 + vec2(1.0, 0.0));
    vec4 c01 = ap_prev_fetch_cell(i0 + vec2(0.0, 1.0));
    vec4 c11 = ap_prev_fetch_cell(i0 + vec2(1.0, 1.0));
    return mix(mix(c00, c10, f.x), mix(c01, c11, f.x), f.y);
}
float ap_prev_luma_bilinear(vec2 uv) {
    vec2 grid = max(u_grid, vec2(1.0));
    vec2 p = ap_tex(uv) * grid - 0.5;
    vec2 i0 = floor(p);
    vec2 f = p - i0;
    float l00 = ap_prev_fetch_luma(i0);
    float l10 = ap_prev_fetch_luma(i0 + vec2(1.0, 0.0));
    float l01 = ap_prev_fetch_luma(i0 + vec2(0.0, 1.0));
    float l11 = ap_prev_fetch_luma(i0 + vec2(1.0, 1.0));
    return mix(mix(l00, l10, f.x), mix(l01, l11, f.x), f.y);
}
// Bilinear sampling of the packed Data buffers at a fractional cell uv
// (decodes RGB+coverage; used for dispersion / wave source samples),
// clamped to the cell grid.
vec4 ap_data_fetch_cell(vec2 cell) {
    vec2 grid = max(u_grid, vec2(1.0));
    vec2 c = clamp(cell, vec2(0.0), grid - 1.0);
    vec2 tc = (c + 0.5) / grid;
    vec4 ct = texture2D(u_data_color, tc);
    vec4 mt = texture2D(u_data_luma, tc);
    return vec4(ap_decode_rgb(ct, mt), ct.a);
}
vec4 ap_data_bilinear(vec2 uv) {
    vec2 grid = max(u_grid, vec2(1.0));
    vec2 p = ap_tex(uv) * grid - 0.5;
    vec2 i0 = floor(p);
    vec2 f = p - i0;
    vec4 c00 = ap_data_fetch_cell(i0);
    vec4 c10 = ap_data_fetch_cell(i0 + vec2(1.0, 0.0));
    vec4 c01 = ap_data_fetch_cell(i0 + vec2(0.0, 1.0));
    vec4 c11 = ap_data_fetch_cell(i0 + vec2(1.0, 1.0));
    return mix(mix(c00, c10, f.x), mix(c01, c11, f.x), f.y);
}
// Bilinear luma sampling of the Data input (highlight field and streak
// gather), clamped to the cell grid.
float ap_data_fetch_luma(vec2 cell) {
    vec2 grid = max(u_grid, vec2(1.0));
    vec2 c = clamp(cell, vec2(0.0), grid - 1.0);
    return ap_decode_luma(texture2D(u_data_luma, (c + 0.5) / grid));
}
float ap_data_luma_bilinear(vec2 uv) {
    vec2 grid = max(u_grid, vec2(1.0));
    vec2 p = ap_tex(uv) * grid - 0.5;
    vec2 i0 = floor(p);
    vec2 f = p - i0;
    float l00 = ap_data_fetch_luma(i0);
    float l10 = ap_data_fetch_luma(i0 + vec2(1.0, 0.0));
    float l01 = ap_data_fetch_luma(i0 + vec2(0.0, 1.0));
    float l11 = ap_data_fetch_luma(i0 + vec2(1.0, 1.0));
    return mix(mix(l00, l10, f.x), mix(l01, l11, f.x), f.y);
}
float ap_luma(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }
vec3 ap_blend_mode(vec3 base, vec3 top, float mode) {
    if (mode < 0.5) return top;
    if (mode < 1.5) return base + top;
    if (mode < 2.5) return base * top;
    if (mode < 3.5) return 1.0 - (1.0 - base) * (1.0 - top);
    if (mode < 4.5) return mix(2.0 * base * top, 1.0 - 2.0 * (1.0 - base) * (1.0 - top), step(0.5, base));
    return abs(base - top);
}

// Shared helpers for module shaders. `uv` is the logical top-left cell uv
// (y down) used by layer_source.glsl.
float ap_hash(float n) { return fract(sin(n) * 43758.5453123); }
float ap_hash2(vec2 p) { return fract(sin(dot(p, vec2(127.1, 311.7))) * 43758.5453123); }
float ap_noise2(vec2 p) {
    vec2 i = floor(p); vec2 f = fract(p);
    vec2 u = f * f * (3.0 - 2.0 * f);
    return mix(mix(ap_hash2(i + vec2(0.0, 0.0)), ap_hash2(i + vec2(1.0, 0.0)), u.x),
               mix(ap_hash2(i + vec2(0.0, 1.0)), ap_hash2(i + vec2(1.0, 1.0)), u.x), u.y);
}
vec2 ap_global_px(vec2 uv) { return uv * u_size + u_monitor_pos; }
vec2 ap_screen_uv(vec2 gpx) { return (gpx - u_global_min) / (u_global_max - u_global_min); }
vec2 ap_gpx_to_uv(vec2 gpx) { return (gpx - u_monitor_pos) / u_size; }
// One isotropic rotated-mm frame about the canvas center.
// ap_dir_mm rotates global physical-mm coordinates about the canvas center
// (the legacy rotated-mm frame; direction 0 is the identity).
// ap_dir_extent returns the half-extents of the rotated canvas bounding box:
//   hx = (|cos|*W + |sin|*H)/2, hy = (|sin|*W + |cos|*H)/2
// so every canvas point maps into 0..1 for every direction/aspect ratio.
vec2 ap_dir_mm(vec2 gpx) {
    vec2 global_center = u_global_min + (u_global_max - u_global_min) * 0.5;
    vec2 centered_px = gpx - global_center;
    float ang = radians(u_direction);
    float cosA = cos(ang), sinA = sin(ang);
    vec2 rot_px = vec2(centered_px.x * cosA - centered_px.y * sinA,
                       centered_px.x * sinA + centered_px.y * cosA);
    return rot_px + global_center;
}
vec2 ap_dir_extent() {
    vec2 gs = max(u_global_max - u_global_min, vec2(0.0001));
    float ang = radians(u_direction);
    float ca = abs(cos(ang)), sa = abs(sin(ang));
    return vec2(ca * gs.x + sa * gs.y, sa * gs.x + ca * gs.y) * 0.5;
}
// Audio helpers for modules: band 0..63 (30 Hz..16 kHz) and scalar selector
// 0=level, 1=bass, 2=mid, 3=treble.
float ap_audio_band(int index) {
    int i = index < 0 ? 0 : (index > 63 ? 63 : index);
    return texture2D(u_spectrum, vec2((float(i) + 0.5) / 64.0, 0.5)).r;
}
float ap_audio_select(float selector) {
    if (selector < 0.5) return u_audio_level;
    if (selector < 1.5) return u_audio_bass;
    if (selector < 2.5) return u_audio_mid;
    return u_audio_treble;
}
vec2 ap_audio_history_sample(int col, int lag) {
    float count = u_audio_history_meta.y;
    if (float(lag) >= count) return vec2(0.0);
    float cap = max(u_audio_history_meta.w, 1.0);
    float idx = mod(u_audio_history_meta.x - 1.0 - float(lag), cap);
    vec2 uv = vec2((float(col) + 0.5) / 68.0, (floor(idx) + 0.5) / 96.0);
    vec4 t = texture2D(u_audio_history, uv);
    return vec2(t.r, t.g);
}
vec2 ap_audio_history_at(int col, float age) {
    float rate = max(u_audio_history_meta.z, 1.0);
    float af = clamp(age, 0.0, 10.0) * rate;
    int i0 = int(floor(af));
    float fr = af - float(i0);
    vec2 a = ap_audio_history_sample(col, i0);
    vec2 b = ap_audio_history_sample(col, i0 + 1);
    return mix(a, b, fr);
}
// (fast, slow) log band 0..63 at age seconds ago.
vec2 ap_audio_history_band(int band, float age) {
    int b = band < 0 ? 0 : (band > 63 ? 63 : band);
    return ap_audio_history_at(b, age);
}
// (fast, slow) scalar at age seconds ago: 0 level, 1 bass, 2 mid, 3 treble.
vec2 ap_audio_history_scalar(int which, float age) {
    int w = which < 0 ? 0 : (which > 3 ? 3 : which);
    return ap_audio_history_at(64 + w, age);
}
// Isotropic rotated-mm coordinate normalized by the rotated canvas extents
// (0..1 over the whole rotated bounding box). Physical mm offsets are rotated
// about the canvas center and divided by hx=(|cos|*W+|sin|*H)/2,
// hy=(|sin|*W+|cos|*H)/2; every canvas point maps into 0..1 at every angle and
// aspect ratio. Written in normalized coordinates with axis scale factors so
// direction 0 collapses to the legacy expression bit-for-bit.
vec2 ap_dir_uv(vec2 screen_uv) {
    vec2 gs = max(u_global_max - u_global_min, vec2(0.0001));
    float W = gs.x, H = gs.y;
    float ang = radians(u_direction);
    float cosA = cos(ang), sinA = sin(ang);
    float Wr = max(abs(cosA) * W + abs(sinA) * H, 0.0001);
    float Hr = max(abs(sinA) * W + abs(cosA) * H, 0.0001);
    vec2 cuv = screen_uv - 0.5;
    float ax = (W * cosA) / Wr;
    float bx = (H * sinA) / Wr;
    float ay = (W * sinA) / Hr;
    float by = (H * cosA) / Hr;
    return vec2(0.5 + cuv.x * ax - cuv.y * bx,
                0.5 + cuv.x * ay + cuv.y * by);
}
