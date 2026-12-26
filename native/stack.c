// Versioned stack spec, module manifest and cell-grid pass pipeline.
// Legacy shader specs never enter this file.
#define _GNU_SOURCE
#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <GLES2/gl2.h>
#include "engine.h"
#include "json.h"
#include "stack.h"

static const char STACK_VERTEX[] =
    "attribute vec2 p;varying vec2 v_uv;void main(){v_uv=p;gl_Position=vec4(p*2.0-1.0,0,1);}";

// ---- manifest -------------------------------------------------------------------------

struct manifest_param {
    char id[64], label[128];
    int type;
    int is_audio;   // manifest "audio": true marks an audio-sensitivity param
    float def[3];
    float min, max, step;
    int noptions;
    struct { int value; char label[64]; } options[16];
};

struct manifest_fixed_param {
    char id[64], label[128];
    int type;
    float def, min, max, step;
};

static const char *FIXED_IDS[STACK_FIX_COUNT] = {
    "cursor_enabled", "warp_strength", "warp_radius", "warp_plateau", "warp_shape",
    "ripple_enabled", "ripple_speed", "ripple_freq", "ripple_width"
};
static const char *FIXED_UNIFORMS[STACK_FIX_COUNT] = {
    "u_cursor_enabled", "u_warp_strength", "u_warp_radius", "u_warp_plateau", "u_warp_shape",
    "u_ripple_enabled", "u_ripple_speed", "u_ripple_freq", "u_ripple_width"
};

static int fixed_id_index(const char *id) {
    for (int i = 0; i < STACK_FIX_COUNT; i++) if (!strcmp(FIXED_IDS[i], id)) return i;
    return -1;
}

struct manifest_module {
    char id[32], label[64], shader[256], cost[32];
    int kind;
    int scope_layer, scope_master;
    int uses_direction;
    int nparams;
    struct manifest_param params[STACK_MAX_PARAMS];
};

static struct {
    int loaded;
    char lib[4096];
    int nmodules;
    struct manifest_module modules[STACK_MAX_MANIFEST_MODULES];
    int nfixed;
    struct manifest_fixed_param fixed[STACK_FIX_COUNT];
} g_manifest;

static int json_int(const struct json *v, int *out) {
    if (!v || v->type != JSON_NUMBER) return 0;
    double d = v->number;
    if (floor(d) != d || d < -1e9 || d > 1e9) return 0;
    *out = (int)d;
    return 1;
}

static char *read_text_file(const char *path, size_t *len_out) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long n = ftell(f);
    if (n < 0 || (unsigned long)n > 8u * 1024u * 1024u) { fclose(f); return NULL; }
    if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
    char *text = malloc((size_t)n + 1);
    if (!text) { fclose(f); return NULL; }
    size_t got = fread(text, 1, (size_t)n, f);
    text[got] = 0;
    fclose(f);
    if (len_out) *len_out = got;
    return text;
}

static int file_readable(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fclose(f);
    return 1;
}

static int parse_hex_colour(const char *s, float out[3]) {
    if (!s || strlen(s) != 7 || s[0] != '#') return 0;
    for (int i = 1; i < 7; i++) if (!isxdigit((unsigned char)s[i])) return 0;
    for (int i = 0; i < 3; i++) {
        char b[3] = {s[1 + i * 2], s[2 + i * 2], 0};
        out[i] = (float)strtol(b, NULL, 16) / 255.0f;
    }
    return 1;
}

static int get_bool(const struct json *obj, const char *key, int fallback, int *ok) {
    const struct json *v = json_get(obj, key);
    if (!v) return fallback;
    if (v->type == JSON_BOOL || v->type == JSON_NUMBER) return v->number != 0;
    *ok = 0;
    return 0;
}

