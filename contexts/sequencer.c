#include <stdio.h>
#include <stdlib.h>
#include <string.h>
// my libraries
#include "sequencer.h"
#include "../types.h"

#define SEQ_NAME_MAX 32
#define SEQ_STORE_START 8
#define SEQ_MIDI_CHANNELS 16
// the Length param, quarter notes
#define SEQ_CLIP_LENGTH_DEFAULT 16
#define SEQ_CLIP_LENGTH_MAX 1024

// owner ids of a track's params, 0 stays "no owner id"
enum seqTrackParamId {
    SEQ_TRACK_PARAM_NONE = 0,
    SEQ_TRACK_PARAM_CHANNEL,
    SEQ_TRACK_PARAM_MUTE,
    SEQ_TRACK_PARAM_QUANT,
    SEQ_TRACK_PARAM_COUNT
};

// owner ids of a clip's params
enum seqClipParamId {
    SEQ_CLIP_PARAM_NONE = 0,
    SEQ_CLIP_PARAM_LENGTH,
    SEQ_CLIP_PARAM_COUNT
};

// what tracks and clips share, the first member of both - a handle is the
// item's own address
typedef struct _seq_item {
    SEQUENCER *self_seq;
    int self_id;
    uint32_t uid;
    // the clip's track, 0 for a track
    uint32_t parent_uid;
    // the N of the name
    uint32_t num;
    char name[SEQ_NAME_MAX];
    PRM_CONTAIN *params;
} SEQ_ITEM;

typedef struct _seq_track {
    SEQ_ITEM item;
    // val_ids by seqTrackParamId
    int val[SEQ_TRACK_PARAM_COUNT];
    GRAPH_NODE *node;
    GRAPH_PORT *port;
} SEQ_TRACK;

typedef struct _seq_clip {
    SEQ_ITEM item;
    // val_ids by seqClipParamId
    int val[SEQ_CLIP_PARAM_COUNT];
} SEQ_CLIP;

// one kind's items, NULL for an empty slot - a new item takes the first one.
// order: the slots of the count live items, in add order. Only the arrays grow
typedef struct _seq_store {
    SEQ_ITEM **items;
    unsigned int slots;
    int *order;
    unsigned int count;
    unsigned int cap;
} SEQ_STORE;

struct _sequencer {
    GRAPH *graph;
    uint64_t track_tag;
    SEQ_STORE tracks;
    SEQ_STORE clips;
    // bumped by every add and remove, generation_polled is what seq_changed
    // last saw
    uint32_t generation;
    uint32_t generation_polled;
};

// never reset, so a uid is unique program-wide
static uint32_t next_track_uid = 0;
static uint32_t next_clip_uid = 0;

static SEQ_ITEM *store_get(const SEQ_STORE *store, int id) {
    if (id < 0 || (unsigned int)id >= store->slots)
        return NULL;
    return store->items[id];
}

// a grown items array is kept when order's fails, cap tells what both hold
static int store_grow(SEQ_STORE *store) {
    unsigned int new_cap = store->cap ? store->cap * 2 : SEQ_STORE_START;
    SEQ_ITEM **items = realloc(store->items, sizeof(SEQ_ITEM *) * new_cap);
    if (!items)
        return -1;
    store->items = items;
    int *order = realloc(store->order, sizeof(int) * new_cap);
    if (!order)
        return -1;
    store->order = order;
    store->cap = new_cap;
    return 0;
}

// item's slot id, -1 on failure
static int store_push(SEQ_STORE *store, SEQ_ITEM *item) {
    unsigned int slot = 0;
    if (store->count < store->slots) {
        while (store->items[slot])
            slot++;
    } else {
        if (store->slots == store->cap && store_grow(store) != 0)
            return -1;
        slot = store->slots++;
    }
    store->items[slot] = item;
    store->order[store->count++] = (int)slot;
    return (int)slot;
}

// id is a live slot. The empty slots at the end go too
static void store_take(SEQ_STORE *store, int id) {
    store->items[id] = NULL;
    unsigned int at = 0;
    while (store->order[at] != id)
        at++;
    store->count--;
    memmove(&store->order[at], &store->order[at + 1],
            sizeof(int) * (store->count - at));
    while (store->slots > 0 && !store->items[store->slots - 1])
        store->slots--;
}

