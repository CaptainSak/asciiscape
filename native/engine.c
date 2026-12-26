// asciiscape-engine: runs the built-in presets and JSON specs. A two-pass renderer
// (a cell() shader per character, then glyphs from an atlas) on EGL + OpenGL ES 2,
// in a wlr-layer-shell background surface on every monitor.
// Requires a Wayland compositor advertising zwlr_layer_shell_v1 (verified on Hyprland;
// other wlr-layer-shell compositors are expected to work but are not verified here).
// Compositors without wlr-layer-shell (e.g. GNOME/Mutter) cannot host wallpapers.
//
// usage: asciiscape-engine PRESET
//        asciiscape-engine --spec WALLPAPER.json --lib DIR   (DIR holds media.glsl; see spec.c)
//        ... --snapshot OUT.png [--size 1920x1080] [--seconds 3] [--pointer X,Y]
//            render offscreen, without a compositor: previews, thumbnails and tests.
//        ... --snapshot - --record FPS [--warmup S] ...
//            write --seconds of raw RGBA frames to stdout instead (e.g. piped to ffmpeg).
//        ... (daemon mode)
//            listens on the abstract Unix socket asciiscape-preview-<uid> and serves
//            single offscreen preview frames to the GUI on request.
// Settings come from $XDG_CONFIG_HOME/asciiscape/engine.json and are re-read when it changes.
// A line "pause [OUTPUT...]" on stdin or the preview socket sets which monitors stop
// drawing. On Hyprland the engine also detects fullscreen clients itself (hyprctl when
// HYPRLAND_INSTANCE_SIGNATURE is set) and pauses the affected outputs.
// Output frames present with swap interval 0 (SWAP_INTERVAL_POLICY) so a compositor
// withholding presentation feedback for an occluded layer surface cannot stall the loop.
// Runtime counters are exposed on the abstract socket asciiscape-stats-<uid> and `--info`.
#define _GNU_SOURCE
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <pango/pangocairo.h>
#include <wayland-client.h>
#include <wayland-egl.h>
#include "engine.h"
#include "json.h"
#include "spec.h"
#include "audio.h"
#include "stack.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "fractional-scale-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "cursor-shape-v1-client-protocol.h"

#ifndef ASCIISCAPE_VERSION
#define ASCIISCAPE_VERSION "0.0.0"
#endif

// Shared shader resources (generated header).
#include "shaders.h"
#define PAD 3
#define MAX_TEXTURES 4
#define MAX_CLICKS 8

// Active present policy: swap interval 0 for every presented frame.
// There is no reliable visibility signal for wlr-layer-shell surfaces; NVIDIA's
// swap interval 1 waits for wp_presentation_feedback.presented and blocks the
// whole main loop when a fullscreen window covers the surface. The per-surface
// swap_interval plumbing is kept so the policy can change later.
#define SWAP_INTERVAL_POLICY 0

struct output;
struct frame_cb_ctx { struct output *o; unsigned gen; };
struct log_rate { double last; unsigned suppressed; };

struct output {
    struct wl_list link;
    uint32_t global;
    struct wl_output *wl;
    int wl_version;              // version bound on wl_output (release needs >= 3)
    char name[64];
    struct wl_surface *surface;
    struct zwlr_layer_surface_v1 *layer;
    struct wp_viewport *viewport;
    struct wp_fractional_scale_v1 *fractional;
    struct wl_egl_window *egl_window;
    EGLSurface egl;
    int width, height, buf_w, buf_h;   // logical size; drawn size (scale x quality)
    int32_t pos_x, pos_y;
    int32_t geom_w_mm, geom_h_mm;   // physical size from EDID (wl_output.geometry)
    double scale;
    int configured, dirty, frame_pending, paused;
    // Frame-callback watchdog + non-blocking starved path. Hyprland
    // withholds wl_surface.frame callbacks/buffer release for a layer surface
    // occluded by a fullscreen window. Track when a frame was requested; if it
    // stays pending past FRAME_PENDING_TIMEOUT the watchdog releases the gate
    // (frame_starved). Starved outputs probe at STARVED_PROBE_FPS with swap
    // interval 0, keep one generation-tracked callback outstanding, and resume
    // normal callback-gated pacing when a current-generation callback arrives.
    int frame_starved;
    int redraw;
    double frame_pending_since;
    unsigned frame_gen;          // callback generation (only current clears state)
    struct wl_callback *frame_cb;
    struct frame_cb_ctx frame_ctx;
    int swap_interval;           // last eglSwapInterval set for this surface
    double last, previous;
    struct log_rate log_starved, log_recovered, log_pause, log_slow;
    GLuint cells, atlas, data, fbo;
    struct stack_state *sstack;
    GLuint depth_tex;
    GLuint layer_tex[4];
    GLuint layer_depth_tex[4];
    int preview;               // preview-local offscreen output (not in the outputs list)
    int bypass;                // preview bypass: plain composite scan
    int fixed_w, fixed_h;      // buffer size for preview outputs
    int has_global_bounds;     // use the per-request preview bounds instead of spec/output bounds
    int global_bounds[4];      // min_x, min_y, max_x, max_y in mm
    GLuint target_fbo;         // where the glyph pass renders (0 = default framebuffer)
    char layer_src[4][1024];   // what layer_tex/depth_tex hold, so setup() can skip re-decoding
    long layer_stamp[4];
    char depth_src[4][1024];
    long depth_stamp[4];
    float cell_w, cell_h, tile, atlas_w, atlas_h;
    struct { char name[32]; GLuint tex; int w, h; } textures[MAX_TEXTURES];
    int ntextures;
    float layer_size[4][2];
    struct pointer pointer;

    struct scene scene;
    int transform;
    float phys_x_mm, phys_y_mm, phys_w_mm, phys_h_mm;
};

// One preview client at a time. The listener and client fds are polled by the main loop;
// a request produces exactly one offscreen frame from the daemon's GL context.
struct preview_state {
    struct output o;
    int inited, dirty;
    unsigned gen;
    int geom_min_x, geom_min_y, geom_max_x, geom_max_y;
    int geom_buf_w, geom_buf_h;
    GLuint capture_tex, capture_fbo;
    int capture_w, capture_h;
    unsigned char *send_buf;
    size_t send_cap, send_len, send_off;
    unsigned char *row_buf;
    size_t row_cap;
    int listen_fd, client_fd;
    char req_buf[256];
    size_t req_len;
    int pending;
    int req_bounds[4], req_max_dim, req_bypass;
    double last_render;
    int frame_w, frame_h;
};
static struct preview_state preview = {.listen_fd = -1, .client_fd = -1};
static unsigned preset_generation = 0;

static const char CPU_CELL[] = "vec4 cell(vec2 uv){return texture2D(u_data,uv);}";
static const char EXPORT_MAIN[] = "void main(){vec4 c=cell(vec2(v_uv.x,1.0-v_uv.y));gl_FragColor=vec4(clamp(c.rgb,0.0,1.0),1.0);}";

static const struct preset *P;
static struct wl_display *display;
static struct wl_compositor *compositor;
static struct zwlr_layer_shell_v1 *layer_shell;
static struct wp_fractional_scale_manager_v1 *fractional_manager;
static struct wp_viewporter *viewporter;
static struct wp_cursor_shape_manager_v1 *cursor_manager;
static struct wl_seat *seat;
static struct wl_pointer *wl_pointer;
static struct output *pointer_output;

static struct { float x, y; double time; } g_trail[16];
static int g_ntrail = 0;
static struct wl_list outputs;
static int globals_ready;

static EGLDisplay egl_display;
static EGLConfig egl_config;
static EGLContext egl_context;

// Runtime counters / logging state (exposed over the stats socket and --info).
static struct {
    unsigned long long frames, starved, recovered, slow_swaps;
    double max_swap_ms;
} g_stats;
static int g_logs_enabled = 1;
static int stats_listen_fd = -1;
static void output_set_swap_interval(struct output *o, int interval);
static GLuint cell_prog, glyph_prog, lut_tex, quad;
static GLuint g_empty_depth = 0;   // 1x1 zero, bound to unused per-layer depth units
static struct {
    GLint u_layers_rect, u_layers_transform, u_layers_rotation, u_layers_blend, u_layers_size;
    GLint u_layers_color, u_layers_color_fx, u_layers_duotone_shadow, u_layers_duotone_high;
    GLint u_time, u_grid, u_size, u_aspect, u_monitor_pos, u_monitor_scale;
    GLint u_global_min, u_global_max, u_pointer, u_global_pointer, u_velocity;
    GLint u_down, u_strength, u_idle, u_clicks, u_trail;
    GLint u_layer0, u_layer1, u_layer2, u_layer3;
    GLint u_layer0_depth, u_layer1_depth, u_layer2_depth, u_layer3_depth;
} U;
static struct {
    GLint grid, cell, atlasSize, tile, pad, time;
} GU;
static float background[3];
static const char *spec_path, *lib_dir = ".";
static const char *image_path = NULL;
static const char *depth_path = NULL;
struct monitor_media {
    char name[64];
    char image_path[1024];
    char depth_path[1024];
};
static struct monitor_media m_media[16];
static int m_media_count = 0;
static char spec_shader[4096];   // the spec's shader file, when it has one
static const struct preset *pending;   // a reloaded spec waiting for a GL context to compile in
static const char *snapshot;           // render once to this PNG instead of running
static bool export_base = false;
static int global_min_x = 999999, global_min_y = 999999, global_max_x = -999999, global_max_y = -999999;

static float g_global_pointer_x = 0.0f;
static float g_global_pointer_y = 0.0f;
static struct { float x, y; double time; } g_clicks[MAX_CLICKS];
static int g_nclicks = 0;
// Snapshot-only test state: --click X,Y,AGE (normalized output position, seconds).
static struct { float x, y, age; } g_test_clicks[MAX_CLICKS];
static int g_ntest_clicks = 0;
// Snapshot-only test state: --trail X,Y,AGE (normalized output position, seconds).
static struct { float x, y, age; } g_test_trail[16];
static int g_ntest_trail = 0;

static struct { double fps, idle_fps, quality, pointer, speed; int clicks; } options = {24, 12, 1, 1, 1, 0};   // speed: calm < 1 < lively
static char engine_json[4096];

static struct { char name[64]; GLint loc; } uniform_cache[64];
static int uniform_cache_count = 0;

static GLint get_cached_uniform(const char *name) {
    for (int i = 0; i < uniform_cache_count; i++) {
        if (!strcmp(uniform_cache[i].name, name)) return uniform_cache[i].loc;
    }
    if (uniform_cache_count < 64) {
        snprintf(uniform_cache[uniform_cache_count].name, sizeof(uniform_cache[0].name), "%s", name);
        uniform_cache[uniform_cache_count].loc = glGetUniformLocation(cell_prog, name);
        return uniform_cache[uniform_cache_count++].loc;
    }
    return glGetUniformLocation(cell_prog, name);
}

static volatile sig_atomic_t quit_requested = 0;
static void on_quit_signal(int sig) { (void)sig; quit_requested = 1; }

static double now_seconds(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static double clampd(double v, double lo, double hi) { return v < lo ? lo : v > hi ? hi : v; }

// Saved uniform state for the shared programs: a preview render reuses the wallpaper's
// programs, so every uniform it touches is snapshotted first and put back afterwards.
#define MAX_PROG_UNIS 256
struct uni_state { GLint loc; GLenum type; int n, is_int, is_mat; GLfloat f[16]; GLint i[16]; };
struct uni_cache { GLuint prog; int count; struct uni_state items[MAX_PROG_UNIS]; };
static struct uni_cache cell_unis, glyph_unis;

static void cache_uniforms(struct uni_cache *c, GLuint prog) {
    c->prog = prog; c->count = 0;
    if (!prog) return;
    GLint count = 0;
    glGetProgramiv(prog, GL_ACTIVE_UNIFORMS, &count);
    for (int a = 0; a < count && c->count < MAX_PROG_UNIS; a++) {
        char name[128]; GLenum type; GLint size; GLsizei len;
        glGetActiveUniform(prog, a, sizeof name, &len, &size, &type, name);
        int comps = 0, is_int = 0, is_mat = 0;
        switch (type) {
            case GL_FLOAT: comps = 1; break;
            case GL_FLOAT_VEC2: comps = 2; break;
            case GL_FLOAT_VEC3: comps = 3; break;
            case GL_FLOAT_VEC4: comps = 4; break;
            case GL_INT: case GL_BOOL: comps = 1; is_int = 1; break;
            case GL_INT_VEC2: case GL_BOOL_VEC2: comps = 2; is_int = 1; break;
            case GL_INT_VEC3: case GL_BOOL_VEC3: comps = 3; is_int = 1; break;
            case GL_INT_VEC4: case GL_BOOL_VEC4: comps = 4; is_int = 1; break;
            case GL_FLOAT_MAT2: comps = 4; is_mat = 1; break;
            case GL_FLOAT_MAT3: comps = 9; is_mat = 1; break;
            case GL_FLOAT_MAT4: comps = 16; is_mat = 1; break;
            default:
#ifdef GL_SAMPLER_2D
                if (type == GL_SAMPLER_2D || type == GL_SAMPLER_CUBE) { comps = 1; is_int = 1; }
#endif
                break;
        }
        if (!comps) continue;
        char base[128];
        snprintf(base, sizeof base, "%s", name);
        char *bracket = strchr(base, '[');
        if (bracket) *bracket = 0;
        for (GLint k = 0; k < size && c->count < MAX_PROG_UNIS; k++) {
            char key[160];
            if (size > 1) snprintf(key, sizeof key, "%s[%d]", base, (int)k);
            else snprintf(key, sizeof key, "%s", base);
            GLint loc = glGetUniformLocation(prog, key);
            if (loc < 0) continue;
            struct uni_state *u = &c->items[c->count++];
            memset(u, 0, sizeof *u);
            u->loc = loc; u->type = type; u->n = comps; u->is_int = is_int; u->is_mat = is_mat;
        }
    }
}

static void save_uniforms(const struct uni_cache *c) {
    if (!c->prog) return;
    for (int i = 0; i < c->count; i++) {
        const struct uni_state *u = &c->items[i];
        if (u->is_int) glGetUniformiv(c->prog, u->loc, (GLint *)u->i);
        else glGetUniformfv(c->prog, u->loc, (GLfloat *)u->f);
    }
}

static void restore_uniforms(const struct uni_cache *c) {
    if (!c->prog || !c->count) return;
    glUseProgram(c->prog);
    for (int i = 0; i < c->count; i++) {
        const struct uni_state *u = &c->items[i];
        if (u->is_mat) {
            if (u->type == GL_FLOAT_MAT2) glUniformMatrix2fv(u->loc, 1, GL_FALSE, u->f);
            else if (u->type == GL_FLOAT_MAT3) glUniformMatrix3fv(u->loc, 1, GL_FALSE, u->f);
            else glUniformMatrix4fv(u->loc, 1, GL_FALSE, u->f);
        } else if (u->is_int) {
            if (u->n == 1) glUniform1iv(u->loc, 1, u->i);
            else if (u->n == 2) glUniform2iv(u->loc, 1, u->i);
            else if (u->n == 3) glUniform3iv(u->loc, 1, u->i);
            else glUniform4iv(u->loc, 1, u->i);
        } else {
            if (u->n == 1) glUniform1fv(u->loc, 1, u->f);
            else if (u->n == 2) glUniform2fv(u->loc, 1, u->f);
            else if (u->n == 3) glUniform3fv(u->loc, 1, u->f);
            else glUniform4fv(u->loc, 1, u->f);
        }
    }
}


// engine.json is flat JSON written by the launcher; read its numbers without a JSON library.
static int load_options(void) {
    char text[4096] = "";
    FILE *f = fopen(engine_json, "r");
    if (f) { text[fread(text, 1, sizeof text - 1, f)] = 0; fclose(f); }
    double quality = options.quality;
    const char *keys[] = {"\"fps\"", "\"idleFps\"", "\"quality\"", "\"pointer\"", "\"speed\""};
    double *values[] = {&options.fps, &options.idle_fps, &options.quality, &options.pointer, &options.speed};
    for (int i = 0; i < 5; i++) {
        char *at = strstr(text, keys[i]);
        if (at && (at = strchr(at, ':'))) *values[i] = strtod(at + 1, NULL);
    }
    options.fps = clampd(options.fps, 1, 60);
    options.idle_fps = clampd(options.idle_fps, 1, options.fps);
    options.quality = clampd(options.quality, .5, 2);
    options.pointer = clampd(options.pointer, 0, 2);
    options.speed = clampd(options.speed, .1, 2);
    char *clicks = strstr(text, "\"clicks\"");   // click effects (ripples) are opt-in
    options.clicks = clicks && (clicks = strchr(clicks, ':')) && !strncmp(clicks + 1 + strspn(clicks + 1, " \t"), "true", 4);
    return quality != options.quality;
}

// ---- GL helpers
// Compile and link; 0 (with the error on stderr) if the shader is broken.
static GLuint program(const char *const *parts, int n) {
    const char *vertex = QUAD;
    GLuint p = glCreateProgram(), shaders[2] = {glCreateShader(GL_VERTEX_SHADER), glCreateShader(GL_FRAGMENT_SHADER)};
    glShaderSource(shaders[0], 1, &vertex, NULL);
    glShaderSource(shaders[1], n, parts, NULL);
    GLint ok = 1;
    char log[4096];
    for (int i = 0; i < 2 && ok; i++) {
        glCompileShader(shaders[i]);
        glGetShaderiv(shaders[i], GL_COMPILE_STATUS, &ok);
        if (!ok) { glGetShaderInfoLog(shaders[i], sizeof log, NULL, log); fprintf(stderr, "asciiscape-engine: shader error:\n%s", log); }
        glAttachShader(p, shaders[i]);
    }
    if (ok) {
        glBindAttribLocation(p, 0, "p");
        glLinkProgram(p);
        glGetProgramiv(p, GL_LINK_STATUS, &ok);
        if (!ok) { glGetProgramInfoLog(p, sizeof log, NULL, log); fprintf(stderr, "asciiscape-engine: shader link error:\n%s", log); }
    }
    glDeleteShader(shaders[0]); glDeleteShader(shaders[1]);
    if (!ok) { glDeleteProgram(p); return 0; }
    return p;
}

static GLuint texture(GLenum filter) {
    GLuint t;
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
    return t;
}

static GLuint g_audio_tex = 0;
static unsigned char g_audio_tex_px[64];
static int g_audio_tex_has = 0;

static GLuint audio_spectrum_texture(const float *bands) {
    unsigned char px[64];
    int changed = !g_audio_tex_has || !g_audio_tex;
    for (int i = 0; i < 64; i++) {
        float v = bands ? bands[i] : 0.0f;
        if (v < 0) v = 0;
        if (v > 1) v = 1;
        px[i] = (unsigned char)(v * 255.0f + 0.5f);
        if (px[i] != g_audio_tex_px[i]) changed = 1;
    }
    if (g_audio_tex && !changed) return g_audio_tex;
    GLint prev_active = GL_TEXTURE0, prev_bind = 0;
    glGetIntegerv(GL_ACTIVE_TEXTURE, &prev_active);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_bind);
    if (!g_audio_tex) {
        g_audio_tex = texture(GL_NEAREST);
    }
    glBindTexture(GL_TEXTURE_2D, g_audio_tex);
    if (!g_audio_tex_has) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, 64, 1, 0, GL_LUMINANCE, GL_UNSIGNED_BYTE, px);
        g_audio_tex_has = 1;
    } else {
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 64, 1, GL_LUMINANCE, GL_UNSIGNED_BYTE, px);
    }
    memcpy(g_audio_tex_px, px, 64);
    glBindTexture(GL_TEXTURE_2D, (GLuint)prev_bind);
    glActiveTexture(prev_active);
    return g_audio_tex;
}

