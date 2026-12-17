#include "app_undo.h"
#include "util_funcs/log_funcs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct _app_undo {
    UNDO_MODULES modules;
    HISTORY *history;
    char labels[2][HISTORY_LABEL_MAX + 8];
};

static void *image_copy(const void *bytes, size_t size, size_t *out_size) {
    void *image = malloc(size);
    if (!image)
        return NULL;
    memcpy(image, bytes, size);
    *out_size = size;
    return image;
}

// fn gets each owner of params in turn, a true from it stops the walk
static bool owners_each(const APP_UNDO *undo,
                        bool (*fn)(void *arg, UNDO_OWNER owner,
                                   PRM_CONTAIN *params),
                        void *arg) {
    const UNDO_MODULES *m = &undo->modules;
    if (fn(arg, m->trk, transport_param_container(m->transport)))
        return true;
    size_t osc_count = synth_return_osc_num(m->synth);
    for (unsigned int i = 0; i < osc_count; i++) {
        void *osc = synth_osc_return(m->synth, i);
        UNDO_OWNER owner = {m->synth_osc_tag, synth_osc_uid(osc)};
        if (osc && fn(arg, owner, synth_osc_param_container(osc)))
            return true;
    }
    void *plug;
    for (unsigned int i = 0; (plug = plug_plugin_return(m->lv2, i)); i++) {
        UNDO_OWNER owner = {m->lv2_tag, plug_plugin_uid(plug)};
        if (fn(arg, owner, plug_plugin_param_container(plug)))
            return true;
    }
    for (unsigned int i = 0; (plug = clap_plug_plugin_return(m->clap, i));
         i++) {
        UNDO_OWNER owner = {m->clap_tag, clap_plug_plugin_uid(plug)};
        if (fn(arg, owner, clap_plug_plugin_param_container(plug)))
            return true;
    }
    for (unsigned int t = 0; t < seq_track_slots(m->seq); t++) {
        uint32_t uid = seq_track_uid(m->seq, (int)t);
        UNDO_OWNER owner = {m->seq_track_tag, uid};
        if (uid != 0 && fn(arg, owner, seq_track_params(m->seq, (int)t)))
            return true;
    }
    for (unsigned int c = 0; c < seq_clip_slots(m->seq); c++) {
        uint32_t uid = seq_clip_uid(m->seq, (int)c);
        UNDO_OWNER owner = {m->seq_clip_tag, uid};
        if (uid != 0 && fn(arg, owner, seq_clip_params(m->seq, (int)c)))
            return true;
    }
    return false;
}

typedef struct {
    UNDO_OWNER owner;
    PRM_CONTAIN *params;
} OWNER_MATCH;

static bool match_params(void *arg, UNDO_OWNER owner, PRM_CONTAIN *params) {
    OWNER_MATCH *match = arg;
    if (params != match->params)
        return false;
    match->owner = owner;
    return true;
}

// owner's params through its kind's own lookup, NULL when it is gone
static PRM_CONTAIN *owner_params(const UNDO_MODULES *m, UNDO_OWNER owner) {
    if (owner.tag == m->trk.tag && owner.uid == m->trk.uid)
        return transport_param_container(m->transport);
    if (owner.uid > UINT32_MAX)
        return NULL;
    uint32_t uid = (uint32_t)owner.uid;
    void *plug;
    if (owner.tag == m->seq_track_tag) {
        int track = seq_track_find_uid(m->seq, uid);
        return track >= 0 ? seq_track_params(m->seq, track) : NULL;
    } else if (owner.tag == m->seq_clip_tag) {
        int clip = seq_clip_find_uid(m->seq, uid);
        return clip >= 0 ? seq_clip_params(m->seq, clip) : NULL;
    } else if (owner.tag == m->lv2_tag) {
        for (unsigned int i = 0; (plug = plug_plugin_return(m->lv2, i)); i++)
            if (plug_plugin_uid(plug) == uid)
                return plug_plugin_param_container(plug);
    } else if (owner.tag == m->clap_tag) {
        for (unsigned int i = 0; (plug = clap_plug_plugin_return(m->clap, i));
             i++)
            if (clap_plug_plugin_uid(plug) == uid)
                return clap_plug_plugin_param_container(plug);
    } else if (owner.tag == m->synth_osc_tag) {
        size_t count = synth_return_osc_num(m->synth);
        for (unsigned int i = 0; i < count; i++) {
            void *osc = synth_osc_return(m->synth, i);
            if (osc && synth_osc_uid(osc) == uid)
                return synth_osc_param_container(osc);
        }
    }
    return NULL;
}