static int manifest_load(const char *lib, char *err, size_t errsz) {
    if (g_manifest.loaded) {
        if (strcmp(g_manifest.lib, lib)) {
            snprintf(err, errsz, "stack manifest already loaded for another lib dir");
            return 0;
        }
        return 1;
    }
    char path[4096];
    snprintf(path, sizeof path, "%s/stack/modules.json", lib);
    char *text = read_text_file(path, NULL);
    if (!text) {
        snprintf(err, errsz, "cannot read stack manifest %s", path);
        return 0;
    }
    struct json *root = json_parse(text);
    free(text);
    if (!root || root->type != JSON_OBJECT) {
        json_free(root);
        snprintf(err, errsz, "stack manifest %s is not valid JSON", path);
        return 0;
    }
    double ver = json_number(root, "version", -1);
    if (ver != 1) {
        json_free(root);
        snprintf(err, errsz, "stack manifest %s has unsupported version", path);
        return 0;
    }
    g_manifest.nfixed = 0;
    const struct json *mods = json_get(root, "modules");
    if (!mods || mods->type != JSON_ARRAY) {
        json_free(root);
        snprintf(err, errsz, "stack manifest %s has no modules array", path);
        return 0;
    }
    if (mods->count > STACK_MAX_MANIFEST_MODULES) {
        json_free(root);
        snprintf(err, errsz, "stack manifest %s has too many modules", path);
        return 0;
    }
    for (int mi = 0; mi < mods->count; mi++) {
        const struct json *m = mods->items[mi];
        if (!m || m->type != JSON_OBJECT) {
            snprintf(err, errsz, "stack manifest %s: module %d is not an object", path, mi);
            goto fail;
        }
        struct manifest_module *mm = &g_manifest.modules[g_manifest.nmodules];
        memset(mm, 0, sizeof *mm);
        const char *id = json_string(m, "id", NULL);
        const char *label = json_string(m, "label", NULL);
        const char *kind = json_string(m, "kind", NULL);
        const char *shader = json_string(m, "shader", NULL);
        const char *cost = json_string(m, "cost", "medium");
        if (!id || !*id || strlen(id) >= sizeof mm->id) {
            snprintf(err, errsz, "stack manifest %s: module %d has no valid id", path, mi);
            goto fail;
        }
        for (int k = 0; k < g_manifest.nmodules; k++) if (!strcmp(g_manifest.modules[k].id, id)) {
            snprintf(err, errsz, "stack manifest %s: duplicate module id '%s'", path, id);
            goto fail;
        }
        if (!label) label = id;
        if (!kind || (strcmp(kind, "transform") && strcmp(kind, "contribution"))) {
            snprintf(err, errsz, "stack manifest %s: module '%s' has invalid kind", path, id);
            goto fail;
        }
        if (!shader || !*shader || !cost) {
            snprintf(err, errsz, "stack manifest %s: module '%s' has no shader or cost", path, id);
            goto fail;
        }
        snprintf(mm->id, sizeof mm->id, "%s", id);
        snprintf(mm->label, sizeof mm->label, "%s", label);
        snprintf(mm->shader, sizeof mm->shader, "%s", shader);
        snprintf(mm->cost, sizeof mm->cost, "%s", cost);
        mm->kind = !strcmp(kind, "transform") ? STACK_KIND_TRANSFORM : STACK_KIND_CONTRIBUTION;
        const struct json *scopes = json_get(m, "scopes");
        if (!scopes || scopes->type != JSON_ARRAY || scopes->count < 1) {
            snprintf(err, errsz, "stack manifest %s: module '%s' has no scopes", path, id);
            goto fail;
        }
        for (int si = 0; si < scopes->count; si++) {
            const struct json *s = scopes->items[si];
            if (!s || s->type != JSON_STRING) continue;
            if (!strcmp(s->string, "layer")) mm->scope_layer = 1;
            else if (!strcmp(s->string, "master")) mm->scope_master = 1;
            else {
                snprintf(err, errsz, "stack manifest %s: module '%s' has unknown scope '%s'", path, id, s->string);
                goto fail;
            }
        }
        if (!mm->scope_layer && !mm->scope_master) {
            snprintf(err, errsz, "stack manifest %s: module '%s' has no valid scope", path, id);
            goto fail;
        }
        int ok = 1;
        mm->uses_direction = get_bool(m, "usesDirection", 0, &ok);
        if (!ok) {
            snprintf(err, errsz, "stack manifest %s: module '%s' usesDirection is not a bool", path, id);
            goto fail;
        }
        const struct json *params = json_get(m, "params");
        if (!params || params->type != JSON_ARRAY) {
            snprintf(err, errsz, "stack manifest %s: module '%s' has no params array", path, id);
            goto fail;
        }
        if (params->count > STACK_MAX_PARAMS) {
            snprintf(err, errsz, "stack manifest %s: module '%s' has too many params", path, id);
            goto fail;
        }
        for (int pi = 0; pi < params->count; pi++) {
            const struct json *p = params->items[pi];
            if (!p || p->type != JSON_OBJECT) {
                snprintf(err, errsz, "stack manifest %s: module '%s' param %d is not an object", path, id, pi);
                goto fail;
            }
            struct manifest_param *mp = &mm->params[mm->nparams];
            memset(mp, 0, sizeof *mp);
            const char *pid = json_string(p, "id", NULL);
            const char *plabel = json_string(p, "label", NULL);
            const char *ptype = json_string(p, "type", NULL);
            if (!pid || !*pid || strlen(pid) >= sizeof mp->id || !ptype) {
                snprintf(err, errsz, "stack manifest %s: module '%s' param %d has no id/type", path, id, pi);
                goto fail;
            }
            for (int k = 0; k < mm->nparams; k++) if (!strcmp(mm->params[k].id, pid)) {
                snprintf(err, errsz, "stack manifest %s: module '%s' duplicate param '%s'", path, id, pid);
                goto fail;
            }
            snprintf(mp->id, sizeof mp->id, "%s", pid);
            snprintf(mp->label, sizeof mp->label, "%s", plabel ? plabel : pid);
            if (!strcmp(ptype, "float")) mp->type = STACK_PARAM_FLOAT;
            else if (!strcmp(ptype, "bool")) mp->type = STACK_PARAM_BOOL;
            else if (!strcmp(ptype, "colour")) mp->type = STACK_PARAM_COLOUR;
            else if (!strcmp(ptype, "enum")) mp->type = STACK_PARAM_ENUM;
            else if (!strcmp(ptype, "int")) mp->type = STACK_PARAM_INT;
            else {
                snprintf(err, errsz, "stack manifest %s: module '%s' param '%s' has unknown type '%s'", path, id, pid, ptype);
                goto fail;
            }
            const struct json *aflag = json_get(p, "audio");
            if (aflag) {
                if (aflag->type != JSON_BOOL && aflag->type != JSON_NUMBER) {
                    snprintf(err, errsz, "stack manifest %s: module '%s' param '%s' audio flag is not a bool", path, id, pid);
                    goto fail;
                }
                mp->is_audio = aflag->number != 0;
            }
            const struct json *def = json_get(p, "default");
            if (mp->type == STACK_PARAM_FLOAT) {
                if (!def || (def->type != JSON_NUMBER && def->type != JSON_BOOL)) {
                    snprintf(err, errsz, "stack manifest %s: module '%s' param '%s' missing numeric default", path, id, pid);
                    goto fail;
                }
                mp->def[0] = (float)def->number;
                mp->min = (float)json_number(p, "min", 0);
                mp->max = (float)json_number(p, "max", 1);
                mp->step = (float)json_number(p, "step", 0.01);
            } else if (mp->type == STACK_PARAM_BOOL) {
                if (!def || (def->type != JSON_BOOL && def->type != JSON_NUMBER)) {
                    snprintf(err, errsz, "stack manifest %s: module '%s' param '%s' missing bool default", path, id, pid);
                    goto fail;
                }
                mp->def[0] = def->number != 0 ? 1.0f : 0.0f;
                mp->min = 0; mp->max = 1; mp->step = 1;
            } else if (mp->type == STACK_PARAM_COLOUR) {
                if (!def || def->type != JSON_STRING || !parse_hex_colour(def->string, mp->def)) {
                    snprintf(err, errsz, "stack manifest %s: module '%s' param '%s' has invalid colour default", path, id, pid);
                    goto fail;
                }
                mp->min = 0; mp->max = 1; mp->step = 0;
            } else if (mp->type == STACK_PARAM_ENUM) {
                const struct json *opts = json_get(p, "options");
                if (!opts || opts->type != JSON_ARRAY || opts->count < 1 || opts->count > 16) {
                    snprintf(err, errsz, "stack manifest %s: module '%s' param '%s' needs 1..16 options", path, id, pid);
                    goto fail;
                }
                int mnov = 1000000000, mxov = -1000000000;
                for (int oi = 0; oi < opts->count; oi++) {
                    const struct json *o = opts->items[oi];
                    if (!o || o->type != JSON_OBJECT) {
                        snprintf(err, errsz, "stack manifest %s: module '%s' param '%s' option %d is not an object", path, id, pid, oi);
                        goto fail;
                    }
                    int ov;
                    if (!json_int(json_get(o, "value"), &ov)) {
                        snprintf(err, errsz, "stack manifest %s: module '%s' param '%s' option %d has no integer value", path, id, pid, oi);
                        goto fail;
                    }
                    for (int k = 0; k < mp->noptions; k++) if (mp->options[k].value == ov) {
                        snprintf(err, errsz, "stack manifest %s: module '%s' param '%s' duplicate option %d", path, id, pid, ov);
                        goto fail;
                    }
                    const char *ol = json_string(o, "label", NULL);
                    mp->options[mp->noptions].value = ov;
                    snprintf(mp->options[mp->noptions].label, sizeof mp->options[0].label, "%s", ol ? ol : "");
                    mp->noptions++;
                    if (ov < mnov) mnov = ov;
                    if (ov > mxov) mxov = ov;
                }
                int dv;
                if (!def || !json_int(def, &dv)) {
                    snprintf(err, errsz, "stack manifest %s: module '%s' param '%s' missing integer enum default", path, id, pid);
                    goto fail;
                }
                int found = 0;
                for (int k = 0; k < mp->noptions; k++) if (mp->options[k].value == dv) found = 1;
                if (!found) {
                    snprintf(err, errsz, "stack manifest %s: module '%s' param '%s' enum default is not an option", path, id, pid);
                    goto fail;
                }
                mp->def[0] = (float)dv;
                mp->min = (float)mnov; mp->max = (float)mxov; mp->step = 1;
            } else {   // STACK_PARAM_INT
                int dv, mn, mx;
                if (!def || !json_int(def, &dv)) {
                    snprintf(err, errsz, "stack manifest %s: module '%s' param '%s' missing integer default", path, id, pid);
                    goto fail;
                }
                if (!json_int(json_get(p, "min"), &mn) || !json_int(json_get(p, "max"), &mx) || mn > mx || dv < mn || dv > mx) {
                    snprintf(err, errsz, "stack manifest %s: module '%s' param '%s' has invalid int range/default", path, id, pid);
                    goto fail;
                }
                mp->def[0] = (float)dv;
                mp->min = (float)mn; mp->max = (float)mx;
                mp->step = (float)json_number(p, "step", 1);
            }
            mm->nparams++;
        }
        char shader_path[4096];
        snprintf(shader_path, sizeof shader_path, "%s/%s", lib, mm->shader);
        if (!file_readable(shader_path)) {
            snprintf(err, errsz, "cannot read stack module shader %s", shader_path);
            goto fail;
        }
        g_manifest.nmodules++;
    }
    const struct json *fixed = json_get(root, "fixed");
    if (!fixed || fixed->type != JSON_ARRAY) {
        snprintf(err, errsz, "stack manifest %s has no fixed array", path);
        goto fail;
    }
    if (fixed->count != STACK_FIX_COUNT) {
        snprintf(err, errsz, "stack manifest %s fixed array must have %d controls", path, STACK_FIX_COUNT);
        goto fail;
    }
    {
        int seen[STACK_FIX_COUNT] = {0};
        for (int fi = 0; fi < fixed->count; fi++) {
            const struct json *f = fixed->items[fi];
            if (!f || f->type != JSON_OBJECT) {
                snprintf(err, errsz, "stack manifest %s: fixed control %d is not an object", path, fi);
                goto fail;
            }
            const char *fid = json_string(f, "id", NULL);
            const char *flabel = json_string(f, "label", NULL);
            const char *ftype = json_string(f, "type", NULL);
            int idx = fid ? fixed_id_index(fid) : -1;
            if (!fid || idx < 0) {
                snprintf(err, errsz, "stack manifest %s: fixed control %d has unknown id '%s'", path, fi, fid ? fid : "");
                goto fail;
            }
            if (seen[idx]) {
                snprintf(err, errsz, "stack manifest %s: duplicate fixed control '%s'", path, fid);
                goto fail;
            }
            seen[idx] = 1;
            struct manifest_fixed_param *fp = &g_manifest.fixed[idx];
            memset(fp, 0, sizeof *fp);
            snprintf(fp->id, sizeof fp->id, "%s", fid);
            snprintf(fp->label, sizeof fp->label, "%s", flabel ? flabel : fid);
            const struct json *fdef = json_get(f, "default");
            if (ftype && !strcmp(ftype, "bool")) {
                if (!fdef || (fdef->type != JSON_BOOL && fdef->type != JSON_NUMBER)) {
                    snprintf(err, errsz, "stack manifest %s: fixed control '%s' missing bool default", path, fid);
                    goto fail;
                }
                fp->type = STACK_PARAM_BOOL;
                fp->def = fdef->number != 0 ? 1.0f : 0.0f;
                fp->min = 0; fp->max = 1; fp->step = 1;
            } else if (ftype && !strcmp(ftype, "float")) {
                if (!fdef || fdef->type != JSON_NUMBER) {
                    snprintf(err, errsz, "stack manifest %s: fixed control '%s' missing numeric default", path, fid);
                    goto fail;
                }
                fp->type = STACK_PARAM_FLOAT;
                fp->def = (float)fdef->number;
                fp->min = (float)json_number(f, "min", 0);
                fp->max = (float)json_number(f, "max", 1);
                fp->step = (float)json_number(f, "step", 0.01);
                if (fp->max <= fp->min) {
                    snprintf(err, errsz, "stack manifest %s: fixed control '%s' has invalid range", path, fid);
                    goto fail;
                }
            } else {
                snprintf(err, errsz, "stack manifest %s: fixed control '%s' has invalid type", path, fid);
                goto fail;
            }
            g_manifest.nfixed++;
        }
        for (int i = 0; i < STACK_FIX_COUNT; i++) if (!seen[i]) {
            snprintf(err, errsz, "stack manifest %s: missing fixed control '%s'", path, FIXED_IDS[i]);
            goto fail;
        }
    }
    json_free(root);
    snprintf(g_manifest.lib, sizeof g_manifest.lib, "%s", lib);
    g_manifest.loaded = 1;
    return 1;
fail:
    json_free(root);
    g_manifest.nmodules = 0;
    g_manifest.nfixed = 0;
    return 0;
}