static GLuint g_audio_hist_tex = 0;
static int g_audio_hist_version = -1;

static GLuint audio_history_texture(void) {
    int version = 0;
    const unsigned char *px = audio_history_pixels(&version);
    if (g_audio_hist_tex && version == g_audio_hist_version) return g_audio_hist_tex;
    GLint prev_active = GL_TEXTURE0, prev_bind = 0;
    glGetIntegerv(GL_ACTIVE_TEXTURE, &prev_active);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_bind);
    if (!g_audio_hist_tex) {
        g_audio_hist_tex = texture(GL_NEAREST);
        glBindTexture(GL_TEXTURE_2D, g_audio_hist_tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, AUDIO_HISTORY_COLS, AUDIO_HISTORY_FRAMES,
                     0, GL_RGBA, GL_UNSIGNED_BYTE, px);
    } else {
        glBindTexture(GL_TEXTURE_2D, g_audio_hist_tex);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, AUDIO_HISTORY_COLS, AUDIO_HISTORY_FRAMES,
                        GL_RGBA, GL_UNSIGNED_BYTE, px);
    }
    g_audio_hist_version = version;
    glBindTexture(GL_TEXTURE_2D, (GLuint)prev_bind);
    glActiveTexture(prev_active);
    return g_audio_hist_tex;
}

// Audio capture is needed when any enabled module is audio-sensitive or any
// layer uses depth-driven inflation (which reads the bass envelope).
static int preset_audio_required(const struct preset *p) {
    if (!p) return 0;
    if (p->stack && stack_audio_required(p->stack)) return 1;
    for (int i = 0; i < p->nlayers && i < 4; i++)
        if (p->layers[i].inflate > 0.0f) return 1;
    return 0;
}

static int glyph_count(const struct preset *p) {
    int n = 0;
    for (const char *c = p->charset; *c; c = g_utf8_next_char(c)) n++;
    return n > 256 ? 256 : n;
}

static uint8_t hex(const char *s) { char b[3] = {s[0], s[1], 0}; return strtol(b, NULL, 16); }

// Make `p` the preset being drawn: compile its cell program. Keeps the current one if it fails.
static char *compiled_cell_glsl = NULL;   // the exact fragment source cell_prog was built from

static int use_preset(const struct preset *p) {
    if (p->stack) {
        if (!stack_prepare(p->stack)) return 0;
        P = p;
        if (spec_path) spec_use(p);
        for (int i = 0; i < 3; i++) background[i] = hex(p->background + 1 + i * 2) / 255.f;
        glUseProgram(glyph_prog);
        glUniform3fv(glGetUniformLocation(glyph_prog, "bg"), 1, background);
        glUniform1f(glGetUniformLocation(glyph_prog, "fill"), p->fill);
        glUniform1f(glGetUniformLocation(glyph_prog, "glyphs"), glyph_count(p));
        glUniform1f(glGetUniformLocation(glyph_prog, "shape"), p->shape);
        glUniform4fv(glGetUniformLocation(glyph_prog, "fxA"), 1, p->fx);
        glUniform4fv(glGetUniformLocation(glyph_prog, "fxB"), 1, p->fx + 4);
        glUniform4fv(glGetUniformLocation(glyph_prog, "fxC"), 1, p->fx + 8);
        glUniform4fv(glGetUniformLocation(glyph_prog, "fxD"), 1, p->fx + 12);
        glUniform4fv(glGetUniformLocation(glyph_prog, "fxE"), 1, p->fx + 16);
        if (p->lut) {
            glActiveTexture(GL_TEXTURE3);
            if (!lut_tex) lut_tex = texture(GL_NEAREST);
            glBindTexture(GL_TEXTURE_2D, lut_tex);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_ALPHA, 256, 1, 0, GL_ALPHA, GL_UNSIGNED_BYTE, p->lut);
        }
        preset_generation++;
        return 1;
    }
    const char *glsl = p->glsl ? p->glsl : CPU_CELL;
    // Structural reloads are frequent (every cell, charset or layout change) and almost
    // always carry the same shader text. Rebuilding a byte-identical program costs ~27 ms
    // and leaks driver-side bookkeeping on every cycle, so keep the program when the
    // fragment source has not changed.
    if (!cell_prog || !compiled_cell_glsl || strcmp(compiled_cell_glsl, glsl)) {
        const char *parts[] = {HEADER, glsl, export_base ? EXPORT_MAIN : CELL_MAIN};
        GLuint next = program(parts, 3);
        if (!next) return 0;
        if (cell_prog) glDeleteProgram(cell_prog);
        cell_prog = next;
        free(compiled_cell_glsl);
        compiled_cell_glsl = strdup(glsl);
    }
    cache_uniforms(&cell_unis, cell_prog);
    P = p;
    if (spec_path) spec_use(p);
    for (int i = 0; i < 3; i++) background[i] = hex(P->background + 1 + i * 2) / 255.f;
    glUseProgram(glyph_prog);
    glUniform3fv(glGetUniformLocation(glyph_prog, "bg"), 1, background);
    glUniform1f(glGetUniformLocation(glyph_prog, "fill"), P->fill);
    glUniform1f(glGetUniformLocation(glyph_prog, "glyphs"), glyph_count(P));
    glUniform1f(glGetUniformLocation(glyph_prog, "shape"), P->shape);
    glUniform4fv(glGetUniformLocation(glyph_prog, "fxA"), 1, P->fx);
    glUniform4fv(glGetUniformLocation(glyph_prog, "fxB"), 1, P->fx + 4);
    glUniform4fv(glGetUniformLocation(glyph_prog, "fxC"), 1, P->fx + 8);
    glUniform4fv(glGetUniformLocation(glyph_prog, "fxD"), 1, P->fx + 12);
    glUniform4fv(glGetUniformLocation(glyph_prog, "fxE"), 1, P->fx + 16);
    glUseProgram(cell_prog);
    uniform_cache_count = 0;
    U.u_layers_rect = glGetUniformLocation(cell_prog, "u_layers_rect");
    U.u_layers_transform = glGetUniformLocation(cell_prog, "u_layers_transform");
    U.u_layers_rotation = glGetUniformLocation(cell_prog, "u_layers_rotation");
    U.u_layers_blend = glGetUniformLocation(cell_prog, "u_layers_blend");
    U.u_layers_size = glGetUniformLocation(cell_prog, "u_layers_size");
    U.u_layers_color = glGetUniformLocation(cell_prog, "u_layers_color");
    U.u_layers_color_fx = glGetUniformLocation(cell_prog, "u_layers_color_fx");
    U.u_layers_duotone_shadow = glGetUniformLocation(cell_prog, "u_layers_duotone_shadow");
    U.u_layers_duotone_high = glGetUniformLocation(cell_prog, "u_layers_duotone_high");
    U.u_time = glGetUniformLocation(cell_prog, "u_time");
    U.u_grid = glGetUniformLocation(cell_prog, "u_grid");
    U.u_size = glGetUniformLocation(cell_prog, "u_size");
    U.u_aspect = glGetUniformLocation(cell_prog, "u_aspect");
    U.u_monitor_pos = glGetUniformLocation(cell_prog, "u_monitor_pos");
    U.u_monitor_scale = glGetUniformLocation(cell_prog, "u_monitor_scale");
    U.u_global_min = glGetUniformLocation(cell_prog, "u_global_min");
    U.u_global_max = glGetUniformLocation(cell_prog, "u_global_max");
    U.u_pointer = glGetUniformLocation(cell_prog, "u_pointer");
    U.u_global_pointer = glGetUniformLocation(cell_prog, "u_global_pointer");
    U.u_velocity = glGetUniformLocation(cell_prog, "u_velocity");
    U.u_down = glGetUniformLocation(cell_prog, "u_down");
    U.u_strength = glGetUniformLocation(cell_prog, "u_strength");
    U.u_idle = glGetUniformLocation(cell_prog, "u_idle");
    U.u_clicks = glGetUniformLocation(cell_prog, "u_clicks");
    U.u_trail = glGetUniformLocation(cell_prog, "u_trail");
    U.u_layer0 = glGetUniformLocation(cell_prog, "u_layer0");
    U.u_layer1 = glGetUniformLocation(cell_prog, "u_layer1");
    U.u_layer2 = glGetUniformLocation(cell_prog, "u_layer2");
    U.u_layer3 = glGetUniformLocation(cell_prog, "u_layer3");
    U.u_layer0_depth = glGetUniformLocation(cell_prog, "u_layer0_depth");
    U.u_layer1_depth = glGetUniformLocation(cell_prog, "u_layer1_depth");
    U.u_layer2_depth = glGetUniformLocation(cell_prog, "u_layer2_depth");
    U.u_layer3_depth = glGetUniformLocation(cell_prog, "u_layer3_depth");
    glUniform1i(U.u_layer0_depth, 8);
    glUniform1i(U.u_layer1_depth, 9);
    glUniform1i(U.u_layer2_depth, 10);
    glUniform1i(U.u_layer3_depth, 11);
    glUniform1f(glGetUniformLocation(cell_prog, "u_dither"), P->dither);
    glUniform1f(glGetUniformLocation(cell_prog, "u_interact"), P->interact);
    glUniform1f(glGetUniformLocation(cell_prog, "u_interactStrength"), P->interact_strength);
    glUniform1f(glGetUniformLocation(cell_prog, "u_interactRadius"), P->interact_radius);
    glUniform1f(glGetUniformLocation(cell_prog, "u_paletteSize"), P->npalette);
    if (P->npalette) glUniform3fv(glGetUniformLocation(cell_prog, "u_palette"), P->npalette, P->palette);
    glUniform1i(glGetUniformLocation(cell_prog, "u_data"), 2);
    glUniform1i(glGetUniformLocation(cell_prog, "u_lut"), 3);
    glUniform1f(glGetUniformLocation(cell_prog, "u_glyphs"), glyph_count(P));
    glUniform1f(glGetUniformLocation(cell_prog, "u_useLut"), P->lut ? 1 : 0);
    if (P->lut) {
        glActiveTexture(GL_TEXTURE3);
        if (!lut_tex) lut_tex = texture(GL_NEAREST);
        glBindTexture(GL_TEXTURE_2D, lut_tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_ALPHA, 256, 1, 0, GL_ALPHA, GL_UNSIGNED_BYTE, P->lut);
    }
    preset_generation++;
    return 1;
}

// First time a surface is current: what every monitor shares.
static void init_gl(void) {
    const char *glyph_parts[] = {GLYPHS};
    glyph_prog = program(glyph_parts, 1);
    static const float corners[] = {0, 0, 1, 0, 0, 1, 1, 1};
    glGenBuffers(1, &quad);
    glBindBuffer(GL_ARRAY_BUFFER, quad);
    glBufferData(GL_ARRAY_BUFFER, sizeof corners, corners, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glUseProgram(glyph_prog);
    glUniform1i(glGetUniformLocation(glyph_prog, "cells"), 0);
    glUniform1i(glGetUniformLocation(glyph_prog, "atlas"), 1);
    GU.grid = glGetUniformLocation(glyph_prog, "grid");
    GU.cell = glGetUniformLocation(glyph_prog, "cell");
    GU.atlasSize = glGetUniformLocation(glyph_prog, "atlasSize");
    GU.tile = glGetUniformLocation(glyph_prog, "tile");
    GU.pad = glGetUniformLocation(glyph_prog, "pad");
    GU.time = glGetUniformLocation(glyph_prog, "time");
    {
        static const uint8_t zero = 0;
        glActiveTexture(GL_TEXTURE0);
        g_empty_depth = texture(GL_NEAREST);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, 1, 1, 0, GL_LUMINANCE, GL_UNSIGNED_BYTE, &zero);
    }
    if (!use_preset(P)) exit(1);
    cache_uniforms(&glyph_unis, glyph_prog);
}

// Glyphs rasterized at the exact cell size in drawn pixels, laid out as asciiscape.js does.
static void build_atlas(struct output *o) {
    int n = glyph_count(P), tile = (int)ceil(o->cell_w) + PAD * 2, row_h = (int)ceil(o->cell_h) + PAD * 2;
    GLint limit; glGetIntegerv(GL_MAX_TEXTURE_SIZE, &limit);
    int columns = fmin(n, fmax(1, limit / tile)), w = tile * columns, h = row_h * ((n + columns - 1) / columns);
    if (h > limit || w > limit) { fprintf(stderr, "asciiscape-engine: character atlas exceeds device texture limit\n"); exit(1); }
    cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_A8, w, h);
    cairo_t *cr = cairo_create(surface);
    PangoLayout *layout = pango_cairo_create_layout(cr);
    PangoFontDescription *font = pango_font_description_from_string(P->font ? P->font : "JetBrains Mono, monospace");
    pango_font_description_set_absolute_size(font, .9 * fmin(o->cell_w / .55, o->cell_h) * PANGO_SCALE);
    if (P->weight) pango_font_description_set_weight(font, P->weight);
    pango_layout_set_font_description(layout, font);
    int i = 0;
    for (const char *c = P->charset; *c && i < n; c = g_utf8_next_char(c), i++) {
        PangoRectangle ink, logical;
        pango_layout_set_text(layout, c, g_utf8_next_char(c) - c);
        pango_layout_get_pixel_extents(layout, &ink, &logical);
        cairo_move_to(cr, (i % columns) * tile + PAD + o->cell_w / 2 - logical.width / 2.0, (i / columns) * row_h + PAD + o->cell_h / 2 - logical.height / 2.0);
        pango_cairo_show_layout(cr, layout);
    }
    cairo_surface_flush(surface);
    int stride = cairo_image_surface_get_stride(surface);
    uint8_t *pixels = malloc((size_t)w * h);
    for (int y = 0; y < h; y++) memcpy(pixels + (size_t)y * w, cairo_image_surface_get_data(surface) + (size_t)y * stride, w);
    glActiveTexture(GL_TEXTURE1);
    if (!o->atlas) o->atlas = texture(GL_LINEAR);
    glBindTexture(GL_TEXTURE_2D, o->atlas);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_ALPHA, w, h, 0, GL_ALPHA, GL_UNSIGNED_BYTE, pixels);
    free(pixels);
    o->tile = tile; o->atlas_w = w; o->atlas_h = h;
    pango_font_description_free(font); g_object_unref(layout); cairo_destroy(cr); cairo_surface_destroy(surface);
}

static void make_current(struct output *o) {
    if (!eglMakeCurrent(egl_display, o->egl, o->egl, egl_context)) {
        fprintf(stderr, "asciiscape-engine: eglMakeCurrent failed\n");
        exit(1);
    }
}

// Box-filter downscale so the longer side is at most max_dim, preserving aspect ratio.
// Returns a malloc'd buffer (caller frees) with the new size in *ow/*oh, or NULL when the
// image already fits and no copy is needed. channels is 4 for RGBA, 1 for LUMINANCE.
static unsigned char *fit_texture(const unsigned char *src, int w, int h, int channels,
                                  int max_dim, int *ow, int *oh) {
    if (max_dim <= 0 || (w <= max_dim && h <= max_dim)) return NULL;
    double k = (double)max_dim / (w > h ? w : h);
    int nw = (int)(w * k + .5), nh = (int)(h * k + .5);
    if (nw < 1) nw = 1;
    if (nh < 1) nh = 1;
    unsigned char *dst = malloc((size_t)nw * nh * channels);
    if (!dst) return NULL;
    for (int y = 0; y < nh; y++) {
        int y0 = (int)((long)y * h / nh), y1 = (int)((long)(y + 1) * h / nh);
        if (y1 <= y0) y1 = y0 + 1;
        for (int x = 0; x < nw; x++) {
            int x0 = (int)((long)x * w / nw), x1 = (int)((long)(x + 1) * w / nw);
            if (x1 <= x0) x1 = x0 + 1;
            unsigned acc[4] = {0, 0, 0, 0};
            long n = 0;
            for (int sy = y0; sy < y1; sy++) {
                const unsigned char *row = src + (size_t)sy * w * channels;
                for (int sx = x0; sx < x1; sx++, n++)
                    for (int ch = 0; ch < channels; ch++) acc[ch] += row[sx * channels + ch];
            }
            unsigned char *q = dst + ((size_t)y * nw + x) * channels;
            for (int ch = 0; ch < channels; ch++) q[ch] = (unsigned char)(acc[ch] / n);
        }
    }
    *ow = nw; *oh = nh;
    return dst;
}

// Largest texture this output can actually show: its own pixel buffer, hard-capped at 4K.
static int texture_cap(const struct output *o) {
    int cap = (int)fmax(o->buf_w, o->buf_h);
    return cap > 4096 ? 4096 : cap;
}

