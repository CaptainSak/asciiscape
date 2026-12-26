// Audio reactivity: parec capture, 1024-sample Hann FFT, 64 log-spaced bands
// (30 Hz..16 kHz), smoothed scalars and a synthetic PCM test hook. All DSP runs
// in the engine's existing poll loop; no threads and no per-frame allocations.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "audio.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

// 90% attack in ~10 ms (tau 4.34 ms), 95% release in ~200 ms (tau 66.8 ms).
#define ATTACK_TAU 0.0017f   // ~90% in ~4 ms
#define RELEASE_TAU 0.0668f  // ~95% release in ~200 ms
#define SLOW_RELEASE_TAU 0.25f
#define BAND_FLOOR 1e-4f
// Dynamics measure d: smoothed musical level (80 ms attack / 400 ms
// release) normalized by the min/max of the last 4 s (128 x 32 Hz window,
// DYN_MIN_SPAN guards steady input so it settles at neutral 0.5).
#define DYN_ATTACK_TAU 0.080f
#define DYN_RELEASE_TAU 0.400f
#define DYN_WINDOW_SECONDS 4.0f
#define DYN_RATE 32.0f
#define DYN_FRAMES 128
#define DYN_WARMUP 0.5f
#define DYN_MIN_SPAN 0.06f
#define DYN_OUT_TAU 0.040f
#define DYN_SILENCE_SECONDS 0.25f
// Presence envelope constants (see update_scalars()).
#define PRES_ATTACK_TAU 0.050f   // exponential attack: 63% in 50 ms, 90% in 115 ms
#define PRES_RELEASE_TIME 0.46f  // full-scale release 1 -> 0 (quadratic, finite)
#define PRES_FULL_LEVEL 0.25f    // activity target reaches 1 by this band level
#define PRES_FLOOR 1e-4f         // existing band floor: below it P snaps to 0
#define HISTORY_PERIOD (1.0f / AUDIO_HISTORY_RATE)
#define RESPAWN_SECONDS 2.0
#define SAMPLE_TIMEOUT_SECONDS 2.0

struct audio_ctx {
    int init;
    int required;
    char device[256];

    // DSP
    float hann[AUDIO_FFT_SIZE];
    float tw_re[AUDIO_FFT_SIZE / 2], tw_im[AUDIO_FFT_SIZE / 2];
    int bitrev[AUDIO_FFT_SIZE];
    int band_has_bins[AUDIO_BANDS];
    int band_lo[AUDIO_BANDS], band_hi[AUDIO_BANDS];
    float band_center_f[AUDIO_BANDS];
    float band_center_bin[AUDIO_BANDS];
    float ring[AUDIO_FFT_SIZE];
    int ring_pos;
    int hop_fill;
    int has_hop;
    float target[AUDIO_BANDS];
    float bands[AUDIO_BANDS];
    float bands_slow[AUDIO_BANDS];
    float level, bass, mid, treble;
    float level_slow, bass_slow, mid_slow, treble_slow;
    float centroid, spread, fullness;   // continuous palette scalars
    float occupancy, bass_share, mid_share, treble_share;   // spectral palette scalars
    float dynamics, dyn_env, dyn_clock, dyn_warmup, dyn_silent;
    float presence;
    int dyn_ring_pos, dyn_ring_count;
    float dyn_ring[128];
    unsigned char hist_px[AUDIO_HISTORY_FRAMES * AUDIO_HISTORY_COLS * 4];
    unsigned char hist_row_nz[AUDIO_HISTORY_FRAMES];
    int hist_pos, hist_count, hist_active, hist_version;
    float hist_accum;
    float re[AUDIO_FFT_SIZE], im[AUDIO_FFT_SIZE], mag[AUDIO_FFT_SIZE / 2 + 1];
    unsigned long long samples_total;
    int analyzing;

    // Synthetic test input
    char test_file[4096];
    unsigned char *test_data;
    size_t test_len;
    size_t test_pos;
    int test_active;
    double test_t0;
    double test_fed_frames;

    // Parec capture
    int source_active;
    pid_t pid;
    int fd;
    unsigned char acc[4];
    int acc_len;
    double next_respawn;
    double last_sample_time;
    int failure_logged;
    int ever_failed;
    int audio_working;
    int err_fd;
    char err_buf[512];
    int err_len;
    int decay_active;
    double last_decay;

    // Default-sink follow: optional pactl get-default-sink poll (same libpulse
    // package as parec; no extra dependency). When the default sink changes,
    // parec is restarted so @DEFAULT_MONITOR@ resolves to the new sink.
    pid_t sink_pid;
    int sink_fd;
    char sink_out[128];
    int sink_out_len;
    double sink_started;
    double next_sink_check;
    int sink_broken;
    int sink_switch_pending;
    char last_sink[128];

    // Misc
    double last_tick;
};

static struct audio_ctx A;

static double audio_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static float clamp01(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }

static void init_tables(void) {
    const int N = AUDIO_FFT_SIZE;
    for (int i = 0; i < N; i++) {
        A.hann[i] = 0.5f * (1.0f - cosf(2.0f * (float)M_PI * (float)i / (float)N));
        int r = 0;
        for (int b = 0; b < 10; b++) if (i & (1 << b)) r |= 1 << (9 - b);
        A.bitrev[i] = r;
    }
    for (int i = 0; i < N / 2; i++) {
        double a = 2.0 * M_PI * i / (double)N;
        A.tw_re[i] = (float)cos(a);
        A.tw_im[i] = (float)-sin(a);
    }
    // 64 log-spaced bands from 30 Hz to 16 kHz.
    double ratio = 16000.0 / 30.0;
    double bin_hz = (double)AUDIO_SAMPLE_RATE / (double)N;
    for (int i = 0; i < AUDIO_BANDS; i++) {
        double flo = 30.0 * pow(ratio, (double)i / (double)AUDIO_BANDS);
        double fhi = 30.0 * pow(ratio, (double)(i + 1) / (double)AUDIO_BANDS);
        double fcen = sqrt(flo * fhi);
        A.band_center_f[i] = (float)fcen;
        A.band_center_bin[i] = (float)(fcen / bin_hz);
        int k0 = (int)ceil(flo / bin_hz);
        int k1 = (int)floor(fhi / bin_hz);
        if (k0 < 1) k0 = 1;
        if (k1 > N / 2) k1 = N / 2;
        if (k1 >= k0) {
            A.band_has_bins[i] = 1;
            A.band_lo[i] = k0;
            A.band_hi[i] = k1 + 1;
        } else {
            A.band_has_bins[i] = 0;
            A.band_lo[i] = A.band_hi[i] = 0;
        }
    }
}

void audio_init(void) {
    if (A.init) return;
    memset(&A, 0, sizeof A);
    init_tables();
    snprintf(A.device, sizeof A.device, "@DEFAULT_MONITOR@");
    A.fd = -1;
    A.err_fd = -1;
    A.next_respawn = 0;
    A.init = 1;
}