static SEQ_ITEM *store_ordered(const SEQ_STORE *store, unsigned int i) {
    return store->items[store->order[i]];
}

static int store_find_uid(const SEQ_STORE *store, uint32_t uid) {
    if (uid == 0)
        return -1;
    for (unsigned int i = 0; i < store->count; i++)
        if (store_ordered(store, i)->uid == uid)
            return store->order[i];
    return -1;
}

static uint32_t store_num_free(const SEQ_STORE *store, uint32_t parent_uid) {
    for (uint32_t num = 1;; num++) {
        bool used = false;
        for (unsigned int i = 0; i < store->count && !used; i++) {
            const SEQ_ITEM *item = store_ordered(store, i);
            used = item->parent_uid == parent_uid && item->num == num;
        }
        if (!used)
            return num;
    }
}

// not in the store yet
static void item_init(SEQ_ITEM *item, SEQUENCER *seq, const SEQ_STORE *store,
                      uint32_t parent_uid, uint32_t uid, const char *word) {
    item->self_seq = seq;
    item->self_id = -1;
    item->uid = uid;
    item->parent_uid = parent_uid;
    item->num = store_num_free(store, parent_uid);
    snprintf(item->name, sizeof(item->name), "%s_%u", word, item->num);
}

static bool item_resolve(void *handle, SEQUENCER **out_seq, int *out_id) {
    if (!handle)
        return false;
    SEQ_ITEM *item = (SEQ_ITEM *)handle;
    if (out_seq)
        *out_seq = item->self_seq;
    if (out_id)
        *out_id = item->self_id;
    return true;
}

static SEQ_TRACK *track_get(SEQUENCER *seq, int track_id) {
    return seq ? (SEQ_TRACK *)store_get(&seq->tracks, track_id) : NULL;
}

static SEQ_CLIP *clip_get(SEQUENCER *seq, int clip_id) {
    return seq ? (SEQ_CLIP *)store_get(&seq->clips, clip_id) : NULL;
}

// Mute and Quant by name, Channel a plain number
static unsigned int track_val_to_string(const void *user_data, int val_id,
                                        PARAM_T value, char *ret_string,
                                        uint32_t string_len) {
    const SEQ_TRACK *track = (const SEQ_TRACK *)user_data;
    if (!track || !ret_string || string_len == 0)
        return 0;
    static const char *const mute_names[] = {"Off", "On"};
    static const char *const quant_names[] = {"Bar", "Beat", "Off"};
    int written = 0;
    if (val_id == track->val[SEQ_TRACK_PARAM_MUTE] && value >= 0 && value <= 1)
        written =
            snprintf(ret_string, string_len, "%s", mute_names[(int)value]);
    else if (val_id == track->val[SEQ_TRACK_PARAM_QUANT] &&
             value >= SEQ_QUANT_BAR && value <= SEQ_QUANT_OFF)
        written =
            snprintf(ret_string, string_len, "%s", quant_names[(int)value]);
    else
        written = snprintf(ret_string, string_len, "%g", value);
    return written > 0 ? 1 : 0;
}

static int track_params_init(SEQ_TRACK *track) {
    PRM_CONT_USER_DATA user_data = {.user_data = track,
                                    .val_to_string = track_val_to_string};
    PRM_CONTAIN *params = params_init_param_container(&user_data);
    track->item.params = params;
    if (!params)
        return -1;
    track->val[SEQ_TRACK_PARAM_CHANNEL] =
        param_add_param(params, "Channel", "channel", 1, 1, SEQ_MIDI_CHANNELS,
                        1, 0, SEQ_TRACK_PARAM_CHANNEL, 0, 0, NULL);
    track->val[SEQ_TRACK_PARAM_MUTE] =
        param_add_param(params, "Mute", "mute", 0, 0, 1, 1, 0,
                        SEQ_TRACK_PARAM_MUTE, PARAM_FLAG_ENUM, 0, NULL);
    track->val[SEQ_TRACK_PARAM_QUANT] = param_add_param(
        params, "Quant", "quant", SEQ_QUANT_BAR, SEQ_QUANT_BAR, SEQ_QUANT_OFF,
        1, 0, SEQ_TRACK_PARAM_QUANT, PARAM_FLAG_ENUM, 0, NULL);
    for (int i = SEQ_TRACK_PARAM_NONE + 1; i < SEQ_TRACK_PARAM_COUNT; i++)
        if (track->val[i] < 0)
            return -1;
    return 0;
}