// (Re)size an output's buffers, grid and atlas: after configure, a scale change or a quality change.
static void setup(struct output *o) {

    if (o->preview) {
        o->buf_w = o->fixed_w > 0 ? o->fixed_w : 1;
        o->buf_h = o->fixed_h > 0 ? o->fixed_h : 1;
    } else {
        double density = o->scale * options.quality;
        if (!viewporter) density = 1;
        o->buf_w = fmax(1, round(o->width * density));
        o->buf_h = fmax(1, round(o->height * density));
    }
    if (o->viewport) wp_viewport_set_destination(o->viewport, o->width, o->height);
    
    if (o->preview) {
        // The preview caller makes the daemon's GL context current before setup() and draw().
    } else if (snapshot && !o->egl) {
        EGLint size[] = {EGL_WIDTH, o->buf_w, EGL_HEIGHT, o->buf_h, EGL_NONE};
        o->egl = eglCreatePbufferSurface(egl_display, egl_config, size);
        make_current(o);
        if (!glyph_prog) init_gl();
    } else if (snapshot) {
        make_current(o);
    } else if (!o->egl_window) {
        o->egl_window = wl_egl_window_create(o->surface, o->buf_w, o->buf_h);
        o->egl = eglCreateWindowSurface(egl_display, egl_config, (EGLNativeWindowType)o->egl_window, NULL);
        make_current(o);
        if (eglSwapInterval(egl_display, SWAP_INTERVAL_POLICY)) o->swap_interval = SWAP_INTERVAL_POLICY;
        if (!glyph_prog) init_gl();
    } else {
        wl_egl_window_resize(o->egl_window, o->buf_w, o->buf_h, 0, 0);
        make_current(o);
        if (o->swap_interval != SWAP_INTERVAL_POLICY) output_set_swap_interval(o, SWAP_INTERVAL_POLICY);
    }
    
    if (pending) {
        const struct preset *next = pending;
        const struct preset *old = P;
        pending = NULL;
        if (use_preset(next)) {
            struct output *each;
            wl_list_for_each(each, &outputs, link) {
                preset_destroy(old, &each->scene);
                for (int i = 0; i < each->ntextures; i++) {
                    glDeleteTextures(1, &each->textures[i].tex);
                }
                each->ntextures = 0;
                each->dirty = 1;
            }
            if (preview.inited) {
                preset_destroy(old, &preview.o.scene);
                for (int i = 0; i < preview.o.ntextures; i++)
                    if (preview.o.textures[i].tex) glDeleteTextures(1, &preview.o.textures[i].tex);
                preview.o.ntextures = 0;
                preview.dirty = 1;
            }
            spec_free(old);
        } else {
            spec_free(next);
        }
    }
    struct scene *s = &o->scene;
    s->width = o->width; s->height = o->height;

    int32_t g_min_x = 999999, g_min_y = 999999, g_max_x = -999999, g_max_y = -999999;
    
    if (o->has_global_bounds) {
        g_min_x = o->global_bounds[0]; g_min_y = o->global_bounds[1];
        g_max_x = o->global_bounds[2]; g_max_y = o->global_bounds[3];
    } else if (global_min_x != 999999) {
        g_min_x = global_min_x; g_min_y = global_min_y;
        g_max_x = global_max_x; g_max_y = global_max_y;
    } else if (P->nlayouts > 0) {
        for (int i = 0; i < P->nlayouts; i++) {
            if (P->layouts[i].x < g_min_x) g_min_x = P->layouts[i].x;
            if (P->layouts[i].y < g_min_y) g_min_y = P->layouts[i].y;
            if (P->layouts[i].x + P->layouts[i].w > g_max_x) g_max_x = P->layouts[i].x + P->layouts[i].w;
            if (P->layouts[i].y + P->layouts[i].h > g_max_y) g_max_y = P->layouts[i].y + P->layouts[i].h;
        }
    } else {
        struct output *each;
        wl_list_for_each(each, &outputs, link) {
            float pw_mm = each->geom_w_mm > 0 ? each->geom_w_mm : each->width * 0.264f;
            float ph_mm = each->geom_h_mm > 0 ? each->geom_h_mm : each->height * 0.264f;
            float mm_per_px = each->width > 0 ? pw_mm / each->width : 0.264f;
            if (each->transform % 2 != 0) { float t = pw_mm; pw_mm = ph_mm; ph_mm = t; }
            int32_t px_mm = (int32_t)(each->pos_x * mm_per_px);
            int32_t py_mm = (int32_t)(each->pos_y * mm_per_px);
            int32_t pw_i = (int32_t)pw_mm;
            int32_t ph_i = (int32_t)ph_mm;
            if (px_mm < g_min_x) g_min_x = px_mm;
            if (py_mm < g_min_y) g_min_y = py_mm;
            if (px_mm + pw_i > g_max_x) g_max_x = px_mm + pw_i;
            if (py_mm + ph_i > g_max_y) g_max_y = py_mm + ph_i;
        }
    }
    
    int32_t global_w = g_max_x - g_min_x;
    int32_t global_h = g_max_y - g_min_y;
    if (global_w <= 0) global_w = 1;
    if (global_h <= 0) global_h = 1;

    // Find this monitor's physical bounds (skip if preview/snapshot already set them)
    if (o->phys_w_mm <= 0) {
        float pw_mm = o->geom_w_mm > 0 ? o->geom_w_mm : o->width * 0.264f;
        float ph_mm = o->geom_h_mm > 0 ? o->geom_h_mm : o->height * 0.264f;
        float mm_per_px = o->width > 0 ? pw_mm / o->width : 0.264f;
        if (o->transform % 2 != 0) { float t = pw_mm; pw_mm = ph_mm; ph_mm = t; }
        o->phys_x_mm = o->pos_x * mm_per_px;
        o->phys_y_mm = o->pos_y * mm_per_px;
        o->phys_w_mm = pw_mm;
        o->phys_h_mm = ph_mm;
    }
    for (int i = 0; i < P->nlayouts; i++) {
        if (!strcmp(P->layouts[i].name, o->name)) {
            o->phys_x_mm = P->layouts[i].x; o->phys_y_mm = P->layouts[i].y;
            o->phys_w_mm = P->layouts[i].w; o->phys_h_mm = P->layouts[i].h;
            break;
        }
    }

    double cell_w_mm = fmax(P->cell / 4.0, sqrt((double)global_w * global_h * P->aspect / (P->max_cells ? P->max_cells : 40000)));
    s->cols = fmax(1, floor(o->phys_w_mm / cell_w_mm));
    s->rows = fmax(1, floor(o->phys_h_mm * P->aspect / cell_w_mm));
    o->cell_w = (float)o->buf_w / s->cols; o->cell_h = (float)o->buf_h / s->rows;
    
    const char *local_img = image_path;
    const char *local_dep = P->depth[0] ? P->depth : depth_path;
    
    for (int i = 0; i < m_media_count; i++) {
        if (strcmp(m_media[i].name, o->name) == 0) {
            if (m_media[i].image_path[0]) local_img = m_media[i].image_path;
            if (m_media[i].depth_path[0]) local_dep = m_media[i].depth_path;
            break;
        }
    }

    // Load up to 4 layers
    for (int i = P->nlayers; i < 4; i++) {
        if (o->layer_tex[i]) {
            glDeleteTextures(1, &o->layer_tex[i]);
            o->layer_tex[i] = 0;
        }
    }
    for (int i = 0; i < P->nlayers; i++) {
        struct stat st;
        long stamp = stat(P->layers[i].image, &st) ? 0 : (long)st.st_mtime ^ (long)st.st_size;
        if (o->layer_tex[i] && !strcmp(o->layer_src[i], P->layers[i].image) && o->layer_stamp[i] == stamp)
            continue;   // same file, same bytes: keep the texture
        if (o->layer_tex[i]) {
            glDeleteTextures(1, &o->layer_tex[i]);
            o->layer_tex[i] = 0;
        }
        snprintf(o->layer_src[i], sizeof o->layer_src[i], "%s", P->layers[i].image);
        o->layer_stamp[i] = stamp;

        
        int w, h, c;
        stbi_set_flip_vertically_on_load(1);
        unsigned char *img = stbi_load(P->layers[i].image, &w, &h, &c, 4);
        if (img) {
            int tw = w, th = h;
            unsigned char *fitted = fit_texture(img, w, h, 4, texture_cap(o), &tw, &th);
            o->layer_size[i][0] = tw;
            o->layer_size[i][1] = th;
            glActiveTexture(GL_TEXTURE4 + i);
            o->layer_tex[i] = texture(GL_LINEAR);
            glBindTexture(GL_TEXTURE_2D, o->layer_tex[i]);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, tw, th, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                         fitted ? fitted : img);
            free(fitted);
            stbi_image_free(img);

        } else {
            o->layer_size[i][0] = 0;
            o->layer_size[i][1] = 0;
            fprintf(stderr, "Failed to load layer %d for %s: %s\n", i, o->name, P->layers[i].image);
        }
    }

    for (int i = 0; i < 4; i++) {
        if (o->layer_depth_tex[i]) { glDeleteTextures(1, &o->layer_depth_tex[i]); o->layer_depth_tex[i] = 0; }
    }
    for (int i = 0; i < P->nlayers; i++) {
        if (!P->layers[i].depth_image[0]) continue;
        struct stat st;
        long stamp = stat(P->layers[i].depth_image, &st) ? 0 : (long)st.st_mtime ^ (long)st.st_size;
        if (o->layer_depth_tex[i] && !strcmp(o->depth_src[i], P->layers[i].depth_image) && o->depth_stamp[i] == stamp)
            continue;
        snprintf(o->depth_src[i], sizeof o->depth_src[i], "%s", P->layers[i].depth_image);
        o->depth_stamp[i] = stamp;

        int w, h, c;
        stbi_set_flip_vertically_on_load(1);
        unsigned char *img = stbi_load(P->layers[i].depth_image, &w, &h, &c, 1);
        if (img) {
            int tw = w, th = h;
            unsigned char *fitted = fit_texture(img, w, h, 1, texture_cap(o), &tw, &th);
            glActiveTexture(GL_TEXTURE8 + i);
            o->layer_depth_tex[i] = texture(GL_LINEAR);
            glBindTexture(GL_TEXTURE_2D, o->layer_depth_tex[i]);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, tw, th, 0, GL_LUMINANCE, GL_UNSIGNED_BYTE,
                         fitted ? fitted : img);
            free(fitted);
            stbi_image_free(img);

        } else {
            fprintf(stderr, "Failed to load layer %d depth for %s: %s\n", i, o->name, P->layers[i].depth_image);
        }
    }

    if (local_img) {
        if (!o->data) {
            int w, h, c;
            stbi_set_flip_vertically_on_load(1);
            unsigned char *img = stbi_load(local_img, &w, &h, &c, 4);
            if (img) {
                glActiveTexture(GL_TEXTURE2);
                o->data = texture(GL_LINEAR);
                glBindTexture(GL_TEXTURE_2D, o->data);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, img);
                stbi_image_free(img);
            }
        }
        free(s->data); s->data = NULL;
    } else if (!P->glsl) {
        free(s->data);
        s->data = calloc((size_t)s->cols * s->rows * 4, 1);
        glActiveTexture(GL_TEXTURE2);
        if (!o->data) o->data = texture(GL_NEAREST);
        glBindTexture(GL_TEXTURE_2D, o->data);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, s->cols, s->rows, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    }

    if (local_dep && local_dep[0]) {
        if (o->depth_tex) { glDeleteTextures(1, &o->depth_tex); o->depth_tex = 0; }
        int w, h, c;
        stbi_set_flip_vertically_on_load(1); 
        unsigned char *img = stbi_load(local_dep, &w, &h, &c, 1);
        if (img) {
            glActiveTexture(GL_TEXTURE8);
            o->depth_tex = texture(GL_LINEAR);
            glBindTexture(GL_TEXTURE_2D, o->depth_tex);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, w, h, 0, GL_LUMINANCE, GL_UNSIGNED_BYTE, img);
            stbi_image_free(img);
        } else {
            fprintf(stderr, "Failed to load depth for %s: %s\n", o->name, local_dep);
        }
    } else if (o->depth_tex) {
        glDeleteTextures(1, &o->depth_tex);
        o->depth_tex = 0;
    }

    glActiveTexture(GL_TEXTURE0);
    if (!o->cells) { o->cells = texture(GL_NEAREST); glGenFramebuffers(1, &o->fbo); }
    glBindTexture(GL_TEXTURE_2D, o->cells);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, s->cols, s->rows, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glBindFramebuffer(GL_FRAMEBUFFER, o->fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, o->cells, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    build_atlas(o);
    glUseProgram(cell_prog);
    if (P->resize) P->resize(s);
    if (P->stack) {
        if (!stack_output_resize(&o->sstack, s->cols, s->rows))
            fprintf(stderr, "asciiscape-engine: could not allocate stack buffers\n");
    }
    o->dirty = 0;
}

void scene_uniform(struct scene *s, const char *name, int n, const float *v) {
    GLint at = get_cached_uniform(name);
    if (n == 1) glUniform1fv(at, 1, v);
    else if (n == 2) glUniform2fv(at, 1, v);
    else if (n == 3) glUniform3fv(at, 1, v);
    else glUniform4fv(at, 1, v);
}

void scene_texture(struct scene *s, const char *name, int w, int h, int channels, const uint8_t *pixels) {
    GLenum format = channels == 3 ? GL_RGB : GL_RGBA;
    struct output *o = s->output;
    int i = 0;
    while (i < o->ntextures && strcmp(o->textures[i].name, name)) i++;
    if (i == MAX_TEXTURES) return;
    glActiveTexture(GL_TEXTURE12 + i);
    if (i == o->ntextures) {
        o->ntextures++;
        snprintf(o->textures[i].name, sizeof o->textures[i].name, "%s", name);
        o->textures[i].tex = texture(GL_LINEAR);
        o->textures[i].w = o->textures[i].h = 0;
    }
    glBindTexture(GL_TEXTURE_2D, o->textures[i].tex);
    if (o->textures[i].w == w && o->textures[i].h == h)
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, format, GL_UNSIGNED_BYTE, pixels);
    else {
        glTexImage2D(GL_TEXTURE_2D, 0, format, w, h, 0, format, GL_UNSIGNED_BYTE, pixels);
        o->textures[i].w = w; o->textures[i].h = h;
    }
    glUniform1i(get_cached_uniform(name), 12 + i);
}

#define FRAME_PENDING_TIMEOUT 0.2   // 200 ms: well beyond 2-3 frame periods at 60 fps
#define STARVED_PROBE_FPS 2.0       // low-rate probe rate for occluded outputs
#define SLOW_SWAP_MS 50.0
#define LOG_STARVE_GAP 1.0
#define LOG_PAUSE_GAP 0.25
#define LOG_SLOW_GAP 1.0

static int rate_log_open(struct log_rate *r, double now, double gap, unsigned *suppressed) {
    if (r->last > 0.0 && now - r->last < gap) { r->suppressed++; return 0; }
    if (suppressed) *suppressed = r->suppressed;
    r->last = now;
    r->suppressed = 0;
    return 1;
}

static void output_log_starved(struct output *o, double now, double pending_ms) {
    if (!g_logs_enabled) return;
    unsigned sup = 0;
    if (!rate_log_open(&o->log_starved, now, LOG_STARVE_GAP, &sup)) return;
    char supbuf[48] = "";
    if (sup) snprintf(supbuf, sizeof supbuf, ", suppressed=%u", sup);
    fprintf(stderr, "asciiscape-engine: %s: starved (frame pending %.1f ms; probe %.1f fps, interval 0, gen %u%s)\n",
            o->name[0] ? o->name : "?", pending_ms, STARVED_PROBE_FPS, o->frame_gen, supbuf);
}

static void output_log_recovered(struct output *o, double now, const char *why) {
    if (!g_logs_enabled) return;
    unsigned sup = 0;
    if (!rate_log_open(&o->log_recovered, now, LOG_STARVE_GAP, &sup)) return;
    char supbuf[48] = "";
    if (sup) snprintf(supbuf, sizeof supbuf, ", suppressed=%u", sup);
    fprintf(stderr, "asciiscape-engine: %s: recovered from starved (%s, gen %u, interval 0, frames=%llu%s)\n",
            o->name[0] ? o->name : "?", why, o->frame_gen, g_stats.frames, supbuf);
}

static void output_log_pause(struct output *o, double now, int paused) {
    if (!g_logs_enabled) return;
    unsigned sup = 0;
    if (!rate_log_open(&o->log_pause, now, LOG_PAUSE_GAP, &sup)) return;
    char supbuf[48] = "";
    if (sup) snprintf(supbuf, sizeof supbuf, ", suppressed=%u", sup);
    fprintf(stderr, "asciiscape-engine: pause: %s %s (gen %u, frames=%llu%s)\n",
            o->name[0] ? o->name : "?", paused ? "paused" : "resumed", o->frame_gen,
            g_stats.frames, supbuf);
}

static void output_log_slow_swap(struct output *o, double now, double ms) {
    if (!g_logs_enabled) return;
    unsigned sup = 0;
    if (!rate_log_open(&o->log_slow, now, LOG_SLOW_GAP, &sup)) return;
    char supbuf[48] = "";
    if (sup) snprintf(supbuf, sizeof supbuf, ", suppressed=%u", sup);
    fprintf(stderr, "asciiscape-engine: %s: slow swap %.1f ms (> %.0f ms; starved=%d gen %u frames=%llu%s)\n",
            o->name[0] ? o->name : "?", ms, SLOW_SWAP_MS, o->frame_starved, o->frame_gen,
            g_stats.frames, supbuf);
}

// Destroy any outstanding frame callback proxy and invalidate its generation:
// a stale callback may never clear frame_pending/frame_starved.
static void output_cancel_frame(struct output *o) {
    if (o->frame_cb) {
        wl_callback_destroy(o->frame_cb);
        o->frame_cb = NULL;
    }
    o->frame_gen++;
    o->frame_pending = 0;
    o->frame_pending_since = 0;
}

static void frame_done(void *data, struct wl_callback *cb, uint32_t time);
static const struct wl_callback_listener frame_listener = {frame_done};

// Exactly one outstanding callback per output: destroy/replace the previous one
// cleanly and tag the new one with the current generation.
static void output_request_frame(struct output *o, double now) {
    if (o->frame_cb) {
        wl_callback_destroy(o->frame_cb);
        o->frame_cb = NULL;
    }
    o->frame_gen++;
    o->frame_ctx.o = o;
    o->frame_ctx.gen = o->frame_gen;
    o->frame_cb = wl_surface_frame(o->surface);
    wl_callback_add_listener(o->frame_cb, &frame_listener, &o->frame_ctx);
    o->frame_pending = 1;
    o->frame_pending_since = now;
}

// Returns bit 0 when the callback is current and matched, bit 1 when it also
// recovered the output from starved. Stale callbacks change nothing.
static int output_frame_completed(struct output *o, struct wl_callback *cb, unsigned gen) {
    if (gen != o->frame_gen || o->frame_cb != cb) return 0;
    o->frame_cb = NULL;
    o->frame_pending = 0;
    o->frame_pending_since = 0;
    int res = 1;
    if (o->frame_starved) {
        o->frame_starved = 0;
        o->redraw = 1;
        g_stats.recovered++;
        res |= 2;
    }
    return res;
}

static void frame_done(void *data, struct wl_callback *cb, uint32_t time) {
    (void)time;
    struct frame_cb_ctx *ctx = data;
    struct output *o = ctx->o;
    unsigned gen = ctx->gen;
    int res = output_frame_completed(o, cb, gen);
    if (res & 2) output_log_recovered(o, now_seconds(), "current callback");
    wl_callback_destroy(cb);
}

static void output_set_swap_interval(struct output *o, int interval) {
    if (o->swap_interval == interval) return;
    if (eglSwapInterval(egl_display, interval)) o->swap_interval = interval;
}

static void timed_swap(struct output *o, double now) {
    (void)now;
    double t0 = now_seconds();
    eglSwapBuffers(egl_display, o->egl);
    double t1 = now_seconds();
    double ms = (t1 - t0) * 1000.0;
    g_stats.frames++;
    if (ms > g_stats.max_swap_ms) g_stats.max_swap_ms = ms;
    if (ms > SLOW_SWAP_MS) {
        g_stats.slow_swaps++;
        output_log_slow_swap(o, t1, ms);
    }
}

// Request the next frame callback and present. The active present policy
// (SWAP_INTERVAL_POLICY) applies to every output swap, visible or starved:
// non-blocking interval 0, tracked per surface. The plumbing stays per-output
// so a later release can change policy if the NVIDIA interval-0 leak is tamed.
static void submit_frame(struct output *o, double now) {
    output_request_frame(o, now);
    output_set_swap_interval(o, SWAP_INTERVAL_POLICY);
    timed_swap(o, now);
}