static void stop_sink_child(void) {
    if (A.sink_fd >= 0) { close(A.sink_fd); A.sink_fd = -1; }
    if (A.sink_pid > 0) {
        int st = 0;
        kill(A.sink_pid, SIGTERM);
        int reaped = 0;
        for (int i = 0; i < 20; i++) {
            if (waitpid(A.sink_pid, &st, WNOHANG) == A.sink_pid) { reaped = 1; break; }
            struct timespec ts = {0, 5 * 1000 * 1000};
            nanosleep(&ts, NULL);
        }
        if (!reaped) { kill(A.sink_pid, SIGKILL); waitpid(A.sink_pid, &st, 0); }
        A.sink_pid = 0;
    }
    A.sink_out_len = 0;
    A.sink_out[0] = 0;
}

static void stop_child_now(void) {
    stop_sink_child();
    if (A.pid > 0) {
        kill(A.pid, SIGTERM);
        int st = 0;
        int reaped = 0;
        for (int i = 0; i < 30; i++) {
            pid_t r = waitpid(A.pid, &st, WNOHANG);
            if (r == A.pid) { reaped = 1; break; }
            struct timespec ts = {0, 10 * 1000 * 1000};
            nanosleep(&ts, NULL);
        }
        if (!reaped) {
            kill(A.pid, SIGKILL);
            waitpid(A.pid, &st, 0);
        }
        A.pid = 0;
    }
    if (A.fd >= 0) {
        close(A.fd);
        A.fd = -1;
    }
    if (A.err_fd >= 0) {
        close(A.err_fd);
        A.err_fd = -1;
    }
    A.err_len = 0;
    A.err_buf[0] = 0;
    A.acc_len = 0;
    A.source_active = 0;
    A.test_active = 0;
}

void audio_shutdown(void) {
    if (!A.init) return;
    stop_child_now();
    if (A.test_data) { free(A.test_data); A.test_data = NULL; }
    A.test_len = A.test_pos = 0;
    A.required = 0;
    audio_init(); // state stays allocated/zeroed only on first init; re-init tables cheaply
    // audio_init() is a no-op once initialized; zero signals explicitly
    memset(A.bands, 0, sizeof A.bands);
    memset(A.target, 0, sizeof A.target);
    A.level = A.bass = A.mid = A.treble = 0;
    A.hop_fill = 0;
}

void audio_set_test_file(const char *path) {
    audio_init();
    if (path && *path) {
        if (A.test_file[0] && strcmp(A.test_file, path) == 0) return;
        snprintf(A.test_file, sizeof A.test_file, "%s", path);
        if (A.test_data) { free(A.test_data); A.test_data = NULL; }
        A.test_len = A.test_pos = 0;
    } else {
        A.test_file[0] = 0;
        if (A.test_data) { free(A.test_data); A.test_data = NULL; }
        A.test_len = A.test_pos = 0;
    }
}

static void fft1024(void) {
    const int N = AUDIO_FFT_SIZE;
    for (int i = 0; i < N; i++) {
        int j = A.bitrev[i];
        if (j > i) {
            float tr = A.re[i]; A.re[i] = A.re[j]; A.re[j] = tr;
            float ti = A.im[i]; A.im[i] = A.im[j]; A.im[j] = ti;
        }
    }
    for (int len = 2; len <= N; len <<= 1) {
        int half = len >> 1;
        int tw_step = N / len;
        for (int i = 0; i < N; i += len) {
            for (int k = 0; k < half; k++) {
                float wr = A.tw_re[k * tw_step], wi = A.tw_im[k * tw_step];
                int a = i + k, b = a + half;
                float xr = A.re[b] * wr - A.im[b] * wi;
                float xi = A.re[b] * wi + A.im[b] * wr;
                A.re[b] = A.re[a] - xr; A.im[b] = A.im[a] - xi;
                A.re[a] += xr; A.im[a] += xi;
            }
        }
    }
}

static float slow_follow(float cur, float tgt, float atk, float rel) {
    float v;
    if (tgt > cur) v = cur + (tgt - cur) * atk;
    else v = tgt + (cur - tgt) * rel;
    if (v < BAND_FLOOR) v = 0.0f;
    return clamp01(v);
}

static void clear_history(void) {
    memset(A.hist_px, 0, sizeof A.hist_px);
    memset(A.hist_row_nz, 0, sizeof A.hist_row_nz);
    A.hist_pos = 0;
    A.hist_count = 0;
    A.hist_active = 0;
    A.hist_accum = 0.0f;
    A.hist_version++;
}

static void push_history(void) {
    unsigned char *row = A.hist_px + (size_t)A.hist_pos * AUDIO_HISTORY_COLS * 4;
    memset(row, 0, AUDIO_HISTORY_COLS * 4);
    int nz = 0;
    // Once the presence envelope has reached exact zero only zero
    // rows are recorded (slow-release history tails no longer keep the wave
    // history active after the release).
    if (A.presence > 0.0f) {
        for (int i = 0; i < AUDIO_BANDS; i++) {
            unsigned char f = (unsigned char)(clamp01(A.bands[i]) * 255.0f + 0.5f);
            unsigned char sl = (unsigned char)(clamp01(A.bands_slow[i]) * 255.0f + 0.5f);
            row[i * 4 + 0] = f;
            row[i * 4 + 1] = sl;
            if (f || sl) nz = 1;
        }
        float fast[4] = {A.level, A.bass, A.mid, A.treble};
        float slow[4] = {A.level_slow, A.bass_slow, A.mid_slow, A.treble_slow};
        for (int i = 0; i < 4; i++) {
            unsigned char f = (unsigned char)(clamp01(fast[i]) * 255.0f + 0.5f);
            unsigned char sl = (unsigned char)(clamp01(slow[i]) * 255.0f + 0.5f);
            row[(64 + i) * 4 + 0] = f;
            row[(64 + i) * 4 + 1] = sl;
            if (f || sl) nz = 1;
        }
    }
    A.hist_row_nz[A.hist_pos] = (unsigned char)nz;
    A.hist_pos = (A.hist_pos + 1) % AUDIO_HISTORY_FRAMES;
    if (A.hist_count < AUDIO_HISTORY_FRAMES) A.hist_count++;
    // Active only while a nonzero row exists inside the recent window that
    // covers the maximum wave travel (0.5 s >= 0.32 s wave travel).
    int any = 0;
    int win = A.hist_count < AUDIO_HISTORY_ACTIVE_FRAMES ? A.hist_count
                                                         : AUDIO_HISTORY_ACTIVE_FRAMES;
    for (int i = 0; i < win && !any; i++) {
        int idx = A.hist_pos - 1 - i;
        if (idx < 0) idx += AUDIO_HISTORY_FRAMES;
        if (A.hist_row_nz[idx]) any = 1;
    }
    A.hist_active = any;
    A.hist_version++;
}