void stack_release_manifest(void) {
    g_manifest.loaded = 0;
    g_manifest.nmodules = 0;
    g_manifest.nfixed = 0;
    g_manifest.lib[0] = 0;
}

static int find_module_def(const char *id) {
    for (int i = 0; i < g_manifest.nmodules; i++)
        if (!strcmp(g_manifest.modules[i].id, id)) return i;
    return -1;
}

// ---- stack spec parsing ---------------------------------------------------------------

static int find_param(const struct manifest_module *mm, const char *id) {
    for (int i = 0; i < mm->nparams; i++)
        if (!strcmp(mm->params[i].id, id)) return i;
    return -1;
}

static int parse_blend_mode(const struct json *v, int *mode) {
    if (v->type == JSON_NUMBER) {
        double d = v->number;
        if (d < 0 || d > 5 || floor(d + 0.5) != d) return 0;
        *mode = (int)d;
        return 1;
    }
    if (v->type == JSON_STRING) {
        static const char *names[] = {"normal", "add", "multiply", "screen", "overlay", "difference"};
        for (int i = 0; i < 6; i++) if (!strcmp(v->string, names[i])) { *mode = i; return 1; }
    }
    return 0;
}

static int parse_module(const struct json *m, int scope, const char *where,
                        struct stack_module_instance *out, char *err, size_t errsz) {
    if (!m || m->type != JSON_OBJECT) {
        snprintf(err, errsz, "%s: module is not an object", where);
        return 0;
    }
    const char *type = json_string(m, "type", NULL);
    if (!type || !*type) {
        snprintf(err, errsz, "%s: module has no type", where);
        return 0;
    }
    int def_index = find_module_def(type);
    if (def_index < 0) {
        snprintf(err, errsz, "%s: unknown module type '%s'", where, type);
        return 0;
    }
    const struct manifest_module *def = &g_manifest.modules[def_index];
    if (scope == STACK_SCOPE_LAYER && !def->scope_layer) {
        snprintf(err, errsz, "%s: module '%s' is not allowed in layer scope", where, type);
        return 0;
    }
    if (scope == STACK_SCOPE_MASTER && !def->scope_master) {
        snprintf(err, errsz, "%s: module '%s' is not allowed in master scope", where, type);
        return 0;
    }
    memset(out, 0, sizeof *out);
    out->def_index = def_index;
    out->enabled = 1;
    out->data = STACK_DATA_PREVIOUS;
    out->amount = 1.0f;
    out->blend = 0;
    out->direction = 0.0f;

    const struct json *v = json_get(m, "enabled");
    if (v) {
        if (v->type != JSON_BOOL && v->type != JSON_NUMBER) {
            snprintf(err, errsz, "%s: module '%s' enabled must be a bool", where, type);
            return 0;
        }
        out->enabled = v->number != 0;
    }
    v = json_get(m, "data");
    if (v) {
        if (v->type != JSON_STRING) {
            snprintf(err, errsz, "%s: module '%s' data must be a string", where, type);
            return 0;
        }
        if (!strcmp(v->string, "previous")) out->data = STACK_DATA_PREVIOUS;
        else if (!strcmp(v->string, "source")) out->data = STACK_DATA_SOURCE;
        else {
            snprintf(err, errsz, "%s: module '%s' has invalid data selector '%s'", where, type, v->string);
            return 0;
        }
    }
    v = json_get(m, "amount");
    if (v) {
        if (v->type != JSON_NUMBER || v->number < 0.0 || v->number > 1.0) {
            snprintf(err, errsz, "%s: module '%s' amount must be 0..1", where, type);
            return 0;
        }
        out->amount = (float)v->number;
    }
    v = json_get(m, "blend");
    if (v) {
        if (def->kind != STACK_KIND_CONTRIBUTION) {
            snprintf(err, errsz, "%s: module '%s' blend is only valid for contribution modules", where, type);
            return 0;
        }
        if (!parse_blend_mode(v, &out->blend)) {
            snprintf(err, errsz, "%s: module '%s' has invalid blend mode", where, type);
            return 0;
        }
    }
    v = json_get(m, "direction");
    if (v) {
        if (!def->uses_direction) {
            snprintf(err, errsz, "%s: module '%s' does not declare direction", where, type);
            return 0;
        }
        if (v->type != JSON_NUMBER) {
            snprintf(err, errsz, "%s: module '%s' direction must be a number", where, type);
            return 0;
        }
        out->direction = (float)v->number;
    }
    for (int k = 0; k < def->nparams; k++) {
        out->params[k][0] = def->params[k].def[0];
        out->params[k][1] = def->params[k].def[1];
        out->params[k][2] = def->params[k].def[2];
    }
    const struct json *params = json_get(m, "params");
    if (params) {
        if (params->type != JSON_OBJECT) {
            snprintf(err, errsz, "%s: module '%s' params must be an object", where, type);
            return 0;
        }
        for (int i = 0; i < params->count; i++) {
            const char *pid = params->keys[i];
            int pi = find_param(def, pid);
            if (pi < 0) {
                // Unknown parameters are ignored so old saved specs keep loading
                // after a param is renamed/removed (GUI sanitizes on next launch).
                fprintf(stderr, "asciiscape-engine: %s: module '%s' has unknown parameter '%s' (ignored)\n",
                        where, type, pid);
                continue;
            }
            const struct json *pv = params->items[i];
            const struct manifest_param *mp = &def->params[pi];
            if (mp->type == STACK_PARAM_FLOAT) {
                if (pv->type != JSON_NUMBER && pv->type != JSON_BOOL) {
                    snprintf(err, errsz, "%s: module '%s' parameter '%s' must be a number", where, type, pid);
                    return 0;
                }
                float val = (float)pv->number;
                if (mp->max > mp->min) {
                    if (val < mp->min) val = mp->min;
                    if (val > mp->max) val = mp->max;
                }
                out->params[pi][0] = val;
            } else if (mp->type == STACK_PARAM_BOOL) {
                if (pv->type != JSON_BOOL && pv->type != JSON_NUMBER) {
                    snprintf(err, errsz, "%s: module '%s' parameter '%s' must be a bool", where, type, pid);
                    return 0;
                }
                out->params[pi][0] = pv->number != 0 ? 1.0f : 0.0f;
            } else if (mp->type == STACK_PARAM_COLOUR) {
                if (pv->type != JSON_STRING || !parse_hex_colour(pv->string, out->params[pi])) {
                    snprintf(err, errsz, "%s: module '%s' parameter '%s' must be a #rrggbb colour", where, type, pid);
                    return 0;
                }
            } else if (mp->type == STACK_PARAM_ENUM) {
                int iv;
                if (!json_int(pv, &iv)) {
                    snprintf(err, errsz, "%s: module '%s' parameter '%s' must be an integer enum value", where, type, pid);
                    return 0;
                }
                int found = 0;
                for (int oi = 0; oi < mp->noptions; oi++) if (mp->options[oi].value == iv) found = 1;
                if (!found) {
                    snprintf(err, errsz, "%s: module '%s' parameter '%s' has invalid enum value %d", where, type, pid, iv);
                    return 0;
                }
                out->params[pi][0] = (float)iv;
            } else {   // STACK_PARAM_INT
                int iv;
                if (!json_int(pv, &iv)) {
                    snprintf(err, errsz, "%s: module '%s' parameter '%s' must be an integer", where, type, pid);
                    return 0;
                }
                if (iv < (int)mp->min) iv = (int)mp->min;
                if (iv > (int)mp->max) iv = (int)mp->max;
                out->params[pi][0] = (float)iv;
            }
        }
    }
    return 1;
}