static void draw_global_bounds(const struct output *o, float *min_x, float *min_y,
                               float *max_x, float *max_y) {
    *min_x = 999999; *min_y = 999999; *max_x = -999999; *max_y = -999999;
    if (o->has_global_bounds) {
        *min_x = o->global_bounds[0]; *min_y = o->global_bounds[1];
        *max_x = o->global_bounds[2]; *max_y = o->global_bounds[3];
    } else if (P->nlayouts > 0) {
        for (int i = 0; i < P->nlayouts; i++) {
            if (P->layouts[i].x < *min_x) *min_x = P->layouts[i].x;
            if (P->layouts[i].y < *min_y) *min_y = P->layouts[i].y;
            if (P->layouts[i].x + P->layouts[i].w > *max_x) *max_x = P->layouts[i].x + P->layouts[i].w;
            if (P->layouts[i].y + P->layouts[i].h > *max_y) *max_y = P->layouts[i].y + P->layouts[i].h;
        }
    } else {
        struct output *each;
        wl_list_for_each(each, &outputs, link) {
            if (each->phys_x_mm < *min_x) *min_x = each->phys_x_mm;
            if (each->phys_y_mm < *min_y) *min_y = each->phys_y_mm;
            if (each->phys_x_mm + each->phys_w_mm > *max_x) *max_x = each->phys_x_mm + each->phys_w_mm;
            if (each->phys_y_mm + each->phys_h_mm > *max_y) *max_y = each->phys_y_mm + each->phys_h_mm;
        }
    }
}

static void draw(struct output *o, double now) {
    struct scene *s = &o->scene;
    if (!o->preview) make_current(o);
    float dt = o->previous ? fmin(.1, now - o->previous) : 1 / 60.f;
    dt *= options.speed * (P->pace > 0 ? P->pace : 1);
    o->previous = now;
    s->time = P->time + fmod(s->time - P->time + dt, P->period ? P->period : 2000 * M_PI);
    s->strength = options.pointer;

    if (P->stack) {
        float min_x, min_y, max_x, max_y;
        draw_global_bounds(o, &min_x, &min_y, &max_x, &max_y);
        struct stack_frame_inputs in;
        memset(&in, 0, sizeof in);
        in.spec = P->stack;
        in.preset = P;
        in.cols = s->cols; in.rows = s->rows;
        in.size_w_mm = o->phys_w_mm; in.size_h_mm = o->phys_h_mm;
        in.monitor_x_mm = o->phys_x_mm; in.monitor_y_mm = o->phys_y_mm;
        in.global_min_x = min_x; in.global_min_y = min_y;
        in.global_max_x = max_x; in.global_max_y = max_y;
        in.global_pointer_x = g_global_pointer_x; in.global_pointer_y = g_global_pointer_y;
        for (int i = 0; i < 16; i++) {
            int shown = i < g_ntrail;
            in.trail[i][0] = shown ? g_trail[i].x : 0.0f;
            in.trail[i][1] = shown ? g_trail[i].y : 0.0f;
            in.trail[i][2] = shown ? (float)(now - g_trail[i].time) : 100.0f;
        }
        for (int i = 0; i < MAX_CLICKS; i++) {
            int shown = i < g_nclicks;
            in.clicks[i][0] = shown ? g_clicks[i].x : 0.0f;
            in.clicks[i][1] = shown ? g_clicks[i].y : 0.0f;
            in.clicks[i][2] = shown ? (float)(now - g_clicks[i].time) : 1e4f;
        }
        in.time = (float)s->time;
        for (int i = 0; i < 4; i++) {
            in.layer_tex[i] = o->layer_tex[i];
            in.layer_depth_tex[i] = o->layer_depth_tex[i];
            in.layer_size[i][0] = o->layer_size[i][0];
            in.layer_size[i][1] = o->layer_size[i][1];
        }
        in.empty_depth = g_empty_depth;
        in.cells_fbo = o->fbo;
        in.lut_tex = lut_tex;
        in.glyphs = glyph_count(P);
        in.use_lut = P->lut ? 1 : 0;
        in.bypass = o->bypass;
        in.export_base = export_base ? 1 : 0;
        in.buf_w = o->buf_w; in.buf_h = o->buf_h; in.target_fbo = o->target_fbo;
        {
            struct audio_state as;
            audio_get_state(&as);
            in.audio_level = as.level; in.audio_bass = as.bass;
            in.audio_mid = as.mid; in.audio_treble = as.treble;
            in.audio_level_slow = as.level_slow; in.audio_bass_slow = as.bass_slow;
            in.audio_mid_slow = as.mid_slow; in.audio_treble_slow = as.treble_slow;
            in.audio_centroid = as.centroid; in.audio_spread = as.spread;
            in.audio_fullness = as.fullness;
            in.audio_occupancy = as.occupancy;
            in.audio_bass_share = as.bass_share;
            in.audio_mid_share = as.mid_share;
            in.audio_treble_share = as.treble_share;
            in.audio_dynamics = as.dynamics;
            in.audio_presence = as.presence;
            in.spectrum_tex = audio_spectrum_texture(as.bands);
            in.audio_history_tex = audio_history_texture();
            in.audio_history_meta[0] = (float)as.history_pos;
            in.audio_history_meta[1] = (float)as.history_count;
            in.audio_history_meta[2] = AUDIO_HISTORY_RATE;
            in.audio_history_meta[3] = (float)AUDIO_HISTORY_FRAMES;
            in.audio_history_active = as.history_active ? 1.0f : 0.0f;
        }
        if (export_base) {
            stack_draw_export(&in);
            return;
        }
        if (!o->sstack || !stack_draw_cells(o->sstack, &in)) {
            static int warned = 0;
            if (!warned) { fprintf(stderr, "asciiscape-engine: stack pipeline draw failed\n"); warned = 1; }
        }
        if (!export_base) {
            glBindFramebuffer(GL_FRAMEBUFFER, o->target_fbo);
            glViewport(0, 0, o->buf_w, o->buf_h);
            glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, o->cells);
            glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D, o->atlas);
            glUseProgram(glyph_prog);
            glUniform2f(GU.grid, s->cols, s->rows);
            glUniform2f(GU.cell, o->cell_w, o->cell_h);
            glUniform2f(GU.atlasSize, o->atlas_w, o->atlas_h);
            glUniform1f(GU.tile, o->tile);
            glUniform1f(GU.pad, PAD);
            glUniform1f(GU.time, s->time);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        }
        if (snapshot || o->preview) return;
        submit_frame(o, now);
        return;
    }
    
    glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, o->cells);
    glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D, o->atlas);
    if (o->data) { glActiveTexture(GL_TEXTURE2); glBindTexture(GL_TEXTURE_2D, o->data); }
    
    glUseProgram(cell_prog);

    GLint layer_locs[] = {U.u_layer0, U.u_layer1, U.u_layer2, U.u_layer3};
    for (int i = 0; i < 4; i++) {
        glActiveTexture(GL_TEXTURE4 + i);
        glBindTexture(GL_TEXTURE_2D, o->layer_tex[i]);
        glUniform1i(layer_locs[i], 4 + i);
    }
    
    for (int i = 0; i < 4; i++) {
        glActiveTexture(GL_TEXTURE8 + i);
        glBindTexture(GL_TEXTURE_2D, o->layer_depth_tex[i] ? o->layer_depth_tex[i] : g_empty_depth);
    }

    float rects[16], transforms[16], rotations[4], blends[4];
    float layer_sizes[8];
    float layer_colors[16], layer_fx[16], layer_duo_sh[12], layer_duo_hi[12];
    for (int i = 0; i < 4; i++) {
        if (i < P->nlayers && o->layer_tex[i] != 0) {
            memcpy(rects + i*4, P->layers[i].rect, sizeof(float)*4);
            memcpy(transforms + i*4, P->layers[i].transform, sizeof(float)*4);
            rotations[i] = P->layers[i].rotation;
            blends[i] = P->layers[i].blend;
            layer_sizes[i*2] = o->layer_size[i][0];
            layer_sizes[i*2+1] = o->layer_size[i][1];
            memcpy(layer_colors + i*4, P->layers[i].color, sizeof(float)*4);
            memcpy(layer_fx + i*4, P->layers[i].color_fx, sizeof(float)*4);
            memcpy(layer_duo_sh + i*3, P->layers[i].duotone_shadow, sizeof(float)*3);
            memcpy(layer_duo_hi + i*3, P->layers[i].duotone_high, sizeof(float)*3);
        } else {
            memset(rects + i*4, 0, sizeof(float)*4);
            transforms[i*4] = 1.0f; transforms[i*4+1] = 0.0f; transforms[i*4+2] = 0.0f; transforms[i*4+3] = 0.0f;
            rotations[i] = 0.0f;
            blends[i] = 0.0f;
            layer_sizes[i*2] = 0.0f;
            layer_sizes[i*2+1] = 0.0f;
            layer_colors[i*4] = 1.0f; layer_colors[i*4+1] = 1.0f; layer_colors[i*4+2] = 1.0f; layer_colors[i*4+3] = 1.0f;
            layer_fx[i*4] = 0.0f; layer_fx[i*4+1] = 0.0f; layer_fx[i*4+2] = 0.0f; layer_fx[i*4+3] = 1.0f;
            layer_duo_sh[i*3] = 0.0f; layer_duo_sh[i*3+1] = 0.0f; layer_duo_sh[i*3+2] = 0.0f;
            layer_duo_hi[i*3] = 1.0f; layer_duo_hi[i*3+1] = 1.0f; layer_duo_hi[i*3+2] = 1.0f;
        }
    }
    glUniform4fv(U.u_layers_rect, 4, rects);
    glUniform4fv(U.u_layers_transform, 4, transforms);
    glUniform1fv(U.u_layers_rotation, 4, rotations);
    glUniform1fv(U.u_layers_blend, 4, blends);
    glUniform2fv(U.u_layers_size, 4, layer_sizes);
    glUniform4fv(U.u_layers_color, 4, layer_colors);
    glUniform4fv(U.u_layers_color_fx, 4, layer_fx);
    glUniform3fv(U.u_layers_duotone_shadow, 4, layer_duo_sh);
    glUniform3fv(U.u_layers_duotone_high, 4, layer_duo_hi);

    for (int i = 0; i < o->ntextures; i++) { glActiveTexture(GL_TEXTURE12 + i); glBindTexture(GL_TEXTURE_2D, o->textures[i].tex); }
    
    if (P->update) P->update(s, dt);
    if (s->data) {
        glActiveTexture(GL_TEXTURE2);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, s->cols, s->rows, GL_RGBA, GL_UNSIGNED_BYTE, s->data);
    }
    float clicks[MAX_CLICKS * 3];
    for (int i = 0; i < MAX_CLICKS; i++) {
        int shown = i < g_nclicks;
        clicks[i * 3] = shown ? g_clicks[i].x : 0;
        clicks[i * 3 + 1] = shown ? g_clicks[i].y : 0;
        clicks[i * 3 + 2] = shown ? now - g_clicks[i].time : 1e4;
    }
    struct pointer *p = &o->pointer;
    glUniform1f(U.u_time, s->time);
    glUniform1f(glGetUniformLocation(cell_prog, "u_export_base"), export_base ? 1.0f : 0.0f);
    glUniform2f(U.u_grid, s->cols, s->rows);
    glUniform2f(U.u_size, o->phys_w_mm, o->phys_h_mm);
    glUniform1f(U.u_aspect, (float)s->width / s->height);
    glUniform2f(U.u_monitor_pos, o->phys_x_mm, o->phys_y_mm);
    glUniform1f(U.u_monitor_scale, o->scale);
    
    float min_x = 999999, min_y = 999999, max_x = -999999, max_y = -999999;
    if (o->has_global_bounds) {
        min_x = o->global_bounds[0]; min_y = o->global_bounds[1];
        max_x = o->global_bounds[2]; max_y = o->global_bounds[3];
    } else if (P->nlayouts > 0) {
        for (int i = 0; i < P->nlayouts; i++) {
            if (P->layouts[i].x < min_x) min_x = P->layouts[i].x;
            if (P->layouts[i].y < min_y) min_y = P->layouts[i].y;
            if (P->layouts[i].x + P->layouts[i].w > max_x) max_x = P->layouts[i].x + P->layouts[i].w;
            if (P->layouts[i].y + P->layouts[i].h > max_y) max_y = P->layouts[i].y + P->layouts[i].h;
        }
    } else {
        struct output *each;
        wl_list_for_each(each, &outputs, link) {
            if (each->phys_x_mm < min_x) min_x = each->phys_x_mm;
            if (each->phys_y_mm < min_y) min_y = each->phys_y_mm;
            if (each->phys_x_mm + each->phys_w_mm > max_x) max_x = each->phys_x_mm + each->phys_w_mm;
            if (each->phys_y_mm + each->phys_h_mm > max_y) max_y = each->phys_y_mm + each->phys_h_mm;
        }
    }
    glUniform2f(U.u_global_min, min_x, min_y);
    glUniform2f(U.u_global_max, max_x, max_y);
    glUniform2f(U.u_pointer, p->x, p->y);
    glUniform2f(U.u_global_pointer, g_global_pointer_x, g_global_pointer_y);
    glUniform2f(U.u_velocity, p->vx, p->vy);
    glUniform1f(U.u_down, p->down);
    glUniform1f(U.u_strength, options.pointer);
    glUniform1f(U.u_idle, now - p->moved);
    glUniform3fv(U.u_clicks, MAX_CLICKS, clicks);
    
    float trail_data[16 * 3];
    for (int i = 0; i < 16; i++) {
        int shown = i < g_ntrail;
        trail_data[i*3] = shown ? g_trail[i].x : 0;
        trail_data[i*3+1] = shown ? g_trail[i].y : 0;
        trail_data[i*3+2] = shown ? (now - g_trail[i].time) : 100.0;
    }
    glUniform3fv(U.u_trail, 16, trail_data);

    if (export_base) {
        // Render directly to the target framebuffer at full size
        glBindFramebuffer(GL_FRAMEBUFFER, o->target_fbo);
        glViewport(0, 0, o->buf_w, o->buf_h);
        glUseProgram(cell_prog);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    } else {
        glBindFramebuffer(GL_FRAMEBUFFER, o->fbo);
        glViewport(0, 0, s->cols, s->rows);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glBindFramebuffer(GL_FRAMEBUFFER, o->target_fbo);
        glViewport(0, 0, o->buf_w, o->buf_h);
        glUseProgram(glyph_prog);
        glUniform2f(GU.grid, s->cols, s->rows);
        glUniform2f(GU.cell, o->cell_w, o->cell_h);
        glUniform2f(GU.atlasSize, o->atlas_w, o->atlas_h);
        glUniform1f(GU.tile, o->tile);
        glUniform1f(GU.pad, PAD);
        glUniform1f(GU.time, s->time);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }
    if (snapshot || o->preview) return;
    submit_frame(o, now);
}

static int active(const struct output *o, double now) { return now - o->pointer.moved < 2; }

// True when one of the pause command's whitespace-separated output names is `name`.
static int output_name_in_pause_list(const char *args, const char *name) {
    if (!name || !*name) return 0;
    char names[1024];
    snprintf(names, sizeof names, "%s", args ? args : "");
    for (char *save = NULL, *word = strtok_r(names, " \t\r\n", &save); word;
         word = strtok_r(NULL, " \t\r\n", &save))
        if (!strcmp(word, name)) return 1;
    return 0;
}

// Pause / unpause one output. Any transition drops a stale frame gate: the
// callback requested before the pause may never arrive while the output is
// hidden, so unpausing marks the output for an immediate redraw and requests
// a fresh frame callback on that draw.
static void output_set_paused(struct output *o, int paused) {
    paused = paused ? 1 : 0;
    if (o->paused == paused) return;
    double now = now_seconds();
    int was_starved = o->frame_starved;
    o->paused = paused;
    output_cancel_frame(o);   // drop callback, bump generation, clear pending
    o->frame_starved = 0;
    o->redraw = 0;
    o->last = 0;
    if (was_starved) g_stats.recovered++;
    if (!paused) o->redraw = 1;
    output_log_pause(o, now, paused);
}

// `pause [OUTPUT...]`: only listed outputs pause; an empty list resumes all.
static void apply_pause_line(const char *args) {
    struct output *o;
    wl_list_for_each(o, &outputs, link)
        output_set_paused(o, output_name_in_pause_list(args, o->name));
}

// Returns 1 when the watchdog released a stuck pending frame (sets redraw).
static int frame_watchdog(struct output *o, double now) {
    if (!o->configured || o->paused || o->frame_starved || !o->frame_pending) return 0;
    double elapsed = now - o->frame_pending_since;
    if (elapsed <= FRAME_PENDING_TIMEOUT) return 0;
    output_cancel_frame(o);   // stale callback can no longer clear state
    o->frame_starved = 1;
    o->redraw = 1;
    o->last = 0;
    g_stats.starved++;
    output_log_starved(o, now, elapsed * 1000.0);
    return 1;
}

// Target frame rate for an output: occluded (starved) outputs probe at a low
// fixed rate with non-blocking swaps instead of drawing at idle fps; visible
// outputs use active/idle pacing.
static double output_fps(const struct output *o, double now) {
    if (o->frame_starved) return STARVED_PROBE_FPS;
    return active(o, now) ? options.fps : options.idle_fps;
}

// Global timer rate: the highest target rate over all configured, unpaused
// outputs. Outputs stuck pending still keep the timer armed (never freeze it).
static double outputs_want_fps(double now) {
    double want = 0;
    struct output *o;
    wl_list_for_each(o, &outputs, link)
        if (o->configured && !o->paused) want = fmax(want, output_fps(o, now));
    return want;
}

static void process_redraws(double now) {
    struct output *o;
    wl_list_for_each(o, &outputs, link) {
        if (!o->redraw) continue;
        o->redraw = 0;
        if (!o->configured || o->dirty || o->paused) continue;
        o->last = now;
        draw(o, now);
    }
}

static void layer_configure(void *data, struct zwlr_layer_surface_v1 *layer, uint32_t serial, uint32_t w, uint32_t h) {
    struct output *o = data;
    zwlr_layer_surface_v1_ack_configure(layer, serial);
    if (!o->configured || o->width != (int)w || o->height != (int)h) o->dirty = 1;
    // A reconfigure may invalidate an outstanding frame callback; drop it and
    // bump the generation so a stale callback cannot clear the new state.
    output_cancel_frame(o);
    if (o->frame_starved) { o->frame_starved = 0; g_stats.recovered++; }
    o->redraw = 0;
    o->width = w; o->height = h; o->configured = 1;
}