static void reset_dynamics_window(void) {
    A.dyn_env = 0.0f;
    A.dyn_ring_pos = 0;
    A.dyn_ring_count = 0;
    A.dyn_clock = 0.0f;
    A.dyn_warmup = 0.0f;
    memset(A.dyn_ring, 0, sizeof A.dyn_ring);
}

static void reset_dynamics(void) {
    reset_dynamics_window();
    A.dynamics = 0.5f;
    A.dyn_silent = 0.0f;
}

// Dynamics measure d in 0..1 (ppp -> 0, fff -> 1):
//   1. smoothed level env: one-pole on the dB-mapped band level A.level with
//      80 ms attack / 400 ms release;
//   2. slow adaptive normalization: a 4 s sliding window (128 samples at
//      32 Hz, seeded with the settled env over the first 0.5 s so a steady
//      signal has zero span) tracks the recent quiet/loud min/max lo, hi;
//   3. d_raw = 0.5 + (env - (lo+hi)/2) / max(hi-lo, 0.06), clamped 0..1.
//      Quasi-static input gives lo~hi~env -> d=0.5 (neutral); the ppp/fff
//      extrema of recent material give d=0/1; because the dB-mapped level is
//      additive a softly mastered and a loud master get the same d.
//   4. d is lightly smoothed (40 ms) to remove 32 Hz window-boundary steps;
//      >0.25 s of silence resets env/window while d returns to neutral 0.5
//      through the same 40 ms output smoothing (no snap step).
static void update_dynamics(float dt) {
    float target = clamp01(A.level);
    if (A.level <= 1e-4f) {
        A.dyn_silent += dt;
        if (A.dyn_silent >= DYN_SILENCE_SECONDS) {
            reset_dynamics_window();
            if (dt <= 0.0f) return;
            float ko = 1.0f - expf(-dt / DYN_OUT_TAU);
            A.dynamics += (0.5f - A.dynamics) * ko;
            A.dynamics = clamp01(A.dynamics);
            return;
        }
    } else {
        A.dyn_silent = 0.0f;
    }
    if (dt <= 0.0f) return;
    float tau = target > A.dyn_env ? DYN_ATTACK_TAU : DYN_RELEASE_TAU;
    float k = 1.0f - expf(-dt / tau);
    A.dyn_env += (target - A.dyn_env) * k;
    A.dyn_warmup += dt;
    A.dyn_clock += dt;
    if (A.dyn_warmup <= DYN_WARMUP) {
        for (int i = 0; i < DYN_FRAMES; i++) A.dyn_ring[i] = A.dyn_env;
        A.dyn_ring_count = DYN_FRAMES;
        A.dyn_ring_pos = 0;
    } else if (A.dyn_clock >= 1.0f / DYN_RATE) {
        A.dyn_clock -= 1.0f / DYN_RATE;
        if (A.dyn_clock > 1.0f / DYN_RATE) A.dyn_clock = 0.0f;
        A.dyn_ring[A.dyn_ring_pos] = A.dyn_env;
        A.dyn_ring_pos = (A.dyn_ring_pos + 1) % DYN_FRAMES;
        if (A.dyn_ring_count < DYN_FRAMES) A.dyn_ring_count++;
    }
    float lo = A.dyn_env, hi = A.dyn_env;
    for (int i = 0; i < A.dyn_ring_count; i++) {
        float v = A.dyn_ring[i];
        if (v < lo) lo = v;
        if (v > hi) hi = v;
    }
    float span = hi - lo;
    float denom = span > DYN_MIN_SPAN ? span : DYN_MIN_SPAN;
    float raw = clamp01(0.5f + (A.dyn_env - 0.5f * (lo + hi)) / denom);
    float ko = 1.0f - expf(-dt / DYN_OUT_TAU);
    A.dynamics += (raw - A.dynamics) * ko;
    A.dynamics = clamp01(A.dynamics);
}

