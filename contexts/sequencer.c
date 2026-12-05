#include <stdio.h>
#include <stdlib.h>
#include <string.h>
// my libraries
#include "sequencer.h"
#include "../types.h"

#define SEQ_NAME_MAX 32
#define SEQ_STORE_START 8
#define SEQ_MIDI_CHANNELS 16
// the Length param, bars of the clip's meter
#define SEQ_CLIP_LENGTH_DEFAULT 4
#define SEQ_CLIP_LENGTH_MAX 1024
#define SEQ_METER_NUM_DEFAULT 4
#define SEQ_METER_NUM_MAX 64
// the Meter_Den param is an index into meter_dens
#define SEQ_METER_DEN_DEFAULT 1
#define SEQ_METER_DENS 4
#define SEQ_NOTE_MAX 127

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
    SEQ_CLIP_PARAM_METER_NUM,
    SEQ_CLIP_PARAM_METER_DEN,
    SEQ_CLIP_PARAM_COUNT
};

// a beat of each is a whole number of ticks
static const uint32_t meter_dens[SEQ_METER_DENS] = {2, 4, 8, 16};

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
    // sorted by start, then id
    SEQ_EVENT *events;
    size_t event_count;
    // the longest event, a length 0 as 1: how far before a query's range an
    // overlapping one can start
    uint32_t event_span;
    uint32_t events_generation;
    // what seq_events_changed last saw
    uint32_t events_generation_polled;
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
static uint32_t next_event_id = 0;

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

static bool store_num_used(const SEQ_STORE *store, uint32_t parent_uid,
                           uint32_t num) {
    for (unsigned int i = 0; i < store->count; i++) {
        const SEQ_ITEM *item = store_ordered(store, i);
        if (item->parent_uid == parent_uid && item->num == num)
            return true;
    }
    return false;
}