// PARAM VALUE: target is the owner and the param's key with its NUL, the
// image its raw value
static bool param_target_read(const APP_UNDO *undo, const void *target,
                              size_t size, PRM_CONTAIN **out_params,
                              int *out_val_id) {
    if (size <= sizeof(UNDO_OWNER) || ((const char *)target)[size - 1] != '\0')
        return false;
    UNDO_OWNER owner;
    memcpy(&owner, target, sizeof(owner));
    PRM_CONTAIN *params = owner_params(&undo->modules, owner);
    if (!params)
        return false;
    *out_params = params;
    *out_val_id =
        param_find_key(params, (const char *)target + sizeof(UNDO_OWNER));
    return *out_val_id >= 0;
}

static void *param_capture(void *user_data, const void *target,
                           size_t target_size, size_t *out_size) {
    PRM_CONTAIN *params;
    int val_id;
    if (!param_target_read(user_data, target, target_size, &params, &val_id))
        return NULL;
    PARAM_T value = param_get_raw_value(params, val_id);
    return image_copy(&value, sizeof(value), out_size);
}

static bool param_restore(void *user_data, const void *target,
                          size_t target_size, const void *image, size_t size) {
    PRM_CONTAIN *params;
    int val_id;
    PARAM_T value;
    if (size != sizeof(value) ||
        !param_target_read(user_data, target, target_size, &params, &val_id))
        return false;
    memcpy(&value, image, sizeof(value));
    return param_set_value(params, val_id, value, NULL, Operation_SetValue) ==
           0;
}

static const HISTORY_KIND param_kind = {
    .capture = param_capture,
    .restore = param_restore,
    .coalesce = true,
};

// NAME: target is the owner, the image its name with the NUL, "" for the
// default one
static void *name_capture(void *user_data, const void *target,
                          size_t target_size, size_t *out_size) {
    const UNDO_MODULES *m = &((APP_UNDO *)user_data)->modules;
    UNDO_OWNER owner;
    if (target_size != sizeof(owner))
        return NULL;
    memcpy(&owner, target, sizeof(owner));
    const char *name = NULL;
    if (owner.tag == m->seq_track_tag) {
        int track = seq_track_find_uid(m->seq, (uint32_t)owner.uid);
        if (track < 0)
            return NULL;
        name = seq_track_named(m->seq, track) ? seq_track_name(m->seq, track)
                                               : "";
    } else if (owner.tag == m->seq_clip_tag) {
        int clip = seq_clip_find_uid(m->seq, (uint32_t)owner.uid);
        if (clip < 0)
            return NULL;
        name = seq_clip_named(m->seq, clip) ? seq_clip_name(m->seq, clip) : "";
    }
    if (!name)
        return NULL;
    return image_copy(name, strlen(name) + 1, out_size);
}