static void update_scalars(float dt) {
    float level = 0, bass = 0, mid = 0, treble = 0;
    for (int i = 0; i < AUDIO_BANDS; i++) {
        float v = A.bands[i];
        if (v > level) level = v;
        float fc = A.band_center_f[i];
        if (fc <= 250.0f) { if (v > bass) bass = v; }
        else if (fc <= 2000.0f) { if (v > mid) mid = v; }
        else { if (v > treble) treble = v; }
    }
    A.level = clamp01(level);
    A.bass = clamp01(bass);
    A.mid = clamp01(mid);
    A.treble = clamp01(treble);

    // Audio presence envelope P (0..1): one coherent activity
    // signal used by the visualizer for palette weight, dynamic brightness
    // and history gating, so the whole grade fades in/out together.
    //   target T = smoothstep(1e-4, 0.25, level): 0 at the existing silence
    //     floor (level <= 1e-4) and 1 by band level 0.25 (~-48 dBFS), so
    //     normal program material sits at full presence and only very quiet
    //     material is scaled down;
    //   attack: exponential toward T, tau 0.050 s (63% in 50 ms, 90% in
    //     115 ms) for a responsive but pop-free onset;
    //   release: finite-time quadratic decay dP/dt = -sqrt(P) / 0.46 s, i.e.
    //     P(t) = max(0, sqrt(P0) - t / 0.46)^2: full scale 1 -> exact 0 in
    //     0.46 s (95% in 0.36 s), with zero slope at the end (no tail);
    //   snapped to exact 0 below the existing band floor 1e-4 so silence is
    //     exact pass-through; when P reaches 0 the history ring is cleared
    //     so hist_active ends with the release instead of seconds later.
    {
        float lv = clamp01(A.level);
        float ptgt = 0.0f;
        if (lv > 1e-4f) {
            float x = lv / PRES_FULL_LEVEL;
            if (x > 1.0f) x = 1.0f;
            ptgt = x * x * (3.0f - 2.0f * x);
        }
        if (dt > 0.0f) {
            if (ptgt >= A.presence) {
                A.presence += (ptgt - A.presence) * (1.0f - expf(-dt / PRES_ATTACK_TAU));
            } else {
                float sq = sqrtf(A.presence) - dt / PRES_RELEASE_TIME;
                A.presence = sq > 0.0f ? sq * sq : 0.0f;
            }
            if (A.presence < PRES_FLOOR) A.presence = 0.0f;
            A.presence = clamp01(A.presence);
            if (A.presence <= 0.0f && A.hist_active) clear_history();
        }
    }

    // Continuous palette / depth scalars derived deterministically from the
    // 64 smoothed log bands b[0..63] (30 Hz..16 kHz, bass->treble):
    //   w_i = b_i^2; E = sum w_i; p_i = w_i / E.
    //   centroid_target = (sum i*w_i / E) / 63            (0 bass .. 1 treble)
    //   entropy H = -sum p_i*ln(p_i) / ln(64)             (0 one band .. 1 flat)
    //   treble_T = sum_{i>=32} w_i / E                    (upper half energy)
    //   spread_target = 0.50*H + 0.35*treble_T + 0.15*(1-bass)
    //   occ = count(b_i > 0.05) / 64; fullness_target = 0.60*occ + 0.40*level
    // centroid/spread targets are multiplied by a near-silence gate
    // clamp(level/0.02, 0, 1) so they decay smoothly to 0 with the sound.
    // Each target is then attack/release smoothed with the same ATTACK_TAU
    // (1.7 ms) / RELEASE_TAU (66.8 ms) as the existing envelope scalars and
    // snaps to exact 0 below 1e-4, so all three are exactly 0 in silence.
    float energy = 0.0f, weighted = 0.0f, treble_w = 0.0f;
    int occ_count = 0;
    for (int i = 0; i < AUDIO_BANDS; i++) {
        float b = clamp01(A.bands[i]);
        float w = b * b;
        energy += w;
        weighted += (float)i * w;
        if (i >= AUDIO_BANDS / 2) treble_w += w;
        if (b > 0.05f) occ_count++;
    }
    // Spectral palette targets from the same 64 smoothed bands:
    // region energy shares (w=b^2, bands 0..21 bass, 22..42 mid, 43..63
    // treble) normalized by total energy (volume cancels), and a
    // volume-independent occupancy: soft count of bands within ~21 dB of the
    // strongest band (dB-mapped band values are additive, so comparing them
    // relative to the max band cancels input volume; an absolute 0.02 floor
    // keeps silent bands out).
    float max_b = 0.0f, bass_e = 0.0f, mid_e = 0.0f, treb_e = 0.0f;
    for (int i = 0; i < AUDIO_BANDS; i++) {
        float b = clamp01(A.bands[i]);
        float w = b * b;
        if (b > max_b) max_b = b;
        if (i <= 21) bass_e += w;
        else if (i <= 42) mid_e += w;
        else treb_e += w;
    }
    float occ_win = 0.0f;
    float thr = max_b - 0.35f;
    if (thr < 0.02f) thr = 0.02f;
    if (max_b > 0.02f) {
        float soft = 0.0f;
        for (int i = 0; i < AUDIO_BANDS; i++) {
            float x = clamp01((clamp01(A.bands[i]) - thr) / 0.15f);
            soft += x * x * (3.0f - 2.0f * x);
        }
        occ_win = soft / (float)AUDIO_BANDS;
    }
    float sum_e = bass_e + mid_e + treb_e;
    float bass_s = 0.0f, mid_s = 0.0f, treb_s = 0.0f;
    if (sum_e > 1e-12f) {
        float inv = 1.0f / sum_e;
        bass_s = bass_e * inv; mid_s = mid_e * inv; treb_s = treb_e * inv;
    }
    float centroid_t = 0.0f, spread_t = 0.0f, fullness_t = 0.0f;
    if (energy > 1e-12f) {
        float invE = 1.0f / energy;
        centroid_t = clamp01((weighted * invE) / 63.0f);
        float H = 0.0f;
        for (int i = 0; i < AUDIO_BANDS; i++) {
            float b = clamp01(A.bands[i]);
            float p = (b * b) * invE;
            if (p > 1e-9f) H -= p * logf(p);
        }
        H = clamp01(H / logf((float)AUDIO_BANDS));
        float treble_t = clamp01(treble_w * invE);
        spread_t = clamp01(0.50f * H + 0.35f * treble_t + 0.15f * (1.0f - A.bass));
    }
    // Near-silence gate: when the level is below ~2%, fade centroid/spread
    // targets to 0 so residual band shapes do not hold stale values after the
    // sound stops (steady tones/noise are unaffected; level >= 0.02 -> gate 1).
    float level_gate = clamp01(A.level / 0.02f);
    centroid_t *= level_gate;
    spread_t *= level_gate;
    occ_win *= level_gate;
    bass_s *= level_gate;
    mid_s *= level_gate;
    treb_s *= level_gate;
    float occ = (float)occ_count / (float)AUDIO_BANDS;
    fullness_t = clamp01(0.60f * occ + 0.40f * A.level);
    if (dt > 0) {
        float atk6 = 1.0f - expf(-dt / ATTACK_TAU);
        float rel6 = expf(-dt / RELEASE_TAU);
        #define V6_FOLLOW(cur, tgt) do { \
            float _c = (cur), _t = (tgt); \
            if (_t > _c) _c += (_t - _c) * atk6; \
            else _c = _t + (_c - _t) * rel6; \
            if (_c < 1e-4f) _c = 0.0f; \
            (cur) = clamp01(_c); \
        } while (0)
        V6_FOLLOW(A.centroid, centroid_t);
        V6_FOLLOW(A.spread, spread_t);
        V6_FOLLOW(A.fullness, fullness_t);
        V6_FOLLOW(A.occupancy, occ_win);
        V6_FOLLOW(A.bass_share, bass_s);
        V6_FOLLOW(A.mid_share, mid_s);
        V6_FOLLOW(A.treble_share, treb_s);
        #undef V6_FOLLOW
    }
    update_dynamics(dt);
    if (dt > 0) {
        // Fast attack kept; slow-release copies for the visualizer trail.
        float satk = 1.0f - expf(-dt / ATTACK_TAU);
        float srel = expf(-dt / SLOW_RELEASE_TAU);
        for (int i = 0; i < AUDIO_BANDS; i++)
            A.bands_slow[i] = slow_follow(A.bands_slow[i], A.bands[i], satk, srel);
        A.level_slow = slow_follow(A.level_slow, A.level, satk, srel);
        A.bass_slow = slow_follow(A.bass_slow, A.bass, satk, srel);
        A.mid_slow = slow_follow(A.mid_slow, A.mid, satk, srel);
        A.treble_slow = slow_follow(A.treble_slow, A.treble, satk, srel);
    }
}

static void smooth_step(float dt) {
    if (dt <= 0) return;
    if (dt > 0.25f) dt = 0.25f;
    float atk = 1.0f - expf(-dt / ATTACK_TAU);
    float rel = expf(-dt / RELEASE_TAU);
    for (int i = 0; i < AUDIO_BANDS; i++) {
        float cur = A.bands[i], tgt = A.target[i];
        if (tgt > cur) cur += (tgt - cur) * atk;
        else cur = tgt + (cur - tgt) * rel;
        if (cur < BAND_FLOOR) cur = 0.0f;
        A.bands[i] = clamp01(cur);
    }
    update_scalars(dt);
    A.hist_accum += dt;
    int guard = 0;
    while (A.hist_accum >= HISTORY_PERIOD && guard++ < 64) {
        push_history();
        A.hist_accum -= HISTORY_PERIOD;
    }
}

