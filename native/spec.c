// Wallpaper specs: a JSON file that describes a wallpaper instead of code. asciiscape writes one
// when it ports a picture, GIF or video, and people write them by hand for shader  art:
//
//   {"shader": "media" | "art.glsl" | "vec4 cell(vec2 uv){...}",
//    "media": "the-chosen.mp4",          // played from "the-chosen.mp4.frames", made by asciiscape
//    "charset": " .:-=+*#%@", "cell": 8, "aspect": 0.55, "maxCells": 40000,
//    "background": "#000000", "font": "JetBrains Mono, monospace", "fill": 0.15, "weight": 700,
//    "uniforms": {"contrast": 1.3, "tint": "#ff3355", "offset": [0, 0.1]}}
//
// A shader's first line may hold its defaults: // defaults: {"contrast": 1, ...}
#define _GNU_SOURCE
#include <fcntl.h>
#include <libgen.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include "engine.h"
#include "json.h"
#include "spec.h"
#include "stack.h"

#define MAX_UNIFORMS 64
#define MAX_TEXT_FILE (8u * 1024u * 1024u)

struct spec {
    struct preset preset;
    struct { char name[64]; int n; float v[4]; } uniforms[MAX_UNIFORMS];
    int nuniforms;
    const uint8_t *frames;   // after the 20-byte header
    size_t mapped;
    int fw, fh, fcount;
    float fps;
    time_t frames_mtime;
    off_t frames_size;
    time_t depth_mtime;
    const struct preset *legacy;
};
static struct spec *current;

static char *read_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long n = ftell(f);
    if (n < 0 || (unsigned long)n > MAX_TEXT_FILE) {
        if (n > 0) fprintf(stderr, "asciiscape-engine: %s is too large\n", path);
        fclose(f);
        return NULL;
    }
    if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
    char *text = malloc((size_t)n + 1);
    if (!text) { fclose(f); return NULL; }
    size_t got = fread(text, 1, (size_t)n, f);
    text[got] = 0;
    fclose(f);
    return text;
}

static int hex_color(const char *s, float *rgb) {
    if (!s || s[0] != '#' || strlen(s) != 7 || strspn(s + 1, "0123456789abcdefABCDEF") != 6) return 0;
    for (int i = 0; i < 3; i++) { char b[3] = {s[1 + i * 2], s[2 + i * 2], 0}; rgb[i] = strtol(b, NULL, 16) / 255.f; }
    return 1;
}

// Add or replace uniform settings from a JSON object.
static void set_uniforms(struct spec *s, const struct json *object) {
    for (int i = 0; object && object->type == JSON_OBJECT && i < object->count; i++) {
        const struct json *v = object->items[i];
        float value[4] = {0};
        int n = 0;
        if (v->type == JSON_NUMBER || v->type == JSON_BOOL) value[n++] = v->number;
        else if (v->type == JSON_STRING && hex_color(v->string, value)) n = 3;
        else if (v->type == JSON_ARRAY)
            for (; n < v->count && n < 4; n++) value[n] = v->items[n]->type == JSON_NUMBER ? v->items[n]->number : 0;
        if (!n) { fprintf(stderr, "asciiscape-engine: ignoring uniform %s (use a number, [x, y], or \"#rrggbb\")\n", object->keys[i]); continue; }
        int k = 0;
        while (k < s->nuniforms && strcmp(s->uniforms[k].name, object->keys[i])) k++;
        if (k == MAX_UNIFORMS) break;
        if (k == s->nuniforms) { s->nuniforms++; snprintf(s->uniforms[k].name, sizeof s->uniforms[k].name, "%s", object->keys[i]); }
        s->uniforms[k].n = n;
        memcpy(s->uniforms[k].v, value, sizeof value);
    }
}

// Shared look indices, generated from looks.json.
#include "look_names.h"

static float named(const struct json *j, const char *key, const char *const *names) {
    const struct json *v = json_get(j, key);
    if (v && v->type == JSON_NUMBER) return v->number;
    for (int i = 0; v && v->type == JSON_STRING && names[i]; i++) if (!strcmp(names[i], v->string)) return i;
    return 0;
}

static float uniform(const struct spec *s, const char *name, float fallback) {
    for (int k = 0; k < s->nuniforms; k++) if (!strcmp(s->uniforms[k].name, name)) return s->uniforms[k].v[0];
    return fallback;
}