static int parse_chain(const struct json *arr, int scope, const char *where,
                       struct stack_layer_modules *out, char *err, size_t errsz) {
    out->nmodules = 0;
    if (!arr) return 1;
    if (arr->type != JSON_ARRAY) {
        snprintf(err, errsz, "%s: modules must be an array", where);
        return 0;
    }
    if (arr->count > STACK_MAX_MODULES) {
        snprintf(err, errsz, "%s: too many modules", where);
        return 0;
    }
    for (int i = 0; i < arr->count; i++) {
        char loc[160];
        snprintf(loc, sizeof loc, "%s.modules[%d]", where, i);
        if (!parse_module(arr->items[i], scope, loc, &out->modules[out->nmodules], err, errsz))
            return 0;
        out->nmodules++;
    }
    return 1;
}

static void print_parse_error(const char *spec_path, const char *err) {
    fprintf(stderr, "asciiscape-engine: %s: %s\n", spec_path && *spec_path ? spec_path : "stack spec", err);
}

struct stack_spec *stack_spec_parse(const struct json *root, const char *lib, const char *spec_path) {
    char err[512] = "";
    const struct json *stack = json_get(root, "stack");
    if (!stack || stack->type != JSON_OBJECT) {
        snprintf(err, sizeof err, "stack must be an object");
        print_parse_error(spec_path, err);
        return NULL;
    }
    double version = json_number(stack, "version", -1);
    if (version != 1) {
        snprintf(err, sizeof err, "unsupported stack version (only version 1 is supported)");
        print_parse_error(spec_path, err);
        return NULL;
    }
    if (!manifest_load(lib, err, sizeof err)) {
        print_parse_error(spec_path, err);
        return NULL;
    }
    static const char *required[] = {
        "stack/module_common.glsl", "stack/module_wrapper.glsl", "stack/layer_source.glsl",
        "stack/layer_composite.glsl", "stack/final_convert.glsl", "stack/export_base.glsl"
    };
    for (int i = 0; i < 6; i++) {
        char path[4096];
        snprintf(path, sizeof path, "%s/%s", lib, required[i]);
        if (!file_readable(path)) {
            snprintf(err, sizeof err, "cannot read stack shader %s", path);
            print_parse_error(spec_path, err);
            return NULL;
        }
    }
    struct stack_spec *spec = calloc(1, sizeof *spec);
    if (!spec) {
        snprintf(err, sizeof err, "out of memory");
        print_parse_error(spec_path, err);
        return NULL;
    }
    spec->version = 1;
    spec->parallax_enabled = 1;   // legacy default: parallax on
    snprintf(spec->audio_device, sizeof spec->audio_device, "@DEFAULT_MONITOR@");
    for (int i = 0; i < STACK_FIX_COUNT; i++) spec->fixed[i] = g_manifest.fixed[i].def;
    const struct json *adev = json_get(stack, "audio_device");
    if (adev) {
        if (adev->type != JSON_STRING || !adev->string[0] || strlen(adev->string) >= sizeof spec->audio_device) {
            snprintf(err, sizeof err, "stack.audio_device must be a non-empty string");
            goto fail;
        }
        snprintf(spec->audio_device, sizeof spec->audio_device, "%s", adev->string);
    }
    const struct json *pe = json_get(stack, "parallax_enabled");
    if (pe) {
        if (pe->type != JSON_BOOL && pe->type != JSON_NUMBER) {
            snprintf(err, sizeof err, "stack.parallax_enabled must be a bool");
            goto fail;
        }
        spec->parallax_enabled = pe->number != 0;
    }

    int fixed_seen = 0;
    const struct json *master = json_get(root, "master");
    if (!master) master = json_get(stack, "master");   // tolerate master inside stack too
    if (master) {
        if (master->type != JSON_OBJECT) {
            snprintf(err, sizeof err, "master must be an object");
            goto fail;
        }
        const struct json *fixed = json_get(master, "fixed");
        if (fixed) {
            fixed_seen = 1;
            if (fixed->type != JSON_OBJECT) {
                snprintf(err, sizeof err, "master.fixed must be an object");
                goto fail;
            }
            for (int i = 0; i < fixed->count; i++) {
                const char *fid = fixed->keys[i];
                int idx = fixed_id_index(fid);
                if (idx < 0) {
                    snprintf(err, sizeof err, "master.fixed: unknown control '%s'", fid);
                    goto fail;
                }
                const struct json *fv = fixed->items[i];
                const struct manifest_fixed_param *fp = &g_manifest.fixed[idx];
                if (fp->type == STACK_PARAM_BOOL) {
                    if (fv->type != JSON_BOOL && fv->type != JSON_NUMBER) {
                        snprintf(err, sizeof err, "master.fixed: control '%s' must be a bool", fid);
                        goto fail;
                    }
                    spec->fixed[idx] = fv->number != 0 ? 1.0f : 0.0f;
                } else {
                    if (fv->type != JSON_NUMBER) {
                        snprintf(err, sizeof err, "master.fixed: control '%s' must be a number", fid);
                        goto fail;
                    }
                    float val = (float)fv->number;
                    if (val < fp->min) val = fp->min;
                    if (val > fp->max) val = fp->max;
                    spec->fixed[idx] = val;
                }
            }
        }
        const struct json *mm = json_get(master, "modules");
        if (!parse_chain(mm, STACK_SCOPE_MASTER, "master", &spec->master, err, sizeof err))
            goto fail;
    }
    if (!fixed_seen) {
        // No master.fixed: zero interaction (cursor warp and clicks off).
        spec->fixed[STACK_FIX_CURSOR_ENABLED] = 0.0f;
        spec->fixed[STACK_FIX_RIPPLE_ENABLED] = 0.0f;
    }

    const struct json *layers = json_get(root, "layers");
    if (layers) {
        if (layers->type != JSON_ARRAY) {
            snprintf(err, sizeof err, "layers must be an array");
            goto fail;
        }
        for (int i = 0; i < layers->count && i < 4; i++) {
            const struct json *l = layers->items[i];
            const char *img = json_string(l, "image", NULL);
            if (!img) continue;   // mirrors legacy parser: only entries with an image string become layers
            char loc[64];
            snprintf(loc, sizeof loc, "layers[%d]", i);
            const struct json *mods = json_get(l, "modules");
            if (!parse_chain(mods, STACK_SCOPE_LAYER, loc, &spec->layers[spec->nlayers], err, sizeof err))
                goto fail;
            spec->nlayers++;
        }
    }
    return spec;
fail:
    print_parse_error(spec_path, err);
    free(spec);
    return NULL;
}

void stack_spec_free(struct stack_spec *spec) {
    free(spec);
}

static int chain_audio_required(const struct stack_layer_modules *chain) {
    for (int m = 0; m < chain->nmodules; m++) {
        const struct stack_module_instance *mi = &chain->modules[m];
        if (!mi->enabled) continue;
        if (mi->def_index < 0 || mi->def_index >= g_manifest.nmodules) continue;
        const struct manifest_module *def = &g_manifest.modules[mi->def_index];
        for (int k = 0; k < def->nparams; k++) {
            if (def->params[k].is_audio && mi->params[k][0] > 0.0f) return 1;
        }
    }
    return 0;
}

int stack_audio_required(const struct stack_spec *spec) {
    if (!spec) return 0;
    for (int li = 0; li < spec->nlayers && li < 4; li++)
        if (chain_audio_required(&spec->layers[li])) return 1;
    return chain_audio_required(&spec->master);
}