static void process_hop(void) {
    const int N = AUDIO_FFT_SIZE;
    for (int i = 0; i < N; i++) {
        float s = A.ring[(A.ring_pos + i) & (N - 1)];
        A.re[i] = s * A.hann[i];
        A.im[i] = 0.0f;
    }
    fft1024();
    for (int k = 0; k <= N / 2; k++) {
        A.mag[k] = sqrtf(A.re[k] * A.re[k] + A.im[k] * A.im[k]);
    }
    const float full_scale = (float)N * 0.25f; // Hann coherent gain N/2, half spectrum
    for (int i = 0; i < AUDIO_BANDS; i++) {
        float m = 0.0f;
        if (A.band_has_bins[i]) {
            for (int k = A.band_lo[i]; k < A.band_hi[i]; k++)
                if (A.mag[k] > m) m = A.mag[k];
        } else {
            float pos = A.band_center_bin[i];
            int k0 = (int)floorf(pos);
            if (k0 < 0) k0 = 0;
            if (k0 > N / 2) k0 = N / 2;
            int k1 = k0 + 1;
            if (k1 > N / 2) k1 = N / 2;
            float frac = pos - (float)k0;
            if (frac < 0) frac = 0;
            if (frac > 1) frac = 1;
            m = A.mag[k0] * (1.0f - frac) + A.mag[k1] * frac;
        }
        float amp = m / full_scale;
        float v = 0.0f;
        if (amp > 1e-4f) {
            float db = 20.0f * log10f(amp);
            v = clamp01((db + 60.0f) / 60.0f);
        }
        A.target[i] = v;
    }
    smooth_step((float)AUDIO_HOP_SIZE / (float)AUDIO_SAMPLE_RATE);
    A.has_hop = 1;
    if (A.analyzing) {
        int peak = 0;
        for (int i = 1; i < AUDIO_BANDS; i++) if (A.bands[i] > A.bands[peak]) peak = i;
        double t_ms = (double)A.samples_total / (double)AUDIO_SAMPLE_RATE * 1000.0;
        printf("%.2f,%.5f,%.5f,%.5f,%.5f,%d,%.5f,%.5f,%.5f,%.5f,%.5f,%.5f,%.6f\n",
               t_ms, A.level, A.bass, A.mid, A.treble, peak, A.bands[peak],
               A.level_slow, A.bass_slow, A.mid_slow, A.treble_slow, A.dynamics,
               A.presence);
    }
}

static void ingest_mono(float sample) {
    if (sample > 1.0f) sample = 1.0f;
    if (sample < -1.0f) sample = -1.0f;
    A.ring[A.ring_pos] = sample;
    A.ring_pos = (A.ring_pos + 1) & (AUDIO_FFT_SIZE - 1);
    A.hop_fill++;
    A.samples_total++;
    if (A.hop_fill >= AUDIO_HOP_SIZE) {
        A.hop_fill = 0;
        process_hop();
    }
}

static void ingest_frame(const unsigned char *p) {
    int16_t l = (int16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
    int16_t r = (int16_t)((uint16_t)p[2] | ((uint16_t)p[3] << 8));
    float mono = ((float)l + (float)r) / 65536.0f;
    ingest_mono(mono);
}

static void ingest_bytes(const unsigned char *data, size_t len) {
    size_t i = 0;
    if (A.acc_len > 0) {
        while (i < len && A.acc_len < 4) A.acc[A.acc_len++] = data[i++];
        if (A.acc_len == 4) { ingest_frame(A.acc); A.acc_len = 0; }
    }
    while (i + 4 <= len) {
        ingest_frame(data + i);
        i += 4;
    }
    while (i < len && A.acc_len < 4) A.acc[A.acc_len++] = data[i++];
}

static void reset_dsp(void) {
    memset(A.ring, 0, sizeof A.ring);
    memset(A.target, 0, sizeof A.target);
    memset(A.bands, 0, sizeof A.bands);
    memset(A.bands_slow, 0, sizeof A.bands_slow);
    memset(A.re, 0, sizeof A.re);
    memset(A.im, 0, sizeof A.im);
    memset(A.mag, 0, sizeof A.mag);
    A.ring_pos = 0;
    A.hop_fill = 0;
    A.has_hop = 0;
    A.acc_len = 0;
    A.samples_total = 0;
    A.level = A.bass = A.mid = A.treble = 0;
    A.level_slow = A.bass_slow = A.mid_slow = A.treble_slow = 0;
    A.centroid = A.spread = A.fullness = 0;
    A.occupancy = A.bass_share = A.mid_share = A.treble_share = 0;
    A.presence = 0.0f;
    reset_dynamics();
    clear_history();
}

static unsigned char *read_whole_file(const char *path, size_t *len_out) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long n = ftell(f);
    if (n < 0) { fclose(f); return NULL; }
    fseek(f, 0, SEEK_SET);
    unsigned char *buf = malloc((size_t)n + 4);
    if (!buf) { fclose(f); return NULL; }
    size_t got = fread(buf, 1, (size_t)n, f);
    fclose(f);
    *len_out = got;
    return buf;
}

int audio_preload_file(const char *path) {
    audio_init();
    size_t len = 0;
    unsigned char *buf = read_whole_file(path, &len);
    if (!buf) return 0;
    reset_dsp();
    ingest_bytes(buf, len);
    free(buf);
    return 1;
}

int audio_analyze_file(const char *path) {
    audio_init();
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "asciiscape-engine: audio: cannot open %s\n", path);
        return 1;
    }
    reset_dsp();
    A.analyzing = 1;
    printf("time_ms,level,bass,mid,treble,peak_band,peak_value,level_slow,bass_slow,mid_slow,treble_slow,dyn,presence\n");
    unsigned char buf[16384];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) ingest_bytes(buf, n);
    fclose(f);
    fflush(stdout);
    A.analyzing = 0;
    return 0;
}

static void audio_fail_log(const char *fmt, ...) {
    if (A.failure_logged) return;
    char msg[768];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    fprintf(stderr, "asciiscape-engine: audio: %s; retrying in 2s\n", msg);
    A.failure_logged = 1;
    A.ever_failed = 1;
}

