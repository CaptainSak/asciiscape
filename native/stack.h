#ifndef STACK_H
#define STACK_H

#include <GLES2/gl2.h>
#include <stdint.h>

struct json;
struct preset;

#define STACK_MAX_MODULES 32
#define STACK_MAX_PARAMS 32
#define STACK_MAX_MANIFEST_MODULES 64

#define STACK_KIND_TRANSFORM 0
#define STACK_KIND_CONTRIBUTION 1
#define STACK_SCOPE_LAYER 0
#define STACK_SCOPE_MASTER 1
#define STACK_DATA_PREVIOUS 0
#define STACK_DATA_SOURCE 1

#define STACK_PARAM_FLOAT 0
#define STACK_PARAM_BOOL 1
#define STACK_PARAM_COLOUR 2
#define STACK_PARAM_ENUM 3
#define STACK_PARAM_INT 4

#define STACK_MAX_TRAIL 16
#define STACK_MAX_CLICKS 8

// Master-fixed (screen interaction) controls, in manifest order.
enum {
    STACK_FIX_CURSOR_ENABLED = 0,
    STACK_FIX_WARP_STRENGTH,
    STACK_FIX_WARP_RADIUS,
    STACK_FIX_WARP_PLATEAU,
    STACK_FIX_WARP_SHAPE,
    STACK_FIX_RIPPLE_ENABLED,
    STACK_FIX_RIPPLE_SPEED,
    STACK_FIX_RIPPLE_FREQ,
    STACK_FIX_RIPPLE_WIDTH,
    STACK_FIX_COUNT
};

struct stack_module_instance {
    int def_index;
    int enabled;
    int data;
    float amount;
    int blend;
    float direction;
    float params[STACK_MAX_PARAMS][3];
};

struct stack_layer_modules {
    int nmodules;
    struct stack_module_instance modules[STACK_MAX_MODULES];
};

struct stack_spec {
    int version;
    int parallax_enabled;
    float fixed[STACK_FIX_COUNT];
    int nlayers;
    struct stack_layer_modules layers[4];
    struct stack_layer_modules master;
    char audio_device[256];   // stack.audio_device override, default @DEFAULT_MONITOR@
};

struct stack_state;   // per-output cell-grid buffers (opaque)

struct stack_frame_inputs {
    struct stack_spec *spec;
    const struct preset *preset;
    int cols, rows;
    float size_w_mm, size_h_mm;
    float monitor_x_mm, monitor_y_mm;
    float global_min_x, global_min_y, global_max_x, global_max_y;
    float global_pointer_x, global_pointer_y;
    float trail[STACK_MAX_TRAIL][3];
    float clicks[STACK_MAX_CLICKS][3];
    float time;
    GLuint layer_tex[4], layer_depth_tex[4], empty_depth;
    float layer_size[4][2];
    GLuint cells_fbo;
    GLuint lut_tex;
    int glyphs;
    int use_lut;
    int bypass;        // preview bypass: plain layer composite + ASCII, no modules/fixed
    int export_base;   // --export-base full-res plain composite template
    int buf_w, buf_h;
    GLuint target_fbo;
    float audio_level, audio_bass, audio_mid, audio_treble;
    float audio_level_slow, audio_bass_slow, audio_mid_slow, audio_treble_slow;
    float audio_centroid, audio_spread, audio_fullness;
    float audio_occupancy, audio_bass_share, audio_mid_share, audio_treble_share;
    float audio_dynamics;
    float audio_presence;   // presence envelope 0..1
    GLuint spectrum_tex;   // 64x1 8-bit band texture (band i at texel i)
    GLuint audio_history_tex;   // recent-audio ring: RGBA8 68 x 96
    float audio_history_meta[4]; // (write_pos, count, rate_hz, frames)
    float audio_history_active;  // 1 if any history sample is non-zero
};

// Parse/validate a top-level stack spec (requires a readable manifest and
// stack shader files under lib). Returns NULL and writes one clear line to
// stderr on failure; legacy specs never call this.
struct stack_spec *stack_spec_parse(const struct json *root, const char *lib,
                                    const char *spec_path);
void stack_spec_free(struct stack_spec *spec);

// Compile/cache built-in and module programs (GL context must be current).
int stack_prepare(struct stack_spec *spec);
void stack_release_manifest(void);

// True if any enabled module in the active stack has an audio-sensitivity
// parameter (manifest flag "audio": true) above zero.
int stack_audio_required(const struct stack_spec *spec);
const char *stack_audio_device(const struct stack_spec *spec);

// Per-output cell-grid buffers.
int stack_output_resize(struct stack_state **state, int cols, int rows);
void stack_output_free(struct stack_state *state);

// Render the full layer -> module -> master -> cells pipeline into cells_fbo.
int stack_draw_cells(struct stack_state *state, const struct stack_frame_inputs *in);
// Render the full-resolution plain layer composite template (--export-base).
int stack_draw_export(const struct stack_frame_inputs *in);

// Preview GL state save/restore hooks for stack programs/uniforms.
void stack_save_uniforms(void);
void stack_restore_uniforms(void);

#endif