static bool name_restore(void *user_data, const void *target,
                         size_t target_size, const void *image, size_t size) {
    const UNDO_MODULES *m = &((APP_UNDO *)user_data)->modules;
    UNDO_OWNER owner;
    const char *name = image;
    if (target_size != sizeof(owner) || size == 0 || name[size - 1] != '\0')
        return false;
    memcpy(&owner, target, sizeof(owner));
    int res = -1;
    if (owner.tag == m->seq_track_tag) {
        int track = seq_track_find_uid(m->seq, (uint32_t)owner.uid);
        if (track >= 0)
            res = seq_track_rename(m->seq, track, name);
    } else if (owner.tag == m->seq_clip_tag) {
        int clip = seq_clip_find_uid(m->seq, (uint32_t)owner.uid);
        if (clip >= 0)
            res = seq_clip_rename(m->seq, clip, name);
    }
    if (res != 0)
        return false;
    if (m->renamed)
        m->renamed(m->arg, owner);
    return true;
}

static const HISTORY_KIND name_kind = {
    .capture = name_capture,
    .restore = name_restore,
};

// LINKS: target is the pair of port keys, the image 1 when they are linked
typedef struct {
    uint64_t a;
    uint64_t b;
} LINK_PAIR;

static bool link_target_read(const void *target, size_t size,
                             LINK_PAIR *out) {
    if (size != sizeof(*out))
        return false;
    memcpy(out, target, sizeof(*out));
    return true;
}

static void *link_image(bool linked, size_t *out_size) {
    unsigned char byte = linked ? 1 : 0;
    return image_copy(&byte, 1, out_size);
}

static bool link_want(const void *image, size_t size, bool *out) {
    if (size != 1)
        return false;
    *out = *(const unsigned char *)image != 0;
    return true;
}

static void *graph_link_capture(void *user_data, const void *target,
                                size_t target_size, size_t *out_size) {
    GRAPH *graph = ((APP_UNDO *)user_data)->modules.graph;
    LINK_PAIR pair;
    GraphPortInfo info;
    if (!link_target_read(target, target_size, &pair) ||
        !graph_port_by_key(graph, pair.a, &info) ||
        !graph_port_by_key(graph, pair.b, &info))
        return NULL;
    return link_image(graph_port_keys_connected(graph, pair.a, pair.b),
                      out_size);
}

static bool graph_link_restore(void *user_data, const void *target,
                               size_t target_size, const void *image,
                               size_t size) {
    GRAPH *graph = ((APP_UNDO *)user_data)->modules.graph;
    LINK_PAIR pair;
    bool want;
    if (!link_target_read(target, target_size, &pair) ||
        !link_want(image, size, &want))
        return false;
    if (graph_port_keys_connected(graph, pair.a, pair.b) == want)
        return true;
    return (want ? graph_connect_keys(graph, pair.a, pair.b)
                 : graph_disconnect_keys(graph, pair.a, pair.b)) == 0;
}

static const HISTORY_KIND graph_link_kind = {
    .capture = graph_link_capture,
    .restore = graph_link_restore,
};

static void *backend_link_capture(void *user_data, const void *target,
                                  size_t target_size, size_t *out_size) {
    AUDIO_BACKEND *backend = ((APP_UNDO *)user_data)->modules.backend;
    LINK_PAIR pair;
    BackendPortInfo info;
    if (!link_target_read(target, target_size, &pair) ||
        !audio_backend_port_by_key(backend, pair.a, &info) ||
        !audio_backend_port_by_key(backend, pair.b, &info))
        return NULL;
    return link_image(
        audio_backend_port_keys_connected(backend, pair.a, pair.b), out_size);
}

static bool backend_link_restore(void *user_data, const void *target,
                                 size_t target_size, const void *image,
                                 size_t size) {
    AUDIO_BACKEND *backend = ((APP_UNDO *)user_data)->modules.backend;
    LINK_PAIR pair;
    bool want;
    if (!link_target_read(target, target_size, &pair) ||
        !link_want(image, size, &want))
        return false;
    if (audio_backend_port_keys_connected(backend, pair.a, pair.b) == want)
        return true;
    return (want ? audio_backend_connect_keys(backend, pair.a, pair.b)
                 : audio_backend_disconnect_keys(backend, pair.a, pair.b)) ==
           0;
}