static void destroy_output(struct output *o) {
    output_cancel_frame(o);
    if (pointer_output == o) pointer_output = NULL;
    if (o->egl) {
        if (eglMakeCurrent(egl_display, o->egl, o->egl, egl_context)) {
            if (o->cells) glDeleteTextures(1, &o->cells);
            if (o->atlas) glDeleteTextures(1, &o->atlas);
            if (o->data) glDeleteTextures(1, &o->data);
            if (o->depth_tex) glDeleteTextures(1, &o->depth_tex);
            for (int i = 0; i < 4; i++) if (o->layer_tex[i]) glDeleteTextures(1, &o->layer_tex[i]);
            for (int i = 0; i < 4; i++) if (o->layer_depth_tex[i]) glDeleteTextures(1, &o->layer_depth_tex[i]);
            for (int i = 0; i < o->ntextures; i++) if (o->textures[i].tex) glDeleteTextures(1, &o->textures[i].tex);
            if (o->fbo) glDeleteFramebuffers(1, &o->fbo);
            if (o->sstack) { stack_output_free(o->sstack); o->sstack = NULL; }
            eglMakeCurrent(egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        }
        eglDestroySurface(egl_display, o->egl);
    }
    if (o->egl_window) wl_egl_window_destroy(o->egl_window);
    if (o->fractional) wp_fractional_scale_v1_destroy(o->fractional);
    if (o->viewport) wp_viewport_destroy(o->viewport);
    if (o->layer) zwlr_layer_surface_v1_destroy(o->layer);
    if (o->surface) wl_surface_destroy(o->surface);
    if (o->wl) {
        if (o->wl_version >= 3) wl_output_release(o->wl);
        else wl_proxy_destroy((struct wl_proxy *)o->wl);
    }
    wl_list_remove(&o->link);
    free(o->scene.data); preset_destroy(P, &o->scene);
    free(o);
}

static void layer_closed(void *data, struct zwlr_layer_surface_v1 *layer) { destroy_output(data); }
static const struct zwlr_layer_surface_v1_listener layer_listener = {layer_configure, layer_closed};

static void preferred_scale(void *data, struct wp_fractional_scale_v1 *f, uint32_t scale) {
    struct output *o = data;
    if (o->scale != scale / 120.0) { o->scale = scale / 120.0; o->dirty = 1; }
}
static const struct wp_fractional_scale_v1_listener fractional_listener = {preferred_scale};

static void create_surface(struct output *o) {
    o->surface = wl_compositor_create_surface(compositor);
    o->layer = zwlr_layer_shell_v1_get_layer_surface(layer_shell, o->surface, o->wl,
                                                     ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND, "asciiscape");
    zwlr_layer_surface_v1_add_listener(o->layer, &layer_listener, o);
    zwlr_layer_surface_v1_set_anchor(o->layer, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
                                                   ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    zwlr_layer_surface_v1_set_exclusive_zone(o->layer, -1);
    if (viewporter) o->viewport = wp_viewporter_get_viewport(viewporter, o->surface);
    if (fractional_manager) {
        o->fractional = wp_fractional_scale_manager_v1_get_fractional_scale(fractional_manager, o->surface);
        wp_fractional_scale_v1_add_listener(o->fractional, &fractional_listener, o);
    }
    wl_surface_commit(o->surface);
}

static void output_geometry(void *d, struct wl_output *w, int32_t x, int32_t y, int32_t pw, int32_t ph,
                            int32_t sp, const char *make, const char *model, int32_t tr) {    
    struct output *o = d;
    o->pos_x = x;
    o->pos_y = y;
    o->transform = tr;
    o->geom_w_mm = pw;
    o->geom_h_mm = ph;
}
static void output_mode(void *d, struct wl_output *w, uint32_t f, int32_t width, int32_t height, int32_t r) {
    struct output *o = d;
    if (o->width == 0 || o->height == 0) {
        o->width = width; o->height = height;
    }
}
static void output_done(void *d, struct wl_output *w) {}
static void output_scale(void *data, struct wl_output *w, int32_t factor) {
    struct output *o = data;
    if (!fractional_manager && o->scale != factor) { o->scale = factor; o->dirty = 1; }
}
static void output_name(void *data, struct wl_output *w, const char *name) {
    struct output *o = data;
    snprintf(o->name, sizeof o->name, "%s", name);
    o->dirty = 1; 
}
static void output_description(void *d, struct wl_output *w, const char *desc) {}
static const struct wl_output_listener output_listener = {
    output_geometry, output_mode, output_done, output_scale, output_name, output_description};

static void pointer_moved(struct output *o, wl_fixed_t sx, wl_fixed_t sy) {
    struct pointer *p = &o->pointer;
    double now = now_seconds(), dt = fmax(.001, now - p->moved);
    float x = wl_fixed_to_double(sx) / o->width, y = wl_fixed_to_double(sy) / o->height;
    if (dt < .25) { p->vx += ((x - p->x) / dt - p->vx) * .5f; p->vy += ((y - p->y) / dt - p->vy) * .5f; }
    p->x = x; p->y = y; p->inside = 1; p->moved = now;
    
    // Convert logical pointer position to physical millimeters
    g_global_pointer_x = o->phys_x_mm + wl_fixed_to_double(sx) * (o->phys_w_mm / o->width);
    g_global_pointer_y = o->phys_y_mm + wl_fixed_to_double(sy) * (o->phys_h_mm / o->height);
    
    // Record globally so it crosses monitors
    if (now - g_trail[0].time > 0.05) {
        memmove(g_trail + 1, g_trail, sizeof(g_trail[0]) * 15);
        g_trail[0].x = g_global_pointer_x;
        g_trail[0].y = g_global_pointer_y;
        g_trail[0].time = now;
        if (g_ntrail < 16) g_ntrail++;
    }
    
    if (P->pointer_move && o->scene.state) P->pointer_move(&o->scene);
}

static void pointer_enter(void *d, struct wl_pointer *ptr, uint32_t serial, struct wl_surface *surface, wl_fixed_t sx, wl_fixed_t sy) {
    struct output *o;
    pointer_output = NULL;
    wl_list_for_each(o, &outputs, link) if (o->surface == surface) pointer_output = o;
    if (cursor_manager) {
        struct wp_cursor_shape_device_v1 *device = wp_cursor_shape_manager_v1_get_pointer(cursor_manager, ptr);
        wp_cursor_shape_device_v1_set_shape(device, serial, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
        wp_cursor_shape_device_v1_destroy(device);
    }
    if (pointer_output) pointer_moved(pointer_output, sx, sy);
}
static void pointer_leave(void *d, struct wl_pointer *ptr, uint32_t serial, struct wl_surface *surface) {
    struct output *o = pointer_output;
    pointer_output = NULL;
    if (!o) return;
    o->pointer.inside = o->pointer.down = 0;
    o->pointer.vx = o->pointer.vy = 0;
    if (P->pointer_leave && o->scene.state) P->pointer_leave(&o->scene);
}
static void pointer_motion(void *d, struct wl_pointer *ptr, uint32_t time, wl_fixed_t sx, wl_fixed_t sy) {
    if (pointer_output) pointer_moved(pointer_output, sx, sy);
}
static void pointer_button(void *d, struct wl_pointer *ptr, uint32_t serial, uint32_t time, uint32_t button, uint32_t state) {
    struct output *o = pointer_output;
    if (!o) return;
    o->pointer.down = state == WL_POINTER_BUTTON_STATE_PRESSED;
    if (!o->pointer.down) return;
    memmove(g_clicks + 1, g_clicks, sizeof(g_clicks[0]) * (MAX_CLICKS - 1));
    g_clicks[0].x = g_global_pointer_x; 
    g_clicks[0].y = g_global_pointer_y; 
    g_clicks[0].time = now_seconds();
    if (g_nclicks < MAX_CLICKS) g_nclicks++;
    if (P->pointer_down && o->scene.state) P->pointer_down(&o->scene);
}
static void pointer_axis(void *d, struct wl_pointer *ptr, uint32_t time, uint32_t axis, wl_fixed_t value) {}
static void pointer_frame(void *d, struct wl_pointer *ptr) {}
static void pointer_axis_source(void *d, struct wl_pointer *ptr, uint32_t source) {}
static void pointer_axis_stop(void *d, struct wl_pointer *ptr, uint32_t time, uint32_t axis) {}
static void pointer_axis_discrete(void *d, struct wl_pointer *ptr, uint32_t axis, int32_t discrete) {}
static const struct wl_pointer_listener pointer_listener = {
    pointer_enter, pointer_leave, pointer_motion, pointer_button, pointer_axis,
    pointer_frame, pointer_axis_source, pointer_axis_stop, pointer_axis_discrete};

static void seat_capabilities(void *d, struct wl_seat *s, uint32_t caps) {
    if (caps & WL_SEAT_CAPABILITY_POINTER && !wl_pointer) {
        wl_pointer = wl_seat_get_pointer(s);
        wl_pointer_add_listener(wl_pointer, &pointer_listener, NULL);
    } else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && wl_pointer) {
        // wl_pointer.release exists since version 3; older seats use the local destroy.
        if (wl_proxy_get_version((struct wl_proxy *)wl_pointer) >= 3) wl_pointer_release(wl_pointer);
        else wl_pointer_destroy(wl_pointer);
        wl_pointer = NULL; pointer_output = NULL;
    }
}
static void seat_name(void *d, struct wl_seat *s, const char *name) {}
static const struct wl_seat_listener seat_listener = {seat_capabilities, seat_name};

static void global(void *data, struct wl_registry *reg, uint32_t name, const char *iface, uint32_t version) {
    // Bind at most min(advertised, version we implement) so compositors that
    // advertise older global versions never see an invalid bind.
    if (!strcmp(iface, wl_compositor_interface.name) && !compositor)
        compositor = wl_registry_bind(reg, name, &wl_compositor_interface, version < 4 ? version : 4);
    else if (!strcmp(iface, zwlr_layer_shell_v1_interface.name) && !layer_shell && version >= 1)
        layer_shell = wl_registry_bind(reg, name, &zwlr_layer_shell_v1_interface, 1);
    else if (!strcmp(iface, wp_fractional_scale_manager_v1_interface.name) && !fractional_manager && version >= 1)
        fractional_manager = wl_registry_bind(reg, name, &wp_fractional_scale_manager_v1_interface, 1);
    else if (!strcmp(iface, wp_viewporter_interface.name) && !viewporter && version >= 1)
        viewporter = wl_registry_bind(reg, name, &wp_viewporter_interface, 1);
    else if (!strcmp(iface, wp_cursor_shape_manager_v1_interface.name) && !cursor_manager && version >= 1)
        cursor_manager = wl_registry_bind(reg, name, &wp_cursor_shape_manager_v1_interface, 1);
    else if (!strcmp(iface, wl_seat_interface.name) && !seat && version >= 1) {
        uint32_t v = version < 5 ? version : 5;
        seat = wl_registry_bind(reg, name, &wl_seat_interface, v);
        wl_seat_add_listener(seat, &seat_listener, NULL);
    } else if (!strcmp(iface, wl_output_interface.name) && version >= 1) {
        struct output *o = calloc(1, sizeof *o);
        if (!o) return;
        o->global = name; o->scale = 1; o->pointer.x = o->pointer.y = .5f; o->pointer.moved = -1e9;
        o->scene.output = o; o->scene.pointer = &o->pointer; o->scene.time = P->time;
        // Fallback name until the wl_output name event arrives; some compositors
        // advertise older wl_output versions.
        snprintf(o->name, sizeof o->name, "OUTPUT-%u", name);
        uint32_t v = version < 4 ? version : 4;
        o->wl_version = (int)v;
        o->wl = wl_registry_bind(reg, name, &wl_output_interface, v);
        wl_output_add_listener(o->wl, &output_listener, o);
        wl_list_insert(outputs.prev, &o->link);
        if (globals_ready) create_surface(o);
    }
}
static void global_remove(void *data, struct wl_registry *reg, uint32_t name) {
    struct output *o, *tmp;
    wl_list_for_each_safe(o, tmp, &outputs, link) if (o->global == name) destroy_output(o);
}
static const struct wl_registry_listener registry_listener = {global, global_remove};

// Returns -1 at EOF so the caller can stop polling a stdin that will never carry
// another command: /dev/null (systemd's default) reports POLLIN forever and would
// otherwise spin the main loop at 100% CPU.
static int read_command(int fd) {
    static char buf[1024];
    static size_t len;
    ssize_t n = read(fd, buf + len, sizeof buf - 1 - len);
    if (n == 0) { len = 0; return -1; }
    if (n < 0) { len = 0; return 0; }
    len += n; buf[len] = 0;
    char *line, *end;
    while ((end = strchr(buf, '\n'))) {
        *end = 0; line = buf;
        if (!strncmp(line, "pause", 5)) apply_pause_line(line + 5);
        memmove(buf, end + 1, len - (end + 1 - buf) + 1);
        len -= end + 1 - buf;
    }
    if (len == sizeof buf - 1) len = 0;
    return 0;
}
static void arm(int timer, double fps) {
    long ns = fps ? 1e9 / fps : 0;
    timerfd_settime(timer, 0, &(struct itimerspec){{ns / 1000000000L, ns % 1000000000L}, {0, ns ? 1 : 0}}, NULL);
}

// ---- Daemon-served preview -------------------------------------------------------------
// A preview render uses the daemon's own GL context and programs, but its own output state
// (cells, atlas, layer textures, capture FBO), and puts back every piece of shared GL state
// the wallpaper outputs depend on before returning to the event loop.

struct gl_saved {
    GLint fbo, prog, active_tex;
    GLint viewport[4];
    GLint tex[16];
    EGLSurface prev_draw, prev_read;
    int switched;
};

static int preview_ensure_context(EGLSurface *prev_draw, EGLSurface *prev_read, int *switched) {
    *prev_draw = eglGetCurrentSurface(EGL_DRAW);
    *prev_read = eglGetCurrentSurface(EGL_READ);
    *switched = 0;
    if (eglGetCurrentContext() == egl_context && *prev_draw != EGL_NO_SURFACE) return 1;
    struct output *o;
    wl_list_for_each(o, &outputs, link) {
        if (o->configured && o->egl) {
            if (!eglMakeCurrent(egl_display, o->egl, o->egl, egl_context)) return 0;
            *switched = 1;
            return 1;
        }
    }
    return 0;
}

static void preview_restore_context(EGLSurface prev_draw, EGLSurface prev_read, int switched) {
    if (!switched) return;
    if (prev_draw != EGL_NO_SURFACE && prev_read != EGL_NO_SURFACE)
        eglMakeCurrent(egl_display, prev_draw, prev_read, egl_context);
    else
        eglMakeCurrent(egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
}

static int gl_state_save(struct gl_saved *st) {
    memset(st, 0, sizeof *st);
    if (!preview_ensure_context(&st->prev_draw, &st->prev_read, &st->switched)) return 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &st->fbo);
    glGetIntegerv(GL_VIEWPORT, st->viewport);
    glGetIntegerv(GL_CURRENT_PROGRAM, &st->prog);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &st->active_tex);
    for (int i = 0; i < 16; i++) {
        glActiveTexture(GL_TEXTURE0 + i);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &st->tex[i]);
    }
    glActiveTexture(st->active_tex);
    save_uniforms(&cell_unis);
    save_uniforms(&glyph_unis);
    stack_save_uniforms();
    return 1;
}

static void gl_state_restore(struct gl_saved *st) {
    for (int i = 0; i < 16; i++) {
        glActiveTexture(GL_TEXTURE0 + i);
        glBindTexture(GL_TEXTURE_2D, st->tex[i]);
    }
    glActiveTexture(st->active_tex);
    glBindFramebuffer(GL_FRAMEBUFFER, st->fbo);
    glViewport(st->viewport[0], st->viewport[1], st->viewport[2], st->viewport[3]);
    restore_uniforms(&glyph_unis);
    restore_uniforms(&cell_unis);
    stack_restore_uniforms();
    glUseProgram(st->prog);
    preview_restore_context(st->prev_draw, st->prev_read, st->switched);
}

static int render_preview_frame(int min_x, int min_y, int max_x, int max_y, int max_dim, int bypass) {
    if (!P || !glyph_prog || (!P->stack && !cell_prog)) return 0;
    int cw = max_x - min_x, ch = max_y - min_y;
    if (cw < 1) cw = 1;
    if (ch < 1) ch = 1;
    int pw, ph;
    if (cw > ch) {
        pw = max_dim;
        ph = (int)((double)max_dim * ch / cw);
        if (ph < 1) ph = 1;
    } else {
        ph = max_dim;
        pw = (int)((double)max_dim * cw / ch);
        if (pw < 1) pw = 1;
    }

    struct gl_saved st;
    if (!gl_state_save(&st)) return 0;

    struct output *po = &preview.o;
    po->bypass = bypass;
    int changed = !preview.inited || preview.dirty || preview.gen != preset_generation ||
                  preview.geom_min_x != min_x || preview.geom_min_y != min_y ||
                  preview.geom_max_x != max_x || preview.geom_max_y != max_y ||
                  preview.geom_buf_w != pw || preview.geom_buf_h != ph;
    if (!preview.inited) {
        po->scene.output = po;
        po->scene.pointer = &po->pointer;
        po->scene.time = 0;
        po->pointer.x = 0.5f; po->pointer.y = 0.5f; po->pointer.moved = -1e9;
        po->scale = 1.0f;
        po->configured = 1;
        po->preview = 1;
        po->target_fbo = 0;
    }
    int ok = 1;
    if (changed) {
        int gw = max_x - min_x, gh = max_y - min_y;
        if (gw < 1) gw = 1;
        if (gh < 1) gh = 1;
        po->width = gw; po->height = gh;
        po->phys_x_mm = (float)min_x; po->phys_y_mm = (float)min_y;
        po->phys_w_mm = (float)gw; po->phys_h_mm = (float)gh;
        po->has_global_bounds = 1;
        po->global_bounds[0] = min_x; po->global_bounds[1] = min_y;
        po->global_bounds[2] = max_x; po->global_bounds[3] = max_y;
        po->preview = 1; po->fixed_w = pw; po->fixed_h = ph;
        setup(po);
        preview.geom_min_x = min_x; preview.geom_min_y = min_y;
        preview.geom_max_x = max_x; preview.geom_max_y = max_y;
        preview.geom_buf_w = pw; preview.geom_buf_h = ph;
        preview.gen = preset_generation;
        preview.dirty = 0;
        preview.inited = 1;
    }

    if (!preview.capture_fbo) {
        preview.capture_tex = texture(GL_NEAREST);
        glGenFramebuffers(1, &preview.capture_fbo);
        preview.capture_w = preview.capture_h = 0;
    }
    glBindTexture(GL_TEXTURE_2D, preview.capture_tex);
    if (preview.capture_w != pw || preview.capture_h != ph) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, pw, ph, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        preview.capture_w = pw; preview.capture_h = ph;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, preview.capture_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, preview.capture_tex, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) ok = 0;
    po->target_fbo = preview.capture_fbo;

    size_t frame_len = 8 + (size_t)pw * ph * 4;
    if (ok && preview.send_cap < frame_len) {
        unsigned char *nb = realloc(preview.send_buf, frame_len);
        if (!nb) ok = 0;
        else { preview.send_buf = nb; preview.send_cap = frame_len; }
    }
    size_t row_bytes = (size_t)pw * 4;
    if (ok && preview.row_cap < row_bytes) {
        unsigned char *nb = realloc(preview.row_buf, row_bytes);
        if (!nb) ok = 0;
        else { preview.row_buf = nb; preview.row_cap = row_bytes; }
    }

    if (ok) {
        struct output *ref = NULL, *each;
        wl_list_for_each(each, &outputs, link) {
            if (each->configured && each->egl) { ref = each; break; }
        }
        double now = now_seconds();
        if (ref) {
            po->scene.time = ref->scene.time;
            po->previous = now;   // dt = 0: render at the daemon's current scene time
        }
        draw(po, now);

        glBindFramebuffer(GL_FRAMEBUFFER, preview.capture_fbo);
        unsigned char *pixels = preview.send_buf + 8;
        glReadPixels(0, 0, pw, ph, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
        for (int y = 0; y < ph / 2; y++) {
            unsigned char *a = pixels + (size_t)y * row_bytes;
            unsigned char *b = pixels + (size_t)(ph - 1 - y) * row_bytes;
            memcpy(preview.row_buf, a, row_bytes);
            memcpy(a, b, row_bytes);
            memcpy(b, preview.row_buf, row_bytes);
        }
        uint32_t hdr[2] = {(uint32_t)pw, (uint32_t)ph};
        memcpy(preview.send_buf, hdr, 8);
        preview.frame_w = pw; preview.frame_h = ph;
        preview.send_len = frame_len;
        preview.send_off = 0;
    }

    gl_state_restore(&st);
    return ok;
}

