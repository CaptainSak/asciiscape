#ifndef AUDIO_H
#define AUDIO_H

#include <stddef.h>

#define AUDIO_BANDS 64
#define AUDIO_SAMPLE_RATE 48000
#define AUDIO_FFT_SIZE 1024
#define AUDIO_HOP_SIZE 256
// Wave history ring: recent audio sampled at 32 Hz for ~3 s. Each row/texel
// carries RGBA8: columns 0..63 R=fast band, G=slow band; columns 64..67
// R=fast level/bass/mid/treble, G=slow. Exposed to stack shaders as a small
// RGBA texture (u_audio_history) with helpers in module_common.glsl.
#define AUDIO_HISTORY_FRAMES 96
#define AUDIO_HISTORY_COLS 68
#define AUDIO_HISTORY_RATE 32.0f
// History counts as "active" only while a nonzero row exists inside
// this recent window (16 frames = 0.5 s at 32 Hz, covering the 0.32 s max wave
// travel); older nonzero rows alone no longer keep the module active.
#define AUDIO_HISTORY_ACTIVE_FRAMES 16

struct audio_state {
    float level, bass, mid, treble;
    float level_slow, bass_slow, mid_slow, treble_slow;
    // Continuous palette / depth scalars (0..1, zero in silence):
    // centroid = energy-weighted mean band index / 63 (bass -> treble);
    // spread   = 0.50*normalized spectral entropy + 0.35*upper-half energy
    //            fraction + 0.15*(1-bass) (0 focused bass, 1 broad/bright);
    // fullness = 0.60*band occupancy (bands > 0.05) + 0.40*level.
    // See update_scalars() in audio.c for the exact formulas.
    float centroid, spread, fullness;
    // Spectral palette scalars (0..1, zero in silence):
    // bass/mid/treble_share = region energy fractions (bands 0..21 <=250 Hz,
    //   22..42 <=2 kHz, 43..63 treble; w=b^2 normalized by total energy);
    // occupancy = volume-independent soft count of bands within ~21 dB of the
    //   strongest band (bands relative to the current max band, NOT level).
    float occupancy, bass_share, mid_share, treble_share;
    // Dynamics scalar d in 0..1 (ppp->0, fff->1): 80 ms attack / 400 ms
    // release smoothed level, normalized against a 4 s sliding min/max window
    // (32 Hz ring, 128 frames) with a minimum span; steady signal settles at
    // 0.5, silence resets to 0.5. See update_scalars()/update_dynamics().
    float dynamics;
    // Audio presence envelope P in 0..1 (see update_scalars()):
    // smoothed activity target smoothstep(1e-4, 0.25, level); exponential
    // attack tau 0.050 s; finite-time quadratic release dP/dt = -sqrt(P)/0.46 s
    // (full scale 1 -> exact 0 in 0.46 s). Drives palette weight, dynamic
    // brightness excursion and history end together; exact 0 in silence.
    float presence;
    float dyn_env;
    int dyn_ring_pos, dyn_ring_count;
    float dyn_ring[128];
    float dyn_clock, dyn_warmup, dyn_silent;
    int history_pos, history_count, history_active;
    float bands[AUDIO_BANDS];
};

// Initialize the DSP tables and state (signals zero). Safe to call once.
void audio_init(void);
// Stop capture, SIGTERM and reap any child, release synthetic buffers.
void audio_shutdown(void);

// Optional dev/test synthetic input: raw s16le 48 kHz stereo PCM file. Used
// instead of parec when set; off by default. In daemon mode it is looped at
// real-time pace; snapshots preload it synchronously with audio_preload_file.
void audio_set_test_file(const char *path);
// Feed a raw PCM file through the exact DSP path and print a CSV time series
// (standalone test hook; no parec, no Wayland). Returns 0 on success.
int audio_analyze_file(const char *path);
// Synchronously feed a raw PCM file (snapshot/record test hook) and leave the
// DSP steady-state values ready for draw.
int audio_preload_file(const char *path);

// Enable/disable capture based on whether any enabled module has an audio
// sensitivity parameter > 0. `device` defaults to @DEFAULT_MONITOR@.
void audio_set_required(int required, const char *device);
int audio_fd(void);
void audio_handle_io(void);
void audio_tick(double now);
int audio_poll_timeout(double now);
void audio_get_state(struct audio_state *out);
// 1 while a capture source (parec, or a synthetic test source) is active.
int audio_capture_active(void);
// Recent-audio history texture bytes (AUDIO_HISTORY_COLS x AUDIO_HISTORY_FRAMES
// RGBA8, ring order) and a monotonic version counter bumped when it changes.
const unsigned char *audio_history_pixels(int *version);

#endif