// frames file: "APF1", then little-endian u32 width, height, count, fps x 1000; then RGB frames.
static void map_frames(struct spec *s, const char *path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) < 0 || st.st_size < 20) {
        if (fd >= 0) close(fd);
        return;
    }
    const uint8_t *m = mmap(NULL, st.st_size, PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (m == MAP_FAILED) return;
    uint32_t h[4];
    memcpy(h, m + 4, sizeof h);
    size_t need_frames = 0;
    int frames_ok = h[0] > 0 && h[1] > 0 && h[2] > 0 && h[0] <= 16384 && h[1] <= 16384 && h[2] <= 1000000;
    if (frames_ok) {
        size_t per = (size_t)h[0] * (size_t)h[1] * 3u;
        if (per > (size_t)-1 / (size_t)h[2]) frames_ok = 0;
        else need_frames = per * (size_t)h[2];
        if (need_frames > (size_t)st.st_size || need_frames > (size_t)st.st_size - 20) frames_ok = 0;
    }
    if (memcmp(m, "APF1", 4) || !frames_ok || (size_t)st.st_size < 20 || 20 + need_frames > (size_t)st.st_size) {
        fprintf(stderr,  "asciiscape-engine: %s is not an asciiscape frames file\n ", path);
        munmap((void *)m, st.st_size);
        return;
    }
    s->frames = m + 20; s->mapped = st.st_size;
    s->fw = h[0]; s->fh = h[1]; s->fcount = h[2]; s->fps = h[3] / 1000.f;
    s->frames_mtime = st.st_mtime;
    s->frames_size = st.st_size;
}

static void spec_update(struct scene *scene, float dt) {
    struct spec *s = current;
    if (s->legacy) {
        if (s->legacy->update) s->legacy->update(scene, dt);
        for (int k = 0; k < s->nuniforms; k++) scene_uniform(scene, s->uniforms[k].name, s->uniforms[k].n, s->uniforms[k].v);
        return;
    }
    for (int k = 0; k < s->nuniforms; k++) scene_uniform(scene, s->uniforms[k].name, s->uniforms[k].n, s->uniforms[k].v);
    
    // Prevent dummy texture from clobbering layer textures on unit 4
    if (s->preset.nlayers > 0) return;

    if (!s->frames) {   // bind something, or a `media` sampler would read the frame being drawn
        static const uint8_t black[3];
        if (!scene->state) { scene->state = calloc(1, sizeof(long)); scene_texture(scene, "media", 1, 1, 3, black); }
        return;
    }
    float size[2] = {s->fw, s->fh};
    scene_uniform(scene, "mediaSize", 2, size);
    long frame = s->fcount > 1 ? (long)floor(scene->time * s->fps * uniform(s, "speed", 1)) % s->fcount : 0;
    if (frame < 0) frame += s->fcount;
    long *shown = scene->state ? scene->state : (scene->state = calloc(1, sizeof(long)));
    if (*shown == frame + 1) return;   // this monitor already has it (0 = nothing yet)
    *shown = frame + 1;
    scene_texture(scene, "media", s->fw, s->fh, 3, s->frames + (size_t)frame * s->fw * s->fh * 3);
}