// not in the store yet. num 0 or a used one: the lowest free
static void item_init(SEQ_ITEM *item, SEQUENCER *seq, const SEQ_STORE *store,
                      uint32_t parent_uid, uint32_t uid, uint32_t num,
                      const char *word) {
    item->self_seq = seq;
    item->self_id = -1;
    item->uid = uid;
    item->parent_uid = parent_uid;
    if (num == 0 || store_num_used(store, parent_uid, num))
        for (num = 1; store_num_used(store, parent_uid, num); num++)
            ;
    item->num = num;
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

// Meter_Den by the den, the rest plain numbers
static unsigned int clip_val_to_string(const void *user_data, int val_id,
                                       PARAM_T value, char *ret_string,
                                       uint32_t string_len) {
    const SEQ_CLIP *clip = (const SEQ_CLIP *)user_data;
    if (!clip || !ret_string || string_len == 0)
        return 0;
    int written = 0;
    if (val_id == clip->val[SEQ_CLIP_PARAM_METER_DEN] && value >= 0 &&
        value < SEQ_METER_DENS)
        written = snprintf(ret_string, string_len, "%u",
                           (unsigned int)meter_dens[(int)value]);
    else
        written = snprintf(ret_string, string_len, "%g", value);
    return written > 0 ? 1 : 0;
}

static int clip_params_init(SEQ_CLIP *clip) {
    PRM_CONT_USER_DATA user_data = {.user_data = clip,
                                    .val_to_string = clip_val_to_string};
    PRM_CONTAIN *params = params_init_param_container(&user_data);
    clip->item.params = params;
    if (!params)
        return -1;
    clip->val[SEQ_CLIP_PARAM_LENGTH] = param_add_param(
        params, "Length", "length", SEQ_CLIP_LENGTH_DEFAULT, 1,
        SEQ_CLIP_LENGTH_MAX, 1, 0, SEQ_CLIP_PARAM_LENGTH, 0, 0, NULL);
    clip->val[SEQ_CLIP_PARAM_METER_NUM] = param_add_param(
        params, "Meter_Num", "meter_num", SEQ_METER_NUM_DEFAULT, 1,
        SEQ_METER_NUM_MAX, 1, 0, SEQ_CLIP_PARAM_METER_NUM, 0, 0, NULL);
    clip->val[SEQ_CLIP_PARAM_METER_DEN] = param_add_param(
        params, "Meter_Den", "meter_den", SEQ_METER_DEN_DEFAULT, 0,
        SEQ_METER_DENS - 1, 1, 0, SEQ_CLIP_PARAM_METER_DEN, PARAM_FLAG_ENUM,
        0, NULL);
    for (int i = SEQ_CLIP_PARAM_NONE + 1; i < SEQ_CLIP_PARAM_COUNT; i++)
        if (clip->val[i] < 0)
            return -1;
    return 0;
}

static uint32_t clip_param(const SEQ_CLIP *clip, int which) {
    return (uint32_t)param_get_value(clip->item.params, clip->val[which], 0);
}

// the params keep every value in range
static uint32_t clip_ticks(const SEQ_CLIP *clip) {
    uint32_t den = meter_dens[clip_param(clip, SEQ_CLIP_PARAM_METER_DEN)];
    return clip_param(clip, SEQ_CLIP_PARAM_LENGTH) *
           clip_param(clip, SEQ_CLIP_PARAM_METER_NUM) * (SEQ_TICKS_WHOLE / den);
}

// the node has no process, so nothing on [audio-thread] reads the track
static void track_free(SEQUENCER *seq, SEQ_TRACK *track) {
    graph_node_remove(seq->graph, track->node);
    param_clean_param_container(track->item.params);
    free(track);
}

static void clip_free(SEQ_CLIP *clip) {
    param_clean_param_container(clip->item.params);
    free(clip->events);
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

uint32_t seq_track_add(SEQUENCER *seq, uint32_t num) {
    if (!seq)
        return 0;
    SEQ_TRACK *track = (SEQ_TRACK *)calloc(1, sizeof(SEQ_TRACK));
    if (!track)
        return 0;
    item_init(&track->item, seq, &seq->tracks, 0, ++next_track_uid, num,
              "Track");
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

uint32_t seq_track_num(SEQUENCER *seq, int track_id) {
    SEQ_TRACK *track = track_get(seq, track_id);
    return track ? track->item.num : 0;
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

uint32_t seq_clip_add(SEQUENCER *seq, int track_id, uint32_t num) {
    SEQ_TRACK *track = track_get(seq, track_id);
    if (!track)
        return 0;
    SEQ_CLIP *clip = (SEQ_CLIP *)calloc(1, sizeof(SEQ_CLIP));
    if (!clip)
        return 0;
    item_init(&clip->item, seq, &seq->clips, track->item.uid, ++next_clip_uid,
              num, "Clip");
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

uint32_t seq_clip_num(SEQUENCER *seq, int clip_id) {
    SEQ_CLIP *clip = clip_get(seq, clip_id);
    return clip ? clip->item.num : 0;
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

uint32_t seq_clip_ticks(SEQUENCER *seq, int clip_id) {
    SEQ_CLIP *clip = clip_get(seq, clip_id);
    return clip ? clip_ticks(clip) : 0;
}

uint32_t seq_clip_play_state(SEQUENCER *seq, int clip_id, uint32_t *out_tick) {
    (void)seq;
    (void)clip_id;
    if (out_tick)
        *out_tick = 0;
    // no track plays its clips yet
    return 0;
}

// a pre-edit event's place in the edit's work array
typedef struct {
    uint32_t id;
    size_t at;
} SEQ_ID_AT;

static int event_cmp(const void *a, const void *b) {
    const SEQ_EVENT *x = (const SEQ_EVENT *)a;
    const SEQ_EVENT *y = (const SEQ_EVENT *)b;
    if (x->start != y->start)
        return x->start < y->start ? -1 : 1;
    return (x->id > y->id) - (x->id < y->id);
}

static int id_at_cmp(const void *a, const void *b) {
    uint32_t x = ((const SEQ_ID_AT *)a)->id;
    uint32_t y = ((const SEQ_ID_AT *)b)->id;
    return (x > y) - (x < y);
}

static bool event_same(const SEQ_EVENT *a, const SEQ_EVENT *b) {
    return a->id == b->id && a->start == b->start && a->length == b->length &&
           a->kind == b->kind && a->number == b->number && a->value == b->value;
}

static uint32_t event_span(const SEQ_EVENT *ev) {
    return ev->length ? ev->length : 1;
}

// the first of n sorted events that starts at tick or later
static size_t events_first_at(const SEQ_EVENT *events, size_t n,
                              uint32_t tick) {
    size_t lo = 0;
    size_t hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (events[mid].start < tick)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

void seq_events_iter_init(SEQUENCER *seq, int clip_id, uint32_t from,
                          uint32_t to, uint32_t kinds, SEQ_EVENTS_ITER *it) {
    if (!it)
        return;
    *it = (SEQ_EVENTS_ITER){0};
    SEQ_CLIP *clip = clip_get(seq, clip_id);
    if (!clip || from >= to)
        return;
    // an event starting before reach ends before from
    uint32_t reach =
        from >= clip->event_span ? from - clip->event_span + 1 : 0;
    it->events = clip->events;
    it->count = clip->event_count;
    it->at = events_first_at(clip->events, clip->event_count, reach);
    it->from = from;
    it->to = to;
    it->kinds = kinds;
}

const SEQ_EVENT *seq_events_iter_next(SEQ_EVENTS_ITER *it) {
    if (!it)
        return NULL;
    while (it->at < it->count && it->events[it->at].start < it->to) {
        const SEQ_EVENT *ev = &it->events[it->at++];
        if ((it->kinds & SEQ_KIND_BIT(ev->kind)) &&
            (uint64_t)ev->start + event_span(ev) > it->from)
            return ev;
    }
    return NULL;
}

size_t seq_events_query(SEQUENCER *seq, int clip_id, uint32_t from,
                        uint32_t to, uint32_t kinds, SEQ_EVENT *out,
                        size_t cap) {
    if (cap > 0 && !out)
        return 0;
    SEQ_EVENTS_ITER it;
    seq_events_iter_init(seq, clip_id, from, to, kinds, &it);
    size_t total = 0;
    for (const SEQ_EVENT *ev; (ev = seq_events_iter_next(&it)); total++)
        if (total < cap)
            out[total] = *ev;
    return total;
}

// pitch and velocity into range, start and length into the clip unless they
// are was's. A start past the end (a kept event's) leaves 1 tick of room
static void note_clamp(SEQ_EVENT *ev, const SEQ_EVENT *was, uint32_t ticks) {
    if (ev->number > SEQ_NOTE_MAX)
        ev->number = SEQ_NOTE_MAX;
    if (ev->value < 1)
        ev->value = 1;
    else if (ev->value > SEQ_NOTE_MAX)
        ev->value = SEQ_NOTE_MAX;
    if ((!was || ev->start != was->start) && ev->start >= ticks)
        ev->start = ticks - 1;
    if (was && ev->length == was->length)
        return;
    uint32_t room = ev->start < ticks ? ticks - ev->start : 1;
    if (ev->length < 1)
        ev->length = 1;
    else if (ev->length > room)
        ev->length = room;
}

// the pre-edit event with id in work, NULL if there was none or it is removed
static SEQ_EVENT *work_find(const SEQ_ID_AT *index, size_t n, SEQ_EVENT *work,
                            uint32_t id) {
    if (n == 0)
        return NULL;
    SEQ_ID_AT key = {.id = id};
    const SEQ_ID_AT *found = bsearch(&key, index, n, sizeof(SEQ_ID_AT),
                                     id_at_cmp);
    if (!found || work[found->at].id == 0)
        return NULL;
    return &work[found->at];
}

// sorted work: each NOTE ends by the next start of its pitch, the older of
// two at one start goes (id 0)
static void notes_trim(SEQ_EVENT *work, size_t n) {
    size_t last[SEQ_NOTE_MAX + 1];
    for (int p = 0; p <= SEQ_NOTE_MAX; p++)
        last[p] = SIZE_MAX;
    for (size_t i = 0; i < n; i++) {
        SEQ_EVENT *ev = &work[i];
        if (ev->id == 0 || ev->kind != SEQ_EVENT_NOTE)
            continue;
        SEQ_EVENT *prev =
            last[ev->number] != SIZE_MAX ? &work[last[ev->number]] : NULL;
        if (prev && (uint64_t)prev->start + prev->length > ev->start) {
            prev->length = ev->start - prev->start;
            if (prev->length == 0)
                prev->id = 0;
        }
        last[ev->number] = i;
    }
}

SeqEventsResult seq_events_edit(SEQUENCER *seq, int clip_id, SEQ_EDIT *edits,
                                size_t count, bool clamp_to_clip) {
    SEQ_CLIP *clip = clip_get(seq, clip_id);
    if (!clip || (count > 0 && !edits))
        return SEQ_EVENTS_ERR_INVALID;
    if (count == 0)
        return SEQ_EVENTS_OK;
    size_t inserts = 0;
    for (size_t i = 0; i < count; i++) {
        SeqEditOp op = edits[i].op;
        if (op != SEQ_EDIT_INSERT && op != SEQ_EDIT_REMOVE &&
            op != SEQ_EDIT_SET)
            return SEQ_EVENTS_ERR_INVALID;
        if (op != SEQ_EDIT_REMOVE && edits[i].event.kind != SEQ_EVENT_NOTE)
            return SEQ_EVENTS_ERR_INVALID;
        if (op == SEQ_EDIT_INSERT)
            inserts++;
    }
    size_t n = clip->event_count;
    if (inserts > UINT32_MAX - next_event_id ||
        inserts > SIZE_MAX / sizeof(SEQ_EVENT) - n)
        return SEQ_EVENTS_ERR_ALLOC;
    SeqEventsResult res = SEQ_EVENTS_ERR_ALLOC;
    SEQ_EVENT *work = malloc(sizeof(SEQ_EVENT) * (n + inserts));
    SEQ_ID_AT *index = n > 0 ? malloc(sizeof(SEQ_ID_AT) * n) : NULL;
    if (!work || (n > 0 && !index))
        goto fail;
    if (n > 0) {
        memcpy(work, clip->events, sizeof(SEQ_EVENT) * n);
        for (size_t i = 0; i < n; i++)
            index[i] = (SEQ_ID_AT){.id = work[i].id, .at = i};
        qsort(index, n, sizeof(SEQ_ID_AT), id_at_cmp);
    }

    // unclamped, start + length still fits
    uint32_t ticks = clamp_to_clip ? clip_ticks(clip) : UINT32_MAX;
    uint32_t next_id = next_event_id;
    size_t used = n;
    for (size_t i = 0; i < count; i++) {
        SEQ_EVENT ev = edits[i].event;
        if (edits[i].op == SEQ_EDIT_INSERT) {
            ev.id = ++next_id;
            note_clamp(&ev, NULL, ticks);
            work[used++] = ev;
            continue;
        }
        SEQ_EVENT *was = work_find(index, n, work, ev.id);
        if (!was) {
            res = SEQ_EVENTS_ERR_ID;
            goto fail;
        }
        if (edits[i].op == SEQ_EDIT_REMOVE) {
            was->id = 0;
            continue;
        }
        note_clamp(&ev, was, ticks);
        *was = ev;
    }
    qsort(work, used, sizeof(SEQ_EVENT), event_cmp);
    notes_trim(work, used);
    size_t kept = 0;
    uint32_t span = 0;
    for (size_t i = 0; i < used; i++) {
        if (work[i].id == 0)
            continue;
        work[kept] = work[i];
        if (event_span(&work[kept]) > span)
            span = event_span(&work[kept]);
        kept++;
    }
    free(index);

    bool same = kept == n;
    for (size_t i = 0; same && i < n; i++)
        same = event_same(&work[i], &clip->events[i]);
    if (same) {
        free(work);
        return SEQ_EVENTS_OK;
    }
    free(clip->events);
    if (kept == 0) {
        free(work);
        work = NULL;
    }
    clip->events = work;
    clip->event_count = kept;
    clip->event_span = span;
    clip->events_generation++;
    for (size_t i = 0; i < count; i++)
        if (edits[i].op == SEQ_EDIT_INSERT)
            edits[i].event.id = ++next_event_id;
    return SEQ_EVENTS_OK;
fail:
    free(work);
    free(index);
    return res;
}

uint32_t seq_events_generation(SEQUENCER *seq, int clip_id) {
    SEQ_CLIP *clip = clip_get(seq, clip_id);
    return clip ? clip->events_generation : 0;
}

bool seq_events_changed(SEQUENCER *seq, int clip_id) {
    SEQ_CLIP *clip = clip_get(seq, clip_id);
    if (!clip || clip->events_generation == clip->events_generation_polled)
        return false;
    clip->events_generation_polled = clip->events_generation;
    return true;
}