static int clip_params_init(SEQ_CLIP *clip) {
    PRM_CONTAIN *params = params_init_param_container(NULL);
    clip->item.params = params;
    if (!params)
        return -1;
    clip->val[SEQ_CLIP_PARAM_LENGTH] = param_add_param(
        params, "Length", "length", SEQ_CLIP_LENGTH_DEFAULT, 1,
        SEQ_CLIP_LENGTH_MAX, 1, 0, SEQ_CLIP_PARAM_LENGTH, 0, 0, NULL);
    return clip->val[SEQ_CLIP_PARAM_LENGTH] < 0 ? -1 : 0;
}

// the node has no process, so nothing on [audio-thread] reads the track
static void track_free(SEQUENCER *seq, SEQ_TRACK *track) {
    graph_node_remove(seq->graph, track->node);
    param_clean_param_container(track->item.params);
    free(track);
}

static void clip_free(SEQ_CLIP *clip) {
    param_clean_param_container(clip->item.params);
    free(clip);
}

SEQUENCER *seq_init(GRAPH *graph, uint64_t track_tag) {
    if (!graph || track_tag == 0)
        return NULL;
    SEQUENCER *seq = (SEQUENCER *)calloc(1, sizeof(SEQUENCER));
    if (!seq)
        return NULL;
    seq->graph = graph;
    seq->track_tag = track_tag;
    return seq;
}

void seq_clean(SEQUENCER *seq) {
    if (!seq)
        return;
    for (unsigned int i = 0; i < seq->clips.slots; i++)
        if (seq->clips.items[i])
            clip_free((SEQ_CLIP *)seq->clips.items[i]);
    for (unsigned int i = 0; i < seq->tracks.slots; i++)
        if (seq->tracks.items[i])
            track_free(seq, (SEQ_TRACK *)seq->tracks.items[i]);
    free(seq->clips.items);
    free(seq->clips.order);
    free(seq->tracks.items);
    free(seq->tracks.order);
    free(seq);
}

bool seq_changed(SEQUENCER *seq) {
    if (!seq || seq->generation == seq->generation_polled)
        return false;
    seq->generation_polled = seq->generation;
    return true;
}

uint32_t seq_track_add(SEQUENCER *seq) {
    if (!seq)
        return 0;
    SEQ_TRACK *track = (SEQ_TRACK *)calloc(1, sizeof(SEQ_TRACK));
    if (!track)
        return 0;
    for (int i = 0; i < SEQ_TRACK_PARAM_COUNT; i++)
        track->val[i] = -1;
    item_init(&track->item, seq, &seq->tracks, 0, ++next_track_uid, "Track");
    if (track_params_init(track) == 0)
        track->node = graph_node_add(seq->graph, seq->track_tag,
                                     track->item.uid, GRAPH_NODE_PLAIN, NULL,
                                     NULL);
    if (track->node)
        track->port = graph_port_create(seq->graph, track->node, PORT_TYPE_MIDI,
                                        PORT_FLOW_OUTPUT, SEQ_TRACK_PORT_NAME);
    if (track->port)
        track->item.self_id = store_push(&seq->tracks, &track->item);
    if (track->item.self_id < 0) {
        track_free(seq, track);
        return 0;
    }
    seq->generation++;
    return track->item.uid;
}

int seq_track_remove(SEQUENCER *seq, int track_id) {
    SEQ_TRACK *track = track_get(seq, track_id);
    if (!track)
        return -1;
    for (unsigned int i = 0; i < seq->clips.slots; i++) {
        SEQ_ITEM *clip = seq->clips.items[i];
        if (clip && clip->parent_uid == track->item.uid)
            seq_clip_remove(seq, (int)i);
    }
    store_take(&seq->tracks, track_id);
    track_free(seq, track);
    seq->generation++;
    return 0;
}

unsigned int seq_track_count(SEQUENCER *seq) {
    return seq ? seq->tracks.count : 0;
}

int seq_track_at(SEQUENCER *seq, unsigned int idx) {
    if (!seq || idx >= seq->tracks.count)
        return -1;
    return seq->tracks.order[idx];
}