const struct preset *spec_load(const char *path, const char *lib, char *shader_file, size_t shader_file_size) {
    char *text = read_file(path);
    struct json *j = text ? json_parse(text) : NULL;
    free(text);
    if (!j || j->type != JSON_OBJECT) {
        fprintf(stderr, "asciiscape-engine: %s is not a JSON object\n ", path);
        json_free(j);
        return NULL;
    }
    char *copy = strdup(path), *dir = dirname(copy), file[4096];
    int is_stack = json_get(j, "stack") != NULL;
    char *glsl = NULL;
    const char *media = NULL;
    shader_file[0] = 0;
    if (!is_stack) {
        media = json_string(j, "media", NULL);
        const char *shader = json_string(j, "shader", media ? "media" : NULL);
        if (!shader) fprintf(stderr, "asciiscape-engine: %s needs a \"shader\" or \"media\"\n", path);
        else if (strchr(shader, '{')) glsl = strdup(shader);
        else {
            if (!strcmp(shader, "media")) snprintf(file, sizeof file, "%s/media.glsl", lib);
            else if (shader[0] == '/') snprintf(file, sizeof file, "%s", shader);
            else snprintf(file, sizeof file, "%s/%s", dir, shader);
            if (!(glsl = read_file(file)) && shader[0] != '/') {
                snprintf(file, sizeof file, "%s/%s", lib, shader);
                glsl = read_file(file);
            }
            if (!glsl) fprintf(stderr, "asciiscape-engine: can't read shader %s\n", file);
        }
        if (!glsl) { json_free(j); free(copy); return NULL; }
    }

    struct spec *s = calloc(1, sizeof *s);
    if (glsl) {
        const char *defaults = strstr(glsl, "// defaults:");
        if (defaults == glsl) {
            char *line = strndup(glsl + 12, strcspn(glsl + 12, "\n"));
            struct json *d = json_parse(line);
            set_uniforms(s, d);
            json_free(d); free(line);
        }
    }
    set_uniforms(s, json_get(j, "uniforms"));
    const char *background = json_string(j, "background", "#000000");
    const char *depth_path_json = json_string(j, "depth", NULL);
    if (depth_path_json) snprintf(s->preset.depth, sizeof(s->preset.depth), "%s", depth_path_json);
    float rgb[3];
    s->preset = (struct preset){
        .name = "spec", .glsl = glsl, .update = is_stack ? NULL : spec_update,
        .charset = strdup(json_string(j, "charset", " .:-=+*#%@")),
        .font = json_string(j, "font", NULL) ? strdup(json_string(j, "font", NULL)) : NULL,
        .background = strdup(hex_color(background, rgb) ? background : "#000000"),
        .cell = fmax(2, json_number(j, "cell", 8)), .aspect = fmax(.1, json_number(j, "aspect", .55)),
        .max_cells = fmax(100, json_number(j, "maxCells", 40000)),
        .time = json_number(j, "time", 0), .period = json_number(j, "period", 0),
        .fill = fmin(1, fmax(0, json_number(j, "fill", 0))),
        .weight = fmin(900, fmax(0, json_number(j, "weight", 0))),
    };
    s->preset.shape = named(j, "shape", SHAPES);
    const char *scene = is_stack ? NULL : json_string(j, "scene", NULL);
    for (int i = 0; scene && presets[i]; i++) if (!strcmp(scene, presets[i]->name)) {
        s->legacy = presets[i];
        s->preset.resize = s->legacy->resize;
        s->preset.pointer_move = s->legacy->pointer_move;
        s->preset.pointer_down = s->legacy->pointer_down;
        s->preset.pointer_leave = s->legacy->pointer_leave;
        s->preset.lut = s->legacy->lut;
        if (!s->legacy->glsl) { free(glsl); s->preset.glsl = NULL; }
        break;
    }
    s->preset.dither = named(j, "dither", DITHERS);
    s->preset.pace = fmin(2, fmax(.05, json_number(j, "pace", 1)));
    const struct json *interaction = json_get(j, "interaction");
    if (interaction && interaction->type == JSON_OBJECT) {
        s->preset.interact = named(interaction, "mode", INTERACTIONS);
        s->preset.interact_strength = json_number(interaction, "strength", 1);
        s->preset.interact_radius = json_number(interaction, "radius", .25);
    } else {
        s->preset.interact = named(j, "interaction", INTERACTIONS);
        s->preset.interact_strength = 1; s->preset.interact_radius = .25;
    }
    const struct json *palette = json_get(j, "palette");
    for (int i = 0; palette && palette->type == JSON_ARRAY && i < palette->count && s->preset.npalette < 16; i++)
        if (palette->items[i]->type == JSON_STRING && hex_color(palette->items[i]->string, s->preset.palette + s->preset.npalette * 3))
            s->preset.npalette++;

    const struct json *layers = json_get(j, "layers");
    if (layers && layers->type == JSON_ARRAY) {
        for (int i = 0; i < layers->count && i < 4; i++) {
            const struct json *l = layers->items[i];
            const char *img = json_string(l, "image", NULL);
            if (img) {
                snprintf(s->preset.layers[s->preset.nlayers].image, 
                         sizeof(s->preset.layers[0].image), "%s", img);

                const char *dep = json_string(l, "depth_image", NULL);
                if (dep) snprintf(s->preset.layers[s->preset.nlayers].depth_image,
                                  sizeof(s->preset.layers[0].depth_image), "%s", dep);
                
                const struct json *rect = json_get(l, "rect");
                if (rect && rect->type == JSON_ARRAY) {
                    for (int k = 0; k < 4 && k < rect->count; k++)
                        s->preset.layers[s->preset.nlayers].rect[k] = rect->items[k]->number;
                }
                
                const struct json *trans = json_get(l, "transform");
                if (trans && trans->type == JSON_ARRAY) {
                    for (int k = 0; k < 4 && k < trans->count; k++)
                        s->preset.layers[s->preset.nlayers].transform[k] = trans->items[k]->number;
                }
                
                const struct json *rot = json_get(l, "rotation");
                struct layer *lay = &s->preset.layers[s->preset.nlayers];
                lay->rotation = (rot && rot->type == JSON_NUMBER) ? rot->number : 0;
                lay->blend = json_number(l, "blend", 0.0);
                lay->inflate = fminf(1.0f, fmaxf(0.0f, (float)json_number(l, "inflate", 0.0)));
                lay->opacity = 1.0f;
                if (is_stack) {
                    lay->opacity = fminf(1.0f, fmaxf(0.0f, (float)json_number(l, "opacity", 1.0)));
                }
                
                lay->color[0] = json_number(l, "brightness", 1.0);
                lay->color[1] = json_number(l, "contrast", 1.0);
                lay->color[2] = json_number(l, "saturation", 1.0);
                lay->color[3] = json_number(l, "gamma", 1.0);
                
                lay->color_fx[0] = json_number(l, "hue_shift", 0.0);
                lay->color_fx[1] = json_number(l, "invert", 0.0);
                lay->color_fx[2] = json_number(l, "duotone_enabled", 0.0);
                lay->color_fx[3] = json_number(l, "duotone_intensity", 1.0);
                
                const char *d_shadow = json_string(l, "duotone_shadow", "#000000");
                if (!hex_color(d_shadow, lay->duotone_shadow)) {
                    lay->duotone_shadow[0] = 0.0f; lay->duotone_shadow[1] = 0.0f; lay->duotone_shadow[2] = 0.0f;
                }
                const char *d_high = json_string(l, "duotone_high", "#ffffff");
                if (!hex_color(d_high, lay->duotone_high)) {
                    lay->duotone_high[0] = 1.0f; lay->duotone_high[1] = 1.0f; lay->duotone_high[2] = 1.0f;
                }
                
                s->preset.nlayers++;
            }
        }
    }

    if (is_stack) {
        s->preset.stack = stack_spec_parse(j, lib, path);
        if (!s->preset.stack) {
            s->preset.owns_strings = 1;
            spec_free(&s->preset);
            json_free(j);
            free(copy);
            return NULL;
        }
    }

    const struct json *layout = json_get(j, "layout");
    if (layout && layout->type == JSON_ARRAY) {
        for (int i = 0; i < layout->count && i < 16; i++) {
            const struct json *l = layout->items[i];
            snprintf(s->preset.layouts[i].name, sizeof(s->preset.layouts[i].name), "%s", json_string(l, "name", ""));
            s->preset.layouts[i].x = json_number(l, "x", 0);
            s->preset.layouts[i].y = json_number(l, "y", 0);
            s->preset.layouts[i].w = json_number(l, "w", 1920);
            s->preset.layouts[i].h = json_number(l, "h", 1080);
            s->preset.nlayouts++;
        }
    }

    const struct json *fx = json_get(j, "effects");
    for (int i = 0; FX[i]; i++) {
        const struct json *v = fx && fx->type == JSON_OBJECT ? json_get(fx, FX[i]) : NULL;
        s->preset.fx[i] = v && (v->type == JSON_NUMBER || v->type == JSON_BOOL) ? v->number : 0;
    }
    if (!*s->preset.charset) { free((char *)s->preset.charset); s->preset.charset = strdup(" @"); }
    s->preset.owns_strings = 1;
    if (media) {
        if (media[0] == '/') snprintf(file, sizeof file, "%s.frames", media);
        else snprintf(file, sizeof file, "%s/%s.frames", dir, media);
        map_frames(s, file);
    }
    json_free(j); free(copy);
    return &s->preset;
}