static void preview_client_close(void) {
    if (preview.client_fd >= 0) {
        close(preview.client_fd);
        preview.client_fd = -1;
    }
    preview.req_len = 0;
    preview.pending = 0;
    preview.send_off = preview.send_len = 0;
}

static void preview_socket_init(void) {
    char name[96];
    const char *sock_override = getenv("ASCIISCAPE_PREVIEW_SOCKET");   // dev/test isolation
    if (sock_override && *sock_override && strlen(sock_override) < 80)
        snprintf(name, sizeof name, "%s", sock_override);
    else
        snprintf(name, sizeof name, "asciiscape-preview-%ld", (long)getuid());
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    size_t nlen = strlen(name);
    if (1 + nlen >= sizeof addr.sun_path) return;
    memcpy(addr.sun_path + 1, name, nlen);
    socklen_t alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + nlen);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        fprintf(stderr, "asciiscape-engine: preview socket: %s\n", strerror(errno));
        return;
    }
    if (bind(fd, (struct sockaddr *)&addr, alen) < 0 || listen(fd, 4) < 0) {
        fprintf(stderr, "asciiscape-engine: preview socket %s: %s\n", name, strerror(errno));
        close(fd);
        return;
    }
    preview.listen_fd = fd;
}

static void preview_accept(void) {
    for (;;) {
        int fd = accept4(preview.listen_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (preview.client_fd >= 0) close(preview.client_fd);
        preview.client_fd = fd;
        preview.req_len = 0;
        preview.pending = 0;
        preview.send_off = preview.send_len = 0;
    }
}

static void preview_read_client(void) {
    if (preview.client_fd < 0) return;
    char tmp[256];
    for (;;) {
        ssize_t n = read(preview.client_fd, tmp, sizeof tmp);
        if (n == 0) { preview_client_close(); return; }
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            preview_client_close();
            return;
        }
        size_t room = sizeof(preview.req_buf) - 1 - preview.req_len;
        size_t take = (size_t)n < room ? (size_t)n : room;
        memcpy(preview.req_buf + preview.req_len, tmp, take);
        preview.req_len += take;
        preview.req_buf[preview.req_len] = 0;
        char *nl;
        while ((nl = memchr(preview.req_buf, '\n', preview.req_len))) {
            *nl = 0;
            if (!strncmp(preview.req_buf, "frame ", 6)) {
                int a, b, c, d, m, bypass = 0;
                int got = sscanf(preview.req_buf + 6, "%d %d %d %d %d %d", &a, &b, &c, &d, &m, &bypass);
                if (got >= 5 && m > 0) {
                    if (m < 16) m = 16;
                    if (m > 2048) m = 2048;
                    preview.req_bounds[0] = a; preview.req_bounds[1] = b;
                    preview.req_bounds[2] = c; preview.req_bounds[3] = d;
                    preview.req_max_dim = m;
                    preview.req_bypass = got >= 6 && bypass != 0;
                    preview.pending = 1;
                }
            } else if (!strncmp(preview.req_buf, "pause", 5)) {
                // Per-monitor fullscreen auto-pause for the background service,
                // which has no GUI stdin pipe (systemd runs it with /dev/null).
                apply_pause_line(preview.req_buf + 5);
            }
            size_t used = (size_t)(nl - preview.req_buf) + 1;
            memmove(preview.req_buf, nl + 1, preview.req_len - used);
            preview.req_len -= used;
            preview.req_buf[preview.req_len] = 0;
        }
        if (preview.req_len == sizeof(preview.req_buf) - 1) preview.req_len = 0;
    }
}

static void preview_flush_client(void) {
    if (preview.client_fd < 0) return;
    while (preview.send_off < preview.send_len) {
        ssize_t n = send(preview.client_fd, preview.send_buf + preview.send_off,
                         preview.send_len - preview.send_off, MSG_NOSIGNAL);
        if (n > 0) { preview.send_off += (size_t)n; continue; }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        preview_client_close();
        return;
    }
    preview.send_off = preview.send_len = 0;
}

static void preview_process(double now) {
    if (preview.client_fd < 0 || !preview.pending) return;
    if (preview.send_off < preview.send_len) return;
    if (now < preview.last_render + 1.0 / 60.0) return;
    preview.last_render = now;   // also caps retries while no output context is ready
    int *b = preview.req_bounds;
    if (!render_preview_frame(b[0], b[1], b[2], b[3], preview.req_max_dim, preview.req_bypass)) return;
    preview.pending = 0;
    preview_flush_client();
}

static int preview_poll_timeout(void) {
    if (preview.client_fd < 0 || !preview.pending || preview.send_off < preview.send_len) return -1;
    double wait = preview.last_render + 1.0 / 60.0 - now_seconds();
    if (wait <= 0) return 0;
    int ms = (int)ceil(wait * 1000.0);
    return ms < 1 ? 1 : ms;
}

static int take_snapshot(int width, int height, double seconds, float px, float py, double record_fps, double warmup) {
    if (!strcmp(snapshot, "-") && record_fps <= 0) {
        fprintf(stderr, "asciiscape-engine: --snapshot - requires --record FPS\n");
        return 1;
    }
    egl_display = eglGetPlatformDisplay(0x31DD, EGL_DEFAULT_DISPLAY, NULL);
    EGLint count;
    static const EGLint config_attribs[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
                                            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE};
    static const EGLint context_attribs[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    if (!egl_display || !eglInitialize(egl_display, NULL, NULL) || !eglBindAPI(EGL_OPENGL_ES_API) ||
        !eglChooseConfig(egl_display, config_attribs, &egl_config, 1, &count) || !count ||
        !(egl_context = eglCreateContext(egl_display, egl_config, EGL_NO_CONTEXT, context_attribs))) {
        fprintf(stderr, "asciiscape-engine: no offscreen OpenGL ES 2 (EGL surfaceless)\n");
        return 1;
    }
    struct output *o = calloc(1, sizeof *o);
    o->scale = 1; o->width = width; o->height = height; o->configured = 1;
    if (global_min_x != 999999) {
        o->pos_x = global_min_x; o->pos_y = global_min_y;
        o->phys_x_mm = global_min_x;
        o->phys_y_mm = global_min_y;
        o->phys_w_mm = global_max_x - global_min_x;
        o->phys_h_mm = global_max_y - global_min_y;
    }
    o->pointer.x = px; o->pointer.y = py; o->pointer.moved = -1e9;
    o->scene.output = o; o->scene.pointer = &o->pointer; o->scene.time = P->time;
    wl_list_insert(&outputs, &o->link);
    setup(o);
    uint8_t *rgba = malloc((size_t)o->buf_w * o->buf_h * 4), *row = malloc((size_t)o->buf_w * 4);
    if (record_fps > 0) {
        double step = 1 / record_fps, now = 0;
        for (; now < warmup; now += step) draw(o, now);
        for (int i = 0, n = fmax(1, round(seconds * record_fps)); i < n; i++, now += step) {
            draw(o, now);
            glReadPixels(0, 0, o->buf_w, o->buf_h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
            for (int y = 0; y < o->buf_h / 2; y++) {
                uint8_t *a = rgba + (size_t)y * o->buf_w * 4, *b = rgba + (size_t)(o->buf_h - 1 - y) * o->buf_w * 4;
                memcpy(row, a, o->buf_w * 4); memcpy(a, b, o->buf_w * 4); memcpy(b, row, o->buf_w * 4);
            }
            if (fwrite(rgba, (size_t)o->buf_w * o->buf_h * 4, 1, stdout) != 1) {
                free(row);
                free(rgba);
                return 1;
            }
        }
        fflush(stdout);
        free(row);
        free(rgba);
        return 0;
    }
    if (g_ntest_clicks > 0) {
        for (int i = 0; i < g_ntest_clicks; i++) {
            g_clicks[i].x = o->phys_x_mm + g_test_clicks[i].x * o->phys_w_mm;
            g_clicks[i].y = o->phys_y_mm + g_test_clicks[i].y * o->phys_h_mm;
            g_clicks[i].time = -(double)g_test_clicks[i].age;
        }
        g_nclicks = g_ntest_clicks;
    }
    if (g_ntest_trail > 0) {
        for (int i = 0; i < g_ntest_trail; i++) {
            g_trail[i].x = o->phys_x_mm + g_test_trail[i].x * o->phys_w_mm;
            g_trail[i].y = o->phys_y_mm + g_test_trail[i].y * o->phys_h_mm;
            g_trail[i].time = -(double)g_test_trail[i].age;
        }
        g_ntrail = g_ntest_trail;
    }
    int frames = fmax(1, seconds * 30);
    for (int i = 0; i < frames; i++) {
        double now = i / 30.0;
        if (px >= 0) {
            o->pointer.inside = 1; o->pointer.moved = now;
            float gx = o->phys_x_mm + px * o->phys_w_mm;
            float gy = o->phys_y_mm + py * o->phys_h_mm;
            g_global_pointer_x = gx; g_global_pointer_y = gy;
            g_trail[0].x = gx; g_trail[0].y = gy; g_trail[0].time = now;
            g_ntrail = 1;
            if (P->pointer_move && o->scene.state) P->pointer_move(&o->scene);
        }
        draw(o, now);
    }
    glReadPixels(0, 0, o->buf_w, o->buf_h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    cairo_surface_t *image = cairo_image_surface_create(CAIRO_FORMAT_RGB24, o->buf_w, o->buf_h);
    uint32_t *out = (uint32_t *)cairo_image_surface_get_data(image);
    int stride = cairo_image_surface_get_stride(image) / 4;
    for (int y = 0; y < o->buf_h; y++)
        for (int x = 0; x < o->buf_w; x++) {
            const uint8_t *p = rgba + ((size_t)(o->buf_h - 1 - y) * o->buf_w + x) * 4;
            out[y * stride + x] = (uint32_t)p[0] << 16 | p[1] << 8 | p[2];
        }
    cairo_surface_mark_dirty(image);
    cairo_status_t status = cairo_surface_write_to_png(image, snapshot);
    cairo_surface_destroy(image);
    free(row);
    free(rgba);
    if (status != CAIRO_STATUS_SUCCESS) { fprintf(stderr, "asciiscape-engine: can't write %s\n", snapshot); return 1; }
    return 0;
}

static int find_in_path(const char *name, char *out, size_t outsz) {
    const char *path = getenv("PATH");
    if (!path) path = "/usr/local/bin:/usr/bin:/bin";
    const char *p = path;
    while (*p) {
        const char *e = strchr(p, ':');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        if (n == 0) {
            snprintf(out, outsz, "./%s", name);
        } else {
            snprintf(out, outsz, "%.*s/%s", (int)n, p, name);
        }
        if (access(out, X_OK) == 0) return 1;
        if (!e) break;
        p = e + 1;
    }
    out[0] = 0;
    return 0;
}

// ---- Hyprland fullscreen auto-pause -----------------------------------------
// When HYPRLAND_INSTANCE_SIGNATURE is set and hyprctl is on PATH, the engine
// itself polls `hyprctl monitors -j` / `hyprctl clients -j` about once per
// second and pauses the outputs hosting fullscreen clients, the same way the
// `pause NAME...` command does. Children are spawned with fork/execvp (no
// shell), their stdout is read non-blockingly in the main poll loop, at most
// one child runs at a time, and a hung child is killed. If hyprctl or
// Hyprland goes away the automatic pauses are cleared and outputs resume.
#define AUTO_PAUSE_INTERVAL 1.0
#define AUTO_PAUSE_CHILD_TIMEOUT 0.75
#define AUTO_PAUSE_MAX_BUF (2u * 1024u * 1024u)

struct auto_pause_state {
    int enabled;
    double next_poll;
    pid_t pid;
    int fd;
    int stage;                 // 0 = monitors, 1 = clients
    double started;
    char *buf;
    size_t len, cap;
    int overflow;
    struct { int id; char name[64]; } monitors[32];
    int nmonitors;
    char last_line[1024];      // last applied automatic pause set
    int active;                // a non-empty automatic set is applied
};
static struct auto_pause_state auto_pause = { .fd = -1 };

static void auto_pause_buf_reset(void) {
    auto_pause.len = 0;
    auto_pause.overflow = 0;
    if (auto_pause.buf) auto_pause.buf[0] = 0;
}

static void auto_pause_buf_append(const char *data, size_t n) {
    if (auto_pause.overflow) return;
    if (auto_pause.len + n + 1 > AUTO_PAUSE_MAX_BUF) { auto_pause.overflow = 1; return; }
    size_t need = auto_pause.len + n + 1;
    if (need > auto_pause.cap) {
        size_t cap = auto_pause.cap ? auto_pause.cap : 8192;
        while (cap < need) cap *= 2;
        if (cap > AUTO_PAUSE_MAX_BUF) cap = AUTO_PAUSE_MAX_BUF;
        char *nb = realloc(auto_pause.buf, cap);
        if (!nb) { auto_pause.overflow = 1; return; }
        auto_pause.buf = nb;
        auto_pause.cap = cap;
    }
    memcpy(auto_pause.buf + auto_pause.len, data, n);
    auto_pause.len += n;
    auto_pause.buf[auto_pause.len] = 0;
}

static void auto_pause_close_child(void) {
    if (auto_pause.fd >= 0) { close(auto_pause.fd); auto_pause.fd = -1; }
    if (auto_pause.pid > 0) {
        int status;
        if (waitpid(auto_pause.pid, &status, WNOHANG) == 0) {
            kill(auto_pause.pid, SIGKILL);
            waitpid(auto_pause.pid, &status, 0);
        }
        auto_pause.pid = 0;
    }
}

static void auto_pause_clear(void) {
    if (auto_pause.active) apply_pause_line("");
    auto_pause.active = 0;
    auto_pause.last_line[0] = 0;
}

static void auto_pause_fail(double now) {
    auto_pause_close_child();
    auto_pause_buf_reset();
    auto_pause.nmonitors = 0;
    auto_pause.stage = 0;
    auto_pause_clear();
    auto_pause.next_poll = now + AUTO_PAUSE_INTERVAL;
}

static void auto_pause_spawn(int stage, double now) {
    int pfd[2] = {-1, -1};
    if (pipe(pfd) != 0) { auto_pause_fail(now); return; }
    int fl = fcntl(pfd[0], F_GETFL, 0);
    if (fl >= 0) fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK);
    fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
    fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
    pid_t pid = fork();
    if (pid < 0) { close(pfd[0]); close(pfd[1]); auto_pause_fail(now); return; }
    if (pid == 0) {
        close(pfd[0]);
        int devnull_in = open("/dev/null", O_RDONLY);
        if (devnull_in >= 0) { dup2(devnull_in, STDIN_FILENO); if (devnull_in > 2) close(devnull_in); }
        int devnull_err = open("/dev/null", O_WRONLY);
        if (devnull_err >= 0) { dup2(devnull_err, STDERR_FILENO); if (devnull_err > 2) close(devnull_err); }
        dup2(pfd[1], STDOUT_FILENO);
        if (pfd[1] > 2) close(pfd[1]);
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        char *argv[4];
        argv[0] = (char *)"hyprctl";
        argv[1] = (char *)(stage == 0 ? "monitors" : "clients");
        argv[2] = (char *)"-j";
        argv[3] = NULL;
        execvp("hyprctl", argv);
        _exit(127);
    }
    close(pfd[1]);
    auto_pause.pid = pid;
    auto_pause.fd = pfd[0];
    auto_pause.stage = stage;
    auto_pause.started = now_seconds();
    auto_pause_buf_reset();
}

static int auto_pause_parse_monitors(const char *text) {
    struct json *root = json_parse(text);
    if (!root || root->type != JSON_ARRAY) { json_free(root); return 0; }
    auto_pause.nmonitors = 0;
    for (int i = 0; i < root->count && auto_pause.nmonitors < 32; i++) {
        struct json *m = root->items[i];
        if (!m || m->type != JSON_OBJECT) continue;
        struct json *idj = json_get(m, "id"), *namej = json_get(m, "name");
        if (!idj || idj->type != JSON_NUMBER) continue;
        if (!namej || namej->type != JSON_STRING || !namej->string || !*namej->string) continue;
        double d = idj->number;
        if (d < 0 || d > 1e9 || d != floor(d)) continue;
        if (strlen(namej->string) >= sizeof auto_pause.monitors[0].name) continue;
        auto_pause.monitors[auto_pause.nmonitors].id = (int)d;
        snprintf(auto_pause.monitors[auto_pause.nmonitors].name,
                 sizeof auto_pause.monitors[0].name, "%s", namej->string);
        auto_pause.nmonitors++;
    }
    json_free(root);
    return 1;
}

static int auto_pause_parse_clients(const char *text) {
    struct json *root = json_parse(text);
    if (!root || root->type != JSON_ARRAY) { json_free(root); return 0; }
    char names[16][64];
    int nn = 0;
    for (int i = 0; i < root->count; i++) {
        struct json *c = root->items[i];
        if (!c || c->type != JSON_OBJECT) continue;
        double fs = json_number(c, "fullscreen", 0);
        double fsc = json_number(c, "fullscreenClient", 0);
        if (!(fs > 0) && !(fsc > 0)) continue;
        struct json *mj = json_get(c, "monitor");
        const char *name = NULL;
        if (mj && mj->type == JSON_NUMBER) {
            double d = mj->number;
            if (d == floor(d)) {
                for (int k = 0; k < auto_pause.nmonitors; k++)
                    if (auto_pause.monitors[k].id == (int)d) { name = auto_pause.monitors[k].name; break; }
            }
        } else if (mj && mj->type == JSON_STRING && mj->string) {
            name = mj->string;
        }
        if (!name || !*name || strlen(name) >= 64) continue;
        int dup = 0;
        for (int k = 0; k < nn; k++) if (!strcmp(names[k], name)) { dup = 1; break; }
        if (!dup && nn < 16) snprintf(names[nn++], sizeof names[0], "%s", name);
    }
    json_free(root);

    char line[1024] = "";
    for (int i = 0; i < nn; i++) {
        size_t used = strlen(line);
        if (used + strlen(names[i]) + 2 >= sizeof line) break;
        if (used) strncat(line, " ", sizeof line - used - 1);
        strncat(line, names[i], sizeof line - strlen(line) - 1);
    }
    if (strcmp(line, auto_pause.last_line) != 0) {
        snprintf(auto_pause.last_line, sizeof auto_pause.last_line, "%s", line);
        if (line[0]) {
            apply_pause_line(line);
            auto_pause.active = 1;
        } else if (auto_pause.active) {
            apply_pause_line("");
            auto_pause.active = 0;
        }
    }
    return 1;
}

static void auto_pause_child_finished(void) {
    double now = now_seconds();
    if (auto_pause.fd >= 0) { close(auto_pause.fd); auto_pause.fd = -1; }
    pid_t pid = auto_pause.pid;
    auto_pause.pid = 0;
    int status = 0;
    if (pid > 0) {
        pid_t r = 0;
        for (int tries = 50; tries > 0; tries--) {
            r = waitpid(pid, &status, WNOHANG);
            if (r != 0) break;
            usleep(1000);
        }
        if (r == 0) {
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
        }
    }
    int ok = pid > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0 &&
             !auto_pause.overflow && auto_pause.buf;
    if (auto_pause.buf) auto_pause.buf[auto_pause.len] = 0;
    int stage = auto_pause.stage;
    if (!ok) { auto_pause_fail(now); return; }
    if (stage == 0) {
        if (!auto_pause_parse_monitors(auto_pause.buf)) { auto_pause_fail(now); return; }
        auto_pause_spawn(1, now);
    } else {
        if (!auto_pause_parse_clients(auto_pause.buf)) { auto_pause_fail(now); return; }
        auto_pause.nmonitors = 0;
        auto_pause_buf_reset();
        auto_pause.stage = 0;
        auto_pause.next_poll = now + AUTO_PAUSE_INTERVAL;
    }
}

static void auto_pause_handle_io(void) {
    if (auto_pause.fd < 0) return;
    for (;;) {
        char tmp[8192];
        ssize_t n = read(auto_pause.fd, tmp, sizeof tmp);
        if (n > 0) { auto_pause_buf_append(tmp, (size_t)n); continue; }
        if (n == 0) { auto_pause_child_finished(); return; }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return;
        auto_pause_fail(now_seconds());
        return;
    }
}

static int auto_pause_fd(void) {
    return auto_pause.enabled ? auto_pause.fd : -1;
}

static int auto_pause_timeout(double now) {
    if (!auto_pause.enabled) return -1;
    double due = auto_pause.pid > 0 ? auto_pause.started + AUTO_PAUSE_CHILD_TIMEOUT : auto_pause.next_poll;
    double ms = (due - now) * 1000.0;
    if (ms < 0) ms = 0;
    if (ms > 2000) ms = 2000;
    return (int)ms + 1;
}

static void auto_pause_tick(double now) {
    if (!auto_pause.enabled) return;
    const char *sig = getenv("HYPRLAND_INSTANCE_SIGNATURE");
    if (!sig || !*sig) {
        auto_pause.enabled = 0;
        auto_pause_close_child();
        auto_pause_clear();
        return;
    }
    if (auto_pause.pid > 0 && now - auto_pause.started > AUTO_PAUSE_CHILD_TIMEOUT) {
        auto_pause_fail(now);
        return;
    }
    if (auto_pause.pid == 0 && now >= auto_pause.next_poll) {
        auto_pause_spawn(0, now);
    }
}

static void auto_pause_init(void) {
    auto_pause.enabled = 0;
    auto_pause.pid = 0;
    auto_pause.fd = -1;
    auto_pause.stage = 0;
    auto_pause.next_poll = 0;
    auto_pause.started = 0;
    auto_pause.nmonitors = 0;
    auto_pause.active = 0;
    auto_pause.last_line[0] = 0;
    const char *sig = getenv("HYPRLAND_INSTANCE_SIGNATURE");
    if (!sig || !*sig) return;
    char path[4096];
    if (!find_in_path("hyprctl", path, sizeof path)) return;
    auto_pause.enabled = 1;
    auto_pause.next_poll = now_seconds() + 0.2;
}

static void auto_pause_shutdown(void) {
    if (auto_pause.pid > 0) auto_pause_close_child();
    if (auto_pause.fd >= 0) { close(auto_pause.fd); auto_pause.fd = -1; }
    if (auto_pause.buf) { free(auto_pause.buf); auto_pause.buf = NULL; auto_pause.cap = 0; }
}

static const char *info_yn(int v) { return v ? "yes" : "no"; }

static void stats_socket_name(char *name, size_t cap) {
    const char *ov = getenv("ASCIISCAPE_STATS_SOCKET");   // dev/test isolation
    if (ov && *ov && strlen(ov) < 80) snprintf(name, cap, "%s", ov);
    else snprintf(name, cap, "asciiscape-stats-%ld", (long)getuid());
}

static size_t stats_append(char *buf, size_t cap, size_t off, const char *fmt, ...) {
    if (off >= cap) return cap;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + off, cap - off, fmt, ap);
    va_end(ap);
    if (n < 0) return off;
    return (size_t)n < cap - off ? off + (size_t)n : cap - 1;
}

static void stats_socket_init(void) {
    char name[96];
    stats_socket_name(name, sizeof name);
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    size_t nlen = strlen(name);
    if (1 + nlen >= sizeof addr.sun_path) return;
    memcpy(addr.sun_path + 1, name, nlen);
    socklen_t alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + nlen);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        fprintf(stderr, "asciiscape-engine: stats socket: %s\n", strerror(errno));
        return;
    }
    if (bind(fd, (struct sockaddr *)&addr, alen) < 0 || listen(fd, 4) < 0) {
        if (errno != EADDRINUSE)
            fprintf(stderr, "asciiscape-engine: stats socket %s: %s\n", name, strerror(errno));
        close(fd);
        return;
    }
    stats_listen_fd = fd;
}