static const HISTORY_KIND backend_link_kind = {
    .capture = backend_link_capture,
    .restore = backend_link_restore,
};

APP_UNDO *app_undo_init(const UNDO_MODULES *modules, size_t budget) {
    if (!modules)
        return NULL;
    APP_UNDO *undo = calloc(1, sizeof(*undo));
    if (!undo)
        return NULL;
    undo->modules = *modules;
    undo->history = history_init(budget, undo);
    if (!undo->history) {
        free(undo);
        return NULL;
    }
    return undo;
}

void app_undo_clean(APP_UNDO *undo) {
    if (!undo)
        return;
    history_clean(undo->history);
    free(undo);
}

void app_undo_begin(APP_UNDO *undo, const char *label) {
    if (undo)
        history_begin(undo->history, label);
}

void app_undo_end(APP_UNDO *undo) {
    if (undo)
        history_end(undo->history);
}

void app_undo_clear(APP_UNDO *undo) {
    if (undo)
        history_clear(undo->history);
}

HistoryApply app_undo_apply(APP_UNDO *undo, bool redo) {
    if (!undo)
        return HISTORY_NONE;
    return redo ? history_redo(undo->history) : history_undo(undo->history);
}

bool app_undo_can(const APP_UNDO *undo, bool redo) {
    return undo && history_label(undo->history, redo);
}

const char *app_undo_label(APP_UNDO *undo, bool redo) {
    if (!undo)
        return NULL;
    const char *verb = redo ? "Redo" : "Undo";
    const char *step = history_label(undo->history, redo);
    char *out = undo->labels[redo ? 1 : 0];
    if (step && step[0] != '\0')
        snprintf(out, sizeof(undo->labels[0]), "%s %s", verb, step);
    else
        snprintf(out, sizeof(undo->labels[0]), "%s", verb);
    return out;
}

uint64_t app_undo_generation(const APP_UNDO *undo) {
    return undo ? history_generation(undo->history) : 0;
}

static void undo_record(APP_UNDO *undo, const HISTORY_KIND *kind,
                        const void *target, size_t size, const char *what) {
    if (history_record(undo->history, kind, target, size) != 0)
        log_append_logfile("undo: %s could not be recorded\n", what);
}

void app_undo_param(APP_UNDO *undo, PRM_CONTAIN *container, int val_id) {
    if (!undo || !param_is_kept(container, val_id))
        return;
    // nothing maps a container to its owner, so this walks the owners; an
    // owner key kept in the container would make it constant
    OWNER_MATCH match = {.params = container};
    if (!owners_each(undo, match_params, &match))
        return;
    const char *key = param_get_key(container, val_id);
    size_t key_size = strlen(key) + 1;
    size_t size = sizeof(UNDO_OWNER) + key_size;
    unsigned char *target = malloc(size);
    if (!target) {
        log_append_logfile("undo: a param value could not be recorded\n");
        return;
    }
    memcpy(target, &match.owner, sizeof(UNDO_OWNER));
    memcpy(target + sizeof(UNDO_OWNER), key, key_size);
    undo_record(undo, &param_kind, target, size, "a param value");
    free(target);
}

void app_undo_name(APP_UNDO *undo, UNDO_OWNER owner) {
    if (undo)
        undo_record(undo, &name_kind, &owner, sizeof(owner), "a name");
}

void app_undo_graph_link(APP_UNDO *undo, uint64_t key_a, uint64_t key_b) {
    LINK_PAIR pair = {key_a, key_b};
    if (undo)
        undo_record(undo, &graph_link_kind, &pair, sizeof(pair), "a link");
}

void app_undo_backend_link(APP_UNDO *undo, uint64_t key_a, uint64_t key_b) {
    LINK_PAIR pair = {key_a, key_b};
    if (undo)
        undo_record(undo, &backend_link_kind, &pair, sizeof(pair), "a link");
}