const char *stack_audio_device(const struct stack_spec *spec) {
    if (!spec || !spec->audio_device[0]) return "@DEFAULT_MONITOR@";
    return spec->audio_device;
}

// ---- GL programs, uniform cache/snapshot ----------------------------------------------

#define MAX_PROG_LOCS 96
#define MAX_PROG_UNIS 192

struct loc_entry { char name[64]; GLint loc; };
struct uni_val { GLint loc; GLenum type; int n, is_int, is_mat; GLfloat f[16]; GLint i[16]; };
struct prog_meta {
    GLuint prog;
    int saved;
    struct loc_entry locs[MAX_PROG_LOCS];
    int nlocs;
    struct uni_val vals[MAX_PROG_UNIS];
    int nvals;
};

static struct prog_meta *g_all_metas[128];
static int g_nmetas = 0;

static void meta_init(struct prog_meta *meta, GLuint prog) {
    memset(meta, 0, sizeof *meta);
    meta->prog = prog;
    GLint count = 0;
    glGetProgramiv(prog, GL_ACTIVE_UNIFORMS, &count);
    for (int a = 0; a < count && meta->nvals < MAX_PROG_UNIS; a++) {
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
#ifdef GL_SAMPLER_2D
            case GL_SAMPLER_2D: case GL_SAMPLER_CUBE: comps = 1; is_int = 1; break;
#endif
            default: break;
        }
        if (!comps) continue;
        char base[128];
        snprintf(base, sizeof base, "%s", name);
        char *bracket = strchr(base, '[');
        if (bracket) *bracket = 0;
        for (GLint k = 0; k < size && meta->nvals < MAX_PROG_UNIS; k++) {
            char key[160];
            if (size > 1) snprintf(key, sizeof key, "%s[%d]", base, (int)k);
            else snprintf(key, sizeof key, "%s", name);
            GLint loc = glGetUniformLocation(prog, key);
            if (loc < 0) continue;
            struct uni_val *u = &meta->vals[meta->nvals++];
            memset(u, 0, sizeof *u);
            u->loc = loc; u->type = type; u->n = comps; u->is_int = is_int; u->is_mat = is_mat;
        }
    }
    if (g_nmetas < (int)(sizeof g_all_metas / sizeof g_all_metas[0])) g_all_metas[g_nmetas++] = meta;
}

static GLint meta_loc(struct prog_meta *meta, const char *name) {
    for (int i = 0; i < meta->nlocs; i++)
        if (!strcmp(meta->locs[i].name, name)) return meta->locs[i].loc;
    GLint loc = glGetUniformLocation(meta->prog, name);
    if (meta->nlocs < MAX_PROG_LOCS) {
        snprintf(meta->locs[meta->nlocs].name, sizeof meta->locs[0].name, "%s", name);
        meta->locs[meta->nlocs].loc = loc;
        meta->nlocs++;
    }
    return loc;
}

static void meta_save(struct prog_meta *meta) {
    if (!meta->prog) return;
    for (int i = 0; i < meta->nvals; i++) {
        struct uni_val *u = &meta->vals[i];
        if (u->is_int) glGetUniformiv(meta->prog, u->loc, (GLint *)u->i);
        else glGetUniformfv(meta->prog, u->loc, (GLfloat *)u->f);
    }
    meta->saved = 1;
}

static void meta_restore(struct prog_meta *meta) {
    if (!meta->prog || !meta->saved) return;
    glUseProgram(meta->prog);
    for (int i = 0; i < meta->nvals; i++) {
        struct uni_val *u = &meta->vals[i];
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
    meta->saved = 0;
}

void stack_save_uniforms(void) {
    for (int i = 0; i < g_nmetas; i++) meta_save(g_all_metas[i]);
}

void stack_restore_uniforms(void) {
    for (int i = 0; i < g_nmetas; i++) meta_restore(g_all_metas[i]);
}

static GLuint compile_fragment(const char *source, char *log, size_t logsz) {
    const char *vertex = STACK_VERTEX;
    GLuint p = glCreateProgram();
    GLuint vs = glCreateShader(GL_VERTEX_SHADER), fs = glCreateShader(GL_FRAGMENT_SHADER);
    glShaderSource(vs, 1, &vertex, NULL);
    glShaderSource(fs, 1, &source, NULL);
    GLint ok = 1;
    for (int i = 0; i < 2 && ok; i++) {
        GLuint s = i == 0 ? vs : fs;
        glCompileShader(s);
        glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            glGetShaderInfoLog(s, (GLsizei)logsz, NULL, log);
            break;
        }
        glAttachShader(p, s);
    }
    if (ok) {
        glBindAttribLocation(p, 0, "p");
        glLinkProgram(p);
        glGetProgramiv(p, GL_LINK_STATUS, &ok);
        if (!ok) glGetProgramInfoLog(p, (GLsizei)logsz, NULL, log);
    }
    glDeleteShader(vs); glDeleteShader(fs);
    if (!ok) { glDeleteProgram(p); return 0; }
    return p;
}

enum { B_LAYER_SOURCE = 0, B_LAYER_COMPOSITE = 1, B_FINAL = 2, B_EXPORT = 3, B_COUNT = 4 };
static struct { struct prog_meta meta; int state; } g_builtins[B_COUNT];

static struct prog_meta *builtin_get(int idx) {
    static const char *files[B_COUNT] = {
        "stack/layer_source.glsl", "stack/layer_composite.glsl", "stack/final_convert.glsl",
        "stack/export_base.glsl"
    };
    if (idx < 0 || idx >= B_COUNT) return NULL;
    if (g_builtins[idx].state == 1) return &g_builtins[idx].meta;
    if (g_builtins[idx].state < 0) return NULL;
    char path[4096];
    snprintf(path, sizeof path, "%s/%s", g_manifest.lib, files[idx]);
    char *text = read_text_file(path, NULL);
    if (!text) {
        fprintf(stderr, "asciiscape-engine: cannot read stack shader %s\n", path);
        g_builtins[idx].state = -1;
        return NULL;
    }
    char log[4096] = "";
    GLuint prog = compile_fragment(text, log, sizeof log);
    free(text);
    if (!prog) {
        fprintf(stderr, "asciiscape-engine: stack shader error in %s:\n%s\n", files[idx], log);
        g_builtins[idx].state = -1;
        return NULL;
    }
    meta_init(&g_builtins[idx].meta, prog);
    g_builtins[idx].state = 1;
    return &g_builtins[idx].meta;
}

struct module_prog {
    struct prog_meta meta;
    int state;
    GLint u_pass, u_amount, u_blend, u_direction;
    GLint u_time, u_grid, u_size, u_monitor_pos, u_global_min, u_global_max, u_global_pointer;
    GLint u_prev_color, u_prev_luma, u_data_color, u_data_luma;
    GLint param_locs[STACK_MAX_PARAMS];
};
static struct module_prog g_mod_progs[STACK_MAX_MANIFEST_MODULES];
static char *g_common_text = NULL;
static char *g_wrapper_text = NULL;