unsigned int seq_track_slots(SEQUENCER *seq) {
    return seq ? seq->tracks.slots : 0;
}

int seq_track_find_uid(SEQUENCER *seq, uint32_t uid) {
    return seq ? store_find_uid(&seq->tracks, uid) : -1;
}

uint32_t seq_track_uid(SEQUENCER *seq, int track_id) {
    SEQ_TRACK *track = track_get(seq, track_id);
    return track ? track->item.uid : 0;
}

const char *seq_track_name(SEQUENCER *seq, int track_id) {
    SEQ_TRACK *track = track_get(seq, track_id);
    return track ? track->item.name : NULL;
}

PRM_CONTAIN *seq_track_params(SEQUENCER *seq, int track_id) {
    SEQ_TRACK *track = track_get(seq, track_id);
    return track ? track->item.params : NULL;
}

void *seq_track_handle(SEQUENCER *seq, int track_id) {
    return track_get(seq, track_id);
}

bool seq_track_resolve(void *handle, SEQUENCER **out_seq, int *out_track_id) {
    return item_resolve(handle, out_seq, out_track_id);
}

uint32_t seq_clip_add(SEQUENCER *seq, int track_id) {
    SEQ_TRACK *track = track_get(seq, track_id);
    if (!track)
        return 0;
    SEQ_CLIP *clip = (SEQ_CLIP *)calloc(1, sizeof(SEQ_CLIP));
    if (!clip)
        return 0;
    item_init(&clip->item, seq, &seq->clips, track->item.uid, ++next_clip_uid,
              "Clip");
    if (clip_params_init(clip) == 0)
        clip->item.self_id = store_push(&seq->clips, &clip->item);
    if (clip->item.self_id < 0) {
        clip_free(clip);
        return 0;
    }
    seq->generation++;
    return clip->item.uid;
}

int seq_clip_remove(SEQUENCER *seq, int clip_id) {
    SEQ_CLIP *clip = clip_get(seq, clip_id);
    if (!clip)
        return -1;
    store_take(&seq->clips, clip_id);
    clip_free(clip);
    seq->generation++;
    return 0;
}

unsigned int seq_clip_count(SEQUENCER *seq, int track_id) {
    SEQ_TRACK *track = track_get(seq, track_id);
    if (!track)
        return 0;
    unsigned int count = 0;
    for (unsigned int i = 0; i < seq->clips.count; i++)
        if (store_ordered(&seq->clips, i)->parent_uid == track->item.uid)
            count++;
    return count;
}

int seq_clip_at(SEQUENCER *seq, int track_id, unsigned int idx) {
    SEQ_TRACK *track = track_get(seq, track_id);
    if (!track)
        return -1;
    for (unsigned int i = 0; i < seq->clips.count; i++) {
        if (store_ordered(&seq->clips, i)->parent_uid != track->item.uid)
            continue;
        if (idx == 0)
            return seq->clips.order[i];
        idx--;
    }
    return -1;
}

unsigned int seq_clip_slots(SEQUENCER *seq) {
    return seq ? seq->clips.slots : 0;
}

int seq_clip_find_uid(SEQUENCER *seq, uint32_t uid) {
    return seq ? store_find_uid(&seq->clips, uid) : -1;
}

uint32_t seq_clip_uid(SEQUENCER *seq, int clip_id) {
    SEQ_CLIP *clip = clip_get(seq, clip_id);
    return clip ? clip->item.uid : 0;
}

uint32_t seq_clip_track_uid(SEQUENCER *seq, int clip_id) {
    SEQ_CLIP *clip = clip_get(seq, clip_id);
    return clip ? clip->item.parent_uid : 0;
}

const char *seq_clip_name(SEQUENCER *seq, int clip_id) {
    SEQ_CLIP *clip = clip_get(seq, clip_id);
    return clip ? clip->item.name : NULL;
}

PRM_CONTAIN *seq_clip_params(SEQUENCER *seq, int clip_id) {
    SEQ_CLIP *clip = clip_get(seq, clip_id);
    return clip ? clip->item.params : NULL;
}

void *seq_clip_handle(SEQUENCER *seq, int clip_id) {
    return clip_get(seq, clip_id);
}

bool seq_clip_resolve(void *handle, SEQUENCER **out_seq, int *out_clip_id) {
    return item_resolve(handle, out_seq, out_clip_id);
}