static int same_structure(const struct spec *a, const struct spec *b) {
    if ((a->preset.stack != NULL) != (b->preset.stack != NULL)) return 0;
    if ((a->preset.glsl == NULL) != (b->preset.glsl == NULL)) return 0;
    if (a->preset.glsl && strcmp(a->preset.glsl, b->preset.glsl)) return 0;
    if (strcmp(a->preset.charset, b->preset.charset)) return 0;
    if ((a->preset.font == NULL) != (b->preset.font == NULL)) return 0;
    if (a->preset.font && strcmp(a->preset.font, b->preset.font)) return 0;
    if (strcmp(a->preset.background, b->preset.background)) return 0;
    if (strcmp(a->preset.depth, b->preset.depth)) return 0;
    if (a->preset.cell != b->preset.cell
        || a->preset.aspect != b->preset.aspect
        || a->preset.max_cells != b->preset.max_cells
        || a->preset.time != b->preset.time
        || a->preset.period != b->preset.period
        || a->preset.fill != b->preset.fill
        || a->preset.weight != b->preset.weight
        || a->preset.shape != b->preset.shape
        || a->preset.dither != b->preset.dither
        || a->preset.pace != b->preset.pace
        || a->preset.interact != b->preset.interact
        || a->preset.interact_strength != b->preset.interact_strength
        || a->preset.interact_radius != b->preset.interact_radius)
        return 0;
    if (a->preset.npalette != b->preset.npalette) return 0;
    if (memcmp(a->preset.palette, b->preset.palette, sizeof(float) * 16 * 3)) return 0;
    if (memcmp(a->preset.fx, b->preset.fx, sizeof(float) * 20)) return 0;
    if (a->preset.lut != b->preset.lut) return 0;
    if (a->preset.nlayers != b->preset.nlayers) return 0;
    for (int i = 0; i < a->preset.nlayers; i++) {
        if (strcmp(a->preset.layers[i].image, b->preset.layers[i].image)) return 0;
        if (strcmp(a->preset.layers[i].depth_image, b->preset.layers[i].depth_image)) return 0;
    }
    if (a->preset.nlayouts != b->preset.nlayouts) return 0;
    for (int i = 0; i < a->preset.nlayouts; i++) {
        if (strcmp(a->preset.layouts[i].name, b->preset.layouts[i].name)) return 0;
        if (a->preset.layouts[i].x != b->preset.layouts[i].x) return 0;
        if (a->preset.layouts[i].y != b->preset.layouts[i].y) return 0;
        if (a->preset.layouts[i].w != b->preset.layouts[i].w) return 0;
        if (a->preset.layouts[i].h != b->preset.layouts[i].h) return 0;
    }
    if (a->preset.resize != b->preset.resize
        || a->preset.update != b->preset.update
        || a->preset.pointer_move != b->preset.pointer_move
        || a->preset.pointer_down != b->preset.pointer_down
        || a->preset.pointer_leave != b->preset.pointer_leave)
        return 0;
    if (a->frames_mtime != b->frames_mtime) return 0;
    if (a->frames_size != b->frames_size) return 0;
    return 1;
}