static void parec_drain_err(void) {
    if (A.err_fd < 0) return;
    char tmp[256];
    for (;;) {
        ssize_t n = read(A.err_fd, tmp, sizeof tmp);
        if (n > 0) {
            if (A.err_len + (int)n > (int)sizeof A.err_buf - 1) {
                int keep = (int)sizeof A.err_buf - 1 - (int)n;
                if (keep < 0) keep = 0;
                int drop = A.err_len - keep;
                if (drop > 0) {
                    memmove(A.err_buf, A.err_buf + drop, (size_t)keep);
                    A.err_len = keep;
                }
            }
            memcpy(A.err_buf + A.err_len, tmp, (size_t)n);
            A.err_len += (int)n;
            if (A.err_len > (int)sizeof A.err_buf - 1) A.err_len = (int)sizeof A.err_buf - 1;
            A.err_buf[A.err_len] = 0;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        break;
    }
}

static void parec_err_last_line(char *out, size_t outsz) {
    if (outsz == 0) return;
    out[0] = 0;
    if (A.err_len <= 0) return;
    const char *s = A.err_buf;
    const char *last_s = NULL, *last_e = NULL;
    for (const char *p = A.err_buf; ; p++) {
        if (*p == '\n' || *p == '\r' || *p == 0) {
            if (p > s) { last_s = s; last_e = p; }
            if (*p == 0) break;
            s = p + 1;
        }
    }
    if (last_s) {
        size_t n = (size_t)(last_e - last_s);
        if (n >= outsz) n = outsz - 1;
        memcpy(out, last_s, n);
        out[n] = 0;
    }
}

static void capture_mark_working(void) {
    if (!A.source_active || A.test_active || A.audio_working) return;
    if (A.sink_switch_pending) {
        fprintf(stderr, "asciiscape-engine: audio: capture switched to new default sink\n");
        A.sink_switch_pending = 0;
    } else if (A.ever_failed) {
        fprintf(stderr, "asciiscape-engine: audio: capture recovered\n");
    } else {
        fprintf(stderr, "asciiscape-engine: audio: capture started\n");
    }
    A.audio_working = 1;
    A.failure_logged = 0;
}

static int spawn_parec(double now) {
    char devarg[320];
    snprintf(devarg, sizeof devarg, "--device=%s", A.device[0] ? A.device : "@DEFAULT_MONITOR@");
    int p[2], ep[2], er[2];
    if (pipe2(p, O_CLOEXEC) != 0) {
        audio_fail_log("cannot create capture pipe: %s", strerror(errno));
        A.next_respawn = now + RESPAWN_SECONDS;
        return 0;
    }
    if (pipe2(ep, O_CLOEXEC) != 0) {
        close(p[0]); close(p[1]);
        audio_fail_log("cannot create capture pipe: %s", strerror(errno));
        A.next_respawn = now + RESPAWN_SECONDS;
        return 0;
    }
    if (pipe2(er, O_CLOEXEC) != 0) {
        close(p[0]); close(p[1]); close(ep[0]); close(ep[1]);
        audio_fail_log("cannot create capture stderr pipe: %s", strerror(errno));
        A.next_respawn = now + RESPAWN_SECONDS;
        return 0;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(p[0]); close(p[1]); close(ep[0]); close(ep[1]); close(er[0]); close(er[1]);
        audio_fail_log("cannot spawn parec: %s", strerror(errno));
        A.next_respawn = now + RESPAWN_SECONDS;
        return 0;
    }
    if (pid == 0) {
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) {
            dup2(dn, STDIN_FILENO);
            if (dn > 2) close(dn);
        }
        dup2(p[1], STDOUT_FILENO);
        dup2(er[1], STDERR_FILENO);
        if (p[1] > 2) close(p[1]);
        if (p[0] > 2) close(p[0]);
        if (er[1] > 2) close(er[1]);
        close(er[0]);
        close(ep[0]);
        long maxfd = sysconf(_SC_OPEN_MAX);
        if (maxfd < 0 || maxfd > 1024) maxfd = 1024;
        for (int fd = 3; fd < maxfd; fd++) if (fd != ep[1]) close(fd);
        char *const argv[] = {
            (char *)"parec", (char *)"--raw", (char *)"--format=s16le",
            (char *)"--rate=48000", (char *)"--channels=2", devarg,
            (char *)"--latency-msec=20", (char *)"--client-name=asciiscape", NULL
        };
        execvp("parec", argv);
        int e = errno;
        ssize_t wr = write(ep[1], &e, sizeof e);
        (void)wr;
        _exit(127);
    }
    close(p[1]);
    close(ep[1]);
    close(er[1]);
    int exec_err = 0;
    ssize_t ered = read(ep[0], &exec_err, sizeof exec_err);
    close(ep[0]);
    if (ered > 0) {
        // exec failed: reap the child now, drop the pipes, log once (state transition).
        close(p[0]);
        close(er[0]);
        int st = 0;
        waitpid(pid, &st, 0);
        if (exec_err == ENOENT)
            audio_fail_log("parec not found (install pipewire-pulse for audio reactivity)");
        else
            audio_fail_log("cannot spawn parec: %s", strerror(exec_err));
        A.next_respawn = now + RESPAWN_SECONDS;
        return 0;
    }
    int fl = fcntl(p[0], F_GETFL, 0);
    if (fl >= 0) fcntl(p[0], F_SETFL, fl | O_NONBLOCK);
    int fe = fcntl(er[0], F_GETFL, 0);
    if (fe >= 0) fcntl(er[0], F_SETFL, fe | O_NONBLOCK);
    A.fd = p[0];
    A.err_fd = er[0];
    A.err_len = 0;
    A.err_buf[0] = 0;
    A.pid = pid;
    A.source_active = 1;
    A.decay_active = 0;
    A.acc_len = 0;
    A.last_sample_time = now;
    A.audio_working = 0;
    A.test_active = 0;
    reset_dsp();
    return 1;
}

static void capture_end_ex(double now, const char *reason, int have_status, int status) {
    int exited = have_status;
    if (!have_status && A.pid > 0) {
        pid_t r = waitpid(A.pid, &status, WNOHANG);
        if (r == A.pid) exited = 1;
    }
    if (A.fd >= 0) { close(A.fd); A.fd = -1; }
    if (A.pid > 0) {
        if (!exited) {
            kill(A.pid, SIGTERM);
            int reaped = 0;
            for (int i = 0; i < 20; i++) {
                pid_t r = waitpid(A.pid, &status, WNOHANG);
                if (r == A.pid) { reaped = 1; exited = 1; break; }
                usleep(10000);
            }
            if (!reaped) {
                kill(A.pid, SIGKILL);
                waitpid(A.pid, &status, 0);
                exited = 1;
            }
        }
        A.pid = 0;
    }
    if (A.err_fd >= 0) {
        parec_drain_err();
        close(A.err_fd);
        A.err_fd = -1;
    }
    A.source_active = 0;
    A.test_active = 0;
    A.acc_len = 0;
    A.audio_working = 0;
    memset(A.target, 0, sizeof A.target);
    A.decay_active = 1;
    A.last_decay = now;
    A.next_respawn = now + RESPAWN_SECONDS;
    stop_sink_child();
    A.next_sink_check = now + 2.0;
    char eline[256];
    parec_err_last_line(eline, sizeof eline);
    if (exited && WIFEXITED(status) && WEXITSTATUS(status) == 127) {
        audio_fail_log("parec not found (install pipewire-pulse for audio reactivity)");
    } else if (exited && WIFEXITED(status)) {
        int code = WEXITSTATUS(status);
        if (eline[0]) audio_fail_log("parec exited status %d: %s", code, eline);
        else audio_fail_log("parec exited status %d", code);
    } else if (exited && WIFSIGNALED(status)) {
        if (eline[0]) audio_fail_log("parec killed by signal %d: %s", WTERMSIG(status), eline);
        else audio_fail_log("parec killed by signal %d", WTERMSIG(status));
    } else if (reason && eline[0]) {
        audio_fail_log("capture %s: %s", reason, eline);
    } else {
        audio_fail_log("capture %s", reason ? reason : "ended");
    }
    A.err_len = 0;
    A.err_buf[0] = 0;
}