static struct module_prog *module_prog_get(int def_index) {
    if (def_index < 0 || def_index >= g_manifest.nmodules) return NULL;
    struct module_prog *mp = &g_mod_progs[def_index];
    if (mp->state == 1) return mp;
    if (mp->state < 0) return NULL;
    const struct manifest_module *def = &g_manifest.modules[def_index];
    if (!g_common_text) {
        char path[4096];
        snprintf(path, sizeof path, "%s/stack/module_common.glsl", g_manifest.lib);
        g_common_text = read_text_file(path, NULL);
        if (!g_common_text) {
            fprintf(stderr, "asciiscape-engine: cannot read stack shader %s\n", path);
            mp->state = -1;
            return NULL;
        }
    }
    if (!g_wrapper_text) {
        char wpath[4096];
        snprintf(wpath, sizeof wpath, "%s/stack/module_wrapper.glsl", g_manifest.lib);
        g_wrapper_text = read_text_file(wpath, NULL);
        if (!g_wrapper_text) {
            fprintf(stderr, "asciiscape-engine: cannot read stack shader %s\n", wpath);
            mp->state = -1;
            return NULL;
        }
    }
    char path[4096];
    snprintf(path, sizeof path, "%s/%s", g_manifest.lib, def->shader);
    char *shader = read_text_file(path, NULL);
    if (!shader) {
        fprintf(stderr, "asciiscape-engine: cannot read stack module shader %s\n", path);
        mp->state = -1;
        return NULL;
    }
    const char *prefix = def->kind == STACK_KIND_TRANSFORM
        ? "#define AP_TRANSFORM 1\n" : "#define AP_CONTRIBUTION 1\n";
    size_t n = strlen(prefix) + strlen(g_common_text) + 2 + strlen(shader) + 2 + strlen(g_wrapper_text) + 1;
    char *src = malloc(n);
    if (!src) { free(shader); mp->state = -1; return NULL; }
    snprintf(src, n, "%s%s\n%s\n%s", prefix, g_common_text, shader, g_wrapper_text);
    free(shader);
    char log[4096] = "";
    GLuint prog = compile_fragment(src, log, sizeof log);
    free(src);
    if (!prog) {
        fprintf(stderr, "asciiscape-engine: stack module '%s' shader error:\n%s\n", def->id, log);
        mp->state = -1;
        return NULL;
    }
    meta_init(&mp->meta, prog);
    mp->u_pass = meta_loc(&mp->meta, "u_pass");
    mp->u_amount = meta_loc(&mp->meta, "u_amount");
    mp->u_blend = meta_loc(&mp->meta, "u_blend");
    mp->u_direction = meta_loc(&mp->meta, "u_direction");
    mp->u_time = meta_loc(&mp->meta, "u_time");
    mp->u_grid = meta_loc(&mp->meta, "u_grid");
    mp->u_size = meta_loc(&mp->meta, "u_size");
    mp->u_monitor_pos = meta_loc(&mp->meta, "u_monitor_pos");
    mp->u_global_min = meta_loc(&mp->meta, "u_global_min");
    mp->u_global_max = meta_loc(&mp->meta, "u_global_max");
    mp->u_global_pointer = meta_loc(&mp->meta, "u_global_pointer");
    mp->u_prev_color = meta_loc(&mp->meta, "u_prev_color");
    mp->u_prev_luma = meta_loc(&mp->meta, "u_prev_luma");
    mp->u_data_color = meta_loc(&mp->meta, "u_data_color");
    mp->u_data_luma = meta_loc(&mp->meta, "u_data_luma");
    for (int k = 0; k < def->nparams; k++) {
        char uname[96];
        snprintf(uname, sizeof uname, "u_p_%s", def->params[k].id);
        mp->param_locs[k] = meta_loc(&mp->meta, uname);
    }
    mp->state = 1;
    return mp;
}

int stack_prepare(struct stack_spec *spec) {
    if (!spec || !g_manifest.loaded) return 0;
    for (int i = 0; i < B_COUNT; i++) if (!builtin_get(i)) return 0;
    for (int li = 0; li < spec->nlayers; li++)
        for (int m = 0; m < spec->layers[li].nmodules; m++)
            if (!module_prog_get(spec->layers[li].modules[m].def_index)) return 0;
    for (int m = 0; m < spec->master.nmodules; m++)
        if (!module_prog_get(spec->master.modules[m].def_index)) return 0;
    return 1;
}

// ---- per-output buffers ---------------------------------------------------------------

struct grid_buffer {
    GLuint color_tex, luma_tex, color_fbo, luma_fbo;
    int w, h;
};

struct stack_state {
    int w, h;
    struct grid_buffer layer_src[4];
    struct grid_buffer scratch[2];
    struct grid_buffer canvas[2];
};

