#include "app_undo.h"
#include "util_funcs/log_funcs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// how long a plugin's state waits for the graph, over two cycles of 2048
#define UNDO_CYCLES_WAIT_MS 100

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

// what a restore calls of the two plugin modules
typedef struct {
    uint32_t (*num)(void *plug);
    const char *(*name)(void *plug);
    // the URI or the CLAP id
    const char *(*identity)(void *plug);
    PRM_CONTAIN *(*params)(void *plug);
    int (*state_get)(void *plug, void **data, size_t *size);
    int (*state_set)(void *plug, const void *data, size_t size);
    uint32_t (*load)(void *item, uint32_t uid, uint32_t num,
                     unsigned int place);
    int (*remove)(void *plug);
} PLUGIN_OPS;

static const PLUGIN_OPS lv2_ops = {
    .num = plug_plugin_num,
    .name = plug_plugin_name,
    .identity = plug_plugin_uri,
    .params = plug_plugin_param_container,
    .state_get = plug_plugin_state_get,
    .state_set = plug_plugin_state_set,
    .load = plug_load_and_activate,
    .remove = plug_stop_and_remove_plug,
};

static const PLUGIN_OPS clap_ops = {
    .num = clap_plug_plugin_num,
    .name = clap_plug_plugin_name,
    .identity = clap_plug_plugin_id,
    .params = clap_plug_plugin_param_container,
    .state_get = clap_plug_state_get,
    .state_set = clap_plug_state_set,
    .load = clap_plug_load_and_activate,
    .remove = clap_plug_plug_stop_and_clean,
};

// NULL for an owner that is no plugin
static const PLUGIN_OPS *plugin_ops(const UNDO_MODULES *m, uint64_t tag) {
    if (tag == m->lv2_tag)
        return &lv2_ops;
    return tag == m->clap_tag ? &clap_ops : NULL;
}

// the plugin owner names, NULL when it is gone or owner is no plugin
static void *plugin_find(const UNDO_MODULES *m, UNDO_OWNER owner) {
    if (owner.tag == m->lv2_tag)
        return plug_plugin_find_uid(m->lv2, (uint32_t)owner.uid);
    if (owner.tag == m->clap_tag)
        return clap_plug_plugin_find_uid(m->clap, (uint32_t)owner.uid);
    return NULL;
}