static void capture_end(double now, const char *reason) {
    capture_end_ex(now, reason, 0, 0);
}

// Restart parec for a new default sink without logging a failure transition.
static void capture_restart_for_sink(double now) {
    if (A.fd >= 0) { close(A.fd); A.fd = -1; }
    if (A.pid > 0) {
        int st = 0, reaped = 0;
        kill(A.pid, SIGTERM);
        for (int i = 0; i < 20; i++) {
            if (waitpid(A.pid, &st, WNOHANG) == A.pid) { reaped = 1; break; }
            struct timespec ts = {0, 5 * 1000 * 1000};
            nanosleep(&ts, NULL);
        }
        if (!reaped) { kill(A.pid, SIGKILL); waitpid(A.pid, &st, 0); }
        A.pid = 0;
    }
    if (A.err_fd >= 0) { close(A.err_fd); A.err_fd = -1; }
    A.source_active = 0;
    A.test_active = 0;
    A.acc_len = 0;
    A.audio_working = 0;
    A.err_len = 0;
    A.err_buf[0] = 0;
    memset(A.target, 0, sizeof A.target);
    A.decay_active = 1;
    A.last_decay = now;
    A.next_respawn = now;
    A.sink_switch_pending = 1;
    A.failure_logged = 0;
}

static void spawn_sink_query(double now) {
    if (A.sink_pid > 0 || A.sink_broken || A.test_file[0]) return;
    if (strcmp(A.device, "@DEFAULT_MONITOR@") != 0) return;
    int p[2];
    if (pipe2(p, O_CLOEXEC) != 0) { A.sink_broken = 1; return; }
    pid_t pid = fork();
    if (pid < 0) { close(p[0]); close(p[1]); A.sink_broken = 1; return; }
    if (pid == 0) {
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        int dn = open("/dev/null", O_RDONLY);
        if (dn >= 0) { dup2(dn, STDIN_FILENO); if (dn > 2) close(dn); }
        int de = open("/dev/null", O_WRONLY);
        if (de >= 0) { dup2(de, STDERR_FILENO); if (de > 2) close(de); }
        dup2(p[1], STDOUT_FILENO);
        if (p[1] > 2) close(p[1]);
        close(p[0]);
        char *const argv[] = {(char *)"pactl", (char *)"get-default-sink", NULL};
        execvp("pactl", argv);
        _exit(127);
    }
    close(p[1]);
    int fl = fcntl(p[0], F_GETFL, 0);
    if (fl >= 0) fcntl(p[0], F_SETFL, fl | O_NONBLOCK);
    A.sink_pid = pid;
    A.sink_fd = p[0];
    A.sink_out_len = 0;
    A.sink_out[0] = 0;
    A.sink_started = now;
    A.next_sink_check = now + 2.0;
}

static void poll_sink_query(double now) {
    if (A.sink_pid <= 0) return;
    if (A.sink_fd >= 0) {
        for (;;) {
            char buf[64];
            ssize_t n = read(A.sink_fd, buf, sizeof buf);
            if (n > 0) {
                int room = (int)sizeof A.sink_out - 1 - A.sink_out_len;
                if (room > 0) {
                    if (n > room) n = room;
                    memcpy(A.sink_out + A.sink_out_len, buf, (size_t)n);
                    A.sink_out_len += (int)n;
                    A.sink_out[A.sink_out_len] = 0;
                }
                continue;
            }
            if (n == 0) { close(A.sink_fd); A.sink_fd = -1; break; }
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            close(A.sink_fd); A.sink_fd = -1; break;
        }
    }
    int status = 0, done = 0;
    pid_t r = waitpid(A.sink_pid, &status, WNOHANG);
    if (r == A.sink_pid) done = 1;
    else if (now - A.sink_started > 1.5) {
        kill(A.sink_pid, SIGKILL);
        waitpid(A.sink_pid, &status, 0);
        done = 1;
    }
    if (!done) return;
    if (A.sink_fd >= 0) { close(A.sink_fd); A.sink_fd = -1; }
    A.sink_pid = 0;
    A.next_sink_check = now + 2.0;
    if (!(WIFEXITED(status) && WEXITSTATUS(status) == 0)) {
        if (WIFEXITED(status) && WEXITSTATUS(status) == 127) A.sink_broken = 1;
        return;
    }
    char name[128];
    int n = 0;
    while (n < A.sink_out_len && n < (int)sizeof name - 1 && A.sink_out[n] &&
           A.sink_out[n] != '\n' && A.sink_out[n] != '\r' && A.sink_out[n] != ' ')
        name[n] = A.sink_out[n], n++;
    name[n] = 0;
    if (!name[0]) return;
    if (!A.last_sink[0]) {
        snprintf(A.last_sink, sizeof A.last_sink, "%s", name);
        return;
    }
    if (strcmp(A.last_sink, name) != 0) {
        fprintf(stderr, "asciiscape-engine: audio: default sink changed to %s; restarting capture\n", name);
        snprintf(A.last_sink, sizeof A.last_sink, "%s", name);
        if (A.source_active && A.pid > 0) {
            capture_restart_for_sink(now);
        }
    }
}

void audio_set_required(int required, const char *device) {
    audio_init();
    required = required ? 1 : 0;
    const char *dev = (device && *device) ? device : "@DEFAULT_MONITOR@";
    int dev_changed = strcmp(A.device, dev) != 0;
    double now = audio_now();
    if (!required) {
        if (A.required || A.source_active || A.pid > 0) stop_child_now();
        A.required = 0;
        memset(A.target, 0, sizeof A.target);
        memset(A.bands, 0, sizeof A.bands);
        memset(A.bands_slow, 0, sizeof A.bands_slow);
        A.level = A.bass = A.mid = A.treble = 0;
        A.level_slow = A.bass_slow = A.mid_slow = A.treble_slow = 0;
        A.centroid = A.spread = A.fullness = 0;
        A.occupancy = A.bass_share = A.mid_share = A.treble_share = 0;
        A.presence = 0.0f;
        reset_dynamics();
        clear_history();
        A.decay_active = 0;
        A.failure_logged = 0;
        A.ever_failed = 0;
        A.audio_working = 0;
        A.err_len = 0;
        A.err_buf[0] = 0;
        return;
    }
    if (!A.required) {
        A.required = 1;
        snprintf(A.device, sizeof A.device, "%s", dev);
        A.failure_logged = 0;
        A.ever_failed = 0;
        A.audio_working = 0;
        A.next_respawn = now;
        A.decay_active = 0;
        A.last_sink[0] = 0;
        A.next_sink_check = now;
        A.sink_broken = 0;
        return;
    }
    if (dev_changed) {
        snprintf(A.device, sizeof A.device, "%s", dev);
        if (A.source_active || A.pid > 0) capture_end(now, "device changed");
        A.next_respawn = now;
    }
}