static void stats_serve(void) {
    if (stats_listen_fd < 0) return;
    for (;;) {
        int fd = accept4(stats_listen_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        char line[768];
        size_t off = 0;
        off = stats_append(line, sizeof line, off,
            "frames=%llu starved=%llu recovered=%llu max_swap_ms=%.2f slow_swaps=%llu paused=",
            g_stats.frames, g_stats.starved, g_stats.recovered, g_stats.max_swap_ms, g_stats.slow_swaps);
        struct output *o;
        int first = 1;
        wl_list_for_each(o, &outputs, link) {
            if (!o->paused) continue;
            off = stats_append(line, sizeof line, off, "%s%s", first ? "" : ",", o->name[0] ? o->name : "?");
            first = 0;
        }
        off = stats_append(line, sizeof line, off, " starved_outputs=");
        first = 1;
        wl_list_for_each(o, &outputs, link) {
            if (!o->frame_starved) continue;
            off = stats_append(line, sizeof line, off, "%s%s", first ? "" : ",", o->name[0] ? o->name : "?");
            first = 0;
        }
        off = stats_append(line, sizeof line, off, "\n");
        (void)send(fd, line, off, MSG_NOSIGNAL);
        close(fd);
    }
}

static void print_daemon_stats(void) {
    char name[96];
    stats_socket_name(name, sizeof name);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) { printf("stats: unavailable\n"); return; }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    size_t nlen = strlen(name);
    if (1 + nlen >= sizeof addr.sun_path) { close(fd); printf("stats: unavailable\n"); return; }
    memcpy(addr.sun_path + 1, name, nlen);
    socklen_t alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + nlen);
    if (connect(fd, (struct sockaddr *)&addr, alen) < 0) {
        printf("stats: unavailable (no running daemon)\n");
        close(fd);
        return;
    }
    (void)send(fd, "stats\n", 6, MSG_NOSIGNAL);
    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    if (poll(&pfd, 1, 300) <= 0) {
        printf("stats: unavailable (no response)\n");
        close(fd);
        return;
    }
    char buf[768];
    ssize_t n = recv(fd, buf, sizeof buf - 1, 0);
    if (n > 0) {
        buf[n] = 0;
        char *nl = strchr(buf, '\n');
        if (nl) *nl = 0;
        printf("stats: %s\n", buf);
    } else {
        printf("stats: unavailable (no response)\n");
    }
    close(fd);
}

static void print_egl_info(void) {
    EGLDisplay dpy = eglGetPlatformDisplay(0x31DD, EGL_DEFAULT_DISPLAY, NULL);
    if (!dpy || !eglInitialize(dpy, NULL, NULL)) {
        printf("egl: unavailable\n");
        return;
    }
    eglBindAPI(EGL_OPENGL_ES_API);
    const char *ev = eglQueryString(dpy, EGL_VENDOR);
    const char *ever = eglQueryString(dpy, EGL_VERSION);
    printf("egl: vendor=%s version=%s\n", ev ? ev : "(null)", ever ? ever : "(null)");
    static const EGLint ca[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
                                EGL_BLUE_SIZE, 8, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE};
    static const EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    static const EGLint pa[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
    EGLConfig cfg;
    EGLint ncfg = 0;
    if (!eglChooseConfig(dpy, ca, &cfg, 1, &ncfg) || !ncfg) {
        printf("gles: no ES2 config\n");
        eglTerminate(dpy);
        return;
    }
    EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, xa);
    EGLSurface surf = eglCreatePbufferSurface(dpy, cfg, pa);
    if (!ctx || !eglMakeCurrent(dpy, surf, surf, ctx)) {
        printf("gles: context unavailable\n");
        if (ctx) eglDestroyContext(dpy, ctx);
        if (surf != EGL_NO_SURFACE) eglDestroySurface(dpy, surf);
        eglTerminate(dpy);
        return;
    }
    const char *gv = (const char *)glGetString(GL_VENDOR);
    const char *gr = (const char *)glGetString(GL_RENDERER);
    const char *gver = (const char *)glGetString(GL_VERSION);
    printf("gles: vendor=%s renderer=%s version=%s\n", gv ? gv : "(null)", gr ? gr : "(null)", gver ? gver : "(null)");
    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroyContext(dpy, ctx);
    eglDestroySurface(dpy, surf);
    eglTerminate(dpy);
}

static int run_info(int spec_ok, int have_spec, const char *spec_path, const char *lib_path, int capture_needed) {
    printf("version: %s\n", ASCIISCAPE_VERSION);
    const char *de = getenv("XDG_CURRENT_DESKTOP"), *wd = getenv("WAYLAND_DISPLAY");
    const char *st = getenv("XDG_SESSION_TYPE"), *hs = getenv("HYPRLAND_INSTANCE_SIGNATURE");
    printf("session: XDG_CURRENT_DESKTOP=%s WAYLAND_DISPLAY=%s XDG_SESSION_TYPE=%s hyprland=%s\n",
           de && *de ? de : "(unset)", wd && *wd ? wd : "(unset)",
           st && *st ? st : "(unset)", hs && *hs ? "yes" : "no");
    display = wl_display_connect(NULL);
    if (!display) {
        printf("wayland: connection failed (%s)\n", strerror(errno));
        fprintf(stderr, "asciiscape-engine: --info: cannot connect to Wayland display %s (%s)\n",
                wd && *wd ? wd : "(WAYLAND_DISPLAY unset)", strerror(errno));
        return 1;
    }
    wl_list_init(&outputs);
    globals_ready = 0;
    struct wl_registry *registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &registry_listener, NULL);
    wl_display_roundtrip(display);
    wl_display_roundtrip(display);
    printf("protocols: wl_compositor=%s zwlr_layer_shell_v1=%s fractional_scale=%s viewporter=%s cursor_shape=%s wl_seat=%s\n",
           info_yn(compositor != NULL), info_yn(layer_shell != NULL), info_yn(fractional_manager != NULL),
           info_yn(viewporter != NULL), info_yn(cursor_manager != NULL), info_yn(seat != NULL));
    int nout = 0;
    struct output *o;
    wl_list_for_each(o, &outputs, link) nout++;
    printf("outputs: %d\n", nout);
    wl_list_for_each(o, &outputs, link) {
        printf("output: %s mode=%dx%d pos=%d,%d mm=%dx%d scale=%.2f transform=%d\n",
               o->name[0] ? o->name : "(unnamed)", o->width, o->height, o->pos_x, o->pos_y,
               o->geom_w_mm, o->geom_h_mm, o->scale, o->transform);
    }
    print_egl_info();
    char pbuf[4096];
    int have_parec = find_in_path("parec", pbuf, sizeof pbuf);
    printf("audio: parec=%s capture_needed=%s capture_active=%s\n",
           have_parec ? pbuf : "not found", info_yn(capture_needed), info_yn(audio_capture_active()));
    printf("spec: %s parse=%s\n", have_spec ? spec_path : "(none)",
           have_spec ? (spec_ok ? "ok" : "failed") : "none");
    printf("lib: %s\n", lib_path ? lib_path : "(none)");
    print_daemon_stats();
    wl_display_disconnect(display);
    return 0;
}

static void usage(const char *argv0) {
    fprintf(stderr, "usage: %s PRESET | --spec WALLPAPER.json [--lib DIR]\n"
                    "       [--snapshot OUT.png|- [--size WxH] [--seconds S] [--pointer X,Y] [--record FPS [--warmup S]]]\n"
                    "presets:", argv0);
    for (int i = 0; presets[i]; i++) fprintf(stderr, " %s", presets[i]->name);
    fputc('\n', stderr);
    exit(2);
}

// Self-test: deterministic frame-watchdog / generation / pause-unpause
// logic checks (no Wayland connection or GL context needed).
static int run_self_test(void) {
    int fails = 0;
    struct output a = {0}, b = {0};
    g_logs_enabled = 0;   // keep --self-test stderr clean
    wl_list_init(&outputs);
    snprintf(a.name, sizeof a.name, "DP-2");
    snprintf(b.name, sizeof b.name, "HDMI-A-1");
    wl_list_insert(outputs.prev, &a.link);
    wl_list_insert(outputs.prev, &b.link);
    options.fps = 60; options.idle_fps = 15;

    if (output_name_in_pause_list(" DP-2 HDMI-A-1", "DP-2") &&
        output_name_in_pause_list(" DP-2 HDMI-A-1", "HDMI-A-1") &&
        !output_name_in_pause_list(" DP-20", "DP-2") &&
        !output_name_in_pause_list("", "DP-2") &&
        !output_name_in_pause_list(" HDMI-A-1", "DP-2"))
        puts("PASS self-test: pause name parsing");
    else { puts("FAIL self-test: pause name parsing"); fails++; }

    if (SWAP_INTERVAL_POLICY == 0) puts("PASS self-test: active present policy is swap interval 0");
    else { puts("FAIL self-test: active present policy is swap interval 0"); fails++; }

    a.configured = 1; a.pointer.moved = 10.0;
    if (output_fps(&a, 10.5) == 60.0) puts("PASS self-test: active output runs at active fps");
    else { puts("FAIL self-test: active output runs at active fps"); fails++; }

    a.frame_pending = 1; a.frame_pending_since = 10.0; a.frame_gen = 5;
    unsigned long long starved0 = g_stats.starved;
    if (!frame_watchdog(&a, 10.15) && a.frame_pending && !a.frame_starved)
        puts("PASS self-test: watchdog does not trip before timeout");
    else { puts("FAIL self-test: watchdog does not trip before timeout"); fails++; }

    if (frame_watchdog(&a, 10.21) && !a.frame_pending && a.frame_starved && a.redraw &&
        a.frame_gen == 6 && g_stats.starved == starved0 + 1) {
        a.redraw = 0;
        puts("PASS self-test: watchdog starves stuck output, bumps generation, counts");
    } else { puts("FAIL self-test: watchdog starves stuck output, bumps generation, counts"); fails++; }

    if (output_fps(&a, 10.22) == STARVED_PROBE_FPS)
        puts("PASS self-test: starved output probes at low fixed rate (not idle fps)");
    else { puts("FAIL self-test: starved output probes at low fixed rate (not idle fps)"); fails++; }

    // Callback generation/ownership: stale gen and stale pointer change nothing.
    a.frame_cb = (struct wl_callback *)0x1;
    a.frame_ctx.o = &a; a.frame_ctx.gen = 7; a.frame_gen = 7;
    a.frame_pending = 1; a.frame_starved = 1; a.redraw = 0;
    int stale_gen = output_frame_completed(&a, (struct wl_callback *)0x1, 6);
    int stale_cb = output_frame_completed(&a, (struct wl_callback *)0x2, 7);
    if (stale_gen == 0 && stale_cb == 0 && a.frame_starved && a.frame_pending &&
        a.frame_cb == (struct wl_callback *)0x1 && !a.redraw)
        puts("PASS self-test: stale-generation/pointer callbacks do not change state");
    else { puts("FAIL self-test: stale-generation/pointer callbacks do not change state"); fails++; }

    unsigned long long recovered0 = g_stats.recovered;
    int cur = output_frame_completed(&a, (struct wl_callback *)0x1, 7);
    if ((cur & 1) && (cur & 2) && !a.frame_starved && !a.frame_pending && !a.frame_cb &&
        a.redraw && g_stats.recovered == recovered0 + 1 && output_fps(&a, 10.23) == 60.0)
        puts("PASS self-test: current-generation callback recovers starved output");
    else { puts("FAIL self-test: current-generation callback recovers starved output"); fails++; }

    // Normal (non-starved) current-generation callback clears pending only.
    a.frame_cb = (struct wl_callback *)0x3; a.frame_gen = 9; a.frame_pending = 1;
    a.frame_starved = 0; a.redraw = 0;
    cur = output_frame_completed(&a, (struct wl_callback *)0x3, 9);
    if (cur == 1 && !a.frame_pending && !a.frame_cb && !a.redraw && !a.frame_starved)
        puts("PASS self-test: normal callback clears pending without spurious redraw");
    else { puts("FAIL self-test: normal callback clears pending without spurious redraw"); fails++; }

    // One starved output still keeps the global timer armed at probe rate; paused skipped.
    a.frame_starved = 1; b.configured = 1; b.paused = 1; b.pointer.moved = 10.2;
    if (outputs_want_fps(10.3) == STARVED_PROBE_FPS)
        puts("PASS self-test: timer stays armed with starved output at probe rate");
    else { puts("FAIL self-test: timer stays armed with starved output at probe rate"); fails++; }

    // Rate limiter coalesces burst logs and reports suppressed count.
    struct log_rate lr = {0};
    unsigned sup = 0;
    int r1 = rate_log_open(&lr, 10.0, 1.0, &sup);
    int r2 = rate_log_open(&lr, 10.2, 1.0, &sup);
    int r3 = rate_log_open(&lr, 10.4, 1.0, &sup);
    int r4 = rate_log_open(&lr, 11.1, 1.0, &sup);
    if (r1 == 1 && r2 == 0 && r3 == 0 && r4 == 1 && sup == 2 && lr.suppressed == 0)
        puts("PASS self-test: log rate limiter coalesces bursts with suppressed count");
    else { puts("FAIL self-test: log rate limiter coalesces bursts with suppressed count"); fails++; }

    // pause one monitor by name: only it pauses, generation bumps, pending clears.
    a.frame_starved = 0; a.frame_pending = 1; a.frame_pending_since = 11.0; a.redraw = 0;
    a.frame_gen = 20; a.frame_cb = NULL;
    b.paused = 0; b.frame_pending = 1; b.redraw = 0; b.frame_gen = 30;
    apply_pause_line(" DP-2");
    if (a.paused && !b.paused && !a.frame_pending && !a.frame_starved && !a.redraw &&
        b.frame_pending && a.frame_gen == 21 && b.frame_gen == 30)
        puts("PASS self-test: pause by monitor name only affects listed output");
    else { puts("FAIL self-test: pause by monitor name only affects listed output"); fails++; }

    // pause both, then unpause all: pending/starved cleared, generation bumped, redraw.
    apply_pause_line(" DP-2 HDMI-A-1");
    a.frame_pending = 1; a.frame_starved = 1; b.frame_pending = 1; b.frame_starved = 1;
    a.redraw = b.redraw = 0;
    unsigned ag = a.frame_gen, bg = b.frame_gen;
    apply_pause_line("");
    if (!a.paused && !b.paused && !a.frame_pending && !b.frame_pending &&
        !a.frame_starved && !b.frame_starved && a.redraw && b.redraw &&
        a.frame_gen == ag + 1 && b.frame_gen == bg + 1)
        puts("PASS self-test: unpause clears pending/starved/generation and marks redraw");
    else { puts("FAIL self-test: unpause clears pending/starved/generation and marks redraw"); fails++; }

    a.redraw = b.redraw = 0;
    unsigned ag2 = a.frame_gen;
    output_set_paused(&a, 0);   // same state: no-op, no generation bump/redraw
    if (!a.redraw && !a.paused && a.frame_gen == ag2)
        puts("PASS self-test: same-state pause is a no-op");
    else { puts("FAIL self-test: same-state pause is a no-op"); fails++; }

    if (fails) { fprintf(stderr, "%d self-test failure(s)\n", fails); return 1; }
    puts("PASS all engine watchdog/pause self-tests");
    return 0;
}