enum spec_reload_result spec_reload(const char *path, const char *lib,
                                    char *shader_file, size_t shader_file_size,
                                    const struct preset **out) {
    const struct preset *loaded = spec_load(path, lib, shader_file, shader_file_size);
    if (!loaded) return SPEC_RELOAD_FAILED;
    if (!current || !same_structure((struct spec *)loaded, current)) {
        *out = loaded;
        return SPEC_RELOAD_FULL;
    }
    struct spec *next = (struct spec *)loaded;
    current->nuniforms = next->nuniforms;
    memcpy(current->uniforms, next->uniforms,
           sizeof(current->uniforms[0]) * next->nuniforms);
    memcpy(current->preset.layers, next->preset.layers,
           sizeof(next->preset.layers));
    stack_spec_free(current->preset.stack);
    current->preset.stack = next->preset.stack;
    next->preset.stack = NULL;
    if (next->frames) munmap((void *)(next->frames - 20), next->mapped);
    free((char *)next->preset.glsl);
    free((char *)next->preset.charset);
    free((char *)next->preset.font);
    free((char *)next->preset.background);
    free(next);
    *out = NULL;
    return SPEC_RELOAD_UNIFORMS;
}

void spec_use(const struct preset *preset) { current = (struct spec *)preset; }

void spec_free(const struct preset *preset) {
    if (!preset || !preset->owns_strings) return;
    struct spec *s = (struct spec *)preset;
    if (s->frames) munmap((void *)(s->frames - 20), s->mapped);
    stack_spec_free(s->preset.stack);
    s->preset.stack = NULL;
    free((char *)s->preset.glsl);
    free((char *)s->preset.charset);
    free((char *)s->preset.font);
    free((char *)s->preset.background);
    free(s);
}