static void start_test_source(double now) {
    if (!A.test_data) {
        size_t len = 0;
        A.test_data = read_whole_file(A.test_file, &len);
        A.test_len = len;
        A.test_pos = 0;
    }
    A.test_active = 1;
    A.source_active = 1;
    A.test_t0 = now;
    A.test_fed_frames = 0.0;
    A.decay_active = 0;
    A.failure_logged = 0;
    reset_dsp();
}

static void feed_test_source(double now) {
    if (!A.test_active) return;
    double elapsed = now - A.test_t0;
    double due_d = elapsed * (double)AUDIO_SAMPLE_RATE - A.test_fed_frames;
    if (due_d < 1.0) return;
    long due = (long)due_d;
    if (due > 4800) { // cap ~100 ms bursts after a stall
        due = 4800;
        A.test_t0 = now - (A.test_fed_frames + (double)due) / (double)AUDIO_SAMPLE_RATE;
    }
    if (!A.test_data || A.test_len < 4) {
        for (long i = 0; i < due; i++) ingest_mono(0.0f);
    } else {
        size_t frames = A.test_len / 4;
        for (long i = 0; i < due; i++) {
            if (A.test_pos + 4 > A.test_len) A.test_pos = 0;
            ingest_frame(A.test_data + A.test_pos);
            A.test_pos += 4;
            if (A.test_pos >= frames * 4) A.test_pos = 0;
        }
    }
    A.test_fed_frames += (double)due;
}

void audio_tick(double now) {
    if (!A.init || !A.required) return;
    A.last_tick = now;
    if (A.err_fd >= 0) parec_drain_err();
    if (A.test_file[0]) {
        if (!A.test_active && !A.source_active && now >= A.next_respawn) start_test_source(now);
        if (A.test_active) { feed_test_source(now); return; }
    }
    poll_sink_query(now);
    if (A.pid > 0) {
        int st = 0;
        pid_t r = waitpid(A.pid, &st, WNOHANG);
        if (r == A.pid) {
            // Child exited and is already reaped here; finish cleanup and log
            // the cause with its exit status + last stderr line (once).
            capture_end_ex(now, "exited", 1, st);
        } else if (A.source_active && now - A.last_sample_time > SAMPLE_TIMEOUT_SECONDS) {
            capture_end(now, "stalled");
        }
    }
    if (!A.source_active && A.pid <= 0 && now >= A.next_respawn) {
        spawn_parec(now);
    }
    if (A.source_active && A.pid > 0 && !A.test_file[0] && !A.sink_broken &&
        A.sink_pid == 0 && now >= A.next_sink_check && strcmp(A.device, "@DEFAULT_MONITOR@") == 0) {
        spawn_sink_query(now);
    }
    if (A.decay_active && !A.source_active) {
        double dt = now - A.last_decay;
        if (dt < 0.001) dt = 0.001;
        smooth_step((float)dt);
        A.last_decay = now;
        int any = 0;
        for (int i = 0; i < AUDIO_BANDS; i++) if (A.bands[i] > 0 || A.bands_slow[i] > 0) { any = 1; break; }
        if (A.level_slow > 0 || A.bass_slow > 0 || A.mid_slow > 0 || A.treble_slow > 0) any = 1;
        if (!any) A.decay_active = 0;
    }
}

void audio_handle_io(void) {
    if (!A.init || A.fd < 0) return;
    parec_drain_err();
    unsigned char buf[16384];
    for (int iter = 0; iter < 8; iter++) {
        ssize_t n = read(A.fd, buf, sizeof buf);
        if (n > 0) {
            A.last_sample_time = audio_now();
            capture_mark_working();
            ingest_bytes(buf, (size_t)n);
            continue;
        }
        if (n == 0) {
            capture_end(audio_now(), "EOF");
            return;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        capture_end(audio_now(), strerror(errno));
        return;
    }
}

int audio_fd(void) {
    if (!A.init || !A.required) return -1;
    if (A.test_active || A.test_file[0]) return -1;
    return A.fd;
}

int audio_capture_active(void) {
    return A.init && A.source_active ? 1 : 0;
}

int audio_poll_timeout(double now) {
    if (!A.init || !A.required) return -1;
    double next = -1;
    if (A.test_file[0] && A.test_active) next = 0.010;
    else if (A.test_file[0] && !A.source_active) next = fmax(0.0, A.next_respawn - now) + 0.001;
    else if (A.pid > 0 && A.source_active) {
        double stale = A.last_sample_time + SAMPLE_TIMEOUT_SECONDS - now;
        if (stale < 0.001) stale = 0.001;
        next = stale;
    } else if (!A.source_active) next = fmax(0.0, A.next_respawn - now) + 0.001;
    if (A.source_active && A.pid > 0 && !A.test_file[0] && !A.sink_broken) {
        double due = A.sink_pid > 0 ? 0.05 : fmax(0.0, A.next_sink_check - now) + 0.001;
        if (next < 0 || due < next) next = due;
    }
    if (A.decay_active) {
        if (next < 0 || next > 0.020) next = 0.020;
    }
    if (next < 0) return -1;
    int ms = (int)ceil(next * 1000.0);
    return ms < 1 ? 1 : ms;
}

void audio_get_state(struct audio_state *out) {
    if (!out) return;
    memset(out, 0, sizeof *out);
    if (!A.init) return;
    out->level = A.level;
    out->bass = A.bass;
    out->mid = A.mid;
    out->treble = A.treble;
    out->level_slow = A.level_slow;
    out->bass_slow = A.bass_slow;
    out->mid_slow = A.mid_slow;
    out->treble_slow = A.treble_slow;
    out->centroid = A.centroid;
    out->spread = A.spread;
    out->fullness = A.fullness;
    out->occupancy = A.occupancy;
    out->bass_share = A.bass_share;
    out->mid_share = A.mid_share;
    out->treble_share = A.treble_share;
    out->dynamics = A.dynamics;
    out->presence = A.presence;
    out->dyn_env = A.dyn_env;
    out->history_pos = A.hist_pos;
    out->history_count = A.hist_count;
    out->history_active = A.hist_active;
    for (int i = 0; i < AUDIO_BANDS; i++) out->bands[i] = A.bands[i];
}

const unsigned char *audio_history_pixels(int *version) {
    audio_init();
    if (version) *version = A.hist_version;
    return A.hist_px;
}