static int buffer_alloc(struct grid_buffer *b, int w, int h) {
    memset(b, 0, sizeof *b);
    b->w = w; b->h = h;
    GLuint tex[2] = {0, 0};
    glGenTextures(2, tex);
    b->color_tex = tex[0]; b->luma_tex = tex[1];
    for (int i = 0; i < 2; i++) {
        glBindTexture(GL_TEXTURE_2D, i == 0 ? b->color_tex : b->luma_tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    }
    glGenFramebuffers(1, &b->color_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, b->color_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, b->color_tex, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) return 0;
    glGenFramebuffers(1, &b->luma_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, b->luma_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, b->luma_tex, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) return 0;
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return 1;
}

static void buffer_free(struct grid_buffer *b) {
    if (b->color_tex) glDeleteTextures(1, &b->color_tex);
    if (b->luma_tex) glDeleteTextures(1, &b->luma_tex);
    if (b->color_fbo) glDeleteFramebuffers(1, &b->color_fbo);
    if (b->luma_fbo) glDeleteFramebuffers(1, &b->luma_fbo);
    memset(b, 0, sizeof *b);
}

void stack_output_free(struct stack_state *st) {
    if (!st) return;
    for (int i = 0; i < 4; i++) buffer_free(&st->layer_src[i]);
    for (int i = 0; i < 2; i++) buffer_free(&st->scratch[i]);
    for (int i = 0; i < 2; i++) buffer_free(&st->canvas[i]);
    free(st);
}

int stack_output_resize(struct stack_state **pst, int cols, int rows) {
    if (!pst || cols < 1 || rows < 1) return 0;
    struct stack_state *st = *pst;
    if (st && st->w == cols && st->h == rows) return 1;
    if (st) {
        stack_output_free(st);
        *pst = NULL;
    }
    st = calloc(1, sizeof *st);
    if (!st) return 0;
    st->w = cols; st->h = rows;
    for (int i = 0; i < 4; i++) if (!buffer_alloc(&st->layer_src[i], cols, rows)) goto fail;
    for (int i = 0; i < 2; i++) if (!buffer_alloc(&st->scratch[i], cols, rows)) goto fail;
    for (int i = 0; i < 2; i++) if (!buffer_alloc(&st->canvas[i], cols, rows)) goto fail;
    *pst = st;
    return 1;
fail:
    stack_output_free(st);
    return 0;
}

// ---- pipeline drawing -----------------------------------------------------------------

static void bind_tex(struct prog_meta *meta, int unit, const char *sampler, GLuint tex) {
    glActiveTexture(GL_TEXTURE0 + unit);
    glBindTexture(GL_TEXTURE_2D, tex);
    GLint loc = meta_loc(meta, sampler);
    if (loc >= 0) glUniform1i(loc, unit);
}

static void set_common_frame(struct prog_meta *meta, const struct stack_frame_inputs *in) {
    GLint loc;
    if ((loc = meta_loc(meta, "u_grid")) >= 0) glUniform2f(loc, (float)in->cols, (float)in->rows);
    if ((loc = meta_loc(meta, "u_size")) >= 0) glUniform2f(loc, in->size_w_mm, in->size_h_mm);
    if ((loc = meta_loc(meta, "u_monitor_pos")) >= 0) glUniform2f(loc, in->monitor_x_mm, in->monitor_y_mm);
    if ((loc = meta_loc(meta, "u_global_min")) >= 0) glUniform2f(loc, in->global_min_x, in->global_min_y);
    if ((loc = meta_loc(meta, "u_global_max")) >= 0) glUniform2f(loc, in->global_max_x, in->global_max_y);
    if ((loc = meta_loc(meta, "u_global_pointer")) >= 0) glUniform2f(loc, in->global_pointer_x, in->global_pointer_y);
    if ((loc = meta_loc(meta, "u_time")) >= 0) glUniform1f(loc, in->time);
    if ((loc = meta_loc(meta, "u_audio_level")) >= 0) glUniform1f(loc, in->audio_level);
    if ((loc = meta_loc(meta, "u_audio_bass")) >= 0) glUniform1f(loc, in->audio_bass);
    if ((loc = meta_loc(meta, "u_audio_mid")) >= 0) glUniform1f(loc, in->audio_mid);
    if ((loc = meta_loc(meta, "u_audio_treble")) >= 0) glUniform1f(loc, in->audio_treble);
    if ((loc = meta_loc(meta, "u_audio_level_slow")) >= 0) glUniform1f(loc, in->audio_level_slow);
    if ((loc = meta_loc(meta, "u_audio_bass_slow")) >= 0) glUniform1f(loc, in->audio_bass_slow);
    if ((loc = meta_loc(meta, "u_audio_mid_slow")) >= 0) glUniform1f(loc, in->audio_mid_slow);
    if ((loc = meta_loc(meta, "u_audio_treble_slow")) >= 0) glUniform1f(loc, in->audio_treble_slow);
    if ((loc = meta_loc(meta, "u_audio_centroid")) >= 0) glUniform1f(loc, in->audio_centroid);
    if ((loc = meta_loc(meta, "u_audio_spread")) >= 0) glUniform1f(loc, in->audio_spread);
    if ((loc = meta_loc(meta, "u_audio_fullness")) >= 0) glUniform1f(loc, in->audio_fullness);
    if ((loc = meta_loc(meta, "u_audio_occupancy")) >= 0) glUniform1f(loc, in->audio_occupancy);
    if ((loc = meta_loc(meta, "u_audio_bass_share")) >= 0) glUniform1f(loc, in->audio_bass_share);
    if ((loc = meta_loc(meta, "u_audio_mid_share")) >= 0) glUniform1f(loc, in->audio_mid_share);
    if ((loc = meta_loc(meta, "u_audio_treble_share")) >= 0) glUniform1f(loc, in->audio_treble_share);
    if ((loc = meta_loc(meta, "u_audio_dynamics")) >= 0) glUniform1f(loc, in->audio_dynamics);
    if ((loc = meta_loc(meta, "u_audio_presence")) >= 0) glUniform1f(loc, in->audio_presence);
    if ((loc = meta_loc(meta, "u_audio_history_meta")) >= 0) glUniform4fv(loc, 1, in->audio_history_meta);
    if ((loc = meta_loc(meta, "u_audio_history_active")) >= 0) glUniform1f(loc, in->audio_history_active);
}

static void set_fixed_stage(struct prog_meta *meta, const struct stack_frame_inputs *in) {
    GLint loc;
    for (int i = 0; i < STACK_FIX_COUNT; i++) {
        loc = meta_loc(meta, FIXED_UNIFORMS[i]);
        if (loc >= 0) glUniform1f(loc, in->bypass ? 0.0f : in->spec->fixed[i]);
    }
    if ((loc = meta_loc(meta, "u_parallax_enabled")) >= 0)
        glUniform1f(loc, (float)in->spec->parallax_enabled);
    if ((loc = meta_loc(meta, "u_trail")) < 0) loc = meta_loc(meta, "u_trail[0]");
    if (loc >= 0) glUniform3fv(loc, STACK_MAX_TRAIL, &in->trail[0][0]);
    if ((loc = meta_loc(meta, "u_clicks")) < 0) loc = meta_loc(meta, "u_clicks[0]");
    if (loc >= 0) glUniform3fv(loc, STACK_MAX_CLICKS, &in->clicks[0][0]);
}

static int render_module(struct stack_layer_modules *chain, struct grid_buffer *source,
                         struct grid_buffer *initial_prev, struct grid_buffer *result,
                         struct stack_frame_inputs *in, struct grid_buffer scratch[2],
                         struct grid_buffer **out_ptr,
                         float node_min_x, float node_min_y, float node_max_x, float node_max_y) {
    struct grid_buffer *running = initial_prev;
    int sp = 0;
    for (int m = 0; m < chain->nmodules; m++) {
        struct stack_module_instance *mi = &chain->modules[m];
        if (!mi->enabled) continue;
        struct module_prog *mp = module_prog_get(mi->def_index);
        if (!mp) return 0;
        const struct manifest_module *def = &g_manifest.modules[mi->def_index];
        struct grid_buffer *prev = running;
        struct grid_buffer *data = mi->data == STACK_DATA_SOURCE ? source : running;
        struct grid_buffer *out = &scratch[sp];
        sp ^= 1;
        glUseProgram(mp->meta.prog);
        bind_tex(&mp->meta, 0, "u_prev_color", prev->color_tex);
        bind_tex(&mp->meta, 1, "u_prev_luma", prev->luma_tex);
        bind_tex(&mp->meta, 2, "u_data_color", data->color_tex);
        bind_tex(&mp->meta, 3, "u_data_luma", data->luma_tex);
        bind_tex(&mp->meta, 4, "u_spectrum", in->spectrum_tex);
        bind_tex(&mp->meta, 5, "u_audio_history", in->audio_history_tex);
        set_common_frame(&mp->meta, in);
        {
            GLint nmin = meta_loc(&mp->meta, "u_node_min");
            GLint nmax = meta_loc(&mp->meta, "u_node_max");
            if (nmin >= 0) glUniform2f(nmin, node_min_x, node_min_y);
            if (nmax >= 0) glUniform2f(nmax, node_max_x, node_max_y);
        }
        if (mp->u_direction >= 0) glUniform1f(mp->u_direction, mi->direction);
        if (mp->u_amount >= 0) glUniform1f(mp->u_amount, mi->amount);
        if (mp->u_blend >= 0) glUniform1f(mp->u_blend, (float)mi->blend);
        for (int k = 0; k < def->nparams; k++) {
            GLint loc = mp->param_locs[k];
            if (loc < 0) continue;
            if (def->params[k].type == STACK_PARAM_COLOUR)
                glUniform3f(loc, mi->params[k][0], mi->params[k][1], mi->params[k][2]);
            else
                glUniform1f(loc, mi->params[k][0]);
        }
        glBindFramebuffer(GL_FRAMEBUFFER, out->color_fbo);
        glViewport(0, 0, in->cols, in->rows);
        if (mp->u_pass >= 0) glUniform1f(mp->u_pass, 0.0f);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glBindFramebuffer(GL_FRAMEBUFFER, out->luma_fbo);
        if (mp->u_pass >= 0) glUniform1f(mp->u_pass, 1.0f);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        running = out;
    }
    *out_ptr = running;
    (void)result;
    return 1;
}

int stack_draw_cells(struct stack_state *st, const struct stack_frame_inputs *in) {
    if (!st || !in || !in->spec || !in->preset) return 0;
    if (st->w != in->cols || st->h != in->rows) return 0;
    struct prog_meta *p_source = builtin_get(B_LAYER_SOURCE);
    struct prog_meta *p_comp = builtin_get(B_LAYER_COMPOSITE);
    struct prog_meta *p_final = builtin_get(B_FINAL);
    if (!p_source || !p_comp || !p_final) return 0;

    // Canvas starts transparent black.
    glBindFramebuffer(GL_FRAMEBUFFER, st->canvas[0].color_fbo);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glBindFramebuffer(GL_FRAMEBUFFER, st->canvas[0].luma_fbo);
    glClear(GL_COLOR_BUFFER_BIT);
    int cv = 0;

    int nlayers = in->preset->nlayers;
    if (nlayers > 4) nlayers = 4;
    if (nlayers > in->spec->nlayers) nlayers = in->spec->nlayers;

    for (int li = nlayers - 1; li >= 0; li--) {
        if (!in->layer_tex[li]) continue;
        const struct layer *l = &in->preset->layers[li];
        struct grid_buffer *src = &st->layer_src[li];
        glUseProgram(p_source->prog);
        bind_tex(p_source, 0, "u_layer", in->layer_tex[li]);
        bind_tex(p_source, 1, "u_layer_depth", in->layer_depth_tex[li] ? in->layer_depth_tex[li] : in->empty_depth);
        set_common_frame(p_source, in);
        set_fixed_stage(p_source, in);
        GLint loc;
        if ((loc = meta_loc(p_source, "u_layer_rect")) >= 0) glUniform4fv(loc, 1, l->rect);
        if ((loc = meta_loc(p_source, "u_layer_transform")) >= 0) glUniform4fv(loc, 1, l->transform);
        if ((loc = meta_loc(p_source, "u_layer_rotation")) >= 0) glUniform1f(loc, l->rotation);
        if ((loc = meta_loc(p_source, "u_layer_color")) >= 0) glUniform4fv(loc, 1, l->color);
        if ((loc = meta_loc(p_source, "u_layer_color_fx")) >= 0) glUniform4fv(loc, 1, l->color_fx);
        if ((loc = meta_loc(p_source, "u_layer_duotone_shadow")) >= 0) glUniform3fv(loc, 1, l->duotone_shadow);
        if ((loc = meta_loc(p_source, "u_layer_duotone_high")) >= 0) glUniform3fv(loc, 1, l->duotone_high);
        if ((loc = meta_loc(p_source, "u_layer_size")) >= 0) glUniform2f(loc, in->layer_size[li][0], in->layer_size[li][1]);
        if ((loc = meta_loc(p_source, "u_layer_inflate")) >= 0) glUniform1f(loc, l->inflate);
        GLint upass = meta_loc(p_source, "u_pass");
        glBindFramebuffer(GL_FRAMEBUFFER, src->color_fbo);
        glViewport(0, 0, in->cols, in->rows);
        if (upass >= 0) glUniform1f(upass, 0.0f);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glBindFramebuffer(GL_FRAMEBUFFER, src->luma_fbo);
        if (upass >= 0) glUniform1f(upass, 1.0f);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

        struct grid_buffer *layer_result = src;
        {
            float cx = l->rect[0] + l->rect[2] * 0.5f;
            float cy = l->rect[1] + l->rect[3] * 0.5f;
            float ca = fabsf(cosf(l->rotation)), sa = fabsf(sinf(l->rotation));
            float hx = ca * l->rect[2] * 0.5f + sa * l->rect[3] * 0.5f;
            float hy = sa * l->rect[2] * 0.5f + ca * l->rect[3] * 0.5f;
            if (!in->bypass &&
                !render_module(&in->spec->layers[li], src, src, NULL, (struct stack_frame_inputs *)in,
                               st->scratch, &layer_result,
                               cx - hx, cy - hy, cx + hx, cy + hy))
                return 0;
        }

        struct grid_buffer *prev_canvas = &st->canvas[cv];
        struct grid_buffer *next_canvas = &st->canvas[1 - cv];
        glUseProgram(p_comp->prog);
        bind_tex(p_comp, 0, "u_prev_color", prev_canvas->color_tex);
        bind_tex(p_comp, 1, "u_prev_luma", prev_canvas->luma_tex);
        bind_tex(p_comp, 2, "u_layer_color", layer_result->color_tex);
        bind_tex(p_comp, 3, "u_layer_luma", layer_result->luma_tex);
        if ((loc = meta_loc(p_comp, "u_blend")) >= 0) glUniform1f(loc, (float)l->blend);
        if ((loc = meta_loc(p_comp, "u_layer_opacity")) >= 0) glUniform1f(loc, l->opacity > 0.0f ? l->opacity : 0.0f);
        GLint cp = meta_loc(p_comp, "u_pass");
        glBindFramebuffer(GL_FRAMEBUFFER, next_canvas->color_fbo);
        glViewport(0, 0, in->cols, in->rows);
        if (cp >= 0) glUniform1f(cp, 0.0f);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glBindFramebuffer(GL_FRAMEBUFFER, next_canvas->luma_fbo);
        if (cp >= 0) glUniform1f(cp, 1.0f);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        cv = 1 - cv;
    }

    struct grid_buffer *master_source = &st->canvas[cv];
    struct grid_buffer *master_result = master_source;
    if (!in->bypass &&
        !render_module(&in->spec->master, master_source, master_source, NULL,
                       (struct stack_frame_inputs *)in, st->scratch, &master_result,
                       in->global_min_x, in->global_min_y, in->global_max_x, in->global_max_y))
        return 0;

    glUseProgram(p_final->prog);
    bind_tex(p_final, 0, "u_master_color", master_result->color_tex);
    bind_tex(p_final, 1, "u_master_luma", master_result->luma_tex);
    bind_tex(p_final, 2, "u_lut", in->lut_tex ? in->lut_tex : master_result->luma_tex);
    bind_tex(p_final, 4, "u_spectrum", in->spectrum_tex);
    set_common_frame(p_final, in);
    set_fixed_stage(p_final, in);
    GLint loc;
    if ((loc = meta_loc(p_final, "u_grid")) >= 0) glUniform2f(loc, (float)in->cols, (float)in->rows);
    if ((loc = meta_loc(p_final, "u_glyphs")) >= 0) glUniform1f(loc, (float)in->glyphs);
    if ((loc = meta_loc(p_final, "u_useLut")) >= 0) glUniform1f(loc, in->use_lut ? 1.0f : 0.0f);
    if ((loc = meta_loc(p_final, "u_dither")) >= 0) glUniform1f(loc, (float)in->preset->dither);
    if ((loc = meta_loc(p_final, "u_paletteSize")) >= 0) glUniform1f(loc, (float)in->preset->npalette);
    if (in->preset->npalette > 0 && (loc = meta_loc(p_final, "u_palette")) >= 0)
        glUniform3fv(loc, in->preset->npalette, in->preset->palette);
    glBindFramebuffer(GL_FRAMEBUFFER, in->cells_fbo);
    glViewport(0, 0, in->cols, in->rows);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    return 1;
}

int stack_draw_export(const struct stack_frame_inputs *in) {
    if (!in || !in->preset) return 0;
    struct prog_meta *p = builtin_get(B_EXPORT);
    if (!p) return 0;
    glUseProgram(p->prog);
    static const char *LTEX[4] = {"u_layer0", "u_layer1", "u_layer2", "u_layer3"};
    static const char *DTEX[4] = {"u_layer0_depth", "u_layer1_depth", "u_layer2_depth", "u_layer3_depth"};
    float rects[16] = {0}, trans[16] = {0}, rots[4] = {0}, blends[4] = {0}, sizes[8] = {0};
    float colors[16] = {0}, fxs[16] = {0}, duo_sh[12] = {0}, duo_hi[12] = {0}, opac[4] = {0};
    float inflates[4] = {0};
    int nl = in->preset->nlayers;
    if (nl > 4) nl = 4;
    for (int i = 0; i < 4; i++) {
        trans[i * 4] = 1.0f;
        fxs[i * 4 + 3] = 1.0f;
        colors[i * 4 + 0] = 1.0f; colors[i * 4 + 1] = 1.0f; colors[i * 4 + 2] = 1.0f; colors[i * 4 + 3] = 1.0f;
        duo_hi[i * 3 + 0] = 1.0f; duo_hi[i * 3 + 1] = 1.0f; duo_hi[i * 3 + 2] = 1.0f;
        opac[i] = 1.0f;
        GLuint lt = (i < nl && in->layer_tex[i]) ? in->layer_tex[i] : in->empty_depth;
        GLuint dt = (i < nl && in->layer_depth_tex[i]) ? in->layer_depth_tex[i] : in->empty_depth;
        bind_tex(p, i, LTEX[i], lt);
        bind_tex(p, 4 + i, DTEX[i], dt);
    }
    for (int i = 0; i < nl; i++) {
        const struct layer *l = &in->preset->layers[i];
        memcpy(rects + i * 4, l->rect, sizeof(float) * 4);
        memcpy(trans + i * 4, l->transform, sizeof(float) * 4);
        rots[i] = l->rotation;
        blends[i] = l->blend;
        sizes[i * 2] = in->layer_size[i][0];
        sizes[i * 2 + 1] = in->layer_size[i][1];
        memcpy(colors + i * 4, l->color, sizeof(float) * 4);
        memcpy(fxs + i * 4, l->color_fx, sizeof(float) * 4);
        memcpy(duo_sh + i * 3, l->duotone_shadow, sizeof(float) * 3);
        memcpy(duo_hi + i * 3, l->duotone_high, sizeof(float) * 3);
        opac[i] = l->opacity;
        inflates[i] = l->inflate;
    }
    set_common_frame(p, in);
    GLint loc;
    if ((loc = meta_loc(p, "u_layers_rect")) >= 0) glUniform4fv(loc, 4, rects);
    if ((loc = meta_loc(p, "u_layers_transform")) >= 0) glUniform4fv(loc, 4, trans);
    if ((loc = meta_loc(p, "u_layers_rotation")) >= 0) glUniform1fv(loc, 4, rots);
    if ((loc = meta_loc(p, "u_layers_blend")) >= 0) glUniform1fv(loc, 4, blends);
    if ((loc = meta_loc(p, "u_layers_size")) >= 0) glUniform2fv(loc, 4, sizes);
    if ((loc = meta_loc(p, "u_layers_color")) >= 0) glUniform4fv(loc, 4, colors);
    if ((loc = meta_loc(p, "u_layers_color_fx")) >= 0) glUniform4fv(loc, 4, fxs);
    if ((loc = meta_loc(p, "u_layers_duotone_shadow")) >= 0) glUniform3fv(loc, 4, duo_sh);
    if ((loc = meta_loc(p, "u_layers_duotone_high")) >= 0) glUniform3fv(loc, 4, duo_hi);
    if ((loc = meta_loc(p, "u_layers_opacity")) >= 0) glUniform1fv(loc, 4, opac);
    if ((loc = meta_loc(p, "u_layers_inflate")) >= 0) glUniform1fv(loc, 4, inflates);
    if ((loc = meta_loc(p, "u_nlayers")) >= 0) glUniform1f(loc, (float)nl);
    if ((loc = meta_loc(p, "u_parallax_enabled")) >= 0)
        glUniform1f(loc, (float)in->spec->parallax_enabled);
    glBindFramebuffer(GL_FRAMEBUFFER, in->target_fbo);
    glViewport(0, 0, in->buf_w, in->buf_h);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    return 1;
}