// owner's params through its kind's own lookup, NULL when it is gone
static PRM_CONTAIN *owner_params(const UNDO_MODULES *m, UNDO_OWNER owner) {
    if (owner.tag == m->trk.tag && owner.uid == m->trk.uid)
        return transport_param_container(m->transport);
    if (owner.uid > UINT32_MAX)
        return NULL;
    uint32_t uid = (uint32_t)owner.uid;
    void *plug = plugin_find(m, owner);
    if (plug)
        return plugin_ops(m, owner.tag)->params(plug);
    if (owner.tag == m->seq_track_tag) {
        int track = seq_track_find_uid(m->seq, uid);
        return track >= 0 ? seq_track_params(m->seq, track) : NULL;
    } else if (owner.tag == m->seq_clip_tag) {
        int clip = seq_clip_find_uid(m->seq, uid);
        return clip >= 0 ? seq_clip_params(m->seq, clip) : NULL;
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

// NOTES: target is the clip, the image the events a step touched, notes and
// controller points, sorted by id - present 0 for one the clip did not hold
typedef struct {
    uint32_t id;
    uint32_t start;
    uint32_t length;
    uint16_t kind;
    uint16_t number;
    float value;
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
    seq_events_iter_init(seq, clip, 0, UINT32_MAX, SEQ_KINDS_ALL,
                         SEQ_NUMBER_ANY, &it);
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

// an image written field by field, so it has no padding
typedef struct {
    unsigned char *bytes;
    size_t size;
    size_t cap;
    bool failed;
} IMAGE_W;

static void w_put(IMAGE_W *w, const void *src, size_t n) {
    if (w->failed)
        return;
    if (n > w->cap - w->size) {
        size_t cap = w->cap ? w->cap : 64;
        while (n > cap - w->size && cap <= SIZE_MAX / 2)
            cap *= 2;
        unsigned char *grown =
            n <= cap - w->size ? realloc(w->bytes, cap) : NULL;
        if (!grown) {
            w->failed = true;
            return;
        }
        w->bytes = grown;
        w->cap = cap;
    }
    memcpy(w->bytes + w->size, src, n);
    w->size += n;
}

static void w_u8(IMAGE_W *w, uint8_t v) { w_put(w, &v, sizeof(v)); }
static void w_u32(IMAGE_W *w, uint32_t v) { w_put(w, &v, sizeof(v)); }
static void w_u64(IMAGE_W *w, uint64_t v) { w_put(w, &v, sizeof(v)); }
static void w_str(IMAGE_W *w, const char *s) { w_put(w, s, strlen(s) + 1); }

// room for a count w_count_set fills in once it is known: its offset
static size_t w_count_at(IMAGE_W *w) {
    size_t at = w->size;
    w_u32(w, 0);
    return at;
}

static void w_count_set(IMAGE_W *w, size_t at, uint32_t count) {
    if (!w->failed)
        memcpy(w->bytes + at, &count, sizeof(count));
}

// the image, NULL when a write failed
static void *w_done(IMAGE_W *w, size_t *out_size) {
    if (w->failed || w->size == 0) {
        free(w->bytes);
        return NULL;
    }
    unsigned char *fit = realloc(w->bytes, w->size);
    *out_size = w->size;
    return fit ? fit : w->bytes;
}

// reads an image, failed once a read went past it
typedef struct {
    const unsigned char *at;
    size_t left;
    bool failed;
} IMAGE_R;

static void r_get(IMAGE_R *r, void *dst, size_t n) {
    if (r->failed || n > r->left) {
        r->failed = true;
        memset(dst, 0, n);
        return;
    }
    memcpy(dst, r->at, n);
    r->at += n;
    r->left -= n;
}

static uint8_t r_u8(IMAGE_R *r) {
    uint8_t v;
    r_get(r, &v, sizeof(v));
    return v;
}

static uint32_t r_u32(IMAGE_R *r) {
    uint32_t v;
    r_get(r, &v, sizeof(v));
    return v;
}

static uint64_t r_u64(IMAGE_R *r) {
    uint64_t v;
    r_get(r, &v, sizeof(v));
    return v;
}

// the next n bytes where they are, NULL past the image
static const void *r_bytes(IMAGE_R *r, uint64_t n) {
    if (r->failed || n > r->left) {
        r->failed = true;
        return NULL;
    }
    const void *bytes = r->at;
    r->at += n;
    r->left -= (size_t)n;
    return bytes;
}

// a string with its NUL, NULL past the image
static const char *r_str(IMAGE_R *r) {
    const unsigned char *nul = r->failed ? NULL : memchr(r->at, '\0', r->left);
    if (!nul) {
        r->failed = true;
        return NULL;
    }
    return r_bytes(r, (uint64_t)(nul - r->at) + 1);
}

// EXISTENCE: target is the owner, a track, a clip or a plugin. The image is a
// byte, EXIST_ABSENT, or EXIST_PRESENT and the item:
//   track:  place, item, clip count and per clip its uid and item, edges
//   clip:   its track's uid, place, item
//   plugin: place, num, its URI or CLAP id, what PLUGIN STATE holds, edges
//   item:   num, named and the name when it is, params; a clip's notes count
//           and notes
//   params: the kept ones' count and per param its key and raw value
//   edges:  their count and per edge the key of the owner's port and of its
//           peer
// Counts, places, nums and uids are uint32_t
enum { EXIST_ABSENT = 0, EXIST_PRESENT };

static bool exist_target_read(const UNDO_MODULES *m, const void *target,
                              size_t size, UNDO_OWNER *out) {
    if (size != sizeof(*out))
        return false;
    memcpy(out, target, sizeof(*out));
    return (out->tag == m->seq_track_tag || out->tag == m->seq_clip_tag ||
            plugin_ops(m, out->tag)) &&
           out->uid != 0 && out->uid <= UINT32_MAX;
}

static void exist_params_write(IMAGE_W *w, PRM_CONTAIN *params) {
    size_t at = w_count_at(w);
    uint32_t count = 0;
    unsigned int total = param_return_num_params(params, 0);
    for (unsigned int i = 0; i < total; i++) {
        if (!param_is_kept(params, (int)i))
            continue;
        PARAM_T value = param_get_raw_value(params, (int)i);
        w_str(w, param_get_key(params, (int)i));
        w_put(w, &value, sizeof(value));
        count++;
    }
    w_count_set(w, at, count);
}

// false on a failed set or a bad image
static bool exist_params_read(IMAGE_R *r, PRM_CONTAIN *params) {
    uint32_t count = r_u32(r);
    for (uint32_t i = 0; i < count && !r->failed; i++) {
        const char *key = r_str(r);
        PARAM_T value;
        r_get(r, &value, sizeof(value));
        int val_id = r->failed ? -1 : param_find_key(params, key);
        if (val_id >= 0 && param_set_value(params, val_id, value, NULL,
                                           Operation_SetValue) != 0)
            return false;
    }
    return !r->failed;
}

static void exist_item_write(IMAGE_W *w, uint32_t num, bool named,
                             const char *name, PRM_CONTAIN *params) {
    w_u32(w, num);
    w_u8(w, named ? 1 : 0);
    if (named)
        w_str(w, name);
    exist_params_write(w, params);
}

typedef struct {
    uint32_t num;
    // NULL for the default name
    const char *name;
} EXIST_ITEM;

static EXIST_ITEM exist_item_read(IMAGE_R *r) {
    EXIST_ITEM item = {.num = r_u32(r)};
    uint8_t named = r_u8(r);
    if (named > 1)
        r->failed = true;
    else if (named)
        item.name = r_str(r);
    return item;
}

static void exist_clip_write(IMAGE_W *w, SEQUENCER *seq, int clip) {
    exist_item_write(w, seq_clip_num(seq, clip), seq_clip_named(seq, clip),
                     seq_clip_name(seq, clip), seq_clip_params(seq, clip));
    size_t at = w_count_at(w);
    uint32_t count = 0;
    SEQ_EVENTS_ITER it;
    seq_events_iter_init(seq, clip, 0, UINT32_MAX, SEQ_KINDS_ALL,
                         SEQ_NUMBER_ANY, &it);
    for (const SEQ_EVENT *ev; (ev = seq_events_iter_next(&it)); count++) {
        UNDO_NOTE note = note_image(ev);
        w_put(w, &note, sizeof(note));
    }
    w_count_set(w, at, count);
}

// the notes back with their ids. false on failure or a bad image
static bool exist_notes_read(IMAGE_R *r, SEQUENCER *seq, int clip) {
    uint32_t count = r_u32(r);
    if (r->failed || count > r->left / sizeof(UNDO_NOTE)) {
        r->failed = true;
        return false;
    }
    if (count == 0)
        return true;
    SEQ_EDIT *edits = malloc(sizeof(*edits) * count);
    if (!edits)
        return false;
    for (uint32_t i = 0; i < count; i++) {
        UNDO_NOTE note;
        r_get(r, &note, sizeof(note));
        if (note.id == 0 || note.present != 1)
            r->failed = true;
        edits[i] =
            (SEQ_EDIT){.op = SEQ_EDIT_INSERT, .event = note_event(&note)};
    }
    bool ok = !r->failed &&
              seq_events_edit(seq, clip, edits, count, false) == SEQ_EVENTS_OK;
    free(edits);
    return ok;
}

// a clip of the image back with uid at place among the track's. Its clip_id,
// -1 on failure - nothing added then
static int exist_clip_read(IMAGE_R *r, SEQUENCER *seq, int track, uint32_t uid,
                           unsigned int place) {
    EXIST_ITEM item = exist_item_read(r);
    if (r->failed || uid == 0 ||
        seq_clip_add(seq, track, uid, item.num, place) != uid)
        return -1;
    int clip = seq_clip_find_uid(seq, uid);
    if ((item.name && seq_clip_rename(seq, clip, item.name) != 0) ||
        !exist_params_read(r, seq_clip_params(seq, clip)) ||
        !exist_notes_read(r, seq, clip)) {
        seq_clip_remove(seq, clip);
        return -1;
    }
    return clip;
}

static unsigned int track_place(SEQUENCER *seq, int track) {
    unsigned int place = 0;
    for (int at; (at = seq_track_at(seq, place)) >= 0 && at != track;)
        place++;
    return place;
}

static unsigned int clip_place(SEQUENCER *seq, int track, int clip) {
    unsigned int place = 0;
    for (int at; (at = seq_clip_at(seq, track, place)) >= 0 && at != clip;)
        place++;
    return place;
}

static void exist_edges_write(IMAGE_W *w, const UNDO_MODULES *m,
                              UNDO_OWNER owner) {
    size_t at = w_count_at(w);
    uint32_t count = 0;
    GraphPortInfo port;
    GraphPortInfo peer;
    for (size_t i = 0; graph_port_at(m->graph, GRAPH_PORT_LIST_ALL, i, &port);
         i++) {
        if (port.owner_tag != owner.tag || port.owner_uid != owner.uid)
            continue;
        for (size_t c = 0;
             graph_port_connection_at(m->graph, port.key, c, &peer); c++) {
            w_u64(w, port.key);
            w_u64(w, peer.key);
            count++;
        }
    }
    w_count_set(w, at, count);
}

// the edges of the owner called name, one that can not be connected is skipped
static void exist_edges_read(IMAGE_R *r, const UNDO_MODULES *m,
                             const char *name) {
    uint32_t edges = r_u32(r);
    for (uint32_t i = 0; !r->failed && i < edges; i++) {
        uint64_t key = r_u64(r);
        uint64_t peer = r_u64(r);
        if (!r->failed && graph_connect_keys(m->graph, key, peer) != 0)
            log_append_logfile("undo: an edge of %s could not be connected\n",
                               name);
    }
}

static unsigned int plugin_place(const UNDO_MODULES *m, uint64_t tag,
                                 const void *plug) {
    unsigned int place = 0;
    for (const void *at;
         (at = tag == m->lv2_tag ? plug_plugin_return(m->lv2, place)
                                 : clap_plug_plugin_return(m->clap, place)) &&
         at != plug;)
        place++;
    return place;
}

static void exist_track_write(IMAGE_W *w, const UNDO_MODULES *m, int track) {
    SEQUENCER *seq = m->seq;
    w_u32(w, track_place(seq, track));
    exist_item_write(w, seq_track_num(seq, track), seq_track_named(seq, track),
                     seq_track_name(seq, track), seq_track_params(seq, track));
    unsigned int clips = seq_clip_count(seq, track);
    w_u32(w, clips);
    for (unsigned int i = 0; i < clips; i++) {
        int clip = seq_clip_at(seq, track, i);
        w_u32(w, seq_clip_uid(seq, clip));
        exist_clip_write(w, seq, clip);
    }
    exist_edges_write(
        w, m, (UNDO_OWNER){m->seq_track_tag, seq_track_uid(seq, track)});
}

static void exist_restored(const UNDO_MODULES *m, uint64_t tag, uint32_t uid) {
    if (m->restored)
        m->restored(m->arg, (UNDO_OWNER){tag, uid});
}

// the track of the image back with uid, its clips and its edges. false on
// failure, nothing added then
static bool exist_track_read(IMAGE_R *r, const UNDO_MODULES *m, uint32_t uid) {
    SEQUENCER *seq = m->seq;
    unsigned int place = r_u32(r);
    EXIST_ITEM item = exist_item_read(r);
    if (r->failed || seq_track_add(seq, uid, item.num, place) != uid)
        return false;
    int track = seq_track_find_uid(seq, uid);
    bool ok = (!item.name || seq_track_rename(seq, track, item.name) == 0) &&
              exist_params_read(r, seq_track_params(seq, track));
    uint32_t clips = ok ? r_u32(r) : 0;
    for (uint32_t i = 0; ok && i < clips; i++)
        ok = exist_clip_read(r, seq, track, r_u32(r), SEQ_PLACE_END) >= 0;
    if (ok)
        exist_edges_read(r, m, seq_track_name(seq, track));
    if (!ok || r->failed || r->left != 0) {
        seq_track_remove(seq, track);
        return false;
    }
    exist_restored(m, m->seq_track_tag, uid);
    for (unsigned int i = 0; i < clips; i++)
        exist_restored(m, m->seq_clip_tag,
                       seq_clip_uid(seq, seq_clip_at(seq, track, i)));
    return true;
}

// PLUGIN STATE: target is the plugin. The image is a byte, PLUGIN_STATE and
// the size (uint64_t) and bytes of the state it saved, or PLUGIN_PARAMS and
// the params of one that saves none
enum { PLUGIN_PARAMS = 0, PLUGIN_STATE };

// until a cycle that started after the call ran through: the plugins have the
// params and the state they were last given then. The graph may not run any
// more - never waits for good
static void graph_cycle_wait(const GRAPH *graph) {
    const unsigned int from = graph_cycles(graph);
    const struct timespec ms = {.tv_sec = 0, .tv_nsec = 1000000};
    // the first to end may have started before
    for (int t = 0; t < UNDO_CYCLES_WAIT_MS && graph_cycles(graph) - from < 2;
         t++)
        nanosleep(&ms, NULL);
}

static void plugin_state_write(IMAGE_W *w, const UNDO_MODULES *m,
                               const PLUGIN_OPS *ops, void *plug) {
    graph_cycle_wait(m->graph);
    void *data = NULL;
    size_t size = 0;
    if (ops->state_get(plug, &data, &size) == 0) {
        w_u8(w, PLUGIN_STATE);
        w_u64(w, size);
        if (size > 0)
            w_put(w, data, size);
        free(data);
    } else {
        w_u8(w, PLUGIN_PARAMS);
        exist_params_write(w, ops->params(plug));
    }
}

// false when the plugin did not take it or on a bad image
static bool plugin_state_read(IMAGE_R *r, const PLUGIN_OPS *ops, void *plug) {
    uint8_t what = r_u8(r);
    if (what == PLUGIN_PARAMS)
        return exist_params_read(r, ops->params(plug));
    if (what != PLUGIN_STATE)
        r->failed = true;
    uint64_t size = r_u64(r);
    const void *data = r_bytes(r, size);
    return data && ops->state_set(plug, data, (size_t)size) == 0;
}

static void exist_plugin_write(IMAGE_W *w, const UNDO_MODULES *m,
                               UNDO_OWNER owner) {
    const PLUGIN_OPS *ops = plugin_ops(m, owner.tag);
    void *plug = plugin_find(m, owner);
    w_u32(w, plugin_place(m, owner.tag, plug));
    w_u32(w, ops->num(plug));
    w_str(w, ops->identity(plug));
    plugin_state_write(w, m, ops, plug);
    exist_edges_write(w, m, owner);
}

// the plugin of the image loaded again as owner, its state and its edges. As
// in a song, one that does not take its state stays. false on failure, nothing
// added then
static bool exist_plugin_read(IMAGE_R *r, const UNDO_MODULES *m,
                              UNDO_OWNER owner) {
    const PLUGIN_OPS *ops = plugin_ops(m, owner.tag);
    unsigned int place = r_u32(r);
    uint32_t num = r_u32(r);
    const char *identity = r_str(r);
    if (!identity)
        return false;
    void *item = ops == &lv2_ops
                     ? plug_plugin_list_item_by_uri(m->lv2, identity)
                     : clap_plug_plugin_list_item_by_id(m->clap, identity);
    if (!item || ops->load(item, (uint32_t)owner.uid, num, place) == 0) {
        log_append_logfile("undo: plugin %s could not be loaded\n", identity);
        return false;
    }
    void *plug = plugin_find(m, owner);
    if (!plugin_state_read(r, ops, plug) && !r->failed)
        log_append_logfile("undo: the state of %s did not load, it is at its "
                           "defaults\n",
                           ops->name(plug));
    exist_edges_read(r, m, ops->name(plug));
    if (r->failed || r->left != 0) {
        ops->remove(plug);
        return false;
    }
    exist_restored(m, owner.tag, (uint32_t)owner.uid);
    return true;
}

static bool exist_present(const UNDO_MODULES *m, UNDO_OWNER owner) {
    if (owner.tag == m->seq_track_tag)
        return seq_track_find_uid(m->seq, (uint32_t)owner.uid) >= 0;
    if (owner.tag == m->seq_clip_tag)
        return seq_clip_find_uid(m->seq, (uint32_t)owner.uid) >= 0;
    return plugin_find(m, owner) != NULL;
}

static bool exist_remove(const UNDO_MODULES *m, UNDO_OWNER owner) {
    uint32_t uid = (uint32_t)owner.uid;
    if (owner.tag == m->seq_track_tag)
        return seq_track_remove(m->seq, seq_track_find_uid(m->seq, uid)) == 0;
    if (owner.tag == m->seq_clip_tag)
        return seq_clip_remove(m->seq, seq_clip_find_uid(m->seq, uid)) == 0;
    return plugin_ops(m, owner.tag)->remove(plugin_find(m, owner)) == 0;
}

static void *exist_capture(void *user_data, const void *target,
                           size_t target_size, const void *like,
                           size_t like_size, size_t *out_size) {
    (void)like;
    (void)like_size;
    const UNDO_MODULES *m = &((APP_UNDO *)user_data)->modules;
    UNDO_OWNER owner;
    if (!exist_target_read(m, target, target_size, &owner))
        return NULL;
    SEQUENCER *seq = m->seq;
    uint32_t uid = (uint32_t)owner.uid;
    IMAGE_W w = {0};
    bool present = exist_present(m, owner);
    w_u8(&w, present ? EXIST_PRESENT : EXIST_ABSENT);
    if (present && owner.tag == m->seq_track_tag) {
        exist_track_write(&w, m, seq_track_find_uid(seq, uid));
    } else if (present && owner.tag == m->seq_clip_tag) {
        int clip = seq_clip_find_uid(seq, uid);
        uint32_t track_uid = seq_clip_track_uid(seq, clip);
        w_u32(&w, track_uid);
        w_u32(&w, clip_place(seq, seq_track_find_uid(seq, track_uid), clip));
        exist_clip_write(&w, seq, clip);
    } else if (present) {
        exist_plugin_write(&w, m, owner);
    }
    return w_done(&w, out_size);
}

// only whether it is there: changes of what it holds have their own records,
// and a capture would make a plugin save its state
static bool exist_holds(void *user_data, const void *target, size_t target_size,
                        const void *image, size_t size) {
    const UNDO_MODULES *m = &((APP_UNDO *)user_data)->modules;
    UNDO_OWNER owner;
    IMAGE_R r = {.at = image, .left = size};
    return exist_target_read(m, target, target_size, &owner) &&
           exist_present(m, owner) == (r_u8(&r) == EXIST_PRESENT);
}

// a live item is never replaced: its CX holds it
static bool exist_restore(void *user_data, const void *target,
                          size_t target_size, const void *image, size_t size) {
    const UNDO_MODULES *m = &((APP_UNDO *)user_data)->modules;
    UNDO_OWNER owner;
    if (!exist_target_read(m, target, target_size, &owner))
        return false;
    SEQUENCER *seq = m->seq;
    uint32_t uid = (uint32_t)owner.uid;
    IMAGE_R r = {.at = image, .left = size};
    uint8_t present = r_u8(&r);
    if (r.failed || present > EXIST_PRESENT)
        return false;
    if (present == EXIST_ABSENT)
        return r.left == 0 &&
               (!exist_present(m, owner) || exist_remove(m, owner));
    if (exist_present(m, owner))
        return false;
    if (owner.tag == m->seq_track_tag)
        return exist_track_read(&r, m, uid);
    if (owner.tag != m->seq_clip_tag)
        return exist_plugin_read(&r, m, owner);
    int track = seq_track_find_uid(seq, r_u32(&r));
    unsigned int place = r_u32(&r);
    if (r.failed || track < 0)
        return false;
    int clip = exist_clip_read(&r, seq, track, uid, place);
    if (clip < 0)
        return false;
    if (r.left != 0) {
        seq_clip_remove(seq, clip);
        return false;
    }
    exist_restored(m, m->seq_clip_tag, uid);
    return true;
}

static const HISTORY_KIND exist_kind = {
    .capture = exist_capture,
    .restore = exist_restore,
    .holds = exist_holds,
};

static void *state_capture(void *user_data, const void *target,
                           size_t target_size, const void *like,
                           size_t like_size, size_t *out_size) {
    (void)like;
    (void)like_size;
    const UNDO_MODULES *m = &((APP_UNDO *)user_data)->modules;
    UNDO_OWNER owner;
    void *plug = exist_target_read(m, target, target_size, &owner)
                     ? plugin_find(m, owner)
                     : NULL;
    if (!plug)
        return NULL;
    IMAGE_W w = {0};
    plugin_state_write(&w, m, plugin_ops(m, owner.tag), plug);
    return w_done(&w, out_size);
}

static bool state_restore(void *user_data, const void *target,
                          size_t target_size, const void *image, size_t size) {
    const UNDO_MODULES *m = &((APP_UNDO *)user_data)->modules;
    UNDO_OWNER owner;
    void *plug = exist_target_read(m, target, target_size, &owner)
                     ? plugin_find(m, owner)
                     : NULL;
    IMAGE_R r = {.at = image, .left = size};
    return plug && plugin_state_read(&r, plugin_ops(m, owner.tag), plug) &&
           r.left == 0;
}

// never: a plugin may load a preset after the call for it returned
static bool state_holds(void *user_data, const void *target, size_t target_size,
                        const void *image, size_t size) {
    (void)user_data;
    (void)target;
    (void)target_size;
    (void)image;
    (void)size;
    return false;
}

static const HISTORY_KIND state_kind = {
    .capture = state_capture,
    .restore = state_restore,
    .holds = state_holds,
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

void app_undo_existence(APP_UNDO *undo, UNDO_OWNER owner, bool added) {
    const unsigned char absent = EXIST_ABSENT;
    if (undo &&
        history_record(undo->history, &exist_kind, &owner, sizeof(owner),
                       added ? &absent : NULL, added ? sizeof(absent) : 0) != 0)
        log_append_logfile(
            "undo: a track, a clip or a plugin could not be recorded\n");
}

UNDO_STATE app_undo_state_take(APP_UNDO *undo, UNDO_OWNER owner) {
    UNDO_STATE state = {0};
    if (undo)
        state.image =
            state_capture(undo, &owner, sizeof(owner), NULL, 0, &state.size);
    return state;
}

void app_undo_state(APP_UNDO *undo, UNDO_OWNER owner, UNDO_STATE state,
                    bool loaded) {
    if (undo && loaded &&
        (!state.image ||
         history_record(undo->history, &state_kind, &owner, sizeof(owner),
                        state.image, state.size) != 0))
        log_append_logfile("undo: a plugin's state could not be recorded\n");
    free(state.image);
}
