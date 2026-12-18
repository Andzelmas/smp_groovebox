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
                           size_t target_size, const void *like,
                           size_t like_size, size_t *out_size) {
    (void)like;
    (void)like_size;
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
                          size_t target_size, const void *like,
                          size_t like_size, size_t *out_size) {
    (void)like;
    (void)like_size;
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
                                size_t target_size, const void *like,
                                size_t like_size, size_t *out_size) {
    (void)like;
    (void)like_size;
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
                                  size_t target_size, const void *like,
                                  size_t like_size, size_t *out_size) {
    (void)like;
    (void)like_size;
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

// NOTES: target is the clip, the image the notes a step touched, sorted by
// id - present 0 for one the clip did not hold
typedef struct {
    uint32_t id;
    uint32_t start;
    uint32_t length;
    uint16_t kind;
    uint16_t number;
    int32_t value;
    uint16_t lane;
    uint16_t present;
} UNDO_NOTE;
_Static_assert(sizeof(UNDO_NOTE) == 24, "images are compared byte for byte");

static UNDO_NOTE note_image(const SEQ_EVENT *ev) {
    return (UNDO_NOTE){
        .id = ev->id,
        .start = ev->start,
        .length = ev->length,
        .kind = ev->kind,
        .number = ev->number,
        .value = ev->value,
        .lane = ev->lane,
        .present = 1,
    };
}

static SEQ_EVENT note_event(const UNDO_NOTE *note) {
    return (SEQ_EVENT){
        .id = note->id,
        .start = note->start,
        .length = note->length,
        .kind = note->kind,
        .number = note->number,
        .value = note->value,
        .lane = note->lane,
    };
}

static int note_id_cmp(const void *key, const void *note) {
    uint32_t a = *(const uint32_t *)key;
    uint32_t b = ((const UNDO_NOTE *)note)->id;
    return (a > b) - (a < b);
}

// image as notes with rising ids. false when it is not one
static bool notes_image_read(const void *image, size_t size,
                             size_t *out_count) {
    if (!image || size == 0 || size % sizeof(UNDO_NOTE) != 0)
        return false;
    const UNDO_NOTE *notes = image;
    size_t count = size / sizeof(UNDO_NOTE);
    for (size_t i = 0; i < count; i++)
        if (notes[i].id == 0 || notes[i].present > 1 ||
            (i > 0 && notes[i].id <= notes[i - 1].id))
            return false;
    *out_count = count;
    return true;
}

// the target's clip_id, -1 when it is gone
static int notes_clip(const UNDO_MODULES *m, const void *target, size_t size) {
    UNDO_OWNER owner;
    if (size != sizeof(owner))
        return -1;
    memcpy(&owner, target, sizeof(owner));
    if (owner.tag != m->seq_clip_tag || owner.uid == 0 ||
        owner.uid > UINT32_MAX)
        return -1;
    return seq_clip_find_uid(m->seq, (uint32_t)owner.uid);
}

// fn gets each event of the clip that like's count notes name, with its note
static void notes_each(SEQUENCER *seq, int clip, const UNDO_NOTE *like,
                       size_t count,
                       void (*fn)(void *arg, size_t at, const SEQ_EVENT *ev),
                       void *arg) {
    SEQ_EVENTS_ITER it;
    seq_events_iter_init(seq, clip, 0, UINT32_MAX, SEQ_KINDS_ALL, &it);
    for (const SEQ_EVENT *ev; (ev = seq_events_iter_next(&it));) {
        const UNDO_NOTE *at =
            bsearch(&ev->id, like, count, sizeof(UNDO_NOTE), note_id_cmp);
        if (at)
            fn(arg, (size_t)(at - like), ev);
    }
}

static void note_take(void *arg, size_t at, const SEQ_EVENT *ev) {
    ((UNDO_NOTE *)arg)[at] = note_image(ev);
}

static void note_held(void *arg, size_t at, const SEQ_EVENT *ev) {
    (void)ev;
    ((bool *)arg)[at] = true;
}

static void *notes_capture(void *user_data, const void *target,
                           size_t target_size, const void *like,
                           size_t like_size, size_t *out_size) {
    const UNDO_MODULES *m = &((APP_UNDO *)user_data)->modules;
    size_t count;
    int clip = notes_clip(m, target, target_size);
    if (clip < 0 || !notes_image_read(like, like_size, &count))
        return NULL;
    const UNDO_NOTE *want = like;
    UNDO_NOTE *now = malloc(like_size);
    if (!now)
        return NULL;
    for (size_t i = 0; i < count; i++)
        now[i] = (UNDO_NOTE){.id = want[i].id};
    notes_each(m->seq, clip, want, count, note_take, now);
    *out_size = like_size;
    return now;
}

// one batch: what the image lacks goes, what it has comes back with its id
static bool notes_restore(void *user_data, const void *target,
                          size_t target_size, const void *image, size_t size) {
    const UNDO_MODULES *m = &((APP_UNDO *)user_data)->modules;
    size_t count;
    int clip = notes_clip(m, target, target_size);
    if (clip < 0 || !notes_image_read(image, size, &count))
        return false;
    const UNDO_NOTE *want = image;
    bool *held = calloc(count, sizeof(*held));
    SEQ_EDIT *edits = malloc(sizeof(*edits) * count);
    bool ok = false;
    if (held && edits) {
        notes_each(m->seq, clip, want, count, note_held, held);
        size_t n = 0;
        for (size_t i = 0; i < count; i++) {
            if (want[i].present)
                edits[n++] = (SEQ_EDIT){
                    .op = held[i] ? SEQ_EDIT_SET : SEQ_EDIT_INSERT,
                    .event = note_event(&want[i]),
                };
            else if (held[i])
                edits[n++] = (SEQ_EDIT){.op = SEQ_EDIT_REMOVE,
                                        .event = {.id = want[i].id}};
        }
        ok = n == 0 ||
             seq_events_edit(m->seq, clip, edits, n, false) == SEQ_EVENTS_OK;
    }
    free(held);
    free(edits);
    return ok;
}

// both images' notes, the older's where both name one
static void *notes_merge(void *user_data, const void *older,
                         size_t older_size, const void *newer,
                         size_t newer_size, size_t *out_size) {
    (void)user_data;
    size_t a_count;
    size_t b_count;
    if (!notes_image_read(older, older_size, &a_count) ||
        !notes_image_read(newer, newer_size, &b_count) ||
        a_count > SIZE_MAX / sizeof(UNDO_NOTE) - b_count)
        return NULL;
    const UNDO_NOTE *a = older;
    const UNDO_NOTE *b = newer;
    UNDO_NOTE *out = malloc(sizeof(UNDO_NOTE) * (a_count + b_count));
    if (!out)
        return NULL;
    size_t i = 0;
    size_t j = 0;
    size_t n = 0;
    while (i < a_count || j < b_count) {
        if (j == b_count || (i < a_count && a[i].id <= b[j].id)) {
            if (j < b_count && a[i].id == b[j].id)
                j++;
            out[n++] = a[i++];
        } else {
            out[n++] = b[j++];
        }
    }
    if (n < a_count + b_count) {
        UNDO_NOTE *fit = realloc(out, sizeof(UNDO_NOTE) * n);
        if (fit)
            out = fit;
    }
    *out_size = sizeof(UNDO_NOTE) * n;
    return out;
}

static const HISTORY_KIND notes_kind = {
    .capture = notes_capture,
    .restore = notes_restore,
    .merge = notes_merge,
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

void app_undo_begin(APP_UNDO *undo, const char *label, bool join) {
    if (undo)
        history_begin(undo->history, label, join);
}

void app_undo_end(APP_UNDO *undo) {
    if (undo)
        history_end(undo->history);
}

void app_undo_cut(APP_UNDO *undo) {
    if (undo)
        history_cut(undo->history);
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
    if (history_record(undo->history, kind, target, size, NULL, 0) != 0)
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

void app_undo_notes(APP_UNDO *undo, uint32_t clip_uid,
                    const SEQ_TOUCHED *touched, size_t count) {
    if (!undo || !touched || count == 0)
        return;
    UNDO_NOTE *image = count <= SIZE_MAX / sizeof(UNDO_NOTE)
                           ? malloc(sizeof(UNDO_NOTE) * count)
                           : NULL;
    if (image) {
        for (size_t i = 0; i < count; i++)
            image[i] = touched[i].absent
                           ? (UNDO_NOTE){.id = touched[i].was.id}
                           : note_image(&touched[i].was);
        UNDO_OWNER owner = {undo->modules.seq_clip_tag, clip_uid};
        if (history_record(undo->history, &notes_kind, &owner, sizeof(owner),
                           image, sizeof(UNDO_NOTE) * count) == 0) {
            free(image);
            return;
        }
    }
    free(image);
    log_append_logfile("undo: notes could not be recorded\n");
}