int main(int argc, char **argv) {
    int snap_w = 1920, snap_h = 1080;
    double snap_seconds = 3, record_fps = 0, warmup = 0;
    float snap_x = -1, snap_y = -1;
    bool print_layout = false, info = false, show_version = false, self_test = false;
    double audio_loop_seconds = 0;
    const char *audio_analyze = NULL, *audio_pcm = NULL;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--spec") && i + 1 < argc) spec_path = argv[++i];
        else if (!strcmp(argv[i], "--image") && i + 1 < argc) {
            char *arg = strdup(argv[++i]);
            char *colon = strchr(arg, ':');
            if (colon) {
                *colon = '\0';
                if (m_media_count < 16) {
                    snprintf(m_media[m_media_count].name, sizeof(m_media[0].name), "%s", arg);
                    snprintf(m_media[m_media_count].image_path, sizeof(m_media[0].image_path), "%s", colon + 1);
                    m_media_count++;
                }
            } else {
                image_path = arg;
            }
        }
        else if (!strcmp(argv[i], "--depth") && i + 1 < argc) {
            char *arg = strdup(argv[++i]);
            char *colon = strchr(arg, ':');
            if (colon) {
                *colon = '\0';
                int found = 0;
                for (int k = 0; k < m_media_count; k++) {
                    if (strcmp(m_media[k].name, arg) == 0) {
                        snprintf(m_media[k].depth_path, sizeof(m_media[0].depth_path), "%s", colon + 1);
                        found = 1;
                        break;
                    }
                }
                if (!found && m_media_count < 16) {
                    snprintf(m_media[m_media_count].name, sizeof(m_media[0].name), "%s", arg);
                    snprintf(m_media[m_media_count].depth_path, sizeof(m_media[0].depth_path), "%s", colon + 1);
                    m_media_count++;
                }
            } else {
                depth_path = arg;
            }
        }
        else if (!strcmp(argv[i], "--snapshot") && i + 1 < argc) snapshot = argv[++i];
        else if (!strcmp(argv[i], "--size") && i + 1 < argc) sscanf(argv[++i], "%dx%d", &snap_w, &snap_h);
        else if (!strcmp(argv[i], "--seconds") && i + 1 < argc) snap_seconds = atof(argv[++i]);
        else if (!strcmp(argv[i], "--pointer") && i + 1 < argc) sscanf(argv[++i], "%f,%f", &snap_x, &snap_y);
        else if (!strcmp(argv[i], "--click") && i + 1 < argc) {
            float cx, cy, ca;
            if (sscanf(argv[++i], "%f,%f,%f", &cx, &cy, &ca) == 3 && g_ntest_clicks < MAX_CLICKS) {
                g_test_clicks[g_ntest_clicks].x = cx;
                g_test_clicks[g_ntest_clicks].y = cy;
                g_test_clicks[g_ntest_clicks].age = ca;
                g_ntest_clicks++;
            }
        }
        else if (!strcmp(argv[i], "--trail") && i + 1 < argc) {
            float tx, ty, ta;
            if (sscanf(argv[++i], "%f,%f,%f", &tx, &ty, &ta) == 3 && g_ntest_trail < 16) {
                g_test_trail[g_ntest_trail].x = tx;
                g_test_trail[g_ntest_trail].y = ty;
                g_test_trail[g_ntest_trail].age = ta;
                g_ntest_trail++;
            }
        }
        else if (!strcmp(argv[i], "--record") && i + 1 < argc) record_fps = fmin(120, fmax(1, atof(argv[++i])));
        else if (!strcmp(argv[i], "--warmup") && i + 1 < argc) warmup = fmax(0, atof(argv[++i]));
        else if (!strcmp(argv[i], "--lib") && i + 1 < argc) lib_dir = argv[++i];
        else if (!strcmp(argv[i], "--print-layout")) print_layout = true;
        else if (!strcmp(argv[i], "--global-min") && i + 1 < argc) sscanf(argv[++i], "%d,%d", &global_min_x, &global_min_y);
        else if (!strcmp(argv[i], "--global-max") && i + 1 < argc) sscanf(argv[++i], "%d,%d", &global_max_x, &global_max_y);
        else if (!strcmp(argv[i], "--export-base")) export_base = true;
        else if (!strcmp(argv[i], "--audio-analyze") && i + 1 < argc) audio_analyze = argv[++i];
        else if (!strcmp(argv[i], "--audio-pcm") && i + 1 < argc) audio_pcm = argv[++i];
        else if (!strcmp(argv[i], "--version")) show_version = true;
        else if (!strcmp(argv[i], "--info")) info = true;
        else if (!strcmp(argv[i], "--audio-loop") && i + 1 < argc) audio_loop_seconds = atof(argv[++i]);
        else if (!strcmp(argv[i], "--self-test")) self_test = true;
        else for (int k = 0; presets[k]; k++) if (!strcmp(presets[k]->name, argv[i])) P = presets[k];
    }
    if (show_version) {
        printf("asciiscape %s\n", ASCIISCAPE_VERSION);
        return 0;
    }
    if (self_test) return run_self_test();
    if (audio_analyze) return audio_analyze_file(audio_analyze);
    audio_init();
    if (audio_pcm) audio_set_test_file(audio_pcm);
    if (audio_loop_seconds > 0) {
        audio_set_required(1, NULL);
        double end = now_seconds() + audio_loop_seconds;
        while (now_seconds() < end) {
            double now = now_seconds();
            int fd = audio_fd();
            int timeout = audio_poll_timeout(now);
            if (timeout < 0 || timeout > 50) timeout = 50;
            if (fd >= 0) {
                struct pollfd pfd = {.fd = fd, .events = POLLIN};
                poll(&pfd, 1, timeout);
                if (pfd.revents & (POLLIN | POLLHUP | POLLERR)) audio_handle_io();
            } else {
                struct timespec ts = {0, timeout * 1000000L};
                nanosleep(&ts, NULL);
            }
            audio_tick(now_seconds());
        }
        audio_shutdown();
        return 0;
    }
    int spec_ok = 0, have_spec = spec_path != NULL;
    if (info) {
        if (spec_path) {
            P = spec_load(spec_path, lib_dir, spec_shader, sizeof spec_shader);
            spec_ok = P != NULL;
            if (!P) P = presets[0];
        } else {
            P = presets[0];
        }
    } else if (print_layout) {
        P = presets[0]; // Assign a dummy preset to prevent NULL dereferences
    } else {
        if (spec_path && !(P = spec_load(spec_path, lib_dir, spec_shader, sizeof spec_shader))) return 1;
        if (!P) usage(argv[0]);
    }
    prctl(PR_SET_PDEATHSIG, SIGTERM);
    const char *config = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
    char dir[4000];
    snprintf(dir, sizeof dir, config && *config ? "%s/asciiscape" : "%s/.config/asciiscape", config && *config ? config : home);
    snprintf(engine_json, sizeof engine_json, "%s/engine.json", dir);
    load_options();

    wl_list_init(&outputs);

    if (info) {
        int capture_needed = have_spec && spec_ok && P && P->stack && preset_audio_required(P);
        return run_info(spec_ok, have_spec, spec_path, lib_dir, capture_needed);
    }

    if (print_layout) {
        display = wl_display_connect(NULL);
        if (display) {
            struct wl_registry *registry = wl_display_get_registry(display);
            wl_registry_add_listener(registry, &registry_listener, NULL);
            wl_display_roundtrip(display);
            wl_display_roundtrip(display);
        printf("[");
            int first = 1;
            struct output *o;
            wl_list_for_each(o, &outputs, link) {
                if (!first) printf(",");
                int log_w = o->width > 0 ? o->width : 1920;
                int log_h = o->height > 0 ? o->height : 1080;

                // Physical size from EDID; ~96 dpi fallback if the monitor reports 0.
                double pw_mm = o->geom_w_mm > 0 ? o->geom_w_mm : log_w * 0.264;
                double ph_mm = o->geom_h_mm > 0 ? o->geom_h_mm : log_h * 0.264;

                // This monitor's own logical-pixel -> mm density.
                double mm_per_px_x = pw_mm / log_w;
                double mm_per_px_y = ph_mm / log_h;

                if (o->transform % 2 != 0) {
                    double t = pw_mm; pw_mm = ph_mm; ph_mm = t;
                    t = mm_per_px_x; mm_per_px_x = mm_per_px_y; mm_per_px_y = t;
                }

                printf("{\"name\":\"%s\",\"x\":%.1f,\"y\":%.1f,\"w\":%.1f,\"h\":%.1f}",
                       o->name, o->pos_x * mm_per_px_x, o->pos_y * mm_per_px_y, pw_mm, ph_mm);

                first = 0;
            }
            printf("]\n");
            fflush(stdout);
        }
        return display ? 0 : 1;
    }
    
    if (snapshot) {
        options.quality = 1;
        if (P && P->stack && preset_audio_required(P) && audio_pcm)
            audio_preload_file(audio_pcm);
        int snap_rc = take_snapshot(fmax(16, snap_w), fmax(16, snap_h), snap_seconds, snap_x, snap_y, record_fps, warmup);
        audio_shutdown();
        return snap_rc;
    }
    display = wl_display_connect(NULL);
    if (!display) { fprintf(stderr, "asciiscape-engine: no Wayland display\n"); return 1; }
    struct wl_registry *registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &registry_listener, NULL);
    wl_display_roundtrip(display);
    if (!compositor || !layer_shell) {
        fprintf(stderr, "asciiscape-engine: this compositor has no wlr-layer-shell, so wallpapers can't be drawn\n");
        return 1;
    }
    egl_display = eglGetDisplay((EGLNativeDisplayType)display);
    EGLint count;
    static const EGLint config_attribs[] = {EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
                                            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE};
    static const EGLint context_attribs[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    if (!eglInitialize(egl_display, NULL, NULL) || !eglBindAPI(EGL_OPENGL_ES_API) ||
        !eglChooseConfig(egl_display, config_attribs, &egl_config, 1, &count) || !count ||
        !(egl_context = eglCreateContext(egl_display, egl_config, EGL_NO_CONTEXT, context_attribs))) {
        fprintf(stderr, "asciiscape-engine: no OpenGL ES 2 through EGL\n");
        return 1;
    }
    globals_ready = 1;
    struct output *o, *tmp;
    wl_list_for_each(o, &outputs, link) create_surface(o);

    int timer = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC), rate = 0;
    int watch = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
    inotify_add_watch(watch, dir, IN_CLOSE_WRITE | IN_MOVED_TO);
    char spec_dir[4096] = "", shader_dir[4096] = "", depth_dir[4096] = "";
    if (spec_path) {
        snprintf(spec_dir, sizeof spec_dir, "%s", spec_path);
        *(strrchr(spec_dir, '/') ? strrchr(spec_dir, '/') : spec_dir) = 0;
        inotify_add_watch(watch, *spec_dir ? spec_dir : ".", IN_CLOSE_WRITE | IN_MOVED_TO);
        snprintf(shader_dir, sizeof shader_dir, "%s", spec_shader);
        if (strrchr(shader_dir, '/')) { *strrchr(shader_dir, '/') = 0; inotify_add_watch(watch, shader_dir, IN_CLOSE_WRITE | IN_MOVED_TO); }
        if (P->depth[0]) {
            snprintf(depth_dir, sizeof depth_dir, "%s", P->depth);
            if (strrchr(depth_dir, '/')) { *strrchr(depth_dir, '/') = 0; inotify_add_watch(watch, depth_dir, IN_CLOSE_WRITE | IN_MOVED_TO); }
        }
    }
    preview_socket_init();
    stats_socket_init();
    auto_pause_init();
    signal(SIGTERM, on_quit_signal);
    signal(SIGINT, on_quit_signal);
    struct pollfd fds[9] = {{wl_display_get_fd(display), POLLIN}, {timer, POLLIN}, {watch, POLLIN}, {0, POLLIN},
                            {preview.listen_fd, POLLIN}, {-1, 0}, {-1, 0}, {stats_listen_fd, POLLIN}, {-1, 0}};
    for (;;) {
        if (quit_requested) break;
        double now = now_seconds();
        if (P && P->stack) audio_set_required(preset_audio_required(P), stack_audio_device(P->stack));
        else audio_set_required(0, NULL);
        audio_tick(now);
        wl_list_for_each_safe(o, tmp, &outputs, link) if (o->configured && o->dirty) { setup(o); draw(o, now); }
        wl_list_for_each(o, &outputs, link) frame_watchdog(o, now);
        process_redraws(now);
        preview_process(now_seconds());
        auto_pause_tick(now_seconds());
        int want = (int)outputs_want_fps(now);
        if (want != rate) arm(timer, rate = want);

        fds[4].fd = preview.listen_fd;
        fds[4].events = POLLIN;
        fds[5].fd = preview.client_fd;
        fds[5].events = POLLIN | (preview.send_off < preview.send_len ? POLLOUT : 0);
        fds[6].fd = audio_fd();
        fds[6].events = POLLIN;
        fds[8].fd = auto_pause_fd();
        fds[8].events = POLLIN;
        while (wl_display_prepare_read(display)) wl_display_dispatch_pending(display);
        wl_display_flush(display);
        int timeout = preview_poll_timeout();
        int audio_timeout = audio_poll_timeout(now_seconds());
        if (audio_timeout >= 0 && (timeout < 0 || audio_timeout < timeout)) timeout = audio_timeout;
        int auto_timeout = auto_pause_timeout(now_seconds());
        if (auto_timeout >= 0 && (timeout < 0 || auto_timeout < timeout)) timeout = auto_timeout;
        if (poll(fds, 9, timeout) < 0) { wl_display_cancel_read(display); continue; }
        if (fds[0].revents & POLLIN) wl_display_read_events(display); else wl_display_cancel_read(display);
        if (fds[0].revents & (POLLHUP | POLLERR)) return 0;
        wl_display_dispatch_pending(display);
        if (fds[3].revents & POLLIN && read_command(0) < 0) fds[3].fd = -1;
        if (fds[3].revents & (POLLHUP | POLLERR)) fds[3].fd = -1;
        if (fds[4].revents & POLLIN) { preview_accept(); fds[5].fd = -1; }
        if (fds[5].fd >= 0 && preview.client_fd >= 0 && fds[5].fd == preview.client_fd) {
            int rev = fds[5].revents;
            if (rev & POLLIN) preview_read_client();
            if (preview.client_fd >= 0 && (rev & POLLOUT)) preview_flush_client();
            if (preview.client_fd >= 0 && (rev & (POLLHUP | POLLERR | POLLNVAL))) preview_client_close();
        }
        if (fds[6].fd >= 0 && fds[6].revents) audio_handle_io();
        if (fds[7].fd >= 0 && (fds[7].revents & POLLIN)) stats_serve();
        if (fds[8].fd >= 0 && fds[8].revents) auto_pause_handle_io();
        if (fds[2].revents & POLLIN) {
            char events[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
            ssize_t n = read(watch, events, sizeof events);
            int options_changed = 0, spec_changed = 0;
            for (char *e = events; n > 0 && e < events + n; e += sizeof(struct inotify_event) + ((struct inotify_event *)e)->len) {
                const char *name = ((struct inotify_event *)e)->len ? ((struct inotify_event *)e)->name : "";
                if (!strcmp(name, "engine.json")) options_changed = 1;
                const char *spec_name = spec_path ? (strrchr(spec_path, '/') ? strrchr(spec_path, '/') + 1 : spec_path) : NULL;
                const char *shader_name = strrchr(spec_shader, '/') ? strrchr(spec_shader, '/') + 1 : NULL;
                const char *depth_name = P->depth[0] ? (strrchr(P->depth, '/') ? strrchr(P->depth, '/') + 1 : P->depth) : NULL;
                if ((spec_name && !strcmp(name, spec_name)) || 
                    (shader_name && !strcmp(name, shader_name)) ||
                    (depth_name && !strcmp(name, depth_name))) spec_changed = 1;
            }
            if (options_changed && load_options())
                wl_list_for_each(o, &outputs, link) o->dirty = 1;
            if (spec_changed) {
                const struct preset *next = NULL;
                enum spec_reload_result res =
                    spec_reload(spec_path, lib_dir, spec_shader, sizeof spec_shader, &next);
                if (res == SPEC_RELOAD_UNIFORMS) {
                    wl_list_for_each(o, &outputs, link)
                        if (o->configured && !o->paused && !o->frame_pending) draw(o, now_seconds());
                } else if (res == SPEC_RELOAD_FULL && next) {
                    if (pending) spec_free(pending);
                    pending = next;
                    wl_list_for_each(o, &outputs, link) o->dirty = 1;
                }
            }
        }
        if (fds[1].revents & POLLIN) {
            uint64_t ticks;
            if (read(timer, &ticks, sizeof ticks) < 0) continue;
            now = now_seconds();
            wl_list_for_each(o, &outputs, link) {
                if (!o->configured || o->dirty || o->paused) continue;
                if (o->frame_pending && !o->frame_starved) continue;
                double fps = output_fps(o, now);
                if (fps > 0 && now - o->last >= 1 / fps - .002) { o->last = now; draw(o, now); }
            }
        }
        // Watchdog + pause/unpause redraw pass after all events of this loop.
        now = now_seconds();
        wl_list_for_each(o, &outputs, link) frame_watchdog(o, now);
        process_redraws(now);
    }
    auto_pause_shutdown();
    audio_shutdown();
    return 0;
}
